/**
 * @file tests/unit/test_display_helper_v2_topology_transition.cpp
 * @brief Focused regression tests for post-activation topology readiness.
 */
#if defined(_WIN32) || defined(SUNSHINE_TEST_PORTABLE_WINDOWS_TYPES)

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
    std::chrono::steady_clock::time_point now_ {std::chrono::steady_clock::now()};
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
      return true;
    }

    ApplyStatus topology_status = ApplyStatus::Ok;
    ActiveTopology current_topology;
    ActiveTopology topology_after_apply;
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

TEST(DisplayHelperV2TopologyTransition, RepeatedFailuresBackOffStackResetsUntilTopologyIsReady) {
  FakeClock clock;
  FakeDisplaySettings display;
  TopologyTransition transition(display, clock);
  CancellationSource cancellation;
  const auto restore = [&] {
    return transition.run({{"PHYSICAL"}}, cancellation.token()).status;
  };

  // Each failed transition polls for 5s before a possible stack reset.
  // A successful reset call alone is not evidence that the output is ready.
  EXPECT_EQ(restore(), ApplyStatus::Retryable);
  EXPECT_EQ(display.recover_calls, 1);
  int resets = 1;
  // Reset opportunities are 10.5s apart (two 5s polls and a 500ms settle).
  // The first eligible retry at 15s, 30s, 60s and the 60s cap must advance.
  for (const int attempts_until_reset : {2, 3, 6, 6}) {
    for (int attempt = 1; attempt < attempts_until_reset; ++attempt) {
      EXPECT_EQ(restore(), ApplyStatus::Retryable);
      EXPECT_EQ(display.recover_calls, resets);
    }
    EXPECT_EQ(restore(), ApplyStatus::Retryable);
    ++resets;
    EXPECT_EQ(display.recover_calls, resets);
  }

  display.topology_after_apply = {{"PHYSICAL"}};
  display.devices = {make_active_device("PHYSICAL")};
  EXPECT_EQ(restore(), ApplyStatus::Ok);
  EXPECT_EQ(display.recover_calls, resets);
  display.devices.clear();
  EXPECT_EQ(restore(), ApplyStatus::Retryable);
  EXPECT_EQ(display.recover_calls, resets + 1);
  // The next delay must also restart at 15s after success.
  EXPECT_EQ(restore(), ApplyStatus::Retryable);
  EXPECT_EQ(display.recover_calls, resets + 1);
  EXPECT_EQ(restore(), ApplyStatus::Retryable);
  EXPECT_EQ(display.recover_calls, resets + 2);
}

#endif  // _WIN32 || SUNSHINE_TEST_PORTABLE_WINDOWS_TYPES
