#include <gtest/gtest.h>
#include <src/platform/windows/failed_revert_policy.h>

namespace policy = display_helper::failed_revert_policy;

namespace {
  constexpr policy::host_state_t idle {};

  policy::request_t final_stream_restore() {
    policy::request_t request;
    request.prefer_golden_if_current_missing = true;
    request.remove_display_after_restore = true;
    return request;
  }

  policy::request_t paused_game_restore() {
    policy::request_t request;
    request.retain_paused_app = true;
    request.paused_app_instance = 7;
    return request;
  }

  policy::request_t disconnect_restore_while_paused() {
    policy::request_t request;
    request.paused_app_instance = 7;
    return request;
  }
}  // namespace

TEST(FailedRevertPolicy, ReplaysTheMissedRevertWithItsOriginalArgumentsOnce) {
  policy::slot_t slot;
  policy::request_t missed;
  missed.prefer_golden_if_current_missing = false;
  missed.override_managed_ownership = true;
  missed.allow_disabled_recovery = true;
  missed.remove_display_after_restore = true;
  slot.remember(missed);
  ASSERT_TRUE(slot.pending());

  const auto replay = slot.replayable(idle);
  ASSERT_TRUE(replay.has_value());
  EXPECT_FALSE(replay->prefer_golden_if_current_missing);
  EXPECT_TRUE(replay->override_managed_ownership);
  EXPECT_TRUE(replay->allow_disabled_recovery);
  EXPECT_FALSE(replay->retain_paused_app);
  EXPECT_TRUE(replay->remove_display_after_restore);

  EXPECT_TRUE(slot.pending());
  slot.clear();  // Delivered by the helper transport.
  EXPECT_FALSE(slot.pending());
  EXPECT_FALSE(slot.replayable(idle).has_value());
}

TEST(FailedRevertPolicy, StreamOrLaunchKeepsTheRevertPending) {
  policy::slot_t slot;
  slot.remember(final_stream_restore());

  policy::host_state_t streaming;
  streaming.stream_active_or_pending = true;
  EXPECT_FALSE(slot.replayable(streaming).has_value());

  policy::host_state_t launching;
  launching.launch_pending = true;
  EXPECT_FALSE(slot.replayable(launching).has_value());

  EXPECT_TRUE(slot.pending());
  EXPECT_TRUE(slot.replayable(idle).has_value());
}

TEST(FailedRevertPolicy, RunningAppBlocksAnEndedStreamRestore) {
  policy::slot_t slot;
  slot.remember(final_stream_restore());

  policy::host_state_t app_running;
  app_running.app_instance = 7;
  EXPECT_FALSE(slot.replayable(app_running).has_value());
  EXPECT_TRUE(slot.pending());
}

TEST(FailedRevertPolicy, PausedGameRestoreReplaysWhileTheGameAwaitsResume) {
  policy::slot_t slot;
  slot.remember(paused_game_restore());

  policy::host_state_t paused;
  paused.app_instance = 7;
  const auto replay = slot.replayable(paused);
  ASSERT_TRUE(replay.has_value());
  EXPECT_TRUE(replay->retain_paused_app);

  slot.remember(paused_game_restore());
  paused.stream_active_or_pending = true;
  EXPECT_FALSE(slot.replayable(paused).has_value());
}

TEST(FailedRevertPolicy, RevertIssuedWhilePausedReplaysWithTheAppStillPaused) {
  policy::slot_t slot;
  slot.remember(disconnect_restore_while_paused());

  policy::host_state_t paused;
  paused.app_instance = 7;
  const auto replay = slot.replayable(paused);
  ASSERT_TRUE(replay.has_value());
  EXPECT_FALSE(replay->retain_paused_app);
  paused.app_instance = 8;
  EXPECT_FALSE(slot.replayable(paused));
  EXPECT_TRUE(slot.replayable(idle));
}

TEST(FailedRevertPolicy, LaterFailureReplacesTheMissedRevert) {
  policy::slot_t slot;
  slot.remember(paused_game_restore());
  auto final = final_stream_restore();
  final.cleanup_generation = 42;
  slot.remember(final);
  const auto replay = slot.replayable(idle);
  ASSERT_TRUE(replay.has_value());
  EXPECT_FALSE(replay->retain_paused_app);
  EXPECT_EQ(replay->paused_app_instance, 0u);
  EXPECT_TRUE(replay->remove_display_after_restore);
  EXPECT_EQ(replay->cleanup_generation, 42u);
}

TEST(FailedRevertPolicy, DisabledAutomationRequiresExplicitRecoveryOrRetiredSession) {
  auto request = final_stream_restore();
  EXPECT_FALSE(request.can_finish_while_disabled());
  request.restores_session = true;
  EXPECT_TRUE(request.can_finish_while_disabled());
  request.restores_session = false;
  request.allow_disabled_recovery = true;
  EXPECT_TRUE(request.can_finish_while_disabled());
}

// The idle DD settings-save path: streaming_will_stop() has already stopped the
// watchdog, and the save's REVERT finds the helper unavailable.
TEST(FailedRevertPolicy, IdleRevertMissedWithNoWatchdogStartsOneThatReplaysIt) {
  policy::slot_t slot;
  std::mutex execution_mutex;
  bool watchdog_running = false;
  bool started_with_lock_held = false;
  int watchdog_starts = 0;

  policy::request_t settings_save;
  settings_save.prefer_golden_if_current_missing = true;
  settings_save.allow_disabled_recovery = true;
  {
    policy::retry_arm_t retry_watchdog {[&] {
      started_with_lock_held = !execution_mutex.try_lock();
      if (!started_with_lock_held) {
        execution_mutex.unlock();
      }
      ++watchdog_starts;
      watchdog_running = true;
    }};
    std::unique_lock execution_lock(execution_mutex);
    slot.remember(settings_save);
    retry_watchdog.arm();
    EXPECT_FALSE(watchdog_running);
  }
  EXPECT_EQ(watchdog_starts, 1);
  EXPECT_FALSE(started_with_lock_held);

  // The new watchdog's tick, once the helper is reachable: the host is still
  // idle, and nothing started a stream.
  ASSERT_TRUE(watchdog_running);
  const auto replay = slot.replayable(idle);
  ASSERT_TRUE(replay.has_value());
  EXPECT_TRUE(replay->prefer_golden_if_current_missing);
  EXPECT_TRUE(replay->allow_disabled_recovery);
  EXPECT_FALSE(replay->retain_paused_app);
  slot.clear();
  EXPECT_FALSE(slot.pending());
}

TEST(FailedRevertPolicy, RevertThatReachesTheHelperStartsNoWatchdog) {
  int watchdog_starts = 0;
  {
    policy::retry_arm_t retry_watchdog {[&] {
      ++watchdog_starts;
    }};
  }
  EXPECT_EQ(watchdog_starts, 0);
}
