/**
 * @file tests/unit/test_display_helper_v2_topology_transition.cpp
 * @brief Focused regression tests for post-activation topology readiness.
 */
#ifdef _WIN32

#include "../tests_common.h"

#include "src/platform/windows/display_helper_request_policy.h"
#include "src/platform/windows/display_helper_v2/operations.h"

#include <chrono>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {
  using display_helper::v2::ActiveTopology;
  using display_helper::v2::ApplyStatus;
  using display_helper::v2::CancellationSource;
  using display_helper::v2::IDisplaySettings;
  using display_helper::v2::IClock;
  using display_helper::v2::RestoreScheduler;
  using display_helper::v2::TopologyTransition;

  class FakeClock final : public IClock {
  public:
    std::chrono::steady_clock::time_point now() override {
      return now_;
    }

    void sleep_for(std::chrono::milliseconds duration) override {
      now_ += duration;
    }

  private:
    std::chrono::steady_clock::time_point now_ {};
  };

  display_device::EnumeratedDevice make_active_device(const std::string &device_id) {
    display_device::EnumeratedDevice device;
    device.m_device_id = device_id;
    device.m_info = display_device::EnumeratedDevice::Info {};
    return device;
  }

  class FakeDisplaySettings final : public IDisplaySettings {
  public:
    ApplyStatus apply(const display_device::SingleDisplayConfiguration &, const std::function<bool()> &) override {
      return ApplyStatus::Ok;
    }

    ApplyStatus apply_topology(const ActiveTopology &, const std::function<bool()> &) override {
      ++apply_topology_calls;
      events.push_back("apply_topology");
      current_topology = topology_after_apply;
      return topology_status;
    }

    display_device::EnumeratedDeviceList enumerate(display_device::DeviceEnumerationDetail) override {
      ++enumerate_calls;
      events.push_back("enumerate");
      return devices;
    }

    ActiveTopology capture_topology() override {
      return current_topology;
    }

    bool validate_topology(const ActiveTopology &) override {
      return true;
    }

    display_device::DisplaySettingsSnapshot capture_snapshot() override {
      return {};
    }

    bool apply_snapshot(const display_device::DisplaySettingsSnapshot &) override {
      return true;
    }

    bool snapshot_matches_current(const display_device::DisplaySettingsSnapshot &) override {
      return true;
    }

    bool configuration_matches(const display_device::SingleDisplayConfiguration &) override {
      return true;
    }

    bool set_display_origin(const std::string &, const display_device::Point &) override {
      return true;
    }

    bool is_topology_same(const ActiveTopology &lhs, const ActiveTopology &rhs) override {
      return lhs == rhs;
    }

    bool recover_display_stack() override {
      ++recover_calls;
      if (topology_after_recovery) {
        topology_after_apply = *topology_after_recovery;
      }
      return true;
    }

    ApplyStatus topology_status = ApplyStatus::Ok;
    ActiveTopology current_topology;
    ActiveTopology topology_after_apply;
    std::optional<ActiveTopology> topology_after_recovery;
    display_device::EnumeratedDeviceList devices;
    int apply_topology_calls = 0;
    int enumerate_calls = 0;
    int recover_calls = 0;
    std::vector<std::string> events;
  };
}  // namespace

TEST(DisplayHelperV2TopologyTransition, BuildsCompleteTopologyOnlyWhenPreparationIsEnabled) {
  namespace policy = display_helper_integration::request_policy;
  policy::Input input;
  input.virtual_display = true;
  input.configuration_option = policy::ConfigurationOption::Disabled;
  input.layout = policy::VirtualDisplayLayout::Extended;
  input.target_device_id = "VIRTUAL";
  input.topology_snapshot = {{"PHYSICAL"}};

  const auto disabled = policy::evaluate(input);
  EXPECT_FALSE(disabled.dispatch);
  EXPECT_TRUE(disabled.topology.empty());

  input.configuration_option = policy::ConfigurationOption::EnsureActive;
  const auto enabled = policy::evaluate(input);
  ASSERT_TRUE(enabled.dispatch);
  EXPECT_EQ(enabled.topology, (ActiveTopology {{"PHYSICAL"}, {"VIRTUAL"}}));
}

TEST(DisplayHelperV2TopologyTransition, RestoreDoesNotAcceptOsAdjustedPartialSnapshot) {
  FakeClock clock;
  FakeDisplaySettings display;
  display.current_topology = {{"PHYSICAL"}};
  display.topology_after_apply = {{"RESTORED-A"}};
  display.devices = {make_active_device("RESTORED-A")};

  TopologyTransition transition(display, clock);
  CancellationSource cancellation;
  const auto outcome = transition.run(
    {{"RESTORED-A"}, {"RESTORED-B"}},
    cancellation.token());

  EXPECT_EQ(outcome.status, ApplyStatus::Retryable);
  EXPECT_FALSE(outcome.applied_topology.has_value());
  EXPECT_EQ(display.apply_topology_calls, 2);
  EXPECT_EQ(display.recover_calls, 1);
  EXPECT_EQ(display.enumerate_calls, 0);
}

TEST(DisplayHelperV2TopologyTransition, RepeatedFailedRestoresBackOffDisplayStackRecovery) {
  FakeClock clock;
  FakeDisplaySettings display;
  display.current_topology = {{"PHYSICAL"}};
  display.topology_after_apply = {{"PHYSICAL"}};  // Restore never lands.

  TopologyTransition transition(display, clock);
  CancellationSource cancellation;
  const ActiveTopology requested {{"RESTORED"}};

  // Restore retry cycles a few seconds apart, as the recovery loop does.
  for (int cycle = 0; cycle < 3; ++cycle) {
    EXPECT_EQ(transition.run(requested, cancellation.token()).status, ApplyStatus::Retryable);
  }
  EXPECT_EQ(display.recover_calls, 1);

  // After the base cooldown one more recovery is allowed...
  clock.sleep_for(std::chrono::seconds(61));
  EXPECT_EQ(transition.run(requested, cancellation.token()).status, ApplyStatus::Retryable);
  EXPECT_EQ(display.recover_calls, 2);

  // ...but the cooldown has doubled, so the base interval is no longer enough.
  clock.sleep_for(std::chrono::seconds(61));
  EXPECT_EQ(transition.run(requested, cancellation.token()).status, ApplyStatus::Retryable);
  EXPECT_EQ(display.recover_calls, 2);
  clock.sleep_for(std::chrono::seconds(61));
  EXPECT_EQ(transition.run(requested, cancellation.token()).status, ApplyStatus::Retryable);
  EXPECT_EQ(display.recover_calls, 3);
}

TEST(DisplayHelperV2TopologyTransition, FailedStackRecoveryCooldownCapsAtFifteenMinutes) {
  using namespace std::chrono_literals;
  FakeClock clock;
  FakeDisplaySettings display;
  display.current_topology = display.topology_after_apply = {{"PHYSICAL"}};
  TopologyTransition transition(display, clock);
  CancellationSource cancellation;
  const auto retry = [&] {
    const int previous_attempts = display.apply_topology_calls;
    EXPECT_EQ(transition.run({{"RESTORED"}}, cancellation.token()).status, ApplyStatus::Retryable);
    EXPECT_EQ(display.apply_topology_calls, previous_attempts + 2);
  };

  retry();
  int recoveries = 1;
  for (const auto cooldown : {60s, 120s, 240s, 480s, 900s, 900s}) {
    // Failed transitions take 10.5 seconds each on the fake clock.
    clock.sleep_for(cooldown - 30s);
    retry();
    EXPECT_EQ(display.recover_calls, recoveries);
    clock.sleep_for(10s);
    retry();
    ++recoveries;
    EXPECT_EQ(display.recover_calls, recoveries);
  }
}

TEST(DisplayHelperV2TopologyTransition, FreshPrimaryRestoreAllowsOneStackRecoveryDuringCooldown) {
  FakeClock clock;
  FakeDisplaySettings display;
  display.current_topology = display.topology_after_apply = {{"PHYSICAL"}};
  TopologyTransition transition(display, clock);
  CancellationSource cancellation;
  RestoreScheduler scheduler;

  // Three unproductive recoveries leave a cooldown longer than the next
  // primary restore window.
  for (const auto delay : {std::chrono::seconds(0), std::chrono::seconds(60), std::chrono::seconds(120)}) {
    clock.sleep_for(delay);
    ASSERT_EQ(transition.run({{"OLD"}}, cancellation.token()).status, ApplyStatus::Retryable);
  }
  ASSERT_EQ(display.recover_calls, 3);

  scheduler.arm_primary(clock.now());
  const auto try_restore = [&](const ActiveTopology &requested) {
    return transition.run(requested, cancellation.token(), {}, scheduler.window_id()).status;
  };

  EXPECT_EQ(try_restore({{"NEW"}}), ApplyStatus::Retryable);
  ASSERT_EQ(display.recover_calls, 4);
  EXPECT_EQ(try_restore({{"FALLBACK"}}), ApplyStatus::Retryable);
  EXPECT_EQ(display.recover_calls, 4);

  // The new window grants one exception and preserves the accumulated cooldown.
  scheduler.on_attempt_failed(clock.now());
  clock.sleep_for(std::chrono::seconds(61));
  ASSERT_TRUE(scheduler.should_attempt(clock.now()));
  EXPECT_EQ(try_restore({{"NEW"}}), ApplyStatus::Retryable);
  EXPECT_EQ(display.recover_calls, 4);
}

TEST(DisplayHelperV2TopologyTransition, OneShotDisconnectRestoreRecoversStackDuringCooldown) {
  FakeClock clock;
  FakeDisplaySettings display;
  display.current_topology = display.topology_after_apply = {{"PHYSICAL"}};
  TopologyTransition transition(display, clock);
  CancellationSource cancellation;
  RestoreScheduler scheduler;
  scheduler.arm_primary(clock.now());
  const auto previous_id = scheduler.window_id();
  ASSERT_TRUE(previous_id);
  ASSERT_EQ(transition.run({{"OLD"}}, cancellation.token(), {}, previous_id).status, ApplyStatus::Retryable);
  ASSERT_EQ(display.recover_calls, 1);

  // APPLY disarms the scheduler while the failed restore's cooldown runs.
  scheduler.disarm();
  const auto disconnect_id = scheduler.window_or_one_shot_id();
  EXPECT_NE(disconnect_id, *previous_id);
  EXPECT_FALSE(scheduler.armed());

  // The target becomes active on the next apply only after a stack reset.
  const ActiveTopology requested {{"RESTORED"}};
  display.topology_after_recovery = requested;
  display.devices = {make_active_device("RESTORED")};
  const auto outcome = transition.run(requested, cancellation.token(), {}, disconnect_id);
  EXPECT_EQ(outcome.status, ApplyStatus::Ok);
  ASSERT_TRUE(outcome.applied_topology);
  EXPECT_EQ(*outcome.applied_topology, requested);
  EXPECT_EQ(display.recover_calls, 2);
}

TEST(DisplayHelperV2TopologyTransition, ReopenedEventWindowAllowsOneStackRecoveryDuringCooldown) {
  FakeClock clock;
  FakeDisplaySettings display;
  display.current_topology = display.topology_after_apply = {{"PHYSICAL"}};
  TopologyTransition transition(display, clock);
  CancellationSource cancellation;
  const ActiveTopology requested {{"RESTORED"}};
  RestoreScheduler scheduler;
  scheduler.arm_primary(clock.now());

  ASSERT_EQ(transition.run(requested, cancellation.token()).status, ApplyStatus::Retryable);
  ASSERT_EQ(display.recover_calls, 1);
  clock.sleep_for(std::chrono::seconds(60));
  ASSERT_EQ(transition.run(requested, cancellation.token()).status, ApplyStatus::Retryable);
  ASSERT_EQ(display.recover_calls, 2);

  clock.sleep_for(std::chrono::seconds(40));
  ASSERT_FALSE(scheduler.window_active(clock.now()));
  scheduler.on_display_event(clock.now());
  const auto event_window_id = scheduler.window_id();
  ASSERT_TRUE(event_window_id);
  EXPECT_TRUE(scheduler.window_active(clock.now() + std::chrono::seconds(30)));
  EXPECT_FALSE(scheduler.window_active(clock.now() + std::chrono::milliseconds(30001)));

  clock.sleep_for(std::chrono::seconds(29));
  EXPECT_EQ(transition.run(requested, cancellation.token(), {}, event_window_id).status, ApplyStatus::Retryable);
  EXPECT_FALSE(scheduler.window_active(clock.now()));
  EXPECT_EQ(display.recover_calls, 3);

  // Another snapshot in the same worker and an ordinary retry share the cooldown.
  EXPECT_EQ(transition.run(requested, cancellation.token(), {}, event_window_id).status, ApplyStatus::Retryable);
  EXPECT_EQ(transition.run(requested, cancellation.token()).status, ApplyStatus::Retryable);
  EXPECT_EQ(display.recover_calls, 3);

  scheduler.on_display_event(clock.now());
  EXPECT_EQ(transition.run(requested, cancellation.token(), {}, scheduler.window_id()).status, ApplyStatus::Retryable);
  EXPECT_EQ(display.recover_calls, 4);
}

TEST(DisplayHelperV2TopologyTransition, SuccessfulTransitionResetsDisplayStackRecoveryBackoff) {
  FakeClock clock;
  FakeDisplaySettings display;
  display.current_topology = {{"PHYSICAL"}};
  display.topology_after_apply = {{"PHYSICAL"}};

  TopologyTransition transition(display, clock);
  CancellationSource cancellation;
  EXPECT_EQ(transition.run({{"RESTORED"}}, cancellation.token()).status, ApplyStatus::Retryable);
  EXPECT_EQ(display.recover_calls, 1);

  display.topology_after_apply = {{"RESTORED"}};
  display.devices = {make_active_device("RESTORED")};
  EXPECT_EQ(transition.run({{"RESTORED"}}, cancellation.token()).status, ApplyStatus::Ok);

  // A later, unrelated failure gets a fresh recovery immediately.
  display.topology_after_apply = {{"RESTORED"}};
  display.devices.clear();
  EXPECT_EQ(transition.run({{"OTHER"}}, cancellation.token()).status, ApplyStatus::Retryable);
  EXPECT_EQ(display.recover_calls, 2);
}

TEST(DisplayHelperV2TopologyTransition, CancellationAtMutationBoundaryStopsBeforeApply) {
  FakeClock clock;
  FakeDisplaySettings display;
  display.current_topology = {{"PHYSICAL"}};
  display.topology_after_apply = {{"VIRTUAL"}};

  TopologyTransition transition(display, clock);
  CancellationSource cancellation;
  const auto outcome = transition.run(
    {{"VIRTUAL"}},
    cancellation.token(),
    [&cancellation] {
      cancellation.cancel();
      return true;
    });

  EXPECT_EQ(outcome.status, ApplyStatus::Fatal);
  EXPECT_FALSE(outcome.applied_topology.has_value());
  EXPECT_TRUE(outcome.durable_recovery_armed);
  EXPECT_FALSE(outcome.display_may_have_changed);
  EXPECT_EQ(display.apply_topology_calls, 0);
}

#endif  // _WIN32
