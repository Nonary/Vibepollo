#include "src/steam_sync_policy.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <random>
#include <string>

TEST(SteamSync, RepairsManualFallbackCoverWithoutChangingLaunchSettings) {
  nlohmann::json manual = {{"name", "My game"}, {"steam-id", "42"},
                            {"steam-managed", "manual"}, {"cmd", "custom launch"},
                            {"image-path", "./assets/steam.png"}};
  nlohmann::json root = {{"apps", nlohmann::json::array({manual})}};
  platf::steam::game_t game;
  game.app_id = 42;
  game.artwork_client_path = "covers/steam_42.png";
  EXPECT_TRUE(platf::steam::sync::policy::reconcile(root, {game}));
  manual["image-path"] = "covers/steam_42.png";
  manual["steam-artwork-client-path"] = "covers/steam_42.png";
  manual["steam-artwork-client-compatible"] = true;
  EXPECT_EQ(root["apps"][0], manual);
  EXPECT_FALSE(platf::steam::sync::policy::reconcile(root, {game}));
  root["apps"][0]["image-path"] = "custom.png";
  game.artwork_client_path = "covers/new.png";
  EXPECT_FALSE(platf::steam::sync::policy::reconcile(root, {game}));
  EXPECT_EQ(root["apps"][0]["image-path"], "custom.png");
}

TEST(SteamSync, PreservesManualAndPlayniteEntries) {
  nlohmann::json root = {{"apps", nlohmann::json::array({
                                    nlohmann::json {{"name", "Manual"}},
                                    nlohmann::json {{"name", "Playnite"}, {"playnite-id", "x"}},
                                  })}};
  platf::steam::game_t game;
  game.app_id = 10;
  game.name = "Steam Game";
  EXPECT_TRUE(platf::steam::sync::policy::reconcile(root, {game}));
  ASSERT_EQ(root["apps"].size(), 3U);
  EXPECT_EQ(root["apps"][0]["name"], "Manual");
  EXPECT_EQ(root["apps"][1]["name"], "Playnite");
  EXPECT_EQ(root["apps"][2]["steam-id"], "10");
}

TEST(SteamSync, UsesValidDeterministicUuidForSteamEntries) {
  const auto uuid = platf::steam::sync::policy::canonical_steam_app_uuid(42);
  EXPECT_EQ(uuid, "53544541-4d00-5000-8000-00000000002a");
  EXPECT_EQ(platf::steam::sync::policy::canonical_steam_app_uuid(42), uuid);
}

TEST(SteamSync, UpdatesAndRemovesOnlyManagedEntries) {
  nlohmann::json root = {{"apps", nlohmann::json::array({
                                    nlohmann::json {{"name", "Old"}, {"steam-id", "10"}, {"steam-managed", "auto"}},
                                    nlohmann::json {{"name", "Manual same ID"}, {"steam-id", "11"}},
                                  })}};
  platf::steam::game_t game;
  game.app_id = 10;
  game.name = "New";
  EXPECT_TRUE(platf::steam::sync::policy::reconcile(root, {game}));
  ASSERT_EQ(root["apps"].size(), 2U);
  EXPECT_EQ(root["apps"][0]["name"], "New");
  EXPECT_EQ(root["apps"][1]["name"], "Manual same ID");
}

TEST(SteamSync, AdoptsLegacyEntryWithCanonicalSteamUuid) {
  const auto legacy_uuid =
    platf::steam::sync::policy::canonical_steam_app_uuid(1182900);
  nlohmann::json root = {{"apps", nlohmann::json::array({
                                    nlohmann::json {{"name", "Legacy Steam game"},
                                                    {"uuid", legacy_uuid},
                                                    {"cmd", "steam -applaunch 1182900"}},
                                    nlohmann::json {{"name", "Manual same ID"},
                                                    {"steam-id", "1182900"}},
                                  })}};
  platf::steam::game_t game;
  game.app_id = 1182900;
  game.name = "A Plague Tale: Requiem";

  EXPECT_TRUE(platf::steam::sync::policy::reconcile(root, {game}));
  ASSERT_EQ(root["apps"].size(), 2U);
  EXPECT_EQ(root["apps"][0]["steam-id"], "1182900");
  EXPECT_EQ(root["apps"][0]["steam-managed"], "auto");
  EXPECT_EQ(root["apps"][0]["name"], "A Plague Tale: Requiem");
  EXPECT_EQ(root["apps"][1]["name"], "Manual same ID");
  EXPECT_FALSE(root["apps"][1].contains("steam-managed"));
}

TEST(SteamSync, IdenticalManagedEntryDoesNotReportChange) {
  nlohmann::json root = {{"apps", nlohmann::json::array()}};
  platf::steam::game_t game;
  game.app_id = 10;
  game.name = "Same";
  ASSERT_TRUE(platf::steam::sync::policy::reconcile(root, {game}));
  EXPECT_FALSE(platf::steam::sync::policy::reconcile(root, {game}));
}

#ifdef __linux__
TEST(SteamSync, PublishesResolvedDirectCommandAndWorkingDirectory) {
  nlohmann::json root = {{"apps", nlohmann::json::array()}};
  platf::steam::game_t game;
  game.app_id = 42;
  game.name = "Direct";
  game.launch_executable = "/games/Direct/direct";
  game.launch_working_dir = "/games/Direct";
  game.launch_os = "linux";
  game.launch_options = "mangohud %command%";

  ASSERT_TRUE(platf::steam::sync::policy::reconcile(root, {game}));
  ASSERT_EQ(root["apps"].size(), 1U);
  EXPECT_EQ(root["apps"][0]["cmd"],
            "/bin/sh -c 'cd -- '\\''/games/Direct'\\'' || exit $?; mangohud /usr/bin/vibepollo-mangohud --appid 42 -- env SteamAppId=42 SteamGameId=42 "
            "'\\''/games/Direct/direct'\\'''");
  EXPECT_EQ(root["apps"][0]["working-dir"], "/games/Direct");
}
#endif

TEST(SteamSync, FiltersRuntimeByManifestTypeAndExplicitExclusion) {
  platf::steam::game_t game;
  game.app_id = 100;
  game.name = "Game";
  game.app_type = "game";
  platf::steam::game_t runtime;
  runtime.app_id = 101;
  runtime.name = "Runtime";
  runtime.app_type = "Tool";
  platf::steam::game_t excluded;
  excluded.app_id = 102;
  excluded.name = "Excluded";
  const std::vector<config::id_name_t> exclusions {{"102", "Excluded"}};
  const auto filtered = platf::steam::sync::policy::filter_games({game, runtime, excluded}, exclusions);
  ASSERT_EQ(filtered.size(), 1U);
  EXPECT_EQ(filtered[0].app_id, 100U);
}

TEST(SteamSync, FiltersCompatibilityNamesAndCurrentRuntimeIdsUnlessOptedIn) {
  platf::steam::game_t proton;
  proton.app_id = 5000000;
  proton.name = "Proton Future";
  platf::steam::game_t runtime;
  runtime.app_id = 4183110;
  runtime.name = "Steam Linux Runtime 4.0";
  platf::steam::game_t game;
  game.app_id = 42;
  game.name = "A Proton-Themed Game";

  const auto filtered = platf::steam::sync::policy::filter_games({proton, runtime, game}, {});
  ASSERT_EQ(filtered.size(), 1U);
  EXPECT_EQ(filtered[0].app_id, 42U);
  EXPECT_EQ(platf::steam::sync::policy::filter_games({proton, runtime, game}, {}, true).size(), 3U);
}

TEST(SteamSync, SelectsMostRecentInstalledGamesWithinAgeLimit) {
  platf::steam::game_t newest;
  newest.app_id = 10;
  newest.installed = true;
  newest.last_played = 199990;
  auto older = newest;
  older.app_id = 11;
  older.last_played = 199900;
  auto stale = newest;
  stale.app_id = 12;
  stale.last_played = 100;
  auto uninstalled = newest;
  uninstalled.app_id = 13;
  uninstalled.installed = false;
  uninstalled.last_played = 199999;

  const auto selected = platf::steam::sync::policy::select_games(
    {older, uninstalled, stale, newest},
    false,
    2,
    1,
    {},
    false,
    200000
  );
  ASSERT_EQ(selected.size(), 2U);
  EXPECT_EQ(selected[0].app_id, 10U);
  EXPECT_EQ(selected[1].app_id, 11U);
  EXPECT_EQ(platf::steam::sync::policy::select_games({newest}, false, 0, 0, {}, false, 200000).size(), 0U);
}

TEST(SteamSync, RemovesExcludedStaleAutoEntryButPreservesManualEntry) {
  nlohmann::json root = {{"apps", nlohmann::json::array({
                                    nlohmann::json {{"name", "Old auto"}, {"steam-id", "102"}, {"steam-managed", "auto"}},
                                    nlohmann::json {{"name", "Manual"}, {"steam-id", "102"}},
                                  })}};
  const std::vector<config::id_name_t> exclusions {{"102", "Excluded"}};
  EXPECT_TRUE(platf::steam::sync::policy::reconcile(root, {}, false, exclusions));
  ASSERT_EQ(root["apps"].size(), 1U);
  EXPECT_EQ(root["apps"][0]["name"], "Manual");
}

TEST(SteamSync, RecordsArtworkSourceWithoutPretendingJpegIsPng) {
  nlohmann::json root = {{"apps", nlohmann::json::array()}};
  platf::steam::game_t game;
  game.app_id = 103;
  game.name = "Art";
  game.portrait_path = "/tmp/library_600x900.jpg";
  game.artwork_path = game.portrait_path;
  game.artwork_format = "jpg";
  ASSERT_TRUE(platf::steam::sync::policy::reconcile(root, {game}));
  EXPECT_EQ(root["apps"][0]["steam-boxart-path"], "/tmp/library_600x900.jpg");
  EXPECT_FALSE(root["apps"][0].contains("steam-artwork-client-compatible"));
  EXPECT_EQ(root["apps"][0]["image-path"], "./assets/steam.png");
}

TEST(SteamSync, PublishesGeneratedClientArtworkAndPreservesSource) {
  nlohmann::json root = {{"apps", nlohmann::json::array()}};
  platf::steam::game_t game;
  game.app_id = 104;
  game.name = "Art";
  game.artwork_path = "/steam/library.jpg";
  game.artwork_format = "jpg";
  game.artwork_client_path = "/appdata/covers/steam_104.png";
  ASSERT_TRUE(platf::steam::sync::policy::reconcile(root, {game}));
  EXPECT_EQ(root["apps"][0]["steam-artwork-path"], "/steam/library.jpg");
  EXPECT_EQ(root["apps"][0]["steam-artwork-client-path"], "/appdata/covers/steam_104.png");
  EXPECT_TRUE(root["apps"][0]["steam-artwork-client-compatible"]);
  EXPECT_EQ(root["apps"][0]["image-path"], "/appdata/covers/steam_104.png");
}

TEST(SteamSync, FailedArtworkFallsBackWithoutReplacingCustomCover) {
  nlohmann::json root = {{"apps", nlohmann::json::array({nlohmann::json {{"steam-id", "105"}, {"steam-managed", "auto"}, {"image-path", "/custom/cover.png"}, {"steam-artwork-client-path", "/appdata/covers/steam_105.png"}, {"steam-artwork-client-compatible", true}}})}};
  platf::steam::game_t game;
  game.app_id = 105;
  game.name = "Missing art";
  ASSERT_TRUE(platf::steam::sync::policy::reconcile(root, {game}));
  EXPECT_EQ(root["apps"][0]["image-path"], "/custom/cover.png");
  EXPECT_FALSE(root["apps"][0].contains("steam-artwork-client-path"));
  EXPECT_FALSE(root["apps"][0].contains("steam-artwork-client-compatible"));
}

TEST(SteamSync, MigratesLegacySteamUuidAndDeduplicatesManagedEntries) {
  nlohmann::json root = {{"apps", nlohmann::json::array({
                                    nlohmann::json {{"name", "Old copy"}, {"uuid", "STEAM-106"}, {"steam-managed", "auto"}},
                                    nlohmann::json {{"name", "Duplicate copy"}, {"steam-id", "106"}, {"uuid", "STEAM-106"}, {"steam-managed", "auto"}},
                                    nlohmann::json {{"name", "User shortcut"}, {"steam-id", "106"}},
                                  })}};
  platf::steam::game_t game;
  game.app_id = 106;
  game.name = "Current game";

  ASSERT_TRUE(platf::steam::sync::policy::reconcile(root, {game}));
  ASSERT_EQ(root["apps"].size(), 2U);
  EXPECT_EQ(root["apps"][0]["uuid"], platf::steam::sync::policy::canonical_steam_app_uuid(106));
  EXPECT_EQ(root["apps"][0]["steam-id"], "106");
  EXPECT_EQ(root["apps"][0]["name"], "Current game");
  EXPECT_EQ(root["apps"][1]["name"], "User shortcut");
  EXPECT_FALSE(platf::steam::sync::policy::reconcile(root, {game}));
}

TEST(SteamSync, ClearsStaleProviderMetadataButPreservesCustomCover) {
  nlohmann::json root = {{"apps", nlohmann::json::array({nlohmann::json {{"name", "Metadata game"}, {"steam-id", "107"}, {"steam-managed", "auto"}, {"steam-app-type", "game"}, {"steam-install-dir", "/old/install"}, {"steam-library-path", "/old/library"}, {"steam-icon-path", "/old/icon.png"}, {"steam-header-path", "/old/header.jpg"}, {"steam-boxart-path", "/old/box.jpg"}, {"steam-artwork-path", "/old/art.jpg"}, {"steam-artwork-format", "jpg"}, {"steam-artwork-client-path", "/old/generated.png"}, {"steam-artwork-client-compatible", true}, {"image-path", "/old/generated.png"}}})}};
  platf::steam::game_t game;
  game.app_id = 107;
  game.name = "Metadata game";

  ASSERT_TRUE(platf::steam::sync::policy::reconcile(root, {game}));
  const auto &app = root["apps"][0];
  for (const auto *key : {"steam-app-type", "steam-install-dir", "steam-library-path", "steam-icon-path", "steam-header-path", "steam-boxart-path", "steam-artwork-path", "steam-artwork-format", "steam-artwork-client-path", "steam-artwork-client-compatible"}) {
    EXPECT_FALSE(app.contains(key)) << key;
  }
  EXPECT_EQ(app["image-path"], "./assets/steam.png");

  root["apps"][0]["image-path"] = "/user/cover.png";
  root["apps"][0]["steam-artwork-client-path"] = "/old/generated.png";
  root["apps"][0]["steam-artwork-client-compatible"] = true;
  EXPECT_TRUE(platf::steam::sync::policy::reconcile(root, {game}));
  EXPECT_EQ(root["apps"][0]["image-path"], "/user/cover.png");
  EXPECT_FALSE(root["apps"][0].contains("steam-artwork-client-path"));
}

TEST(SteamSync, ExclusionNamesAreCaseInsensitiveForDiscoveryAndStaleEntries) {
  platf::steam::game_t game;
  game.app_id = 108;
  game.name = "Case Sensitive Name";
  const std::vector<config::id_name_t> exclusions {{"", "case sensitive name"}};
  EXPECT_TRUE(platf::steam::sync::policy::filter_games({game}, exclusions).empty());

  nlohmann::json root = {{"apps", nlohmann::json::array({nlohmann::json {{"name", "STALE NAME"}, {"steam-id", "109"}, {"steam-managed", "auto"}}})}};
  const std::vector<config::id_name_t> stale_exclusion {{"", "stale name"}};
  EXPECT_TRUE(platf::steam::sync::policy::reconcile(root, {}, false, stale_exclusion));
  EXPECT_TRUE(root["apps"].empty());
}

TEST(SteamSync, KeepsOneDuplicateStaleEntryWhenRemovalDisabled) {
  nlohmann::json root = {{"apps", nlohmann::json::array({
                                    nlohmann::json {{"name", "Stale one"}, {"steam-id", "110"}, {"steam-managed", "auto"}},
                                    nlohmann::json {{"name", "Stale two"}, {"steam-id", "110"}, {"steam-managed", "auto"}},
                                  })}};
  EXPECT_TRUE(platf::steam::sync::policy::reconcile(root, {}, false));
  ASSERT_EQ(root["apps"].size(), 1U);
  EXPECT_EQ(root["apps"][0]["steam-id"], "110");
  EXPECT_FALSE(platf::steam::sync::policy::reconcile(root, {}, false));
}

TEST(SteamSync, RecentSelectionRotatesWithoutRemovingManualEntries) {
  platf::steam::game_t older, newer, unplayed;
  older.app_id = 1; older.name = "Older"; older.installed = true; older.last_played = 100;
  newer.app_id = 2; newer.name = "Newer"; newer.installed = true; newer.last_played = 200;
  unplayed.app_id = 3; unplayed.name = "Unplayed"; unplayed.installed = true;
  nlohmann::json root = {{"apps", nlohmann::json::array({{{"name", "Manual"}}})}};
  auto reconcile = [&] {
    const auto selected = platf::steam::sync::policy::select_games({older, newer, unplayed}, false, 1, 0);
    return platf::steam::sync::policy::reconcile(root, selected, true, {}, false, "recent");
  };
  EXPECT_TRUE(reconcile());
  ASSERT_EQ(root["apps"].size(), 2);
  EXPECT_EQ(root["apps"][1]["steam-id"], "2");
  older.last_played = 300;
  EXPECT_TRUE(reconcile());
  ASSERT_EQ(root["apps"].size(), 2);
  EXPECT_EQ(root["apps"][0]["name"], "Manual");
  EXPECT_EQ(root["apps"][1]["steam-id"], "1");
  EXPECT_FALSE(reconcile());
  const auto installed = platf::steam::sync::policy::select_games({older, newer, unplayed}, true, 0, 0);
  EXPECT_TRUE(platf::steam::sync::policy::reconcile(root, installed, true, {}, false, "installed"));
  EXPECT_EQ(root["apps"].size(), 4);
}

TEST(SteamSync, RecentLimitAppliesAfterExclusionsAndToolFiltering) {
  platf::steam::game_t excluded, tool, first, second, unplayed;
  excluded.app_id = 1; excluded.installed = true; excluded.last_played = 500;
  tool.app_id = 2; tool.installed = true; tool.app_type = "tool"; tool.last_played = 400;
  first.app_id = 3; first.installed = true; first.last_played = 300;
  second.app_id = 4; second.installed = true; second.last_played = 300;
  unplayed.app_id = 5; unplayed.installed = true;
  const auto selected = platf::steam::sync::policy::select_games(
    {excluded, tool, second, first, unplayed}, false, 1, 0, {{"1", ""}}, false);
  ASSERT_EQ(selected.size(), 1);
  EXPECT_EQ(selected[0].app_id, 3);
}

TEST(SteamSync, StatusCountsMatchRecentSelectionAndIgnoreUninstalledHistory) {
  platf::steam::game_t excluded, tool, first, second, unplayed, uninstalled;
  excluded.app_id = 1; excluded.installed = true; excluded.last_played = 500;
  tool.app_id = 2; tool.installed = true; tool.app_type = "tool"; tool.last_played = 400;
  first.app_id = 3; first.installed = true; first.last_played = 300;
  second.app_id = 4; second.installed = true; second.last_played = 200;
  unplayed.app_id = 5; unplayed.installed = true;
  uninstalled.app_id = 6; uninstalled.installed = false; uninstalled.last_played = 600;
  excluded.name = "Excluded";
  tool.name = "Tool";
  first.name = "First";
  second.name = "Second";
  unplayed.name = "Unplayed";
  uninstalled.name = "Uninstalled";
  const std::vector<platf::steam::game_t> catalog {excluded, tool, first, second, unplayed, uninstalled};
  const std::vector<config::id_name_t> exclusions {{"1", ""}};

  const auto recent = platf::steam::sync::policy::status_counts(catalog, false, 10, 0, exclusions, false, 1000);
  EXPECT_EQ(recent.game_count, 5U);
  EXPECT_EQ(recent.tool_game_count, 1U);
  EXPECT_EQ(recent.excluded_game_count, 1U);
  EXPECT_EQ(recent.selected_game_count, platf::steam::sync::policy::select_games(catalog, false, 10, 0, exclusions, false, 1000).size());
  EXPECT_EQ(recent.selected_game_count, 2U);

  EXPECT_EQ(platf::steam::sync::policy::status_counts(catalog, false, 1, 0, exclusions, false, 1000).selected_game_count, 1U);
  EXPECT_EQ(platf::steam::sync::policy::status_counts(catalog, true, 0, 0, exclusions, false, 1000).selected_game_count, 3U);
}

// Regression: plain discover() misses local play history on Windows.
// Status uses the installed catalog so recent counts match sync.
TEST(SteamSync, StatusCountsSeeLocalPlayHistoryForInstalledGames) {
  namespace fs = std::filesystem;
  const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count() ^ static_cast<long long>(std::random_device {}());
  const auto base = fs::temp_directory_path() / ("vibepollo-steam-status-test-" + std::to_string(nonce));
  std::error_code ec;
  fs::create_directories(base / "steamapps/common/Recent", ec);
  fs::create_directories(base / "steamapps/common/Unplayed", ec);
  fs::create_directories(base / "steamapps/common/Nameless", ec);
  fs::create_directories(base / "userdata/123/config", ec);
  {
    std::ofstream out(base / "steamapps/appmanifest_42.acf");
    out << R"VDF("AppState" { "appid" "42" "name" "Recent" "installdir" "Recent" "StateFlags" "4" })VDF";
  }
  {
    std::ofstream out(base / "steamapps/appmanifest_43.acf");
    out << R"VDF("AppState" { "appid" "43" "name" "Unplayed" "installdir" "Unplayed" "StateFlags" "4" })VDF";
  }
  {
    std::ofstream out(base / "steamapps/appmanifest_44.acf");
    out << R"VDF("AppState" { "appid" "44" "installdir" "Nameless" "StateFlags" "4" })VDF";
  }
  const auto now = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
  {
    std::ofstream out(base / "userdata/123/config/localconfig.vdf");
    out << R"VDF("UserLocalConfigStore" { "Software" { "Valve" { "Steam" { "apps" {
      "42" { "LastPlayed" ")VDF"
        << (now - 3600) << R"VDF(" "Playtime" "15" }
      "44" { "LastPlayed" ")VDF"
        << (now - 1800) << R"VDF(" "Playtime" "15" }
    } } } } })VDF";
  }

  const auto installed = platf::steam::discover_installed_catalog({base});
  const auto recent = platf::steam::sync::policy::status_counts(installed, false, 10, 30, {}, false, now);
  EXPECT_EQ(recent.game_count, 3U);
  EXPECT_EQ(recent.selected_game_count, 1U);
  const auto all = platf::steam::sync::policy::status_counts(installed, true, 0, 0, {}, false, now);
  EXPECT_EQ(all.game_count, 3U);
  EXPECT_EQ(all.selected_game_count, 2U);
  fs::remove_all(base, ec);
}
