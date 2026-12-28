#pragma once

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string_view>

namespace platf::session_kwin_capture {
  // Wayland exposes the output name without a DRM card number.
  inline std::optional<std::filesystem::path> unique_drm_connector(
    std::string_view name, const std::filesystem::path &sysfs = "/sys"
  ) {
    std::optional<std::filesystem::path> result;
    std::error_code error;
    for (std::filesystem::directory_iterator it {sysfs / "class/drm", error}, end; !error && it != end; it.increment(error)) {
      const auto entry = it->path().filename().string();
      const auto separator = entry.find('-');
      if (separator == std::string::npos || std::string_view(entry).substr(separator + 1) != name) continue;
      const auto card = entry.substr(0, separator);
      if (!card.starts_with("card") || card.size() == 4 ||
          !std::all_of(card.begin() + 4, card.end(), [](char digit) { return digit >= '0' && digit <= '9'; })) continue;
      const auto path = std::filesystem::canonical(it->path(), error);
      if (error || result || path.filename() != entry || path.parent_path().filename() != card) return {};
      result = path;
    }
    return error ? std::nullopt : result;
  }

  inline bool verified_physical_connector(
    std::string_view name, const std::filesystem::path &card, std::uint32_t id, const std::filesystem::path &sysfs = "/sys"
  ) {
    const auto connector = unique_drm_connector(name, sysfs);
    if (!connector || connector->parent_path() != card) return false;
    std::uint32_t live_id;
    std::string status;
    return (std::ifstream(*connector / "connector_id") >> live_id) && live_id == id &&
           (std::ifstream(*connector / "status") >> status) && status == "connected";
  }

  // Managed output identity additionally requires the broker's DRM device.
  inline std::optional<std::filesystem::path> unique_managed_connector(
    std::string_view name, const std::filesystem::path &sysfs = "/sys"
  ) {
    auto connector = unique_drm_connector(name, sysfs);
    if (connector && connector->parent_path().parent_path() == sysfs / "devices/faux/vibeshine/drm") {
      return connector;
    }
    return std::nullopt;
  }
}
