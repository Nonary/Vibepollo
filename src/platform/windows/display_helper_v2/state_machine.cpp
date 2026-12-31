#include "src/platform/windows/display_helper_v2/state_machine.h"

#include "src/platform/windows/display_helper_v2/diagnostics.h"

#include <algorithm>
#include <array>
#include <boost/algorithm/string/predicate.hpp>
#include <exception>
#include <iterator>
#include <utility>

namespace display_helper::v2 {
  namespace {
    constexpr auto kRecoveryFeedbackQuietPeriod = std::chrono::milliseconds(1000);
    constexpr auto kRecoveryObservationRecheckDelay = std::chrono::milliseconds(250);
    constexpr unsigned kMaxRecoveryObservationRechecks = 3;
    // Allow a second 500 ms debounce interval for the matching arrival.
    constexpr auto kRecoveryReplugInterval = std::chrono::seconds(1);
    constexpr std::size_t kMaxVirtualIdentityDiscoveriesPerSession = 2;
    constexpr std::size_t kMaxVirtualIdentityRepairsPerSession = 2;

    bool is_exclusive_request(const ApplyRequest &request) {
      return request.virtual_layout && boost::iequals(*request.virtual_layout, "exclusive");
    }

    bool is_exclusive_singleton(const ActiveTopology &topology, const std::string &device_id) {
      return topology.size() == 1 && topology.front().size() == 1 &&
             boost::iequals(topology.front().front(), device_id);
    }

    bool ensure_exclusive_topology(ApplyRequest &request) {
      if (!is_exclusive_request(request)) {
        return true;
      }
      if (!request.configuration || request.configuration->m_device_id.empty()) {
        return false;
      }

      // Exclusive owns exactly its configured device. Never let a stale
      // nonempty topology broaden that contract or silently retarget the apply.
      const ActiveTopology expected {{request.configuration->m_device_id}};
      if (request.topology && !request.topology->empty() && !is_exclusive_singleton(*request.topology, request.configuration->m_device_id)) {
        return false;
      }
      request.topology = expected;
      return true;
    }

    void reset_exclusive_rollback_snapshot_for_verified_reapply(ApplyRequest &request, bool session_was_verified) {
      if (session_was_verified && is_exclusive_request(request)) {
        request.exclusive_pre_apply_topology.reset();
      }
    }

    const char *state_to_string(State state) {
      switch (state) {
        case State::Waiting:
          return "Waiting";
        case State::InProgress:
          return "InProgress";
        case State::Verification:
          return "Verification";
        case State::Recovery:
          return "Recovery";
        case State::RecoveryValidation:
          return "RecoveryValidation";
        case State::EventLoop:
          return "EventLoop";
        case State::VirtualDisplayMonitoring:
          return "VirtualDisplayMonitoring";
        default:
          return "Unknown";
      }
    }

    const char *action_to_string(ApplyAction action) {
      switch (action) {
        case ApplyAction::Apply:
          return "Apply";
        case ApplyAction::Revert:
          return "Revert";
        case ApplyAction::Disarm:
          return "Disarm";
        case ApplyAction::ExportGolden:
          return "ExportGolden";
        case ApplyAction::SnapshotCurrent:
          return "SnapshotCurrent";
        case ApplyAction::Reset:
          return "Reset";
        case ApplyAction::Ping:
          return "Ping";
        case ApplyAction::Stop:
          return "Stop";
        default:
          return "Unknown";
      }
    }

    const char *display_event_to_string(DisplayEvent event) {
      switch (event) {
        case DisplayEvent::DisplayChange:
          return "DisplayChange";
        case DisplayEvent::PowerResume:
          return "PowerResume";
        case DisplayEvent::DeviceArrival:
          return "DeviceArrival";
        case DisplayEvent::DeviceRemoval:
          return "DeviceRemoval";
        default:
          return "Unknown";
      }
    }

    RecoveryStatus to_wire_status(recovery_status::status status) {
      return static_cast<RecoveryStatus>(status);
    }

    const char *apply_status_to_string(ApplyStatus status) {
      switch (status) {
        case ApplyStatus::Ok:
          return "Ok";
        case ApplyStatus::HelperUnavailable:
          return "HelperUnavailable";
        case ApplyStatus::InvalidRequest:
          return "InvalidRequest";
        case ApplyStatus::VerificationFailed:
          return "VerificationFailed";
        case ApplyStatus::NeedsVirtualDisplayReset:
          return "NeedsVirtualDisplayReset";
        case ApplyStatus::Retryable:
          return "Retryable";
        case ApplyStatus::Fatal:
          return "Fatal";
        case ApplyStatus::HdrStateFailed:
          return "HdrStateFailed";
        default:
          return "Unknown";
      }
    }
  }  // namespace
  std::optional<std::pair<Snapshot, codec::layout_rotation_map_t>> SnapshotLedger::capture_filtered(const std::vector<std::string> &exclusions, const char *reason) {
    auto snap = service_.capture();
    if (!service_.topology_is_valid(snap.m_topology)) {
      BOOST_LOG(warning) << "Skipping display snapshot save (" << (reason ? reason : "snapshot")
                         << "); topology is invalid or empty.";
      return std::nullopt;
    }

    std::string reject_reason;
    auto filtered = codec::filter_snapshot_for_save(std::move(snap), service_.enumerate(), exclusions, reject_reason);
    if (!filtered) {
      BOOST_LOG(warning) << "Skipping display snapshot save (" << (reason ? reason : "snapshot")
                         << "); " << reject_reason << ".";
      return std::nullopt;
    }

    // Positions are part of the saved display baseline. Windows gathers them
    // through a separate enumeration from the active topology, so a transient
    // query mismatch can leave a retained output without an origin. Reject the
    // capture so callers retry instead of persisting an incomplete layout.
    for (const auto &device_id : codec::flatten_topology_device_ids(filtered->m_topology)) {
      if (!filtered->m_origins.count(device_id)) {
        BOOST_LOG(warning) << "Skipping display snapshot save (" << (reason ? reason : "snapshot")
                           << "); captured origin missing for topology device: " << device_id << ".";
        return std::nullopt;
      }
    }

    const auto layout_ids_vec = codec::flatten_topology_device_ids(filtered->m_topology);
    const std::set<std::string> layout_ids(layout_ids_vec.begin(), layout_ids_vec.end());
    auto layouts = service_.capture_layouts(layout_ids);
    return std::make_pair(std::move(*filtered), std::move(layouts));
  }

  bool SnapshotLedger::capture_filtered_and_save(SnapshotTier tier, const std::vector<std::string> &exclusions, const char *reason) {
    const char *why = reason ? reason : "snapshot";
    constexpr int kMaxAttempts = 3;
    for (int attempt = 1; attempt <= kMaxAttempts; ++attempt) {
      if (auto captured = capture_filtered(exclusions, why)) {
        if (persistence_.storage().save(tier, captured->first, captured->second)) {
          if (attempt > 1) {
            BOOST_LOG(info) << "Display snapshot save succeeded on retry #" << attempt << " (" << why << ").";
          }
          return true;
        }
      }
      if (attempt < kMaxAttempts) {
        BOOST_LOG(info) << "Display snapshot save retry #" << (attempt + 1) << " scheduled (" << why << ").";
        clock_.sleep_for(std::chrono::milliseconds(50));
      }
    }
    return false;
  }

  bool SnapshotLedger::refresh_current_preserving_previous(const std::vector<std::string> &exclusions) {
    // Capture first; a failed capture must never destroy the existing baseline
    // chain (53cd8b4c / 62839421).
    constexpr int kMaxAttempts = 3;
    std::optional<std::pair<Snapshot, codec::layout_rotation_map_t>> captured;
    for (int attempt = 1; attempt <= kMaxAttempts && !captured; ++attempt) {
      captured = capture_filtered(exclusions, "snapshot-only");
      if (!captured && attempt < kMaxAttempts) {
        BOOST_LOG(info) << "Current session snapshot capture retry #" << (attempt + 1) << " scheduled.";
        clock_.sleep_for(std::chrono::milliseconds(50));
      }
    }
    if (!captured) {
      BOOST_LOG(info) << "Refreshed current session snapshot (snapshot-only): false";
      return false;
    }

    auto &storage = persistence_.storage();
    if (auto current = storage.load_with_metadata(SnapshotTier::Current)) {
      if (!storage.save(SnapshotTier::Previous, current->snapshot, current->layout_rotations)) {
        BOOST_LOG(warning) << "Failed to refresh session snapshot history (snapshot-only): current->previous copy failed.";
      }
    }

    const bool replaced = storage.save(SnapshotTier::Current, captured->first, captured->second);
    BOOST_LOG(info) << "Refreshed current session snapshot (snapshot-only): " << (replaced ? "true" : "false");
    return replaced;
  }

  std::optional<ActiveTopology> SnapshotLedger::topology_with_returned_baseline_devices(
    const std::string &virtual_device_id,
    const std::vector<std::string> &exclusions,
    std::set<std::string> &observed_absent_devices,
    std::set<std::string> &observed_disabled_devices) {
    display_device::EnumeratedDeviceList devices;
    ActiveTopology active_topology;
    try {
      const auto enumerated = service_.try_enumerate();
      if (!enumerated) {
        return std::nullopt;
      }
      devices = *enumerated;
      active_topology = service_.capture().m_topology;
    } catch (const std::exception &ex) {
      BOOST_LOG(debug) << "Display helper: physical return observation unavailable: " << ex.what();
      return std::nullopt;
    }

    const auto contains_id = [](const auto &ids, const std::string &needle) {
      return std::any_of(ids.begin(), ids.end(), [&needle](const std::string &candidate) {
        return boost::iequals(candidate, needle);
      });
    };
    const auto topology_contains = [&contains_id](const ActiveTopology &topology, const std::string &needle) {
      return std::any_of(topology.begin(), topology.end(), [&contains_id, &needle](const auto &group) {
        return contains_id(group, needle);
      });
    };
    if (virtual_device_id.empty() ||
        active_topology.empty() ||
        !topology_contains(active_topology, virtual_device_id)) {
      return std::nullopt;
    }

    // Require every captured active path, including the virtual target, to be
    // represented before changing the session's observations.
    for (const auto &group : active_topology) {
      for (const auto &id : group) {
        if (id.empty() || !std::any_of(devices.begin(), devices.end(), [&](const auto &device) {
              return boost::iequals(device.m_device_id, id) && device.m_info.has_value();
            })) {
          return std::nullopt;
        }
      }
    }

    const auto excluded = [&exclusions](const std::string &needle) {
      return std::any_of(exclusions.begin(), exclusions.end(), [&needle](const std::string &candidate) {
        return boost::iequals(candidate, needle);
      });
    };
    const auto returned_physical_device = [&devices, &observed_absent_devices, &observed_disabled_devices](const std::string &needle) {
      const auto found = std::find_if(devices.begin(), devices.end(), [&needle](const auto &device) {
        return !device.m_device_id.empty() && boost::iequals(device.m_device_id, needle);
      });
      const auto normalized = codec::normalize_device_id(needle);
      if (found == devices.end()) {
        // A saved active baseline provides layout intent; a disappearance
        // distinguishes a powered-off monitor from a connected disabled one.
        if (!observed_disabled_devices.contains(normalized)) {
          observed_absent_devices.insert(normalized);
        }
        return false;
      }
      if (codec::is_virtual_display_device(*found)) {
        observed_absent_devices.erase(normalized);
        return false;
      }
      if (found->m_info.has_value()) {
        // A healthy return completes this power cycle. Do not let its old
        // disappearance override a later deliberate disable while connected.
        observed_absent_devices.erase(normalized);
        observed_disabled_devices.erase(normalized);
        return true;
      }
      if (observed_absent_devices.contains(normalized)) {
        return true;
      }
      // Seeing a connected disabled output is newer intent than the saved
      // baseline. Keep it passive through subsequent power cycles until an
      // active observation establishes that it has been enabled again.
      observed_disabled_devices.insert(normalized);
      return false;
    };

    std::optional<Snapshot> baseline;
    for (const auto tier : persistence_.recovery_order()) {
      auto loaded = persistence_.storage().load(tier);
      if (loaded && !loaded->m_topology.empty()) {
        baseline = std::move(loaded);
        break;
      }
    }
    if (!baseline) {
      return std::nullopt;
    }

    ActiveTopology candidate = active_topology;
    bool added_device = false;
    for (const auto &baseline_group : baseline->m_topology) {
      std::vector<std::string> active_group;
      for (const auto &device_id : baseline_group) {
        if (!device_id.empty() &&
            !boost::iequals(device_id, virtual_device_id) &&
            !excluded(device_id) &&
            returned_physical_device(device_id)) {
          active_group.push_back(device_id);
        }
      }

      std::vector<std::string> missing_group;
      std::copy_if(
        active_group.begin(),
        active_group.end(),
        std::back_inserter(missing_group),
        [&topology_contains, &active_topology](const std::string &device_id) {
          return !topology_contains(active_topology, device_id);
        });
      if (missing_group.empty()) {
        continue;
      }

      auto destination = std::find_if(candidate.begin(), candidate.end(), [&contains_id, &active_group](const auto &live_group) {
        return std::any_of(active_group.begin(), active_group.end(), [&contains_id, &live_group](const std::string &device_id) {
          return contains_id(live_group, device_id);
        });
      });
      if (destination == candidate.end()) {
        candidate.push_back(std::move(active_group));
      } else {
        destination->insert(destination->end(), missing_group.begin(), missing_group.end());
      }
      added_device = true;
    }

    if (!added_device) {
      return std::nullopt;
    }

    return candidate;
  }

  bool SnapshotLedger::RestoreDisplayObservation::needs_activation(const RestoreState &state) const {
    if (without_physical_desktop) {
      return !restorable.empty();
    }
    // An unrelated output can stay active while a required monitor is
    // disabled. Check the confirmed fallback or the first usable restore tier.
    if (const auto fallback = state.pending_session_fallback()) {
      const auto tier = tier_fully_active.find(fallback->tier);
      return tier != tier_fully_active.end() && !tier->second;
    }
    auto order = std::array {SnapshotTier::Current, SnapshotTier::Previous, SnapshotTier::Golden};
    if (state.always_restore_from_golden.load(std::memory_order_acquire)) {
      order = {SnapshotTier::Golden, SnapshotTier::Current, SnapshotTier::Previous};
    } else if (state.prefer_golden_if_current_missing.load(std::memory_order_acquire)) {
      order = {SnapshotTier::Current, SnapshotTier::Golden, SnapshotTier::Previous};
    }
    for (const auto tier : order) {
      if (const auto it = tier_fully_active.find(tier); it != tier_fully_active.end()) {
        return !it->second;
      }
    }
    return false;
  }

  std::optional<SnapshotLedger::RestoreDisplayObservation> SnapshotLedger::observe_restore_displays(
    const std::vector<std::string> &exclusions
  ) {
    try {
      const auto devices = service_.try_enumerate();
      if (!devices) {
        return std::nullopt;
      }

      RestoreDisplayObservation observation;
      std::set<std::string> available_ids;
      std::set<std::string> active_virtual;
      bool active_physical_or_unknown = false;
      for (const auto &device : *devices) {
        const auto id = codec::normalize_device_id(device.m_device_id.empty() ? device.m_display_name : device.m_device_id);
        const bool is_virtual = codec::is_virtual_display_device(device);
        if (!id.empty()) {
          available_ids.insert(id);
          if (!is_virtual) {
            observation.present.insert(id);
          }
        }
        if (codec::is_active_display_device(device)) {
          active_physical_or_unknown |= !is_virtual || id.empty();
          if (!id.empty()) {
            auto &active = is_virtual ? active_virtual : observation.active_physical;
            active.insert(id);
          }
        }
      }
      observation.without_physical_desktop = !active_physical_or_unknown;

      // A virtual path can outlive its desktop in enumeration. Require a
      // capture showing both physical and virtual paths with active modes.
      bool virtual_extension = false;
      if (!active_virtual.empty() && !observation.active_physical.empty()) {
        const auto live = service_.capture();
        std::set<std::string> confirmed;
        for (const auto &id : codec::topology_device_set(live.m_topology)) {
          if (live.m_modes.contains(id)) {
            confirmed.insert(codec::normalize_device_id(id));
          }
        }
        virtual_extension = std::ranges::includes(confirmed, observation.active_physical) &&
                            std::ranges::any_of(active_virtual, [&](const auto &id) { return confirmed.contains(id); });
      }

      for (const auto tier : {SnapshotTier::Current, SnapshotTier::Previous, SnapshotTier::Golden}) {
        auto loaded = persistence_.storage().load_with_metadata(tier);
        if (!loaded) {
          continue;
        }
        if (!loaded->snapshot.m_modes.empty()) {
          for (const auto &id : codec::topology_device_set(loaded->snapshot.m_topology)) {
            const auto normalized = codec::normalize_device_id(id);
            if (!normalized.empty() && !available_ids.contains(normalized) &&
                std::none_of(exclusions.begin(), exclusions.end(), [&](const auto &excluded) {
                  return codec::normalize_device_id(excluded) == normalized;
                })) {
              observation.missing_saved_display = true;
              if (tier == SnapshotTier::Current) {
                observation.missing_current_devices.insert(normalized);
              }
            }
          }
        }
        const auto eligible = codec::filter_loaded_snapshot(std::move(*loaded), *devices, exclusions, "physical return");
        if (eligible && !eligible->snapshot.m_modes.empty() &&
            service_.topology_is_valid(eligible->snapshot.m_topology)) {
          bool fully_active = !virtual_extension;
          for (const auto &id : codec::topology_device_set(eligible->snapshot.m_topology)) {
            const auto normalized = codec::normalize_device_id(id);
            observation.restorable.insert(normalized);
            fully_active &= observation.active_physical.contains(normalized);
          }
          observation.tier_fully_active.emplace(tier, fully_active);
        }
      }
      return observation;
    } catch (const std::exception &ex) {
      BOOST_LOG(debug) << "Display helper: physical baseline observation unavailable: " << ex.what();
      return std::nullopt;
    }
  }

  StateMachine::StateMachine(
    ApplyPipeline &apply,
    RecoveryPipeline &recovery,
    SnapshotLedger &snapshots,
    SystemPorts &system,
    IVirtualDisplayDriver &virtual_display,
    GoldenHealth &golden_health,
    RestoreState &restore_state)
    : apply_(apply),
      recovery_(recovery),
      snapshots_(snapshots),
      system_(system),
      virtual_display_(virtual_display),
      golden_health_(golden_health),
      restore_state_(restore_state) {}

  std::vector<std::string> StateMachine::exclusions_vector() const {
    return {snapshot_blacklist_.begin(), snapshot_blacklist_.end()};
  }

  void StateMachine::update_blacklist(const std::vector<std::string> &exclude_devices) {
    snapshot_blacklist_.clear();
    for (const auto &id : exclude_devices) {
      if (!id.empty()) {
        snapshot_blacklist_.insert(id);
      }
    }
    restore_state_.set_exclusions(exclusions_vector());
  }

  void StateMachine::start_recovery(std::chrono::milliseconds delay, ApplyAction trigger) {
    // Recovery supersedes verified-session compatibility work that has not
    // started. An already-running blank must finish its restore half, but
    // queued work must not toggle the topology recovery is about to own.
    system_.clear_pending_hdr_blank();
    recovery_staged_state_reset_succeeded_.reset();
    deferred_recovery_display_event_.reset();
    recent_recovery_removal_.reset();
    if (auto observation = snapshots_.observe_restore_displays(exclusions_vector())) {
      discard_inactive_wake_evidence(observation->active_physical);
      restore_state_.record_physical_observation(
        observation->present, observation->without_physical_desktop, observation->missing_current_devices);
      recovery_baseline_present_devices_ = std::move(observation->present);
      recovery_baseline_active_devices_ = std::move(observation->active_physical);
      recovery_baseline_missing_saved_display_ = observation->missing_saved_display;
    }
    transition(State::Recovery, trigger);
    active_mutation_worker_ = ActiveMutationWorker {
      .kind = MutationWorkerKind::Recovery,
      .generation = recovery_.dispatch_recovery(delay),
    };
    const auto ticket = recovery_status_policy_.ticket();
    if (ticket != 0) {
      recovery_status_policy_.restart(active_mutation_worker_->generation, recovery_status_policy_.epoch());
    }
  }

  void StateMachine::clear_recovery_state(bool delete_restore_task) {
    pending_recovery_return_hint_.reset();
    recovery_status_policy_.supersede();
    scheduler_.disarm();
    restore_state_.reset_request_progress();
    recovery_armed_ = false;
    display_changes_pending_recovery_ = false;
    explicit_recovery_required_ = false;
    last_apply_started_.reset();
    reset_transient_disconnect_settlement();
    system_.disarm_heartbeat();
    recovery_snapshot_.reset();
    recovery_event_feedback_quiet_until_.reset();
    deferred_recovery_display_event_.reset();
    recovery_baseline_present_devices_.reset();
    virtual_identity_discoveries_remaining_ = 0;
    virtual_identity_repairs_remaining_ = 0;
    baseline_topology_repair_available_ = false;
    baseline_topology_repair_in_flight_ = false;
    observed_absent_baseline_devices_.clear();
    observed_disabled_baseline_devices_.clear();
    expected_topology_.reset();
    if (delete_restore_task) {
      system_.delete_restore_task();
      restore_task_created_ = false;
    }
  }

  void StateMachine::activate_recovery_lease() {
    // A verified APPLY or a partial mutation must remain recoverable until an
    // explicit DISARM/RESET or a confirmed restore clears it. In particular, a
    // failed replacement APPLY must not drop the lease established by the
    // previous live session.
    recovery_armed_ = true;
    display_changes_pending_recovery_ = true;
    apply_recovery_policy_from_current_request();
  }

  void StateMachine::apply_recovery_policy_from_current_request() {
    restore_state_.always_restore_from_golden.store(
      current_request_.prefer_golden_first,
      std::memory_order_release);
    restore_state_.restore_on_disconnect.store(
      current_request_.restore_on_disconnect,
      std::memory_order_release);
    snapshots_.set_prefer_golden_first(current_request_.prefer_golden_first);
  }

  void StateMachine::send_apply_result(ApplyStatus status) {
    if (apply_result_sent_ || !apply_result_callback_) {
      return;
    }
    apply_result_sent_ = true;
    apply_result_callback_(status, current_connection_epoch_, current_request_.request_id);
  }

  void StateMachine::send_verification_result(bool success) {
    if (verification_result_sent_ || !verification_result_callback_) {
      return;
    }
    verification_result_sent_ = true;
    verification_result_callback_(success, current_connection_epoch_, current_request_.request_id);
  }

  void StateMachine::send_snapshot_result(bool success, std::uint64_t connection_epoch, std::uint64_t request_id) {
    if (snapshot_result_callback_) {
      snapshot_result_callback_(success, connection_epoch, request_id);
    }
  }

  void StateMachine::send_refresh_rate_result(bool success, std::uint64_t connection_epoch, std::uint64_t request_id) {
    if (refresh_rate_result_callback_) {
      refresh_rate_result_callback_(success, connection_epoch, request_id);
    }
  }

  void StateMachine::enter_steady_state() {
    if (current_request_.virtual_layout.has_value()) {
      if (baseline_topology_repair_available_ && current_request_.configuration) {
        // A monitor can already be powered off when APPLY verifies. Observe
        // its absence now so the first return event retains that evidence.
        (void) snapshots_.topology_with_returned_baseline_devices(
          current_request_.configuration->m_device_id,
          exclusions_vector(),
          observed_absent_baseline_devices_,
          observed_disabled_baseline_devices_);
      }
      transition(State::VirtualDisplayMonitoring, ApplyAction::Apply, ApplyStatus::Ok);
    } else {
      transition(State::Waiting, ApplyAction::Apply, ApplyStatus::Ok);
    }
  }

  void StateMachine::reset_apply_verification_state() {
    verification_reapply_available_ = false;
  }

  void StateMachine::reset_transient_disconnect_settlement() {
    transient_disconnect_settlement_requested_ = false;
    transient_disconnect_check_pending_ = false;
    transient_disconnect_repair_in_flight_ = false;
    transient_disconnect_settlement_deferred_by_staged_reset_ = false;
    transient_disconnect_settlement_deferred_final_check_ = false;
    transient_disconnect_final_check_pending_ = false;
    next_transient_disconnect_check_ = 0;
    transient_disconnect_topology_.reset();
    transient_disconnect_rollback_verification_ = false;
  }

  void StateMachine::defer_transient_disconnect_settlement_for_staged_reset() {
    if (!transient_disconnect_settlement_requested_) {
      return;
    }

    if (transient_disconnect_check_pending_) {
      // A delayed disconnect check can be waiting in AsyncDispatcher's timer
      // queue while RESET reaches the worker first. Invalidate that old result
      // before RESET drains any newer mutation intent.
      system_.cancel_operations();
      transient_disconnect_check_pending_ = false;
      if (transient_disconnect_final_check_pending_) {
        transient_disconnect_settlement_deferred_final_check_ = true;
      } else if (next_transient_disconnect_check_ > 0) {
        // A canceled timer has not consumed a verification attempt.
        --next_transient_disconnect_check_;
      }
    }
    transient_disconnect_settlement_deferred_by_staged_reset_ = true;
    transient_disconnect_final_check_pending_ = false;
  }

  void StateMachine::resume_transient_disconnect_settlement_after_staged_reset() {
    if (!transient_disconnect_settlement_deferred_by_staged_reset_ || staged_state_reset_pending_) {
      return;
    }

    transient_disconnect_settlement_deferred_by_staged_reset_ = false;
    if (!transient_disconnect_settlement_requested_ || mutation_worker_active()) {
      return;
    }
    if (!session_was_verified_ && state_ == State::Verification) {
      // Let the original Apply gate complete before starting a second readback.
      // Its completion will resume the still-pending disconnect settlement.
      return;
    }

    if (transient_disconnect_settlement_deferred_final_check_) {
      transient_disconnect_settlement_deferred_final_check_ = false;
      dispatch_transient_disconnect_final_verification();
      return;
    }

    // A queued identity repair that survives connection-epoch validation takes
    // ownership after RESET and continues through its normal Apply/verification
    // lifecycle. Otherwise the deferred bounded check resumes after RESET.
    if (!transient_disconnect_check_pending_) {
      prepare_transient_disconnect_settlement();
    }
    (void) dispatch_next_transient_disconnect_verification();
  }

  void StateMachine::prepare_transient_disconnect_settlement() {
    // The disconnected 250/750ms verify-before-repair sequence owns this
    // request once the pipe breaks. Cancel any read-only verification that was
    // still completing for the connected session.
    if (session_was_verified_ && state_ == State::Verification) {
      system_.cancel_operations();
    }
    reset_apply_verification_state();
  }

  bool StateMachine::dispatch_next_verification_reapply() {
    if (!verification_reapply_available_) {
      return false;
    }

    verification_reapply_available_ = false;
    BOOST_LOG(warning) << "Display helper: initial verification did not stick; repairing SettingsManager state once.";
    transition(State::InProgress, ApplyAction::Apply, ApplyStatus::VerificationFailed);
    dispatch_settings_only_repair();
    return true;
  }

  bool StateMachine::dispatch_next_transient_disconnect_verification() {
    if (staged_state_reset_pending_ && transient_disconnect_settlement_requested_) {
      transient_disconnect_settlement_deferred_by_staged_reset_ = true;
      return true;
    }

    static constexpr std::array kDelays {
      std::chrono::milliseconds(250),
      std::chrono::milliseconds(750),
    };
    if (transient_disconnect_check_pending_) {
      return true;
    }
    if (!transient_disconnect_settlement_requested_ || !current_request_.configuration) {
      reset_transient_disconnect_settlement();
      return false;
    }
    if (next_transient_disconnect_check_ >= kDelays.size()) {
      if (transient_disconnect_topology_ && !transient_disconnect_topology_->empty() &&
          (transient_disconnect_rollback_verification_ || is_exclusive_request(current_request_))) {
        // Keep the exact topology and settlement ownership through the final
        // probe. Resetting here would make its completion look superseded;
        // rollback also needs its saved topology because the current identity
        // was retired by the replacement attempt.
        dispatch_transient_disconnect_final_verification();
        return true;
      }
      reset_transient_disconnect_settlement();
      return false;
    }

    const auto delay = kDelays[next_transient_disconnect_check_++];
    transient_disconnect_check_pending_ = true;
    BOOST_LOG(info) << "Display helper: validating recent disconnected APPLY after " << delay.count()
                    << "ms before deciding whether a repair is needed.";
    transition(State::Verification, ApplyAction::Apply);
    const auto verification_topology = (is_exclusive_request(current_request_) || transient_disconnect_rollback_verification_) ?
                                         (transient_disconnect_topology_ ? transient_disconnect_topology_ : current_request_.topology) :
                                         std::nullopt;
    apply_.dispatch_verification(
      transient_disconnect_verification_request(),
      verification_topology,
      transient_disconnect_rollback_verification_ ? std::nullopt : resolved_target_,
      delay,
      VerificationPurpose::TransientDisconnect
    );
    return true;
  }

  void StateMachine::dispatch_transient_disconnect_final_verification() {
    transient_disconnect_check_pending_ = true;
    transient_disconnect_final_check_pending_ = true;
    transition(State::Verification, ApplyAction::Apply);
    apply_.dispatch_verification(
      transient_disconnect_verification_request(),
      transient_disconnect_topology_ ? transient_disconnect_topology_ : current_request_.topology,
      transient_disconnect_rollback_verification_ ? std::nullopt : resolved_target_,
      std::chrono::milliseconds(0),
      VerificationPurpose::TransientDisconnectFinal
    );
  }

  void StateMachine::dispatch_transient_disconnect_repair() {
    // The failed verification owns the decision. Cancel every remaining
    // delayed check before the repair so its old snapshot cannot race a new
    // topology/mode apply on the serialized dispatcher.
    system_.cancel_operations();
    transient_disconnect_check_pending_ = false;
    transient_disconnect_repair_in_flight_ = true;
    BOOST_LOG(warning) << "Display helper: recent disconnected APPLY did not stick; repairing now.";
    transition(State::InProgress, ApplyAction::Apply, ApplyStatus::VerificationFailed);
    dispatch_settings_only_repair();
  }

  void StateMachine::dispatch_exclusive_topology_rollback() {
    if (!is_exclusive_request(current_request_) || !current_request_.exclusive_pre_apply_topology || current_request_.exclusive_pre_apply_topology->empty()) {
      return;
    }

    auto rollback = current_request_;
    rollback.settings_only_repair = false;
    rollback.exclusive_topology_rollback_only = true;
    transition(State::InProgress, ApplyAction::Apply, ApplyStatus::VerificationFailed);
    dispatch_apply_worker(rollback, std::chrono::milliseconds(0), false);
  }

  void StateMachine::dispatch_settings_only_repair() {
    auto repair = current_request_;
    repair.settings_only_repair = true;
    repair.repair_target = resolved_target_;
    dispatch_apply_worker(repair, std::chrono::milliseconds(0), false);
  }

  void StateMachine::dispatch_apply_worker(
    const ApplyRequest &request,
    std::chrono::milliseconds delay,
    bool reset_virtual_display) {
    active_mutation_worker_ = ActiveMutationWorker {
      .kind = MutationWorkerKind::Apply,
      .generation = apply_.dispatch_apply(request, delay, reset_virtual_display),
    };
  }

  bool StateMachine::mutation_worker_active() const {
    return active_mutation_worker_.has_value();
  }

  bool StateMachine::owns_active_worker(MutationWorkerKind kind, std::uint64_t generation) const {
    return active_mutation_worker_ &&
           active_mutation_worker_->kind == kind &&
           active_mutation_worker_->generation == generation;
  }

  bool StateMachine::refresh_targets_active_request(const std::string &device_id) const {
    return current_request_.configuration &&
           (boost::iequals(current_request_.configuration->m_device_id, device_id) ||
            (current_request_.configuration->m_device_id.empty() &&
             resolved_target_ &&
             std::any_of(
               resolved_target_->duplicate_device_ids.begin(),
               resolved_target_->duplicate_device_ids.end(),
               [&device_id](const std::string &candidate) {
                 return boost::iequals(candidate, device_id);
               })));
  }

  bool StateMachine::virtual_identity_repair_available() const {
    return virtual_identity_repairs_remaining_ > 0;
  }

  bool StateMachine::consume_virtual_identity_discovery() {
    if (virtual_identity_discoveries_remaining_ == 0) {
      return false;
    }
    --virtual_identity_discoveries_remaining_;
    return true;
  }

  bool StateMachine::consume_virtual_identity_repair() {
    if (!virtual_identity_repair_available()) {
      return false;
    }
    --virtual_identity_repairs_remaining_;
    return true;
  }

  void StateMachine::queue_after_active_mutation(
    DeferredMutationCommand command,
    const char *label,
    bool cancel_active_mutation) {
    // Cancellation is cooperative, but the active worker owns the durable
    // recovery boundary. Queue all commands that can replace or destroy that
    // state until its completion reports whether Windows was touched.
    if (cancel_active_mutation) {
      system_.cancel_operations();
    }
    enqueue_deferred_mutation_command(std::move(command), label);
  }

  void StateMachine::enqueue_deferred_mutation_command(
    DeferredMutationCommand command,
    const char *label) {
    if (std::holds_alternative<VirtualDisplayRepairIntent>(command)) {
      const bool explicit_session_intent_waiting = std::any_of(
        deferred_mutation_commands_.begin(),
        deferred_mutation_commands_.end(),
        [](const DeferredMutationCommand &queued) {
          return std::holds_alternative<ApplyCommand>(queued) ||
                 std::holds_alternative<RevertCommand>(queued) ||
                 std::holds_alternative<DisarmCommand>(queued);
        });
      if (explicit_session_intent_waiting) {
        // Device notifications are autonomous observations. They must never
        // overwrite a client command already waiting on the same mutation
        // fence, especially when that command belongs to a newer connection.
        BOOST_LOG(debug) << "Display helper: dropping " << label
                         << " because an explicit session intent is already queued.";
        return;
      }

      const auto old_end = deferred_mutation_commands_.end();
      const auto new_end = std::remove_if(
        deferred_mutation_commands_.begin(),
        old_end,
        [](const DeferredMutationCommand &queued) {
          return std::holds_alternative<VirtualDisplayRepairIntent>(queued);
        });
      deferred_mutation_commands_.erase(new_end, old_end);
    } else if (!std::holds_alternative<ResetCommand>(command)) {
      // The queue is a recovery/mutation fence, not a historical command log.
      // Once an APPLY, REVERT, or DISARM is waiting behind that fence, a later
      // one expresses the newer desired session state and must supersede it.
      // Keeping the old FIFO intent could restore the desktop immediately
      // before a replacement APPLY, which is both slower and observably unlike
      // v1's synchronous cancel/join behavior.
      const auto old_end = deferred_mutation_commands_.end();
      const auto new_end = std::remove_if(
        deferred_mutation_commands_.begin(),
        old_end,
        [](const DeferredMutationCommand &queued) {
          return !std::holds_alternative<ResetCommand>(queued);
        });
      const bool superseded = new_end != old_end;
      deferred_mutation_commands_.erase(new_end, old_end);
      if (superseded) {
        BOOST_LOG(debug) << "Display helper: superseded an older deferred session intent with "
                         << label << '.';
      }
    }
    deferred_mutation_commands_.push_back(std::move(command));
    BOOST_LOG(info) << "Display helper: queuing " << label
                    << " behind the active display-mutation/reset barrier.";
  }

  bool StateMachine::has_deferred_apply_intent() const {
    return std::any_of(
      deferred_mutation_commands_.begin(),
      deferred_mutation_commands_.end(),
      [this](const DeferredMutationCommand &command) {
        if (const auto *apply = std::get_if<ApplyCommand>(&command)) {
          return !is_stale_connection(apply->connection_epoch);
        }
        if (const auto *repair = std::get_if<VirtualDisplayRepairIntent>(&command)) {
          return !is_stale_connection(repair->connection_epoch);
        }
        return false;
      });
  }

  void StateMachine::drain_deferred_mutation_commands() {
    while (!mutation_worker_active() && !staged_state_reset_pending_ && !deferred_mutation_commands_.empty()) {
      auto command = std::move(deferred_mutation_commands_.front());
      deferred_mutation_commands_.pop_front();
      std::visit([this](const auto &deferred) {
        using T = std::decay_t<decltype(deferred)>;
        if constexpr (std::is_same_v<T, ApplyCommand>) {
          handle_apply_command(deferred);
        } else if constexpr (std::is_same_v<T, VirtualDisplayRepairIntent>) {
          handle_virtual_display_repair_intent(deferred);
        } else if constexpr (std::is_same_v<T, RevertCommand>) {
          handle_revert_command(deferred);
        } else if constexpr (std::is_same_v<T, DisarmCommand>) {
          handle_disarm_command(deferred);
        } else {
          handle_reset_command(deferred);
        }
      }, command);
    }
  }

  void StateMachine::begin_staged_state_reset() {
    if (staged_state_reset_pending_) {
      return;
    }
    staged_state_reset_pending_ = true;
    apply_.dispatch_reset_staged_apply_state();
  }

  void StateMachine::retain_recovery_after_display_mutation(const ApplyCompleted &completed) {
    if (completed.durable_recovery_armed) {
      restore_task_created_ = true;
    }
    activate_recovery_lease();
    if (!restore_task_created_ && !completed.durable_recovery_attempted) {
      restore_task_created_ = system_.create_restore_task();
      if (!restore_task_created_) {
        BOOST_LOG(warning) << "Display helper v2: unable to arm a durable restore task after display mutation.";
      }
    }
  }

  void StateMachine::retain_recovery_after_cancelled_recovery() {
    // Recovery's snapshot stages can mutate topology, modes, HDR, primary,
    // and layout. A cancelled completion cannot tell us which boundary it
    // reached, so leave the existing restore lease/task in place until a
    // confirmed recovery or a subsequent verified APPLY takes ownership.
    recovery_armed_ = true;
    display_changes_pending_recovery_ = true;
    unconfirmed_cancelled_mutation_ = true;
    system_.arm_heartbeat();
  }

  void StateMachine::reset_uncommitted_staged_state_if_needed() {
    if (!staged_state_prepared_ || recovery_lease_before_apply_ || recovery_armed_ ||
        unconfirmed_cancelled_mutation_) {
      return;
    }

    if (restore_task_created_) {
      system_.delete_restore_task();
      restore_task_created_ = false;
    }
    begin_staged_state_reset();
  }

  ApplyRequest StateMachine::verification_request() const {
    // Keep the public request intact. Empty device_id is meaningful to
    // SettingsManager (the original primary duplicate group); the separate
    // resolved_target_ supplies the preflight plan's concrete scope.
    return current_request_;
  }

  ApplyRequest StateMachine::transient_disconnect_verification_request() const {
    auto request = verification_request();
    if (transient_disconnect_rollback_verification_) {
      // The identity-replacement request no longer describes the desktop
      // restored by Exclusive rollback. Ask VerificationOperation to check the
      // exact topology only; carrying the replacement configuration would
      // reject the restored singleton and could reapply the retired identity.
      request.configuration.reset();
      request.virtual_layout.reset();
      request.settings_only_repair = false;
      request.repair_target.reset();
      request.exclusive_pre_apply_topology.reset();
      request.exclusive_topology_rollback_only = false;
    }
    return request;
  }

  void StateMachine::retarget_virtual_display_device_id_if_needed(const std::string &resolved) {
    if (!current_request_.virtual_layout.has_value()) {
      return;
    }
    if (!current_request_.configuration) {
      return;
    }

    if (resolved.empty()) {
      return;
    }

    auto &cfg = *current_request_.configuration;
    const std::string previous = cfg.m_device_id;
    if (!previous.empty() && boost::iequals(previous, resolved)) {
      return;
    }

    BOOST_LOG(info) << "Display helper: retargeting virtual display device_id from '"
                    << (previous.empty() ? std::string("(empty)") : previous)
                    << "' to '" << resolved << "' for monitoring re-apply.";

    cfg.m_device_id = resolved;

    if (current_request_.topology) {
      for (auto &group : *current_request_.topology) {
        for (auto &device_id : group) {
          if (previous.empty()) {
            continue;
          }
          if (boost::iequals(device_id, previous)) {
            device_id = resolved;
          }
        }
      }
    }

    for (auto &entry : current_request_.monitor_positions) {
      if (!previous.empty() && boost::iequals(entry.first, previous)) {
        entry.first = resolved;
      }
    }
  }

  void StateMachine::set_state_observer(StateObserver observer) {
    observer_ = std::move(observer);
  }

  void StateMachine::set_apply_result_callback(std::function<void(ApplyStatus, std::uint64_t, std::uint64_t)> callback) {
    apply_result_callback_ = std::move(callback);
  }

  void StateMachine::set_verification_result_callback(std::function<void(bool, std::uint64_t, std::uint64_t)> callback) {
    verification_result_callback_ = std::move(callback);
  }

  void StateMachine::set_snapshot_result_callback(std::function<void(bool, std::uint64_t, std::uint64_t)> callback) {
    snapshot_result_callback_ = std::move(callback);
  }

  void StateMachine::set_refresh_rate_result_callback(std::function<void(bool, std::uint64_t, std::uint64_t)> callback) {
    refresh_rate_result_callback_ = std::move(callback);
  }

  void StateMachine::set_recovery_status_result_callback(
    std::function<void(std::uint64_t, RecoveryStatus, std::uint64_t, bool, std::uint64_t)> callback) {
    recovery_status_result_callback_ = std::move(callback);
  }

  void StateMachine::set_exit_callback(std::function<void(int)> callback) {
    exit_callback_ = std::move(callback);
  }

  void StateMachine::set_connection_epoch_provider(std::function<std::uint64_t()> provider) {
    connection_epoch_provider_ = std::move(provider);
  }

  void StateMachine::set_snapshot_blacklist(std::set<std::string> blacklist) {
    snapshot_blacklist_ = std::move(blacklist);
    restore_state_.set_exclusions(exclusions_vector());
  }

  State StateMachine::state() const {
    return state_;
  }

  bool StateMachine::recovery_armed() const {
    return recovery_armed_;
  }

  bool StateMachine::requires_disconnect_recovery() const {
    return recovery_armed_ || display_changes_pending_recovery_ || apply_in_flight() || restore_pending();
  }

  bool StateMachine::should_defer_disconnect_recovery() const {
    static constexpr auto kApplyDisconnectGrace = std::chrono::seconds(5);
    // The grace is only v1's post-APPLY startup churn accommodation.  An
    // explicit restore has its own durable intent, and a session that opted
    // out of restore-on-disconnect must disarm normally instead of issuing
    // additional display mutations after its control connection disappears.
    if (explicit_recovery_required_ ||
        !restore_state_.restore_on_disconnect.load(std::memory_order_acquire) ||
        !last_apply_started_) {
      return false;
    }
    const auto elapsed = system_.now() - *last_apply_started_;
    return elapsed >= std::chrono::steady_clock::duration::zero() && elapsed <= kApplyDisconnectGrace;
  }

  bool StateMachine::begin_transient_disconnect_settlement() {
    // Once this disconnect has claimed the bounded settlement lane, repeated
    // pipe-break observations must remain idempotent even if the five-second
    // admission window expires while a serialized rollback is still running.
    if (transient_disconnect_settlement_requested_) {
      return true;
    }
    if (!should_defer_disconnect_recovery() || !current_request_.configuration) {
      return false;
    }

    transient_disconnect_settlement_requested_ = true;
    if (is_exclusive_request(current_request_) && current_request_.topology && !current_request_.topology->empty()) {
      transient_disconnect_topology_ = current_request_.topology;
    }
    // A recent disconnect owns the only delayed verification lane: its short
    // 250/750ms verify-before-repair sequence. Prepare it only after the active
    // mutation is known to be finished; cancelling a live APPLY would discard
    // its authoritative completion boundary.
    if (!mutation_worker_active()) {
      prepare_transient_disconnect_settlement();
    }

    if (staged_state_reset_pending_) {
      defer_transient_disconnect_settlement_for_staged_reset();
      return true;
    }

    if (mutation_worker_active() || (!session_was_verified_ && state_ == State::Verification)) {
      // An in-flight APPLY or initial gate owns the next decision. Once it
      // completes, its terminal path starts the bounded disconnect checks.
      return true;
    }
    return dispatch_next_transient_disconnect_verification();
  }

  void StateMachine::handle_message(const Message &message) {
    std::visit([
      this
    ](const auto &payload) {
      using T = std::decay_t<decltype(payload)>;
      if constexpr (std::is_same_v<T, ApplyCommand>) {
        handle_apply_command(payload);
      } else if constexpr (std::is_same_v<T, RevertCommand>) {
        handle_revert_command(payload);
      } else if constexpr (std::is_same_v<T, DisarmCommand>) {
        handle_disarm_command(payload);
      } else if constexpr (std::is_same_v<T, ExportGoldenCommand>) {
        handle_export_golden(payload);
      } else if constexpr (std::is_same_v<T, SnapshotCurrentCommand>) {
        handle_snapshot_current(payload);
      } else if constexpr (std::is_same_v<T, RefreshRateCommand>) {
        handle_refresh_rate_command(payload);
      } else if constexpr (std::is_same_v<T, ResetCommand>) {
        handle_reset_command(payload);
      } else if constexpr (std::is_same_v<T, PingCommand>) {
        handle_ping_command(payload);
      } else if constexpr (std::is_same_v<T, StopCommand>) {
        handle_stop_command(payload);
      } else if constexpr (std::is_same_v<T, RecoveryStatusCommand>) {
        handle_recovery_status_command(payload);
      } else if constexpr (std::is_same_v<T, ApplyCompleted>) {
        handle_apply_completed(payload);
      } else if constexpr (std::is_same_v<T, VerificationCompleted>) {
        handle_verification_completed(payload);
      } else if constexpr (std::is_same_v<T, ResetCompleted>) {
        handle_reset_completed(payload);
      } else if constexpr (std::is_same_v<T, RefreshRateCompleted>) {
        handle_refresh_rate_completed(payload);
      } else if constexpr (std::is_same_v<T, RecoveryCompleted>) {
        handle_recovery_completed(payload);
      } else if constexpr (std::is_same_v<T, RecoveryValidationCompleted>) {
        handle_recovery_validation_completed(payload);
      } else if constexpr (std::is_same_v<T, DisplayEventMessage>) {
        handle_display_event(payload);
      } else if constexpr (std::is_same_v<T, HelperEventMessage>) {
        handle_helper_event(payload);
      }
    }, message);
    notify_recovery_status();
  }

  void StateMachine::notify_recovery_status() {
    const auto ticket = recovery_status_policy_.ticket();
    if (!ticket || !recovery_status_result_callback_) return;
    const auto epoch = connection_epoch_provider_ ? connection_epoch_provider_() : current_connection_epoch_;
    const auto status = to_wire_status(recovery_status_policy_.query(
      ticket, recovery_status_policy_.generation(), recovery_status_policy_.epoch(),
      system_.current_generation(), epoch, mutation_worker_active(),
      staged_state_reset_pending_ || !deferred_mutation_commands_.empty(), false));
    const auto event = recovery_status_policy_.event_revision();
    const auto notification = std::make_tuple(ticket, status, event, epoch);
    if (last_recovery_notification_ == notification) return;
    last_recovery_notification_ = notification;
    // A failed update is a hint; only a requested park ACK confirms failed
    // recovery is quiescent. Restored is terminal success with no active or
    // queued mutation, published before exit retires its generation.
    recovery_status_result_callback_(ticket, status, event, false, epoch);
  }

  void StateMachine::handle_apply_command(const ApplyCommand &command) {
    if (is_stale_connection(command.connection_epoch)) {
      BOOST_LOG(debug) << "Display helper: ignoring APPLY from a retired IPC connection.";
      return;
    }
    if (command.request.reactivation_of) {
      const auto &config = command.request.configuration;
      const bool admitted = state_ == State::VirtualDisplayMonitoring && session_was_verified_ && recovery_armed_ &&
                            !explicit_recovery_required_ && !mutation_worker_active() && !staged_state_reset_pending_ &&
                            deferred_mutation_commands_.empty() && current_request_.virtual_layout &&
                            current_request_.configuration && config && current_request_.request_id != 0 &&
                            *command.request.reactivation_of == current_request_.request_id &&
                            command.connection_epoch == current_connection_epoch_ && !config->m_device_id.empty() &&
                            boost::iequals(config->m_device_id, current_request_.configuration->m_device_id);
      if (!admitted) {
        if (apply_result_callback_) {
          apply_result_callback_(ApplyStatus::Retryable, command.connection_epoch, command.request.request_id);
        }
        return;
      }
      auto repair = current_request_;
      repair.reactivation_only = true;
      repair.deadline = command.request.deadline;
      active_reactivation_ = command;
      dispatch_apply_worker(repair, std::chrono::milliseconds(0), false);
      return;
    }
    recovery_status_policy_.supersede();
    // A live replacement request owns the next desktop even if it must wait
    // behind the current mutation fence. Invalidate older queued HDR work at
    // ingress and again when a deferred Apply drains through this method.
    system_.clear_pending_hdr_blank();
    deferred_recovery_display_event_.reset();
    recovery_baseline_present_devices_.reset();
    // Apply describes the newest desired session even when it has to wait
    // behind a worker.  Clear older autonomous/explicit recovery intent at
    // ingress so a heartbeat cannot replace this deferred session start.
    explicit_recovery_required_ = false;
    reset_transient_disconnect_settlement();
    if (mutation_worker_active()) {
      // Keep the active transaction authoritative until it reports whether it
      // touched Windows. A newer Apply can suppress that result once it is
      // known to belong to the live IPC epoch, but cancelling here lets a
      // subsequently retired deferred command strand the FSM in InProgress.
      queue_after_active_mutation(command, "APPLY", false);
      return;
    }
    if (staged_state_reset_pending_) {
      enqueue_deferred_mutation_command(command, "APPLY");
      return;
    }
    deferred_apply_completion_.reset();
    virtual_identity_discoveries_remaining_ = kMaxVirtualIdentityDiscoveriesPerSession;
    virtual_identity_repairs_remaining_ = kMaxVirtualIdentityRepairsPerSession;
    BOOST_LOG(info) << "Display helper: received Apply command"
                    << (command.request.configuration ? " with configuration" : " without configuration")
                    << ", prefer_golden_first=" << (command.request.prefer_golden_first ? "true" : "false")
                    << (command.request.virtual_layout ? ", virtual_layout=" + *command.request.virtual_layout : "");

    // A new APPLY supersedes any pending restore via IPC instead of forcing a
    // helper restart (72b0d996). Cancel in-flight work and disarm the scheduler.
    recovery_lease_before_apply_ = recovery_armed_ || display_changes_pending_recovery_;
    system_.cancel_operations();
    scheduler_.disarm();
    restore_state_.reset_request_progress();
    // A new transaction starts with a fresh v1-compatible heartbeat window
    // rather than inheriting one already expiring from a prior session.
    system_.arm_heartbeat();

    virtual_hdr_fallback_attempted_ = false;
    apply_result_sent_ = false;
    verification_result_sent_ = false;
    session_was_verified_ = false;
    current_request_ = command.request;
    current_connection_epoch_ = command.connection_epoch;
    resolved_target_.reset();
    reset_apply_verification_state();
    baseline_topology_repair_available_ = false;
    baseline_topology_repair_in_flight_ = false;
    observed_absent_baseline_devices_.clear();
    observed_disabled_baseline_devices_.clear();
    expected_topology_.reset();

    if (current_request_.snapshot_exclusions) {
      update_blacklist(*current_request_.snapshot_exclusions);
    }

    if (!current_request_.configuration) {
      BOOST_LOG(error) << "Display helper: rejecting Apply command without a configuration.";
      send_apply_result(ApplyStatus::InvalidRequest);
      transition(State::Waiting, ApplyAction::Apply, ApplyStatus::InvalidRequest);
      return;
    }

    if (!ensure_exclusive_topology(current_request_)) {
      BOOST_LOG(error) << "Display helper: rejecting Exclusive APPLY without a target identity.";
      send_apply_result(ApplyStatus::InvalidRequest);
      transition(State::Waiting, ApplyAction::Apply, ApplyStatus::InvalidRequest);
      return;
    }

    baseline_topology_repair_available_ =
      current_request_.virtual_layout.has_value() &&
      !boost::iequals(*current_request_.virtual_layout, "exclusive");

    last_apply_started_ = system_.now();

    // v1 installs the recovery preferences with the request, before its
    // synchronous apply/restore join.  v2 queues a competing REVERT behind
    // the mutation worker, so publish the new policy before that queue can
    // run rather than waiting for successful verification.
    apply_recovery_policy_from_current_request();

    // Preserve one v1-style synchronous mismatch repair inside the capture
    // gate. Do not open an unconditional 750/2500/5500 post-start staircase:
    // those checks reacted to Windows' own display notifications and could
    // modeset the desktop again after WGC had started.
    verification_reapply_available_ = true;

    // The session baseline is normally captured earlier via SnapshotCurrent. That
    // request is fire-and-forget and can be lost (helper restart races), which
    // used to leave REVERT with nothing to restore and strand the user on the
    // session-only display layout (f3841ad8). Capture the pre-apply state here as
    // a fallback whenever no baseline exists yet.
    if (!snapshots_.tier_exists(SnapshotTier::Current)) {
      BOOST_LOG(warning) << "Display helper: no session baseline present at APPLY; capturing pre-apply baseline now.";
      if (!snapshots_.capture_filtered_and_save(SnapshotTier::Current, exclusions_vector(), "pre-apply baseline")) {
        BOOST_LOG(warning) << "Display helper: pre-apply baseline capture failed; REVERT may have nothing to restore.";
      }
    }

    transition(State::InProgress, ApplyAction::Apply);
    dispatch_apply_worker(current_request_, std::chrono::milliseconds(0), false);
  }

  void StateMachine::handle_virtual_display_repair_intent(const VirtualDisplayRepairIntent &intent) {
    if (is_stale_connection(intent.connection_epoch)) {
      BOOST_LOG(debug) << "Display helper: dropping virtual-display repair owned by a retired connection.";
      return;
    }
    if (!current_request_.configuration || !current_request_.virtual_layout) {
      return;
    }
    if (!virtual_identity_repair_available()) {
      BOOST_LOG(warning) << "Display helper: dropping queued virtual-display repair because this session exhausted its bounded identity-repair allowance.";
      return;
    }

    // Identity can change again while the repair waits behind a Windows
    // mutation. Re-observe at the fence instead of replaying an event-time id
    // that may already have disappeared or reverted to the active request.
    const std::string resolved_device_id = virtual_display_.device_id();
    if (resolved_device_id.empty()) {
      BOOST_LOG(debug) << "Display helper: dropping queued virtual-display repair because identity is unavailable at dispatch.";
      return;
    }
    if (boost::iequals(current_request_.configuration->m_device_id, resolved_device_id)) {
      BOOST_LOG(debug) << "Display helper: dropping queued virtual-display repair because the current identity is healthy again.";
      return;
    }
    if (!boost::iequals(intent.resolved_device_id, resolved_device_id)) {
      BOOST_LOG(info) << "Display helper: queued virtual-display identity changed again before dispatch; using the latest stable id.";
    }
    if (!consume_virtual_identity_repair()) {
      BOOST_LOG(warning) << "Display helper: dropping queued virtual-display repair because this session exhausted its bounded identity-repair allowance.";
      return;
    }

    // This is autonomous maintenance of the already-owned session, not a new
    // client Apply. Preserve its published result flags, request id, heartbeat,
    // and verified-session status so the repair cannot emit a second response.
    deferred_apply_completion_.reset();
    reset_exclusive_rollback_snapshot_for_verified_reapply(current_request_, session_was_verified_);
    retarget_virtual_display_device_id_if_needed(resolved_device_id);
    verification_reapply_available_ = true;
    transition(State::InProgress, ApplyAction::Apply);
    dispatch_apply_worker(current_request_, std::chrono::milliseconds(0), false);
  }

  void StateMachine::handle_revert_command(const RevertCommand &command) {
    if (is_stale_connection(command.connection_epoch)) {
      BOOST_LOG(debug) << "Display helper: ignoring REVERT from a retired IPC connection.";
      return;
    }
    if (command.from_disconnect &&
        (recovery_worker_in_progress() || (state_ == State::EventLoop && scheduler_.armed()))) {
      // The pending request already owns its retry window, including after
      // expiry. Losing its control pipe does not create a new restore request.
      return;
    }
    pending_recovery_return_hint_.reset();
    if (command.restore_ticket != 0 &&
        recovery_status_policy_.ticket() == command.restore_ticket &&
        recovery_status_policy_.epoch() == command.connection_epoch) {
      recovery_status_policy_.restart(system_.current_generation(), command.connection_epoch);
    } else {
      recovery_status_policy_.begin(
        command.restore_ticket,
        system_.current_generation(),
        command.connection_epoch);
    }
    system_.clear_pending_hdr_blank();
    // Latch explicit restore intent at ingress, before it can be deferred
    // behind an APPLY/RESET worker. A later heartbeat is autonomous policy and
    // must not coalesce this user-requested restore away.
    if (!command.from_disconnect) {
      explicit_recovery_required_ = true;
      reset_transient_disconnect_settlement();
    }
    if (mutation_worker_active()) {
      queue_after_active_mutation(command, "REVERT");
      return;
    }
    if (staged_state_reset_pending_) {
      enqueue_deferred_mutation_command(command, "REVERT");
      return;
    }
    deferred_apply_completion_.reset();
    baseline_topology_repair_available_ = false;
    baseline_topology_repair_in_flight_ = false;
    observed_absent_baseline_devices_.clear();
    observed_disabled_baseline_devices_.clear();
    expected_topology_.reset();
    // Disconnect-triggered reverts honor the restore-on-disconnect policy: a
    // paused stream with revert_on_disconnect=false must preserve its display
    // state (3b7a52c4 / 0add1f80). Explicit client REVERTs always run.
    if (command.from_disconnect &&
        !explicit_recovery_required_ &&
        !restore_state_.restore_on_disconnect.load(std::memory_order_acquire) &&
        !recovery_worker_in_progress()) {
      BOOST_LOG(info) << "Display helper: disconnect with restore-on-disconnect disabled; not restoring.";
      system_.cancel_operations();
      clear_recovery_state(true);
      reset_apply_verification_state();
      transition(State::Waiting, ApplyAction::Disarm);
      return;
    }

    // If there is nothing to restore from, exit rather than spinning (legacy
    // restore_poll_proc early-exit; keeps --restore boot tasks from hanging).
    if (!snapshots_.tier_exists(SnapshotTier::Current) &&
        !snapshots_.tier_exists(SnapshotTier::Previous) &&
        !snapshots_.tier_exists(SnapshotTier::Golden)) {
      BOOST_LOG(info) << "Restore: no session/previous or golden snapshot present; nothing to restore.";
      system_.cancel_operations();
      clear_recovery_state(true);
      if (exit_callback_) {
        exit_callback_(0);
      }
      return;
    }

    BOOST_LOG(info) << "Display helper: received Revert command, initiating recovery"
                    << (command.prefer_golden_if_current_missing ? " (prefer golden if current missing)." : ".");

    restore_state_.prefer_golden_if_current_missing.store(command.prefer_golden_if_current_missing, std::memory_order_release);
    if (command.always_restore_from_golden.has_value()) {
      restore_state_.always_restore_from_golden.store(*command.always_restore_from_golden, std::memory_order_release);
    }
    golden_health_.reset_request_tracking();
    if (!command.from_disconnect) {
      restore_state_.set_pending_session_fallback(std::nullopt);
    }

    system_.cancel_operations();
    recovery_armed_ = true;
    display_changes_pending_recovery_ = true;
    // Heartbeats protect a verified, live session. A boot or disconnect
    // restore is owned by the restore scheduler and must not queue a second
    // recovery while Windows is settling the first one.
    system_.disarm_heartbeat();
    reset_apply_verification_state();

    // Give Sunshine a short window to immediately start a new session and DISARM,
    // avoiding costly restore/apply thrash during fast client switching. The boot
    // --restore path runs immediately.
    const auto grace = command.immediate ? std::chrono::milliseconds(0) : std::chrono::milliseconds(5000);
    recovery_baseline_present_devices_.reset();
    recovery_virtual_retry_used_ = false;
    recovery_device_retry_used_ = false;
    recovery_resume_retry_used_ = false;
    scheduler_.arm_primary(system_.now(), grace);
    start_recovery(grace, ApplyAction::Revert);
  }

  void StateMachine::handle_disarm_command(const DisarmCommand &command) {
    if (is_stale_connection(command.connection_epoch)) {
      BOOST_LOG(debug) << "Display helper: ignoring DISARM from a retired IPC connection.";
      return;
    }
    recovery_status_policy_.supersede();
    system_.clear_pending_hdr_blank();
    // A restore attempt that has not been confirmed yet must not be cancelled
    // or overwritten by a later stream-start probe (72b0d996). Check this
    // before the generic mutation fence: otherwise DISARM would cancel the
    // recovery, then be ignored after its stale completion, leaving the state
    // machine stranded in Recovery with no worker.
    if (!command.force &&
        restore_pending() &&
        restore_state_.restore_attempted_unconfirmed.load(std::memory_order_acquire)) {
      BOOST_LOG(info) << "DISARM command ignored because an unconfirmed restore attempt is still pending.";
      return;
    }
    // Like APPLY, a later DISARM supersedes a previously requested explicit
    // recovery even if the command must wait behind an active mutation.
    explicit_recovery_required_ = false;
    reset_transient_disconnect_settlement();
    if (staged_state_reset_pending_) {
      enqueue_deferred_mutation_command(command, "DISARM");
      return;
    }
    if (mutation_worker_active()) {
      scheduler_.disarm();
      queue_after_active_mutation(command, "DISARM");
      return;
    }

    deferred_apply_completion_.reset();
    baseline_topology_repair_available_ = false;
    baseline_topology_repair_in_flight_ = false;
    observed_absent_baseline_devices_.clear();
    observed_disabled_baseline_devices_.clear();
    expected_topology_.reset();

    BOOST_LOG(info) << "Display helper: received Disarm command, resetting state";

    system_.cancel_operations();
    if (unconfirmed_cancelled_mutation_) {
      BOOST_LOG(warning) << "Display helper: keeping recovery guard after DISARM because a cancelled APPLY may have changed the desktop.";
    } else {
      clear_recovery_state(true);
    }
    apply_result_sent_ = false;
    verification_result_sent_ = false;
    session_was_verified_ = false;
    last_apply_started_.reset();
    if (!unconfirmed_cancelled_mutation_) {
      restore_task_created_ = false;
    }
    resolved_target_.reset();
    reset_apply_verification_state();

    transition(State::Waiting, ApplyAction::Disarm);
  }

  void StateMachine::handle_export_golden(const ExportGoldenCommand &command) {
    if (is_stale_connection(command.connection_epoch)) {
      BOOST_LOG(debug) << "Display helper: ignoring EXPORT_GOLDEN from a retired IPC connection.";
      return;
    }
    if (apply_in_flight() || restore_pending()) {
      BOOST_LOG(info) << "Skipping golden snapshot export while display state is changing.";
      return;
    }

    if (command.payload.update_exclusions || !command.payload.exclude_devices.empty()) {
      update_blacklist(command.payload.exclude_devices);
    }

    const bool saved = snapshots_.capture_filtered_and_save(SnapshotTier::Golden, exclusions_vector(), "export-golden");
    if (saved) {
      golden_health_.clear_status("snapshot exported");
    }
    BOOST_LOG(info) << "Export golden restore snapshot result=" << (saved ? "true" : "false");
  }

  void StateMachine::handle_snapshot_current(const SnapshotCurrentCommand &command) {
    if (is_stale_connection(command.connection_epoch)) {
      BOOST_LOG(debug) << "Display helper: ignoring SNAPSHOT_CURRENT from a retired IPC connection.";
      return;
    }
    // Never overwrite the restore baseline while a restore is being worked on
    // (72b0d996): the snapshot would capture the un-restored state.
    if (restore_pending() || apply_in_flight()) {
      BOOST_LOG(info) << "Skipping current session snapshot refresh while display state is changing.";
      send_snapshot_result(false, command.connection_epoch, command.request_id);
      return;
    }

    if (command.payload.update_exclusions || !command.payload.exclude_devices.empty()) {
      update_blacklist(command.payload.exclude_devices);
    }

    const bool saved = snapshots_.refresh_current_preserving_previous(exclusions_vector());
    send_snapshot_result(saved, command.connection_epoch, command.request_id);
  }

  void StateMachine::handle_refresh_rate_command(const RefreshRateCommand &command) {
    if (is_stale_connection(command.connection_epoch)) {
      BOOST_LOG(debug) << "Display helper: ignoring refresh-rate request from a retired IPC connection.";
      return;
    }
    if (command.device_id.empty() || command.numerator == 0 || command.denominator == 0) {
      send_refresh_rate_result(false, command.connection_epoch, command.request_id);
      return;
    }
    if (current_request_.configuration && !refresh_targets_active_request(command.device_id)) {
      BOOST_LOG(debug) << "Display helper: rejecting refresh-rate mutation outside the active request's target scope.";
      send_refresh_rate_result(false, command.connection_epoch, command.request_id);
      return;
    }
    if (apply_in_flight() || restore_pending()) {
      // Do not let an adaptive refresh command race the topology/configuration
      // transaction or a scheduled restore that owns the device. The caller
      // can retry once the mutation reaches a steady state.
      send_refresh_rate_result(false, command.connection_epoch, command.request_id);
      return;
    }
    // Refresh-rate changes are a display mutation in their own right.  Give
    // them the same ownership fence as APPLY/REVERT so a replacement session
    // cannot begin while Windows is still committing the rate change.
    active_mutation_worker_ = ActiveMutationWorker {
      .kind = MutationWorkerKind::RefreshRate,
      .generation = apply_.dispatch_refresh_rate(command),
    };
  }

  void StateMachine::handle_reset_command(const ResetCommand &command) {
    if (is_stale_connection(command.connection_epoch)) {
      BOOST_LOG(debug) << "Display helper: ignoring RESET from a retired IPC connection.";
      return;
    }
    recovery_status_policy_.supersede();
    if (staged_state_reset_pending_) {
      enqueue_deferred_mutation_command(command, "RESET");
      return;
    }
    // Match v1 RESET semantics: it resets SettingsManager persistence only.
    // It must serialize behind a display mutation, but must not cancel that
    // mutation or tear down the live session's recovery lease/task.
    if (mutation_worker_active()) {
      queue_after_active_mutation(command, "RESET", false);
      return;
    }

    defer_transient_disconnect_settlement_for_staged_reset();

    BOOST_LOG(info) << "Display helper: received RESET command; resetting staged settings persistence.";
    begin_staged_state_reset();
  }

  void StateMachine::handle_ping_command(const PingCommand &command) {
    if (is_stale_connection(command.connection_epoch)) {
      return;
    }
    system_.record_ping();
  }

  void StateMachine::handle_stop_command(const StopCommand &command) {
    if (is_stale_connection(command.connection_epoch)) {
      return;
    }
    BOOST_LOG(info) << "Display helper: received STOP command, exiting gracefully.";
    if (exit_callback_) {
      exit_callback_(0);
    }
  }

  void StateMachine::handle_recovery_status_command(const RecoveryStatusCommand &command) {
    const auto current_epoch = connection_epoch_provider_ ? connection_epoch_provider_() : current_connection_epoch_;
    const bool operation_queued = staged_state_reset_pending_ || !deferred_mutation_commands_.empty();
    auto result = recovery_status_policy_.query(
      command.ticket,
      command.generation,
      command.connection_epoch,
      system_.current_generation(),
      current_epoch,
      mutation_worker_active(),
      operation_queued,
      false);

    // This poll proves only that the controller is alive. It deliberately
    // does not assert a stream owner or move recovery backoff/grace state.
    if (command.ticket != 0 && !is_stale_connection(command.connection_epoch)) {
      system_.record_liveness_ping();
    }

    if (command.park && result == recovery_status::status::failed && !operation_queued &&
        !mutation_worker_active() && state_ == State::EventLoop) {
      // The FSM queue serializes this gate with worker completions and display
      // events. Once parked, timer and event callbacks cannot dispatch a retry.
      result = recovery_status_policy_.query(
        command.ticket,
        command.generation,
        command.connection_epoch,
        system_.current_generation(),
        current_epoch,
        false,
        false,
        true);
      if (result == recovery_status::status::failed && recovery_status_policy_.parked()) {
        scheduler_.disarm();
        deferred_recovery_display_event_.reset();
      }
    } else if (command.park && result == recovery_status::status::active) {
      // Busy recovery is reported as Active; park never manufactures failure.
      result = recovery_status::status::active;
    } else if (command.park && result == recovery_status::status::failed) {
      // A failed status is actionable only after this query has actually
      // parked the idle EventLoop retry source.
      result = recovery_status::status::active;
    }

    if (recovery_status_result_callback_) {
      const bool parked_ack = command.park && result == recovery_status::status::failed &&
                              recovery_status_policy_.ticket() == command.ticket &&
                              recovery_status_policy_.generation() == system_.current_generation() &&
                              recovery_status_policy_.epoch() == current_epoch &&
                              recovery_status_policy_.parked();
      recovery_status_result_callback_(
        command.ticket,
        to_wire_status(result),
        recovery_status_policy_.event_revision(),
        parked_ack,
        command.connection_epoch);
    }
  }

  void StateMachine::handle_apply_completed(const ApplyCompleted &completed) {
    const bool completed_owns_active_worker = owns_active_worker(MutationWorkerKind::Apply, completed.generation);
    if (completed_owns_active_worker) {
      // Retire the worker fence before stale-generation handling. A control
      // command may have cancelled this worker, but its completion is still
      // the authoritative source for whether the desktop/task was touched.
      active_mutation_worker_.reset();
      staged_state_prepared_ = staged_state_prepared_ || completed.staged_state_prepared;
    }

    if (is_stale(completed.generation)) {
      if (completed_owns_active_worker) {
        active_reactivation_.reset();
        if (completed.display_may_have_changed) {
          retain_recovery_after_display_mutation(completed);
          unconfirmed_cancelled_mutation_ = true;
          system_.arm_heartbeat();
          BOOST_LOG(warning) << "Display helper: cancelled APPLY had entered a display mutation; preserving recovery state.";
        } else if (completed.durable_recovery_armed) {
          // A guard may have been created just before cancellation. Keep it
          // until the queued command decides whether a new transaction will
          // reuse it or a DISARM/RESET can safely remove it.
          restore_task_created_ = true;
        }
        if (!completed.display_may_have_changed) {
          reset_uncommitted_staged_state_if_needed();
        }
        drain_deferred_mutation_commands();
      }
      return;
    }

    if (!completed_owns_active_worker) {
      BOOST_LOG(debug) << "Display helper: ignoring APPLY completion without an active worker fence.";
      return;
    }

    if (active_reactivation_) {
      const auto repair = std::exchange(active_reactivation_, std::nullopt);
      auto status = completed.status;
      if (has_deferred_apply_intent() || is_stale_connection(repair->connection_epoch)) {
        status = ApplyStatus::Retryable;
      }
      if (apply_result_callback_) {
        apply_result_callback_(status, repair->connection_epoch, repair->request.request_id);
      }
      if (verification_result_callback_) {
        verification_result_callback_(status == ApplyStatus::Ok, repair->connection_epoch, repair->request.request_id);
      }
      drain_deferred_mutation_commands();
      return;
    }

    finish_apply_completed(completed);
  }

  void StateMachine::finish_apply_completed(const ApplyCompleted &completed) {
    const bool baseline_topology_repair = baseline_topology_repair_in_flight_;
    baseline_topology_repair_in_flight_ = false;
    if (!baseline_topology_repair || completed.resolved_target) {
      resolved_target_ = completed.resolved_target;
    }
    if (is_exclusive_request(current_request_) && completed.exclusive_pre_apply_topology && !completed.exclusive_pre_apply_topology->empty()) {
      current_request_.exclusive_pre_apply_topology = completed.exclusive_pre_apply_topology;
    }
    if (completed.exclusive_rollback_only && transient_disconnect_settlement_requested_ &&
        completed.exclusive_pre_apply_topology && !completed.exclusive_pre_apply_topology->empty()) {
      transient_disconnect_topology_ = completed.exclusive_pre_apply_topology;
      transient_disconnect_rollback_verification_ = true;
    }

    if (completed.status == ApplyStatus::Ok || completed.display_may_have_changed) {
      activate_recovery_lease();
    }

    if (completed.durable_recovery_armed) {
      restore_task_created_ = true;
    }

    // Production workers attempt the task exactly once at their mutation
    // boundary. Preserve a fallback only for alternate dispatchers that do
    // not expose that boundary; never turn a slow failure into repeated
    // synchronous task-registration attempts inside the capture gate.
    if ((completed.status == ApplyStatus::Ok || completed.display_may_have_changed) &&
        !restore_task_created_ &&
        !completed.durable_recovery_attempted) {
      restore_task_created_ = system_.create_restore_task();
      if (!restore_task_created_) {
        BOOST_LOG(warning) << "Display helper v2: could not arm a durable restore task after display mutation.";
      }
    }

    if (completed.exclusive_rollback_only) {
      if (completed.status != ApplyStatus::Ok) {
        BOOST_LOG(error) << "Display helper: Exclusive topology rollback after failed verification was not confirmed.";
      }
      send_apply_result(ApplyStatus::VerificationFailed);
      if (apply_result_sent_ && !verification_result_sent_) {
        send_verification_result(false);
      }
      if (!recovery_armed_) {
        system_.disarm_heartbeat();
      }
      if (session_was_verified_) {
        BOOST_LOG(warning) << "Display helper: Exclusive rollback completed after a failed verified-session repair; preserving the live session.";
        enter_steady_state();
      } else {
        transition(State::Waiting, ApplyAction::Apply, ApplyStatus::VerificationFailed);
      }
      drain_deferred_mutation_commands();
      // A disconnect may have claimed the bounded settlement lane while this
      // rollback-only mutation owned the worker fence. Give any queued reconnect
      // or control intent first chance to supersede it, then resume the delayed
      // checks only if the same disconnected session still owns the request.
      if (transient_disconnect_settlement_requested_ && !mutation_worker_active()) {
        if (staged_state_reset_pending_) {
          transient_disconnect_settlement_deferred_by_staged_reset_ = true;
        } else if (transient_disconnect_settlement_deferred_final_check_) {
          transient_disconnect_settlement_deferred_final_check_ = false;
          dispatch_transient_disconnect_final_verification();
          return;
        } else {
          prepare_transient_disconnect_settlement();
          if (dispatch_next_transient_disconnect_verification()) {
            return;
          }
        }
      }
      return;
    }

    if (has_deferred_apply_intent()) {
      BOOST_LOG(info) << "Display helper: retiring the completed Apply behind a newer queued display identity without publishing its obsolete result.";
      deferred_apply_completion_ = completed;
      drain_deferred_mutation_commands();
      if (mutation_worker_active() || staged_state_reset_pending_) {
        return;
      }
      // The connection can retire between the eligibility check above and
      // dispatch. If no replacement actually started, this completion still
      // owns the FSM and must finish its Verification/Waiting transition.
      deferred_apply_completion_.reset();
      BOOST_LOG(debug) << "Display helper: queued Apply intent retired before dispatch; completing the active transaction.";
    }

    if (baseline_topology_repair && completed.status != ApplyStatus::Ok) {
      expected_topology_.reset();
      BOOST_LOG(warning) << "Display helper: bounded physical baseline topology repair failed; preserving the last verified virtual-session topology.";
      enter_steady_state();
      drain_deferred_mutation_commands();
      return;
    }

    if (completed.status == ApplyStatus::Ok) {
      if (transient_disconnect_repair_in_flight_) {
        // v1's disconnected settle worker applies immediately after a failed
        // check, then waits for the next 250/750ms slot before checking again.
        transient_disconnect_repair_in_flight_ = false;
        drain_deferred_mutation_commands();
        if (!transient_disconnect_settlement_requested_ || mutation_worker_active()) {
          return;
        }
        if (staged_state_reset_pending_) {
          defer_transient_disconnect_settlement_for_staged_reset();
          return;
        }
        if (dispatch_next_transient_disconnect_verification()) {
          return;
        }

        if (is_exclusive_request(current_request_) && current_request_.topology) {
          dispatch_transient_disconnect_final_verification();
          return;
        }

        // The final v1 repair has no following probe. Keep the recovered
        // session/virtual monitor alive rather than treating an absent control
        // response lane as a new apply failure.
        session_was_verified_ = true;
        activate_recovery_lease();
        unconfirmed_cancelled_mutation_ = false;
        enter_steady_state();
        drain_deferred_mutation_commands();
        return;
      }

      transition(State::Verification, ApplyAction::Apply, completed.status);
      auto verification_topology = baseline_topology_repair ? expected_topology_ : std::nullopt;
      if (!baseline_topology_repair && is_exclusive_request(current_request_)) {
        verification_topology = current_request_.topology;
      }
      apply_.dispatch_verification(
        verification_request(),
        verification_topology,
        resolved_target_,
        std::chrono::milliseconds(0),
        baseline_topology_repair ? VerificationPurpose::BaselineTopologyRepair : VerificationPurpose::Initial
      );
      // RESET is intentionally non-cancelling, mirroring v1's synchronous
      // reset-persistence request. It can run now that SettingsManager has
      // finished mutating, while verification remains read-only.
      drain_deferred_mutation_commands();
      return;
    }

    if (completed.status == ApplyStatus::NeedsVirtualDisplayReset) {
      const auto decision = apply_.maybe_reset_virtual_display(
        completed.status,
        completed.virtual_display_requested);
      if (decision == PolicyDecision::ResetVirtualDisplay) {
        dispatch_apply_worker(current_request_, std::chrono::milliseconds(0), true);
        return;
      }
    }

    if (transient_disconnect_settlement_requested_) {
      transient_disconnect_repair_in_flight_ = false;
      drain_deferred_mutation_commands();
      if (!transient_disconnect_settlement_requested_ || mutation_worker_active()) {
        return;
      }
      if (staged_state_reset_pending_) {
        defer_transient_disconnect_settlement_for_staged_reset();
        return;
      }
      if (dispatch_next_transient_disconnect_verification()) {
        return;
      }
      if (is_exclusive_request(current_request_) && current_request_.topology) {
        reset_transient_disconnect_settlement();
        session_was_verified_ = false;
        BOOST_LOG(warning) << "Display helper: Exclusive disconnect repair failed after its bounded checks; beginning recovery.";
        if (recovery_armed_) {
          start_recovery(std::chrono::milliseconds(0), ApplyAction::Apply);
          return;
        }
      }
    }

    const bool can_fallback_virtual_hdr =
      !virtual_hdr_fallback_attempted_ &&
      completed.virtual_display_requested &&
      current_request_.configuration &&
      current_request_.configuration->m_hdr_state == display_device::HdrState::Enabled &&
      completed.status == ApplyStatus::HdrStateFailed;
    if (can_fallback_virtual_hdr) {
      virtual_hdr_fallback_attempted_ = true;
      current_request_.configuration->m_hdr_state = display_device::HdrState::Disabled;
      BOOST_LOG(warning) << "Display helper: virtual-display HDR apply failed; applying one SettingsManager-only effective-SDR fallback.";
      transition(State::InProgress, ApplyAction::Apply, completed.status);
      dispatch_settings_only_repair();
      return;
    }

    send_apply_result(completed.status);
    if (apply_result_sent_ && !verification_result_sent_) {
      send_verification_result(false);
    }

    if (!recovery_armed_) {
      system_.disarm_heartbeat();
    }

    // If an alternate backend prepared SettingsManager transaction state but
    // reports no display mutation, do not let that state steer a later APPLY.
    if (!completed.display_may_have_changed) {
      reset_uncommitted_staged_state_if_needed();
    }

    // Once the client has received a successful verification gate, a later
    // virtual-device replacement repair is best effort. It must not retract
    // the already-confirmed session merely because Windows rejected it.
    if (session_was_verified_) {
      BOOST_LOG(warning) << "Display helper: virtual-display replacement repair failed; preserving the live recovery lease.";
      enter_steady_state();
      drain_deferred_mutation_commands();
      return;
    }

    transition(State::Waiting, ApplyAction::Apply, completed.status);
    drain_deferred_mutation_commands();
  }

  void StateMachine::handle_verification_completed(const VerificationCompleted &completed) {
    if (is_stale(completed.generation)) {
      return;
    }

    const bool transient_disconnect_final_check = completed.purpose == VerificationPurpose::TransientDisconnectFinal;
    const bool transient_disconnect_check = completed.purpose == VerificationPurpose::TransientDisconnect ||
                                            transient_disconnect_final_check;
    const bool baseline_topology_admission_check = completed.purpose == VerificationPurpose::BaselineTopologyReturn;
    const bool baseline_topology_repair_check = completed.purpose == VerificationPurpose::BaselineTopologyRepair;
    if (transient_disconnect_check && (!transient_disconnect_settlement_requested_ || !transient_disconnect_check_pending_)) {
      BOOST_LOG(debug) << "Display helper: ignoring superseded transient disconnect verification completion.";
      return;
    }
    if (transient_disconnect_check) {
      transient_disconnect_check_pending_ = false;
      transient_disconnect_final_check_pending_ = false;
    }

    if (transient_disconnect_final_check) {
      reset_transient_disconnect_settlement();
      if (completed.success) {
        if (!session_was_verified_) {
          session_was_verified_ = true;
          activate_recovery_lease();
          unconfirmed_cancelled_mutation_ = false;
        }
        enter_steady_state();
      } else {
        session_was_verified_ = false;
        BOOST_LOG(warning) << "Display helper: final Exclusive disconnect check did not confirm the singleton topology; beginning recovery.";
        if (recovery_armed_) {
          start_recovery(std::chrono::milliseconds(0), ApplyAction::Apply);
        } else {
          transition(State::Waiting, ApplyAction::Apply, ApplyStatus::VerificationFailed);
        }
      }
      return;
    }

    if (transient_disconnect_check) {
      if (completed.success) {
        // The pipe is already gone, so this is a local health decision rather
        // than a response gate. A sticky configuration is enough to retain
        // the recovery lease and virtual-display monitoring without another
        // modeset or an unanswerable heartbeat.
        if (!session_was_verified_) {
          session_was_verified_ = true;
          activate_recovery_lease();
          unconfirmed_cancelled_mutation_ = false;
        }
        reset_transient_disconnect_settlement();
        enter_steady_state();
      } else if (transient_disconnect_rollback_verification_) {
        // The replacement configuration was retired by rollback. Retry the
        // restored-topology check, then let the final exact probe choose
        // recovery; never repair using the replacement identity.
        if (!dispatch_next_transient_disconnect_verification()) {
          dispatch_transient_disconnect_final_verification();
        }
      } else if (current_request_.configuration) {
        dispatch_transient_disconnect_repair();
      } else {
        reset_transient_disconnect_settlement();
        transition(State::Waiting, ApplyAction::Apply, ApplyStatus::InvalidRequest);
      }
      return;
    }

    if (completed.success) {
      if (baseline_topology_admission_check || baseline_topology_repair_check) {
        if (expected_topology_) {
          current_request_.topology = *expected_topology_;
        }
        expected_topology_.reset();
        BOOST_LOG(info) << "Display helper: active physical baseline topology verified; committing it to the live session contract.";
        enter_steady_state();
        return;
      }

      const bool initial_verification = !verification_result_sent_;
      const bool disconnected_settlement = transient_disconnect_settlement_requested_;
      if (initial_verification) {
        session_was_verified_ = true;
        activate_recovery_lease();
        unconfirmed_cancelled_mutation_ = false;
        // The helper has already observed the pipe break. Do not arm a
        // heartbeat that no client can refresh while the bounded disconnect
        // checks are still responsible for the session.
        if (!disconnected_settlement) {
          system_.arm_heartbeat();
        }
        system_.refresh_shell();
        // All display mutations, including the optional HDR blank/restore,
        // finish in the APPLY worker before these post-apply verification samples.
        send_apply_result(ApplyStatus::Ok);
        send_verification_result(true);
      }

      if (transient_disconnect_settlement_requested_) {
        if (dispatch_next_transient_disconnect_verification()) {
          return;
        }
      }
      // A repair Apply has already emitted the client gate result, but it must
      // still return to the same steady state as the initial transaction.
      enter_steady_state();
      return;
    }

    if (transient_disconnect_settlement_requested_) {
      if (dispatch_next_transient_disconnect_verification()) {
        return;
      }
      if (session_was_verified_) {
        enter_steady_state();
      } else {
        transition(State::Waiting, ApplyAction::Apply, ApplyStatus::VerificationFailed);
      }
      return;
    }

    if (baseline_topology_admission_check) {
      BOOST_LOG(warning) << "Display helper: active physical baseline topology is not applied; running the admitted full topology repair once.";
      verification_reapply_available_ = false;
      baseline_topology_repair_in_flight_ = true;
      transition(State::InProgress, ApplyAction::Apply, ApplyStatus::VerificationFailed);
      auto repair_request = current_request_;
      repair_request.topology = expected_topology_;
      // SettingsManager must adopt the enlarged physical topology instead of
      // rebuilding this repair from its cached, monitor-missing initial state.
      repair_request.refresh_settings_baseline = true;
      dispatch_apply_worker(repair_request, std::chrono::milliseconds(0), false);
      return;
    }

    if (baseline_topology_repair_check) {
      expected_topology_.reset();
      BOOST_LOG(warning) << "Display helper: bounded physical baseline topology repair did not verify; preserving the exact active virtual session without retrying.";
      enter_steady_state();
      return;
    }

    if (dispatch_next_verification_reapply()) {
      return;
    }

    if (is_exclusive_request(current_request_) && current_request_.exclusive_pre_apply_topology) {
      BOOST_LOG(warning) << "Display helper: bounded Exclusive verification retry failed; restoring the pre-APPLY topology.";
      dispatch_exclusive_topology_rollback();
      if (mutation_worker_active()) {
        return;
      }
    }

    if (session_was_verified_) {
      BOOST_LOG(warning) << "Display helper: virtual-display replacement repair did not verify; keeping the verified session active.";
      enter_steady_state();
      return;
    }

    send_apply_result(ApplyStatus::VerificationFailed);
    if (apply_result_sent_) {
      send_verification_result(false);
    }
    transition(State::Waiting, ApplyAction::Apply, ApplyStatus::VerificationFailed);
  }

  void StateMachine::handle_reset_completed(const ResetCompleted &completed) {
    // The backend reset is deliberately non-cancellable once it reaches the
    // dispatcher. Always retire its barrier, even if a heartbeat or another
    // command advanced the cancellation generation while it was queued.
    const bool was_stale = is_stale(completed.generation);
    staged_state_reset_pending_ = false;
    if (completed.success) {
      staged_state_prepared_ = false;
    }
    if (completed.success) {
      BOOST_LOG(info) << "Display helper: reset staged SettingsManager state result=true"
                      << (was_stale ? " (completion followed a newer cancellation generation)" : "");
    } else {
      BOOST_LOG(warning) << "Display helper: reset staged SettingsManager state result=false"
                         << (was_stale ? " (completion followed a newer cancellation generation)" : "");
    }

    const bool deferred_followup_mutation = std::any_of(
      deferred_mutation_commands_.begin(),
      deferred_mutation_commands_.end(),
      [](const DeferredMutationCommand &command) {
        return !std::holds_alternative<ResetCommand>(command);
      });
    if (exit_after_staged_state_reset_ && !completed.success) {
      // Do not drain a queued APPLY into a backend whose stale state could not
      // be cleared. Retire this helper first; the next connection receives a
      // fresh SettingsManager instance.
      exit_after_staged_state_reset_ = false;
      if (exit_callback_) {
        exit_callback_(1);
      }
      return;
    }
    if (exit_after_staged_state_reset_ && deferred_followup_mutation) {
      // A new control transaction superseded the restore's normal helper-exit
      // path while RESET was queued. Let that command own the next lifecycle.
      exit_after_staged_state_reset_ = false;
    }
    drain_deferred_mutation_commands();
    if (!mutation_worker_active() && !staged_state_reset_pending_ && deferred_apply_completion_) {
      auto deferred_completion = std::move(*deferred_apply_completion_);
      deferred_apply_completion_.reset();
      BOOST_LOG(debug) << "Display helper: ordered RESET completed without starting its queued replacement; resuming the authoritative Apply completion.";
      finish_apply_completed(deferred_completion);
    }
    if (exit_after_staged_state_reset_ && !staged_state_reset_pending_) {
      exit_after_staged_state_reset_ = false;
      notify_recovery_status();
      if (exit_callback_) {
        exit_callback_(0);
      }
      return;
    }
    resume_transient_disconnect_settlement_after_staged_reset();
  }

  void StateMachine::handle_refresh_rate_completed(const RefreshRateCompleted &completed) {
    const bool completed_owns_active_worker = owns_active_worker(MutationWorkerKind::RefreshRate, completed.generation);
    if (completed_owns_active_worker) {
      active_mutation_worker_.reset();
    }
    if (is_stale(completed.generation)) {
      if (completed_owns_active_worker) {
        drain_deferred_mutation_commands();
      }
      return;
    }
    if (!completed_owns_active_worker) {
      BOOST_LOG(debug) << "Display helper: ignoring refresh-rate completion without an active mutation worker.";
      return;
    }

    if (refresh_targets_active_request(completed.device_id)) {
      if (completed.success) {
        // Adaptive refresh is part of the active transaction, not an unrelated
        // side effect. A later virtual-display recreation/reapply must preserve
        // the refresh rate that Sunshine just confirmed.
        current_request_.configuration->m_refresh_rate = display_device::Rational {
          completed.numerator,
          completed.denominator,
        };
      }
      // Ordinary sessions have no delayed post-Apply verification to cancel.
      // Only a disconnected session owns a pending read-only check that must
      // be replaced after this mutation completes.
      if (transient_disconnect_settlement_requested_) {
        prepare_transient_disconnect_settlement();
      }
    }
    if (transient_disconnect_settlement_requested_) {
      (void) dispatch_next_transient_disconnect_verification();
    }
    send_refresh_rate_result(completed.success, completed.connection_epoch, completed.request_id);
    drain_deferred_mutation_commands();
  }

  void StateMachine::handle_recovery_completed(const RecoveryCompleted &completed) {
    const bool completed_owns_active_worker = owns_active_worker(MutationWorkerKind::Recovery, completed.generation);
    if (is_stale(completed.generation)) {
      if (completed_owns_active_worker) {
        active_mutation_worker_.reset();
        if (completed.display_may_have_changed) {
          retain_recovery_after_cancelled_recovery();
          BOOST_LOG(warning) << "Display helper: cancelled recovery may have changed the desktop; preserving recovery state.";
        } else {
          // Cancellation during AsyncDispatcher's grace period never entered
          // RecoveryOperation, so DISARM/APPLY may safely take over.
          restore_state_.reset_request_progress();
          BOOST_LOG(debug) << "Display helper: cancelled recovery before its mutation boundary.";
        }
        drain_deferred_mutation_commands();
      }
      return;
    }
    if (!completed_owns_active_worker) {
      BOOST_LOG(debug) << "Display helper: ignoring recovery completion without an active mutation worker.";
      return;
    }

    BOOST_LOG(info) << "Display helper: recovery operation completed, success=" << (completed.success ? "true" : "false")
                    << ", has_snapshot=" << (completed.snapshot ? "true" : "false");

    if (completed.success && completed.snapshot) {
      if (completed.staged_state_reset_attempted) {
        recovery_staged_state_reset_succeeded_ = completed.staged_state_reset_succeeded;
      }
      recovery_snapshot_ = completed.snapshot;
      transition(State::RecoveryValidation, ApplyAction::Revert);
      active_mutation_worker_->generation = recovery_.dispatch_recovery_validation(*recovery_snapshot_);
      return;
    }

    active_mutation_worker_.reset();
    // A worker can activate a monitor even when the settings stage fails.
    // Its power transition is not an independent wake.
    const auto fallback = restore_state_.pending_session_fallback();
    const auto &activated = fallback ? fallback->snapshot.m_topology : completed.activated_topology;
    for (const auto &id : codec::topology_device_set(activated)) {
      recovery_baseline_active_devices_.insert(codec::normalize_device_id(id));
    }
    BOOST_LOG(warning) << "Display helper: recovery failed or no valid snapshot found, entering event loop";
    (void) recovery_status_policy_.publish(
      completed.display_may_have_changed ? recovery_status::status::failed : recovery_status::status::unknown,
      recovery_status_policy_.ticket(),
      completed.generation,
      recovery_status_policy_.epoch());
    const auto failed_at = system_.now();
    scheduler_.on_attempt_failed(failed_at);
    recovery_event_feedback_quiet_until_ = failed_at + kRecoveryFeedbackQuietPeriod;
    transition(State::EventLoop, ApplyAction::Revert);
    drain_deferred_mutation_commands();
  }

  void StateMachine::handle_recovery_validation_completed(const RecoveryValidationCompleted &completed) {
    const bool completed_owns_active_worker = owns_active_worker(MutationWorkerKind::Recovery, completed.generation);
    if (is_stale(completed.generation)) {
      if (completed_owns_active_worker) {
        active_mutation_worker_.reset();
        retain_recovery_after_cancelled_recovery();
        BOOST_LOG(warning) << "Display helper: cancelled recovery validation left the recovery lease armed.";
        drain_deferred_mutation_commands();
      }
      return;
    }
    if (!completed_owns_active_worker) {
      BOOST_LOG(debug) << "Display helper: ignoring recovery validation without an active mutation worker.";
      return;
    }

    active_mutation_worker_.reset();

    if (completed.success) {
      (void) recovery_status_policy_.publish(
        recovery_status::status::restored,
        recovery_status_policy_.ticket(),
        completed.generation,
        recovery_status_policy_.epoch());
      BOOST_LOG(info) << "Display helper: recovery validation succeeded, display settings restored.";
      recovery_armed_ = false;
      display_changes_pending_recovery_ = false;
      recovery_event_feedback_quiet_until_.reset();
      deferred_recovery_display_event_.reset();
      recovery_baseline_present_devices_.reset();
      unconfirmed_cancelled_mutation_ = false;
      scheduler_.disarm();
      restore_state_.reset_request_progress();
      system_.disarm_heartbeat();
      system_.refresh_shell();
      system_.delete_restore_task();
      restore_task_created_ = false;
      const bool staged_state_reset_failed =
        staged_state_prepared_ &&
        recovery_staged_state_reset_succeeded_.has_value() &&
        !*recovery_staged_state_reset_succeeded_;
      if (!staged_state_reset_failed) {
        staged_state_prepared_ = false;
      }
      // Return to Waiting before signalling completion: the host may keep the
      // helper alive when a newer connection is active (72b0d996).
      transition(State::Waiting, ApplyAction::Revert, ApplyStatus::Ok);
      if (staged_state_reset_failed) {
        BOOST_LOG(warning) << "Display helper: recovery restored the desktop but could not clear staged SettingsManager state; retrying reset before accepting another APPLY.";
        exit_after_staged_state_reset_ = true;
        begin_staged_state_reset();
      }
      const bool deferred_followup_mutation = std::any_of(
        deferred_mutation_commands_.begin(),
        deferred_mutation_commands_.end(),
        [](const DeferredMutationCommand &command) {
          return !std::holds_alternative<ResetCommand>(command);
        });
      const bool reset_queued_after_recovery =
        staged_state_reset_pending_ ||
        std::any_of(
          deferred_mutation_commands_.begin(),
          deferred_mutation_commands_.end(),
          [](const DeferredMutationCommand &command) {
            return std::holds_alternative<ResetCommand>(command);
          });
      exit_after_staged_state_reset_ = reset_queued_after_recovery;
      drain_deferred_mutation_commands();
      if (deferred_followup_mutation && !staged_state_reset_failed) {
        // A queued APPLY/DISARM/REVERT is the newer transaction. It must not
        // be followed by the restore's automatic helper exit, even when the
        // IPC connection epoch did not change.
        exit_after_staged_state_reset_ = false;
        return;
      }
      if (exit_after_staged_state_reset_) {
        // RESET is asynchronous in v2, unlike v1's in-thread persistence
        // reset. Keep the helper alive until its ordered completion arrives.
        return;
      }
      // The exit callback retires the mutation generation. Publish the exact
      // terminal result first, while its connection and generation still match.
      notify_recovery_status();
      if (exit_callback_) {
        exit_callback_(0);
      }
      return;
    }

    BOOST_LOG(warning) << "Display helper: recovery validation failed, entering event loop for retry.";
    (void) recovery_status_policy_.publish(
      recovery_status::status::failed,
      recovery_status_policy_.ticket(),
      completed.generation,
      recovery_status_policy_.epoch());
    const auto failed_at = system_.now();
    scheduler_.on_attempt_failed(failed_at);
    recovery_event_feedback_quiet_until_ = failed_at + kRecoveryFeedbackQuietPeriod;
    transition(State::EventLoop, ApplyAction::Revert);
    drain_deferred_mutation_commands();
  }

  void StateMachine::handle_display_event(const DisplayEventMessage &event) {
    if (is_stale(event.generation)) {
      BOOST_LOG(debug) << "Display helper: ignoring stale display event " << display_event_to_string(event.event);
      return;
    }
    if (is_stale_connection(event.connection_epoch)) {
      BOOST_LOG(debug) << "Display helper: ignoring display event owned by a retired connection.";
      return;
    }
    if (recovery_status_policy_.parked()) {
      const bool topology_evidence = event.event == DisplayEvent::DisplayChange ||
                                     event.event == DisplayEvent::PowerResume ||
                                     event.event == DisplayEvent::DeviceArrival;
      if (topology_evidence) {
        (void) recovery_status_policy_.observe_event();
      }
      BOOST_LOG(debug) << "Display helper: ignoring display event while the failed recovery ticket is parked.";
      return;
    }

    BOOST_LOG(info) << "Display helper: received display event '" << display_event_to_string(event.event)
                    << "' in state " << state_to_string(state_);

    const bool topology_evidence_event = event.event == DisplayEvent::DisplayChange ||
                                         event.event == DisplayEvent::PowerResume ||
                                         event.event == DisplayEvent::DeviceArrival ||
                                         event.event == DisplayEvent::DeviceRemoval;
    if (state_ == State::VirtualDisplayMonitoring &&
        baseline_topology_repair_available_ &&
        topology_evidence_event &&
        current_request_.configuration &&
        current_request_.virtual_layout &&
        !mutation_worker_active() &&
        !staged_state_reset_pending_) {
      if (auto repaired_topology = snapshots_.topology_with_returned_baseline_devices(
            current_request_.configuration->m_device_id,
            exclusions_vector(),
            observed_absent_baseline_devices_,
            observed_disabled_baseline_devices_)) {
        BOOST_LOG(info) << "Display helper: a returned physical baseline device is missing from the live topology; admitting one bounded topology repair.";
        // The exact virtual configuration remains the capture target. Only the
        // live topology contract is extended, and one admission per explicit
        // APPLY prevents the resulting Windows notifications from looping.
        baseline_topology_repair_available_ = false;
        (void) recovery_status_policy_.observe_event();
        expected_topology_ = std::move(repaired_topology);
        verification_reapply_available_ = false;
        transition(State::Verification, ApplyAction::Apply);
        apply_.dispatch_verification(
          verification_request(),
          expected_topology_,
          resolved_target_,
          std::chrono::milliseconds(0),
          VerificationPurpose::BaselineTopologyReturn);
        return;
      }
    }

    const bool device_identity_event = event.event == DisplayEvent::DeviceArrival ||
                                       event.event == DisplayEvent::DeviceRemoval;
    if ((state_ == State::VirtualDisplayMonitoring || state_ == State::InProgress || state_ == State::Verification) &&
        current_request_.virtual_layout &&
        !device_identity_event) {
      // WM_DISPLAYCHANGE and power notifications are generated by healthy
      // Apply/shell activity and carry no device identity. A bounded topology
      // comparison above may admit a proven physical return; otherwise do not
      // turn them into identity repair or an unconditional re-apply.
      BOOST_LOG(debug) << "Display helper: ignoring generic virtual-session display event without identity evidence.";
      return;
    }

    // Virtual display monitoring: re-apply configuration when device crashes/recovers
    if (state_ == State::VirtualDisplayMonitoring) {
      if (current_request_.configuration && !virtual_identity_repair_available()) {
        // Once the bounded allowance is exhausted, even identity discovery is
        // suppressed so a notification storm cannot remain a QueryDisplayConfig
        // storm after Apply itself has stopped.
        BOOST_LOG(warning) << "Display helper: ignoring virtual-display identity event after this session exhausted its bounded repair allowance.";
        return;
      }
      if (current_request_.configuration && !consume_virtual_identity_discovery()) {
        BOOST_LOG(warning) << "Display helper: ignoring virtual-display identity event after this session exhausted its bounded discovery allowance.";
        return;
      }
      const std::string resolved = current_request_.configuration ? virtual_display_.device_id() : std::string {};
      if (current_request_.configuration && resolved.empty()) {
        // IDD enumeration is briefly empty during removal/rearrival. Applying
        // the old id during that gap creates a stale-event feedback loop; wait
        // for one event that resolves a concrete replacement identity.
        BOOST_LOG(debug) << "Display helper: virtual display identity is temporarily unavailable while monitoring; awaiting a concrete replacement.";
        return;
      }
      const bool same_virtual_device = current_request_.configuration &&
                                       !resolved.empty() &&
                                       boost::iequals(current_request_.configuration->m_device_id, resolved);
      if (mutation_worker_active() || staged_state_reset_pending_) {
        // RefreshRate intentionally keeps the monitoring state while its
        // Windows mutation is running, and RESET owns the same serialization
        // barrier. Do not let an IDD event overwrite either fence with an
        // APPLY. A changed ID needs a queued repair; a same-ID event is already
        // represented by the active request.
        if (!same_virtual_device) {
          queue_after_active_mutation(
            VirtualDisplayRepairIntent {
              .resolved_device_id = resolved,
              .connection_epoch = current_connection_epoch_,
            },
            "virtual-display repair after mutation",
            false);
        } else {
          BOOST_LOG(debug) << "Display helper: same-id virtual display event deferred while a display mutation is active.";
        }
        return;
      }
      if (same_virtual_device) {
        // WM_DISPLAYCHANGE, DBT_DEVNODES_CHANGED, and monitor-power messages
        // do not identify which output changed. Re-applying a healthy same-ID
        // virtual display here forms a feedback loop with Windows' own apply
        // notifications and can invalidate an active WGC capture. A changed
        // virtual device id below is the actionable recreation signal.
        BOOST_LOG(debug) << "Display helper: ignoring non-actionable same-id virtual display event.";
        return;
      }

      BOOST_LOG(info) << "Display helper: display event while monitoring virtual display, re-applying configuration.";
      system_.cancel_operations();
      if (!consume_virtual_identity_repair()) {
        return;
      }
      reset_exclusive_rollback_snapshot_for_verified_reapply(current_request_, session_was_verified_);
      retarget_virtual_display_device_id_if_needed(resolved);
      verification_reapply_available_ = true;
      transition(State::InProgress, ApplyAction::Apply);
      dispatch_apply_worker(current_request_, std::chrono::milliseconds(0), false);
      return;
    }

    // During active Apply, coalesce an actual virtual-device replacement
    // behind the current mutation instead of cancelling and restarting it.
    if ((state_ == State::InProgress || state_ == State::Verification) &&
        current_request_.virtual_layout.has_value()) {
      if (!current_request_.configuration) {
        return;
      }
      if (!virtual_identity_repair_available()) {
        BOOST_LOG(warning) << "Display helper: ignoring virtual-display identity event during Apply after this session exhausted its bounded repair allowance.";
        return;
      }
      if (!consume_virtual_identity_discovery()) {
        BOOST_LOG(warning) << "Display helper: ignoring virtual-display identity event during Apply after this session exhausted its bounded discovery allowance.";
        return;
      }
      const std::string resolved = virtual_display_.device_id();
      if (resolved.empty()) {
        BOOST_LOG(debug) << "Display helper: virtual display identity is temporarily unavailable during Apply; keeping the current transaction.";
        return;
      }
      if (boost::iequals(current_request_.configuration->m_device_id, resolved)) {
        BOOST_LOG(debug) << "Display helper: same-id event during Apply is already represented by the current transaction.";
        return;
      }
      if (mutation_worker_active() || staged_state_reset_pending_) {
        BOOST_LOG(info) << "Display helper: virtual display identity changed during Apply; queueing one follow-up transaction.";
        queue_after_active_mutation(
          VirtualDisplayRepairIntent {
            .resolved_device_id = resolved,
            .connection_epoch = current_connection_epoch_,
          },
          "virtual-display repair follow-up",
          false);
        return;
      }

      BOOST_LOG(info) << "Display helper: virtual display identity changed during verification; replacing the read-only gate with one Apply.";
      system_.cancel_operations();
      if (!consume_virtual_identity_repair()) {
        return;
      }
      reset_exclusive_rollback_snapshot_for_verified_reapply(current_request_, session_was_verified_);
      retarget_virtual_display_device_id_if_needed(resolved);
      verification_reapply_available_ = true;
      transition(State::InProgress, ApplyAction::Apply);
      dispatch_apply_worker(current_request_, std::chrono::milliseconds(0), false);
      return;
    }

    const bool recovering = recovery_worker_in_progress();
    if (!recovery_armed_ || (!recovering && state_ != State::EventLoop)) {
      return;
    }

    const auto now = system_.now();
    const bool quiet = recovery_event_feedback_quiet_until_ && now < *recovery_event_feedback_quiet_until_;
    auto pending = DeferredRecoveryDisplayEvent {
      .message = event,
      .possible_feedback = recovering || mutation_worker_active() || quiet,
    };
    if (event.event == DisplayEvent::DeviceRemoval) {
      recent_recovery_removal_.reset();
    } else if (recent_recovery_removal_ && event.event == DisplayEvent::DeviceArrival) {
      const auto &removal = *recent_recovery_removal_;
      pending.message.device_replug |= !pending.possible_feedback && now < removal.expires &&
                                       removal.generation == event.generation && removal.epoch == event.connection_epoch;
      recent_recovery_removal_.reset();
    }
    auto &previous = deferred_recovery_display_event_;
    const bool same_owner = previous && previous->message.generation == event.generation &&
                            previous->message.connection_epoch == event.connection_epoch;
    const bool merge_evidence = same_owner && !previous->possible_feedback && !pending.possible_feedback;
    pending.message.power_resume |= event.event == DisplayEvent::PowerResume;
    const bool new_resume = pending.message.power_resume && !recovery_resume_retry_used_ &&
                            !(merge_evidence && previous->message.power_resume);
    pending.message.power_resume |= merge_evidence && previous->message.power_resume;
    pending.message.device_arrival |= event.event == DisplayEvent::DeviceArrival;
    const bool new_arrival = pending.message.device_arrival && !(same_owner && previous->message.device_arrival);
    pending.message.topology_change |= event.event == DisplayEvent::DisplayChange;
    if (merge_evidence) {
      pending.verified_active_outputs = std::move(previous->verified_active_outputs);
    }
    if (merge_evidence && previous->rechecks != 0) {
      pending.message.device_arrival |= previous->message.device_arrival;
      pending.message.topology_change |= previous->message.topology_change;
      pending.topology_sampled = previous->topology_sampled;
      pending.fallback_lost = previous->fallback_lost;
      if (event.event != DisplayEvent::DeviceRemoval) {
        pending.message.device_replug |= previous->message.device_replug;
        pending.provisional_arrival_outputs = std::move(previous->provisional_arrival_outputs);
      }
      // Each first arrival or unused wake can require fresh mapping.
      // Repeated notifications share the remaining budget.
      if (!new_resume && !new_arrival) {
        pending.rechecks = previous->rechecks;
        pending.recheck_after = previous->recheck_after;
      }
    }
    deferred_recovery_display_event_ = std::move(pending);
    if (pending_recovery_return_hint_) {
      pending_recovery_return_hint_->reads = 0;
    }
    if (recovering) {
      return;
    }
    if (quiet) {
      // Keep the quiet edge one full interval beyond the latest delivered
      // member of a recovery-generated burst. A fixed deadline can expire
      // while WinEventPump's 500ms debounce is still being extended.
      recovery_event_feedback_quiet_until_ = now + kRecoveryFeedbackQuietPeriod;
      BOOST_LOG(debug) << "Display helper: deferring topology reconciliation inside the post-recovery quiet period.";
      return;
    }
    recovery_event_feedback_quiet_until_.reset();

    // During an open window, retain the event in case backoff extends past
    // expiry. Use the same baseline-presence check for a late event as for
    // a deferred one. A generic notification can accompany a real return.
    if (!scheduler_.window_active(now)) {
      handle_tick();
    }
  }

  void StateMachine::handle_helper_event(const HelperEventMessage &event) {
    if (is_stale(event.generation)) {
      return;
    }
    if (is_stale_connection(event.connection_epoch)) {
      BOOST_LOG(debug) << "Display helper: ignoring heartbeat event from a retired IPC connection.";
      return;
    }
    if (recovery_status_policy_.parked()) {
      return;
    }
    if (event.event != HelperEvent::HeartbeatTimeout) {
      return;
    }

    BOOST_LOG(warning) << "Display helper: heartbeat timeout detected in state " << state_to_string(state_)
                       << ", recovery_armed=" << (recovery_armed_ ? "true" : "false");

    if (!recovery_armed_) {
      return;
    }

    if (recovery_worker_in_progress() || (state_ == State::EventLoop && scheduler_.armed())) {
      // An in-flight or scheduled restore already owns the retry window.
      return;
    }

    if (mutation_worker_active()) {
      if (has_deferred_apply_intent()) {
        // A newer connection has already requested a replacement session.
        // Do not let an autonomous heartbeat coalesce it into recovery.
        BOOST_LOG(debug) << "Display helper: heartbeat deferring to queued APPLY intent.";
        return;
      }
      if (!explicit_recovery_required_ &&
          !restore_state_.restore_on_disconnect.load(std::memory_order_acquire)) {
        queue_after_active_mutation(
          DisarmCommand {
            .connection_epoch = event.connection_epoch,
          },
          "heartbeat DISARM");
      } else {
        queue_after_active_mutation(
          RevertCommand {
            .connection_epoch = event.connection_epoch,
            .immediate = true,
            .from_disconnect = true,
          },
          "heartbeat REVERT");
      }
      return;
    }

    // Heartbeat loss means Sunshine crashed/hung: honor the restore-on-disconnect
    // policy the same way a broken pipe would (3b7a52c4).
    if (!explicit_recovery_required_ &&
        !restore_state_.restore_on_disconnect.load(std::memory_order_acquire) &&
        !recovery_worker_in_progress()) {
      BOOST_LOG(info) << "Display helper: heartbeat lost with restore-on-disconnect disabled; not restoring.";
      system_.cancel_operations();
      clear_recovery_state(true);
      reset_apply_verification_state();
      transition(State::Waiting, ApplyAction::Disarm);
      return;
    }

    BOOST_LOG(info) << "Display helper: initiating recovery due to heartbeat timeout";
    system_.cancel_operations();
    system_.disarm_heartbeat();
    reset_apply_verification_state();
    baseline_topology_repair_available_ = false;
    baseline_topology_repair_in_flight_ = false;
    observed_absent_baseline_devices_.clear();
    observed_disabled_baseline_devices_.clear();
    expected_topology_.reset();
    golden_health_.reset_request_tracking();
    recovery_baseline_present_devices_.reset();
    recovery_virtual_retry_used_ = false;
    recovery_device_retry_used_ = false;
    recovery_resume_retry_used_ = false;
    scheduler_.arm_primary(system_.now(), std::chrono::milliseconds(5000));
    start_recovery(std::chrono::milliseconds(5000), ApplyAction::Revert);
  }

  bool StateMachine::reconcile_recovery_display_event(std::chrono::steady_clock::time_point now) {
    if (!deferred_recovery_display_event_ || mutation_worker_active() || staged_state_reset_pending_ ||
        (recovery_event_feedback_quiet_until_ && now < *recovery_event_feedback_quiet_until_)) {
      return false;
    }

    auto &pending = *deferred_recovery_display_event_;
    if (is_stale(pending.message.generation) || is_stale_connection(pending.message.connection_epoch)) {
      deferred_recovery_display_event_.reset();
      return false;
    }
    const bool window_active = scheduler_.window_active(now);
    if ((window_active && pending.sampled_during_window) || now < pending.recheck_after) {
      return false;
    }

    auto observation = snapshots_.observe_restore_displays(exclusions_vector());
    const bool had_baseline = recovery_baseline_present_devices_.has_value();
    const bool had_active_output = !recovery_baseline_active_devices_.empty();
    if (observation) {
      discard_inactive_wake_evidence(observation->active_physical);
      if (!observation->without_physical_desktop) {
        recent_recovery_removal_.reset();
      }
      // A topology notification needs a newly active saved output.
      if (!pending.possible_feedback && pending.message.topology_change && recovery_baseline_present_devices_) {
        for (const auto &id : observation->active_physical) {
          if (recovery_baseline_present_devices_->contains(id) && !recovery_baseline_active_devices_.contains(id) &&
              observation->restorable.contains(id)) {
            pending.verified_active_outputs.insert(id);
          }
        }
      }
      recovery_baseline_active_devices_ = observation->active_physical;
      pending.fallback_lost |= restore_state_.record_physical_observation(
        observation->present, observation->without_physical_desktop, observation->missing_current_devices);
      // Record newly missing paths before deciding whether to recheck.
      // Keep them absent across incomplete reads until a tier is usable.
      if (recovery_baseline_present_devices_) {
        std::erase_if(*recovery_baseline_present_devices_, [&](const auto &id) {
          return !observation->present.contains(id);
        });
        recovery_baseline_missing_saved_display_ |= observation->missing_saved_display;
      } else {
        // The first checked read may itself be the only evidence of absence.
        recovery_baseline_present_devices_ = observation->present;
        recovery_baseline_missing_saved_display_ = observation->missing_saved_display;
      }
    }
    if (window_active) {
      pending.sampled_during_window = true;
      return false;
    }

    const bool known_absence = recovery_baseline_present_devices_ && recovery_baseline_missing_saved_display_;
    const auto schedule_recheck = [&] {
      if (pending.rechecks == kMaxRecoveryObservationRechecks) {
        return false;
      }
      ++pending.rechecks;
      pending.recheck_after = now + kRecoveryObservationRecheckDelay;
      return true;
    };
    const auto remember_active_outputs = [&] {
      pending.verified_active_outputs.merge(pending.provisional_arrival_outputs);
      return remember_recovery_return(std::move(pending.verified_active_outputs), true);
    };
    const bool topology_retry_available = !pending.possible_feedback && !recovery_virtual_retry_used_;
    // A removal and arrival can share one debounce interval, leaving the
    // checked device IDs unchanged even though activation can now succeed.
    const bool device_event = pending.message.device_arrival || pending.message.event == DisplayEvent::DeviceRemoval;
    const bool device_signal = !pending.possible_feedback && !recovery_device_retry_used_ &&
      ((pending.message.device_replug && had_baseline) || (device_event && pending.fallback_lost));
    const bool first_topology_check = pending.message.topology_change && !pending.topology_sampled;
    pending.topology_sampled |= pending.message.topology_change;
    if (!observation) {
      // Share the scheduled read with an earlier arrival. Only an unavailable
      // first topology read earns fresh rechecks, never a repeated notification.
      const bool topology_signal = pending.message.topology_change && topology_retry_available;
      if (topology_retry_available && first_topology_check) {
        pending.rechecks = 0;
      }
      if (!(known_absence || pending.message.power_resume || topology_signal || device_signal) || !schedule_recheck()) {
        remember_active_outputs();
        deferred_recovery_display_event_.reset();
      }
      return false;
    }

    const auto event = pending.message;
    const bool possible_feedback = pending.possible_feedback;
    std::set<std::string> returned;
    if (recovery_baseline_present_devices_) {
      std::set_difference(observation->restorable.begin(), observation->restorable.end(),
                          recovery_baseline_present_devices_->begin(), recovery_baseline_present_devices_->end(),
                          std::inserter(returned, returned.end()));
    }
    const bool physical_return = !returned.empty();
    const bool eligible_repair = observation->needs_activation(restore_state_);
    const bool resume_signal = !possible_feedback && event.power_resume && !recovery_resume_retry_used_;
    const bool resume_restore = eligible_repair && !physical_return && resume_signal;
    // An independent topology change can make activation possible even if
    // neither the display IDs nor the last confirmed desktop changed.
    const bool retry_activation = eligible_repair && !physical_return && !resume_restore;
    const bool topology_retry = retry_activation && topology_retry_available && event.topology_change;
    const bool device_retry = retry_activation && !topology_retry && device_signal;
    const bool reopen = (physical_return || resume_restore || topology_retry || device_retry) && scheduler_.armed();
    const auto active_outputs = [&](const std::set<std::string> &eligible) {
      std::set<std::string> active;
      std::set_intersection(observation->active_physical.begin(), observation->active_physical.end(),
                            eligible.begin(), eligible.end(), std::inserter(active, active.end()));
      return active;
    };
    // A stable ID can survive a replug that spans two debounce deliveries.
    // Only a checked removal on a desktop needing activation can pair with
    // the next arrival. Polls must not extend the interval.
    if (!reopen && !possible_feedback && !recovery_device_retry_used_ && event.event == DisplayEvent::DeviceRemoval &&
        !recent_recovery_removal_ && observation->without_physical_desktop && eligible_repair) {
      recent_recovery_removal_ = RecoveryRemoval {event.generation, event.connection_epoch, now + kRecoveryReplugInterval};
    }
    // Windows can still report the old active paths on the first successful
    // read even when no saved ID is missing. Keep the existing read budget.
    const bool waiting_for_return = known_absence && (observation->missing_saved_display || observation->restorable.empty());
    const bool settling_activity = !eligible_repair && !observation->restorable.empty() &&
                                   ((resume_signal && had_active_output) || (event.topology_change && topology_retry_available));
    const bool recheck = !reopen && !possible_feedback && (waiting_for_return || settling_activity) &&
                         (event.device_arrival || event.power_resume || event.topology_change) && schedule_recheck();
    // A mixed desktop can need immediate repair even though a saved physical
    // output was already active on resume. Reconfirm that ID after settlement.
    if (!possible_feedback && event.power_resume && (recheck || (reopen && eligible_repair))) {
      pending.verified_active_outputs.merge(active_outputs(observation->restorable));
    }
    if (recheck) {
      if (!event.power_resume && event.event == DisplayEvent::DeviceArrival) {
        pending.provisional_arrival_outputs.merge(active_outputs(observation->restorable));
      }
      return false;
    }
    recovery_baseline_present_devices_ = std::move(observation->present);
    recovery_baseline_missing_saved_display_ = observation->missing_saved_display;
    const bool retained_active_hint = remember_active_outputs();
    deferred_recovery_display_event_.reset();
    // Topology activation can wake a monitor even if its settings later fail.
    const bool independent_hint = !possible_feedback &&
      (event.power_resume || event.event == DisplayEvent::DisplayChange || event.event == DisplayEvent::DeviceArrival);
    // Parking would interrupt a wake restore while there is still no
    // physical desktop for the host's orphan cleanup to preserve.
    if (!retained_active_hint && !observation->without_physical_desktop && !eligible_repair &&
        (physical_return || independent_hint)) {
      (void) recovery_status_policy_.observe_event();
    }
    if (reopen) {
      if (eligible_repair) {
        remember_recovery_return(physical_return ? std::move(returned) : std::move(observation->restorable));
      } else if (retained_active_hint && physical_return) {
        // Recovery can leave a newly returned output active in place of the
        // one that supplied the original hint. Reconfirm either at settlement.
        remember_recovery_return(active_outputs(returned), true);
        remember_recovery_return(std::move(returned));
      }
      if (pending_recovery_return_hint_) {
        pending_recovery_return_hint_->reads = 0;
      }
      recovery_virtual_retry_used_ |= topology_retry;
      recovery_device_retry_used_ |= device_retry;
      recovery_resume_retry_used_ |= resume_restore;
      BOOST_LOG(info) << "Display helper: physical display recovery is actionable; reopening bounded recovery.";
      recovery_event_feedback_quiet_until_.reset();
      scheduler_.on_display_event(now);
      start_recovery(std::chrono::milliseconds(0), ApplyAction::Revert);
    }
    notify_recovery_status();
    return reopen;
  }

  void StateMachine::discard_inactive_wake_evidence(const std::set<std::string> &active) {
    // A worker can reactivate an output after it went dark. That activation
    // cannot stand in for the independent wake seen before the repair.
    const auto inactive = [&](const auto &id) { return !active.contains(id); };
    if (deferred_recovery_display_event_) {
      std::erase_if(deferred_recovery_display_event_->verified_active_outputs, inactive);
    }
    if (pending_recovery_return_hint_) {
      std::erase_if(pending_recovery_return_hint_->independently_active_devices, inactive);
    }
  }

  bool StateMachine::remember_recovery_return(std::set<std::string> devices, bool independently_active) {
    const auto ticket = recovery_status_policy_.ticket();
    const auto epoch = recovery_status_policy_.epoch();
    if (devices.empty() || ticket == 0 || is_stale_connection(epoch)) {
      return false;
    }
    if (!pending_recovery_return_hint_ || pending_recovery_return_hint_->ticket != ticket ||
        pending_recovery_return_hint_->epoch != epoch) {
      pending_recovery_return_hint_ = RecoveryReturnHint {ticket, epoch, {}, {}};
    }
    auto &hint = *pending_recovery_return_hint_;
    auto &ids = independently_active ? hint.independently_active_devices : hint.devices;
    ids.merge(devices);
    hint.reads = 0;
    return true;
  }

  void StateMachine::publish_pending_recovery_return(std::chrono::steady_clock::time_point now) {
    if (!pending_recovery_return_hint_) {
      return;
    }
    auto &hint = *pending_recovery_return_hint_;
    if (hint.ticket != recovery_status_policy_.ticket() || hint.epoch != recovery_status_policy_.epoch() ||
        is_stale_connection(hint.epoch) || is_stale(recovery_status_policy_.generation())) {
      pending_recovery_return_hint_.reset();
      return;
    }
    if (hint.reads > kMaxRecoveryObservationRechecks || now < hint.recheck_after ||
        deferred_recovery_display_event_ || scheduler_.window_active(now) || mutation_worker_active() ||
        staged_state_reset_pending_ || !deferred_mutation_commands_.empty() ||
        recovery_status_policy_.value() != recovery_status::status::failed ||
        (recovery_event_feedback_quiet_until_ && now < *recovery_event_feedback_quiet_until_)) {
      return;
    }
    const bool confirmed_fallback = restore_state_.pending_session_fallback().has_value();
    if (confirmed_fallback && hint.independently_active_devices.empty()) {
      return;
    }

    // Reconfirm a physical output after retries settle. When Golden is still
    // pending and a fallback succeeded, only independent active evidence
    // qualifies. Recovery itself may have activated the other outputs.
    const auto observation = snapshots_.observe_restore_displays(exclusions_vector());
    if (!observation) {
      ++hint.reads;
      hint.recheck_after = now + kRecoveryObservationRecheckDelay;
      return;
    }
    discard_inactive_wake_evidence(observation->active_physical);
    hint.reads = kMaxRecoveryObservationRechecks + 1;
    const auto is_active = [&](const auto &id) {
      return observation->active_physical.contains(id);
    };
    if (std::any_of(hint.independently_active_devices.begin(), hint.independently_active_devices.end(), is_active) ||
        (!confirmed_fallback && std::any_of(hint.devices.begin(), hint.devices.end(), is_active))) {
      pending_recovery_return_hint_.reset();
      (void) recovery_status_policy_.observe_event();
      notify_recovery_status();
    }
  }

  void StateMachine::handle_tick() {
    if (state_ != State::EventLoop || !recovery_armed_ || recovery_status_policy_.parked()) {
      return;
    }

    const auto now = system_.now();
    if (reconcile_recovery_display_event(now)) {
      return;
    }
    publish_pending_recovery_return(now);
    if (scheduler_.window_just_expired(now)) {
      BOOST_LOG(info) << "Restore polling: window exhausted; waiting for a saved physical display to return.";
      golden_health_.register_unresolved("restore window exhausted");
      return;
    }
    if (scheduler_.should_attempt(now)) {
      start_recovery(std::chrono::milliseconds(0), ApplyAction::Revert);
    }
  }

  bool StateMachine::restore_pending() const {
    return state_ == State::Recovery || state_ == State::RecoveryValidation || state_ == State::EventLoop;
  }

  bool StateMachine::recovery_worker_in_progress() const {
    return state_ == State::Recovery || state_ == State::RecoveryValidation;
  }

  bool StateMachine::apply_in_flight() const {
    return mutation_worker_active() ||
           state_ == State::InProgress || state_ == State::Verification;
  }

  void StateMachine::transition(State next, ApplyAction trigger, std::optional<ApplyStatus> status) {
    if (next == state_) {
      return;
    }

    if (status) {
      BOOST_LOG(info) << "Display helper: state transition " << state_to_string(state_)
                      << " -> " << state_to_string(next)
                      << " (trigger: " << action_to_string(trigger)
                      << ", status: " << apply_status_to_string(*status) << ")";
    } else {
      BOOST_LOG(info) << "Display helper: state transition " << state_to_string(state_)
                      << " -> " << state_to_string(next)
                      << " (trigger: " << action_to_string(trigger) << ")";
    }

    if (observer_) {
      observer_(StateTransition {
        .from = state_,
        .to = next,
        .trigger = trigger,
        .result_status = status,
        .timestamp = system_.now(),
      });
    }
    state_ = next;
  }

  bool StateMachine::is_stale(std::uint64_t generation) const {
    return generation != system_.current_generation();
  }

  bool StateMachine::is_stale_connection(std::uint64_t connection_epoch) const {
    return connection_epoch != 0 && connection_epoch_provider_ &&
           connection_epoch != connection_epoch_provider_();
  }
}  // namespace display_helper::v2
