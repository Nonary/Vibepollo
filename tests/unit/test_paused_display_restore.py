"""Execute Windows app termination and stream finalization with recording collaborators.

The capture-owner predicate, finalizer and v2 heartbeat monitor are compiled.
The fixture models Windows IPC, app/config state and topology ownership.
test_remote_display_topology separately covers coordinator roles and reference counts.
--stream-source and --process-source allow replaying a before-fix negative control.
"""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--repo", type=Path, default=Path(__file__).resolve().parents[2])
parser.add_argument("--stream-source", type=Path)
parser.add_argument("--process-source", type=Path)
parser.add_argument("--compiler", default="g++")
args = parser.parse_args()


def function(source, signature):
    tokens = re.findall(r"\w+|::|[^\w\s]", signature)
    match = re.search(r"\s*".join(re.escape(token) for token in tokens), source)
    if match is None:
        raise ValueError(signature)
    start = match.start()
    end = source.index("{", start) + 1
    depth = 1
    branches = []
    while depth:
        # Alternate platform branches may each open the same enclosing block.
        # Count one branch's braces while retaining both for the C++ compiler.
        if source[end] == "#" and not source[source.rfind("\n", 0, end) + 1:end].strip():
            line_end = source.find("\n", end)
            directive = source[end:line_end].split()[0]
            if directive in ("#if", "#ifdef", "#ifndef"):
                branches.append([depth, None])
            elif directive in ("#else", "#elif"):
                branches[-1][1] = depth
                depth = branches[-1][0]
            elif directive == "#endif":
                _, alternate_depth = branches.pop()
                if alternate_depth is not None and alternate_depth != depth:
                    raise ValueError("Unbalanced alternate platform branches")
            end = line_end + 1
            continue
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


source = (args.stream_source or args.repo / "src/stream.cpp").read_text()
functions = "\n".join(function(source, signature) for signature in [
    "bool has_capture_runtime_owner(const shared_runtime_finalize_context_t &context)",
    "bool has_shared_runtime_owner(const shared_runtime_finalize_context_t &context)",
    "void arm_shared_runtime_cleanup(",
    "void start_shared_platform_if_needed()",
    "bool finalize_shared_runtime_if_idle(",
])
# Use the production defaults for new launches, retaining the old declaration
# for --stream-source replays against the original base.
arm_declaration = "void arm_shared_runtime_cleanup(std::optional<std::array<std::uint8_t,16>> = {});"
if "shared_runtime_app_restore_dispatched" in functions:
    header = (args.repo / "src/stream.h").read_text()
    start = header.index("void arm_shared_runtime_cleanup(")
    arm_declaration = header[start:header.index(";", start) + 1]
process = (args.process_source or args.repo / "src/process.cpp").read_text()
terminate = function(process, "void proc_t::terminate(")
# Keep the production pause transition, ownership check, REVERT decision,
# app ID publication and final cleanup. Process and driver teardown are fakes.
transition = terminate[terminate.index("_app_metadata.begin_teardown();"):
                       terminate.index("_app_focus.reset();")]
ownership_start = terminate.index("_pipe.reset();") + len("_pipe.reset();")
owner_check = terminate.index("bool other_streaming_session_active =")
ownership = terminate[ownership_start:terminate.index("#ifdef _WIN32", owner_check)]
restore = terminate[terminate.index("if (should_dispatch_revert && skip_display_revert)"):
                    terminate.index("_active_client_uuid.clear();")]
publish = terminate[terminate.index("_app_id = -1;"):terminate.index("_app_metadata.publish(")]
tail = terminate.split(function(terminate, "if (needs_refresh)"), 1)[1]
retry = function((args.repo / "src/nvhttp.cpp").read_text(), "void cleanup_virtual_display_if_idle_locked()")
heartbeat = function((args.repo / "src/platform/windows/display_helper_v2/runtime_support.h").read_text(),
                     "class HeartbeatMonitor")
program = r'''
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "src/display_target_lease.h"
// Load the actual admission guard before selecting the fixture platform.
#include "src/host_stream_control.h"
#ifndef _WIN32
#define _WIN32 1
#endif
#undef __linux__
using namespace std::chrono_literals;
struct Log { template<class T> Log &operator<<(const T &) { return *this; } };
#define BOOST_LOG(level) Log{}
using GUID = std::array<std::uint8_t, 16>;
struct Uuid { std::uint8_t b8[16] {}; };
namespace fake {
  int dispatches = 0, removals = 0, platform_starts = 0, platform_stops = 0;
  int config_applies = 0, pending_clears = 0;
  bool watchdog = true, deferred_revert = false;
  bool dispatch_ok = true, queue_startup_on_revert = false;
  bool rtsp_pending = false, webrtc_active = false, webrtc_capture = false;
  unsigned rtsp_sessions = 0, webrtc_teardown = 0;
}
namespace config {
  struct DD { bool remove_virtual_display_after_restore = false; bool config_revert_on_disconnect = true; int paused_virtual_display_timeout_secs = 0; std::chrono::milliseconds config_revert_delay {}; };
  struct Video { DD dd; } video;
  void set_runtime_output_name_override(std::optional<std::string>) {}
  void clear_runtime_config_overrides() {}
  void apply_config_now() { ++fake::config_applies; }
  void maybe_apply_deferred() {}
  void mark_deferred_reload() {}
}
namespace proc {
  enum class rtsp_pause_e {ready,deferred,terminating};
  struct Proc {
    rtsp_pause_e rtsp_pause = rtsp_pause_e::ready;
    int app_id = 1;
    std::string _active_client_uuid = "game-client";
    std::uint64_t _active_client_vdd_identity_token = 42;
    int current_app_id() const { return app_id; }
    struct { void begin_teardown() {} } _app_metadata;
    void terminate(bool skip_display_revert = false, bool config_read_gate_held = false);
  } proc;
  void defer_display_revert() { fake::deferred_revert = true; }
  void clear_deferred_display_revert() { fake::deferred_revert = false; }
  bool consume_deferred_display_revert() { return std::exchange(fake::deferred_revert, false); }
}
namespace rtsp_stream {
  bool has_pending_launch_or_startup() { return fake::rtsp_pending; }
  unsigned session_count_no_cleanup() { return fake::rtsp_sessions; }
}
namespace webrtc_stream {
  unsigned teardown_session_count() { return fake::webrtc_teardown; }
  bool has_active_or_pending_sessions() { return fake::webrtc_active; }
  bool has_capture_active() { return fake::webrtc_capture; }
}
namespace remote_display_topology {
  struct Topology {
    unsigned identities = 1;
    bool restore_allowed = true;
    bool queue_startup_during_drain = false;
    bool release_pending = false;
    void release_all_normal_game_identities() {
      release_pending = display_target::leases().protected_output();
      if (release_pending) return;
      // A retained Remote Monitor keeps its role even on the same identity.
      identities = restore_allowed ? 0 : 1;
    }
    void release_normal_game_identity(const std::string &uuid, std::uint64_t token) {
      assert(uuid == "game-client" && token == 42 && identities > 0);
      --identities;
    }
    void release_drained_normal_game_identities() {
      if (release_pending) release_all_normal_game_identities();
      if (std::exchange(queue_startup_during_drain, false)) fake::rtsp_pending = true;
    }
    unsigned managed_client_identity_count() const { return identities; }
    bool physical_display_restore_allowed() const {
      return restore_allowed && !display_target::leases().protected_output();
    }
    bool generic_virtual_display_cleanup_allowed() const {
      return identities == 0 && !display_target::leases().protected_output();
    }
    std::vector<std::string> idle_normal_game_recovery_client_ids(bool) { return {}; }
  } topology;
  Topology &instance() { return topology; }
}
namespace VDISPLAY {
  Uuid virtualDisplayUuidFromStableId(const std::string &) { return {}; }
  void cancel_virtual_display_recovery_monitor(GUID) {}
  void cancel_all_virtual_display_recovery_monitors() {}
  void restorePhysicalHdrProfiles() {}
}
namespace display_helper_integration {
  enum class RevertOwnershipPolicy { AllOwnersMustRelease, RetainPausedNormalGame };
  enum class FinalRestoreDisplayPolicy { Retain, RemoveAfterRestore };
  FinalRestoreDisplayPolicy last_retention_policy = FinalRestoreDisplayPolicy::Retain;
  unsigned cleanup_cancellations = 0;
  void cancel_final_restore_display_removal() { ++cleanup_cancellations; }
  void clear_pending_apply() { ++fake::pending_clears; }
  void start_watchdog() { fake::watchdog = true; }
  void stop_watchdog() { fake::watchdog = false; }
  bool revert(bool = true, bool = false, bool = false, void * = nullptr,
              RevertOwnershipPolicy policy = RevertOwnershipPolicy::AllOwnersMustRelease,
              FinalRestoreDisplayPolicy retention = FinalRestoreDisplayPolicy::Retain) {
    last_retention_policy = retention;
    ++fake::dispatches;
    if (std::exchange(fake::queue_startup_on_revert, false)) fake::rtsp_pending = true;
    assert(remote_display_topology::topology.identities == 0 ||
           policy == RevertOwnershipPolicy::RetainPausedNormalGame);
    return fake::dispatch_ok;
  }
}
namespace nvhttp { void reconcile_remote_monitor_owners() {} }
namespace platf {
  void streaming_will_start() {
    ++fake::platform_starts;
    display_helper_integration::start_watchdog();
  }
  void streaming_will_stop() {
    ++fake::platform_stops;
    if (proc::proc.current_app_id() <= 0) display_helper_integration::stop_watchdog();
  }
  void rtss_set_sync_limiter_override(std::optional<int>) {}
  namespace virtual_display_cleanup {
    enum class revert_order_t { remove_before_restore };
    constexpr bool idle_stream_disengages_recovery_monitor(bool) { return true; }
    int idle_stream_cleanup_recovery_policy() { return 0; }
    bool run(std::string_view, bool, revert_order_t, bool,
             std::optional<std::array<std::uint8_t,16>>, int) { ++fake::removals; return true; }
  }
}
namespace stream::session {
  struct shared_runtime_finalize_context_t {
    bool ignore_current_rtsp_teardown = false, ignore_current_webrtc_teardown = false;
    bool apply_deferred_config = true, force_display_revert_when_idle = false;
    std::optional<std::array<std::uint8_t,16>> virtual_display_guid_bytes;
  };
  std::atomic_uint running_sessions {}, teardown_sessions {};
  bool shared_platform_started = true, shared_runtime_cleanup_armed = true;
  bool shared_runtime_app_restore_dispatched = false;
  bool shared_runtime_force_display_revert_when_idle = false;
  bool shared_runtime_paused_restore_dispatched = false;
  std::optional<std::array<std::uint8_t,16>> shared_runtime_virtual_display_guid_bytes;
  std::atomic_uint64_t g_paused_display_cleanup_generation {};
  ''' + arm_declaration + r'''
  void clear_deferred_stream_start_actions() {}
  void schedule_paused_display_cleanup(std::chrono::seconds, std::string_view, bool,
                                      std::optional<std::array<std::uint8_t,16>>) { ++fake::removals; }
  bool finalize_shared_runtime_if_idle(std::string_view, const shared_runtime_finalize_context_t & = {});
  bool has_capture_runtime_owner(const shared_runtime_finalize_context_t & = {});
  bool has_shared_runtime_owner(const shared_runtime_finalize_context_t & = {});
''' + functions + r'''
}
namespace proc {
  void Proc::terminate(bool skip_display_revert, bool config_read_gate_held) {
    const bool has_run = app_id > 0, should_dispatch_revert = has_run;
    auto &_app_id = app_id;
''' + transition + ownership + restore + publish + tail + r'''
}
namespace nvhttp {
  bool has_stream_session_activity_or_display_cleanup() {
    return stream::session::has_capture_runtime_owner({});
  }
  void cleanup_virtual_display_state(bool) { ++fake::removals; }
''' + retry + r'''

}
struct IClock {
  std::chrono::steady_clock::time_point time {};
  auto now() const { return time; }
};
''' + heartbeat + r''';

// Replay the reported 21 s startup after APPLY and 12 minutes of helper time.
// Model successful IPC at the active watchdog's five-second ping interval.
int heartbeat_timeout_seconds(bool watchdog_running) {
  IClock clock;
  HeartbeatMonitor monitor(clock);
  monitor.arm();
  for (int elapsed = 1; elapsed <= 720; ++elapsed) {
    clock.time += 1s;
    if (watchdog_running && elapsed >= 21 && (elapsed - 21) % 5 == 0) monitor.record_ping();
    if (monitor.check_timeout()) return elapsed;
  }
  return 0;
}

void reset() {
  fake::dispatches = fake::removals = fake::platform_starts = fake::platform_stops = 0;
  fake::config_applies = fake::pending_clears = 0;
  fake::watchdog = true;
  fake::deferred_revert = false;
  fake::dispatch_ok = true;
  fake::queue_startup_on_revert = fake::rtsp_pending = fake::webrtc_active = fake::webrtc_capture = false;
  fake::rtsp_sessions = fake::webrtc_teardown = 0;
  remote_display_topology::topology = {};
  config::video = {}; proc::proc = {};
  stream::session::running_sessions = stream::session::teardown_sessions = 0;
  stream::session::shared_platform_started = true;
  stream::session::shared_runtime_cleanup_armed = true;
  stream::session::shared_runtime_app_restore_dispatched = false;
  stream::session::shared_runtime_paused_restore_dispatched = false;
  stream::session::shared_runtime_force_display_revert_when_idle = false;
  stream::session::shared_runtime_virtual_display_guid_bytes.reset();
}
int main() {
  using namespace stream::session;
  assert(heartbeat_timeout_seconds(false) == 150);
  for (bool revert_on_disconnect : {true, false}) {
    reset();
    config::video.dd.config_revert_on_disconnect = revert_on_disconnect;
    shared_runtime_finalize_context_t pause {};
    pause.virtual_display_guid_bytes = GUID {1};
    assert(!finalize_shared_runtime_if_idle("pause", pause));
    assert(shared_runtime_virtual_display_guid_bytes == pause.virtual_display_guid_bytes);
    assert(fake::watchdog && fake::platform_stops == 0);
    assert(fake::dispatches == int(revert_on_disconnect));
    proc::proc.terminate();
    assert(remote_display_topology::topology.identities == 0);
    assert(!fake::watchdog);
    assert(fake::dispatches == int(revert_on_disconnect) + 1);
    const bool runtime_released = !shared_platform_started && !shared_runtime_cleanup_armed &&
      !shared_runtime_virtual_display_guid_bytes && !shared_runtime_paused_restore_dispatched;

    // Launch in the same host process, without /cancel or a cleanup retry.
    proc::proc = {};
    remote_display_topology::topology.identities = 1;
    start_shared_platform_if_needed();
    const int timeout = heartbeat_timeout_seconds(fake::watchdog);
    if (timeout) std::cerr << "Next stream heartbeat expired " << timeout << " s after APPLY\n";
    assert(timeout == 0);
    assert(runtime_released && fake::platform_stops == 1);
    assert(fake::config_applies == 1 && fake::pending_clears == 1);
    assert(fake::watchdog && fake::platform_starts == 1);
    start_shared_platform_if_needed();
    assert(fake::watchdog && fake::platform_starts == 1);
  }
  reset();
  fake::watchdog = false;
  start_shared_platform_if_needed();
  assert(fake::watchdog && fake::platform_starts == 0);

  {
    const display_target::descriptor_t target {
      display_target::platform_e::windows_device,
      display_target::kind_e::physical,
      "DISPLAY-LEASED"
    };
    const display_target::mode_t mode {1920, 1080, 60000, false};
    auto protected_target = display_target::leases().acquire(
      "paused-restore-test", 1, target, mode,
      [&](const display_target::descriptor_t &requested) -> std::optional<display_target::observation_t> {
        return display_target::observation_t {requested, mode, "\\\\.\\DISPLAY1", {}};
      });
    assert(protected_target);
    reset();
    proc::proc._active_client_vdd_identity_token = 0;
    assert(!finalize_shared_runtime_if_idle("borrowed-output", {}));
    proc::proc.terminate();
    assert(fake::dispatches == 0 && fake::removals == 0 && fake::platform_stops == 0);
    assert(shared_runtime_cleanup_armed && fake::watchdog && fake::deferred_revert);
    display_target::leases().release("paused-restore-test", 1);
    assert(!finalize_shared_runtime_if_idle("borrower-still-capturing"));
    protected_target.hold.reset();
    assert(finalize_shared_runtime_if_idle("borrower-released"));
    assert(fake::dispatches == 1 && fake::platform_stops == 1 && !fake::watchdog);
  }

  // A pause without a per-client reservation releases scheduling but keeps
  // the watchdog. Resume arms cleanup before RTSP admission can fail.
  reset();
  proc::proc._active_client_vdd_identity_token = 0;
  remote_display_topology::topology.identities = 0;
  assert(finalize_shared_runtime_if_idle("pause", {}));
  assert(!shared_platform_started && fake::watchdog && fake::platform_stops == 1);
  arm_shared_runtime_cleanup();
  proc::proc.terminate();
  assert(!shared_runtime_cleanup_armed && !fake::watchdog);
  assert(fake::platform_stops == 1 && fake::dispatches == 2);
  start_shared_platform_if_needed();
  assert(fake::watchdog && fake::platform_starts == 1);

  // An RTSP worker can be queued after the first app-exit ownership check.
  // A deferred finalizer must not fall through to standalone app cleanup.
  for (bool replaced : {false, true}) {
    reset();
    config::video.dd.config_revert_on_disconnect = false;
    remote_display_topology::topology.queue_startup_during_drain = true;
    proc::proc.terminate();
    assert(fake::rtsp_pending && shared_runtime_cleanup_armed && fake::watchdog);
    assert(fake::deferred_revert && fake::dispatches == 0 && fake::config_applies == 0);
    // A replacement clears the app request in execute(). If it then exits
    // without requesting a restore, no earlier forced REVERT may survive.
    if (replaced) proc::clear_deferred_display_revert();
    fake::rtsp_pending = false;
    assert(finalize_shared_runtime_if_idle("rtsp_startup_finished", {}));
    assert(fake::dispatches == int(!replaced) && fake::config_applies == 1 && !fake::watchdog);
    assert(!fake::deferred_revert && !shared_runtime_cleanup_armed);
  }

  // Resume can reserve a per-client display after the original launch.
  // The paused app never received that token through proc_t::execute().
  reset();
  proc::proc._active_client_vdd_identity_token = 0;
  assert(!finalize_shared_runtime_if_idle("resumed-game-pause", {}));
  proc::proc.terminate();
  assert(remote_display_topology::topology.identities == 0);
  assert(!shared_runtime_cleanup_armed && !fake::watchdog && fake::platform_stops == 1);
  assert(fake::dispatches == 2 && fake::config_applies == 1);
  start_shared_platform_if_needed();
  assert(fake::watchdog && fake::platform_starts == 1);

  for (std::string_view owner : {"rtsp-startup", "webrtc", "monitor", "replacement", "launch"}) {
    reset();
    proc::proc._active_client_vdd_identity_token = 0;
    fake::rtsp_pending = owner == "rtsp-startup";
    fake::webrtc_capture = owner == "webrtc";
    remote_display_topology::topology.restore_allowed = owner != "monitor";
    proc::proc.terminate(owner == "replacement", owner == "launch");
    assert(remote_display_topology::topology.identities == 1);
    assert(shared_runtime_cleanup_armed && fake::watchdog && !fake::dispatches);
  }

  // Resume reserved the display, then the app exited before the last owner
  // drained. No proc_t token exists to mark the game role for release.
  for (std::string_view owner : {"rtsp-startup", "webrtc", "rtsp-join", "cancel"}) {
    reset();
    config::video.dd.config_revert_on_disconnect = false;
    proc::proc._active_client_vdd_identity_token = 0;
    fake::rtsp_pending = owner == "rtsp-startup";
    fake::webrtc_capture = owner == "webrtc";
    teardown_sessions = owner == "rtsp-join";
    if (owner == "cancel") proc::proc.rtsp_pause = proc::rtsp_pause_e::terminating;
    proc::proc.terminate();
    assert(fake::deferred_revert && fake::watchdog && fake::dispatches == 0);
    if (owner != "cancel") assert(!finalize_shared_runtime_if_idle("peer-active"));
    assert(remote_display_topology::topology.identities == 1);
    fake::rtsp_pending = fake::webrtc_capture = false;
    shared_runtime_finalize_context_t context {};
    context.ignore_current_rtsp_teardown = owner == "rtsp-join";
    assert(finalize_shared_runtime_if_idle("owner-released", context));
    assert(remote_display_topology::topology.identities == 0);
    assert(!fake::deferred_revert && fake::dispatches == 1 && fake::platform_stops == 1);
    assert(!fake::watchdog && !shared_runtime_cleanup_armed);
  }

  // A replacement that adopts the reservation before the transport drains
  // keeps its display, even after it pauses without any capture references.
  reset();
  config::video.dd.config_revert_on_disconnect = false;
  proc::proc._active_client_vdd_identity_token = 0;
  fake::rtsp_pending = true;
  proc::proc.terminate();
  proc::proc = {};
  proc::clear_deferred_display_revert();
  fake::rtsp_pending = false;
  assert(!finalize_shared_runtime_if_idle("replacement-paused"));
  assert(remote_display_topology::topology.identities == 1 && fake::watchdog && !fake::dispatches);

  // The original launch token only releases its own role. A separate
  // Resume reservation must also drain, while the monitor stays protected.
  reset();
  remote_display_topology::topology.identities = 3;
  remote_display_topology::topology.restore_allowed = false;
  proc::proc.terminate();
  assert(remote_display_topology::topology.identities == 1);
  assert(fake::deferred_revert && fake::watchdog && !fake::dispatches);
  remote_display_topology::topology.identities = 0;
  remote_display_topology::topology.restore_allowed = true;
  nvhttp::cleanup_virtual_display_if_idle_locked();
  assert(!fake::watchdog && fake::dispatches == 1 && fake::platform_stops == 1);

  // A failed helper dispatch must not leave platform scheduling latched.
  reset();
  fake::dispatch_ok = false;
  proc::proc.terminate();
  assert(!finalize_shared_runtime_if_idle("retry", {}));
  assert(fake::dispatches == 1 && fake::platform_stops == 1 && !fake::watchdog);
  start_shared_platform_if_needed();
  assert(fake::watchdog && fake::platform_starts == 1);

  // /cancel owns the subsequent finalization. A replacement skips REVERT,
  // and launch failure under the config read gate cannot apply config here.
  reset();
  proc::proc.rtsp_pause = proc::rtsp_pause_e::terminating;
  proc::proc.terminate();
  assert(shared_runtime_cleanup_armed && fake::platform_stops == 0);
  nvhttp::cleanup_virtual_display_if_idle_locked();
  assert(!shared_runtime_cleanup_armed && fake::platform_stops == 1);
  reset();
  proc::proc.terminate(true);
  assert(fake::platform_stops == 0 && fake::dispatches == 0 && fake::watchdog);
  reset();
  proc::proc.terminate(false, true);
  assert(fake::platform_stops == 0 && fake::config_applies == 0);

  // An app without an armed stream still uses the direct REVERT path.
  reset();
  proc::proc._active_client_vdd_identity_token = 0;
  remote_display_topology::topology.identities = 0;
  shared_runtime_cleanup_armed = shared_platform_started = false;
  proc::proc.terminate();
  assert(fake::dispatches == 1 && fake::config_applies == 1 && !fake::watchdog);

  // A queued startup may abort while the helper is restoring the desktop.
  // Neither retry the successful app REVERT nor remove its display early.
  for (bool revert_on_disconnect : {true, false}) {
    for (bool rearmed : {false, true}) {
      reset();
      proc::proc._active_client_vdd_identity_token = 0;
      remote_display_topology::topology.identities = 0;
      config::video.dd.config_revert_on_disconnect = revert_on_disconnect;
      assert(finalize_shared_runtime_if_idle("pause"));
      const int expected_dispatches = fake::dispatches + 1;
      const int prior_removals = fake::removals;
      if (rearmed) arm_shared_runtime_cleanup();
      fake::queue_startup_on_revert = true;
      proc::proc.terminate();
      assert(fake::rtsp_pending && fake::dispatches == expected_dispatches && !fake::deferred_revert);
      assert(!finalize_shared_runtime_if_idle("startup-pending"));
      fake::rtsp_pending = false;
      finalize_shared_runtime_if_idle("startup-aborted");
      assert(fake::dispatches == expected_dispatches && fake::removals == prior_removals);
      assert(!shared_runtime_cleanup_armed && !fake::watchdog);
      assert(fake::config_applies == 1 && fake::platform_stops == 1);
      proc::proc = {};
      start_shared_platform_if_needed();
      assert(fake::watchdog && heartbeat_timeout_seconds(fake::watchdog) == 0);
    }
  }

  // A new launch or an explicit restore request supersedes the prior dispatch.
  for (std::string_view next : {"launch", "stream", "app", "forced"}) {
    reset();
    shared_runtime_cleanup_armed = shared_platform_started = false;
    fake::queue_startup_on_revert = true;
    proc::proc.terminate();
    assert(fake::rtsp_pending && fake::dispatches == 1);
    fake::rtsp_pending = false;
    config::video.dd.config_revert_on_disconnect = next == "launch" || next == "stream";
    if (next == "launch") arm_shared_runtime_cleanup(GUID {1});
    if (next == "stream") start_shared_platform_if_needed();
    if (next == "app") proc::defer_display_revert();
    shared_runtime_finalize_context_t context {};
    context.force_display_revert_when_idle = next == "forced";
    assert(finalize_shared_runtime_if_idle("next-disconnect", context));
    assert(fake::dispatches == 2 && !fake::watchdog && !fake::deferred_revert);
  }

  // Resume can apply a new display generation before admission. If helper
  // startup fails while an RTSP worker queues, that generation stays live
  // until the worker drains and the pending app restore can run again.
  for (std::string_view scenario : {"idle", "queued", "rearmed", "owner-release", "replacement"}) {
    reset();
    proc::proc._active_client_vdd_identity_token = 0;
    remote_display_topology::topology.identities = 0;
    config::video.dd.config_revert_on_disconnect = false;
    assert(finalize_shared_runtime_if_idle("pause"));
    assert(fake::watchdog && !shared_runtime_cleanup_armed && !fake::dispatches);
    if (scenario != "idle" && scenario != "queued") arm_shared_runtime_cleanup();
    const bool queued = scenario != "idle";
    fake::dispatch_ok = false;
    fake::queue_startup_on_revert = queued;
    if (scenario == "owner-release") {
      fake::webrtc_capture = true;
      proc::proc.terminate();
      fake::webrtc_capture = false;
      nvhttp::cleanup_virtual_display_if_idle_locked();
      assert(fake::removals == 0);
    } else {
      proc::proc.terminate();
    }
    assert(fake::watchdog == queued && fake::dispatches == 1 && fake::platform_stops == 1);
    assert(fake::config_applies == int(!queued));
    if (queued) {
      assert(shared_runtime_cleanup_armed && fake::deferred_revert);
      assert(!finalize_shared_runtime_if_idle("startup-pending"));
      assert(fake::dispatches == 1);
      if (scenario == "replacement") proc::clear_deferred_display_revert();
      fake::rtsp_pending = false;
      // The helper can remain offline. Once idle, even that failed retry
      // retires the abandoned generation and permits the watchdog to stop.
      fake::dispatch_ok = scenario != "queued";
      assert(finalize_shared_runtime_if_idle("startup-aborted"));
      assert(!fake::deferred_revert && fake::dispatches == (scenario == "replacement" ? 1 : 2));
      assert(!fake::watchdog && fake::platform_stops == 1 && fake::config_applies == 1);
    }
  }

  reset();
  remote_display_topology::topology.identities = 0;
  proc::proc.rtsp_pause = proc::rtsp_pause_e::deferred;
  config::video.dd.config_revert_on_disconnect = false;
  shared_runtime_finalize_context_t replacement_context {};
  replacement_context.force_display_revert_when_idle = true;
  assert(!finalize_shared_runtime_if_idle("input-replacement", replacement_context));
  assert(shared_runtime_cleanup_armed && fake::dispatches == 0 && fake::platform_stops == 0);
  proc::proc.app_id = 0;
  proc::proc.rtsp_pause = proc::rtsp_pause_e::terminating;
  assert(finalize_shared_runtime_if_idle("replacement-rejected", {}));
  assert(!shared_runtime_cleanup_armed && fake::dispatches == 1 && fake::platform_stops == 1);
  reset();
  config::video.dd.remove_virtual_display_after_restore = true;
  assert(!finalize_shared_runtime_if_idle("pause-retains", {}));
  assert(display_helper_integration::last_retention_policy == display_helper_integration::FinalRestoreDisplayPolicy::Retain);
  reset();
  config::video.dd.remove_virtual_display_after_restore = true;
  proc::proc.app_id = 0;
  remote_display_topology::topology.identities = 0;
  assert(finalize_shared_runtime_if_idle("final-removes", {}));
  assert(display_helper_integration::last_retention_policy == display_helper_integration::FinalRestoreDisplayPolicy::RemoveAfterRestore);
  reset();
  assert(!finalize_shared_runtime_if_idle("pause", {}));
  assert(fake::dispatches == 1); // fails on the unchanged current-master function
  assert(fake::removals == 0 && fake::platform_stops == 0 && fake::config_applies == 0);
  assert(remote_display_topology::topology.identities == 1 && shared_runtime_cleanup_armed);
  assert(!finalize_shared_runtime_if_idle("retry", {}));
  assert(fake::dispatches == 1);
  start_shared_platform_if_needed(); // Resume re-arms only the next idle boundary.
  assert(!finalize_shared_runtime_if_idle("pause-again", {}));
  assert(fake::dispatches == 2);
  reset(); fake::dispatch_ok = false;
  assert(!finalize_shared_runtime_if_idle("failed", {}));
  fake::dispatch_ok = true;
  assert(!finalize_shared_runtime_if_idle("retry", {}));
  assert(fake::dispatches == 2 && fake::removals == 0);
  reset(); fake::dispatch_ok = false;
  assert(!finalize_shared_runtime_if_idle("failed", {}));
  fake::dispatch_ok = true;
  nvhttp::cleanup_virtual_display_if_idle_locked();
  assert(fake::dispatches == 2 && fake::removals == 0);
  nvhttp::cleanup_virtual_display_if_idle_locked();
  assert(fake::dispatches == 2 && fake::removals == 0);
  for (int gate = 0; gate < 9; ++gate) {
    reset();
    switch (gate) {
      case 0: config::video.dd.config_revert_on_disconnect = false; break;
      case 1:
        remote_display_topology::topology.identities = 2;
        remote_display_topology::topology.restore_allowed = false;
        break;
      case 2: fake::rtsp_pending = true; break;
      case 3: fake::rtsp_sessions = 1; break;
      case 4: running_sessions = 1; break;
      case 5: teardown_sessions = 1; break;
      case 6: fake::webrtc_active = true; break;
      case 7: fake::webrtc_capture = true; break;
      case 8: fake::webrtc_teardown = 1; break;
    }
    assert(!finalize_shared_runtime_if_idle("blocked", {}));
    assert(fake::dispatches == 0 && fake::removals == 0 && fake::platform_stops == 0);
    if (gate != 0) {
      // Keep either a Remote Monitor (1) or the indicated transport (2-8).
      proc::proc.terminate();
      assert(fake::deferred_revert && shared_runtime_cleanup_armed && fake::watchdog);
      assert(fake::dispatches == 0 && fake::platform_stops == 0 && fake::config_applies == 0);
    }
  }
  // The ending transport may exclude its own teardown reservation, while any
  // other tearing-down owner must still block physical restoration.
  reset(); teardown_sessions = 1;
  shared_runtime_finalize_context_t context; context.ignore_current_rtsp_teardown = true;
  assert(!finalize_shared_runtime_if_idle("own-teardown", context));
  assert(fake::dispatches == 1);
  reset(); teardown_sessions = 2;
  assert(!finalize_shared_runtime_if_idle("peer-teardown", context));
  assert(fake::dispatches == 0);
  reset(); remote_display_topology::topology.identities = 0; proc::proc.app_id = 0;
  assert(finalize_shared_runtime_if_idle("terminal", {}));
  assert(fake::dispatches == 1 && fake::platform_stops == 1 && !shared_runtime_cleanup_armed);
  std::cout << "paused physical restore: production finalizer cases passed\n";
}
'''
with tempfile.TemporaryDirectory(prefix="paused-display-restore-") as tmp:
    path = Path(tmp)
    (path / "test.cpp").write_text(program)
    subprocess.run([args.compiler, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-UNDEBUG",
                    "-pthread", "-I", str(args.repo),
                    str(path / "test.cpp"), "-o", str(path / "test")], check=True)
    subprocess.run([str(path / "test")], check=True)
