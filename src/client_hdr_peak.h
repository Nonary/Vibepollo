#pragma once

#include "hdr_request_policy.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <optional>
#include <string_view>

namespace client_hdr_peak {
  enum class source_e { host_profile, calibrated, display_reported };

  struct result_t {
    std::uint32_t peak_nits {};
    source_e source {source_e::display_reported};
  };

  inline std::optional<std::uint32_t> parse_nits(std::string_view value) {
    std::uint32_t parsed {};
    const auto [end, err] = std::from_chars(value.data(), value.data() + value.size(), parsed);
    if (value.empty() || err != std::errc {} || end != value.data() + value.size() || parsed < 1 || parsed > 100000) {
      return std::nullopt;
    }
    return parsed;
  }

  inline std::optional<result_t> resolve(
    bool explicit_override,
    std::optional<std::uint32_t> host_profile_peak,
    bool client_hdr_requested,
    bool effective_hdr_requested,
    std::string_view calibrated,
    std::string_view display_reported
  ) {
    if (explicit_override) return std::nullopt;
    const auto clamped = [](std::uint32_t nits, source_e src) {
      return result_t {std::clamp<std::uint32_t>(nits, 400, 2000), src};
    };
    if (host_profile_peak && *host_profile_peak > 0) return clamped(*host_profile_peak, source_e::host_profile);
    if (!client_hdr_requested || !effective_hdr_requested) return std::nullopt;
    if (auto v = parse_nits(calibrated)) return clamped(*v, source_e::calibrated);
    if (auto v = parse_nits(display_reported)) return clamped(*v, source_e::display_reported);
    return std::nullopt;
  }

  inline rtsp_stream::hdr_request_policy::state_t effective_request(
    bool client_hdr_requested,
    bool client_prefer_sdr_10bit,
    std::optional<bool> app_prefer_sdr_10bit,
    config::video_t::dd_t::hdr_request_override_e base_override,
    std::optional<std::string_view> requested_override = std::nullopt
  ) {
    if (requested_override) {
      using override_e = config::video_t::dd_t::hdr_request_override_e;
      base_override = *requested_override == "force_on" ? override_e::force_on :
                      *requested_override == "force_off" ? override_e::force_off : override_e::automatic;
    }
    return rtsp_stream::hdr_request_policy::apply(
      {client_hdr_requested,
       rtsp_stream::hdr_request_policy::resolve_prefer_10bit_sdr(client_prefer_sdr_10bit, app_prefer_sdr_10bit),
       false},
      base_override
    );
  }
}  // namespace client_hdr_peak
