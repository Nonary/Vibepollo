/** @file Display capability boundary selected by the trusted machine session. */
#pragma once

#include <cstdlib>
#include <string_view>

namespace platf::linux_display {
  inline bool machine_session_backend(std::string_view expected) {
    const auto *machine = std::getenv("VIBEPOLLO_MACHINE_HOST");
    const auto *backend = std::getenv("VIBEPOLLO_SESSION_BACKEND");
    return machine && std::string_view {machine} == "1" && backend && backend == expected;
  }

  inline bool hyprland_kms_session() {
    return machine_session_backend("hyprland-kms");
  }
}  // namespace platf::linux_display
