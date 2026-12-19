"""Run production legacy observer and teardown paths with narrow Win32 seams.

The extracted DisplayEventPump class is production code. Stubbed Win32 calls
provide repeatable messages and record the native window's parent argument;
the actual Windows broadcast delivery semantics still need native coverage.
"""
import pathlib
import re
import subprocess
import sys
import tempfile


root = pathlib.Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[2]
compiler = sys.argv[2] if len(sys.argv) > 2 else "g++"
legacy = (root / "tools/display_settings_helper.cpp").read_text()


def block_after(source, marker, occurrence=0):
    start = -1
    for _ in range(occurrence + 1):
        start = source.index(marker, start + 1)
    brace = source.index("{", start)
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


def function(source, signature):
    tokens = re.findall(r"[A-Za-z_]\w*|::|[^\w\s]", signature)
    match = re.search(r"\s*".join(map(re.escape, tokens)), source)
    if match is None:
        raise AssertionError(f"Production function not found: {signature}")
    return block_after(source, source[match.start():source.index("{", match.start())].strip())


def lambda_body(source, marker):
    start = source.index(marker) + len(marker)
    while source[start].isspace():
        start += 1
    assert source[start] == "{"
    depth, end = 1, start + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


event_callback = lambda_body(legacy, "event_pump.start([this](const char *event_reason) ")
event_callback = "{ ++event_callback_count; " + event_callback[1:]
notify = function(legacy, "void notify_recovery_status_locked()")
monitor_guid = re.search(r"static const GUID kMonitorInterfaceGuid = .*?;", legacy).group()
event_pump = block_after(legacy, "class DisplayEventPump") + ";"
refresh = function(legacy, "inline void refresh_shell_after_display_change()")
worker = block_after(legacy, "class ShellRefreshWorker") + ";"
event_fields = legacy[legacy.index("    std::mutex restore_event_mutex;"):legacy.index("    std::atomic<bool> retry_apply_on_topology")]
event_fields += legacy[legacy.index("    static constexpr auto kRestoreWindowPrimary"):legacy.index("    static constexpr auto kReconnectExitGrace")]
event_fields += legacy[legacy.index("    std::atomic<size_t> restore_backoff_index"):legacy.index("    // IPC command queue")]
event_methods = function(legacy, "void register_restore_failure()") + function(legacy, "void reset_restore_backoff()")
event_methods += function(legacy, "void signal_restore_event(").replace(
    "std::chrono::steady_clock::now()", "std::chrono::steady_clock::time_point(std::chrono::milliseconds(now_ms))")
terminal_blocks = [block_after(legacy, "if (!restore_attempt_completed)", index) for index in range(legacy.count("if (!restore_attempt_completed)"))]
assert len(terminal_blocks) == 2
lifecycle_start = legacy.index("    // Ensure the worker thread is stopped and the server handle is")
lifecycle_end = legacy.index("    async_pipe.stop();", lifecycle_start) + len("    async_pipe.stop();")
lifecycle = legacy[lifecycle_start:lifecycle_end]

success_sequences = []
for attempt in ("initial attempt", "polling attempt"):
    cleanup = legacy.index(f'run_restore_cleanup("{attempt}");')
    begin = legacy.rindex("self->confirm_restore_attempt(", 0, cleanup)
    publish = legacy.index("self->publish_restore_exit(", cleanup)
    end = legacy.index("return;", publish) + len("return;")
    after_confirmation = legacy.index("\n", begin)
    success_sequences.append(legacy[after_confirmation:end])
exit_fields = block_after(legacy, "struct RestoreExit") + ";"
capture_attempt = legacy[legacy.index("    struct RestoreAttempt {"):legacy.index("    void clear_restore_origin(")]
confirm_attempt = function(legacy, "bool confirm_restore_attempt(")
cancel_restore = function(legacy, "void finish_cancelled_restore()")
poll_exit = function(legacy, "void poll_restore_exit()")
publish_restored = function(legacy, "void publish_restore_exit(")


program = r'''
#include <array>
#include <atomic>
#include <algorithm>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <iterator>
#include <latch>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>
#include "src/platform/windows/legacy_restore_event_policy.h"
#include "src/platform/windows/recovery_status.h"

using DWORD = std::uint32_t;
using UINT = unsigned int;
using WPARAM = std::uintptr_t;
using LPARAM = std::intptr_t;
using LRESULT = std::intptr_t;
using LONG_PTR = std::intptr_t;
using BOOL = int;
using HINSTANCE = void *;
using HWND = void *;
using HPOWERNOTIFY = void *;
using HDEVNOTIFY = void *;
#define CALLBACK
constexpr BOOL TRUE = 1;
constexpr UINT WM_NCCREATE = 0x0081, WM_DISPLAYCHANGE = 0x007e, WM_DEVICECHANGE = 0x0219;
constexpr UINT WM_POWERBROADCAST = 0x0218, WM_DESTROY = 0x0002, WM_CLOSE = 0x0010;
constexpr UINT GWLP_USERDATA = -21, DBT_DEVNODES_CHANGED = 7, DBT_DEVICEARRIVAL = 0x8000;
constexpr UINT DBT_DEVICEREMOVECOMPLETE = 0x8004, PBT_APMRESUMEAUTOMATIC = 0x0012;
constexpr UINT PBT_POWERSETTINGCHANGE = 0x8013, DEVICE_NOTIFY_WINDOW_HANDLE = 0;
constexpr UINT DBT_DEVTYP_DEVICEINTERFACE = 5;
struct GUID { std::uint32_t Data1; std::uint16_t Data2; std::uint16_t Data3; std::uint8_t Data4[8]; };
inline bool operator==(const GUID &left, const GUID &right) {
  return left.Data1 == right.Data1 && left.Data2 == right.Data2 && left.Data3 == right.Data3 &&
         std::equal(std::begin(left.Data4), std::end(left.Data4), std::begin(right.Data4));
}
inline const GUID GUID_MONITOR_POWER_ON {1, 0, 0, {0}};
struct POWERBROADCAST_SETTING { GUID PowerSetting; DWORD DataLength; DWORD Data[1]; };
struct DEV_BROADCAST_DEVICEINTERFACE_W { DWORD dbcc_size; DWORD dbcc_devicetype; GUID dbcc_classguid; wchar_t dbcc_name[1]; };
struct CREATESTRUCTW { void *lpCreateParams; };
struct MSG { UINT message; WPARAM wParam; LPARAM lParam; };
using WNDPROC = LRESULT (CALLBACK *)(HWND, UINT, WPARAM, LPARAM);
struct WNDCLASSEXW { UINT cbSize; WNDPROC lpfnWndProc; HINSTANCE hInstance; const wchar_t *lpszClassName; };
namespace win_stub {
  inline std::mutex mutex;
  inline std::deque<MSG> messages;
  inline WNDPROC wnd_proc = nullptr;
  inline std::function<void()> on_message_wait;
  inline std::latch settings_started {1}, window_ready {1};
  inline int settings = 0, external_displays = 0;
  inline HWND external = reinterpret_cast<HWND>(0x2);
  inline void *user_data = nullptr;
  inline HWND hwnd = reinterpret_cast<HWND>(0x1);
  inline HWND parent = reinterpret_cast<HWND>(0x1);
  inline void enqueue(MSG message) { std::lock_guard lock(mutex); messages.push_back(message); }
  inline void reset() {
    std::lock_guard lock(mutex);
    messages.clear(); wnd_proc = nullptr; user_data = nullptr; parent = reinterpret_cast<HWND>(0x1);
  }
}
inline HINSTANCE GetModuleHandleW(const wchar_t *) { return nullptr; }
inline unsigned short RegisterClassExW(const WNDCLASSEXW *wc) { win_stub::wnd_proc = wc->lpfnWndProc; return 1; }
inline HWND CreateWindowExW(DWORD, const wchar_t *, const wchar_t *, DWORD, int, int, int, int,
                           HWND parent, void *, HINSTANCE, void *parameter) {
  win_stub::parent = parent;
  CREATESTRUCTW create {parameter};
  win_stub::wnd_proc(win_stub::hwnd, WM_NCCREATE, 0, reinterpret_cast<LPARAM>(&create));
  return win_stub::hwnd;
}
inline LONG_PTR SetWindowLongPtrW(HWND, int, LONG_PTR value) { win_stub::user_data = reinterpret_cast<void *>(value); return 0; }
inline LONG_PTR GetWindowLongPtrW(HWND, int) { return reinterpret_cast<LONG_PTR>(win_stub::user_data); }
inline LRESULT DefWindowProcW(HWND, UINT, WPARAM, LPARAM) { return 0; }
inline BOOL GetMessageW(MSG *message, HWND, UINT, UINT) {
  if (win_stub::on_message_wait) win_stub::on_message_wait();
  std::lock_guard lock(win_stub::mutex);
  if (win_stub::messages.empty()) return 0;
  *message = win_stub::messages.front(); win_stub::messages.pop_front(); return 1;
}
inline BOOL TranslateMessage(const MSG *) { return 1; }
inline LRESULT DispatchMessageW(const MSG *message) {
  return win_stub::wnd_proc(win_stub::hwnd, message->message, message->wParam, message->lParam);
}
inline BOOL PostMessageW(HWND, UINT, WPARAM, LPARAM) { return 1; }
inline void PostQuitMessage(int) {}
inline HPOWERNOTIFY RegisterPowerSettingNotification(HWND, const GUID *, DWORD) { return reinterpret_cast<void *>(0x2); }
inline HDEVNOTIFY RegisterDeviceNotificationW(HWND, void *, DWORD) { return reinterpret_cast<void *>(0x3); }
inline BOOL UnregisterPowerSettingNotification(HPOWERNOTIFY) { return 1; }
inline BOOL UnregisterDeviceNotification(HDEVNOTIFY) { return 1; }
inline BOOL DestroyWindow(HWND) { return 1; }
inline BOOL UnregisterClassW(const wchar_t *, HINSTANCE) { return 1; }
''' + monitor_guid + r'''

using DWORD_PTR = std::uintptr_t;
using HDC = void *;
const HWND HWND_BROADCAST = reinterpret_cast<HWND>(0xffff);
constexpr UINT WM_SETTINGCHANGE = 26, SMTO_ABORTIFHUNG = 2, SMTO_NORMAL = 0;
constexpr int SHCNE_ASSOCCHANGED = 1, SHCNF_IDLIST = 2, SHCNF_FLUSHNOWAIT = 4, SPI_SETICONS = 5,
              SPIF_SENDCHANGE = 6, PLANES = 7, BITSPIXEL = 8, SM_CXSCREEN = 9, SM_CYSCREEN = 10;
inline void SHChangeNotify(int, int, void *, void *) {}
inline void SystemParametersInfoW(int, int, void *, int) {}
inline HDC GetDC(HWND) { return nullptr; }
inline int GetDeviceCaps(HDC, int) { return 0; }
inline void ReleaseDC(HWND, HDC) {}
inline int GetSystemMetrics(int metric) { return metric == SM_CXSCREEN ? 1920 : 1080; }
inline LPARAM MAKELPARAM(int x, int y) { return x | (y << 16); }
inline DWORD GetCurrentProcessId() { return 10; }
inline DWORD GetWindowThreadProcessId(HWND window, DWORD *process) {
  *process = window == win_stub::hwnd ? GetCurrentProcessId() : 20;
  return 1;
}
inline BOOL EnumWindows(BOOL (CALLBACK *callback)(HWND, LPARAM), LPARAM data) {
  return callback(win_stub::hwnd, data) && callback(win_stub::external, data);
}
inline void SendMessageTimeoutW(HWND window, UINT msg, WPARAM depth, LPARAM data, UINT, UINT, DWORD_PTR *) {
  using namespace win_stub;
  if (msg == WM_SETTINGCHANGE) {
    assert(window == HWND_BROADCAST);
    if (++settings == 1) {
      settings_started.count_down();
      window_ready.wait();
    }
  } else if (msg == WM_DISPLAYCHANGE) {
    assert(depth == 32 && data == MAKELPARAM(1920, 1080));
    if (window == HWND_BROADCAST || window == hwnd) wnd_proc(hwnd, msg, depth, data);
    if (window == HWND_BROADCAST || window == external) ++external_displays;
  }
}
struct SuccessLog { template<class T> SuccessLog &operator<<(const T &) { return *this; } };
#define BOOST_LOG(level) SuccessLog {}
namespace legacy {
''' + "\n".join((refresh, worker, event_pump)) + r'''
  enum class RestoreWindow { Event, Primary };
  class ObserverState {
  public:
    DisplayEventPump event_pump;
    std::atomic<bool> disconnect_settlement_pending {false}, restore_requested {false}, restore_poll_active {false};
    std::atomic<std::int64_t> recovery_status_failed_at_ms {100};
    std::int64_t now_ms = 2000;
    std::mutex recovery_status_mutex;
    display_helper::recovery_status::policy recovery_status;
    std::function<void(std::uint64_t, display_helper::recovery_status::status, std::uint64_t)> recovery_notification;
    unsigned polling_starts = 0;
    std::atomic<unsigned> event_callback_count {0};
    std::int64_t steady_now_ms() const { return now_ms; }
    std::uint64_t current_connection_epoch() const { return 3; }
    void ensure_restore_polling(RestoreWindow, const char *, bool) { ++polling_starts; }
    std::atomic<std::uint64_t> restore_cancel_generation {9};
''' + event_fields + event_methods + notify + r'''
    void start_observer() {
      event_pump.start([this](const char *event_reason) ''' + event_callback + r''');
    }
  };
  void wait_for_callbacks(ObserverState &state, unsigned expected) {
    for (unsigned attempt = 0; attempt < 1000 && state.event_callback_count.load() < expected; ++attempt) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    assert(state.event_callback_count.load() >= expected);
  }
}

struct SimplePump { unsigned stops = 0; void stop() { ++stops; } };
struct TerminalState { SimplePump event_pump; std::atomic<bool> event_pump_running {true}; };
static void cleanup_failed_restore(TerminalState *self, bool restore_attempt_completed) {
''' + terminal_blocks[0] + r'''
}
static void cleanup_unresolved_restore(TerminalState *self, bool restore_attempt_completed) {
''' + terminal_blocks[1] + r'''
}

struct TeardownState {
  std::atomic<bool> command_worker_stop {false};
  std::condition_variable command_queue_cv;
  std::jthread command_worker;
  std::mutex command_queue_mutex;
  std::deque<int> command_queue;
  std::mutex recovery_status_mutex;
  std::function<void()> recovery_notification;
  bool heartbeat_ended = false;
  void end_heartbeat_monitoring() { heartbeat_ended = true; }
};
struct TeardownPipe {
  TeardownState *state;
  bool stopped = false;
  void stop() {
    assert(state->heartbeat_ended);
    assert(state->command_worker_stop.load());
    assert(!state->command_worker.joinable());
    assert(state->command_queue.empty());
    assert(!state->recovery_notification);
    stopped = true;
  }
};
static void teardown(TeardownState &state, TeardownPipe &async_pipe) {
''' + lifecycle + r'''
}

static POWERBROADCAST_SETTING power_setting(DWORD data, DWORD length = sizeof(DWORD)) {
  POWERBROADCAST_SETTING setting {};
  setting.PowerSetting = GUID_MONITOR_POWER_ON;
  setting.DataLength = length;
  setting.Data[0] = data;
  return setting;
}

// Execute each production terminal success sequence with pipe retirement
// modeled by running_flag. Both paths must publish while the pipe stays live.
struct SuccessfulRestoreState {
  std::atomic<bool> running {true};
  std::atomic<bool> *running_flag {&running};
  std::atomic<bool> event_pump_running {true}, restore_poll_active {true}, restore_requested {true};
  std::atomic<int> restore_active_until_ms {1}, last_restore_event_ms {1};
  enum class RestoreWindow { Event };
  std::atomic<RestoreWindow> restore_active_window {RestoreWindow::Event};
  struct Pump { void stop() {} } event_pump;
  struct ShellRefresh { bool drained = false; bool idle() const { return drained; } } shell_refresh;
  std::mutex restore_event_mutex;
  std::condition_variable restore_event_cv;
  std::atomic<std::uint64_t> restore_cancel_generation {9}, restore_origin_epoch {3};
  std::atomic<bool> exit_after_revert {true}, always_restore_from_golden {false},
                    prefer_golden_if_current_missing {true}, retry_revert_on_topology {true};
  std::mutex recovery_status_mutex;
  display_helper::recovery_status::policy recovery_status;
  void reset_restore_backoff() {}
  enum class RestoredSnapshot { Golden, Session, CurrentSession };
  struct GoldenRetry { std::optional<int> verified; };
  std::mutex golden_snapshot_mutex;
  bool golden_target_matches(int, bool) { return true; }
  void commit_restored_snapshot(RestoredSnapshot) {}
  std::uint64_t epoch = 3;
  unsigned notices = 0;
  std::uint64_t current_connection_epoch() const { return epoch; }
''' + exit_fields + r'''
  std::optional<RestoreExit> pending_restore_exit;
  std::optional<uint64_t> restore_exit_origin_epoch;
  unsigned restore_publications_pending = 0;
''' + capture_attempt + confirm_attempt + poll_exit + cancel_restore + publish_restored + r'''
  void clear_restore_origin() {}
  void publish_recovery_status(display_helper::recovery_status::status value,
                               std::uint64_t ticket, std::uint64_t generation, std::uint64_t epoch) {
    assert(running.load() && !restore_requested.load() && !event_pump_running.load() && !restore_poll_active.load());
    assert(value == display_helper::recovery_status::status::restored && ticket == 7 && generation == 9 && epoch == 3);
    assert(pending_restore_exit && pending_restore_exit->generation == generation && pending_restore_exit->epoch == epoch);
    shell_refresh.drained = true;
    poll_restore_exit();
    assert(running.load());  // A drained shell worker cannot retire the pipe mid-publication.
    shell_refresh.drained = false;
    ++notices;
  }
};
void initial_restore_success(SuccessfulRestoreState *self) {
  using RestoreWindow = SuccessfulRestoreState::RestoreWindow;
  SuccessfulRestoreState::RestoreAttempt attempt {7, 3, false, true};
  const std::uint64_t guard_generation = 9;
  auto run_restore_cleanup = [](const char *) {};
  auto cancelled = [] { return false; };
  self->recovery_status.begin(attempt.ticket, guard_generation, attempt.epoch);
  assert(self->confirm_restore_attempt(guard_generation, attempt, {}, SuccessfulRestoreState::RestoredSnapshot::Session));
''' + success_sequences[0] + r'''
}
void retry_restore_success(SuccessfulRestoreState *self) {
  using RestoreWindow = SuccessfulRestoreState::RestoreWindow;
  SuccessfulRestoreState::RestoreAttempt attempt {7, 3, false, true};
  const std::uint64_t guard_generation = 9;
  auto run_restore_cleanup = [](const char *) {};
  auto cancelled = [] { return false; };
  self->recovery_status.begin(attempt.ticket, guard_generation, attempt.epoch);
  assert(self->confirm_restore_attempt(guard_generation, attempt, {}, SuccessfulRestoreState::RestoredSnapshot::Session));
''' + success_sequences[1] + r'''
}

int main() {
  using namespace std::chrono_literals;
  for (const auto success : {initial_restore_success, retry_restore_success}) {
    SuccessfulRestoreState state;
    success(&state);
    assert(state.notices == 1 && !state.restore_poll_active.load());
    state.poll_restore_exit();
    assert(state.running.load());
    state.shell_refresh.drained = true;
    state.poll_restore_exit();
    assert(!state.running.load());

    SuccessfulRestoreState newer_connection;
    success(&newer_connection);
    newer_connection.epoch = 4;
    newer_connection.shell_refresh.drained = true;
    newer_connection.poll_restore_exit();
    assert(newer_connection.notices == 1 && newer_connection.running.load());

    SuccessfulRestoreState newer_generation;
    success(&newer_generation);
    newer_generation.restore_cancel_generation = 10;
    newer_generation.shell_refresh.drained = true;
    newer_generation.poll_restore_exit();
    assert(newer_generation.notices == 1 && newer_generation.running.load());
  }
  {
    TerminalState state;
    cleanup_failed_restore(&state, false);
    assert(state.event_pump.stops == 1 && !state.event_pump_running.load());
    cleanup_failed_restore(&state, true);
    assert(state.event_pump.stops == 1);
    cleanup_unresolved_restore(&state, false);
    assert(state.event_pump.stops == 2);
    cleanup_unresolved_restore(&state, true);
    assert(state.event_pump.stops == 2);
  }
  {
    TeardownState state;
    state.command_queue.push_back(1);
    state.recovery_notification = [] {};
    state.command_worker = std::jthread([](std::stop_token) { std::this_thread::sleep_for(5ms); });
    TeardownPipe pipe {&state};
    teardown(state, pipe);
    assert(pipe.stopped);
  }
  {
    win_stub::reset();
    legacy::ObserverState observer;
    std::latch drained {1};
    win_stub::on_message_wait = [&] {
      // A physical change during APPLY's blocked refresh still wakes REVERT.
      win_stub::wnd_proc(win_stub::hwnd, WM_DISPLAYCHANGE, 32, MAKELPARAM(1920, 1080));
      assert(observer.restore_backoff_index == 0 && observer.restore_event_flag);
      observer.restore_event_flag = false;
      observer.now_ms += 1000;
      observer.register_restore_failure();
      win_stub::window_ready.count_down();
      drained.wait();
    };
    {
      legacy::ShellRefreshWorker worker;
      worker.request();
      win_stub::settings_started.wait();
      observer.restore_requested = true;
      observer.restore_poll_active = true;
      observer.register_restore_failure();
      observer.start_observer();
    }
    // The older cosmetic message reaches the other window, leaving the new
    // failure's backoff and event queue alone.
    assert(win_stub::settings == 2 && win_stub::external_displays == 1);
    assert(observer.restore_backoff_index == 1 && !observer.restore_event_flag);
    assert(observer.restore_next_allowed_ms == observer.now_ms + 1000);
    drained.count_down();
    observer.event_pump.stop();
    win_stub::on_message_wait = {};
  }
  {
    legacy::ObserverState observer;
    observer.recovery_status.begin(7, 9, 3);
    assert(observer.recovery_status.publish(display_helper::recovery_status::status::failed, 7, 9, 3));
    std::vector<std::tuple<std::uint64_t, display_helper::recovery_status::status, std::uint64_t>> notices;
    observer.recovery_notification = [&](auto ticket, auto status, auto event) { notices.emplace_back(ticket, status, event); };

    win_stub::reset();
    observer.now_ms = 2000;
    auto display_msg = MSG {WM_DISPLAYCHANGE, 0, 0};
    win_stub::enqueue(display_msg);
    observer.start_observer();
    legacy::wait_for_callbacks(observer, 1);
    observer.event_pump.stop();
    assert(win_stub::parent == nullptr); // Production creates a hidden top-level window.
    assert(observer.event_callback_count.load() == 1);
    assert(observer.recovery_status.event_revision() == 1);
    assert(notices.size() == 1 && std::get<2>(notices.back()) == 1);

    win_stub::reset();
    auto off = power_setting(0);
    auto on = power_setting(1);
    auto repeated_on = power_setting(1);
    auto invalid = power_setting(1, 1);
    win_stub::enqueue({WM_POWERBROADCAST, PBT_POWERSETTINGCHANGE, reinterpret_cast<LPARAM>(&off)});
    win_stub::enqueue({WM_POWERBROADCAST, PBT_POWERSETTINGCHANGE, reinterpret_cast<LPARAM>(&on)});
    win_stub::enqueue({WM_POWERBROADCAST, PBT_POWERSETTINGCHANGE, reinterpret_cast<LPARAM>(&repeated_on)});
    win_stub::enqueue({WM_POWERBROADCAST, PBT_POWERSETTINGCHANGE, reinterpret_cast<LPARAM>(&invalid)});
    win_stub::enqueue({WM_POWERBROADCAST, PBT_POWERSETTINGCHANGE, reinterpret_cast<LPARAM>(&on)});
    win_stub::enqueue({WM_POWERBROADCAST, PBT_POWERSETTINGCHANGE, reinterpret_cast<LPARAM>(&off)});
    win_stub::enqueue({WM_POWERBROADCAST, PBT_POWERSETTINGCHANGE, reinterpret_cast<LPARAM>(&on)});
    observer.start_observer();
    legacy::wait_for_callbacks(observer, 2);
    observer.event_pump.stop();
    assert(notices.size() == 3);
    assert(std::get<2>(notices[1]) == 2 && std::get<2>(notices[2]) == 3);
    assert(win_stub::parent == nullptr);

    win_stub::reset();
    observer.now_ms = 1100; // Inside the 1500ms post-failure quiet window.
    win_stub::enqueue(display_msg);
    observer.start_observer();
    legacy::wait_for_callbacks(observer, 3);
    observer.event_pump.stop();
    assert(observer.recovery_status.event_revision() == 3 && notices.size() == 3);
  }
}
'''

with tempfile.TemporaryDirectory(prefix="recovery-status-legacy-lifecycle-") as temporary:
    source = pathlib.Path(temporary) / "legacy_lifecycle.cpp"
    binary = pathlib.Path(temporary) / "legacy_lifecycle"
    source.write_text(program)
    subprocess.run([compiler, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-pthread",
                    "-I", str(root), str(source), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True, timeout=10)
    print("Legacy restore publication, deferred exit, observer and pipe teardown checks passed")
