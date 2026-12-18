#include "src/steam_process_tracker.h"
#include "src/steam_big_picture_policy.h"

#include <gtest/gtest.h>

#include <map>
#include <vector>

#ifdef _WIN32
  #include <windows.h>
#elif defined(__linux__)
  #include <unistd.h>
#endif

namespace lifecycle = platf::steam::lifecycle;

namespace {

  lifecycle::process_info process(std::uint64_t pid, std::uint64_t parent,
                                  const char *exe, const char *cwd = "",
                                  std::vector<std::string> command_line = {}) {
    lifecycle::process_info result;
    result.pid = pid;
    result.parent_pid = parent;
    result.executable = exe;
    result.cwd = cwd;
    result.command_line = std::move(command_line);
    return result;
  }

  lifecycle::process_snapshot snapshot(std::initializer_list<lifecycle::process_info> entries) {
    lifecycle::process_snapshot result;
    for (const auto &entry : entries) {
      result.processes.emplace(entry.pid, entry);
    }
    return result;
  }

  lifecycle::process_info steam_process(std::uint64_t pid, std::uint64_t parent,
                                       const char *exe, std::uint32_t app_id) {
    auto result = process(pid, parent, exe);
    result.steam_app_id = app_id;
    result.start_time_ticks = pid * 100;
    return result;
  }

  class empty_snapshot_provider final : public lifecycle::process_snapshot_provider {
  public:
    std::optional<lifecycle::process_snapshot> snapshot() override {
      return lifecycle::process_snapshot {};
    }
  };

  struct fake_snapshot_provider final : lifecycle::process_snapshot_provider {
    std::vector<std::optional<lifecycle::process_snapshot>> snapshots;
    std::optional<lifecycle::process_snapshot> snapshot() override {
      auto next = snapshots.front();
      snapshots.erase(snapshots.begin());
      return next;
    }
  };

  class fake_controller final : public lifecycle::process_controller {
  public:
    std::map<lifecycle::process_id_t, bool> living;
    std::vector<std::pair<lifecycle::process_id_t, lifecycle::signal_kind>> signals;
    bool identity_ok = true;
    bool exits_on_term = false;

    bool signal(lifecycle::process_id_t pid, lifecycle::signal_kind kind) override {
      signals.emplace_back(pid, kind);
      if (kind == lifecycle::signal_kind::kill || exits_on_term) {
        living[pid] = false;
      }
      return true;
    }
    bool alive(lifecycle::process_id_t pid) override { return living[pid]; }
    bool identity_matches(lifecycle::process_id_t, const lifecycle::process_info &) override {
      return identity_ok;
    }
    void sleep_for(std::chrono::milliseconds) override {
      // A fake process ignores TERM, causing the bounded KILL path to run
      // without making the unit test wait for real time.
    }
  };

}  // namespace

TEST(SteamBigPicture, ExistingGamesAndTheirLaterChildrenAreExcluded) {
  const auto before = snapshot({steam_process(10, 1, "/games/old/game", 41), process(2, 1, "/usr/bin/steam")});
  const auto after = snapshot({steam_process(10, 1, "/games/old/game", 41),
                              steam_process(11, 10, "/games/old/renderer", 41),
                              steam_process(20, 2, "/games/new/game", 42),
                              steam_process(21, 20, "/usr/bin/steamwebhelper", 42),
                              steam_process(22, 20, "/outside/renderer", 42),
                              process(30, 1, "/unrelated/game")});
  const auto tree = lifecycle::big_picture_tree(before, after);
  ASSERT_EQ(tree.processes.size(), 2U);
  EXPECT_TRUE(tree.processes.contains(20));
  EXPECT_TRUE(tree.processes.contains(22));
}

TEST(SteamBigPicture, IncompleteBaselineDisablesCleanup) {
  auto before = snapshot({});
  before.complete = false;
  EXPECT_TRUE(lifecycle::big_picture_tree(before, snapshot({steam_process(20, 1, "/game", 42)})).empty());
}

TEST(SteamBigPicture, WatermarkCleansNewGamesWhenBaselineIsIncomplete) {
  auto before = snapshot({});
  before.complete = false;
  const auto after = snapshot({steam_process(20, 1, "/game", 42)});
  EXPECT_TRUE(lifecycle::big_picture_tree(before, after, 2000).empty());
  ASSERT_EQ(lifecycle::big_picture_tree(before, after, 1999).processes.size(), 1U);
}

TEST(SteamBigPicture, WatermarkExcludesOlderProcessesMissingFromBaseline) {
  const auto before = snapshot({});
  const auto after = snapshot({steam_process(20, 1, "/game", 42)});
  EXPECT_TRUE(lifecycle::big_picture_tree(before, after, 2000).empty());
  EXPECT_TRUE(lifecycle::big_picture_tree(before, after).processes.contains(20));
}

TEST(SteamBigPicture, ParsesOnlyCompleteNumericSteamAppIdEnvironmentEntries) {
  using namespace std::literals;
  EXPECT_EQ(lifecycle::big_picture_app_id("OTHER=42\0SteamAppId=123\0SECRET=ignored\0"sv), 123U);
  EXPECT_EQ(lifecycle::big_picture_app_id("SteamAppId=0\0"sv), 0U);
  EXPECT_EQ(lifecycle::big_picture_app_id("SteamAppId=123"sv), 0U);
  EXPECT_EQ(lifecycle::big_picture_app_id("SteamAppId=123junk\0"sv), 0U);
  EXPECT_EQ(lifecycle::big_picture_app_id("SteamAppId=-1\0"sv), 0U);
  EXPECT_EQ(lifecycle::big_picture_app_id("SteamAppId=4294967296\0"sv), 0U);
  EXPECT_EQ(lifecycle::big_picture_app_id("NotSteamAppId=123\0"sv), 0U);
}

TEST(SteamBigPicture, MultipleGamesShareOneGracePeriodAndProtectSteam) {
  const auto before = snapshot({process(2, 1, "/usr/bin/steam")});
  const auto after = snapshot({process(2, 1, "/usr/bin/steam"),
                              steam_process(20, 2, "/games/one/game", 42),
                              steam_process(30, 2, "/games/two/game", 43)});
  const auto tree = lifecycle::big_picture_tree(before, after);
  fake_controller controller;
  controller.living = {{2, true}, {20, true}, {30, true}};
  const auto result = lifecycle::stop_tree(tree, controller);
  EXPECT_EQ(result.terminate_sent, 2U);
  EXPECT_EQ(result.kill_sent, 2U);
  EXPECT_TRUE(controller.living[2]);
  EXPECT_TRUE(result.complete);
}

TEST(SteamBigPicture, BaselinePidReuseAndExitedGamesAreNotClaimed) {
  const auto before = snapshot({process(20, 1, "/unrelated/program")});
  const auto after = snapshot({steam_process(20, 1, "/games/new/game", 42)});
  EXPECT_TRUE(lifecycle::big_picture_tree(before, after).empty());
  EXPECT_TRUE(lifecycle::big_picture_tree(before, snapshot({})).empty());
}

TEST(SteamBigPicture, CooperativeGameExitsWithoutForceKill) {
  const auto tree = lifecycle::big_picture_tree(snapshot({}), snapshot({steam_process(20, 1, "/game", 42)}));
  fake_controller controller;
  controller.living = {{20, true}};
  controller.exits_on_term = true;
  const auto result = lifecycle::stop_tree(tree, controller);
  EXPECT_EQ(result.terminate_sent, 1U);
  EXPECT_EQ(result.kill_sent, 0U);
  EXPECT_TRUE(result.complete);
}

TEST(SteamBigPicture, MissingProcessIdentityDisablesSignalling) {
  auto game = steam_process(20, 1, "/game", 42);
  game.start_time_ticks = 0;
  EXPECT_TRUE(lifecycle::big_picture_tree(snapshot({}), snapshot({game})).empty());
}

TEST(SteamBigPicture, SharedToolsDoNotClaimExistingGameOrUntaggedProcesses) {
  const auto before = snapshot({steam_process(10, 1, "/games/old/game", 41)});
  const auto after = snapshot({steam_process(20, 1, "/tools/proton/wine", 41),
                              steam_process(30, 1, "/tools/proton/wine", 42),
                              process(40, 1, "/tools/proton/updater")});
  const auto tree = lifecycle::big_picture_tree(before, after);
  ASSERT_EQ(tree.processes.size(), 1U);
  EXPECT_TRUE(tree.processes.contains(30));
}

TEST(SteamProcessTracker, AssociatesOnlyNewInstallProcesses) {
  const auto root = std::filesystem::path("/tmp/steam/library/steamapps/common/Game");
  const auto old_game = process(10, 1, "/tmp/steam/library/steamapps/common/Game/game", root.string().c_str());
  const auto baseline = snapshot({old_game, process(1, 0, "/sbin/init")});
  const auto after = snapshot({old_game, process(1, 0, "/sbin/init"),
                               process(20, 1, "/tmp/steam/library/steamapps/common/Game/game", root.string().c_str())});

  const auto result = lifecycle::associate(baseline, after, root);
  ASSERT_TRUE(result.associated());
  ASSERT_EQ(result.tree.processes.size(), 1U);
  EXPECT_TRUE(result.tree.processes.contains(20));
  EXPECT_FALSE(result.tree.processes.contains(10));
}

TEST(SteamProcessTracker, PathBoundaryDoesNotMatchSiblingDirectory) {
  const auto baseline = lifecycle::process_snapshot {};
  const auto after = snapshot({process(20, 1, "/tmp/steam/library/steamapps/common/Gamepad/game",
                                       "/tmp/steam/library/steamapps/common/Gamepad")});
  const auto result = lifecycle::associate(baseline, after,
                                           "/tmp/steam/library/steamapps/common/Game");
  EXPECT_EQ(result.outcome, lifecycle::association_outcome::untrackable);
  EXPECT_FALSE(lifecycle::path_is_within("/tmp/SteamGame", "/tmp/Steam"));
}

TEST(SteamProcessTracker, ProtectsSteamClientAndExplicitRoot) {
  const auto root = std::filesystem::path("/games/Example");
  const auto steam = process(30, 1, "/usr/lib/steam/steam", root.string().c_str(), {"steam"});
  const auto wrapper = process(31, 1, "/opt/launcher", root.string().c_str());
  const auto baseline = lifecycle::process_snapshot {};
  const auto after = snapshot({steam, wrapper});
  lifecycle::association_options options;
  options.protected_steam_roots = {31};
  const auto result = lifecycle::associate(baseline, after, root, options);
  EXPECT_EQ(result.outcome, lifecycle::association_outcome::untrackable);
  EXPECT_TRUE(lifecycle::is_protected_steam_process(steam));
  EXPECT_TRUE(lifecycle::is_protected_steam_process(wrapper, options));
}

TEST(SteamProcessTracker, ExpandsNewDescendantsOutsideInstallDirectory) {
  const auto root = std::filesystem::path("/games/Example");
  const auto baseline = snapshot({process(1, 0, "/sbin/init")});
  const auto after = snapshot({process(1, 0, "/sbin/init"),
                               process(40, 1, "/games/Example/game", root.string().c_str()),
                               process(41, 40, "/usr/bin/renderer", "/tmp"),
                               process(42, 41, "/usr/bin/child", "/tmp")});
  const auto result = lifecycle::associate(baseline, after, root);
  ASSERT_TRUE(result.associated());
  EXPECT_EQ(result.tree.root_pid, 40U);
  EXPECT_EQ(result.tree.processes.size(), 3U);
  EXPECT_TRUE(result.tree.processes.contains(41));
  EXPECT_TRUE(result.tree.processes.contains(42));
}

TEST(SteamProcessTracker, ProtonCommandLineIsAssociationEvidence) {
  const auto root = std::filesystem::path("/games/Example");
  const auto proton = process(50, 1, "/usr/bin/proton", "/tmp",
                             {"proton", "/games/Example/Game.exe"});
  const auto baseline = lifecycle::process_snapshot {};
  const auto result = lifecycle::associate(baseline, snapshot({proton}), root);
  ASSERT_TRUE(result.associated());
  EXPECT_TRUE(result.tree.processes.contains(50));
}

TEST(SteamProcessTracker, ReportsBaselineOnlyAndUntrackableSeparately) {
  const auto root = std::filesystem::path("/games/Example");
  auto existing = process(60, 1, "/games/Example/game", root.string().c_str());
  existing.start_time_ticks = 100;
  const auto baseline = snapshot({existing});
  EXPECT_EQ(lifecycle::associate(baseline, baseline, root).outcome,
            lifecycle::association_outcome::baseline_only);
  const auto unrelated = snapshot({existing, process(61, 1, "/usr/bin/editor", "/tmp")});
  EXPECT_EQ(lifecycle::associate(baseline, unrelated, root).outcome,
            lifecycle::association_outcome::untrackable);

  auto reused = existing;
  reused.start_time_ticks = 200;
  // A baseline PID with a new start time is a new process, so it is claimed.
  const auto replacement = lifecycle::associate(baseline, snapshot({reused}), root);
  ASSERT_TRUE(replacement.associated());
  EXPECT_TRUE(replacement.tree.processes.contains(60));
}

TEST(SteamProcessTracker, GameGivenAReusedBaselinePidIsAssociated) {
  const auto root = std::filesystem::path("/games/Example");
  auto exited_helper = process(92400, 1, "/usr/bin/helper", "/tmp");
  exited_helper.start_time_ticks = 100;
  auto game = process(92400, 1, "/games/Example/game", root.string().c_str());
  game.start_time_ticks = 200;
  const auto result = lifecycle::associate(snapshot({exited_helper}), snapshot({game}), root);
  ASSERT_TRUE(result.associated());
  EXPECT_TRUE(result.tree.processes.contains(92400));
  EXPECT_EQ(result.detail, "reused baseline PIDs: 92400");
  EXPECT_EQ(lifecycle::describe_tree(result.tree), "root pid=92400; pid=92400 exe=/games/Example/game");
}

TEST(SteamProcessTracker, ReusedBaselinePidDoesNotClaimAnOlderChild) {
  const auto root = std::filesystem::path("/games/Example");
  auto exited_helper = process(92400, 1, "/usr/bin/helper");
  exited_helper.start_time_ticks = 100;
  auto game = process(92400, 1, "/games/Example/game");
  game.start_time_ticks = 200;
  auto older_child = process(92401, 92400, "/usr/bin/old-child");
  older_child.start_time_ticks = 150;
  auto renderer = process(92402, 92400, "/usr/bin/renderer");
  renderer.start_time_ticks = 200;  // A child can start in the same tick.

  const auto after = snapshot({game, older_child, renderer});
  auto provider = std::make_shared<fake_snapshot_provider>();
  provider->snapshots = {snapshot({exited_helper}), after, after};
  lifecycle::tracker tracker {provider};
  ASSERT_TRUE(tracker.begin(root));
  const auto first = tracker.finish();
  ASSERT_TRUE(first.associated());
  EXPECT_FALSE(first.tree.processes.contains(92401));
  EXPECT_TRUE(first.tree.processes.contains(92402));
  const auto second = tracker.finish();
  ASSERT_TRUE(second.associated());
  EXPECT_FALSE(second.tree.processes.contains(92401));

  fake_controller controller;
  controller.living = {{92400, true}, {92401, true}, {92402, true}};
  controller.exits_on_term = true;
  EXPECT_EQ(lifecycle::stop_tree(tracker.tree(), controller).terminate_sent, 2U);
  EXPECT_TRUE(controller.living.at(92401));
}

TEST(SteamProcessTracker, BaselinePidWithoutProofOfReuseStaysExcludedAndIsReported) {
  const auto root = std::filesystem::path("/games/Example");
  auto already_open = process(60, 1, "/games/Example/game", root.string().c_str());
  for (const std::uint64_t baseline_start : {0ULL, 300ULL}) {
    auto before = already_open;
    before.start_time_ticks = baseline_start;
    auto after = already_open;
    after.start_time_ticks = 300;
    const auto result = lifecycle::associate(snapshot({before}), snapshot({after}), root);
    EXPECT_EQ(result.outcome, lifecycle::association_outcome::baseline_only);
    EXPECT_NE(result.detail.find("install-directory processes from before the launch: pid=60 exe="),
              std::string::npos)
      << result.detail;
  }
}

TEST(SteamProcessTracker, UntrackableDetailNamesNewProcessesWithoutAReadablePath) {
  const auto root = std::filesystem::path("/games/Example");
  const auto after = snapshot({process(70, 1, "WellDweller.exe"), process(71, 1, "/usr/bin/editor", "/tmp"),
                               process(72, 1, "steamwebhelper.exe")});
  const auto result = lifecycle::associate({}, after, root);
  EXPECT_EQ(result.outcome, lifecycle::association_outcome::untrackable);
  EXPECT_EQ(result.detail, "new processes without a readable path: pid=70 exe=WellDweller.exe; new processes in all: 3");
  EXPECT_EQ(result.reason.find("WellDweller"), std::string::npos);
}

TEST(SteamProcessTracker, TrackerKeepsTheLastReasonForLogging) {
  const auto root = std::filesystem::path("/games/Example");
  auto provider = std::make_shared<fake_snapshot_provider>();
  const auto unreadable = snapshot({process(1, 0, "/sbin/init"), process(70, 1, "WellDweller.exe")});
  provider->snapshots = {snapshot({process(1, 0, "/sbin/init")}), unreadable, unreadable, std::nullopt};
  lifecycle::tracker tracker {provider};
  ASSERT_TRUE(tracker.begin(root));
  EXPECT_EQ(tracker.baseline_size(), 1U);
  EXPECT_FALSE(tracker.finish().associated());
  EXPECT_EQ(tracker.last_reason(),
            "new processes had no install-directory or compatibility-runtime evidence; "
            "new processes without a readable path: pid=70 exe=WellDweller.exe; new processes in all: 1");
  EXPECT_TRUE(tracker.last_reason_changed());
  // The same state on the next poll is not new.
  EXPECT_FALSE(tracker.finish().associated());
  EXPECT_FALSE(tracker.last_reason_changed());
  EXPECT_FALSE(tracker.finish().associated());
  EXPECT_EQ(tracker.last_reason(), "post-launch process snapshot is unavailable");
  EXPECT_TRUE(tracker.last_reason_changed());
  tracker.clear();
  EXPECT_TRUE(tracker.last_reason().empty());
  EXPECT_FALSE(tracker.last_reason_changed());
}

TEST(SteamProcessTracker, UsesAvailableRecordsFromAnIncompleteProcSnapshot) {
  const auto root = std::filesystem::path("/games/Example");
  const auto baseline = lifecycle::process_snapshot {};
  auto after = snapshot({process(62, 1, "/games/Example/game", root.string().c_str())});
  after.complete = false;  // another /proc entry disappeared during enumeration
  const auto result = lifecycle::associate(baseline, after, root);
  EXPECT_EQ(result.outcome, lifecycle::association_outcome::associated);
  EXPECT_TRUE(result.tree.processes.contains(62));
}

TEST(SteamProcessTracker, GracefullyStopsDescendantsThenKillsOnlyTrackedTree) {
  lifecycle::tracked_tree tree;
  tree.processes.emplace(70, lifecycle::tracked_process {process(70, 1, "/games/game"), false});
  tree.processes.emplace(71, lifecycle::tracked_process {process(71, 70, "/games/child"), false});
  tree.processes.emplace(72, lifecycle::tracked_process {process(72, 1, "/usr/bin/steam"), true});
  fake_controller controller;
  controller.living = {{70, true}, {71, true}, {72, true}, {999, true}};
  lifecycle::stop_options options;
  options.grace_period = std::chrono::milliseconds(0);
  const auto result = lifecycle::stop_tree(tree, controller, options);
  EXPECT_EQ(result.terminate_sent, 2U);
  EXPECT_EQ(result.kill_sent, 2U);
  EXPECT_EQ(result.skipped, 1U);
  ASSERT_EQ(controller.signals.size(), 4U);
  EXPECT_EQ(controller.signals[0].first, 71U);
  EXPECT_EQ(controller.signals[1].first, 70U);
  EXPECT_EQ(controller.signals[2].second, lifecycle::signal_kind::kill);
  EXPECT_EQ(controller.signals[3].second, lifecycle::signal_kind::kill);
  EXPECT_TRUE(controller.living[72]);
  EXPECT_TRUE(controller.living[999]);
}

TEST(SteamProcessTracker, RefusesToSignalWhenPidIdentityChanged) {
  lifecycle::tracked_tree tree;
  tree.processes.emplace(80, lifecycle::tracked_process {process(80, 1, "/games/game"), false});
  fake_controller controller;
  controller.living = {{80, true}};
  controller.identity_ok = false;
  const auto result = lifecycle::stop_tree(tree, controller);
  EXPECT_EQ(result.terminate_sent, 0U);
  EXPECT_EQ(result.kill_sent, 0U);
  EXPECT_EQ(result.skipped, 1U);
  EXPECT_TRUE(controller.signals.empty());
}

#ifdef _WIN32
TEST(SteamProcessTracker, WindowsSnapshotIncludesCurrentProcessIdentity) {
  const auto processes = lifecycle::snapshot_processes();
  ASSERT_TRUE(processes.has_value());
  const auto current = processes->processes.find(GetCurrentProcessId());
  ASSERT_NE(current, processes->processes.end());
  EXPECT_FALSE(current->second.executable.empty());
  EXPECT_NE(current->second.start_time_ticks, 0U);
}
#endif

#ifdef __linux__
TEST(SteamProcessTracker, BaselineDiagnosticsDoNotResolveProcessArgumentSymlinks) {
  const auto root = std::filesystem::path("/games/Example");
  const auto via_alias = process(60, 1, "helper", "", {"/proc/self/root/games/Example/game"});
  const auto direct = process(61, 1, "wrapper", "", {"/games/Example/game"});
  const auto baseline = snapshot({via_alias, direct});
  const auto result = lifecycle::associate(baseline, baseline, root);
  EXPECT_EQ(result.outcome, lifecycle::association_outcome::baseline_only);
  EXPECT_EQ(result.detail, "install-directory processes from before the launch: pid=61 exe=wrapper");
}

TEST(SteamProcessTracker, LinuxSnapshotIncludesCurrentUserProcess) {
  const auto processes = lifecycle::snapshot_processes();
  ASSERT_TRUE(processes.has_value());
  const auto current = processes->processes.find(static_cast<lifecycle::process_id_t>(getpid()));
  ASSERT_NE(current, processes->processes.end());
  EXPECT_NE(current->second.start_time_ticks, 0U);
  EXPECT_TRUE(processes->complete);
}
#endif

TEST(SteamProcessTracker, LaunchPollEndsTheAppWhenTheTrackedGameExits) {
  using lifecycle::launch_poll_action;
  lifecycle::association_result associated;
  associated.outcome = lifecycle::association_outcome::associated;
  lifecycle::association_result gone;
  gone.outcome = lifecycle::association_outcome::baseline_only;
  lifecycle::association_result snapshot_failed;
  snapshot_failed.reason = "post-launch process snapshot is unavailable";

  // Regression: an exit seen after the launch window must end the app, not
  // fall into the "never tracked" detach path that keeps the stream open.
  EXPECT_EQ(lifecycle::decide_launch_poll(true, gone, false), launch_poll_action::game_exited);
  EXPECT_EQ(lifecycle::decide_launch_poll(true, gone, true), launch_poll_action::game_exited);

  EXPECT_EQ(lifecycle::decide_launch_poll(false, associated, true), launch_poll_action::game_running);
  EXPECT_EQ(lifecycle::decide_launch_poll(true, associated, false), launch_poll_action::game_running);
  // A skipped poll or a failed snapshot keeps an associated game running.
  EXPECT_EQ(lifecycle::decide_launch_poll(true, std::nullopt, false), launch_poll_action::game_running);
  EXPECT_EQ(lifecycle::decide_launch_poll(true, snapshot_failed, false), launch_poll_action::game_running);

  EXPECT_EQ(lifecycle::decide_launch_poll(false, gone, true), launch_poll_action::keep_waiting);
  EXPECT_EQ(lifecycle::decide_launch_poll(false, std::nullopt, true), launch_poll_action::keep_waiting);
  EXPECT_EQ(lifecycle::decide_launch_poll(false, gone, false), launch_poll_action::detach);
  EXPECT_EQ(lifecycle::decide_launch_poll(false, snapshot_failed, false), launch_poll_action::detach);
}

TEST(SteamProcessTracker, LaunchPollEndsAfterTrackedGameExitsWithUnrelatedProcesses) {
  using lifecycle::launch_poll_action;
  lifecycle::tracker tracker(std::make_shared<empty_snapshot_provider>());
  ASSERT_TRUE(tracker.begin("/games/Example"));
  EXPECT_FALSE(tracker.has_ever_associated());

  const auto launcher = process(40, 1, "/usr/bin/launcher", "/games/Example");
  auto game = process(41, 40, "/usr/bin/wine", "/tmp", {"wine", "Game.exe"});
  game.start_time_ticks = 100;
  ASSERT_TRUE(tracker.finish(snapshot({launcher, game})).associated());
  ASSERT_TRUE(tracker.has_ever_associated());

  game.parent_pid = 1;
  const auto handoff = tracker.finish(snapshot({game}));
  EXPECT_TRUE(handoff.associated());
  EXPECT_EQ(lifecycle::decide_launch_poll(tracker.has_ever_associated(), handoff, false),
            launch_poll_action::game_running);

  const auto editor = process(42, 1, "/usr/bin/editor", "/tmp");
  auto incomplete = snapshot({editor});
  incomplete.complete = false;
  EXPECT_EQ(lifecycle::decide_launch_poll(true, tracker.finish(incomplete), false),
            launch_poll_action::game_running);

  const bool previously_associated = tracker.has_ever_associated();
  const auto exited = tracker.finish(snapshot({editor}));
  ASSERT_EQ(exited.outcome, lifecycle::association_outcome::untrackable);
  EXPECT_TRUE(tracker.tree().empty());
  EXPECT_EQ(lifecycle::decide_launch_poll(previously_associated, exited, true), launch_poll_action::game_exited);
  EXPECT_EQ(lifecycle::decide_launch_poll(previously_associated, exited, false), launch_poll_action::game_exited);
  EXPECT_TRUE(tracker.has_ever_associated());

  ASSERT_TRUE(tracker.begin("/games/Example"));
  EXPECT_FALSE(tracker.has_ever_associated());
}

TEST(SteamProcessTracker, LaunchPollSurvivesEarlyLauncherHandoff) {
  using lifecycle::launch_poll_action;
  lifecycle::tracker tracker(std::make_shared<empty_snapshot_provider>());

  const auto poll = [&](const lifecycle::process_snapshot &after, bool allow_launcher_handoff, bool launch_window_open) {
    const bool previously_associated = !tracker.tree().empty();
    return lifecycle::decide_launch_poll(previously_associated, tracker.finish(after), launch_window_open, allow_launcher_handoff);
  };

  const auto game = process(41, 1, "/games/Example/game");
  const auto empty = snapshot({});
  auto incomplete = empty;
  incomplete.complete = false;

  const auto launchers = {
    process(40, 1, "/usr/bin/launcher", "/games/Example"),
    process(42, 1, "/games/Example/launcher", "/tmp", {"/games/Example/launcher"}),
    process(43, 1, "/usr/bin/wine", "/tmp", {"wine", "/games/Example/Launcher.exe"}),
  };
  for (const auto &launcher : launchers) {
    SCOPED_TRACE(launcher.pid);
    ASSERT_TRUE(tracker.begin("/games/Example"));
    const auto launching = snapshot({launcher});
    ASSERT_EQ(poll(launching, true, true), launch_poll_action::game_running);
    EXPECT_EQ(poll(incomplete, true, true), launch_poll_action::game_running);
    EXPECT_EQ(poll(empty, true, true), launch_poll_action::keep_waiting);
    EXPECT_EQ(poll(empty, false, true), launch_poll_action::keep_waiting);
    EXPECT_EQ(poll(snapshot({game}), false, true), launch_poll_action::game_running);
    EXPECT_EQ(poll(empty, false, true), launch_poll_action::game_exited);

    ASSERT_TRUE(tracker.begin("/games/Example"));
    ASSERT_EQ(poll(launching, true, true), launch_poll_action::game_running);
    EXPECT_EQ(poll(empty, true, true), launch_poll_action::keep_waiting);
    EXPECT_EQ(poll(empty, false, false), launch_poll_action::detach);

    ASSERT_TRUE(tracker.begin("/games/Example"));
    ASSERT_EQ(poll(launching, false, true), launch_poll_action::game_running);
    EXPECT_EQ(poll(empty, false, true), launch_poll_action::game_exited);
  }
}
