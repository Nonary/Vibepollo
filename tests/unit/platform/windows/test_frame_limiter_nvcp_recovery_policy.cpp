#include <gtest/gtest.h>
#include <src/platform/windows/frame_limiter_nvcp_recovery_policy.h>

namespace policy = platf::frame_limiter_nvcp_recovery_policy;

namespace {
  // FILETIME values as GetProcessTimes reports them (100 ns since 1601).
  constexpr std::uint64_t owner_started = 134'070'000'000'000'000ULL;
  constexpr std::uint64_t other_started = 134'070'360'000'000'000ULL;
}  // namespace

TEST(FrameLimiterNvcpRecoveryPolicy, ReusedPidAfterRebootIsNotTheOwner) {
  // The host crashed mid-stream; after the reboot an unrelated process got its PID.
  EXPECT_FALSE(policy::owner_is_alive(owner_started, other_started));
}

TEST(FrameLimiterNvcpRecoveryPolicy, FileWithoutStartTimeCannotProveALiveOwner) {
  // Files written before owner_start_time existed only carry a PID.
  EXPECT_FALSE(policy::owner_is_alive(std::nullopt, other_started));
}

TEST(FrameLimiterNvcpRecoveryPolicy, SameProcessIsStillTheOwner) {
  EXPECT_TRUE(policy::owner_is_alive(owner_started, owner_started));
}

TEST(FrameLimiterNvcpRecoveryPolicy, ExitedOwnerIsNotAlive) {
  EXPECT_FALSE(policy::owner_is_alive(owner_started, std::nullopt));
  EXPECT_FALSE(policy::owner_is_alive(std::nullopt, std::nullopt));
}
