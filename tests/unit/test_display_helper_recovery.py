"""Compile production display-helper recovery control flow with fake collaborators.

Usage: python3 tests/unit/test_display_helper_recovery.py [repo]
       python3 tests/unit/test_display_helper_recovery.py [repo] [integration-source] [legacy-source] [ipc-source]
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
handle_apply = function(legacy_source, "bool handle_apply(ServiceState &state, std::span<const uint8_t> payload, std::string &error_msg, bool &refresh_shell)")
assert "state.stop_restore_polling();" in handle_apply, "APPLY caller must stop restore polling"
legacy_preparation = function(legacy_source, "bool prepare_virtual_screen_apply(")
assert handle_apply.index("prepare_virtual_screen_apply(cfg, requested_virtual_layout)") < handle_apply.index("state.last_cfg = cfg")
assert "if (!validated && !virtual_screen)" in handle_apply, "virtual preflight failure must not reset the global display stack"
assert "soft_test_display_settings(cfg, sunshine_topology, virtual_screen)" in handle_apply
assert "verify_last_configuration_sticky(ServiceState::kVerificationSettleDelay, {}, virtual_screen)" in handle_apply
payload_builder = function(integration_source, "std::optional<std::string> build_helper_apply_payload(")
assert "request.virtual_display_arrangement && request.session_overrides.virtual_display_override.value_or(false)" in payload_builder
assert 'j["sunshine_virtual_screen"] = true;' in payload_builder
engine_selection = function(integration_source, "static bool use_legacy_helper_engine()")
feature_enabled = function(integration_source, "bool dd_feature_enabled()")
if "bool dd_feature_configured()" in integration_source:
    feature_enabled = "\n".join([
        function(integration_source, "bool dd_feature_configured()"),
        function(integration_source, "bool active_session_has_virtual_display()"),
        function(integration_source, "static std::optional<std::uint64_t> active_session_generation()"),
        feature_enabled,
    ])
helper_main = function((root / "tools/display_settings_helper_main.cpp").read_text(), "int main(int argc, char *argv[])").replace("int main(", "int select_standalone_engine(", 1)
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
ping_send = function(ipc_path.read_text(), "bool send_ping(std::optional<bool> stream_owner_active)")
config_source = (root / "src/config.cpp").read_text()
# The caller sits inside native apply_config_now; retain its wiring guard while the
# disabled-recovery behavior is checked through the production integration function.
assert "display_helper_integration::revert(true, false, state.allow_disabled_recovery());" in config_source, \
    "configuration disable transition must be the explicit disabled-recovery caller"
has_disabled_recovery_parameter = "allow_disabled_recovery" in integration[:integration.index("{")]
has_recovery_ticket_parameter = "RecoveryTicket" in integration[:integration.index("{")]
has_ownership_policy_parameter = "RevertOwnershipPolicy" in integration[:integration.index("{")]
has_final_restore_policy_parameter = "FinalRestoreDisplayPolicy" in integration[:integration.index("{")]
has_failed_revert = "dispatch_revert(" in integration or "failed_revert_policy" in integration
retry = ""
if "dispatch_revert(" in integration:
    dispatch = function(integration_source[integration_source.index(integration):], "static bool dispatch_revert(")
    integration = dispatch + "\n" + integration
    integration += "\n" + function(integration_source, "bool snapshot_current_display_state(")
    retry = function(integration_source, "static void retry_failed_revert_if_idle()")
    retry += "\n" + function(integration_source, "void cancel_final_restore_display_removal()")
    retry += "\n" + function(integration_source, "static bool watchdog_should_stop(std::stop_token st)")
    worker = function(integration_source, "static void watchdog_proc(std::stop_token st)")
    retry += "\n" + worker.replace("std::this_thread::sleep_for(100ms);", "integration_fake::advance_clock();")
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
    bool awaiting_final_restore() { return published && published->remove_after_restore; }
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
#include <cstring>
#include <functional>
#include <iostream>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <stop_token>
#include <vector>
#include "src/platform/windows/display_helper_borrow_gate.h"
#if HAS_FAILED_REVERT
#include "src/platform/windows/failed_revert_policy.h"
#endif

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

namespace config {
  struct ApplyGate {
    bool writing = false, reading = false;
    bool try_lock_shared() {
      assert(!reading);
      reading = !writing;
      return reading;
    }
    void unlock_shared() { assert(reading); reading = false; }
  };
  ApplyGate &apply_gate_mutex() { static ApplyGate gate; return gate; }
  struct video_t {
    enum class virtual_display_mode_e { disabled, per_client, shared };
    virtual_display_mode_e virtual_display_mode = virtual_display_mode_e::disabled;
    struct dd_t {
      enum class helper_engine_e { automatic, v2, legacy };
      enum class config_option_e { disabled, verify_only };
      config_option_e configuration_option = config_option_e::verify_only;
      bool config_revert_on_disconnect = false;
      helper_engine_e display_helper_engine = helper_engine_e::automatic;
    } dd;
  };
  video_t video;
}
using ConfigOption = config::video_t::dd_t::config_option_e;
std::mutex g_session_mutex;
struct Session { bool virtual_display; std::uint64_t generation = 1; };
std::optional<Session> g_active_session_dd;
''' + feature_enabled + r'''

namespace integration_fake {
  int app_id = -1;
  std::uint64_t app_instance = 1;
  bool launch_deferred = false;
  bool stream_active = false, rtsp_pending = false, webrtc_capture = false;
  int ownership_checks = 0, cancels = 0, verification_invalidations = 0;
  int queue_clears = 0, helper_calls = 0, helper_starts = 0, revert_sends = 0, active_clears = 0;
  bool cleanup_allowed = true, physical_restore_allowed = true, helper_start_result = true, send_result = true;
  bool helper_force = false, helper_override = false, last_prefer_golden = false;
  std::mutex execution_mutex;
  std::atomic<bool> restore_expected {false};
  std::atomic<long long> last_revert {0};
  std::atomic<unsigned long long> restore_generation {0};
  std::atomic<std::uint64_t> cleanup_generation {0}, control_generation {0};
#if HAS_FAILED_REVERT
  display_helper::failed_revert_policy::slot_t failed_revert;
  int watchdog_starts = 0;
  std::stop_source worker_stop;
  std::function<void()> during_first_interval, during_second_interval;
  bool pipe_dead = false;
  int pipe_resets = 0;
  int sleeps = 0;
  void advance_clock() {
    assert(!config::apply_gate_mutex().reading);
    assert(++sleeps <= 150);
    if (sleeps == 10 && during_first_interval) during_first_interval();
    if (sleeps == 50) helper_start_result = true;
    if (sleeps == 60 && during_second_interval) during_second_interval();
  }
#endif
  void reset() {
    app_id = -1;
    app_instance = 1;
    launch_deferred = false;
    stream_active = rtsp_pending = webrtc_capture = false;
    ownership_checks = cancels = verification_invalidations = queue_clears = 0;
    helper_calls = helper_starts = revert_sends = active_clears = 0;
    cleanup_allowed = physical_restore_allowed = helper_start_result = send_result = true;
    helper_force = helper_override = last_prefer_golden = false;
    config::video.dd.configuration_option = ConfigOption::verify_only;
    g_active_session_dd.reset();
    restore_expected.store(false); last_revert.store(0); restore_generation.store(0);
    cleanup_generation.store(0); control_generation.store(0);
#if HAS_FAILED_REVERT
    failed_revert.clear();
    watchdog_starts = 0;
    worker_stop = std::stop_source{};
    during_first_interval = {};
    during_second_interval = {};
    pipe_dead = false;
    pipe_resets = 0;
    sleeps = 0;
#endif
  }
}
namespace display_device {
  struct SingleDisplayConfiguration {
    enum class DevicePreparation { VerifyOnly, EnsureActive, EnsurePrimary, EnsureOnlyDisplay };
    DevicePreparation m_device_prep;
    std::string m_device_id;
  };
}
std::optional<std::string> engine_from_state_files() { return "legacy"; }
int run_legacy_helper(int, char **) { return 1; }
int run_v2_helper(int, char **) { return 2; }
''' + engine_selection + '\n' + helper_main + '\n' + legacy_preparation + r'''

void test_engine_defaults_and_restore() {
  using Engine = config::video_t::dd_t::helper_engine_e;
  assert(!use_legacy_helper_engine());
  config::video.dd.display_helper_engine = Engine::v2;
  assert(!use_legacy_helper_engine());
  config::video.dd.display_helper_engine = Engine::legacy;
  assert(use_legacy_helper_engine());
  config::video.dd.display_helper_engine = Engine::automatic;

  char executable[] = "helper";
  char restore[] = "--restore";
  char legacy[] = "--engine=legacy";
  char v2[] = "--engine=v2";
  char *defaults[] = {executable};
  char *opt_in[] = {executable, legacy};
  char *boot_restore[] = {executable, restore};
  char *explicit_restore[] = {executable, restore, v2};
  assert(select_standalone_engine(1, defaults) == 2);
  assert(select_standalone_engine(2, opt_in) == 1);
  assert(select_standalone_engine(2, boot_restore) == 1);
  assert(select_standalone_engine(3, explicit_restore) == 2);
}

void test_legacy_virtual_screen_uses_exact_layout_target() {
  using Config = display_device::SingleDisplayConfiguration;
  using Prep = Config::DevicePreparation;
  const std::array cases {
    std::pair {"extended", Prep::EnsureActive},
    std::pair {"extended_isolated", Prep::EnsureActive},
    std::pair {"extended_primary", Prep::EnsurePrimary},
    std::pair {"extended_primary_isolated", Prep::EnsurePrimary},
    std::pair {"exclusive", Prep::EnsureOnlyDisplay},
  };
  for (const auto &[layout, expected] : cases) {
    Config cfg {Prep::VerifyOnly, "owned-vdd"};
    assert(prepare_virtual_screen_apply(cfg, layout));
    assert(cfg.m_device_prep == expected && cfg.m_device_id == "owned-vdd");
  }
  Config cfg {Prep::VerifyOnly, ""};
  assert(!prepare_virtual_screen_apply(cfg, "extended"));
  cfg.m_device_id = "owned-vdd";
  assert(!prepare_virtual_screen_apply(cfg, std::nullopt));
  assert(!prepare_virtual_screen_apply(cfg, "unknown"));
  assert(cfg.m_device_prep == Prep::VerifyOnly);
  cfg.m_device_prep = Prep::EnsureOnlyDisplay;
  assert(prepare_virtual_screen_apply(cfg, "extended"));
  assert(cfg.m_device_prep == Prep::EnsureActive && cfg.m_device_id == "owned-vdd");
}

namespace remote_display_topology {
  struct Topology {
    bool generic_virtual_display_cleanup_allowed() { ++integration_fake::ownership_checks; return integration_fake::cleanup_allowed; }
    bool physical_display_restore_allowed() { return integration_fake::physical_restore_allowed; }
  };
  Topology &instance() { static Topology topology; return topology; }
}
namespace proc {
  void defer_display_revert() {}
  struct Proc {
    int current_app_id() const { return integration_fake::app_id; }
    std::uint64_t current_app_instance() const { return current_app_id() > 0 ? integration_fake::app_instance : 0; }
    bool is_launch_deferred() const { return integration_fake::launch_deferred; }
  } proc;
}
namespace rtsp_stream {
  bool has_pending_launch_or_startup() { return integration_fake::rtsp_pending; }
  int session_count_no_cleanup() { return int(integration_fake::stream_active); }
}
namespace webrtc_stream {
  bool has_capture_active() { return integration_fake::webrtc_capture; }
}
namespace nvhttp {
  std::mutex &stream_lifecycle_mutex() { static std::mutex mutex; return mutex; }
}
namespace stream::session {
  std::atomic_uint cleanup_reservations = 0;
  bool has_capture_runtime_owner() {
    return integration_fake::stream_active || integration_fake::rtsp_pending || integration_fake::webrtc_capture;
  }
  bool has_shared_runtime_owner() {
    return has_capture_runtime_owner() || !integration_fake::cleanup_allowed;
  }
}
namespace platf::virtual_display_cleanup {
  bool in_progress() { return false; }
}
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
#if HAS_REPLAY
  int snapshots = 0;
  bool uses_v2_response_protocol() { return true; }
  bool send_snapshot_current(const std::string &) { ++snapshots; return true; }
  bool send_snapshot_current_and_wait(const std::string &payload) { return send_snapshot_current(payload); }
  bool send_snapshot_current_within(const std::string &payload, std::chrono::steady_clock::time_point,
                                    const std::function<bool()> &) { return send_snapshot_current(payload); }
  bool send_ping(std::optional<bool> stream_owner_active);
  void reset_connection() {
    ++integration_fake::pipe_resets;
    integration_fake::pipe_dead = false;
  }
#endif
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
    if (!dd_feature_enabled() && !override_ownership) return false;
    ++integration_fake::helper_starts;
    return integration_fake::helper_start_result;
  }
#if HAS_REPLAY
  using Deadline = std::chrono::steady_clock::time_point;
  bool lock_pending_apply_execution(std::unique_lock<std::mutex> &lock, const std::function<bool()> &, Deadline) {
    lock.lock();
    return true;
  }
  bool cancellation_requested(const std::function<bool()> &cancelled) { return cancelled && cancelled(); }
  bool operation_deadline_expired(Deadline deadline) { return std::chrono::steady_clock::now() >= deadline; }
  bool restore_expected_with_live_helper(const std::function<bool()> &, Deadline) {
    return integration_fake::restore_expected.load();
  }
  bool ensure_helper_started(bool force, bool enabled, const std::function<bool()> &, Deadline) {
    return ensure_helper_started(force, enabled);
  }
  std::string build_snapshot_exclude_payload() { return "{}"; }
#endif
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
  void clear_active_session() { ++integration_fake::active_clears; g_active_session_dd.reset(); }
#if HAS_FAILED_REVERT
  auto &g_failed_revert = integration_fake::failed_revert;
  bool shutdown_requested() { return false; }
  void start_watchdog() { ++integration_fake::watchdog_starts; }
#endif
}
namespace display_helper_integration {
  bool stream_is_active_or_pending() { return integration_fake::stream_active; }
#if HAS_REPLAY
  void stop_watchdog() { integration_fake::worker_stop.request_stop(); }
#endif
''' + ticket_declaration + integration + r'''
''' + integration_wrapper + r'''
}
using display_helper_integration::stream_is_active_or_pending;
#if HAS_RECOVERY_TICKET
using display_helper_integration::orphan_recovery_monitor;
#endif
''' + retry + r'''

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
  config::video.dd.configuration_option = ConfigOption::disabled;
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
  config::video.dd.configuration_option = ConfigOption::disabled;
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

static void test_interrupted_resume_releases_idle_generation_when_helper_unavailable() {
  using namespace integration_fake;
  // Resume published a new APPLY, but never reached watchdog startup. A
  // leftover session generation makes the retained worker reject its stop.
  for (std::string_view owner : {"paused", "stream", "startup", "capture", "idle"}) {
    reset();
    app_id = owner == "paused" ? 1 : -1;
    stream_active = owner == "stream";
    rtsp_pending = owner == "startup";
    webrtc_capture = owner == "capture";
    helper_start_result = false;
    assert(!display_helper_integration::revert(true, false, false));
    assert(helper_starts == 1 && revert_sends == 0 && !restore_expected.load());
    assert(active_clears == int(owner == "idle"));
  }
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

#if HAS_FAILED_REVERT
static void test_missed_revert_is_kept_for_the_watchdog() {
  using namespace integration_fake;
  // The helper could not be started: the REVERT waits and the watchdog starts.
  reset(); helper_start_result = false; app_id = 5;
  assert(!display_helper_integration::revert(false, true, false));
  assert(failed_revert.pending() && watchdog_starts == 1);
  // The helper started but the REVERT was not delivered.
  reset(); send_result = false;
  assert(!display_helper_integration::revert(false, true, false));
  assert(failed_revert.pending() && watchdog_starts == 1);
  // A delivered REVERT supersedes the one that was waiting.
  send_result = true;
  assert(display_helper_integration::revert(false, true, false));
  assert(!failed_revert.pending() && watchdog_starts == 1);
  // With display automation disabled nothing is kept for a replay.
  reset(); config::video.dd.configuration_option = ConfigOption::disabled; send_result = false;
  assert(!display_helper_integration::revert(false, true, true));
  assert(!failed_revert.pending() && watchdog_starts == 0);
}
#endif

#if HAS_REPLAY
static void test_paused_replay_excludes_replacement_and_deferred_launches() {
  using namespace integration_fake;
  using namespace display_helper_integration;
  for (bool replacement : {true, false}) {
    reset();
    app_id = 5;
    helper_start_result = false;
    assert(!revert(true, false, false, nullptr, RevertOwnershipPolicy::RetainPausedNormalGame));
    helper_start_result = true;
    if (replacement) ++app_instance;  // Same game relaunched without a successful APPLY.
    else launch_deferred = true;
    retry_failed_revert_if_idle();
    assert(revert_sends == 0 && failed_revert.pending());
    if (replacement) app_id = -1;
    else launch_deferred = false;
    retry_failed_revert_if_idle();
    assert(revert_sends == 1 && !failed_revert.pending());
  }
}

static void test_aborted_launch_preserves_the_missed_restore_baseline() {
  using namespace integration_fake;
  using namespace display_helper_integration;
  using platf::display_helper_client::snapshots;
  reset();
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  assert(snapshot_current_display_state({}, deadline) && snapshots == 1);
  helper_start_result = false;
  assert(!revert(true, false, false));
  // A replacement launch reaches a fresh helper before the watchdog does.
  // The helper has no restore in flight and would accept the streaming layout.
  rtsp_pending = true;
  helper_start_result = true;
  assert(!snapshot_current_display_state({}, deadline));
  assert(snapshots == 1 && failed_revert.pending());
  rtsp_pending = false;  // Launch aborted before APPLY.
  retry_failed_revert_if_idle();
  assert(revert_sends == 1 && !failed_revert.pending());
  assert(!snapshot_current_display_state({}, deadline) && snapshots == 1);
  restore_expected = false;
  assert(snapshot_current_display_state({}, deadline) && snapshots == 2);
}

static void test_stream_end_recovers_a_dead_cached_pipe() {
  using namespace integration_fake;
  reset(); stream_active = true;
  during_first_interval = [] {
    stream_active = false;
    pipe_dead = true;
    helper_start_result = false;
    assert(!display_helper_integration::revert(true, false, false));
    assert(failed_revert.pending() && revert_sends == 0);
  };
  watchdog_proc(worker_stop.get_token());
  assert(worker_stop.stop_requested() && sleeps == 50 && pipe_resets == 1);
  assert(revert_sends == 1 && last_prefer_golden && !failed_revert.pending());
}

static void test_session_only_automation_does_not_lose_its_final_restore() {
  using namespace integration_fake;
  for (bool startup_failure : {true, false}) {
    reset();
    config::video.dd.configuration_option = ConfigOption::disabled;
    g_active_session_dd = Session {true};
    assert(dd_feature_enabled());
    helper_start_result = !startup_failure;
    send_result = false;
    assert(!display_helper_integration::revert(true, false, false));
    assert(!dd_feature_enabled() && active_clears == 1);
    assert(failed_revert.pending() && watchdog_starts == 1);
    // A redundant, now gated app-end call cannot erase the session's work.
    assert(!display_helper_integration::revert(false, false, false));
    assert(failed_revert.pending() && watchdog_starts == 1);
    send_result = true;
    watchdog_proc(worker_stop.get_token());
    assert(worker_stop.stop_requested() && !failed_revert.pending());
    assert(revert_sends == (startup_failure ? 1 : 2) && restore_expected.load());
    assert(last_prefer_golden && !dd_feature_enabled());
  }
}

static void test_clearing_runtime_overrides_keeps_the_session_restore() {
  using namespace integration_fake;
  using namespace display_helper_integration;
  for (bool settings_revert : {false, true}) {
    reset();
    g_active_session_dd = Session {false};
    helper_start_result = false;
    assert(!revert(false, false, false));
    assert(!g_active_session_dd && failed_revert.pending());
    // The per-app DD override ends with the stream. RTSP teardown can
    // suppress the settings REVERT, while WebRTC can already be idle.
    config::video.dd.configuration_option = ConfigOption::disabled;
    if (settings_revert) assert(!revert(true, false, true));
    assert(failed_revert.pending());
    helper_start_result = true;
    watchdog_proc(worker_stop.get_token());
    assert(worker_stop.stop_requested() && !failed_revert.pending());
    assert(revert_sends == 1 && !last_prefer_golden);
    assert(helper_override && !dd_feature_enabled());
  }
}

static void test_idle_settings_save_retries_in_the_watchdog_loop() {
  using namespace integration_fake;
  reset(); helper_start_result = false;
  assert(!display_helper_integration::revert(true, false, false));
  assert(watchdog_starts == 1 && failed_revert.pending());
  // The first helper startup still fails. Advance one polling interval and
  // let the actual worker reconnect, deliver the REVERT, and request stop.
  watchdog_proc(worker_stop.get_token());
  assert(worker_stop.stop_requested() && sleeps == 50);
  assert(revert_sends == 1 && last_prefer_golden && !failed_revert.pending());
}

static void test_settings_write_supersedes_retry_before_dispatch() {
  using namespace integration_fake;
  reset(); helper_start_result = false;
  assert(!display_helper_integration::revert(false, false, false));
  helper_start_result = true;
  // A new save is installing configuration, before it reserves cleanup and
  // issues its own REVERT. The watchdog must leave the old request alone.
  config::apply_gate_mutex().writing = true;
  during_first_interval = [] {
    assert(helper_calls == 1 && revert_sends == 0 && failed_revert.pending());
    assert(display_helper_integration::revert(true, false, false));
    config::apply_gate_mutex().writing = false;
  };
  watchdog_proc(worker_stop.get_token());
  assert(!config::apply_gate_mutex().writing && !config::apply_gate_mutex().reading);
  assert(worker_stop.stop_requested() && revert_sends == 1 && last_prefer_golden);
}

static void test_ordinary_replay_cannot_override_disabled_configuration() {
  using namespace integration_fake;
  reset(); helper_start_result = false;
  assert(!display_helper_integration::revert(true, false, false));
  helper_start_result = true;
  config::video.dd.configuration_option = ConfigOption::disabled;
  retry_failed_revert_if_idle();
  assert(revert_sends == 0 && helper_starts == 1 && failed_revert.pending());
  config::video.dd.configuration_option = ConfigOption::verify_only;
  retry_failed_revert_if_idle();
  assert(revert_sends == 1 && !failed_revert.pending());

  // A saved disable transition supersedes earlier settings work when
  // there is no applied session to restore.
  reset(); helper_start_result = false;
  assert(!display_helper_integration::revert(true, false, false));
  config::video.dd.configuration_option = ConfigOption::disabled;
  assert(!display_helper_integration::revert(true, false, true));
  assert(!failed_revert.pending());
  watchdog_proc(worker_stop.get_token());
  assert(worker_stop.stop_requested() && sleeps == 0 && revert_sends == 0);
}

static void test_replay_is_retained_until_dispatch_and_preserves_cleanup_policy() {
  using namespace integration_fake;
  using namespace display_helper_integration;
  auto &monitor = orphan_recovery_monitor();
  reset(); monitor.published.reset();
  helper_start_result = false;
  assert(!revert(false, false, true, nullptr, RevertOwnershipPolicy::AllOwnersMustRelease,
                 FinalRestoreDisplayPolicy::RemoveAfterRestore));
  assert(watchdog_starts == 1 && failed_revert.pending());
  helper_start_result = true;
  rtsp_pending = true;
  retry_failed_revert_if_idle();
  rtsp_pending = false;
  cleanup_allowed = false;
  retry_failed_revert_if_idle();
  assert(failed_revert.pending() && revert_sends == 0);
  cleanup_allowed = true;
  send_result = false;
  retry_failed_revert_if_idle();
  assert(failed_revert.pending() && revert_sends == 1 && !monitor.published);
  send_result = true;
  last_prefer_golden = true; helper_override = false;
  retry_failed_revert_if_idle();
  retry_failed_revert_if_idle();
  assert(!failed_revert.pending() && revert_sends == 2 && watchdog_starts == 1);
  assert(!last_prefer_golden && helper_override);
  assert(monitor.published && monitor.published->remove_after_restore && monitor.published->ticket.id == 2);

  reset(); app_id = 5; cleanup_allowed = false; send_result = false;
  assert(!revert(true, false, false, nullptr, RevertOwnershipPolicy::RetainPausedNormalGame));
  send_result = true;
  retry_failed_revert_if_idle();
  assert(revert_sends == 2 && !failed_revert.pending());
}

static void test_drained_launch_cannot_renew_missed_removal_authority() {
  using namespace integration_fake;
  using namespace display_helper_integration;
  reset();
  auto &monitor = orphan_recovery_monitor();
  monitor.published.reset();
  cleanup_generation.store(11);
  helper_start_result = false;
  assert(!revert(true, false, false, nullptr, RevertOwnershipPolicy::AllOwnersMustRelease,
                 FinalRestoreDisplayPolicy::RemoveAfterRestore));
  // A new launch revokes pending removal but aborts before a successful APPLY.
  cancel_final_restore_display_removal();
  helper_start_result = true;
  retry_failed_revert_if_idle();
  assert(revert_sends == 1 && !failed_revert.pending());
  assert(monitor.published && monitor.published->cleanup_generation == 11);
  assert(monitor.published->cleanup_generation != cleanup_generation.load());
}
#endif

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
  stopped.restore_poll_active.store(true);
  stopped.restore_attempted_unconfirmed.store(true);
  stopped.restore_stage_running.store(true);
  stopped.restore_active_until_ms.store(9000);
  stopped.last_restore_event_ms.store(8000);
  stopped.restore_active_window.store(ServiceState::RestoreWindow::Primary);
  stopped.disconnect_settlement_origin_epoch = 7;
  stopped.stop_restore_polling();
  assert(!stopped.disconnect_settlement_pending.load());
  assert(stopped.disconnect_settlement_deadline_ms.load() == 0);
  assert(!stopped.restore_requested.load());
  assert(stopped.restore_origin_epoch.load() == 0);
  assert(!stopped.restore_poll_active.load() && !stopped.restore_attempted_unconfirmed.load());
  assert(!stopped.restore_stage_running.load());
  assert(stopped.restore_active_until_ms.load() == 0 && stopped.last_restore_event_ms.load() == 0);
  assert(stopped.restore_active_window.load() == ServiceState::RestoreWindow::Event);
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
  bool send_serialized(Session *, MsgType, const std::vector<std::uint8_t> &payload) {
    last_payload = payload;
#if HAS_REPLAY
    return !integration_fake::pipe_dead;
#else
    return true;
#endif
  }
}
namespace platf::display_helper_client {
  using ping_wire_fake::MsgType;
  using ping_wire_fake::Session;
  using ping_wire_fake::connected_session;
  using ping_wire_fake::send_serialized;
''' + ping_send + r'''
}

#if HAS_REPLAY
static void test_settings_write_keeps_watchdog_heartbeat() {
  using namespace integration_fake;
  for (std::string_view owner : {"stream", "launch", "paused", "monitor"}) {
    reset(); stream_active = true;
    during_first_interval = [owner] {
      config::apply_gate_mutex().writing = true;
      stream_active = owner == "stream";
      rtsp_pending = owner == "launch";
      if (owner == "paused") app_id = 5;
      cleanup_allowed = owner != "monitor";
      ping_wire_fake::last_payload.clear();
    };
    during_second_interval = [owner] {
      // Only live or starting transports can claim ownership in the ping.
      const std::uint8_t stream_owner = owner == "stream" || owner == "launch";
      assert(ping_wire_fake::last_payload == std::vector<std::uint8_t>{stream_owner});
      config::apply_gate_mutex().writing = false;
      stream_active = rtsp_pending = false;
      app_id = -1;
      cleanup_allowed = true;
    };
    watchdog_proc(worker_stop.get_token());
    assert(sleeps == 100 && helper_starts == 1 && revert_sends == 0);
  }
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
  test_engine_defaults_and_restore();
  test_legacy_virtual_screen_uses_exact_layout_target();
#if HAS_OWNERSHIP_POLICY
  test_paused_normal_restore_retains_removal_guard();
#endif
  test_disabled_configuration_still_cleans_up_existing_mutation();
  test_ordinary_disabled_revert_does_not_start_or_send();
  test_foreign_owner_defers_without_touching_recovery();
  test_interrupted_resume_releases_idle_generation_when_helper_unavailable();
  test_failed_helper_start_and_failed_send_never_report_success();
#if HAS_FAILED_REVERT
  test_missed_revert_is_kept_for_the_watchdog();
#endif
#if HAS_REPLAY
  test_paused_replay_excludes_replacement_and_deferred_launches();
  test_aborted_launch_preserves_the_missed_restore_baseline();
  test_stream_end_recovers_a_dead_cached_pipe();
  test_session_only_automation_does_not_lose_its_final_restore();
  test_clearing_runtime_overrides_keeps_the_session_restore();
  test_idle_settings_save_retries_in_the_watchdog_loop();
  test_settings_write_supersedes_retry_before_dispatch();
  test_settings_write_keeps_watchdog_heartbeat();
  test_ordinary_replay_cannot_override_disabled_configuration();
  test_replay_is_retained_until_dispatch_and_preserves_cleanup_policy();
  test_drained_launch_cannot_renew_missed_removal_authority();
#endif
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
    subprocess.run([compiler, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", f"-DHAS_SETTLEMENT={int(has_settlement)}", f"-DHAS_OWNERSHIP_POLICY={int(has_ownership_policy_parameter)}", f"-DHAS_FINAL_RESTORE_POLICY={int(has_final_restore_policy_parameter)}", f"-DHAS_DISABLED_RECOVERY={int(has_disabled_recovery_parameter)}", f"-DHAS_RECOVERY_TICKET={int(has_recovery_ticket_parameter)}", f"-DHAS_PRESERVE={int(has_preserve)}", f"-DHAS_FAILED_REVERT={int(has_failed_revert)}", f"-DHAS_REPLAY={int(bool(retry))}", "-I", str(root), str(source), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
