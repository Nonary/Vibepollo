#!/usr/bin/env python3
"""Execute production capture classification and launch recovery at inert OS seams."""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser()
parser.add_argument('--compiler', default='g++')
args = parser.parse_args()
root = Path(__file__).resolve().parents[2]


def function(source, signature):
    start = source.index(signature)
    brace = source.index('{', start)
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


common = r'''
#include <algorithm>
#include <cassert>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>
#define BOOST_LOG(level) std::ostringstream()
namespace video {
enum class capture_probe_result_e { ready, display_unavailable, capture_failed, encoder_unavailable };
enum class capture_source_e { active_output, exact_output, synthetic_black };
struct config_t { int width{}, height{}, framerate{}, framerateX100{}, dynamicRange{};
 capture_source_e capture_source = capture_source_e::active_output; std::optional<std::string> capture_output;
 std::chrono::steady_clock::time_point capture_probe_deadline = std::chrono::steady_clock::time_point::max(); };
using encoder_probe_adapter_hint_lease_t = unsigned;
}
'''
classification = common + r'''
#include "src/platform/windows/capture_initialization.h"
namespace display_device {
enum class DisplayRecoveryBehavior { Skip };
struct DisplayRecoveryBehaviorGuard { explicit DisplayRecoveryBehaviorGuard(DisplayRecoveryBehavior) {} };
auto map_output_name(const std::string &output) { return output; }
}
namespace platf {
struct display_t { static inline int live = 0; display_t() { ++live; } virtual ~display_t() { --live; } };
bool wgc_backend = false, first_frame = false;
namespace dxgi {
struct display_wgc_ipc_vram_t : display_t {
  bool probe_first_frame(std::chrono::steady_clock::time_point) { return first_frame; }
};
struct display_wgc_ipc_ram_t : display_wgc_ipc_vram_t {};
}
bool capture_opens = false, missing = true;
int attempts = 0;
std::string attempted_output;
auto display(int, const std::string &output, const video::config_t &config) {
  ++attempts;
  attempted_output = output;
  if (wgc_backend) assert(config.capture_probe_deadline != std::chrono::steady_clock::time_point::max());
  dxgi::capture_initialization_display_unavailable = missing || output == "missing";
  if (!capture_opens || output == "missing") return std::shared_ptr<display_t>{};
  if (wgc_backend) return std::shared_ptr<display_t>(std::make_shared<dxgi::display_wgc_ipc_vram_t>());
  return std::make_shared<display_t>();
}
}
namespace video {
capture_probe_result_e probe_capture(const config_t &, std::optional<std::chrono::steady_clock::time_point> = std::nullopt);
std::timed_mutex encoder_probe_mutex;
struct formats_t { int dev_type = 1; } formats;
struct encoder_t { formats_t *platform_formats = &formats; } encoder;
encoder_t *chosen_encoder = &encoder;
auto current_encoder_selection() { struct selection_t { encoder_t *encoder; }; return selection_t {chosen_encoder}; }
int enumerations = 0;
void refresh_displays(int, std::vector<std::string> &outputs, int &selected) {
  ++enumerations;
  // Normal capture's refresh supplies an automatic open when no names exist.
  outputs = {""}; selected = 0;
}
''' + function((root / 'src/video.cpp').read_text(), '  capture_probe_result_e probe_capture(') + r'''
}
int main() {
  using enum video::capture_probe_result_e;
  assert(video::probe_capture({}) == display_unavailable);
  assert(platf::attempts == 1); // Recovery classification follows a real open attempt.
  platf::missing = false;
  assert(video::probe_capture({}) == capture_failed); // Backend, adapter and access errors never force a monitor.
  platf::capture_opens = true;
  assert(video::probe_capture({}) == ready);
  assert(platf::display_t::live == 0); // Preflight must release the duplication/IPC session before real capture.
  const auto attempts = platf::attempts;
  video::config_t exact;
  exact.capture_source = video::capture_source_e::exact_output;
  exact.capture_output = "missing";
  assert(video::probe_capture(exact) == display_unavailable);
  assert(platf::attempts == attempts + 1 && platf::attempted_output == "missing"); // Never open a physical fallback.
  exact.capture_output = "virtual";
  assert(video::probe_capture(exact) == ready);
  platf::wgc_backend = true;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  assert(video::probe_capture(exact, deadline) == capture_failed);
  platf::first_frame = true;
  assert(video::probe_capture(exact, deadline) == ready);
  assert(video::probe_capture(exact, std::chrono::steady_clock::time_point {}) == capture_failed);
  platf::wgc_backend = false;
  const auto enumerations = video::enumerations;
  platf::capture_opens = false;
  assert(video::probe_capture(exact) == capture_failed); // Locked target absent from DDX enumeration is opened directly.
  assert(video::enumerations == enumerations && platf::attempted_output == "virtual");
  video::chosen_encoder = nullptr;
  assert(video::probe_capture({}) == encoder_unavailable);
}
'''

ipc_source = (root / 'src/platform/windows/ipc/ipc_session.cpp').read_text()
wgc = common + r'''
using namespace std::chrono_literals;
using Time = std::chrono::steady_clock::time_point;
Time fake_now = Time{} + 1h;
enum class capture_e { ok, timeout };
using UINT = unsigned;
struct D3D11_TEXTURE2D_DESC { unsigned Width = 1920, Height = 1080; };
namespace wgc_policy { constexpr unsigned helper_stop_timeout_ms = 3000; }
using DWORD = unsigned;
unsigned stop_wait_ms = 0;
struct ProcessHandler {
 bool get_process_handle() { return true; }
 void terminate() {}
 bool wait_for(DWORD &, DWORD timeout) { stop_wait_ms = timeout; return true; }
};
struct ipc_session_t {
 std::optional<Time> _probe_deadline;
 Time _last_helper_stop {};
 std::unique_ptr<ProcessHandler> _process_helper = std::make_unique<ProcessHandler>();
 unsigned _last_frame_id = 0;
 bool broken = false, published = false, late = false;
 void initialize_if_needed(Time) { fake_now += 200ms; }
 bool is_initialized() const { return true; }
 bool stop_requested() const { return false; }
 bool should_reinit() const { return broken; }
 bool should_swap_to_dxgi() const { return false; }
 D3D11_TEXTURE2D_DESC desc;
 bool peek_shared_texture_desc(D3D11_TEXTURE2D_DESC &out) const { out = desc; return true; }
 capture_e wait_for_frame(std::chrono::milliseconds remaining) {
  assert(remaining == 800ms);
  fake_now += late ? remaining : 100ms;
  return published ? capture_e::ok : capture_e::timeout;
 }
 bool probe_first_frame(Time, unsigned = 1920, unsigned = 1080);
 void stop_helper_process();
};
''' + function(ipc_source, '  bool ipc_session_t::probe_first_frame(') + '\n' + function(ipc_source, '  void ipc_session_t::stop_helper_process(') + r'''
int main() {
 ipc_session_t probe;
 probe.stop_helper_process();
 assert(stop_wait_ms == 3000);
 assert(!probe.probe_first_frame(fake_now + 1s));
 probe.published = true;
 assert(probe.probe_first_frame(fake_now + 1s));
 probe.stop_helper_process();
 assert(stop_wait_ms == 700);
 probe.late = true;
 assert(!probe.probe_first_frame(fake_now + 1s));
 probe.stop_helper_process();
 assert(stop_wait_ms == 0);
 probe._last_frame_id = 1;
 assert(probe.probe_first_frame(fake_now + 1s));
 probe.desc.Width = 1280; // A mode change would force reinit on the first snapshot.
 assert(!probe.probe_first_frame(fake_now + 1s));
 probe.desc.Width = 1920;
 probe.broken = true;
 assert(!probe.probe_first_frame(fake_now + 1s));
}
'''
wgc = wgc.replace('std::chrono::steady_clock::now()', 'fake_now')

duplication = common + r'''
#include <cstdint>
#include "src/platform/windows/capture_initialization.h"
using namespace std::literals;
using D3D_FEATURE_LEVEL = int;
using IUnknown = void;
constexpr int D3D_FEATURE_LEVEL_11_1 = 1, D3D_FEATURE_LEVEL_11_0 = 1,
 D3D_FEATURE_LEVEL_10_1 = 1, D3D_FEATURE_LEVEL_10_0 = 1,
 D3D_FEATURE_LEVEL_9_3 = 1, D3D_FEATURE_LEVEL_9_2 = 1, D3D_FEATURE_LEVEL_9_1 = 1,
 D3D_DRIVER_TYPE_UNKNOWN = 0, D3D11_CREATE_DEVICE_FLAGS = 0, D3D11_SDK_VERSION = 0,
 IID_IDXGIOutput1 = 0;
constexpr int DXGI_ERROR_UNSUPPORTED = -10, DXGI_ERROR_NOT_CURRENTLY_AVAILABLE = -11,
 E_ACCESSDENIED = -12, E_DEVICE_FAILED = -13;
bool FAILED(int value) { return value < 0; }
bool SUCCEEDED(int value) { return value >= 0; }
namespace util { struct hex_t { auto to_string_view() const { return "error"; } }; hex_t hex(int) { return {}; } }
int retry_sleeps = 0;
namespace std::this_thread { void sleep_for(std::chrono::milliseconds) { ++retry_sleeps; } }
void syncThreadDesktop() {}
int device_result = 0, query_result = 0, duplication_result = 0;
struct adapter_t { void *get() { return this; } };
struct device_t { void *get() { return this; } };
struct dup_t {};
struct native_output_t {
 int QueryInterface(int, void **) { return query_result; }
 int DuplicateOutput(void *, dup_t *) { return duplication_result; }
} native_output;
struct output_t { auto operator->() { return &native_output; } };
using output1_t = output_t;
template<class... Args> int D3D11CreateDevice(Args...) { return device_result; }
namespace platf::dxgi {
''' + function((root / 'src/platform/windows/display_base.cpp').read_text(), '  bool test_dxgi_duplication(') + r'''
}
int main() {
 adapter_t adapter; output_t output;
 for (bool enumeration : {false, true}) {
  for (int status : {0, DXGI_ERROR_UNSUPPORTED, DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, E_ACCESSDENIED, E_DEVICE_FAILED}) {
   duplication_result = status;
   platf::dxgi::capture_initialization_display_unavailable = true; // Every open clears stale reasons.
   assert(platf::dxgi::test_dxgi_duplication(adapter, output, enumeration) == (status == 0));
   assert(!platf::dxgi::capture_initialization_display_unavailable);
  }
 }
 duplication_result = DXGI_ERROR_UNSUPPORTED;
 retry_sleeps = 0;
 assert(!platf::dxgi::test_dxgi_duplication(adapter, output, false, std::chrono::steady_clock::now() + 50ms));
 assert(retry_sleeps == 0);
 device_result = E_DEVICE_FAILED;
 assert(!platf::dxgi::test_dxgi_duplication(adapter, output, false));
 assert(!platf::dxgi::capture_initialization_display_unavailable);
 device_result = 0; query_result = E_DEVICE_FAILED;
 assert(!platf::dxgi::test_dxgi_duplication(adapter, output, false));
 assert(!platf::dxgi::capture_initialization_display_unavailable);
}
'''

nvhttp_source = (root / 'src/nvhttp.cpp').read_text()
driver = common + r'''
#include <stop_token>
namespace VDISPLAY {
enum class DRIVER_STATUS { UNKNOWN, OK };
enum class DRIVER_SELECTION { UNKNOWN };
std::stop_source timer;
int stage = 0, expire_at = 0;
void ensureVirtualDisplayRegistryDefaults() {}
bool run_stage(std::stop_token stop) {
 assert(!stop.stop_requested());
 if (++stage == expire_at) timer.request_stop();
 return !stop.stop_requested();
}
bool ensure_driver_is_ready(std::stop_token stop = {}) { return run_stage(stop); }
DRIVER_STATUS openVDisplayDevice(std::stop_token stop = {}) {
 return run_stage(stop) ? DRIVER_STATUS::OK : DRIVER_STATUS::UNKNOWN;
}
bool startPingThread(std::function<void()>, std::stop_token stop = {}) { return run_stage(stop); }
}
void setVDisplayDriverStatus(VDISPLAY::DRIVER_STATUS, VDISPLAY::DRIVER_SELECTION) {}
void onVDisplayWatchdogFailed() {}
''' + function((root / 'src/process.cpp').read_text(), '  void initVDisplayDriver(') + r'''
int main() {
 using namespace VDISPLAY;
 for (expire_at = 1; expire_at <= 3; ++expire_at) {
  timer = std::stop_source{};
  stage = 0;
  initVDisplayDriver(timer.get_token());
  assert(stage == expire_at);
 }
}
'''
# The driver stays open when a display creation deadline expires. Run the
# real ping loop with cancellation synchronized to its first driver call.
sudovda = (root / 'src/platform/windows/virtual_display_sudovda.cpp').read_text()
watchdog = common + r'''
#include <atomic>
#include <stop_token>
#include <thread>
namespace display_helper::borrow {
std::atomic_bool helper {false};
auto &helper_process() { return helper; }
struct native_mutation_scope_t { static bool enter(bool) { return true; } };
}
using HANDLE = int;
constexpr HANDLE INVALID_HANDLE_VALUE = -1, SUDOVDA_DRIVER_HANDLE = 1;
constexpr int FALSE = 0, DUPLICATE_SAME_ACCESS = 2;
struct VIRTUAL_DISPLAY_GET_WATCHDOG_OUT { int Timeout = 1, Countdown = 1; };
constexpr auto WATCHDOG_INIT_GRACE = std::chrono::seconds(1);
std::atomic_bool g_watchdog_stop_requested {false}, g_watchdog_feed_requested {false};
std::atomic<long long> g_watchdog_grace_deadline_ns {0};
std::recursive_mutex g_virtual_display_operation_mutex;
std::mutex g_watchdog_thread_mutex;
std::thread g_watchdog_thread;
std::stop_source startup;
int pings = 0, closes = 0;
int GetCurrentProcess() { return 1; }
bool DuplicateHandle(int, int, int, HANDLE *out, int, int, int) { *out = 2; return true; }
void CloseHandle(HANDLE handle) { assert(handle == 2); ++closes; }
bool GetWatchdogTimeout(HANDLE, VIRTUAL_DISPLAY_GET_WATCHDOG_OUT &) { return true; }
bool PingDriver(HANDLE) {
 if (++pings == 1) startup.request_stop();
 else g_watchdog_stop_requested = true;
 return true;
}
bool within_grace_period(auto) { return true; }
int steady_ticks_from_time(auto) { return 1; }
void store_watchdog_fail_cb(auto) {}
void dispatch_watchdog_fail_cb(auto) { assert(false); }
''' + function(sudovda, '    void stop_watchdog_thread() {') + '\n' + function(sudovda, '  static bool start_ping_thread_impl(std::function<void()> failCb,') + r'''
int main() {
 assert(start_ping_thread_impl([] {}, startup.get_token()));
 g_watchdog_thread.join();
 assert(startup.stop_requested() && pings == 2 && closes == 1);
 assert(!start_ping_thread_impl([] {}, startup.get_token()));
 assert(!g_watchdog_thread.joinable());
}
'''

startup_struct = nvhttp_source[nvhttp_source.index('    struct stream_display_startup_t'):nvhttp_source.index('    void resolve_physical_startup_fallback(')]
display_helper_source = (root / 'src/platform/windows/display_helper_integration.cpp').read_text()
recovery = common + r'''
#include <array>
#include <cstring>
#include "src/framegen_policy.h"
#include "src/platform/windows/virtual_display_policy.h"
using namespace std::chrono_literals;
using Time = std::chrono::steady_clock::time_point;
Time fake_now = Time{} + 1h;
Time last_create_deadline {};
std::chrono::milliseconds create_delay {};
std::chrono::milliseconds physical_frame_delay {};
bool physical_active = false, physical_ready = true, encoder_selected = true;
bool fail_first_physical = false, lose_recovered_output = false;
bool other_driver_active = false, locked = false;
bool slow_monitors = false;
bool private_catalog = false, queued_apply = false, detach_physical = false;
std::vector<std::string> calls;
struct GUID { unsigned char bytes[16]; };
namespace VDISPLAY {
void cancel_virtual_display_recovery_monitor(GUID) { calls.push_back("cancel-monitor"); }
bool is_virtual_display_output(const std::string &s) { return s == "virtual" || s == "selected-virtual"; }
std::optional<bool> is_any_managed_virtual_display_output(const std::string &s) {
 return is_virtual_display_output(s) || s == "other-driver";
}
bool is_virtual_display_selection(const std::string &s) { return s == "virtual-selection"; }
}
namespace config {
struct video_t {
 enum class virtual_display_mode_e { disabled, per_client };
 virtual_display_mode_e virtual_display_mode = virtual_display_mode_e::disabled;
 std::string output_name;
 enum class virtual_display_layout_e { extended, exclusive };
 struct dd_t { enum class config_option_e { verify_only, ensure_active, ensure_only_display }; };
} video;
std::optional<std::string> output = "physical", deferred_output;
auto runtime_output_name_override() { return output; }
bool is_virtual_output_override_deferred(const std::string &output_name) { return deferred_output == output_name; }
void set_runtime_output_name_override(std::optional<std::string> v) {
 output = v;
 deferred_output.reset();
}
}
namespace rtsp_stream {
struct launch_session_t {
 unsigned id = 1;
 std::string unique_id = "session";
 bool input_only = false, secondary_game_client = false;
 bool requested_resolution_only = private_catalog;
 int width = 1920, height = 1080, fps = 60000;
 std::array<unsigned char, 16> virtual_display_guid_bytes {};
 bool capture_display_recovery = false, normal_vdd_identity_newly_reserved = false;
 std::string client_uuid = "client"; unsigned normal_vdd_identity_token = 0;
 std::string virtual_display_device_id;
 bool virtual_display = false, client_requests_virtual_display = false;
 std::optional<bool> client_virtual_display_override, display_preparation_client_virtual_override;
 std::optional<config::video_t::virtual_display_mode_e> virtual_display_mode_override;
 std::optional<config::video_t::virtual_display_layout_e> virtual_display_layout_override;
 std::optional<config::video_t::dd_t::config_option_e> dd_config_option_override;
 std::optional<std::string> output_name_override = "physical";
 bool virtual_display_preparation_override = false, display_config_preapplied = true, display_config_preapply_attempted = false;
 bool virtual_display_failed = false, normal_vdd_capacity_rejected = false;
 bool virtual_display_request_resolved = false, virtual_display_recreated_on_demand = false, virtual_display_needs_resume_apply = false;
 std::optional<Time> virtual_display_ready_since;
 std::optional<bool> virtual_display_hdr_enabled;
 std::optional<std::string> physical_fallback_output;
 std::string virtual_display_catalog_error;
};
bool hdr_capture_required(const launch_session_t &, const config::video_t &) { return false; }
}
namespace audio { struct display_change_hold_t {}; }
namespace mail {
constexpr int shutdown = 0;
struct event_t { bool peek() { return false; } };
struct man_t { template<class T> event_t *event(int) { static event_t e; return &e; } };
man_t *man = nullptr;
}
bool active = false, protected_peer = false;
bool has_stream_session_activity() { return active; }
bool selected_display_active = true, recovery_display_active = true, lose_display_during_open = false;
namespace boost { bool iequals(const std::string &a, const std::string &b) { return a == b; } }
void apply_rtsp_framegen_refresh_policy(rtsp_stream::launch_session_t &, bool uses_virtual, bool) { assert(!uses_virtual); }
namespace platf { bool is_lock_screen_active() { return locked; } }
namespace display_device {
enum class DeviceEnumerationDetail { Minimal };
struct Device {
 std::string m_device_id, m_display_name;
 bool m_info = true;
};
std::optional<std::string> active_display_name_for_device_id(const std::string &device_id) {
 if (device_id == "other-driver") return "other";
 if (device_id == "physical-id" && physical_active) return "physical";
 if (device_id == "selected-virtual" && selected_display_active) return "selected-display";
 if (device_id == "virtual" && recovery_display_active) return "virtual";
 return std::nullopt;
}
}
struct remote_display_topology {
 static remote_display_topology &instance() { static remote_display_topology t; return t; }
 void rollback_normal_game_identity(const std::string &, unsigned) {}
 auto protected_remote_monitor_client_ids() { return protected_peer ? std::vector<int>{1} : std::vector<int>{}; }
};
bool creation_ok = true, apply_ok = true, cache_ok = true, encoder_ok = true;
namespace video {
std::vector<capture_probe_result_e> results;
std::optional<std::string> first_probed_output;
capture_probe_result_e probe_capture(const config_t &config, std::optional<Time> deadline = std::nullopt) {
 if (deadline) assert(*deadline > fake_now);
 if (config.capture_output == "other") return capture_probe_result_e::ready;
 if (config.capture_output == "slow-1" || config.capture_output == "slow-2") {
  fake_now = deadline.value();
  return capture_probe_result_e::capture_failed;
 }
 if (!encoder_selected) return capture_probe_result_e::encoder_unavailable;
 if (config.capture_output == "physical" && config.capture_source == capture_source_e::exact_output) {
  calls.push_back("physical-capture");
  if (fake_now + physical_frame_delay >= deadline.value()) {
   fake_now = *deadline;
   return capture_probe_result_e::capture_failed;
  }
  fake_now += physical_frame_delay;
  if (fail_first_physical && std::count(calls.begin(), calls.end(), "physical-capture") == 1)
   return capture_probe_result_e::capture_failed;
  return physical_ready ? capture_probe_result_e::ready : capture_probe_result_e::capture_failed;
 }
 assert(config.framerate == 60 && config.framerateX100 == 6000);
 calls.push_back("capture"); assert(!results.empty());
 if (std::count(calls.begin(), calls.end(), "capture") > 1) {
  assert(config.capture_source == capture_source_e::exact_output && config.capture_output == "virtual");
 } else {
  first_probed_output = config.capture_source == capture_source_e::exact_output ? config.capture_output : std::nullopt;
 }
 if (config.capture_output == "selected-display" && lose_display_during_open) selected_display_active = false;
 if (config.capture_output == "virtual" && lose_recovered_output) recovery_display_active = false;
 auto result = results.front(); results.erase(results.begin()); return result;
}
bool clear_pending_virtual_display_adapter_hint(unsigned) { calls.push_back("clear_hint"); return true; }
bool has_successful_encoder_probe() { return cache_ok; }
int probe_encoders() { calls.push_back("encoder"); return !encoder_ok; }
int probe_encoders_until(Time deadline) {
 assert(deadline > fake_now);
 if (cache_ok && encoder_selected) return 0;
 if (config::output == "physical-id") {
  calls.push_back("physical-encoder");
  encoder_selected = true;
  return 0;
 }
 encoder_selected = encoder_ok;
 return probe_encoders();
}
}
namespace display_helper_integration {
constexpr auto kStreamStartApplyVerificationTimeout = 8s;
auto enumerate_devices(display_device::DeviceEnumerationDetail) {
 std::vector<display_device::Device> devices {{"virtual", "virtual"}};
 if (other_driver_active) devices.push_back({"other-driver", "other"});
 if (slow_monitors) {
  devices.push_back({"id-1", "slow-1"});
  devices.push_back({"id-2", "slow-2"});
 }
 if (physical_active) devices.push_back({"physical-id", "physical"});
 return std::optional {devices};
}
auto capture_physical_topology() {
 std::vector<std::vector<std::string>> topology;
 if (physical_active) topology.push_back({"physical-id"});
 return std::optional {topology};
}
void restore_physical_topology(const std::vector<std::vector<std::string>> &) {
 calls.push_back("restore-physical"); physical_active = true;
}
std::mutex &pending_apply_execution_mutex() {
 static std::mutex mutex;
 return mutex;
}
bool disarm_pending_restore(std::function<bool()>, Time, bool) { calls.push_back("disarm-fallback"); return true; }
enum class ApplyRetryPolicy { StreamStart };
struct PendingApplyState {
 bool has_session = true;
 unsigned session_id = 1;
 struct { std::string unique_id = "session", client_uuid = "client"; } session_snapshot;
 struct {
  struct configuration_t { std::string m_device_id; };
  std::optional<configuration_t> configuration {configuration_t {"selected-virtual"}};
 } request;
};
std::optional<PendingApplyState> &pending_apply_state() {
 static std::optional<PendingApplyState> state;
 return state;
}
std::mutex &pending_apply_mutex() {
 static std::mutex mutex;
 return mutex;
}
bool device_id_equals_ci(const std::string &lhs, const std::string &rhs) {
 return !lhs.empty() && lhs == rhs; // Mock IDs use a single spelling.
}
''' + function(display_helper_source, '  bool has_pending_apply_for_session_display(') + '\n' + function(display_helper_source, '  void cancel_pending_apply_for_session(') + r'''
namespace helpers {
std::optional<int> build_request_from_session(const config::video_t &, const rtsp_stream::launch_session_t &s, bool) {
 if (s.virtual_display_layout_override == config::video_t::virtual_display_layout_e::exclusive) {
  assert(s.dd_config_option_override == config::video_t::dd_t::config_option_e::ensure_only_display);
 } else {
  assert(s.dd_config_option_override == config::video_t::dd_t::config_option_e::ensure_active);
 }
 calls.push_back("request"); return 1;
}
}
bool apply(int, void *, const std::function<bool()> &, ApplyRetryPolicy, std::chrono::steady_clock::time_point) {
 calls.push_back("apply"); return apply_ok;
}
}
auto make_stream_start_restore_disarm(std::function<bool()> c, std::chrono::steady_clock::time_point) {
 return [c] { assert(!c()); calls.push_back("disarm"); };
}
''' + function(nvhttp_source, '    video::config_t session_capture_probe_config(') + '\n' + function(nvhttp_source, '    std::optional<std::string> probe_physical_capture(').replace('std::chrono::steady_clock::now()', 'fake_now') + '\n' + startup_struct + '\n' + function(nvhttp_source, '    void resolve_physical_startup_fallback(') + r'''
void prepare_virtual_display_for_session(
 const std::shared_ptr<rtsp_stream::launch_session_t> &s, audio::display_change_hold_t &,
 bool idle, bool changes, bool input_only, std::optional<std::string> &output,
 std::optional<unsigned> &, void *, const std::function<void()> &disarm,
 const std::function<bool()> &cancelled, std::chrono::steady_clock::time_point deadline,
 bool preserve, bool, bool skip_snapshot, bool reserve_normal_identity, stream_display_startup_t *startup = nullptr) {
 if (startup && creation_ok) startup->created_virtual_display = true;
 assert(skip_snapshot);
 assert(idle && changes && !input_only && !preserve && !cancelled());
 assert(!s->output_name_override && !config::output && !output);
 assert(s->virtual_display && s->client_requests_virtual_display && s->client_virtual_display_override == true);
 assert(s->virtual_display_mode_override == config::video_t::virtual_display_mode_e::per_client);
 disarm(); calls.push_back("create");
 last_create_deadline = deadline;
 fake_now += create_delay;
 s->virtual_display_guid_bytes.front() = 1;
 s->normal_vdd_identity_token = reserve_normal_identity ? 7 : 0;
 s->virtual_display_failed = !creation_ok;
 if (creation_ok) { s->virtual_display_device_id = "virtual"; output = "virtual"; config::output = "virtual"; }
}
''' + function(nvhttp_source, '    bool recover_failed_capture_for_session(').replace('std::chrono::steady_clock::now()', 'fake_now') + r'''
namespace util {
template<class F> struct guard_t { F callback; ~guard_t() { callback(); } };
template<class F> auto fail_guard(F callback) { return guard_t<F>{callback}; }
}
namespace platf::virtual_display_cleanup {
int cleanups = 0;
bool run(const char *, bool restore) { assert(restore); ++cleanups; return true; }
}
''' + function((root / 'src/nvhttp.cpp').read_text(), '  bool recover_capture_display_for_webrtc(') + '\n' + function((root / 'src/nvhttp.cpp').read_text(), '  void rollback_capture_display_recovery(') + r'''
int main() {
 using enum video::capture_probe_result_e;
 audio::display_change_hold_t audio;
 bool last_preapplied = false;
 unsigned last_identity_token = 0;
 auto run = [&](std::vector<video::capture_probe_result_e> results, bool may_change = true, bool input = false, bool secondary = false, bool use_pin = true, std::optional<std::string> virtual_id = std::nullopt) {
  calls.clear(); video::results = std::move(results);
  auto session = std::make_shared<rtsp_stream::launch_session_t>();
  session->input_only = input; session->secondary_game_client = secondary;
  std::optional<std::string> output = use_pin ? std::optional<std::string>{"physical"} : std::nullopt; config::output = output;
  if (virtual_id) {
   session->virtual_display = true;
   session->virtual_display_device_id = *virtual_id;
   session->display_config_preapplied = false;
   output = *virtual_id;
   config::output = config::is_virtual_output_override_deferred(*virtual_id) ? std::nullopt : output;
  }
  std::optional<unsigned> hint = 7;
  bool revert = false;
  VDISPLAY::policy::retained_resume_recovery_rearm_t rearm;
  rearm.stage(VDISPLAY::policy::retained_resume_reuse_path_e::prepared_existing_display, [] {});
  const auto result = recover_failed_capture_for_session(session, audio, output, hint, may_change, false, revert, &rearm);
  if (session->capture_display_recovery) { assert(revert && !rearm.pending()); }
  last_preapplied = session->display_config_preapplied;
  last_identity_token = session->normal_vdd_identity_token;
  return result;
 };
 assert(run({ready})); assert((calls == std::vector<std::string>{"capture"}));
 assert(run({capture_failed})); assert((calls == std::vector<std::string>{"capture"}));
 auto run_virtual = [&](std::vector<video::capture_probe_result_e> results, std::string device_id = "selected-virtual") {
  video::first_probed_output.reset();
  return run(std::move(results), true, false, false, true, device_id);
 };
 assert(run_virtual({ready}));
 assert(video::first_probed_output == "selected-display" && calls.size() == 1);
 assert(run_virtual({capture_failed})); // An active virtual display may be on the secure desktop.
 assert(video::first_probed_output == "selected-display" && calls.size() == 1);
 lose_display_during_open = true;
 assert(run_virtual({ready, ready}));
 assert(video::first_probed_output == "selected-display" && std::count(calls.begin(), calls.end(), "create") == 1);
 lose_display_during_open = false;
 assert(run_virtual({ready})); // A missing virtual target ordinarily requires recovery.
 assert(video::first_probed_output == "virtual" && std::count(calls.begin(), calls.end(), "create") == 1);
 config::deferred_output = "selected-virtual";
 assert(run_virtual({ready}));
 assert(!video::first_probed_output && (calls == std::vector<std::string>{"capture"}));
 assert(config::deferred_output == "selected-virtual" && !config::output);
 assert(run_virtual({capture_failed})); // Secure-desktop failures can retry after admission.
 assert(!video::first_probed_output && (calls == std::vector<std::string>{"capture"}));
 assert(run_virtual({display_unavailable, ready}));
 assert(!video::first_probed_output && std::count(calls.begin(), calls.end(), "create") == 1);
 // Unlock has published the override, but APPLY is still queued before RTSP admission.
 auto &pending_apply = display_helper_integration::pending_apply_state();
 pending_apply.emplace();
 assert(run_virtual({ready}));
 assert(!video::first_probed_output && (calls == std::vector<std::string>{"capture"}));
 assert(!config::deferred_output && config::output == "selected-virtual" && pending_apply);
 assert(run_virtual({display_unavailable, ready}));
 assert(!video::first_probed_output && std::count(calls.begin(), calls.end(), "create") == 1);
 pending_apply->session_id = 2;
 assert(run_virtual({ready}));
 assert(video::first_probed_output == "virtual" && std::count(calls.begin(), calls.end(), "create") == 1);
 pending_apply->session_id = 1;
 pending_apply->request.configuration->m_device_id = "other-virtual";
 assert(run_virtual({ready}));
 assert(video::first_probed_output == "virtual" && std::count(calls.begin(), calls.end(), "create") == 1);
 pending_apply.reset();
 assert(run_virtual({ready}, "")); // An unpublished identity must also go through recovery.
 assert(video::first_probed_output == "virtual" && std::count(calls.begin(), calls.end(), "create") == 1);
 recovery_display_active = false;
 assert(!run_virtual({}));
 assert(std::count(calls.begin(), calls.end(), "create") == 1);
 assert(std::count(calls.begin(), calls.end(), "capture") == 0);
 recovery_display_active = selected_display_active = true;
 config::video.output_name = "missing-configured-display";
 assert(run({display_unavailable, ready}, true, false, false, false));
 assert(video::first_probed_output == "missing-configured-display" && last_identity_token == 7);
 assert(run({ready}));
 assert(!video::first_probed_output); // Session pin retains normal fallback semantics.
 config::video.output_name = "virtual-selection";
 assert(run({ready}, true, false, false, false));
 assert(!video::first_probed_output);
 config::video.output_name.clear();
 assert(run({display_unavailable, ready}));
 assert((calls == std::vector<std::string>{"capture", "clear_hint", "disarm", "create", "request", "apply", "capture"}));
 assert(!run({display_unavailable, display_unavailable}));
 assert(std::count(calls.begin(), calls.end(), "create") == 1);
 assert(run({}, false)); assert(calls.empty());
 protected_peer = true; assert(!run({display_unavailable})); assert(calls.size() == 1); protected_peer = false;
 assert(run({}, true, false, true)); assert(calls.empty());
 assert(run({}, true, true)); assert(calls.empty());
 active = true; assert(run({})); assert(calls.empty()); active = false;
 creation_ok = false; assert(!run({display_unavailable})); assert(calls.back() == "create"); creation_ok = true;
 apply_ok = false; assert(run({display_unavailable, ready}));
 assert(calls.back() == "capture" && !last_preapplied);
 assert(run({display_unavailable, capture_failed})); // A secure desktop keeps its ordinary runtime retries.
 assert(calls.back() == "capture" && !last_preapplied);
 assert(!run({display_unavailable, display_unavailable}));
 assert(calls.back() == "capture" && !last_preapplied); apply_ok = true;
 cache_ok = false; encoder_ok = false; assert(!run({display_unavailable})); assert(calls.back() == "encoder");
 encoder_ok = true; assert(run({display_unavailable, ready}));
 assert(std::count(calls.begin(), calls.end(), "encoder") == 1);
 cache_ok = true;

 // Two stalled first-frame waits cannot consume the third monitor's turn.
 slow_monitors = physical_active = true;
 const auto scan_start = fake_now;
 assert(probe_physical_capture({}) == "physical-id");
 assert(fake_now < scan_start + 2s);
 slow_monitors = false;
 const auto stalled_start = fake_now;
 physical_frame_delay = 2500ms;
 assert(!probe_physical_capture({}));
 assert(fake_now == stalled_start + 2s);
 physical_frame_delay = 0ms;
 physical_active = false;

 // Exercise the RTSP recovery path, with controlled time and independent
 // physical/virtual readiness. The same startup deadline reaches creation.
 auto run_rtsp = [&](bool with_physical, std::chrono::milliseconds elapsed,
                     std::chrono::milliseconds creation_time, bool expected,
                     bool expected_fallback, bool expected_recovery, bool preflight_physical = true) {
  calls.clear();
  auto session = std::make_shared<rtsp_stream::launch_session_t>();
  session->virtual_display = true;
  session->virtual_display_device_id = "selected-virtual";
  session->virtual_display_guid_bytes.front() = 1;
  std::optional<std::string> output = "selected-virtual";
  config::output = output;
  physical_active = with_physical && preflight_physical;
  const auto start = fake_now;
  stream_display_startup_t startup { .deadline = start + 8s };
  resolve_physical_startup_fallback(startup, *session);
  const auto budgeted_physical = !private_catalog && physical_active && physical_ready && !fail_first_physical;
  assert(startup.deadline == start + (budgeted_physical ? 5s : 8s));
  physical_active = with_physical && !detach_physical;
  fake_now += elapsed;
  create_delay = creation_time;
  last_create_deadline = {};
  selected_display_active = lose_display_during_open;
  config::deferred_output.reset();
  if (locked && physical_active) {
   selected_display_active = true;
   config::deferred_output = output;
   config::output.reset();
  }
  if (expected_fallback && budgeted_physical) config::deferred_output = "selected-virtual";
  video::results = (queued_apply || recovery_display_active) ? std::vector{ready} : std::vector<video::capture_probe_result_e>{};
  if (lose_display_during_open) video::results.insert(video::results.begin(), ready);
  if (queued_apply || (expected_fallback && elapsed >= 5s && budgeted_physical)) pending_apply.emplace();
  std::optional<unsigned> hint = 7;
  bool revert = false;
  const auto result = recover_failed_capture_for_session(session, audio, output, hint, true, false, revert, nullptr, true, &startup);
  assert(result == expected);
  assert(startup.created_virtual_display == (expected_recovery && creation_ok));
  if (result) assert(!startup.encoder_probe_failed);
  assert(session->physical_fallback_output == (expected_fallback ? std::optional<std::string>{"physical-id"} : std::nullopt));
  assert((std::count(calls.begin(), calls.end(), "create") == 1) == expected_recovery);
  const bool physical_before_recovery = budgeted_physical || (with_physical && physical_ready && !detach_physical && !private_catalog);
  if (expected_recovery) assert(last_create_deadline == (physical_before_recovery ? start + 5s : start + elapsed + 8s));
  if (expected_fallback) {
   assert(!session->virtual_display && !session->virtual_display_guid_bytes.front() && !pending_apply);
   assert(output == "physical-id" && config::output == output && !config::deferred_output);
   selected_display_active = true;
   assert(session->physical_fallback_output == "physical-id");
  }
 };
 run_rtsp(true, 4s, 500ms, true, false, true); // Ready at 4.5 seconds.
 run_rtsp(true, 5s, 0ms, true, true, false); // Setup used the shared budget.
 // A lone WGC monitor can publish after one second within its two-second
 // share. Count preflight time against setup and verify the final open too.
 const auto slow_start = fake_now;
 physical_frame_delay = 1250ms;
 run_rtsp(true, 3750ms, 0ms, true, true, false);
 assert(fake_now == slow_start + 5s + physical_frame_delay);
 assert(std::count(calls.begin(), calls.end(), "physical-capture") == 2);
 physical_frame_delay = 0ms;
 run_rtsp(true, 4s, 2s, true, true, true); // Recovery cannot start a new budget.
 creation_ok = false;
 run_rtsp(true, 1s, 100ms, true, true, true); // Early recovery failure switches immediately.
 creation_ok = true;
 run_rtsp(false, 4s, 2s, true, false, true); // Headless recovery can succeed past five seconds.
 // Recovery on a different GPU must select a working encoder before the physical open.
 cache_ok = encoder_ok = false;
 run_rtsp(true, 1s, 100ms, true, true, true);
 assert(calls[calls.size()-2] == "physical-encoder" && calls.back() == "physical-capture");
 cache_ok = encoder_ok = true;
 lose_recovered_output = true;
 run_rtsp(true, 1s, 100ms, true, true, true);
 assert(!recovery_display_active);
 lose_recovered_output = false;
 // A temporary preflight failure must not lose a desktop detached by exclusive setup.
 fail_first_physical = detach_physical = true;
 run_rtsp(true, 1s, 100ms, true, true, true);
 assert(std::count(calls.begin(), calls.end(), "restore-physical") == 1);
 fail_first_physical = detach_physical = false;
 recovery_display_active = false;
 lose_display_during_open = true;
 run_rtsp(true, 1s, 100ms, true, true, true);
 assert(video::first_probed_output == "selected-display");
 lose_display_during_open = false;
 run_rtsp(true, 1s, 100ms, true, true, true, false); // Both identities miss; physical still gets a real probe.
 run_rtsp(true, 5s, 0ms, true, true, false, false); // A late desktop does not restart the deadline.
 physical_ready = false;
 run_rtsp(true, 1s, 100ms, false, false, true);
 assert(calls.back() == "physical-capture"); // A named monitor alone is insufficient.
 physical_ready = true;
 run_rtsp(false, 1s, 100ms, false, false, true);
 // An unlocked session must not treat a deferred request as a successful open.
 queued_apply = true;
 run_rtsp(false, 1s, 100ms, false, false, true);
 assert(!pending_apply);
 locked = true;
 run_rtsp(false, 1s, 100ms, true, false, false);
 assert(pending_apply);
 pending_apply.reset();
 locked = queued_apply = false;
 // A private requested-resolution catalog cannot be served by the desktop.
 private_catalog = true;
 run_rtsp(true, 1s, 100ms, false, false, true, false);
 assert(std::count(calls.begin(), calls.end(), "physical-capture") == 0);
 // A locked desktop can defer ordinary sessions, but its default output
 // cannot stand in for a missing private requested-resolution display.
 locked = queued_apply = true;
 run_rtsp(false, 1s, 100ms, false, false, true);
 assert(std::count(calls.begin(), calls.end(), "capture") == 0 && !pending_apply);
 // The device can already be active while the runtime override is still deferred.
 run_rtsp(true, 1s, 100ms, false, false, true);
 assert(std::count(calls.begin(), calls.end(), "capture") == 0 && !pending_apply);
 locked = queued_apply = false;
 private_catalog = false;
 // A second provider's virtual output is not a physical fallback.
 other_driver_active = true;
 run_rtsp(false, 1s, 100ms, false, false, true);
 other_driver_active = false;
 // A cold encoder cache must not hide the desktop before an exclusive APPLY.
 encoder_selected = false;
 detach_physical = true;
 run_rtsp(true, 5s, 0ms, true, true, false);
 assert(std::count(calls.begin(), calls.end(), "restore-physical") == 1);
 detach_physical = false;
 recovery_display_active = selected_display_active = true;
 physical_active = false;
 create_delay = 0ms;
 // A disabled normal VDD mode must never veto actual display-failure recovery.
 assert(config::video.virtual_display_mode == config::video_t::virtual_display_mode_e::disabled);
 auto browser = std::make_shared<rtsp_stream::launch_session_t>();
 calls.clear(); config::output.reset(); video::results = {display_unavailable, ready};
 assert(recover_capture_display_for_webrtc(browser, audio));
 assert(browser->capture_display_recovery && browser->virtual_display && browser->normal_vdd_identity_token == 0);
 rollback_capture_display_recovery(browser);
 assert(platf::virtual_display_cleanup::cleanups == 1);
 auto failed_browser = std::make_shared<rtsp_stream::launch_session_t>();
 calls.clear(); config::output.reset(); video::results = {display_unavailable, display_unavailable};
 assert(!recover_capture_display_for_webrtc(failed_browser, audio));
 assert(!config::output);
 rollback_capture_display_recovery(failed_browser);
 assert(platf::virtual_display_cleanup::cleanups == 2);
 auto normal = std::make_shared<rtsp_stream::launch_session_t>();
 rollback_capture_display_recovery(normal);
 assert(platf::virtual_display_cleanup::cleanups == 2);

}
'''

# Run the Windows abort guards after physical fallback has cleared the session VDD.
teardown_marker = 'auto virtual_display_teardown_guard = util::fail_guard('


def teardown_guard(route):
    start = nvhttp_source.index(teardown_marker, nvhttp_source.index('stream_display_startup_t display_startup {', route))
    return function(nvhttp_source[start:], '[&]() {') + '();'


resume_route = nvhttp_source.index('bool revert_display_configuration {false};')
record_creation = function(nvhttp_source, '            if (startup && !display_info->reused_existing)')
abort_cleanup = common + r'''
namespace stream::session { struct cleanup_reservation_t { ~cleanup_reservation_t() {} }; }
namespace config { struct { struct { bool config_revert_on_disconnect = true; } dd; } video; }
namespace platf::virtual_display_cleanup {
int cleanups = 0;
void run(const char *, bool) { ++cleanups; }
}
bool active = false;
bool has_stream_session_activity() { return active; }
int main() {
 struct Session { bool virtual_display = false; std::string virtual_display_catalog_error; } session;
 auto *launch_session = &session;
 struct Startup { bool created_virtual_display = false; } display_startup;
 auto abort_request = [&] {
''' + teardown_guard(0) + '\n' + teardown_guard(resume_route) + r'''
 };
 using platf::virtual_display_cleanup::cleanups;
 abort_request();
 assert(cleanups == 0);
 auto *startup = &display_startup;
 struct Creation { bool reused_existing; };
 auto created = [&](const Creation *display_info) {
''' + record_creation + r'''
 };
 Creation reused {true}, fresh {false};
 created(&reused);
 abort_request();
 assert(cleanups == 0);
 created(&fresh);
 created(&reused);
 session.virtual_display_catalog_error = "preserve existing catalog";
 abort_request();
 assert(cleanups == 0);
 session.virtual_display_catalog_error.clear();
 active = true;
 abort_request();
 assert(cleanups == 0);
 active = false;
 abort_request();
 assert(cleanups == 2);
}
'''

preservation = common + r'''
namespace display_helper_integration {
int snapshots = 0;
bool snapshot_current_display_state(const std::function<bool()> &, std::chrono::steady_clock::time_point) { ++snapshots; return true; }
}
struct session_t { bool capture_display_recovery = false; std::optional<std::string> output_name_override; };
struct app_t { std::optional<std::string> output_name_override = "physical"; } _app;
void prepare_snapshot(bool no_active_sessions, bool capture_display_recovery) {
 std::function<bool()> display_startup_cancelled = [] { return false; };
 auto display_startup_deadline = std::chrono::steady_clock::now();
''' + function((root / 'src/nvhttp.cpp').read_text(), '      if (no_active_sessions && !capture_display_recovery) {') + r'''
}
int main() {
 prepare_snapshot(true, false);
 assert(display_helper_integration::snapshots == 1);
 prepare_snapshot(true, true);
 assert(display_helper_integration::snapshots == 1); // Retry keeps the original restore baseline.

}
'''

# Execute each backend's actual early guards. The driver mutation boundary is
# represented by a return value after those guards, so unknown topology is
# exercised for both backends without a Windows desktop or installed driver.
startup = r'''
#include <cassert>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <vector>
#include "src/platform/windows/virtual_display_policy.h"
#define BOOST_LOG(level) std::ostringstream()
struct LUID {};
struct snapshot_t { bool enumeration_available = false; std::vector<std::string> display_names; } physical;
auto active_physical_displays() { return physical; }
std::mutex g_ensure_display_acquire_mutex;
namespace platf {
enum class adapter_output_match_e { no_match };
auto adapter_drives_any_output(LUID, const std::vector<std::string> &) { return adapter_output_match_e::no_match; }
}
enum class ensure_display_readiness_e { existing_display };
struct ensure_display_result { ensure_display_readiness_e readiness{}; bool create = false; };
'''
for backend in ('SUNSHINE', 'SUDOVDA'):
    source = (root / f'src/platform/windows/virtual_display_{backend.lower()}.cpp').read_text()
    signature = f'VDISPLAY_{backend}::ensure_display_result VDISPLAY_{backend}::ensure_display('
    body = function(source, signature)
    body = body[:body.index('  if (required_adapter_luid) {')]
    body = body.replace(signature, f'ensure_display_result probe_{backend}(')
    startup += body + '  result.create = true; return result;\n}\n'
startup += r'''
int main() {
 for (auto probe : {&probe_SUNSHINE, &probe_SUDOVDA}) {
  physical = {false, {}};
  assert(probe(std::nullopt, true).create);
  assert(!probe(std::nullopt, false).create);
  physical = {true, {}};
  assert(probe(std::nullopt, true).create);
  assert(!probe(std::nullopt, false).create);
  physical = {true, {"physical"}};
  assert(!probe(std::nullopt, true).create);
 }
}
'''

http_source = (root / 'src/nvhttp.cpp').read_text()
call_marker = '      if (!launch_session->input_only && !recover_failed_capture_for_session('
resume_argument = http_source.index('revert_display_configuration, &retained_resume_recovery_rearm')
retained_branch = function(http_source, '    if (joining_existing_game_output && !secondary_game_client')
resume_start = http_source.rfind(call_marker, 0, resume_argument)
assert resume_start >= 0
resume_statement = function(http_source[resume_start:], call_marker)
base_source = (root / 'src/platform/windows/display_base.cpp').read_text()
classification_start = base_source.index('      if (enumeration_failed) {')
classification_end = base_source.index('      BOOST_LOG(error) << "Failed to locate an output device"', classification_start)
classification_body = base_source[classification_start:classification_end]

call_sites = common + r'''
namespace audio { struct display_change_hold_t {}; }
namespace rtsp_stream { struct launch_session_t { bool input_only=false, normal_vdd_capacity_rejected=false, virtual_display=false; std::string virtual_display_device_id; }; }
namespace VDISPLAY {
 std::optional<bool> is_any_managed_virtual_display_output(const std::string &id) { return id == "retained"; }
}
struct Rearm { bool pending() const { return false; } };
void resolve_physical_startup_fallback(int &, const rtsp_stream::launch_session_t &s) {
 assert(s.virtual_display_device_id == "retained");
}
namespace dispatch { bool include_request_identity_log_fields(int) { return false; } }
struct Tree {
 int status = 0, accepted = 1;
 std::string message;
 void put(const char *name, int value) {
  if (std::string_view(name) == "root.<xmlattr>.status_code") status = value;
  else accepted = value;
 }
 void put(const char *, const char *value) { message = value; }
};
int probes=0; bool may_change_seen=true, recovery_succeeded=true;
bool recover_failed_capture_for_session(const std::shared_ptr<rtsp_stream::launch_session_t> &, audio::display_change_hold_t &, std::optional<std::string> &, std::optional<unsigned> &, bool may_change, bool, bool &, Rearm *, bool, const int *) { ++probes;may_change_seen=may_change;return recovery_succeeded; }
void launch_call(bool input, Tree &tree) {
 auto launch_session=std::make_shared<rtsp_stream::launch_session_t>();launch_session->input_only=input;
 audio::display_change_hold_t request_audio_hold;
 std::optional<std::string> pending_output_override;std::optional<unsigned> pending_adapter_hint;
 bool encoder_probe_failed=false, revert_display_configuration=false;int trace_id=0,display_startup=0;
''' + function((root/'src/nvhttp.cpp').read_text(), '      if (!launch_session->input_only && !recover_failed_capture_for_session(') + r'''
}
void resume_call(bool input, bool joining_existing_game_output, Tree &tree, bool retained_virtual = false, bool secondary_game_client = false) {
 auto launch_session=std::make_shared<rtsp_stream::launch_session_t>();launch_session->input_only=input;
 audio::display_change_hold_t request_audio_hold;
 std::optional<std::string> pending_output_override;std::optional<unsigned> pending_adapter_hint;
 const bool is_input_only = input;
 const std::optional<std::string> retained_game_device_id = retained_virtual ? "retained" : "desktop";
 Rearm retained_resume_recovery_rearm;
 bool encoder_probe_failed=false, revert_display_configuration=false;int trace_id=0,display_startup=0;
''' + retained_branch + r'''
''' + resume_statement + r'''
}
int main() {
 Tree launch, resume;
 launch_call(true,launch);resume_call(true,false,resume);assert(probes==0);
 launch_call(false,launch);assert(probes==1 && may_change_seen);
 resume_call(false,true,resume);assert(probes==2 && !may_change_seen);
 resume_call(false,false,resume);assert(probes==3 && may_change_seen);
 resume_call(false,true,resume,true);assert(probes==4 && may_change_seen);
 resume_call(false,true,resume,true,true);assert(probes==5 && !may_change_seen);
 recovery_succeeded = false;
 launch_call(false,launch);
 resume_call(false,false,resume);
 for (const auto &response : {launch, resume}) {
  assert(response.status == 503 && response.accepted == 0);
  assert(response.message == "The requested display is unavailable for capture. Try again.");
 }
}
'''

# Carry the verified device across the RTSP snapshot and allocation boundary.
snapshot = function((root / 'src/rtsp.cpp').read_text(), '  std::shared_ptr<launch_session_t> launch_session_t::clone_for_startup()')
pin_copy = '\n'.join(line for line in snapshot.splitlines() if any(field in line for field in (
    'physical_fallback_output', 'requested_resolution_only', 'virtual_display_device_id', 'virtual_display ='
)))
source_switch = function((root / 'src/stream.cpp').read_text(), '      switch (capture_plan.source)')
handoff = common + r'''
#include <stdexcept>
#define _WIN32
namespace remote_session { enum class capture_source_e { synthetic_black, exact_output, invalid, active_output }; }
struct Launch {
 std::optional<std::string> physical_fallback_output;
 bool requested_resolution_only = false;
 bool virtual_display = false;
 std::string virtual_display_device_id;
 Launch clone() const {
  auto snapshot = std::make_shared<Launch>();
''' + pin_copy + r'''
  return *snapshot;
 }
};
video::config_t allocate(Launch launch_session, remote_session::capture_source_e source) {
 struct Session { struct { video::config_t monitor; } config; };
 auto session = std::make_shared<Session>();
 struct { remote_session::capture_source_e source; std::string output; } capture_plan {source, "remote"};
''' + source_switch + r'''
 return session->config.monitor;
}
int main() {
 using enum remote_session::capture_source_e;
 Launch launch;
 launch.physical_fallback_output = "physical-id";
 auto pinned = allocate(launch.clone(), active_output);
 // A mirror must join this same game producer. A private exact_output
 // producer would contend with the mirror for the same DXGI duplication.
 assert(pinned.capture_source == video::capture_source_e::active_output);
 assert(pinned.capture_output == "physical-id");
 assert(allocate(launch.clone(), exact_output).capture_output == "remote");
 assert(!allocate(launch.clone(), synthetic_black).capture_output);
 assert(allocate(Launch{}, active_output).capture_source == video::capture_source_e::active_output);
 Launch private_launch;
 private_launch.requested_resolution_only = private_launch.virtual_display = true;
 private_launch.virtual_display_device_id = "private-id";
 assert(allocate(private_launch.clone(), active_output).capture_output == "private-id");
 private_launch.virtual_display_device_id.clear();
 try {
  (void) allocate(private_launch.clone(), active_output);
  assert(false && "Missing private output must not fall back to the desktop");
 } catch (const std::runtime_error &) {}
}
'''

video_source = (root / 'src/video.cpp').read_text()
producer = function(video_source, '  struct private_capture_t {')
producer = producer[:producer.index('    std::optional<std::string> select_switch(')] + '};'


def after_open(open_call):
    start = video_source.index(';', video_source.index(open_call)) + 1
    return video_source[start:video_source.index('if (disp)', start)]


live_selection = common + r'''
#pragma GCC diagnostic ignored "-Wsign-compare"
#define _WIN32
#undef __linux__
using namespace std::literals;
namespace config {
struct { std::string output_name; } video;
std::optional<std::string> output = "virtual-id";
auto runtime_output_name_override() { return output; }
auto get_active_output_name() { return *output; }
std::optional<std::string> exclusive_private_capture_output() { return std::nullopt; }
}
namespace display_device {
bool physical_active = true;
bool virtual_active = true;
std::optional<std::string> active_display_name_for_device_id(const std::string &id) {
 if (id == "virtual-id" && virtual_active) return "virtual";
 if (id == "physical-id" && physical_active) return "physical";
 return std::nullopt;
}
auto map_output_name(const std::string &id) { return active_display_name_for_device_id(id).value_or(id); }
}
namespace platf {
using mem_type_e = int;
struct display_t {};
// Desktop Duplication filters both outputs that passed WGC preflight.
auto display_names(int) { return std::vector<std::string>{"unrelated"}; }
}
namespace display_helper_integration { int ms_since_last_apply() { return 0; } }
namespace boost { bool iequals(const std::string &a, const std::string &b) { return a == b; } }
namespace video {
namespace policy {
enum class capture_selection_e { process_preferred, exclusive_private, exact_output };
bool should_log_display_retry(std::size_t) { return false; }
''' + function((root / 'src/video_policy.cpp').read_text(), '  bool may_apply_process_display_preference(') + r'''
}
bool should_prefer_virtual_display() { return config::output == "virtual-id"; }
std::optional<std::string> active_virtual_display_dxgi_name() { return "virtual"; }
''' + function(video_source, '  bool refresh_displays(') + '\n' + function(video_source, '    bool ensure_virtual_display_ready(') + r'''
''' + producer + r'''
}
int main() {
 video::config_t config;
 std::vector<std::string> names;
 int index = -1;
 video::private_capture_t worker {config.capture_source, [] { return true; }};
 auto selection = worker.bind_selection(config);
 auto selected = [&]() -> std::string {
  assert(worker.refresh_outputs(0, names, index, config, 0));
  if (!video::ensure_virtual_display_ready(names, index, video::policy::may_apply_process_display_preference(selection))) return {};
  return names.at(index);
 };
 assert(selected() == "virtual");
 config.capture_output = "physical-id";
 selection = worker.bind_selection(config);
 config::output = "physical-id";
 assert(selected() == "physical");
 config::output = "virtual-id";
 assert(selected() == "physical");
 // After the launcher leaves, only an unpinned mirror supplies the next demand.
 config.capture_output.reset();
 assert(selected() == "physical"); // Async producer retains its original selection.
 selection = worker.bind_selection(config); // Sync producer re-enters with the mirror.
 assert(selected() == "physical");
 // The GDI name can change ownership during the native open, including
 // within a reset retry. Drop that display before publishing it to mirrors.
 auto &private_capture = worker;
 auto &display_names = names;
 int display_p = index;
 auto disp = std::make_shared<platf::display_t>();
 auto check_open = [&] {
''' + after_open('disp = platf::display(encoder.platform_formats->dev_type, display_names[display_p], capture_config)') + r'''
 };
 check_open();
 assert(disp);
 display_device::physical_active = false;
 check_open();
 assert(!disp);
 disp = std::make_shared<platf::display_t>();
''' + after_open('reset_display(disp, encoder.platform_formats->dev_type, display_names[display_p], producer_config)') + r'''
 assert(!disp);
 disp = std::make_shared<platf::display_t>();
''' + after_open('reset_display(disp, encoder.platform_formats->dev_type, display_names[display_p], synced_session_ctxs.front()->config)') + r'''
 assert(!disp);
 assert(selected().empty());
 // A missing remote monitor still cannot use the game output.
 config.capture_source = video::capture_source_e::exact_output;
 config.capture_output = "missing";
 assert(worker.refresh_outputs(0, names, index, config, 0));
 assert(names.empty() && index < 0);
 // The private producer keeps its verified device pin after admission.
 // Removal must not switch capture to the still available physical desktop.
 video::config_t private_config;
 private_config.capture_output = "virtual-id";
 video::private_capture_t private_worker {private_config.capture_source, [] { return true; }};
 auto private_selection = private_worker.bind_selection(private_config);
 assert(private_selection == video::policy::capture_selection_e::exact_output);
 assert(private_worker.refresh_outputs(0, names, index, private_config, 0));
 assert(names.at(index) == "virtual");
 display_device::virtual_active = false;
 assert(private_worker.refresh_outputs(0, names, index, private_config, 0));
 assert(names.empty() && index < 0);
 auto stale = std::make_shared<platf::display_t>();
 private_worker.verify_fallback_output(stale, "virtual");
 assert(!stale);
}
'''

classification_init = common + r'''
#include "src/platform/windows/capture_initialization.h"
void classify(bool enumeration_failed,bool matched_attached_output,bool configured_adapter_present) {
 using platf::dxgi::capture_initialization_display_unavailable;
''' + classification_body + r'''
}
int main() {
 for(bool failed : {false,true}) for(bool attached : {false,true}) for(bool present : {false,true}) {
  platf::dxgi::capture_initialization_display_unavailable=false;
  classify(failed,attached,present);
  assert(platf::dxgi::capture_initialization_display_unavailable==(!failed && !attached && present));
 }
}
'''

filter_start = base_source.index('        if (selected_adapter_luid && !luid_equal(adapter_desc.AdapterLuid, *selected_adapter_luid))')
filter_end = base_source.index('        dxgi::output_t::pointer output_p;', filter_start)
adapter_filters = common + r'''
bool adapter_present(std::optional<int> selected_adapter_luid, bool use_legacy_adapter_name, std::wstring adapter_name, bool devices=true) {
 bool configured_adapter_present=false;
 struct Desc {int AdapterLuid;std::wstring Description;};
 auto luid_equal=[](int a,int b){return a==b;};
 std::vector<Desc> adapters;
 if(devices) adapters.push_back({7,L"GPU"});
 for(const auto &adapter_desc:adapters) {
''' + base_source[filter_start:filter_end] + r'''
 }
 return configured_adapter_present;
}
int main() {
 assert(adapter_present(std::nullopt,false,L"")); // Default adapter, even with zero outputs.
 assert(!adapter_present(std::nullopt,false,L"",false));
 assert(adapter_present(7,false,L""));assert(!adapter_present(8,false,L""));
 assert(adapter_present(std::nullopt,true,L"GPU"));assert(!adapter_present(std::nullopt,true,L"missing"));
}
'''

browser = (root/'src/webrtc_stream.cpp').read_text()
browser = browser[browser.index('    std::optional<std::string> start_webrtc_capture('):]
def guard_statement(marker):
    begin = browser.index(marker)
    return begin, browser[begin:browser.index('});', begin) + 3]
recovery_guard = guard_statement('auto recovery_display_guard = util::fail_guard(')
output_guard = guard_statement('auto output_override_guard = util::fail_guard(')
lease_start = browser.index('std::optional<config::runtime_output_override_lease_t> pending_output_override_lease;')
lease_statement = (lease_start, browser[lease_start:browser.index(';', lease_start) + 1])
guard_order = common + r'''
std::vector<std::string> events;
namespace config {using runtime_output_override_lease_t=int;bool clear_runtime_output_name_override_if_lease(int){events.push_back("clear");return true;}}
namespace nvhttp {void rollback_capture_display_recovery(const auto &){assert(events==std::vector<std::string>{"clear"});events.push_back("rollback");}}
namespace util {
template<class F> struct guard_t {F callback;~guard_t(){callback();}};
template<class F> auto fail_guard(F callback){return guard_t<F>{callback};}
}
void fail_browser_start() {
 auto launch_session=std::make_shared<int>(1);
''' + '\n'.join(body for _,body in sorted([recovery_guard,lease_statement,output_guard])) + r'''
 pending_output_override_lease=7;
}
int main(){fail_browser_start();assert(events==std::vector<std::string>({"clear","rollback"}));}
'''

http = function((root / 'src/nvhttp.cpp').read_text(), '    http_encoder_capabilities_t advertised_encoder_capabilities_for_http()')
assert 'VDISPLAY::ensure_display(' not in http
assert (root / 'src/main.cpp').read_text().count('VDISPLAY::ensure_display(required_adapter_luid, true)') == 1

with tempfile.TemporaryDirectory(prefix='capture-launch-recovery-') as directory:
    directory = Path(directory)
    for name, program in [
        ('abort-cleanup', abort_cleanup),
        ('live-selection', live_selection),
        ('handoff', handoff),
        ('classification', classification),
        ('wgc', wgc),
        ('driver', driver),
        ('watchdog', watchdog),
        ('duplication', duplication),
        ('recovery', recovery),
        ('preservation', preservation),
        ('startup', startup),
        ('call-sites', call_sites),
        ('native-classification', classification_init),
        ('default-adapter', adapter_filters),
        ('browser-rollback-order', guard_order),
    ]:
        source = directory / f'{name}.cpp'
        binary = directory / name
        source.write_text(program)
        subprocess.run([args.compiler, '-std=c++23', '-Wall', '-Wextra', '-Werror', '-I', str(root), str(source), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True)
        print(f'{name}: production behavior passed')
