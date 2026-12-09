#pragma once

#include "src/input_geometry_snapshot.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <nlohmann/json.hpp>

namespace platf::linux_private_display {
  // KScreen positions are logical. Linux mouse and touch consumers need both
  // the actual pixel extents and the full logical desktop after a modeset.
  template<class ModeSize>
  std::optional<input_geometry_snapshot_t> output_input_geometry(
    const nlohmann::json &configuration, const std::string &name, ModeSize mode_size
  ) {
    const auto outputs = configuration.find("outputs");
    if (outputs == configuration.end() || !outputs->is_array()) return {};
    input_geometry_snapshot_t result;
    bool found = false;
    for (const auto &output : *outputs) {
      if (!output.value("connected", false) || !output.value("enabled", false)) continue;
      const auto mode = output.value("currentModeId", std::string {});
      auto [width, height] = mode_size(output, mode);
      const auto scale = output.value("scale", 1.0);
      if (!width || !height || !std::isfinite(scale) || scale <= 0) return {};
      const auto rotation = output.value("rotation", 1);
      if (rotation == 2 || rotation == 8) std::swap(width, height);
      const auto pos = output.value("pos", nlohmann::json::object());
      const int x = pos.value("x", 0), y = pos.value("y", 0);
      const auto max = std::numeric_limits<int>::max();
      const auto scaled_width = std::ceil(width / std::max(0.25, scale));
      const auto scaled_height = std::ceil(height / std::max(0.25, scale));
      if (x < 0 || y < 0 || width > static_cast<unsigned>(max - x) || height > static_cast<unsigned>(max - y) ||
          scaled_width > max - x || scaled_height > max - y) return {};
      const auto logical_width = static_cast<int>(scaled_width);
      const auto logical_height = static_cast<int>(scaled_height);
      result.desktop_width = std::max(result.desktop_width, x + static_cast<int>(width));
      result.desktop_height = std::max(result.desktop_height, y + static_cast<int>(height));
      result.desktop_logical_width = std::max(result.desktop_logical_width, x + logical_width);
      result.desktop_logical_height = std::max(result.desktop_logical_height, y + logical_height);
      if (output.value("name", std::string {}) != name) continue;
      if (found) return {};
      found = true;
      result.offset_x = x;
      result.offset_y = y;
      result.output_logical_width = logical_width;
      result.output_logical_height = logical_height;
    }
    return found ? std::optional {result} : std::nullopt;
  }
}
