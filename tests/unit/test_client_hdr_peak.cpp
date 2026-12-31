#include "src/client_hdr_peak.h"
#include <gtest/gtest.h>

namespace peak = client_hdr_peak;
using override_e = config::video_t::dd_t::hdr_request_override_e;

TEST(ClientHdrPeak, ValidatesNitsBoundsAndFormat) {
  for (auto bad : {"", "0", "100001", "12.5", "1e3", "-1", "+1", " 900", "900 ", "900nits", "4294967296"}) {
    EXPECT_FALSE(peak::parse_nits(bad)) << bad;
  }
  EXPECT_FALSE(peak::parse_nits(std::string_view {"900\0ignored", 11}));
  EXPECT_EQ(peak::parse_nits("1"), 1u);
  EXPECT_EQ(peak::parse_nits("100000"), 100000u);
}

TEST(ClientHdrPeak, EnforcesPrecedenceAndClamping) {
  EXPECT_FALSE(peak::resolve(true, 1100u, true, true, "1600", "900"));
  auto r = peak::resolve(false, 1100u, true, true, "1600", "900");
  ASSERT_TRUE(r); EXPECT_EQ(r->peak_nits, 1100u); EXPECT_EQ(r->source, peak::source_e::host_profile);

  r = peak::resolve(false, std::nullopt, true, true, "1600", "900");
  ASSERT_TRUE(r); EXPECT_EQ(r->peak_nits, 1600u); EXPECT_EQ(r->source, peak::source_e::calibrated);

  r = peak::resolve(false, std::nullopt, true, true, "bad", "900");
  ASSERT_TRUE(r); EXPECT_EQ(r->peak_nits, 900u); EXPECT_EQ(r->source, peak::source_e::display_reported);

  EXPECT_EQ(peak::resolve(false, std::nullopt, true, true, "150", "")->peak_nits, 400u);
  EXPECT_EQ(peak::resolve(false, std::nullopt, true, true, "5000", "")->peak_nits, 2000u);
  EXPECT_FALSE(peak::resolve(false, std::nullopt, false, true, "1600", "900"));
  EXPECT_FALSE(peak::resolve(false, std::nullopt, true, false, "1600", "900"));
}

TEST(ClientHdrPeak, RespectsEffectiveHdrPolicyAndResumeRollback) {
  auto eff = [](bool hdr, bool cliSdr, std::optional<bool> appSdr, override_e base,
                std::optional<std::string_view> req = std::nullopt) {
    auto s = peak::effective_request(hdr, cliSdr, appSdr, base, req);
    return s.enable_hdr && !s.prefer_sdr_10bit && !s.force_sdr;
  };
  EXPECT_FALSE(eff(true, true, std::nullopt, override_e::automatic));
  EXPECT_TRUE(eff(true, true, false, override_e::automatic));
  EXPECT_FALSE(eff(true, false, true, override_e::automatic));
  EXPECT_FALSE(eff(true, false, std::nullopt, override_e::automatic, "force_off"));
  EXPECT_TRUE(eff(true, false, std::nullopt, override_e::force_off, "force_on"));
  EXPECT_TRUE(eff(true, false, std::nullopt, override_e::automatic));
  EXPECT_FALSE(eff(true, false, std::nullopt, override_e::force_off));
}
