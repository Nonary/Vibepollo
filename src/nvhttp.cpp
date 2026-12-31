/**
 * @file src/nvhttp.cpp
 * @brief Definitions for the nvhttp (GameStream) server.
 */
// macros
#define BOOST_BIND_GLOBAL_PLACEHOLDERS

// standard includes
#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <format>
#include <functional>
#include <fstream>
#include <future>
#include <iterator>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

// lib includes
#include <boost/algorithm/string.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <boost/algorithm/string/trim.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/context_base.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/xml_parser.hpp>
#include <Simple-Web-Server/server_http.hpp>

// local includes
#include "app_display_policy.h"
#include "audio.h"
#include "config.h"
#include "confighttp.h"
#include "host_stream_control.h"
#ifdef _WIN32
  #include "platform/windows/hotkey_manager.h"
#endif
#include "display_device.h"
#include "display_helper_integration.h"
#include "file_handler.h"
#include "globals.h"
#include "hardware_metrics.h"
#include "hdr_request_policy.h"
#include "httpcommon.h"
#include "http_pairing_policy.h"
#include "tls_client_identity_native.h"
#include "hdr_request_policy.h"
#include "jthread.h"
#include "logging.h"
#include "network.h"
#include "nvhttp.h"
#include "power_action.h"
#include "power_action_http.h"
#include "nvhttp_bitrate_policy.h"
#include "nvhttp_dispatch.h"
#include "remote_session.h"
#include "remote_display_topology.h"
#include "platform/common.h"
#include "pyrowave_protocol.h"
#include "pyrowave_udp_probe.h"
#include "state_storage.h"
#include "paired_state_policy.h"
#include "state_storage_policy.h"
#include "update.h"
#include "update_notification_state.h"
#include "session_display_policy.h"
#include "single_flight.h"
#include "state_storage_policy.h"
#ifdef _WIN32
  #include "platform/windows/display.h"
  #include "platform/windows/display_target_borrow.h"
  #include "platform/windows/display_helper_request_policy.h"
  #include "platform/windows/display_helper_request_helpers.h"
  #include "platform/windows/misc.h"
  #include "platform/windows/virtual_display.h"
  #include "platform/windows/virtual_display_cleanup.h"
#elif defined(__linux__)
  #include "platform/linux/private_display.h"
  #include "platform/linux/routed_link.h"
  #include "platform/linux/mangohud_policy.h"
  #include "src/platform/linux/display_backend.h"
  #include "platform/linux/display_power.h"
  #include "platform/linux/private_display_resume_policy.h"
#endif
#ifdef __APPLE__
  #include "platform/macos/virtual_display.h"
#endif

#include "process.h"
#include "rtsp.h"
#include "rtsp_pending_policy.h"
#include "stream.h"
#include "system_tray.h"
#include "video.h"
#include "webrtc_stream.h"
#include "zwpad.h"

using namespace std::literals;

namespace nvhttp {

  namespace {
    struct remote_role_owner_t {
      remote_session::role_e role {remote_session::role_e::none};
      std::uint64_t generation {};
      std::string client_uuid;
      std::optional<remote_session::monitor_profile_t> monitor_profile;
      std::string display_uuid;
      std::size_t monitor_slot {};
      remote_session::monitor_slot_state_e monitor_state {};
      std::optional<crypto::sha256_t> launch_fingerprint;
      std::string rtsp_scheme;
      bool session_ids {};
      std::string release_after_drain;
      bool unpair_after_drain {};
    };

    std::mutex remote_role_owners_mutex;
    std::unordered_map<std::string, remote_role_owner_t> remote_role_owners;

    std::uint64_t active_session_generation(const proc::active_session_guard_t &session) {
      if (!session.has_active_app) return 0;
      const auto ticks = std::chrono::duration_cast<std::chrono::nanoseconds>(session.launch_started_at.time_since_epoch()).count();
      return ticks > 0 ? static_cast<std::uint64_t>(ticks) : 0;
    }

    // Display creation/topology apply is deliberately synchronous and can
    // outlive Moonlight's patience for a launch response. Serialize synthetic
    // state transitions so a retry cannot make its dispatch decision against
    // half-published ownership or race an explicit disconnect.
    std::mutex remote_http_control_transition_mutex;
    // Serialize Input owner retirement with the destructive part of its
    // completion callback. Never hold this across transport joins or config apply.
    std::mutex remote_input_cleanup_mutex;

    std::string remote_role_owner_key(std::string_view uuid, remote_session::role_e role) {
      return std::string {uuid} + ':' + std::to_string(static_cast<unsigned int>(role));
    }

    std::vector<remote_role_owner_t> remote_monitor_owners(std::string_view client_uuid) {
      std::vector<remote_role_owner_t> monitors;
      std::lock_guard lock {remote_role_owners_mutex};
      for (const auto &[_, owner] : remote_role_owners) {
        if (owner.role == remote_session::role_e::monitor && owner.client_uuid == client_uuid) monitors.push_back(owner);
      }
      std::ranges::sort(monitors, {}, &remote_role_owner_t::monitor_slot);
      return monitors;
    }

    auto find_monitor_owner_locked(std::string_view client_uuid, std::uint64_t generation) {
      return std::ranges::find_if(remote_role_owners, [&](const auto &entry) {
        const auto &owner = entry.second;
        return owner.role == remote_session::role_e::monitor && owner.client_uuid == client_uuid && owner.generation == generation;
      });
    }

    std::string remote_monitor_display_uuid(const std::string &client_uuid, std::size_t slot) {
      if (slot == 0) return client_uuid;
      const auto digest = crypto::hash(std::format("remote-monitor:{}:{}", client_uuid, slot));
      uuid_util::uuid_t uuid {};
      std::copy_n(digest.begin(), sizeof(uuid.b8), uuid.b8);
      uuid.b8[6] = (uuid.b8[6] & 0x0f) | 0x80;
      uuid.b8[8] = (uuid.b8[8] & 0x3f) | 0x80;
      return uuid.string();
    }

    struct remote_role_gate_snapshot_t {
      remote_session::owner_t owner;
      bool active {};
    };

    remote_role_gate_snapshot_t remote_role_gate_snapshot_for_client(std::string_view uuid) {
      remote_role_gate_snapshot_t result;
      std::optional<remote_role_owner_t> caller_owner;
      {
        std::lock_guard lock {remote_role_owners_mutex};
        result.active = !remote_role_owners.empty();
        for (const auto &[_, owner] : remote_role_owners) {
          if (owner.role == remote_session::role_e::monitor && owner.client_uuid == uuid &&
              (!caller_owner || owner.monitor_slot < caller_owner->monitor_slot)) caller_owner = owner;
        }
        if (!caller_owner) {
          const auto input = remote_role_owners.find(remote_role_owner_key(uuid, remote_session::role_e::input));
          if (input != remote_role_owners.end()) caller_owner = input->second;
        }
      }
      if (!caller_owner) return result;
      result.owner.role = caller_owner->role;
      if (caller_owner->role == remote_session::role_e::monitor) {
        const auto state = remote_session::monitor_runtime_snapshot(caller_owner->display_uuid, caller_owner->generation);
        result.owner.retained = state.accepted;
        result.owner.ready = state.ready;
        result.owner.retryable = state.retryable;
        if (!state.output.empty()) result.owner.output = state.output;
        const auto &profile = caller_owner->monitor_profile;
        result.owner.builtin_monitor = profile && !profile->target &&
                                       remote_session::identify(0, profile->uuid) == remote_session::control_e::monitor;
      }
      return result;
    }

    void remember_remote_monitor(remote_role_owner_t owner) {
      std::lock_guard lock {remote_role_owners_mutex};
      const auto key = remote_role_owner_key(owner.display_uuid, owner.role);
      remote_role_owners.insert_or_assign(key, std::move(owner));
    }

    void remember_remote_owner(std::string_view uuid, remote_session::role_e role, std::uint64_t generation) {
      std::lock_guard lock {remote_role_owners_mutex};
      remote_role_owners.insert_or_assign(remote_role_owner_key(uuid, role), remote_role_owner_t {role, generation, std::string {uuid}});
    }

    std::optional<std::uint64_t> remote_owner_generation(std::string_view uuid, remote_session::role_e role) {
      std::lock_guard lock {remote_role_owners_mutex};
      const auto it = remote_role_owners.find(remote_role_owner_key(uuid, role));
      return it == remote_role_owners.end() ? std::nullopt : std::make_optional(it->second.generation);
    }

    bool forget_remote_owner(std::string_view uuid, remote_session::role_e role, std::uint64_t generation) {
      std::lock_guard lock {remote_role_owners_mutex};
      const auto key = remote_role_owner_key(uuid, role);
      const auto it = remote_role_owners.find(key);
      if (it == remote_role_owners.end() || it->second.generation != generation) {
        return false;
      }
      remote_role_owners.erase(it);
      return true;
    }

    void forget_all_remote_clients() {
      std::lock_guard lock {remote_role_owners_mutex};
      remote_role_owners.clear();
    }

    bool has_stream_session_activity(bool expire_pending = true) {
      // RTSP removes STOPPING sessions from session_count() before stream::session::join()
      // returns; pending launches/creations reserve the process-wide runtime layer
      // before either protocol publishes an active session.
      return rtsp_stream::has_pending_launch_or_startup(expire_pending) ||
             rtsp_stream::session_count_no_cleanup() > 0 ||
             stream::session::running_sessions.load(std::memory_order_acquire) != 0 ||
             stream::session::teardown_sessions.load(std::memory_order_acquire) != 0 ||
             webrtc_stream::has_active_or_pending_sessions() ||
             webrtc_stream::has_capture_active() ||
             webrtc_stream::has_teardown_in_progress();
    }
  }  // namespace

  static constexpr std::string_view EMPTY_PROPERTY_TREE_ERROR_MSG = "Property tree is empty. Probably, control flow got interrupted by an unexpected C++ exception. This is a bug in Vibepollo. Moonlight-qt will report Malformed XML (missing root element)."sv;

  void notify_remote_input_transport_lost(const std::string_view client_uuid, const std::uint64_t generation) {
    host_stream_control::activity_guard_t activity;
    if (!activity) {
      return;
    }
    bool cleared_overrides = false;
    {
      std::lock_guard cleanup_lock {remote_input_cleanup_mutex};
      // Match ownership and complete destructive cleanup before a retry may
      // prepare its replacement. A generation already retired by /launch has
      // no claim on that replacement, even before its pending record exists.
      if (!forget_remote_owner(client_uuid, remote_session::role_e::input, generation)) {
        return;
      }
      // Do not expire other pending launches while holding the cleanup gate:
      // their callbacks reenter here. A paused game still owns its overrides.
      if (!has_stream_session_activity(false) && proc::proc.current_app_id() <= 0 &&
          remote_display_topology::instance().managed_client_identity_count() == 0) {
        config::clear_runtime_config_overrides();
        cleared_overrides = true;
      }
    }
    // Config apply can wait for a launch's read gate, so it must not retain
    // the cleanup gate. It reads the current (possibly replaced) overrides.
    if (cleared_overrides) {
      config::apply_config_now();
    }
  }

  bool can_start_remote_monitor(const std::string_view client_uuid, const std::uint64_t generation, const bool session_ids) {
    std::lock_guard lock {remote_role_owners_mutex};
    using state = remote_session::monitor_slot_state_e;
    return std::ranges::none_of(remote_role_owners, [&](const auto &entry) {
      const auto &peer = entry.second;
      return peer.role == remote_session::role_e::monitor && peer.client_uuid == client_uuid &&
             peer.generation != generation &&
             (peer.monitor_state == state::streaming || peer.monitor_state == state::stopping) &&
             (!session_ids || !peer.session_ids);
    });
  }

  void notify_remote_monitor_started(const std::string_view client_uuid, const std::uint64_t generation, const bool session_ids) {
    std::lock_guard lock {remote_role_owners_mutex};
    const auto it = find_monitor_owner_locked(client_uuid, generation);
    if (it != remote_role_owners.end() && it->second.monitor_state == remote_session::monitor_slot_state_e::starting) {
      it->second.session_ids = session_ids;
      it->second.monitor_state = remote_session::monitor_slot_state_e::streaming;
    }
  }

  void notify_remote_monitor_stopping(const std::string_view client_uuid, const std::uint64_t generation) {
    std::lock_guard lock {remote_role_owners_mutex};
    const auto it = find_monitor_owner_locked(client_uuid, generation);
    if (it != remote_role_owners.end()) it->second.monitor_state = remote_session::monitor_slot_state_e::stopping;
  }

  bool end_remote_monitor_transport(const std::string_view client_uuid, const std::uint64_t generation, const std::string_view release_reason) {
    std::string display_uuid;
    std::string reason {release_reason};
    bool unpair = false;
    {
      std::lock_guard lock {remote_role_owners_mutex};
      const auto it = find_monitor_owner_locked(client_uuid, generation);
      if (it == remote_role_owners.end()) return !release_reason.empty();
      auto &owner = it->second;
      display_uuid = owner.display_uuid;
      owner.monitor_state = remote_session::monitor_slot_state_e::retained;
      owner.launch_fingerprint.reset();
      if (reason.empty()) reason = owner.release_after_drain;
      unpair = owner.unpair_after_drain;
    }
    if (unpair) {
      remote_session::notify_monitor_unpair(display_uuid);
    } else if (reason.empty()) {
      remote_session::notify_monitor_transport_lost(display_uuid, generation);
      return false;
    } else if (!remote_session::release_monitor(display_uuid, generation, reason)) {
      return false;
    }
    return forget_remote_owner(display_uuid, remote_session::role_e::monitor, generation);
  }

  namespace {
    // Called under the lifecycle gate after RTSP cancellation. A session may
    // already be detached from the RTSP registry while its capture drains.
    bool request_remote_monitor_release(std::string_view client_uuid, std::uint64_t generation, std::string_view reason, bool unpair = false) {
      {
        std::lock_guard lock {remote_role_owners_mutex};
        const auto it = find_monitor_owner_locked(client_uuid, generation);
        if (it == remote_role_owners.end()) return true;
        auto &owner = it->second;
        owner.unpair_after_drain |= unpair;
        using state = remote_session::monitor_slot_state_e;
        if (owner.monitor_state == state::streaming || owner.monitor_state == state::stopping) {
          owner.release_after_drain = reason;
          return true;
        }
      }
      return end_remote_monitor_transport(client_uuid, generation, reason);
    }

    void unpair_remote_monitors(std::string_view uuid) {
      std::unique_lock lifecycle_lock {stream_lifecycle_mutex()};
      const auto monitors = remote_monitor_owners(uuid);
      if (std::ranges::none_of(monitors, [&](const auto &owner) { return owner.display_uuid == uuid; })) {
        remote_session::notify_monitor_unpair(uuid);
      }
      for (const auto &owner : monitors) {
        request_remote_monitor_release(uuid, owner.generation, "Remote Monitor client unpaired", true);
      }
      {
        std::lock_guard lock {remote_role_owners_mutex};
        remote_role_owners.erase(remote_role_owner_key(uuid, remote_session::role_e::input));
      }
      remote_session::clear_app_replacement_confirmation(uuid);
    }
  }  // namespace

  bool has_remote_role_owner() {
    std::lock_guard lock {remote_role_owners_mutex};
    return !remote_role_owners.empty();
  }

  void reconcile_remote_monitor_owners() {
    std::vector<remote_role_owner_t> monitors;
    {
      std::lock_guard lock {remote_role_owners_mutex};
      for (const auto &[_, owner] : remote_role_owners) {
        if (owner.role == remote_session::role_e::monitor) monitors.push_back(owner);
      }
    }
    for (const auto &owner : monitors) {
      if (!remote_session::monitor_runtime_snapshot(owner.display_uuid, owner.generation).accepted) {
        forget_remote_owner(owner.display_uuid, owner.role, owner.generation);
      }
    }
  }

  namespace fs = std::filesystem;
  namespace pt = boost::property_tree;

  using p_named_cert_t = crypto::p_named_cert_t;
  using PERM = crypto::PERM;
  using verified_client_t = std::optional<crypto::named_cert_t>;

  namespace {
#ifdef __APPLE__
    // The display a launching client asked for, for bringing its virtual display up early.
    video::config_t requested_display_config(const rtsp_stream::launch_session_t &session) {
      const auto millihz = session.client_display_refresh_millihz > 0 ?
                             session.client_display_refresh_millihz :
                           session.exact_requested_refresh_millihz > 0 ?
                             session.exact_requested_refresh_millihz :
                           session.fps > 0 ?
                             framegen::saturating_refresh_millihz(static_cast<std::uint32_t>(session.fps), 1000) : 0u;
      video::config_t config {};
      config.width = session.width;
      config.height = session.height;
      config.framerate = framegen::rounded_fps_from_millihz(millihz);
      config.framerateX100 = static_cast<int>(std::lround(millihz / 10.0));
      // An HDR stream needs the display to be HDR from the start.
      config.dynamicRange = rtsp_stream::effective_hdr_requested(session) ? 1 : 0;
      return config;
    }
#endif

    std::int64_t now_seconds() {
      return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch()
      )
        .count();
    }
  }  // namespace

  struct client_t {
    std::vector<p_named_cert_t> named_devices;
    std::string remote_display_layout_json {R"({"version":1,"placements":{}})"};
  };

  struct pair_session_t;

  crypto::cert_chain_t cert_chain;
  static std::shared_ptr<safe::queue_t<crypto::x509_t>> pending_cert_queue =
    std::make_shared<safe::queue_t<crypto::x509_t>>(30);
  static std::string one_time_pin;
  static std::string otp_passphrase;
  static std::string otp_device_name;
  static std::chrono::time_point<std::chrono::steady_clock> otp_creation_time;

#ifdef _WIN32
  namespace {
    bool remote_device_id_equals(const std::string &lhs, const std::string &rhs) {
      return !lhs.empty() && !rhs.empty() && boost::iequals(lhs, rhs);
    }

    int remote_refresh_hz(const display_device::FloatingPoint &refresh) {
      if (const auto *ratio = std::get_if<display_device::Rational>(&refresh)) {
        return ratio->m_denominator == 0 ? 0 : static_cast<int>(std::lround(static_cast<double>(ratio->m_numerator) / ratio->m_denominator));
      }
      if (const auto *value = std::get_if<double>(&refresh)) {
        return static_cast<int>(std::lround(*value));
      }
      return 0;
    }

    void refresh_remote_monitor_baseline(const bool extend_active_stream) {
      const auto devices = display_helper_integration::enumerate_devices(display_device::DeviceEnumerationDetail::Minimal);
      if (!devices) return;
      const auto active_stream_output = extend_active_stream ? config::get_active_output_name() : std::string {};
      const bool active_stream_uses_virtual =
        !active_stream_output.empty() && VDISPLAY::is_virtual_display_output(active_stream_output);
      const auto managed_client_ids = remote_display_topology::instance().managed_client_identity_ids();
      std::vector<std::string> managed_device_ids;
      if (active_stream_uses_virtual) {
        for (const auto &client_id : managed_client_ids) {
          if (const auto resolved = VDISPLAY::resolveActiveVirtualDisplayDeviceIdForStableId(client_id, active_stream_output, {}, false)) {
            managed_device_ids.push_back(*resolved);
          }
        }
      }
      const auto active_game = proc::proc.active_session_guard();
      std::vector<remote_display_topology::node_t> baseline;
      for (const auto &device : *devices) {
        if (device.m_device_id.empty() || device.m_display_name.empty() || !device.m_info) continue;
        const bool is_virtual = VDISPLAY::is_virtual_display_output(device.m_device_id);
        if (is_virtual) {
          // A virtual output is a baseline anchor only when another stream is
          // actively capturing that exact output. First-connection Remote
          // Monitor deliberately ignores global virtual-display preferences.
          if (!active_stream_uses_virtual ||
              (!remote_device_id_equals(device.m_device_id, active_stream_output) &&
               !boost::iequals(device.m_display_name, active_stream_output))) continue;
          if (std::any_of(managed_device_ids.begin(), managed_device_ids.end(), [&](const auto &managed_id) {
                return remote_device_id_equals(managed_id, device.m_device_id);
              })) continue;
        } else if (active_stream_uses_virtual) {
          // An existing virtual stream defines the desktop being extended;
          // do not reintroduce physical outputs that it intentionally replaced.
          continue;
        }
        remote_display_topology::node_t node;
        const bool owner_already_managed = std::find(managed_client_ids.begin(), managed_client_ids.end(), active_game.client_uuid) != managed_client_ids.end();
        node.id = is_virtual && !active_game.client_uuid.empty() ?
                    active_game.client_uuid + (owner_already_managed ? ":streamed" : "") :
                    device.m_device_id;
        node.device_id = device.m_device_id;
        node.label = device.m_friendly_name.empty() ? device.m_display_name : device.m_friendly_name;
        node.preexisting = true;
        node.physical = !is_virtual;
        node.active = true;
        node.primary = device.m_info->m_primary;
        node.x = device.m_info->m_origin_point.m_x;
        node.y = device.m_info->m_origin_point.m_y;
        node.configured_mode = {
          .width = static_cast<int>(device.m_info->m_resolution.m_width),
          .height = static_cast<int>(device.m_info->m_resolution.m_height),
          .refresh_hz = remote_refresh_hz(device.m_info->m_refresh_rate),
          .hdr = device.m_info->m_hdr_state.value_or(display_device::HdrState::Disabled) == display_device::HdrState::Enabled,
        };
        baseline.push_back(std::move(node));
      }
      remote_display_topology::instance().set_physical_baseline(std::move(baseline));
    }

    bool apply_remote_monitor_composition(const std::vector<remote_display_topology::node_t> &nodes) {
      display_helper_integration::DisplayTopologyDefinition topology;
      const auto physical = display_helper_integration::capture_physical_topology();
      if (!physical) return false;
      topology.topology = *physical;

      auto has_device = [&topology](const std::string &id) {
        return std::any_of(topology.topology.begin(), topology.topology.end(), [&id](const auto &group) {
          return std::any_of(group.begin(), group.end(), [&id](const auto &candidate) { return remote_device_id_equals(candidate, id); });
        });
      };
      for (const auto &node : nodes) {
        std::string device_id = node.device_id.empty() ? node.id : node.device_id;
        if (!node.physical && !node.preexisting) {
          const auto resolved = VDISPLAY::resolveActiveVirtualDisplayDeviceIdForStableId(node.id, {}, {}, false);
          if (!resolved) return false;
          device_id = *resolved;
        }
        if (!has_device(device_id)) topology.topology.push_back({device_id});
        topology.monitor_positions.emplace(device_id, display_device::Point {node.x, node.y});
        if (node.primary) topology.primary_device = device_id;
      }
      return display_helper_integration::apply_remote_composed_topology(topology);
    }

    std::optional<remote_display_topology::mode_t> remote_monitor_observed_geometry(const std::string &client_uuid) {
      const auto expected = VDISPLAY::resolveActiveVirtualDisplayDeviceIdForStableId(client_uuid, {}, {}, false);
      const auto devices = display_helper_integration::enumerate_devices(display_device::DeviceEnumerationDetail::Minimal);
      if (!expected || !devices) return std::nullopt;
      std::optional<remote_display_topology::mode_t> result;
      for (const auto &device : *devices) {
        if (!remote_device_id_equals(device.m_device_id, *expected) || !device.m_info || device.m_display_name.empty()) continue;
        if (result) return std::nullopt;
        const auto width = static_cast<int>(device.m_info->m_resolution.m_width);
        const auto height = static_cast<int>(device.m_info->m_resolution.m_height);
        const auto refresh = remote_refresh_hz(device.m_info->m_refresh_rate);
        if (width <= 0 || height <= 0 || refresh <= 0) return std::nullopt;
        result = remote_display_topology::mode_t {width, height, refresh, false};
      }
      return result;
    }

    std::optional<std::string> remote_monitor_exact_capture_output(
      const std::string &client_uuid,
      const remote_display_topology::mode_t &mode
    ) {
      const auto expected_device = VDISPLAY::resolveActiveVirtualDisplayDeviceIdForStableId(client_uuid, {}, {}, false);
      if (!expected_device) return std::nullopt;
      const auto devices = display_helper_integration::enumerate_devices(display_device::DeviceEnumerationDetail::Minimal);
      if (!devices) return std::nullopt;
      const auto capture_outputs = platf::display_names(platf::mem_type_e::dxgi);
      for (const auto &device : *devices) {
        if (!remote_device_id_equals(device.m_device_id, *expected_device) || !device.m_info || device.m_display_name.empty()) continue;
        const auto refresh = remote_refresh_hz(device.m_info->m_refresh_rate);
        if (static_cast<int>(device.m_info->m_resolution.m_width) != mode.width ||
            static_cast<int>(device.m_info->m_resolution.m_height) != mode.height || refresh != mode.refresh_hz) {
          return std::nullopt;
        }
        const auto output = std::find_if(capture_outputs.begin(), capture_outputs.end(), [&](const auto &candidate) {
          return remote_device_id_equals(candidate, device.m_display_name);
        });
        if (output != capture_outputs.end()) {
          // A user HDR preference is not proof of the effective DXGI capture
          // color state. Wait briefly for the exact target to settle.
          for (int attempt = 0; attempt < 30; ++attempt) {
            const auto hdr = platf::dxgi::capture_output_hdr_state(*output);
            if (hdr && *hdr == mode.hdr) return *output;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
          }
          return std::nullopt;
        }
        return std::nullopt;
      }
      return std::nullopt;
    }

    void register_remote_monitor_runtime() {
      // Exact helper/native quiescence is retained through pending/capture teardown.
      platf::windows_borrow::register_exact_target_probe(http::shared_virtual_display_guid_snapshot);
      remote_display_topology::instance().set_runtime_callbacks({
        .create_or_reclaim = [](const std::string &client_uuid, const std::string &client_label, const remote_display_topology::mode_t &mode) {
          if (!VDISPLAY::ensure_driver_is_ready()) return false;
          const auto stable_uuid = VDISPLAY::virtualDisplayUuidFromStableId(client_uuid);
          GUID guid {};
          std::memcpy(&guid, stable_uuid.b8, sizeof(guid));
          return VDISPLAY::createVirtualDisplay(
            client_uuid.c_str(), client_label.c_str(), nullptr,
            static_cast<std::uint32_t>(mode.width), static_cast<std::uint32_t>(mode.height),
            static_cast<std::uint32_t>(mode.refresh_hz * 1000), guid,
            static_cast<std::uint32_t>(mode.refresh_hz * 1000), false, 1, mode.hdr, false, true, true
          ).has_value();
        },
        .apply_composed_topology = apply_remote_monitor_composition,
        .observe_shared_mode = remote_monitor_observed_geometry,
        .finalize_mode = [](const std::string &client_uuid, remote_display_topology::mode_t &mode, bool allow_mutation) {
          const auto device = VDISPLAY::resolveActiveVirtualDisplayDeviceIdForStableId(client_uuid, {}, {}, false);
          const bool verified = device && display_helper_integration::apply_remote_monitor_hdr_state(*device, mode.hdr, allow_mutation);
          if (!verified) {
            BOOST_LOG(warning) << "Remote Monitor: requested target HDR state could not be verified.";
            // Neither HDR nor SDR may be published from an unverified state.
            return false;
          }
          return true;
        },
        .exact_target_has_current_mode_and_dxgi = remote_monitor_exact_capture_output,
        .remove_owned_display = [](const std::string &client_uuid) {
          const auto stable_uuid = VDISPLAY::virtualDisplayUuidFromStableId(client_uuid);
          GUID guid {};
          std::memcpy(&guid, stable_uuid.b8, sizeof(guid));
          return VDISPLAY::removeVirtualDisplay(guid);
        },
        .client_identity_capacity = [] { return static_cast<std::size_t>(config::video.virtual_display_max_clients); },
        .terminate_owned_display = [](const std::string &client_uuid) {
          const auto stable_uuid = VDISPLAY::virtualDisplayUuidFromStableId(client_uuid);
          GUID guid {};
          std::memcpy(&guid, stable_uuid.b8, sizeof(guid));
          // This native removal cancels recovery for this exact screen. It
          // neither depends on restoring the desktop nor removes peer screens.
          const bool removed = VDISPLAY::removeVirtualDisplay(guid);
          if (!removed) {
            BOOST_LOG(error) << "Remote Monitor: terminal screen removal failed for client '" << client_uuid
                             << "'; ownership retained for retry.";
          }
          return removed;
        },
      });
      remote_display_topology::instance().set_plaintext_rtsp_warning_provider([](const std::string &) {
        return rtsp_stream::plaintext_route_warning();
      });
      remote_session::register_monitor_runtime_hooks({
        .activate_or_resume = [](std::string_view uuid, std::string_view label, std::string_view requested_mode, bool hdr_requested, std::uint64_t generation) -> remote_session::monitor_runtime_state_t {
          remote_display_topology::mode_t mode;
          if (std::sscanf(std::string {requested_mode}.c_str(), "%dx%d@%d", &mode.width, &mode.height, &mode.refresh_hz) != 3 ||
              mode.width <= 0 || mode.height <= 0 || mode.refresh_hz <= 0) {
            return remote_session::monitor_runtime_state_t {.retryable = true, .error = "Remote Monitor requested an invalid display mode."};
          }
          mode.hdr = hdr_requested;
          refresh_remote_monitor_baseline(has_stream_session_activity());
          const auto state = remote_display_topology::instance().activate_or_resume(std::string {uuid}, std::string {label}, mode, generation);
          return {.accepted = state.accepted, .ready = state.ready, .retryable = state.retryable, .output = state.output, .error = state.error, .hdr_enabled = state.hdr_enabled};
        },
        .snapshot = [](std::string_view uuid, std::uint64_t generation) {
          const auto state = remote_display_topology::instance().snapshot(std::string {uuid}, generation);
          return remote_session::monitor_runtime_state_t {.accepted = state.accepted, .ready = state.ready, .retryable = state.retryable, .output = state.output, .error = state.error, .hdr_enabled = state.hdr_enabled};
        },
        .explicit_release = [](std::string_view uuid, std::uint64_t generation, std::string_view reason) {
          const bool released = remote_display_topology::instance().explicit_release(std::string {uuid}, generation, std::string {reason});
          if (!released) {
            BOOST_LOG(warning) << "Remote Monitor: release incomplete for client '" << uuid
                               << "' (generation=" << generation << ", reason=" << reason
                               << "); ownership retained for retry.";
          }
          return released;
        },
        .transport_lost = [](std::string_view uuid, std::uint64_t generation) {
          remote_display_topology::instance().transport_lost(std::string {uuid}, generation);
        },
        .unpair = [](std::string_view uuid) { remote_display_topology::instance().unpair_client(std::string {uuid}); },
        .shutdown = [] { remote_display_topology::instance().shutdown(); },
      });
    }
  }  // namespace
#elif defined(__linux__)
  namespace {
    int linux_remote_refresh_hz(const display_device::FloatingPoint &refresh) {
      if (const auto *ratio = std::get_if<display_device::Rational>(&refresh)) {
        return ratio->m_denominator == 0 ? 0 : static_cast<int>(std::lround(static_cast<double>(ratio->m_numerator) / ratio->m_denominator));
      }
      if (const auto *value = std::get_if<double>(&refresh)) {
        return static_cast<int>(std::lround(*value));
      }
      return 0;
    }

    int linux_remote_logical_dimension(const unsigned int pixels, const display_device::FloatingPoint &scale) {
      double factor = 1.0;
      if (const auto *ratio = std::get_if<display_device::Rational>(&scale)) {
        if (ratio->m_denominator != 0) {
          factor = static_cast<double>(ratio->m_numerator) / ratio->m_denominator;
        }
      } else if (const auto *value = std::get_if<double>(&scale)) {
        factor = *value;
      }
      return static_cast<int>(std::lround(pixels / std::max(factor, 0.01)));
    }

    void refresh_remote_monitor_baseline(const bool extend_active_stream) {
      const auto devices = display_helper_integration::enumerate_devices(
        display_device::DeviceEnumerationDetail::Full
      );
      if (!devices) {
        return;
      }

      const auto active_stream_output = extend_active_stream ? config::get_active_output_name() : std::string {};
      const bool active_stream_uses_private =
        !active_stream_output.empty() && platf::linux_private_display::is_private_output(active_stream_output);
      const auto managed_client_ids = remote_display_topology::instance().managed_client_identity_ids();
      std::vector<std::string> managed_outputs;
      managed_outputs.reserve(managed_client_ids.size());
      for (const auto &client_id : managed_client_ids) {
        if (const auto output = platf::linux_private_display::output_for_client(client_id)) {
          managed_outputs.push_back(*output);
        }
      }

      const auto active_game = proc::proc.active_session_guard();
      std::vector<remote_display_topology::node_t> baseline;
      for (const auto &device : *devices) {
        if (device.m_device_id.empty() || device.m_display_name.empty() || !device.m_info) {
          continue;
        }
        const bool is_private = platf::linux_private_display::is_private_output(device.m_device_id);
        if (is_private) {
          // Coordinator-managed normal/Remote Monitor identities are emitted by
          // compose_locked(). Only an older or shared private stream that is not
          // in the coordinator remains a pre-existing baseline anchor.
          if (!active_stream_uses_private || (device.m_device_id != active_stream_output && device.m_display_name != active_stream_output) || std::find(managed_outputs.begin(), managed_outputs.end(), device.m_device_id) != managed_outputs.end()) {
            continue;
          }
        } else if (active_stream_uses_private &&
                   !platf::linux_private_display::preserve_physical_for_encoded_owner(device.m_device_id)) {
          // A pending exclusive stream still shares the desktop with its lit
          // physical screens until its own encoder accepts the reserved source.
          continue;
        }

        remote_display_topology::node_t node;
        const bool owner_already_managed =
          std::find(managed_client_ids.begin(), managed_client_ids.end(), active_game.client_uuid) != managed_client_ids.end();
        node.id = is_private && !active_game.client_uuid.empty() ?
                    active_game.client_uuid + (owner_already_managed ? ":streamed" : "") :
                    device.m_device_id;
        node.device_id = device.m_device_id;
        node.label = device.m_friendly_name.empty() ? device.m_display_name : device.m_friendly_name;
        node.preexisting = true;
        node.physical = !is_private;
        node.active = true;
        node.primary = device.m_info->m_primary;
        node.x = device.m_info->m_origin_point.m_x;
        node.y = device.m_info->m_origin_point.m_y;
        node.configured_mode = {
          .width = static_cast<int>(device.m_info->m_resolution.m_width),
          .height = static_cast<int>(device.m_info->m_resolution.m_height),
          .refresh_hz = linux_remote_refresh_hz(device.m_info->m_refresh_rate),
          .hdr = device.m_info->m_hdr_state.value_or(display_device::HdrState::Disabled) == display_device::HdrState::Enabled,
        };
        node.layout_width = linux_remote_logical_dimension(
          device.m_info->m_resolution.m_width,
          device.m_info->m_resolution_scale
        );
        node.layout_height = linux_remote_logical_dimension(
          device.m_info->m_resolution.m_height,
          device.m_info->m_resolution_scale
        );
        baseline.push_back(std::move(node));
      }
      remote_display_topology::instance().set_physical_baseline(std::move(baseline));
    }

    enum class linux_normal_identity_result_e {
      not_needed,
      ready,
      capacity_rejected,
      topology_failed,
    };

    void rollback_new_linux_display_identity(const std::string &owner_uuid, std::uint64_t token, bool retain_existing_display) {
      auto &coordinator = remote_display_topology::instance();
      // The token may be new to RTSP while a paused WebRTC game still owns the display.
      // Applying an empty composition would also restore the desktop and release that display.
      if (!coordinator.rollback_normal_game_identity(owner_uuid, token) || retain_existing_display) return;
      const auto protected_clients = coordinator.protected_remote_monitor_client_ids();
      if (coordinator.reapply_composed_topology() && std::find(protected_clients.begin(), protected_clients.end(), owner_uuid) == protected_clients.end()) {
        (void) platf::linux_private_display::remote_remove_owned_display(owner_uuid);
      }
    }

    linux_normal_identity_result_e reserve_linux_normal_display_identity(
      const std::shared_ptr<rtsp_stream::launch_session_t> &launch_session, bool retain_existing_display = false
    ) {
      const auto &owner_uuid = launch_session->normal_vdd_owner_uuid.empty() ?
                                 launch_session->client_uuid : launch_session->normal_vdd_owner_uuid;
      const auto mode = launch_session->virtual_display_mode_override.value_or(config::video.virtual_display_mode);
      if (!launch_session->virtual_display || mode == config::video_t::virtual_display_mode_e::shared || launch_session->role != remote_session::role_e::game) {
        return linux_normal_identity_result_e::not_needed;
      }
      if (launch_session->normal_vdd_identity_token != 0) {
        return linux_normal_identity_result_e::ready;
      }

      const auto reservation = remote_display_topology::instance().reserve_normal_game_identity(
        owner_uuid,
        launch_session->client_name,
        {
          .width = launch_session->width,
          .height = launch_session->height,
          .refresh_hz = launch_session->fps,
          .hdr = rtsp_stream::hdr_capture_required(*launch_session, config::video),
        }
      );
      if (!reservation.accepted) {
        // prepare_session() already leased the connector. No coordinator token
        // exists for the usual rollback guard to retire this rejected owner.
        if (!retain_existing_display && !platf::linux_private_display::remote_remove_owned_display(owner_uuid)) {
          BOOST_LOG(error) << "Linux private display: failed to release the capacity-rejected client output.";
        }
        launch_session->normal_vdd_capacity_rejected = true;
        launch_session->virtual_display_failed = true;
        return linux_normal_identity_result_e::capacity_rejected;
      }

      launch_session->normal_vdd_identity_token = reservation.token;
      launch_session->normal_vdd_identity_newly_reserved = reservation.newly_reserved;
      const bool reapply_topology = platf::linux_private_display::resume_policy::requires_topology_reapply(
        reservation.newly_reserved,
        launch_session->virtual_display_needs_resume_apply
      );
      if (reapply_topology) {
        const bool stream_active = has_stream_session_activity();
        refresh_remote_monitor_baseline(stream_active);
        const auto managed_ids = remote_display_topology::instance().managed_client_identity_ids();
        const auto monitor_ids = remote_display_topology::instance().protected_remote_monitor_client_ids();
        if (platf::linux_private_display::resume_policy::can_use_session_apply_only(
              stream_active,
              managed_ids.size() == 1 && managed_ids.front() == owner_uuid,
              !monitor_ids.empty()
            )) {
          // Launch/resume applies and verifies the parsed session configuration
          // before admitting the stream. Composing its raw client mode first
          // doubles KScreen/HDR setup and may immediately undo mode overrides.
          launch_session->virtual_display_needs_resume_apply = true;
          BOOST_LOG(debug) << "Linux private display: deferring the sole game output to the verified session apply.";
          return linux_normal_identity_result_e::ready;
        }
      } else {
        BOOST_LOG(debug) << "Linux private display: reusing the retained game topology without a resume modeset.";
      }
      if (reapply_topology && !remote_display_topology::instance().reapply_composed_topology()) {
        if (reservation.newly_reserved) {
          rollback_new_linux_display_identity(owner_uuid, reservation.token, retain_existing_display);
        }
        launch_session->normal_vdd_identity_token = 0;
        launch_session->normal_vdd_identity_newly_reserved = false;
        launch_session->virtual_display_failed = true;
        return linux_normal_identity_result_e::topology_failed;
      }
      if (!platf::linux_private_display::publish_current_session_state(*launch_session)) {
        BOOST_LOG(error) << "Linux private display: composed output did not publish verified session state.";
        if (reservation.newly_reserved) {
          rollback_new_linux_display_identity(owner_uuid, reservation.token, retain_existing_display);
        }
        launch_session->normal_vdd_identity_token = 0;
        launch_session->normal_vdd_identity_newly_reserved = false;
        launch_session->virtual_display_failed = true;
        return linux_normal_identity_result_e::topology_failed;
      }
      return linux_normal_identity_result_e::ready;
    }

    void rollback_linux_normal_display_identity(
      const std::shared_ptr<rtsp_stream::launch_session_t> &launch_session, bool retain_existing_display = false
    ) {
      const auto &owner_uuid = launch_session->normal_vdd_owner_uuid.empty() ?
                                 launch_session->client_uuid : launch_session->normal_vdd_owner_uuid;
      if (!launch_session->normal_vdd_identity_newly_reserved) {
        return;
      }
      rollback_new_linux_display_identity(owner_uuid, launch_session->normal_vdd_identity_token, retain_existing_display);
    }

    void register_remote_monitor_runtime() {
      remote_session::register_exact_target_probe(platf::linux_private_display::observe_exact_target);
      remote_display_topology::instance().set_runtime_callbacks({
        .create_or_reclaim = [](const std::string &client_uuid, const std::string &, const remote_display_topology::mode_t &mode) {
          return platf::linux_private_display::remote_create_or_reclaim(client_uuid, mode);
        },
        .resolve_mode = platf::linux_private_display::remote_resolve_mode,
        .apply_composed_topology = platf::linux_private_display::remote_apply_composed_topology,
        .exact_target_has_current_mode_and_dxgi = platf::linux_private_display::remote_exact_capture_output,
        .remove_owned_display = platf::linux_private_display::remote_remove_owned_display,
        .client_identity_capacity = [] {
          return std::min(static_cast<std::size_t>(config::video.virtual_display_max_clients), platf::linux_private_display::client_output_capacity());
        },
      });
      remote_display_topology::instance().set_plaintext_rtsp_warning_provider([](const std::string &) {
        return rtsp_stream::plaintext_route_warning();
      });
      remote_session::register_monitor_runtime_hooks({
        .activate_or_resume = [](std::string_view uuid, std::string_view label, std::string_view requested_mode, const bool hdr_requested, std::uint64_t generation) -> remote_session::monitor_runtime_state_t {
          remote_display_topology::mode_t mode;
          if (std::sscanf(std::string {requested_mode}.c_str(), "%dx%d@%d", &mode.width, &mode.height, &mode.refresh_hz) != 3 || mode.width <= 0 || mode.height <= 0 || mode.refresh_hz <= 0) {
            return remote_session::monitor_runtime_state_t {.retryable = true, .error = "Remote Monitor requested an invalid display mode."};
          }
          mode.hdr = hdr_requested;
          refresh_remote_monitor_baseline(has_stream_session_activity());
          const auto state = remote_display_topology::instance().activate_or_resume(
            std::string {uuid},
            std::string {label},
            mode,
            generation
          );
          return {.accepted = state.accepted, .ready = state.ready, .retryable = state.retryable, .output = state.output, .error = state.error, .hdr_enabled = state.hdr_enabled};
        },
        .snapshot = [](std::string_view uuid, std::uint64_t generation) {
          const auto state = remote_display_topology::instance().snapshot(std::string {uuid}, generation);
          return remote_session::monitor_runtime_state_t {.accepted = state.accepted, .ready = state.ready, .retryable = state.retryable, .output = state.output, .error = state.error, .hdr_enabled = state.hdr_enabled};
        },
        .explicit_release = [](std::string_view uuid, std::uint64_t generation, std::string_view reason) {
          return remote_display_topology::instance().explicit_release(std::string {uuid}, generation, std::string {reason});
        },
        .transport_lost = [](std::string_view uuid, std::uint64_t generation) {
          remote_display_topology::instance().transport_lost(std::string {uuid}, generation);
        },
        .unpair = [](std::string_view uuid) {
          remote_display_topology::instance().unpair_client(std::string {uuid});
        },
        .shutdown = [] {
          remote_display_topology::instance().shutdown(
            platf::linux_private_display::process_shutdown_preserve_requested()
          );
        },
      });
    }
  }  // namespace
#elif defined(__APPLE__)
  namespace {
    void refresh_remote_monitor_baseline(bool) {
      remote_display_topology::instance().set_physical_baseline(platf::macos_virtual_display::remote_baseline());
    }

    void register_remote_monitor_runtime() {
      remote_display_topology::instance().set_runtime_callbacks({
        .create_or_reclaim = platf::macos_virtual_display::remote_create_or_reclaim,
        .resolve_mode = platf::macos_virtual_display::remote_resolve_mode,
        .apply_composed_topology = platf::macos_virtual_display::remote_apply_composed_topology,
        .exact_target_has_current_mode_and_dxgi = platf::macos_virtual_display::remote_exact_capture_output,
        .remove_owned_display = platf::macos_virtual_display::remote_remove_owned_display,
        .layout_size = platf::macos_virtual_display::remote_layout_size,
      });
      remote_display_topology::instance().set_plaintext_rtsp_warning_provider([](const std::string &) {
        return rtsp_stream::plaintext_route_warning();
      });
      remote_session::register_monitor_runtime_hooks({
        .activate_or_resume = [](std::string_view uuid, std::string_view label, std::string_view requested_mode, const bool hdr_requested, std::uint64_t generation) -> remote_session::monitor_runtime_state_t {
          remote_display_topology::mode_t mode;
          if (std::sscanf(std::string {requested_mode}.c_str(), "%dx%d@%d", &mode.width, &mode.height, &mode.refresh_hz) != 3 || mode.width <= 0 || mode.height <= 0 || mode.refresh_hz <= 0) {
            return remote_session::monitor_runtime_state_t {.retryable = true, .error = "Remote Monitor requested an invalid display mode."};
          }
          mode.hdr = hdr_requested;
          refresh_remote_monitor_baseline(has_stream_session_activity());
          const auto state = remote_display_topology::instance().activate_or_resume(std::string {uuid}, std::string {label}, mode, generation);
          return {.accepted = state.accepted, .ready = state.ready, .retryable = state.retryable, .output = state.output, .error = state.error, .hdr_enabled = state.hdr_enabled};
        },
        .snapshot = [](std::string_view uuid, std::uint64_t generation) {
          const auto state = remote_display_topology::instance().snapshot(std::string {uuid}, generation);
          return remote_session::monitor_runtime_state_t {.accepted = state.accepted, .ready = state.ready, .retryable = state.retryable, .output = state.output, .error = state.error, .hdr_enabled = state.hdr_enabled};
        },
        .explicit_release = [](std::string_view uuid, std::uint64_t generation, std::string_view reason) {
          return remote_display_topology::instance().explicit_release(std::string {uuid}, generation, std::string {reason});
        },
        .transport_lost = [](std::string_view uuid, std::uint64_t generation) {
          remote_display_topology::instance().transport_lost(std::string {uuid}, generation);
        },
        .unpair = [](std::string_view uuid) {
          remote_display_topology::instance().unpair_client(std::string {uuid});
        },
        .shutdown = [] {
          remote_display_topology::instance().shutdown();
        },
      });
    }
  }  // namespace
#endif


  using https_server_t = SunshineHTTPSServer;
  using http_server_t = SimpleWeb::Server<SimpleWeb::HTTP>;

  struct conf_intern_t {
    std::string servercert;
    std::string pkey;
  } conf_intern;

  struct http_encoder_capabilities_t {
    // Keep verification paired with the advertised values. On Windows, the
    // helper may use a temporary adapter identity that is cleared on return.
    video::advertised_encoder_capabilities_t advertised;
    bool probe_complete;
  };

  namespace {
    void log_http_encoder_capabilities(
      const video::advertised_encoder_capabilities_t &caps,
      bool probe_complete,
      std::string_view adapter_identity,
      std::string_view reason
    ) {
      if (!debug.open_record()) {
        return;
      }
      const auto message = std::format(
        "HTTP encoder capabilities: adapter='{}', probe_complete={}, hdr={}, hevc_mode={}, av1_mode={}, pyrowave_mode={}, yuv444=[{},{},{}], source={}.",
        adapter_identity,
        probe_complete,
        caps.hevc_mode == 3 || caps.av1_mode == 3,
        caps.hevc_mode,
        caps.av1_mode,
        caps.pyrowave_mode,
        caps.yuv444_for_codec[0],
        caps.yuv444_for_codec[1],
        caps.yuv444_for_codec[2],
        reason
      );
      // Discovery and web UI polling share this snapshot. Serialize comparison
      // and emission so concurrent identical responses produce one Debug line.
      static std::mutex mutex;
      static std::string last_message;
      std::lock_guard lock {mutex};
      auto &logger = message == last_message ? verbose : debug;
      BOOST_LOG(logger) << message;
      last_message = message;
    }
  }  // namespace

#ifdef _WIN32
  namespace {
    bool has_active_virtual_display() {
      const auto virtual_displays = VDISPLAY::enumerateVirtualDisplays();
      return std::any_of(
        virtual_displays.begin(),
        virtual_displays.end(),
        [](const VDISPLAY::VirtualDisplayInfo &info) {
          return info.is_active;
        }
      );
    }

    bool has_any_active_display() {
      if (VDISPLAY::has_active_physical_display()) {
        return true;
      }
      if (VDISPLAY::has_retained_ensure_display()) {
        return true;
      }
      return has_active_virtual_display();
    }

    bool has_active_or_stopping_stream_session();

    http_encoder_capabilities_t advertised_encoder_capabilities_for_http() {
      std::optional<video::encoder_probe_adapter_hint_lease_t> idle_virtual_adapter_hint;
      if (config::video.virtual_display_mode != config::video_t::virtual_display_mode_e::disabled &&
          !has_stream_session_activity()) {
        const auto intended_adapter = platf::resolve_preferred_render_adapter(
          config::video.adapter_name,
          config::video.adapter_pnp_id
        );
        if (intended_adapter) {
          idle_virtual_adapter_hint =
            video::set_pending_virtual_display_adapter_hint(*intended_adapter.luid);
        }
      }
      auto idle_virtual_adapter_hint_guard = util::fail_guard([&] {
        if (idle_virtual_adapter_hint) {
          (void) video::clear_pending_virtual_display_adapter_hint(*idle_virtual_adapter_hint);
        }
      });

      std::string adapter_identity;
      const auto publish = [&adapter_identity](
                             video::advertised_encoder_capabilities_t caps,
                             const bool probe_complete,
                             const std::string_view reason
                           ) {
        log_http_encoder_capabilities(caps, probe_complete, adapter_identity, reason);
        return http_encoder_capabilities_t {
          .advertised = std::move(caps),
          .probe_complete = probe_complete,
        };
      };

      const auto shutdown = mail::process_shutdown_event();
      bool probe_complete = false;
      auto caps = video::advertised_encoder_capabilities(false, &probe_complete, &adapter_identity);
      if (probe_complete) {
        return publish(std::move(caps), true, "matching-cache");
      }

      if (shutdown && shutdown->peek()) {
        return publish(std::move(caps), false, "shutdown");
      }

      // Session starts publish their pending owner while holding this gate.
      // Hold it through the idle decision and synthetic encoder probe so a
      // new start cannot enter between the counter samples below.
      std::unique_lock<std::mutex> lifecycle_lock(
        stream_lifecycle_mutex(),
        std::try_to_lock
      );
      if (!lifecycle_lock.owns_lock()) {
        return publish(std::move(caps), false, "lifecycle-gate");
      }
      caps = video::advertised_encoder_capabilities(false, &probe_complete, &adapter_identity);
      if (probe_complete) {
        return publish(std::move(caps), true, "matching-cache-after-gate");
      }

      if (has_active_or_stopping_stream_session()) {
        return publish(std::move(caps), false, "active-or-stopping-session");
      }

      if (shutdown && shutdown->peek()) {
        return publish(std::move(caps), false, "shutdown");
      }
      // Later capability discovery uses synthetic encoder sources only. A
      // temporary monitor is exclusively owned by the bounded startup probe.
      caps = video::advertised_encoder_capabilities(true, &probe_complete, &adapter_identity);
      return publish(std::move(caps), probe_complete, "idle-probe");
    }

    void cleanup_virtual_display_state(const bool force_display_restore = false) {
      stream::session::cleanup_reservation_t cleanup_reservation;
      const bool has_active_display = has_active_virtual_display();
      const bool has_retained_probe_display = VDISPLAY::has_retained_ensure_display();
      if (!has_active_display && !has_retained_probe_display) {
        if (force_display_restore) {
          (void) display_helper_integration::revert();
          return;
        }
        BOOST_LOG(debug) << "Skipping virtual display cleanup after cancel because no active virtual display exists.";
        return;
      }
      if (!has_active_display) {
        BOOST_LOG(info) << "Removing retained encoder-probe virtual display after cancel.";
        VDISPLAY::cleanup_retained_ensure_display();
        return;
      }

      const auto cleanup = platf::virtual_display_cleanup::run(
        "cancel",
        force_display_restore || config::video.dd.config_revert_on_disconnect
      );
      if (cleanup.helper_revert_dispatched) {
        display_helper_integration::stop_watchdog();
      }
    }

    bool has_active_or_stopping_stream_session() {
      // Sample the generic/VDD cleanup signals on both sides of the protocol
      // activity snapshot. This closes both counter handoffs:
      //   launch: generic reservation -> pending protocol owner
      //   teardown: protocol owner -> generic cleanup reservation
      // Each writer publishes the successor before releasing the predecessor.
      if (platf::virtual_display_cleanup::in_progress() ||
          stream::session::cleanup_reservations.load(std::memory_order_acquire) != 0) {
        return true;
      }
      if (has_stream_session_activity()) {
        return true;
      }
      return platf::virtual_display_cleanup::in_progress() ||
             stream::session::cleanup_reservations.load(std::memory_order_acquire) != 0;
    }

    // Same idleness test as has_active_or_stopping_stream_session() minus the
    // generic cleanup-reservation term. Teardown-path callers hold a reservation
    // across their whole request, so that term reports their own frame as
    // activity and makes the predicate unconditionally true; launch()/resume()
    // teardown guards are reservation-insensitive for the same reason. A
    // concurrent virtual-display cleanup is still honoured, double-sampled
    // around the activity snapshot to close the same handoff.
    bool has_stream_session_activity_or_display_cleanup() {
      if (platf::virtual_display_cleanup::in_progress()) {
        return true;
      }
      if (has_stream_session_activity()) {
        return true;
      }
      return platf::virtual_display_cleanup::in_progress();
    }

    void cleanup_virtual_display_if_idle_locked() {
      host_stream_control::activity_guard_t activity;
      if (!activity) return;
      try {
        remote_display_topology::instance().release_drained_normal_game_identities();
        reconcile_remote_monitor_owners();
        if (has_stream_session_activity_or_display_cleanup()) {
          BOOST_LOG(info) << "Skipping virtual display cleanup because a streaming session is active or stopping.";
          return;
        }

        // The shared finalizer also retries configured physical restoration
        // for a paused normal owner without granting generic display cleanup.
        // Re-run it after each owner release so the final release consumes a
        // queued app REVERT exactly once. A startup can queue while the
        // finalizer waits for the helper. Recheck before falling back to
        // cancel cleanup so that it cannot consume a deferred app restore.
        if (stream::session::finalize_shared_runtime_if_idle("managed_display_owner_release") ||
            has_stream_session_activity_or_display_cleanup()) {
          return;
        }
        if (!remote_display_topology::instance().generic_virtual_display_cleanup_allowed()) {
          BOOST_LOG(info) << "Deferring virtual display cleanup until the remaining managed client display sessions release ownership.";
          return;
        }

        cleanup_virtual_display_state(proc::consume_deferred_display_revert());
      } catch (const std::exception &e) {
        BOOST_LOG(warning) << "Virtual display cleanup failed: " << e.what();
      } catch (...) {
        BOOST_LOG(warning) << "Virtual display cleanup failed with an unknown exception.";
      }
    }

    void cleanup_virtual_display_if_idle() {
      host_stream_control::activity_guard_t activity;
      if (!activity) return;
      // Serialize the final owner check through cleanup and exclude a
      // concurrent RTSP or WebRTC start. Callers already holding the lifecycle
      // gate must use cleanup_virtual_display_if_idle_locked().
      std::unique_lock<std::mutex> lifecycle_lock(stream_lifecycle_mutex());
      cleanup_virtual_display_if_idle_locked();
    }

    std::string virtual_display_client_label(
      const rtsp_stream::launch_session_t &launch_session,
      const bool shared_mode
    ) {
      if (shared_mode) {
        return config::nvhttp.sunshine_name.empty() ?
                 "Sunshine Shared Display" :
                 config::nvhttp.sunshine_name + " Shared";
      }
      if (!launch_session.client_name.empty()) {
        return launch_session.client_name;
      }
      if (!launch_session.device_name.empty()) {
        return launch_session.device_name;
      }
      return config::nvhttp.sunshine_name.empty() ? "Sunshine" : config::nvhttp.sunshine_name;
    }

    framegen::stream_start_policy_t make_rtsp_framegen_policy(
      const rtsp_stream::launch_session_t &launch_session,
      const bool uses_virtual_display
    ) {
      return framegen::make_stream_start_policy({
        .fps = launch_session.fps,
        .fps_scaled = launch_session.fps,
        .display_refresh_millihz = launch_session.client_display_refresh_millihz,
        .frame_generation_enabled = launch_session.frame_generation_enabled,
        .gen1_framegen_fix = launch_session.gen1_framegen_fix,
        .gen2_framegen_fix = launch_session.gen2_framegen_fix,
        .lossless_scaling_framegen = launch_session.lossless_scaling_framegen,
        .lossless_rtss_limit = launch_session.lossless_scaling_rtss_limit,
        .frame_generation_provider = launch_session.frame_generation_provider,
        .uses_virtual_display = uses_virtual_display,
        .capture_mode = config::video.capture,
        .auto_capture_uses_wgc = platf::dxgi::should_use_wgc_default(),
        .auto_virtual_framegen_limiter = config::frame_limiter.virtual_display_limiter_enabled(),
        .virtual_display_refresh_multiplier = config::frame_limiter.fixed_virtual_display_refresh_multiplier(),
        .virtual_display_fixed_refresh_millihz = config::frame_limiter.fixed_virtual_display_refresh_millihz(launch_session.client_vrr_requested),
      });
    }

    void apply_rtsp_framegen_refresh_policy(
      rtsp_stream::launch_session_t &launch_session,
      const bool uses_virtual_display,
      const bool include_request_detail_log_fields
    ) {
      const auto framegen_policy = make_rtsp_framegen_policy(launch_session, uses_virtual_display);
      launch_session.framegen_refresh_rate = framegen_policy.framegen_refresh_rate;
      launch_session.framegen_refresh_millihz = framegen_policy.framegen_refresh_millihz;
      launch_session.framegen_refresh_multiplier = framegen_policy.refresh_multiplier;
      launch_session.framegen_fixed_refresh = framegen_policy.fixed_refresh;
      if (uses_virtual_display) {
        display_helper_integration::helpers::resolve_virtual_display_refresh(
          config::video,
          launch_session,
          include_request_detail_log_fields
        );
      }
    }

    VDISPLAY::VirtualDisplayRecoveryParams make_rtsp_virtual_display_recovery_params(
      const rtsp_stream::launch_session_t &launch_session,
      const GUID &virtual_display_guid,
      std::string client_uid,
      std::string client_name
    ) {
      VDISPLAY::VirtualDisplayRecoveryParams recovery_params;
      recovery_params.guid = virtual_display_guid;
      recovery_params.requested_resolution_only = launch_session.requested_resolution_only;
      recovery_params.width = launch_session.resolution_override ?
                                static_cast<uint32_t>(launch_session.resolution_override->width) :
                                (launch_session.width > 0 ? static_cast<uint32_t>(launch_session.width) : 1920u);
      recovery_params.height = launch_session.resolution_override ?
                                 static_cast<uint32_t>(launch_session.resolution_override->height) :
                                 (launch_session.height > 0 ? static_cast<uint32_t>(launch_session.height) : 1080u);

      // Recovery must recreate the exact display request that capture is about
      // to own. In particular, source-display resolution/HDR and fractional
      // frame-generation refresh survive pause and retained-display Resume.
      display_helper_integration::helpers::SessionDisplayConfigurationHelper initial_display_helper(
        config::video,
        launch_session,
        true,
        false
      );
      if (auto initial_configuration = initial_display_helper.initial_virtual_display_configuration()) {
        if (initial_configuration->m_resolution &&
            initial_configuration->m_resolution->m_width > 0 &&
            initial_configuration->m_resolution->m_height > 0) {
          recovery_params.width = initial_configuration->m_resolution->m_width;
          recovery_params.height = initial_configuration->m_resolution->m_height;
          BOOST_LOG(info) << "Virtual display initial resolution resolved from display configuration.";
        }
        if (initial_configuration->m_hdr_state) {
          recovery_params.hdr_requested =
            *initial_configuration->m_hdr_state == display_device::HdrState::Enabled;
          BOOST_LOG(info) << "Virtual display creation HDR state aligned with source-display policy.";
        }
      }

      const bool fixed_vd_refresh = launch_session.framegen_fixed_refresh &&
                                    launch_session.framegen_refresh_millihz &&
                                    *launch_session.framegen_refresh_millihz > 0;
      recovery_params.base_fps_millihz = fixed_vd_refresh ?
                                              *launch_session.framegen_refresh_millihz :
                                            launch_session.client_display_refresh_millihz > 0 ?
                                              launch_session.client_display_refresh_millihz :
                                            framegen::normalize_refresh_millihz(launch_session.fps);
      recovery_params.fps = rtsp_stream::effective_display_refresh_millihz(launch_session);
      if (recovery_params.fps == 0) {
        recovery_params.fps = 60000u;
      }
      recovery_params.framegen_refresh_active =
        (launch_session.framegen_refresh_millihz && *launch_session.framegen_refresh_millihz > 0) ||
        (launch_session.framegen_refresh_rate && *launch_session.framegen_refresh_rate > 0);
      recovery_params.framegen_refresh_multiplier =
        recovery_params.framegen_refresh_active ?
          rtsp_stream::framegen_refresh_multiplier(launch_session) :
          1;
      if (recovery_params.base_fps_millihz > 0 && recovery_params.framegen_refresh_multiplier > 1) {
        const uint64_t minimum =
          static_cast<uint64_t>(recovery_params.base_fps_millihz) *
          static_cast<uint64_t>(recovery_params.framegen_refresh_multiplier);
        recovery_params.fps = std::max(
          recovery_params.fps,
          static_cast<uint32_t>(std::min<uint64_t>(minimum, std::numeric_limits<uint32_t>::max()))
        );
      }
      recovery_params.client_uid = std::move(client_uid);
      recovery_params.client_name = std::move(client_name);
      recovery_params.hdr_profile = launch_session.hdr_profile;
      recovery_params.max_attempts = 3;
      return recovery_params;
    }

    void schedule_rtsp_virtual_display_recovery_monitor(
      std::shared_ptr<rtsp_stream::launch_session_t> recovery_session,
      VDISPLAY::VirtualDisplayRecoveryParams recovery_params,
      const bool include_request_detail_log_fields = true
    ) {
      const GUID recovery_guid = recovery_params.guid;
      recovery_params.should_abort = [recovery_guid]() {
        return !VDISPLAY::is_virtual_display_guid_tracked(recovery_guid);
      };
      recovery_params.on_recovery_success = [recovery_session = std::move(recovery_session), include_request_detail_log_fields](const VDISPLAY::VirtualDisplayCreationResult &result, std::stop_token stop_token) -> std::function<void()> {
          const auto cancelled = [&] {
            return stop_token.stop_requested();
          };
          std::optional<config::runtime_output_override_lease_t> recovery_output_override_lease;
          auto clear_recovery_output_override = util::fail_guard([&] {
            if (recovery_output_override_lease) {
              (void) config::clear_runtime_output_name_override_if_lease(*recovery_output_override_lease);
            }
          });
          const auto wait_or_cancel = [&](std::chrono::milliseconds delay) {
            const auto deadline = std::chrono::steady_clock::now() + delay;
            while (!cancelled()) {
              const auto now = std::chrono::steady_clock::now();
              if (now >= deadline) {
                return false;
              }
              const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
              std::this_thread::sleep_for(std::min(std::max(remaining, std::chrono::milliseconds(1)), std::chrono::milliseconds(50)));
            }
            return true;
          };

          if (cancelled()) {
            return {};
          }
          if (result.device_id && !result.device_id->empty()) {
            recovery_session->virtual_display_device_id = *result.device_id;
            if (cancelled()) {
              return {};
            }
            recovery_output_override_lease = config::publish_recovered_output(
              recovery_session->virtual_display_device_id, stop_token
            );
          }
          if (cancelled()) {
            return {};
          }
          recovery_session->virtual_display_ready_since = result.ready_since;
          recovery_session->virtual_display_hdr_enabled = result.hdr_enabled;
          if (recovery_session->virtual_display) {
            constexpr int kMaxApplyAttempts = 5;
            const auto preparation = proc::display_policy::effective_preparation(config::video.dd.configuration_option, *recovery_session, false, true);
            const bool configure_display = preparation != config::video_t::dd_t::config_option_e::disabled;
            bool applied = false;

            for (int attempt = 1; configure_display && attempt <= kMaxApplyAttempts; ++attempt) {
              if (cancelled()) {
                return {};
              }
              (void) display_helper_integration::disarm_pending_restore(cancelled);
              if (cancelled()) {
                return {};
              }

              auto request = display_helper_integration::helpers::build_request_from_session(
                config::video,
                *recovery_session,
                include_request_detail_log_fields
              );
              if (!request) {
                BOOST_LOG(warning) << "Virtual display recovery: failed to rebuild display helper request after recreation (attempt "
                                   << attempt << "/" << kMaxApplyAttempts << ").";
                if (wait_or_cancel(std::chrono::milliseconds(250 + (attempt - 1) * 250))) {
                  return {};
                }
                continue;
              }

              if (cancelled()) {
                return {};
              }
              // This recovery worker is torn down with the session, so it
              // keeps the short shutdown-class helper IPC timeouts.
              if (display_helper_integration::apply(
                    *request,
                    nullptr,
                    cancelled,
                    display_helper_integration::ApplyRetryPolicy::Full,
                    {},
                    true)) {
                BOOST_LOG(info) << "Virtual display recovery: re-applied session display configuration (including exclusivity) after recreation.";
                applied = true;
                break;
              }
              if (cancelled()) {
                return {};
              }

              BOOST_LOG(warning) << "Virtual display recovery: display helper apply failed after recreation (attempt "
                                 << attempt << "/" << kMaxApplyAttempts << ").";
              if (wait_or_cancel(std::chrono::milliseconds(250 + (attempt - 1) * 250))) {
                return {};
              }
            }

            if (!cancelled() && mail::man) {
              mail::man->event<int>(mail::switch_display)->raise(-1);
            }
            if (cancelled()) {
              return {};
            }
            BOOST_LOG(info) << "Virtual display recovery: requested capture reinit to pick up recreated display"
                            << (!configure_display || applied ? "." : " (apply did not succeed).");
          }
          std::function<void()> rollback_output_override;
          if (recovery_output_override_lease) {
            const auto lease = *recovery_output_override_lease;
            rollback_output_override = [lease] {
              (void) config::clear_runtime_output_name_override_if_lease(lease);
            };
          }
          clear_recovery_output_override.disable();
          return rollback_output_override;
      };

      VDISPLAY::schedule_virtual_display_recovery_monitor(recovery_params);
    }

    void stage_retained_rtsp_virtual_display_recovery(
      VDISPLAY::policy::retained_resume_recovery_rearm_t *rearm,
      const VDISPLAY::policy::retained_resume_reuse_path_e reuse_path,
      const rtsp_stream::launch_session_t &launch_session,
      const std::string &normal_identity_owner,
      const GUID &virtual_display_guid,
      const std::string &device_id,
      const bool include_request_detail_log_fields = true
    ) {
      if (!rearm || normal_identity_owner.empty() || device_id.empty()) {
        return;
      }

      auto recovery_session = std::make_shared<rtsp_stream::launch_session_t>(
        display_helper_integration::helpers::make_display_request_session_snapshot(launch_session)
      );
      recovery_session->client_uuid = normal_identity_owner;
      recovery_session->normal_vdd_owner_uuid = normal_identity_owner;
      recovery_session->unique_id = normal_identity_owner;
      recovery_session->virtual_display = true;
      recovery_session->client_requests_virtual_display = true;
      recovery_session->client_virtual_display_override = true;
      recovery_session->virtual_display_mode_override = config::video_t::virtual_display_mode_e::per_client;
      recovery_session->output_name_override.reset();
      recovery_session->virtual_display_device_id = device_id;
      recovery_session->virtual_display_ready_since = std::chrono::steady_clock::now();
      recovery_session->virtual_display_hdr_enabled.reset();
      const auto framegen_policy = make_rtsp_framegen_policy(launch_session, true);
      recovery_session->framegen_refresh_rate = framegen_policy.framegen_refresh_rate;
      recovery_session->framegen_refresh_millihz = framegen_policy.framegen_refresh_millihz;
      recovery_session->framegen_refresh_multiplier = framegen_policy.refresh_multiplier;
      recovery_session->framegen_fixed_refresh = framegen_policy.fixed_refresh;
      recovery_session->hdr_profile = launch_session.hdr_profile;

      auto recovery_params = make_rtsp_virtual_display_recovery_params(
        *recovery_session,
        virtual_display_guid,
        normal_identity_owner,
        virtual_display_client_label(*recovery_session, false)
      );
      recovery_params.device_id = device_id;
      recovery_params.confirmed_active_at_schedule = true;

      rearm->stage(reuse_path, [
        recovery_session = std::move(recovery_session),
        recovery_params = std::move(recovery_params),
        include_request_detail_log_fields
      ]() mutable {
        schedule_rtsp_virtual_display_recovery_monitor(
          std::move(recovery_session),
          std::move(recovery_params),
          include_request_detail_log_fields
        );
      });
    }

    using display_helper_integration::make_stream_start_restore_disarm;

    video::config_t session_capture_probe_config(const rtsp_stream::launch_session_t &session) {
      video::config_t capture_config {};
      capture_config.width = std::max(1, session.width);
      capture_config.height = std::max(1, session.height);
      const auto refresh_millihz = framegen::normalize_refresh_millihz(std::max(1, session.fps));
      capture_config.framerate = std::max(1, framegen::rounded_fps_from_millihz(refresh_millihz));
      capture_config.framerateX100 = static_cast<int>(refresh_millihz / 10);
      capture_config.dynamicRange = rtsp_stream::hdr_capture_required(session, config::video) ? 1 : 0;
      return capture_config;
    }

    std::optional<std::string> probe_physical_capture(
      video::config_t probe,
      const std::optional<std::string> &preferred_device = std::nullopt,
      const std::function<bool(const std::string &, std::chrono::steady_clock::time_point)> &select_output = nullptr,
      std::optional<std::string> *first_candidate = nullptr
    ) {
      auto devices = display_helper_integration::enumerate_devices(display_device::DeviceEnumerationDetail::Minimal);
      if (!devices) {
        return std::nullopt;
      }
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
      std::erase_if(*devices, [deadline](const auto &device) {
        return std::chrono::steady_clock::now() >= deadline ||
               device.m_device_id.empty() || device.m_display_name.empty() || !device.m_info ||
               VDISPLAY::is_any_managed_virtual_display_output(device.m_device_id) != false;
      });
      if (preferred_device) {
        const auto preferred = std::find_if(devices->begin(), devices->end(), [&](const auto &device) {
          return boost::iequals(*preferred_device, device.m_device_id);
        });
        if (preferred != devices->end()) {
          std::rotate(devices->begin(), preferred, std::next(preferred));
        }
      }
      for (auto it = devices->begin(); it != devices->end(); ++it) {
        const auto &device = *it;
        if (first_candidate && !*first_candidate) {
          *first_candidate = device.m_device_id;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
          break;
        }
        // Share the remaining time across eligible monitors. A stalled encoder
        // or WGC helper on an earlier output must leave time to try the rest.
        const auto device_deadline = now + (deadline - now) / std::distance(it, devices->end());
        if (select_output && !select_output(device.m_device_id, device_deadline)) {
          continue;
        }
        probe.capture_source = video::capture_source_e::exact_output;
        probe.capture_output = device.m_display_name;
        const auto open = [&] {
          const auto attempt_deadline = std::min(device_deadline, std::chrono::steady_clock::now() + std::chrono::seconds(1));
          return video::probe_capture(probe, attempt_deadline);
        };
        auto result = open();
        // The first launch can precede any successful discovery probe.
        if (!select_output && result == video::capture_probe_result_e::encoder_unavailable &&
            !video::probe_encoders_until(device_deadline)) {
          result = open();
        }
        if (result == video::capture_probe_result_e::ready &&
            display_device::active_display_name_for_device_id(device.m_device_id) == probe.capture_output) {
          return device.m_device_id;
        }
      }
      return std::nullopt;
    }

    struct stream_display_startup_t {
      std::chrono::steady_clock::time_point deadline;
      std::optional<std::string> physical_output {};
      std::optional<std::string> physical_candidate {};
      std::optional<std::vector<std::vector<std::string>>> physical_topology {};
      bool encoder_probe_failed = false;
      // Physical fallback clears the session's virtual target, but aborting
      // before RTSP admission still has to unwind displays we created.
      bool created_virtual_display = false;

      bool validate_encoder(std::optional<std::chrono::steady_clock::time_point> until) {
        encoder_probe_failed = until ? video::probe_encoders_until(*until) != 0 :
                                       !video::has_successful_encoder_probe() && video::probe_encoders() != 0;
        return !encoder_probe_failed;
      }
    };

    void resolve_physical_startup_fallback(
      stream_display_startup_t &startup,
      const rtsp_stream::launch_session_t &session
    ) {
      if (startup.physical_output || session.requested_resolution_only) {
        return;
      }
      startup.physical_output = probe_physical_capture(
        session_capture_probe_config(session), std::nullopt, nullptr, &startup.physical_candidate
      );
      // Exclusive APPLY may detach this desktop even if its first open failed.
      // Keep its original topology, but only a verified open shortens the budget.
      if (startup.physical_candidate && !startup.physical_topology) {
        startup.physical_topology = display_helper_integration::capture_physical_topology();
      }
      if (startup.physical_output) {
        startup.deadline -= display_helper_integration::kStreamStartApplyVerificationTimeout - std::chrono::seconds(5);
      }
    }

    void prepare_virtual_display_for_session(
      const std::shared_ptr<rtsp_stream::launch_session_t> &launch_session,
      audio::display_change_hold_t &request_audio_hold,
      bool no_active_sessions,
      bool allow_display_changes,
      bool is_input_only,
      std::optional<std::string> &pending_output_override,
      std::optional<video::encoder_probe_adapter_hint_lease_t> &pending_adapter_hint,
      VDISPLAY::policy::retained_resume_recovery_rearm_t *retained_resume_recovery_rearm,
      const std::function<void()> &disarm_startup_restore,
      const std::function<bool()> &display_startup_cancelled,
      std::chrono::steady_clock::time_point display_startup_deadline,
      const bool preserve_owned_peers = false,
      const bool include_identity_log_fields = true,
      const bool capture_display_recovery = false,
      const bool reserve_normal_identity = true,
      stream_display_startup_t *startup = nullptr
    ) {
      request_audio_hold.capture_if_empty_and_attach(launch_session->audio_context_guard);

      // This routine is the authoritative resolver for normal NVHTTP launch
      // and resume requests. proc::execute must not later re-enable a virtual
      // display after a per-app physical output override selected one.
      launch_session->virtual_display_request_resolved = true;

      auto disable_virtual_display_request = [&]() {
        launch_session->virtual_display = false;
        launch_session->virtual_display_failed = false;
        launch_session->virtual_display_guid_bytes.fill(0);
        launch_session->virtual_display_device_id.clear();
        launch_session->virtual_display_ready_since.reset();
        launch_session->virtual_display_hdr_enabled.reset();
      };

      std::optional<std::string> app_output_override;
      auto app_display_override = proc::display_policy::app_override_e::inherit;
      if (launch_session->output_name_override) {
        app_output_override = boost::algorithm::trim_copy(*launch_session->output_name_override);
      }

      if (app_output_override && !app_output_override->empty() && VDISPLAY::is_virtual_display_selection(*app_output_override)) {
        launch_session->virtual_display = true;
        app_display_override = proc::display_policy::app_override_e::virtual_display;
        app_output_override.reset();
      } else if (app_output_override) {
        app_display_override = proc::display_policy::app_override_e::physical;
      }
      launch_session->virtual_display_recreated_on_demand = false;
      launch_session->virtual_display_needs_resume_apply = false;

      bool config_requests_virtual = config::video.virtual_display_mode != config::video_t::virtual_display_mode_e::disabled;
      if (launch_session->virtual_display_mode_override) {
        config_requests_virtual =
          *launch_session->virtual_display_mode_override != config::video_t::virtual_display_mode_e::disabled;
      }
      const bool forced_sudavda_virtual_display =
        config::video.output_name == VDISPLAY::SUDOVDA_VIRTUAL_DISPLAY_SELECTION;
      const bool client_requests_virtual = launch_session->client_virtual_display_override.value_or(
        launch_session->client_requests_virtual_display
      );
      const bool session_requests_virtual = launch_session->app_metadata && launch_session->app_metadata->virtual_screen;
      const bool launch_requests_physical = launch_session->client_virtual_display_override &&
                                            !*launch_session->client_virtual_display_override;
      bool request_virtual_display = proc::display_policy::resolve_virtual_display_request(
        (config_requests_virtual && !launch_requests_physical) ||
          launch_session->virtual_display || session_requests_virtual || forced_sudavda_virtual_display,
        app_display_override
      ) || client_requests_virtual;
      const auto requested_virtual_display_mode =
        launch_session->virtual_display_mode_override.value_or(config::video.virtual_display_mode);
      const bool shared_virtual_display_mode =
        requested_virtual_display_mode == config::video_t::virtual_display_mode_e::shared;
      auto shared_virtual_display_uuid = VDISPLAY::persistentVirtualDisplayUuid();
      const auto shared_guid_snapshot=http::shared_virtual_display_guid_snapshot();
      if (shared_virtual_display_mode && !shared_guid_snapshot.empty()) {
        try {
          shared_virtual_display_uuid =
            uuid_util::uuid_t::parse(shared_guid_snapshot);
        } catch (...) {
          // Creation uses the same persistent fallback and repairs the stored value.
        }
      }
      const std::string virtual_display_stable_id =
        shared_virtual_display_mode ?
          shared_virtual_display_uuid.string() :
          (!launch_session->client_uuid.empty() ?
             launch_session->client_uuid :
             launch_session->unique_id);
      const auto virtual_display_stable_uuid =
        VDISPLAY::virtualDisplayUuidFromStableId(virtual_display_stable_id);
      GUID virtual_display_stable_guid {};
      std::memcpy(
        &virtual_display_stable_guid,
        virtual_display_stable_uuid.b8,
        sizeof(virtual_display_stable_guid)
      );
      bool has_app_output_override = app_output_override.has_value();
      auto make_framegen_policy = [&](bool uses_virtual_display) {
        return make_rtsp_framegen_policy(*launch_session, uses_virtual_display);
      };
      const auto requested_display_framegen_policy =
        make_framegen_policy(has_app_output_override ? false : request_virtual_display);
      const bool framegen_requires_virtual_display = requested_display_framegen_policy.requires_virtual_display;
      if (framegen_requires_virtual_display) {
        request_virtual_display = true;
        app_output_override.reset();
        has_app_output_override = false;
      }
      auto apply_framegen_refresh_policy = [&](bool uses_virtual_display) {
        apply_rtsp_framegen_refresh_policy(
          *launch_session,
          uses_virtual_display,
          include_identity_log_fields
        );
      };
      launch_session->virtual_display_catalog_error.clear();
      if (no_active_sessions && VDISPLAY::hasOwnedSunshineVirtualDisplays() &&
          (!request_virtual_display || shared_virtual_display_mode) && !VDISPLAY::allowsSharedCatalogCapture()) {
        launch_session->virtual_display_catalog_error = "The retained private catalog requires its owner's private bundled display; the existing target was preserved.";
        return;
      }
      if (!no_active_sessions && !VDISPLAY::allowsSharedCatalogCapture()) {
        launch_session->virtual_display_catalog_error = "Unable to verify that the current capture display has an unrestricted catalog; this client cannot share it.";
        return;
      }
      if (launch_session->requested_resolution_only) {
        if (!request_virtual_display || shared_virtual_display_mode || launch_session->client_uuid.empty() ||
            !config::video.dd.use_sunshine_virtual_display_driver || !no_active_sessions ||
            launch_session->role != remote_session::role_e::game || is_input_only) {
          launch_session->virtual_display_catalog_error =
            "Requested-resolution catalog requires this client's private bundled-driver display at a session boundary; shared, physical and peer sessions cannot use it.";
          return;
        }
        if (!VDISPLAY::supportsRequestedResolutionCatalog()) {
          launch_session->virtual_display_catalog_error =
            "Requested-resolution catalog is unavailable: the opened bundled virtual display producer must support control protocol 3.8 or later.";
          return;
        }
      }
      // The producer owns an immutable catalog. On retained resume, compare it
      // before the cached-device shortcut. Opt-out also replaces a restricted
      // monitor. Query failures must stop opt-out reuse too; verified 3.7
      // full-catalog sessions keep the old path through the inspection helper.
      if (request_virtual_display && no_active_sessions) {
        const auto desired = make_rtsp_virtual_display_recovery_params(
          *launch_session, virtual_display_stable_guid, virtual_display_stable_id, launch_session->client_name);
        const auto matches = VDISPLAY::virtualDisplayCatalogMatches(
          virtual_display_stable_guid, desired.width, desired.height, launch_session->requested_resolution_only);
        if (!matches) {
          launch_session->virtual_display_catalog_error = "Unable to verify the retained virtual display catalog; the existing target was preserved.";
          return;
        }
        if (!config::video.dd.use_sunshine_virtual_display_driver && VDISPLAY::hasOwnedSunshineVirtualDisplays()) {
          launch_session->virtual_display_catalog_error = "The retained Sunshine display still belongs to the bundled provider; select that provider before resuming. The target was preserved.";
          return;
        }
        if (!*matches || launch_session->requested_resolution_only) allow_display_changes = true;
      }
      auto reserve_normal_vdd_identity = [&]() {
        if (!reserve_normal_identity || shared_virtual_display_mode || launch_session->role != remote_session::role_e::game) return true;
        if (launch_session->normal_vdd_identity_token != 0) return true;
        const remote_display_topology::mode_t mode {
          .width = launch_session->width,
          .height = launch_session->height,
          .refresh_hz = launch_session->fps,
          .hdr = rtsp_stream::hdr_capture_required(*launch_session, config::video),
        };
        const auto reservation = remote_display_topology::instance().reserve_normal_game_identity(
          launch_session->client_uuid,
          launch_session->client_name,
          mode
        );
        if (!reservation.accepted) {
          launch_session->normal_vdd_capacity_rejected = true;
          launch_session->virtual_display_failed = true;
          if (include_identity_log_fields) {
            BOOST_LOG(warning) << "Rejecting per-client virtual display for client '" << launch_session->client_uuid
                               << "' because the virtual display client limit has been reached.";
          } else {
            BOOST_LOG(warning) << "Rejecting per-client virtual display because the virtual display client limit has been reached.";
          }
          return false;
        }
        launch_session->normal_vdd_identity_token = reservation.token;
        launch_session->normal_vdd_identity_newly_reserved = reservation.newly_reserved;
        return true;
      };
      if (include_identity_log_fields) {
        BOOST_LOG(debug) << "Display helper: session prep client='" << launch_session->client_name
                         << "' allow_display_changes=" << allow_display_changes
                         << " no_active_sessions=" << no_active_sessions
                         << " request_virtual_display=" << request_virtual_display
                         << " framegen_requires_virtual_display=" << framegen_requires_virtual_display
                         << " previous_virtual_device_id='" << launch_session->virtual_display_device_id
                         << "' active_output='" << config::get_active_output_name()
                         << "' app_output_override='" << (app_output_override ? *app_output_override : std::string {})
                         << "'.";
      } else {
        BOOST_LOG(debug) << "Display helper: preparing session display request.";
      }

      if (!VDISPLAY::policy::should_prepare_display_for_new_session(no_active_sessions)) {
        const auto previous_virtual_display_device_id = launch_session->virtual_display_device_id;
        launch_session->virtual_display = false;
        launch_session->virtual_display_failed = request_virtual_display;
        launch_session->virtual_display_guid_bytes.fill(0);
        launch_session->virtual_display_device_id.clear();
        launch_session->virtual_display_ready_since.reset();
        launch_session->virtual_display_hdr_enabled.reset();
        launch_session->virtual_display_recreated_on_demand = false;
        launch_session->virtual_display_needs_resume_apply = false;
        if (request_virtual_display) {
          if (!reserve_normal_vdd_identity()) return;
          const auto existing_device =
            VDISPLAY::resolveActiveVirtualDisplayDeviceIdForStableId(
              virtual_display_stable_id,
              previous_virtual_display_device_id,
              launch_session->client_name,
              VDISPLAY::policy::allow_generic_resume_fallback()
            );
          if (existing_device &&
              VDISPLAY::configuredRenderAdapterMatchesVirtualDisplay(
                virtual_display_stable_guid,
                "active RTSP/shared virtual display reuse"
              )) {
            launch_session->virtual_display = true;
            launch_session->virtual_display_failed = false;
            launch_session->virtual_display_device_id = *existing_device;
            launch_session->virtual_display_ready_since = std::chrono::steady_clock::now();
            launch_session->virtual_display_hdr_enabled.reset();
            apply_framegen_refresh_policy(true);
            if (include_identity_log_fields) {
              BOOST_LOG(info) << "Display helper: another session is active; joining its validated virtual capture target (device_id="
                              << *existing_device << ").";
            } else {
              BOOST_LOG(info) << "Display helper: another session is active; joining its validated virtual capture target.";
            }
          } else if (existing_device) {
            BOOST_LOG(error) << "Existing virtual display does not match the configured capture adapter; refusing to claim shared-session virtual-display reuse.";
          } else {
            BOOST_LOG(warning) << "Another session is active, but no reusable virtual display was found for this request.";
          }
        } else {
          apply_framegen_refresh_policy(false);
          BOOST_LOG(info) << "Display helper: another session is active; joining its existing capture target without display changes.";
        }
        return;
      }

      if (has_app_output_override && !framegen_requires_virtual_display) {
        request_virtual_display = false;
        disable_virtual_display_request();
        if (!launch_session->virtual_display_mode_override) {
          launch_session->virtual_display_mode_override = config::video_t::virtual_display_mode_e::disabled;
        }
      }

      if (!allow_display_changes) {
        if (request_virtual_display) {
          if (!reserve_normal_vdd_identity()) return;
          if (auto existing_device =
                VDISPLAY::resolveActiveVirtualDisplayDeviceIdForStableId(
                  virtual_display_stable_id,
                  launch_session->virtual_display_device_id,
                  launch_session->client_name,
                  VDISPLAY::policy::allow_generic_resume_fallback()
                )) {
            if (VDISPLAY::configuredRenderAdapterMatchesVirtualDisplay(
                  virtual_display_stable_guid,
                  "RTSP resume virtual display reuse"
                )) {
              launch_session->virtual_display = true;
              launch_session->virtual_display_failed = false;
              launch_session->virtual_display_device_id = *existing_device;
              launch_session->virtual_display_ready_since = std::chrono::steady_clock::now();
              launch_session->virtual_display_hdr_enabled.reset();
              launch_session->virtual_display_needs_resume_apply = true;
              if (startup && !is_input_only && !launch_session->requested_resolution_only) {
                resolve_physical_startup_fallback(*startup, *launch_session);
              }
              config::set_runtime_output_name_override(*existing_device);
              pending_output_override = *existing_device;
              apply_framegen_refresh_policy(true);
              if (!shared_virtual_display_mode && launch_session->normal_vdd_identity_token != 0) {
                stage_retained_rtsp_virtual_display_recovery(
                  retained_resume_recovery_rearm,
                  VDISPLAY::policy::retained_resume_reuse_path_e::prepared_existing_display,
                  *launch_session,
                  virtual_display_stable_id,
                  virtual_display_stable_guid,
                  *existing_device,
                  include_identity_log_fields
                );
              }
              if (include_identity_log_fields) {
                BOOST_LOG(info) << "Display helper: preserving virtual display capture target for resume (device_id="
                                << *existing_device << ").";
              } else {
                BOOST_LOG(info) << "Display helper: preserving virtual display capture target for resume.";
              }
              BOOST_LOG(debug) << "Display helper: preserving capture target and refreshing display state for resume.";
              return;
            }

            launch_session->virtual_display = false;
            launch_session->virtual_display_failed = true;
            launch_session->virtual_display_device_id.clear();
            launch_session->virtual_display_ready_since.reset();
            launch_session->virtual_display_hdr_enabled.reset();
            BOOST_LOG(warning) << "Display helper: existing resume virtual display is on a different or unknown adapter; recreating it on demand.";
          }

          BOOST_LOG(info) << "Display helper: resume requested virtual display capture but no reusable virtual display was found;"
                          << " recreating one on demand.";
          launch_session->virtual_display_recreated_on_demand = true;
        } else {
          if (app_output_override) {
            config::set_runtime_output_name_override(*app_output_override);
            pending_output_override = *app_output_override;
            apply_framegen_refresh_policy(false);
            if (include_identity_log_fields) {
              BOOST_LOG(info) << "Display helper: preserving output override for resume: "
                              << (app_output_override->empty() ? "primary display" : *app_output_override);
            } else {
              BOOST_LOG(info) << "Display helper: preserving configured output selection for resume.";
            }
          } else {
            BOOST_LOG(debug) << "Display helper: skipping virtual display changes for resume.";
          }
          return;
        }
      }

      // Snapshot current display state BEFORE any display enumeration.
      // queryDisplayConfig(QueryType::All) calls during display discovery can activate
      // external dummy plugs, which would pollute the snapshot used for session restore.
      if (no_active_sessions && !capture_display_recovery) {
        if (!display_helper_integration::snapshot_current_display_state(
              display_startup_cancelled,
              display_startup_deadline)) {
          BOOST_LOG(warning) << "Display helper snapshot before session start was not accepted.";
        }
      }


      if (startup && !capture_display_recovery && request_virtual_display && !is_input_only && !launch_session->requested_resolution_only) {
        resolve_physical_startup_fallback(*startup, *launch_session);
        display_startup_deadline = startup->deadline;
      }

      if (app_output_override) {
        config::set_runtime_output_name_override(*app_output_override);
        pending_output_override = *app_output_override;
        if (include_identity_log_fields) {
          BOOST_LOG(info) << "App-specific display override requested: output_name="
                          << (app_output_override->empty() ? "primary display" : *app_output_override);
        } else {
          BOOST_LOG(info) << "Display helper: app-specific output selection requested.";
        }
      }
      if (include_identity_log_fields) {
        BOOST_LOG(debug) << "config_requests_virtual: " << config_requests_virtual;
        BOOST_LOG(debug) << "client_requests_virtual: " << client_requests_virtual;
        BOOST_LOG(debug) << "session_requests_virtual: " << session_requests_virtual;
        BOOST_LOG(debug) << "framegen_requires_virtual_display: " << framegen_requires_virtual_display;
        BOOST_LOG(debug) << "request_virtual_display: " << request_virtual_display;
      } else {
        BOOST_LOG(debug) << "Display helper: evaluating virtual-display policy.";
      }
      // Topology observations never authorize automatic display creation.
      // A normal capture open below must fail for a display reason first.

      if (is_input_only) {
        disable_virtual_display_request();
      } else {
        auto apply_virtual_display_request = [&](bool should_request_virtual_display) {
          if (!should_request_virtual_display) {
            disable_virtual_display_request();
            return;
          }

          if (!reserve_normal_vdd_identity()) return;

          const auto intended_adapter = platf::resolve_preferred_render_adapter(
            config::video.adapter_name,
            config::video.adapter_pnp_id
          );
          if (intended_adapter) {
            pending_adapter_hint =
              video::set_pending_virtual_display_adapter_hint(*intended_adapter.luid);
          } else {
            BOOST_LOG(warning)
              << "Cannot publish the pending virtual-display adapter identity before creation (status="
              << platf::adapter_resolution_status_name(intended_adapter.status) << ").";
          }

          // Driver restart, transport open, watchdog setup and display creation
          // must all stop retrying at the same startup deadline.
          if (display_startup_cancelled()) {
            launch_session->virtual_display = false;
            launch_session->virtual_display_failed = true;
            return;
          }
          std::condition_variable_any creation_timer;
          std::mutex creation_timer_mutex;
          std::stop_source creation_stop;
          std::jthread stop_creation_at_deadline([&](std::stop_token timer_stop) {
            std::unique_lock lock(creation_timer_mutex);
            creation_timer.wait_until(lock, timer_stop, display_startup_deadline, [] { return false; });
            if (!timer_stop.stop_requested()) {
              creation_stop.request_stop();
            }
          });
          const auto stop_token = creation_stop.get_token();

          if (proc::vDisplayDriverStatus.load(std::memory_order_acquire) != VDISPLAY::DRIVER_STATUS::OK) {
            proc::initVDisplayDriver(stop_token);
            const auto driver_status = proc::vDisplayDriverStatus.load(std::memory_order_acquire);
            if (driver_status != VDISPLAY::DRIVER_STATUS::OK) {
              BOOST_LOG(warning) << "Selected virtual display driver unavailable (status=" << static_cast<int>(driver_status) << "). Continuing with best-effort virtual display creation.";
            }
          }

          auto parse_uuid = [](const std::string &value) -> std::optional<uuid_util::uuid_t> {
            if (value.empty()) {
              return std::nullopt;
            }
            try {
              return uuid_util::uuid_t::parse(value);
            } catch (...) {
              return std::nullopt;
            }
          };

          auto ensure_shared_guid = [&]() -> uuid_util::uuid_t {
            const auto persisted=http::shared_virtual_display_guid_snapshot();
            if (!persisted.empty()) {
              if (auto parsed = parse_uuid(persisted)) {
                return *parsed;
              }
            }
            auto generated = VDISPLAY::persistentVirtualDisplayUuid();
            http::set_shared_virtual_display_guid(generated.string());
            nvhttp::save_state();
            return generated;
          };

          const bool shared_mode = shared_virtual_display_mode;
          uuid_util::uuid_t session_uuid;
          if (shared_mode) {
            session_uuid = ensure_shared_guid();
            launch_session->unique_id = session_uuid.string();
          } else if (auto parsed = parse_uuid(launch_session->unique_id)) {
            session_uuid = *parsed;
          } else {
            session_uuid = VDISPLAY::persistentVirtualDisplayUuid();
            launch_session->unique_id = session_uuid.string();
          }

          std::string display_uuid_source;
          if (!shared_mode && !launch_session->client_uuid.empty()) {
            display_uuid_source = launch_session->client_uuid;
            if (include_identity_log_fields) {
              BOOST_LOG(debug) << "Using client UUID for virtual display: " << display_uuid_source;
            } else {
              BOOST_LOG(debug) << "Using paired-client display identity for virtual display.";
            }
          } else {
            display_uuid_source = session_uuid.string();
            if (include_identity_log_fields) {
              BOOST_LOG(debug) << "Using session UUID for virtual display: " << display_uuid_source;
            } else {
              BOOST_LOG(debug) << "Using session identity for virtual display.";
            }
          }

          GUID virtual_display_guid {};
          if (!shared_mode && !launch_session->client_uuid.empty()) {
            const auto client_virtual_display_uuid = VDISPLAY::virtualDisplayUuidFromStableId(launch_session->client_uuid);
            std::memcpy(&virtual_display_guid, client_virtual_display_uuid.b8, sizeof(virtual_display_guid));
            std::copy_n(
              std::cbegin(client_virtual_display_uuid.b8),
              sizeof(client_virtual_display_uuid.b8),
              launch_session->virtual_display_guid_bytes.begin()
            );
          } else {
            std::memcpy(&virtual_display_guid, session_uuid.b8, sizeof(virtual_display_guid));
            std::copy_n(std::cbegin(session_uuid.b8), sizeof(session_uuid.b8), launch_session->virtual_display_guid_bytes.begin());
          }

          const auto client_label = virtual_display_client_label(*launch_session, shared_mode);
          auto recovery_params = make_rtsp_virtual_display_recovery_params(
            *launch_session,
            virtual_display_guid,
            display_uuid_source,
            client_label
          );

          const auto desired_layout = launch_session->virtual_display_layout_override.value_or(config::video.virtual_display_layout);
          const bool wants_extended_layout = desired_layout != config::video_t::virtual_display_layout_e::exclusive;
          if (wants_extended_layout) {
            // HTTP capability discovery can retain a temporary virtual display. The
            // stream creation path removes that probe before it creates the session
            // display, so never carry any existing virtual identity into the stream
            // baseline. The request helper adds exactly the new session display.
            auto topology_snapshot = display_helper_integration::capture_physical_topology();
            if (topology_snapshot) {
              launch_session->virtual_display_topology_snapshot = *topology_snapshot;
            } else {
              launch_session->virtual_display_topology_snapshot.reset();
            }
          } else {
            launch_session->virtual_display_topology_snapshot.reset();
          }


          // Capture physical monitor refresh rates before VD creation so they can be
          // restored after the virtual display is configured (VD creation at (0,0) can
          // cause Windows to reset other monitors' refresh rates).
          if (auto pre_vd_devices = display_helper_integration::enumerate_devices()) {
            std::map<std::string, std::pair<unsigned int, unsigned int>> rates;
            for (const auto &device : *pre_vd_devices) {
              if (device.m_device_id.empty() || !device.m_info ||
                  VDISPLAY::is_virtual_display_output(device.m_device_id)) {
                continue;
              }
              if (const auto *rat = std::get_if<display_device::Rational>(&device.m_info->m_refresh_rate)) {
                rates[device.m_device_id] = {rat->m_numerator, rat->m_denominator};
              } else if (const auto *dbl = std::get_if<double>(&device.m_info->m_refresh_rate)) {
                auto num = static_cast<unsigned int>(std::round(*dbl * 1000));
                rates[device.m_device_id] = {num, 1000u};

              }
            }
            if (!rates.empty()) {
              launch_session->pre_virtual_display_refresh_rates = std::move(rates);
            }
          }
          if (stop_token.stop_requested() || display_startup_cancelled()) {
            launch_session->virtual_display = false;
            launch_session->virtual_display_failed = true;
            return;
          }
          VDISPLAY::setWatchdogFeedingEnabled(true, stop_token);
          const char *hdr_profile = launch_session->hdr_profile ? launch_session->hdr_profile->c_str() : nullptr;
          auto display_info = VDISPLAY::createVirtualDisplay(
            display_uuid_source.c_str(),
            client_label.c_str(),
            hdr_profile,
            recovery_params.width,
            recovery_params.height,
            recovery_params.fps,
            virtual_display_guid,
            recovery_params.base_fps_millihz,
            recovery_params.framegen_refresh_active,
            recovery_params.framegen_refresh_multiplier,
            recovery_params.hdr_requested,
            false,
            !shared_mode,
            preserve_owned_peers || !remote_display_topology::instance().protected_remote_monitor_client_ids().empty(),
            launch_session->requested_resolution_only,
            stop_token
          );
          stop_creation_at_deadline.request_stop();
          if (display_info) {
            if (startup && !display_info->reused_existing) {
              startup->created_virtual_display = true;
            }
            launch_session->virtual_display = true;
            launch_session->virtual_display_failed = false;
            if (display_info->device_id && !display_info->device_id->empty()) {
              launch_session->virtual_display_device_id = *display_info->device_id;
            } else if (auto resolved_device = VDISPLAY::resolveActiveVirtualDisplayDeviceIdForStableId(
                         display_uuid_source,
                         launch_session->virtual_display_device_id,
                         client_label,
                         VDISPLAY::policy::allow_generic_resume_fallback()
                       )) {
              launch_session->virtual_display_device_id = *resolved_device;
            } else {
              launch_session->virtual_display_device_id.clear();
            }
            if (!launch_session->virtual_display_device_id.empty()) {
              config::set_runtime_output_name_override(launch_session->virtual_display_device_id);
              pending_output_override = launch_session->virtual_display_device_id;
              if (pending_adapter_hint) {
                (void) video::mark_pending_virtual_display_adapter_hint_ready_for_verification(
                  *pending_adapter_hint
                );
              }
            }
            launch_session->virtual_display_ready_since = display_info->ready_since;
            launch_session->virtual_display_hdr_enabled = display_info->hdr_enabled;
            if (include_identity_log_fields && display_info->display_name && !display_info->display_name->empty()) {
              BOOST_LOG(info) << "Virtual display created at " << platf::to_utf8(*display_info->display_name);
            } else if (include_identity_log_fields) {
              BOOST_LOG(info) << "Virtual display created (device name pending enumeration).";
            } else {
              BOOST_LOG(info) << "Virtual display created.";
            }

            recovery_params.display_name = display_info->display_name;
            recovery_params.monitor_device_path = display_info->monitor_device_path;
            if (display_info->device_id && !display_info->device_id->empty()) {
              recovery_params.device_id = *display_info->device_id;
            } else if (!launch_session->virtual_display_device_id.empty()) {
              recovery_params.device_id = launch_session->virtual_display_device_id;
            }
            auto recovery_session = std::make_shared<rtsp_stream::launch_session_t>(
              display_helper_integration::helpers::make_display_request_session_snapshot(*launch_session)
            );
            recovery_params.confirmed_active_at_schedule = display_info->confirmed_active;
            schedule_rtsp_virtual_display_recovery_monitor(
              std::move(recovery_session),
              std::move(recovery_params),
              include_identity_log_fields
            );
          } else {
            disable_virtual_display_request();
            launch_session->virtual_display = false;
            launch_session->virtual_display_failed = true;
            launch_session->virtual_display_guid_bytes.fill(0);
            launch_session->virtual_display_device_id.clear();
            launch_session->virtual_display_ready_since.reset();
            launch_session->virtual_display_hdr_enabled.reset();
            launch_session->framegen_refresh_rate.reset();
            launch_session->framegen_refresh_millihz.reset();
            launch_session->framegen_refresh_multiplier = 1;
            launch_session->framegen_fixed_refresh = false;
            if (launch_session->requested_resolution_only) {
              launch_session->virtual_display_catalog_error = "Requested-resolution virtual display creation or producer-state verification failed; no full-catalog fallback was accepted.";
            }
            BOOST_LOG(warning) << "Virtual display creation failed.";
          }
        };

        if (allow_display_changes || launch_session->virtual_display_recreated_on_demand) {
          apply_framegen_refresh_policy(request_virtual_display);

          if (request_virtual_display) {
            // A new virtual-display session supersedes the prior session's restore.
            // Disarm it before any driver mutation; checking first used to return
            // early and made the DISARM below unreachable in the exact race it was
            // intended to prevent.
            const bool virtual_display_mutation_allowed =
              display_helper_integration::request_policy::supersede_restore_for_virtual_display(
                disarm_startup_restore,
                [&] {
                  const bool restoring = display_helper_integration::restore_in_progress(
                    display_startup_cancelled,
                    display_startup_deadline
                  );
                  // Recheck after the liveness probe before admitting mutation.
                  return display_startup_cancelled() ||
                         std::chrono::steady_clock::now() >= display_startup_deadline ||
                         restoring;
                }
              );
            if (!virtual_display_mutation_allowed) {
              BOOST_LOG(warning) << "Display helper: virtual display creation deferred because physical display restoration is still in progress; using physical fallback for this session.";
              launch_session->virtual_display = false;
              launch_session->virtual_display_failed = true;
              launch_session->virtual_display_guid_bytes.fill(0);
              launch_session->virtual_display_device_id.clear();
              launch_session->virtual_display_ready_since.reset();
              launch_session->virtual_display_hdr_enabled.reset();
              apply_framegen_refresh_policy(false);
              return;
            }
          }

          apply_virtual_display_request(request_virtual_display);
          if (launch_session->virtual_display && !launch_session->virtual_display_device_id.empty()) {
            config::set_runtime_output_name_override(launch_session->virtual_display_device_id);
            pending_output_override = launch_session->virtual_display_device_id;
          }
        } else {
          BOOST_LOG(debug) << "Display helper: skipping virtual display changes for resume.";
        }
      }
    }

    bool recover_failed_capture_for_session(
      const std::shared_ptr<rtsp_stream::launch_session_t> &session,
      audio::display_change_hold_t &audio_hold,
      std::optional<std::string> &pending_output_override,
      std::optional<video::encoder_probe_adapter_hint_lease_t> &pending_adapter_hint,
      const bool may_change_display,
      const bool include_identity_log_fields,
      bool &revert_display_configuration,
      VDISPLAY::policy::retained_resume_recovery_rearm_t *retained_rearm = nullptr,
      const bool reserve_normal_identity = true,
      stream_display_startup_t *startup = nullptr
    ) {
      if (session->input_only || session->secondary_game_client || !may_change_display || has_stream_session_activity()) {
        return true;
      }
      auto capture_config = session_capture_probe_config(*session);
      // The normal selector can fall back to another monitor when a configured
      // display is absent. Test that display directly when there is no session pin.
      if (!config::runtime_output_name_override() &&
          !config::video.output_name.empty() &&
          !VDISPLAY::is_virtual_display_selection(config::video.output_name)) {
        capture_config.capture_source = video::capture_source_e::exact_output;
        capture_config.capture_output = config::video.output_name;
      }
      auto probe_session_capture = [&](std::optional<std::chrono::steady_clock::time_point> deadline) {
        // A private catalog cannot use the login desktop while its override
        // waits for unlock, even if the virtual device itself is enumerated.
        if (session->requested_resolution_only &&
            (!session->virtual_display || config::is_virtual_output_override_deferred(session->virtual_display_device_id))) {
          return video::capture_probe_result_e::display_unavailable;
        }
        if (!session->virtual_display) {
          return video::probe_capture(capture_config);
        }

        // A normal capture probe can succeed on the physical desktop while the
        // session's virtual display is still missing from the Windows topology.
        const auto output = display_device::active_display_name_for_device_id(session->virtual_display_device_id);
        if (!output || (deadline && std::chrono::steady_clock::now() >= *deadline)) {
          return video::capture_probe_result_e::display_unavailable;
        }
        auto virtual_capture_config = capture_config;
        virtual_capture_config.capture_source = video::capture_source_e::exact_output;
        virtual_capture_config.capture_output = *output;
        const auto result = video::probe_capture(virtual_capture_config, deadline);
        if (display_device::active_display_name_for_device_id(session->virtual_display_device_id) != output ||
            (deadline && std::chrono::steady_clock::now() >= *deadline)) {
          // The output can disappear even when opening the capture backend succeeded.
          return video::capture_probe_result_e::display_unavailable;
        }
        return result;
      };
      auto cancel_virtual_recovery = [&] {
        if (std::any_of(session->virtual_display_guid_bytes.begin(), session->virtual_display_guid_bytes.end(), [](const auto byte) {
              return byte != 0;
            })) {
          GUID previous_guid {};
          std::memcpy(&previous_guid, session->virtual_display_guid_bytes.data(), sizeof(previous_guid));
          VDISPLAY::cancel_virtual_display_recovery_monitor(previous_guid);
        }
        if (startup) {
          display_helper_integration::cancel_pending_apply_for_session(*session);
        }
        if (retained_rearm) {
          *retained_rearm = {};
        }
      };

      auto use_physical_fallback = [&] {
        if (!startup || session->normal_vdd_capacity_rejected ||
            !session->virtual_display_catalog_error.empty()) {
          return false;
        }
        cancel_virtual_recovery();
        if (session->requested_resolution_only) {
          return false;
        }
        if (session->display_config_preapply_attempted &&
            remote_display_topology::instance().protected_remote_monitor_client_ids().empty()) {
          // Supersede a helper APPLY that timed out while mutating the virtual
          // topology. The physical probe below verifies the resulting output.
          (void) display_helper_integration::disarm_pending_restore(
            {}, std::chrono::steady_clock::now() + std::chrono::milliseconds(500), true
          );
        }
        if (pending_adapter_hint) {
          (void) video::clear_pending_virtual_display_adapter_hint(*pending_adapter_hint);
          pending_adapter_hint.reset();
        }
        const auto &preferred = startup->physical_output ? startup->physical_output : startup->physical_candidate;
        if (preferred && startup->physical_topology &&
            !display_device::active_display_name_for_device_id(*preferred) &&
            remote_display_topology::instance().protected_remote_monitor_client_ids().empty()) {
          // Exclusive virtual setup may have detached the working physical desktop.
          display_helper_integration::restore_physical_topology(*startup->physical_topology);
        }
        // A virtual adapter may have failed validation or selected a different
        // capture backend. Validate the physical adapter before the final open.
        const auto physical = probe_physical_capture(
          capture_config, preferred, [&](const std::string &device_id, auto until) {
            pending_output_override = device_id;
            config::set_runtime_output_name_override(pending_output_override);
            return startup->validate_encoder(until);
          }
        );
        if (!physical) {
          return false;
        }
        if (session->normal_vdd_identity_newly_reserved) {
          remote_display_topology::instance().rollback_normal_game_identity(session->client_uuid, session->normal_vdd_identity_token);
          session->normal_vdd_identity_newly_reserved = false;
          session->normal_vdd_identity_token = 0;
        }
        session->virtual_display = false;
        session->virtual_display_failed = true;
        session->virtual_display_guid_bytes.fill(0);
        session->virtual_display_device_id.clear();
        session->virtual_display_ready_since.reset();
        session->virtual_display_hdr_enabled.reset();
        session->virtual_display_recreated_on_demand = false;
        session->virtual_display_needs_resume_apply = false;
        session->virtual_display_request_resolved = true;
        session->output_name_override = physical;
        session->physical_fallback_output = physical;
        apply_rtsp_framegen_refresh_policy(*session, false, include_identity_log_fields);
        BOOST_LOG(warning) << "Virtual display unavailable for capture; streaming physical display " << *physical << ".";
        return true;
      };

      const auto allow_runtime_retry = [&] {
        return !session->requested_resolution_only &&
               (!startup || (!startup->physical_output && platf::is_lock_screen_active()));
      };
      const auto initial_deadline = startup ? std::optional {startup->deadline} : std::nullopt;
      auto initial = session->virtual_display_failed && !allow_runtime_retry() ?
        video::capture_probe_result_e::display_unavailable : probe_session_capture(initial_deadline);
      if (initial == video::capture_probe_result_e::display_unavailable &&
          session->virtual_display && allow_runtime_retry() &&
          (config::is_virtual_output_override_deferred(session->virtual_display_device_id) ||
           display_helper_integration::has_pending_apply_for_session_display(*session))) {
        // Unlock can require a live stream before the deferred APPLY can run.
        initial = video::probe_capture(capture_config);
        if (initial != video::capture_probe_result_e::display_unavailable) {
          return true;
        }
      }
      if (initial == video::capture_probe_result_e::ready &&
          (!startup || (!session->virtual_display_failed && !startup->encoder_probe_failed))) {
        return true;
      }
      if (!session->virtual_display && !session->virtual_display_failed &&
          initial != video::capture_probe_result_e::display_unavailable) {
        return true;
      }
      if (initial != video::capture_probe_result_e::display_unavailable && allow_runtime_retry()) {
        return true;
      }
      // A monitor can become available during setup. Check before an exclusive
      // recovery can detach it, keeping the original start time for the budget.
      if (startup && !startup->physical_output && !platf::is_lock_screen_active()) {
        resolve_physical_startup_fallback(*startup, *session);
      }
      const bool keep_physical_budget = startup && startup->physical_output;
      if (keep_physical_budget && session->virtual_display_failed && use_physical_fallback()) {
        return true;
      }
      const auto deadline = keep_physical_budget ? startup->deadline :
        std::chrono::steady_clock::now() + display_helper_integration::kStreamStartApplyVerificationTimeout;
      auto recover_virtual = [&] {
        if (std::chrono::steady_clock::now() >= deadline ||
            !remote_display_topology::instance().protected_remote_monitor_client_ids().empty()) {
          return false;
        }
        BOOST_LOG(warning) << "Capture target unavailable; attempting bounded virtual display recovery.";
        revert_display_configuration = true;
        session->capture_display_recovery = true;
        cancel_virtual_recovery();
        session->output_name_override.reset();
        session->virtual_display = true;
        session->client_requests_virtual_display = true;
        session->client_virtual_display_override = true;
        session->virtual_display_mode_override = config::video_t::virtual_display_mode_e::per_client;
        session->virtual_display_layout_override = keep_physical_budget ?
          config::video_t::virtual_display_layout_e::extended : config::video_t::virtual_display_layout_e::exclusive;
        session->dd_config_option_override = keep_physical_budget ?
          config::video_t::dd_t::config_option_e::ensure_active : config::video_t::dd_t::config_option_e::ensure_only_display;
        session->virtual_display_preparation_override = true;
        session->display_preparation_client_virtual_override = true;
        session->display_config_preapplied = false;
        config::set_runtime_output_name_override(std::nullopt);
        pending_output_override.reset();
        if (pending_adapter_hint) {
          (void) video::clear_pending_virtual_display_adapter_hint(*pending_adapter_hint);
          pending_adapter_hint.reset();
        }
        const auto cancelled = [deadline] {
          const auto shutdown = mail::man ? mail::man->event<bool>(mail::shutdown) : nullptr;
          return (shutdown && shutdown->peek()) || std::chrono::steady_clock::now() >= deadline;
        };
        const auto disarm = make_stream_start_restore_disarm(cancelled, deadline);
        prepare_virtual_display_for_session(
          session,
          audio_hold,
          true,
          true,
          false,
          pending_output_override,
          pending_adapter_hint,
          nullptr,
          disarm,
          cancelled,
          deadline,
          false,
          include_identity_log_fields,
          true,
          reserve_normal_identity,
          startup
        );
        if (cancelled() || session->virtual_display_device_id.empty() || session->virtual_display_failed || !session->virtual_display || session->normal_vdd_capacity_rejected || !session->virtual_display_catalog_error.empty()) {
          return false;
        }
        auto request = display_helper_integration::helpers::build_request_from_session(
          config::video,
          *session,
          include_identity_log_fields
        );
        if (!request) {
          return false;
        }
        session->display_config_preapply_attempted = true;
        session->display_config_preapplied = display_helper_integration::apply(
          *request,
          nullptr,
          cancelled,
          display_helper_integration::ApplyRetryPolicy::StreamStart,
          deadline
        );
        if (!session->display_config_preapplied) {
          BOOST_LOG(warning) << "Virtual display setup was not confirmed; checking capture on the recovery display.";
        }
        // The virtual display can select another render adapter. Never carry the
        // synthetic encoder result from the failed physical target into it.
        if (cancelled() || (startup ? !startup->validate_encoder(deadline) :
                            (!video::has_successful_encoder_probe() && video::probe_encoders()))) {
          return false;
        }
        // A delayed or deferred APPLY still needs a capture check on the recovered output.
        const auto retry = probe_session_capture(startup ? std::optional {deadline} : std::nullopt);
        // Browser and locked-desktop sessions can retry transient backend errors.
        return retry == video::capture_probe_result_e::ready ||
               (retry == video::capture_probe_result_e::capture_failed && allow_runtime_retry());
      };
      return recover_virtual() || use_physical_fallback();
    }

  }  // namespace
#endif

#ifdef __linux__
  namespace {
    void cleanup_virtual_display_if_idle_locked() {
      host_stream_control::activity_guard_t activity;
      if (!activity) return;
      try {
        remote_display_topology::instance().release_drained_normal_game_identities();
        reconcile_remote_monitor_owners();
        if (has_stream_session_activity()) {
          BOOST_LOG(info) << "Skipping Linux private-display cleanup because a streaming session is active or stopping.";
          return;
        }
        if (stream::session::finalize_shared_runtime_if_idle("managed_display_owner_release")) {
          return;
        }
        if (remote_display_topology::instance().has_live_managed_client_identity()) {
          BOOST_LOG(info) << "Deferring Linux private-display cleanup until the remaining managed client identities release ownership.";
          return;
        }
        (void) platf::linux_display::backend().revert();
      } catch (const std::exception &error) {
        BOOST_LOG(warning) << "Linux private-display cleanup failed: " << error.what();
      } catch (...) {
        BOOST_LOG(warning) << "Linux private-display cleanup failed with an unknown exception.";
      }
    }

    void cleanup_virtual_display_if_idle() {
      host_stream_control::activity_guard_t activity;
      if (!activity) return;
      std::unique_lock<std::mutex> lifecycle_lock(stream_lifecycle_mutex());
      cleanup_virtual_display_if_idle_locked();
    }
  }  // namespace
#endif

#ifndef _WIN32
  namespace {
    http_encoder_capabilities_t advertised_encoder_capabilities_for_http() {
      std::string adapter_identity;
      const auto publish = [&adapter_identity](video::advertised_encoder_capabilities_t caps, const std::string_view reason) {
        const bool probe_complete = video::has_successful_encoder_probe();
        log_http_encoder_capabilities(caps, probe_complete, adapter_identity, reason);
        return http_encoder_capabilities_t {
          .advertised = std::move(caps),
          .probe_complete = probe_complete,
        };
      };

      if (video::has_successful_encoder_probe()) {
        return publish(video::advertised_encoder_capabilities(false, nullptr, &adapter_identity), "matching-cache");
      }

      std::unique_lock<std::mutex> lifecycle_lock(stream_lifecycle_mutex(), std::try_to_lock);
      if (!lifecycle_lock.owns_lock()) {
        return publish(video::advertised_encoder_capabilities(false, nullptr, &adapter_identity), "lifecycle-gate");
      }
      if (video::has_successful_encoder_probe()) {
        return publish(video::advertised_encoder_capabilities(false, nullptr, &adapter_identity), "matching-cache-after-gate");
      }
      if (has_stream_session_activity()) {
        return publish(video::advertised_encoder_capabilities(false, nullptr, &adapter_identity), "active-or-stopping-session");
      }

      return publish(video::advertised_encoder_capabilities(true, nullptr, &adapter_identity), "idle-probe");
    }
  }  // namespace
#endif

  web_stream_capabilities_t get_web_stream_capabilities() {
    const auto snapshot = advertised_encoder_capabilities_for_http();
    const auto &caps = snapshot.advertised;
    const bool probe_complete = snapshot.probe_complete;
    return {
      .probe_complete = probe_complete,
      .h264 = probe_complete,
      .hevc = probe_complete && caps.hevc_mode >= 2,
      .av1 = probe_complete && caps.av1_mode >= 2,
      .hevc_hdr = probe_complete && caps.hevc_mode >= 3,
      .av1_hdr = probe_complete && caps.av1_mode >= 3,
    };
  }

    // uniqueID, session
    std::unordered_map<std::string, pair_session_t> map_id_sess;
    std::mutex pairing_sessions_mutex;
    constexpr auto pairing_session_expiry = std::chrono::minutes(10);
    client_t client_root;
    std::mutex client_mutex;
    // Serialize layout writes with pairing removal through coordinator updates.
    std::mutex display_layout_mutex;
    std::atomic_bool authorization_state_ready {false};
    std::atomic<uint32_t> session_id_counter;


    using resp_https_t = std::shared_ptr<typename SimpleWeb::ServerBase<SunshineHTTPS>::Response>;
    using req_https_t = std::shared_ptr<typename SimpleWeb::ServerBase<SunshineHTTPS>::Request>;
    using resp_http_t = std::shared_ptr<typename SimpleWeb::ServerBase<SimpleWeb::HTTP>::Response>;
    using req_http_t = std::shared_ptr<typename SimpleWeb::ServerBase<SimpleWeb::HTTP>::Request>;

    enum class op_e {
      ADD,  ///< Add certificate
      REMOVE  ///< Remove certificate
    };

    client_t client_root_snapshot() {
      std::lock_guard<std::mutex> lock(client_mutex);
      client_t snapshot;
      snapshot.named_devices.reserve(client_root.named_devices.size());
      for (const auto &named_cert : client_root.named_devices) {
        if (named_cert) {
          snapshot.named_devices.emplace_back(std::make_shared<crypto::named_cert_t>(*named_cert));
        }
      }
      snapshot.remote_display_layout_json = client_root.remote_display_layout_json;
      return snapshot;
    }

    std::string get_arg(const args_t &args, const char *name, const char *default_value) {
      auto it = args.find(name);
      if (it == std::end(args)) {
        if (default_value != nullptr) {
          return std::string(default_value);
        }


        throw std::out_of_range(name);
      }
      return it->second;
    }


    // Helper function to extract command entries from a JSON object.
    cmd_list_t extract_command_entries(const nlohmann::json &j, const std::string &key) {
      cmd_list_t commands;


      if (j.contains(key)) {
        try {
          for (const auto &item : j.at(key)) {
            try {
              std::string cmd = item.at("cmd").get<std::string>();
              bool elevated = util::get_non_string_json_value<bool>(item, "elevated", false);
              commands.push_back({cmd, elevated});
            } catch (const std::exception &e) {
              BOOST_LOG(warning) << "Error parsing command entry: " << e.what();
            }
          }
        } catch (const std::exception &e) {
          BOOST_LOG(warning) << "Error retrieving key \"" << key << "\": " << e.what();
        }
      } else {
        BOOST_LOG(debug) << "Key \"" << key << "\" not found in the JSON.";

      }

      return commands;
    }


    std::optional<config::video_t::virtual_display_mode_e> parse_virtual_display_mode_override(const std::string &value) {
      if (value.empty()) {
        return std::nullopt;
      }
      const auto normalized = boost::algorithm::to_lower_copy(value);
      if (normalized == "disabled") {
        return config::video_t::virtual_display_mode_e::disabled;
      }
      if (normalized == "per_client") {
        return config::video_t::virtual_display_mode_e::per_client;
      }
      if (normalized == "shared") {
        return config::video_t::virtual_display_mode_e::shared;
      }
      return std::nullopt;
    }


    std::optional<config::video_t::virtual_display_layout_e> parse_virtual_display_layout_override(const std::string &value) {
      if (value.empty()) {
        return std::nullopt;
      }
      const auto normalized = boost::algorithm::to_lower_copy(value);
      if (normalized == "exclusive") {
        return config::video_t::virtual_display_layout_e::exclusive;
      }
      if (normalized == "extended") {
        return config::video_t::virtual_display_layout_e::extended;
      }
      if (normalized == "extended_primary") {
        return config::video_t::virtual_display_layout_e::extended_primary;
      }
      if (normalized == "extended_isolated") {
        return config::video_t::virtual_display_layout_e::extended_isolated;
      }
      if (normalized == "extended_primary_isolated") {
        return config::video_t::virtual_display_layout_e::extended_primary_isolated;
      }
      return std::nullopt;
    }

  using tls_identity::exact_certificate_identity;

  bool build_paired_client_records(
    const client_t &client,
    std::vector<std::string> &certificate_identities,
    std::vector<pairing_policy::paired_client_record_view_t> &records,
    std::vector<crypto::x509_t> *parsed_certificates = nullptr
  ) {
    const auto views = tls_identity::native_client_views(client.named_devices);
    if (!views) {
      certificate_identities.clear();
      records.clear();
      if (parsed_certificates) parsed_certificates->clear();
      return false;
    }
    return tls_identity::build_paired_client_records(
      *views, certificate_identities, records, parsed_certificates);
  }

    bool primary_bootstrap(statefile::json_load_result_e status, const nlohmann::json &snapshot) {
      if (status == statefile::json_load_result_e::missing) return true;
      if (status != statefile::json_load_result_e::loaded || !snapshot.is_object() ||
          (snapshot.contains("root") && !snapshot["root"].is_object())) return false;
      pt::ptree tree;
      std::istringstream input(snapshot.dump());
      pt::read_json(input, tree);
      return statefile::policy::valid_primary_state(tree, true) && !statefile::policy::valid_primary_state(tree, false);
    }

    bool save_state_snapshot_locked(const client_t &client, bool allow_missing_state = false) {
      if (!authorization_state_ready.load(std::memory_order_acquire)) return false;
      const auto &vibeshine_path = statefile::vibeshine_state_path();
      const bool share_state_file = statefile::share_state_file();

      nlohmann::json root;
      // This selector is authoritative. A refusal must never be bypassed by
      // independently choosing an older paired backup over changed credentials.
      const auto primary = statefile::load_primary_state(root);
      if (primary != statefile::json_load_result_e::loaded &&
          !(allow_missing_state && primary == statefile::json_load_result_e::missing)) {
        BOOST_LOG(error) << "Refusing to replace unavailable Vibepollo pairing state.";
        return false;
      }

      root["root"]["uniqueid"] = http::unique_id;
      root["root"]["remote_display_layout"] = client.remote_display_layout_json;
      const auto notifications = update::notification::snapshot(update::state);
      if (share_state_file) {
        update::notification::write_root(root["root"], notifications);
      }

      nlohmann::json named_cert_nodes = nlohmann::json::array();

      std::unordered_set<std::string> unique_certs;
      std::unordered_map<std::string, int> name_counts;

      for (auto &named_cert_p : client.named_devices) {
        if (unique_certs.insert(named_cert_p->cert).second) {
          nlohmann::json named_cert_node = nlohmann::json::object();
          std::string base_name = named_cert_p->name;
          size_t pos = base_name.find(" (");
          if (pos != std::string::npos) {
            base_name = base_name.substr(0, pos);
          }
          int count = name_counts[base_name]++;
          std::string final_name = base_name;
          if (count > 0) {
            final_name += " (" + std::to_string(count + 1) + ")";
          }
          named_cert_node["name"] = final_name;
          named_cert_node["cert"] = named_cert_p->cert;
          named_cert_node["uuid"] = named_cert_p->uuid;
          named_cert_node["display_mode"] = named_cert_p->display_mode;
          if (!named_cert_p->virtual_display_mode_override.empty()) {
            named_cert_node["virtual_display_mode"] = named_cert_p->virtual_display_mode_override;
          }
          if (!named_cert_p->virtual_display_layout_override.empty()) {
            named_cert_node["virtual_display_layout"] = named_cert_p->virtual_display_layout_override;
          }
          if (!named_cert_p->hdr_profile.empty()) {
            named_cert_node["hdr_profile"] = named_cert_p->hdr_profile;
          }
          if (!named_cert_p->output_name_override.empty()) {
            named_cert_node["output_name_override"] = named_cert_p->output_name_override;
          }
          named_cert_node["perm"] = static_cast<uint32_t>(named_cert_p->perm);
          named_cert_node["enabled"] = named_cert_p->enabled;
          named_cert_node["enable_legacy_ordering"] = named_cert_p->enable_legacy_ordering;
          named_cert_node["allow_client_commands"] = named_cert_p->allow_client_commands;
          named_cert_node["allow_sleep"] = named_cert_p->allow_sleep;
          named_cert_node["always_use_virtual_display"] = named_cert_p->always_use_virtual_display;
          named_cert_node["requested_resolution_only"] = named_cert_p->requested_resolution_only;
          if (named_cert_p->prefer_10bit_sdr) {
            named_cert_node["prefer_10bit_sdr"] = true;
          }
          if (named_cert_p->last_seen.has_value()) {
            named_cert_node["last_seen"] = *named_cert_p->last_seen;
          }
          if (!named_cert_p->config_overrides.empty()) {
            named_cert_node["config_overrides"] = named_cert_p->config_overrides;
          }

          if (!named_cert_p->do_cmds.empty()) {
            nlohmann::json do_cmds_node = nlohmann::json::array();
            for (const auto &cmd : named_cert_p->do_cmds) {
              do_cmds_node.push_back(crypto::command_entry_t::serialize(cmd));
            }
            named_cert_node["do"] = do_cmds_node;
          }

          if (!named_cert_p->undo_cmds.empty()) {
            nlohmann::json undo_cmds_node = nlohmann::json::array();
            for (const auto &cmd : named_cert_p->undo_cmds) {
              undo_cmds_node.push_back(crypto::command_entry_t::serialize(cmd));
            }
            named_cert_node["undo"] = undo_cmds_node;
          }

          named_cert_nodes.push_back(named_cert_node);
        }
      }

      root["root"]["named_devices"] = named_cert_nodes;
      root["root"].erase("devices");  // Legacy certificates now have canonical records.

      try {
        if (!state_policy::normalize_snapshot(root)) return false;
        statefile::write_sunshine_state_atomic(root);
      } catch (const std::exception &e) {
        BOOST_LOG(error) << "Couldn't write Vibepollo pairing state: " << e.what();
        return false;
      }

      if (!share_state_file) {
        auto ensure_root = [](pt::ptree &tree) -> pt::ptree & {
          auto it = tree.find("root");
          if (it == tree.not_found()) {
            auto inserted = tree.insert(tree.end(), std::make_pair(std::string("root"), pt::ptree {}));
            return inserted->second;
          }
          return it->second;
        };

        pt::ptree vibeshine_tree;
        if (!statefile::load_json_for_update(vibeshine_path, vibeshine_tree)) return true;

        auto &vibe_root = ensure_root(vibeshine_tree);
        update::notification::write_root(vibe_root, notifications);

#ifdef _WIN32
        const auto persisted_shared_guid=http::shared_virtual_display_guid_snapshot();
        if (!persisted_shared_guid.empty()) {
          vibe_root.put("shared_virtual_display_guid", persisted_shared_guid);
        }
#endif

        try {
          statefile::write_json_atomic(vibeshine_path, vibeshine_tree);
        } catch (const std::exception &e) {
          BOOST_LOG(error) << "Couldn't write "sv << vibeshine_path << ": "sv << e.what();
        }
      }
      return true;
    }

    bool save_state() {
      if (config::sunshine.flags[config::flag::FRESH_STATE]) return true;
      statefile::migrate_recent_state_keys();
      // Match load_state lock order and snapshot only after gaining the state lock.
      std::lock_guard<std::mutex> state_lock(statefile::state_mutex());
      return save_state_snapshot_locked(client_root_snapshot());
    }

    bool load_state() {
      statefile::migrate_recent_state_keys();
      const auto &vibeshine_path = statefile::vibeshine_state_path();
      const bool share_state_file = statefile::share_state_file();
      std::lock_guard layout_lock(display_layout_mutex);
      std::lock_guard<std::mutex> state_lock(statefile::state_mutex());
      struct parsed_state_t {
        client_t client;
        nlohmann::json layout;
        std::vector<statefile::policy::collapsed_pairing_record_t> collapsed;
      };
      const auto parse_state = [](nlohmann::json &tree) -> std::optional<parsed_state_t> {
        try {
          // Named records retain their UUID, permission mask and client commands;
          // a matching legacy alias must never create another authorized client.
          std::vector<statefile::policy::collapsed_pairing_record_t> collapsed;
          if (!state_policy::normalize_snapshot(tree, [](const std::string &pem) {
                return exact_certificate_identity(crypto::x509(pem));
              }, false, &collapsed)) {
            BOOST_LOG(error) << "Vibepollo pairing state contains invalid client certificates.";
            return std::nullopt;
          }
          const auto &root = tree["root"];
          client_t client;
          client.remote_display_layout_json = root.value("remote_display_layout", client.remote_display_layout_json);

          if (root.contains("devices")) {
            for (auto &device_node : root["devices"]) {
              if (device_node.contains("certs")) {
                for (auto &el : device_node["certs"]) {
                  auto named_cert_p = std::make_shared<crypto::named_cert_t>();
                  named_cert_p->name = "";
                  named_cert_p->cert = el.get<std::string>();
                  named_cert_p->uuid = uuid_util::uuid_t::generate().string();
                  named_cert_p->display_mode = "";
                  named_cert_p->output_name_override.clear();
                  named_cert_p->perm = PERM::_all;
                  named_cert_p->enable_legacy_ordering = true;
                  named_cert_p->allow_client_commands = true;
                  named_cert_p->always_use_virtual_display = false;
                  named_cert_p->prefer_10bit_sdr = false;
                  client.named_devices.emplace_back(named_cert_p);
                }
              }
            }
          }


          if (root.contains("named_devices")) {
            for (auto &el : root["named_devices"]) {
              auto named_cert_p = std::make_shared<crypto::named_cert_t>();
              named_cert_p->name = el.value("name", "");
              named_cert_p->cert = el.value("cert", "");
              named_cert_p->uuid = el.value("uuid", "");
              named_cert_p->display_mode = el.value("display_mode", "");
              named_cert_p->hdr_profile = el.value("hdr_profile", "");
              named_cert_p->output_name_override = el.value("output_name_override", "");
              named_cert_p->virtual_display_mode_override = el.value("virtual_display_mode", "");
              named_cert_p->virtual_display_layout_override = el.value("virtual_display_layout", "");
              named_cert_p->perm = (PERM) (util::get_non_string_json_value<uint32_t>(el, "perm", (uint32_t) PERM::_all)) & PERM::_all;
              named_cert_p->enabled = util::get_non_string_json_value<bool>(el, "enabled", true);
              named_cert_p->enable_legacy_ordering = util::get_non_string_json_value<bool>(el, "enable_legacy_ordering", true);
              named_cert_p->allow_client_commands = util::get_non_string_json_value<bool>(el, "allow_client_commands", true);
              named_cert_p->allow_sleep = el.contains("allow_sleep") && el["allow_sleep"].is_boolean() && el["allow_sleep"].get<bool>();
              named_cert_p->always_use_virtual_display = util::get_non_string_json_value<bool>(el, "always_use_virtual_display", false);
              named_cert_p->requested_resolution_only = util::get_non_string_json_value<bool>(el, "requested_resolution_only", false);
              named_cert_p->prefer_10bit_sdr =
                el.contains("prefer_10bit_sdr") && !el["prefer_10bit_sdr"].is_null() &&
                util::get_non_string_json_value<bool>(el, "prefer_10bit_sdr", false);
              if (el.contains("last_seen") && !el["last_seen"].is_null()) {
                named_cert_p->last_seen = util::get_non_string_json_value<std::int64_t>(el, "last_seen", 0);
              } else {
                named_cert_p->last_seen.reset();
              }
              named_cert_p->config_overrides.clear();
              if (el.contains("config_overrides") && el["config_overrides"].is_object()) {
                for (const auto &entry : el["config_overrides"].items()) {
                  if (entry.key().empty()) {
                    continue;
                  }
                  named_cert_p->config_overrides[entry.key()] = entry.value().get<std::string>();
                }
              }
              {
                std::unordered_map<std::string, std::string> normalized_overrides;
                config::merge_config_overrides(normalized_overrides, named_cert_p->config_overrides);
                named_cert_p->config_overrides = std::move(normalized_overrides);
              }
              named_cert_p->do_cmds = extract_command_entries(el, "do");
              named_cert_p->undo_cmds = extract_command_entries(el, "undo");
              client.named_devices.emplace_back(named_cert_p);
            }
          }


          std::vector<std::string> identities;
          std::vector<pairing_policy::paired_client_record_view_t> records;
          if (!build_paired_client_records(client, identities, records)) return std::nullopt;

          // The next normal save persists the repaired layout. Use all paired
          // UUIDs, including disabled clients, and leave physical anchors alone.
          std::unordered_set<std::string_view> paired_clients;
          paired_clients.reserve(records.size());
          for (const auto &record : records) {
            paired_clients.insert(record.uuid);
          }
          auto remote_display_layout = remote_display_topology::reconcile_saved_layout(
            nlohmann::json::parse(client.remote_display_layout_json, nullptr, false), paired_clients
          );
          client.remote_display_layout_json = remote_display_layout.dump();
          return parsed_state_t {std::move(client), std::move(remote_display_layout), std::move(collapsed)};
        } catch (...) {
          BOOST_LOG(error) << "Vibepollo pairing state is malformed.";
          return std::nullopt;
        }
      };
      nlohmann::json tree;
      const auto primary = statefile::load_primary_state(tree);
      if (primary == statefile::json_load_result_e::failed) return false;
      const auto original_tree = tree;
      auto parsed = primary == statefile::json_load_result_e::loaded ? parse_state(tree) : std::nullopt;
      if (!parsed) {
        if (primary_bootstrap(primary, tree) && http::credentials_created_this_run) {
          http::uuid = uuid_util::uuid_t::generate();
          http::unique_id = http::uuid.string();
          authorization_state_ready.store(true, std::memory_order_release);
          if (!save_state_snapshot_locked(client_t {}, true)) {
            authorization_state_ready.store(false, std::memory_order_release);
            return false;
          }
          update::notification::apply(update::state, {});
          return true;
        }
        BOOST_LOG(error) << "No valid Vibepollo pairing snapshot; refusing to create a replacement identity.";
        return false;
      }
      if (!parsed->collapsed.empty()) {
        BOOST_LOG(warning) << "Pairing state had " << parsed->collapsed.size()
                           << " duplicate record(s) from older pairings. Keeping the first record for each certificate.";
        for (const auto &record : parsed->collapsed) {
          BOOST_LOG(warning) << "Pairing state: kept client UUID " << record.kept_uuid << " (record " << record.kept_index
                             << "), removed duplicate UUID " << record.dropped_uuid << " (record " << record.dropped_index << ')';
        }
        const auto original_path = statefile::sunshine_state_path() + ".before-dedupe.bak";
        std::error_code ec;
        if (!fs::exists(original_path, ec) && !ec) {
          try {
            statefile::write_json_atomic(original_path, original_tree);
            BOOST_LOG(info) << "Saved the original pairing state to " << original_path;
          } catch (const std::exception &e) {
            BOOST_LOG(warning) << "Could not save the original pairing state to " << original_path << ": " << e.what();
          }
        }
      }
      // Selection has already restored and validated any recovered snapshot.
      try {
        statefile::write_json_atomic(statefile::sunshine_state_backup_path(), tree);
      } catch (const std::exception &e) {
        BOOST_LOG(warning) << "Could not persist Vibepollo recovery snapshot: " << e.what();
      }
      const auto &root = tree["root"];
      http::unique_id = root["uniqueid"].get<std::string>();
      http::uuid = uuid_util::uuid_t::parse(http::unique_id);
      if (share_state_file) {
        update::notification::apply(update::state, update::notification::read_root(root));
      } else if (!vibeshine_path.empty()) {

        try {
          pt::ptree vibeshine_tree;
          if (statefile::load_json(vibeshine_path, vibeshine_tree) != statefile::json_load_result_e::loaded) {
            throw std::runtime_error("notification state is unavailable");
          }
          update::notification::apply(update::state, update::notification::read_file(vibeshine_tree));
#ifdef _WIN32
          http::set_shared_virtual_display_guid(vibeshine_tree.get("root.shared_virtual_display_guid", ""));
#endif

        } catch (const std::exception &e) {
          BOOST_LOG(warning) << "Couldn't read "sv << vibeshine_path << " for notification state: "sv << e.what();
          update::notification::apply(update::state, {});

#ifdef _WIN32
          http::set_shared_virtual_display_guid({});
#endif
        }
      } else {
        update::notification::apply(update::state, {});
#ifdef _WIN32
        http::set_shared_virtual_display_guid({});
#endif
      }

#ifdef _WIN32
      if (share_state_file && !root.contains("shared_virtual_display_guid")) {
        http::set_shared_virtual_display_guid({});
      }
#endif

      {
        std::lock_guard<std::mutex> lock(client_mutex);
        cert_chain.clear();
        for (auto &named_cert : parsed->client.named_devices) cert_chain.add(named_cert);
        client_root = std::move(parsed->client);
      }
      remote_display_topology::instance().set_layout(std::move(parsed->layout));
      authorization_state_ready.store(true, std::memory_order_release);
      return true;
    }

    bool add_authorized_client(const p_named_cert_t &named_cert_p) {
      const bool transient = config::sunshine.flags[config::flag::FRESH_STATE];
      if (!transient) statefile::migrate_recent_state_keys();
      std::lock_guard<std::mutex> state_lock(statefile::state_mutex());
      std::lock_guard<std::mutex> client_lock(client_mutex);
      if (!transient && !authorization_state_ready.load(std::memory_order_acquire)) return false;
      auto candidate = crypto::x509(named_cert_p->cert);
      if (!candidate) return false;
      auto existing = std::find_if(client_root.named_devices.begin(), client_root.named_devices.end(), [&](const auto &record) {
        auto certificate = crypto::x509(record->cert);
        return certificate && X509_cmp(candidate.get(), certificate.get()) == 0;
      });
      if (existing != client_root.named_devices.end()) {
        // A verified re-pair restores a disabled client's default access while
        // retaining its stable UUID, commands and display preferences.
        if ((*existing)->perm == PERM::_no || !(*existing)->enabled) {
          const auto previous_permissions = (*existing)->perm;
          const auto previously_enabled = (*existing)->enabled;
          if ((*existing)->perm == PERM::_no) (*existing)->perm = PERM::_default;
          (*existing)->enabled = true;
          if (!transient && !save_state_snapshot_locked(client_root)) {
            (*existing)->perm = previous_permissions;
            (*existing)->enabled = previously_enabled;
            return false;
          }
        }
        *named_cert_p = **existing;
        return true;
      }
      if (client_root.named_devices.size() >= pairing_policy::max_paired_clients) return false;
      client_root.named_devices.push_back(named_cert_p);
      std::vector<std::string> identities;
      std::vector<pairing_policy::paired_client_record_view_t> records;
      if (!build_paired_client_records(client_root, identities, records)) {
        client_root.named_devices.pop_back();
        return false;
      }
      if (!transient && !save_state_snapshot_locked(client_root)) {
        client_root.named_devices.pop_back();
        return false;
      }
      cert_chain.add(client_root.named_devices.back());
#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
      system_tray::update_tray_paired(named_cert_p->name);
#endif
      return true;
    }

    struct resolved_client_identity_t {
      std::string uuid;
      std::string name;
    };

    tls_identity::native_store_t tls_client_identities;
    remote_session::cached_game_tiles_t cached_running_game_tiles;

  bool paired_client_uuid_enabled(const std::string_view uuid, const PERM expected_permissions) {
    std::lock_guard<std::mutex> lock(client_mutex);
    // Preserve the final current-mask check after launch preparation.
    return tls_identity::current_native_permissions_match(client_root.named_devices, uuid, expected_permissions);
  }

    void forget_tls_client_identity(req_https_t request) {
      tls_client_identities.reset(request);
    }

  void forget_tls_client_identities_for_uuid(const std::string_view uuid) {
    tls_client_identities.revoke(uuid);
  }

  void clear_tls_client_identities() {
    tls_client_identities.clear();
  }

    std::optional<resolved_client_identity_t> get_remembered_tls_client_identity(req_https_t request) {
      std::lock_guard<std::mutex> client_lock(client_mutex);
      if (auto current = tls_client_identities.resolve_snapshot(request, client_root.named_devices)) {
        return resolved_client_identity_t {current->uuid, current->name};
      }
      return std::nullopt;
    }

    std::mutex launch_request_mutex;
    // Configured-app process transitions are serialized independently from
    // RTSP admission. Synthetic remote controls use per-entry admission and
    // do not take this mutex.
    remote_session::normal_app_transition_gate_t normal_http_app_transition_mutex;
    std::mutex stream_lifecycle_gate;

    std::mutex &stream_lifecycle_mutex() {
      return stream_lifecycle_gate;
    }

#ifdef _WIN32
  bool recover_capture_display_for_webrtc(
    const std::shared_ptr<rtsp_stream::launch_session_t> &session,
    audio::display_change_hold_t &audio_hold
  ) {
    std::optional<std::string> output;
    std::optional<video::encoder_probe_adapter_hint_lease_t> hint;
    auto clear_hint = util::fail_guard([&] {
      if (hint) {
        (void) video::clear_pending_virtual_display_adapter_hint(*hint);
      }
    });
    bool recovered = false;
    auto clear_failed_output = util::fail_guard([&] {
      if (!recovered && output) {
        config::set_runtime_output_name_override(std::nullopt);
      }
    });
    bool revert = false;
    // Browser displays are owned by WebRTC capture, which can run without
    // an app. Do not create an app identity that its teardown cannot drain.
    recovered = recover_failed_capture_for_session(session, audio_hold, output, hint, true, true, revert, nullptr, false);
    return recovered;
  }

  void rollback_capture_display_recovery(const std::shared_ptr<rtsp_stream::launch_session_t> &session) {
    if (!session->capture_display_recovery) {
      return;
    }
    if (session->normal_vdd_identity_newly_reserved) {
      remote_display_topology::instance().rollback_normal_game_identity(
        session->client_uuid,
        session->normal_vdd_identity_token
      );
    }
    // The caller still owns lifecycle admission. No peer could have acquired
    // the exclusive recovery display before this failed startup is unwound.
    if (!has_stream_session_activity()) {
      (void) platf::virtual_display_cleanup::run("capture_recovery_aborted", true);
    }
  }
#endif

#ifdef _WIN32
  void terminate_all_streams_from_host(const std::function<bool()> &authorized) {
    const bool drained = host_stream_control::terminate(authorized, [&] {
      std::lock_guard cancel_lock {launch_request_mutex};
      if (!authorized()) return;
      stream::session::cleanup_reservation_t cleanup_reservation;
      BOOST_LOG(info) << "Host end-stream shortcut: ending all streams and restoring the physical desktop.";
      // Existing natural reapers/closes/expiry notifications have drained.
      // Joins acquire lifecycle themselves; admission is closed without holding
      // lifecycle, so terminal-owned nested cleanup cannot deadlock on it.
      rtsp_stream::terminate_sessions(false);
      webrtc_stream::shutdown_all_sessions();
      proc::proc.terminate();
      remote_session::notify_monitor_shutdown();
      {
        // Old queued RTSP workers no longer own this epoch. Complete ordinary
        // runtime cleanup/config restoration before the final physical restore.
        std::unique_lock lifecycle_lock {stream_lifecycle_mutex()};
        (void) stream::session::finalize_shared_runtime_if_idle("host_end_stream");
        // A false finalizer result can mean either no armed work or retained
        // ownership after topology failure. Only the former is safe to finish.
        if (stream::session::has_shared_runtime_owner() ||
            !remote_display_topology::instance().shutdown_complete()) {
          BOOST_LOG(error) << "Host end-stream shortcut: runtime/display ownership remains; physical recovery deferred. Retry after the teardown or topology failure is resolved.";
          return;
        }
      }
      const auto cleanup = platf::virtual_display_cleanup::terminate_all("end_stream_hotkey");
      if (!cleanup.virtual_displays_removed || !cleanup.physical_display_recovered) {
        BOOST_LOG(warning) << "Host end-stream shortcut: display recovery did not confirm an active physical monitor.";
      }
    });
    if (!drained) {
      BOOST_LOG(warning) << "Host end-stream shortcut: authorization changed or in-process activity did not drain within 30 seconds; physical recovery was not attempted.";
    }
  }
#endif

    std::unique_lock<std::mutex> acquire_stream_start_lifecycle_lock() {
      bool waited_for_teardown = false;
      for (;;) {
        std::unique_lock<std::mutex> lifecycle_lock {stream_lifecycle_gate};
        if (stream::session::teardown_sessions.load(std::memory_order_acquire) == 0) {
          if (waited_for_teardown) {
            BOOST_LOG(debug) << "Stream start: prior RTSP teardown completed; lifecycle gate acquired.";
          }
          return lifecycle_lock;
        }

        if (!waited_for_teardown) {
          waited_for_teardown = true;
          BOOST_LOG(debug) << "Stream start: yielding lifecycle gate to prior RTSP teardown.";
        }
        lifecycle_lock.unlock();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }

    std::string resolve_known_client_uuid_from_launch_id(const std::string &launch_unique_id) {
      if (launch_unique_id.empty()) {
        return {};
      }

      std::lock_guard<std::mutex> lock(client_mutex);
      for (const auto &named_cert : client_root.named_devices) {
        if (named_cert && named_cert->uuid == launch_unique_id) {
          return launch_unique_id;
        }
      }

      BOOST_LOG(debug) << "Ignoring unmatched launch uniqueid for per-client settings.";
      return {};
    }

    bool is_placeholder_client_name(const std::string &name) {
      const auto trimmed = boost::algorithm::trim_copy(name);
      return boost::iequals(trimmed, "self");
    }

    std::string display_client_name_for_session(const std::string &paired_name, const std::string &device_name, const std::string &host_name) {
      const auto paired = boost::algorithm::trim_copy(paired_name);
      const auto device = boost::algorithm::trim_copy(device_name);
      const auto host = boost::algorithm::trim_copy(host_name);

      if (!paired.empty() && !is_placeholder_client_name(paired)) {
        return paired;
      }
      if (!device.empty() && !is_placeholder_client_name(device)) {
        return device;
      }
      if (!host.empty() && !is_placeholder_client_name(host)) {
        return host;
      }
      return "Sunshine"s;
    }

    std::string client_name_for_uuid(const std::string &uuid) {
      if (uuid.empty()) {
        return {};
      }

      std::lock_guard<std::mutex> lock(client_mutex);
      for (const auto &named_cert : client_root.named_devices) {
        if (named_cert && named_cert->uuid == uuid) {
          return named_cert->name;
        }
      }
      return {};
    }

    resolved_client_identity_t resolve_client_identity(req_https_t request, const verified_client_t &verified_client) {
      if (auto remembered = get_remembered_tls_client_identity(request)) {
        return *remembered;
      }

      resolved_client_identity_t identity;
      if (verified_client) {
        identity.uuid = verified_client->uuid;
        identity.name = verified_client->name;
      }
      return identity;
    }

    /**
     * @brief Capture display-warning intent from the same snapshots used by session assembly.
     * @param args Original request; only literal virtualDisplay=0 requests this warning.
     * @param client Authenticated paired-client snapshot used to assemble display fields.
     * @param app Application snapshot used to assemble display fields, or no application.
     * @return Whether removing only the explicit wire disable would request a virtual mode.
     * @note Capture before preparation; never re-read mutable settings after admission.
     */
    template<class Client, class App>
    bool client_display_warning_requested(const args_t &args, const Client &client, const App &app) {
      if (get_arg(args, "virtualDisplay", "") != "0") return false;
      std::optional<config::video_t::virtual_display_mode_e> mode;
      std::optional<std::string> output;
      bool client_requests_virtual = false;
      if (client) {
        client_requests_virtual = client->always_use_virtual_display;
        if (!client->output_name_override.empty()) output = client->output_name_override;
        mode = parse_virtual_display_mode_override(client->virtual_display_mode_override);
      }
      if (app) {
        if (!mode) mode = app->virtual_display_mode_override;
        if (!output) output = app->output_name_override;
      }
      auto output_choice = proc::display_policy::app_override_e::inherit;
      if (output) {
        const auto trimmed = boost::algorithm::trim_copy(*output);
        output_choice = !trimmed.empty() && VDISPLAY::policy::is_virtual_display_selection(trimmed, true) ?
                          proc::display_policy::app_override_e::virtual_display : proc::display_policy::app_override_e::physical;
      }
      // Layout-only and legacy app flags do not consistently request creation on
      // both Launch and Resume. Do not attribute those paths to the wire disable.
      const bool mode_requests_virtual = mode.value_or(config::video.virtual_display_mode) !=
                                         config::video_t::virtual_display_mode_e::disabled;
      return proc::display_policy::resolve_virtual_display_request(mode_requests_virtual, output_choice) || client_requests_virtual;
    }

    /**
     * @brief Add one nonfatal warning to the response of a stream that is starting.
     * @param tree Launch or resume response; any status other than 200 is left alone.
     * @param code Stable identifier a client may map to its own translated text.
     * @param message Plain text for clients without their own text for the code;
     *        older clients ignore it. Keep it short: at most 512 UTF-8 bytes.
     * @note A warning never changes whether the stream starts. Clients accept one
     *       warning per response, so the first one added wins.
     */
    void add_client_warning(pt::ptree &tree, const std::string_view code, const std::string_view message) {
      if (tree.get<int>("root.<xmlattr>.status_code", 0) != 200 || tree.get_child_optional("root.clientWarning")) {
        return;
      }
      tree.put("root.clientWarning", std::string {code});
      // XML 1.0 forbids most control characters, and a strict client could reject
      // the whole response for one. Keep line breaks; tabs and CRs become spaces.
      std::string text;
      text.reserve(message.size());
      for (const char ch : message) {
        if (ch == '\n' || static_cast<unsigned char>(ch) >= 0x20) {
          text.push_back(ch);
        } else if (ch == '\t' || ch == '\r') {
          text.push_back(' ');
        }
      }
      // Clients drop longer text, so send only a message they can show.
      constexpr std::size_t max_message_bytes = 512;
      if (!text.empty() && text.size() <= max_message_bytes) {
        tree.put("root.clientWarningMessage", text);
      }
    }

    /**
     * @brief Append the captured warning only after successful normal RTSP admission.
     * @param tree Successful response; existing fields remain unchanged.
     * @param session Prepared session with immutable request-time warning intent.
     * @param joining_existing Whether an existing capture output is being joined.
     */
    void add_client_display_warning(pt::ptree &tree, const rtsp_stream::launch_session_t &session, bool joining_existing) {
      if (!session.client_display_warning_requested || joining_existing ||
          session.input_only || session.role != remote_session::role_e::game || session.virtual_display || session.virtual_display_failed ||
          tree.get<int>("root.<xmlattr>.status_code", 0) != 200) {
        return;
      }
  #ifdef __linux__
      // An existing compositor scene ignores virtual-display requests altogether.
      if (!platf::linux_display::backend().capabilities().independent_outputs) return;
  #endif
      add_client_warning(
        tree,
        "virtual_display_disabled_by_client",
        "Your client disabled the virtual display requested by the host. Streaming continues with the existing display. "
        "To use a virtual display, enable it in your client."
      );
    }

    /**
     * @brief Resolve preparation after all launch or resumed-app display fields are present.
     * @param session Session carrying the original client display-policy choice.
     * @param client Verified paired-client snapshot for this request.
     */
    void finalize_display_preparation(rtsp_stream::launch_session_t &session, const verified_client_t &client) {
      const auto client_virtual = session.display_preparation_client_virtual_override;
      const auto preparation = proc::display_policy::resolve_preparation(
        config::video.dd.configuration_option,
        session.dd_config_option_override,
        proc::display_policy::preparation_override(client->config_overrides),
        client_virtual.value_or(false),
        client_virtual.value_or(proc::display_policy::virtual_display_override(session).value_or(
          session.app_metadata && session.app_metadata->virtual_screen
        ))
      );
      session.dd_config_option_override = preparation.option;
      session.virtual_display_preparation_override = preparation.virtual_override;
    }

    bool system_remote_app_removed(remote_session::control_e control) {
    if (control != remote_session::control_e::input && control != remote_session::control_e::monitor) return false;
    try {
      std::lock_guard lock {confighttp::apps_file_mutex()};
      const auto apps_file = nlohmann::json::parse(file_handler::read_file(config::stream.file_apps.c_str()));
      const auto key = control == remote_session::control_e::input ? "input" : "monitor";
      return apps_file.contains("removed-system-apps") && apps_file["removed-system-apps"].is_object() &&
             apps_file["removed-system-apps"].contains(key);
    } catch (const std::exception &e) {
      BOOST_LOG(warning) << "Unable to read system app visibility: " << e.what();
      return false;
    }
  }

  std::vector<remote_session::app_t> remote_configured_catalogue(const std::vector<proc::ctx_t> &configured_apps) {
      std::vector<remote_session::app_t> result;
      result.reserve(configured_apps.size());
      for (const auto &configured : configured_apps) {
        result.push_back({static_cast<std::int32_t>(util::from_view(configured.id)), configured.uuid, configured.name, false, configured.remote_monitor_profile, configured.id_aliases});
      }
      return result;
    }

    static std::shared_ptr<rtsp_stream::launch_session_t> make_launch_session_from_snapshot(
      bool host_audio,
      bool input_only,
      const args_t &args,
      const verified_client_t &verified_client,
      const resolved_client_identity_t *resolved_client_identity,
      req_https_t request,
      bool use_app_color_preference = true,
      bool include_identity_log_fields = true
    ) {
      auto launch_session = std::make_shared<rtsp_stream::launch_session_t>();

      launch_session->id = ++session_id_counter;
      launch_session->appid = 0;
      launch_session->gen1_framegen_fix = false;
      launch_session->gen2_framegen_fix = false;
      launch_session->frame_generation_enabled = false;
      launch_session->lossless_scaling_framegen = false;
      launch_session->framegen_refresh_rate.reset();
      launch_session->framegen_refresh_millihz.reset();
      launch_session->framegen_refresh_multiplier = 1;
      launch_session->framegen_fixed_refresh = false;
      launch_session->lossless_scaling_target_fps.reset();
      launch_session->lossless_scaling_rtss_limit.reset();
      launch_session->frame_generation_provider = "lossless-scaling";
      launch_session->client_vrr_requested = false;
#ifdef _WIN32
#endif
      const auto identity_uuid = resolved_client_identity ? resolved_client_identity->uuid : (verified_client ? verified_client->uuid : std::string());
      const auto identity_name = resolved_client_identity ? resolved_client_identity->name : (verified_client ? verified_client->name : std::string());
      launch_session->device_name = identity_name.empty() ? config::nvhttp.sunshine_name : identity_name;
      launch_session->virtual_display = false;
      launch_session->virtual_display_guid_bytes.fill(0);
      launch_session->virtual_display_device_id.clear();
      launch_session->virtual_display_ready_since.reset();
      launch_session->virtual_display_hdr_enabled.reset();
      launch_session->app_metadata.reset();
      launch_session->client_uuid = identity_uuid;
      launch_session->client_name = identity_name;
      launch_session->hdr_profile.reset();
      launch_session->client_display_mode_override = false;
      launch_session->client_display_refresh_millihz = 0;
      launch_session->client_requests_virtual_display = false;
      launch_session->client_virtual_display_override.reset();
      launch_session->resolution_override.reset();
      launch_session->scale_factor = 100;
      launch_session->virtual_display_failed = false;


      auto client_name_arg = get_arg(args, "clientName", "");
      if (!client_name_arg.empty()) {
        if (launch_session->client_name.empty()) {
          launch_session->client_name = client_name_arg;

        }
        launch_session->device_name = client_name_arg;
      }

      // A launch uniqueid is client supplied and cannot authorize a caller.
      // The paired TLS certificate is the only identity used for a session
      // role, per-client settings, or monitor ownership.
      const auto launch_client_uuid = resolve_known_client_uuid_from_launch_id(get_arg(args, "uniqueid", ""));
      if (!launch_client_uuid.empty() && launch_client_uuid != launch_session->client_uuid) {
        BOOST_LOG(warning) << "Ignoring launch uniqueid that conflicts with the authenticated TLS client identity.";
      }

      // If launched from client
      if (launch_session->client_uuid != http::unique_id) {
        auto rikey = util::from_hex_vec(get_arg(args, "rikey"), true);
        std::copy(rikey.cbegin(), rikey.cend(), std::back_inserter(launch_session->gcm_key));

        launch_session->host_audio = host_audio;

        // Encrypted RTSP is enabled with client reported corever >= 1
        auto corever = util::from_view(get_arg(args, "corever", "0"));
        if (corever >= 1) {
          launch_session->rtsp_cipher = crypto::cipher::gcm_t {
            launch_session->gcm_key,
            false
          };
          launch_session->rtsp_iv_counter = 0;
        }
        launch_session->rtsp_url_scheme = launch_session->rtsp_cipher ? "rtspenc://"s : "rtsp://"s;

        // Generate the unique identifiers for this connection that we will send later during RTSP handshake
        unsigned char raw_payload[8];
        RAND_bytes(raw_payload, sizeof(raw_payload));
        launch_session->av_ping_payload = util::hex_vec(raw_payload);
        RAND_bytes((unsigned char *) &launch_session->control_connect_data, sizeof(launch_session->control_connect_data));

        launch_session->iv.resize(16);
        uint32_t prepend_iv = util::endian::big<uint32_t>(static_cast<uint32_t>(util::from_view(get_arg(args, "rikeyid"))));
        auto prepend_iv_p = (uint8_t *) &prepend_iv;
        std::copy(prepend_iv_p, prepend_iv_p + sizeof(prepend_iv), std::begin(launch_session->iv));
      }

      struct parsed_display_mode_t {
        int width = 0;
        int height = 0;
        std::uint32_t refresh_millihz = 0;
      };
      const auto parse_display_mode = [](const std::string &mode_text) -> std::optional<parsed_display_mode_t> {
        constexpr std::uint32_t kMinRefreshMillihz = 10'000;
        constexpr std::uint32_t kMaxRefreshMillihz = 1'000'000;
        const auto parse_unsigned = [](std::string_view value, std::uint32_t maximum, std::uint32_t &result) {
          if (value.empty()) {
            return false;
          }
          std::uint64_t parsed = 0;
          for (const char ch : value) {
            if (ch < '0' || ch > '9') {
              return false;
            }
            const auto digit = static_cast<std::uint32_t>(ch - '0');
            if (parsed > (maximum - digit) / 10) {
              return false;
            }
            parsed = parsed * 10 + digit;
          }
          result = static_cast<std::uint32_t>(parsed);
          return true;
        };

        const auto first_separator = mode_text.find('x');
        const auto second_separator = first_separator == std::string::npos ? std::string::npos : mode_text.find('x', first_separator + 1);
        if (first_separator == std::string::npos || second_separator == std::string::npos ||
            mode_text.find('x', second_separator + 1) != std::string::npos) {
          return std::nullopt;
        }

        std::uint32_t width = 0;
        std::uint32_t height = 0;
        if (!parse_unsigned(std::string_view(mode_text).substr(0, first_separator), static_cast<std::uint32_t>(std::numeric_limits<int>::max()), width) ||
            !parse_unsigned(std::string_view(mode_text).substr(first_separator + 1, second_separator - first_separator - 1), static_cast<std::uint32_t>(std::numeric_limits<int>::max()), height)) {
          return std::nullopt;
        }

        const std::string_view refresh_text {mode_text.data() + second_separator + 1, mode_text.size() - second_separator - 1};
        const auto decimal_point = refresh_text.find('.');
        std::uint32_t refresh_millihz = 0;
        if (decimal_point == std::string_view::npos) {
          std::uint32_t raw_refresh = 0;
          if (!parse_unsigned(refresh_text, kMaxRefreshMillihz, raw_refresh)) {
            return std::nullopt;
          }
          // Vibepollo's legacy mode values at or above 1000 are already millihertz.
          refresh_millihz = raw_refresh >= 1000 ? raw_refresh : raw_refresh * 1000;
        } else {
          if (refresh_text.find('.', decimal_point + 1) != std::string_view::npos) {
            return std::nullopt;
          }
          std::uint32_t whole_hertz = 0;
          std::uint32_t fractional_millihz = 0;
          const auto fractional = refresh_text.substr(decimal_point + 1);
          if (fractional.empty() || fractional.size() > 3 ||
              !parse_unsigned(refresh_text.substr(0, decimal_point), 1000, whole_hertz) ||
              !parse_unsigned(fractional, 999, fractional_millihz)) {
            return std::nullopt;
          }
          const auto scale = fractional.size() == 1 ? 100u : fractional.size() == 2 ? 10u : 1u;
          refresh_millihz = whole_hertz * 1000 + fractional_millihz * scale;
        }

        if (width == 0 || height == 0 || refresh_millihz < kMinRefreshMillihz || refresh_millihz > kMaxRefreshMillihz) {
          return std::nullopt;
        }
        return parsed_display_mode_t {
          .width = static_cast<int>(width),
          .height = static_cast<int>(height),
          .refresh_millihz = refresh_millihz,
        };
      };

      const auto requested_mode_text = get_arg(args, "mode", config::video.fallback_mode.c_str());
      if (const auto requested_mode = parse_display_mode(requested_mode_text)) {
        launch_session->exact_requested_refresh_millihz = requested_mode->refresh_millihz;
        launch_session->width = requested_mode->width;
        launch_session->height = requested_mode->height;
        launch_session->fps = static_cast<int>(requested_mode->refresh_millihz);
      } else {
        if (include_identity_log_fields) {
          BOOST_LOG(warning) << "Failed to parse requested display mode '" << requested_mode_text << "'; using 1920x1080x60.";
        } else {
          BOOST_LOG(warning) << "Failed to parse the requested display mode; using the fallback.";
        }
        launch_session->width = 1920;
        launch_session->height = 1080;
        launch_session->fps = 60000;
      }
      if (include_identity_log_fields) {
        BOOST_LOG(info) << "Display mode for client ["sv << verified_client->name << "] requested to ["sv << requested_mode_text << ']';
      } else {
        BOOST_LOG(info) << "Requested display mode accepted.";
      }

      if (verified_client->display_mode.empty()) {
        launch_session->client_display_mode_override = false;
      } else if (const auto display_mode = parse_display_mode(verified_client->display_mode)) {
        // The per-client display mode controls the presentation/RTSS rate, but
        // does not overwrite the client-selected stream cadence.
        launch_session->width = display_mode->width;
        launch_session->height = display_mode->height;
        launch_session->client_display_mode_override = true;
        launch_session->client_display_refresh_millihz = display_mode->refresh_millihz;
        if (include_identity_log_fields) {
          BOOST_LOG(info) << "Display mode for client ["sv << verified_client->name << "] overridden to ["sv << verified_client->display_mode << ']';
        } else {
          BOOST_LOG(info) << "Applied paired-client display mode override.";
        }
      } else {
        if (include_identity_log_fields) {
          BOOST_LOG(warning) << "Failed to parse client display mode override: " << verified_client->display_mode;
        } else {
          BOOST_LOG(warning) << "Failed to parse the paired-client display mode override.";
        }
        launch_session->client_display_mode_override = false;
      }

      if (!verified_client->virtual_display_mode_override.empty()) {
        if (const auto parsed_mode = parse_virtual_display_mode_override(verified_client->virtual_display_mode_override)) {
          launch_session->virtual_display_mode_override = *parsed_mode;
        }
      }
      if (!verified_client->virtual_display_layout_override.empty()) {
        if (const auto parsed_layout = parse_virtual_display_layout_override(verified_client->virtual_display_layout_override)) {
          launch_session->virtual_display_layout_override = *parsed_layout;
        }
      }
      launch_session->client_requests_virtual_display = verified_client->always_use_virtual_display;
      launch_session->requested_resolution_only = verified_client->requested_resolution_only;
      if (!verified_client->hdr_profile.empty()) {
        launch_session->hdr_profile = verified_client->hdr_profile;
      }
      launch_session->unique_id = get_arg(args, "uniqueid", "unknown");
      launch_session->perm = verified_client->perm;
      const auto launch_appid_arg = get_arg(args, "appid", "0");
      const auto launch_appuuid_arg = get_arg(args, "appuuid", "");
      const auto launch_identity_control = remote_session::identify(
        util::from_view(launch_appid_arg), launch_appuuid_arg, proc::proc.current_app_id(), remote_configured_catalogue(proc::proc.get_apps())
      );
      auto launch_app_ctx = launch_identity_control == remote_session::control_e::none ?
        proc::proc.resolve_app(launch_appid_arg, launch_appuuid_arg) : std::nullopt;
      launch_session->client_display_warning_requested = client_display_warning_requested(args, verified_client, launch_app_ctx);
      int app_scale_factor = 100;
      launch_session->appid = launch_app_ctx ? (int) util::from_view(launch_app_ctx->id) : (int) util::from_view(launch_appid_arg);
      if (!verified_client->output_name_override.empty()) {
        launch_session->output_name_override = verified_client->output_name_override;
      }

      if (const auto virtual_display_arg = args.find("virtualDisplay"); virtual_display_arg != std::end(args)) {
        launch_session->client_virtual_display_override = util::from_view(virtual_display_arg->second) != 0;
        if (!*launch_session->client_virtual_display_override) {
          launch_session->virtual_display_mode_override = config::video_t::virtual_display_mode_e::disabled;
        }
      }
      launch_session->display_preparation_client_virtual_override = proc::display_policy::virtual_display_override(*launch_session);

      const auto original_client_name = boost::algorithm::trim_copy(launch_session->client_name);
      if (!original_client_name.empty() && is_placeholder_client_name(original_client_name)) {
        const auto resolved_display_client_name =
          display_client_name_for_session(launch_session->client_name, launch_session->device_name, config::nvhttp.sunshine_name);
        if (include_identity_log_fields) {
          BOOST_LOG(warning) << "Resolved paired client name '" << launch_session->client_name
                             << "' is not safe for display identity; using '" << resolved_display_client_name << "' instead.";
        } else {
          BOOST_LOG(warning) << "Resolved an unsafe paired-client display name to a host-derived label.";
        }
        launch_session->client_name = resolved_display_client_name;
      } else {
        launch_session->client_name = original_client_name;
      }

      if (launch_app_ctx || (launch_identity_control == remote_session::control_e::none && launch_session->appid > 0)) {
        try {
          if (auto app_ctx = launch_app_ctx ? launch_app_ctx : proc::proc.resolve_app(launch_session->appid)) {
            launch_session->appid = (int) util::from_view(app_ctx->id);
            app_scale_factor = app_ctx->scale_factor;
            launch_session->gen1_framegen_fix = app_ctx->gen1_framegen_fix;
            launch_session->gen2_framegen_fix = app_ctx->gen2_framegen_fix;
            launch_session->frame_generation_enabled = app_ctx->frame_generation_enabled;
            launch_session->lossless_scaling_framegen = app_ctx->lossless_scaling_framegen;
            launch_session->lossless_scaling_target_fps = app_ctx->lossless_scaling_target_fps;
            launch_session->lossless_scaling_rtss_limit = app_ctx->lossless_scaling_rtss_limit;
            launch_session->frame_generation_provider = app_ctx->frame_generation_provider;
            rtsp_stream::launch_session_t::app_metadata_t metadata;
            metadata.id = app_ctx->id;
            metadata.name = app_ctx->name;
            metadata.virtual_screen = app_ctx->virtual_screen || app_ctx->virtual_display;
            metadata.has_command = !app_ctx->cmd.empty();
            metadata.has_playnite = !app_ctx->playnite_id.empty();
            metadata.playnite_fullscreen = app_ctx->playnite_fullscreen;
            launch_session->client_display_warning_requested = client_display_warning_requested(args, verified_client, app_ctx);
            launch_session->virtual_display = app_ctx->virtual_screen;
            if (!launch_session->virtual_display_mode_override && app_ctx->virtual_display_mode_override) {
              launch_session->virtual_display_mode_override = app_ctx->virtual_display_mode_override;
            }
            if (!launch_session->virtual_display_layout_override && app_ctx->virtual_display_layout_override) {
              launch_session->virtual_display_layout_override = app_ctx->virtual_display_layout_override;
            }
            if (!launch_session->dd_config_option_override) {
              launch_session->dd_config_option_override = app_ctx->dd_config_option_override;
              if (!launch_session->dd_config_option_override) {
                launch_session->dd_config_option_override = proc::display_policy::preparation_override(app_ctx->config_overrides);
              }
            }
            if (!launch_session->output_name_override && app_ctx->output_name_override) {
              launch_session->output_name_override = *app_ctx->output_name_override;
            }
            launch_session->app_metadata = std::move(metadata);
            proc::display_policy::apply_builtin_virtual_display(*launch_session, app_ctx->uuid, config::video);
          }
        } catch (...) {
        }
      }

      // Resolve display preparation after client and application fields.
      finalize_display_preparation(*launch_session, verified_client);

      launch_session->framegen_refresh_rate.reset();
      launch_session->framegen_refresh_millihz.reset();
      launch_session->framegen_refresh_multiplier = 1;
      launch_session->framegen_fixed_refresh = false;
      launch_session->enable_sops = util::from_view(get_arg(args, "sops", "0"));
      launch_session->surround_info = static_cast<int>(util::from_view(get_arg(args, "surroundAudioInfo", "196610")));
      launch_session->surround_params = (get_arg(args, "surroundParams", ""));
      launch_session->continuous_audio = util::from_view(get_arg(args, "continuousAudio", "0"));
      launch_session->gcmap = static_cast<int>(util::from_view(get_arg(args, "gcmap", "0")));
      launch_session->gcpersist = util::from_view(get_arg(args, "gcpersist", "0")) != 0;
      const auto playstation_gamepad_mask =
        (int) util::from_view(get_arg(args, "psmap", "0"));
      launch_session->playstation_gamepad_mask =
        playstation_gamepad_mask > 0 ?
          playstation_gamepad_mask & launch_session->gcmap & 0xFFFF :
          0;
      launch_session->enable_hdr = util::from_view(get_arg(args, "hdrMode", "0"));
      launch_session->client_vrr_requested = util::from_view(get_arg(args, "clientVrrRequested", "0"));
      auto color_app_ctx = launch_app_ctx;
      const auto current_color_app_id = proc::proc.current_app_id();
      const auto color_control = launch_identity_control;
      if (!color_app_ctx && ((launch_session->appid <= 0 && launch_appuuid_arg.empty()) ||
                             color_control == remote_session::control_e::resume ||
                             color_control == remote_session::control_e::running_game)) {
        color_app_ctx = proc::proc.resolve_app(current_color_app_id);
      }
      // This transport owns its input settings even when another client owns
      // the shared capture/runtime config. Resume requests inherit the running app.
      launch_session->guide_button = config::guide_button_config_for_session(
        color_app_ctx ? color_app_ctx->config_overrides : std::unordered_map<std::string, std::string> {},
        verified_client->config_overrides
      );
      launch_session->prefer_sdr_10bit = rtsp_stream::hdr_request_policy::resolve_prefer_10bit_sdr(
        verified_client->prefer_10bit_sdr,
        use_app_color_preference && color_app_ctx ? color_app_ctx->prefer_10bit_sdr : std::nullopt
      );
#if defined(_WIN32) || defined(__linux__)
      {
        const auto hdr_request = rtsp_stream::hdr_request_policy::apply(
          {
            launch_session->enable_hdr,
            launch_session->prefer_sdr_10bit,
            launch_session->force_sdr,
          },
          config::video.dd.hdr_request_override
        );
        launch_session->enable_hdr = hdr_request.enable_hdr;
        launch_session->prefer_sdr_10bit = hdr_request.prefer_sdr_10bit;
        launch_session->force_sdr = hdr_request.force_sdr;
      }
#endif

      const auto client_scale_factor = util::from_view(get_arg(args, "scaleFactor", "100"));
      launch_session->scale_factor = client_scale_factor > 0 &&
                                             client_scale_factor <= std::numeric_limits<std::uint32_t>::max() ?
                                       static_cast<std::uint32_t>(client_scale_factor) :
                                       100u;
      const auto effective_scale_factor = app_scale_factor != 100 ?
                                            static_cast<std::int64_t>(app_scale_factor) :
                                            client_scale_factor;
      if (effective_scale_factor > 0 && effective_scale_factor != 100 && launch_session->width > 0 && launch_session->height > 0) {
        const auto scale_dimension = [effective_scale_factor](const int dimension) -> std::optional<int> {
          const auto unsigned_dimension = static_cast<std::uint64_t>(dimension);
          const auto unsigned_scale_factor = static_cast<std::uint64_t>(effective_scale_factor);
          if (unsigned_dimension > std::numeric_limits<std::uint64_t>::max() / unsigned_scale_factor) {
            return std::nullopt;
          }

          const auto scaled_dimension = (unsigned_dimension * unsigned_scale_factor) / 100u;
          const auto even_dimension = scaled_dimension & ~1ull;
          if (even_dimension == 0 || even_dimension > static_cast<std::uint64_t>(std::numeric_limits<int>::max())) {
            return std::nullopt;
          }
          return static_cast<int>(even_dimension);
        };

        if (const auto width = scale_dimension(launch_session->width), height = scale_dimension(launch_session->height); width && height) {
          launch_session->resolution_override = rtsp_stream::launch_session_t::resolution_override_t {
            .width = *width,
            .height = *height,
          };
          if (include_identity_log_fields) {
            BOOST_LOG(info) << "Using launch resolution override " << *width << "x" << *height
                            << " for effective scale factor=" << effective_scale_factor << ".";
          } else {
            BOOST_LOG(info) << "Applied launch resolution override.";
          }
        } else {
          if (include_identity_log_fields) {
            BOOST_LOG(warning) << "Ignoring invalid effective scale factor=" << effective_scale_factor
                               << " for requested mode " << launch_session->width << "x" << launch_session->height << ".";
          } else {
            BOOST_LOG(warning) << "Ignoring an invalid launch resolution override.";
          }
        }
      }

      // Encrypted RTSP is enabled with client reported corever >= 1.
      const auto corever = util::from_view(get_arg(args, "corever", "0"));
      if (corever >= 1) {
        launch_session->rtsp_cipher = crypto::cipher::gcm_t {
          launch_session->gcm_key,
          false
        };
        launch_session->rtsp_iv_counter = 0;
      }
      launch_session->rtsp_url_scheme = launch_session->rtsp_cipher ? "rtspenc://"s : "rtsp://"s;
      if (request) {
        launch_session->rtsp_source_address = request->remote_endpoint().address().to_string();
      }

      launch_session->client_do_cmds = verified_client->do_cmds;
      launch_session->client_undo_cmds = verified_client->undo_cmds;

      launch_session->input_only = input_only;

      launch_session->iv.resize(16);
      uint32_t prepend_iv = util::endian::big<uint32_t>(static_cast<uint32_t>(util::from_view(get_arg(args, "rikeyid"))));
      auto prepend_iv_p = (uint8_t *) &prepend_iv;
      std::copy(prepend_iv_p, prepend_iv_p + sizeof(prepend_iv), std::begin(launch_session->iv));


      return launch_session;
    }

    std::shared_ptr<rtsp_stream::launch_session_t> make_launch_session(
      bool host_audio,
      bool input_only,
      const args_t &args,
      const crypto::named_cert_t *named_cert_p,
      const resolved_client_identity_t *resolved_client_identity
    ) {
      verified_client_t verified_client;
      if (named_cert_p) {
        verified_client = *named_cert_p;
      }
      return make_launch_session_from_snapshot(host_audio, input_only, args, verified_client, resolved_client_identity, nullptr);
    }

    void remove_session(const pair_session_t &sess) {
      const std::string unique_id = sess.client.uniqueID;
      map_id_sess.erase(unique_id);
    }

    /**
     * @brief Answer the client still waiting on a pending pairing request and close that connection.
     * @param session The pending session whose getservercert response is still open.
     * @param status_code The HTTP-style status code to report.
     * @param status_message The status message to report.
     */
    void close_pending_pairing_response(pair_session_t &session, const int status_code, const std::string_view status_message) {
      pt::ptree tree;
      tree.put("root.paired", 0);
      tree.put("root.<xmlattr>.status_code", status_code);
      tree.put("root.<xmlattr>.status_message", std::string(status_message));
      std::ostringstream data;
      pt::write_xml(data, tree);
      auto &response = session.async_insert_pin.response;
      try {
        if (response.has_left() && response.left()) {
          response.left()->close_connection_after_response = true;
          response.left()->write(data.str());
        } else if (response.has_right() && response.right()) {
          response.right()->close_connection_after_response = true;
          response.right()->write(data.str());
        }
      } catch (const std::exception &error) {
        BOOST_LOG(debug) << "Closing a pending pairing response failed: " << error.what();
      } catch (...) {
        BOOST_LOG(debug) << "Closing a pending pairing response failed";
      }
    }

    void expire_pairing_sessions_locked(const std::chrono::steady_clock::time_point now) {
      for (auto session = map_id_sess.begin(); session != map_id_sess.end();) {
        if (now - session->second.created_at <= pairing_session_expiry) {
          ++session;
          continue;
        }
        close_pending_pairing_response(session->second, 408, "Pairing request expired"sv);
        session = map_id_sess.erase(session);
      }
    }

    void fail_pair(pair_session_t &sess, pt::ptree &tree, const std::string status_msg) {
      tree.put("root.paired", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", status_msg);
      remove_session(sess);  // Security measure, delete the session when something went wrong and force a re-pair
      BOOST_LOG(warning) << "Pair attempt failed due to " << status_msg;
    }

    void getservercert(pair_session_t &sess, pt::ptree &tree, const std::string &pin) {
      if (sess.last_phase != PAIR_PHASE::NONE) {
        fail_pair(sess, tree, "Out of order call to getservercert");
        return;
      }
      sess.last_phase = PAIR_PHASE::GETSERVERCERT;

      if (sess.async_insert_pin.salt.size() < 32) {
        fail_pair(sess, tree, "Salt too short");
        return;
      }

      std::string_view salt_view {sess.async_insert_pin.salt.data(), 32};

      auto salt = util::from_hex<std::array<uint8_t, 16>>(salt_view, true);

      auto key = crypto::gen_aes_key(salt, pin);
      sess.cipher_key = std::make_unique<crypto::aes_t>(key);

      tree.put("root.paired", 1);
      tree.put("root.plaincert", util::hex_vec(conf_intern.servercert, true));
      tree.put("root.<xmlattr>.status_code", 200);
    }

    void clientchallenge(pair_session_t &sess, pt::ptree &tree, const std::string &challenge) {
      if (sess.last_phase != PAIR_PHASE::GETSERVERCERT) {
        fail_pair(sess, tree, "Out of order call to clientchallenge");
        return;
      }
      sess.last_phase = PAIR_PHASE::CLIENTCHALLENGE;

      if (!sess.cipher_key) {
        fail_pair(sess, tree, "Cipher key not set");
        return;
      }
      crypto::cipher::ecb_t cipher(*sess.cipher_key, false);

      std::vector<uint8_t> decrypted;
      cipher.decrypt(challenge, decrypted);

      auto x509 = crypto::x509(conf_intern.servercert);
      auto sign = crypto::signature(x509);
      auto serversecret = crypto::rand(16);

      decrypted.insert(std::end(decrypted), std::begin(sign), std::end(sign));
      decrypted.insert(std::end(decrypted), std::begin(serversecret), std::end(serversecret));

      auto hash = crypto::hash({(char *) decrypted.data(), decrypted.size()});
      auto serverchallenge = crypto::rand(16);

      std::string plaintext;
      plaintext.reserve(hash.size() + serverchallenge.size());

      plaintext.insert(std::end(plaintext), std::begin(hash), std::end(hash));
      plaintext.insert(std::end(plaintext), std::begin(serverchallenge), std::end(serverchallenge));

      std::vector<uint8_t> encrypted;
      cipher.encrypt(plaintext, encrypted);

      sess.serversecret = std::move(serversecret);
      sess.serverchallenge = std::move(serverchallenge);

      tree.put("root.paired", 1);
      tree.put("root.challengeresponse", util::hex_vec(encrypted, true));
      tree.put("root.<xmlattr>.status_code", 200);
    }

    void serverchallengeresp(pair_session_t &sess, pt::ptree &tree, const std::string &encrypted_response) {
      if (sess.last_phase != PAIR_PHASE::CLIENTCHALLENGE) {
        fail_pair(sess, tree, "Out of order call to serverchallengeresp");
        return;
      }
      sess.last_phase = PAIR_PHASE::SERVERCHALLENGERESP;

      if (!sess.cipher_key || sess.serversecret.empty()) {
        fail_pair(sess, tree, "Cipher key or serversecret not set");
        return;
      }

      std::vector<uint8_t> decrypted;
      crypto::cipher::ecb_t cipher(*sess.cipher_key, false);

      cipher.decrypt(encrypted_response, decrypted);

      sess.clienthash = std::move(decrypted);

      auto serversecret = sess.serversecret;
      auto sign = crypto::sign256(crypto::pkey(conf_intern.pkey), serversecret);

      serversecret.insert(std::end(serversecret), std::begin(sign), std::end(sign));

      tree.put("root.pairingsecret", util::hex_vec(serversecret, true));
      tree.put("root.paired", 1);
      tree.put("root.<xmlattr>.status_code", 200);
    }

    void clientpairingsecret(
      pair_session_t &sess,
      const std::shared_ptr<safe::queue_t<crypto::x509_t>> &pending_certs,
      pt::ptree &tree,
      const std::string &client_pairing_secret
    ) {
      if (sess.last_phase != PAIR_PHASE::SERVERCHALLENGERESP) {
        fail_pair(sess, tree, "Out of order call to clientpairingsecret");
        return;
      }
      sess.last_phase = PAIR_PHASE::CLIENTPAIRINGSECRET;

      auto &client = sess.client;

      if (client_pairing_secret.size() <= 16) {
        fail_pair(sess, tree, "Client pairing secret too short");
        return;
      }

      std::string_view secret {client_pairing_secret.data(), 16};
      std::string_view sign {client_pairing_secret.data() + secret.size(), client_pairing_secret.size() - secret.size()};

      auto x509 = crypto::x509(client.cert);
      if (!x509) {
        fail_pair(sess, tree, "Invalid client certificate");
        return;
      }
      auto x509_sign = crypto::signature(x509);

      std::string data;
      data.reserve(sess.serverchallenge.size() + x509_sign.size() + secret.size());

      data.insert(std::end(data), std::begin(sess.serverchallenge), std::end(sess.serverchallenge));
      data.insert(std::end(data), std::begin(x509_sign), std::end(x509_sign));
      data.insert(std::end(data), std::begin(secret), std::end(secret));

      auto hash = crypto::hash(data);

      // if hash not correct, probably MITM
      bool same_hash = hash.size() == sess.clienthash.size() && std::equal(hash.begin(), hash.end(), sess.clienthash.begin());
      auto verify = crypto::verify256(crypto::x509(client.cert), secret, sign);
      if (same_hash && verify) {
        tree.put("root.paired", 1);

        if (is_placeholder_client_name(client.name)) {
          BOOST_LOG(warning) << "PIN submitted with reserved client name '" << client.name << "'; refusing to pair with placeholder identity.";
          remove_session(sess);
          return;
        }

        auto named_cert_p = std::make_shared<crypto::named_cert_t>();
        named_cert_p->name = display_client_name_for_session(client.name, std::string {}, "Moonlight Client"s);
        for (char &c : named_cert_p->name) {
          if (c == '(') {
            c = '[';
          } else if (c == ')') {
            c = ']';
          }
        }
        named_cert_p->cert = std::move(client.cert);
        named_cert_p->uuid = uuid_util::uuid_t::generate().string();
        // If the device is the first one paired with the server, assign full permission.
        bool first_client = false;
        {
          std::lock_guard<std::mutex> lock(client_mutex);
          first_client = client_root.named_devices.empty();
        }
        if (first_client) {
          named_cert_p->perm = PERM::_all;
        } else {
          named_cert_p->perm = PERM::_default;
        }

        named_cert_p->enable_legacy_ordering = true;
        named_cert_p->allow_client_commands = true;
        named_cert_p->always_use_virtual_display = false;
        named_cert_p->output_name_override.clear();

        if (!add_authorized_client(named_cert_p)) {
          tree.put("root.paired", 0);
          tree.put("root.<xmlattr>.status_code", 503);
          remove_session(sess);
          return;
        }

        if (pending_certs) {
          pending_certs->raise(crypto::x509(named_cert_p->cert));
        }
      } else {
        tree.put("root.paired", 0);
        BOOST_LOG(warning) << "Pair attempt failed due to same_hash: " << same_hash << ", verify: " << verify;
      }

      remove_session(sess);
      tree.put("root.<xmlattr>.status_code", 200);
    }

    void clientpairingsecret(pair_session_t &sess, pt::ptree &tree, const std::string &client_pairing_secret) {
      clientpairingsecret(sess, pending_cert_queue, tree, client_pairing_secret);
    }

    template<class T>
    struct tunnel;

    template<>
    struct tunnel<SunshineHTTPS> {
      static auto constexpr to_string = "HTTPS"sv;
    };

    template<>
    struct tunnel<SimpleWeb::HTTP> {
      static auto constexpr to_string = "NONE"sv;
    };

    inline verified_client_t get_verified_cert(req_https_t request) {
      std::lock_guard<std::mutex> client_lock(client_mutex);
      return tls_client_identities.resolve_snapshot(request, client_root.named_devices);
    }

    inline PERM client_perm(const verified_client_t &verified_client) {
      return verified_client ? verified_client->perm : PERM::_no;
    }

    inline bool has_client_perm(const verified_client_t &verified_client, PERM perm) {
      return !!(client_perm(verified_client) & perm);
    }

    // Require current certificate-bound authority with View or Launch permission.
    hardware_metrics::access_t hardware_metrics_access(req_https_t request) {
      const auto settings = config::get_hardware_metrics_settings();
      const auto verified_client = get_verified_cert(request);
      return {settings.enabled, verified_client && !verified_client->uuid.empty() && has_client_perm(verified_client, PERM::_allow_view), settings.interval_ms};
    }

    bool hardware_metrics_has_running_video(req_https_t request) {
      const auto verified_client = get_verified_cert(request);
      return has_client_perm(verified_client, PERM::_allow_view) &&
             rtsp_stream::has_running_video_for_client(verified_client->uuid);
    }

    void write_hardware_metrics(resp_https_t response, const hardware_metrics::response_t &result) {
      SimpleWeb::CaseInsensitiveMultimap headers;
      headers.emplace("Content-Type", "application/json");
      headers.emplace("Cache-Control", "no-store");
      response->write(static_cast<SimpleWeb::StatusCode>(result.status), result.body.dump(), headers);
    }

    void hardware_metrics_query(hardware_metrics::service_t &service, resp_https_t response, req_https_t request) {
      auto result = hardware_metrics::query(service, [&] {
        return hardware_metrics_access(request);
      },
                                            [&] {
                                              return hardware_metrics_has_running_video(request);
                                            });
      write_hardware_metrics(std::move(response), result);
    }

  power_action::service_t paired_power_actions {stream_lifecycle_gate};

  power_action::hooks_t power_action_hooks(resp_https_t response, req_https_t request) {
    return {
      .authority = [request] {
        const auto identity = get_verified_cert(request);
        return identity ? power_action::authority_t {identity->uuid, identity->allow_sleep} : power_action::authority_t {};
      },
      .supported = power_action::native_sleep_supported,
      .activity = [] {
        return power_action::activity_t {
          // This hook already holds the lifecycle gate. Logical ownership
          // is sufficient for sleep admission; do not recursively poll it.
          .app = proc::proc.current_app_id() > 0,
          .pending = rtsp_stream::has_pending_launch_or_startup(),
          .rtsp = rtsp_stream::session_count_no_cleanup() > 0,
          .running = stream::session::running_sessions.load(std::memory_order_acquire) != 0,
          .teardown = stream::session::teardown_sessions.load(std::memory_order_acquire) != 0 || webrtc_stream::has_teardown_in_progress(),
          .webrtc = webrtc_stream::has_active_or_pending_sessions(),
          .capture = webrtc_stream::has_capture_active(),
          .remote_owner = has_remote_role_owner(),
        };
      },
      .suspend_if_authorized = [request] {
        std::lock_guard lock(client_mutex);
        const auto identity = tls_client_identities.resolve_snapshot(request, client_root.named_devices);
        if (!identity || !identity->allow_sleep) return false;
        return power_action::native_sleep();
      },
      .respond = [response](const auto &value) { return power_action::write_response(response, value); },
    };
  }

  void get_power_action_capabilities(resp_https_t response, req_https_t request) {
    const auto hooks = power_action_hooks(response, request);
    hooks.respond(paired_power_actions.capabilities(hooks));
  }

  void post_sleep(resp_https_t response, req_https_t request) {
    const auto result = paired_power_actions.sleep(power_action::parse_request(*request), power_action_hooks(response, request));
    if (result == power_action::result_e::response_failed) {
      BOOST_LOG(warning) << "Sleep request was not executed because its acceptance response could not be flushed.";
    } else if (result == power_action::result_e::native_failed) {
      BOOST_LOG(warning) << "Sleep request was accepted but native sleep failed or client authorization was revoked before invocation.";
    }
  }

    // `quiet` keeps high-frequency background polls (e.g. ServerCommand) at debug level
    // so a client that legitimately lacks the permission doesn't flood the log.
    inline void log_permission_denied(
      std::string_view action,
      std::string_view perm_label,
      const verified_client_t &verified_client,
      bool quiet = false,
      bool include_client_name = true
    ) {
      const auto perm = client_perm(verified_client);
      auto &log_target = quiet ? debug : warning;
      if (verified_client) {
        if (include_client_name) {
          BOOST_LOG(log_target) << "Permission " << action << " denied for client [" << verified_client->name << "]: it lacks the \"" << perm_label
                                << "\" permission (current permission mask 0x" << std::hex << (uint32_t) perm << std::dec
                                << "). Grant it in the Web UI under Client Management.";
        } else {
          BOOST_LOG(log_target) << "Permission " << action << " denied: paired client lacks the \"" << perm_label
                                << "\" permission (current permission mask 0x" << std::hex << (uint32_t) perm << std::dec
                                << "). Grant it in the Web UI under Client Management.";
        }
      } else {
        BOOST_LOG(log_target) << "Permission " << action << " denied: HTTPS client certificate not recognized. The device may need to be re-paired.";
      }
    }

    // Sent to Moonlight as the launch/resume/cancel status_message, which most clients
    // show verbatim in their error dialog, so it has to explain the fix rather than just fail.
    inline std::string permission_denied_status_message(const verified_client_t &verified_client, std::string_view perm_label) {
      if (!verified_client) {
        return "Permission denied: this device's certificate is not recognized by the host. Unpair and pair this device again.";
      }
      std::string msg;
      msg.reserve(160);
      msg += "Permission denied: this device lacks the \"";
      msg += perm_label;
      msg += "\" permission. Enable it on the host in the Vibepollo Web UI under Client Management.";
      return msg;
    }

    template<class T>
    void print_req(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
      BOOST_LOG(verbose) << "HTTP "sv << request->method << ' ' << request->path << " tunnel="sv << tunnel<T>::to_string;

      if (!request->header.empty()) {
        BOOST_LOG(verbose) << "Headers:"sv;
        for (auto &[name, val] : request->header) {
          BOOST_LOG(verbose) << name << " -- " << val;
        }
      }

      auto query = request->parse_query_string();
      if (!query.empty()) {
        BOOST_LOG(verbose) << "Query Params:"sv;
        for (auto &[name, val] : query) {
          BOOST_LOG(verbose) << name << " -- " << val;
        }
      }
    }


    template<class T>
    void not_found(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response, std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
      print_req<T>(request);

      pt::ptree tree;
      tree.put("root.<xmlattr>.status_code", 404);

      std::ostringstream data;

      pt::write_xml(data, tree);
      response->write(SimpleWeb::StatusCode::client_error_not_found, data.str());
      response->close_connection_after_response = true;

    }

    template<class T>
    void unpair(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response, std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
      print_req<T>(request);
      std::lock_guard pairing_lock {pairing_sessions_mutex};

      pt::ptree tree;

      auto fg = util::fail_guard([&]() {
        std::ostringstream data;

        pt::write_xml(data, tree);
        response->write(data.str());
        response->close_connection_after_response = true;
      });

      auto args = request->parse_query_string();
      auto unique_id = get_arg(args, "uniqueid", "");

      // An unauthenticated unpair request cannot replace the PIN approval target.
      const bool cleaned_pending_pair = false;
      bool removed = false;

      if constexpr (std::is_same_v<T, SunshineHTTPS>) {
        if (auto verified_client = get_verified_cert(request)) {
          removed = unpair_client(verified_client->uuid);
        }
      }

      tree.put("root.unpaired", removed ? 1 : 0);
      tree.put("root.<xmlattr>.status_code", 200);

      if (cleaned_pending_pair) {
        BOOST_LOG(info) << "Cleaned pending pairing session during unpair request";
      }
    }

    template<class T>
    void pair(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response, std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
      print_req<T>(request);
      std::lock_guard pairing_lock {pairing_sessions_mutex};

      pt::ptree tree;

      auto fg = util::fail_guard([&]() {
        std::ostringstream data;

        pt::write_xml(data, tree);
        response->write(data.str());
        response->close_connection_after_response = true;
      });

      if (!config::sunshine.enable_pairing) {
        tree.put("root.<xmlattr>.status_code", 403);
        tree.put("root.<xmlattr>.status_message", "Pairing is disabled for this instance");

        return;
      }

      auto args = request->parse_query_string();
      if (args.find("uniqueid"s) == std::end(args)) {
        tree.put("root.<xmlattr>.status_code", 400);
        tree.put("root.<xmlattr>.status_message", "Missing uniqueid parameter");

        return;
      }

      auto uniqID {get_arg(args, "uniqueid")};
      if (!pairing_policy::valid_unique_id(uniqID)) {
        tree.put("root.<xmlattr>.status_code", 400);
        tree.put("root.<xmlattr>.status_message", "Invalid uniqueid");
        return;
      }
      expire_pairing_sessions_locked(std::chrono::steady_clock::now());

      args_t::const_iterator it;
      if (it = args.find("phrase"); it != std::end(args)) {
        if (it->second == "getservercert"sv) {
          const auto client_certificate = get_arg(args, "clientcert", "");
          const auto salt = get_arg(args, "salt", "");
          const auto existing = map_id_sess.find(uniqID);
          const bool replacing = existing != map_id_sess.end();
          const bool same_identity = replacing && pairing_policy::valid_hex_field(client_certificate, 2) &&
                                     existing->second.client.cert == util::from_hex_vec(client_certificate, true);
          const auto admission = pairing_policy::admit_pending_session(uniqID, client_certificate, salt, map_id_sess.size(), replacing, same_identity);
          if (!admission.accepted) {
            tree.put("root.<xmlattr>.status_code", admission.failure_message == "Too many pending pairing sessions"sv ? 429 : 400);
            tree.put("root.<xmlattr>.status_message", admission.failure_message);
            return;
          }
          if (replacing) {
            close_pending_pairing_response(existing->second, 409, "Pairing request replaced by a newer request from the same client"sv);
            map_id_sess.erase(existing);
          }
          pair_session_t sess;

          auto deviceName {get_arg(args, "devicename")};

          if (deviceName == "roth"sv) {
            deviceName = "Legacy Moonlight Client";
          }

          sess.client.uniqueID = std::move(uniqID);
          sess.client.name = std::move(deviceName);
          sess.client.cert = util::from_hex_vec(client_certificate, true);

          BOOST_LOG(verbose) << sess.client.cert;
          auto session_id = sess.client.uniqueID;
          auto [ptr, inserted] = map_id_sess.emplace(std::move(session_id), std::move(sess));
          if (!inserted) {
            tree.put("root.<xmlattr>.status_code", 429);
            tree.put("root.<xmlattr>.status_message", "Too many pending pairing sessions");
            return;
          }

          ptr->second.async_insert_pin.salt = salt;

          auto it = args.find("otpauth");
          if (it != std::end(args)) {
            if (one_time_pin.empty() || (std::chrono::steady_clock::now() - otp_creation_time > OTP_EXPIRE_DURATION)) {
              one_time_pin.clear();
              otp_passphrase.clear();
              otp_device_name.clear();
              tree.put("root.<xmlattr>.status_code", 503);
              tree.put("root.<xmlattr>.status_message", "OTP auth not available.");
            } else {
              auto hash = util::hex(crypto::hash(one_time_pin + ptr->second.async_insert_pin.salt + otp_passphrase), true);

              if (hash.to_string_view() == it->second) {
                if (!otp_device_name.empty()) {
                  ptr->second.client.name = std::move(otp_device_name);
                }

                getservercert(ptr->second, tree, one_time_pin);

                one_time_pin.clear();
                otp_passphrase.clear();
                otp_device_name.clear();
                return;
              }
            }

            // Always return positive, attackers will fail in the next steps.
            getservercert(ptr->second, tree, crypto::rand(16));
            return;
          }

          if (config::sunshine.flags[config::flag::PIN_STDIN]) {
            std::string pin;

            std::cout << "Please insert pin: "sv;
            std::getline(std::cin, pin);

            getservercert(ptr->second, tree, pin);
            return;
          } else {
#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
            system_tray::update_tray_require_pin();
#endif
            ptr->second.async_insert_pin.response = std::move(response);

            fg.disable();
            return;
          }
        } else if (it->second == "pairchallenge"sv) {
          tree.put("root.paired", 1);
          tree.put("root.<xmlattr>.status_code", 200);
          return;
        }
      }

      auto sess_it = map_id_sess.find(uniqID);
      if (sess_it == std::end(map_id_sess)) {
        tree.put("root.<xmlattr>.status_code", 400);
        tree.put("root.<xmlattr>.status_message", "Invalid uniqueid");
        return;
      }


      if (it = args.find("clientchallenge"); it != std::end(args)) {
        if (!pairing_policy::valid_hex_field(it->second, 2)) {
          tree.put("root.<xmlattr>.status_code", 400);
          tree.put("root.<xmlattr>.status_message", "Invalid clientchallenge");
          return;
        }
        auto challenge = util::from_hex_vec(it->second, true);
        clientchallenge(sess_it->second, tree, challenge);
      } else if (it = args.find("serverchallengeresp"); it != std::end(args)) {
        if (!pairing_policy::valid_hex_field(it->second, 2)) {
          tree.put("root.<xmlattr>.status_code", 400);
          tree.put("root.<xmlattr>.status_message", "Invalid serverchallengeresp");
          return;
        }
        auto encrypted_response = util::from_hex_vec(it->second, true);
        serverchallengeresp(sess_it->second, tree, encrypted_response);
      } else if (it = args.find("clientpairingsecret"); it != std::end(args)) {
        if (!pairing_policy::valid_hex_field(it->second, 34)) {
          tree.put("root.<xmlattr>.status_code", 400);
          tree.put("root.<xmlattr>.status_message", "Invalid clientpairingsecret");
          return;
        }
        auto pairingsecret = util::from_hex_vec(it->second, true);
        clientpairingsecret(sess_it->second, tree, pairingsecret);
      } else {
        tree.put("root.<xmlattr>.status_code", 404);
        tree.put("root.<xmlattr>.status_message", "Invalid pairing request");
      }
    }

    bool pin(std::string pin, std::string name) {
      std::lock_guard pairing_lock {pairing_sessions_mutex};
      expire_pairing_sessions_locked(std::chrono::steady_clock::now());
      pt::ptree tree;
      if (map_id_sess.empty()) {
        BOOST_LOG(warning) << "PIN submitted but no pending pairing session exists";
        return false;
      }

      // ensure pin is 4 digits
      if (pin.size() != 4) {
        tree.put("root.paired", 0);
        tree.put("root.<xmlattr>.status_code", 400);
        tree.put(
          "root.<xmlattr>.status_message",
          std::format("Pin must be 4 digits, {} provided", pin.size())
        );
        return false;
      }

      // ensure all pin characters are numeric
      if (!std::all_of(pin.begin(), pin.end(), ::isdigit)) {
        tree.put("root.paired", 0);
        tree.put("root.<xmlattr>.status_code", 400);
        tree.put("root.<xmlattr>.status_message", "Pin must be numeric");
        return false;
      }

      if (map_id_sess.size() != 1 || map_id_sess.begin()->second.last_phase != PAIR_PHASE::NONE) {
        BOOST_LOG(warning) << "PIN submitted but no active pending pairing session is ready";
        return false;
      }
      auto sess_it = map_id_sess.begin();

      auto &sess = sess_it->second;
      if (sess.async_insert_pin.salt.size() < 32) {
        BOOST_LOG(warning) << "PIN submitted but pending pairing session has an invalid salt";
        remove_session(sess);
        return false;
      }

      getservercert(sess, tree, pin);

      if (!name.empty()) {
        sess.client.name = name;
      }

      // response to the request for pin
      std::ostringstream data;
      pt::write_xml(data, tree);

      auto &async_response = sess.async_insert_pin.response;
      // Keep Content-Length on this delayed response; Moonlight waits for a complete body.
      if (async_response.has_left() && async_response.left()) {
        async_response.left()->write(data.str());
      } else if (async_response.has_right() && async_response.right()) {
        async_response.right()->write(data.str());
      } else {
        BOOST_LOG(warning) << "PIN submitted but pending pairing session has no response channel";
        remove_session(sess);
        return false;
      }

      // reset async_response
      async_response = std::decay_t<decltype(async_response.left())>();
      // response to the current request
      return true;
    }

    template<class T>
    void serverinfo(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response, std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
      print_req<T>(request);

      int pair_status = 0;
      bool metrics_supported = false;
      bool sleep_allowed = false;
      if constexpr (std::is_same_v<SunshineHTTPS, T>) {
        const auto verified_client = get_verified_cert(request);
        pair_status = !resolve_client_identity(request, verified_client).uuid.empty();
        metrics_supported = hardware_metrics::advertised(hardware_metrics_access(request));
        sleep_allowed = verified_client && verified_client->allow_sleep;
      }

      auto local_endpoint = request->local_endpoint();

      pt::ptree tree;

      tree.put("root.<xmlattr>.status_code", 200);
      tree.put("root.hostname", config::nvhttp.sunshine_name);
      // Lets a client offer controls that fit the host, such as its system shortcuts.
      tree.put("root.HostPlatform", SUNSHINE_PLATFORM);

      tree.put("root.appversion", VERSION);
      tree.put("root.GfeVersion", GFE_VERSION);
      tree.put("root.uniqueid", http::unique_id);
      tree.put("root.HttpsPort", net::map_port(PORT_HTTPS));
      tree.put("root.HardwareMetricsVersion", metrics_supported ? 1 : 0);
      if constexpr (std::is_same_v<SunshineHTTPS, T>) {
        if (pair_status) {
          tree.put("root.PowerActionVersion", 1);
          tree.put("root.SleepSupported", power_action::native_sleep_supported() ? 1 : 0);
          tree.put("root.SleepAllowed", sleep_allowed ? 1 : 0);
        }
      }
      tree.put("root.ExternalPort", net::map_port(PORT_HTTP));

      // Optional Moonlight extension. These describe integration/configuration,
      // not proof that a particular game's limiter was successfully applied.
      // Virtual-display limiting is independent of the manual limiter switch.
      // Report the configured default display path; app/client overrides and
      // per-game provider success are resolved later at launch.
      [[maybe_unused]] const bool automatic_virtual_limiter =
        config::video.virtual_display_mode != config::video_t::virtual_display_mode_e::disabled &&
        config::frame_limiter.virtual_display_limiter_enabled();
#ifdef _WIN32
      tree.put("root.FrameLimiterSupported", 1);
      tree.put("root.FrameLimiterEnabled", automatic_virtual_limiter || (config::frame_limiter.enable &&
        !boost::iequals(config::frame_limiter.provider, "none") &&
        !boost::iequals(config::frame_limiter.provider, "disabled")) ? 1 : 0);
      tree.put("root.VirtualDisplayFrameLimiterEnabled", config::frame_limiter.virtual_display_limiter_enabled() ? 1 : 0);
      tree.put("root.FrameLimiterFpsLimitMilliHz", config::frame_limiter.fps_limit_millihz);
#elif defined(__linux__)
      const bool limiter_provider_selected = platf::mangohud::linux_provider_selected(config::frame_limiter.provider);
      tree.put("root.FrameLimiterSupported", 1);
      tree.put("root.FrameLimiterEnabled", limiter_provider_selected && (config::frame_limiter.enable || automatic_virtual_limiter) ? 1 : 0);
      tree.put("root.VirtualDisplayFrameLimiterEnabled", limiter_provider_selected && config::frame_limiter.virtual_display_limiter_enabled() ? 1 : 0);
      tree.put("root.FrameLimiterFpsLimitMilliHz", config::frame_limiter.fps_limit_millihz);
#else
      tree.put("root.FrameLimiterSupported", 0);
      tree.put("root.FrameLimiterEnabled", 0);
      tree.put("root.VirtualDisplayFrameLimiterEnabled", 0);
      tree.put("root.FrameLimiterFpsLimitMilliHz", 0);
#endif
#ifdef _WIN32
      // Artemis checks /serverinfo before it offers virtual-display launches.
      // Publish the Windows capability and its current driver state for both
      // paired and unpaired discovery requests.
      tree.put("root.VirtualDisplayCapable", true);
      tree.put("root.VirtualDisplayDriverReady", proc::vDisplayDriverStatus.load(std::memory_order_acquire) == VDISPLAY::DRIVER_STATUS::OK);
      tree.put("root.VirtualDisplayHDRCapable", true);
#elif defined(__linux__)
      // Independent monitor support is separate from compositor HDR capture.
      const auto display_capabilities = platf::linux_display::backend().capabilities();
      tree.put("root.VirtualDisplayCapable", display_capabilities.independent_outputs);
      tree.put("root.VirtualDisplayDriverReady", display_capabilities.independent_outputs_ready);
      tree.put("root.VirtualDisplayHDRCapable", display_capabilities.independent_outputs_hdr);
#else
      tree.put("root.VirtualDisplayCapable", false);
      tree.put("root.VirtualDisplayDriverReady", false);
      tree.put("root.VirtualDisplayHDRCapable", false);
#endif

      // Only include the MAC address for requests sent from paired clients over HTTPS.
      // For HTTP requests, use a placeholder MAC address that Moonlight knows to ignore.
      if constexpr (std::is_same_v<SunshineHTTPS, T>) {
        tree.put("root.mac", platf::get_mac_address(net::addr_to_normalized_string(local_endpoint.address())));

        auto verified_client = get_verified_cert(request);
        const auto perm = client_perm(verified_client);

        if (!!(perm & PERM::server_cmd)) {
          pt::ptree &root_node = tree.get_child("root");

          if (config::sunshine.server_cmds.size() > 0) {
            // Broadcast server_cmds
            for (const auto &cmd : config::sunshine.server_cmds) {
              pt::ptree cmd_node;
              cmd_node.put_value(cmd.cmd_name);
              root_node.push_back(std::make_pair("ServerCommand", cmd_node));
            }
          }
        } else {
          log_permission_denied("Get ServerCommand"sv, "Run server commands"sv, verified_client, true);
        }

        tree.put("root.Permission", std::to_string((uint32_t) perm));
      } else {
        tree.put("root.mac", "00:00:00:00:00:00");
        tree.put("root.Permission", "0");
      }

      // Moonlight clients track LAN IPv6 addresses separately from LocalIP which is expected to
      // always be an IPv4 address. If we return that same IPv6 address here, it will clobber the
      // stored LAN IPv4 address. To avoid this, we need to return an IPv4 address in this field
      // when we get a request over IPv6.
      //
      // HACK: We should return the IPv4 address of local interface here, but we don't currently
      // have that implemented. For now, we will emulate the behavior of GFE+GS-IPv6-Forwarder,
      // which returns 127.0.0.1 as LocalIP for IPv6 connections. Moonlight clients with IPv6
      // support know to ignore this bogus address.
      if (local_endpoint.address().is_v6() && !local_endpoint.address().to_v6().is_v4_mapped()) {
        tree.put("root.LocalIP", "127.0.0.1");
      } else {
        tree.put("root.LocalIP", net::addr_to_normalized_string(local_endpoint.address()));
      }

#ifdef _WIN32
      const auto advertised_video = advertised_encoder_capabilities_for_http().advertised;
#else
      const auto advertised_video = video::advertised_encoder_capabilities(true);
#endif

      tree.put("root.MaxLumaPixelsHEVC", advertised_video.hevc_mode > 1 ? "1869449984" : "0");

      uint32_t codec_mode_flags = SCM_H264;
      if (advertised_video.yuv444_for_codec[0]) {
        codec_mode_flags |= SCM_H264_HIGH8_444;
      }
      if (advertised_video.hevc_mode >= 2) {
        codec_mode_flags |= SCM_HEVC;
        if (advertised_video.yuv444_for_codec[1]) {
          codec_mode_flags |= SCM_HEVC_REXT8_444;
        }
      }
      if (advertised_video.hevc_mode >= 3) {
        codec_mode_flags |= SCM_HEVC_MAIN10;
        if (advertised_video.yuv444_for_codec[1]) {
          codec_mode_flags |= SCM_HEVC_REXT10_444;
        }
      }
      if (advertised_video.av1_mode >= 2) {
        codec_mode_flags |= SCM_AV1_MAIN8;
        if (advertised_video.yuv444_for_codec[2]) {
          codec_mode_flags |= SCM_AV1_HIGH8_444;
        }
      }
      if (advertised_video.av1_mode >= 3) {
        codec_mode_flags |= SCM_AV1_MAIN10;
        if (advertised_video.yuv444_for_codec[2]) {
          codec_mode_flags |= SCM_AV1_HIGH10_444;
        }
      }
      if (advertised_video.pyrowave_mode >= 2) {
        codec_mode_flags |= pyrowave::protocol::SCM_MASK_PYROWAVE;
      }
      tree.put("root.ServerCodecModeSupport", codec_mode_flags);

      tree.put("root.PairStatus", pair_status);
    // This is the host's outbound physical link, not measured end-to-end
    // throughput. Unknown, wireless, and virtual routes report zero.
    if (pair_status && advertised_video.pyrowave_mode >= 2) {
      std::uint64_t link_bps = 0;
#if defined(_WIN32) || defined(__linux__)
      link_bps = platf::routed_link_bps(local_endpoint.address(), request->remote_endpoint().address());
#endif
      tree.put("root.PyroWaveHostLinkMbps", link_bps / 1'000'000);
      tree.put("root.PyroWaveBandwidthProbeBytes", 32U * 1024U * 1024U);
      tree.put("root.PyroWaveWireBudgetVersion", 1);
      tree.put("root.PyroWaveUdpProbeVersion", 1);
      tree.put("root.PyroWaveUdpHandshakeVersion", 1);
      // UDP probe accepts fps/pacekbps, and RTSP accepts a calibrated pyrowavePaceMbps.
      tree.put("root.PyroWaveUdpProbeBurstVersion", 1);
      tree.put("root.PyroWaveCriticalFecPercentage", config::stream.pyrowave_critical_fec_percentage);
      tree.put("root.PyroWaveMinParityShards", 2);
    }


      if constexpr (std::is_same_v<SunshineHTTPS, T>) {
        const int current_appid = proc::proc.running();
        const auto active_session = proc::proc.active_session_guard();
        const auto verified_client = get_verified_cert(request);
        const auto identity = resolve_client_identity(request, verified_client);
        const auto remote_gate = remote_role_gate_snapshot_for_client(identity.uuid);
        const auto current_app = proc::proc.resolve_app(current_appid);
        const remote_session::caller_t caller {.uuid = identity.uuid, .paired = !identity.uuid.empty()};
        const remote_session::game_t game {
          .running = current_appid > 0 && current_appid != proc::input_only_app_id,
          .owner_uuid = active_session.client_uuid,
          .generation = active_session_generation(active_session),
          .app = current_app ? remote_session::app_t {static_cast<std::int32_t>(util::from_view(current_app->id)), current_app->uuid, current_app->name, false} : remote_session::app_t {},
        };
        bool replacement_confirmation_active = false;
        if (caller.paired) {
          if (remote_gate.active) {
            remote_session::clear_app_replacement_confirmation(caller.uuid);
          } else if (config::video.remote_monitor_confirm_app_replacement) {
            replacement_confirmation_active = remote_session::app_replacement_confirmation_active(caller.uuid, game.generation);
          }
        }
        // Input-only sessions stay on their existing resume path. Other active
        // games are visible only to their owner so another paired caller gets
        // the remote-session controls instead of a globally busy host.
        const bool expose_active_game =
          remote_session::exposes_active_game(caller, game, remote_gate.owner, remote_gate.active, replacement_confirmation_active) &&
          !(config::input.enable_input_only_mode && current_appid != proc::input_only_app_id);
        tree.put("root.currentgame", expose_active_game ? current_appid : 0);
        tree.put("root.currentgameuuid", expose_active_game ? proc::proc.get_running_app_uuid() : "");
        tree.put("root.state", expose_active_game ? "SUNSHINE_SERVER_BUSY" : "SUNSHINE_SERVER_FREE");
      } else {
        tree.put("root.currentgame", 0);
        tree.put("root.currentgameuuid", "");
        tree.put("root.state", "SUNSHINE_SERVER_FREE");
      }

      std::ostringstream data;

      pt::write_xml(data, tree);
      SimpleWeb::CaseInsensitiveMultimap headers;
      headers.emplace("Cache-Control", "no-store, no-cache, must-revalidate");
      headers.emplace("Pragma", "no-cache");
      response->write(SimpleWeb::StatusCode::success_ok, data.str(), headers);
      response->close_connection_after_response = true;
    }

    bool get_client_prefer_10bit_sdr(const std::string &uuid) {
      std::lock_guard<std::mutex> lock(client_mutex);
      for (auto &named_cert : client_root.named_devices) {
        if (named_cert->uuid == uuid) {
          return named_cert->prefer_10bit_sdr;
        }
      }
      return false;
    }

    verified_client_t get_client_snapshot_by_uuid(const std::string &uuid) {
      if (uuid.empty()) {
        return std::nullopt;
      }

      std::lock_guard<std::mutex> lock(client_mutex);
      for (auto &named_cert : client_root.named_devices) {
        if (named_cert->uuid == uuid) {
          return *named_cert;
        }
      }
      return std::nullopt;
    }

    nlohmann::json get_all_clients() {
      nlohmann::json named_cert_nodes = nlohmann::json::array();
      const client_t client = client_root_snapshot();
#ifdef _WIN32
      // A temporary control handle queries capability without changing driver state.
      const bool catalog_supported = VDISPLAY::supportsRequestedResolutionCatalog();
#endif
      std::list<std::string> connected_uuids = rtsp_stream::get_all_session_uuids();

      for (auto &named_cert : client.named_devices) {
        nlohmann::json named_cert_node;
        named_cert_node["name"] = named_cert->name;
        named_cert_node["uuid"] = named_cert->uuid;
        named_cert_node["display_mode"] = named_cert->display_mode;
        if (!named_cert->hdr_profile.empty()) {
          named_cert_node["hdr_profile"] = named_cert->hdr_profile;
        }
        named_cert_node["output_name_override"] = named_cert->output_name_override;
        named_cert_node["virtual_display_mode"] = named_cert->virtual_display_mode_override;
        named_cert_node["virtual_display_layout"] = named_cert->virtual_display_layout_override;
        named_cert_node["perm"] = static_cast<uint32_t>(named_cert->perm);
        named_cert_node["enabled"] = named_cert->enabled;
        named_cert_node["enable_legacy_ordering"] = named_cert->enable_legacy_ordering;
        named_cert_node["allow_client_commands"] = named_cert->allow_client_commands;
        named_cert_node["allow_sleep"] = named_cert->allow_sleep;
        named_cert_node["always_use_virtual_display"] = named_cert->always_use_virtual_display;
        named_cert_node["requested_resolution_only"] = named_cert->requested_resolution_only;
#ifdef _WIN32
        named_cert_node["requested_resolution_catalog_supported"] = catalog_supported;
#endif
        named_cert_node["prefer_10bit_sdr"] = named_cert->prefer_10bit_sdr;
        if (named_cert->last_seen.has_value()) {
          named_cert_node["last_seen"] = *named_cert->last_seen;
        }
        if (!named_cert->config_overrides.empty()) {
          named_cert_node["config_overrides"] = named_cert->config_overrides;
        }

        // Add "do" commands if available
        if (!named_cert->do_cmds.empty()) {
          nlohmann::json do_cmds_node = nlohmann::json::array();
          for (const auto &cmd : named_cert->do_cmds) {
            do_cmds_node.push_back(crypto::command_entry_t::serialize(cmd));
          }
          named_cert_node["do"] = do_cmds_node;
        }

        // Add "undo" commands if available
        if (!named_cert->undo_cmds.empty()) {
          nlohmann::json undo_cmds_node = nlohmann::json::array();
          for (const auto &cmd : named_cert->undo_cmds) {
            undo_cmds_node.push_back(crypto::command_entry_t::serialize(cmd));
          }
          named_cert_node["undo"] = undo_cmds_node;
        }

        // Determine connection status
        bool connected = false;
        if (connected_uuids.empty()) {
          connected = false;
        } else {
          for (auto it = connected_uuids.begin(); it != connected_uuids.end(); ++it) {
            if (*it == named_cert->uuid) {
              connected = true;
              connected_uuids.erase(it);
              break;
            }
          }
        }
        named_cert_node["connected"] = connected;

        named_cert_nodes.push_back(named_cert_node);
      }

      return named_cert_nodes;
    }

    nlohmann::json get_remote_display_layout() {
      const auto client = client_root_snapshot();
      try {
        return remote_display_topology::normalize_layout(nlohmann::json::parse(client.remote_display_layout_json));
      } catch (...) {
        return {
          {"version", remote_display_topology::layout_version},
          {"placements", nlohmann::json::object()},
        };
      }
    }

    bool set_remote_display_layout(const nlohmann::json &layout, std::string &error) {
      std::lock_guard layout_lock(display_layout_mutex);
      const auto physical_ids = remote_display_topology::instance().physical_node_ids();
      std::vector<std::string> known_clients;
      {
        std::lock_guard<std::mutex> lock(client_mutex);
        for (const auto &client : client_root.named_devices) {
          if (client) {
            known_clients.push_back(client->uuid);
          }
        }
      }
      if (!remote_display_topology::validate_layout(
            layout,
            known_clients,
            physical_ids,
            error)) {
        return false;
      }
      const auto canonical_layout = remote_display_topology::normalize_layout(layout);
      {
        std::lock_guard<std::mutex> lock(client_mutex);
        client_root.remote_display_layout_json = canonical_layout.dump();
      }
      save_state();
      remote_display_topology::instance().set_layout(canonical_layout);
      return true;
    }

    void mark_client_last_seen(const std::string &uuid) {
      if (uuid.empty()) {
        return;
      }

      bool changed = false;
      {
        std::lock_guard<std::mutex> lock(client_mutex);
        for (auto &named_cert : client_root.named_devices) {
          if (named_cert->uuid != uuid) {
            continue;
          }

          const auto now = now_seconds();
          if (named_cert->last_seen.has_value() && *named_cert->last_seen == now) {
            return;
          }
          named_cert->last_seen = now;
          changed = true;
          break;
        }
      }
      if (changed && !config::sunshine.flags[config::flag::FRESH_STATE]) {
        save_state();
      }
    }

    void applist(resp_https_t response, req_https_t request) {
      print_req<SunshineHTTPS>(request);

      pt::ptree tree;

      auto g = util::fail_guard([&]() {
        std::ostringstream data;

        pt::write_xml(data, tree);
        SimpleWeb::CaseInsensitiveMultimap headers;
        headers.emplace("Cache-Control", "no-store, no-cache, must-revalidate");
        headers.emplace("Pragma", "no-cache");
        response->write(SimpleWeb::StatusCode::success_ok, data.str(), headers);
        response->close_connection_after_response = true;
      });

      auto &apps = tree.add_child("root", pt::ptree {});

      apps.put("<xmlattr>.status_code", 200);

      auto verified_client = get_verified_cert(request);
      if (has_client_perm(verified_client, PERM::_all_actions)) {
        auto current_appid = proc::proc.running();
        // Only expose the special "Terminate" entry (and the "busy minimal list" behavior)
        // when input-only mode is enabled. Otherwise, Moonlight handles terminate/resume UI
        // without needing a fake app entry in the list.
        const bool show_terminate_entry =
          config::input.enable_input_only_mode && current_appid > 0 && current_appid != proc::input_only_app_id;
        const bool should_hide_inactive_apps = show_terminate_entry;

        auto app_list = proc::proc.get_apps();

        std::vector<const proc::ctx_t *> visible_apps;
        visible_apps.reserve(app_list.size());

        for (const auto &app : app_list) {
          auto appid = util::from_view(app.id);
          bool include = true;
          if (should_hide_inactive_apps) {
            if (
              appid != current_appid && appid != proc::input_only_app_id && appid != proc::terminate_app_id
            ) {
              include = false;
            }
          } else if (appid == proc::terminate_app_id) {
            include = show_terminate_entry;
          }

          if (!include) {
            continue;
          }

          visible_apps.push_back(&app);
        }

        auto configured_apps = remote_configured_catalogue(app_list);
        for (std::size_t i = 0; i < configured_apps.size(); ++i) {
          const auto appid = configured_apps[i].id;
          // Preserve visibility policy while reserving hidden IDs and aliases.
          configured_apps[i].catalogue_visible =
            appid != proc::input_only_app_id && appid != proc::terminate_app_id &&
            std::find(visible_apps.begin(), visible_apps.end(), &app_list[i]) != visible_apps.end();
        }

        const auto current_app = proc::proc.resolve_app(current_appid);
        const auto active_session = proc::proc.active_session_guard();
        const auto identity = resolve_client_identity(request, verified_client);
        const remote_session::caller_t caller {
          .uuid = identity.uuid,
          .paired = !identity.uuid.empty(),
          .may_view = has_client_perm(verified_client, PERM::view),
          .may_launch = has_client_perm(verified_client, PERM::launch),
          // Vibepollo has no separate termination permission; normal app
          // termination is authorized by the launch permission too.
          .may_terminate = has_client_perm(verified_client, PERM::launch),
        };
        const remote_session::game_t game {
          .running = current_appid > 0 && current_appid != proc::input_only_app_id,
          .owner_uuid = active_session.client_uuid,
          .generation = active_session_generation(active_session),
          .app = current_app ? remote_session::app_t {static_cast<std::int32_t>(util::from_view(current_app->id)), current_app->uuid, current_app->name, false} : remote_session::app_t {},
        };
        const auto remote_gate = remote_role_gate_snapshot_for_client(identity.uuid);
        auto projection = remote_session::project(
          caller,
          game,
          remote_gate.owner,
          configured_apps,
          remote_gate.active
        );

        // An existing input owner retains its reconnect tile; disconnect and
        // resume controls remain independent of launch tile visibility.
        const bool input_removed = system_remote_app_removed(remote_session::control_e::input);
        const bool monitor_removed = system_remote_app_removed(remote_session::control_e::monitor);
        std::erase_if(projection.catalogue, [&](const auto &entry) {
          const auto control = remote_session::identify(entry.id, entry.uuid);
          if (control == remote_session::control_e::input) return input_removed && remote_gate.owner.role != remote_session::role_e::input;
          if (control == remote_session::control_e::monitor) return monitor_removed;
          return false;
        });

        const bool enable_legacy_ordering = config::sunshine.legacy_ordering && verified_client->enable_legacy_ordering;
        size_t bits = 0;
        if (enable_legacy_ordering && !projection.catalogue.empty()) {
          bits = zwpad::pad_width_for_count(projection.catalogue.size());
        }

#ifdef _WIN32
        const auto advertised_video = advertised_encoder_capabilities_for_http().advertised;
#else
        const auto advertised_video = video::advertised_encoder_capabilities(true);
#endif
        const bool is_hdr_supported = advertised_video.hevc_mode == 3 || advertised_video.av1_mode == 3;

        for (size_t i = 0; i < projection.catalogue.size(); ++i) {
          const auto &entry = projection.catalogue[i];
          const auto configured = std::find_if(visible_apps.begin(), visible_apps.end(), [&entry](const auto *candidate) {
            return candidate->uuid == entry.uuid;
          });

          std::string app_name = entry.title;
          if (enable_legacy_ordering && bits > 0) {
            app_name = zwpad::pad_for_ordering(app_name, bits, i);
          }

          pt::ptree app_node;

          app_node.put("IsHdrSupported"s, is_hdr_supported ? 1 : 0);
          app_node.put("AppTitle"s, app_name);
          app_node.put("UUID", entry.uuid);
          app_node.put("IDX", entry.synthetic ? std::to_string(entry.id) : (configured == visible_apps.end() ? "" : (*configured)->idx));
          app_node.put("ID", entry.id);
          if (entry.synthetic && remote_session::identify(entry.id, entry.uuid) == remote_session::control_e::running_game && current_app) {
            cached_running_game_tiles.remember(identity.uuid, entry.id, game.app);
          }
          app_node.put(
            "ArtVersion",
            remote_session::identify(entry.id, entry.uuid) == remote_session::control_e::running_game && current_app ? current_app->art_version :
            entry.synthetic ? (configured == visible_apps.end() ? "remote-session-v6" : (*configured)->art_version) :
                              (configured == visible_apps.end() ? "" : (*configured)->art_version)
          );

          apps.push_back(std::make_pair("App", std::move(app_node)));
        }
      } else {
        log_permission_denied("ListApp"sv, "List applications"sv, verified_client);

        pt::ptree app_node;

        app_node.put("IsHdrSupported"s, 0);
        app_node.put("AppTitle"s, "Permission denied - enable \"List applications\" for this device in the host's Web UI");
        app_node.put("UUID", "");
        app_node.put("IDX", "0");
        app_node.put("ID", "114514");

        apps.push_back(std::make_pair("App", std::move(app_node)));

        return;
      }
    }

    void resume(bool &host_audio, resp_https_t response, req_https_t request, int current_appid, bool normal_app_transition = true, bool launched_from_applist = false, std::uint64_t trace_id = 0);
    void cancel(resp_https_t response, req_https_t request);

    void launch(bool &host_audio, resp_https_t response, req_https_t request, int current_appid, std::uint64_t trace_id = 0) {
      // Trace-enabled launch/resume routes correlate with a private trace ID;
      // do not emit raw request headers or query values into verbose logs.
      if (dispatch::include_request_identity_log_fields(trace_id)) {
        print_req<SunshineHTTPS>(request);
      }

#ifdef _WIN32
      // Keep encoder probes blocked across the complete failure unwind: virtual
      // display removal, response publication, and any final helper restore.
      stream::session::cleanup_reservation_t cleanup_reservation;
#endif
      bool request_input_only = true;
      std::optional<bool> request_stream_audio;
      audio::display_change_hold_t request_audio_hold {[&] {
        return audio::capture_before_display_change(request_input_only, request_stream_audio);
      }};
      pt::ptree tree;
      bool revert_display_configuration = false;
      auto g = util::fail_guard([&]() {
        std::ostringstream data;

        if (tree.empty()) {
          BOOST_LOG(error) << EMPTY_PROPERTY_TREE_ERROR_MSG;
        }

        pt::write_xml(data, tree);
        response->write(data.str());
        response->close_connection_after_response = true;

        if (revert_display_configuration) {
          display_helper_integration::revert();
        }
      });

      auto args = request->parse_query_string();

      if (
        args.find("rikey"s) == std::end(args) ||
        args.find("rikeyid"s) == std::end(args) ||
        args.find("localAudioPlayMode"s) == std::end(args) ||
        (args.find("appid"s) == std::end(args) && args.find("appuuid"s) == std::end(args))
      ) {
        tree.put("root.resume", 0);
        tree.put("root.<xmlattr>.status_code", 400);
        tree.put("root.<xmlattr>.status_message", "Missing a required launch parameter");
        return;
      }

      const auto verified_client = get_verified_cert(request);
      const auto request_client_identity = resolve_client_identity(request, verified_client);
      if (!verified_client || request_client_identity.uuid.empty()) {
        tree.put("root.resume", 0);
        tree.put("root.<xmlattr>.status_code", 403);
        tree.put("root.<xmlattr>.status_message", "A paired TLS client identity is required");
        return;
      }

      auto appid_str = get_arg(args, "appid", "0");
      auto appuuid_str = get_arg(args, "appuuid", "");
      const auto configured_apps = remote_configured_catalogue(proc::proc.get_apps());
      const auto cached_game = cached_running_game_tiles.resolve(
        request_client_identity.uuid, util::from_view(appid_str), appuuid_str, configured_apps
      );
      if (cached_game.status == remote_session::cached_game_status_e::unavailable) {
        tree.put("root.resume", 0);
        tree.put("root.<xmlattr>.status_code", 404);
        tree.put("root.<xmlattr>.status_message", "The application for this cached tile is no longer available");
        return;
      }
      const bool cached_running_game = cached_game.app && current_appid > 0 && cached_game.app->id == current_appid;
      if (cached_game.app && !cached_running_game) {
        // The temporary row may outlive the stream it represented. Route the
        // request through normal app admission, including replacement checks and
        // the app's settings in make_launch_session().
        appid_str = std::to_string(cached_game.app->id);
        appuuid_str = cached_game.app->uuid;
        args.erase("appid");
        args.emplace("appid", appid_str);
        args.erase("appuuid");
        if (!appuuid_str.empty()) args.emplace("appuuid", appuuid_str);
      }
      // Synthetic controls are host actions, never configured applications.
      // Identify them before resolve_app() so they cannot collide with an
      // apps.json id and accidentally launch a real process.
      auto synthetic_control = remote_session::identify(util::from_view(appid_str), appuuid_str, current_appid, remote_configured_catalogue(proc::proc.get_apps()));
      // Configured profiles are host Monitor actions, never normal process
      // launches. Resolve only an explicit marker on the selected UUID/ID.
      const auto selected_app = synthetic_control == remote_session::control_e::none ?
        proc::proc.resolve_app(appid_str, appuuid_str) : std::nullopt;
      const bool selected_monitor_profile = selected_app && selected_app->remote_monitor_profile;
      if (selected_monitor_profile) synthetic_control = remote_session::control_e::monitor;
      if (cached_running_game) synthetic_control = remote_session::control_e::running_game;
      const bool removed_builtin = !selected_monitor_profile && system_remote_app_removed(synthetic_control);
      // A secondary client sees the active game in its projected catalogue
      // while serverinfo is deliberately presented as free. Selecting it is a
      // Resume request, not a second process launch.
      if (synthetic_control == remote_session::control_e::none && current_appid > 0) {
        if (const auto active_app = proc::proc.resolve_app(current_appid)) {
          const bool requests_active_app =
            !appuuid_str.empty() ? appuuid_str == active_app->uuid :
                                   util::from_view(appid_str) == util::from_view(active_app->id);
          if (requests_active_app) {
            remote_session::clear_app_replacement_confirmation(request_client_identity.uuid);
            g.disable();
            resume(host_audio, std::move(response), std::move(request), current_appid, true, true, trace_id);
            return;
          }
        }
      }
      if (synthetic_control != remote_session::control_e::none) {
        std::unique_lock remote_transition_lock {remote_http_control_transition_mutex};
        const auto active_session = proc::proc.active_session_guard();
        const auto active_app = proc::proc.resolve_app(current_appid);
        const remote_session::game_t game {
          .running = current_appid > 0,
          .owner_uuid = active_session.client_uuid,
          .generation = active_session_generation(active_session),
          .app = active_app ? remote_session::app_t {static_cast<std::int32_t>(util::from_view(active_app->id)), active_app->uuid, active_app->name, false} : remote_session::app_t {},
        };
        const remote_session::caller_t caller {
          .uuid = request_client_identity.uuid,
          .paired = true,
          .may_view = has_client_perm(verified_client, PERM::view),
          .may_launch = has_client_perm(verified_client, PERM::launch),
          .may_terminate = has_client_perm(verified_client, PERM::launch),
        };
        const auto owner = remote_role_gate_snapshot_for_client(request_client_identity.uuid).owner;
        if (removed_builtin && !((synthetic_control == remote_session::control_e::input && owner.role == remote_session::role_e::input) ||
                                 (synthetic_control == remote_session::control_e::monitor && owner.role == remote_session::role_e::monitor))) {
          tree.put("root.resume", 0);
          tree.put("root.gamesession", 0);
          tree.put("root.<xmlattr>.status_code", 404);
          tree.put("root.<xmlattr>.status_message", "This system application has been removed");
          return;
        }
        const auto decision = remote_session::dispatch(caller, game, owner, synthetic_control);
        if (!decision.allowed) {
          tree.put("root.resume", 0);
          // Authentication and paired-client capabilities were already checked
          // above. A denial here is a state/role conflict, not an authorization
          // failure, so do not show Moonlight a false permission error.
          tree.put("root.<xmlattr>.status_code", 409);
          tree.put("root.<xmlattr>.status_message", "Remote session action conflicts with this client's current session state");
          return;
        }
        remote_session::clear_app_replacement_confirmation(request_client_identity.uuid);
        if (decision.resume && decision.resume_role == remote_session::role_e::game && current_appid > 0) {
          g.disable();
          resume(host_audio, std::move(response), std::move(request), current_appid, true, true, trace_id);
          return;
        }
        if (decision.terminate) {
          const bool caller_owns_active_game = !game.owner_uuid.empty() && request_client_identity.uuid == game.owner_uuid;
          if (remote_session::requires_termination_confirmation(
                config::video.remote_monitor_terminate_on_first_request,
                caller_owns_active_game
              )) {
            const auto confirmation = remote_session::arm_or_confirm_termination(request_client_identity.uuid, game.generation, game.app.id);
            if (confirmation == remote_session::terminate_confirmation_e::prompt) {
              if (dispatch::include_request_identity_log_fields(trace_id)) {
                BOOST_LOG(info) << "Terminate confirmation armed for client " << request_client_identity.uuid
                                << " (app=" << game.app.id << ", generation=" << game.generation << ").";
              } else {
                BOOST_LOG(info) << "NVHTTP launch trace #" << trace_id << " termination confirmation armed.";
              }
              tree.put("root.resume", 0);
              tree.put("root.gamesession", 0);
              tree.put("root.<xmlattr>.status_code", 410);
              tree.put("root.<xmlattr>.status_message", std::string {remote_session::termination_confirmation_message()});
              return;
            }
            if (dispatch::include_request_identity_log_fields(trace_id)) {
              BOOST_LOG(info) << "Terminate confirmation accepted for client " << request_client_identity.uuid
                              << " (app=" << game.app.id << ", generation=" << game.generation << ").";
            } else {
              BOOST_LOG(info) << "NVHTTP launch trace #" << trace_id << " termination confirmation accepted.";
            }
          } else {
            // Do not let a previous guarded request survive a configuration
            // change or an owner request and confirm a later extra-client launch.
            remote_session::clear_termination_confirmation(request_client_identity.uuid);
            if (dispatch::include_request_identity_log_fields(trace_id)) {
              BOOST_LOG(info) << "Terminate accepted on the first request for client " << request_client_identity.uuid
                              << (caller_owns_active_game ? " (active-game owner)." : " (configured first-request mode).");
            } else {
              BOOST_LOG(info) << "NVHTTP launch trace #" << trace_id << " first-request termination accepted.";
            }
          }
          const bool disconnected = rtsp_stream::disconnect_game_sessions(false);
          stream::session::release_terminated_game_displays();
          proc::proc.terminate(false, true);
          tree.put("root.resume", 0);
          tree.put("root.gamesession", 0);
          if (!disconnected) {
            BOOST_LOG(info) << "Terminate found no active game transport; closed the paused configured application lifecycle.";
          }
          const auto completion = *remote_session::successful_control_completion(synthetic_control);
          tree.put("root.<xmlattr>.status_code", completion.status_code);
          tree.put("root.<xmlattr>.status_message", std::string {completion.status_message});
          return;
        }

        if (synthetic_control == remote_session::control_e::disconnect_input ||
            synthetic_control == remote_session::control_e::disconnect_monitor) {
          if (decision.already_complete) {
            const auto completion = *remote_session::successful_control_completion(synthetic_control);
            tree.put("root.resume", 0);
            tree.put("root.gamesession", 0);
            tree.put("root.<xmlattr>.status_code", completion.status_code);
            tree.put("root.<xmlattr>.status_message", std::string {completion.status_message});
            return;
          }
          const auto role = synthetic_control == remote_session::control_e::disconnect_input ? remote_session::role_e::input : remote_session::role_e::monitor;
          if (role == remote_session::role_e::monitor) {
            const auto monitors = remote_monitor_owners(request_client_identity.uuid);
            // The teardown route enters without the lifecycle gate. RTSP
            // owns the gate for removal and drops it before joining capture.
            for (const auto &monitor : monitors) {
              (void) rtsp_stream::disconnect_remote_role_session(request_client_identity.uuid, role, monitor.generation, false);
            }
            std::unique_lock lifecycle_lock {stream_lifecycle_mutex()};
            bool released = true;
            for (const auto &monitor : monitors) {
              released = request_remote_monitor_release(request_client_identity.uuid, monitor.generation, "Disconnect Monitor") && released;
            }
#if defined(_WIN32) || defined(__linux__)
            cleanup_virtual_display_if_idle_locked();
#endif
            if (!released) {
              tree.put("root.resume", 0);
              tree.put("root.gamesession", 0);
              tree.put("root.<xmlattr>.status_code", 503);
              tree.put("root.<xmlattr>.status_message", "Remote Monitor display release is retained for retry");
              return;
            }
          } else {
            const auto generation = remote_owner_generation(request_client_identity.uuid, role);
            if (!generation) {
              tree.put("root.resume", 0);
              tree.put("root.<xmlattr>.status_code", 409);
              tree.put("root.<xmlattr>.status_message", "Remote session generation is no longer owned by this caller");
              return;
            }
            (void) rtsp_stream::disconnect_remote_role_session(request_client_identity.uuid, role, *generation, false);
            forget_remote_owner(request_client_identity.uuid, role, *generation);
          }
          const auto completion = *remote_session::successful_control_completion(synthetic_control);
          tree.put("root.resume", 0);
          tree.put("root.<xmlattr>.status_code", completion.status_code);
          tree.put("root.<xmlattr>.status_message", std::string {completion.status_message});
          tree.put("root.gamesession", 0);
          return;
        }
        if (synthetic_control == remote_session::control_e::resume ||
            synthetic_control == remote_session::control_e::running_game) {
          if (decision.resume_role == remote_session::role_e::game && current_appid > 0) {
            g.disable();
            resume(host_audio, std::move(response), std::move(request), current_appid, true, true, trace_id);
            return;
          }
          if (decision.resume_role != remote_session::role_e::monitor) {
            tree.put("root.resume", 0);
            tree.put("root.<xmlattr>.status_code", 404);
            tree.put("root.<xmlattr>.status_message", "No running game or retained Remote Monitor belongs to this caller");
            return;
          }
        }

        if (synthetic_control != remote_session::control_e::input &&
            synthetic_control != remote_session::control_e::monitor &&
            synthetic_control != remote_session::control_e::resume &&
            synthetic_control != remote_session::control_e::running_game) {
          tree.put("root.resume", 0);
          tree.put("root.<xmlattr>.status_code", 400);
          tree.put("root.<xmlattr>.status_message", "Unsupported remote session control");
          return;
        }

        std::unique_lock normal_transition_lock {normal_http_app_transition_mutex};
        if (synthetic_control == remote_session::control_e::input) {
          // A cached tile or a retry can arrive before the old input transport
          // finishes closing. Retire only this client's previous generation,
          // including pending RTSP startup, before publishing its replacement.
          // /launch already owns the lifecycle gate; transfer it to teardown.
          std::optional<std::uint64_t> generation;
          {
            // Drain even an expiry callback that already removed the owner. It
            // must finish clearing old overrides before replacement preparation.
            std::lock_guard cleanup_lock {remote_input_cleanup_mutex};
            generation = remote_owner_generation(request_client_identity.uuid, remote_session::role_e::input);
            if (generation) {
              forget_remote_owner(request_client_identity.uuid, remote_session::role_e::input, *generation);
            }
          }
          if (generation) {
            (void) rtsp_stream::disconnect_remote_role_session(request_client_identity.uuid, remote_session::role_e::input, *generation, true);
          }
        }
        const bool no_active_sessions = !has_stream_session_activity() && proc::proc.current_app_id() <= 0;
        const bool monitor_request = synthetic_control != remote_session::control_e::input;
        const auto monitors = monitor_request ? remote_monitor_owners(request_client_identity.uuid) : std::vector<remote_role_owner_t> {};
        const auto retained_profile = monitors.empty() ? std::nullopt : monitors.front().monitor_profile;
        const auto builtin_uuid = remote_session::synthetic(
          monitor_request ? remote_session::control_e::monitor : remote_session::control_e::input
        ).uuid;
        // Generic Resume resolves the retained profile, including after its app
        // entry has been deleted. A cached different tile cannot replace it.
        const auto requested_profile_uuid = selected_monitor_profile ? selected_app->uuid :
          ((synthetic_control == remote_session::control_e::resume ||
            synthetic_control == remote_session::control_e::running_game) && retained_profile ? retained_profile->uuid : builtin_uuid);
        const auto runtime_app = proc::proc.resolve_app("0", requested_profile_uuid);
        std::optional<remote_session::monitor_profile_t> monitor_profile;
        if (monitor_request) {
          monitor_profile = remote_session::select_monitor_profile(
            {requested_profile_uuid, runtime_app ? runtime_app->config_overrides : std::unordered_map<std::string, std::string> {}, runtime_app ? runtime_app->monitor_target : std::nullopt},
            retained_profile
          );
          if (!monitor_profile) {
            tree.put("root.resume", 0);
            tree.put("root.<xmlattr>.status_code", 409);
            tree.put("root.<xmlattr>.status_message", "Disconnect Monitor before selecting a different Remote Monitor profile");
            return;
          }
        }
#ifndef SUNSHINE_EXPERIMENTAL_TARGET_LEASES
        if (monitor_profile && monitor_profile->target) {
          tree.put("root.resume", 0);
          tree.put("root.<xmlattr>.status_code", 409);
          tree.put("root.<xmlattr>.status_message", "Exact target borrowing is disabled in this build.");
          return;
        }
#endif
        auto client_settings = verified_client;
        if (!client_settings && !request_client_identity.uuid.empty()) {
          client_settings = get_client_snapshot_by_uuid(request_client_identity.uuid);
        }
        const auto succeed = [&](std::string_view rtsp_scheme) {
          tree.put("root.<xmlattr>.status_code", 200);
          tree.put("root.sessionUrl0", std::format("{}{}:{}", rtsp_scheme, net::addr_to_url_escaped_string(request->local_endpoint().address()), static_cast<int>(net::map_port(rtsp_stream::RTSP_SETUP_PORT))));
          tree.put("root.gamesession", 1);
        };
        std::size_t monitor_slot = 0;
        bool new_monitor_display = false;
        std::optional<crypto::sha256_t> launch_fingerprint;
        std::string display_uuid;
        if (monitor_profile) {
          using state = remote_session::monitor_slot_state_e;
          launch_fingerprint = crypto::hash(get_arg(args, "rikey", ""));
          remote_session::monitor_slots_t slots {};
          for (const auto &monitor : monitors) {
            if (monitor.launch_fingerprint == launch_fingerprint) {
              if (!paired_client_uuid_enabled(request_client_identity.uuid, verified_client->perm)) {
                tree.put("root.<xmlattr>.status_code", 403);
                tree.put("root.<xmlattr>.status_message", "Paired client authorization was revoked before stream admission");
              } else if (monitor.monitor_state == state::starting &&
                         rtsp_stream::has_pending_monitor_launch(request_client_identity.uuid, monitor.generation)) {
                succeed(monitor.rtsp_scheme);
              } else {
                tree.put("root.<xmlattr>.status_code", 409);
                tree.put("root.<xmlattr>.status_message", "Remote Monitor launch is no longer pending. Start a new connection to resume or add a screen.");
              }
              return;
            }
            slots[monitor.monitor_slot] = monitor.monitor_state;
          }
          const bool can_create = synthetic_control == remote_session::control_e::monitor && !removed_builtin &&
                                  (monitors.empty() || (requested_profile_uuid == builtin_uuid && !monitor_profile->target));
          const auto selected_slot = remote_session::select_monitor_slot(slots, can_create);
          if (!selected_slot) {
            tree.put("root.resume", 0);
            tree.put("root.<xmlattr>.status_code", 409);
            tree.put("root.<xmlattr>.status_message", "No Remote Monitor screen is available to start or resume");
            return;
          }
          if (!can_start_remote_monitor(request_client_identity.uuid, 0, true)) {
            tree.put("root.resume", 0);
            tree.put("root.<xmlattr>.status_code", 409);
            tree.put("root.<xmlattr>.status_message", "The running Remote Monitor client does not support multiple screens.");
            return;
          }
          monitor_slot = *selected_slot;
          new_monitor_display = slots[monitor_slot] == state::empty;
          display_uuid = remote_monitor_display_uuid(request_client_identity.uuid, monitor_slot);
        }
        std::unordered_map<std::string, std::string> requested_runtime_overrides;
        if (monitor_profile) {
          config::merge_config_overrides(requested_runtime_overrides, monitor_profile->app_overrides);
        } else if (runtime_app) {
          config::merge_config_overrides(requested_runtime_overrides, runtime_app->config_overrides);
        }
        if (client_settings) {
          config::merge_config_overrides(requested_runtime_overrides, client_settings->config_overrides);
        }
        if (!no_active_sessions &&
            !config::adapter_config_overrides_compatible_with_active(requested_runtime_overrides)) {
          tree.put("root.resume", 0);
          tree.put("root.<xmlattr>.status_code", 400);
          tree.put("root.<xmlattr>.status_message", "Another stream is active with a different capture adapter selection");
          return;
        }

        auto previous_runtime_overrides = config::runtime_config_overrides_snapshot();
        bool runtime_overrides_applied = false;
        bool keep_runtime_overrides = false;
        auto runtime_overrides_guard = util::fail_guard([&]() {
          if (!runtime_overrides_applied || keep_runtime_overrides) {
            return;
          }
          config::set_runtime_config_overrides(std::move(previous_runtime_overrides));
          if (!has_stream_session_activity()) {
            config::apply_config_now();
          } else {
            config::mark_deferred_reload();
          }
        });

        if (no_active_sessions) {
          try {
            auto overrides = requested_runtime_overrides;
#ifdef _WIN32
            if (client_settings &&
                !client_settings->hdr_profile.empty() &&
                !overrides.contains("rtx_hdr_peak_brightness")) {
              if (const auto profile_peak = VDISPLAY::hdr_profile_peak_luminance_nits(client_settings->hdr_profile)) {
                overrides.insert_or_assign(
                  "rtx_hdr_peak_brightness",
                  std::to_string(std::clamp<std::uint32_t>(*profile_peak, 400, 2000))
                );
              }
            }
#endif
            config::set_runtime_config_overrides(std::move(overrides));
            runtime_overrides_applied = true;
            config::apply_config_now();
          } catch (...) {
            config::set_runtime_config_overrides(previous_runtime_overrides);
            config::apply_config_now();
            runtime_overrides_applied = false;
            throw;
          }
        }

        auto _hot_apply_gate = config::acquire_apply_read_gate();
        if (no_active_sessions) {
          config::record_active_adapter_config();
        }

        const bool is_remote_input = synthetic_control == remote_session::control_e::input;
        auto launch_session = make_launch_session_from_snapshot(
          false,
          is_remote_input,
          args,
          verified_client,
          &request_client_identity,
          request,
          false,
          dispatch::include_request_identity_log_fields(trace_id)
        );
        if (launch_session->requested_resolution_only) {
          tree.put("root.<xmlattr>.status_code", 409);
          tree.put("root.<xmlattr>.status_message", "Requested-resolution catalog is supported only for a private Windows game session.");
          return;
        }
        launch_session->stream_audio = config::stream_audio_for_session(requested_runtime_overrides);
        launch_session->stream_audio_inherited = !requested_runtime_overrides.contains("stream_audio");
        launch_session->role_generation = launch_session->id;
        launch_session->role = is_remote_input ?
                                 remote_session::role_e::input :
                                 remote_session::role_e::monitor;
        launch_session->new_monitor_display = new_monitor_display;
        if (monitor_profile) launch_session->monitor_profile_uuid = monitor_profile->uuid;
        launch_session->host_audio = remote_session::uses_host_audio(launch_session->role);
        launch_session->continuous_audio = false;
        if (launch_session->role == remote_session::role_e::monitor) {
#ifdef __linux__
          if (!monitor_profile || !monitor_profile->target) launch_session->display_power_guard = platf::display_power::acquire();
          if ((!monitor_profile || !monitor_profile->target) && !launch_session->display_power_guard) {
            tree.put("root.resume", 0);
            tree.put("root.<xmlattr>.status_code", 503);
            tree.put("root.<xmlattr>.status_message", "The desktop display could not be woken for streaming");
            return;
          }
#endif
          const auto monitor_fps_hz = launch_session->fps >= 1000 ?
                                        static_cast<int>(std::lround(launch_session->fps / 1000.0)) :
                                        launch_session->fps;
          const auto mode = std::format(
            "{}x{}@{}",
            launch_session->width,
            launch_session->height,
            monitor_fps_hz
          );
#ifdef _WIN32
          // RTX HDR needs an SDR source even though the outgoing stream is HDR.
          const bool monitor_hdr_requested = rtsp_stream::hdr_capture_required(*launch_session, config::video);
#else
          const bool monitor_hdr_requested = rtsp_stream::effective_hdr_requested(*launch_session);
#endif
          auto monitor = monitor_profile && monitor_profile->target ? remote_session::borrow_monitor_target(
            display_uuid, launch_session->role_generation, *monitor_profile->target,
            {launch_session->width, launch_session->height, launch_session->client_display_refresh_millihz ?
              launch_session->client_display_refresh_millihz : launch_session->exact_requested_refresh_millihz,
              monitor_hdr_requested}, launch_session->output_name_override) : remote_session::activate_or_resume_monitor(
            display_uuid,
            monitor_slot == 0 ? request_client_identity.name : std::format("{} ({})", request_client_identity.name, monitor_slot + 1),
            mode,
            monitor_hdr_requested,
            launch_session->role_generation
          );
          if (monitor.accepted) {
            // Publish retryable ownership as well as ready ownership. This makes
            // the reduced Resume/Disconnect Monitor catalogue reachable after a
            // failed apply, and the next Resume retries with a new generation.
            const bool starting = monitor.ready && !monitor.output.empty();
            remember_remote_monitor({
              .role = launch_session->role,
              .generation = launch_session->role_generation,
              .client_uuid = request_client_identity.uuid,
              .monitor_profile = monitor_profile,
              .display_uuid = display_uuid,
              .monitor_slot = monitor_slot,
              .monitor_state = starting ? remote_session::monitor_slot_state_e::starting : remote_session::monitor_slot_state_e::retained,
              .launch_fingerprint = starting ? launch_fingerprint : std::nullopt,
              .rtsp_scheme = launch_session->rtsp_url_scheme,
            });
          }
          if (!monitor.ready || monitor.output.empty()) {
            tree.put("root.resume", 0);
            tree.put("root.<xmlattr>.status_code", monitor.conflict ? 409 : monitor.retryable ? 503 : 500);
            tree.put(
              "root.<xmlattr>.status_message",
              monitor.error.empty() ? "Remote Monitor exact capture target is not ready" : monitor.error
            );
            return;
          }
          launch_session->virtual_display_hdr_enabled = monitor.hdr_enabled;
          if (rtsp_stream::hdr_capture_required(*launch_session, config::video) && !monitor.hdr_enabled) {
            launch_session->force_sdr = true;
          }
          launch_session->remote_capture_output = monitor.output;
        launch_session->exact_monitor_target = monitor.exact_target;
        launch_session->exact_target_hold = std::move(monitor.target_hold);
          if (dispatch::include_request_identity_log_fields(trace_id)) {
            BOOST_LOG(info) << "Remote Monitor exact capture target for client '"
                            << request_client_identity.uuid << "' is '" << monitor.output << "'.";
          } else {
            BOOST_LOG(info) << "NVHTTP launch trace #" << trace_id << " Remote Monitor capture target selected.";
          }
        }
        stream::session::arm_shared_runtime_cleanup(launch_session->virtual_display_guid_bytes);
        if (!paired_client_uuid_enabled(launch_session->client_uuid, verified_client->perm)) {
          if (launch_session->role == remote_session::role_e::monitor) {
            end_remote_monitor_transport(request_client_identity.uuid, launch_session->role_generation, "Paired client authorization revoked");
            launch_session->exact_target_hold.reset();
#if defined(_WIN32) || defined(__linux__)
            cleanup_virtual_display_if_idle_locked();
#endif
          }
          tree.put("root.resume", 0);
          tree.put("root.gamesession", 0);
          tree.put("root.<xmlattr>.status_code", 403);
          tree.put("root.<xmlattr>.status_message", "Paired client authorization was revoked before stream admission");
          return;
        }
        if (!rtsp_stream::launch_session_raise(launch_session)) {
          if (launch_session->role == remote_session::role_e::monitor) {
            end_remote_monitor_transport(request_client_identity.uuid, launch_session->role_generation, "RTSP admission rejected");
            launch_session->exact_target_hold.reset();
#if defined(_WIN32) || defined(__linux__)
            cleanup_virtual_display_if_idle_locked();
#endif
          }
          tree.put("root.resume", 0);
          tree.put("root.<xmlattr>.status_code", 409);
          tree.put("root.<xmlattr>.status_message", "RTSP pending session admission was rejected");
          return;
        }
        keep_runtime_overrides = true;
        if (launch_session->role != remote_session::role_e::monitor) {
          remember_remote_owner(
            request_client_identity.uuid,
            launch_session->role,
            launch_session->role_generation
          );
        }
        succeed(launch_session->rtsp_url_scheme);
        return;
      }
      std::unique_lock normal_transition_lock {normal_http_app_transition_mutex};
      auto requested_app = proc::proc.resolve_app(appid_str, appuuid_str);
      auto appid = requested_app ? util::from_view(requested_app->id) : util::from_view(appid_str);
      auto current_app_uuid = proc::proc.get_running_app_uuid();
      bool is_input_only = config::input.enable_input_only_mode && (appid == proc::input_only_app_id || (appuuid_str == REMOTE_INPUT_UUID));

      auto required_perm = PERM::launch;

      if (dispatch::include_request_identity_log_fields(trace_id)) {
        BOOST_LOG(verbose) << "Launching app [" << appid_str << "] with UUID [" << appuuid_str << "]";
      } else {
        BOOST_LOG(verbose) << "NVHTTP launch trace #" << trace_id << " launch request received.";
      }
      // BOOST_LOG(verbose) << "QS: " << request->query_string;

      // If we have already launched an app, we should allow clients with view permission to join the input only or current app's session.
      if (
        current_appid > 0 && (appuuid_str != TERMINATE_APP_UUID || appid != proc::terminate_app_id) && (is_input_only || appid == current_appid || (!appuuid_str.empty() && appuuid_str == current_app_uuid))
      ) {
        required_perm = PERM::_allow_view;
      }

      if (!has_client_perm(verified_client, required_perm)) {
        const auto perm_label = required_perm == PERM::launch ? "Launch applications"sv : "View stream"sv;
        log_permission_denied("LaunchApp"sv, perm_label, verified_client, false, dispatch::include_request_identity_log_fields(trace_id));

        tree.put("root.resume", 0);
        tree.put("root.<xmlattr>.status_code", 403);
        tree.put("root.<xmlattr>.status_message", permission_denied_status_message(verified_client, perm_label));

        return;
      }
      if (!is_input_only) {
        // Special handling for the "terminate" app
        if (
          (appid == proc::terminate_app_id && proc::terminate_app_id > 0) || appuuid_str == TERMINATE_APP_UUID
        ) {
          proc::proc.terminate(false, true, false, true);

          tree.put("root.resume", 0);
          tree.put("root.<xmlattr>.status_code", 410);
          tree.put("root.<xmlattr>.status_message", "App terminated.");


          return;
        }

        if (
          current_appid > 0 && current_appid != proc::input_only_app_id && ((appid > 0 && appid != current_appid) || (!appuuid_str.empty() && appuuid_str != current_app_uuid))
        ) {
          if (remote_role_gate_snapshot_for_client(request_client_identity.uuid).active) {
            remote_session::clear_app_replacement_confirmation(request_client_identity.uuid);
            tree.put("root.resume", 0);
            tree.put("root.<xmlattr>.status_code", 409);
            tree.put("root.<xmlattr>.status_message", "Remote Input or Remote Monitor is active; launch Terminate before starting a different app");
            return;
          }
          if (!requested_app || appid <= 0) {
            tree.put("root.resume", 0);
            tree.put("root.<xmlattr>.status_code", 404);
            tree.put("root.<xmlattr>.status_message", "The requested replacement app was not found");
            return;
          }
          if (config::video.remote_monitor_confirm_app_replacement) {
            const auto active_session = proc::proc.active_session_guard();
            const auto confirmation = remote_session::arm_or_confirm_app_replacement(
              request_client_identity.uuid,
              active_session_generation(active_session),
              static_cast<std::int32_t>(appid)
            );
            if (confirmation == remote_session::app_replacement_confirmation_e::prompt) {
              if (dispatch::include_request_identity_log_fields(trace_id)) {
                BOOST_LOG(info) << "App replacement confirmation armed for client " << request_client_identity.uuid
                                << " (running_app=" << current_appid << ", requested_app=" << appid << ").";
              } else {
                BOOST_LOG(info) << "NVHTTP launch trace #" << trace_id << " app replacement confirmation armed.";
              }
              tree.put("root.resume", 0);
              tree.put("root.gamesession", 0);
              tree.put("root.<xmlattr>.status_code", 410);
              tree.put("root.<xmlattr>.status_message", std::string {remote_session::app_replacement_confirmation_message()});
              return;
            }
            if (dispatch::include_request_identity_log_fields(trace_id)) {
              BOOST_LOG(info) << "App replacement confirmation accepted for client " << request_client_identity.uuid
                              << " (running_app=" << current_appid << ", requested_app=" << appid << ").";
            } else {
              BOOST_LOG(info) << "NVHTTP launch trace #" << trace_id << " app replacement confirmation accepted.";
            }
          } else {
            remote_session::clear_app_replacement_confirmation(request_client_identity.uuid);
          }
          if (dispatch::include_request_identity_log_fields(trace_id)) {
            BOOST_LOG(info) << "Replacing running app " << current_appid << " with app " << appid
                            << " at the request of paired client " << request_client_identity.uuid << ".";
          } else {
            BOOST_LOG(info) << "NVHTTP launch trace #" << trace_id << " app replacement requested.";
          }
          (void) rtsp_stream::disconnect_game_sessions(true);
          proc::proc.terminate(false, true, false, true);
        }
      }

      request_input_only = is_input_only;
      host_audio = util::from_view(get_arg(args, "localAudioPlayMode"));

      bool no_active_sessions =
        !has_stream_session_activity() && proc::proc.current_app_id() <= 0;
      // Runtime overrides are global process state. Do not reapply them while
      // another RTSP/WebRTC session is active, otherwise a second client can mutate
      // active stream limits (e.g. fps/encoding-related settings) mid-session.
      const bool update_runtime_overrides = no_active_sessions;

      // Build the requested layer even when another stream owns the process-wide
      // runtime config. A shared capture may only be joined when its adapter pair
      // is compatible with the one that is already active.
      std::unordered_map<std::string, std::string> requested_runtime_overrides;
      if (requested_app) {
        config::merge_config_overrides(requested_runtime_overrides, requested_app->config_overrides);
      } else if (current_appid > 0 &&
                 ((appid <= 0 && appuuid_str.empty()) || appid == current_appid ||
                  (!appuuid_str.empty() && appuuid_str == current_app_uuid))) {
        // Match resume's catalog precedence, including when an edit removed the key.
        if (const auto running_app = proc::proc.resolve_app(current_appid)) {
          if (const auto it = running_app->config_overrides.find("stream_audio"); it != running_app->config_overrides.end()) {
            requested_runtime_overrides.emplace(*it);
          }
        } else if (auto stream_audio = proc::proc.active_app_config_override(current_appid, "stream_audio")) {
          requested_runtime_overrides.emplace("stream_audio", std::move(*stream_audio));
        }
      }

      auto client_settings = verified_client;
      std::string client_uuid = request_client_identity.uuid;
      const auto launch_client_uuid = resolve_known_client_uuid_from_launch_id(get_arg(args, "uniqueid", ""));
      if (!launch_client_uuid.empty() && launch_client_uuid != client_uuid) {
        BOOST_LOG(warning) << "Ignoring launch uniqueid for runtime overrides; TLS caller identity is authoritative.";
      }
      if (!client_settings && !client_uuid.empty()) {
        client_settings = get_client_snapshot_by_uuid(client_uuid);
      }
      if (client_settings) {
        config::merge_config_overrides(requested_runtime_overrides, client_settings->config_overrides);
      }

      if (!update_runtime_overrides &&
          !config::adapter_config_overrides_compatible_with_active(requested_runtime_overrides)) {
        BOOST_LOG(warning) << "Rejecting shared launch with a capture adapter selection that differs from the active stream.";
        tree.put("root.resume", 0);
        tree.put("root.<xmlattr>.status_code", 400);
        tree.put(
          "root.<xmlattr>.status_message",
          "Another stream is active with a different capture adapter selection"
        );
        return;
      }

      // Apply per-application runtime config overrides before we build session metadata or
      // prepare display/capture so the effective config is used everywhere.
      bool runtime_overrides_applied = false;
      bool keep_runtime_overrides = false;
      auto runtime_overrides_guard = util::fail_guard([&]() {
        if (!runtime_overrides_applied || keep_runtime_overrides) {
          return;
        }

        config::clear_runtime_config_overrides();

        request_stream_audio.reset();
        // Restore global config immediately when safe; otherwise defer.
        if (!has_stream_session_activity()) {
          config::apply_config_now(std::ref(request_audio_hold));
        } else {
          config::mark_deferred_reload();
        }
      });

      if (update_runtime_overrides) {
        try {
          auto overrides = requested_runtime_overrides;

#ifdef _WIN32
          // "Auto" client peak brightness follows the selected Windows HDR calibration
          // profile's MHC2 peak. An explicit app/client override remains authoritative.
          if (client_settings &&
              !client_settings->hdr_profile.empty() &&
              !overrides.contains("rtx_hdr_peak_brightness")) {
            if (const auto profile_peak = VDISPLAY::hdr_profile_peak_luminance_nits(client_settings->hdr_profile)) {
              const auto effective_peak = std::clamp<std::uint32_t>(*profile_peak, 400, 2000);
              overrides.insert_or_assign("rtx_hdr_peak_brightness", std::to_string(effective_peak));
              if (dispatch::include_request_identity_log_fields(trace_id)) {
                BOOST_LOG(info) << "HDR peak: using " << effective_peak << " nits from MHC2 profile '"
                                << client_settings->hdr_profile << "'"
                                << (*profile_peak == effective_peak ? "." : " (clamped to supported range).");
              } else {
                BOOST_LOG(info) << "HDR peak: using the paired client's selected calibration profile.";
              }
            } else {
              if (dispatch::include_request_identity_log_fields(trace_id)) {
                BOOST_LOG(warning) << "HDR peak: profile '" << client_settings->hdr_profile
                                   << "' has no readable MHC2 peak; using the configured default.";
              } else {
                BOOST_LOG(warning) << "HDR peak: the paired client's selected calibration profile is unreadable; using the configured default.";
              }
            }
          }
#endif

          config::set_runtime_config_overrides(std::move(overrides));
          runtime_overrides_applied = true;

          // Re-apply config so overrides take effect in config::video/config::input/etc.
          config::apply_config_now(std::ref(request_audio_hold));
        } catch (...) {
          // If something goes wrong, fall back to global config only.
          config::clear_runtime_config_overrides();
          config::apply_config_now(std::ref(request_audio_hold));
          runtime_overrides_applied = true;
        }
      } else {
        BOOST_LOG(debug) << "Launch while an RTSP/WebRTC session is already active; preserving current runtime overrides.";
      }

      // Prevent interleaving with hot-apply while we prep/start a session.
      auto _hot_apply_gate = config::acquire_apply_read_gate();
      request_stream_audio = config::stream_audio_for_session(requested_runtime_overrides);
      if (no_active_sessions) {
        config::record_active_adapter_config();
      }
#ifdef _WIN32
      stream_display_startup_t display_startup {
        .deadline = std::chrono::steady_clock::now() + display_helper_integration::kStreamStartApplyVerificationTimeout,
      };
      const auto &display_startup_deadline = display_startup.deadline;
      const auto display_startup_cancelled = [&display_startup_deadline] {
        const auto shutdown_event = mail::man ? mail::man->event<bool>(mail::shutdown) : nullptr;
        return (shutdown_event && shutdown_event->peek()) ||
               std::chrono::steady_clock::now() >= display_startup_deadline;
      };
      const auto disarm_startup_restore = make_stream_start_restore_disarm(
        display_startup_cancelled,
        display_startup_deadline
      );
      // Recover stale restore IPC before any other session display work.
      request_audio_hold.before(disarm_startup_restore);
#endif
      [[maybe_unused]] const bool allow_display_changes = true;
      auto launch_session = make_launch_session_from_snapshot(host_audio, is_input_only, args, verified_client, &request_client_identity, request, true, dispatch::include_request_identity_log_fields(trace_id));
      launch_session->stream_audio = *request_stream_audio;
      launch_session->stream_audio_inherited = !requested_runtime_overrides.contains("stream_audio");
  #ifndef _WIN32
    if (launch_session->requested_resolution_only) {
      tree.put("root.<xmlattr>.status_code", 503);
      tree.put("root.<xmlattr>.status_message", "Requested-resolution catalog requires the Windows bundled virtual display producer control 3.8 or later.");
      return;
    }
#endif
    request_audio_hold.attach(launch_session->audio_context_guard);
      std::string virtual_display_fallback_message;
      std::optional<std::string> pending_output_override;
      auto output_override_guard = util::fail_guard([&]() {
        if (pending_output_override) {
          config::set_runtime_output_name_override(std::nullopt);
        }
      });
      no_active_sessions = !has_stream_session_activity();
      if (no_active_sessions) {
        config::set_runtime_output_name_override(std::nullopt);
#ifdef _WIN32
        stream::cancel_paused_display_cleanup();
#endif
      }
#ifdef __APPLE__
      // A launch that fails before its stream starts removes the display it brought up.
      auto launch_display_guard = util::fail_guard([]() {
        platf::macos_virtual_display::end_launch_hold();
      });
#endif

#ifdef _WIN32
      std::optional<video::encoder_probe_adapter_hint_lease_t> pending_adapter_hint;
      auto pending_adapter_hint_guard = util::fail_guard([&] {
        if (pending_adapter_hint) {
          (void) video::clear_pending_virtual_display_adapter_hint(*pending_adapter_hint);
        }
      });
      // Declare teardown before the identity guard so failure unwinds the
      // normal-role reservation first. Generic cleanup can then proceed if this
      // was the final managed identity, or remain pending for real peers.
      auto virtual_display_teardown_guard = util::fail_guard([&]() {
        stream::session::cleanup_reservation_t cleanup_reservation;
        if (has_stream_session_activity()) {
          return;
        }

        if (!launch_session->virtual_display_catalog_error.empty() ||
            (!launch_session->virtual_display && !display_startup.created_virtual_display)) {
          return;
        }

        BOOST_LOG(info) << "Launch aborted before session start; removing virtual displays.";
        (void) platf::virtual_display_cleanup::run(
          "launch_aborted",
          config::video.dd.config_revert_on_disconnect
        );
      });
      auto normal_vdd_identity_guard = util::fail_guard([&] {
        if (launch_session->normal_vdd_identity_newly_reserved) {
          remote_display_topology::instance().rollback_normal_game_identity(
            launch_session->client_uuid,
            launch_session->normal_vdd_identity_token
          );
        }
      });
      prepare_virtual_display_for_session(
        launch_session,
        request_audio_hold,
        no_active_sessions,
        allow_display_changes,
        is_input_only,
        pending_output_override,
        pending_adapter_hint,
        nullptr,
        disarm_startup_restore,
        display_startup_cancelled,
        display_startup_deadline,
        false,
        dispatch::include_request_identity_log_fields(trace_id),
        false,
        true,
        &display_startup
      );
      if (requested_app && !launch_session->normal_vdd_capacity_rejected && launch_session->virtual_display_catalog_error.empty()) {
        // The stream can still start on the existing display, so never refuse
        // it here. Log why and warn the client once the stream is admitted.
        const auto fallback = proc::display_policy::builtin_virtual_display_fallback(
          requested_app->uuid, launch_session->virtual_display && !launch_session->virtual_display_failed, config::video);
        if (!fallback.empty()) {
          BOOST_LOG(warning) << fallback;
          virtual_display_fallback_message = fallback;
        }
      }
      if (!launch_session->virtual_display_catalog_error.empty()) {
        BOOST_LOG(error) << launch_session->virtual_display_catalog_error;
        tree.put("root.<xmlattr>.status_code", 503);
        tree.put("root.<xmlattr>.status_message", launch_session->virtual_display_catalog_error);
        tree.put("root.gamesession", 0);
        return;
      }
      if (launch_session->normal_vdd_capacity_rejected) {
        tree.put("root.<xmlattr>.status_code", 409);
        tree.put("root.<xmlattr>.status_message", "Virtual display client limit reached");
        tree.put("root.gamesession", 0);
        return;
      }
#elif defined(__linux__)
      platf::linux_display::prepared_display_t prepared;
      if (!launch_session->input_only) {
        prepared = platf::linux_display::backend().prepare_session(
          *launch_session, no_active_sessions, allow_display_changes
        );
        if (!prepared.error.empty()) {
          tree.put("root.<xmlattr>.status_code", 503);
          tree.put("root.<xmlattr>.status_message", prepared.error);
          tree.put("root.gamesession", 0);
          return;
        }
      }
      auto virtual_display_teardown_guard = util::fail_guard([&]() {
        stream::session::cleanup_reservation_t cleanup_reservation;
        if (!has_stream_session_activity() && launch_session->virtual_display) {
          if (remote_display_topology::instance().generic_virtual_display_cleanup_allowed()) {
            BOOST_LOG(info) << "Launch aborted before session start; restoring Linux private display state.";
            (void) platf::linux_display::backend().revert();
          } else {
            BOOST_LOG(info) << "Launch aborted while another managed display identity remains; preserving its composed topology.";
          }
        }
      });
      auto normal_vdd_identity_guard = util::fail_guard([&] {
        rollback_linux_normal_display_identity(launch_session);
      });
      const auto normal_identity = !launch_session->input_only ?
        reserve_linux_normal_display_identity(launch_session) : linux_normal_identity_result_e::not_needed;
      if (normal_identity == linux_normal_identity_result_e::capacity_rejected ||
          normal_identity == linux_normal_identity_result_e::topology_failed) {
        const bool capacity_rejected = normal_identity == linux_normal_identity_result_e::capacity_rejected;
        tree.put("root.<xmlattr>.status_code", capacity_rejected ? 409 : 503);
        tree.put("root.<xmlattr>.status_message", capacity_rejected ?
          "Virtual display client limit reached" :
          "Failed to compose the Linux private streaming displays");
        tree.put("root.gamesession", 0);
        return;
      }
      if (!prepared.output_name.empty()) {
        config::set_runtime_output_name_override_with_lease(prepared.output_name, launch_session->exclusive_private_capture);
        pending_output_override = prepared.output_name;
      }
#endif

      // The display should be restored in case something fails as there are no other sessions.
      if (no_active_sessions && !launch_session->input_only) {
        revert_display_configuration = true;


#ifdef _WIN32
        disarm_startup_restore();
        auto request = display_helper_integration::helpers::build_request_from_session(
          config::video,
          *launch_session,
          dispatch::include_request_identity_log_fields(trace_id)
        );
        launch_session->display_config_preapply_attempted = true;
        if (!request) {
          BOOST_LOG(warning) << "Display helper: no display configuration request; using the existing display.";
        }

        if (request) {
          // Wait for display setup when possible, but keep locked-desktop access
          // available when setup fails, times out, or is deferred until unlock.
          const bool applied = display_helper_integration::apply(
            *request,
            nullptr,
            display_startup_cancelled,
            display_helper_integration::ApplyRetryPolicy::StreamStart,
            display_startup_deadline);
          launch_session->display_config_preapplied = applied;
          if (!applied) {
            BOOST_LOG(warning) << "Display helper: display setup did not complete; continuing stream startup with the existing display.";
          }
        }

        // Apply a per-client HDR profile to physical displays (virtual displays are handled at creation time).
        const auto physical_hdr_profile_policy = display_helper_integration::request_policy::evaluate({
          .virtual_display = launch_session->virtual_display,
          .virtual_display_failed = launch_session->virtual_display_failed,
          .hdr_profile_selected = launch_session->hdr_profile && !launch_session->hdr_profile->empty(),
        });
        if (physical_hdr_profile_policy.apply_hdr_profile_to_physical) {
          const auto active_output = config::get_active_output_name();
          VDISPLAY::applyHdrProfileToOutput(
            launch_session->client_name.c_str(),
            launch_session->hdr_profile ? launch_session->hdr_profile->c_str() : nullptr,
            active_output.empty() ? nullptr : active_output.c_str()
          );
        }
#else
      display_helper_integration::DisplayApplyBuilder noop_builder;
      noop_builder.set_session(*launch_session);
      if (!display_helper_integration::apply(noop_builder.build())) {
        if (launch_session->virtual_display) {
          const std::string status_message = "Failed to activate the Linux private streaming display.";
          BOOST_LOG(error) << status_message;
          tree.put("root.<xmlattr>.status_code", 503);
          tree.put("root.<xmlattr>.status_message", status_message);
          tree.put("root.gamesession", 0);
          return;
        }
        BOOST_LOG(warning) << "Display helper: failed to apply display configuration; continuing with existing display.";
      }
#endif
#ifdef __APPLE__
      // Bring the client's virtual display up before the encoder probe.
      if (launch_session->role != remote_session::role_e::input) {
        platf::macos_virtual_display::hold_for_launch(requested_display_config(*launch_session));
      }
#endif

        // Probe encoders again before streaming to ensure our chosen
        // encoder matches the active GPU (which could have changed
        // due to hotplugging, driver crash, primary monitor change,
        // or any number of other factors).

#ifdef _WIN32
      display_startup.validate_encoder(display_startup.physical_output ? std::optional {display_startup.deadline} : std::nullopt);
      const auto &encoder_probe_failed = display_startup.encoder_probe_failed;
#else
      bool encoder_probe_failed = video::probe_encoders();
#endif

#ifdef __linux__
      if (const auto capture_error = platf::linux_private_display::capture_start_error(*launch_session)) {
        BOOST_LOG(error) << *capture_error;
        tree.put("root.<xmlattr>.status_code", 503);
        tree.put("root.<xmlattr>.status_message", *capture_error);
        tree.put("root.gamesession", 0);
        return;
      }
#endif
#ifdef _WIN32
      if (!launch_session->input_only && !recover_failed_capture_for_session(launch_session, request_audio_hold, pending_output_override, pending_adapter_hint, true, dispatch::include_request_identity_log_fields(trace_id), revert_display_configuration, nullptr, true, &display_startup)) {
        tree.put("root.gamesession", 0);
        tree.put("root.<xmlattr>.status_code", launch_session->normal_vdd_capacity_rejected ? 409 : 503);
        tree.put("root.<xmlattr>.status_message", launch_session->normal_vdd_capacity_rejected ?
          "Virtual display client limit reached" : encoder_probe_failed ?
          "Failed to initialize a video encoder on the selected adapter." :
          "The requested display is unavailable for capture. Try again.");
        return;
      }
#endif
      if (encoder_probe_failed && !is_input_only) {
        const std::string status_message = "Failed to initialize a video encoder on the selected adapter.";
        BOOST_LOG(error) << status_message;
        tree.put("root.<xmlattr>.status_code", 503);
        tree.put("root.<xmlattr>.status_message", status_message);
        tree.put("root.gamesession", 0);

        return;
      }
    }

      no_active_sessions = !has_stream_session_activity();

#ifdef _WIN32
      auto pending_vulkan_hdr_layer_guard = util::fail_guard([]() {
        rtsp_stream::set_vulkan_hdr_layer_pending_stream(false);
      });
#endif

      if (is_input_only) {
        BOOST_LOG(info) << "Launching input only session..."sv;

        launch_session->client_do_cmds.clear();
        launch_session->client_undo_cmds.clear();

        // Still probe encoders once, if input only session is launched first
        // But we're ignoring if it's successful or not
        if (no_active_sessions && !proc::proc.virtual_display) {

#ifdef _WIN32
          if (has_any_active_display()) {
            video::probe_encoders();
          }
#else
        video::probe_encoders();
#endif
          // proc_t::terminate() leaves the app id at -1, so an idle host reports a
          // non-positive id rather than 0 once anything has ever run. Testing for 0
          // alone stopped input-only sessions from launching after the first app exit.
          if (current_appid <= 0) {
            proc::proc.launch_input_only();
          }
        }
      } else if (appid > 0 || !appuuid_str.empty()) {
        if (appid == current_appid || (!appuuid_str.empty() && appuuid_str == current_app_uuid)) {
          // We're basically resuming the same app

          if (dispatch::include_request_identity_log_fields(trace_id)) {
            BOOST_LOG(debug) << "Resuming app [" << proc::proc.get_last_run_app_name() << "] from launch app path...";
          } else {
            BOOST_LOG(debug) << "NVHTTP launch trace #" << trace_id << " is resuming the existing app from the launch route.";
          }

          if (!proc::proc.allow_client_commands || !verified_client->allow_client_commands) {
            launch_session->client_do_cmds.clear();
            launch_session->client_undo_cmds.clear();
          }

          if (current_appid == proc::input_only_app_id) {
            launch_session->input_only = true;
          }

        } else {
          // Resolve once at the request boundary, then carry that canonical app
          // through launch. An old artwork-versioned ID is an alias, so looking
          // it up again by the raw request value would reject valid legacy clients.
          if (!requested_app) {
            if (dispatch::include_request_identity_log_fields(trace_id)) {
              BOOST_LOG(error) << "Couldn't find app with ID ["sv << appid_str << "] or UUID ["sv << appuuid_str << ']';
            } else {
              BOOST_LOG(error) << "NVHTTP launch trace #" << trace_id << " requested app was not found.";
            }
            tree.put("root.<xmlattr>.status_code", 404);
            tree.put("root.<xmlattr>.status_message", "Cannot find requested application");
            tree.put("root.gamesession", 0);
            return;
          }

          if (!requested_app->allow_client_commands || !verified_client->allow_client_commands) {
            launch_session->client_do_cmds.clear();
            launch_session->client_undo_cmds.clear();
          }

#ifdef _WIN32
          rtsp_stream::set_vulkan_hdr_layer_pending_stream(rtsp_stream::effective_hdr_requested(*launch_session));
#endif
          auto err = proc::proc.execute(*requested_app, launch_session, true);
          if (err) {
            tree.put("root.<xmlattr>.status_code", err);
            tree.put(
              "root.<xmlattr>.status_message",
              err == 503 ? "Failed to initialize video capture/encoding. Is a display connected and turned on?" : "Failed to start the specified application"
            );
            tree.put("root.gamesession", 0);

            return;
          }
        }
      } else {
        tree.put("root.<xmlattr>.status_code", 403);
        tree.put("root.<xmlattr>.status_message", "How did you get here?");
        tree.put("root.gamesession", 0);
      }

      tree.put("root.<xmlattr>.status_code", 200);
      tree.put(
        "root.sessionUrl0",
        std::format(
          "{}{}:{}",
          launch_session->rtsp_url_scheme,
          net::addr_to_url_escaped_string(request->local_endpoint().address()),
          static_cast<int>(net::map_port(rtsp_stream::RTSP_SETUP_PORT))
        )
      );
      keep_runtime_overrides = true;
      tree.put("root.gamesession", 1);
#ifdef _WIN32
      tree.put("root.VirtualDisplayDriverReady", proc::vDisplayDriverStatus.load(std::memory_order_acquire) == VDISPLAY::DRIVER_STATUS::OK);
#elif defined(__linux__)
      tree.put("root.VirtualDisplayDriverReady", platf::linux_display::backend().capabilities().independent_outputs_ready);
#else
      tree.put("root.VirtualDisplayDriverReady", false);
#endif
#ifdef _WIN32
      pending_vulkan_hdr_layer_guard.disable();
#endif

      stream::session::arm_shared_runtime_cleanup(
        launch_session->virtual_display_guid_bytes
      );
      if (!paired_client_uuid_enabled(launch_session->client_uuid, verified_client->perm)) {
        if (appid > 0) proc::proc.terminate(false, true, false, true, true);
        tree.put("root.resume", 0);
        tree.put("root.gamesession", 0);
        tree.put("root.<xmlattr>.status_code", 403);
        tree.put("root.<xmlattr>.status_message", "Paired client authorization was revoked before stream admission");
        return;
      }
      if (!rtsp_stream::launch_session_raise(launch_session)) {
        if (appid > 0) proc::proc.terminate(false, true, false, true, true);
        tree.put("root.<xmlattr>.status_code", 409);
        tree.put("root.<xmlattr>.status_message", "RTSP pending session admission was rejected");
        tree.put("root.gamesession", 0);
        return;
      }
#if defined(_WIN32) || defined(__linux__)
      virtual_display_teardown_guard.disable();
#endif
#if defined(_WIN32) || defined(__linux__)
      normal_vdd_identity_guard.disable();
#endif
#ifdef __APPLE__
      launch_display_guard.disable();
#endif
      revert_display_configuration = false;
      output_override_guard.disable();
      runtime_overrides_guard.disable();
      add_client_display_warning(tree, *launch_session, !no_active_sessions || is_input_only);
      if (launch_session->physical_fallback_output) {
        virtual_display_fallback_message = "The virtual display was unavailable for capture. Streaming the physical display instead.";
      }
      if (!virtual_display_fallback_message.empty()) {
        add_client_warning(tree, proc::display_policy::virtual_display_unavailable_warning, virtual_display_fallback_message);
      }
    }

  void resume(bool &host_audio, resp_https_t response, req_https_t request, int current_appid, const bool normal_app_transition, const bool launched_from_applist, const std::uint64_t trace_id) {
    // Trace-enabled launch/resume routes correlate with a private trace ID;
    // do not emit raw request headers or query values into verbose logs.
    if (dispatch::include_request_identity_log_fields(trace_id)) {
      print_req<SunshineHTTPS>(request);
    }

#ifdef _WIN32
    // See launch(): the response fail guard can restore through the helper
    // after the virtual-display teardown guard has already completed.
    stream::session::cleanup_reservation_t cleanup_reservation;
#endif
    std::optional<bool> request_stream_audio;
    audio::display_change_hold_t request_audio_hold {[&] {
      return audio::capture_before_display_change(
        config::input.enable_input_only_mode && current_appid == proc::input_only_app_id,
        request_stream_audio
      );
    }};
    pt::ptree tree;
    bool revert_display_configuration {false};
    auto g = util::fail_guard([&]() {
      std::ostringstream data;

      if (tree.empty()) {
        BOOST_LOG(error) << EMPTY_PROPERTY_TREE_ERROR_MSG;
      }

      pt::write_xml(data, tree);
      const auto response_body = data.str();
      const auto status_code = tree.get("root.<xmlattr>.status_code", 200);
      if (trace_id != 0) {
        BOOST_LOG(info) << "NVHTTP Resume trace #" << trace_id
                        << " handler XML status_code=" << status_code
                        << "; server response write call starting.";
      }
      response->write(response_body);
      response->close_connection_after_response = true;
      if (trace_id != 0) {
        BOOST_LOG(info) << "NVHTTP Resume trace #" << trace_id
                        << " server response write call returned; client receipt is not implied.";
      }

      if (revert_display_configuration) {
        display_helper_integration::revert();
      }
    });

    auto verified_client = get_verified_cert(request);
    const auto request_client_identity = resolve_client_identity(request, verified_client);
    if (!verified_client || request_client_identity.uuid.empty()) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 403);
      tree.put("root.<xmlattr>.status_message", "A paired TLS client identity is required");
      return;
    }
    if (!has_client_perm(verified_client, PERM::_allow_view)) {
      log_permission_denied("ViewApp"sv, "View stream"sv, verified_client, false, dispatch::include_request_identity_log_fields(trace_id));

      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 403);
      tree.put("root.<xmlattr>.status_message", permission_denied_status_message(verified_client, "View stream"sv));

      return;
    }

    // proc_t::terminate() leaves the app id at -1 and nothing resets it to 0, so any
    // non-positive id means nothing is running. Comparing against 0 alone would let a
    // stale /resume run the whole resume path for an app that no longer exists.
    if (current_appid <= 0) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 503);
      tree.put("root.<xmlattr>.status_message", "No running app to resume");

      return;
    }

    auto args = request->parse_query_string();
    if (
      args.find("rikey"s) == std::end(args) ||
      args.find("rikeyid"s) == std::end(args)
    ) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Missing a required resume parameter");

      return;
    }

    // Keep the resume gate explicit at this point as well: runtime overrides
    // below must remain bound to the paired TLS identity established above.
    if (!verified_client || request_client_identity.uuid.empty()) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 403);
      tree.put("root.<xmlattr>.status_message", "A paired TLS client identity is required");
      return;
    }

    std::unique_lock normal_transition_lock {normal_http_app_transition_mutex, std::defer_lock};
    if (normal_app_transition) {
      normal_transition_lock.lock();
    }

    // Newer Moonlight clients send localAudioPlayMode on /resume too,
    // so we should use it if it's present in the args and there are
    // no active sessions we could be interfering with.

    // A pending launch must not reject this request: /resume is how a second viewer joins
    // an app another client already started, and that client's launch stays pending for
    // seconds (display apply, verification, encoder probe). has_stream_session_activity()
    // already counts pending launches, so every mutating decision below degrades to a
    // plain join on its own.
    const bool no_active_sessions = !has_stream_session_activity();
    const auto active_game = proc::proc.active_session_guard();
    const bool secondary_game_client = remote_session::is_secondary_game_client(
      active_game.client_uuid, request_client_identity.uuid
    );
    std::optional<std::string> retained_game_output;
#ifdef _WIN32
    std::optional<std::string> retained_game_device_id;
#endif
    bool retained_game_output_ready = false;
    if (no_active_sessions) {
      if (const auto retained_output = config::runtime_output_name_override(); retained_output && !retained_output->empty()) {
        const auto capture_outputs = platf::display_names();
        auto retained_capture_name = *retained_output;
#ifdef _WIN32
        // Normal virtual outputs retain a libdisplaydevice device UUID, while
        // capture enumeration publishes GDI names. Resolve only that exact
        // active device; retain the UUID separately for lease authorization.
        if (const auto resolved_name = display_device::active_display_name_for_device_id(*retained_output)) {
          retained_capture_name = *resolved_name;
          retained_game_device_id = *retained_output;
        }
#endif
        retained_game_output_ready =
          std::find(capture_outputs.begin(), capture_outputs.end(), retained_capture_name) != capture_outputs.end();
        if (retained_game_output_ready) {
          retained_game_output = *retained_output;
          if (dispatch::include_request_identity_log_fields(trace_id)) {
            BOOST_LOG(info) << "Resume will join the capture-ready retained game output '"
                            << *retained_output << "'.";
          } else {
            BOOST_LOG(info) << "Resume will join the capture-ready retained game output.";
          }
        }
      }
    }
    bool exclusive_retained_catalog_owner = false;
#ifdef _WIN32
    // A capture-ready retained output is not a shared capture when the paired
    // app owner still owns this exact normal Sunshine display and every live,
    // pending, starting and tearing-down transport has released capture.
    if (no_active_sessions && retained_game_output && retained_game_device_id && active_game.has_active_app &&
        active_game.normal_vdd_identity_token != 0 &&
        !active_game.client_uuid.empty() && active_game.client_uuid == request_client_identity.uuid) {
      const auto retained_uuid = VDISPLAY::virtualDisplayUuidFromStableId(active_game.client_uuid);
      VDISPLAY::TrackedDisplayCleanupTarget retained_target;
      std::copy_n(retained_uuid.b8, retained_target.guid_bytes.size(), retained_target.guid_bytes.begin());
      retained_target.device_id = *retained_game_device_id;
      retained_target.backend = VDISPLAY::ensure_display_backend_e::sunshine;
      exclusive_retained_catalog_owner =
        VDISPLAY::tracked_display_cleanup_target_matches(retained_target) &&
        VDISPLAY::supportsRequestedResolutionCatalog();
    }
#endif
    const bool joining_existing_game_output =
      secondary_game_client || remote_session::joins_existing_game_output(
        remote_session::role_e::game,
        !no_active_sessions,
        retained_game_output_ready,
        exclusive_retained_catalog_owner
      );

    std::unordered_map<std::string, std::string> requested_runtime_overrides;
    const auto running_app = proc::proc.resolve_app(current_appid);
    if (running_app) {
      config::merge_config_overrides(requested_runtime_overrides, running_app->config_overrides);
    } else if (auto stream_audio = proc::proc.active_app_config_override(current_appid, "stream_audio")) {
      requested_runtime_overrides.emplace("stream_audio", std::move(*stream_audio));
    }

    auto client_settings = verified_client;
    std::string client_uuid = request_client_identity.uuid;
    const auto resume_client_uuid = resolve_known_client_uuid_from_launch_id(get_arg(args, "uniqueid", ""));
    if (!resume_client_uuid.empty() && resume_client_uuid != client_uuid) {
      BOOST_LOG(warning) << "Ignoring resume uniqueid for runtime overrides; TLS caller identity is authoritative.";
    }
    if (!client_settings && !client_uuid.empty()) {
      client_settings = get_client_snapshot_by_uuid(client_uuid);
    }
    if (client_settings) {
      config::merge_config_overrides(requested_runtime_overrides, client_settings->config_overrides);
    }

#ifdef _WIN32
    if (client_settings &&
        !client_settings->hdr_profile.empty() &&
        !requested_runtime_overrides.contains("rtx_hdr_peak_brightness")) {
      if (const auto profile_peak = VDISPLAY::hdr_profile_peak_luminance_nits(client_settings->hdr_profile)) {
        const auto effective_peak = std::clamp<std::uint32_t>(*profile_peak, 400, 2000);
        requested_runtime_overrides.insert_or_assign("rtx_hdr_peak_brightness", std::to_string(effective_peak));
      }
    }
#endif

    if (!no_active_sessions &&
        !config::adapter_config_overrides_compatible_with_active(requested_runtime_overrides)) {
      BOOST_LOG(warning) << "Rejecting shared resume with a capture adapter selection that differs from the active stream.";
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put(
        "root.<xmlattr>.status_message",
        "Another stream is active with a different capture adapter selection"
      );
      return;
    }

    bool runtime_overrides_reapplied = false;
    auto previous_runtime_overrides = config::runtime_config_overrides_snapshot();
    auto runtime_overrides_guard = util::fail_guard([&]() {
      if (!runtime_overrides_reapplied) {
        return;
      }
      config::set_runtime_config_overrides(std::move(previous_runtime_overrides));
      request_stream_audio.reset();
      if (!has_stream_session_activity()) {
        config::apply_config_now(std::ref(request_audio_hold));
      } else {
        config::mark_deferred_reload();
      }
    });

    if (no_active_sessions && !secondary_game_client) {
      config::set_runtime_config_overrides(requested_runtime_overrides);
      config::apply_config_now(std::ref(request_audio_hold));
      runtime_overrides_reapplied = true;
    }

    const bool is_input_only = config::input.enable_input_only_mode && current_appid == proc::input_only_app_id;
    const bool allow_display_changes = config::video.dd.config_revert_on_disconnect && !is_input_only;
    const bool allow_session_display_changes = allow_display_changes && !joining_existing_game_output;
    if (no_active_sessions && allow_session_display_changes && !exclusive_retained_catalog_owner) {
      config::set_runtime_output_name_override(std::nullopt);
    }
    if (no_active_sessions && args.find("localAudioPlayMode"s) != std::end(args)) {
      host_audio = util::from_view(get_arg(args, "localAudioPlayMode"));
    }
#ifdef _WIN32
    if (no_active_sessions) {
      stream::cancel_paused_display_cleanup();
    }
#endif
    // Prevent interleaving with hot-apply while we prep/resume a session
    auto _hot_apply_gate = config::acquire_apply_read_gate();
    request_stream_audio = config::stream_audio_for_session(requested_runtime_overrides);
    if (no_active_sessions) {
      config::record_active_adapter_config();
    }

    auto launch_session = make_launch_session_from_snapshot(host_audio, is_input_only, args, verified_client, &request_client_identity, request, true, dispatch::include_request_identity_log_fields(trace_id));
    launch_session->stream_audio = *request_stream_audio;
    launch_session->stream_audio_inherited = !requested_runtime_overrides.contains("stream_audio");
#ifndef _WIN32
    if (launch_session->requested_resolution_only) {
      tree.put("root.<xmlattr>.status_code", 503);
      tree.put("root.<xmlattr>.status_message", "Requested-resolution catalog requires the Windows bundled virtual display producer control 3.8 or later.");
      return;
    }
#endif
    request_audio_hold.attach(launch_session->audio_context_guard);
    if (!proc::proc.allow_client_commands || !verified_client->allow_client_commands) {
      launch_session->client_do_cmds.clear();
      launch_session->client_undo_cmds.clear();
    }

    // A resume request carries no appid or appuuid, so make_launch_session() cannot resolve the
    // app and leaves every per-app setting at its default. Seed them from the app that is still
    // running, before the display is prepared below. Without this the session silently falls
    // back to the global output setting on reconnect and ignores the app's display policy.
    if (launch_session->appid <= 0 && current_appid > 0) {
      try {
        if (auto app_ctx = proc::proc.resolve_app(current_appid)) {
          launch_session->appid = (int) util::from_view(app_ctx->id);
          launch_session->client_display_warning_requested = client_display_warning_requested(args, verified_client, app_ctx);
          launch_session->gen1_framegen_fix = app_ctx->gen1_framegen_fix;
          launch_session->gen2_framegen_fix = app_ctx->gen2_framegen_fix;
          launch_session->frame_generation_enabled = app_ctx->frame_generation_enabled;
          launch_session->lossless_scaling_framegen = app_ctx->lossless_scaling_framegen;
          launch_session->lossless_scaling_target_fps = app_ctx->lossless_scaling_target_fps;
          launch_session->lossless_scaling_rtss_limit = app_ctx->lossless_scaling_rtss_limit;
          launch_session->frame_generation_provider = app_ctx->frame_generation_provider;
          rtsp_stream::launch_session_t::app_metadata_t metadata;
          metadata.id = app_ctx->id;
          metadata.name = app_ctx->name;
          metadata.virtual_screen = app_ctx->virtual_screen || app_ctx->virtual_display;
          metadata.has_command = !app_ctx->cmd.empty();
          metadata.has_playnite = !app_ctx->playnite_id.empty();
          metadata.playnite_fullscreen = app_ctx->playnite_fullscreen;
          // launch_session->virtual_display is deliberately left alone: the launch path assigns
          // it from the app and then immediately overwrites it with the request's virtualDisplay
          // argument and the per-client setting, both of which are already resolved here.
          if (!launch_session->virtual_display_mode_override && app_ctx->virtual_display_mode_override) {
            launch_session->virtual_display_mode_override = app_ctx->virtual_display_mode_override;
          }
          if (!launch_session->virtual_display_layout_override && app_ctx->virtual_display_layout_override) {
            launch_session->virtual_display_layout_override = app_ctx->virtual_display_layout_override;
          }
          if (!launch_session->dd_config_option_override) {
            launch_session->dd_config_option_override = app_ctx->dd_config_option_override;
            if (!launch_session->dd_config_option_override) {
              launch_session->dd_config_option_override = proc::display_policy::preparation_override(app_ctx->config_overrides);
            }
          }
          if (!launch_session->output_name_override && app_ctx->output_name_override) {
            launch_session->output_name_override = *app_ctx->output_name_override;
          }
          launch_session->app_metadata = std::move(metadata);
          proc::display_policy::apply_builtin_virtual_display(*launch_session, app_ctx->uuid, config::video);
          if (dispatch::include_request_identity_log_fields(trace_id)) {
            BOOST_LOG(debug) << "Resume request carried no app id; applying settings from running app ["sv
                             << app_ctx->name << "] (id " << app_ctx->id << ")."sv;
          } else {
            BOOST_LOG(debug) << "NVHTTP Resume trace #" << trace_id << " applied settings from the running app.";
          }
        }
      } catch (...) {
      }
    }
    // A synthetic Resume tile carries its own id, so the seeding above is
    // skipped. The built-in Virtual Display must still request its own screen,
    // or the fallback warning below reports a screen it never asked for.
    if (current_appid > 0) {
      if (const auto running_app = proc::proc.resolve_app(current_appid)) {
        proc::display_policy::apply_builtin_virtual_display(*launch_session, running_app->uuid, config::video);
      }
    }

    // Resume may have populated the app policy after initial session construction.
    finalize_display_preparation(*launch_session, verified_client);

#ifdef _WIN32
    VDISPLAY::policy::retained_resume_recovery_rearm_t retained_resume_recovery_rearm;
    const bool retained_resume_owner_eligible =
      VDISPLAY::policy::should_rearm_retained_game_output_recovery(
        no_active_sessions,
        !is_input_only,
        secondary_game_client,
        active_game.has_active_app,
        active_game.normal_vdd_identity_token,
        active_game.client_uuid
      );
    if (!exclusive_retained_catalog_owner && retained_resume_owner_eligible &&
        retained_game_output &&
        VDISPLAY::policy::should_rearm_retained_game_output_recovery(
          no_active_sessions,
          retained_game_output_ready,
          secondary_game_client,
          active_game.has_active_app,
          active_game.normal_vdd_identity_token,
          active_game.client_uuid
        )) {
      const auto retained_virtual_display_uuid =
        VDISPLAY::virtualDisplayUuidFromStableId(active_game.client_uuid);
      GUID retained_virtual_display_guid {};
      std::memcpy(
        &retained_virtual_display_guid,
        retained_virtual_display_uuid.b8,
        sizeof(retained_virtual_display_guid)
      );
      const auto resolved_retained_device =
        VDISPLAY::resolveActiveVirtualDisplayDeviceIdForStableId(
          active_game.client_uuid,
          *retained_game_output,
          launch_session->client_name,
          false
        );
      if (resolved_retained_device &&
          boost::iequals(*resolved_retained_device, *retained_game_output) &&
          VDISPLAY::configuredRenderAdapterMatchesVirtualDisplay(
            retained_virtual_display_guid,
            "retained RTSP game output recovery rearm"
          )) {
        stage_retained_rtsp_virtual_display_recovery(
          &retained_resume_recovery_rearm,
          VDISPLAY::policy::retained_resume_reuse_path_e::capture_ready_output,
          *launch_session,
          active_game.client_uuid,
          retained_virtual_display_guid,
          *retained_game_output,
          dispatch::include_request_identity_log_fields(trace_id)
        );
      } else {
        BOOST_LOG(warning) << "Retained game output is capture-ready but does not resolve to the running app's normal virtual-display identity; recovery will remain idle.";
      }
    }
#endif

    if (joining_existing_game_output) {
      // A secondary game transport attaches to the display already owned by
      // the running app. Its per-client virtual-display preferences must not
      // create, reclaim, or retarget a display while another transport owns
      // the active capture source.
      launch_session->virtual_display = false;
      launch_session->client_requests_virtual_display = false;
      launch_session->client_virtual_display_override.reset();
      launch_session->virtual_display_mode_override = config::video_t::virtual_display_mode_e::disabled;
      launch_session->virtual_display_layout_override.reset();
      launch_session->dd_config_option_override.reset();
      launch_session->virtual_display_preparation_override = false;
      launch_session->display_preparation_client_virtual_override.reset();
      launch_session->output_name_override.reset();
      launch_session->virtual_display_guid_bytes.fill(0);
      launch_session->virtual_display_device_id.clear();
      BOOST_LOG(info) << "Joining the running game's active capture output without preparing a per-client display.";
    }

#ifdef _WIN32
    stream_display_startup_t display_startup {
      .deadline = std::chrono::steady_clock::now() + display_helper_integration::kStreamStartApplyVerificationTimeout,
    };
    const auto &display_startup_deadline = display_startup.deadline;
    const auto display_startup_cancelled = [&display_startup_deadline] {
      const auto shutdown_event = mail::man ? mail::man->event<bool>(mail::shutdown) : nullptr;
      return (shutdown_event && shutdown_event->peek()) ||
             std::chrono::steady_clock::now() >= display_startup_deadline;
    };
    const auto disarm_startup_restore = make_stream_start_restore_disarm(
      display_startup_cancelled,
      display_startup_deadline
    );
    if (allow_session_display_changes) {
      // The admission path also uses this attempt for on-demand recreation.
      request_audio_hold.before(disarm_startup_restore);
    }
#endif
    launch_session->secondary_game_client = secondary_game_client;
#ifdef __linux__
    // The application retains its normal display lease while paused. A new
    // TLS client resuming it must not create a second normal-game identity.
    const auto display_owner = proc::proc.active_session_guard();
    launch_session->normal_vdd_owner_uuid = platf::linux_private_display::resume_policy::reservation_owner(
      launch_session->client_uuid, display_owner.client_uuid, display_owner.normal_vdd_identity_token
    );
#endif
    std::string virtual_display_fallback_message;
#ifdef __linux__
    config::runtime_output_override_lease_t pending_output_lease {};
    auto output_override_guard = util::fail_guard([&] {
      (void) config::clear_runtime_output_name_override_if_lease(pending_output_lease);
    });
#else
    std::optional<std::string> pending_output_override;
    auto output_override_guard = util::fail_guard([&]() {
      if (pending_output_override) {
        config::set_runtime_output_name_override(std::nullopt);
      }
    });
#endif
#ifdef __APPLE__
    // A resume that fails before its stream starts removes the display it brought up.
    auto launch_display_guard = util::fail_guard([]() {
      platf::macos_virtual_display::end_launch_hold();
    });
#endif

#ifdef _WIN32
    std::optional<video::encoder_probe_adapter_hint_lease_t> pending_adapter_hint;
    auto pending_adapter_hint_guard = util::fail_guard([&] {
      if (pending_adapter_hint) {
        (void) video::clear_pending_virtual_display_adapter_hint(*pending_adapter_hint);
      }
    });
    auto virtual_display_teardown_guard = util::fail_guard([&]() {
      stream::session::cleanup_reservation_t cleanup_reservation;
      if (has_stream_session_activity()) {
        return;
      }

      if (!launch_session->virtual_display_catalog_error.empty() ||
          (!launch_session->virtual_display && !display_startup.created_virtual_display)) {
        return;
      }

      BOOST_LOG(info) << "Resume aborted before session start; removing virtual displays.";
      (void) platf::virtual_display_cleanup::run(
        "resume_aborted",
        config::video.dd.config_revert_on_disconnect
      );
    });
    auto normal_vdd_identity_guard = util::fail_guard([&] {
      if (launch_session->normal_vdd_identity_newly_reserved) {
        remote_display_topology::instance().rollback_normal_game_identity(
          launch_session->client_uuid,
          launch_session->normal_vdd_identity_token
        );
      }
    });
    if (joining_existing_game_output && (launch_session->requested_resolution_only ||
        !VDISPLAY::allowsSharedCatalogCapture())) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 409);
      tree.put("root.<xmlattr>.status_message", "Requested-resolution catalog is private, or the existing capture catalog could not be verified; this client cannot share it.");
      return;
    }
    if (joining_existing_game_output && !secondary_game_client && !is_input_only && retained_game_device_id &&
        (retained_resume_recovery_rearm.pending() ||
         VDISPLAY::is_any_managed_virtual_display_output(*retained_game_device_id) == true)) {
      // An idle owner can reuse a retained display without an APPLY. Enumeration
      // alone cannot establish that its capture backend can produce video.
      launch_session->virtual_display = true;
      launch_session->virtual_display_device_id = *retained_game_device_id;
      resolve_physical_startup_fallback(display_startup, *launch_session);
    } else if (!joining_existing_game_output) {
      prepare_virtual_display_for_session(
        launch_session,
        request_audio_hold,
        no_active_sessions,
        allow_session_display_changes,
        is_input_only,
        pending_output_override,
        pending_adapter_hint,
        retained_resume_owner_eligible ? &retained_resume_recovery_rearm : nullptr,
        disarm_startup_restore,
        display_startup_cancelled,
        display_startup_deadline,
        retained_resume_owner_eligible,
        dispatch::include_request_identity_log_fields(trace_id),
        false,
        true,
        &display_startup
      );
    }
    if (!joining_existing_game_output && !launch_session->normal_vdd_capacity_rejected && launch_session->virtual_display_catalog_error.empty()) {
      if (const auto app = proc::proc.resolve_app(current_appid)) {
        // The stream can still start on the existing display, so never refuse
        // it here. Log why and warn the client once the stream is admitted.
        const auto fallback = proc::display_policy::builtin_virtual_display_fallback(
          app->uuid, launch_session->virtual_display && !launch_session->virtual_display_failed, config::video);
        if (!fallback.empty()) {
          BOOST_LOG(warning) << fallback;
          virtual_display_fallback_message = fallback;
        }
      }
    }
    if (!launch_session->virtual_display_catalog_error.empty()) {
      BOOST_LOG(error) << launch_session->virtual_display_catalog_error;
      tree.put("root.<xmlattr>.status_code", 503);
      tree.put("root.<xmlattr>.status_message", launch_session->virtual_display_catalog_error);
      tree.put("root.resume", 0);
      return;
    }
    if (launch_session->normal_vdd_capacity_rejected) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 409);
      tree.put("root.<xmlattr>.status_message", "Virtual display client limit reached");
      return;
    }
#elif defined(__linux__)
    platf::linux_display::prepared_display_t prepared;
    if (!joining_existing_game_output) {
      prepared = platf::linux_display::backend().prepare_session(
        *launch_session, no_active_sessions, allow_session_display_changes
      );
      if (!prepared.error.empty()) {
        tree.put("root.resume", 0);
        tree.put("root.<xmlattr>.status_code", 503);
        tree.put("root.<xmlattr>.status_message", prepared.error);
        return;
      }
    }
    auto virtual_display_teardown_guard = util::fail_guard([&]() {
      stream::session::cleanup_reservation_t cleanup_reservation;
      if (!has_stream_session_activity() && launch_session->virtual_display) {
        if (prepared.reused_private_capture || remote_display_topology::instance().generic_virtual_display_cleanup_allowed()) {
          BOOST_LOG(info) << "Resume aborted before session start; applying Linux private display cleanup policy.";
          prepared.rollback(true);
        } else {
          BOOST_LOG(info) << "Resume aborted while another managed display identity remains; preserving its composed topology.";
        }
      }
    });
    auto normal_vdd_identity_guard = util::fail_guard([&] {
      rollback_linux_normal_display_identity(launch_session, prepared.reused_private_capture);
    });
    const auto normal_identity = reserve_linux_normal_display_identity(launch_session, prepared.reused_private_capture);
    if (normal_identity == linux_normal_identity_result_e::capacity_rejected ||
        normal_identity == linux_normal_identity_result_e::topology_failed) {
      const bool capacity_rejected = normal_identity == linux_normal_identity_result_e::capacity_rejected;
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", capacity_rejected ? 409 : 503);
      tree.put("root.<xmlattr>.status_message", capacity_rejected ?
        "Virtual display client limit reached" :
        "Failed to compose the Linux private streaming displays");
      return;
    }
    if (!prepared.output_name.empty()) {
      pending_output_lease = config::set_runtime_output_name_override_with_lease(prepared.output_name, launch_session->exclusive_private_capture);
    } else if (no_active_sessions && !joining_existing_game_output && !is_input_only) {
      pending_output_lease = config::replace_retained_private_capture(launch_session->output_name_override);
    }
#endif

    if (no_active_sessions) {
      // We want to prepare display only if there are no active sessions at
      // the moment. This should be done before probing encoders as it could
      // change the active displays.
      const bool should_apply_display_request =
#ifdef __linux__
        platf::linux_private_display::resume_policy::requires_session_apply(
          launch_session->virtual_display,
          allow_session_display_changes,
          launch_session->normal_vdd_identity_newly_reserved,
          launch_session->virtual_display_recreated_on_demand || launch_session->virtual_display_needs_resume_apply
        );
#else
        allow_session_display_changes ||
        launch_session->virtual_display_recreated_on_demand ||
        launch_session->virtual_display_needs_resume_apply;
#endif
      if (should_apply_display_request) {
        if (dispatch::include_request_identity_log_fields(trace_id)) {
          BOOST_LOG(debug) << "Display helper: applying session display request on "
                           << (allow_session_display_changes ? "normal start/resume" :
                                                         (launch_session->virtual_display_recreated_on_demand ?
                                                            "resume virtual-display recreation" :
                                                            "resume virtual-display refresh"))
                           << " for client '" << launch_session->client_name << "'.";
        } else {
          BOOST_LOG(debug) << "NVHTTP Resume trace #" << trace_id << " applying session display request.";
        }
        revert_display_configuration = allow_session_display_changes || launch_session->virtual_display_failed;

#ifdef _WIN32
        disarm_startup_restore();
        auto request = display_helper_integration::helpers::build_request_from_session(
          config::video,
          *launch_session,
          dispatch::include_request_identity_log_fields(trace_id)
        );
        if (!request) {
          BOOST_LOG(warning) << "Display helper: no display configuration request; using the existing display.";
        }

        if (request) {
          launch_session->display_config_preapply_attempted = true;
          // Display setup is best effort; a locked desktop must remain reachable.
          const bool applied = display_helper_integration::apply(
            *request,
            nullptr,
            display_startup_cancelled,
            display_helper_integration::ApplyRetryPolicy::StreamStart,
            display_startup_deadline);
          if (!applied) {
            BOOST_LOG(warning) << "Display helper: display setup did not complete; continuing stream resume with the existing display.";
          }
        }

        // Apply a per-client HDR profile to physical displays (virtual displays are handled at creation time).
        const auto physical_hdr_profile_policy = display_helper_integration::request_policy::evaluate({
          .virtual_display = launch_session->virtual_display,
          .virtual_display_failed = launch_session->virtual_display_failed,
          .hdr_profile_selected = launch_session->hdr_profile && !launch_session->hdr_profile->empty(),
        });
        if (physical_hdr_profile_policy.apply_hdr_profile_to_physical) {
          const auto active_output = config::get_active_output_name();
          VDISPLAY::applyHdrProfileToOutput(
            launch_session->client_name.c_str(),
            launch_session->hdr_profile ? launch_session->hdr_profile->c_str() : nullptr,
            active_output.empty() ? nullptr : active_output.c_str()
          );
        }
#else
      display_helper_integration::DisplayApplyBuilder noop_builder;
      noop_builder.set_session(*launch_session);
      if (!display_helper_integration::apply(noop_builder.build())) {
        BOOST_LOG(warning) << "Display helper: failed to apply display configuration; continuing with existing display.";
      }
#endif
      }

      else {
#ifdef _WIN32
        BOOST_LOG(debug) << "Display helper: skipping resume apply; only deferrals are allowed.";
#else
        display_helper_integration::DisplayApplyBuilder noop_builder;
        noop_builder.set_session(*launch_session);
        if (!display_helper_integration::apply(noop_builder.build())) {
          if (launch_session->virtual_display) {
            const std::string status_message = "Failed to activate the Linux private streaming display.";
            BOOST_LOG(error) << status_message;
            tree.put("root.resume", 0);
            tree.put("root.<xmlattr>.status_code", 503);
            tree.put("root.<xmlattr>.status_message", status_message);
            return;
          }
          BOOST_LOG(warning) << "Display helper: failed to apply display configuration; continuing with existing display.";
        }
#endif
      }
#ifdef __APPLE__
      // Bring the client's virtual display up before the encoder probe.
      if (launch_session->role != remote_session::role_e::input) {
        platf::macos_virtual_display::hold_for_launch(requested_display_config(*launch_session));
      }
#endif

      // Probe encoders again before streaming to ensure our chosen
      // encoder matches the active GPU (which could have changed
      // due to hotplugging, driver crash, primary monitor change,
      // or any number of other factors).
#ifdef _WIN32
      display_startup.validate_encoder(display_startup.physical_output ? std::optional {display_startup.deadline} : std::nullopt);
      const auto &encoder_probe_failed = display_startup.encoder_probe_failed;
#else
      bool encoder_probe_failed = video::probe_encoders();
#endif

#ifdef __linux__
      if (const auto capture_error = platf::linux_private_display::capture_start_error(*launch_session)) {
        BOOST_LOG(error) << *capture_error;
        tree.put("root.<xmlattr>.status_code", 503);
        tree.put("root.<xmlattr>.status_message", *capture_error);
        tree.put("root.resume", 0);
        return;
      }
#endif
#ifdef _WIN32
      if (!launch_session->input_only && !recover_failed_capture_for_session(launch_session, request_audio_hold, pending_output_override, pending_adapter_hint, !joining_existing_game_output || launch_session->virtual_display, dispatch::include_request_identity_log_fields(trace_id), revert_display_configuration, &retained_resume_recovery_rearm, true, &display_startup)) {
        tree.put("root.resume", 0);
        tree.put("root.<xmlattr>.status_code", launch_session->normal_vdd_capacity_rejected ? 409 : 503);
        tree.put("root.<xmlattr>.status_message", launch_session->normal_vdd_capacity_rejected ?
          "Virtual display client limit reached" : encoder_probe_failed ?
          "Failed to initialize a video encoder on the selected adapter." :
          "The requested display is unavailable for capture. Try again.");
        return;
      }
#endif
      if (encoder_probe_failed && !launch_session->input_only) {
        const std::string status_message = "Failed to initialize a video encoder on the selected adapter.";
        tree.put("root.resume", 0);
        tree.put("root.<xmlattr>.status_code", 503);
        tree.put("root.<xmlattr>.status_message", status_message);

        return;
      }
    }

    auto encryption_mode = net::encryption_mode_for_address(request->remote_endpoint().address());
    if (!launch_session->rtsp_cipher && encryption_mode == config::ENCRYPTION_MODE_MANDATORY) {
      BOOST_LOG(error) << "Rejecting client that cannot comply with mandatory encryption requirement"sv;

      tree.put("root.<xmlattr>.status_code", 403);
      tree.put("root.<xmlattr>.status_message", "Encryption is mandatory for this host but unsupported by the client");
      tree.put("root.gamesession", 0);

      return;
    }

    tree.put("root.<xmlattr>.status_code", 200);
    tree.put(
      "root.sessionUrl0",
      std::format(
        "{}{}:{}",
        launch_session->rtsp_url_scheme,
        net::addr_to_url_escaped_string(request->local_endpoint().address()),
        static_cast<int>(net::map_port(rtsp_stream::RTSP_SETUP_PORT))
      )
    );
    tree.put(std::string {"root."} + std::string {remote_session::stream_start_response_key(launched_from_applist)}, 1);
#ifdef _WIN32
    tree.put("root.VirtualDisplayDriverReady", proc::vDisplayDriverStatus.load(std::memory_order_acquire) == VDISPLAY::DRIVER_STATUS::OK);
#elif defined(__linux__)
    tree.put("root.VirtualDisplayDriverReady", platf::linux_display::backend().capabilities().independent_outputs_ready);
#else
    tree.put("root.VirtualDisplayDriverReady", false);
#endif

    stream::session::arm_shared_runtime_cleanup(
      launch_session->virtual_display_guid_bytes
    );
    if (!paired_client_uuid_enabled(launch_session->client_uuid, verified_client->perm)) {
      tree.put("root.resume", 0);
      tree.put("root.gamesession", 0);
      tree.put("root.<xmlattr>.status_code", 403);
      tree.put("root.<xmlattr>.status_message", "Paired client authorization was revoked before stream admission");
      return;
    }
#ifdef _WIN32
    const bool retained_recovery_pending = retained_resume_recovery_rearm.pending();
#endif
    const bool session_admitted = rtsp_stream::launch_session_raise(launch_session);
    if (!session_admitted) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 409);
      tree.put("root.<xmlattr>.status_message", "RTSP pending session admission was rejected");
      return;
    }
    if (runtime_overrides_reapplied && running_app) {
      proc::proc.retain_app_stream_audio_override(current_appid, *running_app);
    }
#ifdef _WIN32
    if (retained_recovery_pending) {
      // The handler owns stream_lifecycle_mutex() from before the old capture
      // finishes through pending RTSP publication and this recovery handoff.
      // An idle finalizer therefore cannot cancel the replacement worker in
      // between admission and publication.
      const bool rearmed = retained_resume_recovery_rearm.admit_and_commit([&] {
        // A capture-ready owner can join without preparation or APPLY while
        // the paused game's REVERT is still in grace. Drain it before the
        // monitor can mistake a restore for loss of the retained display.
        if (allow_display_changes &&
            retained_resume_recovery_rearm.path() == VDISPLAY::policy::retained_resume_reuse_path_e::capture_ready_output) {
          request_audio_hold.before(disarm_startup_restore);
        }
        return !display_helper_integration::restore_in_progress(display_startup_cancelled, display_startup_deadline);
      });
      if (rearmed) {
        BOOST_LOG(info) << "Rearmed retained normal virtual-display recovery after RTSP Resume admission.";
      } else {
        BOOST_LOG(warning) << "Skipping retained virtual-display recovery because helper quiescence was not confirmed.";
      }
    }
#endif
#if defined(_WIN32) || defined(__linux__)
    virtual_display_teardown_guard.disable();
#endif
#if defined(_WIN32) || defined(__linux__)
    normal_vdd_identity_guard.disable();
#endif
#ifdef __APPLE__
    launch_display_guard.disable();
#endif
    output_override_guard.disable();
    runtime_overrides_guard.disable();
    revert_display_configuration = false;
    add_client_display_warning(tree, *launch_session, joining_existing_game_output || is_input_only);
    if (launch_session->physical_fallback_output) {
      virtual_display_fallback_message = "The virtual display was unavailable for capture. Streaming the physical display instead.";
    }
    if (!virtual_display_fallback_message.empty()) {
      add_client_warning(tree, proc::display_policy::virtual_display_unavailable_warning, virtual_display_fallback_message);
    }

#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
    system_tray::update_tray_client_connected(verified_client->name);
#endif
  }

  void cancel(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

#ifdef _WIN32
    // Reserve cleanup before sampling process/session state and retain it
    // through session teardown, app termination, and final display cleanup.
    stream::session::cleanup_reservation_t cleanup_reservation;
#endif

    pt::ptree tree;
    auto g = util::fail_guard([&]() {
      std::ostringstream data;

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

    auto verified_client = get_verified_cert(request);
    const auto request_client_identity = resolve_client_identity(request, verified_client);
    if (!verified_client || request_client_identity.uuid.empty()) {
      tree.put("root.cancel", 0);
      tree.put("root.<xmlattr>.status_code", 403);
      tree.put("root.<xmlattr>.status_message", "A paired TLS client identity is required");
      return;
    }
    if (!has_client_perm(verified_client, PERM::launch)) {
      log_permission_denied("CancelApp"sv, "Launch applications"sv, verified_client);

      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 403);
      tree.put("root.<xmlattr>.status_message", permission_denied_status_message(verified_client, "Launch applications"sv));

      return;
    }

    host_stream_control::activity_guard_t activity;
    if (!activity) {
      tree.put("root.cancel", 0);
      tree.put("root.<xmlattr>.status_code", 503);
      tree.put("root.<xmlattr>.status_message", "Host end-stream cleanup is in progress. Retry after it completes.");
      return;
    }

    const bool has_running_app = !proc::proc.tracked_app_exiting() &&
                                 proc::proc.running() > 0 &&
                                 !proc::proc.tracked_app_exiting();
    if (!has_running_app) {
      // Acknowledge the client's final cancel during or after natural exit.
      // Other clients can still own transports during the app's cleanup.
      tree.put("root.cancel", 1);
      tree.put("root.<xmlattr>.status_code", 200);
      return;
    }
    const auto active_session = proc::proc.active_session_guard();
    const remote_session::caller_t caller {.uuid = request_client_identity.uuid, .paired = true, .may_terminate = true};
    const remote_session::game_t game {
      .running = has_running_app,
      .owner_uuid = active_session.client_uuid,
      .generation = active_session_generation(active_session),
    };
    const bool remote_sessions_active = remote_role_gate_snapshot_for_client(request_client_identity.uuid).active;
    if (!remote_session::allows_normal_game_cancel(caller, game, remote_sessions_active)) {
      tree.put("root.cancel", 0);
      tree.put("root.<xmlattr>.status_code", 403);
      tree.put(
        "root.<xmlattr>.status_message",
        remote_sessions_active ?
          "Only the configured running-game owner may cancel this game while Remote Input or Remote Monitor is active" :
          "No running app is available to cancel"
      );
      return;
    }
    remote_session::clear_app_replacement_confirmation(request_client_identity.uuid);

    tree.put("root.cancel", 1);
    tree.put("root.<xmlattr>.status_code", 200);

#ifdef _WIN32
    const bool preserve_deferred_launch =
      has_running_app &&
      proc::proc.is_launch_deferred() &&
      rtsp_stream::session_count_no_cleanup() == 0;
    if (preserve_deferred_launch) {
      BOOST_LOG(info) << "Cancel requested while app launch is deferred; preserving deferred app and virtual display state.";
    }
#else
    constexpr bool preserve_deferred_launch = false;
#endif
    if (remote_sessions_active && !preserve_deferred_launch) {
      // Quitting the game leaves Remote Monitor and Remote Input sessions attached, as the
      // Terminate control does.
      (void) rtsp_stream::disconnect_game_sessions(false);
      stream::session::release_terminated_game_displays();
      if (has_running_app) {
        proc::proc.terminate();
      }
    } else {
      rtsp_stream::terminate_sessions(preserve_deferred_launch);

      if (has_running_app && !preserve_deferred_launch) {
        proc::proc.terminate();
      }
    }
    // The config needs to be reverted regardless of whether "proc::proc.terminate()" was called or not.

#if defined(_WIN32) || defined(__linux__)

    // RTSP session termination above is synchronous, so by the time we reach
    // this point the old session threads have already completed their joins.
    cleanup_virtual_display_if_idle();

#endif
  }

  void appasset(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    auto fg = util::fail_guard([&]() {
      response->write(SimpleWeb::StatusCode::server_error_internal_server_error);
      response->close_connection_after_response = true;
    });

    auto verified_client = get_verified_cert(request);

    if (!has_client_perm(verified_client, PERM::_all_actions)) {
      log_permission_denied("Get AppAsset"sv, "List applications"sv, verified_client);

      fg.disable();
      response->write(SimpleWeb::StatusCode::client_error_unauthorized);
      response->close_connection_after_response = true;
      return;
    }

    auto args = request->parse_query_string();
    const auto appid = get_arg(args, "appid", "0");
    const auto appuuid = get_arg(args, "appuuid", "");
    const auto current_appid = proc::proc.running();
    const auto synthetic_control = remote_session::identify(util::from_view(appid), appuuid, current_appid, remote_configured_catalogue(proc::proc.get_apps()));
    auto app_ctx = synthetic_control == remote_session::control_e::none ?
      proc::proc.resolve_app(appid, appuuid) : std::nullopt;
    std::string app_image;
    if (app_ctx) {
      app_image = proc::validate_app_image_path(app_ctx->image_path);
    } else if (synthetic_control == remote_session::control_e::running_game) {
      if (const auto running_app = proc::proc.resolve_app(current_appid)) {
        app_image = proc::validate_app_image_path(running_app->image_path);
      }
    } else if (const auto artwork = remote_session::synthetic_artwork_filename(synthetic_control)) {
      app_image = (fs::path {SUNSHINE_ASSETS_DIR} / "remote-session" / std::string {*artwork}).string();
    } else {
      app_image = proc::proc.get_app_image((int) util::from_view(appid));
    }

    fg.disable();

    auto image = proc::read_validated_app_image(app_image);
    if (!image) image = proc::read_validated_app_image(DEFAULT_APP_IMAGE_PATH);
    SimpleWeb::CaseInsensitiveMultimap headers;
    headers.emplace("Content-Type", "image/png");
    response->write(SimpleWeb::StatusCode::success_ok, image.value_or(std::string {}), headers);
    response->close_connection_after_response = true;
  }

  bool clipboard_has_permission(const verified_client_t &client, PERM permission) {
    return has_client_perm(client, PERM::_allow_view) && has_client_perm(client, permission);
  }

#ifdef _WIN32
  using clipboard_sessions_t = std::vector<std::weak_ptr<stream::session_t>>;
#else
  bool clipboard_has_stream(const verified_client_t &client) {
    const auto connected_uuids = rtsp_stream::get_all_session_uuids();
    return std::find(connected_uuids.begin(), connected_uuids.end(), client->uuid) != connected_uuids.end();
  }
#endif

#ifdef _WIN32
  template<class Read>
#endif
  void getClipboard(resp_https_t response, req_https_t request
#ifdef _WIN32
                    , Read read
#endif
  ) {
    print_req<SunshineHTTPS>(request);

    auto verified_client = get_verified_cert(request);

    if (!clipboard_has_permission(verified_client, PERM::clipboard_read)) {
      log_permission_denied("Read Clipboard"sv, "Read clipboard"sv, verified_client);

      response->write(SimpleWeb::StatusCode::client_error_unauthorized);
      response->close_connection_after_response = true;
      return;
    }

    auto args = request->parse_query_string();
    auto clipboard_type = get_arg(args, "type");
    if (clipboard_type != "text"sv) {
      BOOST_LOG(debug) << "Clipboard type [" << clipboard_type << "] is not supported!";

      response->write(SimpleWeb::StatusCode::client_error_bad_request);
      response->close_connection_after_response = true;
      return;
    }

#ifdef _WIN32
    auto sessions = rtsp_stream::get_running_session_refs(verified_client->uuid);
    if (sessions.empty()) {
#else
    if (!clipboard_has_stream(verified_client)) {
#endif
      BOOST_LOG(debug) << "Client [" << verified_client->name << "] trying to get clipboard is not connected to a stream";

      response->write(SimpleWeb::StatusCode::client_error_forbidden);
      response->close_connection_after_response = true;
      return;
    }

#ifdef _WIN32
    read(std::move(response), std::move(request), std::move(sessions));
#else
    response->write(platf::get_clipboard());
#endif
  }

  void write_clipboard_text(const resp_https_t &response, const req_https_t &request) {
    if (!platf::set_clipboard(request->content.string())) {
      BOOST_LOG(debug) << "Setting clipboard failed!";

      response->write(SimpleWeb::StatusCode::server_error_internal_server_error);
      response->close_connection_after_response = true;
    }

    response->write();
  }

#ifdef _WIN32
  template<class Dispatch>
#endif
  void setClipboard(resp_https_t response, req_https_t request
#ifdef _WIN32
                    , Dispatch dispatch
#endif
  ) {
    print_req<SunshineHTTPS>(request);

    auto verified_client = get_verified_cert(request);

    if (!clipboard_has_permission(verified_client, PERM::clipboard_set)) {
      log_permission_denied("Write Clipboard"sv, "Set clipboard"sv, verified_client);

      response->write(SimpleWeb::StatusCode::client_error_unauthorized);
      response->close_connection_after_response = true;
      return;
    }

    auto args = request->parse_query_string();
    auto clipboard_type = get_arg(args, "type");
    if (clipboard_type != "text"sv) {
      BOOST_LOG(debug) << "Clipboard type [" << clipboard_type << "] is not supported!";

      response->write(SimpleWeb::StatusCode::client_error_bad_request);
      response->close_connection_after_response = true;
      return;
    }

#ifdef _WIN32
    auto sessions = rtsp_stream::get_running_session_refs(verified_client->uuid);
    if (sessions.empty()) {
#else
    if (!clipboard_has_stream(verified_client)) {
#endif
      BOOST_LOG(debug) << "Client [" << verified_client->name << "] trying to set clipboard is not connected to a stream";

      response->write(SimpleWeb::StatusCode::client_error_forbidden);
      response->close_connection_after_response = true;
      return;
    }

#ifdef _WIN32
    dispatch(std::move(response), std::move(request), std::move(sessions));
#else
    write_clipboard_text(response, request);
#endif
  }

#ifdef _WIN32
  // Requests and responses belong to the HTTPS thread until it has joined.
  class clipboard_routes_t {
    using timer_t = SimpleWeb::asio::steady_timer;
    using clock_t = timer_t::clock_type;
    using status_t = SimpleWeb::StatusCode;
    static constexpr auto request_timeout = std::chrono::milliseconds {250};
    static constexpr auto clipboard_release_timeout = std::chrono::seconds {30};
    static constexpr std::size_t max_deferred_requests = 16;
    static constexpr std::size_t max_pending_bytes = 1024 * 1024;

    struct pending_t {
      resp_https_t response;
      req_https_t request;
      PERM permission;
      clipboard_sessions_t sessions;
      clock_t::time_point deadline;
      std::optional<std::string> first_warning;
    };

    struct recovery_t {
      std::mutex clipboard_access;
      std::mutex completion_mutex;
      std::function<void(platf::clipboard_retry_result_t)> publish;
      std::string first_warning;
      std::optional<clock_t::time_point> deferred_retry_deadline;
    };

  public:
    void access(SimpleWeb::io_context &io, resp_https_t response, req_https_t request, PERM permission, clipboard_sessions_t sessions) {
      const auto now = clock_t::now();
      pending_t pending {std::move(response), std::move(request), permission, std::move(sessions), now + request_timeout, {}};
      // A paste may still be inspecting pipelined TLS input after recovery ends.
      std::unique_lock<std::mutex> lock;
      if (recovery_) {
        lock = std::unique_lock {recovery_->clipboard_access, std::try_to_lock};
      }
      if (deferred_.empty() && (!recovery_ || lock)) {
        execute(io, pending);
        return;
      }

      const auto bytes = pending.request->content.size();
      // A single paste can use the HTTPS server's request size limit.
      const bool solitary_write = permission == PERM::clipboard_set && pending_bytes_ == 0;
      if (deferred_.size() >= max_deferred_requests || (!solitary_write && exceeds_pending_bytes(bytes))) {
        reject(pending.response, status_t::server_error_service_unavailable);
        return;
      }
      pending.deadline = now + clipboard_release_timeout;
      deferred_.push_back(std::move(pending));
      pending_bytes_ += bytes;
      schedule_expiry(io, recovery_ ? recovery_->deferred_retry_deadline : std::nullopt);
    }

    // The I/O thread has joined and the server still owns its context.
    void stop() {
      if (auto recovery = std::exchange(recovery_, {})) {
        std::lock_guard lock {recovery->completion_mutex};
        recovery->publish = {};
      }
      timer_.reset();
      retry_request_.reset();
      deferred_.clear();
    }

  private:
    static status_t eligibility(const req_https_t &request, PERM permission, const clipboard_sessions_t &sessions) {
      const auto client = get_verified_cert(request);
      if (!clipboard_has_permission(client, permission)) {
        return status_t::client_error_unauthorized;
      }
      for (const auto &active : rtsp_stream::get_running_session_refs(client->uuid)) {
        if (std::any_of(sessions.begin(), sessions.end(), [&](const auto &admitted) {
              return !admitted.owner_before(active) && !active.owner_before(admitted);
            })) {
          return status_t::success_ok;
        }
      }
      return status_t::client_error_forbidden;
    }

    static void reject(const resp_https_t &response, status_t status) {
      response->write(status);
      response->close_connection_after_response = true;
    }

    bool exceeds_pending_bytes(std::size_t bytes) const {
      return bytes != 0 && (pending_bytes_ > max_pending_bytes || bytes > max_pending_bytes - pending_bytes_);
    }

    static platf::clipboard_retry_result_t read_on_worker(std::mutex &clipboard_access, const std::function<bool()> &can_retry) {
      platf::clipboard_read_t read;
      {
        std::lock_guard lock {clipboard_access};
        if (!can_retry()) {
          return {};
        }
        read = platf::begin_clipboard_read(/*known_system_user=*/true);
      }
      if (auto *retry = std::get_if<platf::clipboard_retry_t>(&read)) {
        return retry->run(clipboard_access, can_retry);
      }
      return std::get<platf::clipboard_retry_result_t>(std::move(read));
    }

    bool execute(SimpleWeb::io_context &io, pending_t &pending, bool defer_retry = false) {
      if (pending.permission == PERM::clipboard_set) {
        if (SunshineHTTPSServer::request_content_expired(*pending.request)) {
          reject(pending.response, status_t::client_error_request_timeout);
        } else {
          write_clipboard_text(pending.response, pending.request);
        }
        return true;
      }
      const auto deadline = std::min(pending.deadline, clock_t::now() + request_timeout);
      platf::clipboard_retry_t retry;
      if (pending.first_warning) {
        // The first read already missed. A fresh attempt can wait for the owner to render.
        retry = {std::move(*pending.first_warning), read_on_worker};
      } else {
        auto read = platf::begin_clipboard_read();
        if (auto *result = std::get_if<platf::clipboard_retry_result_t>(&read)) {
          pending.response->write(platf::finish_clipboard_retry(std::move(*result)));
          return true;
        }
        retry = std::get<platf::clipboard_retry_t>(std::move(read));
      }
      if (recovery_ && defer_retry) {
        pending.first_warning = std::move(retry.first_warning);
        return false;
      }
      if (recovery_ || clock_t::now() >= deadline || exceeds_pending_bytes(pending.request->content.size())) {
        pending.response->write(platf::finish_clipboard_retry({{}, std::move(retry.first_warning)}));
        return true;
      }
      pending.deadline = deadline;
      start_retry(io, std::move(pending), std::move(retry));
      return true;
    }

    pending_t pop_deferred() {
      auto pending = std::move(deferred_.front());
      deferred_.pop_front();
      pending_bytes_ -= pending.request->content.size();
      return pending;
    }

    static void expire_deferred(pending_t &pending) {
      if (pending.first_warning) {
        platf::finish_clipboard_retry({{}, std::move(*pending.first_warning)});
      }
      reject(pending.response, status_t::server_error_service_unavailable);
    }

    void expire_requests() {
      const auto now = clock_t::now();
      if (retry_request_ && retry_request_->deadline <= now) {
        pending_bytes_ -= retry_request_->request->content.size();
        retry_request_->response->write(platf::finish_clipboard_retry({{}, std::move(recovery_->first_warning)}));
        retry_request_.reset();
      }
      while (!deferred_.empty() && deferred_.front().deadline <= now) {
        auto pending = pop_deferred();
        expire_deferred(pending);
      }
    }

    void schedule_expiry(SimpleWeb::io_context &io, std::optional<clock_t::time_point> retry_slot_deadline = std::nullopt) {
      if (!retry_request_ && deferred_.empty()) {
        return;
      }
      auto deadline = retry_request_ ? retry_request_->deadline : deferred_.front().deadline;
      if (retry_slot_deadline) {
        deadline = std::min(deadline, *retry_slot_deadline);
      }
      if (timer_pending_ && timer_->expiry() <= deadline) {
        return;
      }
      if (!timer_) {
        timer_.emplace(io);
      }
      timer_pending_ = true;
      timer_->expires_at(deadline);
      timer_->async_wait([this, &io](const SimpleWeb::error_code &ec) {
        if (!ec) {
          timer_pending_ = false;
          expire_requests();
          drain_deferred(io);
          schedule_expiry(io);
        }
      });
    }

    void finish_retry(SimpleWeb::io_context &io, platf::clipboard_retry_result_t result) {
      expire_requests();
      if (auto pending = std::exchange(retry_request_, {})) {
        pending_bytes_ -= pending->request->content.size();
        const auto status = eligibility(pending->request, pending->permission, pending->sessions);
        if (status != status_t::success_ok) {
          reject(pending->response, status);
        } else if (clock_t::now() >= pending->deadline) {
          pending->response->write(platf::finish_clipboard_retry({{}, std::move(recovery_->first_warning)}));
        } else {
          pending->response->write(platf::finish_clipboard_retry(std::move(result)));
        }
      }
      recovery_.reset();
      drain_deferred(io);
    }

    void drain_deferred(SimpleWeb::io_context &io) {
      if (retry_request_ || deferred_.empty()) {
        return;
      }
      // An expired recovery can still be rendering clipboard data.
      std::unique_lock<std::mutex> lock;
      if (recovery_) {
        lock = std::unique_lock {recovery_->clipboard_access, std::try_to_lock};
        if (!lock) {
          return;
        }
      }
      for (auto next = deferred_.begin(); !retry_request_ && next != deferred_.end();) {
        auto &pending = *next;
        const auto status = eligibility(pending.request, pending.permission, pending.sessions);
        const auto bytes = pending.request->content.size();
        pending_bytes_ -= bytes;
        const auto now = clock_t::now();
        if (status != status_t::success_ok) {
          reject(pending.response, status);
        } else if (now >= pending.deadline) {
          expire_deferred(pending);
        } else {
          if (pending.permission == PERM::clipboard_set) {
            const auto available = SunshineHTTPSServer::request_transport_available(*pending.request);
            if (!available.has_value()) {
              // Keep FIFO order and recheck permissions and deadlines on every slice.
              pending_bytes_ += bytes;
              schedule_expiry(io, now);
              return;
            }
            if (!*available) {
              reject(pending.response, status_t::client_error_request_timeout);
              next = deferred_.erase(next);
              continue;
            }
          }
          // Share one grace period across reads waiting for this recovery slot.
          // Leave time for later requests before their queue deadlines.
          const auto retry_deadline = recovery_ ?
            recovery_->deferred_retry_deadline.value_or(std::min(now + request_timeout, pending.deadline - request_timeout)) : now;
          const bool paste_waiting = recovery_ && std::any_of(next, deferred_.end(), [](const auto &queued) {
            return queued.permission == PERM::clipboard_set;
          });
          if (!execute(io, pending, /*defer_retry=*/!paste_waiting || now < retry_deadline)) {
            recovery_->deferred_retry_deadline = retry_deadline;
            pending_bytes_ += bytes;
            ++next;
            if (now >= retry_deadline) {
              // Only reads remain. Keep this miss queued and try later reads once.
              continue;
            }
            if (next != deferred_.end()) {
              schedule_expiry(io, retry_deadline);
            }
            return;
          }
        }
        next = deferred_.erase(next);
      }
    }

    void start_retry(SimpleWeb::io_context &io, pending_t pending, platf::clipboard_retry_t retry) {
      auto recovery = std::make_shared<recovery_t>();
      recovery->first_warning = std::move(retry.first_warning);
      recovery->publish = [this, &io, owner = std::weak_ptr {recovery}](platf::clipboard_retry_result_t result) {
        boost::asio::post(io, [this, &io, owner, result = std::move(result)]() mutable {
          if (const auto recovery = owner.lock(); recovery && recovery == recovery_) {
            finish_retry(io, std::move(result));
          }
        });
      };

      // GetClipboardData can wait for the owner to render text. Keep that
      // wait outside shutdown and hold server state only behind publish.
      try {
        std::thread([recovery, run = std::move(retry.run), request = std::weak_ptr {pending.request}, sessions = pending.sessions, deadline = pending.deadline] {
          const auto can_retry = [&] {
            // stop() closes this gate before the server and its identity state can go away.
            std::lock_guard lock {recovery->completion_mutex};
            const auto current = request.lock();
            return recovery->publish && current &&
                   eligibility(current, PERM::clipboard_read, sessions) == status_t::success_ok && clock_t::now() < deadline;
          };
          platf::clipboard_retry_result_t result;
          try {
            result = run(recovery->clipboard_access, can_retry);
          } catch (const std::exception &e) {
            result.warning = std::string {"Clipboard retry failed: "} + e.what();
          } catch (...) {
            result.warning = "Clipboard retry failed with an unknown exception";
          }
          std::lock_guard lock {recovery->completion_mutex};
          if (recovery->publish) {
            recovery->publish(std::move(result));
          }
        }).detach();
      } catch (const std::system_error &e) {
        BOOST_LOG(warning) << "Could not start clipboard retry: " << e.what();
        pending.response->write(platf::finish_clipboard_retry({{}, std::move(recovery->first_warning)}));
        return;
      }
      pending_bytes_ += pending.request->content.size();
      recovery_ = std::move(recovery);
      retry_request_ = std::move(pending);
      schedule_expiry(io);
    }

    std::shared_ptr<recovery_t> recovery_;
    std::optional<pending_t> retry_request_;
    std::deque<pending_t> deferred_;
    std::size_t pending_bytes_ = 0;
    std::optional<timer_t> timer_;
    bool timer_pending_ = false;
  };
#endif

  void setBitrate(resp_https_t response, req_https_t request, const verified_client_t &verified_client) {
    print_req<SunshineHTTPS>(request);

    pt::ptree tree;
    auto g = util::fail_guard([&]() {
      std::ostringstream data;
      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

    if (!bitrate_policy::authorize(verified_client, tree, [](const std::string &message) {
          BOOST_LOG(warning) << message;
        })) {
      return;
    }

    auto args = request->parse_query_string();
    const auto bitrate = get_arg(args, "bitrate", "0");
    int requested = 0;
    const auto end = bitrate.data() + bitrate.size();
    const auto [parsed_end, parse_error] = std::from_chars(bitrate.data(), end, requested);
    if (parse_error != std::errc {} || parsed_end != end || requested <= 0) {
      tree.put("root.bitrate", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Missing or invalid bitrate parameter");
      return;
    }

    const int host_max_kbps = config::video.max_bitrate;
    const int requested_kbps = host_max_kbps > 0 ? std::min(requested, host_max_kbps) : requested;
    const auto [updated, applied] = stream::set_bitrate_for_sessions(verified_client->uuid, requested_kbps);
    if (updated < 0) {
      tree.put("root.bitrate", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Requested bitrate cannot fit the configured video pacing ceiling with FEC and packet headers");
      return;
    }
    if (updated <= 0) {
      BOOST_LOG(warning) << "Bitrate change requested by ["sv << verified_client->name << "] but no matching active session was found"sv;
      tree.put("root.bitrate", 0);
      tree.put("root.<xmlattr>.status_code", 404);
      tree.put("root.<xmlattr>.status_message", "No active session for this client");
      return;
    }

    if (applied != requested) {
      BOOST_LOG(info) << "Clamped requested bitrate "sv << requested << " kbps to "sv << applied << " kbps"sv;
    }
    BOOST_LOG(info) << "Client ["sv << verified_client->name << "] set runtime bitrate to "sv << applied << " kbps ("sv << updated << " session(s))"sv;
    tree.put("root.bitrate", applied);
    tree.put("root.<xmlattr>.status_code", 200);
  }

  void getAbrCapabilities(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    auto verified_client = get_verified_cert(request);
    if (!has_client_perm(verified_client, PERM::_allow_view)) {
      log_permission_denied("AbrCapabilities"sv, "View stream"sv, verified_client, true);
      response->write(SimpleWeb::StatusCode::client_error_unauthorized);
      response->close_connection_after_response = true;
      return;
    }

    // Server-side adaptive bitrate decisioning is not implemented. Reporting it unsupported makes
    // Foundation-compatible clients (e.g. Moonlight V+) drive their own local ABR controller, which
    // applies decisions through the runtime /bitrate endpoint above.
    const std::string body = R"({"supported":false,"version":1,"features":["runtime_bitrate"]})";
    SimpleWeb::CaseInsensitiveMultimap headers;
    headers.emplace("Content-Type", "application/json");
    response->write(SimpleWeb::StatusCode::success_ok, body, headers);
    response->close_connection_after_response = true;
  }

  struct pyrowave_probe_state_t {
    resp_https_t response;
    std::size_t remaining;
  };

  void sendPyroWaveProbeChunk(const std::shared_ptr<pyrowave_probe_state_t> &state) {
    static const std::string chunk(1024U * 1024U, '\x5a');
    const auto bytes = std::min(state->remaining, chunk.size());
    state->response->write(chunk.data(), static_cast<std::streamsize>(bytes));
    state->remaining -= bytes;
    if (state->remaining > 0) {
      state->response->send([state](const auto &error) {
        if (!error) sendPyroWaveProbeChunk(state);
      });
    }
    // The response destructor sends the final buffered chunk.
  }

  void getPyroWaveBandwidthProbe(resp_https_t response, req_https_t request) {
    // Fixed-size download over the normal pinned, mutually authenticated HTTPS
    // connection. The client measures actual host-to-client transfer time.
    const auto verified_client = get_verified_cert(request);
    const auto identity = resolve_client_identity(request, verified_client);
    if (!verified_client || identity.uuid.empty()) {
      response->write(SimpleWeb::StatusCode::client_error_forbidden, "Paired client required");
      response->close_connection_after_response = true;
      return;
    }
    static std::mutex quota_mutex;
    static std::unordered_map<std::string, std::pair<std::chrono::steady_clock::time_point, unsigned>> quotas;
    {
      std::lock_guard lock {quota_mutex};
      auto &quota = quotas[identity.uuid];
      const auto now = std::chrono::steady_clock::now();
      if (quota.first == std::chrono::steady_clock::time_point {} || now - quota.first >= 1min) {
        quota = {now, 0};
      }
      if (quota.second >= 8) {
        response->write(SimpleWeb::StatusCode::client_error_too_many_requests, "Probe rate limit reached");
        response->close_connection_after_response = true;
        return;
      }
      ++quota.second;
    }
    constexpr std::size_t probe_bytes = 32U * 1024U * 1024U;
    SimpleWeb::CaseInsensitiveMultimap headers;
    headers.emplace("Content-Type", "application/octet-stream");
    headers.emplace("Cache-Control", "no-store");
    headers.emplace("Content-Length", std::to_string(probe_bytes));
    response->write(SimpleWeb::StatusCode::success_ok, headers);
    response->close_connection_after_response = true;
    sendPyroWaveProbeChunk(std::make_shared<pyrowave_probe_state_t>(pyrowave_probe_state_t {response, probe_bytes}));
  }

  void getPyroWaveUdpProbe(resp_https_t response, req_https_t request) {
    const auto verified_client = get_verified_cert(request);
    const auto identity = resolve_client_identity(request, verified_client);
    if (!verified_client || identity.uuid.empty()) {
      response->write(SimpleWeb::StatusCode::client_error_forbidden, "Paired client required");
      response->close_connection_after_response = true;
      return;
    }
    auto lifecycle_lock = acquire_stream_start_lifecycle_lock();
    // One bounded probe at a time; never contend with a running stream.
    static std::mutex probe_mutex;
    std::unique_lock lock(probe_mutex, std::try_to_lock);
    if (!lock.owns_lock() || has_stream_session_activity()) {
      response->write(SimpleWeb::StatusCode::client_error_bad_request, "Stop streaming before testing bandwidth");
      return;
    }
    const auto args = request->parse_query_string();
    const auto parse = [&](const char *key) {
      const auto value = get_arg(args, key, "");
      if (value.empty() || value.size() > 7 || value.find_first_not_of("0123456789") != std::string::npos) return 0;
      return std::stoi(value);
    };
    const int kbps = parse("kbps"), port = parse("port"), packetsize = parse("packetsize");
    const auto token = get_arg(args, "token", "");
    const auto handshake = get_arg(args, "handshake", "0");
    // Optional frame-shaped schedule (PyroWaveUdpProbeBurstVersion 1). Both or
    // neither; the pace can never be below the average rate it must carry.
    const bool burst = !get_arg(args, "fps", "").empty() || !get_arg(args, "pacekbps", "").empty();
    const int fps = burst ? parse("fps") : 0, pace_kbps = burst ? parse("pacekbps") : 0;
    if (kbps < 5000 || kbps > 3000000 || port < 1024 || port > 65535 ||
        packetsize < 256 || packetsize > 1392 || token.size() != 32 ||
        token.find_first_not_of("0123456789abcdef") != std::string::npos ||
        (handshake != "0" && handshake != "1") ||
        (burst && (fps < 10 || fps > 500 || pace_kbps < kbps || pace_kbps > 9999999))) {
      response->write(SimpleWeb::StatusCode::client_error_bad_request, "Invalid UDP probe parameters");
      return;
    }
    bool announced = false;
    try {
      auto timer = platf::create_high_precision_timer();
      if (!timer || !*timer) throw std::runtime_error("Could not create the UDP pacing timer");
      const auto result = pyrowave::probe::send(request->local_endpoint().address(),
        {request->remote_endpoint().address(), static_cast<unsigned short>(port)}, kbps, packetsize, token,
        [&](auto due) {
          const auto now = std::chrono::steady_clock::now();
          if (due > now) timer->sleep_for(std::chrono::duration_cast<std::chrono::nanoseconds>(due - now));
        }, handshake == "1" ? std::function<void(unsigned short)>([&](unsigned short udp_port) {
            // Flush the paired HTTPS headers before awaiting the UDP token.
            // Connection-close framing leaves the XML body unfinished until
            // the handshake and the measured transfer have both completed.
            response->close_connection_after_response = true;
            SimpleWeb::CaseInsensitiveMultimap headers;
            headers.emplace("Content-Type", "application/xml");
            headers.emplace("Cache-Control", "no-store");
            headers.emplace("Connection", "close");
            headers.emplace("X-PyroWave-Udp-Port", std::to_string(udp_port));
            response->write(SimpleWeb::StatusCode::success_ok, headers);
            response->send();
            announced = true;
          }) : std::function<void(unsigned short)> {},
        pyrowave::probe::burst_t {fps, std::uint64_t(pace_kbps) * 1000});
      pt::ptree tree;
      tree.put("root.<xmlattr>.status_code", 200);
      tree.put("root.expected", result.expected);
      tree.put("root.sent", result.sent);
      tree.put("root.elapsedMs", result.elapsed_ms);
      tree.put("root.sendRetries", result.send_retries);
      tree.put("root.lastSendError", result.last_send_error);
      BOOST_LOG(info) << "PyroWave UDP probe: "sv << kbps << " kbps"sv
                      << (fps ? " as " + std::to_string(fps) + " FPS frames paced at " + std::to_string(pace_kbps) + " kbps" : std::string())
                      << ", sent "sv << result.sent << '/' << result.expected << " in "sv << result.elapsed_ms << " ms"sv
                      << ", "sv << result.send_retries << " packets retried after a full send buffer"sv
                      << (result.last_send_error ? ", last send error " + std::to_string(result.last_send_error) : std::string());
      std::ostringstream body;
      pt::write_xml(body, tree);
      if (announced) *response << body.str();
      else response->write(body.str());
    }
    catch (const std::exception &error) {
      BOOST_LOG(warning) << "PyroWave UDP probe failed: " << error.what();
      if (announced) {
        pt::ptree tree;
        tree.put("root.<xmlattr>.status_code", 500);
        tree.put("root.<xmlattr>.status_message", error.what());
        std::ostringstream body;
        pt::write_xml(body, tree);
        *response << body.str();
      }
      else response->write(SimpleWeb::StatusCode::server_error_internal_server_error, "UDP probe failed");
    }
  }

  void setup(const std::string &pkey, const std::string &cert) {
    conf_intern.pkey = pkey;
    conf_intern.servercert = cert;
  }

  void start() {
    platf::set_thread_name("nvhttp");
#if defined(_WIN32) || defined(__linux__) || defined(__APPLE__)
    // The listeners below can accept /launch as soon as they are started.
    // Install the concrete coordinator callbacks before exposing that route.
    register_remote_monitor_runtime();
#endif
    auto shutdown_event = mail::man->event<bool>(mail::shutdown);

    auto port_http = net::map_port(PORT_HTTP);
    auto port_https = net::map_port(PORT_HTTPS);
    auto address_family = net::af_from_enum_string(config::sunshine.address_family);

    bool clean_slate = config::sunshine.flags[config::flag::FRESH_STATE];

    if (!clean_slate) {
      // Do not expose a newly generated uniqueid when durable pairing state is
      // unavailable, but do not exit either: that put the host in a service
      // restart loop and took the Web UI down with it. Keep the rest of the
      // host up and retry until the filesystem or profile issue is repaired.
      std::chrono::seconds retry_delay = 15s;
      while (!load_state()) {
        BOOST_LOG(error) << "Pairing and streaming are unavailable because durable pairing state could not be loaded; retrying in "sv
                         << retry_delay.count() << " seconds."sv;
        if (shutdown_event->view(retry_delay)) {
          return;
        }
        retry_delay = std::min<std::chrono::seconds>(retry_delay * 2, 5min);
      }
    } else {
      // FRESH_STATE is an explicit, non-persistent test/reset mode. It is the
      // only path allowed to operate without a durable state snapshot.
      authorization_state_ready.store(true, std::memory_order_release);
    }

    auto pkey = file_handler::read_file(config::nvhttp.pkey.c_str());
    auto cert = file_handler::read_file(config::nvhttp.cert.c_str());
    setup(pkey, cert);

    // resume doesn't always get the parameter "localAudioPlayMode"
    // launch will store it in host_audio
    bool host_audio {};

    https_server_t https_server {config::nvhttp.cert, config::nvhttp.pkey};
    http_server_t http_server;
    thread_pool_util::ThreadPool blocking_route_pool;
    blocking_route_pool.start(1);
    // Discovery routes are observation-only, so they must not queue behind the mutating
    // routes. A launch/resume/cancel handler can hold the lifecycle gate across unbounded
    // work, and on a single FIFO worker that made the host undiscoverable until restart.
    thread_pool_util::ThreadPool discovery_route_pool;
    discovery_route_pool.start(1);
    hardware_metrics::service_t metrics_service {[] {
      return platf::create_host_stats_provider();
    }};
    thread_pool_util::ThreadPool metrics_route_pool;
    metrics_route_pool.start(1);
    auto metrics_busy = std::make_shared<std::atomic_bool>(false);
#ifdef _WIN32
    clipboard_routes_t clipboard_routes;
#endif

    // Verify certificates after establishing connection
    https_server.verify = [](req_https_t req, SSL *ssl, pending_peer_factory_t pending_peer) {
      forget_tls_client_identity(req);

      crypto::x509_t x509_verify {
#if OPENSSL_VERSION_MAJOR >= 3
        SSL_get1_peer_certificate(ssl)
#else
      SSL_get_peer_certificate(ssl)
#endif
      };

      if (!x509_verify) {
        BOOST_LOG(info) << "unknown -- denied"sv;
        return false;
      }

      bool verified = false;
      auto fg = util::fail_guard([&]() {
        BOOST_LOG(verbose) << "TLS client certificate -- "sv << (verified ? "verified"sv : "denied"sv);
      });

      const char *err_str = nullptr;
      {
        std::lock_guard<std::mutex> lock(client_mutex);

        if (pending_cert_queue) {
          while (pending_cert_queue->peek()) {
            auto cert = pending_cert_queue->pop();
            if (!cert) {
              continue;
            }

            BOOST_LOG(verbose) << "Added pending client certificate."sv;

            const auto pem = crypto::pem(cert);
            auto named_it = std::find_if(
              client_root.named_devices.begin(),
              client_root.named_devices.end(),
              [&pem](const p_named_cert_t &named_cert) {
                return named_cert && named_cert->cert == pem;
              }
            );

            if (named_it != client_root.named_devices.end()) {
              cert_chain.add(*named_it);
            } else {
              BOOST_LOG(warning) << "Pending certificate not found in client registry."sv;
            }
          }
        }

        const auto result = tls_client_identities.authenticate_certificate(
          req, x509_verify, cert_chain, client_root.named_devices, std::move(pending_peer));
        err_str = result.error;

      }
      if (err_str) {
        BOOST_LOG(warning) << "SSL Verification error :: "sv << err_str;
        return verified;
      }

      verified = true;

      return true;
    };

    https_server.on_verify_failed = [](resp_https_t resp, req_https_t req) {
      pt::ptree tree;
      auto g = util::fail_guard([&]() {
        std::ostringstream data;

        pt::write_xml(data, tree);
        resp->write(data.str());
        resp->close_connection_after_response = true;
      });

      tree.put("root.<xmlattr>.status_code"s, 401);
      tree.put("root.<xmlattr>.query"s, req->path);
      tree.put("root.<xmlattr>.status_message"s, "The client is not authorized. Certificate verification failed."s);
    };

    auto run_on_blocking_pool = [](thread_pool_util::ThreadPool &pool, auto task) {
      pool.push([task = std::move(task)]() mutable {
        try {
          task();
        } catch (const std::exception &e) {
          BOOST_LOG(error) << "Blocking NVHTTP handler failed: " << e.what();
        } catch (...) {
          BOOST_LOG(error) << "Blocking NVHTTP handler failed with an unknown exception";
        }
      });
    };

    // Reserve before enqueueing, not on the FIFO worker: a GPU ioctl can
    // remain stuck in the kernel even after SIGKILL. Later requests must get
    // a response and must never execute stale mutations after a client timeout.
    auto mutation_admission = std::make_shared<single_flight::admission_t>();
#if defined(__linux__) && !defined(_WIN32)
    auto linux_handoff = std::make_shared<handoff::admission_t>();
#endif
    auto run_blocking_nvhttp = [&blocking_route_pool, run_on_blocking_pool, mutation_admission
#if defined(__linux__) && !defined(_WIN32)
                                , linux_handoff
#endif
    ](auto response, const char *operation, auto task, std::function<void(const dispatch::trace_event_t &)> trace_observer = {}) {
      auto submit = [&blocking_route_pool, run_on_blocking_pool](auto admitted) {
        run_on_blocking_pool(blocking_route_pool, std::move(admitted));
      };
#if defined(__linux__) && !defined(_WIN32)
      if (trace_observer) {
        dispatch::run_handoff(*linux_handoff, submit, std::move(response), operation, std::move(task), {}, std::move(trace_observer));
      } else {
        dispatch::run_handoff(*linux_handoff, submit, std::move(response), operation, std::move(task));
      }
#else
#ifdef _WIN32
      const bool terminal_fenced = std::string_view(operation) == "launch" ||
                                   std::string_view(operation) == "resume" ||
                                   std::string_view(operation) == "cancel" ||
                                   std::string_view(operation) == "SleepAccepted";
      if (terminal_fenced) {
        if (trace_observer) {
          dispatch::run_start(*mutation_admission, submit, response, operation, std::move(task), std::move(trace_observer));
        } else {
          dispatch::run_start(*mutation_admission, submit, response, operation, std::move(task));
        }
        return;
      }
#endif
      if (trace_observer) {
        dispatch::run_blocking(*mutation_admission, submit, std::move(response), operation, std::move(task), std::move(trace_observer));
      } else {
        dispatch::run_blocking(*mutation_admission, submit, std::move(response), operation, std::move(task));
      }
#endif
    };

#if defined(__linux__) && !defined(_WIN32)
    auto run_linux_start_nvhttp = [&blocking_route_pool, run_on_blocking_pool, linux_handoff](auto response, const char *operation, auto task,
                                                                                           pending_peer_factory_t peer, std::function<void(const dispatch::trace_event_t &)> trace_observer) {
      auto submit = [&blocking_route_pool, run_on_blocking_pool](auto admitted) {
        run_on_blocking_pool(blocking_route_pool, std::move(admitted));
      };
      dispatch::run_handoff(*linux_handoff, submit, std::move(response), operation, std::move(task), std::move(peer), std::move(trace_observer));
    };
#endif

    auto run_discovery_nvhttp = [&discovery_route_pool, run_on_blocking_pool](auto task) {
      run_on_blocking_pool(discovery_route_pool, std::move(task));
    };

    https_server.default_resource["GET"] = not_found<SunshineHTTPS>;
    https_server.default_resource["POST"] = not_found<SunshineHTTPS>;
    https_server.resource["^/serverinfo$"]["GET"] = [run_discovery_nvhttp](auto resp, auto req) {
      run_discovery_nvhttp([resp = std::move(resp), req = std::move(req)]() mutable {
        serverinfo<SunshineHTTPS>(std::move(resp), std::move(req));
      });
    };
    https_server.resource["^/api/hardware-metrics$"]["GET"] =
      [&metrics_service, &metrics_route_pool, metrics_busy, run_on_blocking_pool](auto resp, auto req) {
        const auto access = hardware_metrics_access(req);
        if (!access.enabled || !access.authenticated_viewer) {
          write_hardware_metrics(std::move(resp), {403, {{"error", access.enabled ? "An authenticated viewer is required" : "Hardware metrics are disabled"}}});
          return;
        }
        if (!hardware_metrics_has_running_video(req)) {
          write_hardware_metrics(std::move(resp), {409, {{"error", "An active video stream is required"}}});
          return;
        }
        if (metrics_busy->exchange(true)) {
          write_hardware_metrics(std::move(resp), {503, {{"error", "Hardware metrics are busy"}}});
          return;
        }
        run_on_blocking_pool(metrics_route_pool, [&metrics_service, metrics_busy, resp = std::move(resp), req = std::move(req)]() mutable {
          auto release = util::fail_guard([metrics_busy] {
            metrics_busy->store(false);
          });
          hardware_metrics_query(metrics_service, std::move(resp), std::move(req));
        });
      };
    https_server.resource["^/power-actions/v1$"]["GET"] = [run_discovery_nvhttp](auto response, auto request) {
      run_discovery_nvhttp([response, request] { get_power_action_capabilities(response, request); });
    };
    https_server.resource["^/power-actions/v1/sleep$"]["POST"] = [run_blocking_nvhttp](auto response, auto request) {
      run_blocking_nvhttp(response, "SleepAccepted", [response, request] { post_sleep(response, request); });
    };
    https_server.resource["^/pair/?$"]["GET"] = pair<SunshineHTTPS>;
    https_server.resource["^/pair/?$"]["POST"] = pair<SunshineHTTPS>;
    https_server.resource["^/unpair/?$"]["GET"] = unpair<SunshineHTTPS>;
    https_server.resource["^/unpair/?$"]["POST"] = unpair<SunshineHTTPS>;
    https_server.resource["^/applist$"]["GET"] = [run_discovery_nvhttp](auto resp, auto req) {
      run_discovery_nvhttp([resp = std::move(resp), req = std::move(req)]() mutable {
        applist(std::move(resp), std::move(req));
      });
    };
    https_server.resource["^/appasset$"]["GET"] = appasset;
    https_server.resource["^/launch$"]["GET"] = [&host_audio, run_blocking_nvhttp
#if defined(__linux__) && !defined(_WIN32)
                                                 , run_linux_start_nvhttp
#endif
    ](auto resp, auto req) {
      const auto trace_id = dispatch::next_trace_id();
      BOOST_LOG(info) << "NVHTTP launch trace #" << trace_id << " entered GET /launch route.";
      const auto trace_observer = [trace_id](const dispatch::trace_event_t &event) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(event.elapsed).count();
        BOOST_LOG(info) << "NVHTTP launch trace #" << trace_id << ' '
                        << dispatch::trace_stage_name(event.stage)
                        << " elapsed_ms=" << elapsed;
      };
#if defined(__linux__) && !defined(_WIN32)
      auto peer = tls_client_identities.pending_peer(req);
#endif
      auto task = [&host_audio, resp, req = std::move(req), trace_id]() mutable {
        const auto request_lock_started = std::chrono::steady_clock::now();
        // Preserve target request ordering before inspecting controls or taking the lifecycle gate.
        std::lock_guard launch_lock {launch_request_mutex};
        const auto request_lock_wait = std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now() - request_lock_started
        )
                                         .count();
        BOOST_LOG(info) << "NVHTTP launch trace #" << trace_id
                        << " acquired launch request mutex after " << request_lock_wait << " ms.";
        (void) proc::proc.running();
        const auto args = req->parse_query_string();
        const auto control = remote_session::identify(
          util::from_view(get_arg(args, "appid", "0")),
          get_arg(args, "appuuid", "")
        );
        const bool teardown_control =
          control == remote_session::control_e::disconnect_monitor ||
          control == remote_session::control_e::disconnect_input ||
          control == remote_session::control_e::terminate;
        if (teardown_control) {
          // Role/game teardown joins stream workers, which acquire this same
          // gate during their final cleanup. Let the teardown path acquire
          // lifecycle ownership itself rather than recursively locking it.
          BOOST_LOG(info) << "NVHTTP launch trace #" << trace_id
                          << " using teardown-aware launch path; teardown owns lifecycle-gate acquisition.";
          const int current_appid = proc::proc.current_app_id();
          launch(host_audio, std::move(resp), std::move(req), current_appid, trace_id);
          return;
        }

        const auto lifecycle_wait_started = std::chrono::steady_clock::now();
        auto lifecycle_lock = acquire_stream_start_lifecycle_lock();
        const auto lifecycle_wait = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now() - lifecycle_wait_started
        )
                                      .count();
        BOOST_LOG(info) << "NVHTTP launch trace #" << trace_id
                        << " acquired stream lifecycle gate after " << lifecycle_wait << " ms.";
        const int current_appid = proc::proc.current_app_id();
        launch(host_audio, std::move(resp), std::move(req), current_appid, trace_id);
      };
#if defined(__linux__) && !defined(_WIN32)
      run_linux_start_nvhttp(resp, "launch", std::move(task), std::move(peer), trace_observer);
#else
      run_blocking_nvhttp(resp, "launch", std::move(task), trace_observer);
#endif
    };
    https_server.resource["^/resume$"]["GET"] = [&host_audio, run_blocking_nvhttp
#if defined(__linux__) && !defined(_WIN32)
                                                 , run_linux_start_nvhttp
#endif
    ](auto resp, auto req) {
      const auto trace_id = dispatch::next_trace_id();
      BOOST_LOG(info) << "NVHTTP Resume trace #" << trace_id << " entered GET /resume route.";
      const auto trace_observer = [trace_id](const dispatch::trace_event_t &event) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(event.elapsed).count();
        BOOST_LOG(info) << "NVHTTP Resume trace #" << trace_id << ' '
                        << dispatch::trace_stage_name(event.stage)
                        << " elapsed_ms=" << elapsed;
      };
#if defined(__linux__) && !defined(_WIN32)
      auto peer = tls_client_identities.pending_peer(req);
#endif
      auto task = [&host_audio, resp, req = std::move(req), trace_id]() mutable {
        const auto request_lock_started = std::chrono::steady_clock::now();
        // Keep resume ordered with teardown and normal app transitions.
        std::lock_guard launch_lock {launch_request_mutex};
        const auto request_lock_wait = std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now() - request_lock_started
        )
                                         .count();
        BOOST_LOG(info) << "NVHTTP Resume trace #" << trace_id
                        << " acquired launch request mutex after " << request_lock_wait << " ms.";
        (void) proc::proc.running();
        const auto lifecycle_wait_started = std::chrono::steady_clock::now();
        auto lifecycle_lock = acquire_stream_start_lifecycle_lock();
        const auto lifecycle_wait = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now() - lifecycle_wait_started
        )
                                      .count();
        BOOST_LOG(info) << "NVHTTP Resume trace #" << trace_id
                        << " acquired stream lifecycle gate after " << lifecycle_wait << " ms.";
        const int current_appid = proc::proc.current_app_id();
        resume(host_audio, std::move(resp), std::move(req), current_appid, true, false, trace_id);
      };
#if defined(__linux__) && !defined(_WIN32)
      run_linux_start_nvhttp(resp, "resume", std::move(task), std::move(peer), trace_observer);
#else
      run_blocking_nvhttp(resp, "resume", std::move(task), trace_observer);
#endif
    };
    https_server.resource["^/cancel$"]["GET"] = [run_blocking_nvhttp](auto resp, auto req) {
      run_blocking_nvhttp(resp, "cancel", [resp, req = std::move(req)]() mutable {
        std::lock_guard lock {launch_request_mutex};
        cancel(std::move(resp), std::move(req));
      });
    };
#ifdef _WIN32
    https_server.resource["^/actions/clipboard$"]["GET"] = [&](auto resp, auto req) {
      getClipboard(std::move(resp), std::move(req), [&](auto response, auto request, auto sessions) {
        clipboard_routes.access(*https_server.io_service, std::move(response), std::move(request), PERM::clipboard_read, std::move(sessions));
      });
    };
    https_server.resource["^/actions/clipboard$"]["POST"] = [&](auto resp, auto req) {
      setClipboard(std::move(resp), std::move(req), [&](auto response, auto request, auto sessions) {
        clipboard_routes.access(*https_server.io_service, std::move(response), std::move(request), PERM::clipboard_set, std::move(sessions));
      });
    };
#else
    https_server.resource["^/actions/clipboard$"]["GET"] = getClipboard;
    https_server.resource["^/actions/clipboard$"]["POST"] = setClipboard;
#endif
    https_server.resource["^/bitrate$"]["GET"] = [run_blocking_nvhttp](auto response, auto request) {
      bitrate_policy::run(
        response, request,
        [](const auto &req) { return get_verified_cert(req); },
        run_blocking_nvhttp,
        [](auto resp, auto req, const verified_client_t &client) {
          setBitrate(std::move(resp), std::move(req), client);
        },
        [request](const std::string &message) {
          print_req<SunshineHTTPS>(request);
          BOOST_LOG(warning) << message;
        }
      );
    };
    https_server.resource["^/api/abr/capabilities$"]["GET"] = getAbrCapabilities;
    https_server.resource["^/pyrowave-bandwidth-probe$"]["GET"] = getPyroWaveBandwidthProbe;
    https_server.resource["^/pyrowave-udp-probe$"]["GET"] = [run_blocking_nvhttp](auto resp, auto req) {
      run_blocking_nvhttp(resp, "pyrowaveprobe", [resp, req = std::move(req)]() mutable {
        getPyroWaveUdpProbe(std::move(resp), std::move(req));
      });
    };

    https_server.config.reuse_address = true;
    https_server.config.address = net::get_bind_address(address_family);
    https_server.config.port = port_https;

    http_server.default_resource["GET"] = not_found<SimpleWeb::HTTP>;
    http_server.default_resource["POST"] = not_found<SimpleWeb::HTTP>;
    http_server.resource["^/serverinfo$"]["GET"] = [run_discovery_nvhttp](auto resp, auto req) {
      run_discovery_nvhttp([resp = std::move(resp), req = std::move(req)]() mutable {
        serverinfo<SimpleWeb::HTTP>(std::move(resp), std::move(req));
      });
    };
    http_server.resource["^/pair/?$"]["GET"] = pair<SimpleWeb::HTTP>;
    http_server.resource["^/pair/?$"]["POST"] = pair<SimpleWeb::HTTP>;
    http_server.resource["^/unpair/?$"]["GET"] = unpair<SimpleWeb::HTTP>;
    http_server.resource["^/unpair/?$"]["POST"] = unpair<SimpleWeb::HTTP>;

    http_server.config.reuse_address = true;
    http_server.config.address = net::get_bind_address(address_family);
    http_server.config.port = port_http;

    auto accept_and_run = [&](auto *http_server) {
      try {
        std::string name = "nvhttp::" + std::to_string(http_server->config.port);
        platf::set_thread_name(name);
        http_server->start();
      } catch (boost::system::system_error &err) {
        // It's possible the exception gets thrown after calling http_server->stop() from a different thread
        if (shutdown_event->peek()) {
          return;
        }

        BOOST_LOG(fatal) << "Couldn't start http server on ports ["sv << port_https << ", "sv << port_https << "]: "sv << err.what();
        shutdown_event->raise(true);
        return;
      }
    };
#ifdef _WIN32
    platf::hotkey::start_end_stream_hotkey();
    auto stop_hotkey = util::fail_guard([] { platf::hotkey::stop_end_stream_hotkey(); });
#endif
    std::thread ssl {accept_and_run, &https_server};
    std::thread tcp {accept_and_run, &http_server};

    util::jthread pairing_expiry_worker([](util::stop_token stop_token) {
      platf::set_thread_name("pair_expiry");
      while (!stop_token.stop_requested()) {
        for (int interval = 0; interval < 10 && !stop_token.stop_requested(); ++interval) {
          std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (stop_token.stop_requested()) {
          break;
        }
        std::lock_guard pairing_lock {pairing_sessions_mutex};
        expire_pairing_sessions_locked(std::chrono::steady_clock::now());
      }
    });

    // Wait for any event
    shutdown_event->view();

#if defined(__linux__) && !defined(_WIN32)
    linux_handoff->stop();
#endif
#ifdef __linux__
    if (const char *machine_host = std::getenv("VIBEPOLLO_MACHINE_HOST"); machine_host && machine_host[0] == '1' && machine_host[1] == '\0') {
      // Publish the handoff fence before any session destructor can recompose,
      // restore, or disconnect a compositor-owned output.
      platf::linux_private_display::request_process_shutdown_preserve();
    }
#endif
#ifdef _WIN32
    platf::hotkey::stop_end_stream_hotkey();
    stop_hotkey.disable();
#endif
    pairing_expiry_worker.request_stop();
    pairing_expiry_worker.join();

    {
      std::lock_guard pairing_lock {pairing_sessions_mutex};
      map_id_sess.clear();
    }
    https_server.stop();
    http_server.stop();

    ssl.join();
    tcp.join();
    blocking_route_pool.stop();
    blocking_route_pool.join();
    discovery_route_pool.stop();
    discovery_route_pool.join();
    metrics_route_pool.stop();
    metrics_route_pool.join();
#ifdef _WIN32
    clipboard_routes.stop();
#endif
    webrtc_stream::shutdown_all_sessions();
    rtsp_stream::terminate_sessions(false);
    remote_session::notify_monitor_shutdown();
    forget_all_remote_clients();
#if defined(_WIN32) || defined(__linux__)
    cleanup_virtual_display_if_idle();
#endif
    remote_session::register_monitor_runtime_hooks({});
  }

  void revoke_paired_client_access(const std::string_view uuid) {
    // Revocation takes effect even if terminal already owns runtime teardown.
    forget_tls_client_identities_for_uuid(uuid);
    host_stream_control::activity_guard_t activity;
    if (!activity) return;
    // The caller has already disabled or removed the live pairing record.
    // Cross the launch/resume gate before scanning sessions so any handler
    // that copied the old identity either fails its final live recheck or has
    // published a pending session that the scan below will remove. Never hold
    // this gate across the potentially blocking stream joins.
    {
      auto admission_barrier = acquire_stream_start_lifecycle_lock();
    }
    (void) rtsp_stream::disconnect_client_sessions(std::string {uuid});
    unpair_remote_monitors(uuid);
#if defined(_WIN32) || defined(__linux__)
    cleanup_virtual_display_if_idle();
#endif
  }


  std::string request_otp(const std::string &passphrase, const std::string &deviceName) {
    if (passphrase.size() < 4) {
      return "";
    }

    one_time_pin = crypto::rand_alphabet(4, "0123456789"sv);
    otp_passphrase = passphrase;
    otp_device_name = deviceName;
    otp_creation_time = std::chrono::steady_clock::now();

    return one_time_pin;
  }

  bool erase_all_clients() {
    host_stream_control::activity_guard_t activity;
    if (!activity) return false;
    if (!config::sunshine.flags[config::flag::FRESH_STATE] && !authorization_state_ready.load(std::memory_order_acquire)) return false;
    std::vector<p_named_cert_t> clients;
    {
      std::lock_guard layout_lock(display_layout_mutex);
      {
        std::lock_guard<std::mutex> lock(client_mutex);
        clients = std::move(client_root.named_devices);
        client_root = client_t {};
        cert_chain.clear();
      }
      remote_display_topology::instance().set_layout(nlohmann::json {});
    }
    clear_tls_client_identities();
    {
      auto admission_barrier = acquire_stream_start_lifecycle_lock();
    }
    for (const auto &client : clients) {
      if (!client) continue;
      (void) rtsp_stream::disconnect_client_sessions(client->uuid);
      unpair_remote_monitors(client->uuid);
    }
#if defined(_WIN32) || defined(__linux__)
    cleanup_virtual_display_if_idle();
#endif
    return save_state();
  }

  void stop_session(stream::session_t &session, bool graceful) {
    if (graceful) {
      stream::session::graceful_stop(session);
    } else {
      stream::session::stop(session);
    }
  }

  bool find_and_stop_session(const std::string &uuid, bool graceful) {
    host_stream_control::activity_guard_t activity;
    if (!activity) return false;
    auto session = rtsp_stream::find_session(uuid);
    if (session) {
      stop_session(*session, graceful);
      return true;
    }
    return false;
  }

  bool disconnect_client(const std::string &uuid) {
    host_stream_control::activity_guard_t activity;
    if (!activity) return false;
    const bool release_monitors = config::video.remote_monitor_disconnect_on_client_disconnect;
    std::vector<std::uint64_t> monitor_generations;
    const auto disconnect = rtsp_stream::disconnect_client_sessions_with_result(uuid, true, [&] {
      // Capture retained and live ownership under the same lifecycle gate as
      // RTSP removal. Later launches must survive this disconnect.
      if (release_monitors) {
        for (const auto &monitor : remote_monitor_owners(uuid)) {
          monitor_generations.push_back(monitor.generation);
        }
      }
    });
    // The result is the pending-map removal linearization point. Never look
    // up the current Input owner here: a newer generation may have been
    // admitted after the RTSP critical section and must survive.
    std::vector<rtsp_stream::pending_policy::pending_owner_t> removed;
    for (std::size_t i = 0; i < disconnect.pending_roles.size(); ++i) {
      removed.push_back({
        .role = disconnect.pending_roles[i],
        .client_uuid = uuid,
        .generation = disconnect.pending_generations[i],
      });
    }
    for (const auto &owner : rtsp_stream::pending_policy::disconnect_input_owners_to_forget(removed)) {
      forget_remote_owner(owner.client_uuid, owner.role, owner.generation);
    }

    bool monitor_disconnected = false;
    if (!monitor_generations.empty()) {
      std::unique_lock lifecycle_lock {stream_lifecycle_mutex()};
      // Release retained owners and reservations canceled by this disconnect.
      // The captured generations exclude launches admitted after removal.
      for (const auto generation : monitor_generations) {
        monitor_disconnected = request_remote_monitor_release(uuid, generation, "Paired client disconnected") || monitor_disconnected;
      }
#if defined(_WIN32) || defined(__linux__)
      cleanup_virtual_display_if_idle_locked();
#endif
    }
    return disconnect.disconnected || monitor_disconnected;
  }

  bool has_client_uuid(std::string_view uuid) {
    std::lock_guard<std::mutex> lock(client_mutex);
    for (const auto &named_cert : client_root.named_devices) {
      if (named_cert->uuid == uuid) {
        return true;
      }
    }
    return false;
  }

  void apply_client_display_routing(rtsp_stream::launch_session_t &session, const std::string &uuid) {
    std::lock_guard<std::mutex> lock(client_mutex);
    for (const auto &named_cert : client_root.named_devices) {
      if (named_cert->uuid != uuid) {
        continue;
      }
      session.client_requests_virtual_display = named_cert->always_use_virtual_display;
      if (!named_cert->output_name_override.empty()) {
        session.output_name_override = named_cert->output_name_override;
      }
      session.virtual_display_mode_override = parse_virtual_display_mode_override(named_cert->virtual_display_mode_override);
      session.virtual_display_layout_override = parse_virtual_display_layout_override(named_cert->virtual_display_layout_override);
      return;
    }
  }

  std::unordered_map<std::string, std::string> get_client_config_overrides(const std::string &uuid) {
    std::lock_guard<std::mutex> lock(client_mutex);
    for (const auto &named_cert : client_root.named_devices) {
      if (named_cert->uuid == uuid) {
        auto overrides = named_cert->config_overrides;
#ifdef _WIN32
        if (!named_cert->hdr_profile.empty() && !overrides.contains("rtx_hdr_peak_brightness")) {
          if (const auto profile_peak = VDISPLAY::hdr_profile_peak_luminance_nits(named_cert->hdr_profile)) {
            const auto effective_peak = std::clamp<std::uint32_t>(*profile_peak, 400, 2000);
            overrides.insert_or_assign("rtx_hdr_peak_brightness", std::to_string(effective_peak));
          }
        }
#endif
        return overrides;
      }
    }
    return {};
  }

  void update_session_info(stream::session_t &session, const std::string &name, const crypto::PERM newPerm) {
    stream::session::update_device_info(session, name, newPerm);
  }

  bool find_and_udpate_session_info(const std::string &uuid, const std::string &name, const crypto::PERM newPerm) {
    bool updated = false;
    for (const auto &session : rtsp_stream::get_sessions_snapshot()) {
      if (stream::session::uuid(*session) == uuid) {
        update_session_info(*session, name, newPerm);
        updated = true;
      }
    }
    return updated;
  }

  bool update_device_info(
    const std::string &uuid,
    const std::optional<std::string> &name,
    const std::string &display_mode,
    const std::string &output_name_override,
    const bool always_use_virtual_display,
    const std::string &virtual_display_mode,
    const std::string &virtual_display_layout,
    std::optional<std::unordered_map<std::string, std::string>> config_overrides,
    const bool prefer_10bit_sdr,
    const std::optional<std::string> hdr_profile,
    const std::optional<bool> requested_resolution_only
  ) {
    if (uuid.empty()) {
      return false;
    }

    std::string trimmed_name;
    if (name) {
      trimmed_name = boost::algorithm::trim_copy(*name);
      if (trimmed_name.size() > pairing_policy::max_paired_client_name_length) return false;
      if (is_placeholder_client_name(trimmed_name)) {
        BOOST_LOG(warning) << "Refusing to update paired client '" << uuid << "' to reserved name '" << trimmed_name << "'.";
        return false;
      }
    }
    const auto trimmed_display_mode = boost::algorithm::trim_copy(display_mode);
    const auto trimmed_output_override = boost::algorithm::trim_copy(output_name_override);
    const auto trimmed_vd_mode = boost::algorithm::trim_copy(virtual_display_mode);
    const auto trimmed_vd_layout = boost::algorithm::trim_copy(virtual_display_layout);
    if (config_overrides) {
      std::unordered_map<std::string, std::string> normalized_overrides;
      config::merge_config_overrides(normalized_overrides, *config_overrides);
      config_overrides = std::move(normalized_overrides);
    }

    bool updated = false;
    {
      std::lock_guard<std::mutex> lock(client_mutex);
      for (auto &named_cert : client_root.named_devices) {

        if (named_cert->uuid != uuid) {
          continue;
        }

        if (name) named_cert->name = trimmed_name;
        named_cert->display_mode = trimmed_display_mode;
        named_cert->always_use_virtual_display = always_use_virtual_display;
        named_cert->output_name_override = always_use_virtual_display ? "" : trimmed_output_override;
        named_cert->virtual_display_mode_override = trimmed_vd_mode;
        named_cert->virtual_display_layout_override = trimmed_vd_layout;
        named_cert->prefer_10bit_sdr = prefer_10bit_sdr;
        if (requested_resolution_only) named_cert->requested_resolution_only = *requested_resolution_only;
        if (config_overrides) {
          named_cert->config_overrides = std::move(*config_overrides);
        }
        if (hdr_profile.has_value()) {
          named_cert->hdr_profile = boost::algorithm::trim_copy(*hdr_profile);

        }
        updated = true;
        break;
      }
    }

    if (updated) {
      save_state();
    }
    return updated;
  }

  bool set_client_enabled(std::string_view uuid, bool enabled) {
    host_stream_control::activity_guard_t activity;
    if (!activity) return false;
    bool updated = false;
    bool previously_enabled = false;
    bool persisted = false;
    const bool fresh_state = config::sunshine.flags[config::flag::FRESH_STATE];
    if (!fresh_state && !authorization_state_ready.load(std::memory_order_acquire)) {
      BOOST_LOG(error) << "Refusing to change pairing authorization because durable state is unavailable."sv;
      return false;
    }
    if (!fresh_state) {
      statefile::migrate_recent_state_keys();
    }
    {
      std::lock_guard<std::mutex> state_lock(statefile::state_mutex());
      std::lock_guard<std::mutex> client_lock(client_mutex);
      for (auto &named_cert : client_root.named_devices) {
        if (named_cert->uuid == uuid) {
          previously_enabled = named_cert->enabled;
          named_cert->enabled = enabled;
          updated = true;
          break;
        }
      }
      if (!updated) {
        return false;
      }

      persisted = fresh_state || save_state_snapshot_locked(client_root);
      if (!persisted && enabled && !previously_enabled) {
        for (auto &named_cert : client_root.named_devices) {
          if (named_cert->uuid == uuid) {
            named_cert->enabled = false;
            break;
          }
        }
      }
    }
    if (!enabled || (!persisted && !previously_enabled)) {
      revoke_paired_client_access(uuid);
    }
    return persisted;
  }

  bool set_client_sleep_allowed(std::string_view uuid, bool allowed) {
    const bool fresh_state = config::sunshine.flags[config::flag::FRESH_STATE];
    if (!fresh_state && !authorization_state_ready.load(std::memory_order_acquire)) return false;
    if (!fresh_state) statefile::migrate_recent_state_keys();
    std::lock_guard state_lock(statefile::state_mutex());
    std::lock_guard client_lock(client_mutex);
    for (auto &client : client_root.named_devices) {
      if (client->uuid != uuid) continue;
      const bool previous = client->allow_sleep;
      client->allow_sleep = allowed;
      const bool saved = fresh_state || save_state_snapshot_locked(client_root);
      // A failed grant cannot expand authority. A failed revocation remains
      // denied in this process and is reported as an unsuccessful save.
      if (!saved && allowed) client->allow_sleep = previous;
      return saved;
    }
    return false;
  }

  bool set_client_hdr_profile(const std::string &uuid, const std::string &hdr_profile) {
    if (uuid.empty()) {
      return false;
    }

    const auto trimmed_hdr_profile = boost::algorithm::trim_copy(hdr_profile);

    bool updated = false;
    {
      std::lock_guard<std::mutex> lock(client_mutex);
      for (auto &named_cert : client_root.named_devices) {

        if (named_cert->uuid != uuid) {
          continue;
        }

        named_cert->hdr_profile = trimmed_hdr_profile;
        updated = true;
        break;
      }
    }

    if (updated) {
      save_state();
    }
    return updated;

  }

  bool update_device_info(
    const std::string &uuid,
    const std::string &name,
    const std::string &display_mode,
    const std::string &output_name_override,
    const cmd_list_t &do_cmds,
    const cmd_list_t &undo_cmds,
    const crypto::PERM newPerm,
    const bool enable_legacy_ordering,
    const bool allow_client_commands,
    const bool always_use_virtual_display,
    const std::string &virtual_display_mode,
    const std::string &virtual_display_layout,
    const bool prefer_10bit_sdr
  ) {
    host_stream_control::activity_guard_t activity;
    if (!activity) return false;
    if (name.size() > pairing_policy::max_paired_client_name_length) return false;
    const bool transient = config::sunshine.flags[config::flag::FRESH_STATE];
    if (!transient) statefile::migrate_recent_state_keys();
    bool persisted = false;
    std::optional<crypto::named_cert_t> previous;


    bool updated = false;
    {
      std::lock_guard<std::mutex> state_lock(statefile::state_mutex());
      std::lock_guard<std::mutex> lock(client_mutex);
      for (auto &named_cert_p : client_root.named_devices) {
        if (named_cert_p->uuid == uuid) {
          previous = *named_cert_p;
          named_cert_p->name = name;
          named_cert_p->display_mode = display_mode;
          named_cert_p->output_name_override = output_name_override;
          named_cert_p->perm = newPerm;
          named_cert_p->do_cmds = do_cmds;
          named_cert_p->undo_cmds = undo_cmds;
          named_cert_p->enable_legacy_ordering = enable_legacy_ordering;
          named_cert_p->allow_client_commands = allow_client_commands;
          named_cert_p->always_use_virtual_display = always_use_virtual_display;
          named_cert_p->virtual_display_mode_override = virtual_display_mode;
          named_cert_p->virtual_display_layout_override = virtual_display_layout;
          named_cert_p->prefer_10bit_sdr = prefer_10bit_sdr;
          updated = true;
          persisted = transient || save_state_snapshot_locked(client_root);
          if (!persisted) {
            // Never expand authority after a failed save, but retain revocations.
            const auto restricted = previous->perm & newPerm;
            *named_cert_p = *previous;
            named_cert_p->perm = restricted;
          }
          break;
        }

      }
    }

    if (updated) {
      const auto effective = persisted ? newPerm : previous->perm & newPerm;
      find_and_udpate_session_info(uuid, persisted ? name : previous->name, effective);
      // Cross admission and remove pending as well as established streams on
      // any authority reduction, including reductions that leave other bits.
      if (!effective || (previous->perm & effective) != previous->perm) revoke_paired_client_access(uuid);
    }
    return updated && persisted;
  }

  // (Windows-only) display_helper_integration is included above

  bool unpair_client(const std::string_view uuid) {
    host_stream_control::activity_guard_t activity;
    if (!activity) return false;
    if (!config::sunshine.flags[config::flag::FRESH_STATE] &&
        !authorization_state_ready.load(std::memory_order_acquire)) {
      BOOST_LOG(error) << "Refusing to remove pairing state because durable state is unavailable."sv;
      return false;
    }

    bool removed = false;

    bool empty = false;
    {
      std::lock_guard layout_lock(display_layout_mutex);
      std::unique_lock<std::mutex> lock(client_mutex);
      for (auto it = client_root.named_devices.begin(); it != client_root.named_devices.end();) {
        if ((*it)->uuid == uuid) {

          it = client_root.named_devices.erase(it);
          removed = true;
        } else {
          ++it;
        }
      }
      empty = client_root.named_devices.empty();
      if (removed) {
        nlohmann::json layout;
        try {
          layout = nlohmann::json::parse(client_root.remote_display_layout_json);
        } catch (...) {
          layout = nlohmann::json {};
        }
        layout = remote_display_topology::remove_client_from_layout(layout, std::string {uuid});
        client_root.remote_display_layout_json = layout.dump();
        cert_chain.clear();
        for (auto &client : client_root.named_devices) cert_chain.add(client);
        lock.unlock();
        remote_display_topology::instance().set_layout(std::move(layout));
      }
    }

    if (removed) {
      revoke_paired_client_access(uuid);

      if (empty) {
        proc::proc.terminate();
      }
#if defined(_WIN32) || defined(__linux__)
      cleanup_virtual_display_if_idle();
#endif
    }

    return removed && save_state();
  }
}  // namespace nvhttp
