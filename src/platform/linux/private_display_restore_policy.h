/**
 * @file src/platform/linux/private_display_restore_policy.h
 * @brief Restore guard selection for Linux private streaming displays.
 */
#pragma once

#include "hdr_policy.h"

#include "private_display_mode_policy.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <utility>

namespace platf::linux_private_display::restore_policy {
  /** Hotplug itself can change the desktop; capture before admitting the connection. */
  template <typename Configuration, typename Capture, typename Connect>
  bool connect_with_snapshot(std::optional<Configuration> &snapshot, Capture capture, Connect connect) {
    if (!snapshot) {
      snapshot = capture();
      if (!snapshot) {
        return false;
      }
    }
    return connect();
  }

  enum class connection_result_e {
    failed,
    published,
    publication_failed,
  };

  /**
   * After an acknowledged hotplug, failed publication is not evidence that the
   * connector is unused. The compositor may already have selected it as the
   * only live scanout. Retain the snapshot and admitted connector for guarded
   * restoration instead of performing an unverified rollback disconnect.
   */
  template <typename Configuration, typename Capture, typename Connect, typename Publish>
  connection_result_e connect_with_snapshot_and_publication(
    std::optional<Configuration> &snapshot, Capture capture, Connect connect, Publish publish
  ) {
    if (!connect_with_snapshot(snapshot, capture, connect)) return connection_result_e::failed;
    return publish() ? connection_result_e::published : connection_result_e::publication_failed;
  }

  /** Resolve a saved mode against the current catalog without trusting a reused identifier. */
  template <typename Configuration>
  std::optional<std::string> select_restore_mode(const Configuration &saved, const Configuration *present) {
    const auto saved_id = saved.value("currentModeId", std::string {});
    if (!present || saved_id.empty()) return std::nullopt;
    const auto current_modes = present->find("modes");
    if (current_modes == present->end() || !current_modes->is_array()) return std::nullopt;
    const auto size = [](const Configuration &output) -> std::optional<std::pair<int, int>> {
      const auto dimensions = output.find("size");
      if (dimensions == output.end() || !dimensions->is_object()) return std::nullopt;
      const auto width = dimensions->value("width", 0);
      const auto height = dimensions->value("height", 0);
      if (width <= 0 || height <= 0) return std::nullopt;
      return std::pair {width, height};
    };
    const auto refresh = [](const Configuration &mode) -> std::optional<double> {
      const auto rate = mode.value("refreshRate", 0.0);
      return std::isfinite(rate) && rate > 0.0 ? std::make_optional(rate) : std::nullopt;
    };
    auto saved_size = size(saved);
    std::optional<double> saved_refresh;
    if (const auto saved_modes = saved.find("modes"); saved_modes != saved.end() && saved_modes->is_array()) {
      for (const auto &mode : *saved_modes) {
        if (mode.value("id", std::string {}) != saved_id) continue;
        // Output geometry can be rotated or scaled. The mode catalog contains
        // the pixel dimensions to compare with candidate modes before rotation.
        if (const auto pixels = size(mode)) saved_size = pixels;
        saved_refresh = refresh(mode);
        break;
      }
    }
    const auto matches = [&](const Configuration &mode) {
      const auto pixels = size(mode);
      const auto rate = refresh(mode);
      return (!saved_size || (pixels && *pixels == *saved_size)) &&
             (!saved_refresh || (rate && std::abs(*rate - *saved_refresh) < 0.2));
    };
    for (const auto &mode : *current_modes) {
      if (mode.value("id", std::string {}) == saved_id && matches(mode)) return saved_id;
    }
    // A different identifier requires complete semantic evidence; unknown
    // refresh or dimensions cannot establish equivalence on their own.
    if (!saved_size || !saved_refresh) return std::nullopt;
    for (const auto &mode : *current_modes) {
      const auto id = mode.value("id", std::string {});
      if (!id.empty() && matches(mode)) return id;
    }
    return std::nullopt;
  }

  /** Only a desired output published by both KScreen and capture can survive retirement. */
  template <typename Configuration>
  std::optional<std::string> select_capture_ready_guard(
    const Configuration &current,
    const std::set<std::string> &desired_outputs,
    std::span<const std::string> capture_outputs
  ) {
    for (const auto &output : current["outputs"]) {
      const auto name = output.value("name", std::string {});
      if (desired_outputs.contains(name) && output.value("connected", false) && output.value("enabled", false) &&
          std::ranges::find(capture_outputs, name) != capture_outputs.end()) {
        return name;
      }
    }
    return std::nullopt;
  }

  /** A working peer cannot qualify a different client's private connector. */
  template <typename Desired, typename HasFrame>
  bool capture_ready_for_composition(const Desired &desired, HasFrame has_frame) {
    bool has_reserved_target = false;
    for (const auto &output : desired) {
      if (output.owned_client || output.managed_connector) {
        if (!has_frame(output)) return false;
        has_reserved_target = true;
      }
    }
    return has_reserved_target || std::ranges::any_of(desired, has_frame);
  }

  /** An owned departure requires a guard even when its exact identity is temporarily unreadable. */
  template <typename Configuration, typename IsReserved>
  bool composition_has_departing_scanout(
    const Configuration &current, const std::set<std::string> &desired, IsReserved is_reserved
  ) {
    return std::ranges::any_of(current["outputs"], [&](const auto &output) {
      const auto name = output.value("name", std::string {});
      return output.value("connected", false) && output.value("enabled", false) &&
             !desired.contains(name) && is_reserved(name);
    });
  }

  /** Treat inconclusive ownership or publication observations as a pending release. */
  template <typename IsManaged, typename MatchesIdentity, typename Disconnect, typename Verify>
  bool disconnect_reserved_connector(IsManaged is_managed, MatchesIdentity matches_identity, Disconnect disconnect, Verify verify) {
    return is_managed() && matches_identity() && disconnect() && verify();
  }

  // Logical output size can stay unchanged when KScreen reuses a mode ID
  // with different scanout dimensions. Only the active catalog entry matters.
  template <typename Configuration>
  auto active_mode(const Configuration &output) {
    const auto id = output.value("currentModeId", std::string {});
    const auto modes = output.find("modes");
    if (modes != output.end()) {
      for (const auto &mode : *modes) {
        if (mode.value("id", std::string {}) == id) {
          return std::pair {mode.value("size", Configuration::object()), mode.value("refreshRate", 0.0)};
        }
      }
    }
    return std::pair {Configuration::object(), 0.0};
  }

  /** Compare desktop settings, excluding unused advertised modes and other
   * KScreen metadata that can change on wake without a layout edit. */
  template <typename Configuration>
  Configuration staged_layout_signature(const Configuration &physical_outputs) {
    auto result = Configuration::array();
    for (const auto &output : physical_outputs) {
      auto settings = Configuration::object();
      for (const auto key : {"name", "connected", "enabled"}) {
        if (output.contains(key)) settings[key] = output[key];
      }
      if (output.value("connected", false) && output.value("enabled", false)) {
        for (const auto key : {"pos", "size", "rotation", "scale", "priority", "hdr", "wcg", "currentModeId"}) {
          if (output.contains(key)) settings[key] = output[key];
        }
        settings["mode"] = active_mode(output);
      }
      result.push_back(std::move(settings));
    }
    return result;
  }

  template <typename Configuration, typename HasFrame>
  bool retirement_survivor_ready(const Configuration &expected, const Configuration &current, HasFrame has_frame) {
    return current.value("connected", false) && current.value("enabled", false) &&
           expected.value("currentModeId", std::string {}) == current.value("currentModeId", std::string {}) &&
           expected.value("size", Configuration::object()) == current.value("size", Configuration::object()) &&
           active_mode(expected) == active_mode(current) &&
           std::abs(expected.value("scale", 1.0) - current.value("scale", 1.0)) < 0.01 &&
           expected.value("hdr", false) == current.value("hdr", false) &&
           linux_hdr::observed_wcg(&expected) == linux_hdr::observed_wcg(&current) &&
           has_frame();
  }

  enum class retirement_e { verified, no_frame, configuration_failed, capture_lost };

  template <typename FrameReady, typename Allowed, typename Retire, typename Verify>
  retirement_e retire_after_frame(bool needs_frame, FrameReady ready, Allowed allowed, Retire retire, Verify verify) {
    if (!allowed() || (needs_frame && !ready()) || !allowed()) return retirement_e::no_frame;
    if (!retire()) return retirement_e::configuration_failed;
    if (needs_frame && (!allowed() || !verify())) return retirement_e::capture_lost;
    return retirement_e::verified;
  }

  /** Revalidate a published survivor immediately before disabling an active scanout. */
  template <typename FindGuard, typename GuardActive, typename Allowed, typename Retire>
  bool retire_with_capture_guard(
    bool retiring_active_scanout, FindGuard find_guard, GuardActive guard_active, Allowed allowed, Retire retire
  ) {
    if (!allowed()) return false;
    if (retiring_active_scanout) {
      const auto guard = find_guard();
      if (!guard || !allowed() || !guard_active(*guard)) return false;
    }
    return allowed() && retire();
  }

  /**
   * Activation checks allow retiring outputs. KWin renumbers priorities while
   * a retiring private output still holds a slot; enforce saved priorities and
   * disables only after connector retirement, when the output set has settled.
   */
  template <typename Configuration>
  bool snapshot_matches(
    const Configuration &snapshot,
    const Configuration &current,
    const bool final = false,
    const std::set<std::string> &managed_outputs = {}
  ) {
    const auto refresh = [](const auto &output) {
      const auto id = output.value("currentModeId", std::string {});
      for (const auto &mode : output.value("modes", Configuration::array())) {
        if (mode.value("id", std::string {}) == id) {
          return mode.value("refreshRate", 0.0);
        }
      }
      return 0.0;
    };
    return std::ranges::all_of(snapshot["outputs"], [&](const auto &saved) {
      const auto output = std::ranges::find_if(current["outputs"], [&](const auto &present) {
        return present.value("name", std::string {}) == saved.value("name", std::string {});
      });
      const bool active = output != current["outputs"].end() &&
                          output->value("connected", false) && output->value("enabled", false);
      if (!saved.value("enabled", false)) {
        return !final || !saved.value("connected", true) || !active;
      }
      if (!active) {
        return false;
      }
      const auto saved_mode = saved.value("currentModeId", std::string {});
      const auto saved_size = saved.value("size", Configuration::object());
      const bool known_size = saved_size.is_object() && saved_size.value("width", 0) > 0 && saved_size.value("height", 0) > 0;
      const auto saved_refresh = refresh(saved);
      const auto current_refresh = refresh(*output);
      const bool known_refresh = std::isfinite(saved_refresh) && saved_refresh > 0.0;
      const bool size_matches = !known_size || saved_size == output->value("size", Configuration::object());
      const bool refresh_matches = !known_refresh ||
                                   (std::isfinite(current_refresh) && current_refresh > 0.0 && std::abs(saved_refresh - current_refresh) < 0.2);
      const bool exact_mode = !saved_mode.empty() && output->value("currentModeId", std::string {}) == saved_mode;
      const bool equivalent_mode = known_size && known_refresh && size_matches && refresh_matches;
      // Equal identifiers cannot bypass saved semantic evidence. When it is
      // incomplete, require the identifier and every available constraint.
      const auto current_wcg = linux_hdr::observed_wcg(&*output);
      const bool wcg_matches = !current_wcg || !managed_outputs.contains(saved.value("name", std::string {})) ||
                               linux_hdr::wcg_matches(linux_hdr::observed_wcg(&saved), current_wcg);
      return (exact_mode || equivalent_mode) && size_matches && refresh_matches && wcg_matches &&
             std::abs(saved.value("scale", 1.0) - output->value("scale", 1.0)) < 0.01 &&
             saved.value("pos", Configuration::object()) == output->value("pos", Configuration::object()) &&
             saved.value("rotation", 1) == output->value("rotation", 1) &&
             (!final || saved.value("priority", 0) == output->value("priority", 0)) &&
             (!saved.contains("hdr") || saved.value("hdr", false) == output->value("hdr", false));
    });
  }

  /** Released client reservations must not hide a still-connected private output. */
  template <typename Configuration>
  std::set<std::string> retiring_outputs(
    const Configuration &snapshot,
    const Configuration &current,
    const std::set<std::string> &managed_outputs,
    std::set<std::string> reserved_outputs
  ) {
    // Existing physical/dummy outputs can be configured as capture targets,
    // but only driver-managed connectors can be unplugged by this host.
    std::erase_if(reserved_outputs, [&](const auto &name) { return !managed_outputs.contains(name); });
    for (const auto &output : current["outputs"]) {
      const auto name = output.value("name", std::string {});
      if (managed_outputs.contains(name) && output.value("connected", false)) {
        reserved_outputs.insert(name);
      }
    }
    // Older snapshots may contain virtual outputs. They still belong to the
    // streaming lifecycle, never to the physical desktop restore contract.
    for (const auto &saved : snapshot["outputs"]) {
      if (saved.value("enabled", false) && !mode_policy::managed_connector_name(saved.value("name", std::string {}))) {
        reserved_outputs.erase(saved.value("name", std::string {}));
      }
    }
    return reserved_outputs;
  }

  /** A missing secondary monitor cannot block retirement behind a verified guard. */
  template <typename Configuration>
  Configuration connected_activation_snapshot(const Configuration &snapshot, const Configuration &current) {
    auto available = snapshot;
    auto &outputs = available["outputs"];
    outputs.erase(std::remove_if(outputs.begin(), outputs.end(), [&](const auto &saved) {
      if (!saved.value("enabled", false)) return false;
      return std::ranges::none_of(current["outputs"], [&](const auto &present) {
        return present.value("name", std::string {}) == saved.value("name", std::string {}) &&
               present.value("connected", false);
      });
    }), outputs.end());
    return available;
  }

  struct candidate_t {
    // Candidates outlive the temporary names read while collecting outputs.
    // Own the identifier until guard selection and activation lookup finish.
    std::string name;
    bool enabled {false};
    bool connected {false};
    bool private_output {false};
    bool retiring {false};
  };

  /** Only a physical desktop output can guard baseline restoration. */
  inline std::optional<std::string> select_guard(const std::span<const candidate_t> candidates) {
    const auto eligible = [](const candidate_t &candidate) {
      return !candidate.name.empty() && candidate.enabled && candidate.connected && !candidate.retiring;
    };
    const auto physical = std::ranges::find_if(candidates, [&](const auto &candidate) {
      return eligible(candidate) && !candidate.private_output && !mode_policy::managed_connector_name(candidate.name);
    });
    if (physical != candidates.end()) {
      return std::string {physical->name};
    }
    return std::nullopt;
  }

  /** Resolve guard activation without allowing inconsistent compositor state to abort teardown. */
  template <typename ActivationMap>
  inline std::optional<typename ActivationMap::mapped_type> guard_activation(
    const std::optional<std::string> &guard_output,
    const ActivationMap &activation_by_output
  ) {
    if (!guard_output) {
      return std::nullopt;
    }
    const auto activation = activation_by_output.find(*guard_output);
    return activation == activation_by_output.end() ?
             std::nullopt :
             std::make_optional(activation->second);
  }

  /** Keep the last working private scanout across restart until a physical capture source exists. */
  constexpr bool preserve_private_scanout(
    const bool capture_ready_physical,
    const bool capture_ready_private
  ) {
    return !capture_ready_physical && capture_ready_private;
  }
}  // namespace platf::linux_private_display::restore_policy
