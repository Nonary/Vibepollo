/**
 * @file src/platform/windows/frame_limiter_nvcp_recovery_policy.h
 * @brief Ownership rule for the NVIDIA Control Panel crash-recovery file.
 */
#pragma once

#include <cstdint>
#include <optional>

namespace platf::frame_limiter_nvcp_recovery_policy {

  /**
   * Whether the process that wrote the recovery file is still running.
   *
   * A running PID is not enough: after a crash and a reboot, Windows often hands
   * the recorded PID to an unrelated process. The owner counts as alive only when
   * the PID is running now and its creation time equals the one stored in the
   * file. A file without a stored creation time cannot prove a live owner.
   *
   * @param recorded_start_time Creation time stored in the recovery file.
   * @param running_start_time Creation time of the process now using that PID,
   *        or empty when no process with that PID is running.
   */
  inline bool owner_is_alive(std::optional<std::uint64_t> recorded_start_time, std::optional<std::uint64_t> running_start_time) {
    return recorded_start_time && running_start_time && *recorded_start_time == *running_start_time;
  }

}  // namespace platf::frame_limiter_nvcp_recovery_policy
