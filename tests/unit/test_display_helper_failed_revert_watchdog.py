#!/usr/bin/env python3
"""Run the production watchdog start/stop and missed-REVERT replay on real threads.

The watchdog start, stop, idle check and replay are compiled from
display_helper_integration.cpp. Helper IPC, the lifecycle gate and host state
are stubs. The fake worker runs the idle check before replay and again after
replay on each requested tick so the tests control the ordering.

usage: test_display_helper_failed_revert_watchdog.py [repo] [--compiler c++]
       [--source-file display_helper_integration.cpp]
"""

import argparse
import pathlib
import subprocess
import tempfile


def function(source, signature):
    start = source.index(signature)
    brace = source.index("{", start + len(signature) - 1)
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


def section(source, start, end):
    begin = source.index(start)
    return source[begin:source.index(end, begin)]


PROGRAM = r'''
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>

#include "src/platform/windows/failed_revert_policy.h"

struct null_log_t {
  template<class T>
  null_log_t &operator<<(const T &) { return *this; }
};
#define BOOST_LOG(level) null_log_t {}

namespace nvhttp {
  std::mutex &stream_lifecycle_mutex() {
    static std::mutex mutex;
    return mutex;
  }
}

namespace rtsp_stream {
  std::atomic<bool> launch_pending = false;
  bool has_pending_launch_or_startup() { return launch_pending.load(); }
}

namespace stream::session {
  std::atomic_uint cleanup_reservations = 0;
  std::atomic<bool> managed_display = false;
  bool has_capture_runtime_owner();
  bool has_shared_runtime_owner() { return has_capture_runtime_owner() || managed_display; }
}

namespace platf::virtual_display_cleanup {
  std::atomic<bool> active = false;
  bool in_progress() { return active.load(); }
}

namespace proc {
  struct proc_t {
    std::atomic<int> app_id = 0;
    int current_app_id() { return app_id.load(); }
    std::uint64_t current_app_instance() { return current_app_id() > 0 ? 1 : 0; }
    bool is_launch_deferred() { return false; }
  } proc;
}

namespace display_helper_integration {
  struct RecoveryTicket {};
  static bool dispatch_revert(const display_helper::failed_revert_policy::request_t &, RecoveryTicket *,
                              std::unique_lock<std::mutex>);
  void start_watchdog();
  void stop_watchdog(bool force = false);
}

namespace {
  display_helper::failed_revert_policy::slot_t g_failed_revert;

  std::mutex execution_mutex;
  std::mutex &pending_apply_execution_mutex() { return execution_mutex; }
  std::atomic<bool> shutting_down = false;
  bool shutdown_requested() { return shutting_down.load(); }
  bool dd_feature_enabled() { return true; }
  std::atomic<bool> stream_active = false;
  std::atomic<bool> capture_active = false;
  bool stream_is_active_or_pending() { return stream_active.load(); }
  std::optional<std::uint64_t> active_session_generation() { return std::nullopt; }

@GLOBALS@

  bool reset_connection_and_clear_active_session_if_generation(const std::optional<std::uint64_t> &) {
    return true;
  }

@FINISH_STOP@

@IDLE@

@RETRY@

  // The test's worker: one retry cycle per requested tick.
  std::mutex tick_mutex;
  std::condition_variable_any tick_cv;
  int ticks_requested = 0;
  int ticks_done = 0;
  std::atomic<int> workers_started = 0;

  void watchdog_proc(std::stop_token stop) {
    ++workers_started;
    std::unique_lock lock(tick_mutex);
    while (tick_cv.wait(lock, stop, [] { return ticks_requested > ticks_done; })) {
      lock.unlock();
      if (!watchdog_should_stop(stop)) {
        retry_failed_revert_if_idle();
        (void) watchdog_should_stop(stop);
      }
      lock.lock();
      ++ticks_done;
      tick_cv.notify_all();
    }
  }
}

namespace display_helper_integration {
@START@

@STOP@
}

namespace {
  using namespace std::chrono_literals;
  using policy_request_t = display_helper::failed_revert_policy::request_t;

  int failures = 0;
  int reverts = 0;
  bool last_allow_disabled_recovery = false;
  // Runs on the worker after a replayed REVERT succeeds and before the worker
  // decides whether to stop.
  std::function<void()> after_replay;

  void check(bool condition, const char *name) {
    std::cout << (condition ? "PASS: " : "FAIL: ") << name << '\n';
    failures += condition ? 0 : 1;
  }

  bool tick() {
    std::unique_lock lock(tick_mutex);
    const int target = ++ticks_requested;
    tick_cv.notify_all();
    if (tick_cv.wait_for(lock, 5s, [&] { return ticks_done >= target; })) {
      return true;
    }
    --ticks_requested;
    return false;
  }

  bool watchdog_running() {
    std::lock_guard lock(g_watchdog_mutex);
    return g_watchdog_state == watchdog_state_e::running;
  }

  void reset() {
    display_helper_integration::stop_watchdog(true);
    g_failed_revert.clear();
    reverts = 0;
    last_allow_disabled_recovery = false;
    after_replay = nullptr;
    stream_active = false;
    capture_active = false;
    rtsp_stream::launch_pending = false;
    proc::proc.app_id = 0;
    std::lock_guard lock(tick_mutex);
    ticks_requested = ticks_done = 0;
    workers_started = 0;
  }

  policy_request_t missed_revert(bool allow_disabled_recovery) {
    policy_request_t request;
    request.allow_disabled_recovery = allow_disabled_recovery;
    return request;
  }

  // What revert() does when the helper is unreachable: remember the REVERT,
  // then start the watchdog once its locks are released.
  void miss_revert_on_another_thread(bool allow_disabled_recovery) {
    std::thread([&] {
      g_failed_revert.remember(missed_revert(allow_disabled_recovery));
      display_helper_integration::start_watchdog();
    }).join();
  }

  void revert_missed_while_the_worker_finishes_a_replay() {
    reset();
    g_failed_revert.remember(missed_revert(false));
    display_helper_integration::start_watchdog();
    after_replay = [] {
      miss_revert_on_another_thread(true);
    };
    const bool first_replayed = tick() && reverts == 1;
    const bool kept = watchdog_running() && g_failed_revert.pending();
    const bool second_replayed = tick() && reverts == 2 && last_allow_disabled_recovery;
    check(first_replayed && kept && second_replayed && !g_failed_revert.pending() && workers_started == 1,
          "a REVERT missed while the worker finishes a replay keeps the worker until it replays");
  }

  void revert_missed_after_the_worker_stopped_itself() {
    reset();
    g_failed_revert.remember(missed_revert(false));
    display_helper_integration::start_watchdog();
    const bool first_replayed = tick() && reverts == 1;
    const bool stopping = !watchdog_running();
    miss_revert_on_another_thread(true);
    const bool restarted = watchdog_running();
    // The tick also waits for the new worker thread to begin.
    const bool second_replayed = tick() && reverts == 2 && last_allow_disabled_recovery && workers_started == 2;
    check(first_replayed && stopping && restarted && second_replayed && !g_failed_revert.pending(),
          "a REVERT missed after the worker stopped itself starts a new worker that replays it");
  }

  void settings_revert_retires_the_idle_watchdog() {
    reset();
    miss_revert_on_another_thread(false);
    const bool waiting = watchdog_running() && g_failed_revert.pending();
    // A later settings save delivered REVERT before the worker claimed it.
    g_failed_revert.clear();
    const bool stopped = tick() && !watchdog_running();
    check(waiting && stopped && reverts == 0,
          "a delivered settings REVERT retires the idle watchdog without a replay");
  }

  void empty_retry_slot_keeps_the_watchdog_for_stream_or_app() {
    reset();
    stream_active = true;
    display_helper_integration::start_watchdog();
    const bool kept_for_stream = tick() && watchdog_running();
    stream_active = false;
    rtsp_stream::launch_pending = true;
    const bool kept_for_launch = tick() && watchdog_running();
    rtsp_stream::launch_pending = false;
    proc::proc.app_id = 5;
    const bool kept_for_app = tick() && watchdog_running();
    proc::proc.app_id = 0;
    const bool stopped = tick() && !watchdog_running();
    check(kept_for_stream && kept_for_launch && kept_for_app && stopped,
          "the empty retry slot keeps the watchdog while a stream, launch or paused app needs it");
  }

  void retained_monitor_keeps_watchdog_after_app_exit() {
    reset();
    stream::session::managed_display = true;
    proc::proc.app_id = 5;
    display_helper_integration::start_watchdog();
    const bool paused = tick() && watchdog_running();
    proc::proc.app_id = 0;
    const bool retained = tick() && watchdog_running();
    stream::session::managed_display = false;
    check(paused && retained && tick() && !watchdog_running(),
          "a retained monitor keeps the watchdog until ownership drains");
  }

  void retry_waits_for_idle_and_does_not_race_display_operations() {
    reset();
    miss_revert_on_another_thread(true);
    {
      std::lock_guard lifecycle(nvhttp::stream_lifecycle_mutex());
      check(tick() && g_failed_revert.pending() && reverts == 0, "worker never waits behind launch");
    }
    capture_active = true;
    check(tick() && g_failed_revert.pending() && reverts == 0, "unfinished capture blocks replay");
    capture_active = false;
    stream::session::cleanup_reservations = 1;
    check(tick() && g_failed_revert.pending() && reverts == 0, "launch reservation blocks replay");
    stream::session::cleanup_reservations = 0;
    platf::virtual_display_cleanup::active = true;
    check(tick() && g_failed_revert.pending() && reverts == 0, "virtual display cleanup blocks replay");
    platf::virtual_display_cleanup::active = false;
    {
      std::lock_guard execution(execution_mutex);
      check(tick() && g_failed_revert.pending() && reverts == 0, "worker never waits behind APPLY or REVERT");
      g_failed_revert.clear();  // Successful replacement while the execution gate is held.
    }
    check(tick() && !watchdog_running() && reverts == 0, "successful replacement prevents stale replay");
  }

  void forced_stop_abandons_a_missed_revert() {
    reset();
    miss_revert_on_another_thread(true);
    display_helper_integration::stop_watchdog(true);
    check(!watchdog_running() && !g_failed_revert.pending(), "terminal stop cancels pending retry");
    g_failed_revert.remember(missed_revert(false));
    display_helper_integration::stop_watchdog(true);
    check(!g_failed_revert.pending(), "forced stop cancels a miss before the worker starts");
    shutting_down = true;
    display_helper_integration::start_watchdog();
    check(!watchdog_running(), "a late starter cannot revive the worker during shutdown");
    shutting_down = false;
  }

  void stream_end_keeps_the_watchdog_for_a_missed_revert() {
    reset();
    display_helper_integration::start_watchdog();
    g_failed_revert.remember(missed_revert(false));
    display_helper_integration::stop_watchdog();
    const bool kept = watchdog_running();
    g_failed_revert.clear();
    display_helper_integration::stop_watchdog();
    const bool stopped = !watchdog_running();
    check(kept && stopped, "the end-of-stream stop keeps the worker only while a missed REVERT waits");
  }
}

bool stream::session::has_capture_runtime_owner() {
  if (!g_failed_revert.pending()) {
    if (const auto hook = std::exchange(after_replay, nullptr)) {
      hook();
    }
  }
  return stream_active || capture_active || rtsp_stream::has_pending_launch_or_startup();
}

bool display_helper_integration::dispatch_revert(
  const policy_request_t &request,
  RecoveryTicket *,
  std::unique_lock<std::mutex> execution_lock
) {
  if (!execution_lock.owns_lock() || !g_failed_revert.pending()) std::abort();
  ++reverts;
  last_allow_disabled_recovery = request.allow_disabled_recovery;
  g_failed_revert.clear();
  return true;
}

int main() {
  revert_missed_while_the_worker_finishes_a_replay();
  revert_missed_after_the_worker_stopped_itself();
  settings_revert_retires_the_idle_watchdog();
  empty_retry_slot_keeps_the_watchdog_for_stream_or_app();
  retained_monitor_keeps_watchdog_after_app_exit();
  stream_end_keeps_the_watchdog_for_a_missed_revert();
  retry_waits_for_idle_and_does_not_race_display_operations();
  forced_stop_abandons_a_missed_revert();
  display_helper_integration::stop_watchdog(true);
  std::cout << "Failed REVERT watchdog failures=" << failures << '\n';
  return failures == 0 ? 0 : 1;
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("repository", nargs="?", type=pathlib.Path,
                        default=pathlib.Path(__file__).resolve().parents[2])
    parser.add_argument("--compiler", default="g++")
    parser.add_argument("--source-file", type=pathlib.Path)
    args = parser.parse_args()
    path = args.source_file or args.repository / "src/platform/windows/display_helper_integration.cpp"
    source = path.read_text()

    globals_block = section(source, "  enum class watchdog_state_e {",
                            "  static std::chrono::steady_clock::time_point g_last_vd_reenable")
    stop = function(source, "  void stop_watchdog(bool force) {")
    program = (PROGRAM
               .replace("@GLOBALS@", globals_block)
               .replace("@FINISH_STOP@", function(
                   source, "  static void finish_watchdog_stop_locked(const std::optional<std::uint64_t> &expected_generation) {"))
               .replace("@IDLE@", function(source, "  static bool watchdog_should_stop(std::stop_token st) {"))
               .replace("@RETRY@", function(source, "  static void retry_failed_revert_if_idle() {"))
               .replace("@START@", function(source, "  void start_watchdog() {"))
               .replace("@STOP@", stop))

    with tempfile.TemporaryDirectory(prefix="failed-revert-watchdog-") as temporary:
        directory = pathlib.Path(temporary)
        cpp = directory / "test.cpp"
        binary = directory / "failed-revert-watchdog"
        cpp.write_text(program)
        subprocess.run(
            [args.compiler, "-std=c++20", "-pthread", "-Wall", "-Wextra", "-Werror",
             "-Wno-unused-function", "-I", str(args.repository), str(cpp), "-o", str(binary)],
            check=True, timeout=120,
        )
        subprocess.run([str(binary)], check=True, timeout=30)


if __name__ == "__main__":
    main()
