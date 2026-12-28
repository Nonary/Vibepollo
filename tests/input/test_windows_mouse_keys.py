#!/usr/bin/env python3
"""Exercise production Mouse Keys state ownership with a fake Windows desktop.

No Win32 host or repository build is required. --source accepts a misc.cpp
from before recovery was added and runs the baseline ownership checks, including
the repeated-frame restoration regression. For sources with recovery support,
use --source and --main-source together to replay shutdown at a pinned revision.
"""
import argparse
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def function(source, signature):
    start = source.index(signature)
    brace = source.index('{', start)
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


PRELUDE = r'''
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>
using namespace std::literals;
struct log_sink {
  template<class T> log_sink &operator<<(const T &) { return *this; }
};
#define BOOST_LOG(level) log_sink{}
using DWORD = unsigned;
using UINT = unsigned;
using HANDLE = void *;
constexpr int TRUE = 1, FALSE = 0;
constexpr int ERROR_SUCCESS = 0, ERROR_ALREADY_EXISTS = 183;
struct MOUSEKEYS {
  DWORD cbSize, dwFlags, iMaxSpeed, iTimeToMaxSpeed, iCtrlSpeed,
    dwReserved1, dwReserved2;
  bool operator==(const MOUSEKEYS &) const = default;
};
constexpr unsigned SM_MOUSEPRESENT = 1, SPI_GETMOUSEKEYS = 2,
  SPI_SETMOUSEKEYS = 3, MKF_MOUSEKEYSON = 1, MKF_AVAILABLE = 2;
std::mutex desktop_mutex;
MOUSEKEYS desktop;
// mouse_present is SM_MOUSEPRESENT, which goes stale when Windows misses a
// mouse arrival; raw_mice is what raw input lists.
bool mouse_present = false, fail_get = false, fail_set = false;
bool reconnect_on_mouse_keys_off = false;
unsigned raw_mice = 0;
unsigned get_calls = 0, sets = 0;
int last_error = 5;
int GetSystemMetrics(unsigned) { return mouse_present; }
int GetLastError() { return last_error; }
void SetLastError(int error) { last_error = error; }
bool lease_open = false, peer_holds_lease = false;
HANDLE CreateEventW(void *, int, int, const wchar_t *) {
  if (lease_open || peer_holds_lease) {
    SetLastError(ERROR_ALREADY_EXISTS);
    return &peer_holds_lease;
  }
  lease_open = true;
  return &lease_open;
}
void CloseHandle(HANDLE handle) {
  if (handle == &lease_open) lease_open = false;
}
int SystemParametersInfoW(unsigned action, unsigned, void *data, unsigned) {
  std::lock_guard lock(desktop_mutex);
  auto state = static_cast<MOUSEKEYS *>(data);
  if (action == SPI_GETMOUSEKEYS) {
    ++get_calls;
    if (fail_get) return 0;
    *state = desktop;
  } else {
    ++sets;
    if (fail_set) return 0;
    if (reconnect_on_mouse_keys_off && (desktop.dwFlags & MKF_MOUSEKEYSON) && !(state->dwFlags & MKF_MOUSEKEYSON)) {
      // The first mouse arrives before the off write takes effect, so SM_MOUSEPRESENT stays stale.
      ++raw_mice;
      reconnect_on_mouse_keys_off = false;
    }
    desktop = *state;
  }
  return 1;
}
constexpr DWORD RIM_TYPEMOUSE = 0, RIM_TYPEKEYBOARD = 1;
constexpr int ERROR_INSUFFICIENT_BUFFER = 122;
struct RAWINPUTDEVICELIST {
  void *hDevice;
  DWORD dwType;
};
bool raw_fail = false;
unsigned raw_vhf_mice = 0;
bool fail_vhf_retirement = false;
namespace input {
  bool retire_keyboard_mouse_for_cursor() {
    if (fail_vhf_retirement) return false;
    raw_vhf_mice = 0;
    return true;
  }
}
int vhf_collection_handles[2];
namespace vhf_keyboard_mouse {
  struct mouse_receipt {
    static bool is_owned_mouse(void *device) {
      return device == &vhf_collection_handles[0] || device == &vhf_collection_handles[1];
    }
  };
}
UINT GetRawInputDeviceList(RAWINPUTDEVICELIST *devices, UINT *count, UINT) {
  if (raw_fail) {
    last_error = 31;
    return static_cast<UINT>(-1);
  }
  const UINT total = raw_mice + raw_vhf_mice + 1;  // A keyboard is always listed.
  if (!devices) {
    *count = total;
    return 0;
  }
  if (*count < total) {
    *count = total;
    last_error = ERROR_INSUFFICIENT_BUFFER;
    return static_cast<UINT>(-1);
  }
  for (UINT i = 0; i != total; ++i) devices[i] = {nullptr, i < raw_mice ? RIM_TYPEMOUSE : RIM_TYPEKEYBOARD};
  for (UINT i = 0; i != raw_vhf_mice; ++i) devices[raw_mice + i] = {&vhf_collection_handles[i], RIM_TYPEMOUSE};
  return total;
}
// Delayed tasks run only when a test calls run_polls().
struct fake_task_pool {
  std::vector<std::function<void()>> delayed;
  template<class F, class Delay> void pushDelayed(F &&task, Delay) { delayed.emplace_back(std::forward<F>(task)); }
  void stop() {}
  void join() { delayed.clear(); }  // No delayed tasks are due during the simulated shutdown.
} task_pool;
namespace shutdown_phase {
  enum class phase_e { task_pool_stop, task_pool_join };
}
struct {
  void set(shutdown_phase::phase_e) {}
} shutdown_phase_state;
std::filesystem::path record_directory;
std::filesystem::path appdata() { return record_directory; }
// The process runs in current_session, whose logon started at current_logon.
using LPWSTR = wchar_t *;
struct LARGE_INTEGER {
  std::int64_t QuadPart;
};
struct WTSINFOW {
  LARGE_INTEGER LogonTime;
};
void *const WTS_CURRENT_SERVER_HANDLE = nullptr;
enum WTS_INFO_CLASS { WTSSessionInfo = 24 };
DWORD current_session = 1;
std::int64_t current_logon = 1000;
bool fail_session = false;
WTSINFOW session_info;
DWORD GetCurrentProcessId() { return 42; }
int ProcessIdToSessionId(DWORD, DWORD *session_id) {
  if (fail_session) return 0;
  *session_id = current_session;
  return 1;
}
int WTSQuerySessionInformationW(void *, DWORD, WTS_INFO_CLASS, LPWSTR *buffer, DWORD *bytes) {
  session_info.LogonTime.QuadPart = current_logon;
  *buffer = reinterpret_cast<LPWSTR>(&session_info);
  *bytes = sizeof(session_info);
  return 1;
}
void WTSFreeMemory(void *) {}
'''

TESTS = r'''
unsigned failures = 0, cases = 0;
void check(bool ok, const char *name) {
  ++cases;
  if (!ok) { ++failures; std::cerr << "FAIL: " << name << '\n'; }
}
const MOUSEKEYS original {sizeof(MOUSEKEYS), 0x40, 77, 3000, 5, 0, 0};
constexpr bool has_recovery = MOUSE_KEYS_HAS_RECOVERY;
constexpr unsigned expected_get_calls = has_recovery ? 2 : 1;
std::filesystem::path record_path(DWORD session) {
  return record_directory / ("mouse_keys_restore-" + std::to_string(session) + ".txt");
}
bool record_exists(DWORD session = current_session) { return std::filesystem::exists(record_path(session)); }
void run_polls() {
  auto due = std::move(task_pool.delayed);
  task_pool.delayed.clear();
  for (auto &task : due) task();
}
// Switch to a new host process while the desktop and record remain.
void restart_host(bool writer_alive = false) {
  peer_holds_lease = writer_alive && lease_open;
#if MOUSE_KEYS_HAS_RECOVERY
  release_mouse_keys_lease();
  mouse_keys_streaming_users = 0;
  mouse_keys_restore_deferred = false;
  mouse_keys_restore_poll_scheduled = false;
  mouse_keys_restore_failing = false;
  mouse_keys_record_owner.reset();
#endif
  enabled_mouse_keys = false;
  previous_mouse_keys_state = {};
  task_pool.delayed.clear();
}
void reset(MOUSEKEYS initial = original) {
  desktop = initial;
  get_calls = sets = 0;
  mouse_present = fail_get = fail_set = raw_fail = reconnect_on_mouse_keys_off = false;
  raw_mice = raw_vhf_mice = 0;
  fail_vhf_retirement = false;
  current_session = 1;
  current_logon = 1000;
  fail_session = false;
  restart_host();
  for (const DWORD session : {1u, 2u}) std::filesystem::remove(record_path(session));
}
#if MOUSE_KEYS_HAS_RECOVERY
const MOUSEKEYS streaming {sizeof(MOUSEKEYS), MKF_MOUSEKEYSON | MKF_AVAILABLE, 10, 1000, 0, 0, 0};
// A mouse arrived while Mouse Keys was on and Windows missed it, then the stream ended.
void defer_restore() {
  reset(); enable_mouse_keys(); raw_mice = 1; restore_mouse_keys();
}
bool deferred_on() {
  return enabled_mouse_keys && mouse_keys_restore_deferred && desktop == streaming && record_exists() &&
         task_pool.delayed.size() == 1;
}
#endif
bool released(const MOUSEKEYS &expected) {
#if MOUSE_KEYS_HAS_RECOVERY
  if (mouse_keys_restore_deferred) return false;
#endif
  return desktop == expected && !enabled_mouse_keys && !record_exists() && !lease_open && task_pool.delayed.empty();
}
#if MOUSE_KEYS_HAS_RECOVERY
void recognized_vhf_mouse() {
  reset(); start_mouse_keys_stream(); raw_vhf_mice = 2; mouse_present = true;
  restore_mouse_keys();
  check(released(original) && raw_vhf_mice == 2, "recognized VHF arrival keeps both collections and restores settings");
}

void vhf_and_physical_mouse() {
  reset(); start_mouse_keys_stream(); raw_vhf_mice = 2; raw_mice = 1;
  restore_mouse_keys(); run_polls();
  check(deferred_on(), "a missed physical arrival still defers alongside host VHF");
  raw_mice = 0; run_polls();
  check(released(original), "physical removal restores settings after a missed arrival alongside VHF");
}

void physical_after_vhf() {
  reset(); start_mouse_keys_stream(); raw_vhf_mice = 2;
  restore_mouse_keys();
  check(released(original), "the last stream restores Mouse Keys after a missed VHF arrival");
  // Windows recognizes the first arrival only if there were no mice while
  // Mouse Keys was off. Both retained VHF collections count as mice here.
  mouse_present = raw_vhf_mice == 0 && !(desktop.dwFlags & MKF_MOUSEKEYSON);
  ++raw_mice;
  check(mouse_present, "physical reconnect regains the cursor after virtual-only disconnect");
}

void retry_vhf_retirement() {
  reset(); start_mouse_keys_stream(); raw_vhf_mice = 2;
  fail_vhf_retirement = true; restore_mouse_keys();
  check(deferred_on() && raw_vhf_mice == 2, "failed retirement retains cursor support and the recovery record");
  fail_vhf_retirement = false; run_polls();
  check(released(original) && raw_vhf_mice == 0, "successful retirement restores Mouse Keys on retry");
}
#endif
int main(int argc, char **argv) {
  if (argc < 2 || argc > 3) return 2;
  record_directory = argv[1];
#if MOUSE_KEYS_HAS_RECOVERY
  if (argc == 3) {
    const std::string_view test = argv[2];
    if (test == "recognized-vhf") recognized_vhf_mouse();
    else if (test == "vhf-and-physical") vhf_and_physical_mouse();
    else if (test == "physical-after-vhf") physical_after_vhf();
    else if (test == "retry-vhf-retirement") retry_vhf_retirement();
    else return 2;
    std::cout << cases << " Mouse Keys cases, " << failures << " failed\n";
    return failures != 0;
  }
#endif

  reset(); mouse_present = true;
  enable_mouse_keys(); restore_mouse_keys();
  check(desktop == original && get_calls == 0 && sets == 0 && !record_exists(),
        "connected mouse leaves settings untouched");

  reset();
  enable_mouse_keys();
  check(enabled_mouse_keys && desktop.dwFlags == (MKF_MOUSEKEYSON | MKF_AVAILABLE) &&
          record_exists() == has_recovery,
        "missing mouse enables cursor workaround and records the original settings when supported");
  restore_mouse_keys();
  check(released(original), "single enable restores exact settings and releases ownership");

  reset();
  for (int i = 0; i != 1200; ++i) enable_mouse_keys();
  restore_mouse_keys();
  check(desktop == original && get_calls == expected_get_calls && sets == 2,
        "per-frame checks preserve original baseline");

  reset();
  std::vector<std::thread> workers;
  for (int i = 0; i != 8; ++i) {
    workers.emplace_back([] { for (int j = 0; j != 100; ++j) enable_mouse_keys(); });
  }
  for (auto &worker : workers) worker.join();
  restore_mouse_keys();
  check(desktop == original && get_calls == expected_get_calls && sets == 2,
        "concurrent capture checks share one original snapshot");

  reset();
  enable_mouse_keys(); mouse_present = true; enable_mouse_keys(); restore_mouse_keys();
  check(desktop == original, "mouse reattachment still restores original settings");

  reset(); fail_get = true; enable_mouse_keys(); restore_mouse_keys();
  check(desktop == original && sets == 0 && !enabled_mouse_keys && !record_exists(),
        "failed snapshot never changes desktop");
  fail_get = false; enable_mouse_keys(); restore_mouse_keys();
  check(desktop == original && !enabled_mouse_keys, "snapshot failure can retry");

  reset(); fail_set = true; enable_mouse_keys(); restore_mouse_keys();
  check(desktop == original && sets == 1 && !enabled_mouse_keys && !record_exists(),
        "failed enable does not own desktop state");
  fail_set = false; enable_mouse_keys(); restore_mouse_keys();
  check(desktop == original && !enabled_mouse_keys, "failed enable can retry");

  reset(); enable_mouse_keys(); fail_set = true; restore_mouse_keys();
  check(enabled_mouse_keys && previous_mouse_keys_state == original && record_exists() == has_recovery,
        "failed restoration retains original snapshot");
#if MOUSE_KEYS_HAS_RECOVERY
  check(task_pool.delayed.size() == 1, "failed restoration queues a retry");
  run_polls();
  check(enabled_mouse_keys && desktop == streaming && task_pool.delayed.size() == 1,
        "retry keeps polling while Windows refuses the restore");
  fail_set = false; run_polls();
  check(released(original), "retry restores a refused write without another stream or restart");

  reset(); enable_mouse_keys(); fail_set = true; restore_mouse_keys();
#endif
  fail_set = false; enable_mouse_keys(); restore_mouse_keys(); run_polls();
  check(released(original), "later cleanup retries restoration without replacing original baseline");

  reset(); enable_mouse_keys(); restore_mouse_keys(); restore_mouse_keys();
  check(sets == 2 && desktop == original, "repeated cleanup is harmless");
  auto changed = original; changed.iMaxSpeed = 63; desktop = changed;
  enable_mouse_keys(); restore_mouse_keys();
  check(desktop == changed, "next session snapshots updated user preferences");

  auto existing = original; existing.dwFlags |= MKF_MOUSEKEYSON;
  reset(existing); enable_mouse_keys(); enable_mouse_keys(); restore_mouse_keys();
  check(desktop == existing, "existing accessibility preferences survive streaming");

#if MOUSE_KEYS_HAS_RECOVERY
  // Deferred restoration.
  defer_restore();
  check(deferred_on(), "missed mouse arrival keeps Mouse Keys on, recorded, with a poll queued");
  run_polls();
  check(deferred_on(), "poll keeps Mouse Keys on while a mouse is listed");
  raw_mice = 0; run_polls();
  check(released(original), "poll restores once no mouse is listed");

  reset(); start_mouse_keys_stream(); start_mouse_keys_stream();
  raw_vhf_mice = 2;  // Both collections arrive while Mouse Keys is enabled.
  enable_mouse_keys(); restore_mouse_keys();
  check(enabled_mouse_keys && desktop == streaming && record_exists(),
        "the first disconnect preserves cursor support for the remaining stream");
  restore_mouse_keys();
  for (unsigned i = 0; i < 30; ++i) run_polls();
  check(released(original), "virtual-only late arrival restores settings at the last disconnect");

  recognized_vhf_mouse();
  vhf_and_physical_mouse();
  physical_after_vhf();
  retry_vhf_retirement();

  defer_restore(); raw_mice = 0; reconnect_on_mouse_keys_off = true; sets = 0;
  run_polls();
  check(deferred_on() && sets == 2, "mouse reconnecting during the poll restore keeps Mouse Keys on and recorded");
  run_polls();
  check(deferred_on() && sets == 2, "poll waits while the newly reconnected mouse is listed");
  raw_mice = 0; run_polls();
  check(released(original) && sets == 3, "poll restores the original settings after the reconnected mouse is removed");

  defer_restore(); start_mouse_keys_stream(); raw_mice = 0; sets = 0;
  run_polls();
  check(deferred_on() && sets == 0, "a later stream holds Mouse Keys after the mouse disconnects");
  restore_mouse_keys(); run_polls();
  check(released(original), "ending the later stream resumes restoration");

  reset(); start_mouse_keys_stream(); fail_set = true; restore_mouse_keys();
  start_mouse_keys_stream(); fail_set = false; sets = 0; run_polls();
  check(desktop == streaming && enabled_mouse_keys && sets == 0 && task_pool.delayed.size() == 1,
        "a queued retry after a failed write also waits for the active stream");
  restore_mouse_keys(); run_polls();
  check(released(original), "ending the later stream retries the failed restore");

  // Raw Input errors fall back to restoring the user's settings.
  reset(); start_mouse_keys_stream(); raw_fail = true; sets = 0; restore_mouse_keys();
  check(released(original) && sets == 1, "enumeration error at stream end restores Mouse Keys once");

  defer_restore();
  check(deferred_on(), "a confirmed mouse defers restoration before enumeration fails");
  raw_mice = 0; raw_fail = true; sets = 0; run_polls();
  check(released(original) && sets == 1, "enumeration error during deferral restores Mouse Keys and stops polling");

  const auto appdata_directory = record_directory;
  for (const bool enumeration_fails : {false, true}) {
    reset();
    record_directory = appdata_directory / "missing";
    start_mouse_keys_stream();
    check(enabled_mouse_keys && desktop == streaming && !record_exists(),
          "record write failure still allows the in-stream cursor workaround");
    raw_mice = 1;
    raw_fail = enumeration_fails;
    restore_mouse_keys();
    check(released(original) && sets == 2,
          enumeration_fails ? "without a record, stream end restores when enumeration fails" :
                              "without a record, stream end restores when a mouse is listed");
    restart_host(); recover_mouse_keys();
    check(released(original) && sets == 2, "same-logon restart leaves the original settings in place without a record");
    record_directory = appdata_directory;
  }

  // Graceful shutdown finishes deferred restoration while the mouse is still connected.
  auto shutdown_target = original;
  shutdown_target.iMaxSpeed = 63;
  for (const bool early_exit : {false, true}) {
    defer_restore();
    desktop.iMaxSpeed = shutdown_target.iMaxSpeed;
    if (early_exit) {
      restart_host();
      recover_mouse_keys();
    }
    sets = 0;
    (early_exit ? finish_startup_shutdown : finish_normal_shutdown)();
    check(raw_mice == 1 && released(shutdown_target) && sets == 1,
          early_exit ? "an early startup exit restores inherited Mouse Keys settings" :
                       "shutdown restores owned Mouse Keys settings and preserves the user's speed");
  }

  for (const bool read_fails : {false, true}) {
    defer_restore();
    desktop.iMaxSpeed = shutdown_target.iMaxSpeed;
    const auto before_shutdown = desktop;
    fail_get = read_fails;
    fail_set = !read_fails;
    sets = 0;
    finish_normal_shutdown();
    check(desktop == before_shutdown && sets == (read_fails ? 0u : 1u) &&
            record_exists() && task_pool.delayed.empty(),
          "a failed shutdown restore preserves the record without queuing a retry");
    restart_host();
    fail_get = fail_set = false;
    raw_mice = 0;
    recover_mouse_keys();
    check(released(shutdown_target), "startup recovers after a refused shutdown restore");
  }

  // Recovery after an interrupted exit.
  defer_restore(); restart_host();
  check(!enabled_mouse_keys && record_exists(), "record survives a host restart while deferred");
  recover_mouse_keys();
  check(deferred_on(), "restarted host resumes the deferral while the mouse stays connected");
  run_polls();
  check(deferred_on(), "resumed deferral keeps Mouse Keys on while a mouse is listed");
  raw_mice = 0; run_polls();
  check(released(original), "resumed deferral restores the original settings after mouse removal");

  reset(); enable_mouse_keys(); restart_host(); recover_mouse_keys();
  check(released(original), "host restart mid-stream restores the original settings at startup");

  defer_restore(); restart_host(); raw_mice = 0; raw_fail = true; sets = 0; recover_mouse_keys();
  check(released(original) && sets == 1, "enumeration error during recovery restores Mouse Keys and drops the record");

  reset(); enable_mouse_keys(); restart_host(true); sets = 0;
  recover_mouse_keys(); enable_mouse_keys(); run_polls();
  check(sets == 0 && desktop == streaming && !enabled_mouse_keys && record_exists() && task_pool.delayed.size() == 1,
        "a second host leaves a live writer's Mouse Keys settings and record alone");
  peer_holds_lease = false; run_polls();
  check(released(original), "the second host can recover after the writer exits");

  reset(); enable_mouse_keys(); restart_host(true); recover_mouse_keys();
  peer_holds_lease = false; start_mouse_keys_stream(); run_polls();
  check(enabled_mouse_keys && desktop == streaming && record_exists(), "a new stream takes over an abandoned record");
  restore_mouse_keys(); run_polls();
  check(released(original), "taking over the record retains the writer's original settings");

  defer_restore(); restart_host(); desktop = original; sets = 0; recover_mouse_keys();
  check(released(original) && sets == 0,
        "restart after Windows reset the settings drops the record without writing");

  reset(); recover_mouse_keys();
  check(desktop == original && sets == 0 && !enabled_mouse_keys, "startup without a record does nothing");

  reset();
  { std::ofstream corrupt {record_path(current_session)}; corrupt << "garbage\n"; }
  recover_mouse_keys();
  check(desktop == original && sets == 0 && !record_exists() && !enabled_mouse_keys,
        "unreadable record is discarded");

  reset(); enable_mouse_keys(); raw_mice = 1;
  desktop.dwFlags &= ~MKF_MOUSEKEYSON; sets = 0; restore_mouse_keys();
  check(released(original) && sets == 1, "stream end restores the speeds if the user already turned Mouse Keys off");

  defer_restore(); desktop.dwFlags &= ~MKF_MOUSEKEYSON; sets = 0; run_polls();
  check(released(original) && sets == 1, "deferred poll restores the speeds if the user turned Mouse Keys off");

  // Changes the user makes while restoration is deferred.
  defer_restore(); desktop.iMaxSpeed = 63; run_polls();
  check(enabled_mouse_keys && mouse_keys_restore_deferred && desktop.iMaxSpeed == 63 && task_pool.delayed.size() == 1,
        "poll keeps a user change while the mouse stays connected");
  raw_mice = 0; run_polls();
  auto user_speed = original; user_speed.iMaxSpeed = 63;
  check(released(user_speed), "mouse removal restores only the settings Sunshine still holds");

  defer_restore(); desktop = original; sets = 0; run_polls();
  check(released(original) && sets == 0, "user restoring the settings by hand ends the deferral without writing");

  defer_restore(); raw_mice = 0; sets = 0;
  desktop.dwFlags &= ~MKF_MOUSEKEYSON;
  desktop.iMaxSpeed = 63;
  start_mouse_keys_stream();
  auto resumed = streaming; resumed.iMaxSpeed = 63;
  check(desktop == resumed && sets == 1 && record_exists(),
        "a later stream re-enables Mouse Keys at startup and keeps the user's speed");
  restore_mouse_keys(); run_polls();
  check(released(user_speed), "ending the later stream restores the original flags and keeps the user's speed");

  auto mouse_keys_off = streaming; mouse_keys_off.dwFlags &= ~MKF_MOUSEKEYSON;
  for (const bool read_fails : {false, true}) {
    defer_restore(); raw_mice = 0; desktop = mouse_keys_off;
    fail_get = read_fails; fail_set = !read_fails; sets = 0;
    start_mouse_keys_stream();
    run_polls();
    check(desktop == mouse_keys_off && sets == (read_fails ? 0u : 2u) &&
            record_exists() && task_pool.delayed.size() == 1,
          "a failed re-enable retains the current settings and queues another attempt");
    fail_get = fail_set = false; sets = 0;
    run_polls();
    check(deferred_on() && sets == 1, "the active poll re-enables Mouse Keys once Windows accepts it");
    restore_mouse_keys(); run_polls();
    check(released(original), "the active poll preserves the original settings for cleanup");
  }

  defer_restore(); desktop = mouse_keys_off; mouse_present = true; sets = 0;
  start_mouse_keys_stream(); run_polls();
  check(desktop == mouse_keys_off && sets == 0, "a mouse recognized by Windows makes re-enabling unnecessary");
  mouse_present = false; raw_mice = 0; run_polls();
  check(deferred_on() && sets == 1, "the active poll re-enables Mouse Keys after the mouse disconnects");
  desktop = mouse_keys_off; sets = 0; run_polls();
  check(desktop == mouse_keys_off && sets == 0, "the poll respects a later manual change during the same stream");
  restore_mouse_keys(); run_polls();
  check(released(original), "ending the stream restores remaining settings after a manual change");

  // A failed read of the current settings never writes the snapshot over a user change.
  defer_restore(); desktop.iMaxSpeed = 63; fail_get = true; sets = 0; restore_mouse_keys();
  check(enabled_mouse_keys && mouse_keys_restore_deferred && desktop.iMaxSpeed == 63 && desktop.dwFlags == streaming.dwFlags &&
          sets == 0 && record_exists() && task_pool.delayed.size() == 1,
        "failed read at a later stream end keeps a user change made while deferred, and ownership");
  run_polls();
  check(enabled_mouse_keys && desktop.iMaxSpeed == 63 && sets == 0 && task_pool.delayed.size() == 1,
        "deferred poll retries after a failed read without writing");
  fail_get = false; raw_mice = 0; run_polls();
  check(released(user_speed), "retry after a failed read restores only the settings Sunshine still holds");

  defer_restore(); desktop.iMaxSpeed = 63; restart_host(); fail_get = true; sets = 0; recover_mouse_keys();
  check(enabled_mouse_keys && desktop.iMaxSpeed == 63 && desktop.dwFlags == streaming.dwFlags && sets == 0 && record_exists() &&
          task_pool.delayed.size() == 1,
        "failed read during same-logon recovery keeps a user change and ownership, and queues a retry");
  fail_get = false; run_polls();
  check(enabled_mouse_keys && mouse_keys_restore_deferred && desktop.iMaxSpeed == 63 && desktop.dwFlags == streaming.dwFlags &&
          task_pool.delayed.size() == 1,
        "retry after a failed recovery read resumes the deferral while the mouse stays connected");
  raw_mice = 0; run_polls();
  check(released(user_speed), "resumed deferral after a failed recovery read restores only the settings Sunshine still holds");

  // A failed first read is retried without another stream or restart.
  reset(); enable_mouse_keys(); fail_get = true; sets = 0; restore_mouse_keys();
  check(enabled_mouse_keys && desktop == streaming && sets == 0 && record_exists() && task_pool.delayed.size() == 1,
        "failed first read at stream end writes nothing, keeps ownership and queues a retry");
  run_polls(); run_polls();
  check(enabled_mouse_keys && desktop == streaming && sets == 0 && record_exists() && task_pool.delayed.size() == 1,
        "retry keeps polling without writing while the read fails");
  fail_get = false; run_polls();
  check(released(original), "retry restores once the read succeeds, without another stream or restart");

  auto disabled = resumed; disabled.dwFlags &= ~MKF_MOUSEKEYSON;
  for (const bool read_fails_at_start : {false, true}) {
    reset(); start_mouse_keys_stream();
    desktop = disabled;
    fail_get = true; sets = 0;
    restore_mouse_keys();
    check(desktop == disabled && sets == 0 && record_exists() && task_pool.delayed.size() == 1,
          "a failed restore read leaves the user's settings and queues a retry");

    fail_get = read_fails_at_start;
    start_mouse_keys_stream();
    if (read_fails_at_start) {
      run_polls();
      check(desktop == disabled && sets == 0 && task_pool.delayed.size() == 1,
            "an unreadable desktop keeps the active retry pending");
      fail_get = false;
      run_polls();
    }
    check(desktop == resumed && sets == 1 && record_exists(),
          read_fails_at_start ? "the active poll re-enables Mouse Keys after a failed restore read" :
                                "the next stream re-enables Mouse Keys after a failed restore read");
    restore_mouse_keys(); run_polls();
    check(released(user_speed), "ending the next stream restores the original flags and keeps the user's speed");
  }

  reset(); enable_mouse_keys(); restart_host(); fail_get = true; sets = 0; recover_mouse_keys();
  check(enabled_mouse_keys && desktop == streaming && sets == 0 && record_exists() && task_pool.delayed.size() == 1,
        "failed first read during startup recovery writes nothing and queues a retry");
  fail_get = false; run_polls();
  check(released(original), "retry restores after a failed recovery read without another stream or restart");

  reset(); enable_mouse_keys(); fail_get = true; restore_mouse_keys();
  fail_get = false; restore_mouse_keys(); run_polls();
  check(released(original), "a stream end that restores first leaves the queued retry nothing to do");

  defer_restore(); desktop.iTimeToMaxSpeed = 2500; restart_host(); recover_mouse_keys();
  check(enabled_mouse_keys && mouse_keys_restore_deferred && desktop.iTimeToMaxSpeed == 2500 &&
          desktop.dwFlags == streaming.dwFlags && record_exists() && task_pool.delayed.size() == 1,
        "restarted host keeps a user change while the mouse stays connected");
  raw_mice = 0; run_polls();
  auto user_time = original; user_time.iTimeToMaxSpeed = 2500;
  check(released(user_time), "restarted host restores only the settings Sunshine still holds");

  // Records belong to the logon that wrote them.
  defer_restore(); restart_host();
  current_session = 2; desktop = streaming; sets = 0; recover_mouse_keys();
  check(sets == 0 && desktop == streaming && !enabled_mouse_keys && record_exists(1) && task_pool.delayed.empty(),
        "another session's record is left alone and never restores its settings here");
  current_session = 1; desktop = streaming; raw_mice = 1; recover_mouse_keys();
  check(deferred_on(), "the record's own session still resumes the deferral");

  defer_restore(); restart_host();
  current_logon = 2000; desktop = streaming; sets = 0; recover_mouse_keys();
  check(sets == 0 && desktop == streaming && !enabled_mouse_keys && !record_exists() && task_pool.delayed.empty(),
        "a later logon reusing the session ID discards the record without writing");

  reset(); fail_session = true; enable_mouse_keys();
  check(enabled_mouse_keys && !record_exists(1) && !record_exists(2),
        "an unidentified logon writes no record");
  restore_mouse_keys();
  check(desktop == original && !enabled_mouse_keys, "an unidentified logon still restores at stream end");
#endif

  std::cout << cases << " Mouse Keys cases, " << failures << " failed\n";
  return failures ? 1 : 0;
}
'''


def build_fixture(source, main_source_path):
    start = source.index(';', source.index('using adapteraddrs_t =')) + 1
    globals_source = source[start:source.index('  HANDLE qos_handle', start)]
    enable = function(source, '  void enable_mouse_keys()')
    stop = function(source, '  void streaming_will_stop()')
    restore = 'void restore_mouse_keys() {\n' + stop[stop.index('    // Restore Mouse Keys'):]
    fixture = PRELUDE + globals_source

    helpers_signature = '  namespace {\n    MOUSEKEYS streaming_mouse_keys_state()'
    if helpers_signature not in source:
        return '#define MOUSE_KEYS_HAS_RECOVERY 0\n' + fixture + enable + '\n' + restore + TESTS

    helpers = function(source, helpers_signature)
    recover = function(source, '  void recover_mouse_keys()')
    start = function(source, '  void streaming_will_start()')
    # Keep the Mouse Keys portion of each callback. The scheduling fixture
    # exercises the complete callbacks, including the other platform work.
    retain = ('void start_mouse_keys_stream() {\n'
              + start[start.index('\n') + 1:start.index('    static std::once_flag')]
              + '    enable_mouse_keys();\n}\n')
    shutdown_signature = '  void restore_mouse_keys_on_shutdown()'
    shutdown = ''
    if shutdown_signature in source:
        shutdown = 'namespace platf {\n' + function(source, shutdown_signature) + '\n}\n'

    # Compile the actual task-pool teardown tails for both Windows exit paths.
    main_source = main_source_path.read_text()
    pool_stop = 'shutdown_phase_state.set(shutdown_phase::phase_e::task_pool_stop);'
    for name, begin, marker in (
        ('finish_startup_shutdown', main_source.index(pool_stop), '\n  });'),
        ('finish_normal_shutdown', main_source.rindex(pool_stop), '  runtime_teardown_guard.disable();'),
    ):
        tail = main_source[begin:main_source.index(marker, begin)]
        tail = tail.replace('#ifdef _WIN32', '#if 1')
        shutdown += f'void {name}() {{\n{tail}\n}}\n'
    return ('#define MOUSE_KEYS_HAS_RECOVERY 1\n' + fixture + helpers + '\n' + recover + '\n' + enable + '\n'
            + retain + restore + '\n' + shutdown + TESTS)


def test_legacy_source_replay():
    enable = '  void enable_mouse_keys() {\n    // Enable from older source.\n  }'
    restore = '    // Restore Mouse Keys from older source.\n  }'
    source = ('  using adapteraddrs_t = int;\n'
              '  std::mutex mouse_keys_mutex;\n'
              '  HANDLE qos_handle;\n'
              f'{enable}\n  void streaming_will_stop() {{\n{restore}\n')
    # The older-source path must work without reading any main.cpp.
    fixture = build_fixture(source, None)
    assert fixture.startswith('#define MOUSE_KEYS_HAS_RECOVERY 0\n')
    assert enable in fixture
    assert 'void restore_mouse_keys() {\n' + restore in fixture


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', type=Path, default=ROOT / 'src/platform/windows/misc.cpp')
    parser.add_argument('--main-source', type=Path, default=ROOT / 'src/main.cpp')
    parser.add_argument('--compiler', default='c++')
    parser.add_argument('--case', choices=('recognized-vhf', 'vhf-and-physical',
                                          'physical-after-vhf', 'retry-vhf-retirement'))
    args = parser.parse_args()

    test_legacy_source_replay()
    fixture = build_fixture(args.source.read_text(), args.main_source)
    with tempfile.TemporaryDirectory(prefix='mouse-keys-test-') as directory:
        cpp = Path(directory) / 'test.cpp'
        executable = Path(directory) / 'test'
        records = Path(directory) / 'appdata'
        records.mkdir()
        cpp.write_text(fixture)
        command = [args.compiler, '-std=c++20', '-Wall', '-Wextra', '-Werror', '-pthread']
        try:
            subprocess.run(command + ['-fsanitize=undefined', str(cpp), '-o', str(executable)],
                           check=True, capture_output=True, text=True)
        except subprocess.CalledProcessError as error:
            if 'cannot find -lubsan' not in error.stderr:
                print(error.stderr)
                raise
            print('UBSan runtime unavailable; running functional assertions without sanitizer')
            subprocess.run(command + [str(cpp), '-o', str(executable)], check=True)
        return subprocess.run(
            [str(executable), str(records), *([args.case] if args.case else [])], check=False
        ).returncode


if __name__ == '__main__':
    raise SystemExit(main())
