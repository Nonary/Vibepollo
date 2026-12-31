"""Exercise detached-child collection through the production app monitor poll."""

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from test_stream_disconnect_lifecycle import block


@unittest.skipUnless(sys.platform.startswith("linux"), "requires Linux child process handling")
class ProcesslessRtspReapsDetachedChildren(unittest.TestCase):
    def test_background_poll(self):
        root = Path(os.environ.get("BACKGROUND_APP_SOURCE", Path(__file__).resolve().parents[2]))
        source = (root / "src/process.cpp").read_text()
        enum = block((root / "src/process.h").read_text(), "enum class observation_e")
        poll = block(source, "void proc_t::poll_background_app(")
        observe = block(source, "int proc_t::observe_app(")
        running = block(source, "int proc_t::running_locked()")
        # Retain the production reaper and substitute only the app probe.
        probe = running.split("\n#ifdef _WIN32", 1)[0] + "\n  ++app_polls;\n  return app_id;\n}"
        program = r'''
#include <atomic>
#include <cassert>
#include <cerrno>
#include <string_view>

#include "src/boost_process_shim.h"
#include "src/host_stream_control.h"
#include "src/paused_app_monitor.h"

namespace bp = boost_process_shim;
namespace nvhttp {
  std::mutex &stream_lifecycle_mutex() {
    static std::mutex gate;
    return gate;
  }
}
namespace stream::session {
  std::atomic_uint running_sessions {0};
  bool has_capture_runtime_owner() { return running_sessions.load() > 0; }
}
namespace util {
  template<class F> struct fail_guard {
    F on_exit;
    ~fail_guard() { on_exit(); }
  };
}
namespace proc {
  struct proc_t {
    int app_id = 0;
    int app_polls = 0;
    bool deferred = false;
    int current_app_id() const { return app_id; }
    bool is_launch_deferred() const { return deferred; }
    void poll_background_app(bool include_paused);
  private:
''' + enum + r''';
    int observe_app(observation_e observation);
    int running_locked();
  };
''' + "\n".join((poll, observe, probe)) + r'''
}

pid_t completed_child(int exit_code) {
  const pid_t pid = fork();
  if (pid == 0) _exit(exit_code);
  assert(pid > 0);
  siginfo_t status {};
  int result;
  do {
    result = waitid(P_PID, pid, &status, WEXITED | WNOWAIT);
  } while (result < 0 && errno == EINTR);
  assert(result == 0 && status.si_pid == pid && status.si_status == exit_code);
  return pid;
}

int main(int argc, char **argv) {
  assert(argc == 2);
  const std::string_view scenario = argv[1];
  const bool game = scenario == "active_game";
  const bool deferred = scenario == "deferred_paused_app";
  proc::proc_t app;
  app.app_id = game || deferred ? 42 : scenario == "monitor_after_game_exit" ? -1 : 0;
  app.deferred = deferred;
  stream::session::running_sessions = deferred ? 0 : 1;

  const auto detached = completed_child(3);
  const auto waitable = completed_child(7);
  bp::child child {detached};
  child.detach();
  app.poll_background_app(deferred);

  // The detached reaper must not consume the exit status of an owned child.
  int status = 0;
  assert(waitpid(waitable, &status, WNOHANG) == waitable);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 7);
  assert(app.app_polls == (game ? 1 : 0));

  errno = 0;
  const auto waited = waitpid(detached, &status, WNOHANG);
  if (deferred) {
    assert(waited == detached && WIFEXITED(status) && WEXITSTATUS(status) == 3);
  } else {
    assert(waited == -1 && errno == ECHILD && "the monitor must collect the detached child");
  }
}
'''
        cases = ("monitor_without_app", "monitor_after_game_exit", "active_game", "deferred_paused_app")
        with tempfile.TemporaryDirectory(prefix="background-app-poll-") as directory:
            test = Path(directory) / "test.cpp"
            binary = Path(directory) / "test"
            test.write_text(program)
            subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-pthread",
                            "-I", str(root), str(test), "-lboost_process", "-o", str(binary)], check=True)
            for case in cases:
                with self.subTest(case=case):
                    result = subprocess.run([str(binary), case], capture_output=True, text=True, timeout=10)
                    self.assertEqual(result.returncode, 0, result.stderr)
