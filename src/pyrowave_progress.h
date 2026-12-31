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
#include <mutex>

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

    // A queued packet can outlive the session whose raw channel pointer it
    // carries. Only the broadcast worker and teardown take this per-session
    // lock. Capture, encoding and the control loop must never wait on a send.
    [[nodiscard]] std::unique_lock<std::mutex> begin_send() {
      std::unique_lock lock {send_mutex};
      if (sender_closed) {
        return {};
      }
      return lock;
    }

    void close_sender() {
      std::lock_guard lock {send_mutex};
      sender_closed = true;
    }

    // Windows capture reports idle timeouts too. Zero leaves other backends
    // (which may sleep indefinitely on a static desktop) unmonitored.
    void capture_tick() {
      capture_callbacks.fetch_add(1, std::memory_order_relaxed);
    }

    result_e observe(clock::time_point now, std::uint64_t frames_sent) {
      // A successful repeat proves that the encoder and sender are running,
      // but says nothing about the shared capture worker. Start both clocks
      // only after the first send, and allow sparse repeats on the send side.
      const auto callbacks = frames_sent ? capture_callbacks.load(std::memory_order_relaxed) : 0;
      const auto capture_result = capture.observe(now, callbacks, {});
      const auto send_result = sent.observe(now, frames_sent, idle_interval);
      capture_stalled = capture_result != result_e::ok && capture_result >= send_result;
      last_progress = capture_stalled ? capture.last_progress : sent.last_progress;
      return capture_stalled ? capture_result : send_result;
    }

    clock::time_point last_progress {};
    bool capture_stalled = false;

  private:
    struct counter_t {
      clock::time_point last_progress {};
      std::uint64_t last_count = 0;
      bool warned = false;

      result_e observe(clock::time_point now, std::uint64_t count, std::chrono::duration<double> allowance) {
        if (count == 0 || count != last_count) {
          last_count = count;
          last_progress = now;
          warned = false;
          return result_e::ok;
        }
        const auto elapsed = now - last_progress;
        // Allow the WGC helper's 15-second handle handshake during display reinit.
        if (elapsed >= allowance + std::chrono::seconds(30)) {
          return result_e::stop;
        }
        if (!warned && elapsed >= allowance + std::chrono::seconds(5)) {
          warned = true;
          return result_e::warn;
        }
        return result_e::ok;
      }
    };

    std::mutex send_mutex;
    bool sender_closed = false;
    std::atomic<std::uint64_t> capture_callbacks {0};
    counter_t capture;
    counter_t sent;
    std::chrono::duration<double> idle_interval;
  };
}  // namespace pyrowave
