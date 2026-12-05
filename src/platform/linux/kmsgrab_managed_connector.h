/**
 * @file src/platform/linux/kmsgrab_managed_connector.h
 * @brief Identify the connector owned by the machine's virtual display broker.
 */
#pragma once

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

namespace platf::kms {
  struct managed_connector_t {
    std::filesystem::path sysfs_card;
    std::string name;
    std::uint32_t connector_id;

    bool operator==(const managed_connector_t &) const = default;
  };

  // The broker creates the "vibeshine" faux device. Its DRM minor and
  // connector object IDs are assigned by the kernel on each registration.
  inline std::optional<managed_connector_t> find_managed_connector(
    const std::string &name, const std::filesystem::path &sysfs_root = "/sys"
  ) {
    if (name.empty() || name.find('/') != std::string::npos) return std::nullopt;
    const auto broker_drm = sysfs_root / "devices/faux/vibeshine/drm";
    std::error_code error;
    std::optional<managed_connector_t> result;
    for (std::filesystem::directory_iterator it {broker_drm, error}, end; !error && it != end; it.increment(error)) {
      const auto card = it->path().filename().string();
      if (!card.starts_with("card") || card.size() == 4 ||
          !std::all_of(card.begin() + 4, card.end(), [](char c) { return c >= '0' && c <= '9'; })) continue;
      const auto connector = card + "-" + name;
      std::error_code link_error;
      const auto sysfs_connector = std::filesystem::canonical(sysfs_root / "class/drm" / connector, link_error);
      if (link_error || sysfs_connector != it->path() / connector) continue;
      if (result) return std::nullopt;
      std::ifstream id_file {sysfs_connector / "connector_id"};
      std::uint32_t id = 0;
      if (!(id_file >> id) || !id) return std::nullopt;
      result.emplace(it->path(), name, id);
    }
    return error ? std::nullopt : result;
  }
}  // namespace platf::kms
