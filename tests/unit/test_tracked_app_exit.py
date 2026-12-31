"""Exercise the production app-exit poll with fake snapshots, time and cleanup."""

import os
import subprocess
import tempfile
import unittest
from pathlib import Path

from test_stream_disconnect_lifecycle import block


class TrackedAppExitTest(unittest.TestCase):
    def test_trackable_app_lifetime(self):
        root = Path(os.environ.get("TRACKED_APP_SOURCE", Path(__file__).resolve().parents[2]))
        source = (root / "src/process.cpp").read_text()
        poll = block(source, "int proc_t::running_locked()")
        # The fixture starts after the platform-specific deferred launch path.
        poll = poll[poll.index("    constexpr auto auto_detach_window ="):]
        poll = poll.replace("std::chrono::steady_clock::now()", "this->now")
        program = r'''
#include <atomic>
#include <cassert>
#include <chrono>
#include <string_view>
#include "src/steam_process_tracker.h"

using namespace std::chrono_literals;
using namespace std::string_view_literals;
namespace lifecycle = platf::steam::lifecycle;
struct logger_t { template<class T> logger_t &operator<<(const T &) { return *this; } };
#define BOOST_LOG(level) logger_t {}
int notices = 0;
const std::atomic_bool *exiting_flag;
bool exiting_at_notice = false;
namespace stream::session {
  void notify_tracked_game_exit() {
    ++notices;
    exiting_at_notice = exiting_flag->load();
  }
}
namespace platf { bool process_group_running(std::uintptr_t handle) { return handle != 0; } }
namespace util {
  template<class F> struct fail_guard {
    F cleanup;
    ~fail_guard() { cleanup(); }
  };
}

struct provider_t final : lifecycle::process_snapshot_provider {
  std::optional<lifecycle::process_snapshot> current;
  std::optional<lifecycle::process_snapshot> snapshot() override { return current; }
};

struct proc_t {
  int _app_id = 42;
  std::atomic_bool _tracked_app_exiting {false};
  std::shared_ptr<provider_t> provider = std::make_shared<provider_t>();
  lifecycle::tracker _steam_tracker {provider};
  std::chrono::steady_clock::time_point _app_launch_time = std::chrono::steady_clock::time_point {} + 1s;
  std::chrono::steady_clock::time_point _steam_tracking_deadline = _app_launch_time + 15s;
  std::chrono::steady_clock::time_point _steam_last_tracking_poll {}, _steam_reassociation_deadline {};
  std::chrono::steady_clock::time_point now = _app_launch_time;
  bool _steam_tracking_active = true, placebo = false;
  struct {
    std::string name = "Example", steam_id = "42", lutris_id;
    bool wait_all = false, auto_detach = true;
  } _app;
  struct {
    bool alive = false;
    bool running() const { return alive; }
    int native_exit_code() const { return 0; }
    explicit operator bool() const { return true; }
  } _process;
  struct {
    explicit operator bool() const { return true; }
    bool alive = false;
    std::uintptr_t native_handle() const { return alive ? 1 : 0; }
  } _process_group;
  int cleanups = 0, notices_at_cleanup = 0;
  bool exiting_at_cleanup = false;

  int running_locked() {
''' + poll + r'''
  void terminate(bool immediate, bool needs_refresh, bool skip_display_revert, bool gate_held) {
    assert(!immediate && needs_refresh && !skip_display_revert && gate_held);
    notices_at_cleanup = notices;
    exiting_at_cleanup = _tracked_app_exiting;
    ++cleanups;
    _app_id = -1;
    _steam_tracking_active = false;
    _steam_tracker.clear();
  }
};

int main(int argc, char **argv) {
  assert(argc == 2);
  const std::string_view scenario = argv[1];
  const auto installation = std::filesystem::temp_directory_path() / "tracked-game-example";
  proc_t app;
  exiting_flag = &app._tracked_app_exiting;
  app.provider->current = lifecycle::process_snapshot {};
  assert(app._steam_tracker.begin(installation));
  if (scenario == "association_timeout") {
    assert(app.running_locked() == 42 && !app.placebo);
    app.now += 30s;
    assert(app.running_locked() == 42 && app.placebo && app.cleanups == 0 && notices == 0);
    return 0;
  }
  app.provider->current->processes[20] = {
    20, 1, installation / "game", installation, {}, 100
  };
  assert(app.running_locked() == 42 && app._steam_tracker.has_ever_associated());
  app.now += 50ms;
  app.provider->current = lifecycle::process_snapshot {};
  assert(app.running_locked() == 42 && app._steam_tracker.has_ever_associated());
  const bool slow_handoff = scenario == "slow_launcher_handoff";
  const bool pending_deadline = scenario.starts_with("handoff_deadline_");
  const bool early_exit = scenario == "quick_exit" || scenario == "launcher_handoff" ||
                          slow_handoff || pending_deadline;
  app.now = app._app_launch_time + (pending_deadline ? 4500ms :
                                   early_exit ? 2s : scenario == "wait_all" ? 8s : 30s);
  if (scenario == "unavailable" || scenario == "incomplete") {
    if (scenario == "unavailable") app.provider->current.reset();
    else app.provider->current->complete = false;
    assert(app.running_locked() == 42 && app._steam_tracker.has_ever_associated());
    assert(app.cleanups == 0 && notices == 0);
    return 0;
  }
  if (early_exit) {
    assert(app.running_locked() == 42 && app.cleanups == 0 && notices == 0);
    if (slow_handoff) {
      app.now += 1s;
      assert(app.running_locked() == 42 && app.cleanups == 0 && notices == 0);
    }
    app.now += 200ms;
    if (pending_deadline) {
      app.now = app._app_launch_time + 5500ms;
      app.provider->current->complete = false;
      if (scenario == "handoff_deadline_positive") {
        app.provider->current->processes[21] = {
          21, 1, installation / "real-game", installation, {}, 200
        };
        assert(app.running_locked() == 42 && app._steam_tracker.tree().processes.contains(21));
        return 0;
      }
      assert(app.running_locked() == 42 && app.cleanups == 0 && notices == 0);
      app.now += 100ms;
      app.provider->current->complete = true;
      if (scenario == "handoff_deadline_successor") {
        app.provider->current->processes[21] = {
          21, 1, installation / "real-game", installation, {}, 200
        };
        assert(app.running_locked() == 42 && app._steam_tracker.tree().processes.contains(21));
        assert(app.cleanups == 0 && notices == 0);
        return 0;
      }
    } else if (scenario == "launcher_handoff" || slow_handoff) {
      app.provider->current->processes[21] = {
        21, 1, installation / "real-game", installation, {}, 200
      };
      assert(app.running_locked() == 42 && app.cleanups == 0 && notices == 0);
      app.now = app._app_launch_time + 30s;
      app.provider->current->processes.clear();
    } else {
      assert(app.running_locked() == 42 && app.cleanups == 0 && notices == 0);
      app.now = app._app_launch_time + 4900ms;
      assert(app.running_locked() == 42 && app.cleanups == 0 && notices == 0);
      app.now += 100ms;
    }
  }
  app._process.alive = scenario == "live_launcher";
  app._process_group.alive = scenario == "wait_all" || scenario == "live_launcher";
  if (scenario == "wait_all") {
    app._app.wait_all = true;
    assert(app.running_locked() == 42 && app.cleanups == 0 && notices == 0);
    app.now += 100ms;
    app.provider->current.reset();
    assert(app.running_locked() == 42 && app.cleanups == 0 && notices == 0);
    app._process_group.alive = false;
  }
  assert(app.running_locked() == 0 && "confirmed game exit must end the app on this poll");
  assert(!app.placebo && app.cleanups == 1 && app.notices_at_cleanup == 1 &&
         "notify the stream before the existing cleanup runs");
  assert(exiting_at_notice && app.exiting_at_cleanup && !app._tracked_app_exiting);
}
'''
        cases = ("after_launch_window", "quick_exit", "launcher_handoff", "slow_launcher_handoff",
                 "handoff_deadline_successor", "handoff_deadline_complete_empty", "handoff_deadline_positive",
                 "wait_all", "live_launcher", "unavailable", "incomplete", "association_timeout")
        with tempfile.TemporaryDirectory(prefix="tracked-app-exit-") as directory:
            test = Path(directory) / "test.cpp"
            binary = Path(directory) / "test"
            test.write_text(program)
            subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-pthread",
                            "-I", str(root), str(test), str(root / "src/steam_process_tracker.cpp"),
                            "-o", str(binary)], check=True)
            for case in cases:
                with self.subTest(case=case):
                    result = subprocess.run([str(binary), case], capture_output=True, text=True)
                    self.assertEqual(result.returncode, 0, result.stderr)
