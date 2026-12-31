/**
 * @file tests/unit/test_display_helper_v2_state_machine.cpp
 * @brief Unit tests for display helper v2 state machine and operations.
 */
#if defined(_WIN32) || defined(SUNSHINE_TEST_PORTABLE_WINDOWS_TYPES)

  #include "../tests_common.h"
  #include "src/platform/windows/display_helper_v2/async_dispatcher.h"
  #include "src/platform/windows/display_helper_v2/operations.h"
  #include "src/platform/windows/display_helper_v2/enumeration_status.h"
  #include "src/platform/windows/display_helper_v2/runtime_support.h"
  #include "src/platform/windows/display_helper_v2/snapshot.h"
  #include "src/platform/windows/display_helper_v2/snapshot_codec.h"
  #include "src/platform/windows/display_helper_v2/state_machine.h"
  #include "src/platform/windows/display_helper_v2/topology_policy.h"

  #include <algorithm>
  #include <array>
  #include <deque>
  #include <map>
  #include <set>
  #include <stdexcept>
  #include <tuple>

namespace {
  class FakeClock final : public display_helper::v2::IClock {
  public:
    std::chrono::steady_clock::time_point now() override {
      return now_;
    }

    void sleep_for(std::chrono::milliseconds duration) override {
      now_ += duration;
    }

    void advance(std::chrono::milliseconds duration) {
      now_ += duration;
    }

  private:
    std::chrono::steady_clock::time_point now_ {std::chrono::steady_clock::now()};
  };

  class FakeDispatcher final : public display_helper::v2::IAsyncDispatcher {
  public:
    void dispatch_apply(
      const display_helper::v2::ApplyRequest &request,
      const display_helper::v2::CancellationToken &,
      std::chrono::milliseconds delay,
      bool reset_virtual_display,
      std::function<void(const display_helper::v2::ApplyOutcome &)> completion) override {
      apply_request = request;
      apply_delay = delay;
      apply_reset_virtual_display = reset_virtual_display;
      apply_completion = std::move(completion);
      apply_dispatch_count += 1;
    }

    void dispatch_verification(
      const display_helper::v2::ApplyRequest &request,
      const std::optional<display_helper::v2::ActiveTopology> &expected_topology,
      const std::optional<display_helper::v2::ResolvedConfigurationTarget> &resolved_target,
      const display_helper::v2::CancellationToken &,
      std::function<void(bool)> completion) override {
      verification_delay = std::chrono::milliseconds(0);
      verification_request = request;
      verification_topology = expected_topology;
      verification_target = resolved_target;
      verification_completion = std::move(completion);
      verification_dispatch_count += 1;
    }

    void dispatch_verification_after(
      const display_helper::v2::ApplyRequest &request,
      const std::optional<display_helper::v2::ActiveTopology> &expected_topology,
      const std::optional<display_helper::v2::ResolvedConfigurationTarget> &resolved_target,
      const display_helper::v2::CancellationToken &token,
      std::chrono::milliseconds delay,
      std::function<void(bool)> completion) override {
      dispatch_verification(request, expected_topology, resolved_target, token, std::move(completion));
      verification_delay = delay;
    }

    void dispatch_recovery(
      const display_helper::v2::CancellationToken &,
      std::chrono::milliseconds delay,
      std::function<void(const display_helper::v2::RecoveryOutcome &)> completion) override {
      recovery_delay = delay;
      recovery_completion = std::move(completion);
      recovery_dispatch_count += 1;
    }

    void dispatch_recovery_validation(
      const display_helper::v2::Snapshot &snapshot,
      const display_helper::v2::CancellationToken &,
      std::function<void(bool)> completion) override {
      recovery_validation_snapshot = snapshot;
      recovery_validation_completion = std::move(completion);
      recovery_validation_dispatch_count += 1;
    }

    void dispatch_reset_staged_apply_state(
      std::function<void(bool)> completion) override {
      reset_completion = std::move(completion);
      reset_dispatch_count += 1;
    }

    void dispatch_refresh_rate(
      std::string device_id,
      unsigned int numerator,
      unsigned int denominator,
      const display_helper::v2::CancellationToken &,
      std::function<void(bool)> completion) override {
      refresh_device_id = std::move(device_id);
      refresh_numerator = numerator;
      refresh_denominator = denominator;
      refresh_completion = std::move(completion);
      refresh_dispatch_count += 1;
    }

    display_helper::v2::ApplyRequest apply_request;
    std::chrono::milliseconds apply_delay {0};
    bool apply_reset_virtual_display = false;
    int apply_dispatch_count = 0;
    std::function<void(const display_helper::v2::ApplyOutcome &)> apply_completion;

    display_helper::v2::ApplyRequest verification_request;
    std::optional<display_helper::v2::ActiveTopology> verification_topology;
    std::optional<display_helper::v2::ResolvedConfigurationTarget> verification_target;
    std::chrono::milliseconds verification_delay {0};
    int verification_dispatch_count = 0;
    std::function<void(bool)> verification_completion;

    int recovery_dispatch_count = 0;
    std::chrono::milliseconds recovery_delay {0};
    std::function<void(const display_helper::v2::RecoveryOutcome &)> recovery_completion;

    display_helper::v2::Snapshot recovery_validation_snapshot;
    int recovery_validation_dispatch_count = 0;
    std::function<void(bool)> recovery_validation_completion;

    int reset_dispatch_count = 0;
    std::function<void(bool)> reset_completion;

    int refresh_dispatch_count = 0;
    std::string refresh_device_id;
    unsigned int refresh_numerator = 0;
    unsigned int refresh_denominator = 0;
    std::function<void(bool)> refresh_completion;
  };

  class FakeTaskManager final : public display_helper::v2::IScheduledTaskManager {
  public:
    bool create_restore_task(const std::wstring &) override {
      created += 1;
      return true;
    }

    bool delete_restore_task() override {
      deleted += 1;
      return true;
    }

    bool is_task_present() override {
      return created > deleted;
    }

    int created = 0;
    int deleted = 0;
  };

  class FakeWorkarounds final : public display_helper::v2::IPlatformWorkarounds {
  public:
    void blank_hdr_states(std::chrono::milliseconds delay) override {
      blank_calls += 1;
      last_delay = delay;
    }

    void clear_pending_hdr_blank() override {
      clear_blank_calls += 1;
    }

    void refresh_shell() override {
      refresh_calls += 1;
    }

    int blank_calls = 0;
    int clear_blank_calls = 0;
    int refresh_calls = 0;
    std::chrono::milliseconds last_delay {0};
  };

  class FakeVirtualDisplayDriver final : public display_helper::v2::IVirtualDisplayDriver {
  public:
    bool disable() override {
      disabled = true;
      return true;
    }

    bool enable() override {
      enabled = true;
      return true;
    }

    bool is_available() override {
      return available;
    }

    std::string device_id() override {
      ++device_id_calls;
      return current_device_id;
    }

    bool available = true;
    bool disabled = false;
    bool enabled = false;
    std::string current_device_id {"virtual"};
    int device_id_calls = 0;
  };

  class FakeDisplaySettings final : public display_helper::v2::IDisplaySettings {
  public:
    display_helper::v2::ApplyStatus apply(const display_device::SingleDisplayConfiguration &) override {
      return apply_status;
    }

    display_helper::v2::ApplyStatus apply_topology(const display_device::ActiveTopology &requested) override {
      if (enact_restore && topology_status == display_helper::v2::ApplyStatus::Ok) {
        topology = requested;
        for (auto &device : devices) {
          const bool selected = std::any_of(requested.begin(), requested.end(), [&](const auto &group) {
            return std::find(group.begin(), group.end(), device.m_device_id) != group.end();
          });
          if (selected) {
            device.m_info = display_device::EnumeratedDevice::Info {};
            device.m_display_name = "\\\\.\\RESTORED";
          }
        }
      }
      return topology_status;
    }

    display_device::EnumeratedDeviceList enumerate(display_device::DeviceEnumerationDetail) override {
      if (query_display_config_unavailable) {
        return {};
      }
      if (throw_enumeration) {
        throw std::runtime_error("transient display query failure");
      }
      return devices;
    }

    std::optional<display_device::EnumeratedDeviceList> try_enumerate(
      display_device::DeviceEnumerationDetail detail) override {
      ++checked_enumerations;
      if (query_display_config_unavailable || path_mapping_incomplete) {
        return std::nullopt;
      }
      return enumerate(detail);
    }

    display_device::ActiveTopology capture_topology() override {
      return topology;
    }

    bool validate_topology(const display_device::ActiveTopology &topology_input) override {
      return valid_topology_ids.count(extract_id(topology_input)) > 0;
    }

    display_device::DisplaySettingsSnapshot capture_snapshot() override {
      return snapshot;
    }

    bool apply_snapshot(const display_device::DisplaySettingsSnapshot &snapshot_input) override {
      apply_snapshot_calls += 1;
      const bool applied = apply_snapshot_ids.count(extract_id(snapshot_input.m_topology)) > 0;
      if (applied && enact_restore) {
        snapshot = snapshot_input;
      }
      return applied;
    }

    bool snapshot_matches_current(const display_device::DisplaySettingsSnapshot &snapshot_input) override {
      if (requested_field_validation) {
        return display_helper::v2::codec::recovery_snapshot_matches(snapshot, snapshot_input);
      }
      if (enact_restore) {
        return display_helper::v2::topology::equal_snapshot(snapshot_input, snapshot);
      }
      const auto id = extract_id(snapshot_input.m_topology);
      auto &calls = match_calls[id];
      if (calls < static_cast<int>(match_sequence[id].size())) {
        return match_sequence[id][calls++];
      }
      return false;
    }

    bool configuration_matches(const display_device::SingleDisplayConfiguration &) override {
      return configuration_matches_result;
    }

    bool set_display_origin(const std::string &, const display_device::Point &) override {
      return true;
    }

    bool is_topology_same(const display_device::ActiveTopology &expected, const display_device::ActiveTopology &actual) override {
      return (enact_restore || enforce_topology_equality) ? expected == actual : topology_same_result;
    }

    static std::string extract_id(const display_device::ActiveTopology &topology_input) {
      if (!topology_input.empty() && !topology_input.front().empty()) {
        return topology_input.front().front();
      }
      return {};
    }

    display_helper::v2::ApplyStatus apply_status = display_helper::v2::ApplyStatus::Ok;
    display_helper::v2::ApplyStatus topology_status = display_helper::v2::ApplyStatus::Ok;
    display_device::EnumeratedDeviceList devices;
    display_device::ActiveTopology topology;
    std::set<std::string> valid_topology_ids;
    std::set<std::string> apply_snapshot_ids;
    std::map<std::string, std::vector<bool>> match_sequence;
    std::map<std::string, int> match_calls;
    display_device::DisplaySettingsSnapshot snapshot;
    bool configuration_matches_result = true;
    bool topology_same_result = true;
    bool enforce_topology_equality = false;
    bool throw_enumeration = false;
    bool query_display_config_unavailable = false;
    bool path_mapping_incomplete = false;
    bool enact_restore = false;
    bool requested_field_validation = false;
    int apply_snapshot_calls = 0;
    int checked_enumerations = 0;
  };

  display_device::DisplaySettingsSnapshot make_snapshot(const std::string &id) {
    display_device::DisplaySettingsSnapshot snapshot;
    snapshot.m_topology.push_back({id});
    snapshot.m_modes[id] = display_device::DisplayMode {
      display_device::Resolution {1920, 1080},
      display_device::Rational {60, 1}
    };
    snapshot.m_hdr_states[id] = std::nullopt;
    snapshot.m_origins[id] = display_device::Point {0, 0};
    return snapshot;
  }

  struct StateMachineHarness {
    FakeClock clock;
    display_helper::v2::ApplyPolicy policy {clock};
    FakeDispatcher dispatcher;
    FakeVirtualDisplayDriver virtual_display;
    FakeDisplaySettings display_settings;
    display_helper::v2::SnapshotService snapshot_service {display_settings};
    display_helper::v2::InMemorySnapshotStorage storage;
    display_helper::v2::SnapshotPersistence snapshot_persistence {storage};
    FakeWorkarounds workarounds;
    FakeTaskManager task_manager;
    display_helper::v2::HeartbeatMonitor heartbeat {clock};
    display_helper::v2::CancellationSource cancellation;
    display_helper::v2::InMemoryTextStorage golden_status_storage;
    display_helper::v2::GoldenHealth golden_health {golden_status_storage, {}};
    display_helper::v2::RestoreState restore_state;
    std::deque<display_helper::v2::Message> messages;
    std::optional<display_helper::v2::ApplyStatus> apply_result;
    int apply_result_count = 0;
    std::optional<bool> verification_result;
    int verification_result_count = 0;
    std::vector<std::string> result_events;
    bool shell_refresh_dispatched_before_verification_result = false;
    std::optional<bool> snapshot_result;
    std::optional<bool> refresh_result;
    std::optional<int> exit_code;

    display_helper::v2::SystemPorts system_ports {workarounds, task_manager, heartbeat, clock, cancellation};
    display_helper::v2::ApplyPipeline apply_pipeline {
      dispatcher,
      policy,
      system_ports,
      [this](display_helper::v2::Message message) { messages.push_back(std::move(message)); }
    };
    display_helper::v2::RecoveryPipeline recovery_pipeline {
      dispatcher,
      system_ports,
      [this](display_helper::v2::Message message) { messages.push_back(std::move(message)); }
    };
    display_helper::v2::SnapshotLedger snapshot_ledger {snapshot_service, snapshot_persistence, clock};

    display_helper::v2::StateMachine state_machine {
      apply_pipeline,
      recovery_pipeline,
      snapshot_ledger,
      system_ports,
      virtual_display,
      golden_health,
      restore_state
    };

    void seed_current_snapshot(const std::string &id = "seed") {
      display_device::DisplaySettingsSnapshot snapshot;
      snapshot.m_topology.push_back({id});
      snapshot.m_modes[id] = display_device::DisplayMode {};
      snapshot.m_hdr_states[id] = std::nullopt;
      ASSERT_TRUE(storage.save(display_helper::v2::SnapshotTier::Current, snapshot));
    }

    void add_active_device(const std::string &id) {
      display_device::EnumeratedDevice device;
      device.m_device_id = id;
      device.m_display_name = "\\\\.\\DISPLAY_" + id;
      device.m_friendly_name = "Fake Monitor";
      device.m_info = display_device::EnumeratedDevice::Info {};
      display_settings.devices.push_back(std::move(device));
    }

    void add_inactive_device(const std::string &id) {
      display_device::EnumeratedDevice device;
      device.m_device_id = id;
      device.m_friendly_name = "Fake sleeping monitor";
      display_settings.devices.push_back(std::move(device));
    }

    StateMachineHarness() {
      state_machine.set_apply_result_callback([this](display_helper::v2::ApplyStatus status, std::uint64_t, std::uint64_t) {
        apply_result = status;
        ++apply_result_count;
        result_events.emplace_back("apply");
      });
      state_machine.set_verification_result_callback([this](bool success, std::uint64_t, std::uint64_t) {
        shell_refresh_dispatched_before_verification_result = workarounds.refresh_calls > 0;
        verification_result = success;
        ++verification_result_count;
        result_events.emplace_back("verification");
      });
      state_machine.set_snapshot_result_callback([this](bool success, std::uint64_t, std::uint64_t) {
        snapshot_result = success;
      });
      state_machine.set_refresh_rate_result_callback([this](bool success, std::uint64_t, std::uint64_t) {
        refresh_result = success;
      });
      state_machine.set_exit_callback([this](int code) {
        exit_code = code;
      });
    }

    void drain_messages() {
      while (!messages.empty()) {
        auto message = std::move(messages.front());
        messages.pop_front();
        state_machine.handle_message(message);
      }
    }
  };
}  // namespace

TEST(DisplayHelperV2Debounce, CoalescesUntilDelay) {
  display_helper::v2::DebouncedTrigger debouncer(std::chrono::milliseconds(500));
  auto start = std::chrono::steady_clock::now();

  debouncer.notify(start);
  EXPECT_FALSE(debouncer.should_fire(start));
  EXPECT_FALSE(debouncer.should_fire(start + std::chrono::milliseconds(250)));
  EXPECT_TRUE(debouncer.should_fire(start + std::chrono::milliseconds(500)));
  EXPECT_FALSE(debouncer.pending());
}

TEST(DisplayHelperV2Debounce, RetainsNotificationGenerationUntilDue) {
  display_helper::v2::DebouncedTrigger debouncer(std::chrono::milliseconds(500));
  const auto start = std::chrono::steady_clock::now();

  debouncer.notify(start, 42);
  EXPECT_FALSE(debouncer.take_if_due(start + std::chrono::milliseconds(499)).has_value());

  const auto ticket = debouncer.take_if_due(start + std::chrono::milliseconds(500));
  ASSERT_TRUE(ticket.has_value());
  EXPECT_EQ(ticket->generation, 42u);
}

TEST(DisplayHelperV2Debounce, RetainsDeviceIdentitySignalAcrossGenericBurst) {
  display_helper::v2::DebouncedTrigger debouncer(std::chrono::milliseconds(500));
  const auto start = std::chrono::steady_clock::now();

  debouncer.notify(start, 42, 7, display_helper::v2::DisplayEvent::DeviceArrival);
  debouncer.notify(
    start + std::chrono::milliseconds(100),
    42,
    7,
    display_helper::v2::DisplayEvent::DisplayChange);

  const auto ticket = debouncer.take_if_due(start + std::chrono::milliseconds(600));
  ASSERT_TRUE(ticket);
  EXPECT_EQ(ticket->generation, 42u);
  EXPECT_EQ(ticket->connection_epoch, 7u);
  EXPECT_EQ(ticket->event, display_helper::v2::DisplayEvent::DeviceArrival);
}

TEST(DisplayHelperV2Debounce, RetainsResumeAcrossTopologyNotificationsFromSameOwner) {
  using namespace display_helper::v2;
  DebouncedTrigger debounce(std::chrono::milliseconds(500));
  const auto start = std::chrono::steady_clock::now();
  for (const auto generation : {42u, 43u}) {
    debounce.notify(start, 42, 7, DisplayEvent::PowerResume);
    debounce.notify(start, generation, 7, DisplayEvent::DeviceArrival);
    const auto ticket = debounce.take_if_due(start + std::chrono::milliseconds(500));
    ASSERT_TRUE(ticket);
    EXPECT_EQ(ticket->event, DisplayEvent::DeviceArrival);
    EXPECT_EQ(ticket->generation, generation);
    EXPECT_EQ(ticket->power_resume, generation == 42u);
  }
}

TEST(DisplayHelperV2Heartbeat, TriggersTimeoutWhenArmed) {
  FakeClock clock;
  display_helper::v2::HeartbeatMonitor monitor(clock);

  monitor.arm();
  clock.advance(std::chrono::seconds(31));
  // v1 waits through an optional start window, a missed-ping window, and a
  // reconnection grace window before it restores a display.
  EXPECT_FALSE(monitor.check_timeout());
  clock.advance(std::chrono::seconds(119));
  EXPECT_FALSE(monitor.check_timeout());
  clock.advance(std::chrono::seconds(1));
  EXPECT_TRUE(monitor.check_timeout());
  EXPECT_FALSE(monitor.check_timeout());
}

TEST(DisplayHelperV2Heartbeat, PingCancelsPendingRecoveryGrace) {
  FakeClock clock;
  display_helper::v2::HeartbeatMonitor monitor(clock);

  monitor.arm();
  clock.advance(std::chrono::seconds(31));
  EXPECT_FALSE(monitor.check_timeout());
  monitor.record_ping();
  clock.advance(std::chrono::minutes(3));
  EXPECT_FALSE(monitor.check_timeout());
}

TEST(DisplayHelperV2Heartbeat, IgnoresTimeoutWhenDisarmed) {
  FakeClock clock;
  display_helper::v2::HeartbeatMonitor monitor(clock);

  clock.advance(std::chrono::seconds(40));
  EXPECT_FALSE(monitor.check_timeout());
}

TEST(DisplayHelperV2StateMachine, ApplyTransitionsAndVerifies) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::InProgress);
  EXPECT_EQ(harness.task_manager.created, 0);
  ASSERT_TRUE(harness.dispatcher.apply_completion);

  display_helper::v2::ApplyOutcome outcome;
  outcome.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(outcome);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Verification);
  EXPECT_EQ(harness.task_manager.created, 1);
  ASSERT_TRUE(harness.dispatcher.verification_completion);
  EXPECT_FALSE(harness.apply_result.has_value());
  EXPECT_FALSE(harness.verification_result.has_value());

  harness.dispatcher.verification_completion(true);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
  ASSERT_TRUE(harness.verification_result.has_value());
  EXPECT_TRUE(harness.verification_result.value());
  EXPECT_TRUE(harness.shell_refresh_dispatched_before_verification_result);
  EXPECT_TRUE(harness.state_machine.recovery_armed());
  EXPECT_EQ(harness.dispatcher.reset_dispatch_count, 0);
  EXPECT_EQ(harness.workarounds.refresh_calls, 1);
  EXPECT_EQ(harness.workarounds.blank_calls, 0);
  ASSERT_TRUE(harness.apply_result.has_value());
  EXPECT_EQ(harness.apply_result, display_helper::v2::ApplyStatus::Ok);
  EXPECT_EQ(harness.result_events, (std::vector<std::string> {"apply", "verification"}));
}

TEST(DisplayHelperV2StateMachine, IgnoresCommandsFromRetiredConnectionEpoch) {
  StateMachineHarness harness;
  std::uint64_t active_connection_epoch = 2;
  harness.state_machine.set_connection_epoch_provider([&] {
    return active_connection_epoch;
  });

  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
    1,
  });

  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 0);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
    active_connection_epoch,
  });

  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::InProgress);
}

TEST(DisplayHelperV2StateMachine, IgnoresDebouncedDisplayEventFromRetiredConnectionEpoch) {
  StateMachineHarness harness;
  std::uint64_t active_connection_epoch = 1;
  harness.state_machine.set_connection_epoch_provider([&] {
    return active_connection_epoch;
  });

  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "virtual_old";
  request.virtual_layout = "extended";
  harness.virtual_display.current_device_id = "virtual_old";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
    1,
  });
  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();

  const int apply_dispatches_before = harness.dispatcher.apply_dispatch_count;
  active_connection_epoch = 2;
  harness.virtual_display.current_device_id = "virtual_new";
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    .event = display_helper::v2::DisplayEvent::DeviceArrival,
    .generation = harness.cancellation.current_generation(),
    .connection_epoch = 1,
  });

  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, apply_dispatches_before);
  EXPECT_EQ(harness.virtual_display.device_id_calls, 0);
}

TEST(DisplayHelperV2StateMachine, IgnoresStaleDisconnectAndHeartbeatRecoverySignals) {
  StateMachineHarness harness;
  harness.seed_current_snapshot();
  std::uint64_t active_connection_epoch = 1;
  harness.state_machine.set_connection_epoch_provider([&] {
    return active_connection_epoch;
  });

  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
    active_connection_epoch,
  });
  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  ASSERT_TRUE(harness.dispatcher.verification_completion);
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();
  ASSERT_TRUE(harness.state_machine.recovery_armed());

  active_connection_epoch = 2;
  display_helper::v2::RevertCommand stale_disconnect {harness.cancellation.current_generation()};
  stale_disconnect.connection_epoch = 1;
  stale_disconnect.from_disconnect = true;
  harness.state_machine.handle_message(stale_disconnect);
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 0);

  harness.state_machine.handle_message(display_helper::v2::HelperEventMessage {
    .event = display_helper::v2::HelperEvent::HeartbeatTimeout,
    .generation = harness.cancellation.current_generation(),
    .connection_epoch = 1,
  });
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 0);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
}

TEST(DisplayHelperV2StateMachine, RecentApplyDefersAutonomousDisconnectRecovery) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });

  EXPECT_TRUE(harness.state_machine.should_defer_disconnect_recovery());
  harness.clock.advance(std::chrono::milliseconds(5001));
  EXPECT_FALSE(harness.state_machine.should_defer_disconnect_recovery());

  // A direct REVERT is never treated as transient startup churn, even if it
  // arrives while the APPLY worker is still fenced.
  harness.state_machine.handle_message(display_helper::v2::RevertCommand {
    harness.cancellation.current_generation(),
  });
  EXPECT_FALSE(harness.state_machine.should_defer_disconnect_recovery());
}

TEST(DisplayHelperV2StateMachine, RecentApplyWithRestoreDisabledUsesNormalDisconnectPolicy) {
  StateMachineHarness harness;
  harness.seed_current_snapshot();

  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.restore_on_disconnect = false;
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });

  // v1 only keeps a broken recent APPLY alive for settling when the session
  // opted into restore-on-disconnect.  Policy=false must not issue the extra
  // 250/750ms modesets after its pipe disappears.
  EXPECT_FALSE(harness.state_machine.should_defer_disconnect_recovery());
  EXPECT_FALSE(harness.state_machine.begin_transient_disconnect_settlement());
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);

  display_helper::v2::RevertCommand disconnect {harness.cancellation.current_generation()};
  disconnect.from_disconnect = true;
  harness.state_machine.handle_message(disconnect);

  display_helper::v2::ApplyOutcome cancelled;
  cancelled.status = display_helper::v2::ApplyStatus::Fatal;
  harness.dispatcher.apply_completion(cancelled);
  harness.drain_messages();

  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 0);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
}

TEST(DisplayHelperV2StateMachine, RecentDisconnectVerifiesBeforeEachBoundedSettlingRepair) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });

  ASSERT_TRUE(harness.state_machine.begin_transient_disconnect_settlement());

  display_helper::v2::ApplyOutcome failed;
  failed.status = display_helper::v2::ApplyStatus::Fatal;
  harness.dispatcher.apply_completion(failed);
  harness.drain_messages();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 1);
  EXPECT_EQ(harness.dispatcher.verification_delay, std::chrono::milliseconds(250));

  // v1 checks the live topology first. Only a failed check repairs it, and
  // that repair is immediate rather than another delayed blind modeset.
  harness.dispatcher.verification_completion(false);
  harness.drain_messages();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  EXPECT_EQ(harness.dispatcher.apply_delay, std::chrono::milliseconds(0));
  EXPECT_TRUE(harness.dispatcher.apply_request.settings_only_repair);

  harness.dispatcher.apply_completion(failed);
  harness.drain_messages();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 2);
  EXPECT_EQ(harness.dispatcher.verification_delay, std::chrono::milliseconds(750));

  harness.dispatcher.verification_completion(false);
  harness.drain_messages();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 3);
  EXPECT_TRUE(harness.dispatcher.apply_request.settings_only_repair);

  harness.dispatcher.apply_completion(failed);
  harness.drain_messages();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 3);
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 0);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
}

TEST(DisplayHelperV2StateMachine, RecentDisconnectWithStickyStateAvoidsExtraRepair) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });
  ASSERT_TRUE(harness.state_machine.begin_transient_disconnect_settlement());

  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  ASSERT_TRUE(harness.dispatcher.verification_completion);

  // The initial response gate still runs, but the normal 750ms post-apply
  // check is replaced by the disconnect-specific 250ms health check.
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 2);
  EXPECT_EQ(harness.dispatcher.verification_delay, std::chrono::milliseconds(250));
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Verification);

  harness.dispatcher.verification_completion(true);
  harness.drain_messages();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
}

TEST(DisplayHelperV2StateMachine, AdmissionNeverQueuesHdrMutationAfterVerification) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.hdr_blank = true;

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});
  display_helper::v2::ApplyOutcome outcome;
  outcome.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(outcome);
  harness.drain_messages();
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();

  EXPECT_EQ(harness.workarounds.blank_calls, 0);
  EXPECT_TRUE(harness.dispatcher.apply_request.hdr_blank);

  request.hdr_blank = false;
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});
  harness.dispatcher.apply_completion(outcome);
  harness.drain_messages();
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();

  EXPECT_EQ(harness.workarounds.blank_calls, 0);
  EXPECT_FALSE(harness.dispatcher.apply_request.hdr_blank);
  EXPECT_EQ(harness.workarounds.clear_blank_calls, 2);
}

TEST(DisplayHelperV2StateMachine, RetryableApplyReportsWithoutBlindMutationRetry) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});

  display_helper::v2::ApplyOutcome outcome;
  outcome.status = display_helper::v2::ApplyStatus::Retryable;
  harness.dispatcher.apply_completion(outcome);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  ASSERT_TRUE(harness.apply_result.has_value());
  EXPECT_EQ(*harness.apply_result, display_helper::v2::ApplyStatus::Retryable);
}

TEST(DisplayHelperV2StateMachine, NewApplySupersedesDeferredRevert) {
  StateMachineHarness harness;
  harness.seed_current_snapshot();

  display_helper::v2::ApplyRequest first_request;
  first_request.configuration = display_device::SingleDisplayConfiguration {};
  first_request.configuration->m_device_id = "first";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    first_request,
    harness.cancellation.current_generation(),
  });
  ASSERT_TRUE(harness.dispatcher.apply_completion);

  // A disconnect/revert reaches the mutation fence first, then a fast new
  // session starts before the cancelled APPLY reports completion. The newest
  // session intent must win; running the queued REVERT first would restore the
  // desktop and impose its full grace window before this APPLY.
  harness.state_machine.handle_message(display_helper::v2::RevertCommand {
    harness.cancellation.current_generation(),
  });

  display_helper::v2::ApplyRequest replacement_request;
  replacement_request.configuration = display_device::SingleDisplayConfiguration {};
  replacement_request.configuration->m_device_id = "replacement";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    replacement_request,
    harness.cancellation.current_generation(),
  });

  display_helper::v2::ApplyOutcome cancelled;
  cancelled.status = display_helper::v2::ApplyStatus::Fatal;
  harness.dispatcher.apply_completion(cancelled);
  harness.drain_messages();

  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 0);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  ASSERT_TRUE(harness.dispatcher.apply_request.configuration);
  EXPECT_EQ(harness.dispatcher.apply_request.configuration->m_device_id, "replacement");
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::InProgress);
}

TEST(DisplayHelperV2StateMachine, RetiredDeferredApplyCannotSuppressActiveCompletion) {
  StateMachineHarness harness;
  std::uint64_t active_connection_epoch = 1;
  harness.state_machine.set_connection_epoch_provider([&] {
    return active_connection_epoch;
  });

  display_helper::v2::ApplyRequest first;
  first.configuration = display_device::SingleDisplayConfiguration {};
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    first,
    harness.cancellation.current_generation(),
    1,
  });

  display_helper::v2::ApplyRequest deferred;
  deferred.configuration = display_device::SingleDisplayConfiguration {};
  deferred.configuration->m_device_id = "retired";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    deferred,
    harness.cancellation.current_generation(),
    1,
  });
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 1);

  active_connection_epoch = 2;
  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();

  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Verification);
  ASSERT_TRUE(harness.dispatcher.verification_completion);
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
}

TEST(DisplayHelperV2StateMachine, DeferredApplyRetiringDuringDrainCannotWedgeActiveCompletion) {
  StateMachineHarness harness;
  bool retire_during_completion = false;
  int completion_epoch_checks = 0;
  harness.state_machine.set_connection_epoch_provider([&] {
    if (!retire_during_completion) {
      return std::uint64_t {1};
    }
    return ++completion_epoch_checks == 1 ? std::uint64_t {1} : std::uint64_t {2};
  });

  display_helper::v2::ApplyRequest first;
  first.configuration = display_device::SingleDisplayConfiguration {};
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    first,
    harness.cancellation.current_generation(),
    1,
  });

  display_helper::v2::ApplyRequest deferred;
  deferred.configuration = display_device::SingleDisplayConfiguration {};
  deferred.configuration->m_device_id = "retiring";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    deferred,
    harness.cancellation.current_generation(),
    1,
  });

  retire_during_completion = true;
  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();

  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Verification);
  ASSERT_TRUE(harness.dispatcher.verification_completion);
}

TEST(DisplayHelperV2StateMachine, ExplicitDeferredApplyWinsOverAutonomousIdentityRepair) {
  StateMachineHarness harness;
  std::uint64_t active_connection_epoch = 1;
  harness.state_machine.set_connection_epoch_provider([&] {
    return active_connection_epoch;
  });

  display_helper::v2::ApplyRequest first;
  first.configuration = display_device::SingleDisplayConfiguration {};
  first.configuration->m_device_id = "virtual_old";
  first.virtual_layout = "extended";
  harness.virtual_display.current_device_id = "virtual_old";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    first,
    harness.cancellation.current_generation(),
    1,
  });

  active_connection_epoch = 2;
  display_helper::v2::ApplyRequest replacement;
  replacement.configuration = display_device::SingleDisplayConfiguration {};
  replacement.configuration->m_device_id = "client_replacement";
  replacement.virtual_layout = "extended";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    replacement,
    harness.cancellation.current_generation(),
    2,
  });

  harness.virtual_display.current_device_id = "event_replacement";
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    .event = display_helper::v2::DisplayEvent::DeviceArrival,
    .generation = harness.cancellation.current_generation(),
    .connection_epoch = 2,
  });
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 1);

  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();

  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  ASSERT_TRUE(harness.dispatcher.apply_request.configuration);
  EXPECT_EQ(harness.dispatcher.apply_request.configuration->m_device_id, "client_replacement");
}

TEST(DisplayHelperV2StateMachine, ResetBarrierSuppressesCompletedApplyBeforeReplacement) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest first;
  first.configuration = display_device::SingleDisplayConfiguration {};
  first.configuration->m_device_id = "first";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    first,
    harness.cancellation.current_generation(),
  });

  harness.state_machine.handle_message(display_helper::v2::ResetCommand {
    harness.cancellation.current_generation(),
  });
  display_helper::v2::ApplyRequest replacement;
  replacement.configuration = display_device::SingleDisplayConfiguration {};
  replacement.configuration->m_device_id = "replacement";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    replacement,
    harness.cancellation.current_generation(),
  });

  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();

  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 0);
  EXPECT_EQ(harness.apply_result_count, 0);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  ASSERT_TRUE(harness.dispatcher.reset_completion);

  harness.dispatcher.reset_completion(true);
  harness.drain_messages();

  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 0);
  ASSERT_TRUE(harness.dispatcher.apply_request.configuration);
  EXPECT_EQ(harness.dispatcher.apply_request.configuration->m_device_id, "replacement");
}

TEST(DisplayHelperV2StateMachine, ResetBarrierResumesHeldCompletionIfReplacementRetires) {
  StateMachineHarness harness;
  std::uint64_t active_connection_epoch = 1;
  harness.state_machine.set_connection_epoch_provider([&] {
    return active_connection_epoch;
  });

  display_helper::v2::ApplyRequest first;
  first.configuration = display_device::SingleDisplayConfiguration {};
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    first,
    harness.cancellation.current_generation(),
    1,
  });
  harness.state_machine.handle_message(display_helper::v2::ResetCommand {
    harness.cancellation.current_generation(),
    1,
  });

  display_helper::v2::ApplyRequest replacement;
  replacement.configuration = display_device::SingleDisplayConfiguration {};
  replacement.configuration->m_device_id = "retiring";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    replacement,
    harness.cancellation.current_generation(),
    1,
  });

  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  ASSERT_TRUE(harness.dispatcher.reset_completion);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 0);

  active_connection_epoch = 2;
  harness.dispatcher.reset_completion(true);
  harness.drain_messages();

  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Verification);
  ASSERT_TRUE(harness.dispatcher.verification_completion);
}

TEST(DisplayHelperV2StateMachine, DeferredApplySurvivesHeartbeatAfterSupersedingExplicitRevert) {
  StateMachineHarness harness;
  harness.seed_current_snapshot();

  display_helper::v2::ApplyRequest established;
  established.configuration = display_device::SingleDisplayConfiguration {};
  established.configuration->m_device_id = "ESTABLISHED";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    established,
    harness.cancellation.current_generation(),
  });
  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  ASSERT_TRUE(harness.dispatcher.verification_completion);
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();
  ASSERT_TRUE(harness.state_machine.recovery_armed());

  display_helper::v2::ApplyRequest in_flight;
  in_flight.configuration = display_device::SingleDisplayConfiguration {};
  in_flight.configuration->m_device_id = "IN_FLIGHT";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    in_flight,
    harness.cancellation.current_generation(),
  });

  // An explicit REVERT latches durable recovery intent, but a later APPLY is
  // the newest session target even though it must wait for the current worker.
  harness.state_machine.handle_message(display_helper::v2::RevertCommand {
    harness.cancellation.current_generation(),
  });
  display_helper::v2::ApplyRequest replacement;
  replacement.configuration = display_device::SingleDisplayConfiguration {};
  replacement.configuration->m_device_id = "REPLACEMENT";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    replacement,
    harness.cancellation.current_generation(),
  });

  harness.state_machine.handle_message(display_helper::v2::HelperEventMessage {
    .event = display_helper::v2::HelperEvent::HeartbeatTimeout,
    .generation = harness.cancellation.current_generation(),
  });

  // The heartbeat is autonomous policy. It must leave the queued newest APPLY
  // intact instead of replacing it with a DISARM or recovery command.
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();

  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 0);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 3);
  ASSERT_TRUE(harness.dispatcher.apply_request.configuration);
  EXPECT_EQ(harness.dispatcher.apply_request.configuration->m_device_id, "REPLACEMENT");
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::InProgress);
}

TEST(DisplayHelperV2StateMachine, VirtualHdrStateFailureFallsBackOnceToSdrAndVerifies) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "virtual";
  request.configuration->m_device_prep = display_device::SingleDisplayConfiguration::DevicePreparation::EnsureOnlyDisplay;
  request.configuration->m_hdr_state = display_device::HdrState::Enabled;
  request.topology = display_device::ActiveTopology {{"virtual"}};
  request.monitor_positions.emplace_back("physical", display_device::Point {32, 64});
  request.refresh_rate_overrides.emplace_back("physical", std::pair<unsigned int, unsigned int> {120, 1});
  request.hdr_blank = true;
  request.prefer_golden_first = true;
  request.restore_on_disconnect = false;
  request.omit_final_initial_hdr_reapply = true;
  request.virtual_layout = "extended";
  request.snapshot_exclusions = std::vector<std::string> {"virtual"};
  request.request_id = 42;

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  const auto original_request = harness.dispatcher.apply_request;

  display_helper::v2::ApplyOutcome hdr_failed;
  hdr_failed.status = display_helper::v2::ApplyStatus::HdrStateFailed;
  hdr_failed.virtual_display_requested = true;
  hdr_failed.display_may_have_changed = true;

  harness.dispatcher.apply_completion(hdr_failed);
  harness.drain_messages();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  EXPECT_EQ(harness.dispatcher.apply_delay, std::chrono::milliseconds(0));
  ASSERT_TRUE(harness.dispatcher.apply_request.configuration);
  EXPECT_TRUE(harness.dispatcher.apply_request.settings_only_repair);
  EXPECT_EQ(harness.dispatcher.apply_request.configuration->m_hdr_state, display_device::HdrState::Disabled);
  EXPECT_EQ(harness.dispatcher.apply_request.configuration->m_device_id, original_request.configuration->m_device_id);
  EXPECT_EQ(harness.dispatcher.apply_request.configuration->m_device_prep, original_request.configuration->m_device_prep);
  EXPECT_EQ(harness.dispatcher.apply_request.configuration->m_resolution.has_value(), original_request.configuration->m_resolution.has_value());
  EXPECT_EQ(harness.dispatcher.apply_request.configuration->m_refresh_rate.has_value(), original_request.configuration->m_refresh_rate.has_value());
  EXPECT_EQ(harness.dispatcher.apply_request.topology, original_request.topology);
  ASSERT_EQ(harness.dispatcher.apply_request.monitor_positions.size(), original_request.monitor_positions.size());
  EXPECT_EQ(harness.dispatcher.apply_request.monitor_positions.front().first, original_request.monitor_positions.front().first);
  EXPECT_EQ(harness.dispatcher.apply_request.monitor_positions.front().second.m_x, original_request.monitor_positions.front().second.m_x);
  EXPECT_EQ(harness.dispatcher.apply_request.monitor_positions.front().second.m_y, original_request.monitor_positions.front().second.m_y);
  EXPECT_EQ(harness.dispatcher.apply_request.refresh_rate_overrides, original_request.refresh_rate_overrides);
  EXPECT_EQ(harness.dispatcher.apply_request.hdr_blank, original_request.hdr_blank);
  EXPECT_EQ(harness.dispatcher.apply_request.prefer_golden_first, original_request.prefer_golden_first);
  EXPECT_EQ(harness.dispatcher.apply_request.restore_on_disconnect, original_request.restore_on_disconnect);
  EXPECT_EQ(harness.dispatcher.apply_request.omit_final_initial_hdr_reapply, original_request.omit_final_initial_hdr_reapply);
  EXPECT_EQ(harness.dispatcher.apply_request.virtual_layout, original_request.virtual_layout);
  EXPECT_EQ(harness.dispatcher.apply_request.snapshot_exclusions, original_request.snapshot_exclusions);
  EXPECT_EQ(harness.dispatcher.apply_request.request_id, original_request.request_id);
  EXPECT_EQ(harness.apply_result_count, 0);
  EXPECT_EQ(harness.verification_result_count, 0);

  display_helper::v2::ApplyOutcome sdr_applied;
  sdr_applied.status = display_helper::v2::ApplyStatus::Ok;
  sdr_applied.virtual_display_requested = true;
  sdr_applied.display_may_have_changed = true;
  harness.dispatcher.apply_completion(sdr_applied);
  harness.drain_messages();
  ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::Verification);
  ASSERT_TRUE(harness.dispatcher.verification_completion);
  EXPECT_EQ(harness.apply_result_count, 0);
  EXPECT_EQ(harness.verification_result_count, 0);

  harness.dispatcher.verification_completion(true);
  harness.drain_messages();
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);
  EXPECT_TRUE(harness.state_machine.recovery_armed());
  EXPECT_EQ(harness.apply_result_count, 1);
  EXPECT_EQ(harness.verification_result_count, 1);
  ASSERT_TRUE(harness.verification_result);
  EXPECT_TRUE(*harness.verification_result);
}

TEST(DisplayHelperV2StateMachine, PhysicalHdrStateFailureReportsWithoutRetryOrSdrFallback) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "physical";
  request.configuration->m_hdr_state = display_device::HdrState::Enabled;

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });

  display_helper::v2::ApplyOutcome hdr_failed;
  hdr_failed.status = display_helper::v2::ApplyStatus::HdrStateFailed;
  harness.dispatcher.apply_completion(hdr_failed);
  harness.drain_messages();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
  EXPECT_EQ(harness.apply_result_count, 1);
  ASSERT_TRUE(harness.apply_result);
  EXPECT_EQ(*harness.apply_result, display_helper::v2::ApplyStatus::HdrStateFailed);
  EXPECT_EQ(harness.verification_result_count, 1);
  ASSERT_TRUE(harness.verification_result);
  EXPECT_FALSE(*harness.verification_result);
}

TEST(DisplayHelperV2StateMachine, GenericVirtualFailureDoesNotMasqueradeAsHdrFallback) {
  for (const auto status : {display_helper::v2::ApplyStatus::Retryable, display_helper::v2::ApplyStatus::VerificationFailed}) {
    SCOPED_TRACE(static_cast<int>(status));
    StateMachineHarness harness;
    display_helper::v2::ApplyRequest request;
    request.configuration = display_device::SingleDisplayConfiguration {};
    request.configuration->m_device_id = "virtual";
    request.configuration->m_hdr_state = display_device::HdrState::Enabled;
    request.virtual_layout = "extended";
    harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
      request,
      harness.cancellation.current_generation(),
    });

    display_helper::v2::ApplyOutcome failed;
    failed.status = status;
    failed.virtual_display_requested = true;
    harness.dispatcher.apply_completion(failed);
    harness.drain_messages();

    EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
    EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
    ASSERT_TRUE(harness.apply_result);
    EXPECT_EQ(*harness.apply_result, status);
    ASSERT_TRUE(harness.verification_result);
    EXPECT_FALSE(*harness.verification_result);
  }
}

TEST(DisplayHelperV2StateMachine, VerificationFailureGetsOneImmediateRepairBeforeReportingFailure) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});

  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;

  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  ASSERT_TRUE(harness.dispatcher.verification_completion);
  harness.dispatcher.verification_completion(false);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::InProgress);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  EXPECT_EQ(harness.dispatcher.apply_delay, std::chrono::milliseconds(0));
  EXPECT_TRUE(harness.dispatcher.apply_request.settings_only_repair);
  EXPECT_FALSE(harness.verification_result.has_value());

  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(false);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  ASSERT_TRUE(harness.apply_result.has_value());
  EXPECT_EQ(*harness.apply_result, display_helper::v2::ApplyStatus::VerificationFailed);
  ASSERT_TRUE(harness.verification_result.has_value());
  EXPECT_FALSE(*harness.verification_result);
  EXPECT_EQ(harness.result_events, (std::vector<std::string> {"apply", "verification"}));
}

TEST(DisplayHelperV2StateMachine, SuccessfulHdrApplyHasNoPostStartVerificationStaircase) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_hdr_state = display_device::HdrState::Enabled;
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });

  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  EXPECT_EQ(harness.apply_result_count, 0);
  ASSERT_TRUE(harness.dispatcher.verification_completion);
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 1);
  ASSERT_TRUE(harness.apply_result.has_value());
  EXPECT_EQ(*harness.apply_result, display_helper::v2::ApplyStatus::Ok);
  ASSERT_TRUE(harness.verification_result.has_value());
  EXPECT_TRUE(*harness.verification_result);
}

TEST(DisplayHelperV2StateMachine, InitialVirtualApplyFailureDoesNotEnterMonitoring) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.virtual_layout = "extended";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });

  display_helper::v2::ApplyOutcome failed;
  failed.status = display_helper::v2::ApplyStatus::Fatal;
  harness.dispatcher.apply_completion(failed);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
  ASSERT_TRUE(harness.verification_result.has_value());
  EXPECT_FALSE(*harness.verification_result);
}

TEST(DisplayHelperV2StateMachine, InitialExclusiveApplyVerifiesRequestedTopology) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "VDD-TARGET";
  request.topology = display_device::ActiveTopology {{"VDD-TARGET"}};
  request.virtual_layout = "exclusive";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });

  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();

  ASSERT_TRUE(harness.dispatcher.verification_topology);
  EXPECT_EQ(*harness.dispatcher.verification_topology, *request.topology);
}

TEST(DisplayHelperV2StateMachine, ExclusiveApplyWithoutTopologyDerivesTargetSingleton) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "VDD-TARGET";
  request.virtual_layout = "exclusive";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });

  const display_device::ActiveTopology expected {{"VDD-TARGET"}};
  ASSERT_TRUE(harness.dispatcher.apply_request.topology);
  EXPECT_EQ(*harness.dispatcher.apply_request.topology, expected);

  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();

  ASSERT_TRUE(harness.dispatcher.verification_topology);
  EXPECT_EQ(*harness.dispatcher.verification_topology, expected);
}

TEST(DisplayHelperV2StateMachine, ExclusiveApplyWithoutTargetIsRejectedBeforeDispatch) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.virtual_layout = "exclusive";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });

  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 0);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 0);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
  ASSERT_TRUE(harness.apply_result.has_value());
  EXPECT_EQ(*harness.apply_result, display_helper::v2::ApplyStatus::InvalidRequest);
}

TEST(DisplayHelperV2StateMachine, ExclusiveApplyRejectsStaleNonemptyTopology) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "VDD-TARGET";
  request.topology = display_device::ActiveTopology {{"STALE-TARGET"}};
  request.virtual_layout = "exclusive";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });

  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 0);
  ASSERT_TRUE(harness.apply_result);
  EXPECT_EQ(*harness.apply_result, display_helper::v2::ApplyStatus::InvalidRequest);
}

TEST(DisplayHelperV2StateMachine, TransientExclusiveCheckRejectsExtraActiveOutput) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "VDD-TARGET";
  request.topology = display_device::ActiveTopology {{"VDD-TARGET"}};
  request.virtual_layout = "exclusive";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });
  ASSERT_TRUE(harness.state_machine.begin_transient_disconnect_settlement());

  display_helper::v2::ApplyOutcome failed;
  failed.status = display_helper::v2::ApplyStatus::Fatal;
  failed.display_may_have_changed = true;
  failed.exclusive_pre_apply_topology = display_device::ActiveTopology {{"PHYSICAL"}};
  harness.dispatcher.apply_completion(failed);
  harness.drain_messages();

  const display_device::ActiveTopology singleton {{"VDD-TARGET"}};
  ASSERT_TRUE(harness.dispatcher.verification_topology);
  EXPECT_EQ(*harness.dispatcher.verification_topology, singleton);
  EXPECT_EQ(harness.dispatcher.verification_delay, std::chrono::milliseconds(250));

  // Exercise the operation with the actual transient request and an extra
  // active output, even though this lane's dispatcher call is allowed to omit
  // its expected-topology argument.
  harness.display_settings.topology = {{"PHYSICAL"}, {"VDD-TARGET"}};
  harness.display_settings.enforce_topology_equality = true;
  display_helper::v2::VerificationOperation verification(harness.display_settings, harness.clock);
  const bool exact = verification.run(
    harness.dispatcher.verification_request,
    std::nullopt,
    std::nullopt,
    harness.cancellation.token()
  );
  EXPECT_FALSE(exact);
  harness.dispatcher.verification_completion(exact);
  harness.drain_messages();
  ASSERT_TRUE(harness.dispatcher.apply_request.settings_only_repair);
  ASSERT_TRUE(harness.dispatcher.apply_request.topology);
  EXPECT_EQ(*harness.dispatcher.apply_request.topology, singleton);
}

TEST(DisplayHelperV2StateMachine, ExclusiveTransientDisconnectRechecksExactTopologyAfterBoundedRepairs) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "VDD-TARGET";
  request.topology = display_device::ActiveTopology {{"VDD-TARGET"}};
  request.virtual_layout = "exclusive";
  harness.virtual_display.current_device_id = "VDD-TARGET";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });

  ASSERT_TRUE(harness.state_machine.begin_transient_disconnect_settlement());
  const display_device::ActiveTopology singleton {{"VDD-TARGET"}};
  const display_device::ActiveTopology original {{"PHYSICAL"}};

  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  applied.display_may_have_changed = true;
  applied.exclusive_pre_apply_topology = original;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();

  ASSERT_TRUE(harness.dispatcher.verification_topology);
  EXPECT_EQ(*harness.dispatcher.verification_topology, singleton);
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();
  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 2);
  ASSERT_TRUE(harness.dispatcher.verification_topology);
  EXPECT_EQ(*harness.dispatcher.verification_topology, singleton);
  EXPECT_EQ(harness.dispatcher.verification_delay, std::chrono::milliseconds(250));

  harness.dispatcher.verification_completion(false);
  harness.drain_messages();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  EXPECT_TRUE(harness.dispatcher.apply_request.settings_only_repair);
  ASSERT_TRUE(harness.dispatcher.apply_request.exclusive_pre_apply_topology);
  EXPECT_EQ(*harness.dispatcher.apply_request.exclusive_pre_apply_topology, original);
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();

  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 3);
  ASSERT_TRUE(harness.dispatcher.verification_topology);
  EXPECT_EQ(*harness.dispatcher.verification_topology, singleton);
  EXPECT_EQ(harness.dispatcher.verification_delay, std::chrono::milliseconds(750));
  harness.dispatcher.verification_completion(false);
  harness.drain_messages();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 3);
  EXPECT_TRUE(harness.dispatcher.apply_request.settings_only_repair);

  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 4);
  ASSERT_TRUE(harness.dispatcher.verification_topology);
  EXPECT_EQ(*harness.dispatcher.verification_topology, singleton);

  // After the last bounded repair, the immediate exact probe is still
  // required. A physical path that reappeared must enter recovery.
  harness.dispatcher.verification_completion(false);
  harness.drain_messages();
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Recovery);
}

TEST(DisplayHelperV2StateMachine, ExclusiveVerifiedIdentityRepairRefreshesRollbackSnapshot) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "VDD-CURRENT";
  request.topology = display_device::ActiveTopology {{"VDD-CURRENT"}};
  request.virtual_layout = "exclusive";
  harness.virtual_display.current_device_id = "VDD-CURRENT";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });

  const display_device::ActiveTopology pre_session {{"PHYSICAL"}};
  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  applied.exclusive_pre_apply_topology = pre_session;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();
  ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);

  harness.virtual_display.current_device_id = "VDD-REPLACEMENT";
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation(),
  });
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  ASSERT_TRUE(harness.dispatcher.apply_request.configuration);
  EXPECT_EQ(harness.dispatcher.apply_request.configuration->m_device_id, "VDD-REPLACEMENT");
  EXPECT_FALSE(harness.dispatcher.apply_request.exclusive_pre_apply_topology);

  // The replacement's own pre-mutation topology is the previous live VDD.
  // Preserve that newer rollback base across its bounded settings retry.
  const display_device::ActiveTopology pre_repair {{"VDD-CURRENT"}};
  applied.exclusive_pre_apply_topology = pre_repair;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(false);
  harness.drain_messages();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 3);
  ASSERT_TRUE(harness.dispatcher.apply_request.settings_only_repair);
  ASSERT_TRUE(harness.dispatcher.apply_request.exclusive_pre_apply_topology);
  EXPECT_EQ(*harness.dispatcher.apply_request.exclusive_pre_apply_topology, pre_repair);

  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(false);
  harness.drain_messages();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 4);
  ASSERT_TRUE(harness.dispatcher.apply_request.exclusive_topology_rollback_only);
  ASSERT_TRUE(harness.dispatcher.apply_request.exclusive_pre_apply_topology);
  EXPECT_EQ(*harness.dispatcher.apply_request.exclusive_pre_apply_topology, pre_repair);
}

TEST(DisplayHelperV2StateMachine, FailedVerifiedExclusiveIdentityRollbackKeepsMonitoringAndAllowsRetry) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "VDD-CURRENT";
  request.topology = display_device::ActiveTopology {{"VDD-CURRENT"}};
  request.virtual_layout = "exclusive";
  harness.virtual_display.current_device_id = "VDD-CURRENT";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });

  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  applied.exclusive_pre_apply_topology = display_device::ActiveTopology {{"PHYSICAL"}};
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();
  ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);
  ASSERT_EQ(harness.apply_result_count, 1);
  ASSERT_EQ(harness.verification_result_count, 1);
  ASSERT_TRUE(harness.verification_result);
  EXPECT_TRUE(*harness.verification_result);

  harness.virtual_display.current_device_id = "VDD-REPLACEMENT";
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation(),
  });
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  EXPECT_FALSE(harness.dispatcher.apply_request.exclusive_pre_apply_topology);

  // The replacement's bounded settings retry keeps its fresh rollback base.
  const display_device::ActiveTopology pre_repair {{"VDD-CURRENT"}};
  applied.exclusive_pre_apply_topology = pre_repair;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(false);
  harness.drain_messages();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 3);
  ASSERT_TRUE(harness.dispatcher.apply_request.settings_only_repair);
  ASSERT_TRUE(harness.dispatcher.apply_request.exclusive_pre_apply_topology);
  EXPECT_EQ(*harness.dispatcher.apply_request.exclusive_pre_apply_topology, pre_repair);

  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(false);
  harness.drain_messages();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 4);
  ASSERT_TRUE(harness.dispatcher.apply_request.exclusive_topology_rollback_only);

  display_helper::v2::ApplyOutcome rolled_back;
  rolled_back.status = display_helper::v2::ApplyStatus::Ok;
  rolled_back.display_may_have_changed = true;
  rolled_back.exclusive_rollback_only = true;
  rolled_back.exclusive_pre_apply_topology = pre_repair;
  harness.dispatcher.apply_completion(rolled_back);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);
  EXPECT_EQ(harness.apply_result_count, 1);
  EXPECT_EQ(harness.apply_result, display_helper::v2::ApplyStatus::Ok);
  EXPECT_EQ(harness.verification_result_count, 1);
  ASSERT_TRUE(harness.verification_result);
  EXPECT_TRUE(*harness.verification_result);

  // A later identity event remains actionable after rollback and can verify
  // the next replacement without sending a second client gate result.
  harness.virtual_display.current_device_id = "VDD-REPLACEMENT-2";
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation(),
  });
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 5);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::InProgress);
  EXPECT_EQ(harness.dispatcher.apply_request.configuration->m_device_id, "VDD-REPLACEMENT-2");
  EXPECT_FALSE(harness.dispatcher.apply_request.exclusive_pre_apply_topology);

  applied.exclusive_pre_apply_topology = display_device::ActiveTopology {{"VDD-REPLACEMENT"}};
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);
  EXPECT_EQ(harness.apply_result_count, 1);
  EXPECT_EQ(harness.verification_result_count, 1);
}

TEST(DisplayHelperV2StateMachine, ExclusiveRollbackDisconnectSettlementSurvivesRepeatAndReconnect) {
  StateMachineHarness harness;
  std::uint64_t active_connection_epoch = 1;
  harness.state_machine.set_connection_epoch_provider([&] {
    return active_connection_epoch;
  });

  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "VDD-CURRENT";
  request.topology = display_device::ActiveTopology {{"VDD-CURRENT"}};
  request.virtual_layout = "exclusive";
  request.request_id = 1;
  harness.virtual_display.current_device_id = "VDD-CURRENT";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
    active_connection_epoch,
  });

  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  applied.display_may_have_changed = true;
  applied.exclusive_pre_apply_topology = display_device::ActiveTopology {{"PHYSICAL"}};
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();
  ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);

  harness.virtual_display.current_device_id = "VDD-REPLACEMENT";
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation(),
  });
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  const display_device::ActiveTopology pre_repair {{"VDD-CURRENT"}};
  applied.exclusive_pre_apply_topology = pre_repair;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(false);
  harness.drain_messages();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 3);
  ASSERT_TRUE(harness.dispatcher.apply_request.settings_only_repair);
  ASSERT_TRUE(harness.dispatcher.apply_request.exclusive_pre_apply_topology);
  EXPECT_EQ(*harness.dispatcher.apply_request.exclusive_pre_apply_topology, pre_repair);

  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(false);
  harness.drain_messages();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 4);
  ASSERT_TRUE(harness.dispatcher.apply_request.exclusive_topology_rollback_only);
  ASSERT_TRUE(harness.dispatcher.apply_request.exclusive_pre_apply_topology);
  EXPECT_EQ(*harness.dispatcher.apply_request.exclusive_pre_apply_topology, pre_repair);

  // The first disconnect is accepted while the rollback owns the mutation
  // fence, so the runtime suppresses REVERT. A repeated pipe break remains
  // joined to this settlement even after the original five-second admission
  // window expires.
  ASSERT_TRUE(harness.state_machine.begin_transient_disconnect_settlement());
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 3);
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 0);
  harness.clock.advance(std::chrono::seconds(6));
  EXPECT_TRUE(harness.state_machine.begin_transient_disconnect_settlement());
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 3);
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 0);

  display_helper::v2::ApplyOutcome rolled_back;
  rolled_back.status = display_helper::v2::ApplyStatus::Ok;
  rolled_back.display_may_have_changed = true;
  rolled_back.exclusive_rollback_only = true;
  rolled_back.exclusive_pre_apply_topology = pre_repair;
  harness.dispatcher.apply_completion(rolled_back);
  harness.drain_messages();

  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 4);
  EXPECT_EQ(harness.dispatcher.verification_delay, std::chrono::milliseconds(250));
  EXPECT_FALSE(harness.dispatcher.verification_request.configuration);
  EXPECT_FALSE(harness.dispatcher.verification_request.virtual_layout);
  EXPECT_FALSE(harness.dispatcher.verification_target);
  ASSERT_TRUE(harness.dispatcher.verification_topology);
  EXPECT_EQ(*harness.dispatcher.verification_topology, pre_repair);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Verification);
  EXPECT_TRUE(harness.state_machine.recovery_armed());
  EXPECT_EQ(harness.task_manager.created, 1);
  EXPECT_EQ(harness.task_manager.deleted, 0);
  EXPECT_EQ(harness.apply_result_count, 1);
  EXPECT_EQ(harness.apply_result, display_helper::v2::ApplyStatus::Ok);
  EXPECT_EQ(harness.verification_result_count, 1);
  EXPECT_TRUE(harness.verification_result);

  // A reconnecting Apply supersedes the not-yet-fired disconnect check. Its
  // cancellation makes a late callback from that check stale, while the
  // original restore task and the new session's one-shot result gates remain
  // correctly owned.
  auto stale_disconnect_check = harness.dispatcher.verification_completion;
  active_connection_epoch = 2;
  display_helper::v2::ApplyRequest reconnected = request;
  reconnected.configuration->m_device_id = "VDD-RECONNECTED";
  reconnected.topology = display_device::ActiveTopology {{"VDD-RECONNECTED"}};
  reconnected.request_id = 2;
  harness.virtual_display.current_device_id = "VDD-RECONNECTED";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    reconnected,
    harness.cancellation.current_generation(),
    active_connection_epoch,
  });
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 5);
  ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::InProgress);
  stale_disconnect_check(false);
  harness.drain_messages();
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 4);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::InProgress);
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 0);

  applied.exclusive_pre_apply_topology = display_device::ActiveTopology {{"VDD-REPLACEMENT"}};
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 5);
  EXPECT_EQ(harness.apply_result_count, 2);
  EXPECT_EQ(harness.apply_result, display_helper::v2::ApplyStatus::Ok);
  EXPECT_EQ(harness.verification_result_count, 2);
  EXPECT_TRUE(harness.verification_result);
  EXPECT_TRUE(harness.state_machine.recovery_armed());
  EXPECT_EQ(harness.task_manager.created, 1);
  EXPECT_EQ(harness.task_manager.deleted, 0);
}

TEST(DisplayHelperV2StateMachine, ExclusiveRollbackDisconnectSettlementWaitsForResetAndDropsRetiredIdentityRepair) {
  StateMachineHarness harness;
  std::uint64_t active_connection_epoch = 1;
  harness.state_machine.set_connection_epoch_provider([&] {
    return active_connection_epoch;
  });

  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "VDD-CURRENT";
  request.topology = display_device::ActiveTopology {{"VDD-CURRENT"}};
  request.virtual_layout = "exclusive";
  request.request_id = 1;
  harness.virtual_display.current_device_id = "VDD-CURRENT";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
    active_connection_epoch,
  });

  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  applied.display_may_have_changed = true;
  applied.exclusive_pre_apply_topology = display_device::ActiveTopology {{"PHYSICAL"}};
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();
  ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);

  harness.virtual_display.current_device_id = "VDD-REPLACEMENT";
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation(),
    active_connection_epoch,
  });
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  const display_device::ActiveTopology pre_repair {{"VDD-CURRENT"}};
  applied.exclusive_pre_apply_topology = pre_repair;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(false);
  harness.drain_messages();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 3);
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(false);
  harness.drain_messages();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 4);
  ASSERT_TRUE(harness.dispatcher.apply_request.exclusive_topology_rollback_only);

  // The pipe breaks while rollback owns the worker; a replacement pipe then
  // queues RESET and a later display observation behind the rollback. The
  // observation belongs to the new pipe, but its deferred repair is still
  // stamped with the old current-request epoch and must be dropped.
  active_connection_epoch = 2;
  ASSERT_TRUE(harness.state_machine.begin_transient_disconnect_settlement());
  harness.state_machine.handle_message(display_helper::v2::ResetCommand {
    harness.cancellation.current_generation(),
    active_connection_epoch,
  });
  harness.virtual_display.current_device_id = "VDD-LATEST";
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation(),
    active_connection_epoch,
  });
  EXPECT_EQ(harness.dispatcher.reset_dispatch_count, 0);

  display_helper::v2::ApplyOutcome rolled_back;
  rolled_back.status = display_helper::v2::ApplyStatus::Ok;
  rolled_back.display_may_have_changed = true;
  rolled_back.exclusive_rollback_only = true;
  rolled_back.exclusive_pre_apply_topology = pre_repair;
  harness.dispatcher.apply_completion(rolled_back);
  harness.drain_messages();

  EXPECT_EQ(harness.dispatcher.reset_dispatch_count, 1);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 3);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 4);
  ASSERT_TRUE(harness.dispatcher.reset_completion);
  harness.dispatcher.reset_completion(true);
  harness.drain_messages();

  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 4);
  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 4);
  EXPECT_EQ(harness.dispatcher.verification_delay, std::chrono::milliseconds(250));
  ASSERT_TRUE(harness.dispatcher.verification_topology);
  EXPECT_EQ(*harness.dispatcher.verification_topology, display_device::ActiveTopology {{"VDD-CURRENT"}});
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Verification);
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 0);
  EXPECT_EQ(harness.apply_result_count, 1);
  EXPECT_EQ(harness.verification_result_count, 1);
  EXPECT_EQ(harness.task_manager.created, 1);
  EXPECT_EQ(harness.task_manager.deleted, 0);

  const auto apply_dispatches_after_rollback = harness.dispatcher.apply_dispatch_count;
  harness.dispatcher.verification_completion(false);
  harness.drain_messages();
  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 5);
  EXPECT_EQ(harness.dispatcher.verification_delay, std::chrono::milliseconds(750));
  ASSERT_FALSE(harness.dispatcher.verification_request.configuration);
  EXPECT_FALSE(harness.dispatcher.verification_request.virtual_layout);
  EXPECT_FALSE(harness.dispatcher.verification_target);
  ASSERT_TRUE(harness.dispatcher.verification_topology);
  EXPECT_EQ(*harness.dispatcher.verification_topology, display_device::ActiveTopology {{"VDD-CURRENT"}});
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, apply_dispatches_after_rollback);

  harness.dispatcher.verification_completion(false);
  harness.drain_messages();
  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 6);
  EXPECT_EQ(harness.dispatcher.verification_delay, std::chrono::milliseconds(0));
  ASSERT_FALSE(harness.dispatcher.verification_request.configuration);
  EXPECT_FALSE(harness.dispatcher.verification_request.virtual_layout);
  EXPECT_FALSE(harness.dispatcher.verification_target);
  ASSERT_TRUE(harness.dispatcher.verification_topology);
  EXPECT_EQ(*harness.dispatcher.verification_topology, display_device::ActiveTopology {{"VDD-CURRENT"}});
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, apply_dispatches_after_rollback);

  harness.dispatcher.verification_completion(false);
  harness.drain_messages();
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, apply_dispatches_after_rollback);
}

TEST(DisplayHelperV2StateMachine, DisconnectSettlementWaitsWhenResetPrecedesDisconnect) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "VDD-CURRENT";
  request.topology = display_device::ActiveTopology {{"VDD-CURRENT"}};
  request.virtual_layout = "exclusive";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });

  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  applied.display_may_have_changed = true;
  applied.exclusive_pre_apply_topology = display_device::ActiveTopology {{"PHYSICAL"}};
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::Verification);
  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 1);

  harness.state_machine.handle_message(display_helper::v2::ResetCommand {
    harness.cancellation.current_generation(),
  });
  ASSERT_EQ(harness.dispatcher.reset_dispatch_count, 1);
  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 1);

  ASSERT_TRUE(harness.state_machine.begin_transient_disconnect_settlement());
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 1);
  ASSERT_TRUE(harness.dispatcher.reset_completion);
  harness.dispatcher.reset_completion(true);
  harness.drain_messages();
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 1);

  // RESET completion must preserve the original Apply verification gate. Its
  // completion then starts the bounded disconnect check on the same request.
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();

  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 2);
  EXPECT_EQ(harness.dispatcher.verification_delay, std::chrono::milliseconds(250));
  ASSERT_TRUE(harness.dispatcher.verification_topology);
  EXPECT_EQ(*harness.dispatcher.verification_topology, display_device::ActiveTopology {{"VDD-CURRENT"}});
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 0);
  EXPECT_EQ(harness.apply_result_count, 1);
  EXPECT_EQ(harness.verification_result_count, 1);
  EXPECT_EQ(harness.task_manager.created, 1);
  EXPECT_EQ(harness.task_manager.deleted, 0);
}

TEST(DisplayHelperV2StateMachine, DisconnectSettlementWaitsForResetQueuedBehindTransientRepair) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "VDD-CURRENT";
  request.topology = display_device::ActiveTopology {{"VDD-CURRENT"}};
  request.virtual_layout = "exclusive";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });

  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  applied.display_may_have_changed = true;
  applied.exclusive_pre_apply_topology = display_device::ActiveTopology {{"PHYSICAL"}};
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();
  ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);

  ASSERT_TRUE(harness.state_machine.begin_transient_disconnect_settlement());
  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 2);
  EXPECT_EQ(harness.dispatcher.verification_delay, std::chrono::milliseconds(250));
  harness.dispatcher.verification_completion(false);
  harness.drain_messages();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  ASSERT_TRUE(harness.dispatcher.apply_request.settings_only_repair);

  harness.state_machine.handle_message(display_helper::v2::ResetCommand {
    harness.cancellation.current_generation(),
  });
  EXPECT_EQ(harness.dispatcher.reset_dispatch_count, 0);

  applied.exclusive_pre_apply_topology = display_device::ActiveTopology {{"VDD-CURRENT"}};
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  EXPECT_EQ(harness.dispatcher.reset_dispatch_count, 1);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 2);

  ASSERT_TRUE(harness.dispatcher.reset_completion);
  harness.dispatcher.reset_completion(true);
  harness.drain_messages();
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 3);
  EXPECT_EQ(harness.dispatcher.verification_delay, std::chrono::milliseconds(750));
  ASSERT_TRUE(harness.dispatcher.verification_topology);
  EXPECT_EQ(*harness.dispatcher.verification_topology, display_device::ActiveTopology {{"VDD-CURRENT"}});
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Verification);
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 0);
  EXPECT_EQ(harness.apply_result_count, 1);
  EXPECT_EQ(harness.verification_result_count, 1);
  EXPECT_EQ(harness.task_manager.created, 1);
  EXPECT_EQ(harness.task_manager.deleted, 0);
}

TEST(DisplayHelperV2StateMachine, DisconnectSettlementWaitsForResetQueuedBehindFailedTransientRepair) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "VDD-CURRENT";
  request.topology = display_device::ActiveTopology {{"VDD-CURRENT"}};
  request.virtual_layout = "exclusive";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });

  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  applied.display_may_have_changed = true;
  applied.exclusive_pre_apply_topology = display_device::ActiveTopology {{"PHYSICAL"}};
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();
  ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);

  ASSERT_TRUE(harness.state_machine.begin_transient_disconnect_settlement());
  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 2);
  EXPECT_EQ(harness.dispatcher.verification_delay, std::chrono::milliseconds(250));
  harness.dispatcher.verification_completion(false);
  harness.drain_messages();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  ASSERT_TRUE(harness.dispatcher.apply_request.settings_only_repair);

  harness.state_machine.handle_message(display_helper::v2::ResetCommand {
    harness.cancellation.current_generation(),
  });
  EXPECT_EQ(harness.dispatcher.reset_dispatch_count, 0);

  applied.status = display_helper::v2::ApplyStatus::VerificationFailed;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  EXPECT_EQ(harness.dispatcher.reset_dispatch_count, 1);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 2);
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 0);

  ASSERT_TRUE(harness.dispatcher.reset_completion);
  harness.dispatcher.reset_completion(true);
  harness.drain_messages();
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 3);
  EXPECT_EQ(harness.dispatcher.verification_delay, std::chrono::milliseconds(750));
  ASSERT_TRUE(harness.dispatcher.verification_topology);
  EXPECT_EQ(*harness.dispatcher.verification_topology, display_device::ActiveTopology {{"VDD-CURRENT"}});
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Verification);
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 0);
  EXPECT_EQ(harness.apply_result_count, 1);
  EXPECT_EQ(harness.verification_result_count, 1);
  EXPECT_EQ(harness.task_manager.created, 1);
  EXPECT_EQ(harness.task_manager.deleted, 0);
}

TEST(DisplayHelperV2StateMachine, ExclusiveRollbackDisconnectResetSupersedesDelayedCheckBeforeReconnectApply) {
  StateMachineHarness harness;
  std::uint64_t active_connection_epoch = 1;
  harness.state_machine.set_connection_epoch_provider([&] {
    return active_connection_epoch;
  });

  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "VDD-CURRENT";
  request.topology = display_device::ActiveTopology {{"VDD-CURRENT"}};
  request.virtual_layout = "exclusive";
  request.request_id = 1;
  harness.virtual_display.current_device_id = "VDD-CURRENT";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
    active_connection_epoch,
  });

  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  applied.display_may_have_changed = true;
  applied.exclusive_pre_apply_topology = display_device::ActiveTopology {{"PHYSICAL"}};
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();

  harness.virtual_display.current_device_id = "VDD-REPLACEMENT";
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation(),
  });
  const display_device::ActiveTopology pre_repair {{"VDD-CURRENT"}};
  applied.exclusive_pre_apply_topology = pre_repair;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(false);
  harness.drain_messages();
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(false);
  harness.drain_messages();
  ASSERT_TRUE(harness.dispatcher.apply_request.exclusive_topology_rollback_only);

  ASSERT_TRUE(harness.state_machine.begin_transient_disconnect_settlement());
  display_helper::v2::ApplyOutcome rolled_back;
  rolled_back.status = display_helper::v2::ApplyStatus::Ok;
  rolled_back.display_may_have_changed = true;
  rolled_back.exclusive_rollback_only = true;
  rolled_back.exclusive_pre_apply_topology = pre_repair;
  harness.dispatcher.apply_completion(rolled_back);
  harness.drain_messages();
  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 4);
  ASSERT_FALSE(harness.dispatcher.verification_request.configuration);
  EXPECT_FALSE(harness.dispatcher.verification_request.virtual_layout);
  EXPECT_FALSE(harness.dispatcher.verification_target);
  ASSERT_TRUE(harness.dispatcher.verification_topology);
  EXPECT_EQ(*harness.dispatcher.verification_topology, pre_repair);

  // Exercise the real verification contract: the restored old identity passes
  // an exact topology check, while the obsolete replacement topology fails.
  harness.display_settings.enforce_topology_equality = true;
  harness.display_settings.topology = pre_repair;
  display_helper::v2::VerificationOperation verification(harness.display_settings, harness.clock);
  EXPECT_TRUE(verification.run(
    harness.dispatcher.verification_request,
    harness.dispatcher.verification_topology,
    harness.dispatcher.verification_target,
    harness.cancellation.token()
  ));
  harness.display_settings.topology = { {"VDD-REPLACEMENT"} };
  EXPECT_FALSE(verification.run(
    harness.dispatcher.verification_request,
    harness.dispatcher.verification_topology,
    harness.dispatcher.verification_target,
    harness.cancellation.token()
  ));

  const auto apply_dispatches_after_rollback = harness.dispatcher.apply_dispatch_count;
  harness.dispatcher.verification_completion(false);
  harness.drain_messages();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, apply_dispatches_after_rollback);
  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 5);
  EXPECT_EQ(harness.dispatcher.verification_delay, std::chrono::milliseconds(750));
  ASSERT_FALSE(harness.dispatcher.verification_request.configuration);
  EXPECT_FALSE(harness.dispatcher.verification_target);

  const auto stale_disconnect_check = harness.dispatcher.verification_completion;
  const auto verification_dispatches_before_stale_completion = harness.dispatcher.verification_dispatch_count;

  // A reconnect can send RESET and APPLY while the disconnect timer is still
  // pending. RESET cancels the old check; APPLY supersedes the settlement lane
  // while it waits behind the persistence barrier.
  active_connection_epoch = 2;
  harness.state_machine.handle_message(display_helper::v2::ResetCommand {
    harness.cancellation.current_generation(),
    active_connection_epoch,
  });
  ASSERT_EQ(harness.dispatcher.reset_dispatch_count, 1);
  display_helper::v2::ApplyRequest reconnected = request;
  reconnected.configuration->m_device_id = "VDD-RECONNECTED";
  reconnected.topology = display_device::ActiveTopology {{"VDD-RECONNECTED"}};
  reconnected.request_id = 2;
  harness.virtual_display.current_device_id = "VDD-RECONNECTED";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    reconnected,
    harness.cancellation.current_generation(),
    active_connection_epoch,
  });
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 4);

  stale_disconnect_check(false);
  harness.drain_messages();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 4);
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 0);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, verification_dispatches_before_stale_completion);

  ASSERT_TRUE(harness.dispatcher.reset_completion);
  harness.dispatcher.reset_completion(true);
  harness.drain_messages();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 5);
  ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::InProgress);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, verification_dispatches_before_stale_completion);

  applied.exclusive_pre_apply_topology = display_device::ActiveTopology {{"VDD-REPLACEMENT"}};
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, verification_dispatches_before_stale_completion + 1);
  EXPECT_EQ(harness.apply_result_count, 2);
  EXPECT_EQ(harness.verification_result_count, 2);
  EXPECT_EQ(harness.task_manager.created, 1);
  EXPECT_EQ(harness.task_manager.deleted, 0);
}

TEST(DisplayHelperV2StateMachine, FailedInitialExclusiveRetryRollsBackToWaitingWithFailureResult) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "VDD-TARGET";
  request.topology = display_device::ActiveTopology {{"VDD-TARGET"}};
  request.virtual_layout = "exclusive";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });

  const display_device::ActiveTopology original {{"PHYSICAL"}};
  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  applied.exclusive_pre_apply_topology = original;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  ASSERT_TRUE(harness.dispatcher.verification_topology);
  EXPECT_EQ(*harness.dispatcher.verification_topology, *request.topology);

  harness.dispatcher.verification_completion(false);
  harness.drain_messages();
  ASSERT_TRUE(harness.dispatcher.apply_request.settings_only_repair);
  ASSERT_TRUE(harness.dispatcher.apply_request.exclusive_pre_apply_topology);
  EXPECT_EQ(*harness.dispatcher.apply_request.exclusive_pre_apply_topology, original);

  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(false);
  harness.drain_messages();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 3);
  ASSERT_TRUE(harness.dispatcher.apply_request.exclusive_topology_rollback_only);
  ASSERT_TRUE(harness.dispatcher.apply_request.exclusive_pre_apply_topology);
  EXPECT_EQ(*harness.dispatcher.apply_request.exclusive_pre_apply_topology, original);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::InProgress);

  display_helper::v2::ApplyOutcome rolled_back;
  rolled_back.status = display_helper::v2::ApplyStatus::Ok;
  rolled_back.display_may_have_changed = true;
  rolled_back.exclusive_rollback_only = true;
  rolled_back.exclusive_pre_apply_topology = original;
  harness.dispatcher.apply_completion(rolled_back);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
  ASSERT_TRUE(harness.apply_result);
  EXPECT_EQ(*harness.apply_result, display_helper::v2::ApplyStatus::VerificationFailed);
  ASSERT_TRUE(harness.verification_result);
  EXPECT_FALSE(*harness.verification_result);
  EXPECT_EQ(harness.apply_result_count, 1);
  EXPECT_EQ(harness.verification_result_count, 1);
}

TEST(DisplayHelperV2StateMachine, ExclusiveSettingsOnlyRetryReverifiesDerivedTopology) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "VDD-TARGET";
  request.virtual_layout = "exclusive";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });

  const display_device::ActiveTopology expected {{"VDD-TARGET"}};
  ASSERT_TRUE(harness.dispatcher.apply_request.topology);
  EXPECT_EQ(*harness.dispatcher.apply_request.topology, expected);

  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  ASSERT_TRUE(harness.dispatcher.verification_completion);
  ASSERT_TRUE(harness.dispatcher.verification_topology);
  EXPECT_EQ(*harness.dispatcher.verification_topology, expected);

  harness.dispatcher.verification_completion(false);
  harness.drain_messages();
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::InProgress);
  ASSERT_TRUE(harness.dispatcher.apply_request.settings_only_repair);
  ASSERT_TRUE(harness.dispatcher.apply_request.topology);
  EXPECT_EQ(*harness.dispatcher.apply_request.topology, expected);

  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 2);
  ASSERT_TRUE(harness.dispatcher.verification_completion);
  ASSERT_TRUE(harness.dispatcher.verification_topology);
  EXPECT_EQ(*harness.dispatcher.verification_topology, expected);

  harness.dispatcher.verification_completion(true);
  harness.drain_messages();
  ASSERT_TRUE(harness.verification_result.has_value());
  EXPECT_TRUE(*harness.verification_result);
}

TEST(DisplayHelperV2StateMachine, SuccessfulRepairReturnsToSteadyState) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});

  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();

  ASSERT_TRUE(harness.dispatcher.verification_completion);
  harness.dispatcher.verification_completion(false);
  harness.drain_messages();
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::InProgress);

  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  ASSERT_TRUE(harness.dispatcher.verification_completion);
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
  ASSERT_TRUE(harness.verification_result.has_value());
  EXPECT_TRUE(*harness.verification_result);
}

TEST(DisplayHelperV2StateMachine, VerificationPreservesDefaultDeviceAndCarriesResolvedGroup) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  EXPECT_TRUE(request.configuration->m_device_id.empty());

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});

  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  applied.resolved_target = display_helper::v2::ResolvedConfigurationTarget {
    .kind = display_helper::v2::DeviceTargetKind::DefaultPrimaryGroup,
    .representative_device_id = "RESOLVED_PRIMARY",
    .duplicate_device_ids = {"RESOLVED_PRIMARY", "DUPLICATE_PRIMARY"},
  };
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();

  ASSERT_TRUE(harness.dispatcher.verification_request.configuration.has_value());
  EXPECT_TRUE(harness.dispatcher.verification_request.configuration->m_device_id.empty());
  ASSERT_TRUE(harness.dispatcher.verification_target.has_value());
  EXPECT_EQ(harness.dispatcher.verification_target->representative_device_id, "RESOLVED_PRIMARY");
  EXPECT_EQ(
    harness.dispatcher.verification_target->duplicate_device_ids,
    (std::set<std::string> {"RESOLVED_PRIMARY", "DUPLICATE_PRIMARY"}));
}

TEST(DisplayHelperV2StateMachine, FailedReplacementKeepsPriorLeaseButUsesNewDisconnectPolicy) {
  StateMachineHarness harness;
  harness.seed_current_snapshot();

  display_helper::v2::ApplyRequest first_request;
  first_request.configuration = display_device::SingleDisplayConfiguration {};
  first_request.restore_on_disconnect = true;
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    first_request,
    harness.cancellation.current_generation()});

  display_helper::v2::ApplyOutcome first_applied;
  first_applied.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(first_applied);
  harness.drain_messages();
  ASSERT_TRUE(harness.dispatcher.verification_completion);
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();
  ASSERT_TRUE(harness.state_machine.recovery_armed());

  display_helper::v2::ApplyRequest replacement_request;
  replacement_request.configuration = display_device::SingleDisplayConfiguration {};
  replacement_request.restore_on_disconnect = false;
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    replacement_request,
    harness.cancellation.current_generation()});

  display_helper::v2::ApplyOutcome replacement_failed;
  replacement_failed.status = display_helper::v2::ApplyStatus::Fatal;
  harness.dispatcher.apply_completion(replacement_failed);
  harness.drain_messages();

  EXPECT_TRUE(harness.state_machine.recovery_armed());
  EXPECT_EQ(harness.dispatcher.reset_dispatch_count, 0);
  harness.state_machine.handle_message(display_helper::v2::HelperEventMessage {
    display_helper::v2::HelperEvent::HeartbeatTimeout,
    harness.cancellation.current_generation()});

  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 0);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
  EXPECT_FALSE(harness.state_machine.recovery_armed());
  EXPECT_EQ(harness.task_manager.deleted, 1);
}

TEST(DisplayHelperV2StateMachine, VirtualDisplayResetTriggersDispatch) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.virtual_layout = "extended";

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});

  display_helper::v2::ApplyOutcome outcome;
  outcome.status = display_helper::v2::ApplyStatus::NeedsVirtualDisplayReset;
  outcome.virtual_display_requested = true;

  harness.dispatcher.apply_completion(outcome);
  harness.drain_messages();

  EXPECT_TRUE(harness.dispatcher.apply_reset_virtual_display);
}

// A virtual identity replacement during APPLY is coalesced behind the current
// mutation instead of cancelling and restarting it.
TEST(DisplayHelperV2StateMachine, ChangedIdentityDuringApplyQueuesOneFollowup) {
  StateMachineHarness harness;
  harness.virtual_display.current_device_id = "virtual_new";
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "virtual_old";
  request.topology = display_device::ActiveTopology {{request.configuration->m_device_id}};
  request.monitor_positions.emplace_back(request.configuration->m_device_id, display_device::Point {0, 0});
  request.virtual_layout = "extended";  // Virtual display requested

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::InProgress);

  const int apply_dispatches_before = harness.dispatcher.apply_dispatch_count;

  // Simulate display device removal/arrival (virtual display crash and recovery)
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation()});
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DisplayChange,
    harness.cancellation.current_generation()});

  // The replacement is fenced behind the active worker so its task/recovery
  // state cannot be overwritten while SetDisplayConfig may still be running.
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::InProgress);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, apply_dispatches_before);
  EXPECT_EQ(harness.apply_result_count, 0);

  display_helper::v2::ApplyOutcome first_completion;
  first_completion.status = display_helper::v2::ApplyStatus::Fatal;
  harness.dispatcher.apply_completion(first_completion);
  harness.drain_messages();

  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, apply_dispatches_before + 1);
  ASSERT_TRUE(harness.dispatcher.apply_request.configuration.has_value());
  EXPECT_EQ(harness.dispatcher.apply_request.configuration->m_device_id, "virtual_new");
  ASSERT_TRUE(harness.dispatcher.apply_request.topology.has_value());
  ASSERT_FALSE(harness.dispatcher.apply_request.topology->empty());
  ASSERT_FALSE(harness.dispatcher.apply_request.topology->front().empty());
  EXPECT_EQ(harness.dispatcher.apply_request.topology->front().front(), "virtual_new");
  ASSERT_FALSE(harness.dispatcher.apply_request.monitor_positions.empty());
  EXPECT_EQ(harness.dispatcher.apply_request.monitor_positions.front().first, "virtual_new");
}

TEST(DisplayHelperV2StateMachine, QueuedIdentityRepairRechecksIdentityBeforeApplying) {
  StateMachineHarness harness;
  harness.virtual_display.current_device_id = "virtual_new";
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "virtual_old";
  request.virtual_layout = "extended";

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation()});
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 1);

  // The replacement disappeared before the active Apply released its
  // mutation fence. Dispatch must use the latest evidence, not the queued id.
  harness.virtual_display.current_device_id = "virtual_old";
  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();

  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Verification);
  ASSERT_TRUE(harness.dispatcher.verification_completion);
}

// Test: Successful apply with virtual display enters VirtualDisplayMonitoring state.
// This state monitors for device crashes and triggers re-apply when needed.
TEST(DisplayHelperV2StateMachine, VirtualDisplayEntersMonitoringStateAfterSuccessfulApply) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.virtual_layout = "extended";  // Virtual display requested

  // Complete a successful apply cycle
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});

  display_helper::v2::ApplyOutcome apply_ok;
  apply_ok.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(apply_ok);
  harness.drain_messages();

  harness.dispatcher.verification_completion(true);
  harness.drain_messages();

  // After successful verification with virtual display, we're in VirtualDisplayMonitoring
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);
  EXPECT_TRUE(harness.state_machine.recovery_armed());
}

TEST(DisplayHelperV2StateMachine, FailedWorkerTaskBoundaryIsNotRetriedInsideCaptureGate) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });

  display_helper::v2::ApplyOutcome outcome;
  outcome.status = display_helper::v2::ApplyStatus::Ok;
  outcome.display_may_have_changed = true;
  outcome.durable_recovery_attempted = true;
  outcome.durable_recovery_armed = false;
  harness.dispatcher.apply_completion(outcome);
  harness.drain_messages();

  EXPECT_EQ(harness.task_manager.created, 0);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Verification);
  ASSERT_TRUE(harness.dispatcher.verification_completion);
}

// Test: Display event in VirtualDisplayMonitoring state triggers re-apply.
// When a virtual display device crashes/reappears during an active streaming session,
// the state machine should re-apply the streaming configuration.
TEST(DisplayHelperV2StateMachine, DisplayEventInMonitoringStateTriggersReapply) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "virtual_old";
  request.topology = display_device::ActiveTopology {{request.configuration->m_device_id}};
  request.monitor_positions.emplace_back(request.configuration->m_device_id, display_device::Point {0, 0});
  request.virtual_layout = "extended";  // Virtual display requested

  // Complete a successful apply cycle to enter VirtualDisplayMonitoring
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});

  display_helper::v2::ApplyOutcome apply_ok;
  apply_ok.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(apply_ok);
  harness.drain_messages();

  harness.dispatcher.verification_completion(true);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);

  const int apply_dispatches_before = harness.dispatcher.apply_dispatch_count;

  harness.virtual_display.current_device_id = "virtual_new";
  // Simulate display device removal/arrival (virtual display crash and recovery)
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation()});

  // State machine should re-apply the virtual display configuration
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::InProgress);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, apply_dispatches_before + 1);
  ASSERT_TRUE(harness.dispatcher.apply_request.configuration.has_value());
  EXPECT_EQ(harness.dispatcher.apply_request.configuration->m_device_id, "virtual_new");
  ASSERT_TRUE(harness.dispatcher.apply_request.topology.has_value());
  ASSERT_FALSE(harness.dispatcher.apply_request.topology->empty());
  ASSERT_FALSE(harness.dispatcher.apply_request.topology->front().empty());
  EXPECT_EQ(harness.dispatcher.apply_request.topology->front().front(), "virtual_new");
  ASSERT_FALSE(harness.dispatcher.apply_request.monitor_positions.empty());
  EXPECT_EQ(harness.dispatcher.apply_request.monitor_positions.front().first, "virtual_new");
}

TEST(DisplayHelperV2StateMachine, ChangedIdentityRepairsCoalesceLatestEvidenceAndRemainBounded) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "virtual_a";
  request.topology = display_device::ActiveTopology {{"virtual_a"}};
  request.virtual_layout = "extended";
  harness.virtual_display.current_device_id = "virtual_a";

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });
  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();
  ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);

  // The first replacement starts one autonomous repair.
  harness.virtual_display.current_device_id = "virtual_b";
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation(),
  });
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  ASSERT_EQ(harness.dispatcher.apply_request.configuration->m_device_id, "virtual_b");

  // Preserve the sole observation of a second replacement while that repair
  // owns the mutation fence. Completion rechecks and dispatches the latest id.
  harness.virtual_display.current_device_id = "virtual_c";
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation(),
  });
  const auto complete_first_repair = harness.dispatcher.apply_completion;
  complete_first_repair(applied);
  harness.drain_messages();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 3);
  ASSERT_EQ(harness.dispatcher.apply_request.configuration->m_device_id, "virtual_c");

  // A third identity change cannot sustain an unbounded Apply/event loop for
  // this client session. A later explicit Apply establishes a fresh budget.
  harness.virtual_display.current_device_id = "virtual_d";
  const int identity_queries_after_two_repairs = harness.virtual_display.device_id_calls;
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation(),
  });
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 3);
  EXPECT_EQ(harness.virtual_display.device_id_calls, identity_queries_after_two_repairs);

  const auto complete_second_repair = harness.dispatcher.apply_completion;
  complete_second_repair(applied);
  harness.drain_messages();
  ASSERT_TRUE(harness.dispatcher.verification_completion);
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);

  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation(),
  });
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 3);
  EXPECT_EQ(harness.virtual_display.device_id_calls, identity_queries_after_two_repairs);

  request.configuration->m_device_id = "virtual_d";
  request.topology = display_device::ActiveTopology {{"virtual_d"}};
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 4);
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();

  harness.virtual_display.current_device_id = "virtual_e";
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation(),
  });
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 5);
  ASSERT_EQ(harness.dispatcher.apply_request.configuration->m_device_id, "virtual_e");
}

TEST(DisplayHelperV2StateMachine, RepeatedSameVirtualDeviceEventsDoNotVerifyOrReapply) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "virtual_current";
  request.topology = display_device::ActiveTopology {{request.configuration->m_device_id}};
  request.virtual_layout = "extended";
  harness.virtual_display.current_device_id = "virtual_current";

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});

  display_helper::v2::ApplyOutcome apply_ok;
  apply_ok.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(apply_ok);
  harness.drain_messages();

  harness.dispatcher.verification_completion(true);
  harness.drain_messages();

  ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);
  const int apply_dispatches_before = harness.dispatcher.apply_dispatch_count;
  const int verification_dispatches_before = harness.dispatcher.verification_dispatch_count;

  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DisplayChange,
    harness.cancellation.current_generation()});
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation()});
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::PowerResume,
    harness.cancellation.current_generation()});
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceRemoval,
    harness.cancellation.current_generation()});
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation()});

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, apply_dispatches_before);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, verification_dispatches_before);
  EXPECT_EQ(harness.virtual_display.device_id_calls, 2);
}

TEST(DisplayHelperV2StateMachine, EmptyVirtualDeviceIdentityDoesNotReapplyStaleIntent) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "virtual_current";
  request.topology = display_device::ActiveTopology {{"virtual_current"}};
  request.virtual_layout = "extended";
  harness.virtual_display.current_device_id = "virtual_current";

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});
  display_helper::v2::ApplyOutcome apply_ok;
  apply_ok.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(apply_ok);
  harness.drain_messages();
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();

  ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);
  const int apply_dispatches_before = harness.dispatcher.apply_dispatch_count;
  const int verification_dispatches_before = harness.dispatcher.verification_dispatch_count;
  harness.virtual_display.current_device_id.clear();
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation()});

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, apply_dispatches_before);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, verification_dispatches_before);
}

TEST(DisplayHelperV2StateMachine, ContinuouslyConnectedInactivePhysicalMemberRemainsPassive) {
  StateMachineHarness harness;
  auto golden = make_snapshot("physical_a");
  golden.m_topology.push_back({"physical_b"});
  golden.m_modes["physical_b"] = display_device::DisplayMode {};
  golden.m_hdr_states["physical_b"] = std::nullopt;
  ASSERT_TRUE(harness.storage.save(
    display_helper::v2::SnapshotTier::Golden,
    golden));

  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "virtual_current";
  request.topology = display_device::ActiveTopology {{"physical_a"}, {"physical_b"}, {"virtual_current"}};
  request.virtual_layout = "extended";
  harness.virtual_display.current_device_id = "virtual_current";
  harness.add_active_device("physical_a");
  harness.add_active_device("physical_b");
  harness.add_active_device("virtual_current");

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});

  display_helper::v2::ApplyOutcome apply_ok;
  apply_ok.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(apply_ok);
  harness.drain_messages();

  harness.dispatcher.verification_completion(true);
  harness.drain_messages();

  ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);
  const int apply_dispatches_before = harness.dispatcher.apply_dispatch_count;
  const int verification_dispatches_before = harness.dispatcher.verification_dispatch_count;
  const int device_id_calls_before = harness.virtual_display.device_id_calls;

  // A deliberately disabled physical B stays enumerable. Its active saved
  // baseline alone must not override that live choice without a disappearance.
  harness.display_settings.devices.clear();
  harness.add_active_device("physical_a");
  harness.add_active_device("virtual_current");
  harness.display_settings.topology = {{"physical_a"}, {"virtual_current"}};
  harness.display_settings.snapshot = make_snapshot("physical_a");
  harness.display_settings.snapshot.m_topology.push_back({"virtual_current"});
  harness.display_settings.snapshot.m_modes["virtual_current"] = display_device::DisplayMode {};
  harness.display_settings.snapshot.m_hdr_states["virtual_current"] = std::nullopt;
  harness.display_settings.snapshot.m_origins["virtual_current"] = display_device::Point {0, 0};
  harness.add_inactive_device("physical_b");
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DisplayChange,
    harness.cancellation.current_generation()});
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::PowerResume,
    harness.cancellation.current_generation()});
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation()});

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, apply_dispatches_before);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, verification_dispatches_before);
  EXPECT_EQ(harness.virtual_display.device_id_calls, device_id_calls_before + 1);
}

TEST(DisplayHelperV2StateMachine, PoweredOffPhysicalBaselineReturnsInactiveAndGetsOneTopologyRepair) {
  for (const bool missing_when_apply_verified : {false, true}) {
    SCOPED_TRACE(missing_when_apply_verified);
    StateMachineHarness harness;
    auto golden = make_snapshot("physical_a");
    golden.m_topology.push_back({"physical_b"});
    golden.m_modes["physical_b"] = display_device::DisplayMode {};
    golden.m_hdr_states["physical_b"] = std::nullopt;
    ASSERT_TRUE(harness.storage.save(display_helper::v2::SnapshotTier::Golden, golden));

    const auto set_live_devices = [&](bool physical_b_present, bool physical_b_active) {
      harness.display_settings.devices.clear();
      harness.add_active_device("physical_a");
      harness.add_active_device("virtual_current");
      harness.display_settings.snapshot = make_snapshot("physical_a");
      harness.display_settings.snapshot.m_topology.push_back({"virtual_current"});
      harness.display_settings.snapshot.m_origins["virtual_current"] = display_device::Point {0, 0};
      if (physical_b_present) {
        if (physical_b_active) {
          harness.add_active_device("physical_b");
          harness.display_settings.snapshot.m_topology.push_back({"physical_b"});
          harness.display_settings.snapshot.m_origins["physical_b"] = display_device::Point {0, 0};
        } else {
          harness.add_inactive_device("PHYSICAL_B");
        }
      }
      harness.display_settings.topology = harness.display_settings.snapshot.m_topology;
    };
    set_live_devices(!missing_when_apply_verified, true);
    display_helper::v2::ApplyRequest request;
    request.configuration = display_device::SingleDisplayConfiguration {};
    request.configuration->m_device_id = "virtual_current";
    request.configuration->m_device_prep = display_device::SingleDisplayConfiguration::DevicePreparation::EnsurePrimary;
    request.topology = harness.display_settings.topology;
    request.virtual_layout = "extended_primary";
    request.prefer_golden_first = true;
    harness.virtual_display.current_device_id = "virtual_current";
    harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});
    display_helper::v2::ApplyOutcome applied;
    applied.status = display_helper::v2::ApplyStatus::Ok;
    applied.resolved_target = display_helper::v2::ResolvedConfigurationTarget {
      .kind = display_helper::v2::DeviceTargetKind::ExplicitDevice,
      .representative_device_id = "virtual_current",
      .duplicate_device_ids = {"virtual_current"},
    };
    harness.dispatcher.apply_completion(applied);
    harness.drain_messages();
    harness.dispatcher.verification_completion(true);
    harness.drain_messages();
    ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);
    const int apply_before = harness.dispatcher.apply_dispatch_count;
    const int verification_before = harness.dispatcher.verification_dispatch_count;

    if (!missing_when_apply_verified) {
      set_live_devices(false, false);
      harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
        display_helper::v2::DisplayEvent::DeviceRemoval, harness.cancellation.current_generation()});
      EXPECT_EQ(harness.dispatcher.apply_dispatch_count, apply_before);
      EXPECT_EQ(harness.dispatcher.verification_dispatch_count, verification_before);
    }
    set_live_devices(true, false);
    harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
      display_helper::v2::DisplayEvent::DisplayChange, harness.cancellation.current_generation()});
    ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::Verification);
    const display_device::ActiveTopology repaired {{"physical_a"}, {"virtual_current"}, {"physical_b"}};
    ASSERT_TRUE(harness.dispatcher.verification_topology);
    EXPECT_EQ(*harness.dispatcher.verification_topology, repaired);
    EXPECT_EQ(harness.dispatcher.apply_dispatch_count, apply_before);
    EXPECT_EQ(harness.dispatcher.verification_dispatch_count, verification_before + 1);

    harness.dispatcher.verification_completion(false);
    harness.drain_messages();
    ASSERT_EQ(harness.dispatcher.apply_dispatch_count, apply_before + 1);
    EXPECT_TRUE(harness.dispatcher.apply_request.refresh_settings_baseline);
    ASSERT_TRUE(harness.dispatcher.apply_request.topology);
    EXPECT_EQ(*harness.dispatcher.apply_request.topology, repaired);
    ASSERT_TRUE(harness.dispatcher.apply_request.configuration);
    EXPECT_EQ(harness.dispatcher.apply_request.configuration->m_device_id, "virtual_current");
    EXPECT_EQ(harness.dispatcher.apply_request.configuration->m_device_prep,
              display_device::SingleDisplayConfiguration::DevicePreparation::EnsurePrimary);
    harness.dispatcher.apply_completion(applied);
    harness.drain_messages();
    harness.dispatcher.verification_completion(true);
    harness.drain_messages();
    EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);

    // The notification burst generated by the repair cannot start another one.
    for (const auto event : {display_helper::v2::DisplayEvent::DisplayChange,
                            display_helper::v2::DisplayEvent::DeviceArrival,
                            display_helper::v2::DisplayEvent::PowerResume}) {
      harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
        event, harness.cancellation.current_generation()});
    }
    EXPECT_EQ(harness.dispatcher.apply_dispatch_count, apply_before + 1);
    EXPECT_EQ(harness.dispatcher.verification_dispatch_count, verification_before + 2);
    ASSERT_TRUE(harness.storage.load(display_helper::v2::SnapshotTier::Golden));
    EXPECT_EQ(harness.storage.load(display_helper::v2::SnapshotTier::Golden)->m_topology, golden.m_topology);
  }
}

TEST(DisplayHelperV2StateMachine, HealthyPhysicalReturnConsumesEvidenceBeforeLaterManualDisable) {
  StateMachineHarness harness;
  auto golden = make_snapshot("physical_a");
  golden.m_topology.push_back({"physical_b"});
  golden.m_modes["physical_b"] = display_device::DisplayMode {};
  ASSERT_TRUE(harness.storage.save(display_helper::v2::SnapshotTier::Golden, golden));
  harness.add_active_device("physical_a");
  harness.add_active_device("virtual_current");
  harness.display_settings.snapshot = make_snapshot("physical_a");
  harness.display_settings.snapshot.m_topology.push_back({"virtual_current"});
  harness.display_settings.snapshot.m_origins["virtual_current"] = display_device::Point {0, 0};
  harness.display_settings.topology = harness.display_settings.snapshot.m_topology;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "virtual_current";
  request.topology = harness.display_settings.topology;
  request.virtual_layout = "extended_primary";
  request.prefer_golden_first = true;
  harness.virtual_display.current_device_id = "virtual_current";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});
  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();
  const int apply_before = harness.dispatcher.apply_dispatch_count;
  const int verification_before = harness.dispatcher.verification_dispatch_count;

  // B was absent at Apply, then returns healthy without needing a repair.
  harness.add_active_device("physical_b");
  harness.display_settings.snapshot.m_topology.push_back({"physical_b"});
  harness.display_settings.topology = harness.display_settings.snapshot.m_topology;
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DisplayChange, harness.cancellation.current_generation()});
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, verification_before);

  // A later user disable keeps B connected. The earlier completed power cycle
  // must not override this newer intent with another topology repair.
  harness.display_settings.devices.pop_back();
  harness.add_inactive_device("physical_b");
  harness.display_settings.snapshot.m_topology.pop_back();
  harness.display_settings.topology = harness.display_settings.snapshot.m_topology;
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DisplayChange, harness.cancellation.current_generation()});
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, apply_before);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, verification_before);
}

TEST(DisplayHelperV2StateMachine, InactivePhysicalReturnsRespectExclusiveExcludedAndNonBaselineOutputs) {
  for (const std::string policy : {"exclusive", "excluded", "not_in_baseline"}) {
    SCOPED_TRACE(policy);
    StateMachineHarness harness;
    auto golden = make_snapshot("physical_a");
    if (policy != "not_in_baseline") {
      golden.m_topology.push_back({"physical_b"});
      golden.m_modes["physical_b"] = display_device::DisplayMode {};
    }
    ASSERT_TRUE(harness.storage.save(display_helper::v2::SnapshotTier::Golden, golden));
    harness.add_active_device("physical_a");
    harness.add_active_device("virtual_current");
    harness.display_settings.snapshot = make_snapshot("virtual_current");
    if (policy != "exclusive") {
      harness.display_settings.snapshot.m_topology.push_back({"physical_a"});
      harness.display_settings.snapshot.m_origins["physical_a"] = display_device::Point {0, 0};
    }
    harness.display_settings.topology = harness.display_settings.snapshot.m_topology;
    display_helper::v2::ApplyRequest request;
    request.configuration = display_device::SingleDisplayConfiguration {};
    request.configuration->m_device_id = "virtual_current";
    request.topology = harness.display_settings.topology;
    request.virtual_layout = policy == "exclusive" ? "exclusive" : "extended_primary";
    request.prefer_golden_first = true;
    if (policy == "excluded") {
      request.snapshot_exclusions = std::vector<std::string> {"physical_b"};
    }
    harness.virtual_display.current_device_id = "virtual_current";
    harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});
    display_helper::v2::ApplyOutcome applied;
    applied.status = display_helper::v2::ApplyStatus::Ok;
    harness.dispatcher.apply_completion(applied);
    harness.drain_messages();
    harness.dispatcher.verification_completion(true);
    harness.drain_messages();
    const int apply_before = harness.dispatcher.apply_dispatch_count;
    const int verification_before = harness.dispatcher.verification_dispatch_count;

    // Absence at Apply cannot authorize an excluded/non-baseline output, or
    // override the user's exclusive virtual layout when it returns inactive.
    harness.add_inactive_device("physical_b");
    harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
      display_helper::v2::DisplayEvent::DisplayChange, harness.cancellation.current_generation()});
    EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);
    EXPECT_EQ(harness.dispatcher.apply_dispatch_count, apply_before);
    EXPECT_EQ(harness.dispatcher.verification_dispatch_count, verification_before);
  }
}

TEST(DisplayHelperV2StateMachine, NewApplyDiscardsPriorInactivePhysicalReturnEvidence) {
  StateMachineHarness harness;
  auto golden = make_snapshot("physical_a");
  golden.m_topology.push_back({"physical_b"});
  golden.m_modes["physical_b"] = display_device::DisplayMode {};
  ASSERT_TRUE(harness.storage.save(display_helper::v2::SnapshotTier::Golden, golden));
  harness.add_active_device("physical_a");
  harness.add_active_device("virtual_current");
  harness.display_settings.snapshot = make_snapshot("physical_a");
  harness.display_settings.snapshot.m_topology.push_back({"virtual_current"});
  harness.display_settings.snapshot.m_origins["virtual_current"] = display_device::Point {0, 0};
  harness.display_settings.topology = harness.display_settings.snapshot.m_topology;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "virtual_current";
  request.topology = harness.display_settings.topology;
  request.virtual_layout = "extended_primary";
  request.prefer_golden_first = true;
  harness.virtual_display.current_device_id = "virtual_current";
  const auto apply_and_verify = [&]() {
    harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});
    display_helper::v2::ApplyOutcome applied;
    applied.status = display_helper::v2::ApplyStatus::Ok;
    harness.dispatcher.apply_completion(applied);
    harness.drain_messages();
    harness.dispatcher.verification_completion(true);
    harness.drain_messages();
  };
  apply_and_verify();
  harness.add_inactive_device("physical_b");
  // The new explicit session owns a layout in which B is already connected
  // and disabled; it must not inherit the previous session's disappearance.
  apply_and_verify();
  const int apply_before = harness.dispatcher.apply_dispatch_count;
  const int verification_before = harness.dispatcher.verification_dispatch_count;
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DisplayChange, harness.cancellation.current_generation()});
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, apply_before);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, verification_before);
}

TEST(DisplayHelperV2SnapshotLedger, FailedPhysicalObservationCannotAuthorizeInactiveReturn) {
  for (const std::string failure : {"empty", "missing_virtual", "missing_active_peer", "exception"}) {
    SCOPED_TRACE(failure);
    StateMachineHarness harness;
    ASSERT_TRUE(harness.storage.save(display_helper::v2::SnapshotTier::Golden, make_snapshot("physical_b")));
    harness.display_settings.snapshot.m_topology = {{"physical_a"}, {"virtual_current"}};
    if (failure == "missing_virtual") {
      harness.add_active_device("physical_a");
    } else if (failure == "missing_active_peer") {
      harness.add_active_device("virtual_current");
    }
    harness.display_settings.throw_enumeration = failure == "exception";
    std::set<std::string> absent;
    std::set<std::string> disabled;
    EXPECT_FALSE(harness.snapshot_ledger.topology_with_returned_baseline_devices(
      "virtual_current", {}, absent, disabled));
    EXPECT_TRUE(absent.empty());
    EXPECT_TRUE(disabled.empty());

    harness.display_settings.throw_enumeration = false;
    harness.display_settings.devices.clear();
    harness.add_active_device("physical_a");
    harness.add_active_device("virtual_current");
    harness.add_inactive_device("physical_b");
    EXPECT_FALSE(harness.snapshot_ledger.topology_with_returned_baseline_devices(
      "virtual_current", {}, absent, disabled));
    EXPECT_TRUE(absent.empty());
  }
}

TEST(DisplayHelperV2SnapshotLedger, EnumerationFailuresDifferFromSuccessfulEmptyObservation) {
  StateMachineHarness harness;
  ASSERT_TRUE(harness.storage.save(
    display_helper::v2::SnapshotTier::Golden,
    make_snapshot("physical_b")
  ));
  harness.display_settings.devices.clear();

  harness.display_settings.query_display_config_unavailable = true;
  EXPECT_TRUE(harness.display_settings.enumerate(display_device::DeviceEnumerationDetail::Minimal).empty());
  EXPECT_FALSE(harness.snapshot_ledger.observe_restore_displays({}));

  harness.display_settings.query_display_config_unavailable = false;
  harness.display_settings.path_mapping_incomplete = true;
  harness.display_settings.devices.clear();
  harness.add_inactive_device("physical_a");
  EXPECT_FALSE(harness.display_settings.enumerate(display_device::DeviceEnumerationDetail::Minimal).empty());
  EXPECT_FALSE(harness.snapshot_ledger.observe_restore_displays({}));

  harness.display_settings.path_mapping_incomplete = false;
  harness.display_settings.devices.clear();
  const auto empty = harness.snapshot_ledger.observe_restore_displays({});
  ASSERT_TRUE(empty);
  EXPECT_TRUE(empty->present.empty());
}

TEST(DisplayHelperV2SnapshotLedger, IncompleteEnumerationCannotRecordSavedBaselineAsAbsent) {
  StateMachineHarness harness;
  ASSERT_TRUE(harness.storage.save(
    display_helper::v2::SnapshotTier::Golden,
    make_snapshot("physical_b")
  ));
  harness.display_settings.snapshot.m_topology = {{"virtual_current"}};
  harness.add_active_device("virtual_current");
  harness.display_settings.path_mapping_incomplete = true;

  std::set<std::string> absent;
  std::set<std::string> disabled;
  EXPECT_FALSE(harness.snapshot_ledger.topology_with_returned_baseline_devices(
    "virtual_current", {}, absent, disabled));
  EXPECT_TRUE(absent.empty());
  EXPECT_TRUE(disabled.empty());

  harness.display_settings.path_mapping_incomplete = false;
  EXPECT_FALSE(harness.snapshot_ledger.topology_with_returned_baseline_devices(
    "virtual_current", {}, absent, disabled));
  EXPECT_EQ(absent, (std::set<std::string> {display_helper::v2::codec::normalize_device_id("physical_b")}));
  EXPECT_TRUE(disabled.empty());
}

TEST(DisplayHelperV2SnapshotLedger, CheckedEnumerationStatusRejectsIncompleteObservations) {
  using display_helper::v2::enumeration_status::is_complete_observation;
  using display_helper::v2::enumeration_status::is_complete_path_mapping;

  EXPECT_TRUE(is_complete_path_mapping(true, true, true));
  EXPECT_FALSE(is_complete_path_mapping(false, true, true));
  EXPECT_FALSE(is_complete_path_mapping(true, false, true));
  EXPECT_FALSE(is_complete_path_mapping(true, true, false));
  EXPECT_FALSE(is_complete_observation(false, false, false, true));
  EXPECT_FALSE(is_complete_observation(true, true, true, false));
  EXPECT_FALSE(is_complete_observation(true, true, false, true));
  EXPECT_TRUE(is_complete_observation(true, false, false, true));
  EXPECT_TRUE(is_complete_observation(true, true, false, false));
}

TEST(DisplayHelperV2SnapshotLedger, EveryAvailablePathMustAppearInTheEnumeratedResult) {
  using display_helper::v2::enumeration_status::all_available_path_ids_were_enumerated;

  EXPECT_TRUE(all_available_path_ids_were_enumerated({}, {}));
  EXPECT_TRUE(all_available_path_ids_were_enumerated({"physical_a"}, {"physical_a"}));
  EXPECT_TRUE(all_available_path_ids_were_enumerated(
    {"physical_a", "physical_b"},
    {"physical_a", "PHYSICAL_B"}
  ));
  EXPECT_FALSE(all_available_path_ids_were_enumerated(
    {"physical_a", "physical_b"},
    {"physical_a"}
  ));
  EXPECT_FALSE(all_available_path_ids_were_enumerated({"physical_a"}, {}));
  EXPECT_FALSE(all_available_path_ids_were_enumerated({""}, {"physical_a"}));
}

TEST(DisplayHelperV2SnapshotLedger, PathHashFallbackIdIsRecognizedAsUnstableIdentity) {
  const std::u16string monitor_path = u"\\\\?\\DISPLAY#LGD06B5#5&22c0c0be&0&UID4352";
  const auto fallback = display_helper::v2::enumeration_status::path_fallback_device_id(monitor_path);
  EXPECT_EQ(fallback, "{44f8dac4-b69b-5287-ab4a-ea7a72166af4}");
  EXPECT_TRUE(display_helper::v2::enumeration_status::is_path_fallback_device_id(monitor_path, fallback));
  EXPECT_FALSE(display_helper::v2::enumeration_status::is_path_fallback_device_id(monitor_path, "{stable-device-id}"));
}

TEST(DisplayHelperV2SnapshotLedger, ManualDisableSurvivesPowerCycleUntilAnActiveObservation) {
  StateMachineHarness harness;
  ASSERT_TRUE(harness.storage.save(display_helper::v2::SnapshotTier::Golden, make_snapshot("physical_b")));
  harness.display_settings.snapshot.m_topology = {{"physical_a"}, {"virtual_current"}};
  const auto set_devices = [&](const std::string &physical_state) {
    harness.display_settings.devices.clear();
    harness.add_active_device("physical_a");
    harness.add_active_device("virtual_current");
    if (physical_state == "active") {
      harness.add_active_device("physical_b");
    } else if (physical_state == "disabled") {
      harness.add_inactive_device("PHYSICAL_B");
    }
  };
  std::set<std::string> absent;
  std::set<std::string> disabled;
  const auto observe = [&]() {
    return harness.snapshot_ledger.topology_with_returned_baseline_devices(
      "virtual_current", {}, absent, disabled);
  };
  set_devices("disabled");
  EXPECT_FALSE(observe());
  set_devices("absent");
  EXPECT_FALSE(observe());
  set_devices("disabled");
  EXPECT_FALSE(observe());

  // The user enables B again; its next observed disappearance can authorize
  // the same-ID inactive return without retaining the earlier disabled intent.
  set_devices("active");
  harness.display_settings.snapshot.m_topology.push_back({"physical_b"});
  EXPECT_FALSE(observe());
  set_devices("absent");
  harness.display_settings.snapshot.m_topology.pop_back();
  EXPECT_FALSE(observe());
  set_devices("disabled");
  ASSERT_TRUE(observe());
  EXPECT_EQ(*observe(), (display_device::ActiveTopology {{"physical_a"}, {"virtual_current"}, {"physical_b"}}));
}

TEST(DisplayHelperV2SnapshotLedger, InactiveCloneReturnPreservesLivePeersAndAllSnapshotTiers) {
  StateMachineHarness harness;
  auto golden = make_snapshot("physical_a");
  golden.m_topology.front().push_back("physical_b");
  golden.m_topology.push_back({"virtual_baseline"});
  const auto current = make_snapshot("current_owner");
  const auto previous = make_snapshot("previous_owner");
  ASSERT_TRUE(harness.storage.save(display_helper::v2::SnapshotTier::Golden, golden));
  ASSERT_TRUE(harness.storage.save(display_helper::v2::SnapshotTier::Current, current));
  ASSERT_TRUE(harness.storage.save(display_helper::v2::SnapshotTier::Previous, previous));
  harness.snapshot_persistence.set_prefer_golden_first(true);
  harness.add_active_device("physical_a");
  harness.add_active_device("virtual_current");
  harness.add_active_device("new_live_peer");
  harness.display_settings.snapshot.m_topology = {{"physical_a"}, {"virtual_current"}, {"new_live_peer"}};
  std::set<std::string> absent;
  std::set<std::string> disabled;
  EXPECT_FALSE(harness.snapshot_ledger.topology_with_returned_baseline_devices(
    "virtual_current", {}, absent, disabled));
  harness.add_inactive_device("PHYSICAL_B");
  harness.add_inactive_device("virtual_baseline");
  harness.display_settings.devices.back().m_friendly_name = "Sunshine Virtual Display Driver";
  const auto topology = harness.snapshot_ledger.topology_with_returned_baseline_devices(
    "virtual_current", {}, absent, disabled);
  ASSERT_TRUE(topology);
  EXPECT_EQ(*topology, (display_device::ActiveTopology {{"physical_a", "physical_b"}, {"virtual_current"}, {"new_live_peer"}}));
  for (const auto &[tier, expected] : std::vector<std::pair<display_helper::v2::SnapshotTier, display_helper::v2::Snapshot>> {
         {display_helper::v2::SnapshotTier::Golden, golden},
         {display_helper::v2::SnapshotTier::Current, current},
         {display_helper::v2::SnapshotTier::Previous, previous}}) {
    ASSERT_TRUE(harness.storage.load(tier));
    EXPECT_EQ(display_helper::v2::codec::serialize_snapshot(*harness.storage.load(tier), {}),
              display_helper::v2::codec::serialize_snapshot(expected, {}));
  }
}

TEST(DisplayHelperV2StateMachine, ActivePhysicalBaselineReturnGetsOneTopologyRepairWithoutRetargetingVirtualDisplay) {
  StateMachineHarness harness;
  auto golden = make_snapshot("physical_primary");
  golden.m_topology.push_back({"physical_returned"});
  golden.m_modes["physical_returned"] = display_device::DisplayMode {};
  golden.m_hdr_states["physical_returned"] = std::nullopt;
  ASSERT_TRUE(harness.storage.save(
    display_helper::v2::SnapshotTier::Golden,
    golden));

  harness.add_active_device("physical_primary");
  harness.add_active_device("physical_returned");
  harness.add_active_device("virtual_current");
  harness.display_settings.topology = {{"physical_primary"}, {"virtual_current"}};
  harness.display_settings.snapshot = make_snapshot("physical_primary");
  harness.display_settings.snapshot.m_topology.push_back({"virtual_current"});
  harness.display_settings.snapshot.m_modes["virtual_current"] = display_device::DisplayMode {};
  harness.display_settings.snapshot.m_hdr_states["virtual_current"] = std::nullopt;
  harness.display_settings.snapshot.m_origins["virtual_current"] = display_device::Point {0, 0};

  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "virtual_current";
  request.topology = harness.display_settings.topology;
  request.virtual_layout = "extended";
  request.prefer_golden_first = true;
  harness.virtual_display.current_device_id = "virtual_current";

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });

  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  applied.resolved_target = display_helper::v2::ResolvedConfigurationTarget {
    .kind = display_helper::v2::DeviceTargetKind::ExplicitDevice,
    .representative_device_id = "virtual_current",
    .duplicate_device_ids = {"virtual_current"},
  };
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();
  ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);

  const int apply_dispatches_before = harness.dispatcher.apply_dispatch_count;
  const int verification_dispatches_before = harness.dispatcher.verification_dispatch_count;

  // A debounced generic event is actionable only because the persisted
  // physical baseline member is active yet absent from the live topology.
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DisplayChange,
    harness.cancellation.current_generation(),
  });

  const display_device::ActiveTopology expected_topology {
    {"physical_primary"},
    {"virtual_current"},
    {"physical_returned"},
  };
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Verification);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, apply_dispatches_before);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, verification_dispatches_before + 1);
  ASSERT_TRUE(harness.dispatcher.verification_topology);
  EXPECT_EQ(*harness.dispatcher.verification_topology, expected_topology);
  ASSERT_TRUE(harness.dispatcher.verification_request.configuration);
  EXPECT_EQ(harness.dispatcher.verification_request.configuration->m_device_id, "virtual_current");
  ASSERT_TRUE(harness.dispatcher.verification_target);
  EXPECT_EQ(harness.dispatcher.verification_target->representative_device_id, "virtual_current");

  // The helper's own WM_DISPLAYCHANGE/DBT_DEVNODES_CHANGED burst cannot start
  // work while the read-only admission check is in flight.
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DisplayChange,
    harness.cancellation.current_generation(),
  });
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, verification_dispatches_before + 1);

  harness.dispatcher.verification_completion(false);
  harness.drain_messages();
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::InProgress);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, apply_dispatches_before + 1);
  EXPECT_FALSE(harness.dispatcher.apply_request.settings_only_repair);
  ASSERT_TRUE(harness.dispatcher.apply_request.topology);
  EXPECT_EQ(*harness.dispatcher.apply_request.topology, expected_topology);
  ASSERT_TRUE(harness.dispatcher.apply_request.configuration);
  EXPECT_EQ(harness.dispatcher.apply_request.configuration->m_device_id, "virtual_current");

  // The admitted full apply is followed by one exact-topology check. Failure
  // preserves the verified virtual session and does not open another repair.
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, verification_dispatches_before + 2);
  ASSERT_TRUE(harness.dispatcher.verification_topology);
  EXPECT_EQ(*harness.dispatcher.verification_topology, expected_topology);

  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DisplayChange,
    harness.cancellation.current_generation(),
  });
  harness.dispatcher.verification_completion(false);
  harness.drain_messages();
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, apply_dispatches_before + 1);

  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DisplayChange,
    harness.cancellation.current_generation(),
  });
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, apply_dispatches_before + 1);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, verification_dispatches_before + 2);

  // A failed physical repair never becomes the authoritative session request.
  // A later virtual-display replacement must start from the last verified
  // topology and retarget only the virtual member.
  harness.virtual_display.current_device_id = "virtual_replacement";
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation(),
  });
  ASSERT_TRUE(harness.dispatcher.apply_request.topology);
  EXPECT_EQ(
    *harness.dispatcher.apply_request.topology,
    (display_device::ActiveTopology {{"physical_primary"}, {"virtual_replacement"}}));
}

TEST(DisplayHelperV2StateMachine, ExclusiveVirtualLayoutIgnoresActivePhysicalBaselineReturn) {
  StateMachineHarness harness;
  ASSERT_TRUE(harness.storage.save(
    display_helper::v2::SnapshotTier::Golden,
    make_snapshot("physical_returned")));
  harness.add_active_device("physical_returned");
  harness.add_active_device("virtual_current");
  harness.display_settings.topology = {{"virtual_current"}};
  harness.display_settings.snapshot = make_snapshot("virtual_current");

  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "virtual_current";
  request.topology = harness.display_settings.topology;
  request.virtual_layout = "exclusive";
  request.prefer_golden_first = true;
  harness.virtual_display.current_device_id = "virtual_current";

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });
  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();

  const int apply_dispatches_before = harness.dispatcher.apply_dispatch_count;
  const int verification_dispatches_before = harness.dispatcher.verification_dispatch_count;
  for (const auto event : {
         display_helper::v2::DisplayEvent::DisplayChange,
         display_helper::v2::DisplayEvent::PowerResume,
         display_helper::v2::DisplayEvent::DeviceArrival,
       }) {
    harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
      event,
      harness.cancellation.current_generation(),
    });
  }

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, apply_dispatches_before);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, verification_dispatches_before);
}

TEST(DisplayHelperV2StateMachine, ChangedVirtualIdentityRepairPreservesPhysicalTopologyMembers) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "virtual_current";
  request.topology = display_device::ActiveTopology {{"physical_a"}, {"physical_b"}, {"virtual_current"}};
  request.virtual_layout = "extended";
  harness.virtual_display.current_device_id = "virtual_current";
  harness.add_active_device("physical_a");
  harness.add_active_device("physical_b");
  harness.add_active_device("virtual_current");

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});

  display_helper::v2::ApplyOutcome apply_ok;
  apply_ok.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(apply_ok);
  harness.drain_messages();

  harness.dispatcher.verification_completion(true);
  harness.drain_messages();

  ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);
  const int apply_dispatches_before = harness.dispatcher.apply_dispatch_count;

  // A device arrival that resolves the same virtual identity is not repair
  // evidence, even while a physical member is temporarily absent.
  harness.display_settings.devices.clear();
  harness.add_active_device("physical_a");
  harness.add_active_device("virtual_current");
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation()});

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, apply_dispatches_before);

  // A stable changed virtual identity dispatches exactly one bounded repair
  // whose request keeps both physical members and retargets only the virtual
  // device id.
  harness.virtual_display.current_device_id = "virtual_replacement";
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation()});

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::InProgress);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, apply_dispatches_before + 1);
  ASSERT_TRUE(harness.dispatcher.apply_request.configuration.has_value());
  EXPECT_EQ(harness.dispatcher.apply_request.configuration->m_device_id, "virtual_replacement");
  ASSERT_TRUE(harness.dispatcher.apply_request.topology.has_value());
  const display_device::ActiveTopology expected_topology {{"physical_a"}, {"physical_b"}, {"virtual_replacement"}};
  EXPECT_EQ(*harness.dispatcher.apply_request.topology, expected_topology);

  // The per-session discovery allowance is exhausted, so further identity
  // churn cannot keep dispatching work.
  harness.virtual_display.current_device_id = "virtual_third";
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation()});

  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, apply_dispatches_before + 1);
}

TEST(DisplayHelperV2StateMachine, SameIdEventsAroundRefreshDoNotStartApplyFeedbackLoop) {
  StateMachineHarness harness;
  harness.display_settings.topology = {{"virtual_current"}};
  harness.display_settings.snapshot.m_topology = harness.display_settings.topology;

  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "virtual_current";
  request.topology = harness.display_settings.topology;
  request.virtual_layout = "extended";
  harness.virtual_display.current_device_id = "virtual_current";

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});
  display_helper::v2::ApplyOutcome apply_ok;
  apply_ok.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(apply_ok);
  harness.drain_messages();
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();

  const int apply_dispatches_before = harness.dispatcher.apply_dispatch_count;
  const int verification_dispatches_before = harness.dispatcher.verification_dispatch_count;
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DisplayChange,
    harness.cancellation.current_generation()});

  harness.state_machine.handle_message(display_helper::v2::RefreshRateCommand {
    .device_id = "virtual_current",
    .numerator = 120,
    .denominator = 1,
    .generation = harness.cancellation.current_generation(),
    .connection_epoch = 7,
  });
  ASSERT_TRUE(harness.dispatcher.refresh_completion);

  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DisplayChange,
    harness.cancellation.current_generation()});

  harness.dispatcher.refresh_completion(true);
  harness.drain_messages();

  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DisplayChange,
    harness.cancellation.current_generation()});

  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, apply_dispatches_before);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, verification_dispatches_before);
  ASSERT_TRUE(harness.refresh_result.has_value());
  EXPECT_TRUE(*harness.refresh_result);
}

TEST(DisplayHelperV2StateMachine, ChangedIdentityWaitsForRefreshAndPreservesPublishedSession) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "virtual_old";
  request.virtual_layout = "extended";
  harness.virtual_display.current_device_id = "virtual_old";

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});
  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();
  ASSERT_EQ(harness.apply_result_count, 1);
  ASSERT_EQ(harness.verification_result_count, 1);

  harness.state_machine.handle_message(display_helper::v2::RefreshRateCommand {
    .device_id = "virtual_old",
    .numerator = 120,
    .denominator = 1,
    .generation = harness.cancellation.current_generation(),
    .connection_epoch = 7,
  });
  ASSERT_TRUE(harness.dispatcher.refresh_completion);
  const auto refresh_generation = harness.cancellation.current_generation();
  const int apply_dispatches_before = harness.dispatcher.apply_dispatch_count;

  harness.virtual_display.current_device_id = "virtual_new";
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation(),
  });

  EXPECT_EQ(harness.cancellation.current_generation(), refresh_generation);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, apply_dispatches_before);

  harness.dispatcher.refresh_completion(true);
  harness.drain_messages();

  ASSERT_TRUE(harness.refresh_result);
  EXPECT_TRUE(*harness.refresh_result);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, apply_dispatches_before + 1);
  ASSERT_TRUE(harness.dispatcher.apply_request.configuration);
  EXPECT_EQ(harness.dispatcher.apply_request.configuration->m_device_id, "virtual_new");
  EXPECT_FALSE(harness.dispatcher.apply_request.settings_only_repair);
  ASSERT_TRUE(harness.dispatcher.apply_request.configuration->m_refresh_rate);
  const auto *rate = std::get_if<display_device::Rational>(&*harness.dispatcher.apply_request.configuration->m_refresh_rate);
  ASSERT_NE(rate, nullptr);
  EXPECT_EQ(rate->m_numerator, 120u);
  EXPECT_EQ(rate->m_denominator, 1u);
  EXPECT_EQ(harness.apply_result_count, 1);
  EXPECT_EQ(harness.verification_result_count, 1);

  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);
  EXPECT_EQ(harness.apply_result_count, 1);
  EXPECT_EQ(harness.verification_result_count, 1);
}

TEST(DisplayHelperV2StateMachine, RefreshRatePersistsIntoVirtualDisplayRepair) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "virtual_old";
  request.virtual_layout = "extended";

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});
  display_helper::v2::ApplyOutcome apply_ok;
  apply_ok.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(apply_ok);
  harness.drain_messages();
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();

  harness.state_machine.handle_message(display_helper::v2::RefreshRateCommand {
    .device_id = "virtual_old",
    .numerator = 120,
    .denominator = 1,
    .generation = harness.cancellation.current_generation(),
    .connection_epoch = 7,
  });
  ASSERT_TRUE(harness.dispatcher.refresh_completion);
  harness.dispatcher.refresh_completion(true);
  harness.drain_messages();
  ASSERT_TRUE(harness.refresh_result.has_value());
  EXPECT_TRUE(*harness.refresh_result);

  harness.virtual_display.current_device_id = "virtual_new";
  const int before = harness.dispatcher.apply_dispatch_count;
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation(),
  });

  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, before + 1);
  ASSERT_TRUE(harness.dispatcher.apply_request.configuration.has_value());
  ASSERT_TRUE(harness.dispatcher.apply_request.configuration->m_refresh_rate.has_value());
  const auto *rate = std::get_if<display_device::Rational>(&*harness.dispatcher.apply_request.configuration->m_refresh_rate);
  ASSERT_NE(rate, nullptr);
  EXPECT_EQ(rate->m_numerator, 120u);
  EXPECT_EQ(rate->m_denominator, 1u);
}

TEST(DisplayHelperV2StateMachine, ApplyWaitsForAnInFlightRefreshRateMutation) {
  StateMachineHarness harness;
  harness.state_machine.handle_message(display_helper::v2::RefreshRateCommand {
    .device_id = "display",
    .numerator = 120,
    .denominator = 1,
    .generation = harness.cancellation.current_generation(),
  });
  ASSERT_EQ(harness.dispatcher.refresh_dispatch_count, 1);
  ASSERT_TRUE(harness.dispatcher.refresh_completion);

  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 0);

  // The queued APPLY cancels the predecessor. Its completion nevertheless
  // releases the refresh fence before the replacement starts.
  harness.dispatcher.refresh_completion(true);
  harness.drain_messages();

  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::InProgress);
}

TEST(DisplayHelperV2StateMachine, RefreshRateDoesNotReopenPostStartVerificationStaircase) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "virtual";
  request.virtual_layout = "extended";

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});
  display_helper::v2::ApplyOutcome apply_ok;
  apply_ok.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(apply_ok);
  harness.drain_messages();
  ASSERT_TRUE(harness.dispatcher.verification_completion);
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();

  const int verification_dispatches_before_refresh = harness.dispatcher.verification_dispatch_count;

  harness.state_machine.handle_message(display_helper::v2::RefreshRateCommand {
    .device_id = "virtual",
    .numerator = 464,
    .denominator = 1,
    .generation = harness.cancellation.current_generation(),
  });
  ASSERT_EQ(harness.dispatcher.refresh_dispatch_count, 1);

  ASSERT_TRUE(harness.dispatcher.refresh_completion);
  harness.dispatcher.refresh_completion(true);
  harness.drain_messages();
  ASSERT_TRUE(harness.refresh_result.has_value());
  EXPECT_TRUE(*harness.refresh_result);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, verification_dispatches_before_refresh);

  harness.state_machine.handle_message(display_helper::v2::RefreshRateCommand {
    .device_id = "virtual",
    .numerator = 116,
    .denominator = 1,
    .generation = harness.cancellation.current_generation(),
  });
  ASSERT_EQ(harness.dispatcher.refresh_dispatch_count, 2);
  ASSERT_TRUE(harness.dispatcher.refresh_completion);
  harness.dispatcher.refresh_completion(false);
  harness.drain_messages();
  ASSERT_TRUE(harness.refresh_result.has_value());
  EXPECT_FALSE(*harness.refresh_result);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, verification_dispatches_before_refresh);
}

// Test: Non-virtual display still goes to Waiting state after successful apply.
TEST(DisplayHelperV2StateMachine, NonVirtualDisplayGoesToWaitingState) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  // No virtual_layout - regular display

  // Complete a successful apply cycle
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});

  display_helper::v2::ApplyOutcome apply_ok;
  apply_ok.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(apply_ok);
  harness.drain_messages();

  harness.dispatcher.verification_completion(true);
  harness.drain_messages();

  // Non-virtual displays go to Waiting state (not VirtualDisplayMonitoring)
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
  EXPECT_TRUE(harness.state_machine.recovery_armed());
}

TEST(DisplayHelperV2StateMachine, RevertRunsRecoveryAndValidation) {
  StateMachineHarness harness;
  harness.seed_current_snapshot();
  bool restored_before_exit = false;
  harness.state_machine.set_connection_epoch_provider([] { return 3; });
  harness.state_machine.set_recovery_status_result_callback(
    [&](std::uint64_t ticket, display_helper::v2::RecoveryStatus status,
        std::uint64_t, bool, std::uint64_t epoch) {
      EXPECT_EQ(ticket, 17);
      EXPECT_EQ(epoch, 3);
      if (status == display_helper::v2::RecoveryStatus::Restored) restored_before_exit = true;
    });
  harness.state_machine.set_exit_callback([&](int code) {
    EXPECT_TRUE(restored_before_exit);
    harness.cancellation.cancel();  // Production retires this generation at exit.
    harness.exit_code = code;
  });
  display_helper::v2::RevertCommand revert {harness.cancellation.current_generation()};
  revert.restore_ticket = 17;
  revert.connection_epoch = 3;
  harness.state_machine.handle_message(revert);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Recovery);
  // The boot-restore scheduled task must survive until the restore is confirmed:
  // a reboot mid-restore still needs it.
  EXPECT_EQ(harness.task_manager.deleted, 0);
  // Explicit REVERTs get a 5s grace window so a fast app switch can DISARM first.
  EXPECT_EQ(harness.dispatcher.recovery_delay, std::chrono::milliseconds(5000));

  display_helper::v2::RecoveryOutcome outcome;
  outcome.success = true;
  outcome.snapshot = make_snapshot("A");

  harness.dispatcher.recovery_completion(outcome);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::RecoveryValidation);
  ASSERT_TRUE(harness.dispatcher.recovery_validation_completion);

  harness.dispatcher.recovery_validation_completion(true);
  harness.drain_messages();

  ASSERT_TRUE(harness.exit_code.has_value());
  EXPECT_EQ(harness.exit_code.value(), 0);
  EXPECT_EQ(harness.task_manager.deleted, 1);
  EXPECT_EQ(harness.workarounds.refresh_calls, 1);
}

// A completed partial snapshot must reach terminal disarm, not leave the
// scheduler armed to undo a later local display change.
TEST(DisplayHelperV2StateMachine, PartialSnapshotValidationDisarmsFurtherRecovery) {
  StateMachineHarness harness;
  auto saved = make_snapshot("LG");
  saved.m_modes.at("LG").m_refresh_rate = display_device::Rational {59997, 1000};
  ASSERT_TRUE(harness.storage.save(display_helper::v2::SnapshotTier::Current, saved));
  harness.display_settings.snapshot = saved;
  harness.display_settings.snapshot.m_hdr_states["LG"] = display_device::HdrState::Disabled;
  harness.display_settings.snapshot.m_primary_device = "LG";
  harness.display_settings.topology = saved.m_topology;
  harness.display_settings.requested_field_validation = true;
  harness.add_active_device("LG");
  harness.display_settings.valid_topology_ids.insert("LG");
  harness.state_machine.handle_message(display_helper::v2::RevertCommand {harness.cancellation.current_generation()});
  ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, 1);

  display_helper::v2::RecoveryOperation recovery {
    harness.display_settings, harness.storage, harness.golden_health,
    harness.restore_state, harness.clock
  };
  const auto restored = recovery.run(harness.cancellation.token());
  ASSERT_TRUE(restored.success);
  ASSERT_TRUE(restored.snapshot);
  EXPECT_EQ(harness.display_settings.apply_snapshot_calls, 0);
  harness.dispatcher.recovery_completion(restored);
  harness.drain_messages();
  ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::RecoveryValidation);

  display_helper::v2::RecoveryValidationOperation validation {harness.snapshot_service, harness.clock};
  harness.dispatcher.recovery_validation_completion(validation.run(*restored.snapshot, harness.cancellation.token()));
  harness.drain_messages();
  ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
  EXPECT_FALSE(harness.state_machine.recovery_armed());
  EXPECT_EQ(harness.task_manager.deleted, 1);
  EXPECT_EQ(harness.exit_code, 0);

  // Model the helper remaining alive for another connection after completion.
  harness.display_settings.snapshot.m_modes.at("LG").m_resolution = display_device::Resolution {3840, 2160};
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DisplayChange, harness.cancellation.current_generation()
  });
  harness.clock.advance(std::chrono::minutes(2));
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
  EXPECT_EQ(harness.display_settings.apply_snapshot_calls, 0);
  EXPECT_EQ(harness.display_settings.snapshot.m_modes.at("LG").m_resolution.m_width, 3840u);
}

TEST(DisplayHelperV2StateMachine, RevertWithNoSnapshotsExitsImmediately) {
  StateMachineHarness harness;

  harness.state_machine.handle_message(display_helper::v2::RevertCommand {harness.cancellation.current_generation()});

  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 0);
  ASSERT_TRUE(harness.exit_code.has_value());
  EXPECT_EQ(harness.exit_code.value(), 0);
  EXPECT_EQ(harness.task_manager.deleted, 1);
}

TEST(DisplayHelperV2StateMachine, RecoveryFailureKeepsEventLoopArmed) {
  StateMachineHarness harness;
  harness.seed_current_snapshot();

  harness.state_machine.handle_message(display_helper::v2::RevertCommand {harness.cancellation.current_generation()});

  display_helper::v2::RecoveryOutcome recovery_fail;
  recovery_fail.success = false;
  harness.dispatcher.recovery_completion(recovery_fail);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::EventLoop);
  EXPECT_TRUE(harness.state_machine.recovery_armed());
  EXPECT_FALSE(harness.exit_code.has_value());
}

TEST(DisplayHelperV2StateMachine, RecoveryValidationFailureAllowsReconnectCycle) {
  StateMachineHarness harness;
  harness.seed_current_snapshot();
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};

  harness.state_machine.handle_message(display_helper::v2::RevertCommand {harness.cancellation.current_generation()});

  display_helper::v2::RecoveryOutcome recovery_ok;
  recovery_ok.success = true;
  recovery_ok.snapshot = make_snapshot("A");
  harness.dispatcher.recovery_completion(recovery_ok);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::RecoveryValidation);
  ASSERT_TRUE(harness.dispatcher.recovery_validation_completion);

  harness.dispatcher.recovery_validation_completion(false);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::EventLoop);
  EXPECT_TRUE(harness.state_machine.recovery_armed());
  EXPECT_FALSE(harness.exit_code.has_value());

  harness.state_machine.handle_message(display_helper::v2::DisarmCommand {harness.cancellation.current_generation()});
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
  EXPECT_FALSE(harness.state_machine.recovery_armed());

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::InProgress);
  ASSERT_TRUE(harness.dispatcher.apply_completion);

  display_helper::v2::ApplyOutcome apply_ok;
  apply_ok.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(apply_ok);
  harness.drain_messages();
  ASSERT_TRUE(harness.dispatcher.verification_completion);

  harness.dispatcher.verification_completion(true);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
  EXPECT_TRUE(harness.state_machine.recovery_armed());
  EXPECT_FALSE(harness.exit_code.has_value());
}

TEST(DisplayHelperV2StateMachine, DisarmBeforeApplyWhileRecovering) {
  StateMachineHarness harness;
  harness.seed_current_snapshot();
  std::vector<display_helper::v2::StateTransition> transitions;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};

  harness.state_machine.set_state_observer([&transitions](display_helper::v2::StateTransition transition) {
    transitions.push_back(std::move(transition));
  });

  harness.state_machine.handle_message(display_helper::v2::RevertCommand {harness.cancellation.current_generation()});
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Recovery);

  display_helper::v2::RecoveryOutcome recovery_fail;
  recovery_fail.success = false;
  harness.dispatcher.recovery_completion(recovery_fail);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::EventLoop);
  EXPECT_TRUE(harness.state_machine.recovery_armed());

  const int recovery_dispatches_before = harness.dispatcher.recovery_dispatch_count;
  harness.state_machine.handle_message(display_helper::v2::DisarmCommand {harness.cancellation.current_generation()});
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::InProgress);
  EXPECT_FALSE(harness.state_machine.recovery_armed());
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, recovery_dispatches_before);
  ASSERT_GE(transitions.size(), 2u);
  EXPECT_EQ(transitions[transitions.size() - 2].to, display_helper::v2::State::Waiting);
  EXPECT_EQ(transitions.back().to, display_helper::v2::State::InProgress);

  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  ASSERT_TRUE(harness.dispatcher.verification_completion);
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
  ASSERT_TRUE(harness.verification_result.has_value());
  EXPECT_TRUE(*harness.verification_result);
  EXPECT_TRUE(harness.state_machine.recovery_armed());
}

TEST(DisplayHelperV2StateMachine, UnrelatedDisplayEventsDoNotReopenExhaustedRecovery) {
  for (const auto event : {
         display_helper::v2::DisplayEvent::DeviceArrival,
         display_helper::v2::DisplayEvent::DeviceRemoval,
         display_helper::v2::DisplayEvent::PowerResume,
         display_helper::v2::DisplayEvent::DisplayChange,
       }) {
    SCOPED_TRACE(static_cast<int>(event));
    StateMachineHarness harness;
    harness.seed_current_snapshot("LG");
    harness.add_active_device("LG");
    harness.state_machine.handle_message(display_helper::v2::RevertCommand {harness.cancellation.current_generation()});
    harness.dispatcher.recovery_completion({});
    harness.drain_messages();
    ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::EventLoop);
    ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, 1);

    harness.clock.advance(std::chrono::minutes(3));
    harness.add_inactive_device("Yamaha");
    harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
      event, harness.cancellation.current_generation()
    });
    harness.state_machine.handle_tick();
    EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::EventLoop);
    EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
  }
}

TEST(DisplayHelperV2StateMachine, HeartbeatTimeoutTriggersRecovery) {
  StateMachineHarness harness;
  harness.seed_current_snapshot();
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});
  harness.dispatcher.apply_completion({.status = display_helper::v2::ApplyStatus::Ok});
  harness.drain_messages();
  ASSERT_TRUE(harness.dispatcher.verification_completion);
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();
  ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
  ASSERT_TRUE(harness.state_machine.recovery_armed());

  harness.state_machine.handle_message(display_helper::v2::HelperEventMessage {
    display_helper::v2::HelperEvent::HeartbeatTimeout,
    harness.cancellation.current_generation()});

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Recovery);
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
}

TEST(DisplayHelperV2StateMachine, DisarmFromEventLoopStopsRecoveryAttempts) {
  StateMachineHarness harness;
  harness.seed_current_snapshot();

  harness.state_machine.handle_message(display_helper::v2::RevertCommand {harness.cancellation.current_generation()});
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Recovery);

  display_helper::v2::RecoveryOutcome recovery_fail;
  recovery_fail.success = false;
  harness.dispatcher.recovery_completion(recovery_fail);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::EventLoop);
  EXPECT_TRUE(harness.state_machine.recovery_armed());
  const auto recovery_dispatches = harness.dispatcher.recovery_dispatch_count;

  harness.state_machine.handle_message(display_helper::v2::DisarmCommand {harness.cancellation.current_generation()});
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
  EXPECT_FALSE(harness.state_machine.recovery_armed());
  EXPECT_EQ(harness.task_manager.deleted, 1);

  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DisplayChange,
    harness.cancellation.current_generation()});
  harness.state_machine.handle_message(display_helper::v2::HelperEventMessage {
    display_helper::v2::HelperEvent::HeartbeatTimeout,
    harness.cancellation.current_generation()});

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, recovery_dispatches);
}

TEST(DisplayHelperV2StateMachine, DisarmCancelsStaleOperations) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});
  ASSERT_TRUE(harness.dispatcher.apply_completion);

  harness.state_machine.handle_message(display_helper::v2::DisarmCommand {harness.cancellation.current_generation()});
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::InProgress);
  EXPECT_EQ(harness.task_manager.deleted, 0);

  display_helper::v2::ApplyOutcome outcome;
  outcome.status = display_helper::v2::ApplyStatus::Fatal;
  outcome.durable_recovery_armed = true;
  harness.dispatcher.apply_completion(outcome);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
  EXPECT_EQ(harness.task_manager.deleted, 1);
}

TEST(DisplayHelperV2StateMachine, DisarmAfterCancelledMutationRetainsRecoveryGuard) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});
  ASSERT_TRUE(harness.dispatcher.apply_completion);
  ASSERT_TRUE(harness.task_manager.create_restore_task(L""));  // worker boundary already crossed

  harness.state_machine.handle_message(display_helper::v2::DisarmCommand {harness.cancellation.current_generation()});
  EXPECT_EQ(harness.task_manager.deleted, 0);

  display_helper::v2::ApplyOutcome cancelled;
  cancelled.status = display_helper::v2::ApplyStatus::Fatal;
  cancelled.durable_recovery_armed = true;
  cancelled.display_may_have_changed = true;
  harness.dispatcher.apply_completion(cancelled);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
  EXPECT_TRUE(harness.state_machine.recovery_armed());
  EXPECT_EQ(harness.task_manager.created, 1);
  EXPECT_EQ(harness.task_manager.deleted, 0);
}

TEST(DisplayHelperV2StateMachine, SupersedingApplyWaitsForCancelledWorkerCompletion) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest first;
  first.configuration = display_device::SingleDisplayConfiguration {};
  first.configuration->m_device_id = "FIRST";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {first, harness.cancellation.current_generation()});
  ASSERT_TRUE(harness.dispatcher.apply_completion);
  ASSERT_TRUE(harness.task_manager.create_restore_task(L""));

  display_helper::v2::ApplyRequest second;
  second.configuration = display_device::SingleDisplayConfiguration {};
  second.configuration->m_device_id = "SECOND";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {second, harness.cancellation.current_generation()});

  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  ASSERT_TRUE(harness.dispatcher.apply_request.configuration.has_value());
  EXPECT_EQ(harness.dispatcher.apply_request.configuration->m_device_id, "FIRST");

  display_helper::v2::ApplyOutcome cancelled;
  cancelled.status = display_helper::v2::ApplyStatus::Fatal;
  cancelled.durable_recovery_armed = true;
  cancelled.display_may_have_changed = true;
  harness.dispatcher.apply_completion(cancelled);
  harness.drain_messages();

  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  ASSERT_TRUE(harness.dispatcher.apply_request.configuration.has_value());
  EXPECT_EQ(harness.dispatcher.apply_request.configuration->m_device_id, "SECOND");
  EXPECT_TRUE(harness.state_machine.recovery_armed());
  EXPECT_EQ(harness.task_manager.deleted, 0);
}

TEST(DisplayHelperV2StateMachine, ApplyWaitsForCancelledRecoveryCompletion) {
  StateMachineHarness harness;
  harness.seed_current_snapshot();
  harness.state_machine.handle_message(display_helper::v2::RevertCommand {harness.cancellation.current_generation()});
  ASSERT_TRUE(harness.dispatcher.recovery_completion);

  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "NEXT";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Recovery);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 0);

  display_helper::v2::RecoveryOutcome cancelled;
  cancelled.display_may_have_changed = true;
  harness.dispatcher.recovery_completion(cancelled);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::InProgress);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  ASSERT_TRUE(harness.dispatcher.apply_request.configuration.has_value());
  EXPECT_EQ(harness.dispatcher.apply_request.configuration->m_device_id, "NEXT");
  EXPECT_TRUE(harness.state_machine.recovery_armed());
  EXPECT_EQ(harness.task_manager.deleted, 0);

  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  ASSERT_TRUE(harness.dispatcher.verification_completion);
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
  ASSERT_TRUE(harness.apply_result.has_value());
  EXPECT_EQ(*harness.apply_result, display_helper::v2::ApplyStatus::Ok);
  ASSERT_TRUE(harness.verification_result.has_value());
  EXPECT_TRUE(*harness.verification_result);
}

TEST(DisplayHelperV2StateMachine, DisarmCancelsRecoveryBeforeMutation) {
  StateMachineHarness harness;
  harness.seed_current_snapshot();
  harness.state_machine.handle_message(display_helper::v2::RevertCommand {harness.cancellation.current_generation()});
  ASSERT_TRUE(harness.dispatcher.recovery_completion);

  harness.state_machine.handle_message(display_helper::v2::DisarmCommand {harness.cancellation.current_generation()});
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Recovery);
  EXPECT_EQ(harness.task_manager.deleted, 0);

  display_helper::v2::RecoveryOutcome cancelled;
  harness.dispatcher.recovery_completion(cancelled);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
  EXPECT_FALSE(harness.state_machine.recovery_armed());
  EXPECT_EQ(harness.task_manager.deleted, 1);
}

TEST(DisplayHelperV2StateMachine, DisarmDoesNotInterruptUnconfirmedRecovery) {
  StateMachineHarness harness;
  harness.seed_current_snapshot();
  harness.state_machine.handle_message(display_helper::v2::RevertCommand {harness.cancellation.current_generation()});
  ASSERT_TRUE(harness.dispatcher.recovery_completion);
  harness.restore_state.restore_attempted_unconfirmed.store(true, std::memory_order_release);

  harness.state_machine.handle_message(display_helper::v2::DisarmCommand {harness.cancellation.current_generation()});
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Recovery);
  EXPECT_EQ(harness.task_manager.deleted, 0);

  display_helper::v2::RecoveryOutcome failed;
  failed.display_may_have_changed = true;
  harness.dispatcher.recovery_completion(failed);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::EventLoop);
  EXPECT_TRUE(harness.state_machine.recovery_armed());
  EXPECT_EQ(harness.task_manager.deleted, 0);
}

TEST(DisplayHelperV2StateMachine, ForcedDisarmSupersedesUnconfirmedRecoveryForStreamStart) {
  StateMachineHarness harness;
  harness.seed_current_snapshot();
  harness.state_machine.handle_message(display_helper::v2::RevertCommand {harness.cancellation.current_generation()});
  ASSERT_TRUE(harness.dispatcher.recovery_completion);
  harness.restore_state.restore_attempted_unconfirmed.store(true, std::memory_order_release);

  harness.state_machine.handle_message(display_helper::v2::DisarmCommand {
    .generation = harness.cancellation.current_generation(),
    .force = true,
  });
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Recovery);

  display_helper::v2::RecoveryOutcome cancelled;
  harness.dispatcher.recovery_completion(cancelled);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
  EXPECT_FALSE(harness.state_machine.recovery_armed());
  EXPECT_EQ(harness.task_manager.deleted, 1);

  // Preserve the live scenario's final contract: the replacement session's
  // APPLY is accepted and verified after forced DISARM, and the superseded
  // recovery cannot win afterward.
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::InProgress);
  ASSERT_TRUE(harness.dispatcher.apply_completion);

  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Verification);
  ASSERT_TRUE(harness.dispatcher.verification_completion);

  harness.dispatcher.verification_completion(true);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
  ASSERT_TRUE(harness.apply_result.has_value());
  EXPECT_EQ(*harness.apply_result, display_helper::v2::ApplyStatus::Ok);
  ASSERT_TRUE(harness.verification_result.has_value());
  EXPECT_TRUE(*harness.verification_result);
  EXPECT_TRUE(harness.state_machine.recovery_armed());
}

TEST(DisplayHelperV2StateMachine, DuplicateDisconnectRevertJoinsActiveRecovery) {
  StateMachineHarness harness;
  harness.seed_current_snapshot();
  harness.state_machine.handle_message(display_helper::v2::RevertCommand {harness.cancellation.current_generation()});
  ASSERT_TRUE(harness.dispatcher.recovery_completion);

  display_helper::v2::RevertCommand duplicate {harness.cancellation.current_generation()};
  duplicate.from_disconnect = true;
  harness.state_machine.handle_message(duplicate);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Recovery);
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);

  display_helper::v2::RecoveryOutcome failed;
  failed.display_may_have_changed = true;
  harness.dispatcher.recovery_completion(failed);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::EventLoop);
  EXPECT_TRUE(harness.state_machine.recovery_armed());
}

TEST(DisplayHelperV2StateMachine, TerminalUncommittedApplyResetsStagedStateBeforeReplacement) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest first;
  first.configuration = display_device::SingleDisplayConfiguration {};
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {first, harness.cancellation.current_generation()});

  display_helper::v2::ApplyOutcome failed;
  failed.status = display_helper::v2::ApplyStatus::Fatal;
  failed.staged_state_prepared = true;
  harness.dispatcher.apply_completion(failed);
  harness.drain_messages();

  EXPECT_EQ(harness.dispatcher.reset_dispatch_count, 1);
  ASSERT_TRUE(harness.dispatcher.reset_completion);

  display_helper::v2::ApplyRequest replacement;
  replacement.configuration = display_device::SingleDisplayConfiguration {};
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {replacement, harness.cancellation.current_generation()});
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);

  harness.dispatcher.reset_completion(true);
  harness.drain_messages();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 2);
}

TEST(DisplayHelperV2StateMachine, RetryableApplyResetsPreparedSettingsTransactionState) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});

  display_helper::v2::ApplyOutcome retry;
  retry.status = display_helper::v2::ApplyStatus::Retryable;
  retry.staged_state_prepared = true;
  harness.dispatcher.apply_completion(retry);
  harness.drain_messages();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  EXPECT_EQ(harness.dispatcher.reset_dispatch_count, 1);
  ASSERT_TRUE(harness.dispatcher.reset_completion);
  harness.dispatcher.reset_completion(true);
  harness.drain_messages();
}

TEST(DisplayHelperV2StateMachine, StaleResetCompletionReleasesApplyBarrier) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest first;
  first.configuration = display_device::SingleDisplayConfiguration {};
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {first, harness.cancellation.current_generation()});

  display_helper::v2::ApplyOutcome failed;
  failed.status = display_helper::v2::ApplyStatus::Fatal;
  failed.staged_state_prepared = true;
  harness.dispatcher.apply_completion(failed);
  harness.drain_messages();
  ASSERT_TRUE(harness.dispatcher.reset_completion);

  display_helper::v2::ApplyRequest replacement;
  replacement.configuration = display_device::SingleDisplayConfiguration {};
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {replacement, harness.cancellation.current_generation()});
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);

  // A cancellation can arrive while the non-cancellable backend reset is
  // queued. Its completion must still retire the barrier and release APPLY.
  harness.cancellation.cancel();
  harness.dispatcher.reset_completion(true);
  harness.drain_messages();

  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 2);
}

TEST(DisplayHelperV2StateMachine, ExportGoldenCapturesSnapshotWithBlacklist) {
  StateMachineHarness harness;
  harness.add_active_device("A");
  harness.add_active_device("B");

  display_device::DisplaySettingsSnapshot snapshot;
  snapshot.m_topology = {{"A", "B"}};
  snapshot.m_modes["A"] = display_device::DisplayMode {
    display_device::Resolution {3840, 2160},
    display_device::Rational {143857, 1000}
  };
  snapshot.m_modes["B"] = display_device::DisplayMode {
    display_device::Resolution {1920, 1080},
    display_device::Rational {180, 1}
  };
  snapshot.m_hdr_states["A"] = std::nullopt;
  snapshot.m_hdr_states["B"] = std::nullopt;
  snapshot.m_primary_device = "A";
  snapshot.m_origins["A"] = display_device::Point {0, 0};
  snapshot.m_origins["B"] = display_device::Point {-1920, 0};
  harness.display_settings.snapshot = snapshot;

  display_helper::v2::SnapshotCommandPayload payload;
  payload.exclude_devices = {"B"};
  payload.update_exclusions = true;
  harness.state_machine.handle_message(display_helper::v2::ExportGoldenCommand {payload, harness.cancellation.current_generation()});

  auto stored = harness.storage.load(display_helper::v2::SnapshotTier::Golden);
  ASSERT_TRUE(stored.has_value());
  EXPECT_EQ(stored->m_topology.size(), 1u);
  ASSERT_EQ(stored->m_topology.front().size(), 1u);
  EXPECT_EQ(stored->m_topology.front().front(), "A");
  EXPECT_EQ(stored->m_modes.count("B"), 0u);
  ASSERT_EQ(stored->m_modes.count("A"), 1u);
  EXPECT_EQ(stored->m_modes.at("A").m_resolution.m_width, 3840u);
  EXPECT_EQ(stored->m_modes.at("A").m_resolution.m_height, 2160u);
  EXPECT_EQ(stored->m_modes.at("A").m_refresh_rate.m_numerator, 143857u);
  EXPECT_EQ(stored->m_modes.at("A").m_refresh_rate.m_denominator, 1000u);
  EXPECT_EQ(stored->m_primary_device, "A");
  ASSERT_EQ(stored->m_origins.count("A"), 1u);
  EXPECT_EQ(stored->m_origins.at("A").m_x, 0);
  EXPECT_EQ(stored->m_origins.at("A").m_y, 0);
  EXPECT_EQ(stored->m_origins.count("B"), 0u);
}

TEST(DisplayHelperV2StateMachine, SnapshotCurrentRefreshesPreservingPrevious) {
  StateMachineHarness harness;
  harness.add_active_device("new");

  auto previous = make_snapshot("old");
  ASSERT_TRUE(harness.storage.save(display_helper::v2::SnapshotTier::Current, previous));

  auto current = make_snapshot("new");
  harness.display_settings.snapshot = current;

  display_helper::v2::SnapshotCommandPayload payload;
  harness.state_machine.handle_message(display_helper::v2::SnapshotCurrentCommand {payload, harness.cancellation.current_generation()});

  auto stored_prev = harness.storage.load(display_helper::v2::SnapshotTier::Previous);
  ASSERT_TRUE(stored_prev.has_value());
  EXPECT_TRUE(display_helper::v2::topology::equal_snapshot(*stored_prev, previous));

  auto stored_current = harness.storage.load(display_helper::v2::SnapshotTier::Current);
  ASSERT_TRUE(stored_current.has_value());
  EXPECT_TRUE(display_helper::v2::topology::equal_snapshot(*stored_current, current));
  ASSERT_TRUE(harness.snapshot_result.has_value());
  EXPECT_TRUE(*harness.snapshot_result);
}

TEST(DisplayHelperV2StateMachine, SnapshotCurrentPersistsModesAndOriginsForEveryActiveOutput) {
  StateMachineHarness harness;
  harness.add_active_device("A");
  harness.add_active_device("B");

  display_device::DisplaySettingsSnapshot captured;
  captured.m_topology = {{"A", "B"}};
  captured.m_modes["A"] = display_device::DisplayMode {
    display_device::Resolution {3840, 2160},
    display_device::Rational {143857, 1000}
  };
  captured.m_modes["B"] = display_device::DisplayMode {
    display_device::Resolution {1920, 1080},
    display_device::Rational {180, 1}
  };
  captured.m_origins["A"] = display_device::Point {0, 0};
  captured.m_origins["B"] = display_device::Point {-1920, 0};
  harness.display_settings.snapshot = captured;

  display_helper::v2::SnapshotCommandPayload payload;
  harness.state_machine.handle_message(display_helper::v2::SnapshotCurrentCommand {payload, harness.cancellation.current_generation()});

  ASSERT_TRUE(harness.snapshot_result.has_value());
  EXPECT_TRUE(*harness.snapshot_result);
  const auto stored = harness.storage.load(display_helper::v2::SnapshotTier::Current);
  ASSERT_TRUE(stored.has_value());
  EXPECT_EQ(stored->m_modes.size(), 2u);
  EXPECT_EQ(stored->m_modes.at("A").m_refresh_rate.m_numerator, 143857u);
  EXPECT_EQ(stored->m_modes.at("A").m_refresh_rate.m_denominator, 1000u);
  EXPECT_EQ(stored->m_modes.at("B").m_refresh_rate.m_numerator, 180u);
  EXPECT_EQ(stored->m_modes.at("B").m_refresh_rate.m_denominator, 1u);
  EXPECT_EQ(stored->m_origins.at("A").m_x, 0);
  EXPECT_EQ(stored->m_origins.at("B").m_x, -1920);
}

TEST(DisplayHelperV2StateMachine, SnapshotCurrentRejectsCaptureMissingActiveOutputOrigin) {
  StateMachineHarness harness;
  harness.add_active_device("A");
  harness.add_active_device("B");

  display_device::DisplaySettingsSnapshot existing;
  existing.m_topology = {{"A", "B"}};
  existing.m_modes["A"] = display_device::DisplayMode {
    display_device::Resolution {3840, 2160},
    display_device::Rational {143857, 1000}
  };
  existing.m_modes["B"] = display_device::DisplayMode {
    display_device::Resolution {1920, 1080},
    display_device::Rational {180, 1}
  };
  existing.m_origins["A"] = display_device::Point {0, 0};
  existing.m_origins["B"] = display_device::Point {-1920, 0};
  ASSERT_TRUE(harness.storage.save(display_helper::v2::SnapshotTier::Current, existing));
  const auto previous = make_snapshot("OLD");
  ASSERT_TRUE(harness.storage.save(display_helper::v2::SnapshotTier::Previous, previous));

  auto incomplete = existing;
  incomplete.m_origins.erase("B");
  harness.display_settings.snapshot = incomplete;

  display_helper::v2::SnapshotCommandPayload payload;
  harness.state_machine.handle_message(display_helper::v2::SnapshotCurrentCommand {payload, harness.cancellation.current_generation()});

  ASSERT_TRUE(harness.snapshot_result.has_value());
  EXPECT_FALSE(*harness.snapshot_result);
  const auto stored_current = harness.storage.load(display_helper::v2::SnapshotTier::Current);
  ASSERT_TRUE(stored_current.has_value());
  EXPECT_EQ(stored_current->m_topology, existing.m_topology);
  ASSERT_EQ(stored_current->m_modes.size(), 2u);
  EXPECT_EQ(stored_current->m_modes.at("A").m_refresh_rate.m_numerator, 143857u);
  EXPECT_EQ(stored_current->m_modes.at("B").m_refresh_rate.m_numerator, 180u);
  ASSERT_EQ(stored_current->m_origins.size(), 2u);
  EXPECT_EQ(stored_current->m_origins.at("B").m_x, -1920);
  const auto stored_previous = harness.storage.load(display_helper::v2::SnapshotTier::Previous);
  ASSERT_TRUE(stored_previous.has_value());
  EXPECT_EQ(stored_previous->m_topology, previous.m_topology);
}

// f3841ad8: APPLY with no session baseline on disk must self-capture the
// pre-apply state so REVERT always has something to restore.
TEST(DisplayHelperV2StateMachine, ApplySelfCapturesBaselineWhenMissing) {
  StateMachineHarness harness;
  harness.add_active_device("PHYS");
  harness.display_settings.snapshot = make_snapshot("PHYS");

  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};

  EXPECT_FALSE(harness.storage.exists(display_helper::v2::SnapshotTier::Current));
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});

  auto baseline = harness.storage.load(display_helper::v2::SnapshotTier::Current);
  ASSERT_TRUE(baseline.has_value());
  EXPECT_EQ(baseline->m_topology.front().front(), "PHYS");
}

TEST(DisplayHelperV2StateMachine, ApplyKeepsExistingBaseline) {
  StateMachineHarness harness;
  harness.add_active_device("PHYS");
  harness.display_settings.snapshot = make_snapshot("PHYS");

  auto existing = make_snapshot("EXISTING");
  ASSERT_TRUE(harness.storage.save(display_helper::v2::SnapshotTier::Current, existing));

  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});

  auto baseline = harness.storage.load(display_helper::v2::SnapshotTier::Current);
  ASSERT_TRUE(baseline.has_value());
  EXPECT_TRUE(display_helper::v2::topology::equal_snapshot(*baseline, existing));
}

// 72b0d996: stream-start probes must not cancel an in-flight unconfirmed restore.
TEST(DisplayHelperV2StateMachine, DisarmIgnoredWhileRestoreUnconfirmed) {
  StateMachineHarness harness;
  harness.seed_current_snapshot();

  harness.state_machine.handle_message(display_helper::v2::RevertCommand {harness.cancellation.current_generation()});
  display_helper::v2::RecoveryOutcome recovery_fail;
  recovery_fail.success = false;
  harness.dispatcher.recovery_completion(recovery_fail);
  harness.drain_messages();
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::EventLoop);

  // A real RecoveryOperation marks the attempt unconfirmed; simulate that here.
  harness.restore_state.restore_attempted_unconfirmed.store(true);

  harness.state_machine.handle_message(display_helper::v2::DisarmCommand {harness.cancellation.current_generation()});
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::EventLoop);
  EXPECT_TRUE(harness.state_machine.recovery_armed());
  EXPECT_EQ(harness.task_manager.deleted, 0);
}

// 72b0d996: SNAPSHOT_CURRENT must not overwrite the baseline mid-restore.
TEST(DisplayHelperV2StateMachine, SnapshotCurrentSkippedWhileRestorePending) {
  StateMachineHarness harness;
  harness.add_active_device("new");
  harness.seed_current_snapshot("old");

  harness.state_machine.handle_message(display_helper::v2::RevertCommand {harness.cancellation.current_generation()});
  display_helper::v2::RecoveryOutcome recovery_fail;
  recovery_fail.success = false;
  harness.dispatcher.recovery_completion(recovery_fail);
  harness.drain_messages();
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::EventLoop);

  harness.display_settings.snapshot = make_snapshot("new");
  display_helper::v2::SnapshotCommandPayload payload;
  harness.state_machine.handle_message(display_helper::v2::SnapshotCurrentCommand {payload, harness.cancellation.current_generation()});

  auto stored_current = harness.storage.load(display_helper::v2::SnapshotTier::Current);
  ASSERT_TRUE(stored_current.has_value());
  EXPECT_EQ(stored_current->m_topology.front().front(), "old");
  ASSERT_TRUE(harness.snapshot_result.has_value());
  EXPECT_FALSE(*harness.snapshot_result);
}

TEST(DisplayHelperV2StateMachine, SnapshotCurrentSkippedWhileApplyIsInFlight) {
  StateMachineHarness harness;
  harness.add_active_device("new");
  harness.seed_current_snapshot("old");

  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});

  harness.display_settings.snapshot = make_snapshot("new");
  display_helper::v2::SnapshotCommandPayload payload;
  harness.state_machine.handle_message(display_helper::v2::SnapshotCurrentCommand {payload, harness.cancellation.current_generation()});

  auto stored_current = harness.storage.load(display_helper::v2::SnapshotTier::Current);
  ASSERT_TRUE(stored_current.has_value());
  EXPECT_EQ(stored_current->m_topology.front().front(), "old");
  ASSERT_TRUE(harness.snapshot_result.has_value());
  EXPECT_FALSE(*harness.snapshot_result);
}

TEST(DisplayHelperV2StateMachine, ResetSerializesBehindApplyWithoutCancellingSession) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});

  harness.state_machine.handle_message(display_helper::v2::ResetCommand {harness.cancellation.current_generation()});

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::InProgress);
  EXPECT_EQ(harness.dispatcher.reset_dispatch_count, 0);

  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Verification);
  EXPECT_EQ(harness.dispatcher.reset_dispatch_count, 1);
  EXPECT_EQ(harness.task_manager.deleted, 0);
  ASSERT_TRUE(harness.dispatcher.reset_completion);
  harness.dispatcher.reset_completion(true);
  harness.drain_messages();

  ASSERT_TRUE(harness.dispatcher.verification_completion);
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
  EXPECT_TRUE(harness.state_machine.recovery_armed());
  EXPECT_EQ(harness.task_manager.deleted, 0);
}

TEST(DisplayHelperV2StateMachine, ChangedIdentityWaitsForActiveResetBarrier) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "virtual_old";
  request.virtual_layout = "extended";
  harness.virtual_display.current_device_id = "virtual_old";

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
    request,
    harness.cancellation.current_generation(),
  });
  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();
  ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);

  harness.state_machine.handle_message(display_helper::v2::ResetCommand {
    harness.cancellation.current_generation(),
  });
  ASSERT_EQ(harness.dispatcher.reset_dispatch_count, 1);
  ASSERT_TRUE(harness.dispatcher.reset_completion);

  harness.virtual_display.current_device_id = "virtual_new";
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation(),
  });
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);

  harness.dispatcher.reset_completion(true);
  harness.drain_messages();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  ASSERT_TRUE(harness.dispatcher.apply_request.configuration);
  EXPECT_EQ(harness.dispatcher.apply_request.configuration->m_device_id, "virtual_new");
}

TEST(DisplayHelperV2StateMachine, ResetDuringRecoveryDoesNotCancelOrDeleteRecoveryGuard) {
  StateMachineHarness harness;
  harness.seed_current_snapshot();
  harness.state_machine.handle_message(display_helper::v2::RevertCommand {harness.cancellation.current_generation()});
  ASSERT_TRUE(harness.dispatcher.recovery_completion);

  harness.state_machine.handle_message(display_helper::v2::ResetCommand {harness.cancellation.current_generation()});
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Recovery);
  EXPECT_EQ(harness.dispatcher.reset_dispatch_count, 0);
  EXPECT_EQ(harness.task_manager.deleted, 0);

  display_helper::v2::RecoveryOutcome failed;
  harness.dispatcher.recovery_completion(failed);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::EventLoop);
  EXPECT_TRUE(harness.state_machine.recovery_armed());
  EXPECT_EQ(harness.task_manager.deleted, 0);
  EXPECT_EQ(harness.dispatcher.reset_dispatch_count, 1);
  ASSERT_TRUE(harness.dispatcher.reset_completion);
  harness.dispatcher.reset_completion(true);
  harness.drain_messages();
}

TEST(DisplayHelperV2StateMachine, RecoveryExitWaitsForQueuedResetCompletion) {
  StateMachineHarness harness;
  harness.seed_current_snapshot();
  harness.state_machine.handle_message(display_helper::v2::RevertCommand {harness.cancellation.current_generation()});
  ASSERT_TRUE(harness.dispatcher.recovery_completion);

  harness.state_machine.handle_message(display_helper::v2::ResetCommand {harness.cancellation.current_generation()});
  display_helper::v2::RecoveryOutcome recovered;
  recovered.success = true;
  recovered.snapshot = make_snapshot("A");
  recovered.display_may_have_changed = true;
  harness.dispatcher.recovery_completion(recovered);
  harness.drain_messages();
  ASSERT_TRUE(harness.dispatcher.recovery_validation_completion);

  harness.dispatcher.recovery_validation_completion(true);
  harness.drain_messages();

  EXPECT_EQ(harness.dispatcher.reset_dispatch_count, 1);
  EXPECT_FALSE(harness.exit_code.has_value());
  ASSERT_TRUE(harness.dispatcher.reset_completion);
  harness.dispatcher.reset_completion(true);
  harness.drain_messages();

  ASSERT_TRUE(harness.exit_code.has_value());
  EXPECT_EQ(*harness.exit_code, 0);
}

TEST(DisplayHelperV2StateMachine, FailedRecoveryStagedResetRetriesBeforeReusingHelper) {
  StateMachineHarness harness;
  harness.seed_current_snapshot();

  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});
  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  applied.staged_state_prepared = true;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  ASSERT_TRUE(harness.dispatcher.verification_completion);
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();

  harness.state_machine.handle_message(display_helper::v2::RevertCommand {harness.cancellation.current_generation()});
  display_helper::v2::RecoveryOutcome recovered;
  recovered.success = true;
  recovered.snapshot = make_snapshot("A");
  recovered.staged_state_reset_attempted = true;
  recovered.staged_state_reset_succeeded = false;
  harness.dispatcher.recovery_completion(recovered);
  harness.drain_messages();
  ASSERT_TRUE(harness.dispatcher.recovery_validation_completion);
  harness.dispatcher.recovery_validation_completion(true);
  harness.drain_messages();

  EXPECT_EQ(harness.dispatcher.reset_dispatch_count, 1);
  EXPECT_FALSE(harness.exit_code.has_value());
  ASSERT_TRUE(harness.dispatcher.reset_completion);
  harness.dispatcher.reset_completion(false);
  harness.drain_messages();

  ASSERT_TRUE(harness.exit_code.has_value());
  EXPECT_EQ(*harness.exit_code, 1);
}

TEST(DisplayHelperV2StateMachine, ApplyPublishesDisconnectPolicyBeforeWorkerCompletes) {
  StateMachineHarness harness;
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.restore_on_disconnect = false;

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});

  EXPECT_FALSE(harness.restore_state.restore_on_disconnect.load(std::memory_order_acquire));
}

// 3b7a52c4 / 0add1f80: paused sessions with revert_on_disconnect=false must keep
// their display state when the connection drops.
TEST(DisplayHelperV2StateMachine, NoRevertOnDisconnectWhenPolicyFalse) {
  StateMachineHarness harness;
  harness.seed_current_snapshot();

  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.restore_on_disconnect = false;
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});

  display_helper::v2::ApplyOutcome applied;
  applied.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  ASSERT_TRUE(harness.dispatcher.verification_completion);
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();
  ASSERT_TRUE(harness.state_machine.recovery_armed());

  display_helper::v2::RevertCommand disconnect_revert {harness.cancellation.current_generation()};
  disconnect_revert.from_disconnect = true;
  harness.state_machine.handle_message(disconnect_revert);

  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 0);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
  EXPECT_EQ(harness.task_manager.deleted, 1);

  // An explicit client REVERT still restores.
  harness.state_machine.handle_message(display_helper::v2::RevertCommand {harness.cancellation.current_generation()});
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Recovery);
}

TEST(DisplayHelperV2StateMachine, ExplicitRevertSurvivesLaterDisconnectWhenPolicyFalse) {
  StateMachineHarness harness;
  harness.seed_current_snapshot();
  harness.restore_state.restore_on_disconnect.store(false, std::memory_order_release);

  harness.state_machine.handle_message(display_helper::v2::RevertCommand {
    harness.cancellation.current_generation(),
  });
  ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::Recovery);
  ASSERT_TRUE(harness.dispatcher.recovery_completion);

  display_helper::v2::RecoveryOutcome failed;
  failed.success = false;
  harness.dispatcher.recovery_completion(failed);
  harness.drain_messages();
  ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::EventLoop);

  display_helper::v2::RevertCommand disconnect {harness.cancellation.current_generation()};
  disconnect.from_disconnect = true;
  harness.state_machine.handle_message(disconnect);

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::EventLoop);
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
  harness.clock.advance(std::chrono::seconds(1));
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Recovery);
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
}

// Restore retry pacing: failed attempts back off without event-driven resets,
// and an exhausted window pauses attempts until new evidence opens another.
TEST(DisplayHelperV2StateMachine, TickDrivesScheduledRestoreRetries) {
  StateMachineHarness harness;
  harness.seed_current_snapshot();

  harness.state_machine.handle_message(display_helper::v2::RevertCommand {harness.cancellation.current_generation()});
  display_helper::v2::RecoveryOutcome recovery_fail;
  recovery_fail.success = false;
  harness.dispatcher.recovery_completion(recovery_fail);
  harness.drain_messages();
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::EventLoop);
  const int dispatches_after_first = harness.dispatcher.recovery_dispatch_count;

  // Backoff (1s after first failure): an immediate tick must not retry.
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, dispatches_after_first);

  // After the backoff elapses, the tick retries.
  harness.clock.advance(std::chrono::milliseconds(1100));
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, dispatches_after_first + 1);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Recovery);

  // Fail again, then exhaust the primary window: ticks stop retrying.
  harness.dispatcher.recovery_completion(recovery_fail);
  harness.drain_messages();
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::EventLoop);
  harness.clock.advance(std::chrono::minutes(3));
  harness.state_machine.handle_tick();
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, dispatches_after_first + 1);
}

TEST(DisplayHelperV2StateMachine, DisconnectAndHeartbeatLeaveExhaustedRecoveryIdle) {
  for (const bool heartbeat : {false, true}) {
    SCOPED_TRACE(heartbeat);
    StateMachineHarness harness;
    harness.seed_current_snapshot();
    harness.state_machine.handle_message(display_helper::v2::RevertCommand {harness.cancellation.current_generation()});
    harness.dispatcher.recovery_completion({});
    harness.drain_messages();
    ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::EventLoop);

    harness.clock.advance(std::chrono::minutes(3));
    harness.state_machine.handle_tick();
    ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, 1);

    if (heartbeat) {
      harness.state_machine.handle_message(display_helper::v2::HelperEventMessage {
        display_helper::v2::HelperEvent::HeartbeatTimeout, harness.cancellation.current_generation()
      });
    } else {
      harness.state_machine.handle_message(display_helper::v2::RevertCommand {
        .generation = harness.cancellation.current_generation(),
        .from_disconnect = true,
      });
    }
    EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::EventLoop);
    EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);

    // An explicit restore request still opens a new window.
    harness.state_machine.handle_message(display_helper::v2::RevertCommand {harness.cancellation.current_generation()});
    EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Recovery);
    EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
  }
}

TEST(DisplayHelperV2StateMachine, SnapshotCurrentRefreshFailureKeepsBaseline) {
  StateMachineHarness harness;
  // No enumerated devices: the capture filter rejects the new snapshot, so the
  // existing baseline chain must remain untouched (53cd8b4c / 62839421).

  auto previous = make_snapshot("old");
  ASSERT_TRUE(harness.storage.save(display_helper::v2::SnapshotTier::Current, previous));
  harness.display_settings.snapshot = make_snapshot("new");

  display_helper::v2::SnapshotCommandPayload payload;
  harness.state_machine.handle_message(display_helper::v2::SnapshotCurrentCommand {payload, harness.cancellation.current_generation()});

  auto stored_current = harness.storage.load(display_helper::v2::SnapshotTier::Current);
  ASSERT_TRUE(stored_current.has_value());
  EXPECT_TRUE(display_helper::v2::topology::equal_snapshot(*stored_current, previous));
  EXPECT_FALSE(harness.storage.load(display_helper::v2::SnapshotTier::Previous).has_value());
  ASSERT_TRUE(harness.snapshot_result.has_value());
  EXPECT_FALSE(*harness.snapshot_result);
}

namespace {
  constexpr auto kReturnedPhysicalBaseline = "{41c6e8b8-0f2b-594c-b86b-b776dbd7e8e9}";

  void start_physical_baseline_recovery(StateMachineHarness &harness) {
    harness.seed_current_snapshot(kReturnedPhysicalBaseline);
    ASSERT_TRUE(harness.storage.save(
      display_helper::v2::SnapshotTier::Golden,
      make_snapshot(kReturnedPhysicalBaseline)
    ));
    display_helper::v2::RevertCommand command {harness.cancellation.current_generation()};
    command.immediate = true;
    command.always_restore_from_golden = true;
    harness.state_machine.handle_message(command);
    // The final attempt can outlive the bounded polling window, as in #516.
    harness.clock.advance(std::chrono::minutes(2) + std::chrono::milliseconds(1));
  }

  void fail_physical_baseline_recovery(StateMachineHarness &harness) {
    display_helper::v2::RecoveryOutcome failure;
    harness.dispatcher.recovery_completion(failure);
    harness.drain_messages();
    ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::EventLoop);
    harness.state_machine.handle_tick();
  }
}  // namespace

TEST(DisplayHelperV2StateMachine, ReturnedPhysicalBaselineInsideQuietPeriodGetsDeferredRecovery) {
  StateMachineHarness harness;
  start_physical_baseline_recovery(harness);
  fail_physical_baseline_recovery(harness);
  harness.clock.advance(std::chrono::milliseconds(210));
  // A powered-off baseline target can return connected but inactive. Restore
  // owns its saved active intent; the event must not invent another topology.
  harness.add_inactive_device(kReturnedPhysicalBaseline);
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {display_helper::v2::DisplayEvent::DeviceArrival, harness.cancellation.current_generation()});
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
  harness.clock.advance(std::chrono::milliseconds(999));
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
  harness.clock.advance(std::chrono::milliseconds(1));
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Recovery);
  EXPECT_EQ(harness.dispatcher.recovery_delay, std::chrono::milliseconds(0));
  ASSERT_TRUE(harness.storage.load(display_helper::v2::SnapshotTier::Golden));
  EXPECT_EQ(harness.storage.load(display_helper::v2::SnapshotTier::Golden)->m_topology, (display_device::ActiveTopology {{kReturnedPhysicalBaseline}}));
}

TEST(DisplayHelperV2StateMachine, ReturnedPhysicalBaselineOutsideQuietPeriodStartsRecovery) {
  StateMachineHarness harness;
  start_physical_baseline_recovery(harness);
  fail_physical_baseline_recovery(harness);
  harness.add_inactive_device(kReturnedPhysicalBaseline);
  harness.clock.advance(std::chrono::milliseconds(1001));
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {display_helper::v2::DisplayEvent::DisplayChange, harness.cancellation.current_generation()});
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
}

TEST(DisplayHelperV2StateMachine, PhysicalReturnDuringRecoverySurvivesFailedWorker) {
  StateMachineHarness harness;
  start_physical_baseline_recovery(harness);
  harness.add_inactive_device(kReturnedPhysicalBaseline);
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {display_helper::v2::DisplayEvent::DeviceArrival, harness.cancellation.current_generation()});
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
  fail_physical_baseline_recovery(harness);
  harness.clock.advance(std::chrono::milliseconds(1000));
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
}

TEST(DisplayHelperV2StateMachine, PhysicalReturnDuringValidationSurvivesFailedGate) {
  StateMachineHarness harness;
  start_physical_baseline_recovery(harness);
  display_helper::v2::RecoveryOutcome recovered;
  recovered.success = true;
  recovered.snapshot = make_snapshot(kReturnedPhysicalBaseline);
  harness.dispatcher.recovery_completion(recovered);
  harness.drain_messages();
  ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::RecoveryValidation);
  harness.add_inactive_device(kReturnedPhysicalBaseline);
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {display_helper::v2::DisplayEvent::DeviceArrival, harness.cancellation.current_generation()});
  harness.dispatcher.recovery_validation_completion(false);
  harness.drain_messages();
  harness.clock.advance(std::chrono::milliseconds(1000));
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
}

TEST(DisplayHelperV2StateMachine, DeferredRecoveryFeedbackDoesNotReopenWindowWithoutPhysicalReturn) {
  for (const bool already_present : {false, true}) {
    StateMachineHarness harness;
    if (already_present) {
      harness.add_inactive_device(kReturnedPhysicalBaseline);
    }
    start_physical_baseline_recovery(harness);
    fail_physical_baseline_recovery(harness);
    for (int i = 0; i < 4; ++i) {
      harness.clock.advance(std::chrono::milliseconds(200));
      harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {display_helper::v2::DisplayEvent::DeviceArrival, harness.cancellation.current_generation()});
    }
    harness.clock.advance(std::chrono::milliseconds(1000));
    harness.state_machine.handle_tick();
    harness.clock.advance(std::chrono::minutes(1));
    harness.state_machine.handle_tick();
    EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
  }
}

TEST(DisplayHelperV2StateMachine, DeferredRecoveryRespectsBaselineMembershipAndExclusions) {
  for (const bool excluded : {false, true}) {
    StateMachineHarness harness;
    if (excluded) {
      harness.state_machine.set_snapshot_blacklist({kReturnedPhysicalBaseline});
    }
    start_physical_baseline_recovery(harness);
    fail_physical_baseline_recovery(harness);
    harness.add_inactive_device(excluded ? kReturnedPhysicalBaseline : "intentionally_disabled_other_monitor");
    harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {display_helper::v2::DisplayEvent::DeviceArrival, harness.cancellation.current_generation()});
    harness.clock.advance(std::chrono::milliseconds(1000));
    harness.state_machine.handle_tick();
    EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
  }
}

TEST(DisplayHelperV2StateMachine, DeferredRecoveryRejectsRetiredEventOwnership) {
  for (const bool retired_connection : {false, true}) {
    StateMachineHarness harness;
    std::uint64_t epoch = 7;
    harness.state_machine.set_connection_epoch_provider([&] {
      return epoch;
    });
    start_physical_baseline_recovery(harness);
    fail_physical_baseline_recovery(harness);
    harness.add_inactive_device(kReturnedPhysicalBaseline);
    harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {.event = display_helper::v2::DisplayEvent::DeviceArrival, .generation = harness.cancellation.current_generation(), .connection_epoch = epoch});
    if (retired_connection) {
      ++epoch;
    } else {
      harness.cancellation.cancel();
    }
    harness.clock.advance(std::chrono::milliseconds(1000));
    harness.state_machine.handle_tick();
    EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
  }
}

TEST(DisplayHelperV2StateMachine, ReplacementApplySupersedesDeferredPhysicalReturn) {
  StateMachineHarness harness;
  start_physical_baseline_recovery(harness);
  fail_physical_baseline_recovery(harness);
  harness.add_inactive_device(kReturnedPhysicalBaseline);
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {display_helper::v2::DisplayEvent::DeviceArrival, harness.cancellation.current_generation()});
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};
  request.configuration->m_device_id = "new_virtual_owner";
  request.virtual_layout = "exclusive";
  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});
  harness.clock.advance(std::chrono::seconds(2));
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
}

TEST(DisplayHelperV2Debounce, NewOwnerReplacesRetiredIdentityNotification) {
  for (const bool changed_connection : {false, true}) {
    display_helper::v2::DebouncedTrigger debouncer(std::chrono::milliseconds(500));
    const auto start = std::chrono::steady_clock::now();
    debouncer.notify(start, 42, 7, display_helper::v2::DisplayEvent::DeviceArrival);
    debouncer.notify(start + std::chrono::milliseconds(100), changed_connection ? 42 : 43, changed_connection ? 8 : 7, display_helper::v2::DisplayEvent::DisplayChange);
    const auto ticket = debouncer.take_if_due(start + std::chrono::milliseconds(600));
    ASSERT_TRUE(ticket);
    EXPECT_EQ(ticket->generation, changed_connection ? 42 : 43);
    EXPECT_EQ(ticket->connection_epoch, changed_connection ? 8 : 7);
    EXPECT_EQ(ticket->event, display_helper::v2::DisplayEvent::DisplayChange);
  }
}

TEST(DisplayHelperV2StateMachine, DeferredPhysicalReturnDoesNotResetActiveRecoveryBackoff) {
  StateMachineHarness harness;
  harness.seed_current_snapshot(kReturnedPhysicalBaseline);
  display_helper::v2::RevertCommand command {harness.cancellation.current_generation()};
  command.immediate = true;
  harness.state_machine.handle_message(command);
  display_helper::v2::RecoveryOutcome failure;
  harness.dispatcher.recovery_completion(failure);
  harness.drain_messages();
  harness.add_inactive_device(kReturnedPhysicalBaseline);
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {display_helper::v2::DisplayEvent::DeviceArrival, harness.cancellation.current_generation()});
  harness.clock.advance(std::chrono::milliseconds(999));
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
  harness.clock.advance(std::chrono::milliseconds(1));
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
  // It joins the ordinary one-second backoff, rather than reopening a window
  // or dispatching an extra worker in response to the pending notification.
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
}

TEST(DisplayHelperV2StateMachine, DeferredReturnSurvivesBackoffPastOwnedWindowDeadline) {
  for (const bool return_after_quiet : {false, true}) {
    SCOPED_TRACE(return_after_quiet ? "return after quiet" : "return during worker");
    StateMachineHarness harness;
    harness.seed_current_snapshot(kReturnedPhysicalBaseline);
    display_helper::v2::RevertCommand command {harness.cancellation.current_generation()};
    command.immediate = true;
    harness.state_machine.handle_message(command);
    display_helper::v2::RecoveryOutcome failure;
    harness.dispatcher.recovery_completion(failure);
    harness.drain_messages();
    harness.clock.advance(std::chrono::seconds(1));
    harness.state_machine.handle_tick();
    ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
    harness.dispatcher.recovery_completion(failure);
    harness.drain_messages();
    harness.clock.advance(std::chrono::seconds(3));
    harness.state_machine.handle_tick();
    ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, 3);

    // This final worker fails at 118s. Its next 5s backoff is outside the 120s
    // owned window, even though feedback quiet settles inside that window.
    harness.clock.advance(std::chrono::seconds(114));
    if (!return_after_quiet) {
      harness.add_inactive_device(kReturnedPhysicalBaseline);
      harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {display_helper::v2::DisplayEvent::DeviceArrival, harness.cancellation.current_generation()});
    }
    harness.dispatcher.recovery_completion(failure);
    harness.drain_messages();
    harness.clock.advance(std::chrono::milliseconds(return_after_quiet ? 1500 : 1000));
    if (return_after_quiet) {
      harness.add_inactive_device(kReturnedPhysicalBaseline);
      harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {display_helper::v2::DisplayEvent::DeviceArrival, harness.cancellation.current_generation()});
    }
    harness.state_machine.handle_tick();
    EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 3);
    harness.clock.advance(std::chrono::milliseconds(return_after_quiet ? 501 : 1001));
    harness.state_machine.handle_tick();
    EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 4);
  }
}

TEST(DisplayHelperV2StateMachine, DeferredRecoveryNeverTreatsVirtualBaselineReturnAsPhysical) {
  StateMachineHarness harness;
  start_physical_baseline_recovery(harness);
  auto golden = make_snapshot("virtual_baseline");
  ASSERT_TRUE(harness.storage.save(display_helper::v2::SnapshotTier::Golden, golden));
  fail_physical_baseline_recovery(harness);
  harness.add_inactive_device("virtual_baseline");
  harness.display_settings.devices.back().m_edid = display_device::EdidData {};
  harness.display_settings.devices.back().m_edid->m_manufacturer_id = "SDD";
  harness.display_settings.devices.back().m_edid->m_product_code = "50F6";
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {display_helper::v2::DisplayEvent::DeviceArrival, harness.cancellation.current_generation()});
  harness.clock.advance(std::chrono::milliseconds(1000));
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
}

TEST(DisplayHelperV2StateMachine, CoalescedArrivalAndRemovalRetainPhysicalReturnDuringRecovery) {
  StateMachineHarness harness;
  start_physical_baseline_recovery(harness);
  harness.add_inactive_device(kReturnedPhysicalBaseline);
  display_helper::v2::DebouncedTrigger debounce(std::chrono::milliseconds(500));
  debounce.notify(harness.clock.now(), harness.cancellation.current_generation(), 0, display_helper::v2::DisplayEvent::DeviceArrival);
  harness.clock.advance(std::chrono::milliseconds(100));
  debounce.notify(harness.clock.now(), harness.cancellation.current_generation(), 0, display_helper::v2::DisplayEvent::DeviceRemoval);
  harness.clock.advance(std::chrono::milliseconds(500));
  const auto ticket = debounce.take_if_due(harness.clock.now());
  ASSERT_TRUE(ticket);
  ASSERT_EQ(ticket->event, display_helper::v2::DisplayEvent::DeviceRemoval);
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {.event = ticket->event, .generation = ticket->generation, .connection_epoch = ticket->connection_epoch});
  fail_physical_baseline_recovery(harness);
  harness.clock.advance(std::chrono::milliseconds(1000));
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
}

TEST(DisplayHelperV2StateMachine, FailedPhysicalObservationDoesNotPreventAuthoritativeRecovery) {
  StateMachineHarness harness;
  harness.display_settings.throw_enumeration = true;
  start_physical_baseline_recovery(harness);
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
  fail_physical_baseline_recovery(harness);
  harness.display_settings.throw_enumeration = false;
  harness.add_inactive_device(kReturnedPhysicalBaseline);
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {display_helper::v2::DisplayEvent::DeviceArrival, harness.cancellation.current_generation()});
  harness.clock.advance(std::chrono::milliseconds(1000));
  harness.state_machine.handle_tick();
  // Unknown prior presence cannot prove a return or reset exhausted backoff.
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
}

TEST(DisplayHelperV2StateMachine, FailedEnumerationCannotBecomeDeferredPhysicalReturnEvidence) {
  StateMachineHarness harness;
  harness.add_inactive_device(kReturnedPhysicalBaseline);
  harness.display_settings.query_display_config_unavailable = true;
  start_physical_baseline_recovery(harness);
  ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, 1);

  // The same baseline monitor remains present, but the initial observation
  // could not establish whether it was connected or absent. The legacy list
  // API still reports empty, matching libdisplaydevice's failure behavior.
  EXPECT_TRUE(harness.display_settings.enumerate(display_device::DeviceEnumerationDetail::Minimal).empty());
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation()
  });
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);

  fail_physical_baseline_recovery(harness);
  harness.display_settings.query_display_config_unavailable = false;
  harness.clock.advance(std::chrono::milliseconds(1000));
  harness.state_machine.handle_tick();

  // A later successful enumeration of the already-present monitor cannot
  // convert the earlier unknown sample into evidence of a physical return.
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
}

TEST(DisplayHelperV2StateMachine, VerifiedAbsenceAllowsSavedMonitorReturn) {
  using namespace display_helper::v2;
  for (const bool initial_observation_unknown : {false, true}) {
    SCOPED_TRACE(initial_observation_unknown);
    StateMachineHarness harness;
    harness.add_inactive_device(kReturnedPhysicalBaseline);
    harness.display_settings.query_display_config_unavailable = initial_observation_unknown;
    start_physical_baseline_recovery(harness);

    harness.display_settings.query_display_config_unavailable = false;
    harness.display_settings.devices.clear();
    harness.state_machine.handle_message(DisplayEventMessage {
      DisplayEvent::DeviceRemoval, harness.cancellation.current_generation()
    });
    fail_physical_baseline_recovery(harness);
    harness.clock.advance(std::chrono::seconds(1));
    harness.state_machine.handle_tick();
    ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, 1);

    harness.add_inactive_device(kReturnedPhysicalBaseline);
    harness.state_machine.handle_message(DisplayEventMessage {
      DisplayEvent::DeviceArrival, harness.cancellation.current_generation()
    });
    EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
  }
}

TEST(DisplayHelperV2StateMachine, ReturningDisplayMakesAnotherSavedTierUsable) {
  using namespace display_helper::v2;
  for (const bool golden_first : {false, true}) {
    SCOPED_TRACE(golden_first);
    StateMachineHarness harness;
    const auto higher = golden_first ? SnapshotTier::Golden : SnapshotTier::Current;
    const auto fallback = golden_first ? SnapshotTier::Current : SnapshotTier::Golden;
    auto saved = make_snapshot("LG");
    saved.m_modes.at("LG").m_resolution = {3840, 2160};
    ASSERT_TRUE(harness.storage.save(higher, make_snapshot("TV")));
    ASSERT_TRUE(harness.storage.save(fallback, saved));
    harness.display_settings.snapshot = make_snapshot("VIRTUAL");
    harness.display_settings.topology = harness.display_settings.snapshot.m_topology;
    harness.display_settings.enact_restore = true;
    harness.display_settings.valid_topology_ids.insert("LG");
    harness.display_settings.apply_snapshot_ids.insert("LG");
    harness.state_machine.handle_message(RevertCommand {
      .generation = harness.cancellation.current_generation(),
      .always_restore_from_golden = golden_first,
      .immediate = true,
    });

    RecoveryOperation recovery {
      harness.display_settings, harness.storage, harness.golden_health,
      harness.restore_state, harness.clock
    };
    const auto failed = recovery.run(harness.cancellation.token());
    ASSERT_FALSE(failed.success);
    harness.dispatcher.recovery_completion(failed);
    harness.drain_messages();
    harness.clock.advance(std::chrono::minutes(3));
    harness.state_machine.handle_tick();

    harness.add_inactive_device("LG");
    harness.state_machine.handle_message(DisplayEventMessage {
      DisplayEvent::DeviceArrival, harness.cancellation.current_generation()
    });
    EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
    if (harness.state_machine.state() != State::Recovery) {
      continue;
    }
    const auto outcome = recovery.run(harness.cancellation.token());
    EXPECT_TRUE(topology::equal_snapshot(harness.display_settings.snapshot, saved));
    EXPECT_EQ(outcome.success, !golden_first);
  }
}

namespace {
  struct VirtualDesktopRecoveryHarness : StateMachineHarness {
    display_helper::v2::Snapshot baseline = make_snapshot("LG");
    display_helper::v2::RecoveryOperation recovery {
      display_settings, storage, golden_health, restore_state, clock
    };

    VirtualDesktopRecoveryHarness() {
      baseline.m_modes.at("LG").m_resolution = {3840, 2160};
      add_active_device("SunshineVirtualDisplay");
      display_settings.snapshot = make_snapshot("SunshineVirtualDisplay");
      display_settings.topology = display_settings.snapshot.m_topology;
      display_settings.enact_restore = true;
      display_settings.valid_topology_ids.insert("LG");
      display_settings.apply_snapshot_ids.insert("LG");
    }

    auto run_recovery() {
      const auto result = recovery.run(cancellation.token());
      dispatcher.recovery_completion(result);
      drain_messages();
      return result;
    }

    void exhaust_failed_window(std::chrono::seconds duration) {
      using namespace display_helper::v2;
      const auto end = clock.now() + duration;
      while (clock.now() <= end) {
        if (state_machine.state() == State::Recovery) {
          ASSERT_FALSE(run_recovery().success);
        }
        clock.advance(std::chrono::seconds(1));
        state_machine.handle_tick();
      }
      ASSERT_EQ(state_machine.state(), State::EventLoop);
    }

    void validate_restored_desktop() {
      using namespace display_helper::v2;
      const auto result = run_recovery();
      ASSERT_TRUE(result.success);
      ASSERT_TRUE(result.snapshot);
      ASSERT_EQ(state_machine.state(), State::RecoveryValidation);
      RecoveryValidationOperation validation {snapshot_service, clock};
      dispatcher.recovery_validation_completion(validation.run(*result.snapshot, cancellation.token()));
      drain_messages();
      EXPECT_EQ(state_machine.state(), State::Waiting);
      EXPECT_TRUE(topology::equal_snapshot(display_settings.snapshot, baseline));
    }
  };
}  // namespace

static void check_late_absence(bool unknown_baseline) {
  using namespace display_helper::v2;
  for (const auto event : {DisplayEvent::PowerResume, DisplayEvent::DisplayChange, DisplayEvent::DeviceArrival}) {
    for (const bool returns : {false, true}) {
      SCOPED_TRACE(static_cast<int>(event));
      SCOPED_TRACE(returns);
      VirtualDesktopRecoveryHarness harness;
      harness.add_inactive_device("LG");
      harness.display_settings.path_mapping_incomplete = unknown_baseline;
      ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
      harness.display_settings.topology_status = ApplyStatus::Retryable;
      harness.state_machine.handle_message(RevertCommand {
        .generation = harness.cancellation.current_generation(), .immediate = true,
      });
      harness.exhaust_failed_window(RestoreScheduler::kRestoreWindowPrimary);
      const auto attempts = harness.dispatcher.recovery_dispatch_count;
      const auto reads = harness.display_settings.checked_enumerations;
      harness.display_settings.topology_status = ApplyStatus::Ok;
      harness.display_settings.path_mapping_incomplete = false;
      harness.display_settings.devices.pop_back();
      const auto generation = harness.cancellation.current_generation();
      DebouncedTrigger debounce(std::chrono::milliseconds(500));
      if (!unknown_baseline && event == DisplayEvent::DeviceArrival) {
        debounce.notify(harness.clock.now(), generation, 0, DisplayEvent::DeviceRemoval);
      }
      debounce.notify(harness.clock.now(), generation, 0, event);
      harness.clock.advance(std::chrono::milliseconds(500));
      const auto burst = debounce.take_if_due(harness.clock.now());
      ASSERT_TRUE(burst);
      harness.state_machine.handle_message(*burst);
      ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, attempts);

      harness.clock.advance(std::chrono::milliseconds(200));
      if (returns) {
        harness.add_inactive_device("LG");
      }
      for (int tick = 0; tick < 5; ++tick) {
        harness.clock.advance(std::chrono::milliseconds(250));
        harness.state_machine.handle_tick();
      }
      EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, attempts + (returns ? 1 : 0));
      if (harness.state_machine.state() == State::Recovery) {
        harness.validate_restored_desktop();
      } else if (!returns) {
        EXPECT_EQ(harness.display_settings.checked_enumerations - reads, 4);
      }
      EXPECT_EQ(harness.display_settings.apply_snapshot_calls, returns ? 1 : 0);
    }
  }
}

TEST(DisplayHelperV2StateMachine, LateEventRechecksNewlyMissingSavedMonitor) {
  check_late_absence(false);
}

TEST(DisplayHelperV2StateMachine, FirstCheckedAbsenceAfterUnavailableWindowGetsBoundedRechecks) {
  check_late_absence(true);

  // Unknown followed directly by presence is not a return.
  using namespace display_helper::v2;
  VirtualDesktopRecoveryHarness harness;
  harness.add_inactive_device("LG");
  ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
  harness.display_settings.path_mapping_incomplete = true;
  harness.display_settings.topology_status = ApplyStatus::Retryable;
  harness.state_machine.handle_message(RevertCommand {
    .generation = harness.cancellation.current_generation(), .immediate = true,
  });
  harness.exhaust_failed_window(RestoreScheduler::kRestoreWindowPrimary);
  const auto attempts = harness.dispatcher.recovery_dispatch_count;
  harness.display_settings.path_mapping_incomplete = false;
  harness.display_settings.topology_status = ApplyStatus::Ok;
  harness.state_machine.handle_message(DisplayEventMessage {
    DisplayEvent::DeviceArrival, harness.cancellation.current_generation(),
  });
  harness.exhaust_failed_window(std::chrono::seconds(2));
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, attempts);
  EXPECT_EQ(harness.display_settings.apply_snapshot_calls, 0);
}

TEST(DisplayHelperV2StateMachine, StableIdReplugAcrossDebounceNeedsRecentCheckedRemoval) {
  using namespace display_helper::v2;
  using namespace std::chrono_literals;
  enum class Removal { Recent, Expired, Healthy, Retired, Superseded, Unknown, Feedback };
  for (const auto removal : {Removal::Expired, Removal::Healthy, Removal::Retired, Removal::Superseded,
                             Removal::Unknown, Removal::Feedback, Removal::Recent}) {
    SCOPED_TRACE(static_cast<int>(removal));
    VirtualDesktopRecoveryHarness harness;
    harness.add_inactive_device("LG");
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
    std::uint64_t epoch = 7;
    harness.state_machine.set_connection_epoch_provider([&] { return epoch; });
    auto &display = harness.display_settings;
    display.topology_status = ApplyStatus::Retryable;
    harness.state_machine.handle_message(RevertCommand {
      .generation = harness.cancellation.current_generation(), .connection_epoch = epoch, .immediate = true,
    });
    if (removal == Removal::Feedback) {
      harness.clock.advance(3min);
      ASSERT_FALSE(harness.run_recovery().success);
    } else {
      harness.exhaust_failed_window(RestoreScheduler::kRestoreWindowPrimary);
    }
    const auto attempts = harness.dispatcher.recovery_dispatch_count;
    if (removal == Removal::Healthy) {
      display.devices.clear();
      harness.add_active_device("LG");
      display.snapshot = make_snapshot("LG");
      display.topology = display.snapshot.m_topology;
    }

    // The helper services timers before delivering each debounced message.
    DebouncedTrigger debounce(500ms);
    const auto deliver = [&](DisplayEvent event) {
      debounce.notify(harness.clock.now(), harness.cancellation.current_generation(), epoch, event);
      for (int tick = 0; tick < 5; ++tick) {
        harness.clock.advance(100ms);
        harness.state_machine.handle_tick();
      }
      const auto message = debounce.take_if_due(harness.clock.now());
      ASSERT_TRUE(message);
      ASSERT_FALSE(message->device_replug);
      harness.state_machine.handle_message(*message);
    };
    display.path_mapping_incomplete = removal == Removal::Unknown;
    deliver(DisplayEvent::DeviceRemoval);
    ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, attempts);
    harness.clock.advance(removal == Removal::Expired ? 2s : 100ms);
    if (removal == Removal::Retired) {
      ++epoch;
    } else if (removal == Removal::Superseded) {
      harness.cancellation.cancel();
    }
    display.path_mapping_incomplete = false;
    display.topology_status = ApplyStatus::Ok;
    deliver(DisplayEvent::DeviceArrival);
    for (int tick = 0; tick < 15; ++tick) {
      harness.clock.advance(100ms);
      harness.state_machine.handle_tick();
    }
    if (removal == Removal::Recent) {
      ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, attempts + 1);
      harness.validate_restored_desktop();
      EXPECT_EQ(display.apply_snapshot_calls, 1);
    } else {
      EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, attempts);
      EXPECT_EQ(display.apply_snapshot_calls, 0);
    }
  }
}

TEST(DisplayHelperV2StateMachine, MixedDesktopRepairReconfirmsIndependentWakeBeforeParking) {
  using namespace display_helper::v2;
  enum class Wake { Active, InactiveBeforeRepair, InactiveDuringRetry, Retired, Feedback };
  for (const auto wake : {Wake::Active, Wake::InactiveBeforeRepair, Wake::InactiveDuringRetry,
                          Wake::Retired, Wake::Feedback}) {
    SCOPED_TRACE(static_cast<int>(wake));
    VirtualDesktopRecoveryHarness harness;
    harness.add_inactive_device("LG");
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Golden, make_snapshot("TV")));
    constexpr std::uint64_t ticket = 23;
    std::uint64_t epoch = 7;
    harness.state_machine.set_connection_epoch_provider([&] { return epoch; });
    std::uint64_t revision = 0;
    bool parked = false;
    harness.state_machine.set_recovery_status_result_callback(
      [&](std::uint64_t, RecoveryStatus, std::uint64_t value, bool ack, std::uint64_t) {
        revision = value;
        parked = ack;
      });
    harness.state_machine.handle_message(RevertCommand {
      .generation = harness.cancellation.current_generation(), .connection_epoch = epoch,
      .always_restore_from_golden = true, .immediate = true, .restore_ticket = ticket,
    });
    if (wake == Wake::Feedback) {
      harness.clock.advance(std::chrono::minutes(3));
    }
    ASSERT_FALSE(harness.run_recovery().success);
    auto &display = harness.display_settings;
    ASSERT_EQ(display.apply_snapshot_calls, 1);
    if (wake != Wake::Feedback) {
      harness.clock.advance(std::chrono::minutes(3));
      harness.state_machine.handle_tick();
    }
    const auto lose_physical = [&] {
      display.devices.pop_back();
      harness.add_inactive_device("LG");
      display.snapshot = make_snapshot("SunshineVirtualDisplay");
      display.topology = display.snapshot.m_topology;
    };
    if (wake != Wake::InactiveBeforeRepair) {
      display.snapshot.m_topology.push_back({"SunshineVirtualDisplay"});
      display.snapshot.m_modes["SunshineVirtualDisplay"] = display.snapshot.m_modes.at("LG");
      display.topology = display.snapshot.m_topology;
    }
    harness.state_machine.handle_message(DisplayEventMessage {
      DisplayEvent::PowerResume, harness.cancellation.current_generation(), epoch,
    });
    if (wake == Wake::InactiveBeforeRepair) {
      lose_physical();
      harness.clock.advance(std::chrono::milliseconds(250));
      harness.state_machine.handle_tick();
    }
    ASSERT_EQ(revision, 0u);
    if (wake != Wake::Feedback) {
      ASSERT_EQ(harness.state_machine.state(), State::Recovery);
      ASSERT_FALSE(harness.run_recovery().success);
      ASSERT_EQ(display.apply_snapshot_calls, 2);
      if (wake == Wake::InactiveDuringRetry) {
        lose_physical();
      } else if (wake == Wake::Retired) {
        ++epoch;
      }
    }
    harness.exhaust_failed_window(RestoreScheduler::kRestoreWindowEvent);
    harness.state_machine.handle_tick();
    EXPECT_EQ(revision, wake == Wake::Active ? 1u : 0u);
    if (revision != 0) {
      harness.state_machine.handle_message(RecoveryStatusCommand {ticket, harness.cancellation.current_generation(), epoch, true});
    }
    EXPECT_EQ(parked, wake == Wake::Active);
  }
}

TEST(DisplayHelperV2StateMachine, ScheduledRetryRequiresCapturedVirtualExtensionBeforeReplacingLocalMode) {
  using namespace display_helper::v2;
  enum class Extension { Receiver, StaleVirtual, StaleWithReceiver, MissingMode, MissingPath, RealVirtual };
  for (const auto extra : {Extension::Receiver, Extension::StaleVirtual, Extension::StaleWithReceiver,
                           Extension::MissingMode, Extension::MissingPath, Extension::RealVirtual}) {
    SCOPED_TRACE(static_cast<int>(extra));
    VirtualDesktopRecoveryHarness harness;
    harness.add_inactive_device("LG");
    harness.baseline = make_snapshot("LG");
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Golden, make_snapshot("TV")));
    harness.state_machine.handle_message(RevertCommand {
      .generation = harness.cancellation.current_generation(), .always_restore_from_golden = true, .immediate = true,
    });
    ASSERT_FALSE(harness.run_recovery().success);
    auto &display = harness.display_settings;
    ASSERT_EQ(display.apply_snapshot_calls, 1);
    display.snapshot.m_modes.at("LG").m_resolution = {3840, 2160};
    if (extra != Extension::StaleVirtual) {
      harness.add_active_device("Yamaha");
      display.snapshot.m_topology.push_back({"Yamaha"});
      display.snapshot.m_modes["Yamaha"] = harness.baseline.m_modes.at("LG");
    }
    if (extra == Extension::Receiver) {
      display.devices.erase(display.devices.begin());
    }
    if (extra == Extension::RealVirtual || extra == Extension::MissingMode) {
      display.snapshot.m_topology.push_back({"SunshineVirtualDisplay"});
    }
    if (extra == Extension::RealVirtual || extra == Extension::MissingPath) {
      display.snapshot.m_modes["SunshineVirtualDisplay"] = harness.baseline.m_modes.at("LG");
    }
    display.topology = display.snapshot.m_topology;
    const auto local = display.snapshot;

    harness.clock.advance(std::chrono::seconds(1));
    harness.state_machine.handle_tick();
    ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
    ASSERT_FALSE(harness.run_recovery().success);
    const bool repair = extra == Extension::RealVirtual;
    EXPECT_EQ(display.apply_snapshot_calls, repair ? 2 : 1);
    EXPECT_TRUE(topology::equal_snapshot(display.snapshot, repair ? harness.baseline : local));
  }
}

TEST(DisplayHelperV2StateMachine, LateTopologyChangeRepairsOnlyIncompleteDesktops) {
  using namespace display_helper::v2;
  enum class Desktop { Dummy, VirtualAndDummy, VirtualAndLG, Widened, StaleVirtual, MissingVirtualMode };
  for (const auto &[desktop, boot, confirmed] : {
         std::tuple {Desktop::Dummy, false, false}, std::tuple {Desktop::VirtualAndDummy, false, false},
         std::tuple {Desktop::VirtualAndLG, false, false}, std::tuple {Desktop::VirtualAndLG, true, false},
         std::tuple {Desktop::VirtualAndLG, false, true}, std::tuple {Desktop::Widened, false, false},
         std::tuple {Desktop::Widened, false, true}, std::tuple {Desktop::StaleVirtual, false, true},
         std::tuple {Desktop::MissingVirtualMode, false, true},
       }) {
    SCOPED_TRACE(static_cast<int>(desktop));
    SCOPED_TRACE(boot);
    SCOPED_TRACE(confirmed);
    VirtualDesktopRecoveryHarness harness;
    harness.restore_state.preserve_active_physical_primary.store(boot);
    harness.add_inactive_device("LG");
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
    if (confirmed) {
      ASSERT_TRUE(harness.storage.save(SnapshotTier::Golden, make_snapshot("TV")));
    } else {
      harness.display_settings.topology_status = ApplyStatus::Retryable;
    }
    harness.state_machine.handle_message(RevertCommand {
      .generation = harness.cancellation.current_generation(), .always_restore_from_golden = confirmed, .immediate = true,
    });
    harness.exhaust_failed_window(RestoreScheduler::kRestoreWindowPrimary);
    const auto attempts = harness.dispatcher.recovery_dispatch_count;
    const auto writes = harness.display_settings.apply_snapshot_calls;
    auto &display = harness.display_settings;
    display.topology_status = ApplyStatus::Ok;
    display.devices.clear();
    const bool inactive = desktop == Desktop::Dummy || desktop == Desktop::VirtualAndDummy;
    const auto primary = inactive ? "DUMMY" : "LG";
    harness.add_active_device(primary);
    display.snapshot = make_snapshot(primary);
    if (inactive) {
      harness.add_inactive_device("LG");
    }
    if (desktop != Desktop::Dummy) {
      const auto extra = desktop == Desktop::Widened ? "Yamaha" : "SunshineVirtualDisplay";
      harness.add_active_device(extra);
      if (desktop != Desktop::StaleVirtual) {
        display.snapshot.m_topology.push_back({extra});
        if (desktop != Desktop::MissingVirtualMode) {
          display.snapshot.m_modes[extra] = display.snapshot.m_modes.at(primary);
        }
      }
    }
    display.topology = display.snapshot.m_topology;
    harness.state_machine.handle_message(DisplayEventMessage {
      DisplayEvent::DisplayChange, harness.cancellation.current_generation(),
    });
    for (int tick = 0; tick < 4; ++tick) {
      harness.clock.advance(std::chrono::milliseconds(250));
      harness.state_machine.handle_tick();
    }
    const bool repair = inactive || desktop == Desktop::VirtualAndLG;
    EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, attempts + (repair ? 1 : 0));
    if (harness.state_machine.state() == State::Recovery) {
      if (confirmed) {
        EXPECT_FALSE(harness.run_recovery().success);
        EXPECT_TRUE(topology::equal_snapshot(display.snapshot, harness.baseline));
      } else {
        harness.validate_restored_desktop();
      }
    }
    EXPECT_EQ(display.apply_snapshot_calls, writes + (repair ? 1 : 0));
  }
}

TEST(DisplayHelperV2StateMachine, BootRetryChecksActiveMembersOfPreferredTier) {
  using namespace display_helper::v2;
  enum class Desktop { DummyOnly, Widened, Unknown };
  for (const auto desktop : {Desktop::DummyOnly, Desktop::Widened, Desktop::Unknown}) {
    SCOPED_TRACE(static_cast<int>(desktop));
    VirtualDesktopRecoveryHarness harness;
    harness.restore_state.preserve_active_physical_primary.store(true);
    harness.display_settings.devices.clear();
    harness.add_active_device("DUMMY");
    if (desktop == Desktop::Widened) {
      harness.add_inactive_device("OTHER");
      ASSERT_TRUE(harness.storage.save(SnapshotTier::Previous, make_snapshot("OTHER")));
    }
    harness.add_inactive_device("LG");
    harness.display_settings.snapshot = make_snapshot("DUMMY");
    harness.display_settings.snapshot.m_primary_device = "DUMMY";
    harness.display_settings.topology = harness.display_settings.snapshot.m_topology;
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
    harness.display_settings.topology_status = ApplyStatus::Retryable;
    harness.state_machine.handle_message(RevertCommand {
      .generation = harness.cancellation.current_generation(), .immediate = true,
    });
    harness.exhaust_failed_window(RestoreScheduler::kRestoreWindowPrimary);
    const auto attempts = harness.dispatcher.recovery_dispatch_count;

    if (desktop == Desktop::Widened) {
      harness.display_settings.devices.pop_back();
      harness.add_active_device("LG");
      harness.display_settings.snapshot.m_topology.push_back({"LG"});
      harness.display_settings.snapshot.m_modes["LG"] = harness.baseline.m_modes.at("LG");
      harness.display_settings.topology = harness.display_settings.snapshot.m_topology;
    }
    harness.display_settings.path_mapping_incomplete = desktop == Desktop::Unknown;
    harness.display_settings.topology_status = ApplyStatus::Ok;
    harness.state_machine.handle_message(DisplayEventMessage {
      DisplayEvent::DisplayChange, harness.cancellation.current_generation(),
    });
    for (int tick = 0; tick < 4; ++tick) {
      harness.clock.advance(std::chrono::milliseconds(250));
      harness.state_machine.handle_tick();
    }
    if (desktop == Desktop::DummyOnly) {
      ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, attempts + 1);
      harness.validate_restored_desktop();
    } else {
      EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, attempts);
      EXPECT_EQ(harness.display_settings.apply_snapshot_calls, 0);
    }
  }
}

TEST(DisplayHelperV2StateMachine, ExpiredFallbackRepairsAnInactiveSecondary) {
  using namespace display_helper::v2;
  VirtualDesktopRecoveryHarness harness;
  harness.add_inactive_device("LG");
  harness.add_inactive_device("SECOND");
  auto saved = harness.baseline;
  saved.m_topology.push_back({"SECOND"});
  saved.m_modes["SECOND"] = saved.m_modes.at("LG");
  ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, saved));
  ASSERT_TRUE(harness.storage.save(SnapshotTier::Golden, make_snapshot("TV")));
  harness.state_machine.handle_message(RevertCommand {
    .generation = harness.cancellation.current_generation(), .always_restore_from_golden = true, .immediate = true,
  });
  harness.exhaust_failed_window(RestoreScheduler::kRestoreWindowPrimary);
  ASSERT_TRUE(topology::equal_snapshot(harness.display_settings.snapshot, saved));
  const auto attempts = harness.dispatcher.recovery_dispatch_count;
  harness.display_settings.devices.clear();
  harness.add_active_device("LG");
  harness.add_inactive_device("SECOND");
  harness.display_settings.snapshot = harness.baseline;
  harness.display_settings.topology = harness.baseline.m_topology;
  harness.state_machine.handle_message(DisplayEventMessage {
    DisplayEvent::DisplayChange, harness.cancellation.current_generation(),
  });
  ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, attempts + 1);
  EXPECT_FALSE(harness.run_recovery().success);
  EXPECT_TRUE(topology::equal_snapshot(harness.display_settings.snapshot, saved));
}

TEST(DisplayHelperV2StateMachine, LateWakeRechecksActivityEvenWhenAllSavedIdsArePresent) {
  using namespace display_helper::v2;
  for (const auto event : {DisplayEvent::DisplayChange, DisplayEvent::PowerResume}) {
    for (const auto &[initially_active, loses_lg] : {
           std::pair {true, true}, std::pair {false, true}, std::pair {true, false},
         }) {
      SCOPED_TRACE(static_cast<int>(event));
      SCOPED_TRACE(initially_active);
      SCOPED_TRACE(loses_lg);
      VirtualDesktopRecoveryHarness harness;
      if (initially_active) {
        harness.display_settings.snapshot = make_snapshot("LG");
        harness.display_settings.topology = harness.display_settings.snapshot.m_topology;
        harness.display_settings.devices.clear();
        harness.add_active_device("LG");
      } else {
        harness.add_inactive_device("LG");
      }
      harness.display_settings.apply_snapshot_ids.clear();
      ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
      harness.state_machine.handle_message(RevertCommand {
        .generation = harness.cancellation.current_generation(), .immediate = true,
      });
      ASSERT_FALSE(harness.run_recovery().success);
      harness.clock.advance(std::chrono::minutes(3));
      harness.state_machine.handle_tick();
      // Activation succeeded, but the saved 4K mode did not take effect.
      harness.display_settings.snapshot = make_snapshot("LG");
      harness.display_settings.topology = harness.display_settings.snapshot.m_topology;
      harness.display_settings.apply_snapshot_ids.insert("LG");
      harness.state_machine.handle_message(DisplayEventMessage {event, harness.cancellation.current_generation()});
      EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
      if (loses_lg) {
        harness.display_settings.devices.clear();
        harness.add_active_device("SunshineVirtualDisplay");
        harness.add_inactive_device("LG");
        harness.display_settings.snapshot = make_snapshot("SunshineVirtualDisplay");
        harness.display_settings.topology = harness.display_settings.snapshot.m_topology;
      }
      for (int tick = 0; tick < 5; ++tick) {
        harness.clock.advance(std::chrono::milliseconds(250));
        harness.state_machine.handle_tick();
      }
      EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, loses_lg ? 2 : 1);
      if (loses_lg && harness.state_machine.state() == State::Recovery) {
        harness.validate_restored_desktop();
      }
    }
  }
}

TEST(DisplayHelperV2StateMachine, VerifiedCurrentReturnBetweenWorkersCanSupersedeUntouchedPrevious) {
  using namespace display_helper::v2;
  for (const auto &[scenario, active_return] : {
         std::pair {0, false}, std::pair {1, false}, std::pair {2, false},
         std::pair {0, true}, std::pair {1, true}, std::pair {2, true},
       }) {
    SCOPED_TRACE(scenario);
    SCOPED_TRACE(active_return);
    VirtualDesktopRecoveryHarness harness;
    harness.display_settings.devices.clear();
    harness.add_active_device("LG");
    harness.add_inactive_device("SECOND");
    auto current = harness.baseline;
    if (active_return) {
      harness.baseline = make_snapshot("LG");
    }
    current.m_topology.push_back({"SECOND"});
    current.m_modes.emplace("SECOND", make_snapshot("SECOND").m_modes.at("SECOND"));
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, current));
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Previous, harness.baseline));
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Golden, make_snapshot("TV")));
    harness.display_settings.snapshot = harness.baseline;
    harness.display_settings.topology = harness.baseline.m_topology;
    harness.display_settings.apply_snapshot_ids.clear();
    harness.state_machine.handle_message(RevertCommand {
      .generation = harness.cancellation.current_generation(), .always_restore_from_golden = true, .immediate = true,
    });
    ASSERT_FALSE(harness.run_recovery().success);
    if (!active_return) {
      harness.clock.advance(std::chrono::seconds(5));
      harness.state_machine.handle_tick();
      ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
      ASSERT_FALSE(harness.run_recovery().success);
    }
    const int attempts = active_return ? 1 : 2;
    ASSERT_EQ(harness.display_settings.apply_snapshot_calls, 2 * attempts);
    harness.clock.advance(std::chrono::minutes(3));
    harness.state_machine.handle_tick();

    harness.display_settings.devices.pop_back();
    harness.display_settings.path_mapping_incomplete = scenario == 1;
    const auto generation = harness.cancellation.current_generation();
    harness.state_machine.handle_message(DisplayEventMessage {DisplayEvent::DeviceRemoval, generation});
    EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, attempts);
    if (scenario == 2) {
      harness.display_settings.snapshot.m_modes.at("LG").m_resolution = {2560, 1440};
    }
    if (active_return) {
      harness.add_active_device("SECOND");
      harness.display_settings.snapshot.m_topology = current.m_topology;
      harness.display_settings.snapshot.m_modes["SECOND"] = current.m_modes.at("SECOND");
      harness.display_settings.topology = current.m_topology;
    } else {
      harness.add_inactive_device("SECOND");
    }
    harness.display_settings.path_mapping_incomplete = false;
    harness.display_settings.apply_snapshot_ids.insert("LG");
    harness.state_machine.handle_message(DisplayEventMessage {DisplayEvent::DeviceArrival, generation});
    EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, attempts + (scenario == 1 ? 0 : 1));
    if (harness.state_machine.state() == State::Recovery) {
      EXPECT_FALSE(harness.run_recovery().success);
    }
    EXPECT_EQ(harness.display_settings.apply_snapshot_calls, 2 * attempts + (scenario == 0 ? 1 : 0));
    EXPECT_EQ(harness.storage.exists(SnapshotTier::Current), scenario != 0);
    if (scenario == 0) {
      EXPECT_TRUE(topology::equal_snapshot(harness.display_settings.snapshot, current));
    } else if (scenario == 2) {
      EXPECT_EQ(harness.display_settings.snapshot.m_modes.at("LG").m_resolution.m_width, 2560u);
    }
  }
}

TEST(DisplayHelperV2StateMachine, CheckedLossBetweenWorkersLetsReturningFallbackRestoreItsMode) {
  using namespace display_helper::v2;
  VirtualDesktopRecoveryHarness harness;
  harness.add_inactive_device("LG");
  ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
  ASSERT_TRUE(harness.storage.save(SnapshotTier::Golden, make_snapshot("TV")));
  harness.state_machine.handle_message(RevertCommand {
    .generation = harness.cancellation.current_generation(), .always_restore_from_golden = true, .immediate = true,
  });
  ASSERT_FALSE(harness.run_recovery().success);
  ASSERT_EQ(harness.display_settings.apply_snapshot_calls, 1);
  harness.clock.advance(std::chrono::minutes(3));
  harness.state_machine.handle_tick();

  harness.display_settings.devices.clear();
  harness.display_settings.snapshot = {};
  harness.display_settings.topology.clear();
  const auto generation = harness.cancellation.current_generation();
  harness.state_machine.handle_message(DisplayEventMessage {DisplayEvent::DeviceRemoval, generation});
  ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, 1);

  harness.add_active_device("LG");
  harness.display_settings.snapshot = make_snapshot("LG");
  harness.display_settings.topology = harness.display_settings.snapshot.m_topology;
  harness.state_machine.handle_message(DisplayEventMessage {DisplayEvent::DeviceArrival, generation});
  ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
  EXPECT_FALSE(harness.run_recovery().success);
  EXPECT_EQ(harness.display_settings.apply_snapshot_calls, 2);
  EXPECT_TRUE(topology::equal_snapshot(harness.display_settings.snapshot, harness.baseline));
}

TEST(DisplayHelperV2StateMachine, PhysicalReturnLeavesRetryForLaterFallbackLoss) {
  using namespace display_helper::v2;
  for (const auto &[first_event, later_event] : {
         std::pair {DisplayEvent::DeviceArrival, DisplayEvent::DisplayChange},
         std::pair {DisplayEvent::DisplayChange, DisplayEvent::DisplayChange},
         std::pair {DisplayEvent::DeviceArrival, DisplayEvent::PowerResume},
         std::pair {DisplayEvent::PowerResume, DisplayEvent::PowerResume},
       }) {
    SCOPED_TRACE(static_cast<int>(first_event));
    SCOPED_TRACE(static_cast<int>(later_event));
    VirtualDesktopRecoveryHarness harness;
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Golden, make_snapshot("TV")));
    harness.state_machine.handle_message(RevertCommand {
      .generation = harness.cancellation.current_generation(), .always_restore_from_golden = true, .immediate = true,
    });
    ASSERT_FALSE(harness.run_recovery().success);
    harness.clock.advance(std::chrono::minutes(3));
    harness.state_machine.handle_tick();

    harness.add_inactive_device("LG");
    harness.state_machine.handle_message(DisplayEventMessage {first_event, harness.cancellation.current_generation()});
    ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
    ASSERT_FALSE(harness.run_recovery().success);
    ASSERT_TRUE(topology::equal_snapshot(harness.display_settings.snapshot, harness.baseline));

    harness.clock.advance(std::chrono::seconds(31));
    harness.state_machine.handle_tick();
    harness.display_settings.devices.pop_back();
    harness.add_inactive_device("LG");
    harness.display_settings.snapshot = make_snapshot("SunshineVirtualDisplay");
    harness.display_settings.topology = harness.display_settings.snapshot.m_topology;
    harness.state_machine.handle_message(DisplayEventMessage {
      later_event, harness.cancellation.current_generation(),
    });
    EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 3);
    if (harness.state_machine.state() == State::Recovery) {
      EXPECT_FALSE(harness.run_recovery().success);
      EXPECT_TRUE(topology::equal_snapshot(harness.display_settings.snapshot, harness.baseline));
    }
  }
}

TEST(DisplayHelperV2StateMachine, ReplugWithStableIdAfterExhaustedRecovery) {
  using namespace display_helper::v2;
  enum class Replug { Inactive, Active, Retired, Feedback, Unavailable };
  for (const auto scenario : {Replug::Inactive, Replug::Active, Replug::Retired, Replug::Feedback, Replug::Unavailable}) {
    SCOPED_TRACE(static_cast<int>(scenario));
    VirtualDesktopRecoveryHarness harness;
    harness.add_inactive_device("LG");
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
    harness.display_settings.topology_status = ApplyStatus::Retryable;
    harness.state_machine.handle_message(RevertCommand {
      .generation = harness.cancellation.current_generation(), .immediate = true,
    });
    if (scenario == Replug::Feedback) {
      harness.clock.advance(std::chrono::minutes(3));
      ASSERT_FALSE(harness.run_recovery().success);
    } else {
      harness.exhaust_failed_window(RestoreScheduler::kRestoreWindowPrimary);
    }
    const auto attempts = harness.dispatcher.recovery_dispatch_count;

    // An unrelated replug must leave an active LG alone.
    const bool active_lg = scenario == Replug::Active;
    const auto id = active_lg ? "YAMAHA" : "LG";
    if (active_lg) {
      harness.display_settings.devices.clear();
      harness.add_active_device("LG");
      harness.display_settings.snapshot = make_snapshot("LG");
      harness.display_settings.topology = harness.display_settings.snapshot.m_topology;
      harness.add_inactive_device(id);
    }
    const auto generation = harness.cancellation.current_generation();
    DebouncedTrigger debounce(std::chrono::milliseconds(500));
    harness.display_settings.devices.pop_back();
    debounce.notify(harness.clock.now(), generation, scenario == Replug::Retired ? 7 : 0, DisplayEvent::DeviceRemoval);
    harness.clock.advance(std::chrono::milliseconds(100));
    harness.add_inactive_device(id);
    debounce.notify(harness.clock.now(), generation, 0, DisplayEvent::DeviceArrival);
    harness.clock.advance(std::chrono::milliseconds(500));
    const auto burst = debounce.take_if_due(harness.clock.now());
    ASSERT_TRUE(burst);
    ASSERT_EQ(burst->event, DisplayEvent::DeviceArrival);
    harness.display_settings.topology_status = ApplyStatus::Ok;
    harness.display_settings.path_mapping_incomplete = scenario == Replug::Unavailable;
    harness.state_machine.handle_message(*burst);
    if (scenario == Replug::Inactive) {
      ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, attempts + 1);
      harness.validate_restored_desktop();
      EXPECT_EQ(harness.display_settings.apply_snapshot_calls, 1);
    } else {
      for (int tick = 0; tick < 5; ++tick) {
        harness.clock.advance(std::chrono::milliseconds(250));
        harness.state_machine.handle_tick();
      }
      EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, attempts);
      EXPECT_EQ(harness.display_settings.apply_snapshot_calls, 0);
    }
  }
}

TEST(DisplayHelperV2StateMachine, SubsequentLossOfReconfirmedDesktop) {
  using namespace display_helper::v2;
  VirtualDesktopRecoveryHarness harness;
  harness.add_inactive_device("LG");
  ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
  ASSERT_TRUE(harness.storage.save(SnapshotTier::Golden, make_snapshot("TV")));
  harness.state_machine.handle_message(RevertCommand {
    .generation = harness.cancellation.current_generation(), .always_restore_from_golden = true, .immediate = true,
  });
  ASSERT_FALSE(harness.run_recovery().success);
  ASSERT_TRUE(topology::equal_snapshot(harness.display_settings.snapshot, harness.baseline));

  const auto lose_desktop = [&](DisplayEvent event) {
    harness.clock.advance(std::chrono::minutes(3));
    harness.state_machine.handle_tick();
    harness.display_settings.devices.pop_back();
    harness.add_inactive_device("LG");
    harness.display_settings.snapshot = make_snapshot("SunshineVirtualDisplay");
    harness.display_settings.topology = harness.display_settings.snapshot.m_topology;
    harness.state_machine.handle_message(DisplayEventMessage {event, harness.cancellation.current_generation()});
  };
  for (const auto event : {DisplayEvent::DisplayChange, DisplayEvent::DeviceRemoval}) {
    const auto attempts = harness.dispatcher.recovery_dispatch_count;
    lose_desktop(event);
    ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, attempts + 1);
    ASSERT_FALSE(harness.run_recovery().success);
    EXPECT_TRUE(topology::equal_snapshot(harness.display_settings.snapshot, harness.baseline));
  }
  // Repeated device events cannot renew the same request indefinitely.
  lose_desktop(DisplayEvent::DeviceRemoval);
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 3);
  EXPECT_EQ(harness.display_settings.apply_snapshot_calls, 3);
}

TEST(DisplayHelperV2StateMachine, SpentResumeStillAllowsAnIndependentTopologyChange) {
  using namespace display_helper::v2;
  for (const auto scenario : {0, 1, 2}) {
    SCOPED_TRACE(scenario);
    VirtualDesktopRecoveryHarness harness;
    harness.add_inactive_device("LG");
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
    harness.display_settings.topology_status = ApplyStatus::Retryable;
    harness.state_machine.handle_message(RevertCommand {
      .generation = harness.cancellation.current_generation(), .immediate = true,
    });
    ASSERT_FALSE(harness.run_recovery().success);
    harness.clock.advance(std::chrono::minutes(3));
    harness.state_machine.handle_tick();
    harness.state_machine.handle_message(DisplayEventMessage {
      DisplayEvent::PowerResume, harness.cancellation.current_generation(),
    });
    ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
    ASSERT_FALSE(harness.run_recovery().success);
    harness.clock.advance(std::chrono::seconds(31));
    harness.state_machine.handle_tick();

    harness.display_settings.topology_status = ApplyStatus::Ok;
    const auto generation = harness.cancellation.current_generation();
    DebouncedTrigger debounce(std::chrono::milliseconds(500));
    if (scenario != 1) {
      debounce.notify(harness.clock.now(), generation, 0, DisplayEvent::PowerResume);
      harness.clock.advance(std::chrono::milliseconds(10));
    }
    if (scenario != 0) {
      debounce.notify(harness.clock.now(), generation, 0, DisplayEvent::DisplayChange);
    }
    harness.clock.advance(std::chrono::milliseconds(500));
    const auto burst = debounce.take_if_due(harness.clock.now());
    ASSERT_TRUE(burst);
    harness.state_machine.handle_message(DisplayEventMessage {
      burst->event, burst->generation, burst->connection_epoch, burst->power_resume, burst->device_arrival, burst->topology_change,
    });
    EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, scenario == 0 ? 2 : 3);
    if (harness.state_machine.state() == State::Recovery) {
      harness.validate_restored_desktop();
    }
  }
}

TEST(DisplayHelperV2StateMachine, LateDisplayChangeRecoversAfterInitialActivationFailed) {
  using namespace display_helper::v2;
  for (const auto scenario : {0, 1, 2, 3}) {
    SCOPED_TRACE(scenario);
    const bool coalesced = scenario == 1;
    const bool mapping_incomplete = scenario >= 2;
    const bool mapping_recovers = scenario != 3;
    VirtualDesktopRecoveryHarness harness;
    harness.add_inactive_device("LG");
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
    harness.display_settings.topology_status = ApplyStatus::Retryable;
    harness.state_machine.handle_message(RevertCommand {
      .generation = harness.cancellation.current_generation(), .immediate = true,
    });
    ASSERT_FALSE(harness.run_recovery().success);
    ASSERT_EQ(harness.display_settings.apply_snapshot_calls, 0);
    const auto generation = harness.cancellation.current_generation();
    harness.state_machine.handle_message(DisplayEventMessage {DisplayEvent::DisplayChange, generation});
    harness.clock.advance(std::chrono::minutes(3));
    harness.state_machine.handle_tick();
    ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, 1);

    harness.display_settings.topology_status = ApplyStatus::Ok;
    harness.display_settings.path_mapping_incomplete = mapping_incomplete;
    const auto reads = harness.display_settings.checked_enumerations;
    DebouncedTrigger debounce(std::chrono::milliseconds(500));
    if (coalesced) {
      debounce.notify(harness.clock.now(), generation, 0, DisplayEvent::DeviceRemoval);
      harness.clock.advance(std::chrono::milliseconds(10));
    }
    debounce.notify(harness.clock.now(), generation, 0, DisplayEvent::DisplayChange);
    harness.clock.advance(std::chrono::milliseconds(500));
    const auto burst = debounce.take_if_due(harness.clock.now());
    ASSERT_TRUE(burst);
    ASSERT_EQ(burst->event, coalesced ? DisplayEvent::DeviceRemoval : DisplayEvent::DisplayChange);
    harness.state_machine.handle_message(DisplayEventMessage {
      burst->event, burst->generation, burst->connection_epoch, burst->power_resume, burst->device_arrival, burst->topology_change,
    });
    if (mapping_incomplete) {
      EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
      harness.display_settings.path_mapping_incomplete = !mapping_recovers;
      for (int tick = 0; tick < 5; ++tick) {
        harness.clock.advance(std::chrono::milliseconds(250));
        harness.state_machine.handle_tick();
      }
    }
    EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, mapping_recovers ? 2 : 1);
    if (harness.state_machine.state() == State::Recovery) {
      harness.validate_restored_desktop();
    } else if (!mapping_recovers) {
      EXPECT_EQ(harness.display_settings.checked_enumerations - reads, 4);
      EXPECT_EQ(harness.display_settings.apply_snapshot_calls, 0);
    }
  }
}

TEST(DisplayHelperV2StateMachine, EmptyDesktopCanRecoverThroughLateTopologyChangeOrResume) {
  using namespace display_helper::v2;
  for (const auto event : {DisplayEvent::DisplayChange, DisplayEvent::PowerResume}) {
    for (const bool checked_mapping : {false, true}) {
      SCOPED_TRACE(static_cast<int>(event));
      SCOPED_TRACE(checked_mapping);
      VirtualDesktopRecoveryHarness harness;
      harness.add_inactive_device("LG");
      ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
      ASSERT_TRUE(harness.storage.save(SnapshotTier::Golden, make_snapshot("TV")));
      harness.state_machine.handle_message(RevertCommand {
        .generation = harness.cancellation.current_generation(), .always_restore_from_golden = true, .immediate = true,
      });
      ASSERT_FALSE(harness.run_recovery().success);
      ASSERT_TRUE(topology::equal_snapshot(harness.display_settings.snapshot, harness.baseline));
      harness.clock.advance(std::chrono::minutes(3));
      harness.state_machine.handle_tick();

      harness.display_settings.devices.clear();
      harness.add_inactive_device("LG");
      harness.display_settings.snapshot = {};
      harness.display_settings.topology.clear();
      harness.display_settings.path_mapping_incomplete = !checked_mapping;
      harness.state_machine.handle_message(DisplayEventMessage {event, harness.cancellation.current_generation()});
      EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, checked_mapping ? 2 : 1);
      if (harness.state_machine.state() == State::Recovery) {
        EXPECT_FALSE(harness.run_recovery().success);
        EXPECT_TRUE(topology::equal_snapshot(harness.display_settings.snapshot, harness.baseline));
      } else if (!checked_mapping) {
        for (int tick = 0; tick < 5; ++tick) {
          harness.clock.advance(std::chrono::milliseconds(250));
          harness.state_machine.handle_tick();
        }
        EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
      }
    }
  }
}

TEST(DisplayHelperV2StateMachine, ArrivingSavedMonitorCanBeAbsentInFirstSuccessfulRead) {
  using namespace display_helper::v2;
  for (const auto scenario : {0, 1, 2, 3, 4, 5, 6}) {
    SCOPED_TRACE(scenario);
    const bool connects = scenario != 0 && scenario != 4;
    const bool coalesced = scenario == 0 || scenario == 2;
    const bool second_notification = scenario == 3 || scenario == 4;
    const auto first_event = scenario == 5 ? DisplayEvent::DisplayChange :
                             scenario == 6 ? DisplayEvent::PowerResume : DisplayEvent::DeviceArrival;
    VirtualDesktopRecoveryHarness harness;
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
    harness.state_machine.handle_message(RevertCommand {
      .generation = harness.cancellation.current_generation(), .immediate = true,
    });
    ASSERT_FALSE(harness.run_recovery().success);
    harness.clock.advance(std::chrono::minutes(3));
    harness.state_machine.handle_tick();

    harness.add_inactive_device("YAMAHA");
    const auto reads = harness.display_settings.checked_enumerations;
    const auto generation = harness.cancellation.current_generation();
    DebouncedTrigger debounce(std::chrono::milliseconds(500));
    debounce.notify(harness.clock.now(), generation, 0, first_event);
    if (coalesced) {
      harness.clock.advance(std::chrono::milliseconds(10));
      debounce.notify(harness.clock.now(), generation, 0, DisplayEvent::DeviceRemoval);
    }
    harness.clock.advance(std::chrono::milliseconds(500));
    const auto burst = debounce.take_if_due(harness.clock.now());
    ASSERT_TRUE(burst);
    ASSERT_EQ(burst->event, coalesced ? DisplayEvent::DeviceRemoval : first_event);
    harness.state_machine.handle_message(DisplayEventMessage {
      burst->event, burst->generation, burst->connection_epoch, burst->power_resume, burst->device_arrival,
    });
    ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
    if (second_notification) {
      for (int tick = 0; tick < 2; ++tick) {
        harness.clock.advance(std::chrono::milliseconds(250));
        harness.state_machine.handle_tick();
      }
      harness.clock.advance(std::chrono::milliseconds(50));
      harness.state_machine.handle_message(DisplayEventMessage {DisplayEvent::DisplayChange, generation});
      EXPECT_EQ(harness.display_settings.checked_enumerations - reads, 3);
      harness.clock.advance(std::chrono::milliseconds(150));
    }
    if (connects) {
      harness.add_inactive_device("LG");
    }
    for (int tick = 0; tick < 8; ++tick) {
      harness.clock.advance(std::chrono::milliseconds(250));
      harness.state_machine.handle_tick();
    }
    EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, connects ? 2 : 1);
    if (harness.state_machine.state() == State::Recovery) {
      harness.validate_restored_desktop();
    } else if (!connects) {
      EXPECT_EQ(harness.display_settings.checked_enumerations - reads, 4);
      EXPECT_EQ(harness.display_settings.apply_snapshot_calls, 0);
    }
  }
}

TEST(DisplayHelperV2StateMachine, FirstArrivalGetsFreshChecksAfterTopologyOrWake) {
  using namespace display_helper::v2;
  for (const auto first_event : {DisplayEvent::DisplayChange, DisplayEvent::PowerResume}) {
    SCOPED_TRACE(static_cast<int>(first_event));
    VirtualDesktopRecoveryHarness harness;
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
    harness.state_machine.handle_message(RevertCommand {
      .generation = harness.cancellation.current_generation(), .immediate = true,
    });
    ASSERT_FALSE(harness.run_recovery().success);
    harness.clock.advance(std::chrono::minutes(3));
    harness.state_machine.handle_tick();

    const auto reads = harness.display_settings.checked_enumerations;
    const auto generation = harness.cancellation.current_generation();
    harness.state_machine.handle_message(DisplayEventMessage {first_event, generation});
    for (int check = 0; check < 2; ++check) {
      harness.clock.advance(std::chrono::milliseconds(250));
      harness.state_machine.handle_tick();
    }
    ASSERT_EQ(harness.display_settings.checked_enumerations - reads, 3);

    const DisplayEventMessage arrival {DisplayEvent::DeviceArrival, generation};
    harness.clock.advance(std::chrono::milliseconds(150));
    harness.state_machine.handle_message(arrival);
    EXPECT_EQ(harness.display_settings.checked_enumerations - reads, 4);
    harness.clock.advance(std::chrono::milliseconds(75));
    harness.state_machine.handle_message(arrival);
    EXPECT_EQ(harness.display_settings.checked_enumerations - reads, 4);
    harness.clock.advance(std::chrono::milliseconds(175));
    harness.state_machine.handle_tick();
    EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
    harness.clock.advance(std::chrono::milliseconds(100));
    harness.add_inactive_device("LG");
    harness.clock.advance(std::chrono::milliseconds(150));
    harness.state_machine.handle_tick();
    EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
    if (harness.state_machine.state() == State::Recovery) {
      harness.validate_restored_desktop();
    }
  }
}

TEST(DisplayHelperV2StateMachine, GoldenReturnCanSettleAfterNotificationWithPhysicalFallbackActive) {
  using namespace display_helper::v2;
  for (const auto &[event, delayed] : {
         std::pair {DisplayEvent::DisplayChange, false},
         std::pair {DisplayEvent::DisplayChange, true},
         std::pair {DisplayEvent::PowerResume, true},
         std::pair {DisplayEvent::DeviceArrival, true},
       }) {
    SCOPED_TRACE(static_cast<int>(event));
    SCOPED_TRACE(delayed);
    VirtualDesktopRecoveryHarness harness;
    harness.add_inactive_device("LG");
    auto golden = harness.baseline;
    golden.m_topology.push_back({"TV"});
    golden.m_modes["TV"] = golden.m_modes.at("LG");
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Golden, golden));
    harness.state_machine.handle_message(RevertCommand {
      .generation = harness.cancellation.current_generation(), .always_restore_from_golden = true, .immediate = true,
    });
    ASSERT_FALSE(harness.run_recovery().success);
    ASSERT_TRUE(topology::equal_snapshot(harness.display_settings.snapshot, harness.baseline));
    harness.clock.advance(std::chrono::minutes(3));
    harness.state_machine.handle_tick();

    if (!delayed) {
      harness.add_inactive_device("TV");
    }
    harness.state_machine.handle_message(DisplayEventMessage {event, harness.cancellation.current_generation()});
    if (delayed) {
      EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
      harness.add_inactive_device("TV");
      harness.clock.advance(std::chrono::milliseconds(250));
      harness.state_machine.handle_tick();
    }
    EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
    if (harness.state_machine.state() == State::Recovery) {
      harness.baseline = golden;
      harness.validate_restored_desktop();
    }
  }
}

TEST(DisplayHelperV2StateMachine, NewResumeGetsItsOwnChecksDuringAnUnrelatedArrival) {
  using namespace display_helper::v2;
  VirtualDesktopRecoveryHarness harness;
  harness.add_inactive_device("LG");
  ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
  ASSERT_TRUE(harness.storage.save(SnapshotTier::Golden, make_snapshot("TV")));
  harness.display_settings.topology_status = ApplyStatus::Retryable;
  harness.state_machine.handle_message(RevertCommand {
    .generation = harness.cancellation.current_generation(), .immediate = true,
  });
  ASSERT_FALSE(harness.run_recovery().success);
  harness.clock.advance(std::chrono::minutes(3));
  harness.state_machine.handle_tick();

  harness.add_inactive_device("YAMAHA");
  const auto reads = harness.display_settings.checked_enumerations;
  const auto generation = harness.cancellation.current_generation();
  harness.state_machine.handle_message(DisplayEventMessage {DisplayEvent::DeviceArrival, generation});
  for (int tick = 0; tick < 2; ++tick) {
    harness.clock.advance(std::chrono::milliseconds(250));
    harness.state_machine.handle_tick();
  }
  ASSERT_EQ(harness.display_settings.checked_enumerations - reads, 3);

  harness.display_settings.topology_status = ApplyStatus::Ok;
  harness.display_settings.path_mapping_incomplete = true;
  harness.clock.advance(std::chrono::milliseconds(50));
  harness.state_machine.handle_message(DisplayEventMessage {DisplayEvent::PowerResume, generation});
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
  harness.clock.advance(std::chrono::milliseconds(200));
  harness.state_machine.handle_tick();
  harness.display_settings.path_mapping_incomplete = false;
  harness.clock.advance(std::chrono::milliseconds(50));
  harness.state_machine.handle_tick();

  ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
  harness.validate_restored_desktop();
}

TEST(DisplayHelperV2StateMachine, DisplayChangeDuringArrivalGetsBoundedChecksForUnavailableMapping) {
  using namespace display_helper::v2;
  for (const int unavailable_reads : {0, 1, 4}) {
    SCOPED_TRACE(unavailable_reads);
    VirtualDesktopRecoveryHarness harness;
    harness.add_inactive_device("LG");
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Golden, make_snapshot("TV")));
    harness.display_settings.topology_status = ApplyStatus::Retryable;
    harness.state_machine.handle_message(RevertCommand {
      .generation = harness.cancellation.current_generation(), .immediate = true,
    });
    harness.exhaust_failed_window(RestoreScheduler::kRestoreWindowPrimary);
    const auto attempts = harness.dispatcher.recovery_dispatch_count;

    const auto generation = harness.cancellation.current_generation();
    harness.add_inactive_device("YAMAHA");
    harness.state_machine.handle_message(DisplayEventMessage {DisplayEvent::DeviceArrival, generation});
    for (int tick = 0; tick < 2; ++tick) {
      harness.clock.advance(std::chrono::milliseconds(250));
      harness.state_machine.handle_tick();
    }
    const auto reads = harness.display_settings.checked_enumerations;
    harness.display_settings.topology_status = ApplyStatus::Ok;
    harness.display_settings.path_mapping_incomplete = unavailable_reads != 0;
    harness.clock.advance(std::chrono::milliseconds(150));
    const DisplayEventMessage change {DisplayEvent::DisplayChange, generation};
    harness.state_machine.handle_message(change);
    harness.clock.advance(std::chrono::milliseconds(100));
    harness.state_machine.handle_tick();
    for (int tick = 1; tick <= unavailable_reads; ++tick) {
      EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, attempts);
      harness.display_settings.path_mapping_incomplete = tick < unavailable_reads;
      if (tick == 3) {
        harness.state_machine.handle_message(change);
      }
      harness.clock.advance(std::chrono::milliseconds(250));
      harness.state_machine.handle_tick();
    }
    if (unavailable_reads == 4) {
      EXPECT_EQ(harness.display_settings.checked_enumerations - reads, 4);
      EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, attempts);
      EXPECT_EQ(harness.display_settings.apply_snapshot_calls, 0);
    } else {
      ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, attempts + 1);
      harness.validate_restored_desktop();
    }
  }
}

TEST(DisplayHelperV2StateMachine, SpentResumeDoesNotMaskRemovalOfConfirmedFallback) {
  using namespace display_helper::v2;
  for (const auto &[resume, removal] : {std::pair {true, false}, std::pair {false, true}, std::pair {true, true}}) {
    SCOPED_TRACE(resume);
    SCOPED_TRACE(removal);
    VirtualDesktopRecoveryHarness harness;
    harness.add_inactive_device("LG");
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Golden, make_snapshot("TV")));
    harness.display_settings.topology_status = ApplyStatus::Retryable;
    harness.state_machine.handle_message(RevertCommand {
      .generation = harness.cancellation.current_generation(), .always_restore_from_golden = true, .immediate = true,
    });
    harness.exhaust_failed_window(RestoreScheduler::kRestoreWindowPrimary);
    const auto primary_attempts = harness.dispatcher.recovery_dispatch_count;

    harness.display_settings.topology_status = ApplyStatus::Ok;
    harness.state_machine.handle_message(DisplayEventMessage {
      DisplayEvent::PowerResume, harness.cancellation.current_generation(),
    });
    ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, primary_attempts + 1);
    harness.exhaust_failed_window(RestoreScheduler::kRestoreWindowEvent);
    ASSERT_TRUE(topology::equal_snapshot(harness.display_settings.snapshot, harness.baseline));
    const auto attempts = harness.dispatcher.recovery_dispatch_count;

    harness.display_settings.devices.pop_back();
    harness.add_inactive_device("LG");
    harness.display_settings.snapshot = make_snapshot("SunshineVirtualDisplay");
    harness.display_settings.topology = harness.display_settings.snapshot.m_topology;
    const auto generation = harness.cancellation.current_generation();
    DebouncedTrigger debounce(std::chrono::milliseconds(500));
    if (resume) {
      debounce.notify(harness.clock.now(), generation, 0, DisplayEvent::PowerResume);
      harness.clock.advance(std::chrono::milliseconds(10));
    }
    if (removal) {
      debounce.notify(harness.clock.now(), generation, 0, DisplayEvent::DeviceRemoval);
    }
    harness.clock.advance(std::chrono::milliseconds(500));
    const auto burst = debounce.take_if_due(harness.clock.now());
    ASSERT_TRUE(burst);
    harness.state_machine.handle_message(DisplayEventMessage {
      burst->event, burst->generation, burst->connection_epoch, burst->power_resume, burst->device_arrival, burst->topology_change,
    });
    for (int tick = 0; tick < 3; ++tick) {
      harness.clock.advance(std::chrono::milliseconds(250));
      harness.state_machine.handle_tick();
    }
    ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, removal ? attempts + 1 : attempts);
    if (removal) {
      EXPECT_FALSE(harness.run_recovery().success);
      EXPECT_TRUE(topology::equal_snapshot(harness.display_settings.snapshot, harness.baseline));
    }
  }
}

TEST(DisplayHelperV2StateMachine, ActivitySettlementReconfirmsIndependentWake) {
  using namespace display_helper::v2;
  enum class Settlement { Active, Inactive, Retired };
  for (const auto event : {DisplayEvent::DisplayChange, DisplayEvent::PowerResume}) {
    for (const auto result : {Settlement::Active, Settlement::Inactive, Settlement::Retired}) {
      SCOPED_TRACE(static_cast<int>(event));
      SCOPED_TRACE(static_cast<int>(result));
      VirtualDesktopRecoveryHarness harness;
      harness.display_settings.devices.clear();
      if (event == DisplayEvent::PowerResume) {
        harness.add_active_device("LG");
      } else {
        harness.add_inactive_device("LG");
      }
      ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
      constexpr std::uint64_t epoch = 7;
      constexpr std::uint64_t ticket = 23;
      auto owner = epoch;
      harness.state_machine.set_connection_epoch_provider([&] { return owner; });
      std::uint64_t revision = 0;
      bool parked = false;
      harness.state_machine.set_recovery_status_result_callback(
        [&](std::uint64_t, RecoveryStatus, std::uint64_t value, bool ack, std::uint64_t) {
          revision = value;
          parked = ack;
        });
      harness.display_settings.topology_status = ApplyStatus::Retryable;
      harness.state_machine.handle_message(RevertCommand {
        .generation = harness.cancellation.current_generation(), .connection_epoch = epoch,
        .immediate = true, .restore_ticket = ticket,
      });
      ASSERT_FALSE(harness.run_recovery().success);
      harness.clock.advance(std::chrono::minutes(3));
      harness.state_machine.handle_tick();
      harness.display_settings.devices.clear();
      harness.add_active_device("LG");
      harness.display_settings.snapshot = make_snapshot("LG");
      harness.display_settings.topology = harness.display_settings.snapshot.m_topology;
      const auto generation = harness.cancellation.current_generation();
      harness.state_machine.handle_message(DisplayEventMessage {event, generation, epoch});
      harness.display_settings.path_mapping_incomplete = true;
      for (int tick = 0; tick < 3; ++tick) {
        harness.clock.advance(std::chrono::milliseconds(250));
        harness.state_machine.handle_tick();
      }
      EXPECT_EQ(revision, 0u);
      harness.display_settings.path_mapping_incomplete = false;
      if (result == Settlement::Retired) {
        ++owner;
      } else if (result == Settlement::Inactive) {
        harness.display_settings.devices.clear();
        harness.add_inactive_device("LG");
        harness.add_active_device("Yamaha");
      }
      harness.clock.advance(std::chrono::milliseconds(250));
      harness.state_machine.handle_tick();
      harness.state_machine.handle_tick();
      EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
      EXPECT_EQ(revision, result == Settlement::Active ? 1u : 0u);
      if (revision != 0) {
        harness.state_machine.handle_message(RecoveryStatusCommand {ticket, generation, epoch, true});
      }
      EXPECT_EQ(parked, result == Settlement::Active);
    }
  }
}

TEST(DisplayHelperV2StateMachine, DisplayChangeRetainsOnlyNewlyActiveSavedOutputsAcrossIncompleteMapping) {
  using namespace display_helper::v2;
  enum class Wake { Stable, Delayed, Gone, AlreadyActive, ActivatedByRecovery, DuringBackoff };
  for (const auto wake : {Wake::Stable, Wake::Delayed, Wake::Gone, Wake::AlreadyActive, Wake::ActivatedByRecovery, Wake::DuringBackoff}) {
    SCOPED_TRACE(static_cast<int>(wake));
    VirtualDesktopRecoveryHarness harness;
    if (wake == Wake::AlreadyActive) {
      harness.add_active_device("LG");
    } else {
      harness.add_inactive_device("LG");
    }
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Golden, make_snapshot("TV")));
    constexpr std::uint64_t epoch = 7;
    constexpr std::uint64_t ticket = 23;
    harness.state_machine.set_connection_epoch_provider([] { return epoch; });
    std::uint64_t revision = 0;
    bool parked = false;
    harness.state_machine.set_recovery_status_result_callback(
      [&](std::uint64_t, RecoveryStatus, std::uint64_t value, bool ack, std::uint64_t) {
        revision = value;
        parked = ack;
      });
    harness.display_settings.topology_status = wake == Wake::ActivatedByRecovery ? ApplyStatus::Ok : ApplyStatus::Retryable;
    harness.state_machine.handle_message(RevertCommand {
      .generation = harness.cancellation.current_generation(), .connection_epoch = epoch,
      .always_restore_from_golden = true, .immediate = true, .restore_ticket = ticket,
    });
    const bool during_backoff = wake == Wake::DuringBackoff;
    if (during_backoff) {
      // The last three-second backoff crosses the primary window deadline.
      harness.dispatcher.recovery_completion({.display_may_have_changed = true});
      harness.drain_messages();
      harness.clock.advance(std::chrono::seconds(118));
      harness.state_machine.handle_tick();
      ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
      harness.dispatcher.recovery_completion({.display_may_have_changed = true});
      harness.drain_messages();
      harness.clock.advance(std::chrono::seconds(2));
    } else {
      ASSERT_FALSE(harness.run_recovery().success);
      harness.clock.advance(std::chrono::minutes(3));
      harness.state_machine.handle_tick();
    }

    harness.display_settings.devices.pop_back();
    harness.add_active_device("LG");
    const auto generation = harness.cancellation.current_generation();
    harness.state_machine.handle_message(DisplayEventMessage {DisplayEvent::DisplayChange, generation, epoch});
    harness.state_machine.handle_tick();
    harness.display_settings.path_mapping_incomplete = wake != Wake::Stable;
    for (int tick = 0; tick < (during_backoff ? 4 : 3); ++tick) {
      EXPECT_EQ(revision, 0u);
      harness.clock.advance(std::chrono::milliseconds(250));
      harness.state_machine.handle_tick();
    }
    if (wake == Wake::Gone) {
      harness.display_settings.devices.pop_back();
      harness.add_inactive_device("LG");
      harness.add_active_device("YAMAHA");
    }
    harness.display_settings.path_mapping_incomplete = false;
    harness.clock.advance(std::chrono::milliseconds(250));
    harness.state_machine.handle_tick();
    EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, during_backoff ? 2 : 1);
    const bool confirmed = wake == Wake::Stable || wake == Wake::Delayed || during_backoff;
    EXPECT_EQ(revision, confirmed ? 1u : 0u);
    if (revision != 0) {
      harness.state_machine.handle_message(RecoveryStatusCommand {ticket, generation, epoch, true});
    }
    EXPECT_EQ(parked, confirmed);
  }
}

TEST(DisplayHelperV2StateMachine, VerifiedWakeSurvivesUnavailableArrivalRechecks) {
  using namespace display_helper::v2;
  for (const auto scenario : {0, 1, 2, 3, 4, 5, 6, 7}) {
    SCOPED_TRACE(scenario);
    const bool stays_active = scenario != 0 && scenario != 6;
    const bool fallback_confirmed = scenario >= 2;
    const bool unrelated_burst = scenario == 3 || scenario == 4;
    const bool coalesced_resume = scenario >= 5;
    const bool separate_removal = scenario == 4 || scenario == 5 || scenario == 6;
    VirtualDesktopRecoveryHarness harness;
    harness.add_inactive_device("LG");
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Golden, make_snapshot("TV")));
    constexpr std::uint64_t ticket = 23;
    constexpr std::uint64_t epoch = 7;
    harness.state_machine.set_connection_epoch_provider([] { return epoch; });
    std::uint64_t revision = 0;
    bool parked = false;
    harness.state_machine.set_recovery_status_result_callback(
      [&](std::uint64_t, RecoveryStatus, std::uint64_t value, bool ack, std::uint64_t) {
        revision = value;
        parked = ack;
      });
    harness.display_settings.topology_status = fallback_confirmed ? ApplyStatus::Ok : ApplyStatus::Retryable;
    harness.state_machine.handle_message(RevertCommand {
      .generation = harness.cancellation.current_generation(), .connection_epoch = epoch,
      .always_restore_from_golden = fallback_confirmed, .immediate = true, .restore_ticket = ticket,
    });
    ASSERT_FALSE(harness.run_recovery().success);
    ASSERT_EQ(harness.display_settings.apply_snapshot_calls, fallback_confirmed ? 1 : 0);
    harness.clock.advance(std::chrono::minutes(3));
    harness.state_machine.handle_tick();

    harness.display_settings.devices.pop_back();
    harness.add_active_device("LG");
    const auto generation = harness.cancellation.current_generation();
    DebouncedTrigger debounce(std::chrono::milliseconds(500));
    if (coalesced_resume) {
      debounce.notify(harness.clock.now(), generation, epoch, DisplayEvent::PowerResume);
      harness.clock.advance(std::chrono::milliseconds(10));
    }
    debounce.notify(harness.clock.now(), generation, epoch, DisplayEvent::DeviceArrival);
    if (scenario == 3) {
      harness.clock.advance(std::chrono::milliseconds(10));
      debounce.notify(harness.clock.now(), generation, epoch, DisplayEvent::DeviceRemoval);
    }
    harness.clock.advance(std::chrono::milliseconds(500));
    const auto burst = debounce.take_if_due(harness.clock.now());
    ASSERT_TRUE(burst);
    harness.state_machine.handle_message(DisplayEventMessage {
      burst->event, burst->generation, burst->connection_epoch, burst->power_resume, burst->device_arrival,
    });
    EXPECT_EQ(revision, 0u);
    harness.display_settings.path_mapping_incomplete = true;
    for (int round = 0; round < 3; ++round) {
      if (separate_removal && round == 2) {
        harness.clock.advance(std::chrono::milliseconds(50));
        harness.state_machine.handle_message(DisplayEventMessage {DisplayEvent::DeviceRemoval, generation, epoch});
        harness.clock.advance(std::chrono::milliseconds(200));
      } else {
        harness.clock.advance(std::chrono::milliseconds(250));
      }
      harness.state_machine.handle_tick();
      EXPECT_EQ(revision, 0u);
    }
    harness.display_settings.path_mapping_incomplete = false;
    if (!stays_active) {
      harness.display_settings.devices.pop_back();
      harness.add_inactive_device("LG");
    }
    harness.clock.advance(std::chrono::milliseconds(250));
    harness.state_machine.handle_tick();
    EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
    EXPECT_EQ(revision, stays_active && !unrelated_burst ? 1u : 0u);
    if (revision != 0) {
      harness.state_machine.handle_message(RecoveryStatusCommand {ticket, generation, epoch, true});
    }
    EXPECT_EQ(parked, stays_active && !unrelated_burst);
    if (unrelated_burst) {
      harness.add_inactive_device("TV");
      harness.display_settings.valid_topology_ids.insert("TV");
      harness.display_settings.apply_snapshot_ids.insert("TV");
      harness.state_machine.handle_message(DisplayEventMessage {DisplayEvent::DeviceArrival, generation, epoch});
      EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
      if (harness.state_machine.state() == State::Recovery) {
        harness.baseline = make_snapshot("TV");
        harness.validate_restored_desktop();
      }
    }
  }
}

TEST(DisplayHelperV2StateMachine, RetainedWakeHintTracksTheNewlyReturnedActiveOutput) {
  using namespace display_helper::v2;
  VirtualDesktopRecoveryHarness harness;
  harness.add_inactive_device("LG");
  ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
  auto golden = make_snapshot("TV");
  golden.m_modes.at("TV").m_resolution = {3840, 2160};
  ASSERT_TRUE(harness.storage.save(SnapshotTier::Golden, golden));
  harness.display_settings.valid_topology_ids.insert("TV");
  harness.display_settings.topology_status = ApplyStatus::Retryable;
  constexpr std::uint64_t epoch = 7;
  constexpr std::uint64_t ticket = 23;
  harness.state_machine.set_connection_epoch_provider([] { return epoch; });
  std::uint64_t revision = 0;
  bool parked = false;
  harness.state_machine.set_recovery_status_result_callback(
    [&](std::uint64_t, RecoveryStatus, std::uint64_t value, bool ack, std::uint64_t) {
      revision = value;
      parked = ack;
    });
  harness.state_machine.handle_message(RevertCommand {
    .generation = harness.cancellation.current_generation(), .connection_epoch = epoch,
    .immediate = true, .restore_ticket = ticket,
  });
  ASSERT_FALSE(harness.run_recovery().success);
  harness.clock.advance(std::chrono::minutes(3));
  harness.state_machine.handle_tick();

  harness.display_settings.devices.clear();
  harness.add_active_device("LG");
  const auto generation = harness.cancellation.current_generation();
  harness.state_machine.handle_message(DisplayEventMessage {DisplayEvent::DeviceArrival, generation, epoch});
  ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
  EXPECT_EQ(revision, 0u);
  harness.display_settings.devices.clear();
  harness.add_active_device("TV");
  harness.display_settings.snapshot = make_snapshot("TV");
  harness.display_settings.topology = harness.display_settings.snapshot.m_topology;
  harness.clock.advance(std::chrono::milliseconds(250));
  harness.state_machine.handle_tick();
  ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
  EXPECT_EQ(revision, 0u);
  ASSERT_FALSE(harness.run_recovery().success);

  const auto retry_generation = harness.cancellation.current_generation();
  harness.state_machine.handle_message(DisplayEventMessage {DisplayEvent::DisplayChange, retry_generation, epoch});
  EXPECT_EQ(revision, 0u);
  harness.clock.advance(std::chrono::seconds(31));
  harness.state_machine.handle_tick();
  EXPECT_EQ(revision, 1u);
  if (revision != 0) {
    harness.state_machine.handle_message(RecoveryStatusCommand {ticket, retry_generation, epoch, true});
  }
  EXPECT_TRUE(parked);
}

TEST(DisplayHelperV2StateMachine, FallbackLossHintRequiresAnIndependentlyActivePhysicalOutput) {
  using namespace display_helper::v2;
  for (const bool activation_works : {false, true}) {
    SCOPED_TRACE(activation_works);
    VirtualDesktopRecoveryHarness harness;
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Golden, make_snapshot("TV")));
    harness.add_inactive_device("LG");
    constexpr std::uint64_t ticket = 23;
    constexpr std::uint64_t epoch = 7;
    harness.state_machine.set_connection_epoch_provider([] { return epoch; });
    std::uint64_t revision = 0;
    bool parked = false;
    harness.state_machine.set_recovery_status_result_callback(
      [&](std::uint64_t, RecoveryStatus, std::uint64_t value, bool ack, std::uint64_t) {
        revision = value;
        parked = ack;
      });
    harness.state_machine.handle_message(RevertCommand {
      .generation = harness.cancellation.current_generation(), .connection_epoch = epoch,
      .always_restore_from_golden = true, .immediate = true, .restore_ticket = ticket,
    });
    ASSERT_FALSE(harness.run_recovery().success);
    ASSERT_TRUE(topology::equal_snapshot(harness.display_settings.snapshot, harness.baseline));
    harness.clock.advance(std::chrono::minutes(3));
    harness.state_machine.handle_tick();

    harness.display_settings.devices.clear();
    harness.add_active_device("SunshineVirtualDisplay");
    harness.add_inactive_device("LG");
    harness.display_settings.snapshot = make_snapshot("SunshineVirtualDisplay");
    harness.display_settings.topology = harness.display_settings.snapshot.m_topology;
    harness.display_settings.apply_snapshot_ids.clear();
    if (!activation_works) {
      harness.display_settings.topology_status = ApplyStatus::Retryable;
    }
    auto generation = harness.cancellation.current_generation();
    harness.state_machine.handle_message(DisplayEventMessage {DisplayEvent::DisplayChange, generation, epoch});
    ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
    ASSERT_FALSE(harness.run_recovery().success);

    generation = harness.cancellation.current_generation();
    harness.state_machine.handle_message(DisplayEventMessage {DisplayEvent::DisplayChange, generation, epoch});
    EXPECT_EQ(revision, 0u);
    harness.clock.advance(std::chrono::seconds(31));
    harness.state_machine.handle_tick();
    EXPECT_EQ(revision, activation_works ? 1u : 0u);
    if (revision != 0) {
      harness.state_machine.handle_message(RecoveryStatusCommand {ticket, generation, epoch, true});
    }
    EXPECT_EQ(parked, activation_works);
  }
}

TEST(DisplayHelperV2StateMachine, DeferredDisplayFeedbackDoesNotParkBeforeGoldenReturns) {
  using namespace display_helper::v2;
  enum class Timing { During, After, FailedSettings, Backoff, BackoffFailedSettings, BackoffRemoval };
  for (const auto &[event, timing] : {
         std::pair {DisplayEvent::DisplayChange, Timing::During}, std::pair {DisplayEvent::DisplayChange, Timing::After},
         std::pair {DisplayEvent::PowerResume, Timing::During}, std::pair {DisplayEvent::PowerResume, Timing::After},
         std::pair {DisplayEvent::PowerResume, Timing::FailedSettings},
         std::pair {DisplayEvent::PowerResume, Timing::Backoff},
         std::pair {DisplayEvent::PowerResume, Timing::BackoffFailedSettings},
         std::pair {DisplayEvent::PowerResume, Timing::BackoffRemoval},
       }) {
    SCOPED_TRACE(static_cast<int>(event));
    SCOPED_TRACE(static_cast<int>(timing));
    const bool during_worker = timing == Timing::During;
    const bool backoff = timing == Timing::Backoff || timing == Timing::BackoffFailedSettings || timing == Timing::BackoffRemoval;
    VirtualDesktopRecoveryHarness harness;
    auto golden = harness.baseline;
    golden.m_topology.push_back({"TV"});
    golden.m_modes["TV"] = golden.m_modes.at("LG");
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Golden, golden));
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
    harness.add_inactive_device("LG");
    constexpr std::uint64_t epoch = 7;
    constexpr std::uint64_t ticket = 23;
    harness.state_machine.set_connection_epoch_provider([] { return epoch; });
    std::uint64_t revision = 0;
    bool parked = false;
    harness.state_machine.set_recovery_status_result_callback(
      [&](std::uint64_t, RecoveryStatus, std::uint64_t value, bool ack, std::uint64_t) {
        revision = value;
        parked = ack;
      });
    harness.state_machine.handle_message(RevertCommand {
      .generation = harness.cancellation.current_generation(),
      .connection_epoch = epoch,
      .always_restore_from_golden = true,
      .immediate = true,
      .restore_ticket = ticket,
    });
    const auto deadline = harness.clock.now() + RestoreScheduler::kRestoreWindowPrimary;
    if (backoff) {
      harness.display_settings.topology_status = ApplyStatus::Retryable;
      while (harness.dispatcher.recovery_dispatch_count < 5 && harness.clock.now() < deadline) {
        if (harness.state_machine.state() == State::Recovery) {
          ASSERT_FALSE(harness.run_recovery().success);
        }
        harness.clock.advance(std::chrono::milliseconds(100));
        harness.state_machine.handle_tick();
      }
      ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, 5);
      harness.display_settings.topology_status = ApplyStatus::Ok;
    } else {
      harness.clock.advance(std::chrono::seconds(119));
    }
    if (timing == Timing::FailedSettings || timing == Timing::BackoffFailedSettings) {
      harness.display_settings.apply_snapshot_ids.clear();
    }
    const DisplayEventMessage feedback {
      event, harness.cancellation.current_generation(), epoch
    };
    if (during_worker) {
      harness.state_machine.handle_message(feedback);
    }
    ASSERT_FALSE(harness.run_recovery().success);
    ASSERT_GT(harness.display_settings.apply_snapshot_calls, 0);
    if (!during_worker) {
      harness.clock.advance(std::chrono::milliseconds(500));
      harness.state_machine.handle_message(feedback);
    }
    if (timing == Timing::BackoffRemoval) {
      // An unrelated removal after quiet must not inherit the worker's power event.
      harness.clock.advance(std::chrono::seconds(2));
      harness.state_machine.handle_message(DisplayEventMessage {DisplayEvent::DeviceRemoval, feedback.generation, epoch});
    }
    do {
      harness.clock.advance(std::chrono::milliseconds(100));
      harness.state_machine.handle_tick();
    } while (harness.clock.now() <= deadline + std::chrono::seconds(2));
    EXPECT_EQ(revision, 0u);
    if (revision != 0) {
      harness.state_machine.handle_message(RecoveryStatusCommand {
        ticket, harness.cancellation.current_generation(), epoch, true
      });
    }
    EXPECT_FALSE(parked);
    harness.display_settings.apply_snapshot_ids.insert("LG");
    harness.add_inactive_device("TV");
    harness.state_machine.handle_message(DisplayEventMessage {
      DisplayEvent::DeviceArrival, harness.cancellation.current_generation(), epoch
    });
    EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, backoff ? 6 : 2);
    if (harness.state_machine.state() == State::Recovery) {
      harness.baseline = golden;
      harness.validate_restored_desktop();
    }
  }
}

TEST(DisplayHelperV2StateMachine, ArrivingBaselineMonitorSurvivesTransientIncompleteMapping) {
  using namespace display_helper::v2;
  for (const auto unavailable_reads : {0, 1, 35}) {
    SCOPED_TRACE(unavailable_reads);
    VirtualDesktopRecoveryHarness harness;
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
    harness.state_machine.handle_message(RevertCommand {
      .generation = harness.cancellation.current_generation(),
      .immediate = true,
    });
    ASSERT_FALSE(harness.run_recovery().success);
    harness.clock.advance(std::chrono::minutes(3));
    harness.state_machine.handle_tick();

    harness.add_inactive_device("LG");
    harness.display_settings.path_mapping_incomplete = unavailable_reads != 0;
    const auto reads_before_arrival = harness.display_settings.checked_enumerations;
    harness.state_machine.handle_message(DisplayEventMessage {
      DisplayEvent::DeviceArrival, harness.cancellation.current_generation()
    });
    if (unavailable_reads != 0) {
      EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
      harness.display_settings.path_mapping_incomplete = unavailable_reads > 1;
      for (int i = 0; i < unavailable_reads; ++i) {
        harness.clock.advance(std::chrono::milliseconds(250));
        harness.state_machine.handle_tick();
      }
    }
    if (unavailable_reads > 1) {
      EXPECT_EQ(harness.display_settings.checked_enumerations - reads_before_arrival, 4);
      harness.display_settings.path_mapping_incomplete = false;
      harness.clock.advance(std::chrono::seconds(1));
      harness.state_machine.handle_tick();
      EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
    } else {
      EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
      if (harness.state_machine.state() == State::Recovery) {
        harness.validate_restored_desktop();
      }
    }
  }
}

TEST(DisplayHelperV2StateMachine, ResumeRestoresEnumerableInactiveMonitorOnVirtualOnlyDesktop) {
  using namespace display_helper::v2;
  VirtualDesktopRecoveryHarness harness;
  harness.add_inactive_device("LG");
  ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
  harness.display_settings.topology_status = ApplyStatus::Retryable;
  std::uint64_t revision = 0;
  harness.state_machine.set_recovery_status_result_callback(
    [&](std::uint64_t, RecoveryStatus, std::uint64_t value, bool, std::uint64_t) { revision = value; });
  harness.state_machine.handle_message(RevertCommand {
    .generation = harness.cancellation.current_generation(),
    .immediate = true,
    .restore_ticket = 23,
  });
  ASSERT_FALSE(harness.run_recovery().success);
  harness.clock.advance(std::chrono::minutes(3));
  harness.state_machine.handle_tick();
  ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, 1);

  harness.display_settings.topology_status = ApplyStatus::Ok;
  harness.state_machine.handle_message(DisplayEventMessage {
    DisplayEvent::PowerResume, harness.cancellation.current_generation()
  });
  ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
  EXPECT_EQ(revision, 0u);
  harness.validate_restored_desktop();
}

TEST(DisplayHelperV2StateMachine, ResumeRechecksTransientMappingOnVirtualOnlyDesktop) {
  using namespace display_helper::v2;
  for (const bool remains_unavailable : {false, true}) {
    SCOPED_TRACE(remains_unavailable);
    VirtualDesktopRecoveryHarness harness;
    harness.add_inactive_device("LG");
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
    harness.display_settings.topology_status = ApplyStatus::Retryable;
    harness.state_machine.handle_message(RevertCommand {
      .generation = harness.cancellation.current_generation(), .immediate = true,
    });
    ASSERT_FALSE(harness.run_recovery().success);
    harness.clock.advance(std::chrono::minutes(3));
    harness.state_machine.handle_tick();

    harness.display_settings.topology_status = ApplyStatus::Ok;
    harness.display_settings.path_mapping_incomplete = true;
    const auto reads = harness.display_settings.checked_enumerations;
    harness.state_machine.handle_message(DisplayEventMessage {
      DisplayEvent::PowerResume, harness.cancellation.current_generation()
    });
    EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
    harness.display_settings.path_mapping_incomplete = remains_unavailable;
    for (int tick = 0; tick < 8; ++tick) {
      harness.clock.advance(std::chrono::milliseconds(250));
      harness.state_machine.handle_tick();
    }
    if (remains_unavailable) {
      EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
      EXPECT_EQ(harness.display_settings.checked_enumerations - reads, 4);
    } else {
      EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
      if (harness.state_machine.state() == State::Recovery) {
        harness.validate_restored_desktop();
      }
    }
  }
}

TEST(DisplayHelperV2StateMachine, ExpiredRecoveryRepairsLossOfConfirmedFallbackAfterDisplayChange) {
  using namespace display_helper::v2;
  VirtualDesktopRecoveryHarness harness;
  harness.add_inactive_device("LG");
  ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
  ASSERT_TRUE(harness.storage.save(SnapshotTier::Golden, make_snapshot("TV")));
  harness.state_machine.handle_message(RevertCommand {
    .generation = harness.cancellation.current_generation(),
    .always_restore_from_golden = true,
    .immediate = true,
  });
  harness.clock.advance(std::chrono::seconds(119));
  ASSERT_FALSE(harness.run_recovery().success);
  ASSERT_TRUE(topology::equal_snapshot(harness.display_settings.snapshot, harness.baseline));

  harness.display_settings.devices.clear();
  harness.add_active_device("SunshineVirtualDisplay");
  harness.add_inactive_device("LG");
  harness.display_settings.snapshot = make_snapshot("SunshineVirtualDisplay");
  harness.display_settings.topology = harness.display_settings.snapshot.m_topology;
  const DisplayEventMessage change {DisplayEvent::DisplayChange, harness.cancellation.current_generation()};
  harness.state_machine.handle_message(change);
  harness.clock.advance(std::chrono::seconds(3));
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);

  harness.state_machine.handle_message(change);
  ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
  EXPECT_FALSE(harness.run_recovery().success);
  EXPECT_TRUE(topology::equal_snapshot(harness.display_settings.snapshot, harness.baseline));
}

TEST(DisplayHelperV2StateMachine, CoalescedFallbackLossAndLaterResumeHaveSeparateRecoveryWindows) {
  using namespace display_helper::v2;
  for (const bool activation_returns : {false, true}) {
    SCOPED_TRACE(activation_returns);
    VirtualDesktopRecoveryHarness harness;
    harness.add_inactive_device("LG");
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
    ASSERT_TRUE(harness.storage.save(SnapshotTier::Golden, make_snapshot("TV")));
    harness.state_machine.handle_message(RevertCommand {
      .generation = harness.cancellation.current_generation(), .always_restore_from_golden = true, .immediate = true,
    });
    ASSERT_FALSE(harness.run_recovery().success);
    ASSERT_TRUE(topology::equal_snapshot(harness.display_settings.snapshot, harness.baseline));
    harness.clock.advance(std::chrono::minutes(3));
    harness.state_machine.handle_tick();

    harness.display_settings.devices.clear();
    harness.add_active_device("SunshineVirtualDisplay");
    harness.add_inactive_device("LG");
    harness.display_settings.snapshot = make_snapshot("SunshineVirtualDisplay");
    harness.display_settings.topology = harness.display_settings.snapshot.m_topology;
    harness.display_settings.topology_status = ApplyStatus::Retryable;
    DebouncedTrigger debounce(std::chrono::milliseconds(500));
    const auto generation = harness.cancellation.current_generation();
    debounce.notify(harness.clock.now(), generation, 0, DisplayEvent::DeviceRemoval);
    harness.clock.advance(std::chrono::milliseconds(10));
    debounce.notify(harness.clock.now(), generation, 0, DisplayEvent::DisplayChange);
    harness.clock.advance(std::chrono::milliseconds(500));
    const auto event = debounce.take_if_due(harness.clock.now());
    ASSERT_TRUE(event);
    ASSERT_EQ(event->event, DisplayEvent::DeviceRemoval);
    harness.state_machine.handle_message(DisplayEventMessage {
      event->event, event->generation, event->connection_epoch, event->power_resume
    });
    EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
    if (harness.state_machine.state() != State::Recovery) {
      // Exercise the later wake independently even on a build that missed the burst.
      harness.state_machine.handle_message(DisplayEventMessage {DisplayEvent::DisplayChange, generation});
    }
    ASSERT_EQ(harness.state_machine.state(), State::Recovery);
    ASSERT_FALSE(harness.run_recovery().success);
    harness.clock.advance(std::chrono::seconds(31));
    harness.state_machine.handle_tick();

    if (activation_returns) {
      harness.display_settings.topology_status = ApplyStatus::Ok;
    }
    const DisplayEventMessage wake {DisplayEvent::PowerResume, harness.cancellation.current_generation()};
    harness.state_machine.handle_message(wake);
    EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 3);
    if (harness.state_machine.state() == State::Recovery) {
      ASSERT_FALSE(harness.run_recovery().success);
      if (activation_returns) {
        EXPECT_TRUE(topology::equal_snapshot(harness.display_settings.snapshot, harness.baseline));
      } else {
        harness.clock.advance(std::chrono::seconds(31));
        harness.state_machine.handle_tick();
        harness.state_machine.handle_message(wake);
        EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 3);
      }
    }
  }
}

TEST(DisplayHelperV2StateMachine, ResumeHintSurvivesFailedSettingsAfterPhysicalActivation) {
  using namespace display_helper::v2;
  VirtualDesktopRecoveryHarness harness;
  harness.add_inactive_device("LG");
  ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
  constexpr std::uint64_t ticket = 23;
  constexpr std::uint64_t epoch = 7;
  harness.state_machine.set_connection_epoch_provider([] { return epoch; });
  std::uint64_t revision = 0;
  bool parked = false;
  harness.state_machine.set_recovery_status_result_callback(
    [&](std::uint64_t, RecoveryStatus, std::uint64_t value, bool ack, std::uint64_t) {
      revision = value;
      parked = ack;
    });
  harness.display_settings.topology_status = ApplyStatus::Retryable;
  harness.state_machine.handle_message(RevertCommand {
    .generation = harness.cancellation.current_generation(), .connection_epoch = epoch,
    .immediate = true, .restore_ticket = ticket,
  });
  ASSERT_FALSE(harness.run_recovery().success);
  harness.clock.advance(std::chrono::minutes(3));
  harness.state_machine.handle_tick();

  harness.display_settings.topology_status = ApplyStatus::Ok;
  harness.display_settings.apply_snapshot_ids.clear();
  harness.state_machine.handle_message(DisplayEventMessage {
    DisplayEvent::PowerResume, harness.cancellation.current_generation(), epoch
  });
  ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
  EXPECT_EQ(revision, 0u);
  harness.display_settings.snapshot = make_snapshot("LG");
  ASSERT_FALSE(harness.run_recovery().success);
  const auto generation = harness.cancellation.current_generation();
  harness.state_machine.handle_message(DisplayEventMessage {DisplayEvent::DisplayChange, generation, epoch});
  EXPECT_EQ(revision, 0u);
  harness.clock.advance(std::chrono::seconds(31));
  harness.state_machine.handle_tick();
  EXPECT_EQ(revision, 1u);
  if (revision != 0) {
    harness.state_machine.handle_message(RecoveryStatusCommand {ticket, generation, epoch, true});
  }
  EXPECT_TRUE(parked);
}

TEST(DisplayHelperV2StateMachine, GenuineReturnHintSurvivesFailedSettingsAfterPhysicalActivation) {
  using namespace display_helper::v2;
  VirtualDesktopRecoveryHarness harness;
  ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, harness.baseline));
  constexpr std::uint64_t ticket = 23;
  constexpr std::uint64_t epoch = 7;
  harness.state_machine.set_connection_epoch_provider([] { return epoch; });
  std::uint64_t revision = 0;
  bool parked = false;
  harness.state_machine.set_recovery_status_result_callback(
    [&](std::uint64_t, RecoveryStatus, std::uint64_t value, bool ack, std::uint64_t) {
      revision = value;
      parked = ack;
    });
  harness.state_machine.handle_message(RevertCommand {
    .generation = harness.cancellation.current_generation(), .connection_epoch = epoch,
    .immediate = true, .restore_ticket = ticket,
  });
  ASSERT_FALSE(harness.run_recovery().success);
  harness.clock.advance(std::chrono::minutes(3));
  harness.state_machine.handle_tick();

  harness.add_inactive_device("LG");
  harness.state_machine.handle_message(DisplayEventMessage {
    DisplayEvent::DeviceArrival, harness.cancellation.current_generation(), epoch
  });
  ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
  EXPECT_EQ(revision, 0u);

  harness.display_settings.apply_snapshot_ids.clear();
  harness.display_settings.snapshot = make_snapshot("LG");
  ASSERT_FALSE(harness.run_recovery().success);
  const auto generation = harness.cancellation.current_generation();
  harness.state_machine.handle_message(DisplayEventMessage {DisplayEvent::DisplayChange, generation, epoch});
  EXPECT_EQ(revision, 0u);
  // Leave the event window without executing another worker. The tick must
  // recheck the earlier return even though this notification was feedback.
  harness.display_settings.path_mapping_incomplete = true;
  harness.clock.advance(std::chrono::seconds(31));
  harness.state_machine.handle_tick();
  EXPECT_EQ(revision, 0u);
  harness.display_settings.path_mapping_incomplete = false;
  harness.clock.advance(std::chrono::milliseconds(250));
  harness.state_machine.handle_tick();
  EXPECT_EQ(revision, 1u);
  if (revision != 0) {
    harness.state_machine.handle_message(RecoveryStatusCommand {ticket, generation, epoch, true});
  }
  EXPECT_TRUE(parked);
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
}

TEST(DisplayHelperV2StateMachine, EnumerableMonitorWakePublishesCleanupHintWithoutRestoring) {
  using namespace display_helper::v2;
  StateMachineHarness harness;
  constexpr std::uint64_t epoch = 7;
  harness.state_machine.set_connection_epoch_provider([] { return epoch; });
  harness.add_inactive_device("LG");
  harness.seed_current_snapshot("LG");

  std::uint64_t revision = 0;
  auto reported = RecoveryStatus::Unknown;
  harness.state_machine.set_recovery_status_result_callback(
    [&](std::uint64_t, RecoveryStatus status, std::uint64_t event_revision, bool, std::uint64_t) {
      revision = event_revision;
      reported = status;
    });
  harness.state_machine.handle_message(RevertCommand {
    .generation = harness.cancellation.current_generation(),
    .connection_epoch = epoch,
    .immediate = true,
    .restore_ticket = 23,
  });
  harness.dispatcher.recovery_completion({.display_may_have_changed = true});
  harness.drain_messages();
  ASSERT_EQ(reported, RecoveryStatus::Failed);
  harness.clock.advance(std::chrono::minutes(3));

  harness.display_settings.devices.clear();
  harness.add_active_device("LG");
  const auto generation = harness.cancellation.current_generation();
  harness.state_machine.handle_message(DisplayEventMessage {DisplayEvent::PowerResume, generation, epoch - 1});
  harness.state_machine.handle_message(DisplayEventMessage {DisplayEvent::PowerResume, generation - 1, epoch});
  EXPECT_EQ(revision, 0u);
  harness.state_machine.handle_message(DisplayEventMessage {DisplayEvent::PowerResume, generation, epoch});
  EXPECT_EQ(revision, 1u);
  EXPECT_EQ(reported, RecoveryStatus::Failed);
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);
}

TEST(DisplayHelperV2StateMachine, DeferredReturnRunsAuthoritativeGoldenRestoreThroughValidation) {
  StateMachineHarness harness;
  start_physical_baseline_recovery(harness);
  auto golden = make_snapshot(kReturnedPhysicalBaseline);
  golden.m_modes[kReturnedPhysicalBaseline] = display_device::DisplayMode {
    display_device::Resolution {3440, 1440},
    display_device::Rational {144, 1}
  };
  golden.m_primary_device = kReturnedPhysicalBaseline;
  golden.m_origins[kReturnedPhysicalBaseline] = display_device::Point {0, 0};
  ASSERT_TRUE(harness.storage.save(display_helper::v2::SnapshotTier::Golden, golden));
  // Run the actual first worker with the golden monitor absent. Its usable
  // session fallback arms the 60-second cooldown seen in the reporter's log.
  const auto session = make_snapshot("session_fallback");
  ASSERT_TRUE(harness.storage.save(display_helper::v2::SnapshotTier::Current, session));
  harness.add_active_device("session_fallback");
  harness.display_settings.topology = session.m_topology;
  harness.display_settings.snapshot = session;
  harness.display_settings.enact_restore = true;
  harness.display_settings.valid_topology_ids.insert("session_fallback");
  display_helper::v2::RecoveryOperation recovery {
    harness.display_settings,
    harness.storage,
    harness.golden_health,
    harness.restore_state,
    harness.clock
  };
  const auto fallback = recovery.run(harness.cancellation.token());
  ASSERT_FALSE(fallback.success);
  ASSERT_GT(harness.restore_state.last_session_restore_success_ms.load(), 0);
  harness.dispatcher.recovery_completion(fallback);
  harness.drain_messages();
  ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::EventLoop);
  harness.state_machine.handle_tick();
  harness.add_inactive_device(kReturnedPhysicalBaseline);
  harness.add_inactive_device("intentionally_disabled_other_monitor");
  harness.display_settings.topology = {{"old_virtual_output"}};
  harness.display_settings.snapshot = make_snapshot("old_virtual_output");
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {display_helper::v2::DisplayEvent::DeviceArrival, harness.cancellation.current_generation()});
  harness.clock.advance(std::chrono::milliseconds(1000));
  harness.state_machine.handle_tick();
  ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, 2);

  // Execute the real operation behind the newly scheduled worker. The port
  // models CCD accepting the exact baseline topology/mode, not enable-all.
  harness.display_settings.valid_topology_ids.insert(kReturnedPhysicalBaseline);
  harness.display_settings.apply_snapshot_ids.insert(kReturnedPhysicalBaseline);
  auto restored = recovery.run(harness.cancellation.token());
  ASSERT_TRUE(restored.success);
  ASSERT_TRUE(restored.snapshot);
  EXPECT_TRUE(display_helper::v2::topology::equal_snapshot(*restored.snapshot, golden));
  EXPECT_FALSE(harness.storage.load(display_helper::v2::SnapshotTier::Current));
  EXPECT_FALSE(harness.storage.load(display_helper::v2::SnapshotTier::Previous));
  harness.dispatcher.recovery_completion(restored);
  harness.drain_messages();
  ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::RecoveryValidation);

  display_helper::v2::RecoveryValidationOperation validation {harness.snapshot_service, harness.clock};
  harness.dispatcher.recovery_validation_completion(validation.run(*restored.snapshot, harness.cancellation.token()));
  harness.drain_messages();
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Waiting);
  EXPECT_FALSE(harness.state_machine.recovery_armed());
  EXPECT_EQ(harness.exit_code, 0);
  EXPECT_EQ(harness.display_settings.topology, golden.m_topology);
  EXPECT_FALSE(harness.display_settings.devices.back().m_info);
}

TEST(DisplayHelperV2StateMachine, InconsistentPhysicalCapturePreservesCurrentAndPrevious) {
  StateMachineHarness h;
  auto before = make_snapshot("ASUS");
  before.m_topology = {{"ASUS"}, {"DENON"}, {"AOC"}};
  before.m_modes["DENON"] = display_device::DisplayMode {};
  before.m_modes["AOC"] = display_device::DisplayMode {};
  before.m_primary_device = "ASUS";
  ASSERT_TRUE(h.storage.save(display_helper::v2::SnapshotTier::Current, before));
  const auto previous = make_snapshot("OLD");
  ASSERT_TRUE(h.storage.save(display_helper::v2::SnapshotTier::Previous, previous));
  h.display_settings.snapshot = before;
  h.add_active_device("DENON");
  h.add_active_device("AOC");
  EXPECT_FALSE(h.snapshot_ledger.refresh_current_preserving_previous({}));
  ASSERT_TRUE(h.storage.load(display_helper::v2::SnapshotTier::Current).has_value());
  EXPECT_EQ(h.storage.load(display_helper::v2::SnapshotTier::Current)->m_topology, before.m_topology);
  EXPECT_EQ(h.storage.load(display_helper::v2::SnapshotTier::Previous)->m_topology, previous.m_topology);
}

namespace {
  void verify_virtual_session(StateMachineHarness &harness, std::uint64_t id = 41) {
    display_helper::v2::ApplyRequest request;
    request.configuration = display_device::SingleDisplayConfiguration {};
    request.configuration->m_device_id = "virtual1";
    request.configuration->m_resolution = display_device::Resolution {1920, 1280};
    request.configuration->m_refresh_rate = display_device::Rational {1'000'000, 1000};
    request.virtual_layout = "extended";
    request.request_id = id;
    harness.state_machine.handle_message(display_helper::v2::ApplyCommand {
      request,
      harness.cancellation.current_generation(),
      7,
    });
    display_helper::v2::ApplyOutcome outcome;
    outcome.status = display_helper::v2::ApplyStatus::Ok;
    harness.dispatcher.apply_completion(outcome);
    harness.drain_messages();
    harness.dispatcher.verification_completion(true);
    harness.drain_messages();
    ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);
  }

  display_helper::v2::ApplyCommand repair_command(StateMachineHarness &harness, std::uint64_t owner = 41) {
    display_helper::v2::ApplyRequest request;
    request.configuration = display_device::SingleDisplayConfiguration {};
    request.configuration->m_device_id = "virtual1";
    request.reactivation_of = owner;
    request.request_id = 99;
    return {request, harness.cancellation.current_generation(), 7};
  }
}  // namespace

TEST(DisplayHelperV2Reactivation, ReusesVerifiedSessionWithoutReplayingStartupOrRestoreState) {
  StateMachineHarness harness;
  verify_virtual_session(harness);
  const int tasks = harness.task_manager.created;
  const int resets = harness.dispatcher.reset_dispatch_count;
  const int verifications = harness.dispatcher.verification_dispatch_count;
  harness.state_machine.handle_message(repair_command(harness));
  EXPECT_TRUE(harness.dispatcher.apply_request.reactivation_only);
  EXPECT_FALSE(harness.dispatcher.apply_reset_virtual_display);
  ASSERT_TRUE(harness.dispatcher.apply_request.configuration->m_refresh_rate);
  const auto &rate = std::get<display_device::Rational>(*harness.dispatcher.apply_request.configuration->m_refresh_rate);
  EXPECT_EQ(rate.m_numerator, 1'000'000u);
  EXPECT_EQ(rate.m_denominator, 1000u);
  display_helper::v2::ApplyOutcome outcome;
  outcome.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(outcome);
  harness.drain_messages();
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);
  EXPECT_TRUE(harness.state_machine.recovery_armed());
  EXPECT_EQ(harness.task_manager.created, tasks);
  EXPECT_EQ(harness.dispatcher.reset_dispatch_count, resets);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, verifications);
  // The original session APPLY remains the owner after any number of repairs.
  harness.state_machine.handle_message(repair_command(harness));
  EXPECT_TRUE(harness.dispatcher.apply_request.reactivation_only);
  EXPECT_EQ(harness.dispatcher.apply_request.request_id, 41u);
}

TEST(DisplayHelperV2Reactivation, RejectsWrongOwnerTargetConnectionAndConcurrentMutation) {
  StateMachineHarness harness;
  verify_virtual_session(harness);
  const int initial = harness.dispatcher.apply_dispatch_count;
  harness.state_machine.handle_message(repair_command(harness, 40));
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, initial);
  auto wrong_target = repair_command(harness);
  wrong_target.request.configuration->m_device_id = "other-client";
  harness.state_machine.handle_message(wrong_target);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, initial);
  auto retired = repair_command(harness);
  retired.connection_epoch = 6;
  harness.state_machine.handle_message(retired);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, initial);
  harness.state_machine.handle_message(repair_command(harness));
  harness.state_machine.handle_message(repair_command(harness));
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, initial + 1);
}

TEST(DisplayHelperV2Reactivation, UsesLatestConfirmedFractionalRefresh) {
  StateMachineHarness harness;
  verify_virtual_session(harness);
  display_helper::v2::RefreshRateCommand refresh {
    "virtual1",
    479'520,
    1000,
    harness.cancellation.current_generation(),
    7,
    77,
  };
  harness.state_machine.handle_message(refresh);
  ASSERT_TRUE(harness.dispatcher.refresh_completion);
  harness.dispatcher.refresh_completion(true);
  harness.drain_messages();
  harness.state_machine.handle_message(repair_command(harness));
  ASSERT_TRUE(harness.dispatcher.apply_request.configuration->m_refresh_rate);
  const auto &rate = std::get<display_device::Rational>(*harness.dispatcher.apply_request.configuration->m_refresh_rate);
  EXPECT_EQ(rate.m_numerator, 479'520u);
  EXPECT_EQ(rate.m_denominator, 1000u);
}

TEST(DisplayHelperV2Reactivation, TeardownWaitsForRepairAndRejectsLateCompletion) {
  StateMachineHarness harness;
  harness.seed_current_snapshot();
  verify_virtual_session(harness);
  harness.state_machine.handle_message(repair_command(harness));
  const auto generation = harness.cancellation.current_generation();
  harness.state_machine.handle_message(display_helper::v2::RevertCommand {generation, 7});
  display_helper::v2::ApplyOutcome outcome;
  outcome.status = display_helper::v2::ApplyStatus::Ok;
  outcome.display_may_have_changed = true;
  harness.dispatcher.apply_completion(outcome);
  harness.drain_messages();
  EXPECT_NE(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);
  const int applies = harness.dispatcher.apply_dispatch_count;
  harness.state_machine.handle_message(repair_command(harness));
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, applies);
}

#endif  // _WIN32 || SUNSHINE_TEST_PORTABLE_WINDOWS_TYPES
