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
  #include <cmath>
  #include <display_device/windows/display_mode_resolution.h>
  #include <deque>
  #include <map>
  #include <set>
  #include <stdexcept>

namespace {
  class FakeClock final : public display_helper::v2::IClock {
  public:
    std::chrono::steady_clock::time_point now() override {
      return now_;
    }

    void sleep_for(std::chrono::milliseconds duration) override {
      now_ += duration;
      if (on_sleep) {
        on_sleep();
      }
    }

    std::function<void()> on_sleep;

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
      std::function<void(display_helper::v2::VerificationOutcome)> completion) override {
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
      std::function<void(display_helper::v2::VerificationOutcome)> completion) override {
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
    std::function<void(display_helper::v2::VerificationOutcome)> verification_completion;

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
    display_helper::v2::ApplyStatus apply(const display_device::SingleDisplayConfiguration &config) override {
      using namespace display_helper::v2;
      ++configuration_writes;
      last_configured_device = config.m_device_id;
      if (track_virtual_settings && config.m_resolution) {
        snapshot.m_modes[config.m_device_id].m_resolution = *config.m_resolution;
      }
      if (emulate_settings_cache && settings_cache) {
        const auto initial = topology::strip_initial_state({*settings_cache, {"physical_a"}}, devices);
        if (!initial) {
          return ApplyStatus::Fatal;
        }
        auto [cached_plan, target, clones] = topology::compute_new_topology_and_metadata(
          config.m_device_prep, config.m_device_id, *initial);
        return apply_topology(cached_plan);
      }
      return apply_status;
    }

    bool reset_staged_apply_state() override {
      ++staged_reset_calls;
      settings_cache.reset();
      if (on_staged_reset) {
        on_staged_reset();
      }
      return true;
    }

    display_helper::v2::ApplyStatus apply_topology(const display_device::ActiveTopology &requested) override {
      ++apply_topology_calls;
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
      if (query_display_config_unavailable || path_mapping_incomplete || (allow_enumeration && !allow_enumeration())) {
        return std::nullopt;
      }
      return enumerate(detail);
    }

    display_device::ActiveTopology capture_topology() override {
      return on_capture_topology ? on_capture_topology() : topology;
    }

    bool validate_topology(const display_device::ActiveTopology &topology_input) override {
      return valid_topology_ids.count(extract_id(topology_input)) > 0;
    }

    display_device::DisplaySettingsSnapshot capture_snapshot() override {
      if (before_snapshot) {
        before_snapshot();
      }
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

    std::optional<bool> is_primary(const std::string &id) override {
      if (unavailable_primary_reads > 0) {
        --unavailable_primary_reads;
        if (on_unavailable_primary) {
          on_unavailable_primary();
        }
        return std::nullopt;
      }
      return !live_primary || *live_primary == id;
    }

    bool set_primary(const std::string &id, const std::function<bool()> &cancelled) override {
      if (cancelled()) {
        return false;
      }
      ++primary_writes;
      live_primary = id;
      return true;
    }

    bool configuration_matches(const display_device::SingleDisplayConfiguration &config) override {
      if (!track_virtual_settings) {
        return configuration_matches_result;
      }
      const auto &mode = snapshot.m_modes.at(config.m_device_id);
      const auto &hdr = snapshot.m_hdr_states.at(config.m_device_id);
      const auto hz = [](const display_device::Rational &rate) {
        return static_cast<double>(rate.m_numerator) / rate.m_denominator;
      };
      return (!config.m_resolution || mode.m_resolution == *config.m_resolution) &&
             (!config.m_refresh_rate || std::abs(hz(std::get<display_device::Rational>(*config.m_refresh_rate)) - hz(mode.m_refresh_rate)) <= 0.9) &&
             (!config.m_hdr_state || hdr == config.m_hdr_state);
    }

    bool apply_snapshot_settings(const display_helper::v2::Snapshot &settings) override {
      if (!track_virtual_settings) {
        return apply_snapshot(settings);
      }
      const auto supports_exact_mode = [&](const auto &entry) {
        return streaming_modes.empty() || std::any_of(streaming_modes.begin(), streaming_modes.end(), [&](const auto &mode) {
          return entry.second.m_resolution == mode.m_resolution && entry.second.m_refresh_rate == mode.m_refresh_rate;
        });
      };
      if (!std::all_of(settings.m_modes.begin(), settings.m_modes.end(), supports_exact_mode)) {
        return false;
      }
      return record_mode_write(settings.m_modes);
    }

    bool apply_temporary_streaming_modes(
      const display_device::DeviceDisplayModeMap &modes, const std::function<bool()> &cancelled
    ) override {
      if (cancelled()) {
        return false;
      }
      auto resolved = modes;
      for (auto &[id, mode] : resolved) {
        mode = display_device::win_utils::resolveRequestedDisplayMode(mode, streaming_modes, std::nullopt);
      }
      return record_mode_write(resolved);
    }

    bool record_mode_write(const display_device::DeviceDisplayModeMap &modes) {
      ++mode_writes;
      for (const auto &[id, mode] : modes) {
        snapshot.m_modes[id] = mode;
      }
      if (on_virtual_mode_write) {
        on_virtual_mode_write();
      }
      return true;
    }

    bool apply_snapshot_hdr_states(const display_helper::v2::Snapshot &settings) override {
      if (track_virtual_settings) {
        ++hdr_writes;
        EXPECT_EQ(settings.m_hdr_states.size(), 1);
        for (const auto &[id, hdr] : settings.m_hdr_states) {
          snapshot.m_hdr_states[id] = hdr;
        }
      }
      return true;
    }

    std::unordered_map<std::string, std::optional<display_device::Resolution>> get_repositionable_display_resolutions(
      const std::set<std::string> &device_ids
    ) override {
      if (on_position_query) {
        on_position_query();
      }
      return IDisplaySettings::get_repositionable_display_resolutions(device_ids);
    }

    bool set_display_origin(const std::string &id, const display_device::Point &origin) override {
      origins[id] = origin;
      ++origin_writes;
      return true;
    }

    bool set_device_refresh_rate(const std::string &id, unsigned int num, unsigned int den) override {
      refresh_rates[id] = {num, den};
      ++refresh_writes;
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
    bool track_virtual_settings = false;
    int mode_writes = 0;
    int primary_writes = 0;
    int unavailable_primary_reads = 0;
    std::function<void()> on_unavailable_primary;
    int configuration_writes = 0;
    std::string last_configured_device;
    bool emulate_settings_cache = false;
    std::optional<display_device::ActiveTopology> settings_cache;
    std::optional<std::string> live_primary;
    std::function<void()> on_virtual_mode_write;
    std::function<void()> before_snapshot;
    std::function<bool()> allow_enumeration;
    std::vector<display_device::DisplayMode> streaming_modes;
    int hdr_writes = 0;
    int apply_snapshot_calls = 0;
    int apply_topology_calls = 0;
    int staged_reset_calls = 0;
    std::function<void()> on_staged_reset;
    std::function<display_device::ActiveTopology()> on_capture_topology;
    std::function<void()> on_position_query;
    std::map<std::string, display_device::Point> origins;
    std::map<std::string, display_device::Rational> refresh_rates;
    int origin_writes = 0;
    int refresh_writes = 0;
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

namespace {
  class PhysicalReturnTest : public testing::Test {
  protected:
    using Prep = display_device::SingleDisplayConfiguration::DevicePreparation;

    void start_session(
      Prep prep = Prep::EnsurePrimary, bool restore_on_disconnect = true, bool announce_owner = true,
      std::chrono::milliseconds wake_after = std::chrono::hours(9)
    ) {
      using namespace display_helper::v2;
      auto baseline = make_snapshot("physical_a");
      baseline.m_topology.push_back({"physical_b"});
      ASSERT_TRUE(harness.storage.save(SnapshotTier::Current, baseline));

      harness.add_active_device("virtual_current");
      if (start_extended) {
        harness.add_active_device("physical_a");
        harness.add_active_device("physical_b");
      }
      harness.virtual_display.current_device_id = "virtual_current";
      harness.display_settings.snapshot = make_snapshot("virtual_current");
      if (start_extended) {
        harness.display_settings.snapshot.m_topology = repaired_topology;
      }
      harness.display_settings.topology = harness.display_settings.snapshot.m_topology;
      harness.display_settings.valid_topology_ids.insert("virtual_current");
      harness.display_settings.enact_restore = true;

      ApplyRequest request;
      request.configuration = display_device::SingleDisplayConfiguration {};
      request.configuration->m_device_id = "virtual_current";
      request.configuration->m_device_prep = prep;
      if (harness.display_settings.track_virtual_settings) {
        auto &mode = harness.display_settings.snapshot.m_modes.at("virtual_current");
        request.configuration->m_resolution = mode.m_resolution;
        if (request_virtual_refresh) {
          request.configuration->m_refresh_rate = mode.m_refresh_rate;
        }
        request.configuration->m_hdr_state = display_device::HdrState::Enabled;
        harness.display_settings.snapshot.m_hdr_states["virtual_current"] = display_device::HdrState::Enabled;
      }
      if (prep != Prep::VerifyOnly) {
        request.topology = harness.display_settings.topology;
      }
      request.restore_on_disconnect = restore_on_disconnect;
      request.virtual_layout = "extended_primary";
      request.deadline = harness.clock.now() + std::chrono::seconds(8);
      if (with_overrides) {
        request.monitor_positions = {{"physical_a", {1920, 0}}, {"physical_b", {2560, 0}}};
        request.refresh_rate_overrides = {{"physical_a", {144, 1}}, {"physical_b", {144, 1}}};
      }
      harness.state_machine.set_connection_epoch_provider([this] { return epoch; });
      harness.state_machine.set_stream_owner_provider([this](auto connection) { return owner.state(connection); });
      if (announce_owner) {
        ping(true);
      }
      harness.state_machine.handle_message(ApplyCommand {request, harness.cancellation.current_generation(), epoch});
      const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
      ASSERT_EQ(applied.status, ApplyStatus::Ok);
      harness.dispatcher.apply_completion(applied);
      harness.drain_messages();
      ASSERT_TRUE(finish_verification());
      ASSERT_EQ(harness.state_machine.state(), State::VirtualDisplayMonitoring);

      harness.clock.advance(wake_after);
      if (start_extended) {
        harness.display_settings.devices.pop_back();
      } else {
        harness.add_active_device("physical_a");
      }
      harness.display_settings.topology = {{"virtual_current"}, {"physical_a"}};
      harness.display_settings.snapshot.m_topology = harness.display_settings.topology;
      if (start_extended) {
        notify_return();
      }
      harness.add_inactive_device("physical_b");
    }

    void ping(bool active) {
      owner.observe_ping(epoch, std::array<std::uint8_t, 1> {static_cast<std::uint8_t>(active)});
      harness.heartbeat.record_ping();
    }

    void queue_reset() {
      harness.state_machine.handle_message(display_helper::v2::ResetCommand {
        harness.cancellation.current_generation(), epoch});
    }

    void notify_return() {
      using namespace display_helper::v2;
      harness.state_machine.handle_message(DisplayEventMessage {
        DisplayEvent::DeviceArrival, harness.cancellation.current_generation(), epoch});
    }

    bool finish_verification() {
      display_helper::v2::VerificationOutcome outcome;
      outcome.success = verify.run(
        harness.dispatcher.verification_request,
        harness.dispatcher.verification_topology,
        harness.dispatcher.verification_target,
        harness.cancellation.token(),
        &outcome.topology,
        &outcome.healthy_returns,
        &outcome.virtual_settings_mismatch);
      harness.dispatcher.verification_completion(outcome);
      harness.drain_messages();
      return outcome.success;
    }

    void deliver_owner_sample(bool active, std::uint64_t sample, std::uint64_t idle = 0) {
      std::vector<std::uint8_t> payload {static_cast<std::uint8_t>(active)};
      for (auto value : {sample, idle}) {
        if (value != 0) {
          for (unsigned i = 0; i < 8; ++i) {
            payload.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
          }
        }
      }
      owner.observe_ping(epoch, payload);
    }

    void admit_both_returns() {
      with_overrides = true;
      ASSERT_NO_FATAL_FAILURE(start_session());
      harness.display_settings.devices[1].m_info.reset();
      harness.display_settings.topology.pop_back();
      harness.display_settings.snapshot.m_topology.pop_back();
      harness.display_settings.origins["physical_a"] = {-2560, 0};
      harness.display_settings.refresh_rates["physical_a"] = {120, 1};
      harness.display_settings.origin_writes = 0;
      harness.display_settings.refresh_writes = 0;
      notify_return();
      ASSERT_FALSE(finish_verification());
      ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
    }

    void make_virtual_settings_drift() {
      auto &mode = harness.display_settings.snapshot.m_modes.at("virtual_current");
      mode.m_resolution = {1280, 720};
      mode.m_refresh_rate = {30, 1};
      harness.display_settings.snapshot.m_hdr_states["virtual_current"] = display_device::HdrState::Disabled;
    }

    void expect_settings_only_return_repair() {
      using namespace display_helper::v2;
      ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
      const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
      EXPECT_TRUE(applied.display_may_have_changed);
      ASSERT_EQ(applied.status, ApplyStatus::Ok);
      const auto &mode = harness.display_settings.snapshot.m_modes.at("virtual_current");
      EXPECT_EQ(mode.m_resolution, (display_device::Resolution {1920, 1080}));
      EXPECT_EQ(mode.m_refresh_rate, (display_device::Rational {60, 1}));
      EXPECT_EQ(harness.display_settings.snapshot.m_hdr_states.at("virtual_current"), display_device::HdrState::Enabled);
      EXPECT_EQ(harness.display_settings.mode_writes, 1);
      EXPECT_EQ(harness.display_settings.hdr_writes, 1);
      EXPECT_EQ(harness.display_settings.apply_topology_calls, 1);
      EXPECT_EQ(harness.display_settings.staged_reset_calls, 0);
      EXPECT_EQ(harness.display_settings.origin_writes, 2);
      EXPECT_EQ(harness.display_settings.refresh_writes, 2);
      EXPECT_EQ(harness.display_settings.topology, repaired_topology);
      harness.dispatcher.apply_completion(applied);
      harness.drain_messages();
      EXPECT_TRUE(finish_verification());
    }

    void repair_with_late_peer() {
      using namespace display_helper::v2;
      start_extended = true;
      ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, true, true, std::chrono::seconds(1)));
      auto &display = harness.display_settings;
      display.devices.erase(display.devices.begin() + 1);
      display.topology = {{"virtual_current"}};
      display.snapshot.m_topology = display.topology;
      notify_return();
      ASSERT_FALSE(finish_verification());

      harness.add_active_device("physical_a");
      display.topology.push_back({"physical_a"});
      const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
      ASSERT_EQ(applied.status, ApplyStatus::Ok);
      ASSERT_EQ(display.topology, repaired_topology);
      harness.dispatcher.apply_completion(applied);
      harness.drain_messages();
    }

    void expect_extended_replacement(int expected_apply_count) {
      using namespace display_helper::v2;
      harness.display_settings.topology = repaired_topology;
      harness.virtual_display.current_device_id = "virtual_replacement";
      notify_return();
      ASSERT_EQ(harness.dispatcher.apply_dispatch_count, expected_apply_count);
      EXPECT_EQ(harness.dispatcher.apply_request.topology,
                (ActiveTopology {{"virtual_replacement"}, {"physical_a"}, {"physical_b"}}));
    }

    void queue_virtual_settings_repair(
      Prep prep = Prep::EnsurePrimary, std::chrono::milliseconds wake_after = std::chrono::hours(9)
    ) {
      harness.display_settings.track_virtual_settings = true;
      ASSERT_NO_FATAL_FAILURE(start_session(prep, true, true, wake_after));
      notify_return();
      ASSERT_FALSE(finish_verification());
      auto &display = harness.display_settings;
      display.devices.back().m_info.emplace();
      display.topology = repaired_topology;
      display.snapshot.m_topology = repaired_topology;
      make_virtual_settings_drift();
    }

    void expect_temporary_mode_repair(const display_device::Rational &expected_refresh) {
      using namespace display_helper::v2;
      auto &display = harness.display_settings;
      const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
      ASSERT_EQ(applied.status, ApplyStatus::Ok);
      const auto &mode = display.snapshot.m_modes.at("virtual_current");
      EXPECT_EQ(mode.m_resolution, (display_device::Resolution {1920, 1080}));
      EXPECT_EQ(mode.m_refresh_rate, expected_refresh);
      EXPECT_EQ(display.snapshot.m_hdr_states.at("virtual_current"), display_device::HdrState::Enabled);
      EXPECT_EQ(display.hdr_writes, 1);
      EXPECT_EQ(display.apply_topology_calls, 1);
      EXPECT_EQ(display.staged_reset_calls, 0);
      harness.dispatcher.apply_completion(applied);
      harness.drain_messages();
      EXPECT_TRUE(finish_verification());
    }

    void expect_confirmation_survives_transient_reads(bool fail_initial) {
      ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, true, true, std::chrono::seconds(1)));
      notify_return();
      auto &display = harness.display_settings;
      display.devices.back().m_info.emplace();
      display.topology = repaired_topology;
      int reads = 0;
      display.allow_enumeration = [&] {
        ++reads;
        return fail_initial ? reads != 1 && reads != 3 : reads != 2;
      };
      EXPECT_TRUE(finish_verification());
      EXPECT_EQ(reads, fail_initial ? 4 : 3);
      display.allow_enumeration = {};
      expect_extended_replacement(2);
    }

    void check_queued_primary_repair(Prep prep, bool drift) {
      using namespace display_helper::v2;
      ASSERT_NO_FATAL_FAILURE(queue_virtual_settings_repair(prep));
      auto &display = harness.display_settings;
      display.live_primary = "physical_a";
      display.snapshot.m_modes["physical_a"] = {{2560, 1440}, {120, 1}};
      if (!drift) {
        display.snapshot.m_modes["virtual_current"] = {{1920, 1080}, {60, 1}};
        display.snapshot.m_hdr_states["virtual_current"] = display_device::HdrState::Enabled;
      }
      const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
      ASSERT_EQ(applied.status, ApplyStatus::Ok);
      const bool ensure_primary = prep == Prep::EnsurePrimary;
      EXPECT_EQ(display.live_primary, ensure_primary ? "virtual_current" : "physical_a");
      EXPECT_EQ(display.primary_writes, ensure_primary ? 1 : 0);
      EXPECT_EQ(display.mode_writes, drift ? 1 : 0);
      EXPECT_EQ(display.apply_topology_calls, 1);
      EXPECT_EQ(display.snapshot.m_modes.at("physical_a").m_resolution, (display_device::Resolution {2560, 1440}));
      EXPECT_EQ(display.snapshot.m_modes.at("physical_a").m_refresh_rate, (display_device::Rational {120, 1}));
      harness.dispatcher.apply_completion(applied);
      harness.drain_messages();
      EXPECT_TRUE(finish_verification());
    }

    void check_optional_peer_replacement(bool remains_active) {
      using namespace display_helper::v2;
      ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, true, true, std::chrono::seconds(1)));
      notify_return();
      auto &display = harness.display_settings;
      display.devices.back().m_info.emplace();
      harness.add_active_device("optional_peer");
      display.topology = repaired_topology;
      display.topology.push_back({"optional_peer"});
      ASSERT_TRUE(finish_verification());
      if (!remains_active) {
        display.devices.back().m_info.reset();
        display.topology.pop_back();
      }
      auto expected = display.topology;
      expected.front().front() = "virtual_replacement";
      harness.virtual_display.current_device_id = "virtual_replacement";
      notify_return();
      ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
      EXPECT_EQ(harness.dispatcher.apply_request.topology, expected);
    }

    void observe_physical_removal() {
      using namespace display_helper::v2;
      harness.display_settings.devices.pop_back();
      harness.state_machine.handle_message(DisplayEventMessage {
        DisplayEvent::DeviceRemoval, harness.cancellation.current_generation(), epoch});
      harness.add_inactive_device("physical_b");
    }

    void begin_self_recovery() {
      ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, true, true, std::chrono::seconds(1)));
      notify_return();
      auto &display = harness.display_settings;
      display.devices.back().m_info.emplace();
      display.topology = repaired_topology;
    }

    void self_recover_with_optional_peer(bool add_peer, bool cloned = false) {
      ASSERT_NO_FATAL_FAILURE(begin_self_recovery());
      auto &display = harness.display_settings;
      if (add_peer) {
        harness.add_active_device("optional_peer");
        if (cloned) {
          display.topology[1].push_back("optional_peer");
        } else {
          display.topology.push_back({"optional_peer"});
        }
      }
      ASSERT_TRUE(finish_verification());
      ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 1);
      ASSERT_EQ(display.staged_reset_calls, 0);
    }

    void mark_peer_inactive() {
      harness.display_settings.devices.back().m_info.reset();
      harness.display_settings.topology.pop_back();
    }

    void replace_virtual_target() {
      auto &display = harness.display_settings;
      display.devices.front().m_device_id = "virtual_replacement";
      display.topology.front().front() = "virtual_replacement";
      harness.virtual_display.current_device_id = "virtual_replacement";
      notify_return();
    }

    void check_overlapping_replacement(bool before_admission) {
      ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, true, true, std::chrono::seconds(1)));
      auto &display = harness.display_settings;
      if (!before_admission) {
        notify_return();
      }
      harness.add_active_device("virtual_replacement");
      display.devices.back().m_friendly_name = "Sunshine Virtual Display";
      display.topology.push_back({"virtual_replacement"});
      display.snapshot.m_topology = display.topology;
      if (before_admission) {
        notify_return();
      }
      display.devices[2].m_info.emplace();
      display.topology = repaired_topology;
      display.topology.push_back({"virtual_replacement"});
      ASSERT_TRUE(finish_verification());

      display.devices.erase(display.devices.begin());
      display.topology.erase(display.topology.begin());
      harness.virtual_display.current_device_id = "virtual_replacement";
      notify_return();
      const display_device::ActiveTopology expected {{"virtual_replacement"}, {"physical_a"}, {"physical_b"}};
      // Preflight validates the request before the worker reconciles live peers.
      ASSERT_EQ(harness.dispatcher.apply_request.topology, expected);
      expect_replacement_stages(expected);
    }

    void check_confirmed_reset(bool disable_b, bool disarm) {
      using namespace display_helper::v2;
      ASSERT_NO_FATAL_FAILURE(begin_self_recovery());
      queue_reset();
      ASSERT_TRUE(finish_verification());
      if (disable_b) {
        mark_peer_inactive();
      }
      auto expected = harness.display_settings.topology;
      expected.front().front() = "virtual_replacement";
      replace_virtual_target();
      if (disarm) {
        harness.state_machine.handle_message(DisarmCommand {harness.cancellation.current_generation(), epoch});
      }
      ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 1);
      harness.dispatcher.reset_completion(true);
      harness.drain_messages();
      if (disarm) {
        EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
        EXPECT_EQ(harness.state_machine.state(), State::Waiting);
        return;
      }
      expect_replacement_stages(expected);
    }

    void check_unconfirmed_replacement(bool reset, bool disable_b, bool after_write = false) {
      using namespace display_helper::v2;
      ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, true, true, std::chrono::seconds(1)));
      notify_return();
      auto &display = harness.display_settings;
      if (after_write) {
        ASSERT_FALSE(finish_verification());
        const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
        ASSERT_EQ(applied.status, ApplyStatus::Ok);
        ASSERT_EQ(display.topology, repaired_topology);
        harness.dispatcher.apply_completion(applied);
        harness.drain_messages();
      } else {
        display.devices.back().m_info.emplace();
        display.topology = repaired_topology;
      }
      int reads = 0;
      display.allow_enumeration = [&] { return ++reads == 1 && !after_write; };
      if (reset) {
        queue_reset();
      }
      ASSERT_FALSE(finish_verification());
      EXPECT_EQ(reads, after_write ? 2 : 3);
      display.allow_enumeration = {};
      if (disable_b) {
        mark_peer_inactive();
      }
      auto expected = display.topology;
      expected.front().front() = "virtual_replacement";
      replace_virtual_target();
      if (reset) {
        harness.dispatcher.reset_completion(true);
        harness.drain_messages();
      }
      EXPECT_EQ(harness.dispatcher.apply_request.topology, expected);
      EXPECT_TRUE(harness.dispatcher.apply_request.refresh_settings_baseline);
      expect_replacement_stages(expected, after_write ? 3 : 2);
    }

    enum class PauseAt { BeforeVerification, BeforeWorker, Never };

    void check_replacement_fallback(PauseAt pause_at, bool resume = false) {
      using namespace display_helper::v2;
      auto &display = harness.display_settings;
      display.track_virtual_settings = true;
      ASSERT_NO_FATAL_FAILURE(fail_replacement_read());
      notify_return();
      ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 3);
      const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
      ASSERT_EQ(applied.status, ApplyStatus::Ok);
      harness.dispatcher.apply_completion(applied);
      harness.drain_messages();
      ASSERT_EQ(display.configuration_writes, 2);
      auto &mode = display.snapshot.m_modes["virtual_replacement"];
      mode = {{1280, 720}, {60, 1}};
      display.snapshot.m_hdr_states["virtual_replacement"] = display_device::HdrState::Enabled;
      const auto pause = [&] {
        ping(false);
        if (resume) {
          ping(true);
        }
      };
      if (pause_at == PauseAt::BeforeVerification) {
        pause();
      }
      EXPECT_FALSE(finish_verification());
      if (pause_at != PauseAt::BeforeVerification) {
        ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 4);
      }
      if (pause_at == PauseAt::BeforeWorker) {
        pause();
      }
      const bool live = pause_at == PauseAt::Never;
      if (harness.dispatcher.apply_dispatch_count == 4) {
        ASSERT_TRUE(harness.dispatcher.apply_request.settings_only_repair);
        const auto result = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
        EXPECT_EQ(result.display_may_have_changed, live);
        harness.dispatcher.apply_completion(result);
        harness.drain_messages();
      }
      EXPECT_EQ(display.configuration_writes, live ? 3 : 2);
      EXPECT_EQ(mode.m_resolution, (live ? display_device::Resolution {1920, 1080} : display_device::Resolution {1280, 720}));
      if (live) {
        EXPECT_TRUE(finish_verification());
      }
      EXPECT_EQ(harness.state_machine.state(), State::VirtualDisplayMonitoring);
      EXPECT_EQ(harness.apply_result_count, 1);
    }

    struct ReplacementSequence {
      bool removal = false;
      bool reset = false;
      bool resume = false;
    };

    void check_replacement_retry(ReplacementSequence sequence) {
      const auto [removal, reset, resume] = sequence;
      ASSERT_NO_FATAL_FAILURE(fail_replacement_read(removal, resume));
      if (reset) {
        queue_reset();
      }
      notify_return();
      if (reset) {
        ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
        harness.dispatcher.reset_completion(true);
        harness.drain_messages();
      }
      expect_replacement_stages({{"virtual_replacement"}, {"physical_a"}, {"physical_b"}}, 3);
      EXPECT_TRUE(harness.display_settings.devices.front().m_info);
      notify_return();
      EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 3);
      EXPECT_EQ(harness.display_settings.configuration_writes, 2);
    }

    std::chrono::steady_clock::time_point first_return_deadline;

    enum class FirstReadback { Confirmed, PrimaryUnknown, ConfirmationUnavailable };

    void wake_first_panel(
      bool during_admission, std::chrono::milliseconds wake_after = std::chrono::hours(9),
      FirstReadback readback = FirstReadback::Confirmed
    ) {
      ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, true, true, wake_after));
      auto &display = harness.display_settings;
      display.devices.pop_back();
      mark_peer_inactive();
      display.snapshot.m_topology = display.topology;
      notify_return();
      ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 2);
      first_return_deadline = harness.dispatcher.verification_request.deadline;
      display.devices.back().m_info.emplace();
      display.topology.push_back({"physical_a"});
      display.snapshot.m_topology = display.topology;
      if (during_admission) {
        harness.add_inactive_device("physical_b");
        notify_return();
      }
      int reads = 0;
      if (readback == FirstReadback::PrimaryUnknown) {
        display.unavailable_primary_reads = 4;
      } else if (readback == FirstReadback::ConfirmationUnavailable) {
        display.allow_enumeration = [&] { return ++reads == 1; };
      }
      EXPECT_EQ(finish_verification(), readback == FirstReadback::Confirmed);
      display.allow_enumeration = {};
      display.unavailable_primary_reads = 0;
      EXPECT_EQ(display.configuration_writes, 1);
    }

    void check_staggered_wake(
      bool during_admission, bool disable_a, std::chrono::milliseconds wake_after,
      FirstReadback readback = FirstReadback::Confirmed
    ) {
      using namespace display_helper::v2;
      ASSERT_NO_FATAL_FAILURE(wake_first_panel(during_admission, wake_after, readback));
      auto &display = harness.display_settings;
      if (!during_admission) {
        if (disable_a) {
          mark_peer_inactive();
          display.snapshot.m_topology = display.topology;
        }
        harness.clock.advance(std::chrono::seconds(2));
        harness.add_inactive_device("physical_b");
        notify_return();
      }
      harness.state_machine.handle_tick();
      ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 3);
      EXPECT_EQ(harness.dispatcher.verification_request.deadline, first_return_deadline);
      ASSERT_FALSE(finish_verification());
      ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
      const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
      ASSERT_EQ(applied.status, ApplyStatus::Ok);
      EXPECT_EQ(display.devices[1].m_info.has_value(), !disable_a);
      EXPECT_TRUE(display.devices.back().m_info);
      harness.dispatcher.apply_completion(applied);
      harness.drain_messages();
      ASSERT_TRUE(finish_verification());
      mark_peer_inactive();
      display.snapshot.m_topology = display.topology;
      notify_return();
      EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 4);
      EXPECT_EQ(display.configuration_writes, 2);
      EXPECT_EQ(harness.apply_result_count, 1);
    }

    void announce_inactive_replacement(bool removal = false) {
      using namespace display_helper::v2;
      auto &display = harness.display_settings;
      display.devices.front().m_info.reset();
      display.topology.erase(display.topology.begin());
      if (removal) {
        harness.virtual_display.current_device_id.clear();
        harness.state_machine.handle_message(DisplayEventMessage {
          DisplayEvent::DeviceRemoval, harness.cancellation.current_generation(), epoch});
      }
      display.devices.front().m_device_id = "virtual_replacement";
      harness.virtual_display.current_device_id = "virtual_replacement";
      notify_return();
    }

    void replacement_before_owner_ping() {
      ASSERT_NO_FATAL_FAILURE(self_recover_with_optional_peer(false));
      ping(false);
      announce_inactive_replacement();
      const auto queries = harness.virtual_display.device_id_calls;
      for (int i = 0; i < 8; ++i) {
        harness.state_machine.handle_tick();
      }
      EXPECT_EQ(harness.virtual_display.device_id_calls, queries);
      ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 1);
    }

    void resume_and_tick() {
      ping(true);
      for (int i = 0; i < 8; ++i) {
        harness.state_machine.handle_tick();
      }
    }

    enum class EarlyArrival { None, SameDevice, Unavailable };

    void fail_replacement_read(bool removal = false, bool resume = false, EarlyArrival arrival = EarlyArrival::None) {
      using namespace display_helper::v2;
      ASSERT_NO_FATAL_FAILURE(self_recover_with_optional_peer(false));
      if (resume) {
        ping(false);
        ping(true);
      }
      announce_inactive_replacement(removal);
      ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
      auto &display = harness.display_settings;
      display.path_mapping_incomplete = true;
      const auto failed = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
      ASSERT_EQ(failed.status, ApplyStatus::Retryable);
      ASSERT_FALSE(failed.display_may_have_changed);
      if (arrival != EarlyArrival::None) {
        if (arrival == EarlyArrival::Unavailable) {
          harness.virtual_display.current_device_id.clear();
        }
        notify_return();
        EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 2);
      }
      harness.dispatcher.apply_completion(failed);
      harness.drain_messages();
      display.path_mapping_incomplete = false;
      harness.clock.advance(std::chrono::milliseconds(600));
    }

    void fail_live_read(std::chrono::milliseconds wake_after = std::chrono::hours(9)) {
      using namespace display_helper::v2;
      ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, true, true, wake_after));
      notify_return();
      ASSERT_FALSE(finish_verification());
      const auto deadline = harness.dispatcher.apply_request.deadline;
      harness.display_settings.path_mapping_incomplete = true;
      const auto failed = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
      ASSERT_EQ(failed.status, ApplyStatus::Retryable);
      ASSERT_FALSE(failed.display_may_have_changed);
      harness.dispatcher.apply_completion(failed);
      harness.drain_messages();
      ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 3);
      EXPECT_EQ(harness.dispatcher.verification_request.deadline, deadline);
      EXPECT_GE(harness.dispatcher.verification_delay, std::chrono::milliseconds(400));
    }

    void check_primary_read_failure(bool after_mode, int unavailable_reads) {
      using namespace display_helper::v2;
      ASSERT_NO_FATAL_FAILURE(queue_virtual_settings_repair(Prep::EnsurePrimary, std::chrono::seconds(1)));
      auto &display = harness.display_settings;
      display.live_primary = "physical_a";
      if (after_mode) {
        display.on_virtual_mode_write = [&] { display.unavailable_primary_reads = unavailable_reads; };
      } else {
        display.unavailable_primary_reads = unavailable_reads;
      }

      const auto result = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
      const bool recovered = unavailable_reads == 1;
      EXPECT_EQ(result.status, recovered ? ApplyStatus::Ok : (after_mode ? ApplyStatus::Fatal : ApplyStatus::Retryable));
      EXPECT_EQ(display.unavailable_primary_reads, 0);
      EXPECT_EQ(display.mode_writes, after_mode || recovered ? 1 : 0);
      EXPECT_EQ(display.primary_writes, recovered ? 1 : 0);
      EXPECT_EQ(display.live_primary, recovered ? "virtual_current" : "physical_a");
      EXPECT_EQ(display.hdr_writes, recovered ? 1 : 0);
      EXPECT_EQ(display.apply_topology_calls, 1);
      harness.dispatcher.apply_completion(result);
      harness.drain_messages();
      if (result.status == ApplyStatus::Ok) {
        ASSERT_TRUE(finish_verification());
      }
      expect_extended_replacement(3);
      EXPECT_TRUE(harness.dispatcher.apply_request.refresh_settings_baseline);
    }

    void expect_replacement_stages(const display_device::ActiveTopology &expected, int dispatches = 2) {
      using namespace display_helper::v2;
      ASSERT_EQ(harness.dispatcher.apply_dispatch_count, dispatches);
      const auto result = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
      ASSERT_EQ(result.status, ApplyStatus::Ok);
      EXPECT_EQ(harness.display_settings.topology, expected);
      EXPECT_EQ(harness.display_settings.last_configured_device, "virtual_replacement");
      harness.dispatcher.apply_completion(result);
      harness.drain_messages();
      ASSERT_TRUE(finish_verification());
      EXPECT_EQ(harness.state_machine.state(), State::VirtualDisplayMonitoring);
    }

    void check_unplugged_replacement(bool transient) {
      ASSERT_NO_FATAL_FAILURE(self_recover_with_optional_peer(false));
      auto &display = harness.display_settings;
      display.devices.pop_back();
      display.topology.pop_back();
      replace_virtual_target();
      int reads = 0;
      display.allow_enumeration = [&] { return ++reads > (transient ? 1 : 0); };
      expect_replacement_stages({{"virtual_replacement"}, {"physical_a"}});
      EXPECT_EQ(reads, transient ? 3 : 2);
    }

    void check_worker_retry(bool active_peer) {
      ASSERT_NO_FATAL_FAILURE(self_recover_with_optional_peer(true));
      if (!active_peer) {
        mark_peer_inactive();
      }
      replace_virtual_target();
      int reads = 0;
      auto &display = harness.display_settings;
      display.allow_enumeration = [&] { return ++reads != 1; };
      const auto expected = display.topology;
      expect_replacement_stages(expected);
      EXPECT_EQ(reads, 2);
    }

    void expect_replay_after_primary_read(bool unavailable, bool success) {
      using namespace display_helper::v2;
      ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, true, true, std::chrono::seconds(1)));
      notify_return();
      ASSERT_FALSE(finish_verification());
      const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
      ASSERT_EQ(applied.status, ApplyStatus::Ok);
      harness.dispatcher.apply_completion(applied);
      harness.drain_messages();

      auto &display = harness.display_settings;
      if (unavailable) {
        display.unavailable_primary_reads = success ? 1 : 4;
      } else {
        display.live_primary = "physical_a";
      }
      EXPECT_EQ(finish_verification(), success);
      expect_extended_replacement(3);
      EXPECT_TRUE(harness.dispatcher.apply_request.refresh_settings_baseline);
    }

    StateMachineHarness harness;
    display_helper::v2::ApplyOperation apply {harness.display_settings, harness.clock};
    display_helper::v2::VerificationOperation verify {harness.display_settings, harness.clock};
    display_helper::v2::StreamOwner owner;
    std::uint64_t epoch = 7;
    bool with_overrides = false;
    bool start_extended = false;
    bool request_virtual_refresh = true;

    void start_with_overrides() {
      with_overrides = true;
      ASSERT_NO_FATAL_FAILURE(start_session());
      EXPECT_EQ(harness.display_settings.origin_writes, 2);
      EXPECT_EQ(harness.display_settings.refresh_writes, 2);
      harness.display_settings.origin_writes = 0;
      harness.display_settings.refresh_writes = 0;

      notify_return();
      ASSERT_FALSE(finish_verification());
      ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
    }

    void expect_no_writes_after_position_query(std::function<void()> invalidate) {
      using namespace display_helper::v2;
      harness.display_settings.on_position_query = std::move(invalidate);
      const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
      EXPECT_EQ(applied.status, ApplyStatus::Fatal);
      EXPECT_TRUE(applied.display_may_have_changed);
      EXPECT_EQ(harness.display_settings.topology, repaired_topology);
      EXPECT_EQ(harness.display_settings.origin_writes, 0);
      EXPECT_EQ(harness.display_settings.refresh_writes, 0);
    }

    const display_device::ActiveTopology repaired_topology {{"virtual_current"}, {"physical_a"}, {"physical_b"}};
  };
}  // namespace

namespace {
  class WakeObservationTest : public PhysicalReturnTest {
  protected:
    // Drive the real workers until the helper is waiting for another event.
    void settle() {
      using namespace display_helper::v2;
      for (int i = 0; i < 8; ++i) {
        if (harness.state_machine.state() == State::InProgress) {
          const auto result = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
          harness.dispatcher.apply_completion(result);
          harness.drain_messages();
        } else if (harness.state_machine.state() == State::Verification) {
          (void) finish_verification();
        } else {
          return;
        }
      }
      FAIL() << "Display work did not settle";
    }

    void finish_reset() {
      harness.dispatcher.reset_completion(true);
      harness.drain_messages();
    }

    void expect_replaced() {
      settle();
      EXPECT_EQ(harness.display_settings.last_configured_device, "virtual_replacement");
      EXPECT_EQ(harness.display_settings.configuration_writes, 2);
      EXPECT_EQ(harness.display_settings.topology,
                (display_device::ActiveTopology {{"virtual_replacement"}, {"physical_a"}, {"physical_b"}}));
      EXPECT_EQ(harness.apply_result_count, 1);
      EXPECT_EQ(harness.verification_result_count, 1);
    }

    void incomplete_first_pair(bool omit_a, bool disable_a = false) {
      ASSERT_NO_FATAL_FAILURE(begin_self_recovery());
      auto &display = harness.display_settings;
      if (!omit_a) {
        harness.add_active_device("physical_c");
      }
      display.on_capture_topology = [&] {
        return omit_a ? display_device::ActiveTopology {{"virtual_current"}, {"physical_b"}} : repaired_topology;
      };
      (void) finish_verification();
      display.on_capture_topology = {};
      settle();
      if (!omit_a) {
        display.devices.pop_back();
      }
      if (disable_a) {
        display.devices[1].m_info.reset();
        display.topology.erase(display.topology.begin() + 1);
      }
      auto expected = display.topology;
      expected.front().front() = "virtual_replacement";
      replace_virtual_target();
      settle();
      EXPECT_EQ(display.last_configured_device, "virtual_replacement");
      EXPECT_EQ(display.topology, expected);
    }

    void paused_overlap(bool sequenced, bool exhaust_discovery, bool wake_b = true) {
      ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, false, true, std::chrono::seconds(1)));
      if (exhaust_discovery) {
        observe_physical_removal();
        observe_physical_removal();
      }
      if (sequenced) {
        deliver_owner_sample(false, 2);
      } else {
        ping(false);
      }
      auto &display = harness.display_settings;
      harness.add_active_device("virtual_replacement");
      display.devices.back().m_friendly_name = "Sunshine Virtual Display";
      display.devices.back().m_info->m_primary = true;
      display.topology.push_back({"virtual_replacement"});
      display.snapshot.m_topology = display.topology;
      harness.virtual_display.current_device_id = "virtual_replacement";
      notify_return();
      if (wake_b) {
        display.devices[2].m_info.emplace();
        display.topology.push_back({"physical_b"});
        display.snapshot.m_topology = display.topology;
      }
      harness.state_machine.handle_tick();
      settle();
      EXPECT_EQ(display.configuration_writes, 1);
      EXPECT_EQ(display.apply_topology_calls, 1);
    }

    void first_wake(bool reset, std::chrono::milliseconds age) {
      ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, true, true, age));
      auto &display = harness.display_settings;
      if (reset) {
        queue_reset();
      } else {
        display.path_mapping_incomplete = true;
      }
      const auto limit = harness.clock.now() + std::chrono::seconds(15);
      notify_return();
      EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 1);
      harness.clock.advance(std::chrono::milliseconds(600));
      display.path_mapping_incomplete = false;
      if (reset) {
        finish_reset();
      }
      harness.state_machine.handle_tick();
      settle();
      EXPECT_EQ(display.topology, repaired_topology);
      EXPECT_EQ(display.configuration_writes, 2);
      EXPECT_EQ(harness.dispatcher.verification_request.deadline, limit);
      notify_return();
      settle();
      EXPECT_EQ(display.configuration_writes, 2);
    }

    void healthy_behind_reset(bool tick) {
      ASSERT_NO_FATAL_FAILURE(start_session());
      queue_reset();
      auto &display = harness.display_settings;
      display.devices.back().m_info.emplace();
      display.topology = repaired_topology;
      display.snapshot.m_topology = display.topology;
      notify_return();
      finish_reset();
      if (tick) {
        harness.state_machine.handle_tick();
      }
      mark_peer_inactive();
      display.snapshot.m_topology = display.topology;
      notify_return();
      settle();
      EXPECT_FALSE(display.devices.back().m_info);
      EXPECT_EQ(display.configuration_writes, 1);
      EXPECT_EQ(display.apply_topology_calls, 1);
    }

    void early_arrival(bool after_read, bool pause) {
      ASSERT_NO_FATAL_FAILURE(self_recover_with_optional_peer(false));
      announce_inactive_replacement();
      auto &display = harness.display_settings;
      display.path_mapping_incomplete = true;
      if (!after_read) {
        notify_return();
      }
      const auto failed = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
      if (after_read) {
        notify_return();
      }
      harness.dispatcher.apply_completion(failed);
      harness.drain_messages();
      settle();
      harness.clock.advance(std::chrono::milliseconds(500));
      harness.state_machine.handle_tick();
      settle();
      if (pause) {
        ping(false);
        ping(true);
      } else {
        EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 2);
      }
      display.path_mapping_incomplete = false;
      harness.clock.advance(std::chrono::milliseconds(100));
      notify_return();
      if (pause) {
        settle();
        EXPECT_EQ(display.configuration_writes, 1);
      } else {
        expect_replaced();
      }
    }

    void replacement_during_reset(bool sequenced = false, bool restore = true) {
      ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, restore, true, std::chrono::seconds(1)));
      notify_return();
      harness.display_settings.devices.back().m_info.emplace();
      harness.display_settings.topology = repaired_topology;
      queue_reset();
      ASSERT_TRUE(finish_verification());
      if (sequenced) {
        deliver_owner_sample(false, 2);
      } else {
        ping(false);
      }
      announce_inactive_replacement();
      harness.state_machine.handle_tick();
      EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
    }
  };
}  // namespace

TEST_F(WakeObservationTest, InitialPairOmitsA) {
  incomplete_first_pair(true);
}

TEST_F(WakeObservationTest, FirstPairMissingActiveC) {
  incomplete_first_pair(false);
}

TEST_F(WakeObservationTest, OmittedAStaysDisabled) {
  incomplete_first_pair(true, true);
}

TEST_F(WakeObservationTest, PausedCoincidentReplacement) {
  paused_overlap(false, false);
}

TEST_F(WakeObservationTest, PausedAfterTwoDiscoveries) {
  paused_overlap(false, true);
}

TEST_F(WakeObservationTest, PausedCoincidentSequenced) {
  paused_overlap(true, false);
}

TEST_F(WakeObservationTest, CoincidentResumePeers) {
  ASSERT_NO_FATAL_FAILURE(paused_overlap(true, true));
  deliver_owner_sample(true, 3, 2);
  harness.state_machine.handle_tick();
  expect_replaced();
}

TEST_F(WakeObservationTest, SingleWakeIncompleteAtEvent) {
  first_wake(false, std::chrono::hours(9));
}

TEST_F(WakeObservationTest, FirstWakeDuringReset) {
  first_wake(true, std::chrono::hours(9));
}

TEST_F(WakeObservationTest, StartupWakeIncomplete) {
  first_wake(false, std::chrono::seconds(1));
}

TEST_F(WakeObservationTest, StartupWakeBehindReset) {
  first_wake(true, std::chrono::seconds(1));
}

TEST_F(WakeObservationTest, UserDisableAfterResetStaysOff) {
  healthy_behind_reset(true);
}

TEST_F(WakeObservationTest, ResetHealthyThenManualDisable) {
  healthy_behind_reset(false);
}

TEST_F(WakeObservationTest, EarlyAndFinalArrival) {
  early_arrival(false, false);
}

TEST_F(WakeObservationTest, EarlyAfterReadThenFinal) {
  early_arrival(true, false);
}

TEST_F(WakeObservationTest, IdleBeforeFinalArrival) {
  early_arrival(true, true);
}

TEST_F(WakeObservationTest, DuringResetBeforePing) {
  ASSERT_NO_FATAL_FAILURE(replacement_during_reset());
  finish_reset();
  resume_and_tick();
  expect_replaced();
}

TEST_F(WakeObservationTest, DuringResetBeforePingSequenced) {
  ASSERT_NO_FATAL_FAILURE(replacement_during_reset(true));
  finish_reset();
  deliver_owner_sample(true, 3, 2);
  harness.state_machine.handle_tick();
  expect_replaced();
}

TEST_F(WakeObservationTest, DuringResetRetained) {
  ASSERT_NO_FATAL_FAILURE(replacement_during_reset(false, false));
  finish_reset();
  resume_and_tick();
  expect_replaced();
}

TEST_F(WakeObservationTest, DuringResetStayIdle) {
  ASSERT_NO_FATAL_FAILURE(replacement_during_reset());
  finish_reset();
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
}

TEST_F(WakeObservationTest, DuringResetDisarm) {
  ASSERT_NO_FATAL_FAILURE(replacement_during_reset());
  harness.state_machine.handle_message(display_helper::v2::DisarmCommand {harness.cancellation.current_generation(), epoch});
  finish_reset();
  resume_and_tick();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
}

TEST_F(WakeObservationTest, DuringResetExpire) {
  ASSERT_NO_FATAL_FAILURE(replacement_during_reset());
  harness.clock.advance(std::chrono::seconds(8));
  finish_reset();
  resume_and_tick();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
}

TEST_F(WakeObservationTest, DuringResetSecondPause) {
  ASSERT_NO_FATAL_FAILURE(replacement_during_reset());
  ping(true);
  ping(false);
  finish_reset();
  resume_and_tick();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
}

TEST_F(WakeObservationTest, FirstWakeResetDisarmed) {
  ASSERT_NO_FATAL_FAILURE(start_session());
  queue_reset();
  notify_return();
  harness.state_machine.handle_message(display_helper::v2::DisarmCommand {harness.cancellation.current_generation(), epoch});
  finish_reset();
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 1);
}

TEST_F(WakeObservationTest, FirstWakeResetOwnerRetired) {
  ASSERT_NO_FATAL_FAILURE(start_session());
  queue_reset();
  notify_return();
  ping(false);
  ping(true);
  finish_reset();
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 1);
}

TEST_F(WakeObservationTest, FirstWakeRetiredConnection) {
  ASSERT_NO_FATAL_FAILURE(start_session());
  harness.display_settings.path_mapping_incomplete = true;
  notify_return();
  ++epoch;
  harness.display_settings.path_mapping_incomplete = false;
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 1);
}

TEST_F(WakeObservationTest, FirstWakeUnavailableUntilExpiry) {
  ASSERT_NO_FATAL_FAILURE(start_session());
  harness.display_settings.path_mapping_incomplete = true;
  notify_return();
  for (int i = 0; i < 30; ++i) {
    harness.state_machine.handle_tick();
    harness.clock.advance(std::chrono::milliseconds(500));
  }
  harness.display_settings.path_mapping_incomplete = false;
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 1);
}

TEST_F(WakeObservationTest, CoincidentInactivePeerRecheckedAfterReplacement) {
  ASSERT_NO_FATAL_FAILURE(paused_overlap(false, false, false));
  const auto limit = harness.clock.now() + std::chrono::seconds(15);
  harness.clock.advance(std::chrono::seconds(1));
  ping(true);
  harness.state_machine.handle_tick();
  settle();
  auto &display = harness.display_settings;
  ASSERT_EQ(display.last_configured_device, "virtual_replacement");
  ASSERT_EQ(display.configuration_writes, 2);
  // The old virtual output is gone. Only the replacement and A are live.
  display.devices.erase(display.devices.begin());
  display.snapshot.m_topology = display.topology;
  harness.state_machine.handle_tick();
  settle();
  EXPECT_EQ(display.topology, (display_device::ActiveTopology {{"virtual_replacement"}, {"physical_a"}, {"physical_b"}}));
  EXPECT_EQ(display.configuration_writes, 3);
  EXPECT_EQ(harness.dispatcher.verification_request.deadline, limit);
}

TEST_F(WakeObservationTest, DuringResetResumeBeforeDrain) {
  ASSERT_NO_FATAL_FAILURE(replacement_during_reset());
  resume_and_tick();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  finish_reset();
  harness.state_machine.handle_tick();
  expect_replaced();
}

TEST_F(WakeObservationTest, FirstWakeResetWhileIdle) {
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, false));
  ping(false);
  queue_reset();
  notify_return();
  finish_reset();
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 1);
  resume_and_tick();
  settle();
  EXPECT_EQ(harness.display_settings.topology, repaired_topology);
  EXPECT_EQ(harness.display_settings.configuration_writes, 2);
}

TEST_F(WakeObservationTest, PausedIncompleteWakeRetiresHealthyPeer) {
  ASSERT_NO_FATAL_FAILURE(start_session());
  ping(false);
  auto &display = harness.display_settings;
  display.path_mapping_incomplete = true;
  notify_return();
  display.path_mapping_incomplete = false;
  display.devices.back().m_info.emplace();
  display.topology = repaired_topology;
  display.snapshot.m_topology = display.topology;
  harness.clock.advance(std::chrono::milliseconds(500));
  harness.state_machine.handle_tick();
  mark_peer_inactive();
  display.snapshot.m_topology = display.topology;
  resume_and_tick();
  notify_return();
  settle();
  EXPECT_FALSE(display.devices.back().m_info);
  EXPECT_EQ(display.configuration_writes, 1);
}

TEST_F(WakeObservationTest, ResumeArrivalBeforeTick) {
  ASSERT_NO_FATAL_FAILURE(paused_overlap(false, false));
  ping(true);
  notify_return();
  harness.state_machine.handle_tick();
  expect_replaced();
}

TEST_F(WakeObservationTest, OneHour) {
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, true, true, std::chrono::hours(1)));
  notify_return();
  settle();
  EXPECT_EQ(harness.display_settings.topology, repaired_topology);
  EXPECT_EQ(harness.display_settings.configuration_writes, 2);
}

TEST_F(PhysicalReturnTest, RepairsInactiveMonitorAfterStartupDeadline) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, false));
  notify_return();
  ASSERT_EQ(harness.state_machine.state(), State::Verification);
  ASSERT_EQ(harness.dispatcher.verification_topology, repaired_topology);
  const auto deadline = harness.dispatcher.verification_request.deadline;
  EXPECT_EQ(deadline, harness.clock.now() + std::chrono::seconds(15));
  harness.clock.advance(std::chrono::seconds(1));
  EXPECT_FALSE(finish_verification());
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  EXPECT_EQ(harness.dispatcher.apply_request.deadline, deadline);
  EXPECT_TRUE(harness.dispatcher.apply_request.refresh_settings_baseline);
  ASSERT_TRUE(harness.dispatcher.apply_request.configuration);
  EXPECT_EQ(harness.dispatcher.apply_request.configuration->m_device_id, "virtual_current");
  EXPECT_EQ(harness.dispatcher.apply_request.configuration->m_device_prep,
            display_device::SingleDisplayConfiguration::DevicePreparation::EnsurePrimary);

  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  ASSERT_EQ(applied.status, ApplyStatus::Ok);
  EXPECT_EQ(harness.display_settings.topology, repaired_topology);
  EXPECT_TRUE(harness.display_settings.devices.back().m_info);
  harness.clock.advance(std::chrono::seconds(1));
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 3);
  EXPECT_EQ(harness.dispatcher.verification_request.deadline, deadline);
  EXPECT_TRUE(finish_verification());
  EXPECT_EQ(harness.state_machine.state(), State::VirtualDisplayMonitoring);

  notify_return();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 3);
  EXPECT_EQ(harness.apply_result_count, 1);
  EXPECT_EQ(harness.verification_result_count, 1);
}

TEST_F(PhysicalReturnTest, SkipsRepairWhenWindowsAlreadyActivatedMonitor) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session());
  notify_return();
  harness.display_settings.topology = repaired_topology;
  harness.display_settings.devices.back().m_info = display_device::EnumeratedDevice::Info {};
  EXPECT_TRUE(finish_verification());
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  EXPECT_EQ(harness.state_machine.state(), State::VirtualDisplayMonitoring);
}

TEST_F(PhysicalReturnTest, RetiredConnectionCannotStartRepair) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session());
  notify_return();
  ++epoch;
  EXPECT_FALSE(finish_verification());
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  EXPECT_EQ(harness.state_machine.state(), State::VirtualDisplayMonitoring);
  EXPECT_TRUE(harness.state_machine.recovery_armed());
}

TEST_F(PhysicalReturnTest, BothWakeBeforeReadback) {
  ASSERT_NO_FATAL_FAILURE(start_session());
  harness.display_settings.devices.erase(harness.display_settings.devices.end() - 2);
  harness.display_settings.topology = {{"virtual_current"}};
  harness.display_settings.snapshot.m_topology = harness.display_settings.topology;
  notify_return();
  harness.add_active_device("physical_a");
  harness.display_settings.devices[1].m_info = display_device::EnumeratedDevice::Info {};
  harness.display_settings.topology = repaired_topology;
  EXPECT_TRUE(finish_verification());
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  EXPECT_EQ(harness.display_settings.staged_reset_calls, 0);
}

TEST_F(PhysicalReturnTest, LateClonePeerSurvivesRepair) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsureActive));
  notify_return();
  ASSERT_FALSE(finish_verification());
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  harness.display_settings.on_staged_reset = [&] {
    harness.add_active_device("late_peer");
    harness.display_settings.topology[1].push_back("late_peer");
  };
  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  ASSERT_EQ(applied.status, ApplyStatus::Ok);
  EXPECT_EQ(harness.display_settings.topology, (ActiveTopology {{"virtual_current"}, {"physical_a", "late_peer"}, {"physical_b"}}));
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  EXPECT_TRUE(finish_verification());
}

TEST_F(PhysicalReturnTest, VerifyOnlyDoesNotAdmitRepair) {
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::VerifyOnly));
  notify_return();
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 1);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  EXPECT_FALSE(harness.display_settings.devices.back().m_info);
}

TEST_F(PhysicalReturnTest, RetainedDisplayDoesNotAuthorizeRepair) {
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, false));
  for (int i = 0; i < 3; ++i) {
    ping(false);
  }
  owner.observe_ping(epoch, {});
  notify_return();
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 1);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  EXPECT_TRUE(harness.state_machine.recovery_armed());
  EXPECT_FALSE(harness.display_settings.devices.back().m_info);
}

TEST_F(PhysicalReturnTest, RetiringEpochCancelsDispatchedRepairBeforeMutation) {
  ASSERT_NO_FATAL_FAILURE(start_session());
  notify_return();
  ASSERT_FALSE(finish_verification());
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  const auto active = harness.display_settings.topology;
  ++epoch;
  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  EXPECT_FALSE(applied.display_may_have_changed);
  EXPECT_EQ(harness.display_settings.staged_reset_calls, 0);
  EXPECT_EQ(harness.display_settings.topology, active);
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  EXPECT_TRUE(harness.state_machine.recovery_armed());
}

TEST_F(PhysicalReturnTest, ResetDrainsDisarmBeforeRepair) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session());
  notify_return();
  queue_reset();
  harness.state_machine.handle_message(DisarmCommand {harness.cancellation.current_generation(), epoch});
  EXPECT_FALSE(finish_verification());
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  harness.dispatcher.reset_completion(true);
  harness.drain_messages();
  EXPECT_EQ(harness.state_machine.state(), State::Waiting);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  EXPECT_FALSE(harness.display_settings.devices.back().m_info);
}

TEST_F(PhysicalReturnTest, ResetAloneResumesRepairWithinOriginalBudget) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session());
  notify_return();
  const auto deadline = harness.dispatcher.verification_request.deadline;
  queue_reset();
  EXPECT_FALSE(finish_verification());
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  harness.clock.advance(std::chrono::seconds(1));
  harness.dispatcher.reset_completion(true);
  harness.drain_messages();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  EXPECT_EQ(harness.dispatcher.apply_request.deadline, deadline);
  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  ASSERT_EQ(applied.status, ApplyStatus::Ok);
  EXPECT_EQ(harness.display_settings.topology, repaired_topology);
}

TEST_F(PhysicalReturnTest, ResetCannotRenewExpiredRepairBudget) {
  ASSERT_NO_FATAL_FAILURE(start_session());
  notify_return();
  queue_reset();
  EXPECT_FALSE(finish_verification());
  harness.clock.advance(std::chrono::seconds(15));
  harness.dispatcher.reset_completion(true);
  harness.drain_messages();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::VirtualDisplayMonitoring);
}

TEST_F(PhysicalReturnTest, RereadsPartialTopologyBeforeStaging) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session());
  notify_return();
  ASSERT_FALSE(finish_verification());
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);

  int reads_after_reset = 0;
  harness.display_settings.on_staged_reset = [&] {
    harness.display_settings.on_capture_topology = [&]() -> ActiveTopology {
      if (++reads_after_reset == 1) {
        return {{"virtual_current"}};
      }
      return harness.display_settings.topology;
    };
  };
  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  EXPECT_EQ(applied.status, ApplyStatus::Ok);
  EXPECT_EQ(reads_after_reset, 2);
  EXPECT_EQ(harness.display_settings.topology, repaired_topology);
}

TEST_F(PhysicalReturnTest, PersistentPartialTopologyDoesNotStage) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session());
  notify_return();
  ASSERT_FALSE(finish_verification());
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);

  int reads_after_reset = 0;
  const auto live_topology = harness.display_settings.topology;
  harness.display_settings.on_staged_reset = [&] {
    harness.display_settings.on_capture_topology = [&]() -> ActiveTopology {
      ++reads_after_reset;
      return {{"virtual_current"}};
    };
  };
  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  EXPECT_EQ(applied.status, ApplyStatus::Retryable);
  EXPECT_FALSE(applied.display_may_have_changed);
  EXPECT_EQ(reads_after_reset, 2);
  EXPECT_EQ(harness.display_settings.topology, live_topology);
}

TEST_F(PhysicalReturnTest, HealthyBeforeFirstPingThenManualDisable) {
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, false, false));
  // Windows activates the sleeping output before the watchdog confirms ownership.
  harness.display_settings.devices.back().m_info = display_device::EnumeratedDevice::Info {};
  harness.display_settings.topology = repaired_topology;
  harness.display_settings.snapshot.m_topology = repaired_topology;
  notify_return();
  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 1);

  ping(true);
  harness.display_settings.devices.back().m_info.reset();
  harness.display_settings.topology.pop_back();
  harness.display_settings.snapshot.m_topology.pop_back();
  notify_return();
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 1);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  EXPECT_FALSE(harness.display_settings.devices.back().m_info);
}

TEST_F(PhysicalReturnTest, PreservesPeerChangesAndAppliesReturningOverrides) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_with_overrides());
  harness.display_settings.origins["physical_a"] = {-2560, 0};
  harness.display_settings.refresh_rates["physical_a"] = {120, 1};

  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  EXPECT_EQ(applied.status, ApplyStatus::Ok);
  EXPECT_EQ(harness.display_settings.origins.at("physical_a").m_x, -2560);
  EXPECT_EQ(harness.display_settings.refresh_rates.at("physical_a").m_numerator, 120);
  ASSERT_TRUE(harness.display_settings.origins.contains("physical_b"));
  ASSERT_TRUE(harness.display_settings.refresh_rates.contains("physical_b"));
  EXPECT_EQ(harness.display_settings.origins.at("physical_b").m_x, 2560);
  EXPECT_EQ(harness.display_settings.refresh_rates.at("physical_b").m_numerator, 144);
  EXPECT_EQ(harness.display_settings.origin_writes, 1);
  EXPECT_EQ(harness.display_settings.refresh_writes, 1);
}

TEST_F(PhysicalReturnTest, RetireDuringPositionQueryStopsOverrides) {
  ASSERT_NO_FATAL_FAILURE(start_with_overrides());
  expect_no_writes_after_position_query([&] { ++epoch; });
}

TEST_F(PhysicalReturnTest, BudgetExpiresDuringPositionQueryStopsOverrides) {
  ASSERT_NO_FATAL_FAILURE(start_with_overrides());
  expect_no_writes_after_position_query([&] { harness.clock.advance(std::chrono::seconds(15)); });
}

TEST_F(PhysicalReturnTest, PartialCommitBeforeReplacement) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, true, true, std::chrono::seconds(1)));
  notify_return();
  ASSERT_FALSE(finish_verification());
  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  ASSERT_EQ(applied.status, ApplyStatus::Ok);
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();

  // The independent snapshot misses A although both verification reads see it.
  harness.display_settings.snapshot.m_topology = {{"virtual_current"}, {"physical_b"}};
  ASSERT_TRUE(finish_verification());
  harness.virtual_display.current_device_id = "virtual_replacement";
  notify_return();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 3);
  EXPECT_EQ(harness.dispatcher.apply_request.topology,
            (ActiveTopology {{"virtual_replacement"}, {"physical_a"}, {"physical_b"}}));
}

TEST_F(PhysicalReturnTest, RejectLostPeerOnFinalRead) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session());
  notify_return();
  ASSERT_FALSE(finish_verification());
  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  ASSERT_EQ(applied.status, ApplyStatus::Ok);
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();

  int reads = 0;
  harness.display_settings.on_capture_topology = [&]() -> ActiveTopology {
    return ++reads == 1 ? repaired_topology : ActiveTopology {{"virtual_current"}, {"physical_b"}};
  };
  EXPECT_FALSE(finish_verification());
}

TEST_F(PhysicalReturnTest, AdmittedActiveMissingSingletonCanBeRepaired) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsureActive));
  harness.display_settings.devices.back().m_info.emplace().m_origin_point = {1920, 0};
  notify_return();
  ASSERT_FALSE(finish_verification());
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  ASSERT_EQ(applied.status, ApplyStatus::Ok);
  EXPECT_EQ(harness.display_settings.topology, repaired_topology);
}

TEST_F(PhysicalReturnTest, MissingActiveCloneIsAmbiguous) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session());
  harness.display_settings.devices.back().m_info.emplace();
  notify_return();
  ASSERT_FALSE(finish_verification());
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  EXPECT_EQ(applied.status, ApplyStatus::Retryable);
  EXPECT_FALSE(applied.display_may_have_changed);
}

TEST_F(PhysicalReturnTest, DelayedWatchdogAfterIdleAndRealResume) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, false));
  deliver_owner_sample(false, 2);
  deliver_owner_sample(true, 1);
  notify_return();
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 1);

  deliver_owner_sample(true, 3);
  notify_return();
  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 2);
  ASSERT_FALSE(finish_verification());
  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  EXPECT_EQ(applied.status, ApplyStatus::Ok);
  EXPECT_EQ(harness.display_settings.topology, repaired_topology);
}

TEST_F(PhysicalReturnTest, InactiveReturnBeforeFirstOwnerPing) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, false, false, std::chrono::seconds(1)));
  notify_return();
  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 1);
  harness.clock.advance(std::chrono::milliseconds(100));
  ping(true);
  harness.state_machine.handle_tick();
  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 2);
  ASSERT_FALSE(finish_verification());
  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  EXPECT_EQ(applied.status, ApplyStatus::Ok);
  EXPECT_EQ(harness.display_settings.topology, repaired_topology);
}

TEST_F(PhysicalReturnTest, PendingReturnExpiresBeforeFirstOwnerPing) {
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, false, false));
  notify_return();
  harness.clock.advance(std::chrono::seconds(15));
  ping(true);
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 1);
}

TEST_F(PhysicalReturnTest, IdleSupersedesPendingReturnEvenIfResumePrecedesTick) {
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, false, false));
  notify_return();
  deliver_owner_sample(false, 1);
  deliver_owner_sample(true, 2);
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 1);
}

TEST_F(PhysicalReturnTest, BothAdmittedOneSelfRecovers) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(admit_both_returns());
  harness.display_settings.on_staged_reset = [&] {
    harness.display_settings.devices[1].m_info.emplace();
    harness.display_settings.topology.push_back({"physical_a"});
  };
  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  ASSERT_EQ(applied.status, ApplyStatus::Ok);
  EXPECT_EQ(harness.display_settings.topology, repaired_topology);
  EXPECT_EQ(harness.display_settings.origins.at("physical_a").m_x, -2560);
  EXPECT_EQ(harness.display_settings.refresh_rates.at("physical_a").m_numerator, 120);
  EXPECT_EQ(harness.display_settings.origin_writes, 1);
  EXPECT_EQ(harness.display_settings.refresh_writes, 1);
}

TEST_F(PhysicalReturnTest, ManualDisableAfterHealthyWorkerRead) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(admit_both_returns());
  harness.display_settings.devices[1].m_info.emplace();
  harness.display_settings.topology.push_back({"physical_a"});
  harness.display_settings.on_staged_reset = [&] {
    harness.display_settings.devices[1].m_info.reset();
    harness.display_settings.topology.pop_back();
  };
  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  ASSERT_EQ(applied.status, ApplyStatus::Ok);
  EXPECT_EQ(harness.display_settings.topology, (ActiveTopology {{"virtual_current"}, {"physical_b"}}));
  EXPECT_EQ(harness.display_settings.origin_writes, 1);
  EXPECT_EQ(harness.display_settings.refresh_writes, 1);
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  EXPECT_TRUE(finish_verification());
}

TEST_F(PhysicalReturnTest, BothAdmittedBothNeedRepair) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(admit_both_returns());
  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  ASSERT_EQ(applied.status, ApplyStatus::Ok);
  EXPECT_EQ(harness.display_settings.topology, repaired_topology);
  EXPECT_EQ(harness.display_settings.origin_writes, 2);
  EXPECT_EQ(harness.display_settings.refresh_writes, 2);
}

TEST_F(PhysicalReturnTest, UnexpectedMirrorOnFinalReadDoesNotReplaceExtendedContract) {
  using namespace display_helper::v2;
  start_extended = true;
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, true, true, std::chrono::seconds(1)));
  notify_return();
  ASSERT_FALSE(finish_verification());
  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  ASSERT_EQ(applied.status, ApplyStatus::Ok);
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();

  harness.clock.on_sleep = [&] {
    harness.display_settings.topology = {{"virtual_current"}, {"physical_a", "physical_b"}};
    harness.display_settings.snapshot.m_topology = harness.display_settings.topology;
  };
  EXPECT_FALSE(finish_verification());
  harness.display_settings.topology = repaired_topology;
  harness.virtual_display.current_device_id = "virtual_replacement";
  notify_return();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 3);
  EXPECT_EQ(harness.dispatcher.apply_request.topology,
            (ActiveTopology {{"virtual_replacement"}, {"physical_a"}, {"physical_b"}}));
}

TEST_F(PhysicalReturnTest, RejectsSplitOfRequiredCloneGroup) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session());
  notify_return();
  harness.display_settings.devices.back().m_info.emplace();
  harness.display_settings.topology = repaired_topology;
  harness.dispatcher.verification_topology = ActiveTopology {{"virtual_current"}, {"physical_a", "physical_b"}};
  EXPECT_FALSE(finish_verification());
}

TEST_F(PhysicalReturnTest, QueuedRepairCannotCrossIdleAndResume) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, false));
  notify_return();
  ASSERT_FALSE(finish_verification());
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  ping(false);
  ping(true);
  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  EXPECT_FALSE(applied.display_may_have_changed);
  EXPECT_FALSE(harness.display_settings.devices.back().m_info);
}

TEST_F(PhysicalReturnTest, IdleDuringResetPreventsDeferredRepairAfterResume) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, false));
  notify_return();
  queue_reset();
  ASSERT_FALSE(finish_verification());
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  deliver_owner_sample(false, 1);
  deliver_owner_sample(true, 2);
  harness.dispatcher.reset_completion(true);
  harness.drain_messages();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  EXPECT_EQ(harness.state_machine.state(), State::VirtualDisplayMonitoring);
}

TEST_F(PhysicalReturnTest, RetriedIdleRevokesQueuedWorker) {
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, false));
  deliver_owner_sample(true, 1);
  notify_return();
  ASSERT_FALSE(finish_verification());
  // Both bounded sends failed. The watchdog delivers a fresh idle sample.
  deliver_owner_sample(false, 4);
  deliver_owner_sample(true, 1);
  EXPECT_FALSE(apply.run(harness.dispatcher.apply_request, harness.cancellation.token()).display_may_have_changed);
  EXPECT_FALSE(harness.display_settings.devices.back().m_info);
}

TEST_F(PhysicalReturnTest, FirstPingDoesNotImportPreviousConnectionIdle) {
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, false, false));
  notify_return();
  deliver_owner_sample(true, 3, 2);
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 2);
}

TEST_F(PhysicalReturnTest, ResumeOvertakingIdleRevokesQueuedWorker) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, false));
  deliver_owner_sample(true, 1);
  notify_return();
  ASSERT_FALSE(finish_verification());
  // Active sample 3 carries the idle boundary even if sample 2 is delayed.
  deliver_owner_sample(true, 3, 2);
  EXPECT_FALSE(apply.run(harness.dispatcher.apply_request, harness.cancellation.token()).display_may_have_changed);
  EXPECT_FALSE(harness.display_settings.devices.back().m_info);
  deliver_owner_sample(false, 2);
  EXPECT_EQ(owner.state(epoch).ownership, StreamOwnership::Active);
}

TEST_F(PhysicalReturnTest, LateIdleRetiresOldWorkWithoutPausingResume) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, false));
  deliver_owner_sample(true, 1);
  notify_return();
  ASSERT_FALSE(finish_verification());
  // Resume sampled ownership before the idle sender published its sample.
  deliver_owner_sample(true, 3);
  deliver_owner_sample(false, 2);
  EXPECT_EQ(owner.state(epoch).ownership, StreamOwnership::Active);
  EXPECT_FALSE(apply.run(harness.dispatcher.apply_request, harness.cancellation.token()).display_may_have_changed);
  EXPECT_FALSE(harness.display_settings.devices.back().m_info);
}

TEST_F(PhysicalReturnTest, RepeatedResumeIdleSampleKeepsCurrentWorker) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session());
  deliver_owner_sample(false, 2);
  deliver_owner_sample(true, 3, 2);
  notify_return();
  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 2);
  ASSERT_FALSE(finish_verification());
  deliver_owner_sample(true, 4, 2);
  EXPECT_EQ(apply.run(harness.dispatcher.apply_request, harness.cancellation.token()).status, ApplyStatus::Ok);
}

TEST_F(PhysicalReturnTest, RepeatedActiveSamplesKeepRepairAuthority) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session());
  notify_return();
  ASSERT_FALSE(finish_verification());
  deliver_owner_sample(true, 1);
  deliver_owner_sample(true, 2);
  EXPECT_EQ(apply.run(harness.dispatcher.apply_request, harness.cancellation.token()).status, ApplyStatus::Ok);
}

TEST_F(PhysicalReturnTest, IdleBeforeApplyDoesNotDiscardNewReturn) {
  using namespace display_helper::v2;
  deliver_owner_sample(false, 1);
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, false, false, std::chrono::seconds(1)));
  notify_return();
  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 1);
  harness.clock.advance(std::chrono::milliseconds(200));
  deliver_owner_sample(true, 2);
  harness.state_machine.handle_tick();
  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 2);
  ASSERT_FALSE(finish_verification());
  EXPECT_EQ(apply.run(harness.dispatcher.apply_request, harness.cancellation.token()).status, ApplyStatus::Ok);
}

TEST_F(PhysicalReturnTest, DisableAfterFirstAdmissionSampleStaysDisabled) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session());
  notify_return();
  harness.display_settings.devices.back().m_info.emplace();
  harness.display_settings.topology = repaired_topology;
  harness.clock.on_sleep = [&] {
    harness.display_settings.devices.back().m_info.reset();
    harness.display_settings.topology.pop_back();
  };
  EXPECT_FALSE(finish_verification());
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  EXPECT_EQ(harness.state_machine.state(), State::VirtualDisplayMonitoring);
  EXPECT_FALSE(harness.display_settings.devices.back().m_info);
}

TEST_F(PhysicalReturnTest, TransientFirstOwnerObservationIsRetried) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, false, false));
  notify_return();
  ping(true);
  harness.display_settings.path_mapping_incomplete = true;
  harness.state_machine.handle_tick();
  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 1);
  harness.display_settings.path_mapping_incomplete = false;
  harness.state_machine.handle_tick();
  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 2);
  ASSERT_FALSE(finish_verification());
  EXPECT_EQ(apply.run(harness.dispatcher.apply_request, harness.cancellation.token()).status, ApplyStatus::Ok);
}

TEST_F(PhysicalReturnTest, HealthyThenDisabledWhilePendingStaysDisabled) {
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, false, false));
  notify_return();
  harness.display_settings.devices.back().m_info.emplace();
  harness.display_settings.topology = repaired_topology;
  harness.display_settings.snapshot.m_topology = repaired_topology;
  notify_return();
  harness.display_settings.devices.back().m_info.reset();
  harness.display_settings.topology.pop_back();
  harness.display_settings.snapshot.m_topology.pop_back();
  ping(true);
  harness.state_machine.handle_tick();
  notify_return();
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 1);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
}

TEST_F(PhysicalReturnTest, ConfirmedBeforeResetCompletes) {
  check_confirmed_reset(false, false);
}

TEST_F(PhysicalReturnTest, ConfirmedBeforeResetDisabledB) {
  check_confirmed_reset(true, false);
}

TEST_F(PhysicalReturnTest, ConfirmedResetDisarm) {
  check_confirmed_reset(false, true);
}

TEST_F(PhysicalReturnTest, PauseDuringReadbackThenResume) {
  ASSERT_NO_FATAL_FAILURE(begin_self_recovery());
  harness.clock.on_sleep = [&] { ping(false); };
  EXPECT_FALSE(finish_verification());
  harness.clock.on_sleep = {};
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  ping(true);
  replace_virtual_target();
  expect_replacement_stages({{"virtual_replacement"}, {"physical_a"}, {"physical_b"}});
}

TEST_F(PhysicalReturnTest, OverlapVirtual) {
  check_overlapping_replacement(false);
}

TEST_F(PhysicalReturnTest, OverlapBeforeAdmission) {
  check_overlapping_replacement(true);
}

TEST_F(PhysicalReturnTest, BeforeOwnerPing) {
  ASSERT_NO_FATAL_FAILURE(replacement_before_owner_ping());
  resume_and_tick();
  expect_replacement_stages({{"virtual_replacement"}, {"physical_a"}, {"physical_b"}});
  EXPECT_EQ(harness.display_settings.configuration_writes, 2);
}

TEST_F(PhysicalReturnTest, SequencedResumeBehindReset) {
  ASSERT_NO_FATAL_FAILURE(self_recover_with_optional_peer(false));
  deliver_owner_sample(false, 1);
  announce_inactive_replacement();
  queue_reset();
  deliver_owner_sample(true, 2, 1);
  harness.state_machine.handle_tick();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  harness.dispatcher.reset_completion(true);
  harness.drain_messages();
  harness.state_machine.handle_tick();
  expect_replacement_stages({{"virtual_replacement"}, {"physical_a"}, {"physical_b"}});
}

TEST_F(PhysicalReturnTest, BeforePingExpired) {
  ASSERT_NO_FATAL_FAILURE(replacement_before_owner_ping());
  harness.clock.advance(std::chrono::seconds(8));
  resume_and_tick();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
}

TEST_F(PhysicalReturnTest, BeforePingDisarm) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(replacement_before_owner_ping());
  queue_reset();
  harness.state_machine.handle_message(DisarmCommand {harness.cancellation.current_generation(), epoch});
  resume_and_tick();
  harness.dispatcher.reset_completion(true);
  harness.drain_messages();
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  EXPECT_EQ(harness.state_machine.state(), State::Waiting);
}

TEST_F(PhysicalReturnTest, BeforePingDisappeared) {
  ASSERT_NO_FATAL_FAILURE(replacement_before_owner_ping());
  harness.virtual_display.current_device_id.clear();
  resume_and_tick();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
}

TEST_F(PhysicalReturnTest, BeforePingSecondPause) {
  ASSERT_NO_FATAL_FAILURE(replacement_before_owner_ping());
  ping(true);
  ping(false);
  resume_and_tick();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
}

TEST_F(PhysicalReturnTest, BeforePingRetiredConnection) {
  ASSERT_NO_FATAL_FAILURE(replacement_before_owner_ping());
  ping(true);
  ++epoch;
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
}

TEST_F(PhysicalReturnTest, EmptyInFlightArrival) {
  ASSERT_NO_FATAL_FAILURE(fail_replacement_read(false, false, EarlyArrival::Unavailable));
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  harness.virtual_display.current_device_id = "virtual_replacement";
  notify_return();
  expect_replacement_stages({{"virtual_replacement"}, {"physical_a"}, {"physical_b"}}, 3);
}

TEST_F(PhysicalReturnTest, EmptyBeforeArrival) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(fail_replacement_read());
  harness.virtual_display.current_device_id.clear();
  harness.state_machine.handle_message(DisplayEventMessage {
    DisplayEvent::DeviceRemoval, harness.cancellation.current_generation(), epoch});
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  harness.virtual_display.current_device_id = "virtual_replacement";
  notify_return();
  expect_replacement_stages({{"virtual_replacement"}, {"physical_a"}, {"physical_b"}}, 3);
}

TEST_F(PhysicalReturnTest, ArrivalBeforeCompletion) {
  ASSERT_NO_FATAL_FAILURE(fail_replacement_read(false, false, EarlyArrival::SameDevice));
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  harness.state_machine.handle_tick();
  expect_replacement_stages({{"virtual_replacement"}, {"physical_a"}, {"physical_b"}}, 3);
  notify_return();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 3);
}

TEST_F(PhysicalReturnTest, ArrivalBeforeCompletionAfterRemoval) {
  ASSERT_NO_FATAL_FAILURE(fail_replacement_read(true, false, EarlyArrival::SameDevice));
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  harness.state_machine.handle_tick();
  expect_replacement_stages({{"virtual_replacement"}, {"physical_a"}, {"physical_b"}}, 3);
}

TEST_F(PhysicalReturnTest, InFlightHealthy) {
  ASSERT_NO_FATAL_FAILURE(self_recover_with_optional_peer(false));
  announce_inactive_replacement();
  notify_return();
  expect_replacement_stages({{"virtual_replacement"}, {"physical_a"}, {"physical_b"}});
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 2);
}

TEST_F(PhysicalReturnTest, StaggeredPrimaryUnknown) {
  check_staggered_wake(false, false, std::chrono::hours(9), FirstReadback::PrimaryUnknown);
}

TEST_F(PhysicalReturnTest, StaggeredConfirmationUnavailable) {
  check_staggered_wake(false, false, std::chrono::hours(9), FirstReadback::ConfirmationUnavailable);
}

TEST_F(PhysicalReturnTest, StaggeredConfirmationDisabledA) {
  check_staggered_wake(false, true, std::chrono::hours(9), FirstReadback::ConfirmationUnavailable);
}

TEST_F(PhysicalReturnTest, UnavailableConfirmationKeepsActivePeersOnReplacement) {
  check_unconfirmed_replacement(false, false);
}

TEST_F(PhysicalReturnTest, UnavailableConfirmationKeepsActivePeersAcrossReset) {
  check_unconfirmed_replacement(true, false);
}

TEST_F(PhysicalReturnTest, UnavailableConfirmationDoesNotRequireDisabledPeer) {
  check_unconfirmed_replacement(false, true);
}

TEST_F(PhysicalReturnTest, UnavailableFirstAfterWrite) {
  check_unconfirmed_replacement(false, false, true);
}

TEST_F(PhysicalReturnTest, UnavailableFirstAfterWriteReset) {
  check_unconfirmed_replacement(true, false, true);
}

TEST_F(PhysicalReturnTest, DisabledAfterRepairAcrossReset) {
  check_unconfirmed_replacement(true, true, true);
}

TEST_F(PhysicalReturnTest, RetryThenIdle) {
  check_replacement_fallback(PauseAt::BeforeVerification);
}

TEST_F(PhysicalReturnTest, RetryThenRapidResume) {
  check_replacement_fallback(PauseAt::BeforeVerification, true);
}

TEST_F(PhysicalReturnTest, IdleBeforeFallbackWorker) {
  check_replacement_fallback(PauseAt::BeforeWorker);
}

TEST_F(PhysicalReturnTest, ResumeBeforeFallbackWorker) {
  check_replacement_fallback(PauseAt::BeforeWorker, true);
}

TEST_F(PhysicalReturnTest, LiveFallback) {
  check_replacement_fallback(PauseAt::Never);
}

TEST_F(PhysicalReturnTest, RemovalThenReplacementAfterUnavailablePair) {
  check_replacement_retry({.removal = true});
}

TEST_F(PhysicalReturnTest, ResetDuringReplacementRetry) {
  check_replacement_retry({.reset = true});
}

TEST_F(PhysicalReturnTest, ResumeBeforeReplacementRetry) {
  check_replacement_retry({.resume = true});
}

TEST_F(PhysicalReturnTest, ResumedReplacementAfterRemovalAndReset) {
  check_replacement_retry({.removal = true, .reset = true, .resume = true});
}

TEST_F(PhysicalReturnTest, ResetRetryDisarmed) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(fail_replacement_read());
  queue_reset();
  notify_return();
  harness.state_machine.handle_message(DisarmCommand {harness.cancellation.current_generation(), epoch});
  harness.dispatcher.reset_completion(true);
  harness.drain_messages();
  EXPECT_EQ(harness.state_machine.state(), State::Waiting);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 2);
}

TEST_F(PhysicalReturnTest, ResetRetryExpired) {
  ASSERT_NO_FATAL_FAILURE(fail_replacement_read());
  queue_reset();
  notify_return();
  harness.clock.advance(std::chrono::seconds(8));
  harness.dispatcher.reset_completion(true);
  harness.drain_messages();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 2);
}

TEST_F(PhysicalReturnTest, IdleAfterReplacement) {
  ASSERT_NO_FATAL_FAILURE(fail_replacement_read());
  ping(false);
  ping(true);
  notify_return();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 2);
}

TEST_F(PhysicalReturnTest, StaggeredWake) {
  check_staggered_wake(false, false, std::chrono::hours(9));
}

TEST_F(PhysicalReturnTest, StaggeredWakeDuringAdmission) {
  check_staggered_wake(true, false, std::chrono::hours(9));
}

TEST_F(PhysicalReturnTest, StaggeredStartup) {
  check_staggered_wake(false, false, std::chrono::seconds(1));
}

TEST_F(PhysicalReturnTest, StaggeredDisabledA) {
  check_staggered_wake(false, true, std::chrono::hours(9));
}

TEST_F(PhysicalReturnTest, ResetRetryResolvesIdentityAtDispatch) {
  ASSERT_NO_FATAL_FAILURE(fail_replacement_read(true));
  queue_reset();
  notify_return();
  const int queries = harness.virtual_display.device_id_calls;
  harness.virtual_display.current_device_id = "different_target";
  harness.dispatcher.reset_completion(true);
  harness.drain_messages();
  EXPECT_EQ(harness.virtual_display.device_id_calls, queries + 1);
  // Neither general discovery is left for a different target.
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 2);
}

TEST_F(PhysicalReturnTest, StaggeredArrivalBehindReset) {
  ASSERT_NO_FATAL_FAILURE(wake_first_panel(false));
  queue_reset();
  harness.add_inactive_device("physical_b");
  notify_return();
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 2);
  harness.dispatcher.reset_completion(true);
  harness.drain_messages();
  harness.state_machine.handle_tick();
  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 3);
  ASSERT_FALSE(finish_verification());
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  EXPECT_EQ(applied.status, display_helper::v2::ApplyStatus::Ok);
  EXPECT_EQ(harness.display_settings.topology, repaired_topology);
}

TEST_F(PhysicalReturnTest, StaggeredArrivalDisarmedDuringReset) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(wake_first_panel(false));
  queue_reset();
  harness.add_inactive_device("physical_b");
  notify_return();
  harness.state_machine.handle_message(DisarmCommand {harness.cancellation.current_generation(), epoch});
  harness.dispatcher.reset_completion(true);
  harness.drain_messages();
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.state_machine.state(), State::Waiting);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 2);
  EXPECT_EQ(harness.display_settings.configuration_writes, 1);
}

TEST_F(PhysicalReturnTest, StaggeredWakeCannotReadmitFirstPanel) {
  ASSERT_NO_FATAL_FAILURE(wake_first_panel(false));
  auto &display = harness.display_settings;
  display.devices.pop_back();
  display.topology.pop_back();
  display.snapshot.m_topology = display.topology;
  notify_return();
  harness.add_inactive_device("physical_a");
  notify_return();
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 2);
  EXPECT_EQ(display.configuration_writes, 1);
}

TEST_F(PhysicalReturnTest, StaggeredIdle) {
  ASSERT_NO_FATAL_FAILURE(wake_first_panel(false));
  ping(false);
  ping(true);
  harness.add_inactive_device("physical_b");
  notify_return();
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 2);
}

TEST_F(PhysicalReturnTest, StaggeredExpired) {
  ASSERT_NO_FATAL_FAILURE(wake_first_panel(false));
  harness.clock.advance(std::chrono::seconds(15));
  harness.add_inactive_device("physical_b");
  notify_return();
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 2);
}

TEST_F(PhysicalReturnTest, SameReplacementRetriesOnlyAfterUncommittedRead) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(fail_replacement_read());
  const auto deadline = harness.dispatcher.apply_request.deadline;
  notify_return();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 3);
  EXPECT_EQ(harness.dispatcher.apply_request.deadline, deadline);
  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  ASSERT_EQ(applied.status, ApplyStatus::Ok);
  EXPECT_EQ(harness.display_settings.last_configured_device, "virtual_replacement");
  EXPECT_TRUE(harness.display_settings.devices.front().m_info);
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  EXPECT_TRUE(finish_verification());
  notify_return();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 3);
  EXPECT_EQ(harness.apply_result_count, 1);
}

TEST_F(PhysicalReturnTest, StableReplacementDoesNotReplay) {
  ASSERT_NO_FATAL_FAILURE(self_recover_with_optional_peer(false));
  replace_virtual_target();
  const auto expected = harness.display_settings.topology;
  ASSERT_NO_FATAL_FAILURE(expect_replacement_stages(expected));
  notify_return();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 2);
}

TEST_F(PhysicalReturnTest, UncommittedReplacementExpires) {
  ASSERT_NO_FATAL_FAILURE(fail_replacement_read());
  harness.clock.advance(std::chrono::seconds(8));
  notify_return();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  EXPECT_FALSE(harness.display_settings.devices.front().m_info);
}

TEST_F(PhysicalReturnTest, UncommittedReplacementDisagreementStaysBounded) {
  ASSERT_NO_FATAL_FAILURE(fail_replacement_read());
  notify_return();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 3);
  harness.display_settings.devices.back().m_info.reset();
  const auto failed = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  EXPECT_EQ(failed.status, display_helper::v2::ApplyStatus::Retryable);
  EXPECT_FALSE(failed.display_may_have_changed);
  harness.dispatcher.apply_completion(failed);
  harness.drain_messages();
  notify_return();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 3);
  EXPECT_EQ(harness.display_settings.apply_topology_calls, 1);
}

TEST_F(PhysicalReturnTest, UncommittedReplacementCannotCrossIdle) {
  ASSERT_NO_FATAL_FAILURE(fail_replacement_read());
  notify_return();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 3);
  ping(false);
  ping(true);
  EXPECT_FALSE(apply.run(harness.dispatcher.apply_request, harness.cancellation.token()).display_may_have_changed);
  EXPECT_FALSE(harness.display_settings.devices.front().m_info);
}

TEST_F(PhysicalReturnTest, LiveReadResamplesOnceWithoutRenewingAdmission) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(fail_live_read());
  harness.clock.advance(std::chrono::milliseconds(400));
  harness.display_settings.path_mapping_incomplete = false;
  notify_return();
  harness.clock.advance(harness.dispatcher.verification_delay - std::chrono::milliseconds(400));
  ASSERT_FALSE(finish_verification());
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 3);
  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  ASSERT_EQ(applied.status, ApplyStatus::Ok);
  EXPECT_EQ(harness.display_settings.topology, repaired_topology);
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  ASSERT_TRUE(finish_verification());
  mark_peer_inactive();
  notify_return();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 3);
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 4);
}

TEST_F(PhysicalReturnTest, LiveResampleWithinStartupBudget) {
  ASSERT_NO_FATAL_FAILURE(fail_live_read(std::chrono::seconds(1)));
  harness.display_settings.path_mapping_incomplete = false;
  harness.clock.advance(harness.dispatcher.verification_delay);
  ASSERT_FALSE(finish_verification());
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 3);
  EXPECT_EQ(apply.run(harness.dispatcher.apply_request, harness.cancellation.token()).status, display_helper::v2::ApplyStatus::Ok);
  EXPECT_EQ(harness.display_settings.topology, repaired_topology);
}

TEST_F(PhysicalReturnTest, PersistentLiveReadFailureDoesNotLoop) {
  ASSERT_NO_FATAL_FAILURE(fail_live_read());
  ASSERT_FALSE(finish_verification());
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 3);
  const auto failed = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  EXPECT_FALSE(failed.display_may_have_changed);
  harness.dispatcher.apply_completion(failed);
  harness.drain_messages();
  notify_return();
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 3);
  EXPECT_EQ(harness.display_settings.apply_topology_calls, 1);
}

TEST_F(PhysicalReturnTest, LiveResampleRetiresPeerSeenActiveInPartialRead) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(admit_both_returns());
  auto &display = harness.display_settings;
  display.devices[1].m_info.emplace();
  display.topology.push_back({"physical_a"});
  harness.add_active_device("late_peer");
  // Both reads confirm A but omit the active peer, so neither can be staged.
  const auto failed = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  ASSERT_EQ(failed.status, ApplyStatus::Retryable);
  harness.dispatcher.apply_completion(failed);
  harness.drain_messages();
  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 3);
  display.devices[1].m_info.reset();
  display.topology.back() = {"late_peer"};
  harness.clock.advance(harness.dispatcher.verification_delay);
  ASSERT_FALSE(finish_verification());
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 3);
  EXPECT_EQ(apply.run(harness.dispatcher.apply_request, harness.cancellation.token()).status, ApplyStatus::Ok);
  EXPECT_EQ(display.topology, (ActiveTopology {{"virtual_current"}, {"late_peer"}, {"physical_b"}}));
  EXPECT_FALSE(display.devices[1].m_info);
}

TEST_F(PhysicalReturnTest, LiveResampleCannotCrossDeadline) {
  ASSERT_NO_FATAL_FAILURE(fail_live_read());
  harness.display_settings.path_mapping_incomplete = false;
  harness.clock.advance(std::chrono::seconds(15));
  EXPECT_FALSE(finish_verification());
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  EXPECT_FALSE(harness.display_settings.devices.back().m_info);
}

TEST_F(PhysicalReturnTest, LiveResampleCannotCrossIdle) {
  ASSERT_NO_FATAL_FAILURE(fail_live_read());
  harness.display_settings.path_mapping_incomplete = false;
  ping(false);
  ping(true);
  EXPECT_FALSE(finish_verification());
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  EXPECT_FALSE(harness.display_settings.devices.back().m_info);
}

TEST_F(PhysicalReturnTest, PartialConfirmationThenReplacementPreservesPhysicalOutputs) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, true, true, std::chrono::seconds(1)));
  notify_return();
  harness.display_settings.devices.back().m_info.emplace();
  harness.display_settings.topology = repaired_topology;
  int reads = 0;
  harness.display_settings.on_capture_topology = [&]() -> ActiveTopology {
    if (++reads == 2) {
      return {{"virtual_current"}, {"physical_b"}};
    }
    return repaired_topology;
  };
  EXPECT_TRUE(finish_verification());
  EXPECT_EQ(reads, 3);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);

  harness.display_settings.on_capture_topology = {};
  harness.virtual_display.current_device_id = "virtual_replacement";
  notify_return();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  EXPECT_EQ(harness.dispatcher.apply_request.topology,
            (ActiveTopology {{"virtual_replacement"}, {"physical_a"}, {"physical_b"}}));
}

TEST_F(PhysicalReturnTest, MirrorWhileQueuedDoesNotReplaceExtendedContract) {
  using namespace display_helper::v2;
  start_extended = true;
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, true, true, std::chrono::seconds(1)));
  notify_return();
  ASSERT_FALSE(finish_verification());
  harness.display_settings.devices.back().m_info.emplace();
  harness.display_settings.topology = {{"virtual_current"}, {"physical_a", "physical_b"}};
  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  EXPECT_EQ(applied.status, ApplyStatus::Retryable);
  EXPECT_FALSE(applied.display_may_have_changed);
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  if (harness.state_machine.state() == State::Verification) {
    EXPECT_FALSE(finish_verification());
  }

  harness.display_settings.topology = repaired_topology;
  harness.virtual_display.current_device_id = "virtual_replacement";
  notify_return();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 3);
  EXPECT_EQ(harness.dispatcher.apply_request.topology,
            (ActiveTopology {{"virtual_replacement"}, {"physical_a"}, {"physical_b"}}));
}

TEST_F(PhysicalReturnTest, HealthyWhileQueuedCommitsNewActivePeerWithoutMutation) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, true, true, std::chrono::seconds(1)));
  notify_return();
  ASSERT_FALSE(finish_verification());
  harness.display_settings.devices.back().m_info.emplace();
  harness.add_active_device("late_peer");
  harness.display_settings.topology = repaired_topology;
  harness.display_settings.topology.push_back({"late_peer"});
  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  ASSERT_EQ(applied.status, ApplyStatus::Ok);
  EXPECT_FALSE(applied.display_may_have_changed);
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  ASSERT_TRUE(finish_verification());

  harness.virtual_display.current_device_id = "virtual_replacement";
  notify_return();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 3);
  EXPECT_EQ(harness.dispatcher.apply_request.topology,
            (ActiveTopology {{"virtual_replacement"}, {"physical_a"}, {"physical_b"}, {"late_peer"}}));
}

TEST_F(PhysicalReturnTest, DisconnectBeforeReturnWorkerResumesSettlement) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, true, true, std::chrono::seconds(1)));
  notify_return();
  ASSERT_FALSE(finish_verification());
  ++epoch;
  ASSERT_TRUE(harness.state_machine.begin_transient_disconnect_settlement());
  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  EXPECT_FALSE(applied.display_may_have_changed);
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();

  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 3);
  EXPECT_EQ(harness.dispatcher.verification_delay, std::chrono::milliseconds(250));
  ASSERT_TRUE(finish_verification());
  harness.clock.advance(std::chrono::seconds(6));
  EXPECT_FALSE(harness.state_machine.begin_transient_disconnect_settlement());
  EXPECT_EQ(harness.state_machine.state(), State::VirtualDisplayMonitoring);
}

TEST_F(PhysicalReturnTest, DisconnectAfterReturnMutationResumesSettlement) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, true, true, std::chrono::seconds(1)));
  notify_return();
  ASSERT_FALSE(finish_verification());
  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  ASSERT_EQ(applied.status, ApplyStatus::Ok);
  ASSERT_TRUE(applied.display_may_have_changed);
  ++epoch;
  ASSERT_TRUE(harness.state_machine.begin_transient_disconnect_settlement());
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  ASSERT_FALSE(finish_verification());

  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 4);
  EXPECT_EQ(harness.dispatcher.verification_delay, std::chrono::milliseconds(250));
  ASSERT_TRUE(finish_verification());
  harness.clock.advance(std::chrono::seconds(6));
  EXPECT_FALSE(harness.state_machine.begin_transient_disconnect_settlement());
  EXPECT_EQ(harness.state_machine.state(), State::VirtualDisplayMonitoring);
}

TEST_F(PhysicalReturnTest, DisableAfterPartialAdmissionStaysDisabled) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session());
  notify_return();
  harness.display_settings.devices.back().m_info.emplace();
  harness.display_settings.topology = repaired_topology;
  harness.display_settings.on_capture_topology = [&]() -> ActiveTopology {
    return {{"virtual_current"}, {"physical_b"}};
  };
  harness.clock.on_sleep = [&] {
    harness.display_settings.devices.back().m_info.reset();
    harness.display_settings.topology.pop_back();
    harness.display_settings.on_capture_topology = {};
  };
  EXPECT_FALSE(finish_verification());
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  EXPECT_EQ(harness.state_machine.state(), State::VirtualDisplayMonitoring);
}

TEST_F(PhysicalReturnTest, DisableAfterPartialWorkerReadStaysDisabled) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session());
  notify_return();
  ASSERT_FALSE(finish_verification());
  harness.display_settings.devices.back().m_info.emplace();
  bool first_read = true;
  harness.display_settings.on_capture_topology = [&]() -> ActiveTopology {
    if (std::exchange(first_read, false)) {
      harness.display_settings.devices.back().m_info.reset();
      return {{"virtual_current"}, {"physical_b"}};
    }
    return harness.display_settings.topology;
  };
  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  EXPECT_EQ(applied.status, ApplyStatus::Ok);
  EXPECT_FALSE(applied.display_may_have_changed);
  EXPECT_FALSE(harness.display_settings.devices.back().m_info);
}

TEST_F(PhysicalReturnTest, WakeAfterRetainedAdmissionBeforePing) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, false));
  ping(false);
  notify_return();
  harness.state_machine.handle_tick();
  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 1);
  harness.clock.advance(std::chrono::milliseconds(100));
  ping(true);
  harness.state_machine.handle_tick();

  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 2);
  ASSERT_FALSE(finish_verification());
  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  EXPECT_EQ(applied.status, ApplyStatus::Ok);
  EXPECT_EQ(harness.display_settings.topology, repaired_topology);
}

TEST_F(PhysicalReturnTest, FullExtendedFallbackOnConfirmationKeepsDisabledPeerOut) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, true, true, std::chrono::seconds(1)));
  notify_return();
  harness.display_settings.devices.back().m_info.emplace();
  harness.add_inactive_device("disabled_peer");
  harness.display_settings.topology = repaired_topology;
  int reads = 0;
  harness.display_settings.on_capture_topology = [&]() -> ActiveTopology {
    auto live = repaired_topology;
    if (++reads == 2) {
      live.push_back({"disabled_peer"});
    }
    return live;
  };
  ASSERT_TRUE(finish_verification());
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);

  harness.virtual_display.current_device_id = "virtual_replacement";
  notify_return();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  EXPECT_EQ(harness.dispatcher.apply_request.topology,
            (ActiveTopology {{"virtual_replacement"}, {"physical_a"}, {"physical_b"}}));
}

TEST_F(PhysicalReturnTest, OptionalPeerDisappearsBeforeConfirmation) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, true, true, std::chrono::seconds(1)));
  notify_return();
  harness.display_settings.devices.back().m_info.emplace();
  harness.add_active_device("temporary_peer");
  harness.display_settings.topology = repaired_topology;
  harness.display_settings.topology.push_back({"temporary_peer"});
  harness.clock.on_sleep = [&] {
    harness.display_settings.devices.resize(3);
    harness.display_settings.topology = repaired_topology;
  };
  EXPECT_TRUE(finish_verification());
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);

  harness.virtual_display.current_device_id = "virtual_replacement";
  notify_return();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  EXPECT_EQ(harness.dispatcher.apply_request.topology,
            (ActiveTopology {{"virtual_replacement"}, {"physical_a"}, {"physical_b"}}));
}

TEST_F(PhysicalReturnTest, WakeBetweenWorkerQueriesKeepsPeerSettings) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(admit_both_returns());
  bool first_read = true;
  harness.display_settings.on_staged_reset = [&] {
    harness.display_settings.on_capture_topology = [&] {
      if (std::exchange(first_read, false)) {
        harness.display_settings.devices[1].m_info.emplace();
        harness.display_settings.topology.push_back({"physical_a"});
      }
      return harness.display_settings.topology;
    };
  };
  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  ASSERT_EQ(applied.status, ApplyStatus::Ok);
  EXPECT_EQ(harness.display_settings.topology, repaired_topology);
  EXPECT_EQ(harness.display_settings.origins.at("physical_a").m_x, -2560);
  EXPECT_EQ(harness.display_settings.refresh_rates.at("physical_a").m_numerator, 120);
  EXPECT_EQ(harness.display_settings.origin_writes, 1);
  EXPECT_EQ(harness.display_settings.refresh_writes, 1);
}

TEST_F(PhysicalReturnTest, WakeBetweenWorkerQueriesThenDisable) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(admit_both_returns());
  bool first_read = true;
  harness.display_settings.on_capture_topology = [&] {
    if (std::exchange(first_read, false)) {
      harness.display_settings.devices[1].m_info.emplace();
      harness.display_settings.topology.push_back({"physical_a"});
    }
    return harness.display_settings.topology;
  };
  harness.display_settings.on_staged_reset = [&] {
    harness.display_settings.devices[1].m_info.reset();
    harness.display_settings.topology.pop_back();
  };
  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  ASSERT_EQ(applied.status, ApplyStatus::Ok);
  EXPECT_EQ(harness.display_settings.topology, (ActiveTopology {{"virtual_current"}, {"physical_b"}}));
  EXPECT_FALSE(harness.display_settings.devices[1].m_info);
}

TEST_F(PhysicalReturnTest, WakeBetweenAdmissionQueriesThenDisable) {
  ASSERT_NO_FATAL_FAILURE(start_session());
  notify_return();
  bool first_read = true;
  harness.display_settings.on_capture_topology = [&] {
    if (std::exchange(first_read, false)) {
      harness.display_settings.devices.back().m_info.emplace();
      harness.display_settings.topology = repaired_topology;
    }
    return harness.display_settings.topology;
  };
  harness.clock.on_sleep = [&] {
    harness.display_settings.devices.back().m_info.reset();
    harness.display_settings.topology = {{"virtual_current"}, {"physical_a"}};
  };
  EXPECT_FALSE(finish_verification());
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  EXPECT_FALSE(harness.display_settings.devices.back().m_info);
}

TEST_F(PhysicalReturnTest, HealthyWhileIdleInPartialSnapshotThenDisable) {
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, false));
  ping(false);
  notify_return();
  harness.display_settings.devices.back().m_info.emplace();
  harness.display_settings.snapshot.m_topology = {{"virtual_current"}, {"unconfirmed_peer"}, {"physical_b"}};
  notify_return();
  harness.display_settings.devices.back().m_info.reset();
  harness.display_settings.snapshot.m_topology = {{"virtual_current"}, {"physical_a"}};
  ping(true);
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 1);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
}

TEST_F(PhysicalReturnTest, SelfRecoveryWithWrongVirtualMode) {
  with_overrides = true;
  harness.display_settings.track_virtual_settings = true;
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, true, true, std::chrono::seconds(1)));
  notify_return();
  harness.display_settings.devices.back().m_info.emplace();
  harness.display_settings.topology = repaired_topology;
  make_virtual_settings_drift();
  ASSERT_FALSE(finish_verification());
  expect_settings_only_return_repair();
}

TEST_F(PhysicalReturnTest, SelfRecoveryWithWrongVirtualModeWhileQueued) {
  with_overrides = true;
  harness.display_settings.track_virtual_settings = true;
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, true, true, std::chrono::seconds(1)));
  notify_return();
  ASSERT_FALSE(finish_verification());
  harness.display_settings.devices.back().m_info.emplace();
  harness.display_settings.topology = repaired_topology;
  make_virtual_settings_drift();
  expect_settings_only_return_repair();
}

TEST_F(PhysicalReturnTest, RetiredOwnerCannotWriteHdrAfterVirtualModeRepair) {
  using namespace display_helper::v2;
  harness.display_settings.track_virtual_settings = true;
  ASSERT_NO_FATAL_FAILURE(start_session());
  notify_return();
  ASSERT_FALSE(finish_verification());
  harness.display_settings.devices.back().m_info.emplace();
  harness.display_settings.topology = repaired_topology;
  make_virtual_settings_drift();
  harness.display_settings.on_virtual_mode_write = [&] { ++epoch; };

  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  EXPECT_TRUE(applied.display_may_have_changed);
  EXPECT_EQ(applied.status, ApplyStatus::Fatal);
  EXPECT_EQ(harness.display_settings.mode_writes, 1);
  EXPECT_EQ(harness.display_settings.hdr_writes, 0);
  EXPECT_EQ(harness.display_settings.topology, repaired_topology);
}

TEST_F(PhysicalReturnTest, SelfRecoveryWithRightVirtualMode) {
  harness.display_settings.track_virtual_settings = true;
  ASSERT_NO_FATAL_FAILURE(start_session());
  notify_return();
  harness.display_settings.devices.back().m_info.emplace();
  harness.display_settings.topology = repaired_topology;
  EXPECT_TRUE(finish_verification());
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
  EXPECT_EQ(harness.display_settings.mode_writes, 0);
  EXPECT_EQ(harness.display_settings.hdr_writes, 0);
}

TEST_F(PhysicalReturnTest, LatePeerMirroredByOsKeepsExtendedReplacement) {
  ASSERT_NO_FATAL_FAILURE(repair_with_late_peer());
  harness.display_settings.topology = {{"virtual_current"}, {"physical_a", "physical_b"}};
  EXPECT_FALSE(finish_verification());
  expect_extended_replacement(3);
}

TEST_F(PhysicalReturnTest, LatePeerStaysExtended) {
  ASSERT_NO_FATAL_FAILURE(repair_with_late_peer());
  ASSERT_TRUE(finish_verification());
  expect_extended_replacement(3);
}

TEST_F(PhysicalReturnTest, LatePeerCanDisconnectAfterRepair) {
  ASSERT_NO_FATAL_FAILURE(repair_with_late_peer());
  harness.display_settings.devices.pop_back();
  harness.display_settings.topology = {{"virtual_current"}, {"physical_b"}};
  EXPECT_TRUE(finish_verification());
}

TEST_F(PhysicalReturnTest, ExtendPeerBeforeModeSnapshotPreservesItsOwnResolution) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(queue_virtual_settings_repair());
  auto &display = harness.display_settings;
  harness.add_active_device("clone_peer");
  display.topology.front().push_back("clone_peer");
  display.snapshot.m_modes["clone_peer"] = {{2560, 1440}, {120, 1}};
  display.snapshot.m_hdr_states["clone_peer"] = display_device::HdrState::Enabled;
  display.before_snapshot = [&] {
    display.topology.front().pop_back();
    display.topology.push_back({"clone_peer"});
    display.snapshot.m_topology = display.topology;
  };

  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  EXPECT_EQ(applied.status, ApplyStatus::Retryable);
  EXPECT_FALSE(applied.display_may_have_changed);
  EXPECT_EQ(display.mode_writes, 0);
  EXPECT_EQ(display.snapshot.m_modes.at("clone_peer").m_resolution, (display_device::Resolution {2560, 1440}));
}

TEST_F(PhysicalReturnTest, KeepCloneDuringModeRepair) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(queue_virtual_settings_repair());
  auto &display = harness.display_settings;
  harness.add_active_device("clone_peer");
  display.topology.front().push_back("clone_peer");
  display.snapshot.m_topology = display.topology;
  display.snapshot.m_modes["clone_peer"] = {{1280, 720}, {120, 1}};
  display.snapshot.m_origins["clone_peer"] = {0, 0};
  display.snapshot.m_hdr_states["clone_peer"] = display_device::HdrState::Enabled;

  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  ASSERT_EQ(applied.status, ApplyStatus::Ok);
  EXPECT_EQ(display.mode_writes, 1);
  EXPECT_EQ(display.snapshot.m_modes.at("virtual_current").m_resolution, (display_device::Resolution {1920, 1080}));
  EXPECT_EQ(display.snapshot.m_modes.at("clone_peer").m_resolution, (display_device::Resolution {1920, 1080}));
  EXPECT_EQ(display.snapshot.m_modes.at("clone_peer").m_refresh_rate, (display_device::Rational {120, 1}));
}

TEST_F(PhysicalReturnTest, IndependentTransientFailuresAtEachSample) {
  expect_confirmation_survives_transient_reads(true);
}

TEST_F(PhysicalReturnTest, TransientConfirmationOnly) {
  expect_confirmation_survives_transient_reads(false);
}

TEST_F(PhysicalReturnTest, ResolutionOnlyUnsupportedOldRateUsesSupportedRate) {
  request_virtual_refresh = false;
  ASSERT_NO_FATAL_FAILURE(queue_virtual_settings_repair());
  auto &display = harness.display_settings;
  display.snapshot.m_modes["virtual_current"] = {{5120, 1440}, {175, 1}};
  display.streaming_modes = {{{5120, 1440}, {175, 1}}, {{1920, 1080}, {144, 1}}, {{1920, 1080}, {240, 1}}};
  expect_temporary_mode_repair({144, 1});
}

TEST_F(PhysicalReturnTest, ResolutionOnlySupportedOldRateIsRetained) {
  request_virtual_refresh = false;
  ASSERT_NO_FATAL_FAILURE(queue_virtual_settings_repair());
  auto &display = harness.display_settings;
  display.snapshot.m_modes["virtual_current"] = {{5120, 1440}, {144, 1}};
  display.streaming_modes = {{{5120, 1440}, {144, 1}}, {{1920, 1080}, {144, 1}}, {{1920, 1080}, {240, 1}}};
  expect_temporary_mode_repair({144, 1});
}

TEST_F(PhysicalReturnTest, FractionalRefreshUsesStreamingTolerance) {
  ASSERT_NO_FATAL_FAILURE(queue_virtual_settings_repair());
  harness.display_settings.streaming_modes = {{{1920, 1080}, {60000, 1001}}};
  expect_temporary_mode_repair({60000, 1001});
}

TEST_F(PhysicalReturnTest, PendingIdleWakeBetweenQueriesThenDisable) {
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, false));
  auto &display = harness.display_settings;
  ping(false);
  notify_return();
  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 1);

  int reads = 0;
  display.before_snapshot = [&] {
    if (++reads == 1) {
      display.devices.back().m_info.emplace();
      display.snapshot.m_topology = repaired_topology;
    }
  };
  notify_return();
  EXPECT_EQ(reads, 2);
  display.before_snapshot = {};
  harness.clock.advance(std::chrono::seconds(2));
  display.devices.back().m_info.reset();
  display.snapshot.m_topology = {{"virtual_current"}, {"physical_a"}};
  ping(true);
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.verification_dispatch_count, 1);
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
}

TEST_F(PhysicalReturnTest, SplitDuringSnapshotPreservesIndependentResolution) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(queue_virtual_settings_repair());
  auto &display = harness.display_settings;
  harness.add_active_device("clone_peer");
  display.topology.front().push_back("clone_peer");
  display.snapshot.m_topology = display.topology;
  display.snapshot.m_modes["clone_peer"] = {{1280, 720}, {120, 1}};
  display.snapshot.m_origins["clone_peer"] = {0, 0};
  display.snapshot.m_hdr_states["clone_peer"] = display_device::HdrState::Enabled;
  display.before_snapshot = [&] {
    // The topology part was already read when the display driver split C.
    display.topology.front().pop_back();
    display.topology.push_back({"clone_peer"});
    display.snapshot.m_modes["clone_peer"] = {{2560, 1440}, {120, 1}};
    display.snapshot.m_origins["clone_peer"] = {1920, 0};
  };

  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  EXPECT_EQ(applied.status, ApplyStatus::Retryable);
  EXPECT_FALSE(applied.display_may_have_changed);
  EXPECT_EQ(display.mode_writes, 0);
  EXPECT_EQ(display.snapshot.m_modes.at("clone_peer").m_resolution, (display_device::Resolution {2560, 1440}));
}

TEST_F(PhysicalReturnTest, EnsurePrimaryWhileQueued) {
  check_queued_primary_repair(Prep::EnsurePrimary, false);
}

TEST_F(PhysicalReturnTest, EnsurePrimaryWithModeDrift) {
  check_queued_primary_repair(Prep::EnsurePrimary, true);
}

TEST_F(PhysicalReturnTest, EnsureActiveKeepsLocalPrimary) {
  check_queued_primary_repair(Prep::EnsureActive, false);
}

TEST_F(PhysicalReturnTest, OptionalPeerManuallyDisabled) {
  check_optional_peer_replacement(false);
}

TEST_F(PhysicalReturnTest, OptionalPeerRemainsActive) {
  check_optional_peer_replacement(true);
}

TEST_F(PhysicalReturnTest, PrePingReturnThenVirtualReplacement) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, true, false, std::chrono::seconds(1)));
  observe_physical_removal();
  notify_return();
  ASSERT_EQ(harness.dispatcher.verification_dispatch_count, 1);
  ping(true);
  harness.state_machine.handle_tick();
  ASSERT_FALSE(finish_verification());
  const auto applied = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  ASSERT_EQ(applied.status, ApplyStatus::Ok);
  harness.dispatcher.apply_completion(applied);
  harness.drain_messages();
  ASSERT_TRUE(finish_verification());
  expect_extended_replacement(3);
}

TEST_F(PhysicalReturnTest, ReplacementCoincidesWithPrePingWake) {
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, true, false, std::chrono::seconds(1)));
  observe_physical_removal();
  harness.virtual_display.current_device_id = "virtual_replacement";
  notify_return();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  ASSERT_TRUE(harness.dispatcher.apply_request.configuration);
  EXPECT_EQ(harness.dispatcher.apply_request.configuration->m_device_id, "virtual_replacement");
}

TEST_F(PhysicalReturnTest, SelfRecoveryRefreshesCachedStartupTopologyOnReplacement) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(self_recover_with_optional_peer(false));
  auto &display = harness.display_settings;
  display.emulate_settings_cache = true;
  display.settings_cache = ActiveTopology {{"virtual_current"}, {"physical_a"}};
  const auto durable = harness.storage.load(SnapshotTier::Current);
  replace_virtual_target();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  const auto result = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  ASSERT_EQ(result.status, ApplyStatus::Ok);
  EXPECT_EQ(display.staged_reset_calls, 1);
  EXPECT_EQ(display.topology, (ActiveTopology {{"virtual_replacement"}, {"physical_a"}, {"physical_b"}}));
  ASSERT_TRUE(durable);
  ASSERT_TRUE(harness.storage.load(SnapshotTier::Current));
  EXPECT_EQ(harness.storage.load(SnapshotTier::Current)->m_topology, durable->m_topology);
}

TEST_F(PhysicalReturnTest, DisabledOptionalPeerIsRemovedFromCachedSettings) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(self_recover_with_optional_peer(true));
  auto &display = harness.display_settings;
  display.emulate_settings_cache = true;
  display.settings_cache = display.topology;
  mark_peer_inactive();
  replace_virtual_target();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  const auto result = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  ASSERT_EQ(result.status, ApplyStatus::Ok);
  EXPECT_EQ(display.topology, (ActiveTopology {{"virtual_replacement"}, {"physical_a"}, {"physical_b"}}));
  EXPECT_FALSE(display.devices.back().m_info);
}

TEST_F(PhysicalReturnTest, UnavailablePrimaryOneReadPreservesReplacementTopology) {
  expect_replay_after_primary_read(true, true);
}

TEST_F(PhysicalReturnTest, PersistentUnavailablePrimaryKeepsCoherentTopology) {
  expect_replay_after_primary_read(true, false);
}

TEST_F(PhysicalReturnTest, PrimaryChangeOnFinalGateKeepsCoherentTopology) {
  expect_replay_after_primary_read(false, false);
}

TEST_F(PhysicalReturnTest, OneUnavailableOnReplacementRetriesWithoutRediscovery) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(self_recover_with_optional_peer(true));
  mark_peer_inactive();
  harness.state_machine.handle_message(DisplayEventMessage {
    DisplayEvent::DeviceRemoval, harness.cancellation.current_generation(), epoch});
  auto &display = harness.display_settings;
  int reads = 0;
  display.allow_enumeration = [&] { return ++reads != 1; };
  replace_virtual_target();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  EXPECT_EQ(reads, 2);
  EXPECT_EQ(harness.dispatcher.apply_request.topology,
            (ActiveTopology {{"virtual_replacement"}, {"physical_a"}, {"physical_b"}}));
}

TEST_F(PhysicalReturnTest, PersistentReplacementDisagreementDoesNotStage) {
  ASSERT_NO_FATAL_FAILURE(self_recover_with_optional_peer(true));
  auto &display = harness.display_settings;
  display.devices.back().m_info.reset();
  replace_virtual_target();
  EXPECT_EQ(harness.dispatcher.apply_dispatch_count, 1);
}

TEST_F(PhysicalReturnTest, DisabledAfterDispatchIsPrunedAfterSettingsReset) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(self_recover_with_optional_peer(true));
  auto &display = harness.display_settings;
  replace_virtual_target();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  auto request = harness.dispatcher.apply_request;
  request.refresh_settings_baseline = true;  // Isolate pruning from cache refresh.
  display.on_staged_reset = [&] { mark_peer_inactive(); };
  const auto result = apply.run(request, harness.cancellation.token());
  ASSERT_EQ(result.status, ApplyStatus::Ok);
  EXPECT_EQ(display.topology, (ActiveTopology {{"virtual_replacement"}, {"physical_a"}, {"physical_b"}}));
  EXPECT_FALSE(display.devices.back().m_info);
}

TEST_F(PhysicalReturnTest, StillActiveAfterDispatchIsRetained) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(self_recover_with_optional_peer(true));
  replace_virtual_target();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  const auto result = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  ASSERT_EQ(result.status, ApplyStatus::Ok);
  EXPECT_EQ(harness.display_settings.topology,
            (ActiveTopology {{"virtual_replacement"}, {"physical_a"}, {"physical_b"}, {"optional_peer"}}));
}

TEST_F(PhysicalReturnTest, RetriesPrimaryBeforeRepairingVirtualSettings) {
  check_primary_read_failure(false, 1);
}

TEST_F(PhysicalReturnTest, RetriesPrimaryAfterVirtualModeWrite) {
  check_primary_read_failure(true, 1);
}

TEST_F(PhysicalReturnTest, PersistentUnknownPrimaryBeforeWriteKeepsRecoveredLayout) {
  check_primary_read_failure(false, 2);
}

TEST_F(PhysicalReturnTest, PersistentUnknownPrimaryAfterModeKeepsRecoveredLayout) {
  check_primary_read_failure(true, 2);
}

TEST_F(PhysicalReturnTest, OwnerLossStopsPrimaryRetryBeforeModeWrite) {
  ASSERT_NO_FATAL_FAILURE(queue_virtual_settings_repair());
  auto &display = harness.display_settings;
  display.unavailable_primary_reads = 2;
  display.on_unavailable_primary = [&] { ping(false); };
  const auto result = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  EXPECT_EQ(display.unavailable_primary_reads, 1);
  EXPECT_FALSE(result.display_may_have_changed);
  EXPECT_EQ(display.mode_writes, 0);
  EXPECT_EQ(display.primary_writes, 0);
  EXPECT_EQ(display.hdr_writes, 0);
}

TEST_F(PhysicalReturnTest, RestoresIncidentalPeerReactivatedAfterDiscovery) {
  ASSERT_NO_FATAL_FAILURE(self_recover_with_optional_peer(true));
  mark_peer_inactive();
  replace_virtual_target();
  auto &display = harness.display_settings;
  display.devices.back().m_info.emplace();
  display.devices.back().m_device_id = "OPTIONAL_PEER";
  display.topology.push_back({"OPTIONAL_PEER"});
  expect_replacement_stages({{"virtual_replacement"}, {"physical_a"}, {"physical_b"}, {"OPTIONAL_PEER"}});
}

TEST_F(PhysicalReturnTest, IncidentalCloneBecomesIndependentBeforeStaging) {
  ASSERT_NO_FATAL_FAILURE(self_recover_with_optional_peer(true, true));
  replace_virtual_target();
  auto &display = harness.display_settings;
  display.on_staged_reset = [&] {
    display.topology[1].pop_back();
    display.topology.push_back({"optional_peer"});
  };
  expect_replacement_stages({{"virtual_replacement"}, {"physical_a"}, {"physical_b"}, {"optional_peer"}});
}

TEST_F(PhysicalReturnTest, IncidentalCloneStillMirrorsPhysicalPeer) {
  ASSERT_NO_FATAL_FAILURE(self_recover_with_optional_peer(true, true));
  replace_virtual_target();
  expect_replacement_stages({{"virtual_replacement"}, {"physical_a", "optional_peer"}, {"physical_b"}});
}

TEST_F(PhysicalReturnTest, ReplacementConfirmsUnpluggedRequiredMonitorWithoutIncidentalPeers) {
  check_unplugged_replacement(false);
}

TEST_F(PhysicalReturnTest, WorkerConfirmsUnplugAfterUnavailableObservation) {
  check_unplugged_replacement(true);
}

TEST_F(PhysicalReturnTest, ReplacementKeepsConnectedInactiveRequiredMonitor) {
  ASSERT_NO_FATAL_FAILURE(self_recover_with_optional_peer(false));
  mark_peer_inactive();
  replace_virtual_target();
  expect_replacement_stages({{"virtual_replacement"}, {"physical_a"}, {"physical_b"}});
}

TEST_F(PhysicalReturnTest, ReplacementRejectsUnconfirmedDisconnection) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(self_recover_with_optional_peer(false));
  auto &display = harness.display_settings;
  display.devices.pop_back();
  display.topology.pop_back();
  replace_virtual_target();
  int reads = 0;
  display.allow_enumeration = [&] { return ++reads == 1; };
  const auto result = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  EXPECT_EQ(result.status, ApplyStatus::Retryable);
  EXPECT_FALSE(result.display_may_have_changed);
  EXPECT_EQ(display.apply_topology_calls, 1);
  EXPECT_EQ(display.last_configured_device, "virtual_current");
}

TEST_F(PhysicalReturnTest, WorkerRetriesUnknownWithInactivePeer) {
  check_worker_retry(false);
}

TEST_F(PhysicalReturnTest, WorkerRetriesUnknownWithActivePeer) {
  check_worker_retry(true);
}

TEST_F(PhysicalReturnTest, WorkerRejectsPersistentDisagreementAfterReset) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(self_recover_with_optional_peer(true));
  replace_virtual_target();
  auto &display = harness.display_settings;
  display.on_staged_reset = [&] { display.devices.back().m_info.reset(); };
  int reads = 0;
  display.allow_enumeration = [&] {
    ++reads;
    return true;
  };
  const auto result = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  EXPECT_EQ(reads, 2);
  EXPECT_EQ(result.status, ApplyStatus::Retryable);
  EXPECT_FALSE(result.display_may_have_changed);
  EXPECT_EQ(display.apply_topology_calls, 1);
  EXPECT_EQ(display.last_configured_device, "virtual_current");
}

TEST_F(PhysicalReturnTest, WorkerDoesNotRetryPastReplacementDeadline) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(self_recover_with_optional_peer(true));
  replace_virtual_target();
  auto &display = harness.display_settings;
  int reads = 0;
  display.allow_enumeration = [&] {
    ++reads;
    harness.clock.advance(std::chrono::seconds(8));
    return false;
  };
  const auto result = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  EXPECT_EQ(reads, 1);
  EXPECT_EQ(result.status, ApplyStatus::Fatal);
  EXPECT_FALSE(result.display_may_have_changed);
  EXPECT_EQ(display.last_configured_device, "virtual_current");
}

TEST_F(PhysicalReturnTest, FailedPhysicalStageCannotBecomeReplacementTopology) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(start_session(Prep::EnsurePrimary, true, true, std::chrono::seconds(1)));
  notify_return();
  ASSERT_FALSE(finish_verification());
  harness.display_settings.topology_status = ApplyStatus::VerificationFailed;
  const auto result = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  ASSERT_EQ(result.status, ApplyStatus::VerificationFailed);
  EXPECT_FALSE(result.staged_state_prepared);
  harness.dispatcher.apply_completion(result);
  harness.drain_messages();
  replace_virtual_target();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 3);
  EXPECT_EQ(harness.dispatcher.apply_request.topology, (ActiveTopology {{"virtual_replacement"}}));
}

TEST_F(PhysicalReturnTest, QueuedReplacementKeepsLayoutAfterPrimaryRetry) {
  using namespace display_helper::v2;
  ASSERT_NO_FATAL_FAILURE(queue_virtual_settings_repair(Prep::EnsurePrimary, std::chrono::seconds(1)));
  auto &display = harness.display_settings;
  display.live_primary = "physical_a";
  display.unavailable_primary_reads = 1;
  const auto result = apply.run(harness.dispatcher.apply_request, harness.cancellation.token());
  ASSERT_EQ(result.status, ApplyStatus::Ok);
  replace_virtual_target();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 2);
  harness.dispatcher.apply_completion(result);
  harness.drain_messages();
  ASSERT_EQ(harness.dispatcher.apply_dispatch_count, 3);
  EXPECT_EQ(harness.dispatcher.apply_request.topology,
            (ActiveTopology {{"virtual_replacement"}, {"physical_a"}, {"physical_b"}}));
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
  request.configuration->m_device_prep = display_device::SingleDisplayConfiguration::DevicePreparation::EnsurePrimary;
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
    using Prep = display_device::SingleDisplayConfiguration::DevicePreparation;
    request.configuration->m_device_prep = policy == "exclusive" ? Prep::EnsureOnlyDisplay : Prep::EnsurePrimary;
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
  request.configuration->m_device_prep = display_device::SingleDisplayConfiguration::DevicePreparation::EnsurePrimary;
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
  EXPECT_FALSE(harness.snapshot_ledger.present_physical_restore_baseline_devices(true, {}));

  harness.display_settings.query_display_config_unavailable = false;
  harness.display_settings.path_mapping_incomplete = true;
  harness.display_settings.devices.clear();
  harness.add_inactive_device("physical_a");
  EXPECT_FALSE(harness.display_settings.enumerate(display_device::DeviceEnumerationDetail::Minimal).empty());
  EXPECT_FALSE(harness.snapshot_ledger.present_physical_restore_baseline_devices(true, {}));

  harness.display_settings.path_mapping_incomplete = false;
  harness.display_settings.devices.clear();
  const auto empty = harness.snapshot_ledger.present_physical_restore_baseline_devices(true, {});
  ASSERT_TRUE(empty);
  EXPECT_TRUE(empty->empty());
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
  request.configuration->m_device_prep = display_device::SingleDisplayConfiguration::DevicePreparation::EnsureActive;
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

TEST(DisplayHelperV2StateMachine, EventLoopUsesGenericTopologyEvidenceOnlyAfterRecoveryWindowExpires) {
  StateMachineHarness harness;
  harness.seed_current_snapshot();
  display_helper::v2::ApplyRequest request;
  request.configuration = display_device::SingleDisplayConfiguration {};

  harness.state_machine.handle_message(display_helper::v2::ApplyCommand {request, harness.cancellation.current_generation()});

  display_helper::v2::ApplyOutcome apply_ok;
  apply_ok.status = display_helper::v2::ApplyStatus::Ok;
  harness.dispatcher.apply_completion(apply_ok);
  harness.drain_messages();
  harness.dispatcher.verification_completion(true);
  harness.drain_messages();

  harness.state_machine.handle_message(display_helper::v2::RevertCommand {harness.cancellation.current_generation()});

  display_helper::v2::RecoveryOutcome recovery_fail;
  recovery_fail.success = false;
  harness.dispatcher.recovery_completion(recovery_fail);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::EventLoop);
  EXPECT_TRUE(harness.state_machine.recovery_armed());

  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DisplayChange,
    harness.cancellation.current_generation()});

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::EventLoop);
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);

  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation()});

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::EventLoop);
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);

  harness.clock.advance(std::chrono::milliseconds(500));
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::PowerResume,
    harness.cancellation.current_generation()});
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);

  harness.clock.advance(std::chrono::milliseconds(500));
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation()});
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);

  harness.clock.advance(std::chrono::seconds(1));
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DisplayChange,
    harness.cancellation.current_generation()});

  // Generic topology evidence cannot erase the bounded backoff while the
  // existing recovery window is still active.
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::EventLoop);
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);

  harness.clock.advance(std::chrono::minutes(2));
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DisplayChange,
    harness.cancellation.current_generation()});

  // Once the bounded primary window is exhausted, a generic topology change
  // is actionable. Monitor power transitions do not always emit a concrete
  // DeviceArrival or PowerResume notification.
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Recovery);
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
}

TEST(DisplayHelperV2StateMachine, HeartbeatTimeoutTriggersRecovery) {
  StateMachineHarness harness;
  harness.seed_current_snapshot();
  harness.state_machine.handle_message(display_helper::v2::RevertCommand {harness.cancellation.current_generation()});

  display_helper::v2::RecoveryOutcome recovery_fail;
  recovery_fail.success = false;
  harness.dispatcher.recovery_completion(recovery_fail);
  harness.drain_messages();

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::EventLoop);

  harness.state_machine.handle_message(display_helper::v2::HelperEventMessage {
    display_helper::v2::HelperEvent::HeartbeatTimeout,
    harness.cancellation.current_generation()});

  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Recovery);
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

  // After the bounded window expires, a generic topology event is fresh
  // evidence and opens one new retry window.
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DisplayChange,
    harness.cancellation.current_generation()});
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, dispatches_after_first + 2);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Recovery);

  harness.dispatcher.recovery_completion(recovery_fail);
  harness.drain_messages();
  harness.clock.advance(std::chrono::minutes(3));
  harness.state_machine.handle_tick();

  // Identity-bearing evidence re-opens an event window and retries immediately.
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {
    display_helper::v2::DisplayEvent::DeviceArrival,
    harness.cancellation.current_generation()});
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, dispatches_after_first + 3);
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Recovery);
}

TEST(DisplayHelperV2StateMachine, DisconnectRearmsAnExhaustedRestoreWindow) {
  StateMachineHarness harness;
  harness.seed_current_snapshot();

  harness.state_machine.handle_message(display_helper::v2::RevertCommand {harness.cancellation.current_generation()});
  display_helper::v2::RecoveryOutcome failed;
  harness.dispatcher.recovery_completion(failed);
  harness.drain_messages();
  ASSERT_EQ(harness.state_machine.state(), display_helper::v2::State::EventLoop);
  ASSERT_EQ(harness.dispatcher.recovery_dispatch_count, 1);

  harness.clock.advance(std::chrono::minutes(3));
  harness.state_machine.handle_tick();
  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 1);

  display_helper::v2::RevertCommand disconnect {harness.cancellation.current_generation()};
  disconnect.from_disconnect = true;
  harness.state_machine.handle_message(disconnect);

  EXPECT_EQ(harness.dispatcher.recovery_dispatch_count, 2);
  EXPECT_EQ(harness.dispatcher.recovery_delay, std::chrono::milliseconds(5000));
  EXPECT_EQ(harness.state_machine.state(), display_helper::v2::State::Recovery);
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
  harness.state_machine.handle_message(display_helper::v2::DisplayEventMessage {display_helper::v2::DisplayEvent::DeviceArrival, harness.cancellation.current_generation()});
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
  ASSERT_EQ(harness.restore_state.golden_pending_session_fallbacks.load(), 1u);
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
