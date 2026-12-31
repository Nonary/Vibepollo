"""Compile production display-helper recovery control flow with fake collaborators.

Usage: python3 tests/unit/test_display_helper_recovery.py [repo]
       python3 tests/unit/test_display_helper_recovery.py [repo] [integration-source] [legacy-source] [ipc-source] [rtsp-source]
       append --compiler <c++ compiler> to use an explicit compiler
       append --retain-source <path> to keep the generated C++ translation unit

Source overrides allow each production side of the recovery behavior to be
checked independently against a before/after file. Windows APIs are not used.
"""
import pathlib
import re
import subprocess
import sys
import tempfile


args = sys.argv[1:]
compiler = "g++"
retained_source = None
if "--compiler" in args:
    compiler_index = args.index("--compiler")
    compiler = args[compiler_index + 1]
    del args[compiler_index:compiler_index + 2]
if "--retain-source" in args:
    retain_index = args.index("--retain-source")
    retained_source = pathlib.Path(args[retain_index + 1])
    del args[retain_index:retain_index + 2]
root = pathlib.Path(args[0]).resolve() if args else pathlib.Path(__file__).resolve().parents[2]
integration_path = pathlib.Path(args[1]) if len(args) > 1 else root / "src/platform/windows/display_helper_integration.cpp"
legacy_path = pathlib.Path(args[2]) if len(args) > 2 else root / "tools/display_settings_helper.cpp"
ipc_path = pathlib.Path(args[3]) if len(args) > 3 else root / "src/platform/windows/ipc/display_settings_client.cpp"
rtsp_path = pathlib.Path(args[4]) if len(args) > 4 else root / "src/rtsp.cpp"


def function(source, signature):
    # Formatting may wrap a production signature without changing its API.
    tokens = re.findall(r"[A-Za-z_]\w*|::|[^\w\s]", signature)
    match = re.search(r"\s*".join(re.escape(token) for token in tokens), source)
    if match is None:
        raise ValueError(f"Production function not found: {signature}")
    start = match.start()
    brace = source.index("{", start)
    depth = 1
    end = brace + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


integration_source = integration_path.read_text()
watchdog = function(integration_source, "static void watchdog_proc(std::stop_token st)")
watchdog_wait = function(watchdog, "auto sleep_interruptible = [&st]").replace("std::this_thread::sleep_for", "record_sleep")
watchdog_ping = function(watchdog, "auto ping_with_stream_owner = []()")
notify_idle = function(integration_source, "void notify_stream_owner_idle()") if "void notify_stream_owner_idle()" in integration_source else ""
display_owner = function(integration_source, "static bool stream_owns_display()") if "static bool stream_owns_display()" in integration_source else ""
rtsp_source = rtsp_path.read_text()
rtsp_owner = function(rtsp_source, "bool has_display_owner()") if "bool has_display_owner()" in rtsp_source else ""
input_display = function((root / "src/remote_session.cpp").read_text(), "bool input_uses_display_or_audio(const role_e role)")
running_video = function((root / "src/stream.cpp").read_text(), "bool has_running_video(const session_t &session)")
start_watchdog = function(integration_source, "void start_watchdog()")
reuse_watchdog = function(start_watchdog, "if (g_watchdog_state == watchdog_state_e::running)")
refresh_watchdog = function(integration_source, "void refresh_watchdog_owner()") if "void refresh_watchdog_owner()" in integration_source else ''
integration = function(integration_source, "bool revert(const bool prefer_golden_if_current_missing, const bool override_managed_ownership")
legacy = function(legacy_path.read_text(), "void attempt_revert_after_disconnect(ServiceState &state, std::atomic<bool> &running, uint64_t connection_epoch)")
legacy_source = legacy_path.read_text()
heartbeat_ping = function(legacy_source, "void record_heartbeat_ping()")
settlement_signatures = (
    "bool begin_disconnect_settlement(uint64_t connection_epoch)",
    "bool confirm_disconnect_owner(bool live_owner, uint64_t worker_epoch)",
    "bool handle_stream_owner_ping(std::span<const uint8_t> payload, uint64_t worker_epoch)",
    "bool poll_disconnect_settlement()",
)
has_settlement = all(signature in legacy_source for signature in settlement_signatures)
# APPLY and MISC retain weak caller guards because their full paths depend on the
# display controller and asynchronous pipe. REVERT is exercised as an actual handler below.
handle_apply = function(legacy_source, "bool handle_apply(ServiceState &state, std::span<const uint8_t> payload, std::string &error_msg)")
assert "state.stop_restore_polling();" in handle_apply, "APPLY caller must stop restore polling"
handle_revert = function(legacy_source, "void handle_revert(ServiceState &state, std::atomic<bool> &running, std::span<const uint8_t> payload)")
if has_settlement:
    handle_misc = function(legacy_source, "void handle_misc(")
    assert "state.handle_stream_owner_ping(payload, worker_epoch);" in handle_misc, "MISC owner-PING caller must pass its worker epoch"
settlement_methods = "\n".join(function(legacy_source, signature) for signature in settlement_signatures) if has_settlement else ""
settlement_wait = function(legacy_source, "int disconnect_settlement_wait_ms() const") if "int disconnect_settlement_wait_ms() const" in legacy_source else ""
preserve_signature = "bool preserve_pending_disconnect_settlement(uint64_t connection_epoch)"
has_preserve = preserve_signature in legacy_source
preserve_settlement = function(legacy_source, preserve_signature) if has_preserve else ""
clear_settlement = function(legacy_source, "void clear_disconnect_settlement()") if "void clear_disconnect_settlement()" in legacy_source else ""
stop_restore_polling = function(legacy_source, "void stop_restore_polling()")
ipc_source = ipc_path.read_text()
ping_send = function(ipc_source, "bool send_ping(std::optional<bool> stream_owner_active)")
owner_ping_send = function(ipc_source, "bool send_stream_owner_ping(") if "bool send_stream_owner_ping(" in ipc_source else ""
append_u64 = function(ipc_source, "void append_u64_le(") if owner_ping_send else ''
config_source = (root / "src/config.cpp").read_text()
# The caller sits inside native apply_config_now; retain its wiring guard while the
# disabled-recovery behavior is checked through the production integration function.
assert "display_helper_integration::revert(true, false, state.allow_disabled_recovery());" in config_source, \
    "configuration disable transition must be the explicit disabled-recovery caller"
has_disabled_recovery_parameter = "allow_disabled_recovery" in integration[:integration.index("{")]
has_recovery_ticket_parameter = "RecoveryTicket" in integration[:integration.index("{")]
has_ownership_policy_parameter = "RevertOwnershipPolicy" in integration[:integration.index("{")]
has_final_restore_policy_parameter = "FinalRestoreDisplayPolicy" in integration[:integration.index("{")]
integration_wrapper = "" if has_disabled_recovery_parameter else "\n  bool revert(bool prefer, bool override_owner, bool) { return revert(prefer, override_owner); }\n"
ticket_declaration = "" if not has_recovery_ticket_parameter else r'''
  struct RecoveryTicket {
    std::uint64_t id = 0;
    std::uint64_t connection_generation = 0;
  };
  enum class RevertOwnershipPolicy { AllOwnersMustRelease, RetainPausedNormalGame };
  enum class FinalRestoreDisplayPolicy { Retain, RemoveAfterRestore };
  bool revert(bool, bool, bool, RecoveryTicket * = nullptr OWNERSHIP_DEFAULT FINAL_RESTORE_DEFAULT);
  struct FakeOrphanRecoveryMonitor {
    struct incident_t {
      RecoveryTicket ticket;
      std::vector<VDISPLAY::TrackedDisplayCleanupTarget> targets;
      std::set<std::string> known_physical_output_ids;
      bool remove_after_restore {false};
      std::uint64_t cleanup_generation {0};
      std::uint64_t control_generation {0};
    };
    std::optional<incident_t> published;
    void publish(incident_t incident) { published = std::move(incident); }
  };
  FakeOrphanRecoveryMonitor &orphan_recovery_monitor() {
    static FakeOrphanRecoveryMonitor monitor;
    return monitor;
  }
'''

ticket_declaration = ticket_declaration.replace("OWNERSHIP_DEFAULT", ", RevertOwnershipPolicy = RevertOwnershipPolicy::AllOwnersMustRelease" if has_ownership_policy_parameter else "")
ticket_declaration = ticket_declaration.replace("FINAL_RESTORE_DEFAULT", ", FinalRestoreDisplayPolicy = FinalRestoreDisplayPolicy::Retain" if has_final_restore_policy_parameter else "")

program = r'''
#include <atomic>
#include <array>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <algorithm>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <vector>
#include "src/platform/windows/display_helper_borrow_gate.h"

using namespace std::chrono_literals;
namespace display_helper::borrow {
  inline std::atomic<bool> &helper_process() { static std::atomic<bool> value {false}; return value; }
  class native_mutation_scope_t {
  public:
    static native_mutation_scope_t enter(bool wait) {
      native_mutation_scope_t result;
      result.scope_ = wait ? process_gate().wait_enter() : process_gate().try_enter();
      return result;
    }
    explicit operator bool() const { return static_cast<bool>(scope_); }
  private:
    gate_t::scope_t scope_;
  };
}
struct NullLog { template<class T> NullLog &operator<<(const T &) { return *this; } };
#define BOOST_LOG(level) NullLog {}
constexpr int info = 0, warning = 1, debug = 2;

namespace integration_fake {
  int ownership_checks = 0, cancels = 0, verification_invalidations = 0;
  int queue_clears = 0, helper_calls = 0, helper_starts = 0, revert_sends = 0, active_clears = 0;
  bool cleanup_allowed = true, physical_restore_allowed = true, helper_start_result = true, send_result = true;
  bool helper_force = false, helper_override = false, last_prefer_golden = false;
  bool helper_automation_enabled = true;
  std::mutex execution_mutex;
  std::atomic<bool> restore_expected {false};
  std::atomic<long long> last_revert {0};
  std::atomic<unsigned long long> restore_generation {0};
  std::atomic<std::uint64_t> cleanup_generation {0}, control_generation {0};
  void reset() {
    ownership_checks = cancels = verification_invalidations = queue_clears = 0;
    helper_calls = helper_starts = revert_sends = active_clears = 0;
    cleanup_allowed = physical_restore_allowed = helper_start_result = send_result = true;
    helper_force = helper_override = last_prefer_golden = false;
    helper_automation_enabled = true;
    restore_expected.store(false); last_revert.store(0); restore_generation.store(0);
    cleanup_generation.store(0); control_generation.store(0);
  }
}
namespace config {
  struct VideoDD { bool config_revert_on_disconnect = false; };
  struct Video { VideoDD dd; };
  Video video;
}
namespace remote_display_topology {
  struct Topology {
    bool generic_virtual_display_cleanup_allowed() { ++integration_fake::ownership_checks; return integration_fake::cleanup_allowed; }
    bool physical_display_restore_allowed() { return integration_fake::physical_restore_allowed; }
  };
  Topology &instance() { static Topology topology; return topology; }
}
namespace proc { void defer_display_revert() {} }
namespace VDISPLAY {
  enum class ensure_display_backend_e { none, sunshine, sudovda };
  struct TrackedDisplayCleanupTarget {
    std::array<std::uint8_t, 16> guid_bytes {};
    std::string device_id;
    ensure_display_backend_e backend {ensure_display_backend_e::none};
  };
  std::vector<TrackedDisplayCleanupTarget> targets;
  std::vector<TrackedDisplayCleanupTarget> tracked_display_cleanup_targets() { return targets; }
  void cancel_all_virtual_display_recovery_monitors() { ++integration_fake::cancels; }
}
namespace platf::display_helper_client {
  bool send_revert(std::string, std::uint64_t *connection_generation = nullptr) {
    ++integration_fake::revert_sends;
    if (connection_generation && integration_fake::send_result) *connection_generation = 7;
    VDISPLAY::targets.push_back({{}, "created-during-dispatch"});
    return integration_fake::send_result;
  }
}
namespace {
  std::mutex &pending_apply_execution_mutex() { return integration_fake::execution_mutex; }
  void invalidate_apply_verification() { ++integration_fake::verification_invalidations; }
  void clear_pending_apply_queue_locked() { ++integration_fake::queue_clears; }
  [[maybe_unused]] bool ensure_helper_started(bool force, bool override_ownership);
  [[maybe_unused]] bool ensure_helper_started() { return ensure_helper_started(false, false); }
  [[maybe_unused]] bool ensure_helper_started(bool force, bool override_ownership) {
    ++integration_fake::helper_calls;
    integration_fake::helper_force = force;
    integration_fake::helper_override = override_ownership;
    if (!integration_fake::helper_automation_enabled && !override_ownership) return false;
    ++integration_fake::helper_starts;
    return integration_fake::helper_start_result;
  }
  std::string build_revert_payload(bool prefer, std::optional<std::uint64_t> = std::nullopt) {
    integration_fake::last_prefer_golden = prefer; return "{}";
  }
  [[maybe_unused]] std::set<std::string> capture_known_physical_output_ids() { return {"physical"}; }
  long long now_steady_us() { return 42; }
  auto &g_restore_expected = integration_fake::restore_expected;
  auto &g_last_revert_us = integration_fake::last_revert;
  auto &g_restore_generation = integration_fake::restore_generation;
  [[maybe_unused]] auto &g_final_restore_cleanup_generation = integration_fake::cleanup_generation;
  [[maybe_unused]] auto &g_last_apply_generation = integration_fake::control_generation;
  void clear_active_session() { ++integration_fake::active_clears; }
}
namespace display_helper_integration {
''' + ticket_declaration + integration + r'''
''' + integration_wrapper + r'''
}

#if HAS_OWNERSHIP_POLICY
static void test_paused_normal_restore_retains_removal_guard() {
  using namespace integration_fake;
  using namespace display_helper_integration;
  reset(); cleanup_allowed = false;
  assert(revert(true, false, false, nullptr, RevertOwnershipPolicy::RetainPausedNormalGame));
  assert(revert_sends == 1 && cancels == 1);
  assert(!orphan_recovery_monitor().published); // no device-removal observer authority
  reset(); cleanup_allowed = false; physical_restore_allowed = false;
  assert(!revert(true, false, false, nullptr, RevertOwnershipPolicy::RetainPausedNormalGame));
  assert(revert_sends == 0 && cancels == 0); // Remote Monitor/capture remains protected
}
#endif

static void test_disabled_configuration_still_cleans_up_existing_mutation() {
  using namespace integration_fake;
  reset();
  config::video.dd.config_revert_on_disconnect = false;
  assert(!config::video.dd.config_revert_on_disconnect);
  // This public explicit cleanup has no configuration-enabled input: its behavior
  // must retire an existing mutation even when new automatic actions are disabled.
  helper_automation_enabled = false;
  assert(display_helper_integration::revert(false, false, true));
  assert(ownership_checks == 1 && cancels == 1 && verification_invalidations == 1);
  assert(queue_clears == 1 && helper_calls == 1 && helper_starts == 1 && revert_sends == 1);
#if HAS_DISABLED_RECOVERY
  assert(!helper_force && helper_override);
#endif
  assert(!last_prefer_golden);
  assert(restore_expected.load() && restore_generation.load() == 1);
  assert(active_clears == 1);
}

static void test_ordinary_disabled_revert_does_not_start_or_send() {
  using namespace integration_fake;
  reset(); config::video.dd.config_revert_on_disconnect = false;
  helper_automation_enabled = false;
  assert(!display_helper_integration::revert(true, false, false));
  assert(helper_calls == 1 && helper_starts == 0 && revert_sends == 0);
  assert(!restore_expected.load() && restore_generation.load() == 0);
}

static void test_foreign_owner_defers_without_touching_recovery() {
  using namespace integration_fake;
  reset(); cleanup_allowed = false;
  assert(!display_helper_integration::revert(true, false, false));
  assert(ownership_checks == 1 && cancels == 0 && verification_invalidations == 0);
  assert(queue_clears == 0 && helper_starts == 0 && revert_sends == 0 && active_clears == 0);
  reset(); cleanup_allowed = false;
  assert(display_helper_integration::revert(true, true, false));
  assert(ownership_checks == 1 && cancels == 1 && helper_starts == 1 && revert_sends == 1);
}

static void test_failed_helper_start_and_failed_send_never_report_success() {
  using namespace integration_fake;
  reset(); helper_start_result = false;
  assert(!display_helper_integration::revert(false, true, false));
  assert(helper_starts == 1 && revert_sends == 0 && !restore_expected.load());
  reset(); send_result = false;
  assert(!display_helper_integration::revert(false, true, false));
  assert(helper_starts == 1 && revert_sends == 1 && !restore_expected.load());
#if HAS_RECOVERY_TICKET
  // A failed dispatch consumes its identity so a delayed completion cannot
  // be attributed to a later request.
  assert(restore_generation.load() == 1);
#else
  assert(restore_generation.load() == 0);
#endif
}

#if HAS_RECOVERY_TICKET
static void test_incident_captures_targets_before_dispatch_and_rejects_failed_or_override_dispatch() {
  using namespace integration_fake;
  auto &monitor = display_helper_integration::orphan_recovery_monitor();
  reset(); VDISPLAY::targets = {{{}, "pre-existing-orphan", VDISPLAY::ensure_display_backend_e::sunshine}};
  monitor.published.reset();
  display_helper_integration::RecoveryTicket ticket;
  assert(display_helper_integration::revert(true, false, false, &ticket));
  assert(ticket.id == 1 && ticket.connection_generation == 7);
  assert(monitor.published && monitor.published->ticket.id == ticket.id);
  assert(monitor.published->targets.size() == 1);
  assert(monitor.published->targets.front().device_id == "pre-existing-orphan");
  assert(monitor.published->targets.front().backend == VDISPLAY::ensure_display_backend_e::sunshine);
  assert(!monitor.published->remove_after_restore); // ordinary REVERT retains displays

  reset(); send_result = false; monitor.published.reset();
  assert(!display_helper_integration::revert(true, false, false, &ticket));
  assert(ticket.id == 0 && ticket.connection_generation == 0 && !monitor.published);

  reset(); monitor.published.reset();
  assert(display_helper_integration::revert(true, true, false, &ticket));
  assert(!monitor.published);
}
#endif

#if HAS_FINAL_RESTORE_POLICY
static void test_final_restore_incident_preserves_policy_and_generations() {
  using namespace integration_fake;
  using namespace display_helper_integration;
  struct Case { RevertOwnershipPolicy owner; FinalRestoreDisplayPolicy display; bool removes; };
  const std::array cases {
    Case {RevertOwnershipPolicy::AllOwnersMustRelease, FinalRestoreDisplayPolicy::Retain, false},
    Case {RevertOwnershipPolicy::AllOwnersMustRelease, FinalRestoreDisplayPolicy::RemoveAfterRestore, true},
    Case {RevertOwnershipPolicy::RetainPausedNormalGame, FinalRestoreDisplayPolicy::Retain, false},
    Case {RevertOwnershipPolicy::RetainPausedNormalGame, FinalRestoreDisplayPolicy::RemoveAfterRestore, false},
  };
  auto &monitor = orphan_recovery_monitor();
  for (const auto &test : cases) {
    reset(); monitor.published.reset();
    VDISPLAY::targets = {{{}, "pre-existing-orphan", VDISPLAY::ensure_display_backend_e::sunshine}};
    cleanup_generation.store(11); control_generation.store(23);
    assert(revert(true, false, false, nullptr, test.owner, test.display));
    assert(monitor.published);
    assert(monitor.published->remove_after_restore == test.removes);
    assert(monitor.published->cleanup_generation == 11);
    assert(monitor.published->control_generation == 23);
  }
}
#endif

struct ServiceState {
  enum class RestoreWindow { Primary, Event };
  std::optional<int> last_cfg;
  std::atomic<bool> exit_after_revert {false}, direct_revert_bypass_grace {false};
  std::atomic<bool> restore_requested {false}, restore_on_disconnect {true};
  std::atomic<bool> retry_apply_on_topology {true};
  std::atomic<long long> last_apply_ms {0};
  std::atomic<std::uint64_t> restore_origin_epoch {0};
  std::atomic<bool> restore_poll_active {false}, restore_attempted_unconfirmed {false};
  std::atomic<bool> retry_revert_on_topology {true}, prefer_golden_if_current_missing {true};
  std::atomic<bool> always_restore_from_golden {false};
  std::atomic<std::uint64_t> restore_cancel_generation {0};
  std::atomic<long long> restore_active_until_ms {0}, last_restore_event_ms {0};
  std::atomic<bool> restore_stage_running {false};
  std::atomic<std::uint64_t> command_worker_epoch {7};
  std::atomic<bool> event_pump_running {false};
  std::atomic<RestoreWindow> restore_active_window {RestoreWindow::Primary};
  std::atomic<bool> disconnect_settlement_pending {false};
  std::atomic<long long> disconnect_settlement_deadline_ms {0};
  std::mutex disconnect_settlement_mutex;
  std::mutex recovery_status_mutex;
  struct RecoveryStatus {
    std::uint64_t ticket = 0, generation = 0, epoch = 0;
    void begin(std::uint64_t new_ticket, std::uint64_t new_generation, std::uint64_t new_epoch) {
      ticket = new_ticket; generation = new_generation; epoch = new_epoch;
    }
  } recovery_status;
  std::uint64_t disconnect_settlement_origin_epoch = 0;
  std::jthread restore_poll_thread;
  struct EventPump { void stop() {} } event_pump;
  std::atomic<bool> heartbeat_monitor_active {false}, heartbeat_revert_armed {false};
  std::atomic<long long> heartbeat_revert_deadline_ms {0}, last_heartbeat_ms {0};
  bool epoch_current = true;
  std::uint64_t current_epoch = 7;
  int reapply_cancels = 0, disarms = 0, delayed_reapplies = 0;
  int grace_arms = 0, polling_starts = 0, golden_resets = 0, exit_graces = 0;
  bool preference_after_disarm = true;
  std::chrono::milliseconds last_grace {0};
  static constexpr auto kHeartbeatOptionalWindow = std::chrono::seconds(30);
  inline static long long fake_now_ms = 0;
  static long long steady_now_ms() {
    return fake_now_ms;
  }
  std::string last_disarm_reason;
  int post_apply_cancels = 0, golden_tracking_resets = 0;
  bool is_connection_epoch_current(std::uint64_t epoch) const { return epoch_current && epoch == current_epoch; }
  std::uint64_t current_connection_epoch() const { return current_epoch; }
  void cancel_delayed_reapply() { ++reapply_cancels; }
  void cancel_post_apply_tasks() { ++post_apply_cancels; }
  void request_restore_cancel() {}
  void supersede_recovery_status() {}
  void reset_restore_backoff() {}
  void reset_pending_golden_session_fallbacks() {}
  void stop_and_join(std::jthread &, const char *) {}
  void arm_reconnect_exit_grace(const char *) { ++exit_graces; }
  void disarm_restore_requests(const char *reason) {
    ++disarms; last_disarm_reason = reason; preference_after_disarm = restore_on_disconnect.load();
    restore_requested.store(false); exit_after_revert.store(false); direct_revert_bypass_grace.store(false);
  }
  void schedule_delayed_reapply() { ++delayed_reapplies; }
  void arm_restore_grace(std::chrono::milliseconds grace, const char *) { ++grace_arms; last_grace = grace; }
  void reset_golden_restore_request_tracking() { ++golden_resets; ++golden_tracking_resets; }
  void ensure_restore_polling(RestoreWindow) {
    if (!disconnect_settlement_pending.load()) ++polling_starts;
  }
''' + heartbeat_ping + r'''
''' + clear_settlement + r'''
''' + stop_restore_polling + r'''
''' + settlement_methods + r'''
''' + settlement_wait + r'''
''' + preserve_settlement + r'''
};
constexpr std::chrono::milliseconds kApplyDisconnectGrace {5000};
namespace {
  std::atomic<bool> running {true};
}
''' + legacy + r'''

struct RevertOptions {
  bool prefer_golden_if_current_missing = true;
  std::optional<bool> always_restore_from_golden;
  std::uint64_t restore_ticket = 0;
};
static RevertOptions fake_revert_options;
RevertOptions parse_revert_payload(std::span<const uint8_t>) { return fake_revert_options; }
''' + handle_revert + r'''

static long long now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
static void test_legacy_stale_epoch_and_no_mutation_paths() {
  ServiceState state; state.epoch_current = false;
  attempt_revert_after_disconnect(state, running, 7);
  assert(state.reapply_cancels == 0 && state.grace_arms == 0 && state.polling_starts == 0);
  ServiceState empty;
  attempt_revert_after_disconnect(empty, running, 7);
  assert(empty.exit_graces == 1 && empty.grace_arms == 0 && empty.polling_starts == 0);
}

static void test_revert_handler_clears_settlement_and_arms_restore() {
  ServiceState state;
  state.disconnect_settlement_pending.store(true);
  state.disconnect_settlement_deadline_ms.store(30000);
  state.disconnect_settlement_origin_epoch = 7;
  state.current_epoch = 8;
  state.restore_cancel_generation.store(4);
  fake_revert_options = {false, true, 55};
  const std::array<std::uint8_t, 0> payload {};
  handle_revert(state, running, payload);
  assert(!state.disconnect_settlement_pending.load());
  assert(state.disconnect_settlement_deadline_ms.load() == 0);
  assert(state.direct_revert_bypass_grace.load());
  assert(state.recovery_status.ticket == 55 && state.recovery_status.generation == 4);
  assert(state.recovery_status.epoch == 8);
  assert(!state.retry_apply_on_topology.load());
  assert(state.reapply_cancels == 1 && state.post_apply_cancels == 1);
  assert(state.exit_after_revert.load() && state.restore_requested.load());
  assert(state.always_restore_from_golden.load());
  assert(!state.prefer_golden_if_current_missing.load());
  assert(state.restore_origin_epoch.load() == 8);
  assert(state.grace_arms == 1 && state.last_grace == 5000ms);
  assert(state.polling_starts == 1 && state.golden_tracking_resets == 1);
}

static void test_legacy_false_policy_disarms_without_changing_preference() {
  ServiceState state; state.last_cfg = 1; state.restore_on_disconnect.store(false);
  attempt_revert_after_disconnect(state, running, 7);
  assert(state.disarms == 1 && state.exit_graces == 1);
  assert(!state.preference_after_disarm && !state.restore_on_disconnect.load());
  assert(state.grace_arms == 0 && state.polling_starts == 0);
}

static void test_legacy_explicit_restore_bypasses_policy_and_recent_apply_grace() {
  ServiceState state; state.last_cfg = 1; state.restore_on_disconnect.store(false);
  state.direct_revert_bypass_grace.store(true);
  state.last_apply_ms.store(now_ms());
  attempt_revert_after_disconnect(state, running, 7);
  assert(state.disarms == 0 && state.delayed_reapplies == 0);
  assert(state.restore_requested.load() && state.exit_after_revert.load());
  assert(state.grace_arms == 1 && state.last_grace == 5000ms && state.polling_starts == 1);
}

static void test_recent_apply_uses_bounded_disconnect_settlement() {
#if HAS_SETTLEMENT
  ServiceState state; state.last_cfg = 1; state.restore_on_disconnect.store(true);
  state.last_apply_ms.store(now_ms());
  ServiceState::fake_now_ms = 1000;
  attempt_revert_after_disconnect(state, running, 7);
  assert(state.restore_requested.load() && state.exit_after_revert.load());
  assert(state.disconnect_settlement_pending.load());
  assert(state.disconnect_settlement_deadline_ms.load() == 31000);
  assert(state.grace_arms == 0 && state.polling_starts == 0);

  const std::array<std::uint8_t, 0> empty {};
  const std::array<std::uint8_t, 1> false_owner {0};
  const std::array<std::uint8_t, 2> malformed {1, 0};
  assert(state.disconnect_settlement_wait_ms() == 15000);
  assert(!state.handle_stream_owner_ping(empty, 7));
  assert(!state.handle_stream_owner_ping(false_owner, 7));
  assert(!state.handle_stream_owner_ping(malformed, 7));
  assert(state.disconnect_settlement_pending.load() && state.restore_requested.load());

  const std::array<std::uint8_t, 1> true_owner {1};
  assert(!state.handle_stream_owner_ping(true_owner, 7)); // Old worker from disconnect origin.
  assert(state.disconnect_settlement_pending.load() && state.restore_requested.load());
  state.current_epoch = 8;
  state.command_worker_epoch.store(8);
  ServiceState::fake_now_ms = 5000;
  assert(state.handle_stream_owner_ping(true_owner, 8));
  const auto renewed_deadline = state.disconnect_settlement_deadline_ms.load();
  assert(state.disconnect_settlement_pending.load() && state.restore_requested.load());
  assert(state.exit_after_revert.load() && renewed_deadline == 35000);
  ServiceState::fake_now_ms = renewed_deadline;
  assert(state.disconnect_settlement_wait_ms() == 1);
  assert(!state.handle_stream_owner_ping(true_owner, 8)); // At deadline, a live-owner sample is stale.
  assert(!state.handle_stream_owner_ping(false_owner, 8));
  assert(state.disconnect_settlement_deadline_ms.load() == renewed_deadline);
  assert(state.disconnect_settlement_pending.load() && state.restore_requested.load());
  assert(state.poll_disconnect_settlement());
  assert(!state.disconnect_settlement_pending.load() && state.polling_starts == 1);
  assert(!state.confirm_disconnect_owner(true, 8));
  assert(state.restore_requested.load());
#else
  ServiceState state; state.last_cfg = 1; state.restore_on_disconnect.store(true);
  state.last_apply_ms.store(now_ms());
  attempt_revert_after_disconnect(state, running, 7);
  assert(state.restore_requested.load()); // Baseline loses the restore while postponing it.
#endif
}

static void test_explicit_restore_and_stop_cannot_be_cleared_by_owner_ping() {
#if HAS_SETTLEMENT
  ServiceState explicit_restore;
  explicit_restore.restore_requested.store(true);
  explicit_restore.clear_disconnect_settlement();
  assert(!explicit_restore.disconnect_settlement_pending.load());
  assert(explicit_restore.disconnect_settlement_deadline_ms.load() == 0);
  assert(explicit_restore.direct_revert_bypass_grace.load());
  ServiceState::fake_now_ms = 4000;
  assert(!explicit_restore.confirm_disconnect_owner(true, 8));
  assert(explicit_restore.restore_requested.load());

  ServiceState stopped;
  stopped.disconnect_settlement_pending.store(true);
  stopped.disconnect_settlement_deadline_ms.store(30000);
  stopped.restore_requested.store(true);
  stopped.restore_origin_epoch.store(7);
  stopped.disconnect_settlement_origin_epoch = 7;
  stopped.stop_restore_polling();
  assert(!stopped.disconnect_settlement_pending.load());
  assert(stopped.disconnect_settlement_deadline_ms.load() == 0);
  assert(!stopped.restore_requested.load());
#else
  assert(true);
#endif
}

static void test_repeated_disconnect_preserves_original_settlement_deadline() {
#if HAS_SETTLEMENT
  ServiceState later; later.last_cfg = 1; later.restore_on_disconnect.store(true);
  later.last_apply_ms.store(now_ms());
  ServiceState::fake_now_ms = 500;
  attempt_revert_after_disconnect(later, running, 7);
  const auto first_deadline = later.disconnect_settlement_deadline_ms.load();
  assert(first_deadline == 30500 && later.restore_origin_epoch.load() == 7);

  later.current_epoch = 8;
  later.command_worker_epoch.store(8);
  const std::array<std::uint8_t, 1> false_owner {0};
  assert(!later.handle_stream_owner_ping(false_owner, 8));
  later.last_apply_ms.store(now_ms() - 6000); // Reconnect drops after the initial APPLY grace.
  ServiceState::fake_now_ms = 1000;
  attempt_revert_after_disconnect(later, running, 8);
  assert(later.disconnect_settlement_pending.load());
  assert(later.disconnect_settlement_deadline_ms.load() == first_deadline);
  assert(later.restore_origin_epoch.load() == 7 && later.polling_starts == 0);
  ServiceState::fake_now_ms = first_deadline;
  assert(later.poll_disconnect_settlement());
  assert(later.polling_starts == 1 && later.restore_requested.load());

  ServiceState recent; recent.last_cfg = 1; recent.restore_on_disconnect.store(true);
  recent.last_apply_ms.store(now_ms());
  ServiceState::fake_now_ms = 700;
  attempt_revert_after_disconnect(recent, running, 7);
  const auto recent_deadline = recent.disconnect_settlement_deadline_ms.load();
  recent.current_epoch = 8;
  recent.command_worker_epoch.store(8);
  recent.last_apply_ms.store(now_ms() - 1000); // A replacement connection drops inside APPLY grace.
  ServiceState::fake_now_ms = 1200;
  attempt_revert_after_disconnect(recent, running, 8);
  assert(recent.disconnect_settlement_deadline_ms.load() == recent_deadline);
  assert(recent.restore_origin_epoch.load() == 7 && recent.polling_starts == 0);
#else
  ServiceState state; state.last_cfg = 1; state.restore_on_disconnect.store(true);
  state.last_apply_ms.store(now_ms());
  attempt_revert_after_disconnect(state, running, 7);
  assert(state.restore_requested.load()); // Baseline discards the recent-APPLY restore.
#endif
}

namespace ping_wire_fake {
  enum class MsgType { Ping };
  struct Session {};
  std::vector<std::uint8_t> last_payload;
  Session *connected_session() { static Session session; return &session; }
  bool send_serialized(Session *, MsgType, const std::vector<std::uint8_t> &payload) { last_payload = payload; return true; }
  bool cached_send = false;
  bool writer_busy = false;
  Session *cached_connected_session_within(std::chrono::steady_clock::time_point) { return connected_session(); }
  bool send_serialized_within(Session *, MsgType, const std::vector<std::uint8_t> &payload, std::chrono::steady_clock::time_point) {
    cached_send = true;
    if (writer_busy) return false;
    last_payload = payload;
    return true;
  }
}
namespace platf::display_helper_client {
  using ping_wire_fake::MsgType;
  using ping_wire_fake::Session;
  using ping_wire_fake::connected_session;
  using ping_wire_fake::send_serialized;
  using ping_wire_fake::cached_connected_session_within;
  using ping_wire_fake::send_serialized_within;
''' + append_u64 + "\n" + ping_send + "\n" + owner_ping_send + r'''
#if HAS_ORDERED_OWNER_PING
bool send_stream_owner_ping(bool, std::uint64_t, std::optional<int> = std::nullopt);
#endif
}

#if HAS_ORDERED_OWNER_PING
static void test_owner_ping_preserves_order_on_both_send_paths() {
  using namespace ping_wire_fake;
  using platf::display_helper_client::send_stream_owner_ping;
  assert(send_stream_owner_ping(false, 0x0102030405060709, 100));
  assert(cached_send);
  assert((last_payload == std::vector<std::uint8_t> {0, 9, 7, 6, 5, 4, 3, 2, 1}));
  cached_send = false;
  assert(send_stream_owner_ping(true, 0x0102030405060708, std::nullopt));
  assert(!cached_send);
  assert((last_payload == std::vector<std::uint8_t> {1, 8, 7, 6, 5, 4, 3, 2, 1}));
}
#endif

static void test_ping_wire_format_keeps_plain_probes_unowned() {
  using namespace ping_wire_fake;
  assert(platf::display_helper_client::send_ping(std::nullopt));
  assert(last_payload.empty());
  assert(platf::display_helper_client::send_ping(false));
  assert(last_payload.size() == 1 && last_payload[0] == 0);
  assert(platf::display_helper_client::send_ping(true));
  assert(last_payload.size() == 1 && last_payload[0] == 1);
}

#if HAS_ORDERED_OWNER_PING
namespace watchdog_owner {
  using namespace std::chrono_literals;
  namespace remote_session {
    enum class role_e { game, input };
''' + input_display + r'''
  }
  namespace hardware_metrics {
    bool running_video(bool running, bool input_only) { return running && !input_only; }
  }
  namespace stream {
    enum class state_e { RUNNING };
    struct session_t { std::atomic<state_e> state {state_e::RUNNING}; bool input_only = false; };
    namespace session {
''' + running_video + r'''
    }
  }
  struct Pending {
    struct Launch { bool input_only; remote_session::role_e role; };
    std::shared_ptr<Launch> session;
    std::chrono::steady_clock::time_point expires_at;
  };
  struct Server {
    std::mutex _launch_sessions_mutex;
    std::vector<Pending> _launch_sessions;
    struct {
      std::mutex mutex;
      std::vector<std::shared_ptr<stream::session_t>> sessions;
      auto lock() { return std::unique_lock {mutex}; }
      auto operator->() { return this; }
    } _session_state;
''' + rtsp_owner + r'''
  } server;
  namespace rtsp_stream {
    [[maybe_unused]] bool has_pending_launch_or_startup() { return !server._launch_sessions.empty(); }
''' + ("bool has_display_owner() { return server.has_display_owner(); }" if rtsp_owner else "") + r'''
  }
  namespace webrtc_stream { [[maybe_unused]] bool has_active_or_pending_sessions() { return false; } }
  std::atomic<std::uint64_t> stream_owner_sample {0};
  bool use_legacy_helper_engine() { return false; }
  [[maybe_unused]] bool stream_is_active_or_pending() { return !server._session_state.sessions.empty(); }
  std::atomic_bool watchdog_owner_refresh_requested {false};
''' + display_owner + "\n" + refresh_watchdog + "\n" + notify_idle + r'''
  void test_idle_during_contention() {
    using namespace ping_wire_fake;
''' + watchdog_ping + r''';
    auto session = std::make_shared<stream::session_t>();
    server._session_state.sessions.push_back(session);
    assert(ping_with_stream_owner());
    server._session_state.sessions.clear();
    writer_busy = true;
    notify_stream_owner_idle();
    notify_stream_owner_idle();
    writer_busy = false;
    assert(watchdog_owner_refresh_requested.exchange(false));
    assert(ping_with_stream_owner());
    assert(last_payload.front() == 0);
    // The next pause also races a resume before the watchdog can retry.
    server._session_state.sessions.push_back(session);
    assert(ping_with_stream_owner());
    server._session_state.sessions.clear();
    writer_busy = true;
    notify_stream_owner_idle();
    writer_busy = false;
    server._session_state.sessions.push_back(session);
    assert(watchdog_owner_refresh_requested.exchange(false));
    assert(ping_with_stream_owner());
    assert((last_payload == std::vector<std::uint8_t> {1, 7, 0, 0, 0, 0, 0, 0, 0, 6, 0, 0, 0, 0, 0, 0, 0}));
    server._session_state.sessions.clear();
  }
  void test_display_owner_ping() {
''' + watchdog_ping + r''';
    using remote_session::role_e;
    auto sent_owner = [&] {
      assert(ping_with_stream_owner());
      assert(!ping_wire_fake::last_payload.empty());
      assert(ping_wire_fake::last_payload.size() == (ping_wire_fake::last_payload.front() ? 17 : 9));
      return ping_wire_fake::last_payload.front();
    };
    assert(sent_owner() == 0);
    auto session = std::make_shared<stream::session_t>();
    server._session_state.sessions.push_back(session);
    session->input_only = true;
    const bool active_input_claimed_display = sent_owner() != 0;
    session->input_only = false;
    assert(sent_owner() == 1);
    server._session_state.sessions.clear();
    auto launch = std::make_shared<Pending::Launch>(Pending::Launch {false, role_e::input});
    server._launch_sessions.push_back({launch, std::chrono::steady_clock::now() + 1h});
    const bool pending_input_claimed_display = sent_owner() != 0;
    launch->role = role_e::game;
    assert(sent_owner() == 1);
    launch->input_only = true;
    const bool pending_input_flag_claimed_display = sent_owner() != 0;
    if (active_input_claimed_display) std::cerr << "Active Remote Input claimed display ownership\n";
    if (pending_input_claimed_display) std::cerr << "Pending Remote Input role claimed display ownership\n";
    if (pending_input_flag_claimed_display) std::cerr << "Pending input-only launch claimed display ownership\n";
    assert(!active_input_claimed_display && !pending_input_claimed_display && !pending_input_flag_claimed_display);
  }
}
#endif

namespace watchdog_resume {
  using namespace std::chrono_literals;
  enum class watchdog_state_e { running };
  watchdog_state_e g_watchdog_state = watchdog_state_e::running;
  std::optional<std::uint64_t> g_watchdog_session_generation = 1;
  bool g_watchdog_teardown_completed = true;
  std::atomic_bool watchdog_owner_refresh_requested {false};
  int sleep_slices = 0;
  std::optional<std::uint64_t> active_session_generation() { return 2; }
  void record_sleep(std::chrono::milliseconds) { ++sleep_slices; }
''' + refresh_watchdog + r'''
  void resume() {
''' + reuse_watchdog + r'''
  }
  void test_resume_interrupts_paused_wait() {
    std::stop_token st;
''' + watchdog_wait + r''';
    resume();
    sleep_interruptible(20s);
    assert(sleep_slices == 0);
    sleep_interruptible(100ms);
    assert(sleep_slices == 1);
  }
}

static void test_ping_does_not_clear_an_explicit_restore_request() {
  ServiceState state;
  state.heartbeat_monitor_active.store(true);
  state.heartbeat_revert_armed.store(true);
  state.heartbeat_revert_deadline_ms.store(123);
  state.restore_requested.store(true);
  state.direct_revert_bypass_grace.store(true);
  state.record_heartbeat_ping();
  assert(!state.heartbeat_revert_armed.load() && state.heartbeat_revert_deadline_ms.load() == 0);
  assert(state.restore_requested.load() && state.direct_revert_bypass_grace.load());
}

int main() {
#if HAS_OWNERSHIP_POLICY
  test_paused_normal_restore_retains_removal_guard();
#endif
  test_disabled_configuration_still_cleans_up_existing_mutation();
  test_ordinary_disabled_revert_does_not_start_or_send();
  test_foreign_owner_defers_without_touching_recovery();
  test_failed_helper_start_and_failed_send_never_report_success();
#if HAS_RECOVERY_TICKET
  test_incident_captures_targets_before_dispatch_and_rejects_failed_or_override_dispatch();
#endif
#if HAS_FINAL_RESTORE_POLICY
  test_final_restore_incident_preserves_policy_and_generations();
#endif
  test_legacy_stale_epoch_and_no_mutation_paths();
  test_revert_handler_clears_settlement_and_arms_restore();
  test_legacy_false_policy_disarms_without_changing_preference();
  test_legacy_explicit_restore_bypasses_policy_and_recent_apply_grace();
  test_recent_apply_uses_bounded_disconnect_settlement();
  test_explicit_restore_and_stop_cannot_be_cleared_by_owner_ping();
  test_repeated_disconnect_preserves_original_settlement_deadline();
  test_ping_does_not_clear_an_explicit_restore_request();
  test_ping_wire_format_keeps_plain_probes_unowned();
  watchdog_resume::test_resume_interrupts_paused_wait();
#if HAS_ORDERED_OWNER_PING
  watchdog_owner::test_idle_during_contention();
  watchdog_owner::test_display_owner_ping();
  test_owner_ping_preserves_order_on_both_send_paths();
#endif
  std::cout << "display-helper recovery cases passed\n";
}
'''

with tempfile.TemporaryDirectory(prefix="display-helper-recovery-") as temporary:
    directory = pathlib.Path(temporary)
    source = directory / "test.cpp"
    source.write_text(program)
    if retained_source is not None:
        retained_source.parent.mkdir(parents=True, exist_ok=True)
        retained_source.write_text(program)
    binary = directory / "test"
    subprocess.run([compiler, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", f"-DHAS_SETTLEMENT={int(has_settlement)}", f"-DHAS_OWNERSHIP_POLICY={int(has_ownership_policy_parameter)}", f"-DHAS_FINAL_RESTORE_POLICY={int(has_final_restore_policy_parameter)}", f"-DHAS_DISABLED_RECOVERY={int(has_disabled_recovery_parameter)}", f"-DHAS_RECOVERY_TICKET={int(has_recovery_ticket_parameter)}", f"-DHAS_PRESERVE={int(has_preserve)}", f"-DHAS_ORDERED_OWNER_PING={int(bool(owner_ping_send))}", "-I", str(root), str(source), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
