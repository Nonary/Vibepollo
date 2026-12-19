/**
 * @file src/video_capture_qualification.h
 * @brief Match a real captured input to a packet emitted by its owner's encoder.
 */
#pragma once

#include "input_geometry_snapshot.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <vector>

namespace platf {
  enum class capture_route_e : std::uint16_t { direct, session_sdr };

  class capture_qualification_t {
  public:
    virtual ~capture_qualification_t() = default;
    // These notifications run on media threads and must return without waiting for display work.
    virtual std::uint32_t submitted(capture_route_e route) noexcept = 0;
    virtual void encoded(std::uint32_t route_generation) noexcept = 0;
    virtual void cancel() noexcept = 0;
    virtual std::optional<input_geometry_snapshot_t> input_geometry() const { return std::nullopt; }
  };
}

namespace video {
  struct frame_qualification_t {
    std::shared_ptr<platf::capture_qualification_t> owner;
    std::uint32_t route_generation {};
    bool operator==(const frame_qualification_t &) const = default;
    explicit operator bool() const { return owner && route_generation; }

    void encoded() const { owner->encoded(route_generation); }
  };

  inline frame_qualification_t matching_qualification(
    const std::shared_ptr<platf::capture_qualification_t> &owner,
    const std::shared_ptr<platf::capture_qualification_t> &image,
    platf::capture_route_e route
  ) {
    if (!owner || owner != image) return {};
    return {owner, owner->submitted(route)};
  }

  // Only a single session may qualify its transaction. FFmpeg can accept a
  // frame now and return a packet for a different submission, or no packet.
  class submitted_qualifications_t {
  public:
    void submitted(std::int64_t pts, const frame_qualification_t &ticket) {
      if (!ticket || pts < 0) return;
      if (ticket_ != ticket) {
        ticket_ = ticket;
        pending_.clear();
        next_ = 1;
        completed_ = false;
      }
      if (completed_) return;
      if (pending_.size() < max_pending) {
        pending_.push_back(pts);
      } else {
        // Keep the first candidate even across unusually long encoder delays.
        // A driver that drops input without reporting output cannot grow this list.
        pending_[next_] = pts;
        if (++next_ == max_pending) next_ = 1;
      }
    }

    void emitted(std::int64_t pts, bool has_payload) {
      if (!ticket_ || !has_payload || std::find(pending_.begin(), pending_.end(), pts) == pending_.end()) return;
      completed_ = true;
      pending_.clear();
      ticket_.encoded();
    }

  private:
    static constexpr std::size_t max_pending = 256;
    frame_qualification_t ticket_;
    std::vector<std::int64_t> pending_;
    std::size_t next_ = 1;
    bool completed_ = false;
  };
}
