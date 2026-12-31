/**
 * @file src/pyrowave_progress.h
 * @brief Per-session PyroWave video progress observed by the RTSP control thread.
 */
#pragma once

#include "pyrowave_protocol.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>

namespace pyrowave {
  // The shutdown event does not wake the image queue. Preserve the full idle
  // frame interval, but let teardown interrupt even a sub-Hz capture wait.
  template<class Images, class Cancelled>
  auto wait_for_image(Images &images, std::chrono::duration<double, std::milli> remaining, Cancelled cancelled) {
    constexpr auto poll = std::chrono::milliseconds(250);
    while (remaining > poll) {
      auto image = images.pop(poll);
      if (image || !images.running() || cancelled()) {
        return image;
      }
      remaining -= poll;
    }
    return images.pop(remaining);
  }

  struct progress_t {
    using clock = std::chrono::steady_clock;
    enum class result_e { ok, warn, stop };

    static std::shared_ptr<progress_t> create(int format, bool input_only, double minimum_fps) {
      if (format != protocol::BITSTREAM_FORMAT || input_only) {
        return {};
      }
      return std::make_shared<progress_t>(minimum_fps);
    }

    explicit progress_t(double minimum_fps):
        // PyroWave repeats the last image on idle desktops. Fractional minimum
        // rates can deliberately wait many seconds for a new capture.
        idle_interval {minimum_fps > 0 ? 1.0 / minimum_fps : 0.0} {}

    // The video thread publishes only static labels. The control owner samples
    // successful sends independently of the encoder, audio and client pings.
    std::atomic<const char *> stage {"starting capture"};

    result_e observe(clock::time_point now, std::uint64_t frames_sent) {
      if (frames_sent == 0 || frames_sent != last_count) {
        last_count = frames_sent;
        last_progress = now;
        warned = false;
        return result_e::ok;
      }
      const auto elapsed = now - last_progress;
      // Allow the WGC helper's 15-second handle handshake during display reinit.
      if (elapsed >= idle_interval + std::chrono::seconds(30)) {
        return result_e::stop;
      }
      if (!warned && elapsed >= idle_interval + std::chrono::seconds(5)) {
        warned = true;
        return result_e::warn;
      }
      return result_e::ok;
    }

    clock::time_point last_progress {};

  private:
    std::chrono::duration<double> idle_interval;
    std::uint64_t last_count = 0;
    bool warned = false;
  };
}  // namespace pyrowave
