/**
 * @file src/platform/windows/frame_limiter_nvcp.h
 * @brief NVIDIA Control Panel frame limiter provider.
 */
#pragma once

#ifdef _WIN32

namespace platf::frame_limiter_nvcp {

  struct start_result {
    bool frame_limit_applied = false;
    bool settings_applied = false;
    bool recovery_pending = false;
    bool save_failed = false;
    bool vsync_applied = false;
    bool initialization_failed = false;
    bool settings_saved = false;  // DRS committed changes to the profile.
    bool smooth_motion_retry_needed = false;
  };

  enum class frame_limit_state {
    unknown,
    enabled,
    disabled,
  };

  // Report the driver cap state only when recovery is clear and DRS can read it.
  // Report pending recovery even if DRS is unavailable.
  bool is_available(frame_limit_state *frame_limit = nullptr, bool *recovery_pending = nullptr);
  // For a deferred Smooth Motion-only request, discard incomplete changes and signal a retry.
  start_result streaming_start(int fps, bool apply_frame_limit, bool force_frame_limit_off, bool force_vsync_off, bool force_low_latency_off, bool apply_smooth_motion, bool retry_smooth_motion = false);
  // Apply or suppress a cap while preserving overrides already saved for this stream.
  bool retry_frame_limit(int fps, bool apply_frame_limit);
  void streaming_stop();
  void restore_pending_overrides();

}  // namespace platf::frame_limiter_nvcp

#endif  // _WIN32
