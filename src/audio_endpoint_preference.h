/**
 * @file src/audio_endpoint_preference.h
 * @brief Detects a default render endpoint that is only Windows' fallback.
 *
 * Windows keeps a per-role preference rank for every render endpoint (the
 * `Level:<role>` values under the MMDevices endpoint key). Setting an endpoint
 * as the default gives it the highest rank, and Windows plays through the
 * available endpoint that ranks highest. When the preferred endpoint goes away
 * temporarily, for example the HDMI/DP audio of a monitor in standby, the next
 * endpoint becomes the default, and Windows switches back when the preferred
 * one returns.
 *
 * A stream that starts in that state captures the fallback as the default.
 * Restoring only the fallback ranks it above the preferred endpoint, so Windows
 * no longer switches back. Restoring the fallback and then the preferred
 * endpoint keeps the order the user had: the fallback plays until the preferred
 * endpoint returns.
 */
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace audio::endpoint_preference {
  struct endpoint_t {
    std::wstring id;
    bool active = false;  ///< DEVICE_STATE_ACTIVE: Windows can play through it now.
    bool disabled = false;  ///< DEVICE_STATE_DISABLED: never a candidate.
    std::optional<std::uint64_t> rank;  ///< `Level:<role>`; empty when it could not be read.
  };

  /**
   * @brief Return the endpoint Windows would switch back to for a role, if the
   *        current default only stands in for it.
   *
   * The result is the highest-ranked endpoint when it is not available and
   * ranks strictly above the current default. Anything inconsistent, such as an
   * unreadable rank or an active endpoint ranked above the default, yields no
   * result, so the caller keeps its current behaviour.
   */
  inline std::optional<std::wstring> unavailable_preferred_endpoint(
    const std::vector<endpoint_t> &endpoints,
    const std::wstring &current_default
  ) {
    if (current_default.empty()) {
      return std::nullopt;
    }

    const endpoint_t *current = nullptr;
    const endpoint_t *best = nullptr;
    for (const auto &endpoint : endpoints) {
      if (endpoint.id == current_default) {
        current = &endpoint;
      }
      if (endpoint.disabled || !endpoint.rank || endpoint.id.empty()) {
        continue;
      }
      if (!best || *endpoint.rank > *best->rank) {
        best = &endpoint;
      }
    }

    if (!current || !current->rank || !best || best == current || best->active) {
      return std::nullopt;
    }
    if (*best->rank <= *current->rank) {
      return std::nullopt;
    }
    return best->id;
  }
}  // namespace audio::endpoint_preference
