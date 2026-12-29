/**
 * @file tests/unit/platform/linux/test_private_display_restore_policy.cpp
 * @brief Tests for Linux private-display restore guards.
 */
#include <array>
#include <gtest/gtest.h>
#include <limits>
#include <map>
#include <nlohmann/json.hpp>
#include <src/input_geometry_policy.h>
#include <src/platform/linux/private_display_encoded_frame.h>
#include <src/platform/linux/private_display_input_geometry.h>
#include <src/platform/linux/private_display_recovery_policy.h>
#include <src/platform/linux/private_display_restore_policy.h>
#include <src/platform/linux/private_display_handoff_policy.h>
#include <src/platform/linux/private_display_snapshot_policy.h>
#include <vector>

namespace policy = platf::linux_private_display::restore_policy;

namespace {
  using json = nlohmann::json;

  json external_desktop() {
    return {{"outputs", {
      {{"name", "eDP-1"}, {"connected", true}, {"enabled", false}, {"rotation", 8}},
      {{"name", "DP-1"}, {"connected", true}, {"enabled", true}, {"currentModeId", "25"},
       {"priority", 1}, {"scale", 1.5}, {"rotation", 1}, {"hdr", true},
       {"pos", {{"x", 0}, {"y", 0}}}, {"size", {{"width", 2560}, {"height", 1440}}}}
    }}};
  }

  json saved_mode_output() {
    auto output = external_desktop()["outputs"][1];
    output["modes"] = {{{"id", "25"}, {"size", {{"width", 2560}, {"height", 1440}}}, {"refreshRate", 60.0}}};
    return output;
  }
}

TEST(LinuxPrivateDisplayRestorePolicy, RestoresWideGamutOnlyForSupportedManagedOutputs) {
  auto saved = external_desktop();
  saved["outputs"][1]["name"] = "Virtual-1";
  saved["outputs"][1]["wcg"] = false;
  auto current = saved;
  current["outputs"][1]["wcg"] = true;
  EXPECT_TRUE(policy::snapshot_matches(saved, current, true));
  EXPECT_FALSE(policy::snapshot_matches(saved, current, true, {"Virtual-1"}));
  current["outputs"][1]["wcg"] = false;
  EXPECT_TRUE(policy::snapshot_matches(saved, current, true, {"Virtual-1"}));
  current["outputs"][1].erase("wcg");
  EXPECT_TRUE(policy::snapshot_matches(saved, current, true, {"Virtual-1"}));
}

TEST(LinuxPrivateDisplayRestorePolicy, SavesDesktopBeforeHotplugCanEnablePanelAndExtendMonitor) {
  auto desktop = external_desktop();
  const auto original = desktop;
  std::optional<json> snapshot;
  ASSERT_TRUE(policy::connect_with_snapshot(snapshot, [&] { return std::make_optional(desktop); }, [&] {
    desktop["outputs"][0]["enabled"] = true;
    desktop["outputs"][1]["pos"]["x"] = 1280;
    return true;
  }));
  ASSERT_TRUE(snapshot);
  EXPECT_EQ(*snapshot, original);
  EXPECT_NE(*snapshot, desktop);
}

TEST(LinuxPrivateDisplayRestorePolicy, ReconnectAndSecondClientKeepFirstSnapshot) {
  std::optional<json> snapshot = external_desktop();
  const auto original = *snapshot;
  int queries = 0;
  int connections = 0;
  for (int attempt = 0; attempt < 2; ++attempt) {
    EXPECT_TRUE(policy::connect_with_snapshot(snapshot, [&]() -> std::optional<json> {
      ++queries;
      return json {{"outputs", json::array()}};
    }, [&] { ++connections; return true; }));
  }
  EXPECT_EQ(queries, 0);
  EXPECT_EQ(connections, 2);
  EXPECT_EQ(*snapshot, original);
}

TEST(LinuxPrivateDisplayRestorePolicy, FailedSnapshotPreventsConnection) {
  std::optional<json> snapshot;
  bool connected = false;
  EXPECT_FALSE(policy::connect_with_snapshot(snapshot, []() -> std::optional<json> {
    return std::nullopt;
  }, [&] { connected = true; return true; }));
  EXPECT_FALSE(connected);
  EXPECT_FALSE(snapshot);
}

TEST(LinuxPrivateDisplayRestorePolicy, FailedConnectionRetainsOriginalForRollback) {
  std::optional<json> snapshot;
  EXPECT_FALSE(policy::connect_with_snapshot(snapshot, [] { return std::make_optional(external_desktop()); }, [] { return false; }));
  ASSERT_TRUE(snapshot);
  EXPECT_EQ(*snapshot, external_desktop());
}

TEST(LinuxPrivateDisplayRestorePolicy, FailedPublicationPreservesOnlyLiveAdmittedConnectorAndBaseline) {
  auto desktop = external_desktop();
  const auto original = desktop;
  std::optional<json> snapshot;
  std::vector<std::string> operations;

  EXPECT_EQ(policy::connect_with_snapshot_and_publication(snapshot, [&] {
    operations.emplace_back("snapshot");
    return std::make_optional(desktop);
  }, [&] {
    operations.emplace_back("connect");
    // Hotplug can load KWin's remembered exclusive streaming topology before
    // KScreen queries succeed. The private connector is already the scanout.
    desktop["outputs"][1]["enabled"] = false;
    desktop["outputs"].push_back({{"name", "Virtual-1"}, {"connected", true}, {"enabled", true}});
    return true;
  }, [&] {
    operations.emplace_back("publication failed");
    return false;
  }), policy::connection_result_e::publication_failed);

  EXPECT_EQ(operations, (std::vector<std::string> {"snapshot", "connect", "publication failed"}));
  ASSERT_TRUE(snapshot);
  EXPECT_EQ(*snapshot, original);
  EXPECT_FALSE(desktop["outputs"][1]["enabled"]);
  EXPECT_TRUE(desktop["outputs"][2]["connected"]);
  EXPECT_TRUE(desktop["outputs"][2]["enabled"]);
}

TEST(LinuxPrivateDisplayRestorePolicy, SnapshotFailurePreventsHotplugAndPublication) {
  std::optional<json> snapshot;
  unsigned connections = 0;
  unsigned publications = 0;
  EXPECT_EQ(policy::connect_with_snapshot_and_publication(snapshot, []() -> std::optional<json> {
    return std::nullopt;
  }, [&] {
    ++connections;
    return true;
  }, [&] {
    ++publications;
    return true;
  }), policy::connection_result_e::failed);
  EXPECT_FALSE(snapshot);
  EXPECT_EQ(connections, 0U);
  EXPECT_EQ(publications, 0U);
}

TEST(LinuxPrivateDisplayRestorePolicy, RejectedConnectionDoesNotWaitForPublicationOrDiscardBaseline) {
  std::optional<json> snapshot;
  unsigned publications = 0;
  EXPECT_EQ(policy::connect_with_snapshot_and_publication(snapshot, [] {
    return std::make_optional(external_desktop());
  }, [] {
    return false;
  }, [&] {
    ++publications;
    return true;
  }), policy::connection_result_e::failed);
  ASSERT_TRUE(snapshot);
  EXPECT_EQ(*snapshot, external_desktop());
  EXPECT_EQ(publications, 0U);
}

TEST(LinuxPrivateDisplayRestorePolicy, PublicationRetryPreservesDesktopFromBeforeAcknowledgedHotplug) {
  std::optional<json> snapshot;
  unsigned snapshots = 0;
  unsigned connections = 0;
  unsigned publications = 0;
  for (unsigned attempt = 0; attempt < 2; ++attempt) {
    EXPECT_EQ(policy::connect_with_snapshot_and_publication(snapshot, [&] {
      ++snapshots;
      return std::make_optional(external_desktop());
    }, [&] {
      ++connections;
      return true;
    }, [&] {
      ++publications;
      return attempt > 0;
    }), attempt > 0 ? policy::connection_result_e::published : policy::connection_result_e::publication_failed);
  }
  EXPECT_EQ(snapshots, 1U);
  EXPECT_EQ(connections, 2U);
  EXPECT_EQ(publications, 2U);
  ASSERT_TRUE(snapshot);
  EXPECT_EQ(*snapshot, external_desktop());
}

TEST(LinuxPrivateDisplayRestorePolicy, MissingDesiredCaptureGuardPreservesPreviousScanout) {
  bool previous_live = true;
  unsigned rechecks = 0;
  EXPECT_FALSE(policy::retire_with_capture_guard(true, []() -> std::optional<std::string> {
    return std::nullopt;
  }, [&](const std::string &) {
    ++rechecks;
    return true;
  }, [] {
    return true;
  }, [&] {
    previous_live = false;
    return true;
  }));
  EXPECT_TRUE(previous_live);
  EXPECT_EQ(rechecks, 0U);
}

TEST(LinuxPrivateDisplayRestorePolicy, CaptureGuardMustBeDesiredConnectedEnabledAndPublished) {
  auto current = external_desktop();
  current["outputs"].push_back({{"name", "Virtual-1"}, {"connected", true}, {"enabled", true}});
  const std::vector<std::string> old_capture {"Virtual-1"};
  EXPECT_FALSE(policy::select_capture_ready_guard(current, {"DP-1"}, old_capture));

  const std::vector<std::string> new_capture {"DP-1"};
  EXPECT_EQ(policy::select_capture_ready_guard(current, {"DP-1"}, new_capture), "DP-1");
  for (const auto &change : {json {{"enabled", false}}, json {{"connected", false}}}) {
    auto unavailable = current;
    unavailable["outputs"][1].update(change);
    EXPECT_FALSE(policy::select_capture_ready_guard(unavailable, {"DP-1"}, new_capture));
  }
  EXPECT_EQ(policy::select_capture_ready_guard(current, {"Virtual-1"}, old_capture), "Virtual-1");
}

TEST(LinuxPrivateDisplayRestorePolicy, PublishedPhysicalOrRetainedPrivateGuardPrecedesRetirement) {
  for (const auto &name : {std::string {"DP-1"}, std::string {"Virtual-2"}}) {
    std::vector<std::string> operations;
    EXPECT_TRUE(policy::retire_with_capture_guard(true, [&] {
      operations.emplace_back("capture guard");
      return std::make_optional(name);
    }, [&](const std::string &guard) {
      EXPECT_EQ(guard, name);
      operations.emplace_back("current guard active");
      return true;
    }, [&] {
      operations.emplace_back("permission");
      return true;
    }, [&] {
      operations.emplace_back("retire previous");
      return true;
    }));
    EXPECT_EQ(operations, (std::vector<std::string> {"permission", "capture guard", "permission",
                                                   "current guard active", "permission", "retire previous"}));
  }
}

TEST(LinuxPrivateDisplayRestorePolicy, WorkingPeerCannotQualifyAClientWithNoCompletedFrame) {
  struct output_t { bool owned_client; bool has_frame; bool managed_connector = false; };
  const auto ready = [](output_t output) { return output.has_frame; };
  EXPECT_FALSE(policy::capture_ready_for_composition(
    std::vector<output_t> {{false, true}, {true, true}, {true, false}}, ready));
  EXPECT_TRUE(policy::capture_ready_for_composition(
    std::vector<output_t> {{false, false}, {true, true}, {true, true}}, ready));
  EXPECT_TRUE(policy::capture_ready_for_composition(
    std::vector<output_t> {{false, false}, {false, true}}, ready));
}

TEST(LinuxPrivateDisplayRestorePolicy, PreexistingNormalGameStillRequiresItsOwnManagedFrame) {
  struct output_t { bool owned_client; bool managed_connector; bool has_frame; };
  const auto ready = [](output_t output) { return output.has_frame; };
  const output_t working_physical {false, false, true};
  const output_t working_monitor {true, true, true};
  const output_t missing_game {false, true, false};
  EXPECT_FALSE(policy::capture_ready_for_composition(std::vector {working_physical, missing_game}, ready));
  EXPECT_FALSE(policy::capture_ready_for_composition(std::vector {working_monitor, missing_game}, ready));
  EXPECT_TRUE(policy::capture_ready_for_composition(
    std::vector {working_monitor, output_t {false, true, true}}, ready));
}

TEST(LinuxPrivateDisplayRestorePolicy, ReturningPhysicalAndExternalOutputsDoNotEnterManagedRetirement) {
  const auto output = [](const char *name, bool is_enabled = true) {
    return json {{"name", name}, {"connected", true}, {"enabled", is_enabled}};
  };
  json current {{"outputs", {output("Virtual-1"), output("DP-3"), output("DP-1", false), output("Virtual-2")}}};
  const std::set<std::string> desired {"Virtual-1"};
  const auto is_reserved = [](const std::string &name) { return name == "Virtual-1" || name == "Virtual-3"; };
  EXPECT_FALSE(policy::composition_has_departing_scanout(current, desired, is_reserved));

  current["outputs"].push_back(output("Virtual-3"));
  EXPECT_TRUE(policy::composition_has_departing_scanout(current, desired, is_reserved));
  current["outputs"].back()["enabled"] = false;
  EXPECT_FALSE(policy::composition_has_departing_scanout(current, desired, is_reserved));
}

TEST(LinuxPrivateDisplayRestorePolicy, ReservedDisconnectRequiresCurrentMembershipIdentityAndDisappearance) {
  for (const bool managed : {false, true}) {
    for (const bool exact : {false, true}) {
      for (const bool disappeared : {false, true}) {
        int disconnects = 0;
        EXPECT_EQ(policy::disconnect_reserved_connector(
                    [&] { return managed; }, [&] { return exact; },
                    [&] { ++disconnects; return true; }, [&] { return disappeared; }),
                  managed && exact && disappeared);
        EXPECT_EQ(disconnects, managed && exact ? 1 : 0);
      }
    }
  }
}

TEST(LinuxPrivateDisplayRestorePolicy, RevalidatesThePreviouslyQualifiedModeAndFrame) {
  const json qualified {{"connected", true}, {"enabled", true}, {"currentModeId", "1080p"},
                        {"size", {{"width", 1920}, {"height", 1080}}}};
  auto drifted = qualified;
  drifted["size"]["width"] = 1280;
  EXPECT_FALSE(policy::retirement_survivor_ready(qualified, drifted, [] { return true; }));
  EXPECT_FALSE(policy::retirement_survivor_ready(qualified, qualified, [] { return false; }));
  EXPECT_TRUE(policy::retirement_survivor_ready(qualified, qualified, [] { return true; }));
}

TEST(LinuxPrivateDisplayRestorePolicy, RejectsChangedScanoutEvenWithTheSamePublishedModeId) {
  auto qualified = saved_mode_output();
  qualified["wcg"] = true;
  for (const auto &property : {"hdr", "wcg", "scale", "pixels", "refresh"}) {
    SCOPED_TRACE(property);
    auto peer = qualified;
    const std::string field {property};
    if (field == "pixels") peer["modes"][0]["size"]["width"] = 1280;
    else if (field == "refresh") peer["modes"][0]["refreshRate"] = 30.0;
    else if (field == "scale") peer["scale"] = 1.0;
    else peer[field] = false;
    EXPECT_FALSE(policy::retirement_survivor_ready(qualified, peer, [] { return true; }));
  }
  auto updated = qualified;
  updated["modes"].push_back({{"id", "unused"}});
  EXPECT_TRUE(policy::retirement_survivor_ready(qualified, updated, [] { return true; }));
}

TEST(LinuxPrivateDisplayRestorePolicy, RequiresAFrameBeforeRetirementAndAgainAfterModeset) {
  for (bool before : {false, true}) {
    for (bool after : {false, true}) {
      std::vector<std::string> observations;
      const auto result = policy::retire_after_frame(true,
        [&] { observations.emplace_back("target frame"); return before; },
        [] { return true; },
        [&] { observations.emplace_back("retirement"); return true; },
        [&] { observations.emplace_back("target rebound"); return after; });
      if (!before) {
        EXPECT_EQ(result, policy::retirement_e::no_frame);
        EXPECT_EQ(observations, (std::vector<std::string> {"target frame"}));
      } else {
        EXPECT_EQ(result, after ? policy::retirement_e::verified : policy::retirement_e::capture_lost);
        EXPECT_EQ(observations, (std::vector<std::string> {"target frame", "retirement", "target rebound"}));
      }
    }
  }
}

TEST(LinuxPrivateDisplayRestorePolicy, GuardLostAfterPublicationCannotRetirePreviousScanout) {
  bool previous_live = true;
  EXPECT_FALSE(policy::retire_with_capture_guard(true, [] {
    return std::make_optional(std::string {"DP-1"});
  }, [](const std::string &) {
    // Capture registry publication alone cannot authorize retirement if the
    // immediate KScreen recheck reports a disconnected or disabled output.
    return false;
  }, [] {
    return true;
  }, [&] {
    previous_live = false;
    return true;
  }));
  EXPECT_TRUE(previous_live);
}

TEST(LinuxPrivateDisplayRestorePolicy, CancellationDuringGuardRecheckPreservesPreviousScanout) {
  bool permitted = true;
  bool previous_live = true;
  EXPECT_FALSE(policy::retire_with_capture_guard(true, [] {
    return std::make_optional(std::string {"DP-1"});
  }, [&](const std::string &) {
    permitted = false;
    return true;
  }, [&] {
    return permitted;
  }, [&] {
    previous_live = false;
    return true;
  }));
  EXPECT_TRUE(previous_live);
}

TEST(LinuxPrivateDisplayRestorePolicy, CancellationBeforeGuardSelectionSkipsQueriesAndRetirement) {
  unsigned probes = 0;
  unsigned retirements = 0;
  EXPECT_FALSE(policy::retire_with_capture_guard(true, [&] {
    ++probes;
    return std::make_optional(std::string {"DP-1"});
  }, [&](const std::string &) {
    ++probes;
    return true;
  }, [] {
    return false;
  }, [&] {
    ++retirements;
    return true;
  }));
  EXPECT_EQ(probes, 0U);
  EXPECT_EQ(retirements, 0U);
}

TEST(LinuxPrivateDisplayRestorePolicy, InactiveRetirementSkipsCaptureAndGuardProbes) {
  unsigned probes = 0;
  unsigned retirements = 0;
  EXPECT_TRUE(policy::retire_with_capture_guard(false, [&] {
    ++probes;
    return std::make_optional(std::string {"DP-1"});
  }, [&](const std::string &) {
    ++probes;
    return true;
  }, [] {
    return true;
  }, [&] {
    ++retirements;
    return true;
  }));
  EXPECT_EQ(probes, 0U);
  EXPECT_EQ(retirements, 1U);
}

TEST(LinuxPrivateDisplayRestorePolicy, EqualModeIdentifierStillRequiresSavedResolution) {
  const auto snapshot = external_desktop();
  auto current = snapshot;
  current["outputs"][1]["size"] = {{"width", 1280}, {"height", 720}};
  EXPECT_FALSE(policy::snapshot_matches(snapshot, current));
  EXPECT_FALSE(policy::snapshot_matches(snapshot, current, true));
}

TEST(LinuxPrivateDisplayRestorePolicy, EqualModeIdentifierStillRequiresKnownSavedRefresh) {
  auto snapshot = external_desktop();
  snapshot["outputs"][1]["modes"] = {{{"id", "25"}, {"refreshRate", 60.0}}};
  auto current = snapshot;
  current["outputs"][1]["modes"][0]["refreshRate"] = 30.0;
  EXPECT_FALSE(policy::snapshot_matches(snapshot, current));
  EXPECT_FALSE(policy::snapshot_matches(snapshot, current, true));
}

TEST(LinuxPrivateDisplayRestorePolicy, KnownSavedRefreshCannotBeVerifiedFromMissingCurrentMetadata) {
  auto snapshot = external_desktop();
  snapshot["outputs"][1]["modes"] = {{{"id", "25"}, {"refreshRate", 60.0}}};
  auto current = snapshot;
  current["outputs"][1].erase("modes");
  EXPECT_FALSE(policy::snapshot_matches(snapshot, current));
  EXPECT_FALSE(policy::snapshot_matches(snapshot, current, true));
}

TEST(LinuxPrivateDisplayRestorePolicy, DifferentModeIdentifiersAcceptEquivalentKnownResolutionAndRefresh) {
  auto snapshot = external_desktop();
  snapshot["outputs"][1]["modes"] = {{{"id", "25"}, {"refreshRate", 60.0}}};
  auto current = snapshot;
  current["outputs"][1]["currentModeId"] = "replacement";
  current["outputs"][1]["modes"] = {{{"id", "replacement"}, {"refreshRate", 60.01}}};
  EXPECT_TRUE(policy::snapshot_matches(snapshot, current));
  EXPECT_TRUE(policy::snapshot_matches(snapshot, current, true));
}

TEST(LinuxPrivateDisplayRestorePolicy, IncompleteSavedModeMetadataRequiresIdentifierAndAvailableConstraints) {
  auto snapshot = external_desktop();
  auto current = snapshot;
  EXPECT_TRUE(policy::snapshot_matches(snapshot, current, true));
  current["outputs"][1]["currentModeId"] = "replacement";
  // Equal sizes with unknown refresh do not establish equivalent modes.
  EXPECT_FALSE(policy::snapshot_matches(snapshot, current, true));

  snapshot["outputs"][1].erase("size");
  current = snapshot;
  current["outputs"][1]["size"] = {{"width", 1280}, {"height", 720}};
  current["outputs"][1]["modes"] = {{{"id", "25"}, {"refreshRate", 30.0}}};
  EXPECT_TRUE(policy::snapshot_matches(snapshot, current, true));
  current["outputs"][1]["currentModeId"] = "replacement";
  EXPECT_FALSE(policy::snapshot_matches(snapshot, current, true));
}

TEST(LinuxPrivateDisplayRestorePolicy, MissingSavedIdentifierAndSemanticModeCannotVerifyRestoration) {
  auto snapshot = external_desktop();
  snapshot["outputs"][1].erase("size");
  snapshot["outputs"][1].erase("currentModeId");
  EXPECT_FALSE(policy::snapshot_matches(snapshot, snapshot, true));
}

TEST(LinuxPrivateDisplayRestorePolicy, RestoreModeUsesEquivalentCurrentIdentifierWhenSavedIdentifierIsAbsent) {
  const auto saved = saved_mode_output();
  auto present = saved;
  present["currentModeId"] = "replacement";
  present["modes"][0]["id"] = "replacement";
  EXPECT_EQ(policy::select_restore_mode(saved, &present), "replacement");
}

TEST(LinuxPrivateDisplayRestorePolicy, RestoreModeRejectsReusedIdentifierAndSelectsSemanticReplacement) {
  const auto saved = saved_mode_output();
  for (const auto &change : {json {{"size", {{"width", 1280}, {"height", 720}}}},
                            json {{"refreshRate", 30.0}}}) {
    auto present = saved;
    present["modes"][0].update(change);
    auto replacement = saved["modes"][0];
    replacement["id"] = "replacement";
    present["modes"].push_back(replacement);
    EXPECT_EQ(policy::select_restore_mode(saved, &present), "replacement");
  }
}

TEST(LinuxPrivateDisplayRestorePolicy, RestoreModeWithNoValidCandidateCannotAuthorizeActivation) {
  const auto saved = saved_mode_output();
  auto present = saved;
  present["modes"][0]["size"] = {{"width", 1280}, {"height", 720}};
  EXPECT_FALSE(policy::select_restore_mode(saved, &present));
  EXPECT_FALSE(policy::select_restore_mode(saved, static_cast<const json *>(nullptr)));
}

TEST(LinuxPrivateDisplayRestorePolicy, RestoreModeUsesCatalogPixelsInsteadOfRotatedOutputGeometry) {
  auto saved = saved_mode_output();
  saved["rotation"] = 2;
  saved["size"] = {{"width", 1440}, {"height", 2560}};
  saved["scale"] = 1.5;
  auto present = saved;
  present["modes"][0]["id"] = "replacement";
  EXPECT_EQ(policy::select_restore_mode(saved, &present), "replacement");
  present["currentModeId"] = "replacement";
  const json snapshot {{"outputs", {saved}}};
  const json current {{"outputs", {present}}};
  EXPECT_TRUE(policy::snapshot_matches(snapshot, current));
  EXPECT_TRUE(policy::snapshot_matches(snapshot, current, true));
  present["modes"][0]["size"] = saved["size"];
  EXPECT_FALSE(policy::select_restore_mode(saved, &present));
}

TEST(LinuxPrivateDisplayRestorePolicy, RestoreModeIncompleteSavedMetadataRequiresCatalogIdentifierAndKnownSize) {
  auto saved = saved_mode_output();
  saved.erase("modes");
  auto present = saved_mode_output();
  EXPECT_EQ(policy::select_restore_mode(saved, &present), "25");
  present["modes"][0]["size"] = {{"width", 1280}, {"height", 720}};
  EXPECT_FALSE(policy::select_restore_mode(saved, &present));
  present = saved_mode_output();
  present["modes"][0]["id"] = "replacement";
  EXPECT_FALSE(policy::select_restore_mode(saved, &present));
}

TEST(LinuxPrivateDisplayRestorePolicy, RestoreModeKnownRefreshRequiresFiniteCurrentCatalogRefresh) {
  const auto saved = saved_mode_output();
  for (const auto rate : {0.0, std::numeric_limits<double>::quiet_NaN()}) {
    auto present = saved;
    present["modes"][0]["refreshRate"] = rate;
    EXPECT_FALSE(policy::select_restore_mode(saved, &present));
  }
  auto present = saved;
  present["modes"][0].erase("refreshRate");
  EXPECT_FALSE(policy::select_restore_mode(saved, &present));
}

TEST(LinuxPrivateDisplayRestorePolicy, RestoreModeMissingSavedIdentifierCannotSelectWildcardCandidate) {
  auto saved = saved_mode_output();
  saved.erase("currentModeId");
  const auto present = saved_mode_output();
  EXPECT_FALSE(policy::select_restore_mode(saved, &present));
}

TEST(LinuxPrivateDisplayRestorePolicy, RestoreModeMissingCurrentCatalogCannotAuthorizeModeCommand) {
  const auto saved = saved_mode_output();
  auto present = saved;
  present.erase("modes");
  EXPECT_FALSE(policy::select_restore_mode(saved, &present));
  present["modes"] = json::array();
  EXPECT_FALSE(policy::select_restore_mode(saved, &present));
}

TEST(LinuxPrivateDisplayRestorePolicy, FinalVerificationRejectsPanelReenabledByDisconnect) {
  const auto snapshot = external_desktop();
  auto current = snapshot;
  current["outputs"][0]["enabled"] = true;
  EXPECT_TRUE(policy::snapshot_matches(snapshot, current));
  EXPECT_FALSE(policy::snapshot_matches(snapshot, current, true));
  current["outputs"][0]["enabled"] = false;
  EXPECT_TRUE(policy::snapshot_matches(snapshot, current, true));
}

TEST(LinuxPrivateDisplayRestorePolicy, FinalVerificationRejectsShiftedDesktopAndChangedPrimary) {
  const auto snapshot = external_desktop();
  auto current = snapshot;
  current["outputs"][1]["pos"]["x"] = 1280;
  EXPECT_FALSE(policy::snapshot_matches(snapshot, current, true));
  current = snapshot;
  current["outputs"][1]["priority"] = 2;
  EXPECT_FALSE(policy::snapshot_matches(snapshot, current, true));
}

TEST(LinuxPrivateDisplayRestorePolicy, ExclusiveRestoreAllowsRetiringPrivatePriorityOnlyBeforeFinalVerification) {
  const auto snapshot = external_desktop();
  auto current = snapshot;
  current["outputs"][1]["priority"] = 2;
  current["outputs"].push_back({{"name", "Virtual-1"}, {"connected", true}, {"enabled", true}, {"priority", 1}});

  EXPECT_TRUE(policy::snapshot_matches(snapshot, current));
  EXPECT_FALSE(policy::snapshot_matches(snapshot, current, true));
  current["outputs"].erase(2);
  current["outputs"][1]["priority"] = 1;
  EXPECT_TRUE(policy::snapshot_matches(snapshot, current, true));
}

TEST(LinuxPrivateDisplayRestorePolicy, ActivationVerificationRejectsMismatchedPhysicalOutputs) {
  auto snapshot = external_desktop();
  auto second = snapshot["outputs"][1];
  second["name"] = "DP-2";
  second["priority"] = 2;
  second["rotation"] = 4;
  second["pos"]["x"] = 2560;
  snapshot["outputs"].push_back(second);
  auto current = snapshot;
  current["outputs"][1]["priority"] = 2;
  current["outputs"][2]["priority"] = 3;
  current["outputs"].push_back({{"name", "Virtual-1"}, {"connected", true}, {"enabled", true}, {"priority", 1}});
  EXPECT_TRUE(policy::snapshot_matches(snapshot, current));
  EXPECT_FALSE(policy::snapshot_matches(snapshot, current, true));

  // Priority may settle after hot-unplug. Completed restoration still requires
  // the saved mode, position, rotation, scale, HDR and activation.
  for (const auto &change : {json {{"enabled", false}}, json {{"connected", false}},
                            json {{"rotation", 1}}, json {{"scale", 1.0}}, json {{"hdr", false}},
                            json {{"pos", {{"x", 0}, {"y", 0}}}},
                            json {{"currentModeId", "different"}, {"size", {{"width", 1920}, {"height", 1080}}}}}) {
    auto mismatched = current;
    mismatched["outputs"][2].update(change);
    EXPECT_FALSE(policy::snapshot_matches(snapshot, mismatched)) << change;
  }
  current["outputs"].erase(3);
  current["outputs"][1]["priority"] = 1;
  current["outputs"][2]["priority"] = 2;
  EXPECT_TRUE(policy::snapshot_matches(snapshot, current, true));
}

TEST(LinuxPrivateDisplayRestorePolicy, FinalVerificationRejectsChangedOrientationScaleAndHdr) {
  const auto snapshot = external_desktop();
  for (const auto &change : {json {{"rotation", 8}}, json {{"scale", 1.0}}, json {{"hdr", false}}}) {
    auto current = snapshot;
    current["outputs"][1].update(change);
    EXPECT_FALSE(policy::snapshot_matches(snapshot, current, true));
  }
}

TEST(LinuxPrivateDisplayRestorePolicy, DisabledSavedOutputMayDisappearButActiveOutputMustSurvive) {
  const auto snapshot = external_desktop();
  auto current = snapshot;
  current["outputs"].erase(0);
  EXPECT_TRUE(policy::snapshot_matches(snapshot, current, true));
  current["outputs"] = json::array();
  EXPECT_FALSE(policy::snapshot_matches(snapshot, current, true));
}

TEST(LinuxPrivateDisplayRestorePolicy, AutomaticUnplugAcceptsOnlyTheRememberedGuardMove) {
  using platf::linux_private_display::recovery_policy::remembered_guard_position;
  auto destination = external_desktop();
  const auto verified = destination["outputs"];
  const auto &guard = verified[1];
  destination["outputs"][1]["pos"]["x"] = -1920;
  auto fresh = destination["outputs"];
  EXPECT_TRUE(remembered_guard_position(verified, fresh, guard, destination));
  auto shifted = verified;
  shifted[1]["priority"] = 2;
  EXPECT_TRUE(remembered_guard_position(shifted, fresh, guard, destination));
  fresh[0]["enabled"] = true;
  EXPECT_FALSE(remembered_guard_position(verified, fresh, guard, destination));
  fresh[0]["enabled"] = false;
  fresh[1]["pos"]["x"] = 500;
  EXPECT_FALSE(remembered_guard_position(verified, fresh, guard, destination));
}

TEST(LinuxPrivateDisplayRestorePolicy, StagingSurvivesCatalogChurnButNotDesktopEdits) {
  auto destination = external_desktop();
  destination["outputs"][1] = saved_mode_output();
  destination["outputs"][1]["pos"]["x"] = -1920;
  auto physical = destination["outputs"];
  physical[1]["pos"]["x"] = 0;
  const platf::linux_private_display::recovery_policy::staged_layout_t stage {
    policy::staged_layout_signature(physical), destination,
  };
  auto &modes = physical[1]["modes"];
  modes.push_back({{"id", "other"}, {"refreshRate", 30.0}});
  std::swap(modes[0], modes[1]);
  const auto *pending = stage.destination_for(policy::staged_layout_signature(physical));
  ASSERT_NE(pending, nullptr);
  EXPECT_EQ(*pending, destination);
  physical[1]["pos"]["x"] = 500;
  EXPECT_EQ(stage.destination_for(policy::staged_layout_signature(physical)), nullptr);
  physical[1]["pos"]["x"] = 0;
  physical[0]["enabled"] = true;
  EXPECT_EQ(stage.destination_for(policy::staged_layout_signature(physical)), nullptr);
}

TEST(LinuxPrivateDisplayRestorePolicy, AcceptsAnActiveMonitorThatWasDisconnectedInTheSnapshot) {
  const json returning {{"name", "DP-3"}, {"connected", true}, {"enabled", true}};
  const json captured {{"outputs", {{{"name", "DP-3"}, {"connected", false}, {"enabled", false}}}}};
  const json current {{"outputs", {returning}}};
  EXPECT_TRUE(policy::snapshot_matches(captured, current, true));
  auto intentionally_disabled = captured;
  intentionally_disabled["outputs"][0]["connected"] = true;
  EXPECT_FALSE(policy::snapshot_matches(intentionally_disabled, current, true));
}

TEST(LinuxPrivateDisplayRestorePolicy, RetiresReleasedPrivateOutputEvenAfterItsReservationWasErased) {
  const auto snapshot = external_desktop();
  auto current = snapshot;
  current["outputs"].push_back({{"name", "Virtual-1"}, {"connected", true}, {"enabled", true}});
  EXPECT_EQ(policy::retiring_outputs(snapshot, current, {"Virtual-1"}, {}),
            (std::set<std::string> {"Virtual-1"}));
}

TEST(LinuxPrivateDisplayRestorePolicy, RetiresDisabledConnectedPrivateOutputAndKeepsDisconnectedReservationForRetry) {
  auto snapshot = external_desktop();
  snapshot["outputs"].push_back({{"name", "Virtual-1"}, {"connected", false}, {"enabled", false}});
  auto current = snapshot;
  current["outputs"][2]["connected"] = true;
  current["outputs"].push_back({{"name", "Virtual-2"}, {"connected", false}, {"enabled", false}});
  EXPECT_EQ(policy::retiring_outputs(snapshot, current, {"Virtual-1", "Virtual-2"}, {"Virtual-2"}),
            (std::set<std::string> {"Virtual-1", "Virtual-2"}));
}

TEST(LinuxPrivateDisplayRestorePolicy, RetirementIgnoresVirtualTargetsInOlderSnapshots) {
  const json snapshot {{"outputs", {{{"name", "Virtual-1"}, {"connected", true}, {"enabled", true}}}}};
  auto current = snapshot;
  current["outputs"].push_back({{"name", "Virtual-2"}, {"connected", true}, {"enabled", true}});
  EXPECT_EQ(policy::retiring_outputs(snapshot, current, {"Virtual-1", "Virtual-2"}, {"Virtual-1", "Virtual-2"}),
            (std::set<std::string> {"Virtual-1", "Virtual-2"}));
}

TEST(LinuxPrivateDisplayRestorePolicy, RetirementDoesNotDisconnectPhysicalOutputsOrUnreservedDisconnectedPrivateOutputs) {
  auto snapshot = external_desktop();
  auto current = snapshot;
  current["outputs"].push_back({{"name", "HDMI-A-1"}, {"connected", true}, {"enabled", true}});
  current["outputs"].push_back({{"name", "Virtual-1"}, {"connected", false}, {"enabled", false}});
  EXPECT_TRUE(policy::retiring_outputs(snapshot, current, {"Virtual-1"}, {}).empty());
  EXPECT_TRUE(policy::retiring_outputs(snapshot, current, {"Virtual-1"}, {"HDMI-A-1"}).empty());
}

TEST(LinuxPrivateDisplayRestorePolicy, MissingSecondaryDoesNotBlockActivationOfAvailableDesktop) {
  auto snapshot = external_desktop();
  auto second = snapshot["outputs"][1];
  second["name"] = "DP-2";
  second["priority"] = 2;
  snapshot["outputs"].push_back(second);
  auto current = snapshot;
  current["outputs"][2]["connected"] = false;
  current["outputs"][2]["enabled"] = false;
  current["outputs"][1]["priority"] = 2;
  current["outputs"].push_back({{"name", "Virtual-1"}, {"connected", true}, {"enabled", true}, {"priority", 1}});

  const auto available = policy::connected_activation_snapshot(snapshot, current);
  ASSERT_EQ(available["outputs"].size(), 2U);
  EXPECT_TRUE(policy::snapshot_matches(available, current));
  EXPECT_FALSE(policy::snapshot_matches(snapshot, current, true));
  EXPECT_EQ(snapshot["outputs"].size(), 3U); // Complete recovery baseline is retained.
  EXPECT_TRUE(snapshot["outputs"][2]["enabled"]);
}

TEST(LinuxPrivateDisplayRestorePolicy, AvailableActivationStillRequiresConnectedOutputsToActuallyEnable) {
  const auto snapshot = external_desktop();
  auto current = snapshot;
  current["outputs"][1]["enabled"] = false;
  const auto available = policy::connected_activation_snapshot(snapshot, current);
  EXPECT_EQ(available, snapshot);
  EXPECT_FALSE(policy::snapshot_matches(available, current));
}

TEST(LinuxPrivateDisplayRestorePolicy, MissingOutputCannotPassStrictGuardOrFinalRestoreVerification) {
  const auto snapshot = external_desktop();
  auto current = snapshot;
  current["outputs"].erase(1);
  EXPECT_FALSE(policy::snapshot_matches(snapshot, current));
  EXPECT_FALSE(policy::snapshot_matches(snapshot, current, true));
  const auto available = policy::connected_activation_snapshot(snapshot, current);
  ASSERT_EQ(available["outputs"].size(), 1U);
  EXPECT_FALSE(available["outputs"][0]["enabled"]);
}

TEST(LinuxPrivateDisplayRestorePolicy, PrefersConnectedPhysicalGuard) {
  const std::array candidates {
    policy::candidate_t {"Virtual-1", true, true, true},
    policy::candidate_t {"HDMI-A-1", true, true, false},
  };

  EXPECT_EQ(policy::select_guard(candidates), "HDMI-A-1");
}

TEST(LinuxPrivateDisplayRestorePolicy, CandidateOwnsNameAfterOriginalChanges) {
  std::string output_name {"HDMI-A-1"};
  const std::array candidates {policy::candidate_t {output_name, true, true, false}};
  output_name.assign("changed");

  EXPECT_EQ(policy::select_guard(candidates), "HDMI-A-1");
}

TEST(LinuxPrivateDisplayRestorePolicy, RejectsPrivateGuardInOlderBaseline) {
  const std::array candidates {
    policy::candidate_t {"Virtual-2", true, true, true},
  };

  EXPECT_FALSE(policy::select_guard(candidates));
}

TEST(LinuxPrivateDisplayRestorePolicy, RetiringPrivateOutputCannotGuardItsOwnDisconnect) {
  const std::array candidates {
    policy::candidate_t {"Virtual-1", true, true, true, true},
  };

  EXPECT_FALSE(policy::select_guard(candidates).has_value());
}

TEST(LinuxPrivateDisplayRestorePolicy, DistinctPrivateOutputCannotGuardPhysicalRestoration) {
  const std::array candidates {
    policy::candidate_t {"Virtual-1", true, true, true, true},
    policy::candidate_t {"Virtual-2", true, true, true, false},
  };

  EXPECT_FALSE(policy::select_guard(candidates));
}

TEST(LinuxPrivateDisplayRestorePolicy, RejectsDisabledAndDisconnectedGuards) {
  const std::array candidates {
    policy::candidate_t {"HDMI-A-1", false, true, false},
    policy::candidate_t {"DP-1", true, false, false},
  };

  EXPECT_FALSE(policy::select_guard(candidates).has_value());
}

TEST(LinuxPrivateDisplayRestorePolicy, EnabledDisconnectedBaselineHasNoUsableGuard) {
  const std::array candidates {
    policy::candidate_t {"HDMI-A-1", true, false, false},
  };

  EXPECT_FALSE(policy::select_guard(candidates).has_value());
}

TEST(LinuxPrivateDisplayRestorePolicy, HeadlessBaselineHasNoUsableGuard) {
  const std::array candidates {
    policy::candidate_t {"HDMI-A-1", false, true, false},
    policy::candidate_t {"Virtual-1", false, false, true},
  };

  EXPECT_FALSE(policy::select_guard(candidates).has_value());
}

TEST(LinuxPrivateDisplayRestorePolicy, MissingGuardActivationFailsSafely) {
  const std::map<std::string, std::vector<std::string>> activations {
    {"HDMI-A-1", {"output.HDMI-A-1.enable"}},
  };

  EXPECT_FALSE(policy::guard_activation(std::make_optional<std::string>("DP-1"), activations).has_value());
}

TEST(LinuxPrivateDisplayRestorePolicy, OwnsGuardNameWhenSnapshotNameStorageIsReused) {
  // Match restore_arguments: each JSON output supplies a copied local name.
  // Reusing that string must not turn the physical eDP-1 guard into "Virtu".
  std::string name = "eDP-1";
  std::vector<policy::candidate_t> candidates;
  candidates.push_back({name, true, true, false, false});
  name = "Virtual-1";
  candidates.push_back({name, true, true, true, true});
  const std::map<std::string, std::vector<std::string>> activations {
    {"eDP-1", {"output.eDP-1.enable"}},
    {"Virtual-1", {"output.Virtual-1.enable"}},
  };

  const auto guard = policy::select_guard(candidates);
  ASSERT_EQ(guard, "eDP-1");
  const auto activation = policy::guard_activation(guard, activations);
  ASSERT_TRUE(activation.has_value());
  EXPECT_EQ(*activation, activations.at("eDP-1"));
}

TEST(LinuxPrivateDisplayRestorePolicy, ResolvesKnownGuardActivation) {
  const std::map<std::string, std::vector<std::string>> activations {
    {"HDMI-A-1", {"output.HDMI-A-1.enable"}},
  };

  const auto activation = policy::guard_activation(std::make_optional<std::string>("HDMI-A-1"), activations);
  ASSERT_TRUE(activation.has_value());
  EXPECT_EQ(*activation, activations.at("HDMI-A-1"));
}

TEST(LinuxPrivateDisplayRestorePolicy, PreservesOnlyWorkingPrivateScanoutAtStartup) {
  EXPECT_TRUE(policy::preserve_private_scanout(false, true));
}

TEST(LinuxPrivateDisplayRestorePolicy, CleansPrivateScanoutWhenPhysicalCaptureIsReady) {
  EXPECT_FALSE(policy::preserve_private_scanout(true, true));
  EXPECT_FALSE(policy::preserve_private_scanout(true, false));
}

TEST(LinuxPrivateDisplayRestorePolicy, DoesNotPreserveUncapturablePrivateConnector) {
  EXPECT_FALSE(policy::preserve_private_scanout(false, false));
}

namespace snapshot_policy = platf::linux_private_display::snapshot_policy;

TEST(LinuxPrivateDisplaySnapshot, CaptureExcludesActiveAndDormantVirtualOutputs) {
  for (const bool physical_enabled : {false, true}) {
    auto current = external_desktop();
    current["outputs"][1]["enabled"] = physical_enabled;
    current["outputs"].push_back({{"name", "Virtual-1"}, {"connected", true}, {"enabled", true}});
    current["outputs"].push_back({{"name", "Virtual-10"}, {"connected", false}, {"enabled", false}});
    std::optional<json> snapshot;
    json persisted;
    ASSERT_TRUE(snapshot_policy::capture(snapshot, current, {"Virtual-1"}, false, [&](const json &saved) {
      persisted = saved;
      return true;
    }));
    ASSERT_TRUE(snapshot);
    EXPECT_EQ(*snapshot, persisted);
    ASSERT_EQ(persisted["outputs"].size(), 2U);
    EXPECT_EQ(persisted["outputs"][1]["enabled"], physical_enabled);
    EXPECT_EQ(persisted["outputs"][1]["name"], "DP-1");
  }
}

TEST(LinuxPrivateDisplaySnapshot, PhysicalCaptureTargetStillBelongsToBaseline) {
  const auto current = external_desktop();
  std::optional<json> snapshot;
  ASSERT_TRUE(snapshot_policy::capture(snapshot, current, {"DP-1"}, false, [](const json &) { return true; }));
  ASSERT_TRUE(snapshot);
  EXPECT_EQ(*snapshot, current);
  EXPECT_EQ(snapshot_policy::live_fallback(current, {"DP-1"}), snapshot);
}

TEST(LinuxPrivateDisplaySnapshot, DecodeRemovesLegacyVirtualTargetsAndKeepsPhysicalSettings) {
  for (const bool physical_enabled : {false, true}) {
    auto topology = external_desktop();
    topology["outputs"][1]["enabled"] = physical_enabled;
    const auto physical = topology;
    topology["outputs"].push_back({{"name", "Virtual-1"}, {"connected", true}, {"enabled", true}});
    topology["outputs"].push_back({{"name", "Virtual-10"}, {"connected", false}, {"enabled", false}});
    const auto disk = json {{"version", 1}, {"owner", "1000:desktop"}, {"restore_pending", true}, {"topology", topology}};
    bool pending = false;
    const auto decoded = snapshot_policy::decode<json>(disk.dump(), "1000:desktop", &pending);
    ASSERT_TRUE(decoded);
    EXPECT_TRUE(pending);
    EXPECT_EQ(*decoded, physical);
    EXPECT_EQ(snapshot_policy::retiring_outputs(*decoded, topology, {"Virtual-1", "Virtual-10"}),
              (std::set<std::string> {"Virtual-1"}));
  }
}

TEST(LinuxPrivateDisplayRestorePolicy, VirtualNameCannotMasqueradeAsPhysicalRestoreGuard) {
  const std::array candidates {policy::candidate_t {"Virtual-1", true, true, false, false}};
  EXPECT_FALSE(policy::select_guard(candidates));
}

TEST(LinuxPrivateDisplaySnapshot, RestartRestoresSavedIntentFromSerializedBaseline) {
  const auto original = external_desktop();
  std::optional<json> snapshot;
  std::string disk;
  ASSERT_TRUE(snapshot_policy::capture(snapshot, original, {"Virtual-1"}, false, [&](const json &saved) {
    disk = json {{"version", 1}, {"owner", "1000:desktop"}, {"topology", saved}}.dump();
    return true;
  }));
  auto streamed = original;
  streamed["outputs"][1]["enabled"] = false;
  streamed["outputs"].push_back({{"name", "Virtual-1"}, {"connected", true}, {"enabled", true}});
  const auto restored = snapshot_policy::decode<json>(disk, "1000:desktop");
  ASSERT_TRUE(restored);
  EXPECT_EQ(*restored, original);
  EXPECT_FALSE((*restored)["outputs"][0]["enabled"]);
  EXPECT_TRUE((*restored)["outputs"][1]["enabled"]);
  EXPECT_EQ(snapshot_policy::retiring_outputs(*restored, streamed, {"Virtual-1"}), (std::set<std::string> {"Virtual-1"}));
}

TEST(LinuxPrivateDisplaySnapshot, IdleRefreshRunsEvenWhenOldSnapshotAlreadyExists) {
  auto old = external_desktop();
  old["outputs"][0]["enabled"] = true;
  std::optional<json> snapshot = old;
  const auto current = external_desktop();
  int saves = 0;
  ASSERT_TRUE(snapshot_policy::capture(snapshot, current, {"Virtual-1"}, false, [&](const json &saved) {
    ++saves;
    EXPECT_EQ(saved, current);
    return true;
  }));
  EXPECT_EQ(saves, 1);
  EXPECT_EQ(*snapshot, current);
}

TEST(LinuxPrivateDisplaySnapshot, ConnectedPrivateOrRetainedOwnerPreservesCrashBaseline) {
  std::optional<json> snapshot = external_desktop();
  const auto original = *snapshot;
  auto current = original;
  current["outputs"][1]["enabled"] = false;
  current["outputs"].push_back({{"name", "Virtual-1"}, {"connected", true}, {"enabled", true}});
  int writes = 0;
  ASSERT_TRUE(snapshot_policy::capture(snapshot, current, {"Virtual-1"}, false, [&](const json &) {
    ++writes;
    return true;
  }));
  current["outputs"].erase(2);
  ASSERT_TRUE(snapshot_policy::capture(snapshot, current, {"Virtual-1"}, true, [&](const json &) {
    ++writes;
    return true;
  }));
  EXPECT_EQ(writes, 0);
  EXPECT_EQ(*snapshot, original);
}

TEST(LinuxPrivateDisplaySnapshot, FailedPersistencePreventsSnapshotReplacementAndHotplug) {
  std::optional<json> snapshot = external_desktop();
  const auto original = *snapshot;
  auto current = original;
  current["outputs"][1]["rotation"] = 8;
  bool hotplug = false;
  if (snapshot_policy::capture(snapshot, current, {"Virtual-1"}, false, [](const json &) {
        return false;
      })) {
    hotplug = true;
  }
  EXPECT_FALSE(hotplug);
  EXPECT_EQ(*snapshot, original);
}

TEST(LinuxPrivateDisplaySnapshot, MissingOrInvalidBaselineUsesOnlyLiveEnabledPhysicalOutputs) {
  auto current = external_desktop();
  current["outputs"].push_back({{"name", "Virtual-1"}, {"connected", true}, {"enabled", true}});
  const auto fallback = snapshot_policy::live_fallback(current, {"Virtual-1"});
  ASSERT_TRUE(fallback);
  EXPECT_FALSE((*fallback)["outputs"][0]["enabled"]);
  EXPECT_TRUE((*fallback)["outputs"][1]["enabled"]);
  EXPECT_EQ((*fallback)["outputs"].size(), 2U);
  current["outputs"][1]["enabled"] = false;
  EXPECT_FALSE(snapshot_policy::live_fallback(current, {"Virtual-1"}));
}

TEST(LinuxPrivateDisplaySnapshot, RejectsCorruptSchemaAndOtherSessionIntent) {
  const auto valid = json {{"version", 1}, {"owner", "1000:desktop"}, {"topology", external_desktop()}};
  EXPECT_FALSE(snapshot_policy::decode<json>(valid.dump(), "1001:desktop"));
  EXPECT_FALSE(snapshot_policy::decode<json>(valid.dump(), "1000:greeter"));
  EXPECT_FALSE(snapshot_policy::decode<json>("{", "1000:desktop"));
  for (const auto &change : {json {{"enabled", "true"}}, json {{"name", "DP-1;exec"}}, json {{"scale", -1}}, json {{"rotation", 90}}, json {{"pos", {{"x", "wrong"}}}}, json {{"modes", "wrong"}}}) {
    auto invalid = valid;
    invalid["topology"]["outputs"][1].update(change);
    EXPECT_FALSE(snapshot_policy::decode<json>(invalid.dump(), "1000:desktop"));
  }
}

TEST(LinuxPrivateDisplaySnapshot, StartupRetiresManagedConnectorsEvenInOlderBaseline) {
  auto saved = external_desktop();
  saved["outputs"].push_back({{"name", "Virtual-2"}, {"connected", true}, {"enabled", true}});
  auto current = saved;
  current["outputs"].push_back({{"name", "Virtual-1"}, {"connected", true}, {"enabled", true}});
  current["outputs"].push_back({{"name", "Virtual-3"}, {"connected", false}, {"enabled", false}});
  EXPECT_EQ(snapshot_policy::retiring_outputs(saved, current, {"Virtual-1", "Virtual-2", "Virtual-3"}), (std::set<std::string> {"Virtual-1", "Virtual-2"}));
}

TEST(LinuxPrivateDisplaySnapshot, LiveFallbackRetiresPreviouslyRetainedPrivateBaseline) {
  auto saved = external_desktop();
  saved["outputs"][1]["enabled"] = false;
  saved["outputs"].push_back({{"name", "Virtual-1"}, {"connected", true}, {"enabled", true}});
  auto current = saved;
  current["outputs"][1]["enabled"] = true;
  EXPECT_EQ(snapshot_policy::retiring_outputs(saved, current, {"Virtual-1"}), (std::set<std::string> {"Virtual-1"}));
  const auto fallback = snapshot_policy::live_fallback(current, {"Virtual-1"});
  ASSERT_TRUE(fallback);
  EXPECT_EQ(snapshot_policy::retiring_outputs(*fallback, current, {"Virtual-1"}), (std::set<std::string> {"Virtual-1"}));
}

TEST(LinuxPrivateDisplaySnapshot, IdleStartupBaselineDoesNotRestoreOverLaterPhysicalLayout) {
  const auto startup = external_desktop();
  std::optional<json> baseline;
  std::string disk;
  const auto persist_idle = [&](const json &saved) {
    disk = json {{"version", 1}, {"owner", "1000:desktop"}, {"restore_pending", false}, {"topology", saved}}.dump();
    return true;
  };
  ASSERT_EQ(snapshot_policy::prepare_startup(baseline, startup, {"Virtual-1"}, persist_idle), snapshot_policy::startup_action_e::ready);
  EXPECT_FALSE(baseline);
  // Restart loads an idle baseline without arming an output transaction.
  bool pending = true;
  const auto saved = snapshot_policy::decode<json>(disk, "1000:desktop", &pending);
  ASSERT_TRUE(saved);
  EXPECT_FALSE(pending);
  auto snapshot = pending ? saved : std::nullopt;
  auto current = startup;
  current["outputs"][0]["enabled"] = true;
  current["outputs"][1]["rotation"] = 8;
  current["outputs"][1]["pos"]["x"] = 1920;
  EXPECT_NE(current, *saved);
  EXPECT_FALSE(snapshot_policy::restore_needed(snapshot, current, {"Virtual-1"}, false));
  EXPECT_EQ(snapshot_policy::prepare_startup(snapshot, current, {"Virtual-1"}, persist_idle), snapshot_policy::startup_action_e::ready);
  EXPECT_FALSE(snapshot);
  const auto refreshed = snapshot_policy::decode<json>(disk, "1000:desktop", &pending);
  ASSERT_TRUE(refreshed);
  EXPECT_EQ(*refreshed, current);
  EXPECT_FALSE(pending);
}

TEST(LinuxPrivateDisplaySnapshot, ExplicitConnectedOutputCapturesCurrentLayoutWithoutIdleRestore) {
  auto current = external_desktop();
  current["outputs"].push_back({{"name", "Virtual-1"}, {"connected", true}, {"enabled", true}});
  std::optional<json> snapshot;
  // An explicitly reserved, always-connected connector is not an orphan
  // managed hotplug. A physical-only stream has no restore work here.
  EXPECT_FALSE(snapshot_policy::restore_needed(snapshot, current, {}, false));
  current["outputs"][1]["rotation"] = 8;
  ASSERT_TRUE(snapshot_policy::capture(snapshot, current, {"Virtual-1"}, true, [](const json &) { return true; }));
  ASSERT_TRUE(snapshot);
  EXPECT_EQ((*snapshot)["outputs"][1]["rotation"], 8);
  EXPECT_TRUE(snapshot_policy::restore_needed(snapshot, current, {}, true));
}

TEST(LinuxPrivateDisplaySnapshot, OwnedBaselineSurvivesConnectorReleaseUntilRestore) {
  const auto current = external_desktop();
  std::optional<json> snapshot;
  std::string disk;
  ASSERT_TRUE(snapshot_policy::capture(snapshot, current, {"Virtual-1"}, false, [&](const json &saved) {
    disk = json {{"version", 1}, {"owner", "1000:desktop"}, {"restore_pending", true}, {"topology", saved}}.dump();
    return true;
  }));
  bool pending = false;
  const auto recovered = snapshot_policy::decode<json>(disk, "1000:desktop", &pending);
  ASSERT_TRUE(recovered);
  EXPECT_TRUE(pending);
  // Remote Monitor release can unplug its output before final topology
  // restoration. Its armed snapshot still needs restoration with no owner.
  EXPECT_TRUE(snapshot_policy::restore_needed(recovered, current, {"Virtual-1"}, false));
}

TEST(LinuxPrivateDisplaySnapshot, ManagedOrphanWithoutSavedIntentStillRequiresGuardedRecovery) {
  auto current = external_desktop();
  current["outputs"].push_back({{"name", "Virtual-1"}, {"connected", true}, {"enabled", true}});
  const std::optional<json> snapshot;
  EXPECT_TRUE(snapshot_policy::restore_needed(snapshot, current, {"Virtual-1"}, false));
  EXPECT_TRUE(snapshot_policy::restore_needed(snapshot, external_desktop(), {}, true));
}

TEST(LinuxPrivateDisplaySnapshot, LegacySavedIntentRemainsRecoverableAndInvalidFlagIsRejected) {
  auto saved = json {{"version", 1}, {"owner", "1000:desktop"}, {"topology", external_desktop()}};
  bool pending = false;
  EXPECT_TRUE(snapshot_policy::decode<json>(saved.dump(), "1000:desktop", &pending));
  EXPECT_TRUE(pending);
  saved["restore_pending"] = "true";
  EXPECT_FALSE(snapshot_policy::decode<json>(saved.dump(), "1000:desktop", &pending));
}

TEST(LinuxPrivateDisplaySnapshot, RestartAfterConnectorRetirementPreservesPendingBaselineThroughFinalReapply) {
  const auto original = external_desktop();
  const std::string disk = json {{"version", 1}, {"owner", "1000:desktop"}, {"restore_pending", true}, {"topology", original}}.dump();
  // Crash at any stage after the guard has activated: the connector may be
  // connected but disabled, retired in KScreen, or absent from its catalog.
  for (const int stage : {0, 1, 2}) {
    SCOPED_TRACE(stage);
    auto interrupted = original;
    interrupted["outputs"][0]["enabled"] = true;  // KWin's hotplug setup re-enabled the panel.
    interrupted["outputs"][1]["pos"]["x"] = 1920;
    if (stage < 2) {
      interrupted["outputs"].push_back({{"name", "Virtual-1"}, {"connected", stage == 0}, {"enabled", false}});
    }
    bool pending = false;
    const auto decoded = snapshot_policy::decode<json>(disk, "1000:desktop", &pending);
    ASSERT_TRUE(decoded);
    ASSERT_TRUE(pending);
    auto snapshot = pending ? decoded : std::nullopt;
    int idle_writes = 0;
    auto persisted = disk;
    EXPECT_EQ(snapshot_policy::prepare_startup(snapshot, interrupted, {"Virtual-1"}, [&](const json &saved) {
      ++idle_writes;
      persisted = json {{"version", 1}, {"owner", "1000:desktop"}, {"restore_pending", false}, {"topology", saved}}.dump();
      return true;
    }), snapshot_policy::startup_action_e::recover);
    EXPECT_EQ(idle_writes, 0);
    EXPECT_EQ(persisted, disk);
    ASSERT_TRUE(snapshot);
    EXPECT_EQ(*snapshot, original);
    EXPECT_TRUE(snapshot_policy::restore_needed(snapshot, interrupted, {"Virtual-1"}, false));
    EXPECT_FALSE(policy::snapshot_matches(*snapshot, interrupted, true));
  }
}

TEST(LinuxPrivateDisplaySnapshot, LegacyIdleBaselineDoesNotBecomeArmedByStartupRecovery) {
  const auto original = external_desktop();
  const std::string disk = json {{"version", 1}, {"owner", "1000:desktop"}, {"topology", original}}.dump();
  for (const bool active_private : {false, true}) {
    SCOPED_TRACE(active_private);
    auto current = original;
    current["outputs"][0]["enabled"] = true;
    if (active_private) {
      current["outputs"].push_back({{"name", "Virtual-1"}, {"connected", true}, {"enabled", true}});
    }
    bool pending = false, legacy = false;
    auto snapshot = snapshot_policy::decode<json>(disk, "1000:desktop", &pending, &legacy);
    ASSERT_TRUE(snapshot);
    EXPECT_TRUE(pending);
    EXPECT_TRUE(legacy);
    int idle_writes = 0;
    EXPECT_EQ(snapshot_policy::prepare_startup(snapshot, current, {"Virtual-1"}, [&](const json &saved) {
      ++idle_writes;
      EXPECT_EQ(saved, current);
      return true;
    }, legacy), active_private ? snapshot_policy::startup_action_e::recover : snapshot_policy::startup_action_e::ready);
    EXPECT_EQ(idle_writes, active_private ? 0 : 1);
    EXPECT_EQ(snapshot.has_value(), active_private);
    if (snapshot) EXPECT_EQ(*snapshot, original);
  }
}

namespace handoff_policy = platf::linux_private_display::handoff_policy;

namespace {
  const std::map<std::string, std::string> handoff_identities {{"DP-1", "/sys/devices/pci/drm/card1-DP-1:edid"}};

  json greeter_handoff_record() {
    auto saved = external_desktop();
    saved["outputs"][1] = saved_mode_output();
    return {{"version", 1}, {"owner", "957:greeter"}, {"restore_pending", true}, {"topology", saved},
            {"machine_handoff", {{"boot_id", "boot-a"}, {"role", "greeter"}, {"generation", std::uint64_t {7}},
                                  {"physical_identities", handoff_identities}}}};
  }

  json orphan_desktop() {
    auto current = greeter_handoff_record()["topology"];
    current["outputs"][1]["enabled"] = false;
    current["outputs"].push_back({{"name", "Virtual-1"}, {"connected", true}, {"enabled", true}});
    return current;
  }

  std::optional<json> adopt_greeter(const json &record, const json &current = orphan_desktop(),
                                   const handoff_policy::context_t &context = {true, "boot-a", "desktop", 8},
                                   const std::map<std::string, std::string> &identities = handoff_identities) {
    return handoff_policy::adopt(record.dump(), "1000:desktop", context, current, identities);
  }
}

TEST(LinuxPrivateDisplayHandoff, TransfersOnlyPendingPrecedingMachineGreeterPhysicalIntent) {
  const auto record = greeter_handoff_record();
  EXPECT_FALSE(snapshot_policy::decode<json>(record.dump(), "1000:desktop"));
  const auto adopted = adopt_greeter(record);
  ASSERT_TRUE(adopted);
  EXPECT_EQ(*adopted, record["topology"]);
  EXPECT_FALSE((*adopted)["outputs"][0]["enabled"]); // Deliberately disabled panel stays disabled.
  EXPECT_TRUE((*adopted)["outputs"][1]["enabled"]);

  auto current = orphan_desktop();
  current["outputs"][1]["currentModeId"] = "90";
  current["outputs"][1]["modes"][0]["id"] = "90";
  EXPECT_TRUE(adopt_greeter(record, current)); // KWin mode identifiers change across compositors.
}

TEST(LinuxPrivateDisplayHandoff, RefusesOtherBootGenerationRoleAndStandaloneRecords) {
  const auto record = greeter_handoff_record();
  for (const auto &context : {
         handoff_policy::context_t {false, "boot-a", "desktop", 8},
         handoff_policy::context_t {true, "boot-b", "desktop", 8},
         handoff_policy::context_t {true, "", "desktop", 8},
         handoff_policy::context_t {true, "boot-a", "greeter", 8},
         handoff_policy::context_t {true, "boot-a", "desktop", 7},
         handoff_policy::context_t {true, "boot-a", "desktop", 9},
         handoff_policy::context_t {true, "boot-a", "desktop", 0}}) {
    EXPECT_FALSE(adopt_greeter(record, orphan_desktop(), context));
  }
  for (const auto &owner : {"1001:desktop", "1000:desktop", "957:standalone"}) {
    auto other = record;
    other["owner"] = owner;
    EXPECT_FALSE(adopt_greeter(other));
  }
}

TEST(LinuxPrivateDisplayHandoff, LegacyIdleMalformedAndDisabledBaselinesDoNotAuthorizeTransfer) {
  const auto original = greeter_handoff_record();
  for (const auto &change : {
         json {{"restore_pending", false}}, json {{"restore_pending", "true"}},
         json {{"machine_handoff", nullptr}},
         json {{"machine_handoff", {{"boot_id", "boot-a"}, {"role", "greeter"}, {"generation", "7"}}}}}) {
    auto record = original;
    record.update(change);
    EXPECT_FALSE(adopt_greeter(record));
  }
  auto record = original;
  record.erase("machine_handoff");
  EXPECT_FALSE(adopt_greeter(record));
  EXPECT_TRUE(snapshot_policy::decode<json>(record.dump(), "957:greeter"));
  record = original;
  record.erase("restore_pending");
  EXPECT_FALSE(adopt_greeter(record));
  record = original;
  record["topology"]["outputs"][1]["enabled"] = false;
  EXPECT_FALSE(adopt_greeter(record)); // Headless intent cannot synthesize a physical enable.
}

TEST(LinuxPrivateDisplayHandoff, EnabledPhysicalLayoutBlocksTransferAndRetiredVirtualOutputRetainsIntent) {
  const auto record = greeter_handoff_record();
  auto current = orphan_desktop();
  current["outputs"][1]["enabled"] = true;
  EXPECT_FALSE(adopt_greeter(record, current));
  current = orphan_desktop();
  current["outputs"].erase(2);
  const auto adopted_without_orphan = adopt_greeter(record, current);
  ASSERT_TRUE(adopted_without_orphan);
  EXPECT_EQ(*adopted_without_orphan, record["topology"]);
  std::optional<json> startup_snapshot = *adopted_without_orphan;
  unsigned startup_writes = 0;
  EXPECT_EQ(snapshot_policy::prepare_startup(startup_snapshot, current, {"Virtual-1"},
    [&](const json &) { ++startup_writes; return true; }), snapshot_policy::startup_action_e::recover);
  EXPECT_EQ(startup_writes, 0u); // Startup must not replace the pending greeter layout with the disabled live state.
  EXPECT_EQ(*startup_snapshot, record["topology"]);
  current = orphan_desktop();
  current["outputs"][2]["connected"] = false;
  EXPECT_TRUE(adopt_greeter(record, current));
}

TEST(LinuxPrivateDisplayHandoff, RequiresConnectedExactPhysicalIdentityAndUsableSavedMode) {
  const auto record = greeter_handoff_record();
  auto current = orphan_desktop();
  current["outputs"][1]["connected"] = false;
  EXPECT_FALSE(adopt_greeter(record, current));
  EXPECT_FALSE(adopt_greeter(record, orphan_desktop(), {true, "boot-a", "desktop", 8}, {}));
  EXPECT_FALSE(adopt_greeter(record, orphan_desktop(), {true, "boot-a", "desktop", 8},
                             {{"DP-1", "/sys/devices/pci/drm/card1-DP-1:different-edid"}}));
  current = orphan_desktop();
  current["outputs"][1]["modes"][0]["size"]["width"] = 1920;
  EXPECT_FALSE(adopt_greeter(record, current));
}

TEST(LinuxPrivateDisplayHandoff, ReboundIntentSurvivesDesktopRestartAndVirtualOnlyAcquisition) {
  auto record = greeter_handoff_record();
  const auto adopted = adopt_greeter(record);
  ASSERT_TRUE(adopted);
  record["owner"] = "1000:desktop";
  record["greeter_handoff"] = true;
  record["machine_handoff"]["role"] = "desktop";
  record["machine_handoff"]["generation"] = std::uint64_t {8};
  bool pending = false;
  auto restart_snapshot = snapshot_policy::decode<json>(record.dump(), "1000:desktop", &pending);
  ASSERT_TRUE(restart_snapshot);
  EXPECT_TRUE(pending);
  EXPECT_EQ(*restart_snapshot, *adopted);
  unsigned writes = 0;
  ASSERT_TRUE(snapshot_policy::capture(restart_snapshot, orphan_desktop(), {"Virtual-1"}, false,
                                       [&](const json &) { ++writes; return true; }));
  EXPECT_EQ(writes, 0u);
  EXPECT_EQ(*restart_snapshot, *adopted); // Never replace real intent with the all-disabled live topology.
  EXPECT_FALSE(adopt_greeter(record)); // Further foreign transfer is not authorized.
}

TEST(LinuxPrivateDisplayHandoff, PendingBaselineSurvivesOrphanDisappearanceBeforeNewAcquisition) {
  const auto original = greeter_handoff_record()["topology"];
  std::optional<json> snapshot = original;
  auto current = orphan_desktop();
  current["outputs"].erase(2);
  unsigned writes = 0;
  ASSERT_TRUE(handoff_policy::capture(snapshot, current, {"Virtual-1"}, false, true,
                                      [&](const json &) { ++writes; return true; }));
  EXPECT_EQ(writes, 0u);
  EXPECT_EQ(*snapshot, original);

  // A real enabled idle physical layout may replace the imported intent.
  current["outputs"][1]["enabled"] = true;
  current["outputs"][1]["scale"] = 2.0;
  ASSERT_TRUE(handoff_policy::capture(snapshot, current, {"Virtual-1"}, false, true,
                                      [&](const json &) { ++writes; return true; }));
  EXPECT_EQ(writes, 1u);
  EXPECT_EQ(*snapshot, current);
}

TEST(LinuxPrivateDisplayHandoff, ImmediateSameGreeterRebindPreservesIntentForNextDesktop) {
  const auto record = greeter_handoff_record();
  const auto refreshed = handoff_policy::refresh_greeter_generation(record.dump(), "957:greeter",
    {true, "boot-a", "greeter", 8}, orphan_desktop(), handoff_identities);
  ASSERT_TRUE(refreshed);
  EXPECT_EQ((*refreshed)["machine_handoff"]["generation"], 8u);
  EXPECT_EQ((*refreshed)["machine_handoff"]["physical_identities"], record["machine_handoff"]["physical_identities"]);
  EXPECT_EQ((*refreshed)["topology"], record["topology"]);
  EXPECT_TRUE((*refreshed)["restore_pending"]);
  EXPECT_TRUE(adopt_greeter(*refreshed, orphan_desktop(), {true, "boot-a", "desktop", 9}));

  for (const auto &context : {
         handoff_policy::context_t {true, "boot-a", "greeter", 7},
         handoff_policy::context_t {true, "boot-a", "greeter", 9},
         handoff_policy::context_t {true, "boot-b", "greeter", 8},
         handoff_policy::context_t {true, "boot-a", "desktop", 8},
         handoff_policy::context_t {false, "boot-a", "greeter", 8}}) {
    EXPECT_FALSE(handoff_policy::refresh_greeter_generation(record.dump(), "957:greeter",
      context, orphan_desktop(), handoff_identities));
  }
  EXPECT_FALSE(handoff_policy::refresh_greeter_generation(record.dump(), "958:greeter",
    {true, "boot-a", "greeter", 8}, orphan_desktop(), handoff_identities));
  EXPECT_FALSE(handoff_policy::refresh_greeter_generation(record.dump(), "957:greeter",
    {true, "boot-a", "greeter", 8}, orphan_desktop(), std::map<std::string, std::string> {{"DP-1", "changed-monitor"}}));
}

namespace {
  nlohmann::json display_geometry_output(const char *name, int x, int width, int height, double scale) {
    nlohmann::json size {{"width", width}, {"height", height}};
    return {
      {"connected", true}, {"enabled", true}, {"name", name}, {"currentModeId", "native"}, {"scale", scale},
      {"pos", {{"x", x}, {"y", 0}}}, {"size", size},
      {"modes", {{{"id", "native"}, {"size", size}, {"refreshRate", 60}}}},
    };
  }

  struct absolute_port_t {
    int offset_x = 0, offset_y = 0;
    int env_width = 0, env_height = 0;
    int env_logical_width = 0, env_logical_height = 0;
    std::uint64_t capture_generation = 0, geometry_sequence = 0;
    bool geometry_valid = false;
  };
}

TEST(DeferredRetirementInput, ScaledAbsoluteMappingFollowsCommitAndRollback) {
  namespace display = platf::linux_private_display;
  using input::geometry::snapshot_result_e;

  nlohmann::json configuration {{"outputs", {
    display_geometry_output("DP-1", 0, 3840, 2160, 2.0),
    display_geometry_output("Virtual-1", 1920, 2560, 1440, 1.25),
  }}};
  const auto mode_size = [](const auto &output, const std::string &id) {
    for (const auto &mode : output.at("modes")) {
      if (mode.at("id") == id) return std::pair {mode.at("size").value("width", 0u), mode.at("size").value("height", 0u)};
    }
    return std::pair {0u, 0u};
  };
  display::encoded_frame_gate_t gate {{"/sys/devices/faux/vibeshine/drm/card7", "Virtual-1", 81}, false};
  input::geometry::transport_t transport;
  absolute_port_t port;
  int cancellations = 0;
  const auto apply = [&](platf::input_geometry_snapshot_t mapping, std::uint64_t capture_generation) {
    mapping.capture_generation = capture_generation;
    return transport.refresh(mapping, port, [&] { ++cancellations; });
  };
  const auto publish = [&] {
    gate.update_input_geometry(display::output_input_geometry(configuration, "Virtual-1", mode_size));
    return gate.input_geometry();
  };

  EXPECT_FALSE(gate.input_geometry());
  const auto prepared = publish();
  ASSERT_TRUE(prepared && prepared->valid);
  EXPECT_EQ(apply(*prepared, 31), snapshot_result_e::initial);
  EXPECT_EQ(port.offset_x, 1920);
  EXPECT_EQ(port.env_width, 4480);
  EXPECT_EQ(port.env_height, 2160);
  EXPECT_EQ(port.env_logical_width, 3968);
  EXPECT_EQ(port.env_logical_height, 1152);
  EXPECT_EQ(prepared->output_logical_width, 2048);
  EXPECT_EQ(prepared->output_logical_height, 1152);

  configuration["outputs"][0]["enabled"] = false;
  configuration["outputs"][1]["pos"]["x"] = 0;
  const auto retired = publish();
  ASSERT_TRUE(retired && retired->valid);
  EXPECT_GT(retired->geometry_sequence, prepared->geometry_sequence);
  EXPECT_EQ(apply(*retired, 31), snapshot_result_e::updated);
  EXPECT_EQ(port.offset_x, 0);
  EXPECT_EQ(port.env_width, 2560);
  EXPECT_EQ(port.env_height, 1440);
  EXPECT_EQ(port.env_logical_width, 2048);
  EXPECT_EQ(port.env_logical_height, 1152);

  configuration["outputs"][0]["enabled"] = true;
  configuration["outputs"][1]["pos"]["x"] = 1920;
  const auto rollback = publish();
  ASSERT_TRUE(rollback && rollback->valid);
  EXPECT_GT(rollback->geometry_sequence, retired->geometry_sequence);
  EXPECT_EQ(apply(*rollback, 31), snapshot_result_e::updated);
  EXPECT_EQ(apply(*retired, 31), snapshot_result_e::stale);
  EXPECT_EQ(port.offset_x, 1920);
  EXPECT_EQ(port.env_width, 4480);
  EXPECT_EQ(port.env_logical_width, 3968);

  // Incomplete readback during a modeset suspends absolute input. It cannot
  // borrow the still-lit physical display or revive the previous mapping.
  configuration["outputs"].erase(1);
  const auto missing = publish();
  ASSERT_TRUE(missing);
  EXPECT_FALSE(missing->valid);
  EXPECT_EQ(apply(*missing, 31), snapshot_result_e::updated);
  EXPECT_EQ(apply(*rollback, 31), snapshot_result_e::stale);
  EXPECT_FALSE(port.geometry_valid);

  // A prior capture can finish publishing after the replacement has opened.
  EXPECT_EQ(apply(*retired, 32), snapshot_result_e::updated);
  EXPECT_EQ(apply(*rollback, 31), snapshot_result_e::stale);
  EXPECT_EQ(port.offset_x, 0);
  EXPECT_EQ(port.env_logical_width, 2048);
  EXPECT_EQ(cancellations, 4);
}
