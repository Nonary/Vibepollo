/**
 * @file tests/unit/platform/linux/test_kmsgrab_framebuffer.cpp
 * @brief GEM framebuffer ownership and framebuffer gap checks without a DRM
 * device.
 */
#include "../../../tests_common.h"
#include "src/platform/linux/kmsgrab_managed_connector.h"
#ifdef SUNSHINE_BUILD_DRM
  #include "src/platform/linux/private_display_encoded_frame.h"
#endif

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <src/platform/linux/kmsgrab_framebuffer.h>
#include <vector>

namespace {
#ifdef SUNSHINE_BUILD_DRM
  TEST(PrivateDisplayEncodedFrame, MatchesOnlyTheReservedCardConnectorAndCaptureRoute) {
    const platf::kms::managed_connector_t source {"/sys/devices/faux/vibeshine/drm/card1", "Virtual-1", 43};
    for (bool session_sdr : {false, true}) {
      platf::linux_private_display::encoded_frame_gate_t gate {source, session_sdr};
      EXPECT_TRUE(gate.matches(source, session_sdr));
      EXPECT_EQ(gate.matches(source, true), session_sdr);
      EXPECT_TRUE(gate.matches(source, false));
      EXPECT_FALSE(gate.matches({source.sysfs_card, source.name, 57}, session_sdr));
      EXPECT_FALSE(gate.matches({"/sys/devices/faux/vibeshine/drm/card4", source.name, 43}, session_sdr));
      EXPECT_FALSE(gate.matches({source.sysfs_card, "Virtual-2", 43}, session_sdr));
    }
  }

  TEST(PrivateDisplayEncodedFrame, ADelayedOldPacketCannotAcknowledgeACancelledOrReplacementTicket) {
    const platf::kms::managed_connector_t source {"/sys/devices/faux/vibeshine/drm/card1", "Virtual-1", 43};
    platf::linux_private_display::encoded_frame_gate_t previous {source, false};
    platf::linux_private_display::encoded_frame_gate_t replacement {source, false};
    platf::capture_qualification_t &old_encoder = previous;
    const auto previous_generation = old_encoder.submitted(platf::capture_route_e::direct);
    old_encoder.cancel();
    old_encoder.encoded(previous_generation);
    EXPECT_TRUE(previous.cancelled());
    EXPECT_FALSE(previous.acknowledged_route());
    EXPECT_FALSE(previous.matches(source, false));
    EXPECT_FALSE(replacement.cancelled());
    EXPECT_FALSE(replacement.acknowledged_route());
  }

  TEST(PrivateDisplayEncodedFrame, CancellationBeforeRetirementInvalidatesAnAcknowledgedTicket) {
    const platf::kms::managed_connector_t source {"/sys/devices/faux/vibeshine/drm/card1", "Virtual-1", 43};
    platf::linux_private_display::encoded_frame_gate_t gate {source, true};
    platf::capture_qualification_t &encoder = gate;
    const auto generation = encoder.submitted(platf::capture_route_e::session_sdr);
    encoder.encoded(generation);
    EXPECT_TRUE(gate.acknowledged_route());
    EXPECT_FALSE(gate.cancelled());
    encoder.cancel();
    encoder.encoded(generation);
    EXPECT_TRUE(gate.cancelled());
    EXPECT_FALSE(gate.acknowledged_route());
    EXPECT_FALSE(gate.matches(source, true));
  }

  TEST(PrivateDisplayEncodedFrame, DelayedPacketCannotProveAReplacedRouteEvenAfterSwitchingBack) {
    using route = platf::capture_route_e;
    const platf::kms::managed_connector_t source {"/sys/devices/faux/vibeshine/drm/card1", "Virtual-1", 43};
    auto owner = std::make_shared<platf::linux_private_display::encoded_frame_gate_t>(source, true);
    auto peer = std::make_shared<platf::linux_private_display::encoded_frame_gate_t>(source, true);
    video::submitted_qualifications_t packets;
    auto first = video::matching_qualification(owner, owner, route::direct);
    packets.submitted(51, first);
    packets.emitted(51, true);
    const auto initial_proof = owner->acknowledged_route();
    ASSERT_TRUE(initial_proof);
    ASSERT_FALSE(video::matching_qualification(peer, owner, route::session_sdr));
    EXPECT_EQ(owner->acknowledged_route(), initial_proof);
    const auto relay = video::matching_qualification(owner, owner, route::session_sdr);
    packets.submitted(52, relay);
    EXPECT_FALSE(owner->commit(*initial_proof));
    const auto direct_again = video::matching_qualification(owner, owner, route::direct);
    packets.submitted(53, direct_again);
    first.encoded();
    relay.encoded();
    packets.emitted(52, true);
    EXPECT_FALSE(owner->acknowledged_route());
    packets.emitted(53, true);
    const auto proof = owner->acknowledged_route();
    ASSERT_TRUE(proof);
    EXPECT_NE(proof->generation, initial_proof->generation);
    EXPECT_EQ(proof->route, route::direct);
    EXPECT_TRUE(owner->commit(*proof));
    EXPECT_FALSE(video::matching_qualification(owner, owner, route::session_sdr));
  }

  class KmsManagedConnector: public testing::Test {
  protected:
    std::filesystem::path root;

    void SetUp() override {
      char path[] = "/tmp/vibepollo-managed-connector-XXXXXX";
      const auto created = mkdtemp(path);
      ASSERT_NE(created, nullptr);
      root = created;
      std::filesystem::create_directories(root / "class/drm");
    }

    void TearDown() override {
      if (!root.empty()) std::filesystem::remove_all(root);
    }

    std::filesystem::path add_connector(const std::string &device, const std::string &card,
                                        const std::string &name, std::uint32_t id) {
      const auto sysfs_card = root / "devices" / device / "drm" / card;
      const auto sysfs_connector = sysfs_card / (card + "-" + name);
      std::filesystem::create_directories(sysfs_connector);
      std::ofstream(sysfs_connector / "connector_id") << id << '\n';
      std::filesystem::create_directory_symlink(sysfs_card, root / "class/drm" / card);
      std::filesystem::create_directory_symlink(sysfs_connector, root / "class/drm" / sysfs_connector.filename());
      return sysfs_card;
    }
  };

  TEST_F(KmsManagedConnector, SameConnectorNameOnAnotherGpuCannotSatisfyTheReservation) {
    add_connector("pci0000:00/0000:00:03.0", "card0", "Virtual-1", 31);
    const auto expected_card = add_connector("faux/vibeshine", "card1", "Virtual-1", 43);
    const auto result = platf::kms::find_managed_connector("Virtual-1", root);
    ASSERT_TRUE(result);
    EXPECT_EQ(result->sysfs_card, expected_card);
    EXPECT_EQ(result->name, "Virtual-1");
    EXPECT_EQ(result->connector_id, 43U);
  }

  TEST_F(KmsManagedConnector, MissingPrivateConnectorNeverFallsBackToAPhysicalNameMatch) {
    add_connector("pci0000:00/0000:00:03.0", "card2", "Virtual-1", 31);
    add_connector("faux/vibeshine", "card0", "Virtual-2", 43);
    EXPECT_FALSE(platf::kms::find_managed_connector("Virtual-1", root));
  }

  TEST_F(KmsManagedConnector, ResolvesTheNewCardAndObjectIdAfterRenumbering) {
    const auto old_card = add_connector("faux/vibeshine", "card0", "Virtual-1", 32);
    const auto before = platf::kms::find_managed_connector("Virtual-1", root);
    ASSERT_TRUE(before);
    EXPECT_EQ(before->sysfs_card, old_card);
    EXPECT_EQ(before->connector_id, 32U);

    std::filesystem::remove(root / "class/drm/card0-Virtual-1");
    std::filesystem::remove(root / "class/drm/card0");
    std::filesystem::remove_all(old_card);
    add_connector("pci0000:00/0000:00:03.0", "card0", "Virtual-1", 32);
    const auto new_card = add_connector("faux/vibeshine", "card4", "Virtual-1", 57);
    const auto after = platf::kms::find_managed_connector("Virtual-1", root);
    ASSERT_TRUE(after);
    EXPECT_EQ(after->sysfs_card, new_card);
    EXPECT_EQ(after->connector_id, 57U);
  }

  TEST_F(KmsManagedConnector, RejectsAmbiguousNamesAcrossManagedCards) {
    add_connector("faux/vibeshine", "card0", "Virtual-1", 32);
    add_connector("faux/vibeshine", "card3", "Virtual-1", 41);
    EXPECT_FALSE(platf::kms::find_managed_connector("Virtual-1", root));
  }

  TEST(KmsFramebuffer, HdrMetadataAloneCannotQualifyAnEightBitScanout) {
    EXPECT_FALSE(platf::kms::high_precision_scanout(DRM_FORMAT_XRGB8888));
    EXPECT_FALSE(platf::kms::high_precision_scanout(DRM_FORMAT_NV12));
    EXPECT_TRUE(platf::kms::high_precision_scanout(DRM_FORMAT_XRGB2101010));
    EXPECT_TRUE(platf::kms::high_precision_scanout(DRM_FORMAT_ABGR16161616));
    EXPECT_TRUE(platf::kms::high_precision_scanout(DRM_FORMAT_P010));
  }

  TEST(KmsFramebuffer, ModesetMustCompleteBeforeCapturedFrameQualifies) {
    vibeshine_drm_wait_present observed {};
    observed.abi_version = VIBESHINE_DRM_PRESENT_ABI_VERSION;
    observed.crtc_id = 14;
    observed.flags = VIBESHINE_DRM_PRESENT_CHANGED;
    observed.sequence = 100;
    observed.timestamp_ns = 150;
    vibeshine_drm_frame frame {};
    frame.crtc_id = 14;
    frame.sequence = 100;
    frame.timestamp_ns = 150;
    EXPECT_TRUE(platf::kms::frame_after_settled_configuration(observed, frame));  // Static desktop.
    observed.flags |= VIBESHINE_DRM_PRESENT_PENDING;
    EXPECT_FALSE(platf::kms::frame_after_settled_configuration(observed, frame));
    observed.flags = VIBESHINE_DRM_PRESENT_CHANGED;
    observed.sequence++;
    observed.timestamp_ns++;
    EXPECT_FALSE(platf::kms::frame_after_settled_configuration(observed, frame));  // Previous modeset.
    ++frame.sequence;
    ++frame.timestamp_ns;
    EXPECT_TRUE(platf::kms::frame_after_settled_configuration(observed, frame));
    frame.crtc_id++;
    EXPECT_FALSE(platf::kms::frame_after_settled_configuration(observed, frame));
  }

  TEST(KmsFramebuffer, UsesProgrammedRefreshInsteadOfRoundedModeLabel) {
    drmModeModeInfo mode {};
    mode.clock = 148352;
    mode.htotal = 2200;
    mode.vtotal = 1125;
    mode.vrefresh = 60;
    EXPECT_NEAR(platf::kms::mode_refresh_hz(mode), 59.94, 0.001);
    mode.flags = DRM_MODE_FLAG_INTERLACE;
    EXPECT_NEAR(platf::kms::mode_refresh_hz(mode), 119.88, 0.001);
    mode.vtotal = 0;
    EXPECT_EQ(platf::kms::mode_refresh_hz(mode), 0.0);
  }
#endif
  TEST(KmsFramebuffer, ClosesDistinctHandlesAndSkipsUnusedPlanes) {
    std::uint32_t handles[] {17, 0, 42, 91};
    std::vector<std::uint32_t> closed;

    platf::kms::close_framebuffer_handles(handles, [&](std::uint32_t handle) {
      closed.push_back(handle);
    });

    EXPECT_EQ(closed, (std::vector<std::uint32_t> {17, 42, 91}));
    EXPECT_TRUE(std::ranges::all_of(handles, [](auto handle) {
      return handle == 0;
    }));

    platf::kms::close_framebuffer_handles(handles, [&](std::uint32_t handle) {
      ADD_FAILURE() << "Closed a handle after ownership was released: " << handle;
    });
  }

  TEST(KmsFramebuffer, SharedPlanesDoNotCloseAReusedHandleNumber) {
    std::uint32_t handles[] {17, 42, 17, 42};
    std::vector<std::uint32_t> closed;
    bool unrelated_handle_17_exists = false;

    platf::kms::close_framebuffer_handles(handles, [&](std::uint32_t handle) {
      // Another caller can allocate the same numeric handle after GEM_CLOSE.
      // A second close for a plane alias would release that unrelated object.
      if (handle == 17) {
        EXPECT_FALSE(unrelated_handle_17_exists);
        unrelated_handle_17_exists = true;
      }
      closed.push_back(handle);
    });

    EXPECT_EQ(closed, (std::vector<std::uint32_t> {17, 42}));
    EXPECT_TRUE(unrelated_handle_17_exists);
    EXPECT_TRUE(std::ranges::all_of(handles, [](auto handle) {
      return handle == 0;
    }));
  }

  using gap_t = platf::kms::framebuffer_gap_t;
  using frame_e = gap_t::frame_e;
  using step_e = gap_t::step_e;
  using namespace std::chrono_literals;

  constexpr auto start = gap_t::clock::time_point {} + 1h;

  TEST(KmsFramebufferGap, CapturesWhileTheOutputHasAFramebuffer) {
    gap_t gap;

    EXPECT_EQ(gap.observe(frame_e::acquired, start), step_e::capture);
    EXPECT_EQ(gap.observe(frame_e::acquired, start + 16ms), step_e::capture);
    EXPECT_FALSE(gap.active());
  }

  TEST(KmsFramebufferGap, ShortGapHoldsTheLastFrame) {
    // A modeset clears the framebuffer for a few frames. Capture must hold
    // the last frame instead of tearing the capture generation down.
    gap_t gap;

    EXPECT_EQ(gap.observe(frame_e::missing, start), step_e::started);
    EXPECT_TRUE(gap.active());
    EXPECT_EQ(gap.observe(frame_e::missing, start + 16ms), step_e::holding);
    EXPECT_EQ(gap.observe(frame_e::missing, start + gap_t::limit - 1ms), step_e::holding);
    EXPECT_TRUE(gap.active());
  }

  TEST(KmsFramebufferGap, ReturnedFramebufferReinitializesOnce) {
    // The modeset can change the plane's CRTC, the connector on it, or the
    // output geometry. A returned framebuffer of the same size does not show
    // that they are unchanged, so it ends the capture generation.
    gap_t gap;
    const auto progress = gap.progress();

    EXPECT_EQ(progress->load(), gap_t::clock::time_point::min());
    EXPECT_EQ(gap.observe(frame_e::missing, start), step_e::started);
    EXPECT_EQ(progress->load(), start);
    EXPECT_EQ(gap.observe(frame_e::missing, start + 8ms), step_e::holding);
    EXPECT_EQ(progress->load(), start + 8ms);
    EXPECT_EQ(gap.observe(frame_e::acquired, start + 16ms), step_e::recovered);
    EXPECT_FALSE(gap.active());
    EXPECT_EQ(progress->load(), start + 16ms);
    gap.begin_capture();
    EXPECT_EQ(progress->load(), gap_t::clock::time_point::min());
    EXPECT_EQ(gap.observe(frame_e::acquired, start + 32ms), step_e::capture);
    EXPECT_EQ(progress->load(), gap_t::clock::time_point::min());
  }

  TEST(KmsFramebufferGap, FailedLookupDoesNotEndTheGap) {
    // The framebuffer ID returns, but its lookup fails while the output is
    // reconfigured. Only a framebuffer that capture read ends the gap, so the
    // next successful lookup still reinitializes instead of being captured.
    gap_t gap;

    EXPECT_EQ(gap.observe(frame_e::missing, start), step_e::started);
    EXPECT_EQ(gap.observe(frame_e::unreadable, start + 16ms), step_e::holding);
    EXPECT_TRUE(gap.active());
    EXPECT_EQ(gap.observe(frame_e::unreadable, start + 32ms), step_e::holding);
    EXPECT_EQ(gap.observe(frame_e::acquired, start + 48ms), step_e::recovered);
  }

  TEST(KmsFramebufferGap, FailedLookupsCountTowardTheLimit) {
    gap_t gap;

    EXPECT_EQ(gap.observe(frame_e::missing, start), step_e::started);
    EXPECT_EQ(gap.observe(frame_e::unreadable, start + gap_t::limit), step_e::expired);
    EXPECT_FALSE(gap.active());
  }

  TEST(KmsFramebufferGap, FailedLookupOutsideAGapSkipsTheFrame) {
    // A framebuffer can be removed between reading the plane and looking up
    // its framebuffer. Outside a gap, that race skips one frame as before and
    // does not start a gap.
    gap_t gap;

    EXPECT_EQ(gap.observe(frame_e::unreadable, start), step_e::skip);
    EXPECT_FALSE(gap.active());
    EXPECT_EQ(gap.observe(frame_e::acquired, start + 16ms), step_e::capture);
  }

  TEST(KmsFramebufferGap, LastingGapReinitializesOnce) {
    // An output that stays without a framebuffer (for example, a display that
    // is off) must reinitialize instead of freezing.
    gap_t gap;

    EXPECT_EQ(gap.observe(frame_e::missing, start), step_e::started);
    EXPECT_EQ(gap.observe(frame_e::missing, start + gap_t::limit), step_e::expired);
    EXPECT_FALSE(gap.active());

    // A gap that continues after reinitialization is a new gap.
    EXPECT_EQ(gap.observe(frame_e::missing, start + gap_t::limit + 16ms), step_e::started);
    EXPECT_EQ(gap.observe(frame_e::missing, start + gap_t::limit + 32ms), step_e::holding);
  }
}  // namespace
