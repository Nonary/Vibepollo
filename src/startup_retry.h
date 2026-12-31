/**
 * @file src/startup_retry.h
 * @brief Retry independent startup work until it succeeds or the host stops.
 */
#pragma once

#include <chrono>

namespace startup {
  inline constexpr auto retry_delay = std::chrono::seconds(15);

  template<class Shutdown, class Attempt>
  bool retry(Shutdown &shutdown, Attempt attempt) {
    while (!shutdown.peek()) {
      if (attempt()) return !shutdown.peek();
      if (shutdown.view(retry_delay)) break;
    }
    return false;
  }
}  // namespace startup
