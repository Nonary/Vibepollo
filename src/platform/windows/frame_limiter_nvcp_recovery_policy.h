/**
 * @file src/platform/windows/frame_limiter_nvcp_recovery_policy.h
 * @brief Ownership rule for the NVIDIA Control Panel crash-recovery file.
 */
#pragma once

#include <cstdint>
#include <optional>

namespace platf::frame_limiter_nvcp_recovery_policy {

  struct process_identity {
    bool running = false;
    std::optional<std::uint64_t> start_time = std::nullopt;
  };

  /**
   * Whether a running process should be treated as the recovery file's owner.
   *
   * Creation times distinguish a live owner from a reused PID. When either
   * time is unavailable, a live PID keeps ownership as in older builds.
   */
  inline bool owner_is_alive(std::optional<std::uint64_t> recorded_start_time, const process_identity &process) {
    return process.running &&
           (!recorded_start_time || !process.start_time || *recorded_start_time == *process.start_time);
  }

}  // namespace platf::frame_limiter_nvcp_recovery_policy
