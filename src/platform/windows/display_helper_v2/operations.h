#pragma once

#include "src/platform/windows/display_helper_v2/golden_health.h"
#include "src/platform/windows/display_helper_v2/interfaces.h"
#include "src/platform/windows/display_helper_v2/runtime_support.h"
#include "src/platform/windows/display_helper_v2/snapshot.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace display_helper::v2 {
  struct TopologyTransitionOutcome {
    ApplyStatus status = ApplyStatus::Fatal;
    std::optional<ActiveTopology> applied_topology;
    /// True once a topology activation or display-stack recovery has been
    /// attempted. Even a failing Windows call can leave a partial change.
    bool display_may_have_changed = false;
    /// Set when the caller's durable recovery guard was armed before the
    /// first potentially mutating topology operation.
    bool durable_recovery_armed = false;
  };

  /**
   * @brief Bounded Windows topology transition used only by snapshot restore.
   *
   * Windows may return from SetDisplayConfig before newly activated paths are
   * usable by the mode/HDR APIs. This component owns the bounded validation,
   * recovery, retry, and enumeration wait required before later stages run.
   */
  class TopologyTransition {
  public:
    using MutationBoundary = std::function<bool()>;

    TopologyTransition(IDisplaySettings &display, IClock &clock);

    TopologyTransitionOutcome run(
      const ActiveTopology &topology,
      const CancellationToken &token,
      const MutationBoundary &mutation_boundary = {}
    );

  private:
    std::optional<ActiveTopology> topology_ready(
      const ActiveTopology &requested_topology);
    std::optional<ActiveTopology> wait_until_ready(
      const ActiveTopology &requested_topology,
      const CancellationToken &token);
    bool recover_and_settle(const CancellationToken &token);
    bool wait_with_cancel(std::chrono::milliseconds duration, const CancellationToken &token);

    IDisplaySettings &display_;
    IClock &clock_;

    static constexpr int kMaxTopologyAttempts = 2;
    static constexpr std::chrono::milliseconds kActivationTimeout {5000};
    static constexpr std::chrono::milliseconds kActivationPollInterval {100};
    static constexpr std::chrono::milliseconds kRecoverySettleDelay {500};
  };

  struct ApplyOutcome {
    ApplyStatus status = ApplyStatus::Fatal;
    /// Target/group context derived from the single non-mutating preflight.
    /// It deliberately does not rewrite the public configuration.
    std::optional<ResolvedConfigurationTarget> resolved_target;
    bool virtual_display_requested = false;
    /// A topology/display-stack operation or later settings stage may have
    /// changed the desktop, so recovery remains required on failure.
    bool display_may_have_changed = false;
    /// Durable recovery was armed synchronously at the first mutation
    /// boundary, before SettingsManager/mode/HDR work can continue.
    bool durable_recovery_armed = false;
    /// The worker already attempted the durable boundary. A failed attempt is
    /// not retried synchronously by the state machine or a settings-only
    /// repair, matching v1's single best-effort task registration.
    bool durable_recovery_attempted = false;
    /// True once SettingsManager may have retained transaction state. Recovery
    /// or an explicit RESET must discard it before an unrelated later session.
    bool staged_state_prepared = false;
    /// Original topology retained for Exclusive rollback after apply or gate failure.
    std::optional<ActiveTopology> exclusive_pre_apply_topology;
    bool exclusive_rollback_only = false;
  };

  struct RecoveryOutcome {
    bool success = false;
    std::optional<Snapshot> snapshot;
    /// True after recovery left its cancellable grace period and began a
    /// restore transaction. A cancelled transaction must be treated as having
    /// possibly changed the desktop even if it has not confirmed a snapshot.
    bool display_may_have_changed = false;
    /// A confirmed restore clears the SettingsManager state retained for a
    /// staged APPLY session. Keep the result explicit so the state machine
    /// never treats a failed backend reset as a clean session.
    bool staged_state_reset_attempted = false;
    bool staged_state_reset_succeeded = false;
    /// Last topology known to be active even though settings did not confirm.
    ActiveTopology activated_topology;
  };

  /**
   * @brief Shared restore-engine state set by command handlers and consumed by the
   *        recovery operation (mirrors the legacy ServiceState flags).
   */
  class RestoreState {
  public:
    enum class CurrentAttempt { NotFailed, Failed, Retried };

    struct SessionFallback {
      SnapshotTier tier;
      Snapshot snapshot;
      CurrentAttempt current_attempt = CurrentAttempt::NotFailed;
      std::set<std::string> absent_current_devices;
      codec::layout_rotation_map_t layout_rotations;
    };

    std::atomic<bool> always_restore_from_golden {false};
    std::atomic<bool> prefer_golden_if_current_missing {true};
    std::atomic<bool> restore_on_disconnect {true};
    /// Boot recovery must not replay a stale session baseline that disables
    /// the primary of an already restored, entirely physical desktop.
    std::atomic<bool> preserve_active_physical_primary {false};

    /// True after a restore attempt that has not been confirmed yet; DISARM and
    /// SNAPSHOT_CURRENT from later stream-start probes must not cancel or
    /// overwrite that restore baseline (72b0d996).
    std::atomic<bool> restore_attempted_unconfirmed {false};

    /// Guard: a recent session-first restore suppresses passive golden fallback.
    /// Explicit golden-first recovery keeps its authoritative baseline pending.
    std::atomic<long long> last_session_restore_success_ms {0};

    void set_exclusions(std::vector<std::string> exclusions) {
      std::lock_guard<std::mutex> lock(mutex_);
      exclusions_ = std::move(exclusions);
    }

    std::vector<std::string> exclusions() const {
      std::lock_guard<std::mutex> lock(mutex_);
      return exclusions_;
    }

    // A confirmed fallback leaves a usable session topology while golden is
    // unavailable. Subsequent polls can preserve local mode changes there.
    std::optional<SessionFallback> pending_session_fallback() const {
      std::lock_guard<std::mutex> lock(mutex_);
      return pending_session_fallback_;
    }

    void set_pending_session_fallback(std::optional<SessionFallback> fallback) {
      std::lock_guard<std::mutex> lock(mutex_);
      pending_session_fallback_ = std::move(fallback);
    }

    bool record_physical_observation(
      const std::set<std::string> &present, bool without_physical_desktop, const std::set<std::string> &missing_current
    ) {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!pending_session_fallback_) {
        return false;
      }
      const auto required = codec::topology_device_set(pending_session_fallback_->snapshot.m_topology);
      if (without_physical_desktop || std::any_of(required.begin(), required.end(), [&](const auto &id) {
            return !present.contains(codec::normalize_device_id(id));
          })) {
        pending_session_fallback_.reset();
        return true;
      }
      if (pending_session_fallback_->tier == SnapshotTier::Previous &&
          pending_session_fallback_->current_attempt != CurrentAttempt::NotFailed) {
        pending_session_fallback_->absent_current_devices.insert(missing_current.begin(), missing_current.end());
      }
      return false;
    }

    void reset_request_progress() {
      restore_attempted_unconfirmed.store(false, std::memory_order_release);
      set_pending_session_fallback(std::nullopt);
    }

  private:
    mutable std::mutex mutex_;
    std::vector<std::string> exclusions_;
    std::optional<SessionFallback> pending_session_fallback_;
  };

  class ApplyPolicy {
  public:
    explicit ApplyPolicy(IClock &clock);

    PolicyDecision maybe_reset_virtual_display(ApplyStatus status, bool virtual_display_requested);

  private:
    IClock &clock_;
    std::chrono::steady_clock::time_point last_reset_ {};
    std::chrono::milliseconds reset_cooldown_ {std::chrono::seconds(30)};
  };

  class ApplyOperation {
  public:
    using MutationBoundary = TopologyTransition::MutationBoundary;

    ApplyOperation(
      IDisplaySettings &display,
      IClock &clock,
      MutationBoundary mutation_boundary = {});

    ApplyOutcome run(
      const ApplyRequest &request,
      const CancellationToken &token,
      bool durable_recovery_already_armed = false,
      bool durable_recovery_already_attempted = false);
    /// Arms the same durable recovery boundary used by topology/settings
    /// work. AsyncDispatcher uses this before a virtual-display reset, which
    /// can change the desktop before ApplyOperation::run begins.
    bool arm_durable_recovery_boundary();
    bool set_refresh_rate(const std::string &device_id, unsigned int numerator, unsigned int denominator);
    bool reset_staged_apply_state();

  private:
    void apply_monitor_positions(const ApplyRequest &request, const CancellationToken &token);
    void apply_refresh_rate_overrides(const ApplyRequest &request, const CancellationToken &token);

    IDisplaySettings &display_;
    IClock &clock_;
    MutationBoundary mutation_boundary_;
  };

  class VerificationOperation {
  public:
    VerificationOperation(IDisplaySettings &display, IClock &clock);

    bool run(
      const ApplyRequest &request,
      const std::optional<ActiveTopology> &expected_topology,
      const std::optional<ResolvedConfigurationTarget> &resolved_target,
      const CancellationToken &token);

  private:
    IDisplaySettings &display_;
    IClock &clock_;
  };

  /**
   * @brief One restore attempt over the snapshot chain, ported from the legacy
   *        helper's try_restore_once_if_valid: golden-first strategy with usable
   *        session fallbacks, prefer-golden-when-current-missing, stable-read +
   *        quiet-period confirmation, and current->previous promotion on success.
   *        Returns success only when the restore was CONFIRMED on screen.
   */
  class RecoveryOperation {
  public:
    RecoveryOperation(
      IDisplaySettings &display,
      ISnapshotStorage &storage,
      GoldenHealth &golden_health,
      RestoreState &state,
      IClock &clock);

    RecoveryOutcome run(const CancellationToken &token);

  private:
    std::optional<codec::ParsedSnapshot> load_filtered(SnapshotTier tier, const char *label, const EnumeratedDeviceList *observation = nullptr);
    std::optional<Snapshot> live_desktop_to_preserve(const Snapshot &baseline);
    enum class FallbackDesktop { Intact, Lost, Unavailable };
    FallbackDesktop observe_fallback_desktop(const Snapshot &live, const ActiveTopology &fallback);
    std::optional<EnumeratedDeviceList> observe_no_physical_desktop(const ActiveTopology &live);
    std::optional<codec::ParsedSnapshot> load_retry_current(RestoreState::SessionFallback &fallback);
    bool read_stable_snapshot(
      Snapshot &out, std::chrono::milliseconds deadline, std::chrono::milliseconds interval,
      const CancellationToken &token, bool protect_fallback = false);
    bool quiet_period(std::chrono::milliseconds duration, std::chrono::milliseconds interval, const CancellationToken &token);
    bool wait_with_cancel(std::chrono::milliseconds duration, const CancellationToken &token);
    bool confirm_matches(const codec::ParsedSnapshot &loaded, const char *label, const CancellationToken &token);
    bool apply_and_confirm(
      const codec::ParsedSnapshot &loaded, const char *label, const CancellationToken &token, bool *settings_attempted = nullptr);
    bool should_skip_golden(const Snapshot &golden);
    bool golden_restore_is_pending();
    std::set<std::string> known_present_devices();
    void clear_session_snapshots_after_golden();
    long long steady_now_ms() const;

    IDisplaySettings &display_;
    ISnapshotStorage &storage_;
    GoldenHealth &golden_health_;
    RestoreState &state_;
    IClock &clock_;
    TopologyTransition topology_transition_;
  };

  class RecoveryValidationOperation {
  public:
    RecoveryValidationOperation(SnapshotService &snapshot_service, IClock &clock);

    bool run(const Snapshot &snapshot, const CancellationToken &token);

  private:
    SnapshotService &snapshot_service_;
    IClock &clock_;
  };
}  // namespace display_helper::v2
