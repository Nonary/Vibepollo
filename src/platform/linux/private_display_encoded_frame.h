/**
 * @file src/platform/linux/private_display_encoded_frame.h
 * @brief Evidence from a negotiated encoder for an exclusive display transaction.
 */
#pragma once

#include "kmsgrab_managed_connector.h"
#include "src/video_capture_qualification.h"

#include <atomic>
#include <limits>

namespace platf::linux_private_display {
  class encoded_frame_gate_t final: public capture_qualification_t {
  public:
    encoded_frame_gate_t(kms::managed_connector_t connector, bool allow_session_sdr):
        source(std::move(connector)), allow_session_sdr(allow_session_sdr) {}

    bool matches(const kms::managed_connector_t &candidate, bool relay) const {
      return source == candidate && (!relay || allow_session_sdr) && !cancelled();
    }
    struct route_proof_t {
      std::uint32_t generation;
      capture_route_e route;
      bool operator==(const route_proof_t &) const = default;
    };

    std::optional<route_proof_t> acknowledged_route() const {
      const auto current = state.load();
      if (current.phase != phase_e::encoded) return {};
      return route_proof_t {current.generation, current.route};
    }
    bool cancelled() const { return state.load().phase == phase_e::cancelled; }

    // Only the owning negotiated encoder calls submitted, after it has
    // matched the exact connector ticket attached to the converted input.
    std::uint32_t submitted(capture_route_e route) noexcept override {
      if (route == capture_route_e::session_sdr && !allow_session_sdr) return 0;
      auto current = state.load();
      for (;;) {
        if (current.phase == phase_e::cancelled || current.phase == phase_e::committed) return 0;
        if (current.generation && current.route == route) return current.generation;
        if (current.generation == std::numeric_limits<std::uint32_t>::max()) return 0;
        const state_t next {current.generation + 1, route, phase_e::pending};
        if (state.compare_exchange_weak(current, next)) return next.generation;
      }
    }
    void encoded(std::uint32_t generation) noexcept override {
      auto expected = state.load();
      if (generation && expected.generation == generation && expected.phase == phase_e::pending) {
        state.compare_exchange_strong(expected, {generation, expected.route, phase_e::encoded});
      }
    }
    bool commit(route_proof_t proof) noexcept {
      state_t expected {proof.generation, proof.route, phase_e::encoded};
      return state.compare_exchange_strong(expected, {proof.generation, proof.route, phase_e::committed});
    }
    void cancel() noexcept override { state.store({0, capture_route_e::direct, phase_e::cancelled}); }

    void update_input_geometry(std::optional<input_geometry_snapshot_t> next) {
      auto snapshot = std::make_shared<input_geometry_snapshot_t>(next.value_or(input_geometry_snapshot_t {}));
      snapshot->valid = next.has_value();
      snapshot->geometry_sequence = ++next_geometry_sequence;
      geometry.store(std::move(snapshot));
    }

    std::optional<input_geometry_snapshot_t> input_geometry() const override {
      if (const auto snapshot = geometry.load()) return *snapshot;
      return std::nullopt;
    }

    const kms::managed_connector_t source;
  private:
    enum class phase_e : std::uint16_t { pending, encoded, committed, cancelled };
    struct state_t {
      std::uint32_t generation;
      capture_route_e route;
      phase_e phase;
    };
    static_assert(sizeof(state_t) == sizeof(std::uint64_t));
    inline static std::atomic_uint64_t next_geometry_sequence {0};
    std::atomic<std::shared_ptr<const input_geometry_snapshot_t>> geometry;
    std::atomic<state_t> state {state_t {0, capture_route_e::direct, phase_e::pending}};
    const bool allow_session_sdr;
  };
}
