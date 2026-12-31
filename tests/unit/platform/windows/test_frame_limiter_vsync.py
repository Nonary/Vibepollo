"""Exercise the Windows limiter lifecycle with fake driver/RTSS boundaries.

Run with Python and g++ on Linux; the production orchestrator, cap retry and
public headers are compiled unchanged. No NVIDIA profile or RTSS process is touched.
An optional repository path and source override allow before/after checks.
"""

import pathlib
import subprocess
import sys
import tempfile

root = pathlib.Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[4]


def between(source, start, end):
    """Take exact production call-site statements, with unambiguous boundaries."""
    assert source.count(start) == 1, start
    return source.split(start, 1)[1].split(end, 1)[0]


stream = (root / "src/stream.cpp").read_text()
webrtc = (root / "src/webrtc_stream.cpp").read_text()
process = (root / "src/process.cpp").read_text()
nvcp = (root / "src/platform/windows/frame_limiter_nvcp.cpp").read_text()
cap_retry_signature = "bool retry_frame_limit(int fps, bool apply_frame_limit) {"
cap_retry = cap_retry_signature + between(nvcp, cap_retry_signature, "\n\n  void streaming_stop() {")
cap_restore_check = between(nvcp, '<< " profile settings";\n', "        auto append_unique_profile =")
# Compile the actual Windows release/join statements as well as the provider
# orchestrator. This catches a correct suspend API left unwired in either protocol.
rtsp_release = "const bool shared_runtime_still_owned =" + between(
    stream, "const bool shared_runtime_still_owned =", "#else"
)
webrtc_release = between(
    between(webrtc, "if (teardown.capture_was_active) {", "#elif defined(__linux__)"),
    "#ifdef _WIN32", "#elif"
)
secondary_join = between(
    between(stream, "if (first_rtsp_session && !first_frame_limiter_session) {", "#else"),
    "#ifdef _WIN32", "#else"
)
application_end = "_app_id = -1;" + between(
    between(process, "\n    _app_id = -1;", "\n    _app_name.clear();"),
    "#ifdef _WIN32", "#endif"
)

with tempfile.TemporaryDirectory(prefix="frame-limiter-vsync-test-") as directory:
    directory_path = pathlib.Path(directory)

    def put(name, text):
        path = directory_path / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)

    put('src/config.h',r'''
#pragma once
#include <cstdint>
#include <string>
namespace config {
 struct limiter_t { bool enable=false; std::string provider="auto"; bool disable_vsync=false; std::uint32_t fps_limit_millihz=0; }; inline limiter_t frame_limiter;
 struct rtss_t { bool allow_virtual_display_override=false; std::string frame_limit_type="async"; }; inline rtss_t rtss;
 struct video_t { std::string capture, adapter_name, adapter_pnp_id; }; inline video_t video;
 inline std::string output;
 inline bool sync_override=false, provider_override=false;
 inline std::string get_active_output_name() { return output; }
 inline bool has_runtime_config_override(const char *key) {
  return std::string(key)=="rtss_frame_limit_type" ? sync_override : provider_override;
 }
}
''')
    put('src/thread_pool.h',r'''
#pragma once
#include <cassert>
#include <functional>
#include <utility>

namespace thread_pool_util {
 struct ThreadPool {
  inline static std::function<void()> pending_retry;

  explicit ThreadPool(int workers) { assert(workers == 1); }

  template<class Callback, class Duration>
  void pushDelayed(Callback callback, Duration) {
   assert(!pending_retry);
   pending_retry = std::move(callback);
  }

  static void run_retry() {
   assert(pending_retry);
   auto retry = std::exchange(pending_retry, {});
   retry();
  }
 };
}
''')
    put('src/logging.h',r'''
#pragma once
struct null_log { template<class T> null_log& operator<<(const T&) { return *this; } };
#define BOOST_LOG(level) null_log{}
''')
    put('src/platform/windows/misc.h',r'''
#pragma once
#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>
namespace platf {
 inline bool is_running_as_system() { return false; }
 struct gpu { std::string name, pnp; std::uint32_t vendor_id; int memory; };
 inline const gpu nvidia{"NVIDIA", "nv-id", 0x10de, 8192}, amd{"AMD", "amd-id", 0x1002, 512}, intel{"Intel", "intel-id", 0x8086, 512};
 inline std::vector<gpu> gpus{nvidia};
 inline std::string output_adapter="NVIDIA", automatic_output="display";
 enum class adapter_resolution_status_e {resolved, not_found, unknown, ambiguous};
 inline auto configured_failure=adapter_resolution_status_e::resolved;
 struct adapter_resolution_t {
  adapter_resolution_status_e status=adapter_resolution_status_e::unknown;
  std::string description;
  std::uint32_t vendor_id=0;
  explicit operator bool() const { return status==adapter_resolution_status_e::resolved; }
 };
 inline std::string_view adapter_resolution_status_name(adapter_resolution_status_e) { return "test"; }
 inline std::vector<gpu> enumerate_gpus() { return gpus; }
 inline bool has_nvidia_gpu() {
  for (const auto& item:gpus) if(item.vendor_id==0x10de) return true;
  return false;
 }
 inline adapter_resolution_t resolve_adapter(std::string_view name, std::string_view pnp) {
  if (configured_failure!=adapter_resolution_status_e::resolved) return {configured_failure};
  for (const auto& item:gpus) if(pnp.empty() ? item.name==name : item.pnp==pnp)
   return {adapter_resolution_status_e::resolved,item.name,item.vendor_id};
  return {adapter_resolution_status_e::not_found};
 }
 inline adapter_resolution_t resolve_output_adapter(std::string_view output) {
  return output.empty() ? adapter_resolution_t{} : resolve_adapter(output_adapter,{});
 }
 inline adapter_resolution_t resolve_preferred_render_adapter(std::string_view, std::string_view) {
  if(gpus.empty()) return {};
  const auto& item=*std::max_element(gpus.begin(),gpus.end(),[](const auto& a,const auto& b){ return a.memory<b.memory; });
  return {adapter_resolution_status_e::resolved,item.name,item.vendor_id};
 }
}
''')
    put('src/display_device.h',r'''
#pragma once
#include <string>
namespace display_device { inline std::string map_output_name(const std::string& output) { return output; } }
''')
    put('src/platform/windows/display.h',r'''
#pragma once
#include <optional>
#include <string>
#include "src/platform/windows/misc.h"
namespace platf {
 enum class mem_type_e {dxgi};
 namespace dxgi {
  struct capture_output_identity_t { std::string output_name; };
  inline std::optional<capture_output_identity_t> resolve_automatic_capture_output(mem_type_e) {
   if(automatic_output.empty()) return std::nullopt;
   return capture_output_identity_t{automatic_output};
  }
 }
}
''')
    put('test.cpp',r'''
#include <cassert>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <optional>
#include <vector>
#include "src/config.h"
#include "src/platform/windows/frame_limiter.h"
#include "src/platform/windows/frame_limiter_nvcp.h"
#include "src/platform/windows/misc.h"
#include "src/thread_pool.h"

using retry_pool = thread_pool_util::ThreadPool;
namespace {
 struct call { int fps; bool limit; bool disable_limit; bool vsync; bool smooth_motion; };
 std::vector<call> calls;
 int stops=0;
 int rtss_starts=0, rtss_stops=0, applied_rate=0;
 bool stalled=false, nvcp_available=true, nvcp_cap_success=true, nvcp_save_success=true;
 bool nvcp_recovery_pending = false;
 bool nvcp_init_success = true;
 bool nvcp_vsync_success = true;
 bool nvcp_vsync_off = false;
 bool nvcp_smooth_motion_supported = true;
 bool nvcp_smooth_motion_success = true;
 bool nvcp_smooth_motion_enabled = false;
 bool nvcp_restore_smooth_motion = false;
 int nvcp_cap_retries = 0;
 bool nvcp_frame_limit_disabled = true;
 bool nvcp_restore_frame_limit = false;
 auto rtss_refresh_result = platf::rtss_apply_result::safe_to_fallback;
 auto recovery_result=platf::rtss_recovery_audit_result::clear;
 int rtss_live_limit = 0;
 std::string applied_sync;
 auto rtss_result=platf::rtss_apply_result::applied;
}
namespace platf {
 bool rtss_is_configured() { return true; }
 rtss_recovery_audit_result rtss_audit_pending_recovery(bool verify_live_limit) {
  if (verify_live_limit && rtss_live_limit > 0) {
   return rtss_recovery_audit_result::retained_exclusive;
  }
  return recovery_result;
 }
 rtss_apply_result rtss_streaming_start(int numerator, int denominator) {
  ++rtss_starts; applied_rate=numerator/denominator;
  applied_sync=config::rtss.frame_limit_type;
  return config::frame_limiter.enable ? rtss_result : rtss_apply_result::safe_to_fallback;
 }
 rtss_apply_result rtss_streaming_refresh(int, int) { return rtss_refresh_result; }
 bool rtss_hooks_stalled() { return stalled; }
 void rtss_streaming_stop(bool) { ++rtss_stops; applied_rate=0; applied_sync.clear(); }
 bool rtss_warmup_process() { return true; }
 rtss_status_t rtss_get_status() { return {}; }
 namespace frame_limiter_nvcp {
  bool is_available(frame_limit_state *frame_limit, bool *recovery_pending) {
   if (recovery_pending) {
    *recovery_pending = nvcp_recovery_pending;
   }
   if (frame_limit) {
    *frame_limit = frame_limit_state::unknown;
    if (nvcp_available && !nvcp_recovery_pending) {
     *frame_limit = nvcp_frame_limit_disabled ? frame_limit_state::disabled : frame_limit_state::enabled;
    }
   }
   return nvcp_available;
  }
  start_result streaming_start(int fps, bool limit, bool disable_limit, bool vsync, bool, bool smooth_motion, bool retry_smooth_motion) {
   calls.push_back({fps, limit, disable_limit, vsync, smooth_motion});
   if (nvcp_recovery_pending) {
    return {.recovery_pending = true};
   }
   if (!nvcp_init_success) {
    return {.initialization_failed = true};
   }
   const bool want_smooth_motion = smooth_motion && nvcp_smooth_motion_supported;
   if (want_smooth_motion && retry_smooth_motion && !nvcp_smooth_motion_success) {
    return {.smooth_motion_retry_needed = true};
   }
   const bool suppress_cap = disable_limit && !nvcp_frame_limit_disabled && nvcp_cap_success;
   if (suppress_cap && nvcp_save_success) {
    nvcp_frame_limit_disabled = true;
    nvcp_restore_frame_limit = true;
   }
   const bool set_vsync = vsync && nvcp_vsync_success;
   if (set_vsync && nvcp_save_success) {
    nvcp_vsync_off = true;
   }
   const bool smooth_motion_already_enabled = want_smooth_motion && nvcp_smooth_motion_enabled;
   const bool set_smooth_motion = want_smooth_motion && nvcp_smooth_motion_success && !smooth_motion_already_enabled;
   if (set_smooth_motion && nvcp_save_success) {
    nvcp_smooth_motion_enabled = true;
    nvcp_restore_smooth_motion = true;
   }
   const bool dirty = (limit && nvcp_cap_success) || suppress_cap || set_vsync || set_smooth_motion;
   return {
    .frame_limit_applied = limit && nvcp_cap_success && nvcp_save_success,
    .settings_applied = (dirty && nvcp_save_success) || smooth_motion_already_enabled,
    .save_failed = dirty && !nvcp_save_success,
    .vsync_applied = set_vsync && nvcp_save_success,
    .settings_saved = dirty && nvcp_save_success,
   };
  }
  bool retry_frame_limit(int fps, bool apply_frame_limit) {
   if (apply_frame_limit) {
    assert(fps == 60 && (nvcp_vsync_off || nvcp_smooth_motion_enabled));
   }
   ++nvcp_cap_retries;
   if (!nvcp_cap_success || !nvcp_save_success) {
    return false;
   }
   if (!apply_frame_limit) {
    nvcp_frame_limit_disabled = true;
    nvcp_restore_frame_limit = true;
   }
   return true;
  }
  void streaming_stop() {
   ++stops;
   nvcp_vsync_off = false;
   if (nvcp_restore_smooth_motion) {
    nvcp_smooth_motion_enabled = false;
    nvcp_restore_smooth_motion = false;
   }
   if (nvcp_restore_frame_limit) {
    nvcp_frame_limit_disabled = false;
    nvcp_restore_frame_limit = false;
   }
  }
 }
}
namespace proc {
 struct process_t { int app_id=1; int current_app_id() const { return app_id; } };
 process_t proc;
}
namespace session {
 bool has_shared_runtime_owner(int) { return false; }
 void start_shared_platform_if_needed() {}
}
namespace platf::dualsense_usbip_gamepad { void set_application_active(bool) {} }
bool user_session_ready() { return true; }
void defer_stream_start_actions(int) {}
void release_transport(platf::frame_limiter_owner owner, bool app_alive) {
 proc::proc.app_id=app_alive ? 1 : -1;
 if(owner==platf::frame_limiter_owner::rtsp) {
  const int finalize_context=0;
  /* PRODUCTION_RTSP_RELEASE */
 } else {
  const bool rtsp_owns_runtime=false;
  /* PRODUCTION_WEBRTC_RELEASE */
 }
}
void join_secondary_rtsp() {
 /* PRODUCTION_SECONDARY_JOIN */
}
void end_application() {
 int _app_id=proc::proc.app_id;
 /* PRODUCTION_APPLICATION_END */
 proc::proc.app_id=_app_id;
}
namespace cap_retry_test {
 using NvU32 = unsigned;
 constexpr int NVAPI_OK = 0;
 constexpr NvU32 FRL_FPS_ID = 1;
 struct {
  bool initialized = true;
  int session = 1;
  int profile = 1;
  bool profile_is_global = true;
  bool vsync_applied = true;
  bool frame_limit_applied = false;
  std::optional<NvU32> original_frame_limit;
 } g_state;
 struct restore_info_t {
  bool frame_limit_applied;
  std::optional<NvU32> frame_limit_value;
  bool vsync_applied;
  std::optional<NvU32> pending_frame_limit;
 };
 std::mutex g_mutex;
 bool g_recovery_file_owned = false;
 bool replace_ok = true;
 bool driver_save_ok = true;
 bool block_post_save_replace = false;
 int driver_save_calls = 0;
 restore_info_t recovery_file {};
 std::optional<NvU32> live_cap, staged_cap;

 int NvAPI_DRS_LoadSettings(int) {
  staged_cap = live_cap;
  return NVAPI_OK;
 }
 int resolve_profile_for_restore(int, bool) { return 1; }
 std::optional<NvU32> stage_frame_limit(int fps, bool apply, std::optional<NvU32> &original_cap) {
  original_cap = staged_cap;
  staged_cap = apply ? fps : 0;
  return staged_cap;
 }
 int read_profile_setting(int, int, bool, NvU32 setting, std::optional<NvU32> &value) {
  assert(setting == FRL_FPS_ID);
  value = live_cap;
  return NVAPI_OK;
 }
 void log_nvapi_error(int, const char *) {}
 void log_streaming_readback() {}
 restore_info_t streaming_snapshot() {
  return {g_state.frame_limit_applied, g_state.original_frame_limit, g_state.vsync_applied, std::nullopt};
 }
 bool write_overrides_file(const restore_info_t &snapshot) {
  if (!replace_ok) {
   return false;
  }
  recovery_file = snapshot;
  return true;
 }
 void save_streaming_snapshot() {
  if (write_overrides_file(streaming_snapshot())) {
   g_recovery_file_owned = true;
  }
 }
 int NvAPI_DRS_SaveSettings(int) {
  ++driver_save_calls;
  // Recovery must already have both originals at the commit boundary.
  assert(recovery_file.vsync_applied);
  assert(recovery_file.frame_limit_applied || recovery_file.pending_frame_limit == staged_cap);
  assert(recovery_file.frame_limit_value == live_cap);
  if (block_post_save_replace) {
   replace_ok = false;
  }
  if (!driver_save_ok) {
   return -1;
  }
  live_cap = staged_cap;
  return NVAPI_OK;
 }

 /* PRODUCTION_CAP_RETRY */

 bool should_restore_cap(const restore_info_t &restore_data) {
  bool restore_frame_limit = restore_data.frame_limit_applied;
  do {
   const auto session = g_state.session;
   const auto profile = g_state.profile;
   const auto profile_is_global = g_state.profile_is_global;
   int result = NVAPI_OK;
   /* PRODUCTION_CAP_RESTORE_CHECK */
  } while (false);
  return restore_frame_limit;
 }

 void check_recovery_before_cap_commit() {
  for (const auto original : {std::optional<NvU32>{90}, std::optional<NvU32>{}}) {
   g_state = {};
   live_cap = original;
   replace_ok = true;
   save_streaming_snapshot();
   driver_save_calls = 0;

   replace_ok = false;
   assert(!retry_frame_limit(60, true));
   assert(driver_save_calls == 0 && live_cap == original && !g_state.frame_limit_applied);
   assert(recovery_file.vsync_applied && !recovery_file.frame_limit_applied);

   replace_ok = true;
   driver_save_ok = false;
   assert(!retry_frame_limit(60, true));
   assert(driver_save_calls == 1 && live_cap == original && !g_state.frame_limit_applied);
   assert(g_recovery_file_owned && recovery_file.vsync_applied);
   assert(!recovery_file.frame_limit_applied && !recovery_file.pending_frame_limit);

   block_post_save_replace = true;
   assert(!retry_frame_limit(60, true));
   assert(driver_save_calls == 2 && live_cap == original && !g_state.frame_limit_applied);
   assert(recovery_file.vsync_applied && !recovery_file.frame_limit_applied);
   assert(recovery_file.pending_frame_limit == 60 && recovery_file.frame_limit_value == original);
   live_cap = 120;  // A user edit made before recovery runs.
   assert(!should_restore_cap(recovery_file));
   live_cap = 60;  // The same snapshot must cover a crash after the cap reaches the profile.
   assert(should_restore_cap(recovery_file));

   live_cap = original;
   block_post_save_replace = false;
   replace_ok = true;
   driver_save_ok = true;
   assert(retry_frame_limit(60, true));
   assert(driver_save_calls == 3 && live_cap == 60);
   assert(g_state.frame_limit_applied && g_state.original_frame_limit == original);
   assert(g_recovery_file_owned && recovery_file.frame_limit_value == original);
   assert(recovery_file.frame_limit_applied && recovery_file.vsync_applied && !recovery_file.pending_frame_limit);
  }

  // A staged disabled value must also be recoverable if finalizing the snapshot fails.
  g_state = {};
  live_cap = 90;
  save_streaming_snapshot();
  block_post_save_replace = true;
  assert(retry_frame_limit(0, false));
  assert(live_cap == 0 && recovery_file.frame_limit_value == 90);
  assert(recovery_file.vsync_applied && recovery_file.pending_frame_limit == 0);
  assert(should_restore_cap(recovery_file));
 }
}

int main() {
 cap_retry_test::check_recovery_before_cap_commit();
 int scenarios=0;
 for (bool vsync : {false,true}) {
  for (int policy_kind=0; policy_kind<4; ++policy_kind) {
   for (const auto* provider : {"nvidia-control-panel", "rtss"}) {
    calls.clear(); stops=0; stalled=false;
    config::frame_limiter.enable=true;
    config::frame_limiter.provider=provider;
    config::frame_limiter.disable_vsync=vsync;
    config::rtss.frame_limit_type="async";
    framegen::stream_start_policy_t policy;
    policy.fps=120;
    policy.frame_generation_provider="game-provided";
    policy.frame_generation_enabled=policy_kind!=0;
    policy.uses_virtual_display=policy_kind==1;
    policy.effective_wgc_capture=policy_kind==1;
    policy.auto_virtual_framegen_limiter=policy_kind==1;
    policy.physical_framegen_capture=policy_kind==2;
    policy.capture_fix_enabled=policy_kind==3;
    platf::frame_limiter_streaming_start(platf::frame_limiter_owner::rtsp,policy);
    assert(config::frame_limiter.disable_vsync==vsync);
    assert(platf::frame_limiter_get_status().disable_vsync==vsync);
    assert(calls.size()==1);
    assert(calls.back().vsync==vsync);
    assert(calls.back().fps==120);
    if (std::string(provider)=="rtss") {
     assert(calls.back().disable_limit && !calls.back().limit);
     stalled=true;
     platf::frame_limiter_streaming_refresh();
     assert(calls.size()==2 && calls.back().vsync==vsync);
     assert(calls.back().limit && !calls.back().disable_limit);
    } else {
     assert(calls.back().limit && !calls.back().disable_limit);
    }
    const auto call_count=calls.size();
    platf::frame_limiter_streaming_start(platf::frame_limiter_owner::webrtc,policy);
    assert(calls.size()==call_count);
    const auto stop_count=stops;
    platf::frame_limiter_streaming_stop(platf::frame_limiter_owner::rtsp);
    assert(stops==stop_count);
    platf::frame_limiter_streaming_stop(platf::frame_limiter_owner::webrtc);
    assert(stops==stop_count+1);
    assert(config::frame_limiter.enable);
    assert(config::frame_limiter.provider==provider);
    assert(config::frame_limiter.disable_vsync==vsync);
    assert(config::rtss.frame_limit_type=="async");
    ++scenarios;
   }
  }
 }
 std::cout << scenarios << " frame limiter VSYNC lifecycle scenarios passed\n";

 using namespace platf;
 // Exercise provider calls across real suspend/resume ownership transitions.
 // A resumed or joining client's policy deliberately differs from the original.
 int suspend_scenarios=0;
 for(const auto* provider:{"rtss", "nvidia-control-panel"}) {
  for(const auto first:{frame_limiter_owner::rtsp,frame_limiter_owner::webrtc}) {
   const auto peer=first==frame_limiter_owner::rtsp ? frame_limiter_owner::webrtc : frame_limiter_owner::rtsp;
   for(int end_order=0;end_order<3;++end_order) {
    config::frame_limiter={}; config::rtss={}; config::video={};
    config::frame_limiter.provider=provider;
    calls.clear(); stops=0; rtss_starts=0; rtss_stops=0; stalled=false;
    const auto original=framegen::make_stream_start_policy({
     .fps=120, .uses_virtual_display=true, .capture_mode="wgc",
     .auto_virtual_framegen_limiter=true,
    });
    auto joining=original;
    joining.fps=30; joining.frame_limit_millihz=30000;
    joining.uses_virtual_display=false; joining.auto_virtual_framegen_limiter=false;
    joining.smooth_motion=true;
    frame_limiter_streaming_start(first,original);
    const auto applied_provider=frame_limiter_active_provider();
    const auto starts=rtss_starts;
    assert(calls.size()==1 && calls.back().fps==120);
    assert(config::frame_limiter.enable);
    auto unchanged=[&] {
     assert(calls.size()==1 && stops==0 && rtss_starts==starts && rtss_stops==0);
     assert(frame_limiter_active_provider()==applied_provider);
     assert(config::frame_limiter.enable);
     if(std::string(provider)=="rtss") {
      assert(applied_rate==120 && applied_sync=="nvidia reflex");
     }
    };
    auto restored=[&] {
     assert(stops==1);
     assert(rtss_stops==1); // NVCP also audits RTSS and owns its cleanup.
     assert(frame_limiter_active_provider()==frame_limiter_provider::none);
     assert(!config::frame_limiter.enable);
     assert(config::frame_limiter.provider==provider);
     assert(config::rtss.frame_limit_type=="async");
    };
    // A peer cannot change policy while the original client is streaming.
    frame_limiter_streaming_start(peer,joining);
    unchanged();
    frame_limiter_streaming_stop(peer);
    unchanged();
    // Suspend keeps both providers and their original restoration snapshots.
    for(int cycle=0;cycle<3;++cycle) {
     release_transport(first,true);
     release_transport(first,true); // duplicate/late disconnect
     unchanged();
     // A failed resume drops only its transport reservation.
     frame_limiter_streaming_start(peer,joining);
     frame_limiter_streaming_stop(peer);
     unchanged();
     frame_limiter_streaming_start(first,joining);
     frame_limiter_streaming_start(first,joining); // repeated start
     unchanged();
    }
    frame_limiter_streaming_start(peer,joining);
    if(end_order==0) {
     // App exits while both protocols still capture: defer restoration.
     end_application();
     unchanged();
     release_transport(first,false);
     unchanged();
     release_transport(peer,false);
    } else if(end_order==1) {
     // Cancel/timeout/application exit while fully suspended.
     release_transport(first,true);
     release_transport(peer,true);
     unchanged();
     end_application();
    } else {
     // A secondary RTSP client joins a retained session without a new policy.
     release_transport(first,true);
     release_transport(peer,true);
     join_secondary_rtsp();
     end_application();
     unchanged();
     release_transport(frame_limiter_owner::rtsp,false);
    }
    restored();
    // Late callbacks cannot recreate an ended application owner or restore twice.
    frame_limiter_streaming_suspend(first);
    frame_limiter_streaming_suspend(peer);
    frame_limiter_streaming_join(first);
    frame_limiter_streaming_stop(first);
    frame_limiter_streaming_stop(peer);
    frame_limiter_streaming_stop(frame_limiter_owner::application);
    restored();
    // The next application can select a new rate, with a fresh snapshot.
    auto next=original; next.fps=60; next.frame_limit_millihz=60000;
    frame_limiter_streaming_start(first,next);
    assert(calls.size()==2 && calls.back().fps==60);
    frame_limiter_streaming_stop(first,true); // process retention is not suspension
    assert(stops==2 && rtss_stops==2 && !config::frame_limiter.enable);
    ++suspend_scenarios;
   }
  }
 }
 std::cout << suspend_scenarios << " suspend/resume, joining-client and termination scenarios passed\n";

 // An intentionally uncapped session also owns its policy. Joining clients
 // cannot turn limiting on, either during capture or after a retained pause.
 config::frame_limiter={}; config::rtss={};
 calls.clear(); stops=0; rtss_starts=0; rtss_stops=0;
 framegen::stream_start_policy_t uncapped; uncapped.fps=60;
 auto wants_cap=uncapped; wants_cap.auto_virtual_framegen_limiter=true;
 frame_limiter_streaming_start(frame_limiter_owner::rtsp,uncapped);
 frame_limiter_streaming_start(frame_limiter_owner::webrtc,wants_cap);
 assert(!config::frame_limiter.enable && calls.empty() && rtss_starts==0);
 release_transport(frame_limiter_owner::rtsp,true);
 release_transport(frame_limiter_owner::webrtc,true);
 frame_limiter_streaming_start(frame_limiter_owner::rtsp,wants_cap);
 assert(!config::frame_limiter.enable && calls.empty() && rtss_starts==0);
 release_transport(frame_limiter_owner::rtsp,true);
 end_application();
 assert(stops==0 && rtss_stops==0);

 int adapter_scenarios=0;
 auto check=[&](const framegen::stream_start_policy_t& policy, const std::string& expected,
                const std::string& provider="auto", bool sync_override=false,
                bool virtual_override=false, const std::string& initial_sync="async") {
  calls.clear(); applied_sync.clear();
  config::frame_limiter.enable=false;
  config::frame_limiter.provider=provider;
  config::frame_limiter.disable_vsync=false;
  config::rtss.frame_limit_type=initial_sync;
  config::rtss.allow_virtual_display_override=virtual_override;
  config::sync_override=sync_override;
  const auto owner=adapter_scenarios%2 ? frame_limiter_owner::webrtc : frame_limiter_owner::rtsp;
  frame_limiter_streaming_start(owner,policy);
  if(provider=="none" || provider=="nvidia-control-panel") {
   assert(applied_sync.empty());
   assert(config::rtss.frame_limit_type==initial_sync);
  } else if(applied_sync!=expected) {
   std::cerr << "sync mismatch in scenario " << adapter_scenarios << ": " << applied_sync << " != " << expected
             << "; selected name=" << config::video.adapter_name << " pnp=" << config::video.adapter_pnp_id << '\n';
   std::abort();
  }
  frame_limiter_streaming_stop(owner);
  assert(!config::frame_limiter.enable);
  assert(config::frame_limiter.provider==provider);
  assert(config::rtss.frame_limit_type==initial_sync);
  ++adapter_scenarios;
 };
 for (const auto& inventory:std::vector<std::vector<gpu>>{
       {nvidia},{amd},{intel},{amd,nvidia},{nvidia,amd},{intel,nvidia},{nvidia,intel}}) {
  for(const auto& selected:inventory) {
   gpus=inventory;
   // Make the selected virtual render GPU unambiguous in either enumeration order.
   for(auto& item:gpus) item.memory=item.name==selected.name ? 16384 : 512;
   output_adapter=selected.name;
   for(int route=0;route<7;++route) {
    config::video={}; config::output.clear();
    if(route==0) config::video.adapter_name=selected.name;
    if(route==1) { config::video.adapter_name="stale name"; config::video.adapter_pnp_id=selected.pnp; }
    if(route==2 || route==4) config::output="display";
    if(route==6) { config::output="unpublished"; output_adapter="missing"; }
    else output_adapter=selected.name;
    for(int kind=0;kind<4;++kind) {
     framegen::stream_start_policy_t policy;
     policy.fps=120;
     policy.uses_virtual_display=route>=4;
     policy.auto_virtual_framegen_limiter=policy.uses_virtual_display;
     policy.physical_framegen_capture=!policy.uses_virtual_display;
     policy.frame_generation_provider=kind==1 ? "game-provided" : "lossless-scaling";
     policy.smooth_motion=kind==2;
     const bool reflex=selected.vendor_id==0x10de && !policy.smooth_motion && (policy.auto_virtual_framegen_limiter || kind==1);
     check(policy,reflex ? "nvidia reflex" : "front edge sync");
     // App/client selections are stronger than every automatic policy, including Smooth Motion.
     for(const auto* mode:{"", "async", "back edge sync", "nvidia reflex", "reflex"})
      check(policy,mode,"rtss",true,false,mode);
     // A global virtual-display opt-in preserves the selected mode except for the existing game-provided policy.
     if(policy.uses_virtual_display && kind!=1)
      for(const auto* mode:{"", "async", "back edge sync", "nvidia reflex"})
       check(policy,mode,"rtss",false,true,mode);
     check(policy,"","none");
     check(policy,"","nvidia-control-panel");
    }
   }
  }
 }
 // A missing/ambiguous configured identity must not fall through to an available NVIDIA GPU.
 gpus={amd,nvidia}; config::video={}; config::video.adapter_pnp_id="missing";
 config::output="display"; output_adapter="NVIDIA";
 framegen::stream_start_policy_t policy;
 policy.fps=120; policy.uses_virtual_display=true; policy.auto_virtual_framegen_limiter=true;
 for(const auto failure:{adapter_resolution_status_e::not_found,adapter_resolution_status_e::ambiguous,adapter_resolution_status_e::unknown}) {
  configured_failure=failure;
  check(policy,"front edge sync");
  check(policy,"nvidia reflex","rtss",true,false,"nvidia reflex");
 }
 configured_failure=adapter_resolution_status_e::resolved;
 config::video={}; config::output.clear(); gpus.clear(); automatic_output.clear();
 check(policy,"front edge sync");
 // RTSS's safe fallback keeps the selected sync policy and restores it on stop.
 gpus={amd,nvidia}; config::video.adapter_pnp_id=nvidia.pnp;
 rtss_result=rtss_apply_result::safe_to_fallback;
 check(policy,"nvidia reflex");
 assert(calls.size()==1 && calls.back().limit);
 rtss_result=rtss_apply_result::retained_exclusive;
 check(policy,"nvidia reflex");
 assert(calls.size()==1 && calls.back().disable_limit);
 // Explicit RTSS preference can use the driver after a safe failure without a stall.
 config::frame_limiter={.enable=true, .provider="rtss"};
 policy={}; policy.fps=60;
 constexpr auto owner=frame_limiter_owner::rtsp;
 const auto check_fallback=[&](frame_limiter_provider expected, bool unconfirmed, bool driver_limit) {
  calls.clear();
  frame_limiter_streaming_start(owner,policy);
  assert(frame_limiter_active_provider()==expected);
  const auto status=frame_limiter_get_status();
  assert(status.active_provider==expected && status.rtss_limit_unconfirmed==unconfirmed);
  assert(std::ranges::any_of(calls, [](const call& c) { return c.limit; })==driver_limit);
  frame_limiter_streaming_stop(owner);
  assert(!frame_limiter_get_status().rtss_limit_unconfirmed);
 };
 const auto check_nvcp_failure=[&]() {
  calls.clear();
  const int previous_stops=stops;
  frame_limiter_streaming_start(owner,policy);
  assert(calls.size()==1 && calls.front().limit && calls.front().vsync);
  assert(frame_limiter_active_provider()==frame_limiter_provider::none);
  frame_limiter_streaming_stop(owner);
  assert(stops==previous_stops+1);
 };
 stalled=false;
 rtss_result=rtss_apply_result::safe_to_fallback;
 check_fallback(frame_limiter_provider::nvidia_control_panel, false, true);
 config::frame_limiter.disable_vsync=true;
 nvcp_cap_success=false;
 check_nvcp_failure(); // VSYNC succeeds, FRL fails.
 nvcp_cap_success=true;
 nvcp_save_success=false;
 check_nvcp_failure(); // FRL was set in the session, but DRS save failed.
 nvcp_save_success=true;
 config::frame_limiter.disable_vsync=false;
 nvcp_available=false;
 gpus={amd};
 check_fallback(frame_limiter_provider::none, false, false);
 gpus={nvidia};
 nvcp_available=true;
 rtss_result=rtss_apply_result::retained_exclusive;
 check_fallback(frame_limiter_provider::none, true, false);
 rtss_result=rtss_apply_result::safe_to_fallback;
 recovery_result=rtss_recovery_audit_result::retained_exclusive;
 check_fallback(frame_limiter_provider::none, true, false);
 recovery_result=rtss_recovery_audit_result::clear;

 // A pending NVIDIA snapshot blocks cap suppression regardless of which
 // settings it contains, even if RTSS applies the requested limit.
 rtss_result = rtss_apply_result::applied;
 rtss_refresh_result = rtss_apply_result::applied;
 for (bool available : {true, false}) {
  nvcp_recovery_pending = true;
  nvcp_available = available;
  calls.clear();
  frame_limiter_streaming_start(owner, policy);
  assert(calls.size() == 1 && calls.front().disable_limit);
  assert(frame_limiter_active_provider() == frame_limiter_provider::none);
  assert(frame_limiter_get_status().rtss_limit_unconfirmed);
  frame_limiter_streaming_refresh();
  assert(frame_limiter_get_status().active_provider == frame_limiter_provider::none);
  assert(frame_limiter_get_status().rtss_limit_unconfirmed);
  assert(calls.size() == 1);
  const int previous_rtss_stops = rtss_stops;
  frame_limiter_streaming_stop(owner);
  assert(rtss_stops == previous_rtss_stops + 1);
  assert(!frame_limiter_get_status().rtss_limit_unconfirmed);
  nvcp_recovery_pending = false;
  nvcp_available = true;
  nvcp_frame_limit_disabled = false;
  retry_pool::run_retry();
  assert(calls.size() == 1 && !retry_pool::pending_retry);
 }
 nvcp_available = true;

 // Either entry point can suppress an enabled cap restored by recovery.
 for (bool refresh_first : {false, true}) {
  const auto retry = [&]() {
   if (refresh_first) {
    frame_limiter_streaming_refresh();
    return frame_limiter_active_provider();
   }
   return frame_limiter_get_status().active_provider;
  };

  nvcp_recovery_pending = true;
  calls.clear();
  frame_limiter_streaming_start(owner, policy);
  assert(frame_limiter_active_provider() == frame_limiter_provider::none);

  nvcp_recovery_pending = false;
  nvcp_frame_limit_disabled = false;
  nvcp_save_success = false;
  assert(retry() == frame_limiter_provider::none);
  assert(!nvcp_frame_limit_disabled && calls.size() == 2);
  assert(calls.back().disable_limit && !calls.back().limit && !calls.back().vsync);

  nvcp_save_success = true;
  assert(retry() == frame_limiter_provider::rtss);
  const auto recovered_status = frame_limiter_get_status();
  assert(recovered_status.active_provider == frame_limiter_provider::rtss);
  assert(!recovered_status.rtss_limit_unconfirmed);
  assert(nvcp_frame_limit_disabled && calls.size() == 3);
  const int previous_stops = stops;
  frame_limiter_streaming_stop(owner);
  assert(stops == previous_stops + 1 && !nvcp_frame_limit_disabled);
 }

 // A cap that is already disabled only needs readback after recovery.
 nvcp_recovery_pending = true;
 calls.clear();
 frame_limiter_streaming_start(owner, policy);
 nvcp_recovery_pending = false;
 nvcp_frame_limit_disabled = true;
 assert(frame_limiter_get_status().active_provider == frame_limiter_provider::rtss);
 assert(calls.size() == 1);
 frame_limiter_streaming_stop(owner);
 retry_pool::run_retry();

 // Unattended RTSS replays all overrides after a VSync-only snapshot clears.
 config::frame_limiter.disable_vsync = true;
 policy.smooth_motion = true;
 for (bool restored_cap_disabled : {true, false}) {
  calls.clear();
  nvcp_recovery_pending = true;
  nvcp_available = false;
  frame_limiter_streaming_start(owner, policy);
  retry_pool::run_retry();
  assert(calls.size() == 1);
  assert(frame_limiter_active_provider() == frame_limiter_provider::none);

  nvcp_recovery_pending = false;
  nvcp_available = true;
  nvcp_frame_limit_disabled = restored_cap_disabled;
  nvcp_save_success = false;
  retry_pool::run_retry();
  const auto expected_provider = restored_cap_disabled ? frame_limiter_provider::rtss : frame_limiter_provider::none;
  assert(frame_limiter_active_provider() == expected_provider);
  assert(calls.size() == 2 && calls.back().vsync && calls.back().smooth_motion);
  assert(retry_pool::pending_retry);

  nvcp_save_success = true;
  if (restored_cap_disabled) {
   nvcp_vsync_success = false;
   const auto status = frame_limiter_get_status();
   assert(status.active_provider == frame_limiter_provider::rtss && !status.rtss_limit_unconfirmed);
   assert(calls.size() == 3 && calls.back().vsync && !calls.back().disable_limit && !calls.back().limit);
   assert(retry_pool::pending_retry);
   nvcp_vsync_success = true;
  }
  const auto calls_before_success = calls.size();
  retry_pool::run_retry();
  assert(frame_limiter_active_provider() == frame_limiter_provider::rtss);
  assert(calls.size() == calls_before_success + 1 && calls.back().disable_limit == !restored_cap_disabled);
  assert(calls.back().vsync && calls.back().smooth_motion);
  assert(nvcp_frame_limit_disabled && !retry_pool::pending_retry);
  frame_limiter_streaming_stop(owner);
  assert(nvcp_frame_limit_disabled == restored_cap_disabled);
 }

 // Reconcile the restored NVIDIA cap while an unconfirmed RTSS limit may be live.
 rtss_result = rtss_apply_result::retained_exclusive;
 rtss_refresh_result = rtss_apply_result::retained_exclusive;
 for (bool restored_cap_disabled : {false, true}) {
  for (bool want_vsync : {false, true}) {
   config::frame_limiter.disable_vsync = want_vsync;
   policy.smooth_motion = !want_vsync;
   calls.clear();
   nvcp_recovery_pending = true;
   frame_limiter_streaming_start(owner, policy);
   assert(calls.size() == 1 && calls.back().disable_limit);
   frame_limiter_streaming_refresh();
   retry_pool::run_retry();
   assert(calls.size() == 1 && retry_pool::pending_retry);

   nvcp_recovery_pending = false;
   nvcp_frame_limit_disabled = restored_cap_disabled;
   nvcp_vsync_success = !want_vsync;
   nvcp_smooth_motion_success = want_vsync;
   retry_pool::run_retry();
   assert(calls.size() == 2 && retry_pool::pending_retry);
   assert(!nvcp_vsync_off && !nvcp_smooth_motion_enabled);

   nvcp_vsync_success = true;
   nvcp_smooth_motion_success = true;
   const int cap_retries_before = nvcp_cap_retries;
   nvcp_cap_success = restored_cap_disabled;
   retry_pool::run_retry();
   assert(calls.size() == 3 && calls.back().vsync == want_vsync && calls.back().smooth_motion == !want_vsync);
   assert(!calls.back().disable_limit && !calls.back().limit);
   assert(nvcp_vsync_off == want_vsync && nvcp_smooth_motion_enabled == !want_vsync);
   if (!restored_cap_disabled) {
    assert(!nvcp_frame_limit_disabled && retry_pool::pending_retry);
    assert(nvcp_cap_retries == cap_retries_before + 1);
    nvcp_cap_success = true;
    retry_pool::run_retry();
    assert(nvcp_cap_retries == cap_retries_before + 2 && calls.size() == 3);
    assert(nvcp_vsync_off == want_vsync && nvcp_smooth_motion_enabled == !want_vsync);
   } else {
    assert(nvcp_cap_retries == cap_retries_before);
   }
   assert(nvcp_frame_limit_disabled && !retry_pool::pending_retry);
   assert(frame_limiter_active_provider() == frame_limiter_provider::none);
   assert(frame_limiter_get_status().rtss_limit_unconfirmed);
   const int previous_stops = stops;
   frame_limiter_streaming_stop(owner);
   assert(stops == previous_stops + 1 && nvcp_frame_limit_disabled == restored_cap_disabled);
   assert(!nvcp_vsync_off && !nvcp_smooth_motion_enabled);
  }
 }
 rtss_result = rtss_apply_result::applied;
 rtss_refresh_result = rtss_apply_result::applied;
 config::frame_limiter.disable_vsync = true;
 policy.smooth_motion = false;

 // A successful availability probe cannot confirm a VSync write.
 config::frame_limiter.provider = "none";
 calls.clear();
 nvcp_recovery_pending = true;
 frame_limiter_streaming_start(owner, policy);
 assert(calls.size() == 1 && calls.back().vsync);
 nvcp_recovery_pending = false;
 nvcp_init_success = false;
 retry_pool::run_retry();
 assert(calls.size() == 2 && retry_pool::pending_retry);

 nvcp_init_success = true;
 nvcp_vsync_success = false;
 retry_pool::run_retry();
 assert(calls.size() == 3 && retry_pool::pending_retry);

 nvcp_vsync_success = true;
 retry_pool::run_retry();
 assert(calls.size() == 4 && calls.back().vsync && !retry_pool::pending_retry);
 const int previous_vsync_stops = stops;
 frame_limiter_streaming_stop(owner);
 assert(stops == previous_vsync_stops + 1);

 // A deferred Smooth Motion-only request retries both initialization and setting failures.
 config::frame_limiter.disable_vsync = false;
 policy.smooth_motion = true;
 calls.clear();
 nvcp_recovery_pending = true;
 frame_limiter_streaming_start(owner, policy);
 assert(calls.size() == 1 && calls.back().smooth_motion && !calls.back().vsync);
 nvcp_recovery_pending = false;
 nvcp_init_success = false;
 retry_pool::run_retry();
 assert(calls.size() == 2 && retry_pool::pending_retry);
 nvcp_init_success = true;
 nvcp_smooth_motion_success = false;
 retry_pool::run_retry();
 assert(calls.size() == 3 && calls.back().smooth_motion && retry_pool::pending_retry);
 assert(!nvcp_smooth_motion_enabled);
 nvcp_smooth_motion_success = true;
 retry_pool::run_retry();
 assert(calls.size() == 4 && calls.back().smooth_motion && !retry_pool::pending_retry);
 assert(nvcp_smooth_motion_enabled);
 frame_limiter_streaming_stop(owner);
 assert(!nvcp_smooth_motion_enabled);

 // An unsupported driver resolves the request without scheduling another retry.
 calls.clear();
 nvcp_recovery_pending = true;
 nvcp_smooth_motion_supported = false;
 frame_limiter_streaming_start(owner, policy);
 nvcp_recovery_pending = false;
 retry_pool::run_retry();
 assert(calls.size() == 2 && calls.back().smooth_motion && !retry_pool::pending_retry);
 assert(!nvcp_smooth_motion_enabled);
 frame_limiter_streaming_stop(owner);
 nvcp_smooth_motion_supported = true;

 config::frame_limiter.disable_vsync = true;
 // Explicit NVIDIA selection keeps its cap request through unavailable DRS
 // and rechecks RTSS ownership before claiming the limiter slot.
 config::frame_limiter.provider = "nvidia-control-panel";
 calls.clear();
 nvcp_recovery_pending = true;
 nvcp_available = false;
 frame_limiter_streaming_start(owner, policy);
 assert(calls.size() == 1 && calls.back().limit);
 assert(frame_limiter_active_provider() == frame_limiter_provider::none);
 auto joining_policy = policy;
 joining_policy.fps = 24;
 frame_limiter_streaming_start(frame_limiter_owner::webrtc, joining_policy);
 frame_limiter_streaming_stop(owner);

 nvcp_recovery_pending = false;
 nvcp_available = true;
 recovery_result = rtss_recovery_audit_result::retained_exclusive;
 retry_pool::run_retry();
 assert(calls.size() == 1);
 assert(frame_limiter_active_provider() == frame_limiter_provider::none);
 // The restore removed the file, but RTSS is still enforcing its restored cap.
 recovery_result = rtss_recovery_audit_result::clear;
 rtss_live_limit = 30;
 retry_pool::run_retry();
 assert(frame_limiter_active_provider() == frame_limiter_provider::none);
 assert(calls.size() == 1 && retry_pool::pending_retry);
 rtss_live_limit = 0;
 retry_pool::run_retry();
 assert(frame_limiter_active_provider() == frame_limiter_provider::nvidia_control_panel);
 assert(calls.size() == 2 && calls.back().limit && calls.back().fps == 60);
 assert(calls.back().vsync && calls.back().smooth_motion && !retry_pool::pending_retry);
 frame_limiter_streaming_stop(frame_limiter_owner::webrtc);

 // Keep either committed override while the cap write and then its save fail.
 for (bool want_vsync : {true, false}) {
  config::frame_limiter.disable_vsync = want_vsync;
  policy.smooth_motion = !want_vsync;
  calls.clear();
  nvcp_recovery_pending = true;
  frame_limiter_streaming_start(owner, policy);
  nvcp_recovery_pending = false;
  nvcp_cap_success = false;
  const int stops_before_cap_retry = stops;
  const int cap_retries_before = nvcp_cap_retries;
  const auto override_active = [want_vsync] {
   return nvcp_vsync_off == want_vsync && nvcp_smooth_motion_enabled == !want_vsync;
  };
  retry_pool::run_retry();
  assert(calls.size() == 2 && override_active() && stops == stops_before_cap_retry);
  assert(frame_limiter_active_provider() == frame_limiter_provider::none);
  retry_pool::run_retry();
  assert(nvcp_cap_retries == cap_retries_before + 1 && calls.size() == 2 && override_active() && retry_pool::pending_retry);
  nvcp_cap_success = true;
  nvcp_save_success = false;
  retry_pool::run_retry();
  assert(nvcp_cap_retries == cap_retries_before + 2 && override_active() && stops == stops_before_cap_retry);
  nvcp_save_success = true;
  retry_pool::run_retry();
  assert(frame_limiter_active_provider() == frame_limiter_provider::nvidia_control_panel);
  assert(nvcp_cap_retries == cap_retries_before + 3 && calls.size() == 2 && override_active() && !retry_pool::pending_retry);
  frame_limiter_streaming_stop(owner);
  assert(!nvcp_vsync_off && !nvcp_smooth_motion_enabled && stops == stops_before_cap_retry + 1);
 }

 // An already-enabled setting without saved changes still uses a full replay.
 calls.clear();
 nvcp_smooth_motion_enabled = true;
 nvcp_recovery_pending = true;
 frame_limiter_streaming_start(owner, policy);
 nvcp_recovery_pending = false;
 nvcp_cap_success = false;
 retry_pool::run_retry();
 assert(calls.size() == 2 && nvcp_smooth_motion_enabled && retry_pool::pending_retry);
 nvcp_cap_success = true;
 retry_pool::run_retry();
 assert(calls.size() == 3 && calls.back().smooth_motion && !retry_pool::pending_retry);
 assert(frame_limiter_active_provider() == frame_limiter_provider::nvidia_control_panel);
 frame_limiter_streaming_stop(owner);
 assert(nvcp_smooth_motion_enabled);
 nvcp_smooth_motion_enabled = false;

 // A safe RTSS refresh fallback also retains its NVIDIA request if blocked.
 config::frame_limiter.provider = "rtss";
 config::frame_limiter.disable_vsync = false;
 policy.smooth_motion = false;
 rtss_refresh_result = rtss_apply_result::safe_to_fallback;
 calls.clear();
 frame_limiter_streaming_start(owner, policy);
 stalled = true;
 nvcp_recovery_pending = true;
 frame_limiter_streaming_refresh();
 assert(calls.size() == 2 && calls.back().limit);
 assert(frame_limiter_active_provider() == frame_limiter_provider::none);
 nvcp_recovery_pending = false;
 retry_pool::run_retry();
 assert(frame_limiter_active_provider() == frame_limiter_provider::nvidia_control_panel);
 assert(calls.size() == 3 && calls.back().limit && !retry_pool::pending_retry);
 frame_limiter_streaming_stop(owner);
 stalled = false;

 check_fallback(frame_limiter_provider::rtss, false, false);

 // A Lossless Scaling app requests the limiter even with global limiting and
 // automatic virtual-display overrides disabled. RTSS must still audit ownership.
 config::frame_limiter={.enable=false, .provider="rtss"};
 policy={}; policy.fps=120; policy.uses_virtual_display=true; policy.lossless_rtss_limit=60;
 rtss_result=rtss_apply_result::retained_exclusive;
 calls.clear();
 frame_limiter_streaming_start(owner,policy);
 const auto lossless_status=frame_limiter_get_status();
 assert(lossless_status.enabled && lossless_status.rtss_limit_unconfirmed);
 assert(lossless_status.active_provider==frame_limiter_provider::none);
 assert(std::ranges::none_of(calls, [](const call& c) { return c.limit; }));
 frame_limiter_streaming_stop(owner);
 assert(!config::frame_limiter.enable && config::frame_limiter.provider=="rtss");
 std::cout << adapter_scenarios << " selected-adapter and explicit-option lifecycle scenarios passed\n";
}
''')
    test_path = directory_path / "test.cpp"
    test_source = test_path.read_text()
    for name, statements in {
        "RTSP_RELEASE": rtsp_release,
        "WEBRTC_RELEASE": webrtc_release,
        "SECONDARY_JOIN": secondary_join,
        "APPLICATION_END": application_end,
        "CAP_RETRY": cap_retry,
        "CAP_RESTORE_CHECK": cap_restore_check,
    }.items():
        test_source = test_source.replace(f"/* PRODUCTION_{name} */", statements)
    test_path.write_text(test_source)
    # Load the host C++ library before selecting the Windows production branch.
    # Defining _WIN32 on the compiler command line breaks Apple's libc++ headers.
    platform_header = directory_path / "host_platform.h"
    platform_header.write_text("""
#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#ifndef _WIN32
#define _WIN32
#endif
""")
    source = (
        pathlib.Path(sys.argv[2])
        if len(sys.argv) > 2
        else root / "src/platform/windows/frame_limiter.cpp"
    )
    subprocess.run(
        [
            "g++", "-std=c++20", "-include", str(platform_header), "-pthread",
            "-I" + str(directory_path), "-I" + str(root),
            "-I" + str(root / "src/platform/windows"),
            str(source), str(directory_path / "test.cpp"),
            "-o", str(directory_path / "test"),
        ],
        check=True,
    )
    subprocess.run([str(directory_path / "test")], check=True)
