/**
 * @file src/platform/linux/kmsgrab_framebuffer.h
 * @brief Release GEM handles owned by a captured KMS framebuffer, and track
 * gaps in which the captured output has no framebuffer.
 */
#pragma once

#include "kmsgrab_managed_connector.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

#include <string>

#ifdef SUNSHINE_BUILD_DRM
  #include <drm_fourcc.h>
  #include <vibeshine_drm_uapi.h>
  #include <xf86drmMode.h>
#endif

namespace platf::kms {
  /** Export the last completed primary-plane buffer from the exact managed connector. */
  bool has_completed_frame(const managed_connector_t &target, std::uint32_t width,
                           std::uint32_t height, double refresh_hz, bool hdr_enabled);

#ifdef SUNSHINE_BUILD_DRM
  // WAIT_PRESENT sampled sequence zero after reading the active properties.
  // An idle CRTC may keep the same frame indefinitely. A modeset already
  // published in KMS state must finish in the driver before its frame qualifies.
  inline bool frame_after_settled_configuration(
    const vibeshine_drm_wait_present &observed, const vibeshine_drm_frame &frame
  ) {
    return observed.abi_version == VIBESHINE_DRM_PRESENT_ABI_VERSION &&
           observed.crtc_id == frame.crtc_id && observed.timeout_ms == 0 &&
           observed.reserved[0] == 0 && observed.reserved[1] == 0 &&
           observed.flags == VIBESHINE_DRM_PRESENT_CHANGED && observed.sequence != 0 &&
           observed.timestamp_ns != 0 && frame.sequence >= observed.sequence &&
           frame.timestamp_ns >= observed.timestamp_ns;
  }

  /** Native precision of the high-bit-depth primary formats accepted by the managed driver. */
  constexpr bool high_precision_scanout(std::uint32_t fourcc) {
    switch (fourcc & ~DRM_FORMAT_BIG_ENDIAN) {
      case DRM_FORMAT_XRGB2101010: case DRM_FORMAT_XBGR2101010:
      case DRM_FORMAT_ARGB2101010: case DRM_FORMAT_ABGR2101010:
      case DRM_FORMAT_XRGB16161616: case DRM_FORMAT_XBGR16161616:
      case DRM_FORMAT_ARGB16161616: case DRM_FORMAT_ABGR16161616:
      case DRM_FORMAT_P010: case DRM_FORMAT_P012: case DRM_FORMAT_P016:
        return true;
      default:
        return false;
    }
  }

  inline double mode_refresh_hz(const drmModeModeInfo &mode) {
    if (!mode.htotal || !mode.vtotal) return 0.0;
    // vrefresh in the UAPI mode is a rounded integer. Compare the actual
    // programmed timing so fractional and variable-refresh modes qualify.
    double hz = double(mode.clock) * 1000.0 / mode.htotal / mode.vtotal;
    if (mode.flags & DRM_MODE_FLAG_INTERLACE) hz *= 2.0;
    if (mode.flags & DRM_MODE_FLAG_DBLSCAN) hz /= 2.0;
    return hz / (mode.vscan > 1 ? mode.vscan : 1);
  }
#endif

  template<typename CloseHandle>
  void close_framebuffer_handles(std::span<std::uint32_t> handles, CloseHandle &&close_handle) {
    // GETFB2 can return the same GEM handle for several planes. Handles are
    // not reference-counted: clear every alias before closing the handle once.
    // https://docs.kernel.org/gpu/drm-uapi.html#drm-ioctl-mode-getfb2
    for (std::size_t plane = 0; plane < handles.size(); ++plane) {
      const auto handle = handles[plane];
      if (!handle) {
        continue;
      }
      for (std::size_t alias = plane; alias < handles.size(); ++alias) {
        if (handles[alias] == handle) {
          handles[alias] = 0;
        }
      }
      close_handle(handle);
    }
  }

  /**
   * @brief Tracks gaps in which the captured output has no framebuffer.
   *
   * A modeset, or a compositor reconfiguring its outputs, can clear the
   * framebuffer of the captured plane or CRTC for a moment. Capture holds the
   * last frame through such a gap in the running capture generation, so it
   * does not reinitialize while the output is still reconfiguring.
   *
   * The gap ends the capture generation in either of two ways. When the gap
   * lasts `limit`, the output is not coming back soon (for example, it is
   * off). When a framebuffer returns, the modeset can have changed what
   * `init()` cached: the plane's CRTC, the connector on that CRTC, the CRTC
   * origin, or the compositor's output placement and scale. A framebuffer of
   * the same size does not show that those are unchanged, so capture
   * reinitializes and rebuilds them from the live state.
   */
  class framebuffer_gap_t {
  public:
    using clock = std::chrono::steady_clock;

    /**
     * @brief What capture found for the captured output.
     */
    enum class frame_e {
      acquired,  ///< A framebuffer was read.
      missing,  ///< The output has no framebuffer.
      unreadable,  ///< The output has a framebuffer ID that could not be read.
    };

    /**
     * @brief What capture does for a frame.
     */
    enum class step_e {
      capture,  ///< No gap. Capture the framebuffer.
      skip,  ///< No gap, but the framebuffer could not be read. Skip this frame.
      started,  ///< A gap began. Hold the last frame.
      holding,  ///< The gap continues. Hold the last frame.
      expired,  ///< The gap lasted `limit`. Reinitialize capture.
      recovered,  ///< A framebuffer returned after a gap. Reinitialize capture.
    };

    static constexpr auto limit = std::chrono::seconds(5);

    /**
     * @brief Records what capture found for a frame.
     * @param frame What capture found.
     * @param now The time of the frame.
     * @return What capture does for this frame.
     *
     * Outside a gap, a framebuffer that cannot be read is a transient lookup
     * race and does not start a gap. Inside a gap, it continues the gap, so
     * only a framebuffer that capture read ends the gap as `recovered`.
     */
    step_e observe(frame_e frame, clock::time_point now) {
      if (!start) {
        if (frame == frame_e::acquired) {
          return step_e::capture;
        }
        if (frame == frame_e::unreadable) {
          return step_e::skip;
        }
        start = now;
        last_observation->store(now, std::memory_order_relaxed);
        return step_e::started;
      }
      last_observation->store(now, std::memory_order_relaxed);
      if (frame == frame_e::acquired) {
        start.reset();
        return step_e::recovered;
      }
      if (now - *start >= limit) {
        start.reset();
        return step_e::expired;
      }
      return step_e::holding;
    }

    /**
     * @brief Whether the captured output is in a gap.
     */
    [[nodiscard]] bool active() const {
      return start.has_value();
    }

    void begin_capture() {
      if (!active()) {
        last_observation->store(clock::time_point::min(), std::memory_order_relaxed);
      }
    }

    // Keep the hold visible through the handoff to capture reinitialization.
    [[nodiscard]] std::shared_ptr<const std::atomic<clock::time_point>> progress() const {
      return last_observation;
    }

  private:
    std::optional<clock::time_point> start;
    std::shared_ptr<std::atomic<clock::time_point>> last_observation =
      std::make_shared<std::atomic<clock::time_point>>(clock::time_point::min());
  };
}  // namespace platf::kms
