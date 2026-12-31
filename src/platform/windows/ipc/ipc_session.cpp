/**
 * @file src/platform/windows/ipc/ipc_session.cpp
 * @brief Implements the IPC session logic for Windows WGC capture integration.
 * Handles control IPC, shared texture setup, and event-driven frame synchronization
 * between the main process and the WGC capture helper process.
 */
// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <span>
#include <string_view>
#include <thread>

// local includes
#include "config.h"
#include "ipc_session.h"
#include "misc_utils.h"
#include "src/logging.h"
#include "src/platform/windows/display.h"
#include "src/platform/windows/misc.h"
#include "src/platform/windows/wgc_capture_policy.h"
#include "src/utility.h"

// platform includes
#include <avrt.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi1_6.h>
#include <winrt/base.h>

namespace platf::dxgi {
  namespace {
    constexpr auto kRecentDesktopSwitchGrace = std::chrono::seconds(3);
    constexpr auto kHelperHandleWaitTimeout = std::chrono::seconds(15);
    constexpr auto kHelperHandleProgressInterval = std::chrono::seconds(3);
    constexpr std::int64_t kWgcMinUpdateInterval100ns = 10000;  // 1 ms
    constexpr uint32_t kWgcAdaptiveFramePoolFlags =
      WGC_IPC_FLAG_DRAIN_TO_LATEST |
      WGC_IPC_FLAG_ALLOW_BUFFER_DECREASE;
    std::atomic<std::int64_t> g_last_wgc_desktop_switch_us {0};

    std::int64_t now_steady_us() {
      using namespace std::chrono;
      return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
    }

    void record_recent_wgc_desktop_switch() {
      g_last_wgc_desktop_switch_us.store(now_steady_us(), std::memory_order_relaxed);
    }

    int wgc_target_fps(const ::video::config_t &config) {
      if (config.framerate > 0) {
        return config.framerate;
      }

      if (config.framerateX100 > 0) {
        return std::max(1, (config.framerateX100 + 50) / 100);
      }

      return 60;
    }

    int wgc_initial_activity_admission_fps(const ::video::config_t &config) {
      const auto target_fps = wgc_target_fps(config);
      return target_fps > (std::numeric_limits<int>::max)() / 2 ?
               (std::numeric_limits<int>::max)() :
               target_fps * 2;
    }

    std::int64_t wgc_min_update_interval_100ns(const ::video::config_t & /*config*/) {
      // Keep WGC's producer cadence latency-first. The stream-aware half-frame
      // interval used in 2efebf12f reduced callback pressure, but the helper then
      // delivered visibly uneven frame cadence on real streams. Requesting the
      // previous 1ms minimum lets WGC surface every compositor update and leaves
      // pacing/drop decisions to Sunshine's existing capture loop.
      return kWgcMinUpdateInterval100ns;
    }

    uint32_t wgc_ipc_flags(const ::video::config_t &config) {
      // Keep WGC latency-first when the helper is keeping up. If producer
      // backpressure appears, the helper can grow to a second frame, drain stale
      // queued WGC frames, then shrink back after a quiet period.
      auto flags = kWgcAdaptiveFramePoolFlags;
      if (config.rtx_hdr_active) {
        // TrueHDR generates the HDR frame itself. Keep the stream HDR, but ask WGC
        // for an SDR-compatible UNORM frame pool so the NGX TrueHDR input accepts it.
        flags |= WGC_IPC_FLAG_FORCE_SDR_CAPTURE_FORMAT;
      }
      return flags;
    }

    uint32_t wgc_initial_frame_buffer_size() {
      return wgc_policy::low_latency_initial_buffer_size;
    }

    uint32_t wgc_max_frame_buffer_size(const ::video::config_t &config) {
      // A launch-qualified VRR session explicitly trades burst resilience for
      // newest-frame latency. Other sessions retain adaptive growth to two.
      return wgc_policy::maximum_buffer_size(config.vrr_low_latency);
    }

    struct frame_metadata_snapshot_t {
      LONG64 frame_id = 0;
      LONG64 frame_qpc = 0;
    };

    bool read_frame_metadata_snapshot(const frame_metadata_t *metadata, frame_metadata_snapshot_t &snapshot) {
      if (!metadata) {
        return false;
      }

      constexpr int max_attempts = 64;
      for (int attempt = 0; attempt < max_attempts; ++attempt) {
        const auto sequence_start = metadata->sequence;
        if ((sequence_start & 1) != 0) {
          std::this_thread::yield();
          continue;
        }

        std::atomic_thread_fence(std::memory_order_acquire);
        const auto frame_id = metadata->frame_id;
        const auto frame_qpc = metadata->frame_qpc;
        std::atomic_thread_fence(std::memory_order_acquire);

        const auto sequence_end = metadata->sequence;
        if (sequence_start == sequence_end && (sequence_end & 1) == 0) {
          snapshot.frame_id = frame_id;
          snapshot.frame_qpc = frame_qpc;
          return true;
        }

        std::this_thread::yield();
      }

      return false;
    }

    std::atomic<std::uint64_t> g_frame_record_generation {0};
  }  // namespace

  std::shared_ptr<wgc_frame_record_t> wgc_frame_record_t::open(HANDLE metadata_mapping) {
    const auto *metadata = static_cast<const frame_metadata_t *>(MapViewOfFile(
      metadata_mapping,
      FILE_MAP_READ,
      0,
      0,
      sizeof(frame_metadata_t)
    ));
    if (!metadata) {
      BOOST_LOG(error) << "Failed to map the WGC frame record for direct encoder input: " << GetLastError();
      return nullptr;
    }

    const auto generation = g_frame_record_generation.fetch_add(1, std::memory_order_relaxed) + 1;
    return std::shared_ptr<wgc_frame_record_t>(new wgc_frame_record_t(metadata, generation));
  }

  wgc_frame_record_t::wgc_frame_record_t(const frame_metadata_t *metadata, const std::uint64_t generation):
      _metadata {metadata},
      _generation {generation} {
  }

  wgc_frame_record_t::~wgc_frame_record_t() {
    UnmapViewOfFile(_metadata);
  }

  bool wgc_frame_record_t::read(std::uint64_t &frame_id, std::uint64_t &frame_qpc) const {
    frame_metadata_snapshot_t snapshot;
    if (!read_frame_metadata_snapshot(_metadata, snapshot)) {
      return false;
    }

    frame_id = static_cast<std::uint64_t>(snapshot.frame_id);
    frame_qpc = static_cast<std::uint64_t>(snapshot.frame_qpc);
    return true;
  }

  void note_wgc_desktop_switch() {
    record_recent_wgc_desktop_switch();
  }

  bool recent_wgc_desktop_switch_grace_active() {
    const auto last_switch_us = g_last_wgc_desktop_switch_us.load(std::memory_order_relaxed);
    if (last_switch_us == 0) {
      return false;
    }

    return (now_steady_us() - last_switch_us) <
           std::chrono::duration_cast<std::chrono::microseconds>(kRecentDesktopSwitchGrace).count();
  }

  ipc_session_t::~ipc_session_t() {
    // Best-effort shutdown. Avoid throwing from a destructor.
    try {
      _initialized = false;
      _force_reinit = true;

      // Flush any pending work on the capture device before tearing down shared resources.
      if (_device) {
        winrt::com_ptr<ID3D11DeviceContext> ctx;
        _device->GetImmediateContext(ctx.put());
        if (ctx) {
          ctx->Flush();
        }
      }

      {
        const std::scoped_lock lock(_pipe_mutex);
        if (_pipe) {
          BOOST_LOG(debug) << "WGC IPC teardown: host stopping control pipe";
          _pipe->stop();
          _pipe.reset();
        }
      }

      if (_frame_metadata) {
        UnmapViewOfFile(_frame_metadata);
        _frame_metadata = nullptr;
      }

      _shared_texture = nullptr;
      _shared_texture_handle.close();
      _frame_record.reset();
      _keyed_mutex = nullptr;
      _frame_ready_event.close();
      _frame_metadata_mapping.close();

      stop_helper_process();
    } catch (...) {
      // Intentionally swallow all exceptions.
    }
  }

  void ipc_session_t::handle_desktop_switch_message(std::span<const uint8_t> msg) {
    if (msg.size() == 1 && msg[0] == SECURE_DESKTOP_MSG) {
      record_recent_wgc_desktop_switch();
      BOOST_LOG(info) << "WGC helper reported a desktop switch; forcing capture reinit and preferring DXGI fallback";
      _should_swap_to_dxgi = true;
    }
  }

  int ipc_session_t::init(const ::video::config_t &config, std::string_view display_name, ID3D11Device *device, bool advanced_color_capture) {
    _process_helper = std::make_unique<ProcessHandler>();
    _config = config;
    _display_name = display_name;
    _device.copy_from(device);
    _advanced_color_capture = advanced_color_capture;
    _activity_admission_fps = wgc_initial_activity_admission_fps(_config);
    return 0;
  }

  bool ipc_session_t::probe_first_frame(std::chrono::steady_clock::time_point deadline, UINT expected_width, UINT expected_height) {
    _probe_deadline = deadline;
    initialize_if_needed(deadline);
    const auto usable = [this] {
      return is_initialized() && !stop_requested() && !should_reinit() && !should_swap_to_dxgi();
    };
    const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    // Both snapshot paths reinitialize on a size change during helper setup.
    D3D11_TEXTURE2D_DESC desc {};
    if (!usable() || !peek_shared_texture_desc(desc) || desc.Width != expected_width || desc.Height != expected_height) {
      return false;
    }
    // The helper can publish its first frame before the texture is mapped.
    // In that case setup has already recorded its frame ID.
    return remaining.count() > 0 &&
           (_last_frame_id != 0 || wait_for_frame(remaining) == capture_e::ok) &&
           usable() && std::chrono::steady_clock::now() < deadline;
  }

  void ipc_session_t::initialize_if_needed(std::optional<std::chrono::steady_clock::time_point> startup_deadline) {
    auto startup_timeout_ms = [&](int timeout_ms) {
      if (!startup_deadline) {
        return timeout_ms;
      }
      const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(*startup_deadline - std::chrono::steady_clock::now());
      return static_cast<int>(std::clamp<std::int64_t>(remaining.count(), 0, timeout_ms));
    };
    if (stop_requested() || !startup_timeout_ms(1)) {
      return;
    }

    // Fast path: already successfully initialized
    if (_initialized) {
      return;
    }

    // Attempt to become the initializing thread
    bool expected = false;
    if (!_initializing.compare_exchange_strong(expected, true)) {
      // Another thread is initializing; wait until it finishes (either success or failure)
      while (_initializing) {
        if (stop_requested() || !startup_timeout_ms(1)) {
          return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      return;  // After wait, either initialized is true (success) or false (failure); caller can retry later
    }

    // We are the initializing thread now. Ensure we clear the flag on all exit paths.
    auto clear_initializing = util::fail_guard([this]() {
      _initializing = false;
    });

    // Check if properly initialized via init() first
    if (!_process_helper) {
      BOOST_LOG(debug) << "Cannot initialize_if_needed without prior init()";
      _initialized = false;
      return;
    }

    // Reset success flag before attempting
    _initialized = false;
    _sent_cursor_visible.reset();

    {
      const std::scoped_lock lock(_pipe_mutex);
      if (_pipe) {
        _pipe->stop();
        _pipe.reset();
      }
    }
    if (_frame_metadata) {
      UnmapViewOfFile(_frame_metadata);
      _frame_metadata = nullptr;
    }
    _frame_ready_event.close();
    _frame_metadata_mapping.close();
    _shared_texture = nullptr;
    _shared_texture_handle.close();
    _frame_record.reset();
    _keyed_mutex = nullptr;
    _last_frame_id = 0;
    _frame_qpc = 0;
    _force_reinit = false;
    _should_swap_to_dxgi = false;

    // Ensure previous helper is fully stopped before restarting. This avoids overlapping D3D11 allocations
    // across rapid re-inits that have been observed to destabilize the NVIDIA driver stack.
    stop_helper_process();

    // Give the driver a brief window to release resources if we just tore down.
    if (_last_helper_stop.time_since_epoch().count() != 0) {
      auto since_stop = std::chrono::steady_clock::now() - _last_helper_stop;
      if (since_stop < std::chrono::milliseconds(200)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200) - since_stop);
      }
    }

    // Flush any pending work on the capture device before creating a new shared texture.
    if (_device) {
      winrt::com_ptr<ID3D11DeviceContext> ctx;
      _device->GetImmediateContext(ctx.put());
      if (ctx) {
        ctx->Flush();
      }
    }

    // Get the directory of the main executable (Unicode-safe)
    std::wstring exePathBuffer(MAX_PATH, L'\0');
    GetModuleFileNameW(nullptr, exePathBuffer.data(), MAX_PATH);
    exePathBuffer.resize(wcslen(exePathBuffer.data()));
    std::filesystem::path mainExeDir = std::filesystem::path(exePathBuffer).parent_path();
    std::string pipe_guid = generate_guid();

    auto on_message = [this](std::span<const uint8_t> msg) {
      if (msg.size() == 1) {
        handle_desktop_switch_message(msg);
      }
    };

    auto on_error = [](const std::string &err) {
      BOOST_LOG(error) << "Pipe error: " << err.c_str();
    };

    auto on_broken_pipe = [this]() {
      BOOST_LOG(warning) << "Broken pipe detected, forcing re-init";
      _force_reinit = true;
    };

    auto anon_connector = std::make_unique<AnonymousPipeFactory>();

    auto control_pipe = anon_connector->create_server(pipe_guid, [this]() { return stop_requested(); });
    if (!control_pipe) {
      BOOST_LOG(error) << "IPC pipe setup failed for WGC session; aborting";
      return;
    }

    std::filesystem::path exe_path = mainExeDir / L"tools" / L"sunshine_wgc_capture.exe";
    std::wstring arguments = platf::from_utf8(pipe_guid);

    if (!_process_helper->start(exe_path.wstring(), arguments)) {
      auto err = GetLastError();
      BOOST_LOG(error) << "Failed to start sunshine_wgc_capture executable at: " << exe_path.wstring()
                       << " (error code: " << err << ")";
      return;
    }

    if (stop_requested()) {
      return;
    }

    if (const auto timeout_ms = startup_timeout_ms(5000); timeout_ms > 0) {
      control_pipe->wait_for_client_connection(timeout_ms);
    }
    if (stop_requested()) {
      return;
    }

    if (!control_pipe->is_connected()) {
      BOOST_LOG(error) << "Helper failed to connect to control pipe within timeout";
      _process_helper->terminate();
      return;
    }

    // Send config data to helper process
    config_data_t config_data = {};
    // `dynamicRange` also carries the Main10 bit-depth request for preferred
    // 10-bit SDR streams. The WGC helper uses this field only to choose an
    // HDR-capable FP16 capture pool, so do not let SDR Main10 select that
    // different capture path. `force_sdr` is an explicit HDR-off override, so
    // it must suppress the HDR pool too; every other effective-HDR predicate
    // in the tree excludes both flags.
    config_data.dynamic_range = _config.dynamicRange && !_config.prefer_sdr_10bit && !_config.force_sdr;
    config_data.advanced_color_capture = _advanced_color_capture ? 1u : 0u;
    config_data.log_level = config::sunshine.min_log_level;
    config_data.min_update_interval_100ns = wgc_min_update_interval_100ns(_config);
    config_data.target_fps = wgc_target_fps(_config);
    config_data.flags = wgc_ipc_flags(_config);
    if (!_cursor_visible) {
      config_data.flags |= WGC_IPC_FLAG_HIDE_CURSOR;
    }
    config_data.initial_frame_buffer_size = wgc_initial_frame_buffer_size();
    config_data.max_frame_buffer_size = wgc_max_frame_buffer_size(_config);
    config_data.activity_admission_fps = _activity_admission_fps.load(std::memory_order_relaxed);

    // Convert display_name (std::string) to wchar_t[32]
    if (!_display_name.empty()) {
      std::wstring wdisplay_name(_display_name.begin(), _display_name.end());
      wcsncpy_s(config_data.display_name, wdisplay_name.c_str(), 31);
      config_data.display_name[31] = L'\0';
    } else {
      config_data.display_name[0] = L'\0';
    }

    // We need to make sure helper uses the same adapter for now.
    // This won't be a problem in future versions when we add support for cross adapter capture.
    // But for now, it is required that we use the exact same one.
    if (_device) {
      try_get_adapter_luid(config_data.adapter_luid);
    } else {
      BOOST_LOG(warning) << "No D3D11 device available, helper will use default adapter";
      memset(&config_data.adapter_luid, 0, sizeof(LUID));
    }

    auto config_span = std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(&config_data), sizeof(config_data_t));
    if (stop_requested()) {
      return;
    }
    const auto send_timeout_ms = startup_timeout_ms(5000);
    if (send_timeout_ms == 0 || !control_pipe->send(config_span, send_timeout_ms)) {
      if (stop_requested()) {
        return;
      }
      BOOST_LOG(error) << "Failed to send configuration data to helper process";
      _process_helper->terminate();
      return;
    }

    if (stop_requested()) {
      return;
    }

    const auto handle_wait_start = std::chrono::steady_clock::now();
    auto deadline = handle_wait_start + kHelperHandleWaitTimeout;
    if (startup_deadline) {
      deadline = std::min(deadline, *startup_deadline);
    }
    auto next_progress_log = handle_wait_start + kHelperHandleProgressInterval;
    std::array<uint8_t, sizeof(shared_handle_data_t)> control_buffer {};
    bool handle_received = false;
    bool timed_out_waiting = false;
    bool helper_exited = false;
    DWORD helper_exit_code = 0;

    while (!handle_received) {
      if (stop_requested()) {
        return;
      }
      auto now = std::chrono::steady_clock::now();
      if (now >= deadline) {
        timed_out_waiting = true;
        break;
      }

      if (HANDLE helper_process = _process_helper ? _process_helper->get_process_handle() : nullptr) {
        const DWORD wait_result = WaitForSingleObject(helper_process, 0);
        if (wait_result == WAIT_OBJECT_0) {
          helper_exited = true;
          GetExitCodeProcess(helper_process, &helper_exit_code);
          break;
        }
      }

      if (now >= next_progress_log) {
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - handle_wait_start).count();
        BOOST_LOG(warning) << "Still waiting for WGC helper shared handles after " << elapsed_ms
                           << "ms; helper startup may be delayed by system load.";
        next_progress_log = now + kHelperHandleProgressInterval;
      }

      const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
      const int wait_ms = std::max(1, static_cast<int>(remaining.count()));

      size_t bytes_read = 0;
      auto result = control_pipe->receive(
        std::span<uint8_t>(control_buffer.data(), control_buffer.size()),
        bytes_read,
        std::min(wait_ms, 250)
      );

      if (stop_requested()) {
        return;
      }

      if (result == PipeResult::Success) {
        if (bytes_read == sizeof(shared_handle_data_t)) {
          shared_handle_data_t handle_data {};
          memcpy(&handle_data, control_buffer.data(), sizeof(handle_data));
          if (setup_shared_resources_from_shared_handles(handle_data)) {
            handle_received = true;
          } else {
            break;
          }
        } else if (bytes_read == 1) {
          handle_desktop_switch_message(std::span<const uint8_t>(control_buffer.data(), 1));
        } else if (bytes_read > 0) {
          BOOST_LOG(warning) << "Ignoring unexpected control payload (" << bytes_read << " bytes) while waiting for shared handle";
        }
      } else if (result == PipeResult::Timeout) {
        continue;
      } else if (result == PipeResult::BrokenPipe) {
        BOOST_LOG(warning) << "Broken pipe while waiting for handle data from helper process";
        break;
      } else {
        BOOST_LOG(error) << "Control pipe receive failed while waiting for handle data (state=" << static_cast<int>(result) << ')';
        break;
      }
    }

    if (!handle_received) {
      if (helper_exited) {
        BOOST_LOG(error) << "WGC helper exited before sending shared handle data (exit_code=" << helper_exit_code << ')';
      }
      if (timed_out_waiting) {
        BOOST_LOG(error) << "Timed out waiting for handle data from helper process ("
                         << std::chrono::duration_cast<std::chrono::seconds>(kHelperHandleWaitTimeout).count() << "s)";
      }
      BOOST_LOG(error) << "Failed to receive handle data from WGC helper process.";
      _process_helper->terminate();
      return;
    }

    auto cleanup_on_failure = util::fail_guard([this]() {
      {
        const std::scoped_lock lock(_pipe_mutex);
        if (_pipe) {
          _pipe->stop();
          _pipe.reset();
        }
      }
      if (_frame_metadata) {
        UnmapViewOfFile(_frame_metadata);
        _frame_metadata = nullptr;
      }
      _shared_texture = nullptr;
      _shared_texture_handle.close();
      _frame_record.reset();
      _keyed_mutex = nullptr;
      _frame_ready_event.close();
      _frame_metadata_mapping.close();
      if (_process_helper) {
        _process_helper->terminate();
      }
    });

    {
      const std::scoped_lock lock(_pipe_mutex);
      _pipe = std::make_unique<AsyncNamedPipe>(std::move(control_pipe));
      if (!_pipe->start(on_message, on_error, on_broken_pipe)) {
        BOOST_LOG(error) << "Failed to start AsyncNamedPipe for helper communication";
        return;
      }
    }

    cleanup_on_failure.disable();
    _sent_cursor_visible = (config_data.flags & WGC_IPC_FLAG_HIDE_CURSOR) == 0;
    {
      const std::scoped_lock lock(_pipe_mutex);
      _initialized = true;
      const auto desired_fps = _activity_admission_fps.load(std::memory_order_relaxed);
      if (desired_fps != config_data.activity_admission_fps) {
        const activity_admission_data_t update {
          .magic = WGC_ACTIVITY_ADMISSION_MESSAGE_MAGIC,
          .admission_fps = desired_fps,
        };
        if (!_pipe || !_pipe->send(std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(&update), sizeof(update)))) {
          _force_reinit = true;
        }
      }
    }
  }

  bool ipc_session_t::set_cursor_visible(const bool visible) {
    _cursor_visible = visible;
    if (stop_requested()) {
      return false;
    }
    if (!_initialized) {
      return true;  // initialize_if_needed() includes the latest state in config.
    }
    if (_sent_cursor_visible == visible) {
      return true;
    }

    const cursor_visibility_data_t update {
      .magic = WGC_CURSOR_VISIBILITY_MESSAGE_MAGIC,
      .visible = visible ? 1u : 0u,
    };
    const std::scoped_lock lock(_pipe_mutex);
    if (!_pipe || !_pipe->send(std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(&update), sizeof(update)))) {
      _force_reinit = true;
      return false;
    }
    _sent_cursor_visible = visible;
    return true;
  }

  bool ipc_session_t::set_activity_admission_fps(const int fps) {
    if (fps <= 0) {
      return false;
    }
    _activity_admission_fps.store(fps, std::memory_order_relaxed);
    if (stop_requested()) {
      return false;
    }

    const std::scoped_lock lock(_pipe_mutex);
    if (!_initialized) {
      return true;
    }

    const activity_admission_data_t update {
      .magic = WGC_ACTIVITY_ADMISSION_MESSAGE_MAGIC,
      .admission_fps = fps,
    };
    if (!_pipe || !_pipe->send(std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(&update), sizeof(update)))) {
      _force_reinit = true;
      return false;
    }
    return true;
  }

  capture_e ipc_session_t::wait_for_frame(std::chrono::milliseconds timeout) {
    if (!_frame_ready_event || !_frame_metadata) {
      return capture_e::error;
    }

    auto has_new_frame = [&]() -> bool {
      frame_metadata_snapshot_t snapshot;
      return read_frame_metadata_snapshot(_frame_metadata, snapshot) && snapshot.frame_id > _last_frame_id;
    };

    // The auto-reset event is a wakeup hint, not the frame predicate. With split wait/lock,
    // Sunshine can wait for an encoder image after the event fires while the helper publishes
    // a newer frame. In that case, lock_frame() consumes the newer metadata, and the older
    // event can become stale. Always check metadata before and after waiting.
    if (has_new_frame()) {
      return capture_e::ok;
    }

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
      DWORD wait_ms = 0;
      if (timeout.count() > 0) {
        const auto remaining = deadline - std::chrono::steady_clock::now();
        if (remaining <= std::chrono::milliseconds::zero()) {
          return has_new_frame() ? capture_e::ok : capture_e::timeout;
        }
        wait_ms = static_cast<DWORD>(std::min<int64_t>(
          std::chrono::duration_cast<std::chrono::milliseconds>(remaining).count(),
          INFINITE - 1
        ));
        wait_ms = std::max<DWORD>(1, wait_ms);
      }

      const DWORD wait_result = WaitForSingleObject(_frame_ready_event.get(), wait_ms);
      if (wait_result == WAIT_TIMEOUT) {
        return has_new_frame() ? capture_e::ok : capture_e::timeout;
      }

      if (wait_result != WAIT_OBJECT_0) {
        BOOST_LOG(warning) << "Frame-ready event wait failed (" << GetLastError() << "); forcing re-init";
        _force_reinit = true;
        _initialized = false;
        return capture_e::reinit;
      }

      if (has_new_frame()) {
        return capture_e::ok;
      }

      // Consumed a stale auto-reset signal. With a poll-style wait, report timeout.
      if (timeout.count() <= 0) {
        return capture_e::timeout;
      }
    }
  }

  bool ipc_session_t::try_get_adapter_luid(LUID &luid_out) {
    luid_out = {};

    if (!_device) {
      BOOST_LOG(warning) << "_device was null; default adapter will be used";
      return false;
    }

    winrt::com_ptr<IDXGIDevice> dxgi_device = _device.try_as<IDXGIDevice>();
    if (!dxgi_device) {
      BOOST_LOG(warning) << "try_as<IDXGIDevice>() failed; default adapter will be used";
      return false;
    }

    winrt::com_ptr<IDXGIAdapter> adapter;
    HRESULT hr = dxgi_device->GetAdapter(adapter.put());
    if (FAILED(hr) || !adapter) {
      BOOST_LOG(warning) << "GetAdapter() failed; default adapter will be used";
      return false;
    }

    DXGI_ADAPTER_DESC desc {};
    hr = adapter->GetDesc(&desc);
    if (FAILED(hr)) {
      BOOST_LOG(warning) << "GetDesc() failed; default adapter will be used";
      return false;
    }

    luid_out = desc.AdapterLuid;
    set_last_wgc_adapter_luid(luid_out, _display_name);
    return true;
  }

  capture_e ipc_session_t::acquire(std::chrono::milliseconds timeout, winrt::com_ptr<ID3D11Texture2D> &gpu_tex_out, uint64_t &frame_qpc_out) {
    const auto wait_start = std::chrono::steady_clock::now();
    auto wait_status = wait_for_frame(timeout);
    const auto event_wait = std::chrono::steady_clock::now() - wait_start;
    if (wait_status != capture_e::ok) {
      return wait_status;
    }

    auto status = lock_frame(gpu_tex_out, frame_qpc_out);
    if (status != capture_e::ok) {
      return status;
    }

    const auto frame_count = _frames_acquired.load(std::memory_order_relaxed);
    const auto event_wait_ms = std::chrono::duration<double, std::milli>(event_wait).count();
    const bool slow_event_wait = event_wait_ms > 5.0 && timeout.count() == 0;
    if (slow_event_wait) {
      _slow_event_waits.fetch_add(1, std::memory_order_relaxed);
    }
    if (frame_count == 1 || frame_count % 600 == 0 || slow_event_wait) {
      BOOST_LOG(debug) << "WGC IPC acquire timing: frame=" << frame_count
                       << " event_wait_ms=" << event_wait_ms
                       << " frame_id=" << _last_frame_id
                       << " slow_event_waits=" << _slow_event_waits.load(std::memory_order_relaxed)
                       << " slow_mutex_waits=" << _slow_mutex_waits.load(std::memory_order_relaxed);
    }

    return capture_e::ok;
  }

  capture_e ipc_session_t::lock_frame(winrt::com_ptr<ID3D11Texture2D> &gpu_tex_out, uint64_t &frame_qpc_out) {
    // Additional validation: ensure required resources are available
    if (!_shared_texture || !_keyed_mutex) {
      BOOST_LOG(debug) << "Capture restart request: source=wgc-ipc reason=missing-frame-resources texture="
                       << static_cast<bool>(_shared_texture) << " mutex=" << static_cast<bool>(_keyed_mutex);
      _force_reinit = true;
      _initialized = false;
      return capture_e::reinit;
    }

    const auto mutex_wait_start = std::chrono::steady_clock::now();
    HRESULT hr = _keyed_mutex->AcquireSync(0, 3000);
    const auto mutex_wait = std::chrono::steady_clock::now() - mutex_wait_start;

    if (hr == WAIT_ABANDONED) {
      BOOST_LOG(error) << "Helper process abandoned the keyed mutex, implying it may have crashed or was forcefully terminated.";
      _should_swap_to_dxgi = false;  // Don't swap to DXGI, just reinit
      _force_reinit = true;
      _initialized = false;

      // If WAIT_ABANDONED implies ownership, release immediately to avoid leaving the mutex held.
      (void) _keyed_mutex->ReleaseSync(0);
      return capture_e::reinit;
    }

    if (hr == WAIT_TIMEOUT) {
      BOOST_LOG(error) << "Timed out waiting for keyed mutex; forcing re-init";
      _force_reinit = true;
      _initialized = false;
      return capture_e::reinit;
    }

    if (hr != S_OK) {
      BOOST_LOG(error) << "Failed to acquire keyed mutex [0x"sv << util::hex(hr).to_string_view() << "]; forcing re-init";
      _force_reinit = true;
      _initialized = false;
      return capture_e::reinit;
    }

    // The helper publishes metadata while holding this keyed mutex and signals
    // the frame-ready event after releasing it. After acquiring the mutex here,
    // the metadata snapshot and shared texture contents refer to the latest frame.
    frame_metadata_snapshot_t snapshot;
    if (!read_frame_metadata_snapshot(_frame_metadata, snapshot)) {
      (void) _keyed_mutex->ReleaseSync(0);
      return capture_e::timeout;
    }

    if (snapshot.frame_id <= _last_frame_id) {
      (void) _keyed_mutex->ReleaseSync(0);
      return capture_e::timeout;
    }

    _last_frame_id = snapshot.frame_id;
    _frame_qpc = static_cast<uint64_t>(snapshot.frame_qpc);

    // If the helper signaled again while the consumer was waiting for an encoder image
    // before taking the keyed mutex, that signal is now stale because we just consumed
    // the latest metadata while the helper is blocked from publishing another frame.
    while (WaitForSingleObject(_frame_ready_event.get(), 0) == WAIT_OBJECT_0) {
    }

    const auto frame_count = _frames_acquired.fetch_add(1, std::memory_order_relaxed) + 1;
    const auto mutex_wait_ms = std::chrono::duration<double, std::milli>(mutex_wait).count();
    const bool sampled_frame = frame_count == 1 || frame_count % 600 == 0;
    const bool slow_mutex_wait = mutex_wait_ms > 1.0;
    if (slow_mutex_wait) {
      _slow_mutex_waits.fetch_add(1, std::memory_order_relaxed);
    }
    if (sampled_frame || slow_mutex_wait) {
      BOOST_LOG(debug) << "WGC IPC lock timing: frame=" << frame_count
                       << " mutex_wait_ms=" << mutex_wait_ms
                       << " frame_id=" << _last_frame_id
                       << " slow_mutex_waits=" << _slow_mutex_waits.load(std::memory_order_relaxed);
    }

    // Set output parameters
    gpu_tex_out = _shared_texture;
    frame_qpc_out = _frame_qpc;

    return capture_e::ok;
  }

  capture_e ipc_session_t::claim_latest_frame(uint64_t &frame_id_out, uint64_t &frame_qpc_out) {
    if (!_shared_texture || !_frame_metadata) {
      _force_reinit = true;
      _initialized = false;
      return capture_e::reinit;
    }

    // The helper publishes metadata with a sequence lock, so a consistent
    // snapshot can be read without the keyed mutex.
    frame_metadata_snapshot_t snapshot;
    if (!read_frame_metadata_snapshot(_frame_metadata, snapshot) || snapshot.frame_id <= _last_frame_id) {
      return capture_e::timeout;
    }

    _last_frame_id = snapshot.frame_id;
    _frame_qpc = static_cast<uint64_t>(snapshot.frame_qpc);
    // Any pending wakeup refers to a frame at or before the one just claimed.
    while (WaitForSingleObject(_frame_ready_event.get(), 0) == WAIT_OBJECT_0) {
    }
    _frames_acquired.fetch_add(1, std::memory_order_relaxed);

    frame_id_out = static_cast<uint64_t>(_last_frame_id);
    frame_qpc_out = _frame_qpc;
    return capture_e::ok;
  }

  void ipc_session_t::release() {
    if (_keyed_mutex) {
      const HRESULT hr = _keyed_mutex->ReleaseSync(0);
      if (FAILED(hr)) {
        BOOST_LOG(warning) << "Failed to release keyed mutex [0x"sv << util::hex(hr).to_string_view() << ']';
      }
    }
  }

  bool ipc_session_t::setup_shared_resources_from_shared_handles(const shared_handle_data_t &handle_data) {
    if (!_device) {
      BOOST_LOG(error) << "No D3D11 device available for WGC shared-resource setup";
      return false;
    }

    if (!handle_data.texture_handle || handle_data.texture_handle == INVALID_HANDLE_VALUE ||
        !handle_data.frame_event_handle || handle_data.frame_event_handle == INVALID_HANDLE_VALUE ||
        !handle_data.frame_metadata_handle || handle_data.frame_metadata_handle == INVALID_HANDLE_VALUE) {
      BOOST_LOG(error) << "Invalid WGC shared handle data provided";
      return false;
    }

    // Get the helper process handle to duplicate from
    HANDLE helper_process_handle = _process_helper->get_process_handle();
    if (!helper_process_handle) {
      BOOST_LOG(error) << "Failed to get helper process handle for duplication";
      return false;
    }

    // Duplicate handles from the helper process into this process. We copy from
    // the helper because it runs at a lower integrity level.
    auto duplicate_helper_handle = [&](HANDLE source, const char *name) -> winrt::handle {
      HANDLE duplicated = nullptr;
      if (!DuplicateHandle(
            helper_process_handle,
            source,
            GetCurrentProcess(),
            &duplicated,
            0,
            FALSE,
            DUPLICATE_SAME_ACCESS
          )) {
        BOOST_LOG(error) << "Failed to duplicate WGC " << name << " handle from helper process: " << GetLastError();
        return {};
      }

      return winrt::handle {duplicated};
    };

    auto duplicated_texture_handle = duplicate_helper_handle(handle_data.texture_handle, "texture");
    auto duplicated_event_handle = duplicate_helper_handle(handle_data.frame_event_handle, "frame event");
    auto duplicated_metadata_handle = duplicate_helper_handle(handle_data.frame_metadata_handle, "frame metadata");
    if (!duplicated_texture_handle || !duplicated_event_handle || !duplicated_metadata_handle) {
      return false;
    }

    auto device1 = _device.try_as<ID3D11Device1>();
    if (!device1) {
      BOOST_LOG(error) << "Failed to get ID3D11Device1 interface for duplicated handle";
      return false;
    }

    winrt::com_ptr<IUnknown> unknown;
    HRESULT hr = device1->OpenSharedResource1(duplicated_texture_handle.get(), __uuidof(IUnknown), winrt::put_abi(unknown));
    if (FAILED(hr) || !unknown) {
      BOOST_LOG(error) << "Failed to open shared texture from duplicated handle: 0x" << std::hex << hr << " (decimal: " << std::dec << (int32_t) hr << ")";
      return false;
    }

    winrt::com_ptr<ID3D11Texture2D> texture;
    hr = unknown->QueryInterface(__uuidof(ID3D11Texture2D), texture.put_void());
    if (FAILED(hr) || !texture) {
      BOOST_LOG(error) << "Failed to query ID3D11Texture2D from shared resource: 0x" << std::hex << hr << " (decimal: " << std::dec << (int32_t) hr << ")";
      return false;
    }

    // Verify texture properties
    D3D11_TEXTURE2D_DESC desc;
    texture->GetDesc(&desc);
    if (desc.Width != handle_data.width || desc.Height != handle_data.height) {
      BOOST_LOG(warning) << "Shared texture size mismatch (expected " << handle_data.width << "x" << handle_data.height
                         << ", got " << desc.Width << "x" << desc.Height << ")";
    }

    auto *metadata = static_cast<frame_metadata_t *>(MapViewOfFile(
      duplicated_metadata_handle.get(),
      FILE_MAP_READ,
      0,
      0,
      sizeof(frame_metadata_t)
    ));
    if (!metadata) {
      BOOST_LOG(error) << "Failed to map WGC frame metadata view: " << GetLastError();
      return false;
    }

    auto metadata_guard = util::fail_guard([&]() {
      UnmapViewOfFile(metadata);
    });

    auto frame_record = wgc_frame_record_t::open(duplicated_metadata_handle.get());
    if (!frame_record) {
      return false;
    }

    _shared_texture = texture;
    _width = handle_data.width;
    _height = handle_data.height;

    // Get keyed mutex interface for synchronization
    _keyed_mutex = _shared_texture.try_as<IDXGIKeyedMutex>();
    if (!_keyed_mutex) {
      BOOST_LOG(error) << "Failed to get keyed mutex interface from shared texture";
      _shared_texture = nullptr;
      _shared_texture_handle.close();
      return false;
    }

    _frame_ready_event = std::move(duplicated_event_handle);
    _frame_metadata_mapping = std::move(duplicated_metadata_handle);
    _shared_texture_handle = std::move(duplicated_texture_handle);
    _frame_metadata = metadata;
    _frame_record = std::move(frame_record);
    frame_metadata_snapshot_t snapshot;
    _last_frame_id = read_frame_metadata_snapshot(_frame_metadata, snapshot) ? snapshot.frame_id : 0;
    metadata_guard.disable();
    return true;
  }

  void ipc_session_t::stop_helper_process() {
    if (!_process_helper) {
      return;
    }

    if (!_process_helper->get_process_handle()) {
      return;
    }

    DWORD exit_code = 0;
    _process_helper->terminate();  // best effort
    auto timeout_ms = wgc_policy::helper_stop_timeout_ms;
    if (_probe_deadline) {
      const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(*_probe_deadline - std::chrono::steady_clock::now());
      timeout_ms = static_cast<std::uint32_t>(std::clamp<std::int64_t>(remaining.count(), 0, timeout_ms));
    }
    if (!_process_helper->wait_for(exit_code, timeout_ms)) {
      BOOST_LOG(warning) << "WGC helper did not exit within " << timeout_ms
                         << "ms after termination request; continuing teardown.";
      _process_helper = std::make_unique<ProcessHandler>();
    }
    _last_helper_stop = std::chrono::steady_clock::now();
  }

}  // namespace platf::dxgi
