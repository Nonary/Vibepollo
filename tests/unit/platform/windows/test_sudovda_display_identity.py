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
#include <vector>

using UINT = unsigned int;
using HANDLE = void *;
constexpr UINT ERROR_SUCCESS = 0, ERROR_ACCESS_DENIED = 5;
constexpr UINT QDC_ALL_PATHS = 1, QDC_ONLY_ACTIVE_PATHS = 2, QDC_DATABASE_CURRENT = 4;
constexpr UINT QDC_VIRTUAL_MODE_AWARE = 16, DISPLAYCONFIG_PATH_ACTIVE = 1;
constexpr UINT DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME = 1, DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME = 2;
constexpr UINT CCHDEVICENAME = 32;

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
struct DISPLAYCONFIG_SOURCE_DEVICE_NAME {
  DISPLAYCONFIG_DEVICE_INFO_HEADER header;
  wchar_t viewGdiDeviceName[CCHDEVICENAME];
};
struct DISPLAYCONFIG_TARGET_DEVICE_NAME {
  DISPLAYCONFIG_DEVICE_INFO_HEADER header;
  wchar_t monitorDevicePath[128], monitorFriendlyDeviceName[64];
};
void wcscpy_s(wchar_t *out, UINT, const wchar_t *in) { std::wcscpy(out, in); }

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
};
std::vector<Target> before, after;
using namespace std::chrono_literals;
std::chrono::milliseconds elapsed {};
auto clock_now() { return std::chrono::steady_clock::time_point {elapsed}; }
bool wait_for_monitor_stop(std::stop_token stop, std::chrono::milliseconds interval) {
  elapsed += interval;
  return stop.stop_requested();
}
const auto &targets() { return elapsed < 100ms ? before : after; }

bool service_session = false, impersonating = false;
std::ostringstream logs;
#define BOOST_LOG(level) logs

bool query_allowed() { return !service_session || impersonating; }
std::vector<DISPLAYCONFIG_PATH_INFO> ccd_paths(UINT flags) {
  std::vector<DISPLAYCONFIG_PATH_INFO> paths;
  if ((flags & QDC_DATABASE_CURRENT) && !before.front().active) {
    return paths; // The saved topology has no entry for this new display.
  }
  for (const auto &target : targets()) {
    if ((flags & QDC_ALL_PATHS) || target.active) {
      paths.push_back({{target.adapter, target.id}, {target.adapter, target.id, true},
                       target.active ? DISPLAYCONFIG_PATH_ACTIVE : 0});
    }
  }
  return paths;
}
UINT GetDisplayConfigBufferSizes(UINT flags, UINT *paths, UINT *modes) {
  *paths = ccd_paths(flags).size();
  *modes = 1;
  return query_allowed() ? ERROR_SUCCESS : ERROR_ACCESS_DENIED;
}
UINT QueryDisplayConfig(UINT flags, UINT *count, DISPLAYCONFIG_PATH_INFO *paths,
                        UINT *, DISPLAYCONFIG_MODE_INFO *, void *) {
  if (!query_allowed()) {
    return ERROR_ACCESS_DENIED;
  }
  const auto snapshot = ccd_paths(flags);
  if (!snapshot.empty()) {
    std::copy(snapshot.begin(), snapshot.end(), paths);
  }
  *count = snapshot.size();
  return ERROR_SUCCESS;
}
UINT DisplayConfigGetDeviceInfo(DISPLAYCONFIG_DEVICE_INFO_HEADER *header) {
  for (const auto &target : targets()) {
    if (target.adapter != header->adapterId || target.id != header->id) {
      continue;
    }
    if (header->type == DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME) {
      auto *name = reinterpret_cast<DISPLAYCONFIG_TARGET_DEVICE_NAME *>(header);
      std::wcscpy(name->monitorDevicePath, target.path.c_str());
    } else {
      auto *name = reinterpret_cast<DISPLAYCONFIG_SOURCE_DEVICE_NAME *>(header);
      std::wcscpy(name->viewGdiDeviceName, L"Display");
    }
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
}
namespace platf {
  std::wstring from_utf8(const std::string &text) { return {text.begin(), text.end()}; }
  std::string to_utf8(const std::wstring &text) { return {text.begin(), text.end()}; }
  HANDLE retrieve_users_token(bool) { return &service_session; }
  template<class Action>
  bool impersonate_current_user(HANDLE, Action action) {
    impersonating = true;
    action();
    impersonating = false;
    return false;
  }
  namespace display_helper {
    struct Coordinator {
      static Coordinator instance() { return {}; }

      std::optional<std::vector<display_device::EnumeratedDevice>>
      enumerate_devices(display_device::DeviceEnumerationDetail) const {
        std::vector<display_device::EnumeratedDevice> devices;
        for (const auto &target : targets()) {
          display_device::EnumeratedDevice device {};
          device.m_device_id = target.device_id;
          device.m_monitor_device_path = to_utf8(target.path);
          if (target.sudo) {
            device.m_edid = display_device::EnumeratedDevice::Edid {"SMK"};
          }
          if (target.active) {
            device.m_display_name = "Display";
            device.m_info = display_device::EnumeratedDevice::Info {{target.width, 1440}};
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
  if (test == "remapped" || test == "service") {
    service_session = test == "service";
    after.insert(after.begin(), {render, 84, L"monitor-instance-2", "peer", true});
    expected = "active-remap";
  } else if (test == "exact") {
    before = {{idd, added.TargetId, monitor, "active-exact", true}};
    expected = "active-exact";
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

  const auto result = wait_for_added_display_identity(added, 2560, 1440, {});
  const auto actual = result ? result->device_id : std::string {};
  const auto expected_path = test == "exact" ? monitor : L"MONITOR-INSTANCE-1";
  if (actual != expected ||
      (result && (result->display_name != L"Display" || result->monitor_device_path != expected_path)) ||
      (test == "ambiguous" && elapsed != 100ms)) {
    std::cerr << "Expected '" << expected << "', got '" << actual << "'.\n" << logs.str();
    return 1;
  }
}
"""


class SudoVdaDisplayIdentity(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        source = (ROOT / "src/platform/windows/virtual_display_sudovda.cpp").read_text()
        legacy = (ROOT / "third-party/sudovda/sudovda.h").read_text()
        functions = [block(source, name) for name in (
            "luid_equal",
            "equals_ci(const std::string",
            "is_virtual_display_device",
            "exact_virtual_display_identity_t",
            "wait_for_added_display_identity",
        )]
        # Include the original queries when running these cases against the pinned source.
        if "query_added_monitor_path_inner(" in source:
            queries = [block(source, name) for name in ("query_added_monitor_path_inner", "query_added_monitor_path")]
        else:
            queries = [block(source, name) for name in (
                "luid_equals",
                "DisplayConfigIdentity",
                "query_display_config_identity_inner",
                "query_display_config_identity",
                "normalize_display_name",
            )] + [block(legacy, "GetAddedDisplayName")]
        functions.insert(3, "\n".join(queries))
        functions[-1] = functions[-1].replace("std::chrono::steady_clock::now()", "clock_now()")
        temporary = tempfile.TemporaryDirectory(prefix="sudovda-display-identity-")
        cls.addClassCleanup(temporary.cleanup)
        cpp = pathlib.Path(temporary.name) / "test.cpp"
        cls.binary = cpp.with_suffix(".exe")
        cpp.write_text(FAKES + "\n".join(functions) + CASES)
        subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-Wno-ignored-qualifiers",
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
