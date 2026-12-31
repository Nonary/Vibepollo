"""Execute the production Windows finalizer with recording platform collaborators.

The actual capture-owner predicate and finalizer are compiled. Windows IPC,
app/config state, and topology ownership are controlled boundaries. Coordinator
role/refcount behavior is separately exercised by test_remote_display_topology.
Source overrides permit before-fix controls without changing the checkout.
"""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--repo", type=Path, default=Path(__file__).resolve().parents[2])
parser.add_argument("--stream-source", type=Path)
parser.add_argument("--nvhttp-source", type=Path)
parser.add_argument("--compiler", default="g++")
args = parser.parse_args()


def function(source, signature):
    tokens = re.findall(r"[A-Za-z_]\w*|::|[^\w\s]", signature)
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
    "void start_shared_platform_if_needed()",
    "static void request_stop(session_t &session, const stop_reason_e reason)",
    "bool finalize_shared_runtime_if_idle(",
])
nvhttp_source = (args.nvhttp_source or args.repo / "src/nvhttp.cpp").read_text()
retry = function(nvhttp_source, "void cleanup_virtual_display_if_idle_locked()")
admission_start = nvhttp_source.index("    if (!session_admitted) {")
admission_end = nvhttp_source.index("#if defined(_WIN32) || defined(__linux__)", admission_start)
resume_admission = nvhttp_source[admission_start:admission_end]
program = r'''
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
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
  int config_applies = 0, pending_clears = 0, idle_notifications = 0, owner_refreshes = 0;
  bool dispatch_ok = true, rtsp_pending = false, webrtc_active = false, webrtc_capture = false;
  unsigned rtsp_sessions = 0, webrtc_teardown = 0;
  bool running_rtsp_input_only = false, pending_rtsp_input_only = false;
}
namespace config {
  struct DD { bool remove_virtual_display_after_restore = false; bool config_revert_on_disconnect = true; int paused_virtual_display_timeout_secs = 0; std::chrono::milliseconds config_revert_delay {}; };
  struct Video { DD dd; } video;
  void set_runtime_output_name_override(std::optional<std::string>) {}
  void clear_runtime_config_overrides() {}
  void apply_config_now() { ++fake::config_applies; }
  void maybe_apply_deferred() {}
}
namespace proc {
  struct Proc { int app_id = 1; int current_app_id() const { return app_id; } } proc;
  bool consume_deferred_display_revert() { return false; }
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
    void release_drained_normal_game_identities() {}
    unsigned managed_client_identity_count() const { return identities; }
    bool physical_display_restore_allowed() const { return restore_allowed; }
    bool generic_virtual_display_cleanup_allowed() const { return identities == 0; }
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
  void notify_stream_owner_idle() {
    const bool video = (fake::rtsp_sessions && !fake::running_rtsp_input_only) ||
                       (fake::rtsp_pending && !fake::pending_rtsp_input_only) ||
                       fake::webrtc_active;
    if (!video) ++fake::idle_notifications;
  }
  void refresh_watchdog_owner() { ++fake::owner_refreshes; }
  bool revert(bool, bool = false, bool = false, void * = nullptr,
              RevertOwnershipPolicy policy = RevertOwnershipPolicy::AllOwnersMustRelease,
              FinalRestoreDisplayPolicy retention = FinalRestoreDisplayPolicy::Retain) {
    last_retention_policy = retention;
    ++fake::dispatches;
    assert(remote_display_topology::topology.identities == 0 ||
           policy == RevertOwnershipPolicy::RetainPausedNormalGame);
    return fake::dispatch_ok;
  }
}
namespace nvhttp { void reconcile_remote_monitor_owners() {} }
namespace platf {
  void streaming_will_start() { ++fake::platform_starts; }
  void streaming_will_stop() { ++fake::platform_stops; }
  void rtss_set_sync_limiter_override(std::optional<int>) {}
  namespace virtual_display_cleanup {
    enum class revert_order_t { remove_before_restore };
    constexpr bool idle_stream_disengages_recovery_monitor(bool) { return true; }
    int idle_stream_cleanup_recovery_policy() { return 0; }
    bool run(std::string_view, bool, revert_order_t, bool,
             std::optional<std::array<std::uint8_t,16>>, int) { ++fake::removals; return true; }
  }
}
namespace input { void reset(int) {} }
namespace stream::session {
  enum class state_e { RUNNING, STOPPING };
  enum class stop_reason_e { none, abrupt };
  void while_starting_do_nothing(const std::atomic<state_e> &) {}
  struct session_t {
    struct Event { void raise(bool) {} } event;
    Event *shutdown_event = &event;
    std::atomic<state_e> state {state_e::RUNNING};
    std::atomic<stop_reason_e> stop_reason {stop_reason_e::none};
    int input = 0;
    bool input_only = false;
  };
  struct shared_runtime_finalize_context_t {
    bool ignore_current_rtsp_teardown = false, ignore_current_webrtc_teardown = false;
    bool apply_deferred_config = true, force_display_revert_when_idle = false;
    std::optional<std::array<std::uint8_t,16>> virtual_display_guid_bytes;
  };
  std::atomic_uint running_sessions {}, teardown_sessions {};
  bool shared_platform_started = true, shared_runtime_cleanup_armed = true;
  bool shared_runtime_force_display_revert_when_idle = false;
  bool shared_runtime_paused_restore_dispatched = false;
  std::optional<std::array<std::uint8_t,16>> shared_runtime_virtual_display_guid_bytes;
  std::atomic_uint64_t g_paused_display_cleanup_generation {};
  void arm_shared_runtime_cleanup(std::optional<std::array<std::uint8_t,16>> = {}) { shared_runtime_cleanup_armed = true; }
  void clear_deferred_stream_start_actions() {}
  void schedule_paused_display_cleanup(std::chrono::seconds, std::string_view, bool,
                                      std::optional<std::array<std::uint8_t,16>>) { ++fake::removals; }
  bool finalize_shared_runtime_if_idle(std::string_view, const shared_runtime_finalize_context_t & = {});
''' + functions + r'''
}
namespace nvhttp {
  bool has_stream_session_activity_or_display_cleanup() {
    return stream::session::has_capture_runtime_owner({});
  }
  void cleanup_virtual_display_state(bool) { ++fake::removals; }
''' + retry + r'''
  void complete_resume_admission(bool session_admitted, [[maybe_unused]] bool no_active_sessions,
                                 [[maybe_unused]] bool retained_game_output_ready, [[maybe_unused]] bool is_input_only) {
    struct Response {
      void put(const char *, int) {}
      void put(const char *, const char *) {}
    } tree;
    const bool retained_recovery_pending = false;
''' + resume_admission + r'''
  }
}
void reset() {
  fake::dispatches = fake::removals = fake::platform_starts = fake::platform_stops = 0;
  fake::config_applies = fake::pending_clears = fake::idle_notifications = fake::owner_refreshes = 0;
  fake::dispatch_ok = true; fake::rtsp_pending = fake::webrtc_active = fake::webrtc_capture = false;
  fake::rtsp_sessions = fake::webrtc_teardown = 0;
  fake::running_rtsp_input_only = fake::pending_rtsp_input_only = false;
  remote_display_topology::topology = {};
  config::video = {}; proc::proc.app_id = 1;
  stream::session::running_sessions = stream::session::teardown_sessions = 0;
  stream::session::shared_platform_started = true;
  stream::session::shared_runtime_cleanup_armed = true;
  stream::session::shared_runtime_paused_restore_dispatched = false;
  stream::session::shared_runtime_force_display_revert_when_idle = false;
}
int main() {
  using namespace stream::session;
  for (int owner = 0; owner < 5; ++owner) {
    reset();
    config::video.dd.config_revert_on_disconnect = false;
    switch (owner) {
      case 0: fake::rtsp_sessions = 1; fake::running_rtsp_input_only = true; break;
      case 1: fake::rtsp_pending = true; fake::pending_rtsp_input_only = true; break;
      case 2: fake::rtsp_sessions = 1; break;
      case 3: fake::rtsp_pending = true; break;
      case 4: fake::webrtc_active = true; break;
    }
    session_t leaving_video;
    request_stop(leaving_video, stop_reason_e::abrupt);
    assert(leaving_video.state == state_e::STOPPING);
    assert(fake::idle_notifications == (owner < 2 ? 1 : 0));
    assert(fake::dispatches == 0 && fake::platform_stops == 0);
  }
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
    assert(!finalize_shared_runtime_if_idle("borrowed-output", {}));
    assert(fake::dispatches == 1 && fake::removals == 0 && fake::platform_stops == 0);
    assert(display_helper_integration::last_retention_policy == display_helper_integration::FinalRestoreDisplayPolicy::Retain);
    display_target::leases().release("paused-restore-test", 1);
  }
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
  start_shared_platform_if_needed();
  assert(fake::owner_refreshes == 1 && fake::platform_starts == 0);
  nvhttp::complete_resume_admission(false, true, true, false);
  nvhttp::complete_resume_admission(true, false, true, false);
  nvhttp::complete_resume_admission(true, true, false, false);
  nvhttp::complete_resume_admission(true, true, true, true);
  assert(fake::owner_refreshes == 1);
  nvhttp::complete_resume_admission(true, true, true, false);
  assert(fake::owner_refreshes == 2);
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
      case 1: remote_display_topology::topology.restore_allowed = false; break;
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
    // Running or pending video owns the display. The teardown and restore
    // gates can hold shared resources after ownership has ended.
    assert(fake::idle_notifications == (gate == 2 || gate == 3 || gate == 6 ? 0 : 1));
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
