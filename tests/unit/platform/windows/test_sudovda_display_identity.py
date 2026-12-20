"""Exercise the SudoVDA creation resolver with deterministic Windows snapshots."""
import pathlib
import re
import subprocess
import tempfile
import unittest


ROOT = pathlib.Path(__file__).resolve().parents[4]


def block(source, name):
    pattern = rf"^(?P<indent> {{0,4}})(?! )[^()\n]*\b{re.escape(name)}(?=[\s(])[\s\S]*?^(?P=indent)\}};?"
    return re.search(pattern, source, re.MULTILINE).group()


FAKES = r"""
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cwchar>
#include <iostream>
#include <optional>
#include <sstream>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

using UINT = unsigned int;
using LONG = std::int32_t;
using HANDLE = void *;
constexpr LONG ERROR_SUCCESS = 0, ERROR_ACCESS_DENIED = 5;
constexpr LONG ERROR_GEN_FAILURE = 31, ERROR_NOT_SUPPORTED = 50, ERROR_INVALID_PARAMETER = 87, ERROR_INSUFFICIENT_BUFFER = 122;
constexpr UINT QDC_ALL_PATHS = 1, QDC_ONLY_ACTIVE_PATHS = 2;
constexpr UINT QDC_VIRTUAL_MODE_AWARE = 16, DISPLAYCONFIG_PATH_ACTIVE = 1;
constexpr UINT DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME = 2;

struct LUID { UINT LowPart; int HighPart; };
bool operator==(const LUID &lhs, const LUID &rhs) {
  return lhs.LowPart == rhs.LowPart && lhs.HighPart == rhs.HighPart;
}
struct VIRTUAL_DISPLAY_ADD_OUT { LUID AdapterLuid; UINT TargetId; };
struct DISPLAYCONFIG_PATH_INFO {
  struct { LUID adapterId; UINT id; } sourceInfo;
  struct { LUID adapterId; UINT id; bool targetAvailable; } targetInfo;
  UINT flags;
};
struct DISPLAYCONFIG_MODE_INFO {};
struct DISPLAYCONFIG_DEVICE_INFO_HEADER { UINT type, size; LUID adapterId; UINT id; };
struct DISPLAYCONFIG_TARGET_DEVICE_NAME {
  DISPLAYCONFIG_DEVICE_INFO_HEADER header;
  wchar_t monitorDevicePath[128];
};

constexpr LUID idd {0x245B2, 0}, render {0x11709, 0};
constexpr VIRTUAL_DISPLAY_ADD_OUT added {idd, 262};
constexpr UINT remapped_target = 0x05000106;
constexpr wchar_t monitor[] = L"monitor-instance-1";

struct Target {
  LUID adapter;
  UINT id;
  std::wstring path;
  std::string device_id;
  bool active;
  UINT width = 2560;
  bool sudo = true;
  bool has_source_mode = true;
  bool has_source_name = true;
  bool target_name_fails = false;
  bool target_name_needs_user = false;
  LUID source_adapter = adapter;
  UINT source_id = id;
  std::chrono::milliseconds source_name_ready_at {};
  bool source_name_needs_user = false;
};
std::vector<Target> before, intermediate, activation, follow_up, after;
std::vector<Target> impersonated_initial, impersonated_activation;
using namespace std::chrono_literals;
std::chrono::milliseconds elapsed {}, follow_up_until = 200ms;
auto clock_now() { return std::chrono::steady_clock::time_point {elapsed}; }
bool wait_for_monitor_stop(std::stop_token stop, std::chrono::milliseconds interval) {
  elapsed += interval;
  return stop.stop_requested();
}
bool transient_gap = false, disappears = false;
std::optional<std::chrono::milliseconds> enumeration_failure_at;
const std::vector<Target> empty, peer {{render, 84, L"monitor-instance-2", "peer", true}};
const auto &targets() {
  if (elapsed < 100ms) {
    return elapsed >= 50ms && !intermediate.empty() ? intermediate : before;
  }
  if (elapsed < 150ms) {
    if (!activation.empty()) {
      return activation;
    }
    if (transient_gap) {
      return empty;
    }
  }
  if (elapsed < follow_up_until && !follow_up.empty()) {
    return follow_up;
  }
  return disappears && elapsed >= 225ms ? peer : after;
}

bool service_session = false, impersonating = false, user_available = true;
unsigned impersonation_count = 0;
bool reject_virtual_sizing = false, reject_virtual_query = false;
unsigned size_races_remaining = 0, size_races_observed = 0;
std::ostringstream logs;
#define BOOST_LOG(level) logs

bool query_allowed() { return !service_session || impersonating; }
bool temporarily_deny_ccd = false;
bool ccd_allowed() {
  return query_allowed() && (!temporarily_deny_ccd || elapsed != 100ms || impersonating);
}
const auto &ccd_targets() {
  if (impersonating && elapsed == 0ms && !impersonated_initial.empty()) {
    return impersonated_initial;
  }
  return elapsed == 100ms && impersonating && !impersonated_activation.empty() ?
    impersonated_activation : targets();
}
std::vector<DISPLAYCONFIG_PATH_INFO> ccd_paths(UINT flags) {
  std::vector<DISPLAYCONFIG_PATH_INFO> paths;
  for (const auto &target : ccd_targets()) {
    if ((flags & QDC_ALL_PATHS) || target.active) {
      paths.push_back({{target.source_adapter, target.source_id}, {target.adapter, target.id, true},
                       target.active ? DISPLAYCONFIG_PATH_ACTIVE : 0});
    }
  }
  return paths;
}
LONG GetDisplayConfigBufferSizes(UINT flags, UINT *paths, UINT *modes) {
  if (reject_virtual_sizing && (flags & QDC_VIRTUAL_MODE_AWARE)) {
    return ERROR_INVALID_PARAMETER;
  }
  *paths = ccd_paths(flags).size();
  if (elapsed == 100ms && size_races_remaining > 0 &&
      !(reject_virtual_query && (flags & QDC_VIRTUAL_MODE_AWARE))) {
    --*paths;
    --size_races_remaining;
  }
  *modes = 1;
  return ccd_allowed() ? ERROR_SUCCESS : ERROR_ACCESS_DENIED;
}
LONG QueryDisplayConfig(UINT flags, UINT *count, DISPLAYCONFIG_PATH_INFO *paths,
                        UINT *, DISPLAYCONFIG_MODE_INFO *, void *) {
  if (reject_virtual_query && (flags & QDC_VIRTUAL_MODE_AWARE)) {
    return ERROR_NOT_SUPPORTED;
  }
  if (!ccd_allowed()) {
    return ERROR_ACCESS_DENIED;
  }
  const auto snapshot = ccd_paths(flags);
  if (*count < snapshot.size()) {
    ++size_races_observed;
    return ERROR_INSUFFICIENT_BUFFER;
  }
  if (!snapshot.empty()) {
    std::copy(snapshot.begin(), snapshot.end(), paths);
  }
  *count = snapshot.size();
  return ERROR_SUCCESS;
}
LONG DisplayConfigGetDeviceInfo(DISPLAYCONFIG_DEVICE_INFO_HEADER *header) {
  if (!ccd_allowed() || header->type != DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME) {
    return ERROR_ACCESS_DENIED;
  }
  for (const auto &target : ccd_targets()) {
    if (target.adapter != header->adapterId || target.id != header->id) {
      continue;
    }
    if (target.target_name_fails) {
      return ERROR_GEN_FAILURE;
    }
    if (target.target_name_needs_user && !impersonating) {
      return ERROR_ACCESS_DENIED;
    }
    auto *name = reinterpret_cast<DISPLAYCONFIG_TARGET_DEVICE_NAME *>(header);
    std::wcscpy(name->monitorDevicePath, target.path.c_str());
    return ERROR_SUCCESS;
  }
  return ERROR_ACCESS_DENIED;
}
namespace display_device {
  enum class DeviceEnumerationDetail { Minimal };
  struct EnumeratedDevice {
    struct Edid { std::string m_manufacturer_id; };
    struct Info { struct { UINT m_width, m_height; } m_resolution; };
    std::string m_device_id, m_monitor_device_path, m_display_name, m_friendly_name;
    std::optional<Edid> m_edid;
    std::optional<Info> m_info;
  };
  using EnumeratedDeviceList = std::vector<EnumeratedDevice>;
}
struct VirtualDisplayCreationResult {
  std::optional<std::wstring> display_name;
  std::optional<std::string> device_id;
};
namespace platf {
  std::wstring from_utf8(const std::string &text) { return {text.begin(), text.end()}; }
  std::string to_utf8(const std::wstring &text) { return {text.begin(), text.end()}; }
  HANDLE retrieve_users_token(bool) { return user_available ? &service_session : nullptr; }
  template<class Action>
  bool impersonate_current_user(HANDLE, Action action) {
    ++impersonation_count;
    impersonating = true;
    action();
    impersonating = false;
    return false;
  }
  namespace display_helper {
    struct Coordinator {
      static Coordinator instance() { return {}; }

      std::optional<display_device::EnumeratedDeviceList>
      enumerate_devices(display_device::DeviceEnumerationDetail) const {
        display_device::EnumeratedDeviceList devices;
        if (elapsed == enumeration_failure_at) {
          return std::nullopt;
        }
        if (!query_allowed()) {
          return devices; // libdisplaydevice returns an empty list when CCD fails.
        }
        for (const auto &target : targets()) {
          if (!target.has_source_name || elapsed < target.source_name_ready_at ||
              (target.source_name_needs_user && !impersonating) ||
              target.path.empty() || target.target_name_fails ||
              (target.target_name_needs_user && !impersonating)) {
            continue;
          }
          // libdisplaydevice picks the active source if visible, otherwise an inactive alternative.
          if (!target.active && std::any_of(devices.begin(), devices.end(), [&](const auto &device) {
                return device.m_device_id == target.device_id && !device.m_display_name.empty();
              })) {
            continue;
          }
          display_device::EnumeratedDevice device {};
          device.m_device_id = target.device_id;
          device.m_monitor_device_path = to_utf8(target.path);
          if (target.sudo) {
            device.m_edid = display_device::EnumeratedDevice::Edid {"SMK"};
          }
          if (target.active) {
            device.m_display_name = "Display";
            if (target.has_source_mode) {
              device.m_info = display_device::EnumeratedDevice::Info {{target.width, 1440}};
            }
          }
          devices.push_back(device);
        }
        return devices;
      }
    };
  }
}
void CloseHandle(HANDLE) {}
"""

CASES = r"""
int main(int argc, char **argv) {
  if (argc != 2) {
    return 2;
  }
  const std::string test = argv[1];
  before = {{idd, added.TargetId, monitor, "inactive", false}};
  after = {{render, remapped_target, L"MONITOR-INSTANCE-1", "active-remap", true}};
  std::string expected;
  std::wstring expected_path = L"MONITOR-INSTANCE-1";
  unsigned expected_size_races = 0;
  std::optional<std::chrono::milliseconds> expected_result_time;
  if (test == "remapped" || test == "service" || test == "service_vanished" ||
      test == "service_user_lost" || test == "empty_snapshot") {
    service_session = test.starts_with("service");
    transient_gap = test == "empty_snapshot";
    disappears = test == "service_vanished";
    after.insert(after.begin(), {render, 84, L"monitor-instance-2", "peer", true});
    expected = "active-remap";
  } else if (test == "exact" || test == "compat_sizes" || test == "compat_query" ||
             test == "service_reuse") {
    service_session = test == "service_reuse";
    reject_virtual_sizing = test == "compat_sizes";
    reject_virtual_query = test == "compat_query";
    before = {{render, added.TargetId, L"foreign-monitor", "foreign", true},
              {idd, added.TargetId, monitor, "active-exact", true}};
    after = before;
    expected = "active-exact";
    expected_path = monitor;
  } else if (test == "compat_foreign") {
    reject_virtual_query = true;
    before = after = {{render, added.TargetId, L"foreign-monitor", "foreign", true}};
  } else if (test == "changed_path" || test == "reused_number" ||
             test == "inactive_filtered" || test == "service_filtered" ||
             test == "active_resize" || test == "compat_sizes_resize" ||
             test == "compat_query_resize" || test == "resize_exhausted") {
    transient_gap = test == "reused_number";
    service_session = test == "service_filtered";
    if (test.ends_with("_filtered")) {
      intermediate = before;
      intermediate.front().has_source_name = false;
    }
    if (test.ends_with("_resize") || test == "resize_exhausted") {
      reject_virtual_sizing = test == "compat_sizes_resize";
      reject_virtual_query = test == "compat_query_resize";
      user_available = false;
      size_races_remaining = test == "resize_exhausted" ? 4 : 1;
      expected_size_races = test == "resize_exhausted" ? 3 : 1;
    }
    after = {{idd, added.TargetId, L"active-interface", "active-exact", true}};
    if (!transient_gap && test != "resize_exhausted") {
      expected = "active-exact";
      expected_path = L"active-interface";
    }
  } else if (test == "remap_after_reuse" || test == "interread_moved" || test == "temporary_deny") {
    activation = peer;
    impersonated_activation = {{idd, added.TargetId, L"replacement-interface", "replacement", true}};
    if (test == "temporary_deny") {
      temporarily_deny_ccd = true;
      after = impersonated_activation = {{idd, added.TargetId, L"active-interface", "active-exact", true}};
      expected = "active-exact";
      expected_path = L"active-interface";
    } else {
      if (test == "remap_after_reuse") {
        expected = "active-remap";
      } else {
        after.clear();
      }
      after.push_back({render, remapped_target + 1, L"replacement-interface", "replacement", true});
    }
    if (!expected.empty()) {
      expected_result_time = 150ms;
    }
  } else if (test == "gap_missing_enum_service" || test == "gap_missing_enum_no_return" ||
             test == "gap_inactive_original") {
    service_session = test == "gap_missing_enum_service";
    activation = peer;
    activation.front().sudo = false;
    if (test == "gap_inactive_original") {
      activation.push_back(after.front());
      activation.back().active = false;
    } else {
      enumeration_failure_at = 100ms;
    }
    follow_up = {{idd, added.TargetId, L"replacement-interface", "replacement", true}};
    if (test == "gap_missing_enum_no_return") {
      after.clear();
      expected_result_time = 2000ms;
    } else {
      expected = "active-remap";
      expected_result_time = 200ms;
    }
    after.push_back(follow_up.front());
  } else if (test == "visible_inactive_original") {
    after.front().active = false;
    after.push_back({idd, added.TargetId, L"active-interface", "active-exact", true});
    expected = "active-exact";
    expected_path = L"active-interface";
    expected_result_time = 100ms;
  } else if (test == "user_active_creation" || test == "user_active_reuse" ||
             test == "user_active_refresh" || test == "inactive_without_user") {
    user_available = test != "inactive_without_user";
    Target active {idd, added.TargetId, L"active-interface", "active-exact", true};
    Target alternate = active;
    alternate.active = false;
    ++alternate.source_id;
    active.source_name_needs_user = true;
    after = {active, alternate};
    if (test != "user_active_refresh") {
      before = after;
    }
    if (user_available) {
      expected = active.device_id;
      expected_path = active.path;
      expected_result_time = test == "user_active_refresh" ? 100ms : 0ms;
    } else {
      expected_result_time = 2000ms;
    }
  } else if (test == "metadata_late_blank" || test == "metadata_late_failed" ||
             test == "metadata_late_switch" || test == "metadata_late_missing_enum" ||
             test == "metadata_last_poll") {
    service_session = test == "metadata_last_poll";
    user_available = service_session;
    after = {{idd, added.TargetId, L"active-interface", "active-exact", true}};
    activation = {{idd, added.TargetId, L"", "pending", true}};
    if (test == "metadata_late_failed") {
      activation.front().path = after.front().path;
      activation.front().target_name_fails = true;
    }
    follow_up = activation;
    if (test == "metadata_late_switch") {
      // The source changes during the gap and switches back before the name appears.
      ++follow_up.front().source_id;
      expected_result_time = 2000ms;
    } else {
      if (test == "metadata_late_missing_enum") {
        enumeration_failure_at = 150ms;
      } else if (test == "metadata_last_poll") {
        follow_up_until = 1950ms;
      }
      expected = "active-exact";
      expected_path = L"active-interface";
      expected_result_time = follow_up_until;
    }
  } else if (test == "unknown_topology_no_enum" || test == "unknown_topology_inactive") {
    temporarily_deny_ccd = true;
    user_available = false;
    activation = before;
    if (test == "unknown_topology_no_enum") {
      enumeration_failure_at = 100ms;
    }
    after = {{idd, added.TargetId, L"active-interface", "active-exact", true}};
    expected = "active-exact";
    expected_path = L"active-interface";
    expected_result_time = 150ms;
  } else if (test == "delayed_name" || test == "metadata_failure" || test == "service_name_late" ||
             test == "new_source" || test == "changed_adapter" || test == "late_removed" ||
             test == "metadata_still_pending" || test == "pending_before_remap") {
    service_session = test == "service_name_late";
    user_available = service_session;
    activation = {{idd, added.TargetId, L"", "pending", true}};
    if (test == "metadata_failure") {
      activation.front().path = L"active-interface";
      activation.front().target_name_fails = true;
    }
    if (test == "pending_before_remap") {
      expected = "active-remap";
    } else {
      after = {{idd, added.TargetId, L"active-interface", "active-exact", true}};
      if (test == "new_source") {
        ++after.front().source_id;
      } else if (test == "changed_adapter") {
        ++after.front().source_adapter.HighPart;
      } else if (test == "late_removed") {
        follow_up = peer;
      } else if (test == "metadata_still_pending") {
        follow_up = activation;
        after = activation;
        expected_result_time = 2000ms;
      } else {
        expected = "active-exact";
        expected_path = L"active-interface";
      }
    }
    if (!expected.empty()) {
      expected_result_time = 150ms;
    }
  } else if (test == "first_unnamed_removal" || test == "first_unnamed_removal_service" ||
             test == "first_unnamed_continuous" || test == "first_unnamed_new_source" ||
             test == "first_absent") {
    service_session = test == "first_unnamed_removal_service";
    before.front().path.clear();
    if (test.starts_with("first_unnamed_removal")) {
      intermediate = peer;
      activation = {{idd, added.TargetId, L"replacement-interface", "replacement", true}};
      activation.front().has_source_name = false;
      after = {{render, remapped_target, L"replacement-interface", "replacement", true}};
      expected_result_time = 50ms;
    } else {
      if (test == "first_absent") {
        before = peer;
      } else {
        intermediate = before;
        intermediate.front().active = true;
      }
      activation = after = {{idd, added.TargetId, L"active-interface", "active-exact", true}};
      if (test == "first_unnamed_new_source") {
        ++activation.front().source_id;
        after = activation;
        expected_result_time = 100ms;
      } else {
        expected = "active-exact";
        expected_path = L"active-interface";
        expected_result_time = 100ms;
      }
    }
  } else if (test == "denied_with_panel" || test == "denied_at_activation" ||
             test == "denied_source_changed" || test == "denied_missing_user") {
    before.push_back(peer.front());
    if (test == "denied_at_activation") {
      activation = {{idd, added.TargetId, L"active-interface", "active-exact", true}, peer.front()};
      activation.front().target_name_needs_user = true;
      follow_up = activation;
      after = {{idd, added.TargetId, L"active-interface", "active-exact", true}, peer.front()};
      expected = "active-exact";
      expected_path = L"active-interface";
      expected_result_time = 100ms;
    } else {
      before.front().target_name_needs_user = true;
      if (test == "denied_source_changed") {
        impersonated_initial = {{idd, added.TargetId, L"replacement-interface", "replacement", false}};
        ++impersonated_initial.front().source_id;
        intermediate = impersonated_initial;
        after = {{render, remapped_target, L"replacement-interface", "replacement", true}};
        expected_result_time = 0ms;
      } else if (test == "denied_missing_user") {
        user_available = false;
      } else {
        expected = "active-remap";
        expected_result_time = 100ms;
      }
    }
  } else if (test == "both_denied" || test == "partial_panel" || test == "partial_persistence" ||
             test == "partial_reuse" || test == "partial_missing_user" || test == "partial_vanishes" ||
             test == "partial_ambiguous") {
    Target panel = peer.front();
    panel.sudo = false;
    panel.device_id = "panel";
    before.push_back(panel);
    after.push_back(panel);
    after.front().target_name_needs_user = test != "partial_persistence";
    if (test == "both_denied") {
      activation = after;
      activation.push_back({idd, added.TargetId, L"replacement-interface", "replacement", true});
      activation.back().target_name_needs_user = true;
      activation.back().has_source_name = false;
      after.push_back({render, remapped_target + 1, L"replacement-interface", "replacement", true});
    }
    if (test == "partial_reuse") {
      before = after;
    }
    user_available = test != "partial_missing_user";
    disappears = test == "partial_vanishes";
    if (test == "partial_ambiguous") {
      after.push_back({render, remapped_target + 1, monitor, "second-id", true});
      after.back().target_name_needs_user = true;
      expected_result_time = 100ms;
    } else if (user_available) {
      expected = "active-remap";
      expected_result_time = test == "partial_reuse" ? 0ms : 100ms;
    }
  } else if (test == "filtered_original" || test == "filtered_service" || test == "filtered_pending" ||
             test == "filtered_never" || test == "filtered_user_view" || test == "filtered_interread" ||
             test == "filtered_inactive_original") {
    service_session = test == "filtered_service";
    Target panel = peer.front();
    panel.sudo = false;
    panel.device_id = "panel";
    before.push_back(panel);

    Target original = after.front();
    original.has_source_name = false;
    original.target_name_needs_user = test == "filtered_user_view";
    original.active = test != "filtered_inactive_original";
    Target replacement {idd, added.TargetId, L"replacement-interface", "replacement", true};
    replacement.target_name_needs_user = true;
    activation = {original, replacement, panel};
    after = activation;
    after.front().has_source_name = test != "filtered_never" && test != "filtered_inactive_original";
    if (test == "filtered_pending") {
      replacement.path.clear();
      activation = {replacement, panel};
      follow_up = {original, after[1], panel};
    }
    if (test == "filtered_interread") {
      impersonated_activation = {replacement, panel};
    }
    if (test == "filtered_inactive_original") {
      expected = "replacement";
      expected_path = L"replacement-interface";
      expected_result_time = 100ms;
    } else if (test == "filtered_never") {
      expected_result_time = 2000ms;
    } else {
      expected = "active-remap";
      expected_result_time = test == "filtered_pending" ? 200ms : 150ms;
    }
  } else if (test == "denied_original" || test == "denied_original_pending" ||
             test == "denied_original_never" || test == "denied_unrelated_panel" ||
             test == "denied_unrelated_no_user") {
    Target panel = peer.front();
    panel.sudo = false;
    panel.device_id = "panel";
    before.push_back(panel);
    if (test.starts_with("denied_unrelated_")) {
      panel.target_name_needs_user = true;
      user_available = test != "denied_unrelated_no_user";
      activation = after = {{idd, added.TargetId, L"active-interface", "active-exact", true}, panel};
      // A peer name retry must preserve the readable exact target from the direct snapshot.
      impersonated_activation = {{idd, added.TargetId, L"other-interface", "other", true}, panel};
      expected = "active-exact";
      expected_path = L"active-interface";
      expected_result_time = 100ms;
    } else {
      Target original = after.front();
      original.has_source_name = false;
      original.target_name_needs_user = true;
      Target replacement {idd, added.TargetId, L"replacement-interface", "replacement", true};
      replacement.has_source_name = false;
      activation = {original, replacement, panel};

      after = activation;
      after.front().has_source_name = test != "denied_original_never";
      after[1].adapter = render;
      after[1].id = remapped_target + 1;
      after[1].has_source_name = true;
      if (test == "denied_original_pending") {
        follow_up = activation;
        replacement.path.clear();
        activation = {replacement, panel};
      }
      if (test == "denied_original_never") {
        expected_result_time = 2000ms;
      } else {
        expected = "active-remap";
        expected_result_time = test == "denied_original_pending" ? 200ms : 150ms;
      }
    }
  } else if (test == "late_original_service" || test == "late_original_pending" ||
             test == "late_original_settles" || test == "late_original_mismatch" ||
             test == "late_original_no_mode" || test == "late_original_lost" ||
             test == "late_original_inactive") {
    service_session = test == "late_original_service" || test == "late_original_pending";
    Target panel = peer.front();
    panel.sudo = false;
    panel.device_id = "panel";
    before.push_back(panel);

    Target original = after.front();
    original.path.clear();
    Target replacement {idd, added.TargetId, L"replacement-interface", "replacement", true};
    replacement.has_source_name = false;
    activation = {original, replacement, panel};
    if (test == "late_original_pending") {
      follow_up = activation;
      activation[1].path.clear();
    }

    after = activation;
    after.front().path = monitor;
    after.front().target_name_needs_user = !service_session;
    after[1] = {render, remapped_target + 1, L"replacement-interface", "replacement", true};
    if (test == "late_original_inactive") {
      after.front().active = false;
      expected = "replacement";
      expected_path = L"replacement-interface";
      expected_result_time = 150ms;
    } else if (test == "late_original_mismatch") {
      after.front().width = 1920;
      expected_result_time = 2000ms;
    } else if (test == "late_original_lost") {
      follow_up = after;
      follow_up.front().has_source_mode = false;
      after.erase(after.begin());
      expected_result_time = 2000ms;
    } else {
      expected = "active-remap";
      expected_path = monitor;
      expected_result_time = 150ms;
      if (test == "late_original_pending" || test == "late_original_settles" ||
          test == "late_original_no_mode") {
        expected_result_time = 200ms;
      }
      if (test == "late_original_settles" || test == "late_original_no_mode") {
        follow_up = after;
        follow_up.front().width = 1920;
        follow_up.front().has_source_mode = test != "late_original_no_mode";
      }
    }
  } else if (test == "early_exact" || test == "early_remap" || test == "early_user" ||
             test == "early_missing_enum" || test == "early_returns" ||
             test == "early_still_inactive" || test == "early_missing_enum_inactive") {
    const bool inactive = test.ends_with("_inactive");
    if (test.starts_with("early_missing_enum")) {
      enumeration_failure_at = 100ms;
    }

    // Only the inactive alternate source has a readable GDI name at 100 ms.
    Target original = test == "early_exact" || inactive ? before.front() : after.front();
    original.active = !inactive;
    original.target_name_needs_user = test == "early_user";
    activation = {original, original};
    activation.front().has_source_name = false;
    activation.back().active = false;
    ++activation.back().source_id;

    follow_up = after = {{idd, added.TargetId, L"new-interface", "new-device", true}};
    if (inactive) {
      expected = "new-device";
      expected_path = L"new-interface";
      expected_result_time = 150ms;
    } else if (test == "early_returns") {
      after.push_back(original);
      expected = original.device_id;
      expected_result_time = 200ms;
    } else {
      expected_result_time = 2000ms;
    }
  } else if (test == "ccd_late_service" || test == "ccd_late_pending" || test == "ccd_late_user" ||
             test == "ccd_late_never" || test == "ccd_late_inactive" || test == "ccd_late_exact" ||
             test == "ccd_late_lost") {
    service_session = test == "ccd_late_service" || test == "ccd_late_pending";
    Target panel = peer.front();
    panel.sudo = false;
    panel.device_id = "panel";
    before.push_back(panel);

    Target original = after.front();
    original.path.clear();
    Target replacement {idd, added.TargetId, L"replacement-interface", "replacement", true};
    replacement.has_source_name = false;
    activation = {original, replacement, panel};
    if (test == "ccd_late_pending") {
      follow_up = activation;
      activation[1].path.clear();
    }

    after = activation;
    after.front().path = monitor;
    after.front().target_name_needs_user = test == "ccd_late_user";
    after.front().source_name_ready_at = test == "ccd_late_pending" ? 250ms : 200ms;
    after[1] = {render, remapped_target + 1, L"replacement-interface", "replacement", true};
    if (test == "ccd_late_inactive") {
      after.front().active = false;
      expected = "replacement";
      expected_path = L"replacement-interface";
      expected_result_time = 150ms;
    } else if (test == "ccd_late_never") {
      after.front().has_source_name = false;
      expected_result_time = 2000ms;
    } else if (test == "ccd_late_lost") {
      enumeration_failure_at = 150ms;
      follow_up = after;
      after.erase(after.begin());
      expected_result_time = 2000ms;
    } else {
      if (test == "ccd_late_exact") {
        after.front().adapter = idd;
        after.front().id = added.TargetId;
      }
      expected = "active-remap";
      expected_path = monitor;
      expected_result_time = after.front().source_name_ready_at;
    }
  } else if (test == "reordered_inactive" || test == "other_listed_source" ||
             test == "alternate_remap" || test == "active_source_cannot_switch") {
    before.front().target_name_needs_user = true;
    before.front().source_id = 0;
    before.push_back(before.front());
    before.back().source_id = 1;
    impersonated_initial = before;
    std::reverse(impersonated_initial.begin(), impersonated_initial.end());
    for (auto &candidate : impersonated_initial) {
      candidate.target_name_needs_user = false;
    }
    if (test == "other_listed_source" || test == "active_source_cannot_switch") {
      impersonated_initial.front().active = true;
    }
    if (test == "active_source_cannot_switch") {
      before.front().active = true;
      expected_result_time = 0ms;
    } else {
      if (test == "alternate_remap") {
        expected = "active-remap";
      } else {
        after = {{idd, added.TargetId, monitor, "active-exact", true}};
        after.front().source_id = 1;
        expected = "active-exact";
        expected_path = monitor;
      }
      expected_result_time = 100ms;
    }
  } else if (test == "inactive_meta_blank" || test == "inactive_meta_failed" ||
             test == "filtered_inactive_reproof" || test == "inactive_meta_removed" ||
             test == "inactive_meta_other_interface" || test == "inactive_meta_no_reproof") {
    user_available = false;
    intermediate = before;
    if (test == "inactive_meta_failed") {
      intermediate.front().target_name_fails = true;
    } else {
      intermediate.front().path.clear();
    }
    activation = before;
    after = {{idd, added.TargetId, L"active-interface", "active-exact", true}};
    if (test == "inactive_meta_removed") {
      activation = peer;
    } else if (test == "inactive_meta_other_interface") {
      activation.front().path = L"other-inactive-interface";
    } else if (test == "inactive_meta_no_reproof") {
      activation = after;
    } else {
      activation.front().has_source_name = test != "filtered_inactive_reproof";
      expected = "active-exact";
      expected_path = L"active-interface";
      expected_result_time = 150ms;
    }
  } else if (test == "active_path_removed" || test == "no_mode_service" ||
             test == "late_edid_service" || test == "mode_settles") {
    service_session = test.ends_with("_service");
    intermediate = {{idd, added.TargetId, monitor, "original-active", true, 1920}};
    intermediate.front().has_source_mode = test != "no_mode_service" && test != "mode_settles";
    intermediate.front().sudo = test != "late_edid_service";
    after = {{idd, added.TargetId, L"unrelated-interface", "unrelated", true}};
    if (test == "mode_settles") {
      after = {{idd, added.TargetId, monitor, "original-active", true}};
      expected = "original-active";
      expected_path = monitor;
    }
  } else if (test == "missing_user") {
    service_session = true;
    user_available = false;
  } else if (test == "ambiguous") {
    after.push_back({render, remapped_target + 1, monitor, "second-id", true, 1920});
  } else if (test == "unrelated_path") {
    after.front().path = L"monitor-instance-2";
  } else if (test == "missing_anchor") {
    before = {{render, added.TargetId, monitor, "same-target-other-adapter", false}};
    after.push_back({render, added.TargetId, monitor, "same-target-other-adapter", true});
  } else if (test == "wrong_resolution") {
    after.front().width = 1920;
  } else if (test == "physical") {
    after.front().sudo = false;
  } else {
    return 2;
  }

  const auto result = test == "service_reuse" || test == "partial_reuse" || test == "user_active_reuse" ?
    wait_for_exact_active_device_id(expected, 2560, 1440, {}) :
    wait_for_added_display_identity(added, 2560, 1440, {});
  const auto actual = result ? result->device_id : std::string {};
  if ((test == "user_active_creation" || test == "user_active_reuse") && impersonation_count != 1) {
    std::cerr << "Expected one user enumeration, got " << impersonation_count
              << " after " << elapsed.count() << " ms.\n";
    return 1;
  }
  if (actual != expected || size_races_observed != expected_size_races ||
      (result && (result->display_name != L"Display" || result->monitor_device_path != expected_path)) ||
      ((test == "ambiguous" || test == "mode_settles") && elapsed != 100ms) ||
      (expected_result_time && elapsed != *expected_result_time)) {
    std::cerr << "Expected '" << expected << "', got '" << actual << "'. "
              << "Buffer races observed: " << size_races_observed << ", expected " << expected_size_races
              << ". Elapsed " << elapsed.count() << " ms.\n" << logs.str();
    return 1;
  }
  if (result) {
    const auto resolved_at = elapsed;
    if (test == "service_user_lost") {
      user_available = false;
    }
    if (test == "partial_persistence") {
      after.front().target_name_needs_user = true;
    }
    const bool persisted = confirm_virtual_display_persistence({result->display_name, result->device_id}, 2560, 1440);
    const bool expected_persistence = test != "service_vanished" && test != "service_user_lost" &&
      test != "partial_vanishes";
    const auto check_delay = test == "service_user_lost" ? 0ms : 125ms;
    if (persisted != expected_persistence || elapsed != resolved_at + check_delay ||
        (test == "exact" && impersonation_count != 0)) {
      std::cerr << "Unexpected persistence outcome or check time.\n" << logs.str();
      return 1;
    }
  }
}
"""


class SudoVdaDisplayIdentity(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        source = (ROOT / "src/platform/windows/virtual_display_sudovda.cpp").read_text()
        functions = [block(source, name) for name in (
            "luid_equal",
            "equals_ci(const std::string",
            "normalize_display_name",
            "is_virtual_display_device",
        )]
        if "struct added_monitor_source_t" in source:
            functions.append(block(source, "added_monitor_source_t"))
        functions.append(block(source, "added_monitor_path_t"))
        functions.append(block(source, "added_monitor_query_t"))
        if "read_monitor_target_name(const LUID" in source:
            functions.append(block(source, "read_monitor_target_name"))
        source_check = ("shares_added_monitor_source" if "bool shares_added_monitor_source(" in source
                        else "same_added_monitor_source")
        functions.append(block(source, source_check))
        functions.append("template<class Read>\n" + block(source, "read_display_state_as_user"))
        functions.extend(block(source, name) for name in (
            "query_added_monitor_path_inner",
            "query_added_monitor_path",
        ))
        enumeration = block(source, "enumerate_creation_devices")
        if "enumerate_creation_devices(Matches matches)" in source:
            enumeration = "template<class Matches>\n" + enumeration
        functions.append(enumeration)
        functions.append(block(source, "exact_virtual_display_identity_t"))
        functions.extend(block(source, name).replace("std::chrono::steady_clock::now()", "clock_now()")
                         for name in ("wait_for_exact_active_device_id", "wait_for_added_display_identity"))
        functions.append(next(line for line in source.splitlines()
                              if "constexpr auto VIRTUAL_DISPLAY_STABILITY_RECHECK_DELAY =" in line))
        functions.extend(block(source, name) for name in (
            "is_virtual_display_present",
            "confirm_virtual_display_persistence",
        ))
        temporary = tempfile.TemporaryDirectory(prefix="sudovda-display-identity-")
        cls.addClassCleanup(temporary.cleanup)
        cpp = pathlib.Path(temporary.name) / "test.cpp"
        cls.binary = cpp.with_suffix(".exe")
        cpp.write_text(FAKES + "\n".join(functions) + CASES)
        subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror",
                        str(cpp), "-o", str(cls.binary)], check=True)

    def check_case(self, name):
        result = subprocess.run([str(self.binary), name], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_remapped_display(self):
        self.check_case("remapped")

    def test_remapped_display_as_system(self):
        self.check_case("service")

    def test_exact_active_target(self):
        self.check_case("exact")

    def test_compat_sizes(self):
        self.check_case("compat_sizes")

    def test_compat_query(self):
        self.check_case("compat_query")

    def test_compat_query_rejects_foreign_adapter(self):
        self.check_case("compat_foreign")

    def test_changed_path_exact_target(self):
        self.check_case("changed_path")

    def test_remap_survives_empty_snapshot(self):
        self.check_case("empty_snapshot")

    def test_same_number_after_removal_alone_does_not_rebind(self):
        self.check_case("reused_number")

    def test_activated_path_cannot_be_rebound(self):
        self.check_case("active_path_removed")

    def test_no_mode_service(self):
        self.check_case("no_mode_service")

    def test_late_edid_service(self):
        self.check_case("late_edid_service")

    def test_mode_settles(self):
        self.check_case("mode_settles")

    def test_inactive_filtered(self):
        self.check_case("inactive_filtered")

    def test_service_filtered(self):
        self.check_case("service_filtered")

    def test_active_resize(self):
        self.check_case("active_resize")

    def test_compat_sizes_resize(self):
        self.check_case("compat_sizes_resize")

    def test_compat_query_resize(self):
        self.check_case("compat_query_resize")

    def test_resize_exhausted(self):
        self.check_case("resize_exhausted")

    def test_remap_after_reuse(self):
        self.check_case("remap_after_reuse")

    def test_interread_moved(self):
        self.check_case("interread_moved")

    def test_temporary_deny(self):
        self.check_case("temporary_deny")

    def test_gap_missing_enum_service(self):
        self.check_case("gap_missing_enum_service")

    def test_gap_missing_enum_no_return(self):
        self.check_case("gap_missing_enum_no_return")

    def test_gap_inactive_original(self):
        self.check_case("gap_inactive_original")

    def test_visible_inactive_original(self):
        self.check_case("visible_inactive_original")

    def test_user_active_creation(self):
        self.check_case("user_active_creation")

    def test_user_active_reuse(self):
        self.check_case("user_active_reuse")

    def test_user_active_refresh(self):
        self.check_case("user_active_refresh")

    def test_inactive_without_user(self):
        self.check_case("inactive_without_user")

    def test_metadata_late_blank(self):
        self.check_case("metadata_late_blank")

    def test_metadata_late_failed(self):
        self.check_case("metadata_late_failed")

    def test_metadata_late_switch(self):
        self.check_case("metadata_late_switch")

    def test_metadata_late_missing_enum(self):
        self.check_case("metadata_late_missing_enum")

    def test_metadata_last_poll(self):
        self.check_case("metadata_last_poll")

    def test_unknown_topology_no_enum(self):
        self.check_case("unknown_topology_no_enum")

    def test_unknown_topology_inactive(self):
        self.check_case("unknown_topology_inactive")

    def test_delayed_name(self):
        self.check_case("delayed_name")

    def test_metadata_failure(self):
        self.check_case("metadata_failure")

    def test_service_name_late(self):
        self.check_case("service_name_late")

    def test_new_source(self):
        self.check_case("new_source")

    def test_changed_adapter(self):
        self.check_case("changed_adapter")

    def test_late_removed(self):
        self.check_case("late_removed")

    def test_metadata_still_pending(self):
        self.check_case("metadata_still_pending")

    def test_pending_before_remap(self):
        self.check_case("pending_before_remap")

    def test_first_unnamed_removal(self):
        self.check_case("first_unnamed_removal")

    def test_first_unnamed_removal_service(self):
        self.check_case("first_unnamed_removal_service")

    def test_first_unnamed_continuous(self):
        self.check_case("first_unnamed_continuous")

    def test_first_unnamed_new_source(self):
        self.check_case("first_unnamed_new_source")

    def test_first_absent(self):
        self.check_case("first_absent")

    def test_denied_with_panel(self):
        self.check_case("denied_with_panel")

    def test_denied_at_activation(self):
        self.check_case("denied_at_activation")

    def test_denied_source_changed(self):
        self.check_case("denied_source_changed")

    def test_denied_missing_user(self):
        self.check_case("denied_missing_user")

    def test_inactive_meta_blank(self):
        self.check_case("inactive_meta_blank")

    def test_inactive_meta_failed(self):
        self.check_case("inactive_meta_failed")

    def test_filtered_inactive_reproof(self):
        self.check_case("filtered_inactive_reproof")

    def test_inactive_meta_removed(self):
        self.check_case("inactive_meta_removed")

    def test_inactive_meta_other_interface(self):
        self.check_case("inactive_meta_other_interface")

    def test_inactive_meta_no_reproof(self):
        self.check_case("inactive_meta_no_reproof")

    def test_both_denied(self):
        self.check_case("both_denied")

    def test_partial_panel(self):
        self.check_case("partial_panel")

    def test_partial_persistence(self):
        self.check_case("partial_persistence")

    def test_partial_reuse(self):
        self.check_case("partial_reuse")

    def test_partial_missing_user(self):
        self.check_case("partial_missing_user")

    def test_partial_vanishes(self):
        self.check_case("partial_vanishes")

    def test_partial_ambiguous(self):
        self.check_case("partial_ambiguous")

    def test_reordered_inactive(self):
        self.check_case("reordered_inactive")

    def test_other_listed_source(self):
        self.check_case("other_listed_source")

    def test_alternate_remap(self):
        self.check_case("alternate_remap")

    def test_active_source_cannot_switch(self):
        self.check_case("active_source_cannot_switch")

    def test_filtered_original(self):
        self.check_case("filtered_original")

    def test_filtered_service(self):
        self.check_case("filtered_service")

    def test_filtered_pending(self):
        self.check_case("filtered_pending")

    def test_filtered_never(self):
        self.check_case("filtered_never")

    def test_filtered_user_view(self):
        self.check_case("filtered_user_view")

    def test_filtered_interread(self):
        self.check_case("filtered_interread")

    def test_filtered_inactive_original(self):
        self.check_case("filtered_inactive_original")

    def test_denied_original(self):
        self.check_case("denied_original")

    def test_denied_original_pending(self):
        self.check_case("denied_original_pending")

    def test_denied_original_never(self):
        self.check_case("denied_original_never")

    def test_denied_unrelated_panel(self):
        self.check_case("denied_unrelated_panel")

    def test_denied_unrelated_no_user(self):
        self.check_case("denied_unrelated_no_user")

    def test_late_original_service(self):
        self.check_case("late_original_service")

    def test_late_original_pending(self):
        self.check_case("late_original_pending")

    def test_late_original_settles(self):
        self.check_case("late_original_settles")

    def test_late_original_mismatch(self):
        self.check_case("late_original_mismatch")

    def test_late_original_no_mode(self):
        self.check_case("late_original_no_mode")

    def test_late_original_lost(self):
        self.check_case("late_original_lost")

    def test_late_original_inactive(self):
        self.check_case("late_original_inactive")

    def test_early_exact(self):
        self.check_case("early_exact")

    def test_early_remap(self):
        self.check_case("early_remap")

    def test_early_user(self):
        self.check_case("early_user")

    def test_early_missing_enum(self):
        self.check_case("early_missing_enum")

    def test_early_returns(self):
        self.check_case("early_returns")

    def test_early_still_inactive(self):
        self.check_case("early_still_inactive")

    def test_early_missing_enum_inactive(self):
        self.check_case("early_missing_enum_inactive")

    def test_ccd_late_service(self):
        self.check_case("ccd_late_service")

    def test_ccd_late_pending(self):
        self.check_case("ccd_late_pending")

    def test_ccd_late_user(self):
        self.check_case("ccd_late_user")

    def test_ccd_late_never(self):
        self.check_case("ccd_late_never")

    def test_ccd_late_inactive(self):
        self.check_case("ccd_late_inactive")

    def test_ccd_late_exact(self):
        self.check_case("ccd_late_exact")

    def test_ccd_late_lost(self):
        self.check_case("ccd_late_lost")

    def test_service_without_a_user_fails_closed(self):
        self.check_case("missing_user")

    def test_service_user_lost_before_persistence(self):
        self.check_case("service_user_lost")

    def test_service_display_vanishes_before_recheck(self):
        self.check_case("service_vanished")

    def test_service_reuse(self):
        self.check_case("service_reuse")

    def test_ambiguous_monitor_path(self):
        self.check_case("ambiguous")

    def test_unrelated_remap_with_matching_target_bits(self):
        self.check_case("unrelated_path")

    def test_target_id_on_another_adapter_does_not_establish_identity(self):
        self.check_case("missing_anchor")

    def test_wrong_resolution(self):
        self.check_case("wrong_resolution")

    def test_non_sudovda_display(self):
        self.check_case("physical")


if __name__ == "__main__":
    unittest.main()
