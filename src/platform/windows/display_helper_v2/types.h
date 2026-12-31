#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <display_device/json.h>
#include <display_device/types.h>
#include <display_device/windows/types.h>

namespace display_helper::v2 {
  enum class ApplyAction {
    Apply,
    Revert,
    Disarm,
    ExportGolden,
    SnapshotCurrent,
    Reset,
    Ping,
    Stop,
  };

  enum class ApplyStatus {
    Ok,
    HelperUnavailable,
    InvalidRequest,
    VerificationFailed,
    NeedsVirtualDisplayReset,
    Retryable,
    Fatal,
    HdrStateFailed,
  };

  enum class SnapshotTier {
    Current,
    Previous,
    Golden,
  };

  enum class PolicyDecision {
    Proceed,
    Retry,
    ResetVirtualDisplay,
    SkipToNextTier,
  };

  enum class WatchdogStatus {
    Healthy,
    MissedPing,
    TimedOut,
  };

  enum class State {
    Waiting,
    InProgress,
    Verification,
    Recovery,
    RecoveryValidation,
    EventLoop,
    VirtualDisplayMonitoring,  // Monitors virtual display for crashes during active session
  };

  enum class DisplayEvent {
    DisplayChange,
    PowerResume,
    DeviceArrival,
    DeviceRemoval,
  };

  enum class HelperEvent {
    HeartbeatTimeout,
  };

  using ActiveTopology = display_device::ActiveTopology;
  using EnumeratedDeviceList = display_device::EnumeratedDeviceList;
  using Snapshot = display_device::DisplaySettingsSnapshot;
  using SingleDisplayConfiguration = display_device::SingleDisplayConfiguration;

  /// The semantic scope of a configuration target. An omitted public device
  /// id means the original primary duplicate group, not an arbitrary single
  /// monitor selected after Windows reorders its topology.
  enum class DeviceTargetKind {
    None,
    ExplicitDevice,
    DefaultPrimaryGroup,
  };

  /// Candidates derived by the non-mutating preflight for target-scoped
  /// verification after SettingsManager applies the request.
  struct TopologyActivationTarget {
    DeviceTargetKind kind = DeviceTargetKind::None;
    std::set<std::string> acceptable_device_ids;
  };

  /// Concrete target context derived from the preflight plan. The original
  /// request remains unchanged; this carries duplicate-group verification and
  /// mode/HDR scope separately.
  struct ResolvedConfigurationTarget {
    DeviceTargetKind kind = DeviceTargetKind::None;
    std::string representative_device_id;
    std::set<std::string> duplicate_device_ids;
  };

  struct ApplyTopologyPlan {
    ActiveTopology topology;
    /// Intended verification candidate(s) derived by preflight. For an empty
    /// request id this preserves the primary duplicate group rather than
    /// collapsing it to one arbitrary member.
    TopologyActivationTarget activation_target;
  };

  struct ApplyPreflightOutcome {
    ApplyStatus status = ApplyStatus::Fatal;
    std::optional<ApplyTopologyPlan> plan;
  };

  struct ApplyRequest {
    std::optional<SingleDisplayConfiguration> configuration;
    std::optional<ActiveTopology> topology;
    std::vector<std::pair<std::string, display_device::Point>> monitor_positions;
    /// Restore physical monitor refresh rates (device_id -> num/den) after virtual
    /// display creation resets them.
    std::vector<std::pair<std::string, std::pair<unsigned int, unsigned int>>> refresh_rate_overrides;
    bool hdr_blank = false;
    std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max();
    bool prefer_golden_first = false;
    /// When false, a broken Sunshine connection must not autonomously restore
    /// (stream is intentionally pause-retained).
    bool restore_on_disconnect = true;
    /// Legacy wire field retained while mixed v1/v2 clients are supported.
    /// The bounded v2 Apply transaction has no final delayed HDR reapply.
    bool omit_final_initial_hdr_reapply = false;
    /// Internal v1-style repair lane. The state machine sets this only on a
    /// copy after a completed full Apply; wire parsing never enables it.
    bool settings_only_repair = false;
    /// Wire requests name the verified APPLY they intend to reactivate. Only
    /// the state machine may set reactivation_only on its retained session copy.
    std::optional<std::uint64_t> reactivation_of;
    bool reactivation_only = false;
    /// The host preserved newly active physical outputs in its staging base.
    /// Clear only SettingsManager's cached transaction, never restore snapshots.
    bool refresh_settings_baseline = false;
    /// Preserve the original preflight-resolved verification scope without
    /// querying or planning topology again during a settings-only repair.
    std::optional<ResolvedConfigurationTarget> repair_target;
    std::optional<std::string> virtual_layout;
    /// Optional snapshot exclusions supplied with this APPLY. Keeping this on
    /// the queued command ensures the state machine, rather than the pipe
    /// reader thread, owns mutation of the restore baseline policy.
    std::optional<std::vector<std::string>> snapshot_exclusions;
    /// Client-generated v2 IPC token echoed in APPLY and verification replies.
    /// This keeps a late completion from a superseded transaction from opening
    /// a newer stream's capture gate.
    std::uint64_t request_id = 0;
    /// Exact topology captured before the first Exclusive mutation. It is
    /// carried through the bounded retry so a failed gate can restore the
    /// topology that was active before APPLY.
    std::optional<ActiveTopology> exclusive_pre_apply_topology;
    /// Internal serialized operation that restores exclusive_pre_apply_topology
    /// after the bounded verification retry fails.
    bool exclusive_topology_rollback_only = false;
    // Internal physical-return work. Only these admitted devices may be added
    // to the topology observed by the worker.
    std::set<std::string> physical_return_devices;
    std::function<bool()> physical_return_owner;
    // Replacement replays must reconcile these peers against the live topology.
    std::optional<std::set<std::string>> incidental_replay_peers;
    // Bound when accepting a replacement after a physical return. Its
    // verification and settings fallback belong to that same owner.
    std::function<bool()> replacement_owner;
  };

  struct SnapshotCommandPayload {
    std::vector<std::string> exclude_devices;
    /// True when the payload carried an exclusion list (even an empty one, which clears).
    bool update_exclusions = false;
  };

  struct ApplyCommand {
    ApplyRequest request;
    std::uint64_t generation = 0;
    /// Connection that owns APPLY/verification replies. Zero is used by
    /// in-process tests and non-IPC callers.
    std::uint64_t connection_epoch = 0;
  };

  struct RevertCommand {
    std::uint64_t generation = 0;
    /// IPC connection that issued this command; zero is autonomous/restore
    /// mode and is intentionally not connection-scoped.
    std::uint64_t connection_epoch = 0;
    /// Prefer golden over previous when the current session snapshot is unavailable.
    bool prefer_golden_if_current_missing = true;
    /// Optional override of the golden-first strategy carried in the REVERT payload.
    std::optional<bool> always_restore_from_golden;
    /// Skip the 5s grace window before the first restore attempt (--restore mode).
    bool immediate = false;
    /// True when triggered by a broken connection / heartbeat loss rather than an
    /// explicit client REVERT; honors the restore-on-disconnect policy.
    bool from_disconnect = false;
    /// Host-issued monotonic recovery ticket carried by the restore request.
    std::uint64_t restore_ticket = 0;
  };

  enum class RecoveryStatus : std::uint8_t {
    Unknown = 0,
    Active = 1,
    Failed = 2,
    Restored = 3,
  };

  struct RecoveryStatusCommand {
    std::uint64_t ticket = 0;
    std::uint64_t generation = 0;
    std::uint64_t connection_epoch = 0;
    bool park = false;
  };

  struct DisarmCommand {
    std::uint64_t generation = 0;
    std::uint64_t connection_epoch = 0;
    /// A real stream start must be able to supersede even an unconfirmed
    /// restore. Non-forced DISARM remains available for speculative probes
    /// that must not strand a partially applied recovery.
    bool force = false;
  };

  struct ExportGoldenCommand {
    SnapshotCommandPayload payload;
    std::uint64_t generation = 0;
    std::uint64_t connection_epoch = 0;
  };

  struct SnapshotCurrentCommand {
    SnapshotCommandPayload payload;
    std::uint64_t generation = 0;
    std::uint64_t connection_epoch = 0;
    /// Non-zero for the correlated v2 SnapshotResult wire format.
    std::uint64_t request_id = 0;
  };

  struct RefreshRateCommand {
    std::string device_id;
    unsigned int numerator = 0;
    unsigned int denominator = 0;
    std::uint64_t generation = 0;
    std::uint64_t connection_epoch = 0;
    /// Non-zero for the correlated v2 RefreshRateResult wire format.
    std::uint64_t request_id = 0;
  };

  struct ResetCommand {
    std::uint64_t generation = 0;
    std::uint64_t connection_epoch = 0;
  };

  struct PingCommand {
    std::uint64_t generation = 0;
    std::uint64_t connection_epoch = 0;
  };

  struct StopCommand {
    std::uint64_t generation = 0;
    std::uint64_t connection_epoch = 0;
  };

  struct ApplyCompleted {
    ApplyStatus status = ApplyStatus::Fatal;
    std::optional<ResolvedConfigurationTarget> resolved_target;
    bool virtual_display_requested = false;
    bool display_may_have_changed = false;
    bool durable_recovery_armed = false;
    bool durable_recovery_attempted = false;
    bool staged_state_prepared = false;
    std::optional<ActiveTopology> exclusive_pre_apply_topology;
    bool exclusive_rollback_only = false;
    std::optional<ActiveTopology> physical_return_topology;
    bool physical_return_already_active = false;
    std::optional<std::set<std::string>> topology_resample;
    std::uint64_t generation = 0;
  };

  /// Why a read-only verification was scheduled. Keeping this explicit avoids
  /// conflating the response gate with the separate verify-before-reapply
  /// sequence used after a recent pipe disconnect.
  enum class VerificationPurpose {
    Initial,
    TransientDisconnect,
    TransientDisconnectFinal,
    BaselineTopologyReturn,
    BaselineTopologyRepair,
  };

  struct VerificationCompleted {
    bool success = false;
    VerificationPurpose purpose = VerificationPurpose::Initial;
    std::uint64_t generation = 0;
    std::optional<ActiveTopology> verified_topology;
    std::set<std::string> healthy_returns;
    bool virtual_settings_mismatch = false;
  };

  struct ResetCompleted {
    bool success = false;
    std::uint64_t generation = 0;
  };

  struct RefreshRateCompleted {
    bool success = false;
    std::string device_id;
    unsigned int numerator = 0;
    unsigned int denominator = 0;
    std::uint64_t generation = 0;
    std::uint64_t connection_epoch = 0;
    std::uint64_t request_id = 0;
  };

  struct RecoveryCompleted {
    bool success = false;
    std::optional<Snapshot> snapshot;
    bool display_may_have_changed = false;
    bool staged_state_reset_attempted = false;
    bool staged_state_reset_succeeded = false;
    std::uint64_t generation = 0;
  };

  struct RecoveryValidationCompleted {
    bool success = false;
    std::uint64_t generation = 0;
  };

  struct DisplayEventMessage {
    DisplayEvent event = DisplayEvent::DisplayChange;
    std::uint64_t generation = 0;
    /// Connection that owned the notification before debounce. Zero denotes
    /// restore-mode/autonomous ownership.
    std::uint64_t connection_epoch = 0;
  };

  struct HelperEventMessage {
    HelperEvent event = HelperEvent::HeartbeatTimeout;
    std::uint64_t generation = 0;
    /// Connection that was live when the watchdog fired. Zero denotes an
    /// autonomous/restore-mode event and is intentionally not connection
    /// scoped.
    std::uint64_t connection_epoch = 0;
  };

  using Message = std::variant<
    ApplyCommand,
    RevertCommand,
    DisarmCommand,
    ExportGoldenCommand,
    SnapshotCurrentCommand,
    RefreshRateCommand,
    ResetCommand,
    PingCommand,
    StopCommand,
    RecoveryStatusCommand,
    ApplyCompleted,
    VerificationCompleted,
    ResetCompleted,
    RefreshRateCompleted,
    RecoveryCompleted,
    RecoveryValidationCompleted,
    DisplayEventMessage,
    HelperEventMessage>;
}  // namespace display_helper::v2
