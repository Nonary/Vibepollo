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
  };

  enum class frame_limit_state {
    unknown,
    enabled,
    disabled,
  };

  // Report the driver cap state only when recovery is clear and DRS can read it.
  // Report pending recovery even if DRS is unavailable.
  bool is_available(frame_limit_state *frame_limit = nullptr, bool *recovery_pending = nullptr);
  start_result streaming_start(int fps, bool apply_frame_limit, bool force_frame_limit_off, bool force_vsync_off, bool force_low_latency_off, bool apply_smooth_motion);
  void streaming_stop();
  void restore_pending_overrides();

}  // namespace platf::frame_limiter_nvcp

#endif  // _WIN32
