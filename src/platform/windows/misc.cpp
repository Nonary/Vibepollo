/**
 * @file src/platform/windows/misc.cpp
 * @brief Miscellaneous definitions for Windows.
 */
// standard includes
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <csignal>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

// lib includes
#include <boost/algorithm/string.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/program_options/parsers.hpp>

// prevent clang format from "optimizing" the header include order
// clang-format off
#include <dwmapi.h>
#include <dxgi1_6.h>
#include <iphlpapi.h>
#include <iterator>
#include <timeapi.h>
#include <UserEnv.h>
#include <WinSock2.h>
#include <Windows.h>
#include <WinUser.h>
#include <setupapi.h>
#include <wlanapi.h>
#include <WS2tcpip.h>
#include <WtsApi32.h>
#include <sddl.h>
#include <wrl/client.h>
// clang-format on

// Boost overrides NTDDI_VERSION, so we re-override it here
#undef NTDDI_VERSION
#define NTDDI_VERSION NTDDI_WIN10
#include <Shlwapi.h>

// lib includes
#include <libvirtualgamepad/client.h>

// local includes
#include "misc.h"
#include "src/screen_saver_state.h"
#include "src/platform/common_services.h"
#include "nvprefs/nvprefs_interface.h"
#include "src/boost_process_shim.h"
#include "src/config.h"
#include "src/display_helper_integration.h"
#include "src/entry_handler.h"
#include "src/globals.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/process.h"
#include "src/utility.h"
#include "udp_send_retry.h"
#include "utf_utils.h"
#include "vhf_mouse_receipt.h"
#include "src/input.h"

// UDP_SEND_MSG_SIZE was added in the Windows 10 20H1 SDK
#ifndef UDP_SEND_MSG_SIZE
  #define UDP_SEND_MSG_SIZE 2
#endif

// PROC_THREAD_ATTRIBUTE_JOB_LIST is currently missing from MinGW headers
#ifndef PROC_THREAD_ATTRIBUTE_JOB_LIST
  #define PROC_THREAD_ATTRIBUTE_JOB_LIST ProcThreadAttributeValue(13, FALSE, TRUE, FALSE)
#endif

#include <qos2.h>

#ifndef WLAN_API_MAKE_VERSION
  #define WLAN_API_MAKE_VERSION(_major, _minor) (((DWORD) (_minor)) << 16 | (_major))
#endif

#include <winternl.h>
extern "C" {
  NTSTATUS NTAPI NtSetTimerResolution(ULONG DesiredResolution, BOOLEAN SetResolution, PULONG CurrentResolution);
  NTSTATUS NTAPI RtlGetVersion(PRTL_OSVERSIONINFOW lpVersionInformation);
}

namespace {

  struct screen_saver_context_t {
    std::mutex mutex;
    platf::screen_saver_state_t state;
  };
  const auto screen_saver_context = std::make_shared<screen_saver_context_t>();

  using namespace std::literals;

  // Scheduling setup is process-wide. Keep it until the final streaming
  // owner leaves, and retain failed cleanup obligations for a later stop/cycle.
  std::mutex streaming_scheduling_mutex;
  std::size_t streaming_scheduling_users = 0;
  std::optional<ULONG> owned_nt_timer_resolution;
  bool owned_time_period = false;
  std::optional<DWORD> previous_priority_class;

  bool nt_set_timer_resolution_max(ULONG &requested_resolution) {
    ULONG maximum;
    ULONG minimum;
    if (ULONG current; !NT_SUCCESS(NtQueryTimerResolution(&minimum, &maximum, &current)) ||
                       !NT_SUCCESS(NtSetTimerResolution(maximum, TRUE, &current))) {
      return false;
    }
    requested_resolution = maximum;
    return true;
  }

  void acquire_streaming_scheduling() {
    const auto lock = std::lock_guard(streaming_scheduling_mutex);
    if (streaming_scheduling_users++ > 0) {
      return;
    }

    // Reuse an outstanding request if the preceding stream's release failed.
    if (!owned_nt_timer_resolution && !owned_time_period) {
      ULONG requested_resolution;
      if (nt_set_timer_resolution_max(requested_resolution)) {
        owned_nt_timer_resolution = requested_resolution;
        BOOST_LOG(info) << "Stream scheduling acquired native timer resolution request "sv << requested_resolution << " (100-ns units)"sv;
      } else {
        BOOST_LOG(error) << "NtSetTimerResolution() failed, falling back to timeBeginPeriod()";
        const auto result = timeBeginPeriod(1);
        owned_time_period = result == TIMERR_NOERROR;
        if (owned_time_period) {
          BOOST_LOG(info) << "Stream scheduling acquired WinMM 1 ms timer period"sv;
        } else {
          BOOST_LOG(warning) << "Unable to begin timer period: "sv << result;
        }
      }
    }

    // Only change priority when we can restore the class that we replaced.
    if (!previous_priority_class) {
      const auto priority = GetPriorityClass(GetCurrentProcess());
      if (!priority) {
        const auto winerr = GetLastError();
        BOOST_LOG(warning) << "Unable to get process priority class: "sv << winerr;
      } else if (priority != HIGH_PRIORITY_CLASS) {
        if (SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS)) {
          previous_priority_class = priority;
          BOOST_LOG(info) << "Stream scheduling raised process priority from "sv << priority << " to HIGH_PRIORITY_CLASS"sv;
        } else {
          const auto winerr = GetLastError();
          BOOST_LOG(warning) << "Unable to raise process priority class: "sv << winerr;
        }
      } else {
        BOOST_LOG(info) << "Stream scheduling kept the preexisting HIGH_PRIORITY_CLASS unchanged"sv;
      }
    }
  }

  void release_streaming_scheduling() {
    const auto lock = std::lock_guard(streaming_scheduling_mutex);
    if (streaming_scheduling_users > 0 && --streaming_scheduling_users > 0) {
      return;
    }

    // Preserve a later external priority change. On failure, keep the original
    // snapshot so another stop or streaming cycle can retry restoration.
    if (previous_priority_class) {
      const auto priority = GetPriorityClass(GetCurrentProcess());
      if (!priority) {
        const auto winerr = GetLastError();
        BOOST_LOG(warning) << "Unable to get process priority class for restoration: "sv << winerr;
      } else if (priority != HIGH_PRIORITY_CLASS) {
        previous_priority_class.reset();
        BOOST_LOG(info) << "Stream scheduling preserved externally changed process priority class "sv << priority;
      } else if (SetPriorityClass(GetCurrentProcess(), *previous_priority_class)) {
        const auto restored_priority = *previous_priority_class;
        previous_priority_class.reset();
        BOOST_LOG(info) << "Stream scheduling restored process priority class "sv << restored_priority;
      } else {
        const auto winerr = GetLastError();
        BOOST_LOG(warning) << "Unable to restore process priority class: "sv << winerr;
      }
    }

    // Release the exact request we acquired, never request a new resolution on
    // teardown or end a WinMM period that did not successfully begin.
    if (owned_nt_timer_resolution) {
      ULONG current;
      const auto released_resolution = *owned_nt_timer_resolution;
      const auto status = NtSetTimerResolution(*owned_nt_timer_resolution, FALSE, &current);
      if (NT_SUCCESS(status)) {
        owned_nt_timer_resolution.reset();
        BOOST_LOG(info) << "Stream scheduling released native timer resolution request "sv << released_resolution;
      } else {
        BOOST_LOG(error) << "Unable to release native timer resolution: "sv << status;
      }
    }
    if (owned_time_period) {
      const auto result = timeEndPeriod(1);
      if (result == TIMERR_NOERROR) {
        owned_time_period = false;
        BOOST_LOG(info) << "Stream scheduling released WinMM 1 ms timer period"sv;
      } else {
        BOOST_LOG(warning) << "Unable to end timer period: "sv << result;
      }
    }
  }

}  // namespace

namespace bp = boost_process_shim;

static std::string ensureCrLf(const std::string &utf8Str);
static int setClipboardData(const std::wstring &utf16Str);

using namespace std::literals;

namespace platf {
  using adapteraddrs_t = util::c_ptr<IP_ADAPTER_ADDRESSES>;

  std::mutex mouse_keys_mutex;
  std::size_t mouse_keys_streaming_users = 0;
  bool enabled_mouse_keys = false;
  // Mouse Keys was left on after a stream because turning it off would have
  // hidden the cursor (see restore_mouse_keys_locked).
  bool mouse_keys_restore_deferred = false;
  bool mouse_keys_restore_poll_scheduled = false;
  MOUSEKEYS previous_mouse_keys_state;

  namespace {
    bool mouse_keys_reenable_pending = false;
    void reenable_mouse_keys_if_needed_locked();
  }

  HANDLE qos_handle = nullptr;

  decltype(QOSCreateHandle) *fn_QOSCreateHandle = nullptr;
  decltype(QOSAddSocketToFlow) *fn_QOSAddSocketToFlow = nullptr;
  decltype(QOSRemoveSocketFromFlow) *fn_QOSRemoveSocketFromFlow = nullptr;

  HANDLE wlan_handle = nullptr;

  decltype(WlanOpenHandle) *fn_WlanOpenHandle = nullptr;
  decltype(WlanCloseHandle) *fn_WlanCloseHandle = nullptr;
  decltype(WlanFreeMemory) *fn_WlanFreeMemory = nullptr;
  decltype(WlanEnumInterfaces) *fn_WlanEnumInterfaces = nullptr;
  decltype(WlanSetInterface) *fn_WlanSetInterface = nullptr;

  namespace {
    bool update_screen_saver_state(UINT action, UINT value, PVOID state, DWORD &winerr) {
      BOOL success = FALSE;
      auto invoke = [&]() {
        SetLastError(ERROR_SUCCESS);
        success = SystemParametersInfoW(action, value, state, 0);
        winerr = success ? ERROR_SUCCESS : GetLastError();
      };

      if (!is_running_as_system()) {
        invoke();
        return success != FALSE;
      }

      HANDLE user_token = retrieve_users_token(false);
      if (!user_token) {
        winerr = GetLastError();
        return false;
      }
      auto close_token = util::fail_guard([user_token]() {
        CloseHandle(user_token);
      });

      const auto impersonation_error = impersonate_current_user(user_token, invoke);
      if (impersonation_error) {
        winerr = static_cast<DWORD>(impersonation_error.value());
        return false;
      }

      return success != FALSE;
    }
  }  // namespace

  void cache_screen_saver_state() {
    const auto context = screen_saver_context;
    auto lock = std::lock_guard(context->mutex);
    context->state.begin([]() -> std::optional<bool> {
      BOOL active = FALSE;
      DWORD winerr = ERROR_SUCCESS;
      if (!update_screen_saver_state(SPI_GETSCREENSAVEACTIVE, 0, &active, winerr)) {
        BOOST_LOG(warning) << "Unable to cache the screen saver state before app launch: " << winerr;
        return std::nullopt;
      }
      BOOST_LOG(debug) << "Cached screen saver state before app launch: " << (active ? "enabled" : "disabled");
      return active != FALSE;
    });
  }

  static bool apply_screen_saver_state(bool previous_state) {
    DWORD winerr = ERROR_SUCCESS;
    if (!update_screen_saver_state(SPI_SETSCREENSAVEACTIVE, previous_state ? TRUE : FALSE, nullptr, winerr)) {
      BOOST_LOG(warning) << "Unable to restore the screen saver state after app/session teardown: " << winerr;
      return false;
    }
    BOOST_LOG(info) << "Restored screen saver state after app/session teardown: " << (previous_state ? "enabled" : "disabled");
    return true;
  }

  std::function<void()> deferred_screen_saver_restore() {
    const auto context = screen_saver_context;
    auto lock = std::lock_guard(context->mutex);
    const auto token = context->state.defer();
    auto release_on_failure = util::fail_guard([&] {
      context->state.finish(token, apply_screen_saver_state);
    });
    std::function<void()> completion = [weak_context = std::weak_ptr {context}, token] {
      // Pause commands may outlive normal host teardown. Do not dereference
      // destroyed globals; an in-flight completion retains its own context.
      if (const auto retained_context = weak_context.lock()) {
        auto state_lock = std::lock_guard(retained_context->mutex);
        retained_context->state.finish(token, apply_screen_saver_state);
      }
    };
    release_on_failure.disable();
    return completion;
  }

  void restore_screen_saver_state() {
    const auto context = screen_saver_context;
    auto lock = std::lock_guard(context->mutex);
    context->state.restore(apply_screen_saver_state);
  }

  std::filesystem::path appdata() {
    WCHAR sunshine_path[MAX_PATH];
    GetModuleFileNameW(nullptr, sunshine_path, _countof(sunshine_path));
    return std::filesystem::path {sunshine_path}.remove_filename() / L"config"sv;
  }

  std::string from_sockaddr(const sockaddr *const socket_address) {
    char data[INET6_ADDRSTRLEN] = {};

    auto family = socket_address->sa_family;
    if (family == AF_INET6) {
      inet_ntop(AF_INET6, &((sockaddr_in6 *) socket_address)->sin6_addr, data, INET6_ADDRSTRLEN);
    } else if (family == AF_INET) {
      inet_ntop(AF_INET, &((sockaddr_in *) socket_address)->sin_addr, data, INET_ADDRSTRLEN);
    }

    return std::string {data};
  }

  std::pair<std::uint16_t, std::string> from_sockaddr_ex(const sockaddr *const ip_addr) {
    char data[INET6_ADDRSTRLEN] = {};

    auto family = ip_addr->sa_family;
    std::uint16_t port = 0;
    if (family == AF_INET6) {
      inet_ntop(AF_INET6, &((sockaddr_in6 *) ip_addr)->sin6_addr, data, INET6_ADDRSTRLEN);
      port = ((sockaddr_in6 *) ip_addr)->sin6_port;
    } else if (family == AF_INET) {
      inet_ntop(AF_INET, &((sockaddr_in *) ip_addr)->sin_addr, data, INET_ADDRSTRLEN);
      port = ((sockaddr_in *) ip_addr)->sin_port;
    }

    return {port, std::string {data}};
  }

  adapteraddrs_t get_adapteraddrs() {
    adapteraddrs_t info {nullptr};
    ULONG size = 0;

    while (GetAdaptersAddresses(AF_UNSPEC, 0, nullptr, info.get(), &size) == ERROR_BUFFER_OVERFLOW) {
      info.reset((PIP_ADAPTER_ADDRESSES) malloc(size));
    }

    return info;
  }

  std::string get_mac_address(const std::string_view &address) {
    adapteraddrs_t info = get_adapteraddrs();
    for (auto adapter_pos = info.get(); adapter_pos != nullptr; adapter_pos = adapter_pos->Next) {
      for (auto addr_pos = adapter_pos->FirstUnicastAddress; addr_pos != nullptr; addr_pos = addr_pos->Next) {
        if (adapter_pos->PhysicalAddressLength != 0 && address == from_sockaddr(addr_pos->Address.lpSockaddr)) {
          std::stringstream mac_addr;
          mac_addr << std::hex;
          for (int i = 0; i < adapter_pos->PhysicalAddressLength; i++) {
            if (i > 0) {
              mac_addr << ':';
            }
            mac_addr << std::setw(2) << std::setfill('0') << (int) adapter_pos->PhysicalAddress[i];
          }
          return mac_addr.str();
        }
      }
    }
    BOOST_LOG(debug) << "Unable to find MAC address for "sv << address << ", is this a virtual network adapter?";
    return "00:00:00:00:00:00"s;
  }

  std::string get_local_ip_for_gateway() {
    PIP_ADAPTER_INFO pAdapterInfo;
    PIP_ADAPTER_INFO pAdapter = nullptr;
    DWORD dwRetVal = 0;
    ULONG ulOutBufLen = sizeof(IP_ADAPTER_INFO);

    pAdapterInfo = (IP_ADAPTER_INFO *) malloc(sizeof(IP_ADAPTER_INFO));
    if (pAdapterInfo == nullptr) {
      BOOST_LOG(warning) << "Error allocating memory needed to call GetAdaptersInfo";
      return "";
    }

    // Make an initial call to GetAdaptersInfo to get the necessary size into the ulOutBufLen variable
    if (GetAdaptersInfo(pAdapterInfo, &ulOutBufLen) == ERROR_BUFFER_OVERFLOW) {
      free(pAdapterInfo);
      pAdapterInfo = (IP_ADAPTER_INFO *) malloc(ulOutBufLen);
      if (pAdapterInfo == nullptr) {
        BOOST_LOG(warning) << "Error allocating memory needed to call GetAdaptersInfo";
        return "";
      }
    }

    if ((dwRetVal = GetAdaptersInfo(pAdapterInfo, &ulOutBufLen)) != NO_ERROR) {
      if (pAdapterInfo) {
        free(pAdapterInfo);
      }
      BOOST_LOG(warning) << "GetAdaptersInfo failed with error: " + std::to_string(dwRetVal);
      return "";
    }

    pAdapter = pAdapterInfo;
    std::string local_ip;

    // Iterate through the list of adapters
    while (pAdapter) {
      IP_ADDR_STRING *pGateway = &pAdapter->GatewayList;
      if (pGateway && pGateway->IpAddress.String[0] != '\0') {
        // This adapter has a default gateway, use its IP address
        local_ip = pAdapter->IpAddressList.IpAddress.String;
        break;
      }
      pAdapter = pAdapter->Next;
    }

    if (pAdapterInfo) {
      free(pAdapterInfo);
    }

    if (local_ip.empty()) {
      BOOST_LOG(warning) << "No associated IP address found for the default gateway";
    }

    return local_ip;
  }

  bool is_virtual_gamepad_driver_available() {
    // Opening the control interface is the only honest test: the driver package
    // can be staged while the source device is not started, and a stream would
    // fail in exactly that case.
    lvg::client probe;
    if (probe.connect() != ERROR_SUCCESS) {
      return false;
    }
    return probe.available_profiles() != 0;
  }

  bool is_vigem_installed(std::string *version_out) {
    // Check for ViGEmBus.sys presence in System32\\drivers
    WCHAR sys_dir[MAX_PATH] = {0};
    UINT n = GetSystemDirectoryW(sys_dir, _countof(sys_dir));
    if (n == 0 || n >= _countof(sys_dir)) {
      return false;
    }
    std::filesystem::path driver_path = std::filesystem::path {sys_dir} / L"drivers" / L"ViGEmBus.sys";
    if (!std::filesystem::exists(driver_path)) {
      return false;
    }
    if (version_out) {
      // Best-effort: report file size as a pseudo-version hint to avoid extra link deps
      try {
        auto sz = std::filesystem::file_size(driver_path);
        *version_out = std::to_string(sz);
      } catch (...) {
        version_out->clear();
      }
    }
    return true;
  }

  namespace {
    constexpr wchar_t kVulkanImplicitLayersSubKey[] = L"SOFTWARE\\Khronos\\Vulkan\\ImplicitLayers";
    constexpr wchar_t kVulkanHdrLayerManifestName[] = L"VkLayer_sunshine_hdr.json";
    constexpr wchar_t kVulkanHdrLayerX86ManifestName[] = L"VkLayer_sunshine_hdr_x86.json";

    struct vulkan_hdr_layer_t {
      REGSAM view;
      const wchar_t *manifest_name;
      const wchar_t *library_name;
    };

    constexpr vulkan_hdr_layer_t kVulkanHdrLayers[] = {
      {KEY_WOW64_64KEY, kVulkanHdrLayerManifestName, L"VkLayer_sunshine_hdr.dll"},
      {KEY_WOW64_32KEY, kVulkanHdrLayerX86ManifestName, L"VkLayer_sunshine_hdr_x86.dll"},
    };

    std::filesystem::path vulkan_hdr_layer_manifest_path(const vulkan_hdr_layer_t &layer) {
      wchar_t module_path[MAX_PATH] = {};
      const DWORD length = GetModuleFileNameW(nullptr, module_path, _countof(module_path));
      if (length == 0 || length >= _countof(module_path)) {
        return {};
      }
      return std::filesystem::path {module_path}.parent_path() / L"drivers" / L"sunshine" / L"vulkan-layer" / layer.manifest_name;
    }

    bool vulkan_hdr_layer_payload_exists(const vulkan_hdr_layer_t &layer) {
      const auto manifest = vulkan_hdr_layer_manifest_path(layer);
      std::error_code ec;
      return !manifest.empty() && std::filesystem::is_regular_file(manifest, ec) &&
             std::filesystem::is_regular_file(manifest.parent_path() / layer.library_name, ec);
    }

    // Match only our two manifest leaves, including registrations at old install
    // paths. Other implicit layers share this key and must remain untouched.
    bool value_name_is_our_manifest(const std::wstring &value_name) {
      const auto leaf = std::filesystem::path {value_name}.filename().wstring();
      return _wcsicmp(leaf.c_str(), kVulkanHdrLayerManifestName) == 0 ||
             _wcsicmp(leaf.c_str(), kVulkanHdrLayerX86ManifestName) == 0;
    }

    bool unregister_vulkan_hdr_layer_view(REGSAM view) {
      HKEY key = nullptr;
      const LONG opened = RegOpenKeyExW(HKEY_LOCAL_MACHINE, kVulkanImplicitLayersSubKey, 0, KEY_QUERY_VALUE | view, &key);
      if (opened == ERROR_FILE_NOT_FOUND) {
        return true;
      }
      if (opened != ERROR_SUCCESS) {
        return false;
      }
      std::vector<std::wstring> to_delete;
      bool ok = true;
      for (DWORD index = 0;; ++index) {
        wchar_t value_name[32768];
        DWORD name_len = _countof(value_name);
        const LONG r = RegEnumValueW(key, index, value_name, &name_len, nullptr, nullptr, nullptr, nullptr);
        if (r == ERROR_NO_MORE_ITEMS) {
          break;
        }
        if (r != ERROR_SUCCESS) {
          ok = false;
          break;
        }
        std::wstring name {value_name, name_len};
        if (value_name_is_our_manifest(name)) {
          to_delete.push_back(std::move(name));
        }
      }
      RegCloseKey(key);
      if (to_delete.empty()) {
        return ok;
      }

      const LONG writable = RegOpenKeyExW(HKEY_LOCAL_MACHINE, kVulkanImplicitLayersSubKey, 0, KEY_SET_VALUE | view, &key);
      if (writable == ERROR_FILE_NOT_FOUND) {
        return ok;
      }
      if (writable != ERROR_SUCCESS) {
        return false;
      }
      for (const auto &name : to_delete) {
        const auto result = RegDeleteValueW(key, name.c_str());
        if (result != ERROR_SUCCESS && result != ERROR_FILE_NOT_FOUND) {
          ok = false;
        }
      }
      RegCloseKey(key);
      return ok;
    }

    bool vulkan_hdr_layer_view_registered(const vulkan_hdr_layer_t &layer) {
      if (!vulkan_hdr_layer_payload_exists(layer)) {
        return false;
      }
      HKEY key = nullptr;
      if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kVulkanImplicitLayersSubKey, 0, KEY_QUERY_VALUE | layer.view, &key) != ERROR_SUCCESS) {
        return false;
      }
      DWORD type = 0;
      DWORD value = 1;
      DWORD size = sizeof(value);
      const auto manifest = vulkan_hdr_layer_manifest_path(layer).wstring();
      const LONG r = RegQueryValueExW(key, manifest.c_str(), nullptr, &type, reinterpret_cast<BYTE *>(&value), &size);
      RegCloseKey(key);
      return r == ERROR_SUCCESS && type == REG_DWORD && size == sizeof(value) && value == 0;
    }

    bool register_vulkan_hdr_layer() {
      // Validate both architectures before removing a working old registration.
      for (const auto &layer : kVulkanHdrLayers) {
        if (!vulkan_hdr_layer_payload_exists(layer)) {
          BOOST_LOG(warning) << "Vulkan HDR layer payload missing; cannot register: "sv << vulkan_hdr_layer_manifest_path(layer).string();
          return false;
        }
      }
      bool ok = true;
      for (const auto &layer : kVulkanHdrLayers) {
        if (!unregister_vulkan_hdr_layer_view(layer.view)) {
          ok = false;
          continue;
        }
        HKEY key = nullptr;
        LONG r = RegCreateKeyExW(HKEY_LOCAL_MACHINE, kVulkanImplicitLayersSubKey, 0, nullptr, 0, KEY_SET_VALUE | layer.view, nullptr, &key, nullptr);
        if (r == ERROR_SUCCESS) {
          const auto manifest = vulkan_hdr_layer_manifest_path(layer).wstring();
          const DWORD enabled_value = 0;  // Vulkan loader: DWORD 0 enables the layer.
          r = RegSetValueExW(key, manifest.c_str(), 0, REG_DWORD, reinterpret_cast<const BYTE *>(&enabled_value), sizeof(enabled_value));
          RegCloseKey(key);
        }
        if (r != ERROR_SUCCESS) {
          BOOST_LOG(warning) << "Failed to register Vulkan HDR layer "sv << vulkan_hdr_layer_manifest_path(layer).string() << " [0x"sv << util::hex(r).to_string_view() << ']';
          ok = false;
        }
      }
      return ok;
    }
  }  // namespace

  bool is_vulkan_hdr_layer_registered() {
    return std::all_of(std::begin(kVulkanHdrLayers), std::end(kVulkanHdrLayers), vulkan_hdr_layer_view_registered);
  }

  bool set_vulkan_hdr_layer_enabled(bool enabled) {
    if (enabled) {
      return is_vulkan_hdr_layer_registered() || register_vulkan_hdr_layer();
    }
    // Partial installation is unhealthy, but can still contain one enabled
    // architecture. Always remove both views when the preference is disabled.
    const bool removed64 = unregister_vulkan_hdr_layer_view(KEY_WOW64_64KEY);
    const bool removed32 = unregister_vulkan_hdr_layer_view(KEY_WOW64_32KEY);
    return removed64 && removed32;
  }

  bool syncThreadDesktop() {
    struct desktop_binding_t {
      // GetThreadDesktop returns a borrowed handle; never close it. Keep the
      // opened handle alive while this thread uses it, then switch away before
      // releasing it (CloseDesktop rejects a handle still assigned to a thread).
      HDESK initial {GetThreadDesktop(GetCurrentThreadId())};
      HDESK owned {nullptr};

      ~desktop_binding_t() {
        if (owned && initial && SetThreadDesktop(initial)) {
          CloseDesktop(owned);
        }
      }
    };
    thread_local desktop_binding_t binding;

    auto hDesk = OpenInputDesktop(DF_ALLOWOTHERACCOUNTHOOK, FALSE, GENERIC_ALL);
    if (!hDesk) {
      auto err = GetLastError();
      BOOST_LOG(error) << "Failed to Open Input Desktop [0x"sv << util::hex(err).to_string_view() << ']';
      return false;
    }

    if (!SetThreadDesktop(hDesk)) {
      auto err = GetLastError();
      BOOST_LOG(error) << "Failed to sync desktop to thread [0x"sv << util::hex(err).to_string_view() << ']';
      CloseDesktop(hDesk);
      return false;
    }

    // Selecting the already-current desktop may keep its existing handle.
    // Release the redundant OpenInputDesktop handle instead of mistaking the
    // successful no-op for a new thread-owned binding.
    const auto assigned = GetThreadDesktop(GetCurrentThreadId());
    if (assigned && assigned != hDesk) {
      CloseDesktop(hDesk);
      return true;
    }

    const auto previous = binding.owned;
    binding.owned = hDesk;
    if (previous) {
      CloseDesktop(previous);
    }
    return true;
  }

  void print_status(const std::string_view &prefix, HRESULT status) {
    char err_string[1024];

    DWORD bytes = FormatMessage(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, status, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), err_string, sizeof(err_string), nullptr);

    BOOST_LOG(error) << prefix << ": "sv << std::string_view {err_string, bytes};
  }

  bool IsUserAdmin(HANDLE user_token) {
    WINBOOL ret;
    SID_IDENTIFIER_AUTHORITY NtAuthority = SECURITY_NT_AUTHORITY;
    PSID AdministratorsGroup;
    ret = AllocateAndInitializeSid(
      &NtAuthority,
      2,
      SECURITY_BUILTIN_DOMAIN_RID,
      DOMAIN_ALIAS_RID_ADMINS,
      0,
      0,
      0,
      0,
      0,
      0,
      &AdministratorsGroup
    );
    if (ret) {
      if (!CheckTokenMembership(user_token, AdministratorsGroup, &ret)) {
        ret = false;
        BOOST_LOG(error) << "Failed to verify token membership for administrative access: " << GetLastError();
      }
      FreeSid(AdministratorsGroup);
    } else {
      BOOST_LOG(error) << "Unable to allocate SID to check administrative access: " << GetLastError();
    }

    return ret;
  }

  /**
   * @brief Obtain the current sessions user's primary token with elevated privileges.
   * @return The user's token. If user has admin capability it will be elevated, otherwise it will be a limited token. On error, `nullptr`.
   */
  HANDLE retrieve_users_token(bool elevated) {
    DWORD consoleSessionId;
    HANDLE userToken;
    TOKEN_ELEVATION_TYPE elevationType;
    DWORD dwSize;

    // Get the session ID of the active console session
    consoleSessionId = WTSGetActiveConsoleSessionId();
    if (0xFFFFFFFF == consoleSessionId) {
      // If there is no active console session, log a warning and return null
      BOOST_LOG(warning) << "There isn't an active user session, therefore it is not possible to execute commands under the users profile.";
      return nullptr;
    }

    // Get the user token for the active console session
    if (!WTSQueryUserToken(consoleSessionId, &userToken)) {
      BOOST_LOG(debug) << "QueryUserToken failed, this would prevent commands from launching under the users profile.";
      return nullptr;
    }

    // We need to know if this is an elevated token or not.
    // Get the elevation type of the user token
    // Elevation - Default: User is not an admin, UAC enabled/disabled does not matter.
    // Elevation - Limited: User is an admin, has UAC enabled.
    // Elevation - Full:    User is an admin, has UAC disabled.
    if (!GetTokenInformation(userToken, TokenElevationType, &elevationType, sizeof(TOKEN_ELEVATION_TYPE), &dwSize)) {
      BOOST_LOG(debug) << "Retrieving token information failed: " << GetLastError();
      CloseHandle(userToken);
      return nullptr;
    }

    // User is currently not an administrator
    // The documentation for this scenario is conflicting, so we'll double check to see if user is actually an admin.
    if (elevated && (elevationType == TokenElevationTypeDefault && !IsUserAdmin(userToken))) {
      // We don't have to strip the token or do anything here, but let's give the user a warning so they're aware what is happening.
      BOOST_LOG(warning) << "This command requires elevation and the current user account logged in does not have administrator rights. "
                         << "For security reasons Sunshine will retain the same access level as the current user and will not elevate it.";
    }

    // User has a limited token, this means they have UAC enabled and is an Administrator
    if (elevated && elevationType == TokenElevationTypeLimited) {
      TOKEN_LINKED_TOKEN linkedToken;
      // Retrieve the administrator token that is linked to the limited token
      if (!GetTokenInformation(userToken, TokenLinkedToken, reinterpret_cast<void *>(&linkedToken), sizeof(TOKEN_LINKED_TOKEN), &dwSize)) {
        // If the retrieval failed, log an error message and return null
        BOOST_LOG(error) << "Retrieving linked token information failed: " << GetLastError();
        CloseHandle(userToken);

        // There is no scenario where this should be hit, except for an actual error.
        return nullptr;
      }

      // Since we need the elevated token, we'll replace it with their administrative token.
      CloseHandle(userToken);
      userToken = linkedToken.LinkedToken;
    }

    // We don't need to do anything for TokenElevationTypeFull users here, because they're already elevated.
    return userToken;
  }

  bool merge_user_environment_block(bp::environment &env, HANDLE shell_token) {
    // Get the target user's environment block
    PVOID env_block;
    if (!CreateEnvironmentBlock(&env_block, shell_token, FALSE)) {
      return false;
    }

    // Parse the environment block and populate env
    for (auto c = (PWCHAR) env_block; *c != UNICODE_NULL; c += wcslen(c) + 1) {
      // Environment variable entries end with a null-terminator, so std::wstring() will get an entire entry.
      std::string env_tuple = utf_utils::to_utf8(std::wstring {c});
      std::string env_name = env_tuple.substr(0, env_tuple.find('='));
      std::string env_val = env_tuple.substr(env_tuple.find('=') + 1);

      // Perform a case-insensitive search to see if this variable name already exists
      if (auto itr = std::find_if(env.begin(), env.end(), [&](const auto &e) {
            return boost::iequals(e.get_name(), env_name);
          });
          itr != env.end()) {
        // Use this existing name if it is already present to ensure we merge properly
        env_name = itr->get_name();
      }

      // For the PATH variable, we will merge the values together
      if (boost::iequals(env_name, "PATH")) {
        env[env_name] = env_val + ";" + env[env_name].to_string();
      } else {
        // Other variables will be superseded by those in the user's environment block
        env[env_name] = env_val;
      }
    }

    DestroyEnvironmentBlock(env_block);
    return true;
  }

  /**
   * @brief Check if the current process is running with system-level privileges.
   * @return `true` if the current process has system-level privileges, `false` otherwise.
   */
  bool is_running_as_system() {
    BOOL ret;
    PSID SystemSid;
    DWORD dwSize = SECURITY_MAX_SID_SIZE;

    // Allocate memory for the SID structure
    SystemSid = LocalAlloc(LMEM_FIXED, dwSize);
    if (SystemSid == nullptr) {
      BOOST_LOG(error) << "Failed to allocate memory for the SID structure: " << GetLastError();
      return false;
    }

    // Create a SID for the local system account
    ret = CreateWellKnownSid(WinLocalSystemSid, nullptr, SystemSid, &dwSize);
    if (ret) {
      // Check if the current process token contains this SID
      if (!CheckTokenMembership(nullptr, SystemSid, &ret)) {
        BOOST_LOG(error) << "Failed to check token membership: " << GetLastError();
        ret = false;
      }
    } else {
      BOOST_LOG(error) << "Failed to create a SID for the local system account. This may happen if the system is out of memory or if the SID buffer is too small: " << GetLastError();
    }

    // Free the memory allocated for the SID structure
    LocalFree(SystemSid);
    return ret;
  }

  bool has_active_console_session() {
    const DWORD session_id = WTSGetActiveConsoleSessionId();
    return session_id != 0xFFFFFFFF;
  }

  bool is_lock_screen_active() {
    HDESK hDesk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!hDesk) {
      return false;
    }

    bool locked = false;
    wchar_t name[256] {};
    DWORD needed = 0;
    if (GetUserObjectInformationW(hDesk, UOI_NAME, name, sizeof(name), &needed)) {
      // Winlogon desktop indicates lock/login screen; intentionally do not treat
      // other secure desktops (e.g. UAC prompts) as locked.
      locked = (_wcsicmp(name, L"Winlogon") == 0);
    }

    CloseDesktop(hDesk);
    return locked;
  }

  // Note: This does NOT append a null terminator
  void append_string_to_environment_block(wchar_t *env_block, int &offset, const std::wstring &wstr) {
    std::memcpy(&env_block[offset], wstr.data(), wstr.length() * sizeof(wchar_t));
    offset += wstr.length();
  }

  std::wstring create_environment_block(const bp::environment &env) {
    int size = 0;
    for (const auto &entry : env) {
      auto name = entry.get_name();
      auto value = entry.to_string();
      size += utf_utils::from_utf8(name).length() + 1 /* L'=' */ + utf_utils::from_utf8(value).length() + 1 /* L'\0' */;
    }

    size += 1 /* L'\0' */;

    std::vector<wchar_t> env_block(size);
    int offset = 0;
    for (const auto &entry : env) {
      auto name = entry.get_name();
      auto value = entry.to_string();

      // Construct the NAME=VAL\0 string
      append_string_to_environment_block(env_block.data(), offset, utf_utils::from_utf8(name));
      env_block[offset] = L'=';
      offset++;
      append_string_to_environment_block(env_block.data(), offset, utf_utils::from_utf8(value));
      env_block[offset] = L'\0';
      offset++;
    }

    // Append a final null terminator
    env_block[offset] = L'\0';
    offset++;

    return std::wstring(env_block.data(), offset);
  }

  LPPROC_THREAD_ATTRIBUTE_LIST allocate_proc_thread_attr_list(DWORD attribute_count) {
    SIZE_T size;
    InitializeProcThreadAttributeList(nullptr, attribute_count, 0, &size);

    auto list = (LPPROC_THREAD_ATTRIBUTE_LIST) HeapAlloc(GetProcessHeap(), 0, size);
    if (list == nullptr) {
      return nullptr;
    }

    if (!InitializeProcThreadAttributeList(list, attribute_count, 0, &size)) {
      HeapFree(GetProcessHeap(), 0, list);
      return nullptr;
    }

    return list;
  }

  void free_proc_thread_attr_list(LPPROC_THREAD_ATTRIBUTE_LIST list) {
    DeleteProcThreadAttributeList(list);
    HeapFree(GetProcessHeap(), 0, list);
  }

  /**
   * @brief Create a `bp::child` object from the results of launching a process.
   * @param process_launched A boolean indicating if the launch was successful.
   * @param cmd The command that was used to launch the process.
   * @param ec A reference to an `std::error_code` object that will store any error that occurred during the launch.
   * @param process_info A reference to a `PROCESS_INFORMATION` structure that contains information about the new process.
   * @return A `bp::child` object representing the new process, or an empty `bp::child` object if the launch failed.
   */
  bp::child create_boost_child_from_results(bool process_launched, const std::string &cmd, std::error_code &ec, PROCESS_INFORMATION &process_info) {
    // Always close the thread handle - we don't need it for waiting
    auto close_thread_handle = util::fail_guard([process_launched, &process_info]() {
      if (process_launched && process_info.hThread) {
        CloseHandle(process_info.hThread);
        process_info.hThread = nullptr;
      }
    });

    // Only close the process handle on failure - on success, v2::process takes ownership
    auto close_process_handle = util::fail_guard([process_launched, &process_info]() {
      if (process_launched && process_info.hProcess) {
        CloseHandle(process_info.hProcess);
        process_info.hProcess = nullptr;
      }
    });

    if (ec) {
      // If there was an error, return an empty bp::child object (fail_guard will close handles)
      return bp::child();
    }

    if (process_launched) {
      BOOST_LOG(info) << cmd << " running with PID "sv << process_info.dwProcessId;

      // SECURITY NOTE: We construct v2::process directly from the native process handle obtained
      // from CreateProcessAsUserW, rather than using OpenProcess(pid). This is important because:
      //
      // 1. The handle was obtained during process creation with the user's token, so it has exactly
      //    the access rights appropriate for that context - no more, no less.
      //
      // 2. Using OpenProcess(PROCESS_ALL_ACCESS, pid) from a SYSTEM context could potentially grant
      //    broader access rights than intended, and is susceptible to PID race conditions where we
      //    might open a different process if the original exited and PIDs were recycled.
      //
      // 3. This approach is also more reliable: OpenProcess() can fail if the process was created
      //    under a different user context via CreateProcessAsUserW, causing wait() to malfunction.
      //
      // v2::process takes ownership of the handle, so we must disable our cleanup guard.
      // The v2::process constructor is noexcept, so there's no risk of handle leakage.
      close_process_handle.disable();

      boost::process::v2::process proc(
        boost::asio::system_executor(),
        static_cast<boost::process::v2::pid_type>(process_info.dwProcessId),
        process_info.hProcess
      );
      return bp::child(std::move(proc));
    } else {
      auto winerror = GetLastError();
      BOOST_LOG(error) << "Failed to launch process: "sv << winerror;
      ec = std::make_error_code(std::errc::invalid_argument);
      // SECURITY: We must NOT attach to any process here. If CreateProcess failed, an attacker
      // could potentially manipulate ACLs to induce a failure, then race to create their own
      // process with the same PID. Attaching by PID would then give us a handle to the attacker's
      // process, potentially enabling privilege escalation. Return empty child instead.
      return bp::child();
    }
  }

  /**
   * @brief Impersonate the current user and invoke the callback function.
   * @param user_token A handle to the user's token that was obtained from the shell.
   * @param callback A function that will be executed while impersonating the user.
   * @return Object that will store any error that occurred during the impersonation
   */
  std::error_code impersonate_current_user(HANDLE user_token, std::function<void()> callback) {
    std::error_code ec;
    // Impersonate the user when launching the process. This will ensure that appropriate access
    // checks are done against the user token, not our SYSTEM token. It will also allow network
    // shares and mapped network drives to be used as launch targets, since those credentials
    // are stored per-user.
    if (!ImpersonateLoggedOnUser(user_token)) {
      auto winerror = GetLastError();
      // Log the failure of impersonating the user and its error code
      BOOST_LOG(error) << "Failed to impersonate user: "sv << winerror;
      ec = std::make_error_code(std::errc::permission_denied);
      return ec;
    }

    // Execute the callback function while impersonating the user
    callback();

    // End impersonation of the logged on user. If this fails (which is extremely unlikely),
    // we will be running with an unknown user token. The only safe thing to do in that case
    // is terminate ourselves.
    if (!RevertToSelf()) {
      auto winerror = GetLastError();
      // Log the failure of reverting to self and its error code
      BOOST_LOG(fatal) << "Failed to revert to self after impersonation: "sv << winerror;
      DebugBreak();
    }

    return ec;
  }

  /**
   * @brief Create a `STARTUPINFOEXW` structure for launching a process.
   * @param file A pointer to a `FILE` object that will be used as the standard output and error for the new process, or null if not needed.
   * @param job A job object handle to insert the new process into. This pointer must remain valid for the life of this startup info!
   * @param ec A reference to a `std::error_code` object that will store any error that occurred during the creation of the structure.
   * @return A structure that contains information about how to launch the new process.
   */
  STARTUPINFOEXW create_startup_info(FILE *file, HANDLE *job, std::error_code &ec) {
    // Initialize a zeroed-out STARTUPINFOEXW structure and set its size
    STARTUPINFOEXW startup_info = {};
    startup_info.StartupInfo.cb = sizeof(startup_info);

    // Allocate a process attribute list with space for 2 elements
    startup_info.lpAttributeList = allocate_proc_thread_attr_list(2);
    if (startup_info.lpAttributeList == nullptr) {
      // If the allocation failed, set ec to an appropriate error code and return the structure
      ec = std::make_error_code(std::errc::not_enough_memory);
      return startup_info;
    }

    if (file) {
      // If a file was provided, get its handle and use it as the standard output and error for the new process
      HANDLE log_file_handle = (HANDLE) _get_osfhandle(_fileno(file));

      // Populate std handles if the caller gave us a log file to use
      startup_info.StartupInfo.dwFlags |= STARTF_USESTDHANDLES;
      startup_info.StartupInfo.hStdInput = nullptr;
      startup_info.StartupInfo.hStdOutput = log_file_handle;
      startup_info.StartupInfo.hStdError = log_file_handle;

      // Allow the log file handle to be inherited by the child process (without inheriting all of
      // our inheritable handles, such as our own log file handle created by SunshineSvc).
      //
      // Note: The value we point to here must be valid for the lifetime of the attribute list,
      // so we need to point into the STARTUPINFO instead of our log_file_variable on the stack.
      UpdateProcThreadAttribute(startup_info.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &startup_info.StartupInfo.hStdOutput, sizeof(startup_info.StartupInfo.hStdOutput), nullptr, nullptr);
    }

    if (job) {
      // Atomically insert the new process into the specified job.
      //
      // Note: The value we point to here must be valid for the lifetime of the attribute list,
      // so we take a HANDLE* instead of just a HANDLE to use the caller's stack storage.
      UpdateProcThreadAttribute(startup_info.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, job, sizeof(*job), nullptr, nullptr);
    }

    return startup_info;
  }

  bool override_per_user_predefined_keys(HANDLE token) {
    HKEY user_classes_root = nullptr;
    if (token) {
      auto err = RegOpenUserClassesRoot(token, 0, GENERIC_ALL, &user_classes_root);
      if (err != ERROR_SUCCESS) {
        BOOST_LOG(error) << "Failed to open classes root for target user: "sv << err;
        return false;
      }
    }
    auto close_classes_root = util::fail_guard([user_classes_root]() {
      if (user_classes_root) {
        RegCloseKey(user_classes_root);
      }
    });

    HKEY user_key = nullptr;
    if (token) {
      impersonate_current_user(token, [&]() {
        // RegOpenCurrentUser() doesn't take a token. It assumes we're impersonating the desired user.
        auto err = RegOpenCurrentUser(GENERIC_ALL, &user_key);
        if (err != ERROR_SUCCESS) {
          BOOST_LOG(error) << "Failed to open user key for target user: "sv << err;
          user_key = nullptr;
        }
      });
      if (!user_key) {
        return false;
      }
    }
    auto close_user = util::fail_guard([user_key]() {
      if (user_key) {
        RegCloseKey(user_key);
      }
    });

    auto err = RegOverridePredefKey(HKEY_CLASSES_ROOT, user_classes_root);
    if (err != ERROR_SUCCESS) {
      BOOST_LOG(error) << "Failed to override HKEY_CLASSES_ROOT: "sv << err;
      return false;
    }

    err = RegOverridePredefKey(HKEY_CURRENT_USER, user_key);
    if (err != ERROR_SUCCESS) {
      BOOST_LOG(error) << "Failed to override HKEY_CURRENT_USER: "sv << err;
      RegOverridePredefKey(HKEY_CLASSES_ROOT, nullptr);
      return false;
    }

    return true;
  }

  /**
   * @brief Quote/escape an argument according to the Windows parsing convention.
   * @param argument The raw argument to process.
   * @return An argument string suitable for use by CreateProcess().
   */
  std::wstring escape_argument(const std::wstring &argument) {
    // If there are no characters requiring quoting/escaping, we're done
    if (argument.find_first_of(L" \t\n\v\"") == argument.npos) {
      return argument;
    }

    // The algorithm implemented here comes from a MSDN blog post:
    // https://web.archive.org/web/20120201194949/http://blogs.msdn.com/b/twistylittlepassagesallalike/archive/2011/04/23/everyone-quotes-arguments-the-wrong-way.aspx
    std::wstring escaped_arg;
    escaped_arg.push_back(L'"');
    for (auto it = argument.begin();; it++) {
      auto backslash_count = 0U;
      while (it != argument.end() && *it == L'\\') {
        it++;
        backslash_count++;
      }

      if (it == argument.end()) {
        escaped_arg.append(backslash_count * 2, L'\\');
        break;
      } else if (*it == L'"') {
        escaped_arg.append(backslash_count * 2 + 1, L'\\');
      } else {
        escaped_arg.append(backslash_count, L'\\');
      }

      escaped_arg.push_back(*it);
    }
    escaped_arg.push_back(L'"');
    return escaped_arg;
  }

  /**
   * @brief Escape an argument according to cmd's parsing convention.
   * @param argument An argument already escaped by `escape_argument()`.
   * @return An argument string suitable for use by cmd.exe.
   */
  std::wstring escape_argument_for_cmd(const std::wstring &argument) {
    // Start with the original string and modify from there
    std::wstring escaped_arg = argument;

    // Look for the next cmd metacharacter
    size_t match_pos = 0;
    while ((match_pos = escaped_arg.find_first_of(L"()%!^\"<>&|", match_pos)) != std::wstring::npos) {
      // Insert an escape character and skip past the match
      escaped_arg.insert(match_pos, 1, L'^');
      match_pos += 2;
    }

    return escaped_arg;
  }

  /**
   * @brief Resolve the given raw command into a proper command string for CreateProcess().
   * @details This converts URLs and non-executable file paths into a runnable command like ShellExecute().
   * @param raw_cmd The raw command provided by the user.
   * @param working_dir The working directory for the new process.
   * @param token The user token currently being impersonated or `nullptr` if running as ourselves.
   * @param creation_flags The creation flags for CreateProcess(), which may be modified by this function.
   * @return A command string suitable for use by CreateProcess().
   */
  std::wstring resolve_command_string(const std::string &raw_cmd, const std::wstring &working_dir, HANDLE token, DWORD &creation_flags) {
    std::wstring raw_cmd_w = utf_utils::from_utf8(raw_cmd);

    // First, convert the given command into parts so we can get the executable/file/URL without parameters
    auto raw_cmd_parts = boost::program_options::split_winmain(raw_cmd_w);
    if (raw_cmd_parts.empty()) {
      // This is highly unexpected, but we'll just return the raw string and hope for the best.
      BOOST_LOG(warning) << "Failed to split command string: "sv << raw_cmd;
      return utf_utils::from_utf8(raw_cmd);
    }

    auto raw_target = raw_cmd_parts.at(0);
    std::wstring lookup_string;
    HRESULT res;

    if (PathIsURLW(raw_target.c_str())) {
      std::array<WCHAR, 128> scheme;

      DWORD out_len = scheme.size();
      res = UrlGetPartW(raw_target.c_str(), scheme.data(), &out_len, URL_PART_SCHEME, 0);
      if (res != S_OK) {
        BOOST_LOG(warning) << "Failed to extract URL scheme from URL: "sv << raw_target << " ["sv << util::hex(res).to_string_view() << ']';
        return utf_utils::from_utf8(raw_cmd);
      }

      // If the target is a URL, the class is found using the URL scheme (prior to and not including the ':')
      lookup_string = scheme.data();
    } else {
      // If the target is not a URL, assume it's a regular file path
      auto extension = PathFindExtensionW(raw_target.c_str());
      if (extension == nullptr || *extension == 0) {
        // If the file has no extension, assume it's a command and allow CreateProcess()
        // to try to find it via PATH
        return utf_utils::from_utf8(raw_cmd);
      } else if (boost::iequals(extension, L".exe")) {
        // If the file has an .exe extension, we will bypass the resolution here and
        // directly pass the unmodified command string to CreateProcess(). The argument
        // escaping rules are subtly different between CreateProcess() and ShellExecute(),
        // and we want to preserve backwards compatibility with older configs.
        return utf_utils::from_utf8(raw_cmd);
      }

      // For regular files, the class is found using the file extension (including the dot)
      lookup_string = extension;
    }

    std::array<WCHAR, MAX_PATH> shell_command_string;
    bool needs_cmd_escaping = false;
    {
      // Overriding these predefined keys affects process-wide state, so serialize all calls
      // to ensure the handle state is consistent while we perform the command query.
      static std::mutex per_user_key_mutex;
      auto lg = std::lock_guard(per_user_key_mutex);

      // Override HKEY_CLASSES_ROOT and HKEY_CURRENT_USER to ensure we query the correct class info
      if (!override_per_user_predefined_keys(token)) {
        return utf_utils::from_utf8(raw_cmd);
      }

      // Find the command string for the specified class
      DWORD out_len = shell_command_string.size();
      res = AssocQueryStringW(ASSOCF_NOTRUNCATE, ASSOCSTR_COMMAND, lookup_string.c_str(), L"open", shell_command_string.data(), &out_len);

      // In some cases (UWP apps), we might not have a command for this target. If that happens,
      // we'll have to launch via cmd.exe. This prevents proper job tracking, but that was already
      // broken for UWP apps anyway due to how they are started by Windows. Even 'start /wait'
      // doesn't work properly for UWP, so really no termination tracking seems to work at all.
      //
      // FIXME: Maybe we can improve this in the future.
      if (res == HRESULT_FROM_WIN32(ERROR_NO_ASSOCIATION)) {
        BOOST_LOG(warning) << "Using trampoline to handle target: "sv << raw_cmd;
        std::wcscpy(shell_command_string.data(), L"cmd.exe /c start \"\" /wait \"%1\" %*");
        needs_cmd_escaping = true;

        // We must suppress the console window that would otherwise appear when starting cmd.exe.
        creation_flags &= ~CREATE_NEW_CONSOLE;
        creation_flags |= CREATE_NO_WINDOW;

        res = S_OK;
      }

      // Reset per-user keys back to the original value
      override_per_user_predefined_keys(nullptr);
    }

    if (res != S_OK) {
      BOOST_LOG(warning) << "Failed to query command string for raw command: "sv << raw_cmd << " ["sv << util::hex(res).to_string_view() << ']';
      return utf_utils::from_utf8(raw_cmd);
    }

    // Finally, construct the real command string that will be passed into CreateProcess().
    // We support common substitutions (%*, %1, %2, %L, %W, %V, etc), but there are other
    // uncommon ones that are unsupported here.
    //
    // https://web.archive.org/web/20111002101214/http://msdn.microsoft.com/en-us/library/windows/desktop/cc144101(v=vs.85).aspx
    std::wstring cmd_string {shell_command_string.data()};
    size_t match_pos = 0;
    while ((match_pos = cmd_string.find_first_of(L'%', match_pos)) != std::wstring::npos) {
      std::wstring match_replacement;

      // If no additional character exists after the match, the dangling '%' is stripped
      if (match_pos + 1 == cmd_string.size()) {
        cmd_string.erase(match_pos, 1);
        break;
      }

      // Shell command replacements are strictly '%' followed by a single non-'%' character
      auto next_char = std::tolower(cmd_string.at(match_pos + 1));
      switch (next_char) {
        // Escape character
        case L'%':
          match_replacement = L'%';
          break;

        // Argument replacements
        case L'0':
        case L'1':
        case L'2':
        case L'3':
        case L'4':
        case L'5':
        case L'6':
        case L'7':
        case L'8':
        case L'9':
          {
            // Arguments numbers are 1-based, except for %0 which is equivalent to %1
            int index = next_char - L'0';
            if (next_char != L'0') {
              index--;
            }

            // Replace with the matching argument, or nothing if the index is invalid
            if (index < raw_cmd_parts.size()) {
              match_replacement = raw_cmd_parts.at(index);
            }
            break;
          }

        // All arguments following the target
        case L'*':
          for (int i = 1; i < raw_cmd_parts.size(); i++) {
            // Insert a space before arguments after the first one
            if (i > 1) {
              match_replacement += L' ';
            }

            // Argument escaping applies only to %*, not the single substitutions like %2
            auto escaped_argument = escape_argument(raw_cmd_parts.at(i));
            if (needs_cmd_escaping) {
              // If we're using the cmd.exe trampoline, we'll need to add additional escaping
              escaped_argument = escape_argument_for_cmd(escaped_argument);
            }
            match_replacement += escaped_argument;
          }
          break;

        // Long file path of target
        case L'l':
        case L'd':
        case L'v':
          {
            std::array<WCHAR, MAX_PATH> path;
            std::array<PCWCHAR, 2> other_dirs {working_dir.c_str(), nullptr};

            // PathFindOnPath() is a little gross because it uses the same
            // buffer for input and output, so we need to copy our input
            // into the path array.
            std::wcsncpy(path.data(), raw_target.c_str(), path.size());
            if (path[path.size() - 1] != 0) {
              // The path was so long it was truncated by this copy. We'll
              // assume it was an absolute path (likely) and use it unmodified.
              match_replacement = raw_target;
            }
            // See if we can find the path on our search path or working directory
            else if (PathFindOnPathW(path.data(), other_dirs.data())) {
              match_replacement = std::wstring {path.data()};
            } else {
              // We couldn't find the target, so we'll just hope for the best
              match_replacement = raw_target;
            }
            break;
          }

        // Working directory
        case L'w':
          match_replacement = working_dir;
          break;

        default:
          BOOST_LOG(warning) << "Unsupported argument replacement: %%" << next_char;
          break;
      }

      // Replace the % and following character with the match replacement
      cmd_string.replace(match_pos, 2, match_replacement);

      // Skip beyond the match replacement itself to prevent recursive replacement
      match_pos += match_replacement.size();
    }

    BOOST_LOG(info) << "Resolved user-provided command '"sv << raw_cmd << "' to '"sv << cmd_string << '\'';
    return cmd_string;
  }

  /**
   * @brief Launch a process with user impersonation (for use when running as SYSTEM).
   */
  bool launch_process_with_impersonation(bool elevated, const std::string &cmd, const std::wstring &start_dir, DWORD creation_flags, STARTUPINFOEXW &startup_info, PROCESS_INFORMATION &process_info, std::error_code &ec) {
    // Duplicate the current user's token
    HANDLE user_token = retrieve_users_token(elevated);
    if (!user_token) {
      // Fail the launch rather than risking launching with Sunshine's permissions unmodified.
      ec = std::make_error_code(std::errc::permission_denied);
      return false;
    }

    // Use RAII to ensure the shell token is closed when we're done with it
    auto token_close = util::fail_guard([user_token]() {
      CloseHandle(user_token);
    });

    // Create environment block with user-specific environment variables
    bp::environment cloned_env = bp::this_process::env();
    if (!merge_user_environment_block(cloned_env, user_token)) {
      ec = std::make_error_code(std::errc::not_enough_memory);
      return false;
    }

    // Open the process as the current user account, elevation is handled in the token itself.
    BOOL ret = FALSE;
    ec = impersonate_current_user(user_token, [&]() {
      std::wstring env_block = create_environment_block(cloned_env);
      std::wstring wcmd = resolve_command_string(cmd, start_dir, user_token, creation_flags);
      // Allocate a writable buffer for the command string
      std::vector<wchar_t> wcmd_buf(wcmd.begin(), wcmd.end());
      wcmd_buf.push_back(L'\0');
      ret = CreateProcessAsUserW(user_token, nullptr, wcmd_buf.data(), nullptr, nullptr, !!(startup_info.StartupInfo.dwFlags & STARTF_USESTDHANDLES), creation_flags, env_block.data(), start_dir.empty() ? nullptr : start_dir.c_str(), reinterpret_cast<LPSTARTUPINFOW>(&startup_info), &process_info);
    });

    if (!ret && !ec) {
      BOOST_LOG(error) << "Failed to launch process: " << GetLastError();
      ec = std::make_error_code(std::errc::invalid_argument);
    }

    return ret != FALSE;
  }

  /**
   * @brief Launch a process without impersonation (for use when running as regular user).
   */
  bool launch_process_without_impersonation(const std::string &cmd, const std::wstring &start_dir, DWORD creation_flags, STARTUPINFOEXW &startup_info, PROCESS_INFORMATION &process_info, std::error_code &ec) {
    // Open our current token to resolve environment variables
    HANDLE process_token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE, &process_token)) {
      ec = std::make_error_code(std::errc::permission_denied);
      return false;
    }
    auto token_close = util::fail_guard([process_token]() {
      CloseHandle(process_token);
    });

    std::wstring wcmd = resolve_command_string(cmd, start_dir, nullptr, creation_flags);
    // Allocate a writable buffer for the command string
    std::vector<wchar_t> wcmd_buf(wcmd.begin(), wcmd.end());
    wcmd_buf.push_back(L'\0');
    BOOL ret = CreateProcessW(nullptr, wcmd_buf.data(), nullptr, nullptr, !!(startup_info.StartupInfo.dwFlags & STARTF_USESTDHANDLES), creation_flags, nullptr, start_dir.empty() ? nullptr : start_dir.c_str(), reinterpret_cast<LPSTARTUPINFOW>(&startup_info), &process_info);

    if (!ret) {
      BOOST_LOG(error) << "Failed to launch process: " << GetLastError();
      ec = std::make_error_code(std::errc::invalid_argument);
    }

    return ret != FALSE;
  }

  /**
   * @brief Run a command on the users profile.
   *
   * Launches a child process as the user, using the current user's environment and a specific working directory.
   *
   * @param elevated Specify whether to elevate the process.
   * @param interactive Specify whether this will run in a window or hidden.
   * @param cmd The command to run.
   * @param working_dir The working directory for the new process.
   * @param env The environment variables to use for the new process.
   * @param file A file object to redirect the child process's output to (may be `nullptr`).
   * @param ec An error code, set to indicate any errors that occur during the launch process.
   * @param group A pointer to a `bp::group` object to which the new process should belong (may be `nullptr`).
   * @return A `bp::child` object representing the new process, or an empty `bp::child` object if the launch fails.
   */
  bp::child run_command(bool elevated, bool interactive, const std::string &cmd, boost::filesystem::path &working_dir, const bp::environment &env, FILE *file, std::error_code &ec, bp::group *group) {
    std::wstring start_dir = utf_utils::from_utf8(working_dir.string());
    HANDLE job = group ? group->native_handle() : nullptr;
    STARTUPINFOEXW startup_info = create_startup_info(file, job ? &job : nullptr, ec);
    PROCESS_INFORMATION process_info;

    // Clone the environment to create a local copy. Boost.Process (bp) shares the environment with all spawned processes.
    // Since we're going to modify the 'env' variable by merging user-specific environment variables into it,
    // we make a clone to prevent side effects to the shared environment.
    bp::environment cloned_env = env;

    if (ec) {
      // In the event that startup_info failed, return a blank child process.
      return bp::child();
    }

    // Use RAII to ensure the attribute list is freed when we're done with it
    auto attr_list_free = util::fail_guard([list = startup_info.lpAttributeList]() {
      free_proc_thread_attr_list(list);
    });

    DWORD creation_flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT | CREATE_BREAKAWAY_FROM_JOB;

    // Create a new console for interactive processes and use no console for non-interactive processes
    creation_flags |= interactive ? CREATE_NEW_CONSOLE : CREATE_NO_WINDOW;

    // Find the PATH variable in our environment block using a case-insensitive search
    auto sunshine_wenv = bp::this_process::wenv();
    std::wstring path_var_name {L"PATH"};
    std::wstring old_path_val;
    auto itr = std::find_if(sunshine_wenv.cbegin(), sunshine_wenv.cend(), [&](const auto &e) {
      return boost::iequals(e.get_name(), path_var_name);
    });
    if (itr != sunshine_wenv.cend()) {
      // Use the existing variable if it exists, since Boost treats these as case-sensitive.
      path_var_name = itr->get_name();
      old_path_val = sunshine_wenv[path_var_name].to_string();
    }

    // Temporarily prepend the specified working directory to PATH to ensure CreateProcess()
    // will (preferentially) find binaries that reside in the working directory.
    sunshine_wenv[path_var_name].assign(start_dir + L";" + old_path_val);

    // Restore the old PATH value for our process when we're done here
    auto restore_path = util::fail_guard([&]() {
      if (old_path_val.empty()) {
        sunshine_wenv[path_var_name].clear();
      } else {
        sunshine_wenv[path_var_name].assign(old_path_val);
      }
    });

    BOOL ret;
    if (is_running_as_system()) {
      // Duplicate the current user's token
      HANDLE user_token = retrieve_users_token(elevated);
      if (!user_token) {
        // Fail the launch rather than risking launching with Sunshine's permissions unmodified.
        ec = std::make_error_code(std::errc::permission_denied);
        return bp::child();
      }

      // Use RAII to ensure the shell token is closed when we're done with it
      auto token_close = util::fail_guard([user_token]() {
        CloseHandle(user_token);
      });

      // Populate env with user-specific environment variables
      if (!merge_user_environment_block(cloned_env, user_token)) {
        ec = std::make_error_code(std::errc::not_enough_memory);
        return bp::child();
      }

      // Open the process as the current user account, elevation is handled in the token itself.
      ec = impersonate_current_user(user_token, [&]() {
        std::wstring env_block = create_environment_block(cloned_env);
        std::wstring wcmd = resolve_command_string(cmd, start_dir, user_token, creation_flags);
        ret = CreateProcessAsUserW(user_token, nullptr, (LPWSTR) wcmd.c_str(), nullptr, nullptr, !!(startup_info.StartupInfo.dwFlags & STARTF_USESTDHANDLES), creation_flags, env_block.data(), start_dir.empty() ? nullptr : start_dir.c_str(), (LPSTARTUPINFOW) &startup_info, &process_info);
      });
    }
    // Otherwise, launch the process using CreateProcessW()
    // This will inherit the elevation of whatever the user launched Sunshine with.
    else {
      // Open our current token to resolve environment variables
      HANDLE process_token;
      if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE, &process_token)) {
        ec = std::make_error_code(std::errc::permission_denied);
        return bp::child();
      }
      auto token_close = util::fail_guard([process_token]() {
        CloseHandle(process_token);
      });

      // Populate env with user-specific environment variables
      if (!merge_user_environment_block(cloned_env, process_token)) {
        ec = std::make_error_code(std::errc::not_enough_memory);
        return bp::child();
      }

      std::wstring env_block = create_environment_block(cloned_env);
      std::wstring wcmd = resolve_command_string(cmd, start_dir, nullptr, creation_flags);
      ret = CreateProcessW(nullptr, (LPWSTR) wcmd.c_str(), nullptr, nullptr, !!(startup_info.StartupInfo.dwFlags & STARTF_USESTDHANDLES), creation_flags, env_block.data(), start_dir.empty() ? nullptr : start_dir.c_str(), (LPSTARTUPINFOW) &startup_info, &process_info);
    }

    // Use the results of the launch to create a bp::child object
    return create_boost_child_from_results(ret, cmd, ec, process_info);
  }

  /**
   * @brief Open a url in the default web browser.
   * @param url The url to open.
   */
  void open_url(const std::string &url) {
    bp::environment _env = bp::this_process::env();
    auto working_dir = boost::filesystem::path();
    std::error_code ec;

    const std::string explorer_cmd = "explorer.exe \"" + url + "\"";

    auto child = run_command(false, false, explorer_cmd, working_dir, _env, nullptr, ec, nullptr);
    if (ec) {
      BOOST_LOG(warning) << "Couldn't open url ["sv << url << "]: System: "sv << ec.message();
    } else {
      BOOST_LOG(info) << "Opened url ["sv << url << "]"sv;
      child.detach();
    }
  }

  void adjust_thread_priority(thread_priority_e priority) {
    int win32_priority;

    switch (priority) {
      case thread_priority_e::low:
        win32_priority = THREAD_PRIORITY_BELOW_NORMAL;
        break;
      case thread_priority_e::normal:
        win32_priority = THREAD_PRIORITY_NORMAL;
        break;
      case thread_priority_e::high:
        win32_priority = THREAD_PRIORITY_ABOVE_NORMAL;
        break;
      case thread_priority_e::critical:
        win32_priority = THREAD_PRIORITY_HIGHEST;
        break;
      default:
        BOOST_LOG(error) << "Unknown thread priority: "sv << (int) priority;
        return;
    }

    if (!SetThreadPriority(GetCurrentThread(), win32_priority)) {
      auto winerr = GetLastError();
      BOOST_LOG(warning) << "Unable to set thread priority to "sv << win32_priority << ": "sv << winerr;
    }
  }

  void set_thread_name(std::string_view name) {
    std::wstring wname = utf_utils::from_utf8(std::string {name});
    HRESULT hr = SetThreadDescription(GetCurrentThread(), wname.c_str());
    if (FAILED(hr)) {
      BOOST_LOG(error) << "SetThreadDescription failed: " << hr;
    }
  }

  void streaming_will_start() {
    {
      const auto lock = std::lock_guard(mouse_keys_mutex);
      if (mouse_keys_streaming_users++ == 0) {
        // Both a failed restore and a deferred restore retain ownership.
        mouse_keys_reenable_pending = enabled_mouse_keys;
        reenable_mouse_keys_if_needed_locked();
      }
    }

    static std::once_flag load_wlanapi_once_flag;
    std::call_once(load_wlanapi_once_flag, []() {
      // wlanapi.dll is not installed by default on Windows Server, so we load it dynamically
      HMODULE wlanapi = LoadLibraryExA("wlanapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
      if (!wlanapi) {
        BOOST_LOG(debug) << "wlanapi.dll is not available on this OS"sv;
        return;
      }

      fn_WlanOpenHandle = (decltype(fn_WlanOpenHandle)) GetProcAddress(wlanapi, "WlanOpenHandle");
      fn_WlanCloseHandle = (decltype(fn_WlanCloseHandle)) GetProcAddress(wlanapi, "WlanCloseHandle");
      fn_WlanFreeMemory = (decltype(fn_WlanFreeMemory)) GetProcAddress(wlanapi, "WlanFreeMemory");
      fn_WlanEnumInterfaces = (decltype(fn_WlanEnumInterfaces)) GetProcAddress(wlanapi, "WlanEnumInterfaces");
      fn_WlanSetInterface = (decltype(fn_WlanSetInterface)) GetProcAddress(wlanapi, "WlanSetInterface");

      if (!fn_WlanOpenHandle || !fn_WlanCloseHandle || !fn_WlanFreeMemory || !fn_WlanEnumInterfaces || !fn_WlanSetInterface) {
        BOOST_LOG(error) << "wlanapi.dll is missing exports?"sv;

        fn_WlanOpenHandle = nullptr;
        fn_WlanCloseHandle = nullptr;
        fn_WlanFreeMemory = nullptr;
        fn_WlanEnumInterfaces = nullptr;
        fn_WlanSetInterface = nullptr;

        FreeLibrary(wlanapi);
        return;
      }
    });

    // Enable MMCSS scheduling for DWM
    DwmEnableMMCSS(true);

    acquire_streaming_scheduling();

    // Start display helper watchdog to self-heal helper crashes during active stream
    display_helper_integration::start_watchdog();

    // Modify NVIDIA control panel settings again, in case they have been changed externally since sunshine launch
    if (nvprefs_instance.load()) {
      if (!nvprefs_instance.owning_undo_file()) {
        nvprefs_instance.restore_from_and_delete_undo_file_if_exists();
      }
      nvprefs_instance.modify_application_profile();
      nvprefs_instance.modify_global_profile();
      nvprefs_instance.unload();
    }

    // Enable low latency mode on all connected WLAN NICs if wlanapi.dll is available
    if (fn_WlanOpenHandle) {
      DWORD negotiated_version;

      if (fn_WlanOpenHandle(WLAN_API_MAKE_VERSION(2, 0), nullptr, &negotiated_version, &wlan_handle) == ERROR_SUCCESS) {
        PWLAN_INTERFACE_INFO_LIST wlan_interface_list;

        if (fn_WlanEnumInterfaces(wlan_handle, nullptr, &wlan_interface_list) == ERROR_SUCCESS) {
          for (DWORD i = 0; i < wlan_interface_list->dwNumberOfItems; i++) {
            if (wlan_interface_list->InterfaceInfo[i].isState == wlan_interface_state_connected) {
              // Enable media streaming mode for 802.11 wireless interfaces to reduce latency and
              // unnecessary background scanning operations that cause packet loss and jitter.
              //
              // https://docs.microsoft.com/en-us/windows-hardware/drivers/network/oid-wdi-set-connection-quality
              // https://docs.microsoft.com/en-us/previous-versions/windows/hardware/wireless/native-802-11-media-streaming
              BOOL value = TRUE;
              auto error = fn_WlanSetInterface(wlan_handle, &wlan_interface_list->InterfaceInfo[i].InterfaceGuid, wlan_intf_opcode_media_streaming_mode, sizeof(value), &value, nullptr);
              if (error == ERROR_SUCCESS) {
                BOOST_LOG(info) << "WLAN interface "sv << i << " is now in low latency mode"sv;
              }
            }
          }

          fn_WlanFreeMemory(wlan_interface_list);
        } else {
          fn_WlanCloseHandle(wlan_handle, nullptr);
          wlan_handle = nullptr;
        }
      }
    }
    enable_mouse_keys();
  }

  namespace {
    MOUSEKEYS streaming_mouse_keys_state() {
      MOUSEKEYS state = {};
      state.cbSize = sizeof(state);
      state.dwFlags = MKF_MOUSEKEYSON | MKF_AVAILABLE;
      state.iMaxSpeed = 10;
      state.iTimeToMaxSpeed = 1000;
      return state;
    }

    bool same_mouse_keys(const MOUSEKEYS &lhs, const MOUSEKEYS &rhs) {
      return lhs.dwFlags == rhs.dwFlags && lhs.iMaxSpeed == rhs.iMaxSpeed &&
             lhs.iTimeToMaxSpeed == rhs.iTimeToMaxSpeed && lhs.iCtrlSpeed == rhs.iCtrlSpeed;
    }

    bool turns_mouse_keys_off(const MOUSEKEYS &current, const MOUSEKEYS &target) {
      return (current.dwFlags & MKF_MOUSEKEYSON) && !(target.dwFlags & MKF_MOUSEKEYSON);
    }

    /**
     * @brief The Mouse Keys settings that undo Sunshine's change and nothing else.
     *
     * Every field, and every flag bit, that still holds the value Sunshine set gets
     * the user's original value back. Anything changed since, for example in
     * Settings while the restore was deferred, keeps its current value.
     */
    MOUSEKEYS mouse_keys_restore_target(const MOUSEKEYS &current, const MOUSEKEYS &original) {
      const auto ours = streaming_mouse_keys_state();
      const auto restore = [](const auto current_value, const auto ours_value, const auto original_value) {
        return current_value == ours_value ? original_value : current_value;
      };

      MOUSEKEYS target = current;
      target.cbSize = sizeof(target);
      const auto unchanged_flags = ~(current.dwFlags ^ ours.dwFlags);
      target.dwFlags = (current.dwFlags & ~unchanged_flags) | (original.dwFlags & unchanged_flags);
      target.iMaxSpeed = restore(current.iMaxSpeed, ours.iMaxSpeed, original.iMaxSpeed);
      target.iTimeToMaxSpeed = restore(current.iTimeToMaxSpeed, ours.iTimeToMaxSpeed, original.iTimeToMaxSpeed);
      target.iCtrlSpeed = restore(current.iCtrlSpeed, ours.iCtrlSpeed, original.iCtrlSpeed);
      return target;
    }

    /**
     * @brief The interactive logon whose Mouse Keys settings this process changes.
     *
     * Mouse Keys settings belong to a logon. The service starts Sunshine in the
     * active console session, so a later process can run in another session, or
     * in a later logon that reuses this session ID. The logon time tells those
     * logons apart.
     */
    struct mouse_keys_owner_t {
      DWORD session_id = 0;
      std::int64_t logon_time = 0;
    };

    std::optional<mouse_keys_owner_t> current_mouse_keys_owner() {
      DWORD session_id = 0;
      if (!ProcessIdToSessionId(GetCurrentProcessId(), &session_id)) {
        return std::nullopt;
      }
      WTSINFOW *info = nullptr;
      DWORD bytes = 0;
      if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session_id, WTSSessionInfo, reinterpret_cast<LPWSTR *>(&info), &bytes) || !info) {
        return std::nullopt;
      }
      const std::int64_t logon_time = info->LogonTime.QuadPart;
      WTSFreeMemory(info);
      if (logon_time == 0) {
        return std::nullopt;  // No user is logged on to this session.
      }
      return mouse_keys_owner_t {session_id, logon_time};
    }

    // Guarded by mouse_keys_mutex. The session-local event stays alive while
    // its owner holds a handle, across stream and task-pool threads and until process exit.
    HANDLE mouse_keys_lease = nullptr;
    std::optional<mouse_keys_owner_t> mouse_keys_record_owner;

    bool claim_mouse_keys_lease() {
      SetLastError(ERROR_SUCCESS);
      const auto lease = CreateEventW(nullptr, TRUE, FALSE, L"Local\\VibepolloMouseKeys");
      if (!lease) {
        return false;
      }
      if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(lease);
        return false;
      }
      mouse_keys_lease = lease;
      return true;
    }

    void release_mouse_keys_lease() {
      if (mouse_keys_lease) {
        CloseHandle(mouse_keys_lease);
        mouse_keys_lease = nullptr;
      }
    }

    /**
     * @brief Path of the record that Sunshine owns a logon's Mouse Keys settings.
     *
     * It exists from turning Mouse Keys on until the user's settings are restored,
     * and holds those settings and the logon they belong to. Mouse Keys changes
     * last for the logon, so if Sunshine exits first, including while the restore
     * is deferred, the next process in that logon finishes the restore at startup
     * (see recover_mouse_keys). Each session has its own record, so a process in
     * another session leaves it alone.
     */
    std::filesystem::path mouse_keys_record_path(const DWORD session_id) {
      return appdata() / ("mouse_keys_restore-" + std::to_string(session_id) + ".txt");
    }

    constexpr std::string_view mouse_keys_record_tag = "vibepollo-mouse-keys-v2";

    void write_mouse_keys_record(const MOUSEKEYS &original, const std::optional<mouse_keys_owner_t> &owner) {
      if (owner) {
        try {
          std::ofstream file {mouse_keys_record_path(owner->session_id), std::ios::binary | std::ios::trunc};
          file << mouse_keys_record_tag << ' ' << owner->logon_time << ' ' << original.dwFlags << ' '
               << original.iMaxSpeed << ' ' << original.iTimeToMaxSpeed << ' ' << original.iCtrlSpeed << '\n';
          file.flush();
          if (file.good()) {
            mouse_keys_record_owner = owner;
            return;
          }
        } catch (...) {
        }
      }
      BOOST_LOG(warning) << "Unable to record the original state of Mouse Keys; it will not be restored if Sunshine exits first."sv;
    }

    void clear_mouse_keys_record() {
      if (!mouse_keys_record_owner) {
        return;
      }
      std::error_code ec;
      std::filesystem::remove(mouse_keys_record_path(mouse_keys_record_owner->session_id), ec);
      mouse_keys_record_owner.reset();
    }

    /**
     * @brief Read the record for `owner`'s logon.
     *
     * A record from an earlier logon that reused the session ID belongs to
     * settings Windows has already reset, so it is discarded without a restore.
     */
    std::optional<MOUSEKEYS> read_mouse_keys_record(const mouse_keys_owner_t &owner) {
      const auto path = mouse_keys_record_path(owner.session_id);
      std::error_code ec;
      if (!std::filesystem::exists(path, ec)) {
        return std::nullopt;
      }
      bool readable = false;
      try {
        std::ifstream file {path, std::ios::binary};
        std::string tag;
        std::int64_t logon_time = 0;
        std::uint32_t flags = 0, max_speed = 0, time_to_max_speed = 0, ctrl_speed = 0;
        if (file >> tag >> logon_time >> flags >> max_speed >> time_to_max_speed >> ctrl_speed && tag == mouse_keys_record_tag) {
          readable = true;
          if (logon_time == owner.logon_time) {
            MOUSEKEYS state = {};
            state.cbSize = sizeof(state);
            state.dwFlags = flags;
            state.iMaxSpeed = max_speed;
            state.iTimeToMaxSpeed = time_to_max_speed;
            state.iCtrlSpeed = ctrl_speed;
            return state;
          }
        }
      } catch (...) {
      }
      if (readable) {
        BOOST_LOG(info) << "Discarding a Mouse Keys record from an earlier logon to this session."sv;
      } else {
        BOOST_LOG(warning) << "Ignoring an unreadable record of the original Mouse Keys state."sv;
      }
      std::filesystem::remove(path, ec);
      return std::nullopt;
    }

    // A restore Windows refused is retried every second; only the first failure
    // in a row is logged as a warning. Guarded by mouse_keys_mutex.
    bool mouse_keys_restore_failing = false;

    /// @pre `mouse_keys_mutex` is held.
    void log_mouse_keys_restore_failure(const std::string_view what, const DWORD winerr, const bool shutting_down) {
      if (mouse_keys_restore_failing && !shutting_down) {
        BOOST_LOG(debug) << what << ": "sv << winerr;
      } else {
        BOOST_LOG(warning) << what << ": "sv << winerr
                           << (shutting_down ? " during shutdown."sv : "; retrying every second."sv);
      }
      mouse_keys_restore_failing = true;
    }

    /// @pre `mouse_keys_mutex` is held.
    void release_mouse_keys_locked() {
      enabled_mouse_keys = false;
      mouse_keys_restore_deferred = false;
      mouse_keys_restore_failing = false;
      clear_mouse_keys_record();
      release_mouse_keys_lease();
    }

    /**
     * @brief Whether Raw Input lists a mouse outside our VHF keyboard/mouse endpoint.
     *
     * Unlike `SM_MOUSEPRESENT`, this is neither faked by Mouse Keys nor left stale
     * when Windows misses a mouse arrival.
     *
     * @return Whether a mouse is listed, or `std::nullopt` if enumeration failed.
     */
    std::optional<bool> raw_input_mouse_present() {
      for (int attempt = 0; attempt < 3; ++attempt) {
        UINT count = 0;
        if (GetRawInputDeviceList(nullptr, &count, sizeof(RAWINPUTDEVICELIST)) == static_cast<UINT>(-1)) {
          return std::nullopt;
        }
        if (count == 0) {
          return false;
        }

        std::vector<RAWINPUTDEVICELIST> devices(count);
        const auto listed = GetRawInputDeviceList(devices.data(), &count, sizeof(RAWINPUTDEVICELIST));
        if (listed == static_cast<UINT>(-1)) {
          if (GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
            continue;  // A device arrived between the two calls.
          }
          return std::nullopt;
        }

        return std::any_of(devices.begin(), devices.begin() + listed, [](const RAWINPUTDEVICELIST &device) {
          return device.dwType == RIM_TYPEMOUSE && !vhf_keyboard_mouse::mouse_receipt::is_owned_mouse(device.hDevice);
        });
      }
      return std::nullopt;
    }

    enum class mouse_keys_restore_e {
      restored,  ///< Sunshine no longer owns Mouse Keys.
      failed,  ///< Windows refused to read or restore the settings; Mouse Keys is unchanged.
      kept_on,  ///< Turning Mouse Keys off would hide the cursor, so it was turned back on.
    };

    /// @pre `mouse_keys_mutex` is held and the restore write succeeded.
    bool keep_mouse_keys_on_after_restore_locked(MOUSEKEYS &current, const MOUSEKEYS &target) {
      if (!turns_mouse_keys_off(current, target) || GetSystemMetrics(SM_MOUSEPRESENT)) {
        return false;
      }
      // A later physical arrival needs a transition through zero mice.
      // Remove our missed VHF collections, even if no other mouse is listed.
      const bool retired = input::retire_keyboard_mouse_for_cursor();
      // The original settings must be recoverable after exit before we defer them.
      if (!mouse_keys_record_owner || (retired && !raw_input_mouse_present().value_or(false))) {
        return false;
      }

      if (!SystemParametersInfoW(SPI_SETMOUSEKEYS, 0, &current, 0)) {
        auto winerr = GetLastError();
        BOOST_LOG(warning) << "Windows may have lost track of the connected mouse and hidden its cursor; unable to turn Mouse Keys back on: "sv << winerr;
        return false;
      }
      mouse_keys_restore_failing = false;
      return true;
    }

    /**
     * @brief Restore the user's Mouse Keys settings, unless that would hide the cursor.
     *
     * Windows only notices a mouse when the first one arrives after there were none.
     * If that arrival happens while Mouse Keys is on (a KVM or monitor USB hub
     * reconnecting during a stream, or a Bluetooth mouse waking up), Windows misses
     * it: turning Mouse Keys off leaves `SM_MOUSEPRESENT` at 0 and the cursor hidden
     * while the mouse still moves it, until every mouse is removed and reconnected.
     * With a recovery record, turn Mouse Keys back on if Raw Input confirms a
     * mouse is connected despite `SM_MOUSEPRESENT` being 0, or if our VHF
     * collections have yet to be removed. On shutdown the polling worker is
     * gone, so finish the restore.
     *
     * Only the settings Sunshine still holds are restored, so if the current
     * settings cannot be read, nothing is written: Sunshine keeps ownership and
     * the record for a retry or startup recovery.
     *
     * @pre `mouse_keys_mutex` is held and `enabled_mouse_keys` is true.
     */
    mouse_keys_restore_e restore_mouse_keys_locked(const bool shutting_down) {
      MOUSEKEYS current = {};
      current.cbSize = sizeof(current);
      if (!SystemParametersInfoW(SPI_GETMOUSEKEYS, 0, &current, 0)) {
        log_mouse_keys_restore_failure("Unable to read the current state of Mouse Keys to restore it"sv, GetLastError(), shutting_down);
        return mouse_keys_restore_e::failed;
      }
      auto target = mouse_keys_restore_target(current, previous_mouse_keys_state);
      if (same_mouse_keys(target, current)) {
        // Every setting Sunshine changed has been changed again since.
        release_mouse_keys_locked();
        return mouse_keys_restore_e::restored;
      }

      if (!SystemParametersInfoW(SPI_SETMOUSEKEYS, 0, &target, 0)) {
        log_mouse_keys_restore_failure("Unable to restore original state of Mouse Keys"sv, GetLastError(), shutting_down);
        return mouse_keys_restore_e::failed;
      }

      if (!shutting_down && keep_mouse_keys_on_after_restore_locked(current, target)) {
        return mouse_keys_restore_e::kept_on;
      }
      release_mouse_keys_locked();
      return mouse_keys_restore_e::restored;
    }

    void poll_mouse_keys_restore();

    /// @pre `mouse_keys_mutex` is held.
    void schedule_mouse_keys_poll_locked() {
      if (!mouse_keys_restore_poll_scheduled) {
        mouse_keys_restore_poll_scheduled = true;
        task_pool.pushDelayed(poll_mouse_keys_restore, 1s);
      }
    }

    /**
     * @brief Restore Mouse Keys now, or keep it on and retry.
     *
     * A restore that would hide the cursor is deferred while Raw Input reports
     * a mouse. If Windows refuses to read or restore the Mouse Keys settings,
     * retry every second.
     *
     * @pre `mouse_keys_mutex` is held and `enabled_mouse_keys` is true.
     */
    void restore_or_defer_mouse_keys_locked() {
      switch (restore_mouse_keys_locked(/*shutting_down=*/false)) {
        case mouse_keys_restore_e::restored:
          return;
        case mouse_keys_restore_e::failed:
          schedule_mouse_keys_poll_locked();
          return;
        case mouse_keys_restore_e::kept_on:
          if (!mouse_keys_restore_deferred) {
            BOOST_LOG(warning) << "Keeping Mouse Keys on: a mouse may have reconnected while it was on, and if Windows lost track of it, "
                                  "turning Mouse Keys off would hide the cursor. It will be restored when Raw Input no longer lists a mouse."sv;
          }
          mouse_keys_restore_deferred = true;
          schedule_mouse_keys_poll_locked();
          return;
      }
    }

    /// @pre `mouse_keys_mutex` is held and there are no active streams or owned settings.
    void recover_mouse_keys_record_locked() {
      const auto owner = current_mouse_keys_owner();
      std::error_code ec;
      if (!owner || !std::filesystem::exists(mouse_keys_record_path(owner->session_id), ec)) {
        return;
      }
      if (!claim_mouse_keys_lease()) {
        // A replacement process can start before the old process has exited.
        schedule_mouse_keys_poll_locked();
        return;
      }
      const auto original = read_mouse_keys_record(*owner);
      if (!original) {
        release_mouse_keys_lease();
        return;
      }

      BOOST_LOG(info) << "Sunshine exited before restoring the original state of Mouse Keys; restoring it now."sv;
      previous_mouse_keys_state = *original;
      enabled_mouse_keys = true;
      mouse_keys_record_owner = owner;
      restore_or_defer_mouse_keys_locked();
    }

    /// @brief Re-enable Mouse Keys if a new stream still needs the cursor workaround.
    /// @pre `mouse_keys_mutex` is held.
    void reenable_mouse_keys_if_needed_locked() {
      if (!mouse_keys_reenable_pending) {
        return;
      }

      MOUSEKEYS current = {};
      current.cbSize = sizeof(current);
      if (!SystemParametersInfoW(SPI_GETMOUSEKEYS, 0, &current, 0)) {
        return;
      }
      if (current.dwFlags & MKF_MOUSEKEYSON) {
        mouse_keys_reenable_pending = false;
      } else if (!GetSystemMetrics(SM_MOUSEPRESENT)) {
        // Keep the user's other settings and the original restoration snapshot.
        current.dwFlags |= MKF_MOUSEKEYSON;
        mouse_keys_reenable_pending = !SystemParametersInfoW(SPI_SETMOUSEKEYS, 0, &current, 0);
      }
    }

    /**
     * @brief Retry Mouse Keys restoration while streaming is idle.
     *
     * A refused restore is retried like a stream end. If a deferred restore
     * would still turn Mouse Keys off, wait while Raw Input reports a mouse.
     * If enumeration fails, attempt the restore. A later stream's end also retries it.
     */
    void poll_mouse_keys_restore() {
      const auto lock = std::lock_guard(mouse_keys_mutex);
      mouse_keys_restore_poll_scheduled = false;
      if (mouse_keys_streaming_users > 0) {
        reenable_mouse_keys_if_needed_locked();
        schedule_mouse_keys_poll_locked();
        return;
      }
      if (!enabled_mouse_keys) {
        recover_mouse_keys_record_locked();
        return;
      }
      if (!mouse_keys_restore_deferred) {
        restore_or_defer_mouse_keys_locked();
        return;
      }

      MOUSEKEYS current = {};
      current.cbSize = sizeof(current);
      if (SystemParametersInfoW(SPI_GETMOUSEKEYS, 0, &current, 0)) {
        auto target = mouse_keys_restore_target(current, previous_mouse_keys_state);
        if (same_mouse_keys(target, current)) {
          BOOST_LOG(info) << "Mouse Keys was changed since the stream ended; keeping the new settings."sv;
          release_mouse_keys_locked();
          return;
        }

        if ((!turns_mouse_keys_off(current, target) || !raw_input_mouse_present().value_or(false)) &&
            SystemParametersInfoW(SPI_SETMOUSEKEYS, 0, &target, 0) &&
            !keep_mouse_keys_on_after_restore_locked(current, target)) {
          BOOST_LOG(info) << "Restored Mouse Keys settings after deferral."sv;
          release_mouse_keys_locked();
          return;
        }
      }

      schedule_mouse_keys_poll_locked();
    }
  }  // namespace

  void recover_mouse_keys() {
    const auto lock = std::lock_guard(mouse_keys_mutex);
    if (!enabled_mouse_keys && mouse_keys_streaming_users == 0) {
      recover_mouse_keys_record_locked();
    }
  }

  void restore_mouse_keys_on_shutdown() {
    const auto lock = std::lock_guard(mouse_keys_mutex);
    if (enabled_mouse_keys) {
      restore_mouse_keys_locked(/*shutting_down=*/true);
    }
  }

  void enable_mouse_keys() {
    // Capture threads check every frame, including concurrent streams. Keep the
    // original snapshot until restoration succeeds instead of saving our own
    // temporary settings on the next check.
    const auto lock = std::lock_guard(mouse_keys_mutex);
    if (enabled_mouse_keys) {
      return;
    }

    // If there is no mouse connected, enable Mouse Keys to force the cursor to appear
    if (!GetSystemMetrics(SM_MOUSEPRESENT)) {
      if (!claim_mouse_keys_lease()) {
        return;
      }
      const auto owner = current_mouse_keys_owner();

      BOOST_LOG(info) << "A mouse was not detected. Sunshine will enable Mouse Keys while streaming to force the mouse cursor to appear.";

      // Get the current state of Mouse Keys so we can restore it when streaming is over
      previous_mouse_keys_state.cbSize = sizeof(previous_mouse_keys_state);
      if (SystemParametersInfoW(SPI_GETMOUSEKEYS, 0, &previous_mouse_keys_state, 0)) {
        if (owner) {
          // A stream can begin before a startup recovery retry claims the record.
          if (const auto original = read_mouse_keys_record(*owner)) {
            previous_mouse_keys_state = mouse_keys_restore_target(previous_mouse_keys_state, *original);
          }
        }
        auto new_mouse_keys_state = streaming_mouse_keys_state();
        if (SystemParametersInfoW(SPI_SETMOUSEKEYS, 0, &new_mouse_keys_state, 0)) {
          // Remember to restore the previous settings when we stop streaming,
          // even if Sunshine exits first.
          enabled_mouse_keys = true;
          write_mouse_keys_record(previous_mouse_keys_state, owner);
          return;
        } else {
          auto winerr = GetLastError();
          BOOST_LOG(warning) << "Unable to enable Mouse Keys: "sv << winerr;
        }
      } else {
        auto winerr = GetLastError();
        BOOST_LOG(warning) << "Unable to get current state of Mouse Keys: "sv << winerr;
      }
      release_mouse_keys_lease();
    }
  }

  void streaming_will_stop() {
    // If the client disconnected without /cancel, Sunshine can leave the app running to allow /resume.
    // In that "paused" state, we must keep feeding the display helper heartbeat to prevent it from
    // autonomously reverting the virtual display configuration.
    const bool is_paused = proc::proc.current_app_id() > 0;
    if (!is_paused) {
      display_helper_integration::stop_watchdog();
    } else {
      BOOST_LOG(debug) << "Display helper: keeping watchdog alive while session is paused (awaiting /resume).";
    }
    release_streaming_scheduling();

    // Disable MMCSS scheduling for DWM
    DwmEnableMMCSS(false);

    // Closing our WLAN client handle will undo our optimizations
    if (wlan_handle != nullptr) {
      fn_WlanCloseHandle(wlan_handle, nullptr);
      wlan_handle = nullptr;
    }

    // Restore Mouse Keys back to the previous settings if we turned it on
    const auto lock = std::lock_guard(mouse_keys_mutex);
    if (mouse_keys_streaming_users > 0 && --mouse_keys_streaming_users > 0) {
      return;
    }
    mouse_keys_reenable_pending = false;
    if (enabled_mouse_keys) {
      restore_or_defer_mouse_keys_locked();
    }
  }

  void restart_on_exit() {
    STARTUPINFOEXW startup_info {};
    startup_info.StartupInfo.cb = sizeof(startup_info);

    WCHAR executable[MAX_PATH];
    if (GetModuleFileNameW(nullptr, executable, ARRAYSIZE(executable)) == 0) {
      auto winerr = GetLastError();
      BOOST_LOG(fatal) << "Failed to get Sunshine path: "sv << winerr;
      return;
    }

    PROCESS_INFORMATION process_info;
    if (!CreateProcessW(executable, GetCommandLineW(), nullptr, nullptr, false, CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, (LPSTARTUPINFOW) &startup_info, &process_info)) {
      auto winerr = GetLastError();
      BOOST_LOG(fatal) << "Unable to restart Sunshine: "sv << winerr;
      return;
    }

    CloseHandle(process_info.hProcess);
    CloseHandle(process_info.hThread);
  }

  void restart() {
    // If we're running standalone, we have to respawn ourselves via CreateProcess().
    // If we're running from the service, we should just exit and let it respawn us.
    if (GetConsoleWindow() != nullptr) {
      // Avoid racing with the new process by waiting until we're exiting to start it.
      atexit(restart_on_exit);
    }

    // We use an async exit call here because we can't block the HTTP thread or we'll hang shutdown.
    lifetime::exit_sunshine(0, true);
  }

  int set_env(const std::string &name, const std::string &value) {
    return services::process_environment().set(name, value);
  }

  int unset_env(const std::string &name) {
    return services::process_environment().unset(name);
  }

  struct enum_wnd_context_t {
    std::set<DWORD> process_ids;
    bool requested_exit;
  };

  static BOOL CALLBACK prgrp_enum_windows(HWND hwnd, LPARAM lParam) {
    auto enum_ctx = (enum_wnd_context_t *) lParam;

    // Find the owner PID of this window
    DWORD wnd_process_id;
    if (!GetWindowThreadProcessId(hwnd, &wnd_process_id)) {
      // Continue enumeration
      return TRUE;
    }

    // Check if this window is owned by a process we want to terminate
    if (enum_ctx->process_ids.find(wnd_process_id) != enum_ctx->process_ids.end()) {
      // Send an async WM_CLOSE message to this window
      if (SendNotifyMessageW(hwnd, WM_CLOSE, 0, 0)) {
        BOOST_LOG(debug) << "Sent WM_CLOSE to PID: "sv << wnd_process_id;
        enum_ctx->requested_exit = true;
      } else {
        auto error = GetLastError();
        BOOST_LOG(warning) << "Failed to send WM_CLOSE to PID ["sv << wnd_process_id << "]: " << error;
      }
    }

    // Continue enumeration
    return TRUE;
  }

  bool request_process_group_exit(std::uintptr_t native_handle) {
    auto job_handle = (HANDLE) native_handle;

    // Get list of all processes in our job object
    bool success;
    DWORD required_length = sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST);
    auto process_id_list = (PJOBOBJECT_BASIC_PROCESS_ID_LIST) calloc(1, required_length);
    auto fg = util::fail_guard([&process_id_list]() {
      free(process_id_list);
    });
    while (!(success = QueryInformationJobObject(job_handle, JobObjectBasicProcessIdList, process_id_list, required_length, &required_length)) &&
           GetLastError() == ERROR_MORE_DATA) {
      free(process_id_list);
      process_id_list = (PJOBOBJECT_BASIC_PROCESS_ID_LIST) calloc(1, required_length);
      if (!process_id_list) {
        return false;
      }
    }

    if (!success) {
      auto err = GetLastError();
      BOOST_LOG(warning) << "Failed to enumerate processes in group: "sv << err;
      return false;
    } else if (process_id_list->NumberOfProcessIdsInList == 0) {
      // If all processes are already dead, treat it as a success
      return true;
    }

    enum_wnd_context_t enum_ctx = {};
    enum_ctx.requested_exit = false;
    for (DWORD i = 0; i < process_id_list->NumberOfProcessIdsInList; i++) {
      enum_ctx.process_ids.emplace(process_id_list->ProcessIdList[i]);
    }

    // Enumerate all windows belonging to processes in the list
    EnumWindows(prgrp_enum_windows, (LPARAM) &enum_ctx);

    // Return success if we told at least one window to close
    return enum_ctx.requested_exit;
  }

  bool process_group_running(std::uintptr_t native_handle) {
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION accounting_info;

    if (!QueryInformationJobObject((HANDLE) native_handle, JobObjectBasicAccountingInformation, &accounting_info, sizeof(accounting_info), nullptr)) {
      auto err = GetLastError();
      BOOST_LOG(error) << "Failed to get job accounting info: "sv << err;
      return false;
    }

    return accounting_info.ActiveProcesses != 0;
  }

  SOCKADDR_IN to_sockaddr(boost::asio::ip::address_v4 address, uint16_t port) {
    SOCKADDR_IN saddr_v4 = {};

    saddr_v4.sin_family = AF_INET;
    saddr_v4.sin_port = htons(port);

    auto addr_bytes = address.to_bytes();
    memcpy(&saddr_v4.sin_addr, addr_bytes.data(), sizeof(saddr_v4.sin_addr));

    return saddr_v4;
  }

  SOCKADDR_IN6 to_sockaddr(boost::asio::ip::address_v6 address, uint16_t port) {
    SOCKADDR_IN6 saddr_v6 = {};

    saddr_v6.sin6_family = AF_INET6;
    saddr_v6.sin6_port = htons(port);
    saddr_v6.sin6_scope_id = address.scope_id();

    auto addr_bytes = address.to_bytes();
    memcpy(&saddr_v6.sin6_addr, addr_bytes.data(), sizeof(saddr_v6.sin6_addr));

    return saddr_v6;
  }

  std::uint64_t routed_link_bps(const boost::asio::ip::address &source, const boost::asio::ip::address &target, routed_link_info_t *info) {
    auto socket_address = [](const boost::asio::ip::address &address) {
      SOCKADDR_INET result {};
      if (address.is_v6() && !address.to_v6().is_v4_mapped()) {
        result.Ipv6 = to_sockaddr(address.to_v6(), 0);
      } else {
        const auto ipv4 = address.is_v4() ? address.to_v4() :
                                          boost::asio::ip::make_address_v4(boost::asio::ip::v4_mapped, address.to_v6());
        result.Ipv4 = to_sockaddr(ipv4, 0);
      }
      return result;
    };
    const auto destination = socket_address(target);
    const auto local = socket_address(source);
    if (local.si_family != destination.si_family) {
      return 0;
    }
    MIB_IPFORWARD_ROW2 route {};
    SOCKADDR_INET selected_source {};
    if (GetBestRoute2(nullptr, 0, source.is_unspecified() ? nullptr : &local,
                      &destination, 0, &route, &selected_source) != NO_ERROR) {
      return 0;
    }
    MIB_IF_ROW2 interface_row {};
    interface_row.InterfaceLuid = route.InterfaceLuid;
    const auto entry_status = GetIfEntry2(&interface_row);
    if (info) {
      info->luid = route.InterfaceLuid.Value;
      if (entry_status == NO_ERROR) {
        info->alias = to_utf8(interface_row.Alias);
        info->if_type = interface_row.Type;
        info->transmit_bps = interface_row.TransmitLinkSpeed;
      }
    }
    if (entry_status != NO_ERROR || interface_row.OperStatus != IfOperStatusUp ||
        interface_row.TransmitLinkSpeed == std::numeric_limits<std::uint64_t>::max()) {
      return 0;
    }
    // Tunnel and Wi-Fi link rates are not usable estimates of packet throughput.
    return interface_row.Type == IF_TYPE_ETHERNET_CSMACD ? interface_row.TransmitLinkSpeed : 0;
  }

  namespace {
    udp_send_retry::result_t send_udp_message(SOCKET socket, WSAMSG &msg, const std::function<bool()> &send_cancelled,
                                             std::chrono::steady_clock::duration budget = udp_send_retry::retry_budget) {
      return udp_send_retry::send(
        [&]() {
          DWORD bytes_sent;
          return WSASendMsg(socket, &msg, 0, &bytes_sent, nullptr, nullptr) == SOCKET_ERROR ? WSAGetLastError() : 0;
        },
        [&](int error, std::chrono::steady_clock::duration remaining) {
          const auto deadline = std::chrono::steady_clock::now() + remaining;
          fd_set writable;
          FD_ZERO(&writable);
          FD_SET(socket, &writable);
          const auto wait_us = std::max<std::int64_t>(1, std::min<std::int64_t>(1000,
            std::chrono::duration_cast<std::chrono::microseconds>(remaining).count()));
          timeval timeout {0, static_cast<long>(wait_us)};
          const auto ready = select(0, nullptr, &writable, nullptr, &timeout);
          if (ready == SOCKET_ERROR) {
            return WSAGetLastError();
          }
          // ENOBUFS can leave the socket writable despite exhausted system/NIC
          // resources. Only this error needs backoff after readiness;
          // WSAEWOULDBLOCK retries as soon as the socket accepts another message.
          if (ready > 0 && error == WSAENOBUFS) {
            thread_local auto timer = create_high_precision_timer();
            if (!timer || !*timer) {
              return WSAENOBUFS;
            }
            const auto remaining_after_poll = deadline - std::chrono::steady_clock::now();
            if (remaining_after_poll > std::chrono::steady_clock::duration::zero()) {
              timer->sleep_for(std::min(std::chrono::nanoseconds {100'000},
                std::chrono::duration_cast<std::chrono::nanoseconds>(remaining_after_poll)));
            }
          }
          return 0;
        },
        [&]() { return send_cancelled && send_cancelled(); },
        []() { return std::chrono::steady_clock::now(); },
        budget
      );
    }
  }  // namespace

  // Use UDP segmentation offload if it is supported by the OS. If the NIC is capable, this will use
  // hardware acceleration to reduce CPU usage. Support for USO was introduced in Windows 10 20H1.
  bool send_batch(batched_send_info_t &send_info) {
    send_info.allow_fallback = false;
    WSAMSG msg;

    // Convert the target address into a SOCKADDR
    SOCKADDR_IN taddr_v4;
    SOCKADDR_IN6 taddr_v6;
    if (send_info.target_address.is_v6()) {
      taddr_v6 = to_sockaddr(send_info.target_address.to_v6(), send_info.target_port);

      msg.name = (PSOCKADDR) &taddr_v6;
      msg.namelen = sizeof(taddr_v6);
    } else {
      taddr_v4 = to_sockaddr(send_info.target_address.to_v4(), send_info.target_port);

      msg.name = (PSOCKADDR) &taddr_v4;
      msg.namelen = sizeof(taddr_v4);
    }

    const bool has_headers = send_info.headers && send_info.header_size != 0;
    auto const max_bufs_per_msg = send_info.payload_buffers.size() + (has_headers ? 1 : 0);

    std::vector<WSABUF> bufs((has_headers ? send_info.block_count : 1) * max_bufs_per_msg);
    DWORD bufcount = 0;
    if (has_headers) {
      // Interleave buffers for headers and payloads
      for (auto i = 0; i < send_info.block_count; i++) {
        bufs[bufcount].buf = (char *) &send_info.headers[(send_info.block_offset + i) * send_info.header_size];
        bufs[bufcount].len = send_info.header_size;
        bufcount++;
        auto payload_desc = send_info.buffer_for_payload_offset((send_info.block_offset + i) * send_info.payload_size);
        bufs[bufcount].buf = (char *) payload_desc.buffer;
        bufs[bufcount].len = send_info.payload_size;
        bufcount++;
      }
    } else {
      // Translate buffer descriptors into WSABUFs
      auto payload_offset = send_info.block_offset * send_info.payload_size;
      auto payload_length = payload_offset + (send_info.block_count * send_info.payload_size);
      while (payload_offset < payload_length) {
        auto payload_desc = send_info.buffer_for_payload_offset(payload_offset);
        bufs[bufcount].buf = (char *) payload_desc.buffer;
        bufs[bufcount].len = std::min(payload_desc.size, payload_length - payload_offset);
        payload_offset += bufs[bufcount].len;
        bufcount++;
      }
    }

    msg.lpBuffers = bufs.data();
    msg.dwBufferCount = bufcount;
    msg.dwFlags = 0;

    // At most, one DWORD option and one PKTINFO option
    char cmbuf[WSA_CMSG_SPACE(sizeof(DWORD)) + std::max(WSA_CMSG_SPACE(sizeof(IN6_PKTINFO)), WSA_CMSG_SPACE(sizeof(IN_PKTINFO)))] = {};
    ULONG cmbuflen = 0;

    msg.Control.buf = cmbuf;
    msg.Control.len = sizeof(cmbuf);

    auto cm = WSA_CMSG_FIRSTHDR(&msg);
    if (send_info.source_address.is_v6()) {
      IN6_PKTINFO pktInfo;

      SOCKADDR_IN6 saddr_v6 = to_sockaddr(send_info.source_address.to_v6(), 0);
      pktInfo.ipi6_addr = saddr_v6.sin6_addr;
      pktInfo.ipi6_ifindex = 0;

      cmbuflen += WSA_CMSG_SPACE(sizeof(pktInfo));

      cm->cmsg_level = IPPROTO_IPV6;
      cm->cmsg_type = IPV6_PKTINFO;
      cm->cmsg_len = WSA_CMSG_LEN(sizeof(pktInfo));
      memcpy(WSA_CMSG_DATA(cm), &pktInfo, sizeof(pktInfo));
    } else {
      IN_PKTINFO pktInfo;

      SOCKADDR_IN saddr_v4 = to_sockaddr(send_info.source_address.to_v4(), 0);
      pktInfo.ipi_addr = saddr_v4.sin_addr;
      pktInfo.ipi_ifindex = 0;

      cmbuflen += WSA_CMSG_SPACE(sizeof(pktInfo));

      cm->cmsg_level = IPPROTO_IP;
      cm->cmsg_type = IP_PKTINFO;
      cm->cmsg_len = WSA_CMSG_LEN(sizeof(pktInfo));
      memcpy(WSA_CMSG_DATA(cm), &pktInfo, sizeof(pktInfo));
    }

    if (send_info.block_count > 1) {
      cmbuflen += WSA_CMSG_SPACE(sizeof(DWORD));

      cm = WSA_CMSG_NXTHDR(&msg, cm);
      cm->cmsg_level = IPPROTO_UDP;
      cm->cmsg_type = UDP_SEND_MSG_SIZE;
      cm->cmsg_len = WSA_CMSG_LEN(sizeof(DWORD));
      *((DWORD *) WSA_CMSG_DATA(cm)) = send_info.header_size + send_info.payload_size;
    }

    msg.Control.len = cmbuflen;

    const auto result = send_udp_message((SOCKET) send_info.native_socket, msg, send_info.send_cancelled);
    const auto winerr = result.error;
    send_info.socket_error = winerr;
    send_info.segmented_send_would_block = udp_send_retry::segmented_send_would_block(result, send_info.block_count > 1);
    if (winerr == 0) {
      return true;
    }
    if (result.cancelled) {
      return false;
    }

    send_info.allow_fallback = udp_send_retry::offload_fallback_error(
      winerr, send_info.block_count > 1, send_info.header_size + send_info.payload_size, send_info.target_address.is_v6()
    );
    // Keep batch warnings visible even when fallback debug messages are filtered.
    struct failure_log_t {
      std::chrono::steady_clock::time_point next_report {};
      std::uint64_t failed_batches = 0;
    };
    thread_local failure_log_t fallback_log;
    thread_local failure_log_t warning_log;
    auto &failure_log = send_info.allow_fallback ? fallback_log : warning_log;
    ++failure_log.failed_batches;
    const auto now = std::chrono::steady_clock::now();
    if (now >= failure_log.next_report) {
      BOOST_LOG(send_info.allow_fallback ? debug : warning) << "WSASendMsg() batch failed: "sv << winerr
                         << "; packets="sv << send_info.block_count
                         << "; bytes="sv << send_info.block_count * (send_info.header_size + send_info.payload_size)
                         << "; failed batches since previous report="sv << failure_log.failed_batches
                         << (send_info.allow_fallback ? "; falling back to individual sends"sv : "; batch was not sent"sv);
      failure_log.failed_batches = 0;
      failure_log.next_report = now + 5s;
    }
    return false;
  }

  bool send(send_info_t &send_info) {
    WSAMSG msg;

    // Convert the target address into a SOCKADDR
    SOCKADDR_IN taddr_v4;
    SOCKADDR_IN6 taddr_v6;
    if (send_info.target_address.is_v6()) {
      taddr_v6 = to_sockaddr(send_info.target_address.to_v6(), send_info.target_port);

      msg.name = (PSOCKADDR) &taddr_v6;
      msg.namelen = sizeof(taddr_v6);
    } else {
      taddr_v4 = to_sockaddr(send_info.target_address.to_v4(), send_info.target_port);

      msg.name = (PSOCKADDR) &taddr_v4;
      msg.namelen = sizeof(taddr_v4);
    }

    WSABUF bufs[2];
    DWORD bufcount = 0;
    if (send_info.header) {
      bufs[bufcount].buf = (char *) send_info.header;
      bufs[bufcount].len = send_info.header_size;
      bufcount++;
    }
    bufs[bufcount].buf = (char *) send_info.payload;
    bufs[bufcount].len = send_info.payload_size;
    bufcount++;

    msg.lpBuffers = bufs;
    msg.dwBufferCount = bufcount;
    msg.dwFlags = 0;

    char cmbuf[std::max(WSA_CMSG_SPACE(sizeof(IN6_PKTINFO)), WSA_CMSG_SPACE(sizeof(IN_PKTINFO)))] = {};
    ULONG cmbuflen = 0;

    msg.Control.buf = cmbuf;
    msg.Control.len = sizeof(cmbuf);

    auto cm = WSA_CMSG_FIRSTHDR(&msg);
    if (send_info.source_address.is_v6()) {
      IN6_PKTINFO pktInfo;

      SOCKADDR_IN6 saddr_v6 = to_sockaddr(send_info.source_address.to_v6(), 0);
      pktInfo.ipi6_addr = saddr_v6.sin6_addr;
      pktInfo.ipi6_ifindex = 0;

      cmbuflen += WSA_CMSG_SPACE(sizeof(pktInfo));

      cm->cmsg_level = IPPROTO_IPV6;
      cm->cmsg_type = IPV6_PKTINFO;
      cm->cmsg_len = WSA_CMSG_LEN(sizeof(pktInfo));
      memcpy(WSA_CMSG_DATA(cm), &pktInfo, sizeof(pktInfo));
    } else {
      IN_PKTINFO pktInfo;

      SOCKADDR_IN saddr_v4 = to_sockaddr(send_info.source_address.to_v4(), 0);
      pktInfo.ipi_addr = saddr_v4.sin_addr;
      pktInfo.ipi_ifindex = 0;

      cmbuflen += WSA_CMSG_SPACE(sizeof(pktInfo));

      cm->cmsg_level = IPPROTO_IP;
      cm->cmsg_type = IP_PKTINFO;
      cm->cmsg_len = WSA_CMSG_LEN(sizeof(pktInfo));
      memcpy(WSA_CMSG_DATA(cm), &pktInfo, sizeof(pktInfo));
    }

    msg.Control.len = cmbuflen;

    const auto budget = send_info.retry_on_pressure ? udp_send_retry::retry_budget : std::chrono::milliseconds {0};
    const auto result = send_udp_message((SOCKET) send_info.native_socket, msg, send_info.send_cancelled, budget);
    send_info.socket_error = result.error;
    if (result.cancelled) {
      return false;
    }
    const auto winerr = result.error;
    if (winerr != 0) {
      // A session stuck in a bad state fails every FEC shard of every frame,
      // which used to flood the log with thousands of identical lines and
      // drown out the actual failure. Log the first occurrence, then a
      // suppressed-count summary at most once per 5 seconds.
      static std::atomic<std::int64_t> last_log_tick {std::numeric_limits<std::int64_t>::min()};
      static std::atomic<std::uint64_t> suppressed_count {0};
      const auto now_tick = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
      auto last = last_log_tick.load(std::memory_order_relaxed);
      if ((last == std::numeric_limits<std::int64_t>::min() || now_tick - last >= 5) &&
          last_log_tick.compare_exchange_strong(last, now_tick, std::memory_order_relaxed)) {
        const auto suppressed = suppressed_count.exchange(0, std::memory_order_relaxed);
        BOOST_LOG(warning) << "WSASendMsg() failed: "sv << winerr
                           << (suppressed ? " (" + std::to_string(suppressed) + " similar failures suppressed)" : std::string {});
      } else {
        suppressed_count.fetch_add(1, std::memory_order_relaxed);
      }
      return false;
    }

    return true;
  }

  class qos_t: public deinit_t {
  public:
    qos_t(QOS_FLOWID flow_id):
        flow_id(flow_id) {
    }

    virtual ~qos_t() {
      if (!fn_QOSRemoveSocketFromFlow(qos_handle, (SOCKET) nullptr, flow_id, 0)) {
        auto winerr = GetLastError();
        BOOST_LOG(warning) << "QOSRemoveSocketFromFlow() failed: "sv << winerr;
      }
    }

  private:
    QOS_FLOWID flow_id;
  };

  /**
   * @brief Enables QoS on the given socket for traffic to the specified destination.
   * @param native_socket The native socket handle.
   * @param address The destination address for traffic sent on this socket.
   * @param port The destination port for traffic sent on this socket.
   * @param data_type The type of traffic sent on this socket.
   * @param dscp_tagging Specifies whether to enable DSCP tagging on outgoing traffic.
   */
  std::unique_ptr<deinit_t> enable_socket_qos(uintptr_t native_socket, boost::asio::ip::address &address, uint16_t port, qos_data_type_e data_type, bool dscp_tagging) {
    SOCKADDR_IN saddr_v4;
    SOCKADDR_IN6 saddr_v6;
    PSOCKADDR dest_addr;
    bool using_connect_hack = false;

    // Windows doesn't support any concept of traffic priority without DSCP tagging
    if (!dscp_tagging) {
      return nullptr;
    }

    static std::once_flag load_qwave_once_flag;
    std::call_once(load_qwave_once_flag, []() {
      // qWAVE is not installed by default on Windows Server, so we load it dynamically
      HMODULE qwave = LoadLibraryExA("qwave.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
      if (!qwave) {
        BOOST_LOG(debug) << "qwave.dll is not available on this OS"sv;
        return;
      }

      fn_QOSCreateHandle = (decltype(fn_QOSCreateHandle)) GetProcAddress(qwave, "QOSCreateHandle");
      fn_QOSAddSocketToFlow = (decltype(fn_QOSAddSocketToFlow)) GetProcAddress(qwave, "QOSAddSocketToFlow");
      fn_QOSRemoveSocketFromFlow = (decltype(fn_QOSRemoveSocketFromFlow)) GetProcAddress(qwave, "QOSRemoveSocketFromFlow");

      if (!fn_QOSCreateHandle || !fn_QOSAddSocketToFlow || !fn_QOSRemoveSocketFromFlow) {
        BOOST_LOG(error) << "qwave.dll is missing exports?"sv;

        fn_QOSCreateHandle = nullptr;
        fn_QOSAddSocketToFlow = nullptr;
        fn_QOSRemoveSocketFromFlow = nullptr;

        FreeLibrary(qwave);
        return;
      }

      QOS_VERSION qos_version {1, 0};
      if (!fn_QOSCreateHandle(&qos_version, &qos_handle)) {
        auto winerr = GetLastError();
        BOOST_LOG(warning) << "QOSCreateHandle() failed: "sv << winerr;
        return;
      }
    });

    // If qWAVE is unavailable, just return
    if (!fn_QOSAddSocketToFlow || !qos_handle) {
      return nullptr;
    }

    auto disconnect_fg = util::fail_guard([&]() {
      if (using_connect_hack) {
        SOCKADDR_IN6 empty = {};
        empty.sin6_family = AF_INET6;
        if (connect((SOCKET) native_socket, (PSOCKADDR) &empty, sizeof(empty)) < 0) {
          auto wsaerr = WSAGetLastError();
          BOOST_LOG(error) << "qWAVE dual-stack workaround failed: "sv << wsaerr;
        }
      }
    });

    if (address.is_v6()) {
      auto address_v6 = address.to_v6();

      saddr_v6 = to_sockaddr(address_v6, port);
      dest_addr = (PSOCKADDR) &saddr_v6;

      // qWAVE doesn't properly support IPv4-mapped IPv6 addresses, nor does it
      // correctly support IPv4 addresses on a dual-stack socket (despite MSDN's
      // claims to the contrary). To get proper QoS tagging when hosting in dual
      // stack mode, we will temporarily connect() the socket to allow qWAVE to
      // successfully initialize a flow, then disconnect it again so WSASendMsg()
      // works later on.
      if (address_v6.is_v4_mapped()) {
        if (connect((SOCKET) native_socket, (PSOCKADDR) &saddr_v6, sizeof(saddr_v6)) < 0) {
          auto wsaerr = WSAGetLastError();
          BOOST_LOG(error) << "qWAVE dual-stack workaround failed: "sv << wsaerr;
        } else {
          BOOST_LOG(debug) << "Using qWAVE connect() workaround for QoS tagging"sv;
          using_connect_hack = true;
          dest_addr = nullptr;
        }
      }
    } else {
      saddr_v4 = to_sockaddr(address.to_v4(), port);
      dest_addr = (PSOCKADDR) &saddr_v4;
    }

    QOS_TRAFFIC_TYPE traffic_type;
    switch (data_type) {
      case qos_data_type_e::audio:
        traffic_type = QOSTrafficTypeVoice;
        break;
      case qos_data_type_e::video:
        traffic_type = QOSTrafficTypeAudioVideo;
        break;
      default:
        BOOST_LOG(error) << "Unknown traffic type: "sv << (int) data_type;
        return nullptr;
    }

    QOS_FLOWID flow_id = 0;
    if (!fn_QOSAddSocketToFlow(qos_handle, (SOCKET) native_socket, dest_addr, traffic_type, QOS_NON_ADAPTIVE_FLOW, &flow_id)) {
      auto winerr = GetLastError();
      BOOST_LOG(warning) << "QOSAddSocketToFlow() failed: "sv << winerr;
      return nullptr;
    }

    return std::make_unique<qos_t>(flow_id);
  }

  int64_t qpc_counter() {
    LARGE_INTEGER performance_counter;
    if (QueryPerformanceCounter(&performance_counter)) {
      return performance_counter.QuadPart;
    }
    return 0;
  }

  std::chrono::nanoseconds qpc_time_difference(int64_t performance_counter1, int64_t performance_counter2) {
    auto get_frequency = []() {
      LARGE_INTEGER frequency;
      frequency.QuadPart = 0;
      QueryPerformanceFrequency(&frequency);
      return frequency.QuadPart;
    };
    static const int64_t frequency = get_frequency();
    if (frequency > 0) {
      const int64_t ticks = performance_counter1 - performance_counter2;
      const bool negative = ticks < 0;
      const uint64_t abs_ticks =
        negative ? static_cast<uint64_t>(-(ticks + 1)) + 1 : static_cast<uint64_t>(ticks);
      const auto seconds = abs_ticks / static_cast<uint64_t>(frequency);
      const auto remainder = abs_ticks % static_cast<uint64_t>(frequency);
      auto nanos = seconds * static_cast<uint64_t>(std::nano::den) +
                   (remainder * static_cast<uint64_t>(std::nano::den)) / static_cast<uint64_t>(frequency);
      constexpr uint64_t max_nanos = static_cast<uint64_t>((std::numeric_limits<int64_t>::max)());
      if (nanos > max_nanos) {
        nanos = max_nanos;
      }
      const auto signed_nanos =
        static_cast<int64_t>(negative ? -static_cast<int64_t>(nanos) : static_cast<int64_t>(nanos));
      return std::chrono::nanoseconds {signed_nanos};
    }
    return {};
  }

  std::string get_host_name() {
    services::function_host_name_provider_t provider {[]() -> std::optional<std::string> {
      WCHAR hostname[256];
      if (GetHostNameW(hostname, ARRAYSIZE(hostname)) == SOCKET_ERROR) {
        BOOST_LOG(error) << "GetHostNameW() failed: "sv << WSAGetLastError();
        return std::nullopt;
      }
      return utf_utils::to_utf8(hostname);
    }};
    return services::host_name_or(provider, "Apollo");
  }

  namespace {
    struct enumerated_adapter_t {
      DXGI_ADAPTER_DESC1 desc {};
      std::optional<std::string> pnp_id;
    };

    struct adapter_enumeration_t {
      std::vector<enumerated_adapter_t> adapters;
      bool enumeration_complete = true;
      bool identity_complete = true;
    };

    std::optional<std::string> query_adapter_pnp_id(const LUID &adapter_luid) {
      DISPLAYCONFIG_ADAPTER_NAME adapter_name {};
      adapter_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME;
      adapter_name.header.size = sizeof(adapter_name);
      adapter_name.header.adapterId = adapter_luid;
      adapter_name.header.id = 0;
      if (DisplayConfigGetDeviceInfo(&adapter_name.header) != ERROR_SUCCESS ||
          adapter_name.adapterDevicePath[0] == L'\0' ||
          std::find(
            std::begin(adapter_name.adapterDevicePath),
            std::end(adapter_name.adapterDevicePath),
            L'\0'
          ) == std::end(adapter_name.adapterDevicePath)) {
        return std::nullopt;
      }

      HDEVINFO device_info_set = SetupDiCreateDeviceInfoList(nullptr, nullptr);
      if (device_info_set == INVALID_HANDLE_VALUE) {
        return std::nullopt;
      }
      const auto destroy_device_info_set = util::fail_guard([&]() {
        SetupDiDestroyDeviceInfoList(device_info_set);
      });

      SP_DEVICE_INTERFACE_DATA interface_data {};
      interface_data.cbSize = sizeof(interface_data);
      if (!SetupDiOpenDeviceInterfaceW(
            device_info_set,
            adapter_name.adapterDevicePath,
            0,
            &interface_data
          )) {
        return std::nullopt;
      }

      DWORD detail_size = 0;
      SetLastError(ERROR_SUCCESS);
      if (SetupDiGetDeviceInterfaceDetailW(
            device_info_set,
            &interface_data,
            nullptr,
            0,
            &detail_size,
            nullptr
          ) ||
          GetLastError() != ERROR_INSUFFICIENT_BUFFER ||
          detail_size < offsetof(SP_DEVICE_INTERFACE_DETAIL_DATA_W, DevicePath) + sizeof(wchar_t)) {
        return std::nullopt;
      }

      // SetupAPI requires an aligned variable-sized detail structure. Leave
      // enough headroom for std::align() instead of relying on byte-vector
      // element alignment.
      std::vector<std::byte> detail_storage(
        static_cast<std::size_t>(detail_size) +
        alignof(SP_DEVICE_INTERFACE_DETAIL_DATA_W) - 1
      );
      void *detail_pointer = detail_storage.data();
      std::size_t detail_space = detail_storage.size();
      if (!std::align(
            alignof(SP_DEVICE_INTERFACE_DETAIL_DATA_W),
            static_cast<std::size_t>(detail_size),
            detail_pointer,
            detail_space
          )) {
        return std::nullopt;
      }

      auto *detail = static_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W *>(detail_pointer);
      detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
      SP_DEVINFO_DATA device_info {};
      device_info.cbSize = sizeof(device_info);
      if (!SetupDiGetDeviceInterfaceDetailW(
            device_info_set,
            &interface_data,
            detail,
            detail_size,
            nullptr,
            &device_info
          )) {
        return std::nullopt;
      }

      const auto path_character_count =
        (static_cast<std::size_t>(detail_size) -
         offsetof(SP_DEVICE_INTERFACE_DETAIL_DATA_W, DevicePath)) /
        sizeof(wchar_t);
      if (std::find(
            detail->DevicePath,
            detail->DevicePath + path_character_count,
            L'\0'
          ) == detail->DevicePath + path_character_count) {
        return std::nullopt;
      }

      DWORD instance_id_size = 0;
      SetLastError(ERROR_SUCCESS);
      if (SetupDiGetDeviceInstanceIdW(
            device_info_set,
            &device_info,
            nullptr,
            0,
            &instance_id_size
          ) ||
          GetLastError() != ERROR_INSUFFICIENT_BUFFER ||
          instance_id_size < 2) {
        return std::nullopt;
      }

      std::vector<wchar_t> instance_id(instance_id_size, L'\0');
      if (!SetupDiGetDeviceInstanceIdW(
            device_info_set,
            &device_info,
            instance_id.data(),
            instance_id_size,
            nullptr
          )) {
        return std::nullopt;
      }

      const auto terminator = std::find(instance_id.begin(), instance_id.end(), L'\0');
      if (terminator == instance_id.begin() || terminator == instance_id.end()) {
        return std::nullopt;
      }

      auto result = to_utf8(std::wstring(instance_id.begin(), terminator));
      if (result.empty()) {
        return std::nullopt;
      }
      return result;
    }

    adapter_enumeration_t enumerate_dxgi_adapters() {
      adapter_enumeration_t result;

      Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
      if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf())))) {
        result.enumeration_complete = false;
        result.identity_complete = false;
        return result;
      }

      for (UINT index = 0;; ++index) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
        const HRESULT enum_result = factory->EnumAdapters1(index, adapter.GetAddressOf());
        if (enum_result == DXGI_ERROR_NOT_FOUND) {
          break;
        }
        if (FAILED(enum_result) || !adapter) {
          result.enumeration_complete = false;
          result.identity_complete = false;
          break;
        }

        DXGI_ADAPTER_DESC1 desc {};
        if (FAILED(adapter->GetDesc1(&desc))) {
          result.enumeration_complete = false;
          result.identity_complete = false;
          continue;
        }
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
          continue;
        }

        auto pnp_id = query_adapter_pnp_id(desc.AdapterLuid);
        if (!pnp_id) {
          result.identity_complete = false;
        }
        result.adapters.push_back(enumerated_adapter_t {
          .desc = desc,
          .pnp_id = std::move(pnp_id),
        });
      }

      return result;
    }

    adapter_resolution_t resolved_adapter(const enumerated_adapter_t &adapter) {
      return adapter_resolution_t {
        .status = adapter_resolution_status_e::resolved,
        .luid = adapter.desc.AdapterLuid,
        .description = to_utf8(adapter.desc.Description),
        .pnp_id = adapter.pnp_id.value_or(std::string {}),
        .vendor_id = adapter.desc.VendorId,
        .dedicated_video_memory = adapter.desc.DedicatedVideoMemory,
        .shared_system_memory = adapter.desc.SharedSystemMemory,
      };
    }
  }  // namespace

  std::vector<gpu_info_t> enumerate_gpus() {
    std::vector<gpu_info_t> result;

    for (const auto &adapter : enumerate_dxgi_adapters().adapters) {
      gpu_info_t info {};
      info.description = to_utf8(adapter.desc.Description);
      info.pnp_id = adapter.pnp_id.value_or(std::string {});
      info.vendor_id = adapter.desc.VendorId;
      info.device_id = adapter.desc.DeviceId;
      info.dedicated_video_memory = adapter.desc.DedicatedVideoMemory;
      result.emplace_back(std::move(info));
    }

    return result;
  }

  bool has_nvidia_gpu() {
    constexpr std::uint32_t NVIDIA_VENDOR_ID = 0x10DE;
    for (const auto &gpu : enumerate_gpus()) {
      if (gpu.vendor_id == NVIDIA_VENDOR_ID) {
        return true;
      }
    }
    return false;
  }

  adapter_resolution_t resolve_adapter(
    const std::string_view adapter_name,
    const std::string_view adapter_pnp_id
  ) {
    if (adapter_name.empty() && adapter_pnp_id.empty()) {
      return adapter_resolution_t {
        .status = adapter_resolution_status_e::automatic,
      };
    }
    const auto enumeration = enumerate_dxgi_adapters();
    if (adapter_pnp_id.empty()) {
      const auto wanted_name = from_utf8(std::string(adapter_name));
      for (const auto &adapter : enumeration.adapters) {
        if (std::wstring_view(adapter.desc.Description) == wanted_name) {
          return resolved_adapter(adapter);
        }
      }
      return adapter_resolution_t {
        .status = enumeration.enumeration_complete ?
                    adapter_resolution_status_e::not_found :
                    adapter_resolution_status_e::unknown,
      };
    }

    const enumerated_adapter_t *match = nullptr;
    std::size_t match_count = 0;
    bool identity_unknown =
      !enumeration.enumeration_complete ||
      !enumeration.identity_complete;
    for (const auto &adapter : enumeration.adapters) {
      if (!adapter.pnp_id) {
        identity_unknown = true;
        continue;
      }
      if (!boost::iequals(*adapter.pnp_id, adapter_pnp_id)) {
        continue;
      }
      ++match_count;
      if (!match) {
        match = &adapter;
      }
    }

    if (match_count > 1) {
      return adapter_resolution_t {
        .status = adapter_resolution_status_e::ambiguous,
      };
    }
    if (match_count == 1 && match) {
      // A unique exact match is conclusive even if another adapter failed an
      // unrelated identity query or enumeration ended incompletely.
      return resolved_adapter(*match);
    }
    if (identity_unknown) {
      return adapter_resolution_t {
        .status = adapter_resolution_status_e::unknown,
      };
    }
    return adapter_resolution_t {
      .status = adapter_resolution_status_e::not_found,
    };
  }

  adapter_resolution_t resolve_output_adapter(const std::string_view output_name) {
    if (output_name.empty()) {
      return adapter_resolution_t {
        .status = adapter_resolution_status_e::not_found,
      };
    }

    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf())))) {
      return adapter_resolution_t {
        .status = adapter_resolution_status_e::unknown,
      };
    }

    const auto wanted_output = from_utf8(std::string(output_name));
    bool enumeration_incomplete = false;
    for (UINT adapter_index = 0;; ++adapter_index) {
      Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
      const auto adapter_status = factory->EnumAdapters1(adapter_index, adapter.GetAddressOf());
      if (adapter_status == DXGI_ERROR_NOT_FOUND) {
        break;
      }
      if (FAILED(adapter_status) || !adapter) {
        enumeration_incomplete = true;
        break;
      }

      DXGI_ADAPTER_DESC1 adapter_desc {};
      if (FAILED(adapter->GetDesc1(&adapter_desc))) {
        enumeration_incomplete = true;
        continue;
      }
      if (adapter_desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
        continue;
      }

      for (UINT output_index = 0;; ++output_index) {
        Microsoft::WRL::ComPtr<IDXGIOutput> output;
        const auto output_status = adapter->EnumOutputs(output_index, output.GetAddressOf());
        if (output_status == DXGI_ERROR_NOT_FOUND) {
          break;
        }
        if (FAILED(output_status) || !output) {
          enumeration_incomplete = true;
          break;
        }

        DXGI_OUTPUT_DESC output_desc {};
        if (FAILED(output->GetDesc(&output_desc))) {
          enumeration_incomplete = true;
          continue;
        }
        if (_wcsicmp(output_desc.DeviceName, wanted_output.c_str()) != 0) {
          continue;
        }

        return adapter_resolution_t {
          .status = adapter_resolution_status_e::resolved,
          .luid = adapter_desc.AdapterLuid,
          .description = to_utf8(adapter_desc.Description),
          .pnp_id = query_adapter_pnp_id(adapter_desc.AdapterLuid).value_or(std::string {}),
          .vendor_id = adapter_desc.VendorId,
          .dedicated_video_memory = adapter_desc.DedicatedVideoMemory,
          .shared_system_memory = adapter_desc.SharedSystemMemory,
        };
      }
    }

    return adapter_resolution_t {
      .status = enumeration_incomplete ?
                  adapter_resolution_status_e::unknown :
                  adapter_resolution_status_e::not_found,
    };
  }

  adapter_resolution_t resolve_preferred_render_adapter(
    const std::string_view adapter_name,
    const std::string_view adapter_pnp_id
  ) {
    if (!adapter_name.empty() || !adapter_pnp_id.empty()) {
      return resolve_adapter(adapter_name, adapter_pnp_id);
    }

    const auto enumeration = enumerate_dxgi_adapters();
    if (!enumeration.enumeration_complete) {
      return adapter_resolution_t {
        .status = adapter_resolution_status_e::unknown,
      };
    }

    const enumerated_adapter_t *best = nullptr;
    for (const auto &adapter : enumeration.adapters) {
      if (!best ||
          adapter.desc.DedicatedVideoMemory > best->desc.DedicatedVideoMemory ||
          (adapter.desc.DedicatedVideoMemory == best->desc.DedicatedVideoMemory &&
           adapter.desc.SharedSystemMemory > best->desc.SharedSystemMemory)) {
        best = &adapter;
      }
    }
    if (!best) {
      return adapter_resolution_t {
        .status = adapter_resolution_status_e::not_found,
      };
    }
    return resolved_adapter(*best);
  }

  std::string_view adapter_resolution_status_name(const adapter_resolution_status_e status) {
    switch (status) {
      case adapter_resolution_status_e::automatic:
        return "automatic";
      case adapter_resolution_status_e::resolved:
        return "resolved";
      case adapter_resolution_status_e::not_found:
        return "not-found";
      case adapter_resolution_status_e::unknown:
        return "unknown";
      case adapter_resolution_status_e::ambiguous:
        return "ambiguous";
    }
    return "unknown";
  }

  bool adapter_luid_equal(const LUID &lhs, const LUID &rhs) {
    return lhs.LowPart == rhs.LowPart && lhs.HighPart == rhs.HighPart;
  }

  adapter_output_match_e adapter_drives_any_output(
    const LUID &adapter_luid,
    const std::vector<std::string> &output_names
  ) {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    LONG query_result = ERROR_INSUFFICIENT_BUFFER;
    constexpr int max_query_attempts = 3;
    for (int attempt = 0; attempt < max_query_attempts && query_result == ERROR_INSUFFICIENT_BUFFER; ++attempt) {
      UINT32 path_count = 0;
      UINT32 mode_count = 0;
      if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS) {
        return adapter_output_match_e::unknown;
      }

      path_count = std::max<UINT32>(path_count, 1);
      mode_count = std::max<UINT32>(mode_count, 1);
      paths.resize(path_count);
      modes.resize(mode_count);
      query_result = QueryDisplayConfig(
        QDC_ONLY_ACTIVE_PATHS,
        &path_count,
        paths.data(),
        &mode_count,
        modes.data(),
        nullptr
      );
      if (query_result == ERROR_SUCCESS) {
        paths.resize(path_count);
      }
    }
    if (query_result != ERROR_SUCCESS) {
      return adapter_output_match_e::unknown;
    }

    bool relevant_name_query_failed = false;
    for (const auto &path : paths) {
      // targetInfo is the physical output owner. sourceInfo is used only to
      // recover the GDI display name exposed by display enumeration.
      if (!adapter_luid_equal(path.targetInfo.adapterId, adapter_luid)) {
        continue;
      }
      if (output_names.empty()) {
        return adapter_output_match_e::match;
      }

      DISPLAYCONFIG_SOURCE_DEVICE_NAME source_name {};
      source_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
      source_name.header.size = sizeof(source_name);
      source_name.header.adapterId = path.sourceInfo.adapterId;
      source_name.header.id = path.sourceInfo.id;
      if (DisplayConfigGetDeviceInfo(&source_name.header) != ERROR_SUCCESS ||
          source_name.viewGdiDeviceName[0] == L'\0' ||
          std::find(
            std::begin(source_name.viewGdiDeviceName),
            std::end(source_name.viewGdiDeviceName),
            L'\0'
          ) == std::end(source_name.viewGdiDeviceName)) {
        relevant_name_query_failed = true;
        continue;
      }

      const auto device_name_end = std::find(
        std::begin(source_name.viewGdiDeviceName),
        std::end(source_name.viewGdiDeviceName),
        L'\0'
      );
      const auto device_name = to_utf8(std::wstring(
        std::begin(source_name.viewGdiDeviceName),
        device_name_end
      ));
      if (device_name.empty()) {
        relevant_name_query_failed = true;
        continue;
      }
      if (std::ranges::any_of(output_names, [&](const auto &candidate) {
            return boost::iequals(candidate, device_name);
          })) {
        return adapter_output_match_e::match;
      }
    }

    return relevant_name_query_failed ?
             adapter_output_match_e::unknown :
             adapter_output_match_e::no_match;
  }

  bool configured_capture_adapter_has_output(const std::vector<std::string> &display_names) {
    if (display_names.empty()) {
      return false;
    }
    if (config::video.adapter_name.empty()) {
      return true;
    }

    // These predicates are polled from several places. Log only when their
    // adapter-scoping result changes.
    static std::atomic<int> last_logged_state {-1};
    const auto log_once = [&](const int state, auto &&emit) {
      if (last_logged_state.exchange(state) != state) {
        emit();
      }
    };

    const auto adapter = resolve_adapter(
      config::video.adapter_name,
      config::video.adapter_pnp_id
    );
    if (!adapter) {
      log_once(2, [&]() {
        BOOST_LOG(warning)
          << "Configured capture adapter identity could not be resolved (status="
          << adapter_resolution_status_name(adapter.status)
          << "); treating active physical displays as present rather than creating a virtual display on an arbitrary GPU.";
      });
      return true;
    }

    const auto output_match = adapter_drives_any_output(*adapter.luid, display_names);
    if (output_match == adapter_output_match_e::unknown) {
      log_once(3, [&]() {
        BOOST_LOG(warning)
          << "Could not determine whether configured capture adapter '"
          << adapter.description
          << "' drives an active physical display; preserving the physical-display result.";
      });
      return true;
    }
    if (output_match == adapter_output_match_e::no_match) {
      log_once(0, [&]() {
        BOOST_LOG(info)
          << "Active physical display(s) belong to a different GPU than configured capture adapter '"
          << adapter.description
          << "'. Treating this host as displayless so virtual-display creation can submit the configured render-adapter request.";
      });
      return false;
    }

    log_once(1, [&]() {
      BOOST_LOG(debug) << "Configured capture adapter '" << adapter.description << "' drives an active physical display.";
    });
    return true;
  }

  windows_version_info_t query_windows_version() {
    windows_version_info_t info {};

    HKEY key = nullptr;
    const auto close_key = util::fail_guard([&]() {
      if (key) {
        RegCloseKey(key);
        key = nullptr;
      }
    });

    if (RegOpenKeyExW(
          HKEY_LOCAL_MACHINE,
          L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",
          0,
          KEY_READ | KEY_WOW64_64KEY,
          &key
        ) == ERROR_SUCCESS) {
      auto read_string = [&](const wchar_t *value_name) -> std::string {
        if (!key) {
          return {};
        }
        DWORD type = 0;
        DWORD size = 0;
        LONG status = RegGetValueW(key, nullptr, value_name, RRF_RT_REG_SZ, &type, nullptr, &size);
        if (status != ERROR_SUCCESS || size == 0) {
          return {};
        }
        std::vector<wchar_t> buffer(size / sizeof(wchar_t));
        status = RegGetValueW(key, nullptr, value_name, RRF_RT_REG_SZ, &type, buffer.data(), &size);
        if (status != ERROR_SUCCESS || buffer.empty()) {
          return {};
        }
        if (buffer.back() == L'\0') {
          buffer.pop_back();
        }
        return to_utf8(std::wstring(buffer.begin(), buffer.end()));
      };

      info.display_version = read_string(L"DisplayVersion");
      info.release_id = read_string(L"ReleaseId");
      info.product_name = read_string(L"ProductName");
      info.current_build = read_string(L"CurrentBuild");
      if (info.current_build.empty()) {
        info.current_build = read_string(L"CurrentBuildNumber");
      }

      auto build_number_str = read_string(L"CurrentBuildNumber");
      if (!build_number_str.empty()) {
        try {
          info.build_number = static_cast<std::uint32_t>(std::stoul(build_number_str));
        } catch (...) {
          info.build_number.reset();
        }
      }
    }

    RTL_OSVERSIONINFOW version_info {};
    version_info.dwOSVersionInfoSize = sizeof(version_info);
    if (NT_SUCCESS(RtlGetVersion(&version_info))) {
      info.major_version = version_info.dwMajorVersion;
      info.minor_version = version_info.dwMinorVersion;
      if (!info.build_number) {
        info.build_number = version_info.dwBuildNumber;
      }
      if (info.current_build.empty() && info.build_number) {
        info.current_build = std::to_string(*info.build_number);
      }
    }

    return info;
  }

  bool is_windows_11_or_later() {
    // Windows 11 shipped as build 22000; treat an unreadable build number as Windows 11
    // so feature defaults aren't downgraded on a fluke.
    static const bool result = []() {
      const auto version = query_windows_version();
      return !version.build_number.has_value() || *version.build_number >= 22000;
    }();
    return result;
  }

  class win32_high_precision_timer: public high_precision_timer {
  public:
    win32_high_precision_timer() {
      // Use CREATE_WAITABLE_TIMER_HIGH_RESOLUTION if supported (Windows 10 1809+)
      timer = CreateWaitableTimerEx(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
      if (!timer) {
        timer = CreateWaitableTimerEx(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
        if (!timer) {
          BOOST_LOG(error) << "Unable to create high_precision_timer, CreateWaitableTimerEx() failed: " << GetLastError();
        }
      }
    }

    ~win32_high_precision_timer() {
      if (timer) {
        CloseHandle(timer);
      }
    }

    void sleep_for(const std::chrono::nanoseconds &duration) override {
      if (!timer) {
        BOOST_LOG(error) << "Attempting high_precision_timer::sleep_for() with uninitialized timer";
        return;
      }
      if (duration < 0s) {
        BOOST_LOG(error) << "Attempting high_precision_timer::sleep_for() with negative duration";
        return;
      }
      if (duration > 5s) {
        BOOST_LOG(error) << "Attempting high_precision_timer::sleep_for() with unexpectedly large duration (>5s)";
        return;
      }
      if (duration == 0s) {
        return;
      }

      LARGE_INTEGER due_time;
      due_time.QuadPart = -std::max<std::int64_t>(1, (duration.count() + 99) / 100);
      if (!SetWaitableTimer(timer, &due_time, 0, nullptr, nullptr, false)) {
        if (!failure_logged) {
          failure_logged = true;
          BOOST_LOG(error) << "Unable to arm high_precision_timer: " << GetLastError();
        }
        return;
      }
      // A failed timer must not hang a sender or capture thread indefinitely.
      // Scheduling can overshoot a requested interval; this timeout bounds the
      // wait operation rather than promising a strict wall-clock wake-up time.
      const auto timeout_ms = std::chrono::ceil<std::chrono::milliseconds>(duration).count() + 1;
      if (WaitForSingleObject(timer, static_cast<DWORD>(timeout_ms)) == WAIT_FAILED) {
        if (!failure_logged) {
          failure_logged = true;
          BOOST_LOG(error) << "Unable to wait for high_precision_timer: " << GetLastError();
        }
      }
    }

    operator bool() override {
      return timer != nullptr;
    }

  private:
    HANDLE timer = nullptr;
    bool failure_logged = false;
  };

  std::unique_ptr<high_precision_timer> create_high_precision_timer() {
    return std::make_unique<win32_high_precision_timer>();
  }

  std::string
    get_clipboard() {
    auto read = begin_clipboard_read();
    if (auto *retry = std::get_if<clipboard_retry_t>(&read)) {
      std::mutex clipboard_access;
      return finish_clipboard_retry(retry->run(clipboard_access, [] { return true; }));
    }
    return finish_clipboard_retry(std::get<clipboard_retry_result_t>(std::move(read)));
  }

  bool
    set_clipboard(const std::string &content) {
    std::wstring cpContent = utf_utils::from_utf8(ensureCrLf(content));
    return !setClipboardData(cpContent);
  }

  bool getFileVersionInfo(const std::filesystem::path &file_path, std::string &version_str) {
    DWORD handle = 0;
    DWORD size = GetFileVersionInfoSizeW(file_path.wstring().c_str(), &handle);
    if (size == 0) {
      return false;
    }

    std::vector<BYTE> buffer(size);
    if (!GetFileVersionInfoW(file_path.wstring().c_str(), handle, size, buffer.data())) {
      return false;
    }

    VS_FIXEDFILEINFO *file_info = nullptr;
    if (UINT file_info_size = 0; !VerQueryValueW(buffer.data(), L"\\", (LPVOID *) &file_info, &file_info_size)) {
      return false;
    }

    DWORD major = HIWORD(file_info->dwFileVersionMS);
    DWORD minor = LOWORD(file_info->dwFileVersionMS);
    DWORD build = HIWORD(file_info->dwFileVersionLS);
    DWORD revision = LOWORD(file_info->dwFileVersionLS);

    version_str = std::format("{}.{}.{}.{}", major, minor, build, revision);

    return true;
  }

  std::string resolve_render_device() {
    return {};
  }
}  // namespace platf

static std::string ensureCrLf(const std::string &utf8Str) {
  std::string result;
  result.reserve(utf8Str.size() + utf8Str.size() / 2);  // Reserve extra space

  for (size_t i = 0; i < utf8Str.size(); ++i) {
    if (utf8Str[i] == '\n' && (i == 0 || utf8Str[i - 1] != '\r')) {
      result += '\r';  // Add \r before \n if not present
    }
    result += utf8Str[i];  // Always add the current character
  }

  return result;
}

platf::clipboard_read_t platf::begin_clipboard_read(bool known_system_user) {
  struct read_failure_t {
    std::string_view operation;
    DWORD code;
    bool format_absent = false;
  };

  const auto read_text = [](read_failure_t &failure) -> std::optional<std::wstring> {
    SetLastError(ERROR_SUCCESS);
    if (!OpenClipboard(nullptr)) {
      failure = {"OpenClipboard", GetLastError()};
      return std::nullopt;
    }
    auto close_clipboard = util::fail_guard([] {
      CloseClipboard();
    });

    SetLastError(ERROR_SUCCESS);
    HANDLE data = GetClipboardData(CF_UNICODETEXT);
    if (!data) {
      failure = {"GetClipboardData(CF_UNICODETEXT)", GetLastError()};
      // A null handle with no error can still refer to published text.
      if (failure.code == ERROR_SUCCESS) {
        SetLastError(ERROR_SUCCESS);
        failure.format_absent = !IsClipboardFormatAvailable(CF_UNICODETEXT) && GetLastError() == ERROR_SUCCESS;
      }
      return std::nullopt;
    }

    SetLastError(ERROR_SUCCESS);
    const auto *text = static_cast<const wchar_t *>(GlobalLock(data));
    if (!text) {
      failure = {"GlobalLock for clipboard text", GetLastError()};
      return std::nullopt;
    }
    auto unlock_data = util::fail_guard([data] {
      GlobalUnlock(data);
    });
    return std::wstring {text};
  };

  // Retry only prompt failures, since GetClipboardData can fail without a timeout code.
  constexpr auto retry_budget_ms = 50ULL;
  const auto started = GetTickCount64();
  const auto retry_budget_exhausted = [started] {
    return GetTickCount64() - started >= retry_budget_ms;
  };

  read_failure_t failure {};
  if (auto text = read_text(failure)) {
    return clipboard_retry_result_t {std::move(*text), {}};
  }
  const auto first_warning = std::string {failure.operation} + " failed: " + std::to_string(failure.code);
  if (failure.format_absent || failure.code == ERROR_TIMEOUT || failure.code == WAIT_TIMEOUT ||
      retry_budget_exhausted() || (!known_system_user && !platf::is_running_as_system())) {
    return clipboard_retry_result_t {{}, first_warning};
  }

  // Carry diagnostics and UTF-16 text back to the caller so the worker can
  // finish after HTTPS shutdown without using the process logger.
  auto retry = [failure, read_text, first_warning, retry_budget_exhausted](std::mutex &clipboard_access, const std::function<bool()> &can_retry) -> clipboard_retry_result_t {
    if (retry_budget_exhausted() || !can_retry()) {
      return {{}, first_warning};
    }

    // The installer service runs this process as SYSTEM in the console session.
    // Retry as that session's user, even if the active console has since changed.
    DWORD session_id;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session_id)) {
      const auto winerr = GetLastError();
      return {{}, first_warning + ". Could not determine the host session for clipboard read: " + std::to_string(winerr)};
    }
    if (session_id == 0) {
      return {{}, first_warning};
    }

    HANDLE user_token;
    if (!WTSQueryUserToken(session_id, &user_token)) {
      const auto winerr = GetLastError();
      return {{}, first_warning + ". Could not get the host session user for clipboard read: " + std::to_string(winerr)};
    }
    auto close_token = util::fail_guard([user_token] {
      CloseHandle(user_token);
    });
    if (retry_budget_exhausted() || !can_retry()) {
      return {{}, first_warning};
    }

    if (!ImpersonateLoggedOnUser(user_token)) {
      const auto winerr = GetLastError();
      return {{}, first_warning + ". Could not impersonate the host session user for clipboard read: " + std::to_string(winerr)};
    }
    auto revert_user = util::fail_guard([] {
      if (!RevertToSelf()) {
        const auto message = "Failed to revert impersonation after clipboard read: " + std::to_string(GetLastError()) + '\n';
        OutputDebugStringA(message.c_str());
        std::terminate();
      }
    });

    // Token lookup and impersonation do not own the clipboard.
    std::lock_guard lock {clipboard_access};
    if (can_retry() && !retry_budget_exhausted()) {
      read_failure_t retry_failure {};
      if (auto text = read_text(retry_failure)) {
        return {std::move(*text), {}};
      }
      if (retry_failure.operation != failure.operation || retry_failure.code != failure.code) {
        return {{}, first_warning + ". Clipboard retry: " + std::string {retry_failure.operation} +
                      " failed: " + std::to_string(retry_failure.code)};
      }
    }
    return {{}, first_warning};
  };
  return clipboard_retry_t {first_warning, std::move(retry)};
}

std::string platf::finish_clipboard_retry(clipboard_retry_result_t result) {
  if (!result.warning.empty()) {
    BOOST_LOG(warning) << result.warning;
  }
  return utf_utils::to_utf8(result.text);
}

static int setClipboardData(const std::wstring &utf16Str) {
  if (!OpenClipboard(nullptr)) {
    BOOST_LOG(warning) << "Failed to open clipboard.";
    return 1;
  }

  if (!EmptyClipboard()) {
    BOOST_LOG(warning) << "Failed to empty clipboard.";
    CloseClipboard();
    return 1;
  }

  // Allocate global memory for the clipboard text
  HGLOBAL hGlobal = GlobalAlloc(GMEM_MOVEABLE, utf16Str.size() * 2 + 2);
  if (hGlobal == nullptr) {
    BOOST_LOG(warning) << "Failed to allocate global memory.";
    CloseClipboard();
    return 1;
  }

  // Lock the global memory and copy the text
  char *pGlobal = static_cast<char *>(GlobalLock(hGlobal));
  if (pGlobal == nullptr) {
    BOOST_LOG(warning) << "Failed to lock global memory.";
    GlobalFree(hGlobal);
    CloseClipboard();
    return 1;
  }

  memcpy(pGlobal, utf16Str.c_str(), utf16Str.size() * 2 + 2);
  GlobalUnlock(hGlobal);

  // Set the clipboard data
  if (SetClipboardData(CF_UNICODETEXT, hGlobal) == nullptr) {
    BOOST_LOG(warning) << "Failed to set clipboard data.";
    GlobalFree(hGlobal);
    CloseClipboard();
    return 1;
  }

  CloseClipboard();

  return 0;
}
