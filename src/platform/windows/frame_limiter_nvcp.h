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
    bool frame_limit_recovery_pending = false;
  };

  // If requested, confirm the driver frame limit is disabled after recovery.
  bool is_available(bool *frame_limit_disabled = nullptr);
  start_result streaming_start(int fps, bool apply_frame_limit, bool force_frame_limit_off, bool force_vsync_off, bool force_low_latency_off, bool apply_smooth_motion);
  void streaming_stop();
  void restore_pending_overrides();

}  // namespace platf::frame_limiter_nvcp

#endif  // _WIN32
