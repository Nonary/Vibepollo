#include "src/platform/windows/display_helper_v2/operations.h"
#include "src/platform/windows/display_helper_v2/topology_policy.h"

#include <algorithm>
#include <iterator>
#include <sstream>

#include <boost/algorithm/string/predicate.hpp>

#include "src/platform/windows/display_helper_v2/diagnostics.h"

namespace display_helper::v2 {
  namespace {
    bool is_exclusive_request(const ApplyRequest &request) {
      return request.virtual_layout && boost::iequals(*request.virtual_layout, "exclusive");
    }

    bool is_exclusive_singleton(const ActiveTopology &topology, const std::string &device_id) {
      return topology.size() == 1 && topology.front().size() == 1 &&
             boost::iequals(topology.front().front(), device_id);
    }

    bool restore_exclusive_topology(IDisplaySettings &display, const ActiveTopology &topology) {
      if (topology.empty() || display.apply_topology(topology) != ApplyStatus::Ok) {
        return false;
      }
      const auto restored = display.capture_topology();
      return !restored.empty() && display.is_topology_same(topology, restored);
    }

    bool matches_confirmed_fallback(const RestoreState::SessionFallback &fallback, Snapshot live, const Snapshot &current) {
      // Windows may already have activated some of Current's returning groups.
      // Project out only verified additions to the intact fallback.
      if (!fallback.absent_current_devices.empty()) {
        const auto &original = fallback.snapshot.m_topology;
        const auto groups = codec::canonical_topology(live.m_topology);
        if (!std::ranges::includes(groups, original)) {
          return false;
        }
        // Previous can include groups that Current will deactivate.
        ActiveTopology additions;
        std::ranges::set_difference(groups, original, std::back_inserter(additions));
        if (!std::ranges::includes(codec::canonical_topology(current.m_topology), additions)) {
          return false;
        }
        for (const auto &id : codec::topology_device_set(additions)) {
          if (!fallback.absent_current_devices.contains(codec::normalize_device_id(id))) {
            return false;
          }
          live.m_modes.erase(id);
        }
        live.m_topology = original;
      }
      return codec::recovery_snapshot_matches(live, fallback.snapshot);
    }

    bool replays_fallback_mode(const Snapshot &previous, const Snapshot &current, const Snapshot &live) {
      const auto groups = codec::canonical_topology(current.m_topology);
      if (!std::ranges::includes(previous.m_topology, groups)) {
        return false;
      }
      if (groups == previous.m_topology && topology::equal_display_modes(current.m_modes, previous.m_modes)) {
        return true;
      }
      // Dropping a group or changing refresh can still replay the saved
      // resolution over a local edit on a retained display.
      for (const auto &[id, mode] : current.m_modes) {
        const auto saved = previous.m_modes.find(id);
        const auto actual = live.m_modes.find(id);
        if (saved != previous.m_modes.end() && saved->second.m_resolution == mode.m_resolution &&
            (actual == live.m_modes.end() || actual->second.m_resolution != mode.m_resolution)) {
          return true;
        }
      }
      return false;
    }

    const char *tier_to_string(SnapshotTier tier) {
      switch (tier) {
        case SnapshotTier::Current:
          return "Current";
        case SnapshotTier::Previous:
          return "Previous";
        case SnapshotTier::Golden:
          return "Golden";
        default:
          return "Unknown";
      }
    }

    std::optional<ResolvedConfigurationTarget> resolve_configuration_target(
      const TopologyActivationTarget &activation_target,
      const ActiveTopology &planned_topology) {
      if (activation_target.kind == DeviceTargetKind::None ||
          activation_target.acceptable_device_ids.empty()) {
        return std::nullopt;
      }

      for (const auto &group : planned_topology) {
        const auto matching = std::find_if(group.begin(), group.end(), [&](const std::string &active_id) {
          return std::any_of(
            activation_target.acceptable_device_ids.begin(),
            activation_target.acceptable_device_ids.end(),
            [&](const std::string &candidate) {
              return boost::iequals(active_id, candidate);
            });
        });
        if (matching == group.end()) {
          continue;
        }

        ResolvedConfigurationTarget target;
        target.kind = activation_target.kind;
        target.representative_device_id = *matching;
        target.duplicate_device_ids.insert(group.begin(), group.end());
        target.duplicate_device_ids.erase(std::string {});
        return target;
      }
      return std::nullopt;
    }

  }  // namespace

  TopologyTransition::TopologyTransition(IDisplaySettings &display, IClock &clock)
    : display_(display),
      clock_(clock) {}

  std::optional<ActiveTopology> TopologyTransition::topology_ready(
    const ActiveTopology &requested_topology) {
    const auto current = display_.capture_topology();
    if (!display_.topology_is_valid(current)) {
      return std::nullopt;
    }

    if (!display_.is_topology_same(requested_topology, current)) {
      return std::nullopt;
    }

    std::vector<std::string> required_device_ids;
    for (const auto &group : current) {
      required_device_ids.insert(
        required_device_ids.end(),
        group.begin(),
        group.end());
    }
    if (required_device_ids.empty()) {
      return std::nullopt;
    }

    const auto devices = display_.enumerate(display_device::DeviceEnumerationDetail::Minimal);
    for (const auto &active_id : required_device_ids) {
      if (active_id.empty()) {
        return std::nullopt;
      }
      const auto found = std::find_if(devices.begin(), devices.end(), [&](const auto &device) {
        return !device.m_device_id.empty() &&
               boost::iequals(device.m_device_id, active_id) &&
               device.m_info.has_value();
      });
      if (found == devices.end()) {
        return std::nullopt;
      }
    }
    return current;
  }

  bool TopologyTransition::wait_with_cancel(
    std::chrono::milliseconds duration,
    const CancellationToken &token) {
    auto remaining = duration;
    while (remaining > std::chrono::milliseconds::zero()) {
      if (token.is_cancelled()) {
        return false;
      }
      const auto slice = std::min(remaining, kActivationPollInterval);
      clock_.sleep_for(slice);
      remaining -= slice;
    }
    return !token.is_cancelled();
  }

  std::optional<ActiveTopology> TopologyTransition::wait_until_ready(
    const ActiveTopology &requested_topology,
    const CancellationToken &token) {
    const auto deadline = clock_.now() + kActivationTimeout;
    while (!token.is_cancelled()) {
      if (auto ready = topology_ready(requested_topology)) {
        return ready;
      }
      const auto now = clock_.now();
      if (now >= deadline) {
        return std::nullopt;
      }
      const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
      if (!wait_with_cancel(std::min(remaining, kActivationPollInterval), token)) {
        return std::nullopt;
      }
    }
    return std::nullopt;
  }

  bool TopologyTransition::recover_and_settle(const CancellationToken &token) {
    if (token.is_cancelled()) {
      return false;
    }
    if (!display_.recover_display_stack()) {
      BOOST_LOG(warning) << "Display helper v2: display-stack recovery failed during topology transition.";
    }
    return wait_with_cancel(kRecoverySettleDelay, token);
  }

  TopologyTransitionOutcome TopologyTransition::run(
    const ActiveTopology &topology,
    const CancellationToken &token,
    const MutationBoundary &mutation_boundary) {
    TopologyTransitionOutcome outcome;
    if (token.is_cancelled()) {
      outcome.status = ApplyStatus::Fatal;
      return outcome;
    }
    if (!display_.topology_is_valid(topology)) {
      BOOST_LOG(error) << "Display helper v2: refusing structurally invalid topology transition.";
      outcome.status = ApplyStatus::InvalidRequest;
      return outcome;
    }

    // Capture can expose a requested path before Windows makes it enumerable.
    // Readiness therefore belongs after SetDisplayConfig, not in an APPLY
    // preflight that would turn a valid delayed-publication transition into a
    // recovery path.
    bool mutation_boundary_reached = false;
    const auto arm_mutation_boundary = [&]() {
      if (mutation_boundary_reached) {
        return;
      }
      mutation_boundary_reached = true;
      if (mutation_boundary) {
        outcome.durable_recovery_armed = mutation_boundary();
        if (!outcome.durable_recovery_armed) {
          BOOST_LOG(warning) << "Display helper v2: failed to arm durable recovery before topology mutation.";
        }
      }
    };

    for (int attempt = 1; attempt <= kMaxTopologyAttempts; ++attempt) {
      if (token.is_cancelled()) {
        outcome.status = ApplyStatus::Fatal;
        return outcome;
      }

      BOOST_LOG(info) << "Display helper v2: topology activation stage attempt #" << attempt << ".";
      arm_mutation_boundary();
      if (token.is_cancelled()) {
        outcome.status = ApplyStatus::Fatal;
        return outcome;
      }
      // SetDisplayConfig can partially alter the desktop even when it reports
      // an error, so this is the precise point at which rollback/recovery is
      // no longer optional.
      outcome.display_may_have_changed = true;
      const auto apply_status = display_.apply_topology(topology);
      if (apply_status == ApplyStatus::Fatal || apply_status == ApplyStatus::HelperUnavailable ||
          apply_status == ApplyStatus::InvalidRequest) {
        outcome.status = apply_status;
        return outcome;
      }

      // SetDisplayConfig may report success before display names and modes are
      // queryable. It can also report a transient failure after the topology
      // actually landed, so readiness is the authoritative result. A successful
      // Snapshot restoration requires the exact saved topology and every
      // restored path to become enumerable before settings are replayed.
      if (auto applied_topology = wait_until_ready(topology, token)) {
        BOOST_LOG(info) << "Display helper v2: restored topology is active and all devices are enumerable.";
        outcome.status = ApplyStatus::Ok;
        outcome.applied_topology = std::move(applied_topology);
        return outcome;
      }
      if (token.is_cancelled()) {
        outcome.status = ApplyStatus::Fatal;
        return outcome;
      }

      BOOST_LOG(warning) << "Display helper v2: topology did not become ready on attempt #" << attempt << ".";
      if (attempt < kMaxTopologyAttempts && !recover_and_settle(token)) {
        outcome.status = token.is_cancelled() ? ApplyStatus::Fatal : ApplyStatus::Retryable;
        return outcome;
      }
    }

    outcome.status = ApplyStatus::Retryable;
    return outcome;
  }

  ApplyPolicy::ApplyPolicy(IClock &clock)
    : clock_(clock) {}

  PolicyDecision ApplyPolicy::maybe_reset_virtual_display(ApplyStatus status, bool virtual_display_requested) {
    if (status != ApplyStatus::NeedsVirtualDisplayReset || !virtual_display_requested) {
      return PolicyDecision::Proceed;
    }

    const auto now = clock_.now();
    if (last_reset_.time_since_epoch().count() != 0) {
      const auto elapsed = now - last_reset_;
      if (elapsed < reset_cooldown_) {
        return PolicyDecision::Proceed;
      }
    }

    last_reset_ = now;
    return PolicyDecision::ResetVirtualDisplay;
  }

  ApplyOperation::ApplyOperation(
    IDisplaySettings &display,
    IClock &clock,
    MutationBoundary mutation_boundary)
    : display_(display), clock_(clock),
      mutation_boundary_(std::move(mutation_boundary)) {}

  bool ApplyOperation::arm_durable_recovery_boundary() {
    return mutation_boundary_ && mutation_boundary_();
  }

  ApplyOutcome ApplyOperation::run(
    const ApplyRequest &request,
    const CancellationToken &token,
    bool durable_recovery_already_armed,
    bool durable_recovery_already_attempted) {
    ApplyOutcome outcome;
    outcome.virtual_display_requested = request.virtual_layout.has_value();
    outcome.exclusive_pre_apply_topology = request.exclusive_pre_apply_topology;
    outcome.exclusive_rollback_only = request.exclusive_topology_rollback_only;
    const bool exclusive = is_exclusive_request(request);
    bool durable_recovery_armed = durable_recovery_already_armed;
    bool durable_recovery_attempted = durable_recovery_already_armed || durable_recovery_already_attempted;
    outcome.durable_recovery_armed = durable_recovery_armed;
    outcome.durable_recovery_attempted = durable_recovery_attempted;
    const auto ensure_durable_recovery = [this, &durable_recovery_armed, &durable_recovery_attempted]() {
      if (durable_recovery_armed) {
        return true;
      }
      if (durable_recovery_attempted) {
        return false;
      }
      durable_recovery_attempted = true;
      durable_recovery_armed = arm_durable_recovery_boundary();
      return durable_recovery_armed;
    };
    if (request.exclusive_topology_rollback_only) {
      if (!exclusive || !request.configuration || request.configuration->m_device_id.empty() || !request.exclusive_pre_apply_topology || request.exclusive_pre_apply_topology->empty()) {
        outcome.status = ApplyStatus::InvalidRequest;
        return outcome;
      }
      outcome.display_may_have_changed = true;
      outcome.status = restore_exclusive_topology(display_, *request.exclusive_pre_apply_topology) ?
                         ApplyStatus::Ok :
                         ApplyStatus::Fatal;
      return outcome;
    }

    if ((token.is_cancelled() || clock_.now() >= request.deadline)) {
      outcome.status = ApplyStatus::Fatal;
      return outcome;
    }

    if (!request.configuration) {
      outcome.status = ApplyStatus::InvalidRequest;
      return outcome;
    }

    std::optional<ActiveTopology> exclusive_contract;
    if (exclusive) {
      if (request.configuration->m_device_id.empty()) {
        outcome.status = ApplyStatus::InvalidRequest;
        return outcome;
      }
      exclusive_contract = ActiveTopology {{request.configuration->m_device_id}};
      if (request.topology && !request.topology->empty() && !is_exclusive_singleton(*request.topology, request.configuration->m_device_id)) {
        outcome.status = ApplyStatus::InvalidRequest;
        return outcome;
      }
    }

    if (request.reactivation_only) {
      // The verified live transaction already owns the durable restore lease.
      // Do not snapshot, reset SettingsManager, toggle unrelated HDR, or replay
      // the original physical topology and position overrides in this lane.
      outcome.display_may_have_changed = true;
      outcome.status = display_.reactivate_virtual_target(*request.configuration, [&] {
        return token.is_cancelled() || clock_.now() >= request.deadline;
      });
      if (token.is_cancelled() || clock_.now() >= request.deadline) {
        outcome.status = ApplyStatus::Fatal;
      }
      return outcome;
    }

    if (request.settings_only_repair) {
      // Match v1's best_effort_apply_last_cfg(): the full transaction already
      // established topology, recovery ownership, and target scope. A repair
      // repeats only SettingsManager; it must not re-enumerate, validate/set
      // topology, or replay position and physical-refresh adjuncts.
      outcome.resolved_target = request.repair_target;
      if (!outcome.resolved_target && !request.configuration->m_device_id.empty()) {
        outcome.resolved_target = ResolvedConfigurationTarget {
          .kind = DeviceTargetKind::ExplicitDevice,
          .representative_device_id = request.configuration->m_device_id,
          .duplicate_device_ids = {request.configuration->m_device_id},
        };
      }
      outcome.display_may_have_changed = true;
      outcome.durable_recovery_attempted = true;
      outcome.staged_state_prepared = true;
      if (exclusive && (!request.exclusive_pre_apply_topology || request.exclusive_pre_apply_topology->empty())) {
        outcome.status = ApplyStatus::Fatal;
        return outcome;
      }
      outcome.status = display_.apply(*request.configuration);
      if ((token.is_cancelled() || clock_.now() >= request.deadline)) {
        outcome.status = ApplyStatus::Fatal;
      }
      if (exclusive && outcome.status != ApplyStatus::Ok && !restore_exclusive_topology(display_, *request.exclusive_pre_apply_topology)) {
        BOOST_LOG(error) << "Display helper v2: failed to restore pre-APPLY Exclusive topology after settings-only apply failure.";
        outcome.status = ApplyStatus::Fatal;
      }
      return outcome;
    }

    // Match the legacy helper's ordinary APPLY lane: one cheap preflight
    // against the supplied staging topology and no global display-stack
    // recovery. Recovery belongs to REVERT, where a broad topology jog is
    // intentional; doing it here destabilizes DWM immediately before capture.
    const auto &preflight_topology = exclusive ? exclusive_contract : request.topology;
    auto preflight = display_.preflight_apply(*request.configuration, preflight_topology);
    if (preflight.status != ApplyStatus::Ok || !preflight.plan) {
      BOOST_LOG(error) << "Display helper v2: configuration failed the non-mutating APPLY preflight.";
      outcome.status = preflight.status == ApplyStatus::Ok ? ApplyStatus::Fatal : preflight.status;
      return outcome;
    }
    auto plan = std::move(*preflight.plan);

    auto activation_target = std::move(plan.activation_target);
    if (!plan.topology.empty()) {
      outcome.resolved_target = resolve_configuration_target(activation_target, plan.topology);
    }
    if (!outcome.resolved_target && !request.configuration->m_device_id.empty()) {
      outcome.resolved_target = ResolvedConfigurationTarget {
        .kind = DeviceTargetKind::ExplicitDevice,
        .representative_device_id = request.configuration->m_device_id,
        .duplicate_device_ids = {request.configuration->m_device_id},
      };
    }

    if ((token.is_cancelled() || clock_.now() >= request.deadline)) {
      outcome.status = ApplyStatus::Fatal;
      return outcome;
    }

    if (exclusive) {
      if (!outcome.exclusive_pre_apply_topology) {
        outcome.exclusive_pre_apply_topology = display_.capture_topology();
      }
      if (!outcome.exclusive_pre_apply_topology || outcome.exclusive_pre_apply_topology->empty()) {
        BOOST_LOG(error) << "Display helper v2: refusing Exclusive APPLY without a readable pre-APPLY topology for rollback.";
        outcome.exclusive_pre_apply_topology.reset();
        outcome.status = ApplyStatus::Fatal;
        return outcome;
      }
    }

    if (request.refresh_settings_baseline && request.topology &&
        request.configuration->m_device_prep != SingleDisplayConfiguration::DevicePreparation::EnsureOnlyDisplay) {
      // A staged live topology cannot override SettingsManager's cached initial
      // topology. Reset only that transaction; durable restore snapshots belong
      // to the separate snapshot store and must retain the session baseline.
      if (!display_.reset_staged_apply_state()) {
        BOOST_LOG(error) << "Display helper v2: could not refresh the enlarged physical settings baseline.";
        outcome.status = ApplyStatus::Fatal;
        return outcome;
      }
    }

    // Arm the durable restore lease once, immediately before the first possible
    // mutation. The preflight above is deliberately read-only.
    if (mutation_boundary_) {
      outcome.durable_recovery_armed = ensure_durable_recovery();
      outcome.durable_recovery_attempted = durable_recovery_attempted;
      if (!outcome.durable_recovery_armed) {
        BOOST_LOG(warning) << "Display helper v2: could not arm durable recovery at APPLY mutation boundary.";
      }
    }

    if ((token.is_cancelled() || clock_.now() >= request.deadline)) {
      outcome.status = ApplyStatus::Fatal;
      return outcome;
    }

    // Ordinary requests stage their supplied base before SettingsManager.
    // Exclusive lets EnsureOnlyDisplay apply its singleton inside the
    // SettingsManager transaction, preserving the true pre-APPLY rollback
    // topology captured above.
    if (!exclusive && request.topology && display_.topology_is_valid(*request.topology)) {
      outcome.display_may_have_changed = true;
      (void) display_.apply_topology(*request.topology);
    }
    if ((token.is_cancelled() || clock_.now() >= request.deadline)) {
      outcome.status = ApplyStatus::Fatal;
      return outcome;
    }

    outcome.display_may_have_changed = true;
    // SettingsManager may retain its original-state transaction even when a
    // later mode/HDR step fails, so recovery must reset it after this call.
    outcome.staged_state_prepared = true;
    outcome.status = display_.apply(*request.configuration);

    if ((token.is_cancelled() || clock_.now() >= request.deadline)) {
      outcome.status = ApplyStatus::Fatal;
      if (exclusive && !restore_exclusive_topology(display_, *outcome.exclusive_pre_apply_topology)) {
        BOOST_LOG(error) << "Display helper v2: failed to restore pre-APPLY Exclusive topology after cancellation.";
      }
      return outcome;
    }

    if (outcome.status == ApplyStatus::Ok) {
      apply_monitor_positions(request, token);
      apply_refresh_rate_overrides(request, token);
    }

    if ((token.is_cancelled() || clock_.now() >= request.deadline)) {
      outcome.status = ApplyStatus::Fatal;
    }

    if (outcome.status == ApplyStatus::Ok && request.hdr_blank && !request.settings_only_repair) {
      const auto cancelled = [&] { return token.is_cancelled() || clock_.now() >= request.deadline; };
      if (cancelled() || !display_.blank_hdr_states(std::chrono::milliseconds(1000), cancelled)) {
        outcome.status = cancelled() ? ApplyStatus::Fatal : ApplyStatus::HdrStateFailed;
      }
    }
    if (clock_.now() >= request.deadline) outcome.status = ApplyStatus::Fatal;

    if (exclusive && outcome.status != ApplyStatus::Ok && !restore_exclusive_topology(display_, *outcome.exclusive_pre_apply_topology)) {
      BOOST_LOG(error) << "Display helper v2: failed to restore pre-APPLY Exclusive topology after apply failure.";
      outcome.status = ApplyStatus::Fatal;
    }

    return outcome;
  }

  void ApplyOperation::apply_monitor_positions(const ApplyRequest &request, const CancellationToken &token) {
    if (request.monitor_positions.empty()) {
      return;
    }

    // The whole monitor rect must fit inside the GDI virtual screen (±32767), so
    // the maximum origin shrinks by the monitor size. Clamping only the origin to
    // 32767 always fails SetDisplayConfig with ERROR_INVALID_PARAMETER for any
    // non-zero-sized display (d07fd6cb).
    constexpr int kMinDisplayOrigin = -32768;
    constexpr int kMaxDisplayOrigin = 32767;
    // Positioning is best effort and must not turn display enumeration into a
    // three-second stream-start gate. A later explicit refresh or APPLY can
    // retry a target that is not active yet.
    constexpr int kMaxRepositionAttempts = 1;

    auto pending_overrides = request.monitor_positions;
    int retry_attempt = 0;

    while (!pending_overrides.empty()) {
      if (token.is_cancelled()) {
        return;
      }
      ++retry_attempt;
      std::vector<std::pair<std::string, display_device::Point>> next_pending;
      next_pending.reserve(pending_overrides.size());

      std::set<std::string> pending_device_ids;
      for (const auto &[device_id, _] : pending_overrides) {
        if (!device_id.empty()) {
          pending_device_ids.insert(device_id);
        }
      }
      const auto repositionable_displays = display_.get_repositionable_display_resolutions(pending_device_ids);

      for (const auto &[device_id, origin] : pending_overrides) {
        if (token.is_cancelled()) {
          return;
        }
        if (device_id.empty()) {
          continue;
        }
        const auto display = repositionable_displays.find(device_id);
        if (display == repositionable_displays.end()) {
          next_pending.emplace_back(device_id, origin);
          continue;
        }
        int max_origin_x = kMaxDisplayOrigin;
        int max_origin_y = kMaxDisplayOrigin;
        if (const auto &res = display->second) {
          max_origin_x = std::max(kMinDisplayOrigin, kMaxDisplayOrigin - static_cast<int>(res->m_width) + 1);
          max_origin_y = std::max(kMinDisplayOrigin, kMaxDisplayOrigin - static_cast<int>(res->m_height) + 1);
        }
        const auto clamped_origin = display_device::Point {
          std::clamp(origin.m_x, kMinDisplayOrigin, max_origin_x),
          std::clamp(origin.m_y, kMinDisplayOrigin, max_origin_y)
        };
        if (clamped_origin.m_x != origin.m_x || clamped_origin.m_y != origin.m_y) {
          BOOST_LOG(warning) << "Display helper: clamped monitor position override for device_id=" << device_id
                             << " from (" << origin.m_x << "," << origin.m_y << ") to ("
                             << clamped_origin.m_x << "," << clamped_origin.m_y << ")";
        }
        const bool ok_origin = display_.set_display_origin(device_id, clamped_origin);
        if (!ok_origin) {
          next_pending.emplace_back(device_id, origin);
        }
      }

      pending_overrides = std::move(next_pending);
      if (pending_overrides.empty()) {
        break;
      }
      if (retry_attempt >= kMaxRepositionAttempts) {
        break;
      }
    }

    if (!pending_overrides.empty()) {
      std::string pending_ids;
      for (size_t i = 0; i < pending_overrides.size(); ++i) {
        if (i > 0) {
          pending_ids += ", ";
        }
        pending_ids += pending_overrides[i].first;
      }
      BOOST_LOG(warning) << "Display helper: monitor position overrides not fully applied after "
                         << retry_attempt << " attempt(s); pending device_id(s)=" << pending_ids;
    }
    BOOST_LOG(info) << "Display helper: monitor position overrides applied result="
                    << (pending_overrides.empty() ? "true" : "false");
  }

  void ApplyOperation::apply_refresh_rate_overrides(const ApplyRequest &request, const CancellationToken &token) {
    if (request.refresh_rate_overrides.empty()) {
      return;
    }

    // Restore physical monitor refresh rates from the pre-VD-creation snapshot.
    // When a virtual display is created at (0,0), Windows may reset other monitors'
    // refresh rates (e.g. 240Hz -> 60Hz). This restores the original rates.
    std::vector<std::pair<std::string, std::pair<unsigned int, unsigned int>>> valid_overrides;
    valid_overrides.reserve(request.refresh_rate_overrides.size());
    for (const auto &[device_id, rate] : request.refresh_rate_overrides) {
      if (token.is_cancelled()) {
        return;
      }
      if (device_id.empty() || rate.first == 0 || rate.second == 0) {
        continue;
      }
      // Skip the virtual display device itself.
      if (request.configuration && device_id == request.configuration->m_device_id) {
        continue;
      }
      valid_overrides.emplace_back(device_id, rate);
    }

    if (token.is_cancelled()) {
      return;
    }
    const auto applied = display_.set_device_refresh_rates(valid_overrides);
    bool rate_result = true;
    for (const auto &[device_id, rate] : valid_overrides) {
      const bool ok = applied.contains(device_id);
      if (ok) {
        BOOST_LOG(info) << "Display helper: restored refresh rate for device=" << device_id
                        << " to " << rate.first << "/" << rate.second;
      } else {
        BOOST_LOG(warning) << "Display helper: failed to restore refresh rate for device=" << device_id;
      }
      rate_result = rate_result && ok;
    }
    BOOST_LOG(info) << "Display helper: refresh rate overrides applied result=" << (rate_result ? "true" : "false");
  }

  bool ApplyOperation::set_refresh_rate(
    const std::string &device_id,
    unsigned int numerator,
    unsigned int denominator
  ) {
    const bool success = display_.set_device_refresh_rate(device_id, numerator, denominator);
    if (success) {
      BOOST_LOG(info) << "Display helper: refresh-only request device=" << device_id
                      << " rate=" << numerator << '/' << denominator
                      << " result=true";
    } else {
      BOOST_LOG(warning) << "Display helper: refresh-only request device=" << device_id
                         << " rate=" << numerator << '/' << denominator
                         << " result=false";
    }
    return success;
  }

  bool ApplyOperation::reset_staged_apply_state() {
    return display_.reset_staged_apply_state();
  }

  VerificationOperation::VerificationOperation(IDisplaySettings &display, IClock &clock)
    : display_(display),
      clock_(clock) {}

  bool VerificationOperation::run(
    const ApplyRequest &request,
    const std::optional<ActiveTopology> &expected_topology,
    const std::optional<ResolvedConfigurationTarget> &resolved_target,
    const CancellationToken &token) {
    if ((token.is_cancelled() || clock_.now() >= request.deadline)) {
      return false;
    }

    std::optional<ActiveTopology> exclusive_contract;
    if (is_exclusive_request(request)) {
      if (!request.configuration || request.configuration->m_device_id.empty()) {
        return false;
      }
      exclusive_contract = ActiveTopology {{request.configuration->m_device_id}};
      if ((request.topology && !request.topology->empty() && !is_exclusive_singleton(*request.topology, request.configuration->m_device_id)) || (expected_topology && !is_exclusive_singleton(*expected_topology, request.configuration->m_device_id))) {
        return false;
      }
    }
    const auto &topology_contract = exclusive_contract ? exclusive_contract : expected_topology;

    // Observe immediately, then confirm the same target 250 ms later. This is
    // the legacy helper's capture-readiness boundary; sleeping before the first
    // sample only serialized another quarter second onto every stable start.
    // Verification re-evaluates an explicit exact topology contract, plus the
    // resolved target and requested settings. Ordinary APPLY treats
    // `sunshine_topology` as a staging/base topology, matching v1, so unrelated
    // paths may be adjusted while a sleeping monitor comes online. Exclusive
    // APPLY supplies its requested singleton as an exact contract.
    const auto matches_requested_state = [&]() {
      std::optional<ActiveTopology> current_topology;
      if (topology_contract) {
        current_topology = display_.capture_topology();
      }
      if (topology_contract) {
        if (!current_topology || (exclusive_contract && current_topology->empty()) || !display_.is_topology_same(*topology_contract, *current_topology)) {
          return false;
        }
      }

      if (!request.configuration) {
        return true;
      }
      if (resolved_target ?
            !display_.configuration_matches(*request.configuration, *resolved_target) :
            !display_.configuration_matches(*request.configuration)) {
        return false;
      }
      return true;
    };

    if (!matches_requested_state()) {
      return false;
    }

    clock_.sleep_for(std::chrono::milliseconds(250));
    return !(token.is_cancelled() || clock_.now() >= request.deadline) && matches_requested_state();
  }

  RecoveryOperation::RecoveryOperation(
    IDisplaySettings &display,
    ISnapshotStorage &storage,
    GoldenHealth &golden_health,
    RestoreState &state,
    IClock &clock)
    : display_(display),
      storage_(storage),
      golden_health_(golden_health),
      state_(state),
      clock_(clock),
      topology_transition_(display, clock) {}

  long long RecoveryOperation::steady_now_ms() const {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
             clock_.now().time_since_epoch()
    )
      .count();
  }

  std::optional<codec::ParsedSnapshot> RecoveryOperation::load_filtered(
    SnapshotTier tier, const char *label, const EnumeratedDeviceList *observation
  ) {
    auto loaded = storage_.load_with_metadata(tier);
    if (!loaded) {
      return std::nullopt;
    }
    const auto &devices = observation ? *observation : display_.enumerate(display_device::DeviceEnumerationDetail::Minimal);
    return codec::filter_loaded_snapshot(std::move(*loaded), devices, state_.exclusions(), label ? label : tier_to_string(tier));
  }

  bool RecoveryOperation::read_stable_snapshot(
    Snapshot &out,
    std::chrono::milliseconds deadline,
    std::chrono::milliseconds interval,
    const CancellationToken &token,
    bool protect_fallback) {
    const auto t0 = clock_.now();
    bool have_last = false;
    Snapshot last;
    while (clock_.now() - t0 < deadline) {
      if (token.is_cancelled()) {
        return false;
      }
      auto cur = display_.capture_snapshot();
      // Fallback protection needs both topology and modes to compare before
      // and after activation. Other callers retain the legacy stability test.
      const bool readable = protect_fallback ?
                              !cur.m_topology.empty() && !cur.m_modes.empty() :
                              !cur.m_topology.empty() || !cur.m_modes.empty();
      if (have_last && readable &&
          (protect_fallback ?
             codec::equal_snapshots_strict(cur, last) && topology::equal_origins(cur.m_origins, last.m_origins) :
             topology::equal_snapshot(cur, last))) {
        out = std::move(cur);
        return true;
      }
      last = std::move(cur);
      have_last = true;
      if (token.is_cancelled()) {
        return false;
      }
      clock_.sleep_for(interval);
    }
    return false;
  }

  bool RecoveryOperation::quiet_period(
    std::chrono::milliseconds duration,
    std::chrono::milliseconds interval,
    const CancellationToken &token) {
    Snapshot base;
    if (!read_stable_snapshot(base, std::chrono::milliseconds(2000), std::chrono::milliseconds(150), token)) {
      return false;
    }
    const auto t0 = clock_.now();
    while (clock_.now() - t0 < duration) {
      if (token.is_cancelled()) {
        return false;
      }
      Snapshot cur;
      if (!read_stable_snapshot(cur, std::chrono::milliseconds(2000), std::chrono::milliseconds(150), token)) {
        return false;
      }
      if (!topology::equal_snapshot(cur, base)) {
        // topology changed during quiet period
        return false;
      }
      if (token.is_cancelled()) {
        return false;
      }
      clock_.sleep_for(interval);
    }
    return true;
  }

  bool RecoveryOperation::wait_with_cancel(std::chrono::milliseconds duration, const CancellationToken &token) {
    constexpr auto kStep = std::chrono::milliseconds(50);
    auto remaining = duration;
    while (remaining > std::chrono::milliseconds::zero()) {
      if (token.is_cancelled()) {
        return false;
      }
      const auto slice = remaining > kStep ? kStep : remaining;
      clock_.sleep_for(slice);
      remaining -= slice;
    }
    return !token.is_cancelled();
  }

  bool RecoveryOperation::confirm_matches(const codec::ParsedSnapshot &loaded, const char *label, const CancellationToken &token) {
    Snapshot cur;
    const bool got_stable = read_stable_snapshot(cur, std::chrono::milliseconds(2000), std::chrono::milliseconds(150), token);
    if (token.is_cancelled()) {
      return false;
    }
    bool state_ok = got_stable && codec::recovery_snapshot_matches(cur, loaded.snapshot);
    if (state_ok) {
      state_ok = quiet_period(std::chrono::milliseconds(750), std::chrono::milliseconds(150), token);
    }
    // quiet_period proves stability between its own captures, but does not
    // return its final observation. Re-read the requested fields after quiet
    // so a stable change during that window cannot pass confirmation.
    if (state_ok && !token.is_cancelled()) {
      Snapshot after_quiet;
      const bool got_after_quiet = read_stable_snapshot(
        after_quiet,
        std::chrono::milliseconds(2000),
        std::chrono::milliseconds(150),
        token);
      state_ok = got_after_quiet && !token.is_cancelled() &&
                 codec::recovery_snapshot_matches(after_quiet, loaded.snapshot);
      if (state_ok) {
        cur = std::move(after_quiet);
      }
    } else {
      state_ok = false;
    }
    if (token.is_cancelled()) {
      return false;
    }
    // Rotation is not part of the snapshot, so the quiet period cannot observe
    // rotation drift; the layout must be checked after it, not before.
    const bool layout_ok = !loaded.has_layout_data || display_.current_layout_matches(loaded.layout_rotations);
    const bool ok = !token.is_cancelled() && state_ok && layout_ok;
    if (ok) {
      BOOST_LOG(info) << "Restore (" << label << "): current state already matches baseline; skipping apply.";
    }
    return ok;
  }

  bool RecoveryOperation::apply_and_confirm(
    const codec::ParsedSnapshot &loaded, const char *label, const CancellationToken &token, bool *settings_attempted
  ) {
    const auto &base = loaded.snapshot;
    const auto &layouts = loaded.layout_rotations;
    const bool require_layout_match = loaded.has_layout_data;
    // A topology left after filtering is not enough to perform a safe
    // restoration when every saved display mode was filtered out. Keep the
    // snapshot unconfirmed and leave the live display stack untouched.
    if (base.m_modes.empty()) {
      BOOST_LOG(warning) << "Restore (" << label << "): no saved display modes remain; refusing to mutate the display.";
      return false;
    }
    if (!require_layout_match && loaded.snapshot_version < codec::kSnapshotLayoutVersionLatest) {
      BOOST_LOG(info) << label << " snapshot uses legacy schema (version "
                      << loaded.snapshot_version << "): no display layout metadata.";
    }

    const auto before_sig = codec::signature(display_.capture_snapshot());

    auto apply_once = [&]() -> bool {
      const auto topology_outcome = topology_transition_.run(
        base.m_topology,
        token);
      if (topology_outcome.status != ApplyStatus::Ok) {
        BOOST_LOG(warning) << "Restore (" << label << "): topology activation stage failed with status="
                           << static_cast<int>(topology_outcome.status);
        return false;
      }
      // A competing APPLY/DISARM may arrive while the restore topology waits
      // for Windows to enumerate. Do not begin a later restore stage once it
      // has cancelled this transaction.
      if (token.is_cancelled()) {
        return false;
      }
      if (settings_attempted) {
        *settings_attempted = true;
      }
      if (!display_.apply_snapshot_settings(base)) {
        BOOST_LOG(warning) << "Restore (" << label << "): post-topology settings stage failed.";
        return false;
      }
      if (token.is_cancelled()) {
        return false;
      }
      if (require_layout_match && !layouts.empty()) {
        if (token.is_cancelled()) {
          return false;
        }
        if (!display_.apply_layout_rotations(layouts)) {
          BOOST_LOG(warning) << "Restore (" << label << "): layout rotation stage failed.";
          return false;
        }
      }
      return !token.is_cancelled() && display_.apply_snapshot_hdr_states(base);
    };

    auto verify_once = [&](const char *attempt) -> bool {
      Snapshot cur;
      const bool got_stable = read_stable_snapshot(cur, std::chrono::milliseconds(2000), std::chrono::milliseconds(150), token);
      if (token.is_cancelled()) {
        return false;
      }
      bool state_ok = got_stable && codec::recovery_snapshot_matches(cur, base);
      if (state_ok) {
        state_ok = quiet_period(std::chrono::milliseconds(750), std::chrono::milliseconds(150), token);
      }
      if (state_ok && !token.is_cancelled()) {
        Snapshot after_quiet;
        const bool got_after_quiet = read_stable_snapshot(
          after_quiet,
          std::chrono::milliseconds(2000),
          std::chrono::milliseconds(150),
          token);
        state_ok = got_after_quiet && !token.is_cancelled() &&
                   codec::recovery_snapshot_matches(after_quiet, base);
        if (state_ok) {
          cur = std::move(after_quiet);
        }
      } else {
        state_ok = false;
      }
      if (token.is_cancelled()) {
        return false;
      }
      // Same ordering as confirm_matches: rotation drift is invisible to the
      // quiet period, so the layout check must come after it.
      const bool layout_ok = !require_layout_match || display_.current_layout_matches(layouts);
      const bool ok = !token.is_cancelled() && state_ok && layout_ok;
      BOOST_LOG(info) << "Restore (" << label << ") attempt " << attempt << ": before_sig=" << before_sig
                      << ", current_sig=" << codec::signature(cur)
                      << ", baseline_sig=" << codec::signature(base)
                      << ", layout_match=" << (layout_ok ? "true" : "false")
                      << ", match=" << (ok ? "true" : "false");
      return ok;
    };

    // The OS can report a fully matching layout while the display driver's
    // pointer transform is still stale after a virtual-display session
    // (Vibepollo #406). When the matching fast path confirms a baseline that
    // holds a non-default rotation, force a same-value rotation refresh so the
    // driver rebuilds that transform. A refresh failure is best-effort, but
    // any mode-set can invalidate the earlier color/state confirmation.
    const auto reassert_rotations_after_match = [&]() -> bool {
      if (!require_layout_match || layouts.empty() || token.is_cancelled()) {
        return !token.is_cancelled();
      }
      const bool any_non_default = std::any_of(layouts.begin(), layouts.end(), [](const auto &entry) {
        return entry.second != 0;
      });
      if (!any_non_default) {
        return true;
      }
      if (settings_attempted) {
        *settings_attempted = true;
      }
      if (!display_.reassert_layout_rotations(layouts)) {
        BOOST_LOG(warning) << "Restore (" << label << "): rotation reassert failed; checking final state.";
      }
      return !token.is_cancelled() && display_.apply_snapshot_hdr_states(base) && verify_once("rotation refresh");
    };

    if (token.is_cancelled()) {
      return false;
    }
    if (confirm_matches(loaded, label, token) && reassert_rotations_after_match()) {
      return true;
    }

    // Attempt 1
    if (token.is_cancelled()) {
      return false;
    }
    const bool first_apply_succeeded = apply_once();
    if (first_apply_succeeded && verify_once("#1")) {
      return true;
    }

    // Attempt 2 (double-check) after a short delay
    if (token.is_cancelled() || !wait_with_cancel(std::chrono::milliseconds(700), token)) {
      return false;
    }
    if (confirm_matches(loaded, label, token) && reassert_rotations_after_match()) {
      return true;
    }
    const bool second_apply_succeeded = apply_once();
    return second_apply_succeeded && verify_once("#2");
  }

  std::set<std::string> RecoveryOperation::known_present_devices() {
    std::set<std::string> result;
    try {
      // Active devices (have modes)
      const auto snap = display_.capture_snapshot();
      for (const auto &kv : snap.m_modes) {
        result.insert(codec::normalize_device_id(kv.first));
      }
      // Enumerated devices (active or inactive)
      for (const auto &d : display_.enumerate(display_device::DeviceEnumerationDetail::Minimal)) {
        const auto id = d.m_device_id.empty() ? d.m_display_name : d.m_device_id;
        if (!id.empty()) {
          result.insert(codec::normalize_device_id(id));
        }
      }
      // Fallback to topology flatten if the above produced nothing
      if (result.empty()) {
        for (const auto &grp : snap.m_topology) {
          for (const auto &id : grp) {
            result.insert(codec::normalize_device_id(id));
          }
        }
      }
    } catch (...) {
    }
    return result;
  }

  bool RecoveryOperation::should_skip_golden(const Snapshot &golden) {
    const auto now_ms = steady_now_ms();
    const auto last_ok = state_.last_session_restore_success_ms.load(std::memory_order_acquire);
    // A session fallback cannot supersede an explicitly authoritative golden
    // baseline. Repeated fallback successes refresh last_ok on every poll and
    // otherwise prevent golden from being retried when a missing monitor returns.
    const bool golden_first = state_.always_restore_from_golden.load(std::memory_order_acquire);
    if (!golden_first && last_ok != 0 && (now_ms - last_ok) < 60'000) {
      BOOST_LOG(info) << "Skipping golden: recent session restore success guard active.";
      return true;
    }
    // Ensure all devices in golden exist now
    std::set<std::string> golden_devices;
    for (const auto &grp : golden.m_topology) {
      for (const auto &id : grp) {
        golden_devices.insert(codec::normalize_device_id(id));
      }
    }
    if (golden_devices.empty()) {
      // be conservative if snapshot malformed
      return true;
    }
    const auto present = known_present_devices();
    for (const auto &id : golden_devices) {
      if (!present.contains(id)) {
        BOOST_LOG(info) << "Skipping golden: device not present: " << id;
        return true;
      }
    }
    return false;
  }

  bool RecoveryOperation::golden_restore_is_pending() {
    auto loaded = storage_.load_with_metadata(SnapshotTier::Golden);
    if (!loaded) {
      return false;
    }

    const auto devices = display_.enumerate(display_device::DeviceEnumerationDetail::Minimal);
    if (codec::filter_loaded_snapshot(
          *loaded,
          devices,
          state_.exclusions(),
          "golden-pending-check")) {
      return true;
    }

    // A filtered load can fail because a required monitor is temporarily
    // absent. Keep the restore pending in that case, matching the legacy
    // helper's raw golden-file pending check. Explicit exclusions remain an
    // intentional exception and must not keep recovery armed forever.
    const auto available = known_present_devices();
    const auto snapshot_devices = codec::snapshot_device_set(loaded->snapshot);
    const auto exclusions = state_.exclusions();
    return std::any_of(snapshot_devices.begin(), snapshot_devices.end(), [&](const auto &device_id) {
      const auto normalized = codec::normalize_device_id(device_id);
      const bool excluded = std::any_of(exclusions.begin(), exclusions.end(), [&](const auto &excluded_id) {
        return codec::normalize_device_id(excluded_id) == normalized;
      });
      return !excluded && !available.contains(normalized);
    });
  }

  void RecoveryOperation::clear_session_snapshots_after_golden() {
    const bool removed_current = storage_.remove(SnapshotTier::Current);
    const bool removed_previous = storage_.remove(SnapshotTier::Previous);
    BOOST_LOG(info) << "Golden restore cleanup: removed current=" << (removed_current ? "true" : "false")
                    << ", previous=" << (removed_previous ? "true" : "false");
  }

  std::optional<Snapshot> RecoveryOperation::live_desktop_to_preserve(const Snapshot &baseline) {
    if (!state_.preserve_active_physical_primary.load(std::memory_order_acquire) ||
        state_.always_restore_from_golden.load(std::memory_order_acquire)) {
      return std::nullopt;
    }

    auto live = display_.capture_snapshot();
    const auto primary = codec::normalize_device_id(live.m_primary_device);
    if (primary.empty() || !display_.topology_is_valid(live.m_topology)) {
      return std::nullopt;
    }
    const auto live_ids = codec::topology_device_set(live.m_topology);
    if (std::none_of(live_ids.begin(), live_ids.end(), [&](const auto &id) {
          return codec::normalize_device_id(id) == primary;
        })) {
      return std::nullopt;
    }
    const auto baseline_ids = codec::topology_device_set(baseline.m_topology);
    if (std::any_of(baseline_ids.begin(), baseline_ids.end(), [&](const auto &id) {
          return codec::normalize_device_id(id) == primary;
        })) {
      return std::nullopt;
    }
    // The stale narrowed baseline must still be active within the live
    // desktop. A physical dummy plug or TV can be the primary of an
    // interrupted stream while the saved desktop monitors remain disabled.
    for (const auto &baseline_id : baseline_ids) {
      const auto normalized = codec::normalize_device_id(baseline_id);
      if (std::none_of(live_ids.begin(), live_ids.end(), [&](const auto &id) {
            return codec::normalize_device_id(id) == normalized;
          })) {
        return std::nullopt;
      }
    }
    const auto exclusions = state_.exclusions();
    if (std::any_of(exclusions.begin(), exclusions.end(), [&](const auto &id) {
          return codec::normalize_device_id(id) == primary;
        })) {
      return std::nullopt;
    }

    const auto devices = display_.enumerate(display_device::DeviceEnumerationDetail::Minimal);
    bool physical_primary_active = false;
    for (const auto &device : devices) {
      if (!codec::is_active_display_device(device)) {
        continue;
      }
      // A virtual output still active at logon means the interrupted stream
      // desktop needs recovery. Keep the exact saved baseline in that case.
      if (codec::is_virtual_display_device(device)) {
        return std::nullopt;
      }
      if (!device.m_display_name.empty() &&
          codec::normalize_device_id(device.m_device_id) == primary &&
          live.m_modes.contains(live.m_primary_device)) {
        physical_primary_active = true;
      }
    }
    if (!physical_primary_active) {
      return std::nullopt;
    }

    BOOST_LOG(warning) << "Boot restore: session snapshot omits the active physical primary "
                       << live.m_primary_device << "; preserving the current physical desktop.";
    return live;
  }

  RecoveryOperation::FallbackDesktop RecoveryOperation::observe_fallback_desktop(
    const Snapshot &live,
    const ActiveTopology &fallback
  ) {
    if (live.m_topology.empty() || live.m_modes.empty()) {
      return FallbackDesktop::Unavailable;
    }
    const auto live_topology = codec::canonical_topology(live.m_topology);
    if (live_topology == fallback) {
      return FallbackDesktop::Intact;
    }
    if (!std::includes(live_topology.begin(), live_topology.end(), fallback.begin(), fallback.end())) {
      return FallbackDesktop::Lost;
    }
    const auto devices = display_.try_enumerate(display_device::DeviceEnumerationDetail::Minimal);
    if (!devices) {
      return FallbackDesktop::Unavailable;
    }
    const auto live_ids = codec::topology_device_set(live_topology);
    std::set<std::string> active_physical;
    bool stale_virtual = false;
    for (const auto &device : *devices) {
      if (!codec::is_active_display_device(device)) {
        continue;
      }
      if (codec::is_virtual_display_device(device)) {
        // Enumeration can outlive the virtual path. Only a captured
        // extension with a mode justifies replacing the physical desktop.
        if (live_ids.contains(device.m_device_id) && live.m_modes.contains(device.m_device_id)) {
          return FallbackDesktop::Lost;
        }
        stale_virtual = true;
        continue;
      }
      if (!live.m_modes.contains(device.m_device_id)) {
        return FallbackDesktop::Unavailable;
      }
      active_physical.insert(device.m_device_id);
    }
    return !stale_virtual && active_physical == live_ids ?
             FallbackDesktop::Intact : FallbackDesktop::Unavailable;
  }

  std::optional<EnumeratedDeviceList> RecoveryOperation::observe_no_physical_desktop(const ActiveTopology &live) {
    auto devices = display_.try_enumerate(display_device::DeviceEnumerationDetail::Minimal);
    if (!devices) {
      return std::nullopt;
    }

    std::set<std::string> active_virtual;
    for (const auto &device : *devices) {
      if (!codec::is_active_display_device(device)) {
        continue;
      }
      if (!codec::is_virtual_display_device(device) || device.m_device_id.empty()) {
        return std::nullopt;
      }
      active_virtual.insert(codec::normalize_device_id(device.m_device_id));
    }

    // Inconsistent topology and enumeration cannot prove the desktop was lost.
    for (const auto &id : codec::topology_device_set(live)) {
      if (!active_virtual.contains(codec::normalize_device_id(id))) {
        return std::nullopt;
      }
    }
    return devices;
  }

  std::optional<codec::ParsedSnapshot> RecoveryOperation::load_retry_current(RestoreState::SessionFallback &fallback) {
    auto current = storage_.load_with_metadata(SnapshotTier::Current);
    if (!current || current->snapshot.m_modes.empty()) {
      return std::nullopt;
    }
    const auto devices = display_.try_enumerate(display_device::DeviceEnumerationDetail::Minimal);
    if (!devices) {
      return std::nullopt;
    }

    const auto exclusions = state_.exclusions();
    std::set<std::string> present;
    for (const auto &device : *devices) {
      present.insert(codec::normalize_device_id(device.m_device_id.empty() ? device.m_display_name : device.m_device_id));
    }
    bool returned = false;
    bool recorded_absence = false;
    for (const auto &id : codec::topology_device_set(current->snapshot.m_topology)) {
      const auto normalized = codec::normalize_device_id(id);
      if (normalized.empty() || std::any_of(exclusions.begin(), exclusions.end(), [&](const auto &excluded) {
            return codec::normalize_device_id(excluded) == normalized;
          })) {
        continue;
      }
      if (present.contains(normalized)) {
        returned |= fallback.absent_current_devices.contains(normalized);
      } else {
        recorded_absence |= fallback.absent_current_devices.insert(normalized).second;
      }
    }
    if (recorded_absence) {
      state_.set_pending_session_fallback(fallback);
    }
    // The first retry only needs an untouched fallback. Further retries
    // require a checked absence followed by the return of a Current output.
    if (fallback.current_attempt == RestoreState::CurrentAttempt::Retried && !returned) {
      return std::nullopt;
    }
    return codec::filter_loaded_snapshot(std::move(*current), *devices, exclusions, "current");
  }

  RecoveryOutcome RecoveryOperation::run(const CancellationToken &token) {
    RecoveryOutcome outcome;
    if (token.is_cancelled()) {
      return outcome;
    }

    // AsyncDispatcher handles the cancellable grace period before entering
    // this operation. Once recovery begins, preserve its restore guard on a
    // later cancellation: topology/settings work may start on any branch.
    outcome.display_may_have_changed = true;
    state_.restore_attempted_unconfirmed.store(true, std::memory_order_release);

    const bool golden_first = state_.always_restore_from_golden.load(std::memory_order_acquire);
    if (!golden_first) {
      state_.set_pending_session_fallback(std::nullopt);
    }

    std::optional<Snapshot> restored;
    bool preserved_live_desktop = false;
    auto restored_session_tier = SnapshotTier::Current;
    codec::layout_rotation_map_t restored_layouts;
    std::optional<RestoreState::SessionFallback> preserved_fallback;
    using CurrentAttempt = RestoreState::CurrentAttempt;
    auto current_attempt = CurrentAttempt::NotFailed;
    Snapshot live_fallback;
    std::optional<EnumeratedDeviceList> repair_observation;

    // Golden or a newly usable Current can be refused without changing a
    // confirmed fallback. Keep it only if no settings were attempted and
    // stable readback agrees across the activation attempt.
    auto apply_with_fallback_guard = [&](const codec::ParsedSnapshot &loaded, const char *label,
                                         std::optional<RestoreState::SessionFallback> &fallback) {
      Snapshot before;
      const bool have_before = fallback &&
        read_stable_snapshot(before, std::chrono::milliseconds(2000), std::chrono::milliseconds(150), token, true);
      if (token.is_cancelled()) {
        return false;
      }
      state_.set_pending_session_fallback(std::nullopt);
      bool settings_attempted = false;
      if (apply_and_confirm(loaded, label, token, &settings_attempted)) {
        return true;
      }
      if (settings_attempted) {
        outcome.activated_topology = loaded.snapshot.m_topology;
      }
      Snapshot after;
      if (have_before && !settings_attempted && !token.is_cancelled() &&
          observe_fallback_desktop(before, fallback->snapshot.m_topology) != FallbackDesktop::Lost &&
          read_stable_snapshot(after, std::chrono::milliseconds(2000), std::chrono::milliseconds(150), token, true) &&
          codec::equal_snapshots_strict(before, after) &&
          topology::equal_origins(before.m_origins, after.m_origins) && !token.is_cancelled()) {
        state_.set_pending_session_fallback(fallback);
      } else {
        fallback.reset();
      }
      return false;
    };

    auto try_golden = [&]() -> bool {
      if (token.is_cancelled()) {
        return false;
      }
      auto golden = load_filtered(SnapshotTier::Golden, "golden");
      if (!golden) {
        return false;
      }
      if (should_skip_golden(golden->snapshot)) {
        return false;
      }
      if (!display_.validate_topology(golden->snapshot.m_topology)) {
        golden_health_.note_issue("invalid_topology");
        return false;
      }
      if (golden->snapshot.m_modes.empty()) {
        golden_health_.note_issue("restore_not_confirmed");
        return false;
      }
      auto fallback = state_.pending_session_fallback();
      if (apply_with_fallback_guard(*golden, "golden", fallback)) {
        if (token.is_cancelled()) {
          return false;
        }
        BOOST_LOG(info) << "Golden restore confirmed; clearing session restore snapshots.";
        outcome.staged_state_reset_attempted = true;
        outcome.staged_state_reset_succeeded = display_.reset_staged_apply_state();
        if (!outcome.staged_state_reset_succeeded) {
          BOOST_LOG(warning) << "Display helper v2: failed to clear staged APPLY state after confirmed golden restore.";
        }
        // The staged reset is uninterruptible; re-check before destroying the
        // session tiers so a supersession that arrived during it keeps them.
        if (token.is_cancelled()) {
          return false;
        }
        clear_session_snapshots_after_golden();
        golden_health_.clear_status("restore confirmed");
        restored = golden->snapshot;
        return true;
      }
      if (!token.is_cancelled()) {
        golden_health_.note_issue("restore_not_confirmed");
      }
      return false;
    };

    auto try_session = [&](SnapshotTier tier, const char *label, bool &attempted) -> bool {
      attempted = false;
      const bool retry_current = preserved_fallback && preserved_fallback->current_attempt != CurrentAttempt::NotFailed;
      auto loaded = retry_current ?
                      load_retry_current(*preserved_fallback) :
                      load_filtered(tier, label, repair_observation ? &*repair_observation : nullptr);
      if (!loaded) {
        BOOST_LOG(info) << label << " snapshot not available.";
        return false;
      }
      attempted = true;
      if (!display_.topology_is_valid(loaded->snapshot.m_topology)) {
        BOOST_LOG(info) << label << " snapshot rejected due to invalid topology.";
        return false;
      }
      if ((preserved_fallback || repair_observation) && loaded->snapshot.m_modes.empty()) {
        return false;
      }
      if (preserved_fallback) {
        const auto &previous = preserved_fallback->snapshot;
        const auto &current = loaded->snapshot;
        const auto &layouts = preserved_fallback->layout_rotations;
        const bool replay = !retry_current && replays_fallback_mode(previous, current, live_fallback);
        const bool untouched = matches_confirmed_fallback(*preserved_fallback, std::move(live_fallback), current) &&
                               (layouts.empty() || display_.current_layout_matches(layouts));
        if (!untouched && (retry_current || replay)) {
          return false;
        }
        if (retry_current) {
          // Compare in the request direction. An omitted field in Current
          // does not request a change to the confirmed Previous desktop.
          if (codec::recovery_snapshot_matches(previous, current) &&
              (!loaded->has_layout_data || std::ranges::includes(layouts, loaded->layout_rotations))) {
            return false;
          }
          current_attempt = CurrentAttempt::Retried;
        }
        if (untouched) {
          preserved_fallback.reset();
        }
      }
      bool preserve_live = false;
      if (auto live = live_desktop_to_preserve(loaded->snapshot)) {
        loaded->snapshot = std::move(*live);
        loaded->has_layout_data = false;
        loaded->layout_rotations.clear();
        preserve_live = true;
      }
      // Confirm the live desktop through the normal stable-read/quiet-period
      // gate. If it drifts, retry without applying a captured live topology.
      if (preserve_live ? confirm_matches(*loaded, label, token) :
                          apply_with_fallback_guard(*loaded, label, preserved_fallback)) {
        if (token.is_cancelled()) {
          return false;
        }
        preserved_live_desktop = preserve_live;
        restored_session_tier = tier;
        if (loaded->has_layout_data) {
          restored_layouts = std::move(loaded->layout_rotations);
        }
        outcome.staged_state_reset_attempted = true;
        outcome.staged_state_reset_succeeded = display_.reset_staged_apply_state();
        if (!outcome.staged_state_reset_succeeded) {
          BOOST_LOG(warning) << "Display helper v2: failed to clear staged APPLY state after confirmed session restore.";
        }
        state_.last_session_restore_success_ms.store(steady_now_ms(), std::memory_order_release);
        restored = loaded->snapshot;
        return true;
      }
      if (tier == SnapshotTier::Current && current_attempt != CurrentAttempt::Retried &&
          !loaded->snapshot.m_modes.empty() && !preserve_live) {
        current_attempt = CurrentAttempt::Failed;
      }
      return false;
    };

    bool tried_golden_before_previous = false;
    auto try_session_snapshots = [&]() -> bool {
      if (preserved_fallback && preserved_fallback->tier == SnapshotTier::Current) {
        return false;
      }
      bool attempted_current = false;
      if (try_session(SnapshotTier::Current, "current", attempted_current)) {
        // Confirmed on screen; skip only the tier housekeeping when a
        // supersession arrived after try_session's own cancellation check.
        if (!preserved_live_desktop && !token.is_cancelled()) {
          const bool promoted = storage_.promote_current_to_previous();
          if (golden_first && promoted && !storage_.exists(SnapshotTier::Current)) {
            restored_session_tier = SnapshotTier::Previous;
          }
        }
        return true;
      }

      if (preserved_fallback) {
        return false;
      }
      const bool current_snapshot_unavailable = !attempted_current;
      const bool prefer_golden_before_previous =
        state_.prefer_golden_if_current_missing.load(std::memory_order_acquire) && current_snapshot_unavailable;
      if (prefer_golden_before_previous &&
          storage_.exists(SnapshotTier::Previous) && storage_.exists(SnapshotTier::Golden)) {
        tried_golden_before_previous = true;
        BOOST_LOG(info) << "Restore: current snapshot unavailable; preferring golden snapshot over previous session snapshot.";
        if (try_golden()) {
          return true;
        }
      }

      bool attempted_previous = false;
      if (try_session(SnapshotTier::Previous, "previous", attempted_previous)) {
        if (!preserved_live_desktop && attempted_current && !token.is_cancelled()) {
          BOOST_LOG(warning) << "Restore: previous snapshot recovered the desktop; retaining the unconfirmed current baseline for a later restore.";
        }
        return true;
      }
      (void) attempted_previous;
      return false;
    };

    if (golden_first) {
      // Prefer golden snapshot, fallback to session snapshots
      BOOST_LOG(info) << "Restore: using golden-first strategy (always_restore_from_golden=true)";
      if (try_golden()) {
        outcome.success = true;
        outcome.snapshot = restored;
        return outcome;
      }
      // Golden failed. Session snapshots can keep the machine usable, but they
      // cannot complete a request whose configured authoritative baseline is
      // still pending. An intact confirmed fallback can keep its live modes.
      // A lost topology or a failed golden mutation can need fallback again.
      if (token.is_cancelled()) {
        return outcome;
      }
      const auto fallback = state_.pending_session_fallback();
      if (fallback && golden_restore_is_pending()) {
        auto live = display_.capture_snapshot();
        auto observation = observe_fallback_desktop(live, fallback->snapshot.m_topology);
        const auto recheck = [&] {
          if (wait_with_cancel(std::chrono::milliseconds(150), token)) {
            live = display_.capture_snapshot();
            observation = observe_fallback_desktop(live, fallback->snapshot.m_topology);
          }
        };
        if (observation == FallbackDesktop::Unavailable) {
          recheck();
        }
        if (observation == FallbackDesktop::Lost) {
          // Windows can omit an unidentified path from both topology and
          // modes. Recheck a strict subset once, even after an unreadable
          // sample. A replacement or virtual extension still needs repair.
          const auto visible = codec::topology_device_set(live.m_topology);
          const auto required = codec::topology_device_set(fallback->snapshot.m_topology);
          if (!visible.empty() && visible.size() < required.size() &&
              std::includes(required.begin(), required.end(), visible.begin(), visible.end())) {
            recheck();
          }
        }
        if (token.is_cancelled()) {
          return outcome;
        }
        if (observation == FallbackDesktop::Unavailable) {
          if (live.m_topology.empty() || live.m_modes.empty()) {
            repair_observation = observe_no_physical_desktop(live.m_topology);
          }
          if (!repair_observation) {
            return outcome;
          }
        }
        if (observation == FallbackDesktop::Intact) {
          preserved_fallback = fallback;
          live_fallback = std::move(live);
        }
      }
      if (!preserved_fallback) {
        state_.set_pending_session_fallback(std::nullopt);
      }

      if (!try_session_snapshots()) {
        return outcome;
      }

      if (golden_restore_is_pending()) {
        restored->m_topology = codec::canonical_topology(std::move(restored->m_topology));
        state_.set_pending_session_fallback(RestoreState::SessionFallback {
          restored_session_tier,
          std::move(*restored),
          current_attempt,
          {},
          std::move(restored_layouts),
        });
        BOOST_LOG(info) << "Restore: session fallback confirmed while golden snapshot remains pending.";
        return outcome;
      }

      golden_health_.register_unresolved("session fallback accepted");
      state_.set_pending_session_fallback(std::nullopt);
      outcome.success = true;
      outcome.snapshot = restored;
      return outcome;
    }

    // Default: prefer session snapshots, fallback to golden
    if (try_session_snapshots()) {
      if (tried_golden_before_previous) {
        golden_health_.register_unresolved("session fallback accepted");
      }
      outcome.success = true;
      outcome.snapshot = restored;
      return outcome;
    }
    if (tried_golden_before_previous) {
      return outcome;
    }
    const bool restored_golden = try_golden();
    outcome.success = restored_golden;
    outcome.snapshot = restored;
    return outcome;
  }

  RecoveryValidationOperation::RecoveryValidationOperation(
    SnapshotService &snapshot_service,
    IClock &clock)
    : snapshot_service_(snapshot_service),
      clock_(clock) {}

  bool RecoveryValidationOperation::run(const Snapshot &snapshot, const CancellationToken &token) {
    if (token.is_cancelled()) {
      return false;
    }

    clock_.sleep_for(std::chrono::milliseconds(250));

    if (token.is_cancelled()) {
      return false;
    }

    return snapshot_service_.matches_current(snapshot);
  }
}  // namespace display_helper::v2
