/**
 * @file src/platform/windows/ipc/ipc_session.h
 * @brief Definitions for shared IPC session for WGC capture that can be used by both RAM and VRAM implementations.
 */
#pragma once

// standard includes
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <winsock2.h>
#include <d3d11.h>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>

// local includes
#include "misc_utils.h"
#include "pipes.h"
#include "process_handler.h"
#include "src/utility.h"
#include "src/video.h"

// platform includes
#include <winrt/base.h>

namespace platf::dxgi {

  /**
   * @brief Return whether the recent WGC desktop-switch grace window is still active.
   * @return `true` while DXGI should still be preferred after a helper desktop-switch notification.
   */
  bool recent_wgc_desktop_switch_grace_active();

  /**
   * @brief Record a desktop switch detected outside the helper (e.g. a secure-desktop
   * probe from the main process) so the DXGI-fallback grace window applies.
   */
  void note_wgc_desktop_switch();

  /**
   * @brief Which helper frame the shared WGC texture holds, for encoders that read it directly.
   * @details The helper publishes a frame's id and QPC timestamp while it holds the texture's
   *          keyed mutex, so a reader holding the same mutex gets the id and timestamp of exactly
   *          the pixels it is about to read. The record maps its own view of the helper's metadata,
   *          so images still queued for an encoder stay valid across a session reinit.
   */
  class wgc_frame_record_t {
  public:
    /**
     * @brief Map a read-only view of the helper's frame metadata.
     * @param metadata_mapping The frame metadata mapping duplicated from the helper.
     * @return The record, or nullptr if the view cannot be mapped.
     */
    static std::shared_ptr<wgc_frame_record_t> open(HANDLE metadata_mapping);

    ~wgc_frame_record_t();

    wgc_frame_record_t(const wgc_frame_record_t &) = delete;
    wgc_frame_record_t &operator=(const wgc_frame_record_t &) = delete;

    /**
     * @brief Distinguishes records: a restarted helper starts its frame ids again.
     */
    std::uint64_t generation() const {
      return _generation;
    }

    /**
     * @brief Read the id and QPC timestamp of the frame in the shared texture.
     * @details Call only while holding the shared texture's keyed mutex.
     * @return `true` if a consistent record was read.
     */
    bool read(std::uint64_t &frame_id, std::uint64_t &frame_qpc) const;

  private:
    wgc_frame_record_t(const frame_metadata_t *metadata, std::uint64_t generation);

    const frame_metadata_t *_metadata;
    std::uint64_t _generation;
  };

  /**
   * @brief Shared WGC IPC session encapsulating helper process, control pipe, shared texture and sync primitives.
   * Manages lifecycle & communication with the helper process, duplication of shared textures, keyed mutex
   * coordination and event-driven frame availability signaling for both RAM & VRAM capture paths.
   */
  class ipc_session_t {
  public:
    /**
     * @brief Destructor. Stops the helper process and tears down IPC.
     */
    ~ipc_session_t();

    /**
     * @brief Initialize the IPC session.
     * @param config Video configuration.
     * @param display_name Display name for the session.
     * @param device D3D11 device for shared texture operations (not owned).
     * @param advanced_color_capture True when the target display is already HDR/Advanced Color.
     * @return `0` on success; non-zero otherwise.
     */
    int init(const ::video::config_t &config, std::string_view display_name, ID3D11Device *device, bool advanced_color_capture);

    /**
     * @brief Start the helper process and set up IPC connection if not already initialized.
     * Performs a no-op if already initialized.
     */
    void initialize_if_needed(std::optional<std::chrono::steady_clock::time_point> startup_deadline = std::nullopt);

    bool probe_first_frame(std::chrono::steady_clock::time_point deadline, UINT expected_width, UINT expected_height);

    // Called by the capture owner before initialization and each snapshot.
    // The desired state survives helper restarts; a failed live write requires
    // reinitialization rather than reusing a possibly partial byte-pipe frame.
    bool set_cursor_visible(bool visible);

    // Published by session teardown; it never enters the helper or D3D driver.
    void request_stop() noexcept {
      _stop_requested.store(true, std::memory_order_release);
    }

    bool stop_requested() const noexcept {
      return _stop_requested.load(std::memory_order_acquire);
    }

    /**
     * @brief Acquire the next frame, blocking until available or timeout.
     * @param timeout Maximum time to wait for a frame.
     * @param gpu_tex_out Output ComPtr for the GPU texture (set on success).
     * @param frame_qpc_out Output for the frame QPC timestamp (`0` if unavailable).
     * @return Capture result enum indicating success, timeout, or failure.
     */
    capture_e acquire(std::chrono::milliseconds timeout, winrt::com_ptr<ID3D11Texture2D> &gpu_tex_out, uint64_t &frame_qpc_out);

    /**
     * @brief Wait for a new frame event without taking the shared keyed mutex.
     * @param timeout Maximum time to wait for a frame.
     * @return Capture result enum indicating success, timeout, or failure.
     */
    capture_e wait_for_frame(std::chrono::milliseconds timeout);

    /**
     * @brief Lock the latest shared frame after wait_for_frame() succeeds.
     * @param gpu_tex_out Output ComPtr for the GPU texture (set on success).
     * @param frame_qpc_out Output for the frame QPC timestamp (`0` if unavailable).
     * @return Capture result enum indicating success, timeout, or failure.
     */
    capture_e lock_frame(winrt::com_ptr<ID3D11Texture2D> &gpu_tex_out, uint64_t &frame_qpc_out);

    /**
     * @brief Mark the newest published frame as consumed without taking the keyed mutex.
     * @details Used when the encoder reads the shared texture directly. The encoder's own
     *          keyed-mutex acquire orders its GPU reads after the helper's copy. The helper
     *          can publish again before the encoder locks the texture, so the encoder takes
     *          the frame it actually reads from frame_record() rather than from this claim.
     * @param frame_id_out Output for the claimed frame's id.
     * @param frame_qpc_out Output for the claimed frame's QPC timestamp.
     * @return capture_e::ok if a new frame was claimed, capture_e::timeout otherwise.
     */
    capture_e claim_latest_frame(uint64_t &frame_id_out, uint64_t &frame_qpc_out);

    /**
     * @brief The record of which frame the shared texture holds. Null when not initialized.
     */
    std::shared_ptr<wgc_frame_record_t> frame_record() const {
      return _frame_record;
    }

    /**
     * @brief NT handle of the helper's shared texture, owned by this session.
     * @details Duplicate it before handing it to another owner. Null when not initialized.
     */
    HANDLE shared_texture_handle() const {
      return _shared_texture_handle.get();
    }

    /**
     * @brief The helper's shared texture opened on this session's device.
     */
    winrt::com_ptr<ID3D11Texture2D> shared_texture() const {
      return _shared_texture;
    }

    /**
     * @brief Release the keyed mutex.
     */
    void release();

    /**
     * @brief Check if the session should swap to DXGI due to secure desktop.
     * @return `true` if a swap to DXGI is needed, `false` otherwise.
     */
    bool should_swap_to_dxgi() const {
      return _should_swap_to_dxgi;
    }

    /**
     * @brief Check if the session should be reinitialized due to helper process issues.
     * @return `true` if reinitialization is needed, `false` otherwise.
     */
    bool should_reinit() const {
      return _force_reinit.load();
    }

    /**
     * @brief Get the width of the shared texture.
     * @return Width in pixels.
     */
    UINT width() const {
      return _width;
    }

    /**
     * @brief Get the height of the shared texture.
     * @return Height in pixels.
     */
    UINT height() const {
      return _height;
    }

    /**
     * @brief Check if the IPC session is initialized.
     * @return `true` if initialized, `false` otherwise.
     */
    bool is_initialized() const {
      return _initialized;
    }

    /**
     * Update the helper's latest-frame admission budget without reinitializing
     * WGC or changing the display mode. This is safe from the activity worker.
     */
    bool set_activity_admission_fps(int fps);

    /**
     * @brief Read the static descriptor of the shared texture without acquiring the keyed mutex.
     * The shared texture is created once at session setup and its descriptor never changes for
     * the lifetime of the session, so it is safe to read at any time.
     * @param[out] desc_out Populated on success.
     * @return `true` if the shared texture is available; `false` otherwise.
     */
    bool peek_shared_texture_desc(D3D11_TEXTURE2D_DESC &desc_out) const {
      if (!_shared_texture) {
        return false;
      }
      _shared_texture->GetDesc(&desc_out);
      return true;
    }

  private:
    std::atomic_bool _stop_requested {false};  // This IPC object belongs to one capture generation.

    /**
     * @brief Set up shared texture and frame signaling handles by duplicating them from the helper.
     * @param handle_data Shared handles and texture metadata from the helper process.
     * @return `true` if setup was successful, `false` otherwise.
     */
    bool setup_shared_resources_from_shared_handles(const shared_handle_data_t &handle_data);

    /**
     * @brief Handle a desktop-switch notification from the helper process.
     * @param msg The message data received from the helper process.
     */
    void handle_desktop_switch_message(std::span<const uint8_t> msg);

    /**
     * @brief Retrieve the adapter LUID for the current D3D11 device.
     * @param[out] luid_out Set to the adapter's LUID on success.
     * @return `true` if the adapter LUID was retrieved; `false` otherwise.
     */
    bool try_get_adapter_luid(LUID &luid_out);

    /**
     * @brief Stop the helper process (best effort) and note teardown time.
     */
    void stop_helper_process();

    // --- members ---
    std::unique_ptr<ProcessHandler> _process_helper;  ///< Helper process owner.
    // The activity worker can publish cadence changes while the capture owner
    // tears down or replaces the helper pipe.
    mutable std::mutex _pipe_mutex;
    std::unique_ptr<AsyncNamedPipe> _pipe;  ///< Async control/message pipe.
    winrt::com_ptr<IDXGIKeyedMutex> _keyed_mutex;  ///< Keyed mutex for shared texture.
    winrt::com_ptr<ID3D11Texture2D> _shared_texture;  ///< Shared texture duplicated from helper.
    winrt::handle _shared_texture_handle;  ///< NT handle of the shared texture, for opening on encoder devices.
    winrt::com_ptr<ID3D11Device> _device;  ///< D3D11 device pointer (not owned).
    winrt::handle _frame_ready_event;  ///< Duplicated auto-reset event signaled by the helper per frame.
    winrt::handle _frame_metadata_mapping;  ///< Duplicated shared-memory mapping for frame metadata.
    frame_metadata_t *_frame_metadata = nullptr;  ///< Mapped frame metadata view.
    std::shared_ptr<wgc_frame_record_t> _frame_record;  ///< Frame record handed to images that alias the shared texture.
    LONG64 _last_frame_id {0};  ///< Last frame id consumed from shared metadata.
    uint64_t _frame_qpc {0};  ///< QPC timestamp of latest frame.
    std::atomic<bool> _initializing {false};  ///< True while an initialization attempt is in progress.
    std::atomic<bool> _initialized {false};  ///< True once the most recent initialization attempt succeeded.
    std::atomic<bool> _should_swap_to_dxgi {false};  ///< True if capture should fallback.
    std::atomic<bool> _force_reinit {false};  ///< True if reinit required due to errors.
    std::atomic<uint64_t> _frames_acquired {0};  ///< Count of consumed IPC frames for sampled diagnostics.
    std::atomic<uint64_t> _slow_event_waits {0};  ///< Count of sampled/slow frame-ready waits.
    std::atomic<uint64_t> _slow_mutex_waits {0};  ///< Count of slow keyed mutex waits.
    UINT _width = 0;  ///< Shared texture width.
    UINT _height = 0;  ///< Shared texture height.
    ::video::config_t _config;  ///< Cached video config.
    std::string _display_name;  ///< Display name copy.
    bool _advanced_color_capture = false;  ///< True when target display is already Advanced Color/HDR.
    bool _cursor_visible = true;  ///< Desired WGC inclusion, owned by the capture thread.
    std::optional<bool> _sent_cursor_visible;  ///< Last state sent to this helper generation.
    std::atomic<int> _activity_admission_fps {0};  ///< Latest desired helper admission rate, retained across helper restarts.
    std::chrono::steady_clock::time_point _last_helper_stop {};  ///< Last time we tore down the helper.
    std::optional<std::chrono::steady_clock::time_point> _probe_deadline;  ///< Only set on disposable preflight sessions.
  };

}  // namespace platf::dxgi
