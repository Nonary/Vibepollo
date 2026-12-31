#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <future>
#include <mutex>

#include "src/remote_display_topology.h"
#include "src/platform/linux/private_display_resume_policy.h"
#include "src/platform/linux/private_display_capacity.h"
#include "src/platform/linux/private_display_cleanup_policy.h"

namespace {
  using remote_display_topology::mode_t;

  nlohmann::json layout(nlohmann::json placements) { return {{"version", 1}, {"placements", std::move(placements)}}; }
  const std::vector<std::string> clients {"one", "two", "three", "four", "five"};
}

TEST(RemoteDisplayTopology, AdditionalMonitorHasItsOwnOutputAndPlacement) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<remote_display_topology::node_t> applied;
  std::vector<std::string> removed;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
    .apply_composed_topology = [&](const auto &nodes) { applied = nodes; return true; },
    .exact_target_has_current_mode_and_dxgi = [](const auto &id, const auto &) { return std::optional<std::string> {id}; },
    .remove_owned_display = [&](const auto &id) { removed.push_back(id); return true; },
  });

  const auto first = coordinator.activate_or_resume("workstation", "Workstation", {1920, 1080, 60}, 1);
  const auto second = coordinator.activate_or_resume("workstation-screen-2", "Workstation (2)", {2560, 1440, 60}, 2);
  ASSERT_TRUE(first.ready);
  ASSERT_TRUE(second.ready);
  EXPECT_NE(first.output, second.output);
  const auto left = std::ranges::find(applied, "workstation", &remote_display_topology::node_t::id);
  const auto right = std::ranges::find(applied, "workstation-screen-2", &remote_display_topology::node_t::id);
  ASSERT_NE(left, applied.end());
  ASSERT_NE(right, applied.end());
  EXPECT_EQ(right->x, left->x + left->configured_mode.width);

  coordinator.transport_lost("workstation-screen-2", 2);
  const auto resumed = coordinator.activate_or_resume("workstation-screen-2", "Workstation (2)", {2560, 1440, 60}, 3);
  EXPECT_EQ(resumed.output, second.output);
  EXPECT_TRUE(coordinator.explicit_release("workstation-screen-2", 3, "test disconnect"));
  EXPECT_EQ(removed, (std::vector<std::string> {"workstation-screen-2"}));
  EXPECT_TRUE(coordinator.snapshot("workstation", 1).ready);
}

TEST(RemoteDisplayTopology, RejectsInvalidAtomicLayoutGraphs) {
  std::string error;
  EXPECT_FALSE(remote_display_topology::validate_layout(layout({{"one", {{"anchor_kind", "client"}, {"anchor_id", "one"}, {"edge", "left"}, {"alignment", "start"}, {"gap_px", 0}}}}), clients, {"path"}, error));
  EXPECT_FALSE(remote_display_topology::validate_layout(layout({{"unknown", {{"anchor_kind", "physical"}, {"anchor_id", "path"}, {"edge", "left"}, {"alignment", "start"}, {"gap_px", 0}}}}), clients, {"path"}, error));
  EXPECT_FALSE(remote_display_topology::validate_layout(layout({{"one", {{"anchor_kind", "client"}, {"anchor_id", "two"}, {"edge", "left"}, {"alignment", "start"}, {"gap_px", 0}}}, {"two", {{"anchor_kind", "client"}, {"anchor_id", "one"}, {"edge", "left"}, {"alignment", "start"}, {"gap_px", 0}}}}), clients, {"path"}, error));
  EXPECT_FALSE(remote_display_topology::validate_layout(layout({{"one", {{"anchor_kind", "physical"}, {"anchor_id", "path"}, {"edge", "left"}, {"alignment", "start"}, {"gap_px", -1}}}}), clients, {"path"}, error));
  EXPECT_FALSE(remote_display_topology::validate_layout(layout({{"one", {{"anchor_kind", "physical"}, {"anchor_id", "path"}, {"edge", "left"}, {"alignment", "start"}, {"gap_px", 0}, {"primary", true}}}, {"two", {{"anchor_kind", "physical"}, {"anchor_id", "path"}, {"edge", "right"}, {"alignment", "start"}, {"gap_px", 0}, {"primary", true}}}}), clients, {"path"}, error));
}

TEST(RemoteDisplayTopology, RejectsWrongTypedPersistedPlacementFieldsWithoutThrowing) {
  const std::vector<std::string> clients {"one"};
  const std::vector<std::string> physical {"path"};
  for (const auto &placement : std::vector<nlohmann::json> {
         {{"anchor_kind", "physical"}, {"anchor_id", "path"}, {"edge", "right"}, {"alignment", "start"}, {"gap_px", 0}, {"primary", "yes"}},
         {{"anchor_kind", 1}, {"anchor_id", "path"}, {"edge", "right"}, {"alignment", "start"}, {"gap_px", 0}},
         {{"anchor_kind", "physical"}, {"anchor_id", "path"}, {"edge", "right"}, {"alignment", "start"}, {"gap_px", "0"}},
       }) {
    std::string error;
    EXPECT_NO_THROW(EXPECT_FALSE(remote_display_topology::validate_layout(layout({{"one", placement}}), clients, physical, error)));
  }
}

TEST(RemoteDisplayTopology, NormalizesMalformedPersistenceButKeepsUnavailableTypedAnchor) {
  const auto fallback = remote_display_topology::normalize_layout({{"version", 1}, {"placements", {{"one", {{"anchor_kind", "physical"}, {"anchor_id", "temporarily-missing"}, {"edge", "right"}, {"alignment", "start"}, {"gap_px", "0"}}}}}});
  EXPECT_EQ(fallback, (nlohmann::json {{"version", remote_display_topology::layout_version}, {"placements", nlohmann::json::object()}}));

  const nlohmann::json saved {{"version", 1}, {"placements", {{"one", {{"anchor_kind", "physical"}, {"anchor_id", "temporarily-missing"}, {"edge", "right"}, {"alignment", "start"}, {"gap_px", 0}}}}}};
  EXPECT_EQ(remote_display_topology::normalize_layout(saved), saved);
}

TEST(RemoteDisplayTopology, RemovingClientCleansItsPlacementAndDirectClientAnchors) {
  const auto physical = nlohmann::json {{"anchor_kind", "physical"}, {"anchor_id", "old"}, {"edge", "right"}, {"alignment", "start"}, {"gap_px", 0}};
  const auto direct = nlohmann::json {{"anchor_kind", "client"}, {"anchor_id", "old"}, {"edge", "below"}, {"alignment", "center"}, {"gap_px", 10}, {"primary", true}};
  const auto indirect = nlohmann::json {{"anchor_kind", "client"}, {"anchor_id", "direct"}, {"edge", "left"}, {"alignment", "end"}, {"gap_px", 0}};
  auto preserved = direct;
  preserved["preserve"] = true;
  const auto before = layout({{"old", physical}, {"direct", direct}, {"indirect", indirect}, {"physical", physical}, {"preserved", preserved}});
  const auto after = remote_display_topology::remove_client_from_layout(before, "old");

  EXPECT_FALSE(after["placements"].contains("old"));
  ASSERT_TRUE(after["placements"].contains("direct"));
  EXPECT_EQ(after["placements"]["direct"]["anchor_id"], "");
  EXPECT_EQ(after["placements"]["direct"]["anchor_kind"], "physical");
  EXPECT_TRUE(after["placements"]["direct"]["automatic_fallback"]);
  EXPECT_TRUE(after["placements"]["direct"]["preserve"]);
  EXPECT_TRUE(after["placements"]["direct"]["primary"]);
  EXPECT_EQ(after["placements"]["indirect"], indirect);
  EXPECT_EQ(after["placements"]["physical"], physical);
  EXPECT_TRUE(after["placements"]["preserved"]["preserve"]);
  EXPECT_EQ(after["placements"]["preserved"]["anchor_id"], "");
  EXPECT_FALSE(after["placements"]["preserved"].contains("automatic_fallback"));
  std::string error;
  EXPECT_TRUE(remote_display_topology::validate_layout(after, {"direct", "indirect", "physical", "preserved"}, {"old"}, error)) << error;

  remote_display_topology::coordinator_t coordinator;
  coordinator.set_layout(after);
  EXPECT_EQ(coordinator.snapshot({})["layout"], after);
  // The saved JSON round-trip must not restore the old UUID or transfer its
  // placement to a newly paired identity.
  const auto reloaded = remote_display_topology::normalize_layout(nlohmann::json::parse(after.dump()));
  EXPECT_EQ(reloaded, after);
  EXPECT_FALSE(reloaded["placements"].contains("new"));
  auto legacy = reloaded;
  legacy["placements"]["direct"].erase("automatic_fallback");
  EXPECT_TRUE(remote_display_topology::layout_schema_valid(legacy, error));
  const auto saved_stream = coordinator.saved_stream_placement({.id = "direct", .active = true}, {});
  EXPECT_FALSE(saved_stream.position.has_value());
  EXPECT_TRUE(saved_stream.primary_requested);
  EXPECT_EQ(remote_display_topology::remove_client_from_layout(after, "old"), after);
}

TEST(RemoteDisplayTopology, ReconcilesOrphanedPlacementsFromAnOlderState) {
  const auto physical = nlohmann::json {
    {"anchor_kind", "physical"}, {"anchor_id", "old-a"}, {"edge", "right"}, {"alignment", "end"}, {"gap_px", 21},
  };
  const auto direct = nlohmann::json {
    {"anchor_kind", "client"}, {"anchor_id", "old-a"}, {"edge", "below"}, {"alignment", "center"}, {"gap_px", 10}, {"primary", true},
  };
  const auto indirect = nlohmann::json {
    {"anchor_kind", "client"}, {"anchor_id", "direct"}, {"edge", "left"}, {"alignment", "start"}, {"gap_px", 0},
  };
  auto manual = direct;
  manual["anchor_id"] = "old-without-placement";
  manual["preserve"] = true;
  const auto saved = layout({
    {"old-a", physical}, {"old-b", physical}, {"direct", direct}, {"indirect", indirect},
    {"physical", physical}, {"manual", manual},
  }).dump();
  const std::vector<std::string> known_clients {"direct", "indirect", "physical", "manual", "new"};
  const std::unordered_set<std::string_view> paired_clients(known_clients.begin(), known_clients.end());
  const auto loaded = nlohmann::json::parse(saved);

  std::string error;
  EXPECT_FALSE(remote_display_topology::validate_layout(
    remote_display_topology::normalize_layout(loaded), known_clients, {"old-a"}, error
  ));
  const auto repaired = remote_display_topology::reconcile_saved_layout(loaded, paired_clients);
  const auto &placements = repaired.at("placements");
  EXPECT_EQ(placements.size(), 4u);
  EXPECT_EQ(placements.at("physical"), physical);
  EXPECT_EQ(placements.at("indirect"), indirect);
  const auto expected = remote_display_topology::remove_client_from_layout(loaded, "old-a");
  EXPECT_EQ(placements.at("direct"), expected.at("placements").at("direct"));
  manual["anchor_kind"] = "physical";
  manual["anchor_id"] = "";
  EXPECT_EQ(placements.at("manual"), manual);

  error.clear();
  EXPECT_TRUE(remote_display_topology::validate_layout(repaired, known_clients, {"old-a"}, error)) << error;
  EXPECT_EQ(remote_display_topology::reconcile_saved_layout(nlohmann::json::parse(repaired.dump()), paired_clients), repaired);
  remote_display_topology::coordinator_t coordinator;
  coordinator.set_layout(repaired);
  const auto stream_layout = coordinator.saved_stream_placement({.id = "direct", .active = true}, {});
  EXPECT_TRUE(stream_layout.primary_requested);
  EXPECT_FALSE(stream_layout.position);
}

TEST(RemoteDisplayTopology, UnpairRetainsActiveDependentPrimaryAndIndirectAnchor) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<remote_display_topology::node_t> applied;
  coordinator.set_physical_baseline({{.id = "physical", .physical = true, .active = true, .primary = true, .configured_mode = {1920, 1080, 60}}});
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
    .apply_composed_topology = [&applied](const auto &nodes) { applied = nodes; return true; },
    .exact_target_has_current_mode_and_dxgi = [](const auto &id, const auto &) { return std::optional<std::string> {id}; },
    .remove_owned_display = [](const auto &) { return true; },
  });
  const auto before = layout({
    {"old", {{"anchor_kind", "physical"}, {"anchor_id", "physical"}, {"edge", "right"}, {"alignment", "start"}, {"gap_px", 0}}},
    {"direct", {{"anchor_kind", "client"}, {"anchor_id", "old"}, {"edge", "below"}, {"alignment", "start"}, {"gap_px", 0}, {"primary", true}}},
    {"indirect", {{"anchor_kind", "client"}, {"anchor_id", "direct"}, {"edge", "right"}, {"alignment", "start"}, {"gap_px", 0}}},
  });
  coordinator.set_layout(before);
  ASSERT_TRUE(coordinator.activate_or_resume("old", "Old", {}, 1).ready);
  ASSERT_TRUE(coordinator.activate_or_resume("direct", "Direct", {}, 1).ready);
  ASSERT_TRUE(coordinator.activate_or_resume("indirect", "Indirect", {}, 1).ready);

  const auto after = remote_display_topology::remove_client_from_layout(before, "old");
  coordinator.set_layout(after);
  coordinator.unpair_client("old");
  const auto direct = std::find_if(applied.begin(), applied.end(), [](const auto &node) { return node.id == "direct"; });
  const auto indirect = std::find_if(applied.begin(), applied.end(), [](const auto &node) { return node.id == "indirect"; });
  ASSERT_NE(direct, applied.end());
  ASSERT_NE(indirect, applied.end());
  EXPECT_TRUE(direct->primary);
  EXPECT_EQ(indirect->x, direct->x + direct->configured_mode.width);
  EXPECT_EQ(coordinator.snapshot({})["layout"], after);

  // Exercise the runtime reset used by erase-all; persistence is not under test here.
  coordinator.set_layout(nlohmann::json {});
  EXPECT_EQ(coordinator.snapshot({})["layout"], layout(nlohmann::json::object()));
}

TEST(RemoteDisplayTopology, DetachedPrimaryCountsForValidation) {
  const auto detached = nlohmann::json {{"anchor_kind", "physical"}, {"anchor_id", ""}, {"edge", "right"}, {"alignment", "center"}, {"gap_px", 0}, {"primary", true}, {"preserve", true}, {"automatic_fallback", true}};
  const auto other = nlohmann::json {{"anchor_kind", "physical"}, {"anchor_id", "path"}, {"edge", "right"}, {"alignment", "center"}, {"gap_px", 0}, {"primary", true}};
  std::string error;
  EXPECT_FALSE(remote_display_topology::validate_layout(layout({{"one", detached}, {"two", other}}), {"one", "two"}, {"path"}, error));
  auto legacy_edited = detached;
  legacy_edited["preserve"] = false;
  legacy_edited["anchor_id"] = "path";
  EXPECT_TRUE(remote_display_topology::validate_layout(layout({{"one", legacy_edited}}), {"one"}, {"path"}, error));
  const auto normalized = remote_display_topology::normalize_layout(layout({{"one", legacy_edited}}));
  EXPECT_FALSE(normalized["placements"]["one"].contains("automatic_fallback"));
  EXPECT_TRUE(remote_display_topology::validate_layout(normalized, {"one"}, {"path"}, error));
  auto malformed = detached;
  malformed["automatic_fallback"] = "yes";
  EXPECT_FALSE(remote_display_topology::layout_schema_valid(layout({{"one", malformed}}), error));
}

TEST(RemoteDisplayTopology, RemovingClientNormalizesMalformedLayout) {
  EXPECT_EQ(remote_display_topology::remove_client_from_layout(nlohmann::json {}, "old"), layout(nlohmann::json::object()));
}

TEST(RemoteDisplayTopology, SupportsEveryEdgeAndAlignment) {
  for (const auto &edge : {"left", "right", "above", "below"}) for (const auto &alignment : {"start", "center", "end"}) {
    std::string error;
    EXPECT_TRUE(remote_display_topology::validate_layout(layout({{"one", {{"anchor_kind", "physical"}, {"anchor_id", "stable-device-path"}, {"edge", edge}, {"alignment", alignment}, {"gap_px", 8}}}}), clients, {"stable-device-path"}, error)) << edge << '/' << alignment;
  }
}

TEST(RemoteDisplayTopology, CreationReceivesPairedClientLabel) {
  remote_display_topology::coordinator_t coordinator;
  std::string observed_label;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [&observed_label](const auto &, const auto &label, const auto &) {
      observed_label = label;
      return true;
    },
    .apply_composed_topology = [](const auto &) { return true; },
    .exact_target_has_current_mode_and_dxgi = [](const auto &, const auto &) {
      return std::optional<std::string> {"\\\\.\\DISPLAY7"};
    },
  });
  EXPECT_TRUE(coordinator.activate_or_resume("client-uuid", "Living Room Tablet", {}, 1).ready);
  EXPECT_EQ(observed_label, "Living Room Tablet");
}

TEST(RemoteDisplayTopology, HdrRequestReachesCreationCompositionAndReadiness) {
  remote_display_topology::coordinator_t coordinator;
  remote_display_topology::mode_t created;
  remote_display_topology::mode_t verified;
  std::vector<remote_display_topology::node_t> composed;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [&created](const auto &, const auto &, const auto &mode) {
      created = mode;
      return true;
    },
    .apply_composed_topology = [&composed](const auto &nodes) {
      composed = nodes;
      return true;
    },
    .exact_target_has_current_mode_and_dxgi = [&verified](const auto &, const auto &mode) {
      verified = mode;
      return std::optional<std::string> {"Virtual-1"};
    },
  });

  const auto result = coordinator.activate_or_resume("client", "HDR Client", {3840, 2160, 120, true}, 1);
  ASSERT_TRUE(result.ready);
  EXPECT_TRUE(result.hdr_enabled);
  EXPECT_TRUE(created.hdr);
  EXPECT_TRUE(verified.hdr);
  ASSERT_EQ(composed.size(), 1u);
  EXPECT_TRUE(composed.front().configured_mode.hdr);
  EXPECT_TRUE(coordinator.snapshot({})["nodes"][0]["mode"]["hdr"]);
}

TEST(RemoteDisplayTopology, PlatformCanDowngradeHdrBeforeApplyAndReadiness) {
  remote_display_topology::coordinator_t coordinator;
  remote_display_topology::mode_t applied;
  remote_display_topology::mode_t verified;
  bool hdr_available = false;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
    .resolve_mode = [&hdr_available](const auto &, auto &mode) {
      mode.hdr = mode.hdr && hdr_available;
    },
    .apply_composed_topology = [&applied](const auto &nodes) {
      applied = nodes.front().configured_mode;
      return true;
    },
    .exact_target_has_current_mode_and_dxgi = [&verified](const auto &, const auto &mode) {
      verified = mode;
      return std::optional<std::string> {"Virtual-1"};
    },
  });

  const auto result = coordinator.activate_or_resume("client", "SDR Display", {3840, 2160, 120, true}, 1);
  ASSERT_TRUE(result.ready);
  EXPECT_FALSE(result.hdr_enabled);
  EXPECT_FALSE(applied.hdr);
  EXPECT_FALSE(verified.hdr);

  // The desired HDR request survives a transient capability miss and is
  // reconsidered on the next composition.
  hdr_available = true;
  ASSERT_TRUE(coordinator.reapply_composed_topology());
  EXPECT_TRUE(applied.hdr);
  EXPECT_TRUE(coordinator.snapshot({})["nodes"][0]["mode"]["hdr"]);
}

TEST(RemoteDisplayTopology, PostTopologyHdrConfirmationControlsCaptureAndRetainedResume) {
  remote_display_topology::coordinator_t coordinator;
  bool topology_applied = false;
  bool hdr_available = false;
  int creations = 0;
  std::vector<bool> requested;
  std::vector<bool> capture_modes;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [&creations](const auto &, const auto &, const auto &) {
      ++creations;
      return true;
    },
    .apply_composed_topology = [&topology_applied](const auto &) {
      topology_applied = true;
      return true;
    },
    .finalize_mode = [&](const auto &id, auto &mode, bool allow_mutation) {
      EXPECT_EQ(id, "client");
      EXPECT_TRUE(topology_applied);
      EXPECT_TRUE(allow_mutation);
      requested.push_back(mode.hdr);
      return !mode.hdr || hdr_available;
    },
    .exact_target_has_current_mode_and_dxgi = [&](const auto &, const auto &mode) {
      capture_modes.push_back(mode.hdr);
      return std::optional<std::string> {"Virtual-1"};
    },
  });

  auto result = coordinator.activate_or_resume("client", "Display", {3840, 2160, 120, true}, 1);
  ASSERT_FALSE(result.ready);
  EXPECT_TRUE(result.retryable);
  EXPECT_TRUE(capture_modes.empty());
  ASSERT_TRUE(coordinator.reapply_composed_topology());
  EXPECT_FALSE(coordinator.snapshot("client", 1).ready);

  // A retained output must retry color setup on resume, even without creation.
  hdr_available = true;
  topology_applied = false;
  result = coordinator.activate_or_resume("client", "Display", {3840, 2160, 120, true}, 2);
  ASSERT_TRUE(result.ready);
  EXPECT_TRUE(result.hdr_enabled);
  EXPECT_TRUE(capture_modes.back());
  EXPECT_EQ(creations, 1);

  coordinator.transport_lost("client", 2);
  topology_applied = false;
  result = coordinator.activate_or_resume("client", "Display", {3840, 2160, 120, false}, 3);
  ASSERT_TRUE(result.ready);
  EXPECT_FALSE(result.hdr_enabled);
  EXPECT_FALSE(capture_modes.back());
  EXPECT_EQ(requested, (std::vector<bool> {true, true, false}));
}

TEST(RemoteDisplayTopology, ReadyMonitorRetryWaitsForTransportLossBeforeColorChanges) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<bool> mutations;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
    .apply_composed_topology = [](const auto &) { return true; },
    .finalize_mode = [&](const auto &, auto &mode, bool allow_mutation) {
      mutations.push_back(allow_mutation);
      // The retained source is SDR, so an HDR retry must not claim success.
      mode.hdr = false;
      return true;
    },
    .exact_target_has_current_mode_and_dxgi = [](const auto &, const auto &) { return std::optional<std::string> {"Virtual-1"}; },
  });
  ASSERT_TRUE(coordinator.activate_or_resume("client", "Monitor", {3840, 2160, 120, false}, 1).ready);
  const auto retried = coordinator.activate_or_resume("client", "Monitor", {3840, 2160, 120, true}, 2);
  EXPECT_FALSE(retried.accepted);
  EXPECT_TRUE(retried.retryable);
  EXPECT_EQ(mutations, (std::vector<bool> {true}));
  coordinator.transport_lost("client", 1);
  ASSERT_TRUE(coordinator.activate_or_resume("client", "Monitor", {3840, 2160, 120, true}, 2).ready);
  EXPECT_EQ(mutations, (std::vector<bool> {true, true}));
}

TEST(RemoteDisplayTopology, SharedNormalCaptureIsNotRecreatedOrColorMutated) {
  remote_display_topology::coordinator_t coordinator;
  int creations = 0, finalizations = 0;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [&](const auto &, const auto &, const auto &) { ++creations; return true; },
    .apply_composed_topology = [](const auto &) { return true; },
    .observe_shared_mode = [](const auto &) { return std::optional<remote_display_topology::mode_t> {{3840, 2160, 120, false}}; },
    .finalize_mode = [&](const auto &, auto &mode, bool allow_mutation) {
      ++finalizations;
      EXPECT_FALSE(allow_mutation);
      // Read-only verification finds the shared source SDR.
      mode.hdr = false;
      return true;
    },
    .exact_target_has_current_mode_and_dxgi = [](const auto &, const auto &) { return std::optional<std::string> {"Virtual-1"}; },
  });
  const auto game = coordinator.reserve_normal_game_identity("client", "Game", {3840, 2160, 120, false});
  auto capture = coordinator.retain_normal_game_capture("client", game.token);
  ASSERT_TRUE(capture);
  const auto result = coordinator.activate_or_resume("client", "Monitor", {3840, 2160, 120, true}, 1);
  ASSERT_TRUE(result.ready);
  EXPECT_FALSE(result.hdr_enabled);
  EXPECT_EQ(creations, 0);
  EXPECT_EQ(finalizations, 1);
}

TEST(RemoteDisplayTopology, UnverifiedSdrOnSharedHdrCaptureIsNotReady) {
  remote_display_topology::coordinator_t coordinator;
  int capture_checks = 0;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
    .apply_composed_topology = [](const auto &) { return true; },
    .observe_shared_mode = [](const auto &) { return std::optional<remote_display_topology::mode_t> {{3840, 2160, 120, true}}; },
    .finalize_mode = [](const auto &, auto &mode, bool allow_mutation) {
      EXPECT_FALSE(mode.hdr);  // Also the source request for RTX HDR.
      EXPECT_FALSE(allow_mutation);
      return false;  // The shared source remains HDR.
    },
    .exact_target_has_current_mode_and_dxgi = [&](const auto &, const auto &) {
      ++capture_checks;
      return std::optional<std::string> {"Virtual-1"};
    },
  });
  const auto game = coordinator.reserve_normal_game_identity("client", "Game", {3840, 2160, 120, true});
  auto capture = coordinator.retain_normal_game_capture("client", game.token);
  ASSERT_TRUE(capture);
  const auto result = coordinator.activate_or_resume("client", "Monitor", {3840, 2160, 120, false}, 1);
  EXPECT_TRUE(result.accepted);
  EXPECT_FALSE(result.ready);
  EXPECT_TRUE(result.retryable);
  EXPECT_EQ(capture_checks, 0);  // Color failure prevents readiness publication.
}

TEST(RemoteDisplayTopology, SharedModeMismatchNeverMovesLivePeerBeforeVerification) {
  remote_display_topology::coordinator_t coordinator;
  coordinator.set_layout(layout({{"peer", {{"anchor_kind", "client"}, {"anchor_id", "game"}, {"edge", "right"}, {"alignment", "start"}, {"gap_px", 0}}}}));
  remote_display_topology::mode_t actual {1920, 1080, 60, false};
  std::vector<remote_display_topology::node_t> applied;
  int applies = 0;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [&](const auto &id, const auto &, const auto &mode) {
      if (id == "game") actual = mode;
      return true;
    },
    .apply_composed_topology = [&](const auto &nodes) { ++applies; applied = nodes; return true; },
    .observe_shared_mode = [&](const auto &id) -> std::optional<remote_display_topology::mode_t> { return id == "game" ? std::optional {actual} : std::nullopt; },
    .finalize_mode = [](const auto &, auto &, bool) { return true; },
    .exact_target_has_current_mode_and_dxgi = [&](const auto &id, const auto &mode) -> std::optional<std::string> {
      if (id == "game" && (mode.width != actual.width || mode.height != actual.height || mode.refresh_hz != actual.refresh_hz)) return std::nullopt;
      return "DISPLAY";
    },
  });
  const auto game = coordinator.reserve_normal_game_identity("game", "Game", actual);
  auto capture = coordinator.retain_normal_game_capture("game", game.token);
  ASSERT_TRUE(capture);
  ASSERT_TRUE(coordinator.activate_or_resume("peer", "Peer", {1920, 1080, 60, false}, 1).ready);
  auto peer_x = [&] {
    const auto peer = std::find_if(applied.begin(), applied.end(), [](const auto &node) { return node.id == "peer"; });
    EXPECT_NE(peer, applied.end());
    return peer == applied.end() ? -1 : peer->x;
  };
  ASSERT_EQ(peer_x(), 1920);
  const int before = applies;
  const auto mismatch = coordinator.activate_or_resume("game", "Monitor", {3840, 2160, 120, false}, 1);
  EXPECT_TRUE(mismatch.accepted);
  EXPECT_FALSE(mismatch.ready);
  EXPECT_TRUE(mismatch.retryable);
  EXPECT_EQ(applies, before);
  EXPECT_EQ(peer_x(), 1920);
  EXPECT_TRUE(coordinator.reapply_composed_topology());
  EXPECT_EQ(peer_x(), 1920);
  const auto other = coordinator.activate_or_resume("other", "Other", {1280, 720, 60, false}, 1);
  EXPECT_TRUE(other.ready);
  EXPECT_EQ(peer_x(), 1920);
  EXPECT_TRUE(coordinator.explicit_release("other", 1, "test release"));
  EXPECT_EQ(peer_x(), 1920);

  coordinator.release_normal_game_identity("game", game.token);
  capture.reset();
  coordinator.release_drained_normal_game_identities();
  EXPECT_TRUE(coordinator.reapply_composed_topology());  // Uses the observed old footprint.
  EXPECT_EQ(peer_x(), 1920);
  ASSERT_TRUE(coordinator.activate_or_resume("game", "Monitor", {3840, 2160, 120, false}, 2).ready);
  EXPECT_EQ(peer_x(), 3840);  // Only after the exact output has the new mode.
}

TEST(RemoteDisplayTopology, DisconnectingUnverifiedMonitorDoesNotMoveItsNormalOwner) {
  remote_display_topology::coordinator_t coordinator;
  int applies = 0;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
    .apply_composed_topology = [&](const auto &) { ++applies; return true; },
    .observe_shared_mode = [](const auto &) { return std::optional<remote_display_topology::mode_t> {{1920, 1080, 60, false}}; },
    .finalize_mode = [](const auto &, auto &, bool) { return true; },
    .exact_target_has_current_mode_and_dxgi = [](const auto &, const auto &) -> std::optional<std::string> { return "DISPLAY"; },
    .terminate_owned_display = [](const auto &) { return true; },
  });
  const auto game = coordinator.reserve_normal_game_identity("game", "Game", {1920, 1080, 60, false});
  auto capture = coordinator.retain_normal_game_capture("game", game.token);
  ASSERT_TRUE(capture);
  ASSERT_TRUE(coordinator.activate_or_resume("peer", "Peer", {1280, 720, 60, false}, 1).ready);
  ASSERT_FALSE(coordinator.activate_or_resume("game", "Monitor", {3840, 2160, 120, false}, 1).ready);
  coordinator.set_layout(layout({{"peer", {{"anchor_kind", "client"}, {"anchor_id", "game"}, {"edge", "right"}, {"alignment", "start"}, {"gap_px", 300}}}}));
  EXPECT_TRUE(coordinator.explicit_release("game", 1, "disconnect monitor"));
  EXPECT_EQ(applies, 2);  // Existing release composition uses the observed footprint.
  EXPECT_TRUE(coordinator.reapply_composed_topology());
  EXPECT_EQ(applies, 3);
  coordinator.release_normal_game_identity("game", game.token);
  capture.reset();
  coordinator.release_drained_normal_game_identities();
  EXPECT_EQ(applies, 4);  // Normal output removal waits for capture drain.
}

TEST(RemoteDisplayTopology, UnknownSharedGeometryStillAllowsIndependentTerminalCleanup) {
  remote_display_topology::coordinator_t coordinator;
  bool observation_available = true;
  bool removal_available = false;
  int applies = 0;
  std::vector<std::string> removed;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
    .apply_composed_topology = [&](const auto &) { ++applies; return true; },
    .observe_shared_mode = [&](const auto &) -> std::optional<remote_display_topology::mode_t> {
      return observation_available ? std::optional<remote_display_topology::mode_t> {{1920, 1080, 60, false}} : std::nullopt;
    },
    .finalize_mode = [](const auto &, auto &, bool) { return true; },
    .exact_target_has_current_mode_and_dxgi = [](const auto &, const auto &) { return std::optional<std::string> {"DISPLAY"}; },
    .terminate_owned_display = [&](const auto &id) { if (!removal_available) return false; removed.push_back(id); return true; },
  });
  const auto game = coordinator.reserve_normal_game_identity("game", "Game", {1920, 1080, 60, false});
  auto capture = coordinator.retain_normal_game_capture("game", game.token);
  ASSERT_TRUE(capture);
  ASSERT_TRUE(coordinator.activate_or_resume("peer", "Peer", {1280, 720, 60, false}, 1).ready);
  const auto other_game = coordinator.reserve_normal_game_identity("other-game", "Other", {1280, 720, 60, false});
  ASSERT_TRUE(other_game.accepted);
  ASSERT_FALSE(coordinator.activate_or_resume("game", "Monitor", {3840, 2160, 120, false}, 1).ready);
  const int before = applies;
  observation_available = false;
  EXPECT_FALSE(coordinator.reapply_composed_topology());
  EXPECT_FALSE(coordinator.explicit_release("peer", 1, "disconnect peer"));
  coordinator.release_normal_game_identity("other-game", other_game.token);
  EXPECT_EQ(applies, before);
  EXPECT_TRUE(removed.empty());
  EXPECT_EQ(coordinator.managed_client_identity_count(), 3u);
  removal_available = true;
  coordinator.release_drained_normal_game_identities();
  EXPECT_EQ(applies, before);
  EXPECT_EQ(removed, (std::vector<std::string> {"other-game", "peer"}));
  EXPECT_EQ(coordinator.managed_client_identity_count(), 1u);
}

TEST(RemoteDisplayTopology, SharedModeMismatchIsConfiguredAfterCaptureDrains) {
  remote_display_topology::coordinator_t coordinator;
  int creates = 0;
  remote_display_topology::mode_t actual {1920, 1080, 60, false};
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [&](const auto &, const auto &, const auto &requested) {
      ++creates;
      actual = requested;
      return true;
    },
    .apply_composed_topology = [](const auto &) { return true; },
    .observe_shared_mode = [&](const auto &) { return std::optional {actual}; },
    .finalize_mode = [](const auto &, auto &, bool) { return true; },
    .exact_target_has_current_mode_and_dxgi = [&](const auto &, const auto &requested) -> std::optional<std::string> {
      if (requested.width != actual.width || requested.height != actual.height || requested.refresh_hz != actual.refresh_hz) return std::nullopt;
      return "Virtual-1";
    },
  });
  const auto game = coordinator.reserve_normal_game_identity("client", "Game", actual);
  auto capture = coordinator.retain_normal_game_capture("client", game.token);
  ASSERT_TRUE(capture);
  const auto first = coordinator.activate_or_resume("client", "Monitor", {3840, 2160, 120, false}, 1);
  EXPECT_TRUE(first.accepted);
  EXPECT_FALSE(first.ready);
  EXPECT_EQ(creates, 0);
  coordinator.release_normal_game_identity("client", game.token);
  capture.reset();
  coordinator.release_drained_normal_game_identities();
  const auto retry = coordinator.activate_or_resume("client", "Monitor", {3840, 2160, 120, false}, 2);
  EXPECT_TRUE(retry.ready);
  EXPECT_EQ(creates, 1);
  EXPECT_EQ(actual.width, 3840);
  EXPECT_EQ(actual.refresh_hz, 120);
}

TEST(RemoteDisplayTopology, DeferredReconfigurationRetriesUntilGeometryIsObserved) {
  remote_display_topology::coordinator_t coordinator;
  int creates = 0, applies = 0, color_checks = 0;
  remote_display_topology::mode_t actual {1920, 1080, 60, false};
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [&](const auto &, const auto &, const auto &requested) {
      ++creates;
      // A successful producer call may not yet have applied the geometry.
      if (creates == 3) actual = requested;
      return true;
    },
    .apply_composed_topology = [&](const auto &) { ++applies; return true; },
    .observe_shared_mode = [&](const auto &) -> std::optional<remote_display_topology::mode_t> {
      if (creates == 2) return std::nullopt;
      return actual;
    },
    .finalize_mode = [&](const auto &, auto &, bool) { return ++color_checks > 1; },
    .exact_target_has_current_mode_and_dxgi = [&](const auto &, const auto &requested) -> std::optional<std::string> {
      if (requested.width != actual.width || requested.height != actual.height || requested.refresh_hz != actual.refresh_hz) return std::nullopt;
      return "Virtual-1";
    },
  });
  const auto game = coordinator.reserve_normal_game_identity("client", "Game", actual);
  auto capture = coordinator.retain_normal_game_capture("client", game.token);
  ASSERT_TRUE(capture);
  const remote_display_topology::mode_t desired {3840, 2160, 120, false};
  ASSERT_FALSE(coordinator.activate_or_resume("client", "Monitor", desired, 1).ready);
  EXPECT_EQ(creates, 0);
  coordinator.release_normal_game_identity("client", game.token);
  capture.reset();
  coordinator.release_drained_normal_game_identities();
  const int before = applies;
  EXPECT_FALSE(coordinator.activate_or_resume("client", "Monitor", desired, 2).ready);
  EXPECT_EQ(creates, 1);
  EXPECT_FALSE(coordinator.activate_or_resume("client", "Monitor", desired, 3).ready);
  EXPECT_EQ(creates, 2);
  EXPECT_EQ(applies, before);
  EXPECT_FALSE(coordinator.activate_or_resume("client", "Monitor", desired, 4).ready);  // Geometry matches, but color does not yet.
  EXPECT_EQ(creates, 3);
  EXPECT_EQ(applies, before + 1);
  EXPECT_TRUE(coordinator.activate_or_resume("client", "Monitor", desired, 5).ready);
  EXPECT_EQ(creates, 3);  // Verified geometry clears the retry obligation.
  coordinator.transport_lost("client", 5);
  EXPECT_TRUE(coordinator.activate_or_resume("client", "Monitor", desired, 6).ready);
  EXPECT_EQ(creates, 3);
}

TEST(RemoteDisplayTopology, PendingOrPausedNormalOwnerIsNotReconfigured) {
  remote_display_topology::coordinator_t coordinator;
  int creates = 0;
  bool allow_mutation = true;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [&](const auto &, const auto &, const auto &) { ++creates; return true; },
    .apply_composed_topology = [](const auto &) { return true; },
    .observe_shared_mode = [](const auto &) { return std::optional<remote_display_topology::mode_t> {{1920, 1080, 60, false}}; },
    .finalize_mode = [&](const auto &, auto &, bool allowed) { allow_mutation = allowed; return true; },
    .exact_target_has_current_mode_and_dxgi = [](const auto &, const auto &) { return std::optional<std::string> {"Virtual-1"}; },
  });
  ASSERT_TRUE(coordinator.reserve_normal_game_identity("client", "Game", {1920, 1080, 60, false}).accepted);
  ASSERT_TRUE(coordinator.activate_or_resume("client", "Monitor", {1920, 1080, 60, false}, 1).ready);
  EXPECT_FALSE(allow_mutation);
  EXPECT_EQ(creates, 0);
}

TEST(RemoteDisplayTopology, ExclusiveRetrySetsColorAfterGeometryEvenWhenCreateDoesNot) {
  remote_display_topology::coordinator_t coordinator;
  bool actual_hdr = false;
  int creates = 0, color_sets = 0;
  remote_display_topology::mode_t actual {1920, 1080, 60, false};
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [&](const auto &, const auto &, const auto &mode) {
      ++creates;
      actual.width = mode.width; actual.height = mode.height; actual.refresh_hz = mode.refresh_hz;
      return true;  // The producer intentionally does not change HDR.
    },
    .apply_composed_topology = [](const auto &) { return true; },
    .observe_shared_mode = [&](const auto &) { return std::optional {actual}; },
    .finalize_mode = [&](const auto &, auto &mode, bool allow_mutation) {
      if (allow_mutation) { ++color_sets; actual_hdr = mode.hdr; }
      return actual_hdr == mode.hdr;
    },
    .exact_target_has_current_mode_and_dxgi = [&](const auto &, const auto &mode) -> std::optional<std::string> {
      return actual_hdr == mode.hdr ? std::optional<std::string> {"DISPLAY"} : std::nullopt;
    },
  });
  const auto game = coordinator.reserve_normal_game_identity("client", "Game", actual);
  auto capture = coordinator.retain_normal_game_capture("client", game.token);
  ASSERT_TRUE(capture);
  const auto first = coordinator.activate_or_resume("client", "Monitor", {1920, 1080, 60, true}, 1);
  ASSERT_FALSE(first.ready);
  EXPECT_EQ(color_sets, 0);
  coordinator.release_normal_game_identity("client", game.token);
  capture.reset();
  coordinator.release_drained_normal_game_identities();
  EXPECT_TRUE(coordinator.activate_or_resume("client", "Monitor", {1920, 1080, 60, true}, 2).ready);
  EXPECT_EQ(creates, 1);
  EXPECT_EQ(color_sets, 1);
}

TEST(RemoteDisplayTopology, RetainedMonitorChangedModeIsReconfiguredAfterTransportLoss) {
  remote_display_topology::coordinator_t coordinator;
  int creates = 0;
  remote_display_topology::mode_t actual {};
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [&](const auto &, const auto &, const auto &requested) { ++creates; actual = requested; return true; },
    .apply_composed_topology = [](const auto &) { return true; },
    .observe_shared_mode = [&](const auto &) { return std::optional {actual}; },
    .finalize_mode = [](const auto &, auto &, bool) { return true; },
    .exact_target_has_current_mode_and_dxgi = [&](const auto &, const auto &requested) -> std::optional<std::string> {
      if (requested.width != actual.width || requested.refresh_hz != actual.refresh_hz) return std::nullopt;
      return "Virtual-1";
    },
  });
  ASSERT_TRUE(coordinator.activate_or_resume("client", "Monitor", {1920, 1080, 60, false}, 1).ready);
  coordinator.transport_lost("client", 1);
  EXPECT_TRUE(coordinator.activate_or_resume("client", "Monitor", {3840, 2160, 120, false}, 2).ready);
  EXPECT_EQ(creates, 2);
  EXPECT_EQ(actual.width, 3840);
}

TEST(RemoteDisplayTopology, ExclusiveModeChangeDoesNotRecreateAfterColorFailure) {
  remote_display_topology::coordinator_t coordinator;
  int creates = 0, color_checks = 0;
  remote_display_topology::mode_t actual {};
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [&](const auto &, const auto &, const auto &requested) {
      ++creates;
      if (creates == 1 || creates == 4) actual = requested;
      return true;
    },
    .apply_composed_topology = [](const auto &) { return true; },
    .observe_shared_mode = [&](const auto &) -> std::optional<remote_display_topology::mode_t> {
      return creates == 3 ? std::nullopt : std::optional {actual};
    },
    .finalize_mode = [&](const auto &, auto &, bool) { return ++color_checks != 2; },
    .exact_target_has_current_mode_and_dxgi = [&](const auto &, const auto &requested) -> std::optional<std::string> {
      if (requested.width != actual.width || requested.height != actual.height || requested.refresh_hz != actual.refresh_hz) return std::nullopt;
      return "Virtual-1";
    },
  });
  ASSERT_TRUE(coordinator.activate_or_resume("client", "Monitor", {1920, 1080, 60, false}, 1).ready);
  coordinator.transport_lost("client", 1);
  const remote_display_topology::mode_t desired {3840, 2160, 120, true};
  EXPECT_FALSE(coordinator.activate_or_resume("client", "Monitor", desired, 2).ready);
  EXPECT_EQ(creates, 2);
  EXPECT_FALSE(coordinator.activate_or_resume("client", "Monitor", desired, 3).ready);
  EXPECT_EQ(creates, 3);
  EXPECT_FALSE(coordinator.activate_or_resume("client", "Monitor", desired, 4).ready);  // Geometry matches, color does not yet.
  EXPECT_EQ(creates, 4);
  EXPECT_TRUE(coordinator.activate_or_resume("client", "Monitor", desired, 5).ready);
  EXPECT_EQ(creates, 4);  // The observed mode did not need a destructive replacement.
}

TEST(RemoteDisplayTopology, PlatformModeFallbackDoesNotReplaceRetainedClientRequest) {
  remote_display_topology::coordinator_t coordinator;
  remote_display_topology::mode_t applied;
  remote_display_topology::mode_t verified;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
    .resolve_mode = [](const auto &, auto &mode) {
      mode.width = 2560;
      mode.height = 1440;
      mode.refresh_hz = 120;
    },
    .apply_composed_topology = [&applied](const auto &nodes) {
      applied = nodes.front().configured_mode;
      return true;
    },
    .exact_target_has_current_mode_and_dxgi = [&verified](const auto &, const auto &mode) {
      verified = mode;
      return std::optional<std::string> {"DP-1"};
    },
  });

  ASSERT_TRUE(coordinator.activate_or_resume("mac", "Mac", {3024, 1890, 120, false}, 1).ready);
  EXPECT_EQ(applied.width, 2560);
  EXPECT_EQ(applied.height, 1440);
  EXPECT_EQ(applied.refresh_hz, 120);
  EXPECT_EQ(verified.width, 2560);
  EXPECT_EQ(verified.height, 1440);

  // A later reapply starts from the retained client request and resolves it
  // again, rather than permanently replacing it with the platform fallback.
  ASSERT_TRUE(coordinator.reapply_composed_topology());
  EXPECT_EQ(applied.width, 2560);
  EXPECT_EQ(applied.height, 1440);
}

TEST(RemoteDisplayTopology, RemoteMonitorExtendsExistingPhysicalDesktop) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<remote_display_topology::node_t> composed;
  coordinator.set_physical_baseline({{
    .id = "physical-one",
    .label = "Host Display",
    .physical = true,
    .active = true,
    .x = 100,
    .y = 0,
    .configured_mode = {1920, 1080, 60},
  }});
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
    .apply_composed_topology = [&composed](const auto &nodes) {
      composed = nodes;
      return true;
    },
    .exact_target_has_current_mode_and_dxgi = [](const auto &, const auto &) {
      return std::optional<std::string> {"\\\\.\\DISPLAY7"};
    },
  });

  ASSERT_TRUE(coordinator.activate_or_resume("client", "Client", {1280, 720, 60}, 1).ready);
  ASSERT_EQ(composed.size(), 2);
  EXPECT_TRUE(composed[0].physical);
  EXPECT_EQ(composed[0].id, "physical-one");
  EXPECT_FALSE(composed[1].physical);
  EXPECT_EQ(composed[1].id, "client");
  EXPECT_EQ(composed[1].x, 2020);
}

TEST(RemoteDisplayTopology, RemoteMonitorUsesLogicalFootprintOfScaledPhysicalDesktop) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<remote_display_topology::node_t> composed;
  remote_display_topology::node_t physical {
    .id = "scaled-physical",
    .label = "Scaled 4K Display",
    .physical = true,
    .active = true,
    .x = 0,
    .y = 0,
    .configured_mode = {3840, 2160, 120},
  };
  physical.layout_width = 1920;
  physical.layout_height = 1080;
  coordinator.set_physical_baseline({physical});
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
    .apply_composed_topology = [&composed](const auto &nodes) {
      composed = nodes;
      return true;
    },
    .exact_target_has_current_mode_and_dxgi = [](const auto &, const auto &) {
      return std::optional<std::string> {"Virtual-1"};
    },
  });

  ASSERT_TRUE(coordinator.activate_or_resume("client", "Client", {3024, 1890, 120}, 1).ready);
  ASSERT_EQ(composed.size(), 2);
  EXPECT_EQ(composed[0].configured_mode.width, 3840);
  EXPECT_EQ(composed[1].x, 1920);
}

TEST(RemoteDisplayTopology, RemoteMonitorExtendsPreexistingStreamedVirtualDisplay) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<remote_display_topology::node_t> composed;
  coordinator.set_physical_baseline({{
    .id = "game-client",
    .device_id = "shared-game-vdd",
    .label = "Existing Stream",
    .preexisting = true,
    .physical = false,
    .active = true,
    .configured_mode = {2560, 1440, 60},
  }});
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
    .apply_composed_topology = [&composed](const auto &nodes) {
      composed = nodes;
      return true;
    },
    .exact_target_has_current_mode_and_dxgi = [](const auto &, const auto &) {
      return std::optional<std::string> {"\\\\.\\DISPLAY8"};
    },
  });

  ASSERT_TRUE(coordinator.activate_or_resume("monitor-client", "Monitor", {1920, 1080, 60}, 1).ready);
  ASSERT_EQ(composed.size(), 2);
  EXPECT_TRUE(composed[0].preexisting);
  EXPECT_FALSE(composed[0].physical);
  EXPECT_EQ(composed[0].id, "game-client");
  EXPECT_EQ(composed[0].device_id, "shared-game-vdd");
  EXPECT_EQ(composed[1].x, 2560);
}

TEST(RemoteDisplayTopology, OneIdentityCoversNormalGameAndRemoteMonitorAndCapacityIsFour) {
  remote_display_topology::coordinator_t coordinator;
  coordinator.set_runtime_callbacks({.create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; }, .apply_composed_topology = [](const auto &) { return true; }, .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) { return std::optional<std::string> {"\\\\.\\DISPLAY" + uuid}; }});
  EXPECT_TRUE(coordinator.reserve_normal_game_identity("one", "One", {}).accepted);
  EXPECT_TRUE(coordinator.activate_or_resume("one", "One", {}, 1).accepted);
  EXPECT_TRUE(coordinator.activate_or_resume("two", "Two", {}, 1).accepted);
  EXPECT_TRUE(coordinator.activate_or_resume("three", "Three", {}, 1).accepted);
  EXPECT_TRUE(coordinator.activate_or_resume("four", "Four", {}, 1).accepted);
  EXPECT_FALSE(coordinator.activate_or_resume("five", "Five", {}, 1).accepted);
}

TEST(RemoteDisplayTopology, NormalReservationRejectsBeforeCreateAndRollsBackOnlyItsIdentity) {
  remote_display_topology::coordinator_t coordinator;
  int creates = 0;
  coordinator.set_runtime_callbacks({.create_or_reclaim = [&creates](const auto &, const auto &, const auto &) { ++creates; return true; }, .apply_composed_topology = [](const auto &) { return true; }, .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) { return std::optional<std::string> {uuid}; }});
  const auto normal = coordinator.reserve_normal_game_identity("normal", "Normal", {});
  ASSERT_TRUE(normal.accepted);
  EXPECT_TRUE(coordinator.activate_or_resume("rm-1", "RM 1", {}, 1).accepted);
  EXPECT_TRUE(coordinator.activate_or_resume("rm-2", "RM 2", {}, 1).accepted);
  EXPECT_TRUE(coordinator.activate_or_resume("rm-3", "RM 3", {}, 1).accepted);
  EXPECT_FALSE(coordinator.reserve_normal_game_identity("fifth", "Fifth", {}).accepted);
  EXPECT_EQ(creates, 3);

  coordinator.rollback_normal_game_identity("normal", normal.token);
  const auto replacement = coordinator.reserve_normal_game_identity("fifth", "Fifth", {});
  EXPECT_TRUE(replacement.accepted);
  coordinator.rollback_normal_game_identity("fifth", normal.token);
  EXPECT_EQ(coordinator.snapshot({})["capacity"]["used"], 4);
}

TEST(RemoteDisplayTopology, NormalReservationCanRecomposeThroughPlatformRuntime) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<remote_display_topology::node_t> composed;
  coordinator.set_runtime_callbacks({
    .apply_composed_topology = [&composed](const auto &nodes) {
      composed = nodes;
      return true;
    },
  });

  ASSERT_TRUE(coordinator.reserve_normal_game_identity("normal", "Normal Game", {2560, 1440, 120}).accepted);
  ASSERT_TRUE(coordinator.reapply_composed_topology());
  ASSERT_EQ(composed.size(), 1);
  EXPECT_EQ(composed.front().id, "normal");
  EXPECT_EQ(composed.front().configured_mode.width, 2560);
  EXPECT_EQ(composed.front().configured_mode.height, 1440);
  EXPECT_EQ(composed.front().configured_mode.refresh_hz, 120);
}

TEST(RemoteDisplayTopology, LinuxCrossClientResumeRetainsOneAppOwnedDisplay) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<remote_display_topology::node_t> composed;
  std::vector<std::string> removed;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
    .apply_composed_topology = [&](const auto &nodes) { composed = nodes; return true; },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) { return std::optional<std::string> {uuid}; },
    .remove_owned_display = [&](const auto &uuid) { removed.push_back(uuid); return true; },
  });
  const auto app = coordinator.reserve_normal_game_identity("deck", "Deck", {2560, 1440, 120});
  ASSERT_TRUE(app.accepted);
  // Disconnecting the transport leaves the app and its display lease alive.
  const std::string owner {platf::linux_private_display::resume_policy::reservation_owner("mac", "deck", app.token)};
  const auto resumed = coordinator.reserve_normal_game_identity(owner, "Mac", {3024, 1890, 120, true});
  ASSERT_TRUE(resumed.accepted);
  EXPECT_FALSE(resumed.newly_reserved);
  EXPECT_EQ(resumed.token, app.token);
  ASSERT_TRUE(coordinator.reapply_composed_topology());
  ASSERT_EQ(composed.size(), 1);
  EXPECT_EQ(composed.front().id, "deck");
  EXPECT_EQ(composed.front().label, "Mac");
  EXPECT_EQ(composed.front().configured_mode.width, 3024);
  EXPECT_EQ(composed.front().configured_mode.height, 1890);
  EXPECT_EQ(composed.front().configured_mode.refresh_hz, 120);
  EXPECT_TRUE(composed.front().configured_mode.hdr);

  // Only an explicit Remote Monitor request adds the Mac's separate output.
  ASSERT_TRUE(coordinator.activate_or_resume("mac", "Mac", {3024, 1890, 120}, 1).ready);
  ASSERT_EQ(composed.size(), 2);
  coordinator.release_normal_game_identity("deck", app.token);
  ASSERT_EQ(composed.size(), 1);
  EXPECT_EQ(composed.front().id, "mac");
  EXPECT_EQ(removed, std::vector<std::string> {"deck"});
}

TEST(RemoteDisplayTopology, NormalReservationResolvesHdrCapabilityBeforeRecompose) {
  remote_display_topology::coordinator_t coordinator;
  remote_display_topology::mode_t applied;
  coordinator.set_runtime_callbacks({
    .resolve_mode = [](const auto &, auto &mode) { mode.hdr = false; },
    .apply_composed_topology = [&applied](const auto &nodes) {
      applied = nodes.front().configured_mode;
      return true;
    },
  });

  ASSERT_TRUE(coordinator.reserve_normal_game_identity("normal", "Normal Game", {3840, 2160, 120, true}).accepted);
  ASSERT_TRUE(coordinator.reapply_composed_topology());
  EXPECT_FALSE(applied.hdr);
  EXPECT_FALSE(coordinator.snapshot({})["nodes"][0]["mode"]["hdr"]);
}

TEST(RemoteDisplayTopology, SharedNormalAndMonitorIdentityCountsOnceAndReleasesIndependently) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<remote_display_topology::mode_t> applied;
  coordinator.set_runtime_callbacks({.create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; }, .apply_composed_topology = [&applied](const auto &nodes) { if (!nodes.empty()) applied.push_back(nodes.front().configured_mode); return true; }, .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) { return std::optional<std::string> {uuid}; }});
  const auto normal = coordinator.reserve_normal_game_identity("same", "Same", {2560, 1440, 120, true});
  ASSERT_TRUE(normal.accepted);
  ASSERT_TRUE(coordinator.reapply_composed_topology());
  EXPECT_TRUE(coordinator.activate_or_resume("same", "Same", {1920, 1080, 60, false}, 7).accepted);
  EXPECT_EQ(coordinator.snapshot({})["capacity"]["used"], 1);
  ASSERT_GE(applied.size(), 2u);
  EXPECT_EQ(applied.back().width, 1920);
  EXPECT_FALSE(applied.back().hdr);

  coordinator.explicit_release("same", 7, "monitor done");
  EXPECT_EQ(coordinator.snapshot({})["capacity"]["used"], 1);
  EXPECT_EQ(applied.back().width, 2560);
  EXPECT_EQ(applied.back().height, 1440);
  EXPECT_EQ(applied.back().refresh_hz, 120);
  EXPECT_TRUE(applied.back().hdr);

  coordinator.release_normal_game_identity("same", normal.token);
  EXPECT_EQ(coordinator.snapshot({})["capacity"]["used"], 0);
}

TEST(RemoteDisplayTopology, AppExitWaitsForEveryCaptureBeforeMutatingTopology) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<std::string> operations;
  coordinator.set_runtime_callbacks({
    .apply_composed_topology = [&](const auto &) {
      operations.emplace_back("apply");
      return true;
    },
    .remove_owned_display = [&](const auto &uuid) {
      operations.push_back("remove:" + uuid);
      return true;
    },
  });
  const auto app = coordinator.reserve_normal_game_identity("game", "Game", {});
  auto rtsp = coordinator.retain_normal_game_capture("game", app.token);
  auto webrtc = coordinator.retain_normal_game_capture("game", app.token);
  ASSERT_TRUE(rtsp);
  ASSERT_TRUE(webrtc);
  EXPECT_FALSE(coordinator.normal_game_release_pending());

  coordinator.release_normal_game_identity("game", app.token);
  EXPECT_TRUE(coordinator.normal_game_release_pending());
  EXPECT_FALSE(coordinator.retain_normal_game_capture("game", app.token));
  coordinator.release_drained_normal_game_identities();
  EXPECT_TRUE(operations.empty());
  EXPECT_EQ(coordinator.managed_client_identity_count(), 1u);

  rtsp.reset();
  coordinator.release_drained_normal_game_identities();
  EXPECT_TRUE(operations.empty());
  webrtc.reset();
  // A reference destructor may run on the video thread or a failed startup
  // path. Only the caller holding the lifecycle gate may change the display.
  EXPECT_TRUE(operations.empty());
  coordinator.release_drained_normal_game_identities();
  EXPECT_EQ(operations, (std::vector<std::string> {"apply", "remove:game"}));
  EXPECT_EQ(coordinator.managed_client_identity_count(), 0u);
  EXPECT_FALSE(coordinator.normal_game_release_pending());
  coordinator.release_drained_normal_game_identities();
  EXPECT_EQ(operations.size(), 2u);
}

TEST(RemoteDisplayTopology, RemoteMonitorWaitsForRetiringNormalCaptureBeforeTouchingDisplay) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<std::string> operations;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [&](const auto &, const auto &, const auto &) {
      operations.emplace_back("create");
      return true;
    },
    .apply_composed_topology = [&](const auto &) {
      operations.emplace_back("apply");
      return true;
    },
    .exact_target_has_current_mode_and_dxgi = [](const auto &, const auto &) {
      return std::optional<std::string> {"monitor-output"};
    },
    .remove_owned_display = [&](const auto &) {
      operations.emplace_back("remove");
      return true;
    },
  });

  const auto game = coordinator.reserve_normal_game_identity("same", "Game", {2560, 1440, 120, true});
  auto capture = coordinator.retain_normal_game_capture("same", game.token);
  ASSERT_TRUE(capture);
  coordinator.release_normal_game_identity("same", game.token);

  const auto blocked = coordinator.activate_or_resume("same", "Monitor", {1920, 1080, 60, false}, 7);
  EXPECT_FALSE(blocked.accepted);
  EXPECT_FALSE(blocked.ready);
  EXPECT_TRUE(blocked.retryable);
  EXPECT_TRUE(operations.empty());

  capture.reset();
  coordinator.release_drained_normal_game_identities();
  EXPECT_EQ(operations, (std::vector<std::string> {"apply", "remove"}));

  const auto retry = coordinator.activate_or_resume("same", "Monitor", {1920, 1080, 60, false}, 7);
  EXPECT_TRUE(retry.accepted);
  EXPECT_TRUE(retry.ready);
  EXPECT_EQ(retry.output, "monitor-output");
  EXPECT_EQ(operations, (std::vector<std::string> {"apply", "remove", "create", "apply"}));
}

TEST(RemoteDisplayTopology, ExistingMonitorResumeDoesNotReconfigureWhileNormalCaptureDrains) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<remote_display_topology::mode_t> applied;
  int creates = 0;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [&](const auto &, const auto &, const auto &) {
      ++creates;
      return true;
    },
    .apply_composed_topology = [&](const auto &nodes) {
      if (!nodes.empty()) applied.push_back(nodes.front().configured_mode);
      return true;
    },
    .exact_target_has_current_mode_and_dxgi = [](const auto &, const auto &) {
      return std::optional<std::string> {"monitor-output"};
    },
  });

  ASSERT_TRUE(coordinator.activate_or_resume("same", "Monitor", {1920, 1080, 60, false}, 1).ready);
  const auto game = coordinator.reserve_normal_game_identity("same", "Game", {2560, 1440, 120, true});
  auto capture = coordinator.retain_normal_game_capture("same", game.token);
  ASSERT_TRUE(capture);
  coordinator.release_normal_game_identity("same", game.token);
  const auto apply_count = applied.size();

  const auto unchanged = coordinator.activate_or_resume("same", "Monitor", {1920, 1080, 60, false}, 2);
  EXPECT_FALSE(unchanged.accepted);
  EXPECT_FALSE(unchanged.ready);
  EXPECT_TRUE(unchanged.retryable);
  EXPECT_FALSE(coordinator.snapshot("same", 2).accepted);
  EXPECT_TRUE(coordinator.snapshot("same", 1).ready);
  EXPECT_EQ(applied.size(), apply_count);
  EXPECT_EQ(creates, 1);

  const auto changed = coordinator.activate_or_resume("same", "Monitor", {3840, 2160, 120, true}, 3);
  EXPECT_FALSE(changed.accepted);
  EXPECT_FALSE(changed.ready);
  EXPECT_TRUE(changed.retryable);
  EXPECT_FALSE(coordinator.snapshot("same", 3).accepted);
  EXPECT_TRUE(coordinator.snapshot("same", 1).ready);
  EXPECT_EQ(applied.size(), apply_count);
  EXPECT_EQ(creates, 1);

  capture.reset();
  coordinator.release_drained_normal_game_identities();
  const auto retried = coordinator.activate_or_resume("same", "Monitor", {3840, 2160, 120, true}, 3);
  EXPECT_TRUE(retried.ready);
  ASSERT_GT(applied.size(), apply_count);
  EXPECT_EQ(applied.back().width, 3840);
  EXPECT_EQ(applied.back().height, 2160);
  EXPECT_EQ(applied.back().refresh_hz, 120);
  EXPECT_TRUE(applied.back().hdr);
  EXPECT_EQ(creates, 1);
}

TEST(RemoteDisplayTopology, MonitorReleaseDefersTopologyUntilNormalCaptureDrains) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<std::string> operations;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [&](const auto &, const auto &, const auto &) {
      operations.emplace_back("create");
      return true;
    },
    .apply_composed_topology = [&](const auto &) {
      operations.emplace_back("apply");
      return true;
    },
    .exact_target_has_current_mode_and_dxgi = [](const auto &, const auto &) {
      return std::optional<std::string> {"monitor-output"};
    },
    .remove_owned_display = [&](const auto &) {
      operations.emplace_back("remove");
      return true;
    },
  });

  ASSERT_TRUE(coordinator.activate_or_resume("same", "Monitor", {1920, 1080, 60}, 1).ready);
  const auto game = coordinator.reserve_normal_game_identity("same", "Game", {2560, 1440, 120});
  auto capture = coordinator.retain_normal_game_capture("same", game.token);
  ASSERT_TRUE(capture);
  coordinator.release_normal_game_identity("same", game.token);
  operations.clear();

  coordinator.explicit_release("same", 1, "monitor disconnected");
  EXPECT_TRUE(operations.empty());
  EXPECT_EQ(coordinator.managed_client_identity_count(), 1u);

  capture.reset();
  coordinator.release_drained_normal_game_identities();
  EXPECT_EQ(operations, (std::vector<std::string> {"apply", "remove"}));
  EXPECT_EQ(coordinator.managed_client_identity_count(), 0u);
}

TEST(RemoteDisplayTopology, NewMonitorGenerationCancelsOlderDeferredRelease) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<std::string> operations;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) {
      return true;
    },
    .apply_composed_topology = [&](const auto &) {
      operations.emplace_back("apply");
      return true;
    },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) {
      return std::optional<std::string> {uuid};
    },
    .remove_owned_display = [&](const auto &) {
      operations.emplace_back("remove");
      return true;
    },
  });

  ASSERT_TRUE(coordinator.activate_or_resume("same", "Monitor", {1920, 1080, 60}, 1).ready);
  const auto game = coordinator.reserve_normal_game_identity("same", "Game", {2560, 1440, 120});
  auto capture = coordinator.retain_normal_game_capture("same", game.token);
  coordinator.release_normal_game_identity("same", game.token);
  coordinator.explicit_release("same", 1, "old monitor disconnected");
  capture.reset();
  operations.clear();

  EXPECT_FALSE(coordinator.resume_remote_monitor("same").accepted);
  const auto stale = coordinator.activate_or_resume("same", "Monitor", {1920, 1080, 60}, 1);
  EXPECT_FALSE(stale.accepted);
  EXPECT_TRUE(stale.retryable);
  const auto successor = coordinator.activate_or_resume("same", "Monitor", {2560, 1440, 120}, 2);
  EXPECT_TRUE(successor.ready);
  coordinator.release_drained_normal_game_identities();

  EXPECT_TRUE(coordinator.snapshot("same", 2).ready);
  EXPECT_EQ(std::count(operations.begin(), operations.end(), "remove"), 0);
  EXPECT_EQ(coordinator.managed_client_identity_count(), 1u);
}


TEST(RemoteDisplayTopology, CommittedMonitorReleaseRejectsReplayedGeneration) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<std::string> removed;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) {
      return true;
    },
    .apply_composed_topology = [](const auto &) {
      return true;
    },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) {
      return std::optional<std::string> {uuid};
    },
    .remove_owned_display = [&](const auto &uuid) {
      removed.push_back(uuid);
      return true;
    },
  });

  ASSERT_TRUE(coordinator.activate_or_resume("same", "Monitor", {1920, 1080, 60}, 7).ready);
  const auto blocker = coordinator.reserve_normal_game_identity("blocker", "Blocker", {});
  auto capture = coordinator.retain_normal_game_capture("blocker", blocker.token);
  coordinator.release_normal_game_identity("blocker", blocker.token);
  coordinator.explicit_release("same", 7, "monitor disconnected");
  capture.reset();
  coordinator.release_drained_normal_game_identities();

  EXPECT_NE(std::find(removed.begin(), removed.end(), "same"), removed.end());
  EXPECT_FALSE(coordinator.activate_or_resume("same", "Monitor", {1920, 1080, 60}, 7).accepted);
  const auto successor = coordinator.activate_or_resume("same", "Monitor", {2560, 1440, 120}, 8);
  EXPECT_TRUE(successor.ready);
  EXPECT_TRUE(coordinator.snapshot("same", 8).ready);
}

TEST(RemoteDisplayTopology, CapacityRejectionPreservesReleasedGenerationHighWater) {
  remote_display_topology::coordinator_t coordinator;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) {
      return true;
    },
    .apply_composed_topology = [](const auto &) {
      return true;
    },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) {
      return std::optional<std::string> {uuid};
    },
    .remove_owned_display = [](const auto &) {
      return true;
    },
  });

  ASSERT_TRUE(coordinator.activate_or_resume("same", "Monitor", {1920, 1080, 60}, 7).ready);
  coordinator.explicit_release("same", 7, "monitor disconnected");
  EXPECT_EQ(coordinator.managed_client_identity_count(), 0u);

  const auto one = coordinator.reserve_normal_game_identity("one", "One", {});
  ASSERT_TRUE(one.accepted);
  ASSERT_TRUE(coordinator.reserve_normal_game_identity("two", "Two", {}).accepted);
  ASSERT_TRUE(coordinator.reserve_normal_game_identity("three", "Three", {}).accepted);
  ASSERT_TRUE(coordinator.reserve_normal_game_identity("four", "Four", {}).accepted);

  const auto rejected_successor = coordinator.activate_or_resume("same", "Monitor", {2560, 1440, 120}, 8);
  EXPECT_FALSE(rejected_successor.accepted);
  EXPECT_TRUE(rejected_successor.retryable);

  ASSERT_TRUE(coordinator.rollback_normal_game_identity("one", one.token));
  const auto stale = coordinator.activate_or_resume("same", "Monitor", {1920, 1080, 60}, 7);
  EXPECT_FALSE(stale.accepted);
  EXPECT_TRUE(stale.retryable);
  EXPECT_TRUE(coordinator.activate_or_resume("same", "Monitor", {2560, 1440, 120}, 8).ready);
}

TEST(RemoteDisplayTopology, ActiveSuccessorRejectsOlderGenerationActivation) {
  remote_display_topology::coordinator_t coordinator;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
    .apply_composed_topology = [](const auto &) { return true; },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) {
      return std::optional<std::string> {uuid};
    },
  });

  ASSERT_TRUE(coordinator.activate_or_resume("same", "Successor", {2560, 1440, 120}, 8).ready);
  const auto stale = coordinator.activate_or_resume("same", "Stale", {1920, 1080, 60}, 7);
  EXPECT_FALSE(stale.accepted);
  EXPECT_TRUE(stale.retryable);
  EXPECT_TRUE(coordinator.snapshot("same", 8).ready);
  EXPECT_FALSE(coordinator.snapshot("same", 7).accepted);
}

TEST(RemoteDisplayTopology, PreAdmissionRejectionFencesOlderGeneration) {
  const auto configure = [](remote_display_topology::coordinator_t &coordinator) {
    coordinator.set_runtime_callbacks({
      .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
      .apply_composed_topology = [](const auto &) { return true; },
      .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) {
        return std::optional<std::string> {uuid};
      },
      .remove_owned_display = [](const auto &) { return true; },
    });
  };

  {
    remote_display_topology::coordinator_t coordinator;
    configure(coordinator);
    const auto one = coordinator.reserve_normal_game_identity("one", "One", {});
    ASSERT_TRUE(one.accepted);
    ASSERT_TRUE(coordinator.reserve_normal_game_identity("two", "Two", {}).accepted);
    ASSERT_TRUE(coordinator.reserve_normal_game_identity("three", "Three", {}).accepted);
    ASSERT_TRUE(coordinator.reserve_normal_game_identity("four", "Four", {}).accepted);

    EXPECT_FALSE(coordinator.activate_or_resume("same", "Monitor", {}, 8).accepted);
    ASSERT_TRUE(coordinator.rollback_normal_game_identity("one", one.token));
    EXPECT_FALSE(coordinator.activate_or_resume("same", "Monitor", {}, 7).accepted);
    EXPECT_TRUE(coordinator.activate_or_resume("same", "Monitor", {}, 8).ready);
  }

  {
    remote_display_topology::coordinator_t coordinator;
    configure(coordinator);
    const auto blocker = coordinator.reserve_normal_game_identity("blocker", "Blocker", {});
    auto capture = coordinator.retain_normal_game_capture("blocker", blocker.token);
    coordinator.release_normal_game_identity("blocker", blocker.token);

    EXPECT_FALSE(coordinator.activate_or_resume("same", "Monitor", {}, 8).accepted);
    capture.reset();
    coordinator.release_drained_normal_game_identities();
    EXPECT_FALSE(coordinator.activate_or_resume("same", "Monitor", {}, 7).accepted);
    EXPECT_TRUE(coordinator.activate_or_resume("same", "Monitor", {}, 8).ready);
  }
}

TEST(RemoteDisplayTopology, LegacyUnversionedMonitorCanReactivateAfterRelease) {
  remote_display_topology::coordinator_t coordinator;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
    .apply_composed_topology = [](const auto &) { return true; },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) {
      return std::optional<std::string> {uuid};
    },
    .remove_owned_display = [](const auto &) { return true; },
  });

  ASSERT_TRUE(coordinator.activate_remote_monitor("same", "Monitor", {}).capture_ready);
  coordinator.disconnect_monitor("same");
  EXPECT_TRUE(coordinator.activate_remote_monitor("same", "Monitor", {}).capture_ready);
}

TEST(RemoteDisplayTopology, FailedMonitorReleaseRemainsRetryable) {
  remote_display_topology::coordinator_t coordinator;
  bool allow_apply = true;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
    .apply_composed_topology = [&](const auto &) { return allow_apply; },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) {
      return std::optional<std::string> {uuid};
    },
    .remove_owned_display = [](const auto &) { return true; },
  });

  ASSERT_TRUE(coordinator.activate_or_resume("same", "Monitor", {}, 8).ready);
  allow_apply = false;
  EXPECT_FALSE(coordinator.explicit_release("same", 8, "first attempt"));
  EXPECT_TRUE(coordinator.snapshot("same", 8).accepted);

  allow_apply = true;
  EXPECT_TRUE(coordinator.explicit_release("same", 8, "retry"));
  EXPECT_FALSE(coordinator.snapshot("same", 8).accepted);

  ASSERT_TRUE(coordinator.activate_or_resume("automatic", "Monitor", {}, 9).ready);
  allow_apply = false;
  EXPECT_FALSE(coordinator.explicit_release("automatic", 9, "automatic retry"));
  allow_apply = true;
  coordinator.release_drained_normal_game_identities();
  EXPECT_FALSE(coordinator.snapshot("automatic", 9).accepted);
}

TEST(RemoteDisplayTopology, MonitorSnapshotRejectsNormalOnlySharedIdentity) {
  remote_display_topology::coordinator_t coordinator;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
    .apply_composed_topology = [](const auto &) { return true; },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) {
      return std::optional<std::string> {uuid};
    },
    .remove_owned_display = [](const auto &) { return true; },
  });

  ASSERT_TRUE(coordinator.activate_or_resume("same", "Monitor", {}, 8).ready);
  ASSERT_TRUE(coordinator.reserve_normal_game_identity("same", "Game", {}).accepted);
  EXPECT_TRUE(coordinator.explicit_release("same", 8, "monitor released"));
  EXPECT_FALSE(coordinator.snapshot("same", 8).accepted);
  EXPECT_EQ(coordinator.managed_client_identity_count(), 1u);
}

TEST(RemoteDisplayTopology, CaptureDrainFencesEveryCoordinatorDisplayMutation) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<std::string> operations;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [&](const auto &, const auto &, const auto &) {
      operations.emplace_back("create");
      return true;
    },
    .apply_composed_topology = [&](const auto &) {
      operations.emplace_back("apply");
      return true;
    },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) {
      return std::optional<std::string> {uuid};
    },
    .remove_owned_display = [&](const auto &uuid) {
      operations.push_back("remove:" + uuid);
      return true;
    },
  });

  ASSERT_TRUE(coordinator.activate_or_resume("peer", "Peer", {1920, 1080, 60}, 4).ready);
  const auto rollback_peer = coordinator.reserve_normal_game_identity("rollback-peer", "Rollback", {});
  const auto game = coordinator.reserve_normal_game_identity("game", "Game", {2560, 1440, 120});
  auto capture = coordinator.retain_normal_game_capture("game", game.token);
  ASSERT_TRUE(capture);
  coordinator.release_normal_game_identity("game", game.token);
  operations.clear();

  EXPECT_FALSE(coordinator.reapply_composed_topology());
  EXPECT_FALSE(coordinator.resume_remote_monitor("peer").accepted);
  EXPECT_FALSE(coordinator.activate_or_resume("peer", "Peer", {1920, 1080, 60}, 3).accepted);
  EXPECT_FALSE(coordinator.reserve_normal_game_identity("new-game", "New", {}).accepted);
  EXPECT_FALSE(coordinator.rollback_normal_game_identity("rollback-peer", rollback_peer.token));
  coordinator.explicit_release("peer", 4, "peer disconnected");
  EXPECT_TRUE(operations.empty());
  EXPECT_TRUE(coordinator.snapshot("peer", 4).ready);

  capture.reset();
  coordinator.release_drained_normal_game_identities();
  EXPECT_EQ(std::count(operations.begin(), operations.end(), "apply"), 3);
  EXPECT_NE(std::find(operations.begin(), operations.end(), "remove:game"), operations.end());
  EXPECT_NE(std::find(operations.begin(), operations.end(), "remove:rollback-peer"), operations.end());
  EXPECT_NE(std::find(operations.begin(), operations.end(), "remove:peer"), operations.end());
  EXPECT_EQ(coordinator.managed_client_identity_count(), 0u);
}

TEST(RemoteDisplayTopology, ReleaseAllMarksEveryOwnerBeforeAnyDisplayMutation) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<std::string> operations;
  coordinator.set_runtime_callbacks({
    .apply_composed_topology = [&](const auto &) {
      operations.emplace_back("apply");
      return true;
    },
    .remove_owned_display = [&](const auto &uuid) {
      operations.push_back("remove:" + uuid);
      return true;
    },
  });
  ASSERT_TRUE(coordinator.reserve_normal_game_identity("idle", "Idle", {}).accepted);
  const auto live = coordinator.reserve_normal_game_identity("live", "Live", {});
  auto capture = coordinator.retain_normal_game_capture("live", live.token);
  ASSERT_TRUE(capture);

  coordinator.release_all_normal_game_identities();
  EXPECT_TRUE(operations.empty());
  EXPECT_EQ(coordinator.managed_client_identity_count(), 2u);

  capture.reset();
  coordinator.release_drained_normal_game_identities();
  EXPECT_EQ(std::count(operations.begin(), operations.end(), "apply"), 2);
  EXPECT_NE(std::find(operations.begin(), operations.end(), "remove:idle"), operations.end());
  EXPECT_NE(std::find(operations.begin(), operations.end(), "remove:live"), operations.end());
  EXPECT_EQ(coordinator.managed_client_identity_count(), 0u);
}

TEST(RemoteDisplayTopology, ShutdownDefersEveryDisplayCallbackUntilCaptureDrains) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<std::string> operations;
  coordinator.set_runtime_callbacks({
    .apply_composed_topology = [&](const auto &) {
      operations.emplace_back("apply");
      return true;
    },
    .remove_owned_display = [&](const auto &uuid) {
      operations.push_back("remove:" + uuid);
      return true;
    },
  });

  const auto game = coordinator.reserve_normal_game_identity("game", "Game", {2560, 1440, 120});
  auto capture = coordinator.retain_normal_game_capture("game", game.token);
  ASSERT_TRUE(capture);

  coordinator.shutdown(false);
  EXPECT_TRUE(operations.empty());
  EXPECT_EQ(coordinator.managed_client_identity_count(), 1u);
  const auto blocked = coordinator.activate_or_resume("monitor", "Monitor", {1920, 1080, 60}, 7);
  EXPECT_FALSE(blocked.accepted);
  EXPECT_TRUE(blocked.retryable);

  capture.reset();
  coordinator.release_drained_normal_game_identities();
  EXPECT_EQ(operations, (std::vector<std::string> {"apply", "remove:game"}));
  EXPECT_EQ(coordinator.managed_client_identity_count(), 0u);
}

TEST(RemoteDisplayTopology, ShutdownRetainsFailedDisplayOwnershipForRetry) {
  remote_display_topology::coordinator_t coordinator;
  bool allow_apply = false;
  bool allow_remove = false;
  coordinator.set_runtime_callbacks({
    .apply_composed_topology = [&](const auto &) {
      return allow_apply;
    },
    .remove_owned_display = [&](const auto &) {
      return allow_remove;
    },
  });
  ASSERT_TRUE(coordinator.reserve_normal_game_identity("game", "Game", {}).accepted);

  coordinator.shutdown(false);
  EXPECT_EQ(coordinator.managed_client_identity_count(), 1u);
  EXPECT_FALSE(coordinator.reserve_normal_game_identity("new-game", "New", {}).accepted);

  allow_apply = true;
  coordinator.release_drained_normal_game_identities();
  EXPECT_EQ(coordinator.managed_client_identity_count(), 1u);

  allow_remove = true;
  coordinator.release_drained_normal_game_identities();
  EXPECT_EQ(coordinator.managed_client_identity_count(), 0u);
}

TEST(RemoteDisplayTopology, FreshZeroTokenCaptureWaitsForRetiringNormalDisplay) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<std::string> operations;
  coordinator.set_runtime_callbacks({
    .apply_composed_topology = [&](const auto &) {
      operations.emplace_back("apply");
      return true;
    },
    .remove_owned_display = [&](const auto &uuid) {
      operations.push_back("remove:" + uuid);
      return true;
    },
  });

  const auto app = coordinator.reserve_normal_game_identity("game", "Game", {});
  auto rtsp = coordinator.retain_normal_game_capture("game", app.token);
  ASSERT_TRUE(rtsp);

  coordinator.release_normal_game_identity("game", app.token);
  ASSERT_TRUE(coordinator.normal_game_release_pending());
  // A fresh WebRTC desktop capture has no surviving app token. It must wait
  // rather than inherit the RTSP output without retaining its generation.
  EXPECT_FALSE(coordinator.retain_normal_game_capture("game", 0));
  coordinator.release_drained_normal_game_identities();
  EXPECT_TRUE(operations.empty());

  rtsp.reset();
  EXPECT_TRUE(operations.empty());
  coordinator.release_drained_normal_game_identities();
  EXPECT_EQ(operations, (std::vector<std::string> {"apply", "remove:game"}));
  EXPECT_FALSE(coordinator.normal_game_release_pending());
}

TEST(RemoteDisplayTopology, CaptureIdleRetiresOnlyNormalGameRecoveryAndResumeCanReacquire) {
  remote_display_topology::coordinator_t coordinator;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) {
      return true;
    },
    .apply_composed_topology = [](const auto &) {
      return true;
    },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) {
      return std::optional<std::string> {uuid};
    },
  });

  const auto paused_game = coordinator.reserve_normal_game_identity("paused-game", "Paused Game", {});
  const auto shared = coordinator.reserve_normal_game_identity("shared", "Shared", {});
  ASSERT_TRUE(paused_game.accepted);
  ASSERT_TRUE(shared.accepted);
  ASSERT_TRUE(coordinator.activate_or_resume("shared", "Shared", {}, 1).ready);
  ASSERT_TRUE(coordinator.activate_or_resume("monitor", "Monitor", {}, 2).ready);
  coordinator.transport_lost("monitor", 2);

  // A live or starting peer keeps every recovery worker armed. Once capture is
  // globally idle, only the paused normal-game identity is eligible; retained
  // Remote Monitor identities keep their recovery authority.
  EXPECT_TRUE(coordinator.idle_normal_game_recovery_client_ids(true).empty());
  EXPECT_EQ(
    coordinator.idle_normal_game_recovery_client_ids(false),
    (std::vector<std::string> {"paused-game"})
  );

  // Selecting recovery retirement does not release the paused identity.
  // Resume can retain it again, and the live capture reference removes it
  // from the idle retirement set.
  auto resumed_capture = coordinator.retain_normal_game_capture("paused-game", paused_game.token);
  ASSERT_TRUE(resumed_capture);
  EXPECT_TRUE(coordinator.idle_normal_game_recovery_client_ids(false).empty());
  resumed_capture.reset();
  EXPECT_EQ(
    coordinator.idle_normal_game_recovery_client_ids(false),
    (std::vector<std::string> {"paused-game"})
  );
}

TEST(RemoteDisplayTopology, SuccessorAppWaitsForPredecessorCaptureDrain) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<std::string> removed;
  coordinator.set_runtime_callbacks({
    .apply_composed_topology = [](const auto &) {
      return true;
    },
    .remove_owned_display = [&](const auto &uuid) {
      removed.push_back(uuid);
      return true;
    },
  });
  const auto old_app = coordinator.reserve_normal_game_identity("game", "Game", {});
  auto old_capture = coordinator.retain_normal_game_capture("game", old_app.token);
  coordinator.release_normal_game_identity("game", old_app.token);
  const auto blocked = coordinator.reserve_normal_game_identity("game", "Game", {2560, 1440, 120});
  EXPECT_FALSE(blocked.accepted);
  EXPECT_TRUE(coordinator.normal_game_release_pending());
  old_capture.reset();
  coordinator.release_drained_normal_game_identities();
  EXPECT_EQ(removed, (std::vector<std::string> {"game"}));

  const auto new_app = coordinator.reserve_normal_game_identity("game", "Game", {2560, 1440, 120});
  ASSERT_TRUE(new_app.accepted);
  ASSERT_NE(new_app.token, old_app.token);
  auto new_capture = coordinator.retain_normal_game_capture("game", new_app.token);
  ASSERT_TRUE(new_capture);
  coordinator.release_normal_game_identity("game", new_app.token);
  coordinator.release_drained_normal_game_identities();
  EXPECT_EQ(removed, (std::vector<std::string> {"game"}));
  new_capture.reset();
  coordinator.release_drained_normal_game_identities();
  EXPECT_EQ(removed, (std::vector<std::string> {"game", "game"}));
}

TEST(RemoteDisplayTopology, DrainedGameRetiresWhileIndependentMonitorRemainsOwned) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<std::string> removed;
  std::vector<remote_display_topology::node_t> composed;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) {
      return true;
    },
    .apply_composed_topology = [&](const auto &nodes) {
      composed = nodes;
      return true;
    },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) {
      return std::optional<std::string> {uuid};
    },
    .remove_owned_display = [&](const auto &uuid) {
      removed.push_back(uuid);
      return true;
    },
  });
  const auto app = coordinator.reserve_normal_game_identity("game", "Game", {});
  auto capture = coordinator.retain_normal_game_capture("game", app.token);
  ASSERT_TRUE(coordinator.activate_or_resume("monitor", "Monitor", {}, 1).ready);
  coordinator.release_normal_game_identity("game", app.token);
  ASSERT_EQ(composed.size(), 2u);
  capture.reset();
  coordinator.release_drained_normal_game_identities();
  EXPECT_EQ(removed, (std::vector<std::string> {"game"}));
  ASSERT_EQ(composed.size(), 1u);
  EXPECT_EQ(composed.front().id, "monitor");
  EXPECT_TRUE(coordinator.is_ready("monitor", 1));
}

TEST(RemoteDisplayTopology, RejectedSuccessorCannotRemovePredecessorCapture) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<std::string> removed;
  coordinator.set_runtime_callbacks({
    .apply_composed_topology = [](const auto &) {
      return true;
    },
    .remove_owned_display = [&](const auto &uuid) {
      removed.push_back(uuid);
      return true;
    },
  });
  const auto old_app = coordinator.reserve_normal_game_identity("game", "Game", {});
  auto old_capture = coordinator.retain_normal_game_capture("game", old_app.token);
  coordinator.release_normal_game_identity("game", old_app.token);
  const auto successor = coordinator.reserve_normal_game_identity("game", "Game", {});
  EXPECT_FALSE(successor.accepted);
  EXPECT_FALSE(coordinator.rollback_normal_game_identity("game", old_app.token));
  coordinator.release_drained_normal_game_identities();
  EXPECT_TRUE(removed.empty());
  EXPECT_EQ(coordinator.managed_client_identity_count(), 1u);
  old_capture.reset();
  coordinator.release_drained_normal_game_identities();
  EXPECT_EQ(removed, (std::vector<std::string> {"game"}));
  EXPECT_EQ(coordinator.managed_client_identity_count(), 0u);
}

TEST(RemoteDisplayTopology, SharedMonitorSurvivesDeferredNormalReleaseAndFailedRestoreRetries) {
  remote_display_topology::coordinator_t coordinator;
  bool allow_apply = true;
  std::vector<std::string> removed;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) {
      return true;
    },
    .apply_composed_topology = [&](const auto &) {
      return allow_apply;
    },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) {
      return std::optional<std::string> {uuid};
    },
    .remove_owned_display = [&](const auto &uuid) {
      removed.push_back(uuid);
      return true;
    },
  });
  const auto shared = coordinator.reserve_normal_game_identity("shared", "Shared", {});
  auto shared_capture = coordinator.retain_normal_game_capture("shared", shared.token);
  ASSERT_TRUE(coordinator.activate_or_resume("shared", "Shared", {}, 1).ready);
  coordinator.release_normal_game_identity("shared", shared.token);
  shared_capture.reset();
  coordinator.release_drained_normal_game_identities();
  EXPECT_TRUE(removed.empty());
  EXPECT_TRUE(coordinator.is_ready("shared", 1));

  const auto app = coordinator.reserve_normal_game_identity("game", "Game", {});
  auto capture = coordinator.retain_normal_game_capture("game", app.token);
  coordinator.release_normal_game_identity("game", app.token);
  capture.reset();
  allow_apply = false;
  coordinator.release_drained_normal_game_identities();
  EXPECT_TRUE(removed.empty());
  EXPECT_EQ(coordinator.managed_client_identity_count(), 2u);
  allow_apply = true;
  coordinator.release_drained_normal_game_identities();
  EXPECT_EQ(removed, (std::vector<std::string> {"game"}));
  EXPECT_EQ(coordinator.managed_client_identity_count(), 1u);
}

TEST(RemoteDisplayTopology, DesktopWithoutAppReleasesOnlyAfterEveryTransportDrains) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<std::string> removed;
  coordinator.set_runtime_callbacks({
    .apply_composed_topology = [](const auto &) { return true; },
    .remove_owned_display = [&](const auto &uuid) { removed.push_back(uuid); return true; },
  });
  const auto desktop = coordinator.reserve_normal_game_identity("desktop", "Desktop", {});
  auto rtsp = coordinator.retain_normal_game_capture("desktop", desktop.token);
  auto webrtc = coordinator.retain_normal_game_capture("desktop", desktop.token);
  ASSERT_TRUE(rtsp);
  ASSERT_TRUE(webrtc);

  rtsp.reset();
  coordinator.release_idle_normal_game_identities(false, true);
  EXPECT_TRUE(coordinator.has_live_managed_client_identity());
  EXPECT_FALSE(coordinator.normal_game_release_pending());
  EXPECT_TRUE(removed.empty());

  webrtc.reset();
  // A pending launch/startup still owns the topology before it has a capture.
  coordinator.release_idle_normal_game_identities(false, true);
  EXPECT_EQ(coordinator.managed_client_identity_count(), 1u);
  EXPECT_FALSE(coordinator.normal_game_release_pending());
  EXPECT_TRUE(removed.empty());

  coordinator.release_idle_normal_game_identities(false, false);
  EXPECT_EQ(removed, (std::vector<std::string> {"desktop"}));
  EXPECT_EQ(coordinator.managed_client_identity_count(), 0u);
  EXPECT_FALSE(coordinator.has_live_managed_client_identity());
}

TEST(RemoteDisplayTopology, PausedGameRemainsLiveWithoutTransportOrCaptureReferences) {
  remote_display_topology::coordinator_t coordinator;
  int applies = 0;
  coordinator.set_runtime_callbacks({
    .apply_composed_topology = [&](const auto &) { ++applies; return true; },
  });
  const auto app = coordinator.reserve_normal_game_identity("paused", "Paused", {});
  coordinator.release_idle_normal_game_identities(true, false);
  coordinator.complete_restored_normal_game_cleanup();
  EXPECT_EQ(applies, 0);
  EXPECT_EQ(coordinator.managed_client_identity_count(), 1u);
  EXPECT_TRUE(coordinator.has_live_managed_client_identity());
  EXPECT_FALSE(coordinator.normal_game_release_pending());
  EXPECT_TRUE(coordinator.retain_normal_game_capture("paused", app.token));
}

TEST(RemoteDisplayTopology, FailedDrainedNormalReleaseAllowsRestoreButRetainsStateUntilConfirmedSuccess) {
  remote_display_topology::coordinator_t coordinator;
  int applies = 0, removes = 0;
  coordinator.set_runtime_callbacks({
    .apply_composed_topology = [&](const auto &) { ++applies; return false; },
    .remove_owned_display = [&](const auto &) { ++removes; return true; },
  });
  const auto app = coordinator.reserve_normal_game_identity("ended", "Ended", {});
  coordinator.release_normal_game_identity("ended", app.token);
  EXPECT_EQ(applies, 1);
  EXPECT_EQ(removes, 0);
  EXPECT_EQ(coordinator.managed_client_identity_count(), 1u);
  EXPECT_TRUE(coordinator.normal_game_release_pending());
  EXPECT_FALSE(coordinator.has_live_managed_client_identity());
  EXPECT_FALSE(coordinator.retain_normal_game_capture("ended", app.token));

  // The worker must keep the role when its guarded physical restore fails.
  coordinator.release_idle_normal_game_identities(false, false);
  EXPECT_EQ(applies, 2);
  EXPECT_EQ(coordinator.managed_client_identity_count(), 1u);
  EXPECT_TRUE(coordinator.normal_game_release_pending());

  // Successful guarded restoration already retired the platform connector.
  // Reconciliation must not re-enter a failing platform callback afterward.
  coordinator.complete_restored_normal_game_cleanup();
  EXPECT_EQ(applies, 2);
  EXPECT_EQ(removes, 0);
  EXPECT_EQ(coordinator.managed_client_identity_count(), 0u);
  EXPECT_FALSE(coordinator.normal_game_release_pending());
}

TEST(RemoteDisplayTopology, RestoreCompletionPreservesCapturesAndNewerNormalReservation) {
  remote_display_topology::coordinator_t coordinator;
  coordinator.set_runtime_callbacks({
    .apply_composed_topology = [](const auto &) { return false; },
  });
  const auto ended = coordinator.reserve_normal_game_identity("client", "Client", {});
  auto capture = coordinator.retain_normal_game_capture("client", ended.token);
  coordinator.release_normal_game_identity("client", ended.token);
  coordinator.complete_restored_normal_game_cleanup();
  EXPECT_EQ(coordinator.managed_client_identity_count(), 1u);
  EXPECT_TRUE(coordinator.has_live_managed_client_identity());

  capture.reset();
  coordinator.release_drained_normal_game_identities();
  EXPECT_FALSE(coordinator.has_live_managed_client_identity());
  const auto successor = coordinator.reserve_normal_game_identity("client", "Client", {});
  ASSERT_NE(successor.token, ended.token);
  coordinator.complete_restored_normal_game_cleanup();
  EXPECT_EQ(coordinator.managed_client_identity_count(), 1u);
  EXPECT_TRUE(coordinator.has_live_managed_client_identity());
  EXPECT_FALSE(coordinator.normal_game_release_pending());
  EXPECT_TRUE(coordinator.retain_normal_game_capture("client", successor.token));
  EXPECT_FALSE(coordinator.retain_normal_game_capture("client", ended.token));
}

TEST(RemoteDisplayTopology, FailedConnectorRemovalRemainsPendingWithoutBlockingGuardedRecovery) {
  remote_display_topology::coordinator_t coordinator;
  coordinator.set_runtime_callbacks({
    .apply_composed_topology = [](const auto &) { return true; },
    .remove_owned_display = [](const auto &) { return false; },
  });
  const auto app = coordinator.reserve_normal_game_identity("ended", "Ended", {});
  coordinator.release_normal_game_identity("ended", app.token);
  EXPECT_EQ(coordinator.managed_client_identity_count(), 1u);
  EXPECT_TRUE(coordinator.normal_game_release_pending());
  EXPECT_FALSE(coordinator.has_live_managed_client_identity());
  coordinator.complete_restored_normal_game_cleanup();
  EXPECT_EQ(coordinator.managed_client_identity_count(), 0u);
}

TEST(RemoteDisplayTopology, DrainedPendingRoleReceivesBoundedGuardedRetriesBeforeReconciliation) {
  namespace cleanup = platf::linux_private_display::cleanup_policy;
  remote_display_topology::coordinator_t coordinator;
  coordinator.set_runtime_callbacks({
    .apply_composed_topology = [](const auto &) { return false; },
  });
  const auto desktop = coordinator.reserve_normal_game_identity("desktop", "Desktop", {});
  coordinator.release_idle_normal_game_identities(false, false);
  ASSERT_TRUE(coordinator.normal_game_release_pending());
  ASSERT_FALSE(coordinator.has_live_managed_client_identity());

  std::mutex lifecycle, display;
  std::atomic<std::uint64_t> generation {1};
  constexpr std::array delays {std::chrono::milliseconds(0), std::chrono::milliseconds(0)};
  unsigned attempts = 0;
  const auto result = cleanup::run_delayed_restore_with_retries(
    lifecycle, display, generation, 1,
    [&] { return !coordinator.protected_remote_monitor_client_ids().empty(); },
    [&](auto, auto) {
      EXPECT_TRUE(coordinator.normal_game_release_pending());
      EXPECT_EQ(coordinator.managed_client_identity_count(), 1u);
      return ++attempts == 3;
    }, [] { return true; }, delays, {}, std::chrono::seconds(30),
    [&](const auto claim) {
      EXPECT_EQ(claim, generation.load());
      const auto locks = std::async(std::launch::async, [&] {
        const bool lifecycle_available = lifecycle.try_lock();
        if (lifecycle_available) lifecycle.unlock();
        const bool display_available = display.try_lock();
        if (display_available) display.unlock();
        return std::pair {lifecycle_available, display_available};
      }).get();
      EXPECT_FALSE(locks.first);
      EXPECT_TRUE(locks.second);
      coordinator.complete_restored_normal_game_cleanup();
    }
  );
  ASSERT_EQ(result, cleanup::result_e::restored);
  EXPECT_EQ(attempts, 3u);
  EXPECT_EQ(coordinator.managed_client_identity_count(), 0u);
  EXPECT_FALSE(coordinator.retain_normal_game_capture("desktop", desktop.token));
}

TEST(RemoteDisplayTopology, ExhaustedGuardedRetriesPreserveDrainedPendingRecoveryState) {
  namespace cleanup = platf::linux_private_display::cleanup_policy;
  remote_display_topology::coordinator_t coordinator;
  coordinator.set_runtime_callbacks({
    .apply_composed_topology = [](const auto &) { return false; },
  });
  coordinator.reserve_normal_game_identity("desktop", "Desktop", {});
  coordinator.release_idle_normal_game_identities(false, false);
  std::mutex lifecycle, display;
  std::atomic<std::uint64_t> generation {1};
  constexpr std::array delays {std::chrono::milliseconds(0), std::chrono::milliseconds(0)};
  unsigned attempts = 0;
  const auto result = cleanup::run_delayed_restore_with_retries(
    lifecycle, display, generation, 1,
    [&] { return !coordinator.protected_remote_monitor_client_ids().empty(); },
    [&](auto, auto) { ++attempts; return false; },
    [] { return true; }, delays, {}, std::chrono::seconds(30),
    [&](auto) { ADD_FAILURE() << "failed physical restore cleared recovery state"; coordinator.complete_restored_normal_game_cleanup(); }
  );
  EXPECT_EQ(result, cleanup::result_e::failed);
  EXPECT_EQ(attempts, 3u);
  EXPECT_EQ(coordinator.managed_client_identity_count(), 1u);
  EXPECT_TRUE(coordinator.normal_game_release_pending());
  EXPECT_FALSE(coordinator.has_live_managed_client_identity());
}

TEST(RemoteDisplayTopology, IdleDesktopReleaseAndRestoreCompletionPreserveRetainedMonitors) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<std::string> removed;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
    .apply_composed_topology = [](const auto &) { return true; },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) { return std::optional<std::string> {uuid}; },
    .remove_owned_display = [&](const auto &uuid) { removed.push_back(uuid); return true; },
  });
  coordinator.reserve_normal_game_identity("shared", "Desktop", {});
  ASSERT_TRUE(coordinator.activate_or_resume("shared", "Monitor", {}, 1).ready);
  ASSERT_TRUE(coordinator.activate_or_resume("peer", "Peer", {}, 2).ready);
  coordinator.release_idle_normal_game_identities(false, false);
  coordinator.complete_restored_normal_game_cleanup();
  EXPECT_TRUE(removed.empty());
  EXPECT_EQ(coordinator.managed_client_identity_count(), 2u);
  EXPECT_TRUE(coordinator.has_live_managed_client_identity());
  EXPECT_TRUE(coordinator.is_ready("shared", 1));
  EXPECT_TRUE(coordinator.is_ready("peer", 2));
  EXPECT_FALSE(coordinator.normal_game_release_pending());
}

TEST(RemoteDisplayTopology, TerminateReleasesAllGameDisplaysAndRetainsMonitorRoles) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<std::string> removals;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
    .apply_composed_topology = [](const auto &) { return true; },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) { return std::optional<std::string> {uuid}; },
    .remove_owned_display = [&removals](const auto &uuid) { removals.push_back(uuid); return true; },
  });
  ASSERT_TRUE(coordinator.reserve_normal_game_identity("original", "Original", {}).accepted);
  ASSERT_TRUE(coordinator.reserve_normal_game_identity("resumed", "Resumed", {}).accepted);
  ASSERT_TRUE(coordinator.reserve_normal_game_identity("shared", "Shared", {}).accepted);
  ASSERT_TRUE(coordinator.activate_or_resume("shared", "Shared", {}, 7).ready);
  ASSERT_TRUE(coordinator.activate_or_resume("monitor", "Monitor", {}, 8).ready);
  coordinator.transport_lost("monitor", 8);

  coordinator.release_all_normal_game_identities();

  EXPECT_EQ(removals.size(), 2u);
  EXPECT_NE(std::find(removals.begin(), removals.end(), "original"), removals.end());
  EXPECT_NE(std::find(removals.begin(), removals.end(), "resumed"), removals.end());
  EXPECT_TRUE(coordinator.snapshot("shared", 7).ready);
  EXPECT_TRUE(coordinator.snapshot("monitor", 8).accepted);
  EXPECT_FALSE(coordinator.generic_virtual_display_cleanup_allowed());
  EXPECT_EQ(coordinator.managed_client_identity_count(), 2u);
  coordinator.release_all_normal_game_identities();
  EXPECT_EQ(removals.size(), 2u);
}

TEST(RemoteDisplayTopology, TransportLossDefersGlobalCleanupAndExplicitReleasePreservesPeers) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<std::string> removals;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) {
      return true;
    },
    .apply_composed_topology = [](const auto &) {
      return true;
    },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) {
      return std::optional<std::string> {uuid};
    },
    .remove_owned_display = [&removals](const auto &uuid) {
      removals.push_back(uuid);
      return true;
    },
  });

  ASSERT_TRUE(coordinator.activate_or_resume("one", "One", {}, 1).ready);
  ASSERT_TRUE(coordinator.activate_or_resume("two", "Two", {}, 1).ready);
  coordinator.transport_lost("one", 1);
  EXPECT_FALSE(coordinator.generic_virtual_display_cleanup_allowed());
  EXPECT_TRUE(coordinator.snapshot("one", 1).retryable);

  coordinator.explicit_release("one", 1, "owner released");
  EXPECT_EQ(removals, std::vector<std::string>({"one"}));
  EXPECT_FALSE(coordinator.generic_virtual_display_cleanup_allowed());
  EXPECT_TRUE(coordinator.snapshot("two", 1).accepted);

  coordinator.explicit_release("two", 1, "final owner released");
  EXPECT_EQ(removals, std::vector<std::string>({"one", "two"}));
  EXPECT_TRUE(coordinator.generic_virtual_display_cleanup_allowed());
}

TEST(RemoteDisplayTopology, ReleaseAppliesReplacementBeforeDisconnectingDepartingOutput) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<std::string> events;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) {
      return true;
    },
    .apply_composed_topology = [&events](const auto &nodes) {
      events.push_back("apply:" + std::to_string(nodes.size()));
      return true;
    },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) {
      return std::optional<std::string> {uuid};
    },
    .remove_owned_display = [&events](const auto &uuid) {
      events.push_back("remove:" + uuid);
      return true;
    },
  });

  ASSERT_TRUE(coordinator.activate_or_resume("one", "One", {}, 1).ready);
  events.clear();
  coordinator.explicit_release("one", 1, "done");

  EXPECT_EQ(events, (std::vector<std::string> {"apply:0", "remove:one"}));
  EXPECT_TRUE(coordinator.generic_virtual_display_cleanup_allowed());
}

TEST(RemoteDisplayTopology, FailedReplacementOrDisconnectRetainsOwnership) {
  remote_display_topology::coordinator_t coordinator;
  bool reject_empty = false;
  bool reject_remove = false;
  int removals = 0;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) {
      return true;
    },
    .apply_composed_topology = [&reject_empty](const auto &nodes) {
      return !(reject_empty && nodes.empty());
    },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) {
      return std::optional<std::string> {uuid};
    },
    .remove_owned_display = [&reject_remove, &removals](const auto &) {
      ++removals;
      return !reject_remove;
    },
  });

  ASSERT_TRUE(coordinator.activate_or_resume("one", "One", {}, 1).ready);
  reject_empty = true;
  coordinator.explicit_release("one", 1, "failed topology handoff");
  EXPECT_EQ(removals, 0);
  EXPECT_TRUE(coordinator.snapshot("one", 1).accepted);

  reject_empty = false;
  reject_remove = true;
  coordinator.explicit_release("one", 1, "failed connector release");
  EXPECT_EQ(removals, 1);
  EXPECT_TRUE(coordinator.snapshot("one", 1).accepted);
  EXPECT_FALSE(coordinator.generic_virtual_display_cleanup_allowed());
}

TEST(RemoteDisplayTopology, TerminalMonitorDisconnectSurvivesFailedRestoreAndPreservesPeer) {
  remote_display_topology::coordinator_t coordinator;
  bool allow_apply = true;
  std::vector<std::string> removed;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
    .apply_composed_topology = [&](const auto &) { return allow_apply; },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) { return std::optional<std::string> {uuid}; },
    .remove_owned_display = [](const auto &) { ADD_FAILURE() << "Terminal disconnect must use native termination"; return false; },
    .terminate_owned_display = [&](const auto &uuid) { removed.push_back(uuid); return true; },
  });
  ASSERT_TRUE(coordinator.activate_or_resume("one", "One", {}, 1).ready);
  ASSERT_TRUE(coordinator.activate_or_resume("two", "Two", {}, 2).ready);
  allow_apply = false;

  EXPECT_TRUE(coordinator.explicit_release("one", 1, "Disconnect Monitor"));
  EXPECT_EQ(removed, (std::vector<std::string> {"one"}));
  EXPECT_FALSE(coordinator.snapshot("one", 1).accepted);
  EXPECT_TRUE(coordinator.snapshot("two", 2).ready);
  EXPECT_EQ(coordinator.managed_client_identity_count(), 1u);
  EXPECT_FALSE(coordinator.generic_virtual_display_cleanup_allowed());
  EXPECT_TRUE(coordinator.explicit_release("one", 1, "duplicate disconnect"));
  EXPECT_FALSE(coordinator.activate_or_resume("one", "One", {}, 1).accepted);
  EXPECT_EQ(removed.size(), 1u);
}

TEST(RemoteDisplayTopology, TerminalMonitorDisconnectWorksWithoutTopologyCallback) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<std::string> removed;
  remote_display_topology::runtime_callbacks_t callbacks {
    .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
    .apply_composed_topology = [](const auto &) { return true; },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) { return std::optional<std::string> {uuid}; },
    .terminate_owned_display = [&](const auto &uuid) { removed.push_back(uuid); return true; },
  };
  coordinator.set_runtime_callbacks(callbacks);
  ASSERT_TRUE(coordinator.activate_or_resume("one", "One", {}, 1).ready);
  callbacks.apply_composed_topology = {};
  coordinator.set_runtime_callbacks(std::move(callbacks));

  EXPECT_TRUE(coordinator.explicit_release("one", 1, "Disconnect Monitor"));
  EXPECT_EQ(removed, (std::vector<std::string> {"one"}));
  EXPECT_TRUE(coordinator.generic_virtual_display_cleanup_allowed());
}

TEST(RemoteDisplayTopology, FailedTerminalRemovalRetainsOwnershipAndRetriesWithoutReactivating) {
  remote_display_topology::coordinator_t coordinator;
  bool allow_apply = true;
  bool allow_remove = false;
  int applies = 0;
  std::vector<std::string> removed;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
    .apply_composed_topology = [&](const auto &) { ++applies; return allow_apply; },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) { return std::optional<std::string> {uuid}; },
    .terminate_owned_display = [&](const auto &uuid) { removed.push_back(uuid); return allow_remove; },
  });
  ASSERT_TRUE(coordinator.activate_or_resume("one", "One", {}, 1).ready);
  allow_apply = false;
  applies = 0;

  EXPECT_FALSE(coordinator.explicit_release("one", 1, "Disconnect Monitor"));
  EXPECT_EQ(applies, 1);  // Do not reapply the failed monitor's topology.
  EXPECT_TRUE(coordinator.snapshot("one", 1).accepted);
  EXPECT_FALSE(coordinator.generic_virtual_display_cleanup_allowed());
  EXPECT_FALSE(coordinator.activate_or_resume("one", "One", {}, 1).accepted);
  allow_remove = true;
  coordinator.release_drained_normal_game_identities();
  EXPECT_EQ(removed, (std::vector<std::string> {"one", "one"}));
  EXPECT_FALSE(coordinator.snapshot("one", 1).accepted);
  EXPECT_TRUE(coordinator.generic_virtual_display_cleanup_allowed());
}

TEST(RemoteDisplayTopology, TerminalMonitorDisconnectPreservesSharedGameAndRejectsStaleGeneration) {
  remote_display_topology::coordinator_t coordinator;
  bool allow_apply = true;
  std::vector<std::string> removed;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
    .apply_composed_topology = [&](const auto &) { return allow_apply; },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) { return std::optional<std::string> {uuid}; },
    .terminate_owned_display = [&](const auto &uuid) { removed.push_back(uuid); return true; },
  });
  const auto game = coordinator.reserve_normal_game_identity("shared", "Shared", {});
  auto capture = coordinator.retain_normal_game_capture("shared", game.token);
  ASSERT_TRUE(capture);
  ASSERT_TRUE(coordinator.activate_or_resume("shared", "Shared", {}, 2).ready);
  allow_apply = false;

  EXPECT_TRUE(coordinator.explicit_release("shared", 1, "stale disconnect"));
  EXPECT_TRUE(coordinator.snapshot("shared", 2).ready);
  EXPECT_TRUE(coordinator.explicit_release("shared", 2, "Disconnect Monitor"));
  EXPECT_TRUE(removed.empty());
  EXPECT_FALSE(coordinator.snapshot("shared", 2).accepted);
  EXPECT_TRUE(coordinator.has_live_managed_client_identity());
  EXPECT_TRUE(coordinator.retain_normal_game_capture("shared", game.token));
}

TEST(RemoteDisplayTopology, TerminalMonitorDisconnectWaitsForPendingCaptureToDrain) {
  remote_display_topology::coordinator_t coordinator;
  bool allow_apply = true;
  std::vector<std::string> removed;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
    .apply_composed_topology = [&](const auto &) { return allow_apply; },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) { return std::optional<std::string> {uuid}; },
    .remove_owned_display = [](const auto &) { return true; },
    .terminate_owned_display = [&](const auto &uuid) { removed.push_back(uuid); return true; },
  });
  const auto game = coordinator.reserve_normal_game_identity("game", "Game", {});
  auto capture = coordinator.retain_normal_game_capture("game", game.token);
  ASSERT_TRUE(capture);
  ASSERT_TRUE(coordinator.activate_or_resume("monitor", "Monitor", {}, 1).ready);
  coordinator.release_normal_game_identity("game", game.token);
  allow_apply = false;

  EXPECT_FALSE(coordinator.explicit_release("monitor", 1, "Disconnect Monitor"));
  EXPECT_TRUE(removed.empty());
  capture.reset();
  coordinator.release_drained_normal_game_identities();
  EXPECT_EQ(removed, (std::vector<std::string> {"monitor"}));
  EXPECT_FALSE(coordinator.snapshot("monitor", 1).accepted);
}

TEST(RemoteDisplayTopology, SupervisedShutdownPreservesPlatformDisplaysUntouched) {
  remote_display_topology::coordinator_t coordinator;
  int applies = 0;
  int removals = 0;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) {
      return true;
    },
    .apply_composed_topology = [&applies](const auto &) {
      ++applies;
      return true;
    },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) {
      return std::optional<std::string> {uuid};
    },
    .remove_owned_display = [&removals](const auto &) {
      ++removals;
      return true;
    },
  });

  ASSERT_TRUE(coordinator.activate_or_resume("one", "One", {}, 1).ready);
  applies = 0;
  coordinator.shutdown(true);

  EXPECT_EQ(applies, 0);
  EXPECT_EQ(removals, 0);
  EXPECT_TRUE(coordinator.generic_virtual_display_cleanup_allowed());
}

TEST(RemoteDisplayTopology, IdleShutdownAfterDevicesRefreshDoesNotTouchPhysicalMonitors) {
  remote_display_topology::coordinator_t coordinator;
  int topology_applies = 0;
  int virtual_removals = 0;
  coordinator.set_runtime_callbacks({
    .apply_composed_topology = [&](const auto &) {
      ++topology_applies;
      return true;
    },
    .remove_owned_display = [&](const auto &) {
      ++virtual_removals;
      return true;
    },
  });
  // Model a physical inventory refresh from the Devices page, including
  // real (non-overlapping) coordinates for two physical monitors.
  coordinator.refresh_idle_physical_baseline({
    {.id = "left", .device_id = "left", .physical = true, .active = true, .primary = true, .x = 0, .y = 0, .configured_mode = {1920, 1080, 144}},
    {.id = "right", .device_id = "right", .physical = true, .active = true, .x = 1920, .y = 0, .configured_mode = {1920, 1080, 144}},
  });
  const auto devices_page = coordinator.snapshot({});
  ASSERT_EQ(devices_page["nodes"].size(), 2u);
  const auto right = std::find_if(devices_page["nodes"].begin(), devices_page["nodes"].end(), [](const auto &node) {
    return node["id"] == "right";
  });
  ASSERT_NE(right, devices_page["nodes"].end());
  EXPECT_EQ((*right)["desired_position"]["x"], 1920);

  coordinator.shutdown(false);
  EXPECT_EQ(topology_applies, 0);
  EXPECT_EQ(virtual_removals, 0);
  EXPECT_EQ(coordinator.managed_client_identity_count(), 0u);
}

TEST(RemoteDisplayTopology, ResumeReusesRetainedLeaseWithoutReplacingDisplay) {
  remote_display_topology::coordinator_t coordinator;
  int creates = 0;
  int exact_checks = 0;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [&creates](const auto &, const auto &, const auto &) {
      ++creates;
      return true;
    },
    .apply_composed_topology = [](const auto &) { return true; },
    .exact_target_has_current_mode_and_dxgi = [&exact_checks](const auto &, const auto &) {
      ++exact_checks;
      return std::optional<std::string> {"\\\\.\\DISPLAY54"};
    },
  });

  ASSERT_TRUE(coordinator.activate_or_resume("one", "One", {1920, 1080, 60}, 1).ready);
  EXPECT_EQ(creates, 1);
  coordinator.transport_lost("one", 1);
  EXPECT_TRUE(coordinator.snapshot("one", 1).retryable);
  EXPECT_TRUE(coordinator.snapshot({})["runtime"]["one"]["lease_held"]);

  const auto resumed = coordinator.activate_or_resume("one", "One", {1920, 1080, 60}, 2);
  EXPECT_TRUE(resumed.ready);
  EXPECT_EQ(resumed.output, "\\\\.\\DISPLAY54");
  EXPECT_EQ(creates, 1);
  EXPECT_EQ(exact_checks, 2);
}

TEST(RemoteDisplayTopology, FailedCreationRollbackDoesNotRemoveRetainedMonitor) {
  remote_display_topology::coordinator_t coordinator;
  coordinator.set_runtime_callbacks({.create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; }, .apply_composed_topology = [](const auto &) { return true; }, .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) { return std::optional<std::string> {uuid}; }});
  EXPECT_TRUE(coordinator.activate_or_resume("same", "Same", {}, 4).accepted);
  const auto normal = coordinator.reserve_normal_game_identity("same", "Same", {});
  ASSERT_TRUE(normal.newly_reserved);
  coordinator.rollback_normal_game_identity("same", normal.token);
  EXPECT_TRUE(coordinator.snapshot("same", 4).accepted);
  EXPECT_EQ(coordinator.snapshot({})["capacity"]["used"], 1);
}

TEST(RemoteDisplayTopology, TokenCheckedReleaseRetriesRejectedLaunchWithoutRemovingPeer) {
  remote_display_topology::coordinator_t coordinator;
  bool disconnected = false;
  std::vector<std::string> attempted;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
    .apply_composed_topology = [](const auto &) { return true; },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) { return std::optional<std::string> {uuid}; },
    .remove_owned_display = [&](const auto &uuid) { attempted.push_back(uuid); return disconnected; },
  });
  ASSERT_TRUE(coordinator.activate_or_resume("peer", "Peer", {}, 1).ready);
  const auto launch = coordinator.reserve_normal_game_identity("failed", "Failed launch", {});
  ASSERT_TRUE(launch.newly_reserved);
  coordinator.release_normal_game_identity("failed", launch.token + 1);
  EXPECT_TRUE(attempted.empty());
  coordinator.release_normal_game_identity("failed", launch.token);
  EXPECT_TRUE(coordinator.normal_game_release_pending());
  EXPECT_EQ(coordinator.managed_client_identity_count(), 2U);
  EXPECT_TRUE(coordinator.snapshot("peer", 1).accepted);
  disconnected = true;
  coordinator.release_drained_normal_game_identities();
  EXPECT_FALSE(coordinator.normal_game_release_pending());
  EXPECT_EQ(coordinator.managed_client_identity_count(), 1U);
  EXPECT_TRUE(coordinator.snapshot("peer", 1).accepted);
  EXPECT_EQ(attempted, (std::vector<std::string> {"failed", "failed"}));
}

TEST(RemoteDisplayTopology, FailedApplyAndLeaseLossRetainOwnershipWithoutFallback) {
  remote_display_topology::coordinator_t coordinator;
  coordinator.set_runtime_callbacks({.create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; }, .apply_composed_topology = [](const auto &) { return false; }, .exact_target_has_current_mode_and_dxgi = [](const auto &, const auto &) { return std::optional<std::string> {}; }});
  const auto failed = coordinator.activate_or_resume("one", "One", remote_display_topology::mode_t {2560, 1440, 60}, 9);
  EXPECT_TRUE(failed.accepted);
  EXPECT_TRUE(failed.retryable);
  coordinator.transport_lost("one", 9);
  const auto retained = coordinator.snapshot("one", 9);
  EXPECT_TRUE(retained.accepted);
  EXPECT_TRUE(retained.retryable);
  EXPECT_TRUE(retained.output.empty());
}

TEST(RemoteDisplayTopology, NewGenerationRetriesRetainedMonitorActivation) {
  remote_display_topology::coordinator_t coordinator;
  bool create_ready = false;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [&create_ready](const auto &, const auto &, const auto &) {
      return create_ready;
    },
    .apply_composed_topology = [](const auto &) { return true; },
    .exact_target_has_current_mode_and_dxgi = [](const auto &, const auto &) {
      return std::optional<std::string> {"\\\\.\\DISPLAY9"};
    },
  });
  const auto first = coordinator.activate_or_resume("one", "One", {}, 1);
  EXPECT_TRUE(first.accepted);
  EXPECT_TRUE(first.retryable);
  EXPECT_FALSE(first.ready);

  create_ready = true;
  const auto retried = coordinator.activate_or_resume("one", "One", {}, 2);
  EXPECT_TRUE(retried.accepted);
  EXPECT_TRUE(retried.ready);
  EXPECT_EQ(retried.output, "\\\\.\\DISPLAY9");
}

TEST(RemoteDisplayTopology, ExactOutputIsBoundToTheRequestedModeAndOldGenerationCannotReleaseNewOwner) {
  remote_display_topology::coordinator_t coordinator;
  remote_display_topology::mode_t observed {};
  int removals = 0;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) {
      return true;
    },
    .apply_composed_topology = [](const auto &) {
      return true;
    },
    .exact_target_has_current_mode_and_dxgi = [&observed](const auto &, const auto &mode) {
      observed = mode;
      return mode.width == 2560 && mode.height == 1440 ? std::optional<std::string> {"\\\\.\\DISPLAY7"} : std::nullopt;
    },
    .remove_owned_display = [&removals](const auto &) {
      ++removals;
      return true;
    },
  });
  EXPECT_TRUE(coordinator.activate_or_resume("one", "One", {2560, 1440, 120}, 8).ready);
  EXPECT_EQ(observed.width, 2560);
  EXPECT_EQ(observed.height, 1440);
  EXPECT_EQ(observed.refresh_hz, 120);
  coordinator.activate_or_resume("one", "One", {2560, 1440, 120}, 9);
  coordinator.explicit_release("one", 8, "stale disconnect");
  EXPECT_EQ(removals, 0);
  EXPECT_TRUE(coordinator.snapshot("one", 9).ready);
}

TEST(RemoteDisplayTopology, FailedPeerApplyKeepsExistingRemoteOwnerComposed) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<std::vector<std::string>> applied;
  bool reject_two = false;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
    .apply_composed_topology = [&applied, &reject_two](const auto &nodes) {
      std::vector<std::string> ids;
      for (const auto &node : nodes) if (!node.physical) ids.push_back(node.id);
      applied.push_back(ids);
      return !reject_two;
    },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) { return std::optional<std::string> {std::string {"target-"} + uuid}; },
  });
  EXPECT_TRUE(coordinator.activate_or_resume("one", "One", {}, 1).ready);
  reject_two = true;
  const auto second = coordinator.activate_or_resume("two", "Two", {}, 1);
  EXPECT_TRUE(second.accepted);
  EXPECT_TRUE(second.retryable);
  const auto state = coordinator.snapshot({{{"uuid", "one"}, {"name", "One"}}, {{"uuid", "two"}, {"name", "Two"}}});
  EXPECT_EQ(state["capacity"]["used"], 2);
  EXPECT_NE(std::find_if(state["nodes"].begin(), state["nodes"].end(), [](const auto &node) { return node["id"] == "one"; }), state["nodes"].end());
  ASSERT_FALSE(applied.empty());
  EXPECT_EQ(applied.back(), std::vector<std::string>({"one", "two"}));
}

TEST(RemoteDisplayTopology, ClientAnchorCompositionIsIndependentOfMapIterationOrder) {
  remote_display_topology::coordinator_t coordinator;
  coordinator.set_physical_baseline({{
    .id = "physical",
    .label = "Physical",
    .physical = true,
    .active = true,
    .configured_mode = {1920, 1080, 60},
  }});
  coordinator.set_layout(layout({
    {"one", {{"anchor_kind", "client"}, {"anchor_id", "two"}, {"edge", "right"}, {"alignment", "start"}, {"gap_px", 0}}},
    {"two", {{"anchor_kind", "physical"}, {"anchor_id", "physical"}, {"edge", "right"}, {"alignment", "start"}, {"gap_px", 0}}},
  }));
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
    .apply_composed_topology = [](const auto &) { return true; },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) {
      return std::optional<std::string> {uuid};
    },
  });
  EXPECT_TRUE(coordinator.activate_or_resume("one", "One", {1920, 1080, 60}, 1).ready);
  EXPECT_TRUE(coordinator.activate_or_resume("two", "Two", {1920, 1080, 60}, 1).ready);

  const auto state = coordinator.snapshot({});
  const auto find_x = [&](const std::string &id) {
    const auto it = std::find_if(state["nodes"].begin(), state["nodes"].end(), [&](const auto &node) {
      return node["id"] == id;
    });
    return it == state["nodes"].end() ? -1 : (*it)["desired_position"]["x"].get<int>();
  };
  EXPECT_EQ(find_x("two"), 1920);
  EXPECT_EQ(find_x("one"), 3840);
  EXPECT_TRUE(state["warnings"].empty());
}

TEST(RemoteDisplayTopology, RemoteMonitorExtendsActiveNormalGameVirtualDisplayByDefault) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<remote_display_topology::node_t> applied;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
    .apply_composed_topology = [&applied](const auto &nodes) {
      applied = nodes;
      return true;
    },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) {
      return std::optional<std::string> {uuid};
    },
  });

  ASSERT_TRUE(coordinator.reserve_normal_game_identity("z-existing", "Existing", {1920, 1080, 60}).accepted);
  ASSERT_TRUE(coordinator.activate_or_resume("a-new", "New", {1920, 1080, 60}, 1).ready);

  const auto find_node = [&](const std::string &id) {
    return std::find_if(applied.begin(), applied.end(), [&](const auto &node) {
      return node.id == id;
    });
  };
  const auto existing = find_node("z-existing");
  const auto added = find_node("a-new");
  ASSERT_NE(existing, applied.end());
  ASSERT_NE(added, applied.end());
  EXPECT_FALSE(existing->physical);
  EXPECT_FALSE(added->physical);
  EXPECT_EQ(existing->x, 0);
  EXPECT_EQ(added->x, 1920);
}

TEST(RemoteDisplayTopology, MissingAnchorAppendsAndReleasingOnePeerPreservesTheOther) {
  remote_display_topology::coordinator_t coordinator;
  coordinator.set_layout(layout({{"one", {{"anchor_kind", "physical"}, {"anchor_id", "removed-monitor"}, {"edge", "right"}, {"alignment", "center"}, {"gap_px", 0}}}}));
  std::vector<std::vector<std::string>> applied;
  coordinator.set_runtime_callbacks({.create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; }, .apply_composed_topology = [&applied](const auto &nodes) { std::vector<std::string> ids; for (const auto &node : nodes) if (!node.physical) ids.push_back(node.id); applied.push_back(std::move(ids)); return true; }, .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) { return std::optional<std::string> {std::string {"target-"} + uuid}; }});
  EXPECT_TRUE(coordinator.activate_or_resume("one", "One", {}, 3).ready);
  EXPECT_TRUE(coordinator.activate_or_resume("two", "Two", {}, 3).ready);
  EXPECT_FALSE(coordinator.snapshot({{{"uuid", "one"}, {"name", "One"}}, {{"uuid", "two"}, {"name", "Two"}}})["warnings"].empty());
  coordinator.explicit_release("one", 3, "Disconnect Monitor");
  const auto state = coordinator.snapshot({{{"uuid", "one"}, {"name", "One"}}, {{"uuid", "two"}, {"name", "Two"}}});
  EXPECT_EQ(state["capacity"]["used"], 1);
  EXPECT_NE(std::find_if(state["nodes"].begin(), state["nodes"].end(), [](const auto &node) { return node["id"] == "two"; }), state["nodes"].end());
  EXPECT_TRUE(state["warnings"].empty());
  ASSERT_FALSE(applied.empty());
  EXPECT_EQ(applied.back(), std::vector<std::string>({"two"}));
}

TEST(RemoteDisplayTopology, ConfiguredSixClientsShareSlotsAndRejectBeforeCreatingSeventh) {
  remote_display_topology::coordinator_t coordinator;
  int creates = 0;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [&creates](const auto &, const auto &, const auto &) { ++creates; return true; },
    .apply_composed_topology = [](const auto &) { return true; },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) { return std::optional<std::string> {uuid}; },
    .client_identity_capacity = [] { return 6; },
  });
  const auto normal = coordinator.reserve_normal_game_identity("one", "One", {});
  ASSERT_TRUE(normal.accepted);
  EXPECT_TRUE(coordinator.activate_or_resume("one", "One", {}, 1).ready);
  for (const auto &uuid : {"two", "three", "four", "five", "six"}) {
    EXPECT_TRUE(coordinator.activate_or_resume(uuid, uuid, {}, 1).ready);
  }
  EXPECT_EQ(creates, 6);
  EXPECT_FALSE(coordinator.reserve_normal_game_identity("seven", "Seven", {}).accepted);
  const auto rejected = coordinator.activate_or_resume("seven", "Seven", {}, 1);
  EXPECT_FALSE(rejected.accepted);
  EXPECT_NE(rejected.error.find("6 virtual screens"), std::string::npos);
  EXPECT_EQ(creates, 6);
  EXPECT_EQ(coordinator.snapshot({})["capacity"], (nlohmann::json {{"max", 6}, {"used", 6}}));
}

TEST(RemoteDisplayTopology, CapacityReductionRetainsOwnersAndCaptureUntilRelease) {
  remote_display_topology::coordinator_t coordinator;
  std::size_t capacity = 6;
  std::vector<std::string> removed;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
    .apply_composed_topology = [](const auto &) { return true; },
    .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) { return std::optional<std::string> {uuid}; },
    .remove_owned_display = [&removed](const auto &uuid) { removed.push_back(uuid); return true; },
    .client_identity_capacity = [&capacity] { return capacity; },
  });
  const auto normal = coordinator.reserve_normal_game_identity("normal", "Normal", {});
  ASSERT_TRUE(normal.accepted);
  auto capture = coordinator.retain_normal_game_capture("normal", normal.token);
  for (const auto &uuid : {"one", "two", "three", "four", "five"}) {
    ASSERT_TRUE(coordinator.activate_or_resume(uuid, uuid, {}, 1).ready);
  }
  capacity = 4;
  EXPECT_EQ(coordinator.snapshot({})["capacity"], (nlohmann::json {{"max", 4}, {"used", 6}}));
  EXPECT_TRUE(removed.empty());
  EXPECT_TRUE(coordinator.activate_or_resume("five", "Five", {}, 2).ready);
  coordinator.transport_lost("five", 2);
  EXPECT_FALSE(coordinator.activate_or_resume("new", "New", {}, 1).accepted);
  coordinator.release_normal_game_identity("normal", normal.token);
  EXPECT_EQ(coordinator.managed_client_identity_count(), 6);
  capture.reset();
  coordinator.release_drained_normal_game_identities();
  EXPECT_EQ(coordinator.managed_client_identity_count(), 5);
  coordinator.explicit_release("five", 2, "owner release");
  EXPECT_EQ(coordinator.managed_client_identity_count(), 4);
  EXPECT_FALSE(coordinator.reserve_normal_game_identity("new", "New", {}).accepted);
  coordinator.explicit_release("four", 1, "owner release");
  EXPECT_TRUE(coordinator.reserve_normal_game_identity("new", "New", {}).accepted);
  EXPECT_EQ(coordinator.managed_client_identity_count(), 4);
}

TEST(RemoteDisplayTopology, CapacityNeverExceedsDriverEightOrInventsMissingLinuxOutputs) {
  remote_display_topology::coordinator_t coordinator;
  std::size_t capacity = 100;
  coordinator.set_runtime_callbacks({.client_identity_capacity = [&capacity] { return capacity; }});
  EXPECT_EQ(coordinator.snapshot({})["capacity"]["max"], 8);
  for (int i = 0; i < 8; ++i) EXPECT_TRUE(coordinator.reserve_normal_game_identity(std::to_string(i), "Client", {}).accepted);
  EXPECT_FALSE(coordinator.reserve_normal_game_identity("ninth", "Ninth", {}).accepted);
  capacity = 0;
  EXPECT_EQ(coordinator.snapshot({})["capacity"]["max"], 0);
  EXPECT_TRUE(coordinator.reserve_normal_game_identity("0", "Existing", {}).accepted);
  EXPECT_FALSE(coordinator.reserve_normal_game_identity("new", "New", {}).accepted);

  using platf::linux_private_display::configured_client_output_capacity;
  const auto no_connected_output = [](const auto &) { return false; };
  const std::vector<std::string> legacy {"Virtual-1", "Virtual-2", "Virtual-3", "Virtual-4"};
  const std::vector<std::string> expanded {"Virtual-1", "Virtual-2", "Virtual-3", "Virtual-4", "Virtual-5", "Virtual-6", "Virtual-7", "Virtual-8"};
  EXPECT_EQ(configured_client_output_capacity(expanded, legacy, no_connected_output), 4);
  EXPECT_EQ(configured_client_output_capacity(expanded, expanded, no_connected_output), 8);
  EXPECT_EQ(configured_client_output_capacity({"Virtual-6", "Virtual-6", "HDMI-1", "Virtual-9"}, expanded, no_connected_output), 1);
  EXPECT_EQ(configured_client_output_capacity(expanded, {}, no_connected_output), 0);
}

TEST(RemoteDisplayTopology, ExplicitPhysicalOutputAdmitsFirstNormalStreamOrRemoteMonitor) {
  using platf::linux_private_display::configured_client_output_capacity;
  // Match the production DRM validator: the provisioned physical/dummy output
  // is connected; the other configured names do not resolve to valid outputs.
  const auto connected_output = [](const auto &name) { return name == "HDMI-A-1"; };
  const std::vector<std::string> configured {"HDMI-A-1", "HDMI-A-1", "HDMI-A-missing", "Virtual-9"};
  ASSERT_EQ(configured_client_output_capacity(configured, {}, connected_output), 1);
  EXPECT_EQ(configured_client_output_capacity({"HDMI-A-1", "Virtual-1", "Virtual-1"}, {"Virtual-1"}, connected_output), 2);

  for (const bool remote_monitor : {false, true}) {
    remote_display_topology::coordinator_t coordinator;
    coordinator.set_runtime_callbacks({
      .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
      .apply_composed_topology = [](const auto &) { return true; },
      .exact_target_has_current_mode_and_dxgi = [](const auto &, const auto &) { return std::optional<std::string> {"HDMI-A-1"}; },
      .client_identity_capacity = [&] { return configured_client_output_capacity(configured, {}, connected_output); },
    });
    if (remote_monitor) {
      EXPECT_TRUE(coordinator.activate_or_resume("first", "First", {}, 1).ready);
    } else {
      EXPECT_TRUE(coordinator.reserve_normal_game_identity("first", "First", {}).accepted);
    }
    EXPECT_EQ(coordinator.snapshot({})["capacity"], (nlohmann::json {{"max", 1}, {"used", 1}}));
    EXPECT_FALSE(coordinator.reserve_normal_game_identity("second", "Second", {}).accepted);
    EXPECT_FALSE(coordinator.activate_or_resume("second", "Second", {}, 1).accepted);
  }
}

TEST(RemoteDisplayTopology, MissingExplicitOutputsCannotAdmitAnyClient) {
  using platf::linux_private_display::configured_client_output_capacity;
  const std::vector<std::string> configured {"HDMI-A-missing", "HDMI-A-missing", "Virtual-9"};
  const auto no_connected_output = [](const auto &) { return false; };
  remote_display_topology::coordinator_t coordinator;
  std::size_t created = 0;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [&](const auto &, const auto &, const auto &) { ++created; return true; },
    .client_identity_capacity = [&] { return configured_client_output_capacity(configured, {}, no_connected_output); },
  });
  EXPECT_EQ(coordinator.snapshot({})["capacity"]["max"], 0);
  EXPECT_FALSE(coordinator.reserve_normal_game_identity("normal", "Normal", {}).accepted);
  EXPECT_FALSE(coordinator.activate_or_resume("remote", "Remote", {}, 1).accepted);
  EXPECT_EQ(created, 0);
}

TEST(RemoteDisplayTopology, NormalStreamUsesSavedBelowCenterWithoutRecomposingPeers) {
  remote_display_topology::coordinator_t coordinator;
  coordinator.set_layout(layout({{"one", {{"anchor_kind", "physical"}, {"anchor_id", "primary"}, {"edge", "below"}, {"alignment", "center"}, {"gap_px", 0}}}}));
  const remote_display_topology::node_t primary {.id = "primary", .physical = true, .active = true, .primary = true, .configured_mode = {3840, 2160, 60}};
  const remote_display_topology::node_t target {.id = "one", .active = true, .x = 3840, .configured_mode = {2732, 2048, 60}};
  const remote_display_topology::node_t peer {.id = "two", .active = true, .x = -1920, .y = 100};
  const auto placed = coordinator.saved_stream_placement(target, {primary, peer}).position;
  ASSERT_TRUE(placed);
  EXPECT_EQ(placed->x, 554);
  EXPECT_EQ(placed->y, 2160);
  EXPECT_EQ(peer.x, -1920);
  EXPECT_EQ(peer.y, 100);
  EXPECT_EQ(coordinator.managed_client_identity_count(), 0u);
}

TEST(RemoteDisplayTopology, NormalStreamManualAndUnavailableAnchorsPreserveWindowsPosition) {
  remote_display_topology::coordinator_t coordinator;
  const remote_display_topology::node_t target {.id = "one", .active = true, .x = 554, .y = 2160};
  EXPECT_FALSE(coordinator.saved_stream_placement(target, {}).position);
  coordinator.set_layout(layout({{"one", {{"anchor_kind", "physical"}, {"anchor_id", "absent"}, {"edge", "right"}, {"alignment", "start"}, {"gap_px", 0}}}}));
  EXPECT_FALSE(coordinator.saved_stream_placement(target, {}).position);
  const remote_display_topology::node_t inactive {.id = "absent", .physical = true};
  EXPECT_FALSE(coordinator.saved_stream_placement(target, {inactive}).position);
  EXPECT_EQ(target.x, 554);
  EXPECT_EQ(target.y, 2160);
}

TEST(RemoteDisplayTopology, NormalStreamUsesLiveClientAnchorAndRequestedTargetDimensions) {
  remote_display_topology::coordinator_t coordinator;
  const remote_display_topology::node_t anchor {.id = "two", .active = true, .x = -1920, .y = 100, .configured_mode = {1920, 1080, 60}};
  const remote_display_topology::node_t target {.id = "one", .active = true, .configured_mode = {1280, 720, 60}};
  for (const auto &edge : {"left", "right", "above", "below"}) {
    for (const auto &alignment : {"start", "center", "end"}) {
      coordinator.set_layout(layout({{"one", {{"anchor_kind", "client"}, {"anchor_id", "two"}, {"edge", edge}, {"alignment", alignment}, {"gap_px", 8}, {"primary", true}}}}));
      const auto placed = coordinator.saved_stream_placement(target, {anchor}).position;
      ASSERT_TRUE(placed);
      EXPECT_TRUE(placed->primary);
      if (std::string(edge) == "left") {
        EXPECT_EQ(placed->x, -3208);
      }
      if (std::string(edge) == "right") {
        EXPECT_EQ(placed->x, 8);
      }
      if (std::string(edge) == "above") {
        EXPECT_EQ(placed->y, -628);
      }
      if (std::string(edge) == "below") {
        EXPECT_EQ(placed->y, 1188);
      }
      if (std::string(edge) == "left" || std::string(edge) == "right") {
        EXPECT_EQ(placed->y, std::string(alignment) == "start" ? 100 : std::string(alignment) == "end" ? 460 :
                                                                                                         280);
      } else {
        EXPECT_EQ(placed->x, std::string(alignment) == "start" ? -1920 : std::string(alignment) == "end" ? -1280 :
                                                                                                           -1600);
      }
    }
  }
}

TEST(RemoteDisplayTopology, ExplicitManualRulePreservesIsolatedTargetWithoutAnAnchor) {
  remote_display_topology::coordinator_t coordinator;
  const auto manual = layout({{"one", {{"anchor_kind", "physical"}, {"anchor_id", ""}, {"edge", "right"}, {"alignment", "center"}, {"gap_px", 0}, {"preserve", true}}}});
  std::string error;
  ASSERT_TRUE(remote_display_topology::validate_layout(manual, clients, {}, error)) << error;
  coordinator.set_layout(manual);
  const remote_display_topology::node_t target {.id = "one", .active = true, .x = 554, .y = 2160};
  const auto placed = coordinator.saved_stream_placement(target, {}).position;
  ASSERT_TRUE(placed);
  EXPECT_EQ(placed->x, 554);
  EXPECT_EQ(placed->y, 2160);
  EXPECT_FALSE(placed->primary);
}

TEST(RemoteDisplayTopology, PausedNormalPhysicalRestoreDoesNotGrantDisplayRemoval) {
  remote_display_topology::coordinator_t coordinator;
  int removals = 0;
  coordinator.set_runtime_callbacks({
    .remove_owned_display = [&](const auto &) { ++removals; return true; },
  });
  const auto reservation = coordinator.reserve_normal_game_identity("game", "Game", {});
  ASSERT_TRUE(reservation.accepted);
  EXPECT_TRUE(coordinator.physical_display_restore_allowed());
  EXPECT_FALSE(coordinator.generic_virtual_display_cleanup_allowed());
  EXPECT_EQ(coordinator.managed_client_identity_count(), 1u);
  EXPECT_EQ(removals, 0);

  auto capture = coordinator.retain_normal_game_capture("game", reservation.token);
  ASSERT_TRUE(capture);
  EXPECT_FALSE(coordinator.physical_display_restore_allowed());
  capture.reset();
  EXPECT_TRUE(coordinator.physical_display_restore_allowed());
  EXPECT_FALSE(coordinator.generic_virtual_display_cleanup_allowed());
  EXPECT_EQ(removals, 0);
  const auto resume = coordinator.reserve_normal_game_identity("game", "Game", {});
  EXPECT_TRUE(resume.accepted);
  EXPECT_FALSE(resume.newly_reserved);
  EXPECT_EQ(resume.token, reservation.token);
}

TEST(RemoteDisplayTopology, RetainedRemoteMonitorBlocksPhysicalRestoreIncludingSharedGameIdentity) {
  for (const bool share_game_identity : {false, true}) {
    remote_display_topology::coordinator_t coordinator;
    coordinator.set_runtime_callbacks({
      .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
      .apply_composed_topology = [](const auto &) { return true; },
      .exact_target_has_current_mode_and_dxgi = [](const auto &, const auto &) {
        return std::optional<std::string> {"DISPLAY7"};
      },
    });
    ASSERT_TRUE(coordinator.reserve_normal_game_identity("game", "Game", {}).accepted);
    const auto uuid = share_game_identity ? "game" : "monitor";
    ASSERT_TRUE(coordinator.activate_or_resume(uuid, "Monitor", {}, 1).ready);
    coordinator.transport_lost(uuid, 1);
    EXPECT_FALSE(coordinator.physical_display_restore_allowed());
    EXPECT_FALSE(coordinator.generic_virtual_display_cleanup_allowed());
  }
}

TEST(RemoteDisplayTopology, InventoryRefreshPreservesManagedBaselineAndRejectsEmptyInventory) {
  remote_display_topology::coordinator_t coordinator;
  coordinator.refresh_idle_physical_baseline({{.id = "original", .physical = true, .active = true, .x = -1920, .y = 120}});
  coordinator.refresh_idle_physical_baseline({});
  EXPECT_EQ(coordinator.physical_node_ids(), std::vector<std::string> {"original"});
  const auto reservation = coordinator.reserve_normal_game_identity("one", "One", {});
  ASSERT_TRUE(reservation.accepted);
  coordinator.refresh_idle_physical_baseline({{.id = "changed", .physical = true, .active = true}});
  EXPECT_EQ(coordinator.physical_node_ids(), std::vector<std::string> {"original"});
  coordinator.rollback_normal_game_identity("one", reservation.token);
  coordinator.refresh_idle_physical_baseline({{.id = "changed", .physical = true, .active = true}});
  EXPECT_EQ(coordinator.physical_node_ids(), std::vector<std::string> {"changed"});
}

TEST(RemoteDisplayTopology, InventoryRefreshPreservesTransportlessMonitorBaseline) {
  remote_display_topology::coordinator_t coordinator;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [](const auto &, const auto &, const auto &) {
      return true;
    },
    .apply_composed_topology = [](const auto &) {
      return true;
    },
    .exact_target_has_current_mode_and_dxgi = [](const auto &, const auto &) {
      return std::optional<std::string> {"display"};
    },
  });
  coordinator.refresh_idle_physical_baseline({{.id = "original", .physical = true, .active = true}});
  ASSERT_TRUE(coordinator.activate_or_resume("one", "One", {}, 1).ready);
  coordinator.transport_lost("one", 1);
  coordinator.refresh_idle_physical_baseline({{.id = "changed", .physical = true, .active = true}});
  EXPECT_EQ(coordinator.physical_node_ids(), std::vector<std::string> {"original"});
}

TEST(RemoteDisplayTopology, TerminalRemovalRetainsFailedPhysicalRestoreUntilShutdownSucceeds) {
  remote_display_topology::coordinator_t coordinator;
  int creates = 0;
  int removals = 0;
  int applies = 0;
  int right_x = 1920;
  bool fail_restore = false;
  coordinator.set_runtime_callbacks({
    .create_or_reclaim = [&](const auto &, const auto &, const auto &) {
      ++creates;
      return true;
    },
    .apply_composed_topology = [&](const auto &nodes) {
      ++applies;
      if (fail_restore) {
        right_x = 3000;
        return false;
      }
      const auto right = std::find_if(nodes.begin(), nodes.end(), [](const auto &node) {
        return node.id == "right";
      });
      if (right != nodes.end()) {
        right_x = right->x;
      }
      return true;
    },
    .exact_target_has_current_mode_and_dxgi = [](const auto &, const auto &) {
      return std::optional<std::string> {"display"};
    },
    .terminate_owned_display = [&](const auto &) {
      ++removals;
      return true;
    },
  });
  coordinator.refresh_idle_physical_baseline({
    {.id = "left", .physical = true, .active = true, .primary = true},
    {.id = "right", .physical = true, .active = true, .x = 1920},
  });
  ASSERT_TRUE(coordinator.activate_or_resume("one", "One", {}, 1).ready);
  fail_restore = true;
  ASSERT_TRUE(coordinator.explicit_release("one", 1, "terminal removal"));
  ASSERT_EQ(removals, 1);
  ASSERT_EQ(coordinator.managed_client_identity_count(), 0u);
  EXPECT_FALSE(coordinator.shutdown_complete());
  EXPECT_EQ(right_x, 3000);
  // A Devices read sees the partially applied layout, not the restore target.
  coordinator.refresh_idle_physical_baseline({{.id = "right", .physical = true, .active = true, .x = 3000}});
  for (int retry = 0; retry < 2; ++retry) {
    const int before = applies;
    coordinator.shutdown(false);
    EXPECT_EQ(applies, before + 1);
    EXPECT_FALSE(coordinator.shutdown_complete());
    EXPECT_EQ(coordinator.managed_client_identity_count(), 0u);
    EXPECT_EQ(removals, 1);
  }
  fail_restore = false;
  const int before = applies;
  coordinator.shutdown(false);
  EXPECT_EQ(applies, before + 1);
  EXPECT_EQ(right_x, 1920);
  EXPECT_TRUE(coordinator.shutdown_complete());
  EXPECT_EQ(creates, 1);
  EXPECT_EQ(removals, 1);
  coordinator.shutdown(false);
  EXPECT_EQ(applies, before + 1);  // Now genuinely idle: no additional restore.
  coordinator.refresh_idle_physical_baseline({{.id = "updated", .physical = true, .active = true}});
  EXPECT_EQ(coordinator.physical_node_ids(), std::vector<std::string> {"updated"});
}

namespace {
  // As macOS sizes its virtual displays: Retina above 1920x1200, which occupies half its pixels in points.
  std::optional<std::pair<int, int>> retina_layout_size(const std::string &, const mode_t &mode) {
    const bool hidpi = mode.width > 1920 || mode.height > 1200;
    return std::pair {hidpi ? mode.width / 2 : mode.width, hidpi ? mode.height / 2 : mode.height};
  }

  remote_display_topology::node_t retina_physical_baseline() {
    // A 4K Retina display that looks like 1920x1080, as remote_baseline() reports it.
    remote_display_topology::node_t physical {
      .id = "physical",
      .device_id = "1",
      .label = "Built-in Display",
      .preexisting = true,
      .physical = true,
      .active = true,
      .primary = true,
      .configured_mode = {3840, 2160, 60},
    };
    physical.layout_width = 1920;
    physical.layout_height = 1080;
    return physical;
  }

  remote_display_topology::runtime_callbacks_t retina_callbacks(std::vector<remote_display_topology::node_t> &composed) {
    return {
      .create_or_reclaim = [](const auto &, const auto &, const auto &) { return true; },
      .apply_composed_topology = [&composed](const auto &nodes) {
        composed = nodes;
        return true;
      },
      .exact_target_has_current_mode_and_dxgi = [](const auto &uuid, const auto &) { return std::optional<std::string> {uuid}; },
      .layout_size = retina_layout_size,
    };
  }

  const remote_display_topology::node_t &composed_node(const std::vector<remote_display_topology::node_t> &composed, const std::string &id) {
    const auto node = std::find_if(composed.begin(), composed.end(), [&id](const auto &candidate) { return candidate.id == id; });
    EXPECT_NE(node, composed.end()) << id;
    return *node;
  }
}  // namespace

TEST(RemoteDisplayTopology, RetinaRemoteMonitorsSitAdjacentInDesktopPoints) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<remote_display_topology::node_t> composed;
  coordinator.set_physical_baseline({retina_physical_baseline()});
  coordinator.set_runtime_callbacks(retina_callbacks(composed));

  ASSERT_TRUE(coordinator.activate_or_resume("one", "One", {3840, 2160, 60}, 1).ready);
  ASSERT_TRUE(coordinator.activate_or_resume("two", "Two", {3840, 2160, 60}, 1).ready);
  ASSERT_EQ(composed.size(), 3);
  // These are the coordinates the platform hands CoreGraphics.
  EXPECT_EQ(composed_node(composed, "one").x, 1920);
  EXPECT_EQ(composed_node(composed, "two").x, 3840);
  // Mode reporting stays in native pixels.
  EXPECT_EQ(composed_node(composed, "one").configured_mode.width, 3840);
  EXPECT_EQ(composed_node(composed, "two").configured_mode.height, 2160);
  EXPECT_EQ(coordinator.snapshot({})["nodes"][1]["mode"]["width"], 3840);
}

TEST(RemoteDisplayTopology, MixedScalingRemoteMonitorsSitAdjacentInDesktopPoints) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<remote_display_topology::node_t> composed;
  coordinator.set_physical_baseline({retina_physical_baseline()});
  coordinator.set_runtime_callbacks(retina_callbacks(composed));

  ASSERT_TRUE(coordinator.activate_or_resume("retina", "Retina", {2560, 1440, 60}, 1).ready);
  ASSERT_TRUE(coordinator.activate_or_resume("standard", "Standard", {1920, 1080, 60}, 1).ready);
  ASSERT_TRUE(coordinator.activate_or_resume("retina-4k", "Retina 4K", {3840, 2160, 60}, 1).ready);
  EXPECT_EQ(composed_node(composed, "retina").x, 1920);
  EXPECT_EQ(composed_node(composed, "standard").x, 1920 + 1280);
  EXPECT_EQ(composed_node(composed, "retina-4k").x, 1920 + 1280 + 1920);
}

TEST(RemoteDisplayTopology, RetinaPlacementUsesPointsForEveryEdgeAndAlignment) {
  // A 2560x1440 Retina client occupies 1280x720 points beside the 1920x1080-point physical display.
  struct expected_t {
    const char *edge;
    const char *alignment;
    int x;
    int y;
  };

  for (const auto &expected : std::vector<expected_t> {
         {"right", "start", 1928, 0},
         {"right", "center", 1928, 180},
         {"right", "end", 1928, 360},
         {"left", "start", -1288, 0},
         {"left", "center", -1288, 180},
         {"left", "end", -1288, 360},
         {"above", "start", 0, -728},
         {"above", "center", 320, -728},
         {"above", "end", 640, -728},
         {"below", "start", 0, 1088},
         {"below", "center", 320, 1088},
         {"below", "end", 640, 1088},
       }) {
    remote_display_topology::coordinator_t coordinator;
    std::vector<remote_display_topology::node_t> composed;
    coordinator.set_physical_baseline({retina_physical_baseline()});
    coordinator.set_runtime_callbacks(retina_callbacks(composed));
    coordinator.set_layout(layout({{"client", {{"anchor_kind", "physical"}, {"anchor_id", "physical"}, {"edge", expected.edge}, {"alignment", expected.alignment}, {"gap_px", 8}}}}));

    ASSERT_TRUE(coordinator.activate_or_resume("client", "Client", {2560, 1440, 60}, 1).ready);
    const auto &client = composed_node(composed, "client");
    EXPECT_EQ(client.x, expected.x) << expected.edge << '/' << expected.alignment;
    EXPECT_EQ(client.y, expected.y) << expected.edge << '/' << expected.alignment;
  }
}

TEST(RemoteDisplayTopology, RetinaClientAnchorsUsePointsToo) {
  remote_display_topology::coordinator_t coordinator;
  std::vector<remote_display_topology::node_t> composed;
  coordinator.set_physical_baseline({retina_physical_baseline()});
  coordinator.set_runtime_callbacks(retina_callbacks(composed));
  coordinator.set_layout(layout({
    {"standard", {{"anchor_kind", "client"}, {"anchor_id", "retina"}, {"edge", "below"}, {"alignment", "end"}, {"gap_px", 0}}},
  }));

  ASSERT_TRUE(coordinator.activate_or_resume("retina", "Retina", {3840, 2160, 60}, 1).ready);
  ASSERT_TRUE(coordinator.activate_or_resume("standard", "Standard", {1280, 720, 60}, 1).ready);
  const auto &retina = composed_node(composed, "retina");
  const auto &standard = composed_node(composed, "standard");
  EXPECT_EQ(retina.x, 1920);
  EXPECT_EQ(standard.y, retina.y + 1080);
  EXPECT_EQ(standard.x, retina.x + 1920 - 1280);
}
