"""Exercise display helper APPLY replies with a fake desktop and fake overlapped I/O."""

import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
LEGACY = (ROOT / "tools/display_settings_helper.cpp").read_text(encoding="utf-8")
PIPES = (ROOT / "src/platform/windows/ipc/pipes.cpp").read_text(encoding="utf-8")


def section(source, start, end):
    first = source.index(start)
    return source[first:source.index(end, first)]


def legacy_program():
    # Retain the real command/reply handler, the post-mutation path and its
    # adjuncts. Replace JSON, controller, clock and desktop notifications.
    worker = ""
    field = ""
    if "class ShellRefreshWorker" in LEGACY:
        worker = section(LEGACY, "  class ShellRefreshWorker", "  // Simple framed protocol")
        field = "ShellRefreshWorker shell_refresh;"
    apply = section(LEGACY, "  bool handle_apply(", "  void handle_revert(")
    signature = apply[:apply.index("{") + 1]
    apply = signature + """
      (void) payload;
      const auto cfg = *state.last_cfg;
      const auto apply_deadline = TestClock::now() + 5s;
      const bool sunshine_topology = false;
      const bool wa_hdr_toggle = true;
      const std::optional<std::string> requested_virtual_layout = "exclusive";
      std::vector<std::pair<std::string, display_device::Point>> monitor_position_overrides;
      std::vector<std::pair<std::string, std::pair<unsigned int, unsigned int>>> refresh_rate_overrides;
      if (true) {
    """ + apply[apply.index("      if (!state.controller.apply(cfg, sunshine_topology))"):]
    adjuncts = section(LEGACY, "    bool run_initial_apply_adjuncts(", "\n  };")
    reapply_start = re.search(r"^    (?:bool|void) best_effort_apply_last_cfg\(\) \{", LEGACY, re.MULTILINE)
    reapply = section(LEGACY, reapply_start.group(), "    bool verify_last_configuration_sticky")
    handler = section(LEGACY, "  void handle_frame(", "  void attempt_revert_after_disconnect(")
    program = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <latch>
#include <optional>
#include <sstream>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
#define BOOST_LOG(level) std::ostringstream()
namespace display_device {
  struct Point { int m_x, m_y; };
  struct DisplaySettingsSnapshot {};
  struct Configuration { std::string m_device_id; };
}
struct TestClock : std::chrono::steady_clock {
  static inline thread_local time_point current {};
  static time_point now() { return current; }
};

thread_local bool command_thread = false;
int apply_attempts = 0;
bool is_retry = false;
bool stable = true;
bool hdr_restored = false;
std::atomic<int> reply {-1};
std::vector<int> refresh_replies;
std::vector<int> refresh_topologies;
std::atomic<int> topology {1};
std::latch first_refresh {1};
std::latch release_refresh {1};
bool block_first_refresh = false;

void refresh_shell_after_display_change() {
  if (command_thread) {
    // Consume the budget only on the retry for the retry test.
    if (stable && (!is_retry || apply_attempts == 2)) TestClock::current += 6s;
    return;
  }
  refresh_replies.push_back(reply.load());
  refresh_topologies.push_back(topology.load());
  if (block_first_refresh && refresh_topologies.size() == 1) {
    first_refresh.count_down();
    release_refresh.wait();
  }
}

struct Controller {
  bool apply(const display_device::Configuration &, bool = false) { ++apply_attempts; return true; }
  bool blank_hdr_states(std::chrono::milliseconds, auto) { hdr_restored = true; return true; }
  bool can_reposition_device(const std::string &) { return true; }
  struct Resolution { unsigned m_width, m_height; };
  std::optional<Resolution> get_display_resolution(const std::string &) { return {}; }
  bool set_display_origin(const std::string &, display_device::Point) { return true; }
  bool set_device_refresh_rate(const std::string &, unsigned, unsigned) { return true; }
};
''' + worker + '''
struct ServiceState {
  ''' + field + r'''
  Controller controller;
  std::optional<display_device::Configuration> last_cfg {{"virtual"}};
  std::atomic<bool> retry_apply_on_topology {true};
  static constexpr auto kVerificationSettleDelay = 50ms;
  auto effective_last_cfg() { return last_cfg; }
  uint64_t current_connection_epoch() { return 1; }
  bool is_connection_epoch_current(uint64_t epoch) { return epoch == 1; }
  bool read_stable_snapshot(display_device::DisplaySettingsSnapshot &, auto, auto, auto) { return true; }
  bool wait_with_stop(std::stop_token, auto) { return true; }
  bool verify_last_configuration_sticky(std::chrono::milliseconds delay) {
    assert(hdr_restored);
    TestClock::current += delay;
    return stable && (!is_retry || apply_attempts == 2);
  }
''' + adjuncts + reapply + r'''
};

namespace platf::dxgi { struct AsyncNamedPipe {}; }
enum class MsgType { Apply, ApplyResult, Revert, Stop };
void send_framed_content(platf::dxgi::AsyncNamedPipe &, MsgType type, std::span<const uint8_t> payload) {
  assert(type == MsgType::ApplyResult);
  reply.store(payload.front());
}
void handle_revert(ServiceState &, std::atomic<bool> &, std::span<const uint8_t>) {}
void handle_misc(ServiceState &, platf::dxgi::AsyncNamedPipe &, MsgType, std::span<const uint8_t>, uint64_t) {}
''' + apply + handler + r'''
int main(int argc, char **argv) {
  assert(argc == 2);
  const std::string_view scenario = argv[1];
#ifdef HAS_WORKER
  if (scenario == "restore") {
    block_first_refresh = true;
    {
      ShellRefreshWorker worker;
      worker.request();
      first_refresh.wait();
      topology.store(2);
      worker.request();
      worker.request();
      release_refresh.count_down();
    }
    assert((refresh_topologies == std::vector<int> {1, 2}));
    return 0;
  }
#endif
  command_thread = true;
  is_retry = scenario == "retry";
  stable = scenario != "unstable";
  {
    ServiceState state;
    platf::dxgi::AsyncNamedPipe pipe;
    std::atomic<bool> running {true};
    handle_frame(state, pipe, MsgType::Apply, {}, running, 1);
    assert(reply == (stable ? 1 : 0));
    assert(hdr_restored);
    assert(apply_attempts == (scenario == "initial" ? 1 : 2));
    assert(TestClock::now() < TestClock::time_point {} + 5s);
  }
  assert(refresh_replies == std::vector<int> {stable ? 1 : 0});
}
'''
    if worker:
        program = "#define HAS_WORKER\n" + program
    return program.replace("std::chrono::steady_clock::", "TestClock::")


def pipe_program():
    pending = section(PIPES, "  PipeResult WinPipe::handle_pending_receive_operation(", "  void WinPipe::disconnect(")
    framing = section(PIPES, "  bool FramedPipe::try_decode_one_frame(", "  PipeResult FramedPipe::receive_latest(")
    return r'''
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <sstream>
#include <span>
#include <string_view>
#include <vector>

namespace platf::dxgi {
#define BOOST_LOG(level) std::ostringstream()
using DWORD = unsigned long;
constexpr bool FALSE = false, TRUE = true;
constexpr DWORD WAIT_OBJECT_0 = 0, WAIT_TIMEOUT = 258, ERROR_OPERATION_ABORTED = 995,
                ERROR_BROKEN_PIPE = 109, ERROR_PIPE_NOT_CONNECTED = 233, ERROR_NO_DATA = 232;
enum class PipeResult { Success, Timeout, Disconnected, BrokenPipe, Error };

DWORD completion_error = 0;
DWORD wait_result = WAIT_TIMEOUT;
int cancellations = 0;
int completions = 0;
constexpr std::array<uint8_t, 14> wire {10, 0, 0, 0, 6, 1, 42, 0, 0, 0, 0, 0, 0, 0};
struct io_context {
  std::span<uint8_t> dst;
  auto event() { return this; }
  auto get() { return this; }
};
DWORD WaitForSingleObject(io_context *, int) { return wait_result; }
bool CancelIoEx(int *, io_context *) {
  ++cancellations;
  return completion_error == ERROR_OPERATION_ABORTED;
}
DWORD GetLastError() { return completion_error; }
bool GetOverlappedResult(int *, io_context *ctx, DWORD *count, bool wait) {
  ++completions;
  assert(wait == (wait_result == WAIT_TIMEOUT));
  if (completion_error != 0) return false;
  std::ranges::copy(wire, ctx->dst.begin());
  *count = wire.size();
  return true;
}
struct WinPipe {
  std::atomic<bool> _connected {true};
  struct { int *get() { return nullptr; } } _pipe;
  PipeResult handle_pending_receive_operation(io_context &, int, std::span<uint8_t>, size_t &);
  PipeResult receive(std::span<uint8_t> dst, size_t &count, int timeout) {
    io_context ctx {dst};
    count = 0;
    return handle_pending_receive_operation(ctx, timeout, dst, count);
  }
};
struct FramedPipe {
  WinPipe *_inner;
  std::vector<uint8_t> _rxbuf;
  bool try_decode_one_frame(std::span<uint8_t>, size_t &);
  PipeResult receive(std::span<uint8_t>, size_t &, int);
};
''' + pending + framing + r'''
}

int main(int argc, char **argv) {
  using namespace platf::dxgi;
  assert(argc == 2);
  const std::string_view scenario = argv[1];
  if (scenario == "signaled") wait_result = WAIT_OBJECT_0;
  if (scenario == "cancelled") completion_error = ERROR_OPERATION_ABORTED;
  if (scenario == "broken") completion_error = ERROR_BROKEN_PIPE;
  WinPipe pipe;
  FramedPipe framed {&pipe, {}};
  std::array<uint8_t, 32> received {};
  size_t count = 0;
  const auto result = framed.receive(received, count, 100);
  assert(completions == 1);
  assert(cancellations == (wait_result == WAIT_TIMEOUT ? 1 : 0));
  if (scenario == "cancelled") {
    assert(result == PipeResult::Timeout && count == 0 && pipe._connected);
  } else if (scenario == "broken") {
    assert(result == PipeResult::BrokenPipe && count == 0 && !pipe._connected);
  } else {
    assert(result == PipeResult::Success && count == 10);
    assert(std::ranges::equal(std::span(received).first(count), std::span(wire).subspan(4)));
  }
}
'''


def restore_program():
    # Exercise the real restore poller and event callback. The fake event pump
    # delivers WM_DISPLAYCHANGE while stop() would be joining its window thread.
    worker = section(LEGACY, "  class ShellRefreshWorker", "  // Simple framed protocol")
    pending_exit = ""
    idle = ""
    if "void poll_restore_exit()" in LEGACY:
        pending_exit = section(LEGACY, "    struct RestoreExit {", "    std::mutex recovery_status_mutex")
        idle = "while (!shell_refresh.idle()) std::this_thread::yield();"
    completion = "    bool confirm_restore_attempt(" if "bool confirm_restore_attempt(" in LEGACY else "    void defer_restore_exit("
    exit_methods = section(LEGACY, completion if pending_exit else "    bool should_exit_after_restore(",
                           "    static void restore_poll_proc(")
    begin_connection = section(LEGACY, "    uint64_t begin_connection_epoch(", "    uint64_t current_connection_epoch(")
    if not pending_exit:
        exit_methods += "    void poll_restore_exit() {}\n"
    poller = section(LEGACY, "    static void restore_poll_proc(", "    void on_topology_changed(")
    if "struct RestoreAttempt" in LEGACY:
        capture_attempt = section(LEGACY, "    struct RestoreAttempt", "    void clear_restore_origin(")
    else:
        capture_attempt = "uint64_t current_recovery_ticket() { return recovery_status.ticket(); }"

    backoff = section(LEGACY, "    bool await_restore_backoff(", "    // Move the current session snapshot")
    sleep = "std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));"
    assert backoff.count(sleep) == 1
    backoff = backoff.replace(sleep, "sleep_restore_backoff(std::chrono::milliseconds(sleep_ms));")
    cancel = section(LEGACY, "    void request_restore_cancel(", "    bool begin_restore_stage_reconciliation(")
    stop = section(LEGACY, "    void stop_restore_polling(", "    void clear_disconnect_settlement(")
    disarm = section(LEGACY, "    void disarm_restore_requests(", "    uint64_t begin_connection_epoch(")
    ensure_polling = section(LEGACY, "    void ensure_restore_polling(", "    void stop_restore_polling(")
    # Keep ownership acquisition and event routing real. Replace only the
    # actual launch with a recorder so the publication interleaving is fixed.
    launch = "restore_poll_thread = std::jthread(&ServiceState::restore_poll_proc, this);"
    assert ensure_polling.count(launch) == 1
    ensure_polling = ensure_polling.replace(launch, "start_restore_poller();")
    clear_settlement = section(LEGACY, "    void clear_disconnect_settlement(", "    bool begin_disconnect_settlement(")
    revert = section(LEGACY, "  void handle_revert(", "  void handle_misc(")
    disconnect = section(LEGACY, "  void attempt_revert_after_disconnect(", "  void process_incoming_frame(")
    reset = section(LEGACY, "if (type == MsgType::Reset) {", "    } else if (type == MsgType::Disarm) {")
    reset = reset.split("\n", 1)[1]
    policy_source = (ROOT / "src/platform/windows/display_helper_request_policy.cpp").read_text(encoding="utf-8")
    admission = section(policy_source, "  bool virtual_display_mutation_allowed(",
                        "  std::vector<std::vector<std::string>> merge_extended_topology(")
    return r'''
#include "src/platform/windows/legacy_restore_event_policy.h"
#include "src/platform/windows/recovery_status.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <functional>
#include <latch>
#include <optional>
#include <sstream>
#include <span>
#include <string_view>
#include <thread>

using namespace std::chrono_literals;
using display_helper::recovery_status::status;
#define BOOST_LOG(level) std::ostringstream()

bool block_refresh = false;
std::latch refresh_started {1};
std::latch release_refresh {1};

void refresh_shell_after_display_change() {
  refresh_started.count_down();
  if (block_refresh) release_refresh.wait();
}

std::function<void()> during_restore_cleanup;
void delete_restore_scheduled_task() {
  if (during_restore_cleanup) during_restore_cleanup();
}

// Report where the REVERT thread stops so the old cleanup can proceed
// without a timed wait or a scheduling assumption.
struct RestoreMutex {
  std::mutex mutex;
  std::function<void()> on_contention;
  void lock() {
    if (mutex.try_lock()) return;
    if (on_contention) on_contention();
    mutex.lock();
  }
  void unlock() { mutex.unlock(); }
};

struct RestoreEvent {
  std::condition_variable_any cv;
  std::function<void()> on_wait;
  std::atomic<unsigned> notifications {0};
  void wait(std::unique_lock<RestoreMutex> &lock, auto ready) {
    if (!ready() && on_wait) on_wait();
    cv.wait(lock, ready);
  }
  void notify_all() {
    ++notifications;
    cv.notify_all();
  }
};

struct EventPump {
  std::function<void(const char *)> callback;
  std::function<void()> before_stop;
  bool deliver_on_stop = false;
  void start(std::function<void(const char *)> cb) { callback = std::move(cb); }
  void stop() {
    if (before_stop) before_stop();
    if (deliver_on_stop && callback) callback("wm_displaychange");
    callback = {};
  }
};

''' + admission + worker + r'''
struct ServiceState {
  enum class RestoreWindow { Primary, Event };
  static constexpr auto kRestoreWindowEvent = 30s;

  ShellRefreshWorker shell_refresh;
  EventPump event_pump;
  std::atomic<bool> running {true};
  std::atomic<bool> *running_flag = &running;
  std::atomic<bool> event_pump_running {true}, restore_poll_active {true}, restore_requested {true},
                    restore_stage_running {false}, retry_revert_on_topology {true}, exit_after_revert {true},
                    direct_revert_bypass_grace {true}, retry_apply_on_topology {false},
                    disconnect_settlement_pending {false}, restore_attempted_unconfirmed {true},
                    prefer_golden_if_current_missing {true};
  std::atomic<uint64_t> restore_cancel_generation {1}, restore_origin_epoch {1};
  std::atomic<bool> restore_on_disconnect {true}, always_restore_from_golden {false};
  std::optional<int> last_cfg {60};
  std::atomic<long long> last_apply_ms {0};
  std::atomic<long long> restore_active_until_ms {0}, last_restore_event_ms {0},
                         recovery_status_failed_at_ms {0}, disconnect_settlement_deadline_ms {0},
                         deferred_physical_return_ready_ms {0};
  std::atomic<RestoreWindow> restore_active_window {RestoreWindow::Primary};
  RestoreMutex restore_event_mutex;
  RestoreEvent restore_event_cv;
  std::mutex recovery_status_mutex, disconnect_settlement_mutex;
  uint64_t disconnect_settlement_origin_epoch = 0;
  std::jthread restore_poll_thread;
  display_helper::recovery_status::policy recovery_status;
  display_helper::legacy_restore_event_policy::deferred_physical_return_t deferred_physical_return;
  std::filesystem::path session_current_path {"."}, session_previous_path, golden_path;
  std::atomic<uint64_t> epoch {1}, next_connection_epoch {2};
  std::atomic<uint64_t> &active_connection_epoch = epoch;
  bool retry = false;
  bool fail = false;
  int restore_attempts = 0;
  int replacement_pollers = 0;
  int observed_events = 0;
  int snapshot_applications = 0;
  int desktop_mode = 144;
  std::function<void()> before_publication, after_status_invalidation, on_timeout, after_wait;
  std::atomic<bool> command_worker_stop {false};
  bool restore_event_flag = false;
  struct Controller { bool reset_persistence() { return true; } } controller;
  std::optional<uint64_t> expected_status_epoch;
  std::function<void()> on_backoff_sleep;
  std::atomic<long long> restore_next_allowed_ms {0};
  static inline long long now_ms = 3000;
  std::function<void()> before_restore_success;
  std::function<void()> after_origin_reset;
  std::function<void()> after_cancel_post_apply;
  std::function<void()> after_arm_restore;

  uint64_t current_connection_epoch() const { return epoch; }
  bool is_connection_epoch_current(uint64_t wanted) const { return epoch == wanted; }
  static long long steady_now_ms() { return now_ms; }
  void notify_recovery_status_locked() { ++observed_events; }
  void publish_recovery_status(status value, uint64_t ticket, uint64_t generation, uint64_t origin) {
    if (before_publication) before_publication();
    std::lock_guard lock(recovery_status_mutex);
    const bool published = recovery_status.publish(value, ticket, generation, origin);
    if (expected_status_epoch) {
      assert(origin == *expected_status_epoch);
    } else if (before_publication) {
      assert(!published); // The superseding request invalidated the old ticket.
    } else if (after_cancel_post_apply) {
      assert(ticket == 7 && origin == 1);
    } else {
      assert(published);
    }
    if (value == status::failed) recovery_status_failed_at_ms = 1;
  }
  void clear_restore_origin() {
    restore_origin_epoch = 0;
    if (after_origin_reset) after_origin_reset();
    prefer_golden_if_current_missing = true;
    restore_attempted_unconfirmed = false;
  }
  void stop_and_join(std::jthread &thread, const char *) {
    if (thread.joinable()) {
      thread.request_stop();
      thread.join();
    }
  }
  void reset_restore_backoff() { restore_next_allowed_ms = 0; }
  void reset_pending_golden_session_fallbacks() {}
  void cancel_delayed_reapply() {}
  void cancel_post_apply_tasks() {
    if (after_cancel_post_apply) after_cancel_post_apply();
  }
  void sleep_restore_backoff(std::chrono::milliseconds delay) {
    if (on_backoff_sleep) {
      auto callback = std::move(on_backoff_sleep);
      on_backoff_sleep = {};
      callback();
    }
    now_ms += delay.count();
  }
  void begin_restore_stage_reconciliation(uint64_t) {}
  bool finish_restore_stage_reconciliation(uint64_t, bool) { return false; }
  bool try_restore_once_if_valid(std::stop_token st, uint64_t generation) {
    return try_restore_once_if_valid(st, generation, always_restore_from_golden, prefer_golden_if_current_missing);
  }
  enum class RestoredSnapshot { Golden, Session, CurrentSession };
  struct GoldenRetry {
    std::optional<int> verified;
    struct Fallback { uint64_t generation, epoch; };
    std::optional<Fallback> fallback;
  };
  std::mutex golden_snapshot_mutex;
  bool golden_target_matches(int, bool) { return true; }
  void commit_restored_snapshot(RestoredSnapshot) {}
  bool try_restore_once_if_valid(std::stop_token st, uint64_t generation, bool golden_first, bool prefer_golden,
                                 RestoredSnapshot &snapshot, GoldenRetry &retry) {
    snapshot = golden_first ? RestoredSnapshot::Golden : RestoredSnapshot::Session;
    if (golden_first) retry.verified = 1;
    return try_restore_once_if_valid(st, generation, golden_first, prefer_golden);
  }
  bool try_restore_once_if_valid(std::stop_token, uint64_t, bool golden_first, bool prefer_golden) {
    ++restore_attempts;
    if (fail || (retry && restore_attempts == 1)) return false;
    if (before_restore_success) {
      auto callback = std::move(before_restore_success);
      before_restore_success = {};
      callback();
    }
    apply_snapshot();
    desktop_mode = golden_first ? 120 : (prefer_golden ? 60 : 90);
    return true;
  }
  bool wait_for_restore_event(std::stop_token, std::chrono::milliseconds) {
    const bool triggered = !fail;
    if (after_wait) {
      auto callback = std::move(after_wait);
      after_wait = {};
      callback();
    }
    return triggered;
  }
  bool reconcile_deferred_physical_return(uint64_t) { return false; }
  bool deferred_physical_return_waiting_for_quiet_period() { return false; }
  void register_restore_failure() {
    if (on_backoff_sleep) restore_next_allowed_ms = now_ms + 200;
  }
  void register_unresolved_golden_restore_request(const char *) { if (on_timeout) on_timeout(); }
  void signal_restore_event(const char *, RestoreWindow = RestoreWindow::Event, bool = false) {}
  void apply_snapshot() {
    ++snapshot_applications;
    desktop_mode = 60;  // The persisted snapshot is available without a prior APPLY.
  }
  void start_restore_poller() {
    ++replacement_pollers;
    apply_snapshot();  // Model what a replacement poller would do to the desktop.
  }
  bool preserve_pending_disconnect_settlement(uint64_t) { return false; }
  bool begin_disconnect_settlement(uint64_t) { assert(false); return false; }
  void arm_reconnect_exit_grace(const char *) {}
  void arm_restore_grace(std::chrono::milliseconds, const char *) {
    if (after_arm_restore) after_arm_restore();
  }
  void reset_golden_restore_request_tracking() {}
  void supersede_recovery_status() {
    {
      std::lock_guard lock(recovery_status_mutex);
      recovery_status.supersede();
    }
    if (after_status_invalidation) after_status_invalidation();
  }

''' + pending_exit + begin_connection + capture_attempt + exit_methods + backoff + cancel + ensure_polling + stop + clear_settlement + disarm + poller + r'''
  void drain_refresh() {
    release_refresh.count_down();
    ''' + idle + r'''
  }
};

constexpr auto kApplyDisconnectGrace = 5s;
struct RevertOptions {
  uint64_t restore_ticket = 8;
  bool prefer_golden_if_current_missing = false;
  std::optional<bool> always_restore_from_golden {true};
};
RevertOptions parse_revert_payload(std::span<const uint8_t> payload) {
  if (payload.empty()) return {};
  return {
    .restore_ticket = 8,
    .prefer_golden_if_current_missing = payload[0] != 2,
    .always_restore_from_golden = payload[0] == 1,
  };
}
''' + disconnect + revert + r'''
void reset_persistence(ServiceState &state) {
''' + reset + r'''
}

int main(int argc, char **argv) {
  assert(argc == 2);
  const std::string_view scenario = argv[1];
  const bool timeout = scenario.starts_with("timeout-");
  block_refresh = !scenario.starts_with("event") && scenario != "failed" && !timeout;
  ServiceState state;
  state.retry = scenario.ends_with("retry") || scenario == "event-new-epoch";
  state.fail = scenario == "failed" || timeout;
  if (state.fail) state.restore_active_until_ms = -1;
  if (scenario == "event-new-epoch") state.epoch = 2;
  if (scenario == "boot") {
    state.epoch = 0;
    state.restore_origin_epoch = 0;
  }
  state.recovery_status.begin(7, 1, state.restore_origin_epoch);
  // Install the real callback while the already-running poller still owns recovery.
  state.event_pump_running = false;
  state.ensure_restore_polling();
  state.event_pump.deliver_on_stop = scenario.starts_with("event") || scenario == "cancel-teardown";
  if (scenario == "cancel-teardown") {
    state.disarm_restore_requests();
    assert(state.replacement_pollers == 0 && !state.restore_requested);
    return 0;
  }

  if (timeout) {
    const bool before = scenario == "timeout-before";
    const auto reissue = [&] {
      state.fail = false;
      handle_revert(state, state.running, {});
      assert(state.recovery_status.ticket() == 8 && state.recovery_status.value() == status::active);
    };
    if (before) state.after_wait = reissue;
    if (scenario == "timeout-during") {
      state.before_publication = [] {};  // Old failure must not replace ticket 8.
      state.on_timeout = reissue;
    }
    ServiceState::restore_poll_proc({}, &state);
    if (!before) {
      if (scenario == "timeout-after") {
        assert(state.recovery_status.value() == status::failed);
        reissue();
      }
      assert(state.restore_requested && state.restore_origin_epoch == 1);
      assert(state.restore_poll_active && state.replacement_pollers == 1);
      state.before_publication = {};
      ServiceState::restore_poll_proc({}, &state);  // Run the recorded replacement.
    }
    assert(!state.restore_requested && !state.restore_poll_active);
    assert(state.recovery_status.ticket() == 8 && state.recovery_status.value() == status::restored);
    return 0;
  }

  if (scenario.starts_with("empty-")) {
    // APPLY returned despite a failed baseline capture. Its broadcast is
    // still in progress when REVERT finds no usable snapshot files.
    state.session_current_path.clear();
    state.shell_refresh.request();
    refresh_started.wait();
    ServiceState::restore_poll_proc({}, &state);
    state.poll_restore_exit();
    assert(state.running && !state.restore_requested && !state.restore_poll_active);
    assert(state.recovery_status.value() == status::unknown && state.restore_attempts == 0);
    if (scenario == "empty-relaunch") {
      assert(supersede_restore_for_virtual_display(
        [&] { if (state.running) state.disarm_restore_requests(); },
        [&] { return state.restore_cancel_generation == 1; }));
    }
    if (scenario == "empty-reconnect") assert(state.begin_connection_epoch() == 2);
    state.drain_refresh();
    state.poll_restore_exit();
    assert(state.running == (scenario != "empty-exit"));
    return 0;
  }

  if (scenario == "disconnect-unconfirmed") {
    state.restore_poll_active = false;
    state.restore_requested = false;
    state.exit_after_revert = false;
    state.direct_revert_bypass_grace = false;
    attempt_revert_after_disconnect(state, state.running, state.epoch);
    assert(state.replacement_pollers == 1 && state.snapshot_applications == 1);
    return 0;
  }

  if (scenario.starts_with("cleanup-")) {
    std::latch cleanup_started {1};
    std::latch finish_cleanup {1};
    std::latch revert_waiting {1};
    const bool configured = scenario.starts_with("cleanup-configured-");
    if (configured) {
      state.expected_status_epoch = 1;
    } else {
      state.last_cfg.reset();
    }
    state.restore_event_cv.on_wait = [&] { revert_waiting.count_down(); };
    during_restore_cleanup = [&] {
      cleanup_started.count_down();
      finish_cleanup.wait();
    };

    std::jthread poller([&] { ServiceState::restore_poll_proc({}, &state); });
    cleanup_started.wait();
    ++state.epoch;
    std::jthread revert_worker([&] { handle_revert(state, state.running, {}); });
    revert_waiting.wait();
    const auto before = state.restore_event_cv.notifications.load();
    attempt_revert_after_disconnect(state, state.running, state.epoch);
    assert(state.restore_requested == configured);
    finish_cleanup.count_down();
    poller.join();
    // The retiring poller must notify on its own. A spurious wake is not a fix.
    assert(state.restore_event_cv.notifications.load() > before);
    revert_worker.join();
    state.drain_refresh();
    assert(state.replacement_pollers == 1 && state.restore_poll_active);
    return 0;
  }

  if (scenario.starts_with("reissue-")) {
    if (!state.retry) state.restore_next_allowed_ms = state.now_ms + 200;
    state.on_backoff_sleep = [&] {
      attempt_revert_after_disconnect(state, state.running, state.epoch);
      ++state.epoch;
      handle_revert(state, state.running, {});
      assert(state.recovery_status.value() == status::active && state.recovery_status.ticket() == 8);
    };
    const bool later_connection = scenario.starts_with("reissue-live");
    if (later_connection) state.before_restore_success = [&] { ++state.epoch; };
    ServiceState::restore_poll_proc({}, &state);
    assert(state.snapshot_applications == 1 && state.replacement_pollers == 0);
    assert(!state.restore_requested && state.recovery_status.ticket() == 8);
    assert(state.recovery_status.epoch() == 2 && state.recovery_status.value() == status::restored);
    state.drain_refresh();
    state.poll_restore_exit();
    assert(state.running == later_connection);
    return 0;
  }

  if (scenario.starts_with("inflight-")) {
    const uint8_t options = scenario.starts_with("inflight-golden") ? 1 :
                            scenario.starts_with("inflight-fallback") ? 2 : 0;
    const bool later_connection = scenario.starts_with("inflight-live");
    state.before_restore_success = [&] {
      attempt_revert_after_disconnect(state, state.running, 1);
      assert(state.begin_connection_epoch() == 2);
      handle_revert(state, state.running, std::span(&options, 1));
      assert(state.recovery_status.value() == status::active && state.recovery_status.ticket() == 8);
      if (later_connection) assert(state.begin_connection_epoch() == 3);
    };
    ServiceState::restore_poll_proc({}, &state);
    refresh_started.wait();
    const int applications = options == 0 ? 1 : 2;
    assert(state.snapshot_applications == applications && state.replacement_pollers == 0);
    assert(state.desktop_mode == (options == 1 ? 120 : (options == 2 ? 90 : 60)));
    assert(!state.restore_requested && state.recovery_status.ticket() == 8);
    assert(state.recovery_status.epoch() == 2 && state.recovery_status.value() == status::restored);
    state.poll_restore_exit();
    assert(state.running);
    if (!later_connection && options == 0) {
      state.desktop_mode = 75;
      attempt_revert_after_disconnect(state, state.running, 2);
      assert(state.desktop_mode == 75 && state.snapshot_applications == 1 && state.replacement_pollers == 0);
    }
    state.drain_refresh();
    state.poll_restore_exit();
    assert(state.running == later_connection);
    return 0;
  }

  if (scenario.starts_with("invalidated-")) {
    const bool paused_disconnect = scenario.starts_with("invalidated-disconnect");
    const bool disconnect_after_restore = scenario.starts_with("invalidated-reset-drop");
    const bool later_connection = scenario.starts_with("invalidated-reset-live");
    std::latch invalidated {1}, resume_disconnect {1};
    std::jthread disconnect_worker;
    state.before_restore_success = [&] {
      attempt_revert_after_disconnect(state, state.running, 1);
      assert(state.begin_connection_epoch() == 2);
      const uint8_t options = 0; // Reissue the same restore preferences.
      handle_revert(state, state.running, std::span(&options, 1));
      assert(state.recovery_status.ticket() == 8 && state.recovery_status.epoch() == 2);
      if (paused_disconnect) {
        state.after_status_invalidation = [&] {
          invalidated.count_down();
          resume_disconnect.wait();
        };
        disconnect_worker = std::jthread([&] { attempt_revert_after_disconnect(state, state.running, 2); });
        invalidated.wait();
      } else {
        reset_persistence(state);
        if (later_connection) assert(state.begin_connection_epoch() == 3);
      }
    };
    state.before_publication = [] {}; // The invalidated ticket must be rejected.
    ServiceState::restore_poll_proc({}, &state);
    refresh_started.wait();
    assert(state.recovery_status.ticket() == 0 && state.recovery_status.value() == status::unknown);
    state.desktop_mode = 75;
    if (paused_disconnect) {
      resume_disconnect.count_down();
      disconnect_worker.join();
    }
    if (disconnect_after_restore) attempt_revert_after_disconnect(state, state.running, 2);
    assert(state.snapshot_applications == 1 && state.replacement_pollers == 0 && state.desktop_mode == 75);
    state.drain_refresh();
    state.poll_restore_exit();
    assert(state.running == later_connection);
    return 0;
  }

  if (scenario.starts_with("late-passive-")) {
    ServiceState::restore_poll_proc({}, &state);
    refresh_started.wait();
    const bool drained = scenario.starts_with("late-passive-drained");
    const bool applied = scenario.starts_with("late-passive-applied");
    const bool live = scenario.starts_with("late-passive-live");
    if (drained) state.drain_refresh();
    assert(state.begin_connection_epoch() == 2);
    if (!scenario.starts_with("late-passive-drop")) state.poll_restore_exit();
    assert(state.running);
    if (applied) state.stop_restore_polling();  // APPLY invalidates restore ownership before display mutation.
    state.desktop_mode = 75;
    if (!live) attempt_revert_after_disconnect(state, state.running, 2);
    if (!drained) state.drain_refresh();
    state.poll_restore_exit();
    const bool recovery_expected = drained || applied;
    assert(state.replacement_pollers == (recovery_expected ? 1 : 0));
    assert(state.snapshot_applications == (recovery_expected ? 2 : 1));
    assert(state.desktop_mode == (recovery_expected ? 60 : 75));
    assert(state.running == (live || recovery_expected));
    return 0;
  }

  if (scenario.starts_with("repeat-passive-")) {
    ServiceState::restore_poll_proc({}, &state);
    refresh_started.wait();
    state.desktop_mode = 75;
    const bool poll = scenario.starts_with("repeat-passive-polled");
    const bool live = scenario.starts_with("repeat-passive-live");
    const bool applied = scenario.starts_with("repeat-passive-applied");
    for (uint64_t epoch = 2; epoch <= 4; ++epoch) {
      assert(state.begin_connection_epoch() == epoch);
      if (poll) state.poll_restore_exit();
      assert(state.running);
      if (epoch == 4 && live) break;
      if (epoch == 4 && applied) state.stop_restore_polling();
      attempt_revert_after_disconnect(state, state.running, epoch);
      if (epoch != 4 || !applied) {
        assert(state.desktop_mode == 75 && state.replacement_pollers == 0);
      }
    }
    state.drain_refresh();
    state.poll_restore_exit();
    assert(state.snapshot_applications == (applied ? 2 : 1));
    assert(state.replacement_pollers == (applied ? 1 : 0));
    assert(state.running == (live || applied));
    return 0;
  }

  if (scenario.starts_with("passive-")) {
    state.before_restore_success = [&] { ++state.epoch; };
    ServiceState::restore_poll_proc({}, &state);
    refresh_started.wait();
    const bool drained = scenario.starts_with("passive-drained");
    const bool subsequent = scenario.starts_with("passive-subsequent");
    if (drained) state.drain_refresh();
    if (subsequent) ++state.epoch;
    if (scenario.starts_with("passive-polled")) state.poll_restore_exit();
    assert(state.running);
    state.desktop_mode = 75;
    attempt_revert_after_disconnect(state, state.running, state.epoch);
    if (!drained) state.drain_refresh();
    state.poll_restore_exit();
    const bool recovery_expected = drained || subsequent;
    assert(state.replacement_pollers == (recovery_expected ? 1 : 0));
    assert(state.snapshot_applications == (recovery_expected ? 2 : 1));
    assert(state.desktop_mode == (recovery_expected ? 60 : 75));
    assert(state.running == recovery_expected);
    return 0;
  }

  if (scenario.starts_with("epoch-")) {
    const bool live = scenario.starts_with("epoch-live");
    const bool drop_then_live = scenario.starts_with("epoch-drop-then-live");
    const auto reconnect = [&] {
      ++state.epoch;
      if (scenario.starts_with("epoch-live-origin")) state.restore_origin_epoch = state.epoch.load();
      if (!live) attempt_revert_after_disconnect(state, state.running, state.epoch);
      if (drop_then_live) ++state.epoch;
    };
    if (scenario.starts_with("epoch-late") || drop_then_live) {
      during_restore_cleanup = reconnect;
    } else {
      state.before_restore_success = reconnect;
    }
    state.expected_status_epoch = 1;
    ServiceState::restore_poll_proc({}, &state);
    assert(state.snapshot_applications == 1 && state.replacement_pollers == 0);
    state.poll_restore_exit();
    assert(state.running);
    state.drain_refresh();
    state.poll_restore_exit();
    assert(state.running == (live || drop_then_live));
    return 0;
  }

  if (scenario.starts_with("origin-")) {
    std::latch old_attempt_running {1};
    std::latch revert_prepared {1};
    std::latch cleanup_reached {1};
    std::latch revert_progressed {1};
    std::latch cleanup_finished {1};
    std::atomic<bool> progress_reported {false};
    const auto record_revert_progress = [&] {
      if (!progress_reported.exchange(true)) revert_progressed.count_down();
    };
    const auto overlap_cleanup = [&] {
      cleanup_reached.count_down();
      revert_progressed.wait();
    };

    state.before_restore_success = [&] {
      old_attempt_running.count_down();
      revert_prepared.wait();
    };
    state.after_cancel_post_apply = [&] {
      revert_prepared.count_down();
      cleanup_reached.wait();
    };
    state.restore_event_mutex.on_contention = record_revert_progress;
    state.restore_event_cv.on_wait = record_revert_progress;
    state.after_arm_restore = [&] {
      // On the pinned head the request is already written at this point.
      record_revert_progress();
      cleanup_finished.wait();
    };
    if (scenario.starts_with("origin-before")) {
      state.event_pump.before_stop = overlap_cleanup;
    } else {
      state.after_origin_reset = overlap_cleanup;
    }

    std::jthread old_poller([&] { ServiceState::restore_poll_proc({}, &state); });
    old_attempt_running.wait();
    ++state.epoch;
    std::jthread revert_worker([&] { handle_revert(state, state.running, {}); });
    old_poller.join();
    cleanup_finished.count_down();
    revert_worker.join();
    state.drain_refresh();
    state.poll_restore_exit();
    assert(state.running && state.replacement_pollers == 1);
    assert(state.restore_requested && state.restore_poll_active && state.restore_origin_epoch == 2);
    assert(state.always_restore_from_golden && !state.prefer_golden_if_current_missing);
    assert(state.recovery_status.ticket() == 8 && state.recovery_status.epoch() == 2);
    assert(state.recovery_status.value() == status::active);
    return 0;
  }

  if (scenario.starts_with("handoff-")) {
    state.before_publication = [&] {
      refresh_started.wait();
      state.drain_refresh();
      state.poll_restore_exit();
      assert(!state.restore_requested && state.running); // Even an idle shell cannot retire IPC before publication.

      ++state.epoch;
      if (scenario.starts_with("handoff-revert")) {
        handle_revert(state, state.running, {});
      } else {
        attempt_revert_after_disconnect(state, state.running, state.epoch);
      }
    };
    ServiceState::restore_poll_proc({}, &state);
    assert(state.replacement_pollers == 1);
    assert(state.restore_poll_active && state.restore_requested && state.restore_origin_epoch == 2);
    if (scenario.starts_with("handoff-revert")) {
      assert(state.recovery_status.ticket() == 8 && state.recovery_status.value() == status::active);
    }
    state.poll_restore_exit();
    assert(state.running);
    return 0;
  }

  if (scenario == "disconnect-new-epoch") {
    state.before_restore_success = [&] { assert(state.begin_connection_epoch() == 2); };
  }
  ServiceState::restore_poll_proc({}, &state);
  if (state.fail) {
    assert(state.recovery_status.value() == status::failed && state.event_pump.callback);
    state.event_pump.callback("wm_displaychange");
    assert(state.observed_events == 1 && state.recovery_status.event_revision() == 1);
    assert(!supersede_restore_for_virtual_display([] { /* DISARM is unreachable. */ }, [&] {
      return state.running && state.recovery_status.value() == status::failed;
    }));
    return 0;
  }
  assert(state.recovery_status.value() == status::restored);
  assert(state.restore_attempts == (state.retry ? 2 : 1));
  assert(state.replacement_pollers == 0);
  if (!block_refresh) return 0;

  refresh_started.wait();
  state.poll_restore_exit();
  const bool pipe_reachable_while_refreshing = state.running.load();
  if (scenario.starts_with("relaunch")) {
    bool superseded = false;
    const bool admitted = supersede_restore_for_virtual_display(
      [&] {
        if (pipe_reachable_while_refreshing) {
          state.disarm_restore_requests();
          superseded = true;
        }
      },
      [&] { return !superseded; });
    assert(admitted && superseded);
  }
  if (scenario == "apply") {
    assert(pipe_reachable_while_refreshing);
    state.stop_restore_polling();  // The first step of APPLY.
  }
  if (scenario == "reconnect") assert(state.begin_connection_epoch() == 2);
  if (scenario.starts_with("disconnect")) {
    state.desktop_mode = 75;
    const bool superseded = scenario == "disconnect-new-generation" || scenario == "disconnect-new-epoch";
    if (scenario == "disconnect-new-generation") ++state.restore_cancel_generation;
    if (scenario == "disconnect-new-epoch") assert(state.begin_connection_epoch() == 3);
    attempt_revert_after_disconnect(state, state.running, state.epoch);
    assert(state.replacement_pollers == (superseded ? 1 : 0));
    assert(state.snapshot_applications == (superseded ? 2 : 1));
    assert(state.desktop_mode == (superseded ? 60 : 75));
    assert(state.recovery_status.value() == (superseded ? status::unknown : status::restored));
  }
  state.drain_refresh();
  state.poll_restore_exit();
  assert(pipe_reachable_while_refreshing);
  const bool terminal = scenario == "exit" || scenario == "boot" ||
                        scenario == "disconnect-initial" || scenario == "disconnect-retry";
  assert(state.running == !terminal);
}
'''


class ApplyReplyTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory(prefix="display-helper-apply-reply-")
        cls.addClassCleanup(temp.cleanup)
        cls.directory = Path(temp.name)
        for name, program in (("legacy", legacy_program()), ("pipe", pipe_program()), ("restore", restore_program())):
            source = cls.directory / (name + ".cpp")
            source.write_text(program, encoding="utf-8")
            subprocess.run([os.environ.get("CXX", "g++"), "-std=c++20", "-pthread", "-I", str(ROOT),
                            str(source), "-o", str(cls.directory / (name + ".exe"))], check=True)

    def run_case(self, executable, scenario):
        result = subprocess.run([str(self.directory / (executable + ".exe")), scenario],
                                capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_initial_apply_replies_before_shell_refresh(self):
        self.run_case("legacy", "initial")

    def test_retry_reapplies_and_verifies_before_reply_without_shell_delay(self):
        self.run_case("legacy", "retry")

    def test_unstable_display_is_rejected_and_still_gets_a_shell_refresh(self):
        self.run_case("legacy", "unstable")

    @unittest.skipUnless("class ShellRefreshWorker" in LEGACY, "worker is absent at the baseline")
    def test_restore_refresh_follows_in_flight_apply_refresh_and_drains(self):
        self.run_case("legacy", "restore")

    def test_read_completion_wins_at_poll_timeout(self):
        self.run_case("pipe", "race")

    def test_signaled_read_still_delivers_frame(self):
        self.run_case("pipe", "signaled")

    def test_pipe_break_during_cancellation_disconnects_reader(self):
        self.run_case("pipe", "broken")

    def test_cancelled_read_still_times_out(self):
        self.run_case("pipe", "cancelled")


    def test_relaunch_can_disarm_during_initial_and_retry_restore_refresh(self):
        for path in ("initial", "retry"):
            with self.subTest(path=path):
                self.run_case("restore", f"relaunch-{path}")

    def test_empty_revert_waits_for_apply_refresh_without_reporting_success(self):
        for outcome in ("exit", "relaunch", "reconnect"):
            with self.subTest(outcome=outcome):
                self.run_case("restore", f"empty-{outcome}")

    def test_terminal_restore_exits_after_refresh(self):
        self.run_case("restore", "exit")

    def test_boot_restore_exits_after_refresh(self):
        self.run_case("restore", "boot")

    def test_superseding_apply_cancels_terminal_exit(self):
        self.run_case("restore", "apply")

    def test_reconnect_invalidates_old_terminal_exit(self):
        self.run_case("restore", "reconnect")

    def test_success_teardown_ignores_replacement_polling(self):
        for path in ("initial", "retry", "new-epoch"):
            with self.subTest(path=path):
                self.run_case("restore", f"event-{path}")

    def test_disarm_teardown_ignores_replacement_polling(self):
        self.run_case("restore", "cancel-teardown")

    def test_failed_restore_retains_topology_observer_and_admission_guard(self):
        self.run_case("restore", "failed")


    def test_disconnect_does_not_replay_confirmed_restore_during_refresh(self):
        for path in ("initial", "retry"):
            with self.subTest(path=path):
                self.run_case("restore", f"disconnect-{path}")

    def test_disconnect_still_restores_for_unconfirmed_or_superseded_session(self):
        for scenario in ("disconnect-unconfirmed", "disconnect-new-generation", "disconnect-new-epoch"):
            with self.subTest(scenario=scenario):
                self.run_case("restore", scenario)


    def test_revert_survives_expired_restore_cleanup(self):
        for timing in ("before", "during", "after"):
            with self.subTest(timing=timing):
                self.run_case("restore", f"timeout-{timing}")

    def test_new_restore_starts_during_old_success_publication(self):
        for request in ("revert", "disconnect"):
            for path in ("initial", "retry"):
                with self.subTest(request=request, path=path):
                    self.run_case("restore", f"handoff-{request}-{path}")


    def test_revert_state_survives_overlapping_restore_origin_cleanup(self):
        for timing in ("before", "during"):
            for path in ("initial", "retry"):
                with self.subTest(timing=timing, path=path):
                    self.run_case("restore", f"origin-{timing}-{path}")


    def test_disconnect_wakes_revert_after_cleanup(self):
        for display in ("no-apply", "configured"):
            for path in ("initial", "retry"):
                with self.subTest(display=display, path=path):
                    self.run_case("restore", f"cleanup-{display}-{path}")

    def test_restore_exit_follows_the_latest_disconnected_epoch(self):
        for connection in ("lost", "late", "live", "live-origin", "drop-then-live"):
            for path in ("initial", "retry"):
                with self.subTest(connection=connection, path=path):
                    self.run_case("restore", f"epoch-{connection}-{path}")


    def test_reissued_revert_uses_the_ticket_epoch_at_attempt_admission(self):
        for connection in ("current", "live"):
            for path in ("initial", "retry"):
                with self.subTest(connection=connection, path=path):
                    self.run_case("restore", f"reissue-{connection}-{path}")

    def test_passive_disconnect_during_refresh_keeps_completed_restore(self):
        for timing in ("during", "polled", "drained", "subsequent"):
            for path in ("initial", "retry"):
                with self.subTest(timing=timing, path=path):
                    self.run_case("restore", f"passive-{timing}-{path}")


    def test_revert_accepted_during_the_display_operation(self):
        for options in ("equivalent", "live", "golden", "fallback"):
            for path in ("initial", "retry"):
                with self.subTest(options=options, path=path):
                    self.run_case("restore", f"inflight-{options}-{path}")

    def test_first_passive_reconnect_during_terminal_refresh(self):
        for outcome in ("drop", "polled", "live", "drained", "applied"):
            for path in ("initial", "retry"):
                with self.subTest(outcome=outcome, path=path):
                    self.run_case("restore", f"late-passive-{outcome}-{path}")


    def test_repeated_passive_reconnects_during_terminal_refresh(self):
        for outcome in ("drop", "polled", "live", "applied"):
            for path in ("initial", "retry"):
                with self.subTest(outcome=outcome, path=path):
                    self.run_case("restore", f"repeat-passive-{outcome}-{path}")


    def test_accepted_revert_keeps_exit_ownership_after_status_is_invalidated(self):
        for event in ("reset", "reset-drop", "disconnect", "reset-live"):
            for path in ("initial", "retry"):
                with self.subTest(event=event, path=path):
                    self.run_case("restore", f"invalidated-{event}-{path}")


if __name__ == "__main__":
    unittest.main()
