"""Compile the production refresh-support helper against fake display APIs.

The fake Windows enumerator can be unavailable while the driver's securely
queried temporary-display descriptor is still present. This fixture exercises
the extracted production helper body and the production reclaimed-display
policy; it deliberately does not reimplement either decision.
"""

import pathlib
import subprocess
import tempfile


ROOT = pathlib.Path(__file__).resolve().parents[2]
SOURCE = (ROOT / "src/platform/windows/virtual_display_sunshine.cpp").read_text()


def extract_function(text, signature):
    start = text.index(signature)
    opening = text.index("(", start)
    parens, closing = 0, opening
    while True:
        if text[closing] == "(":
            parens += 1
        elif text[closing] == ")":
            parens -= 1
            if parens == 0:
                break
        closing += 1
    brace = text.index("{", closing)
    depth, end = 1, brace + 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[start:end]


production_helper = extract_function(
    SOURCE,
    "std::optional<bool> existing_virtual_display_supports_refresh(",
)
presence_start = SOURCE.index("enum class ExistingVirtualDisplayPresence")
presence = SOURCE[presence_start:SOURCE.index("};", presence_start) + 2]
presence_query = extract_function(SOURCE, "ExistingVirtualDisplayPresence existing_virtual_display_presence(")
session_plan = extract_function(SOURCE, "std::optional<VDISPLAY::policy::reclaimed_display_plan> plan_reclaimed_display(")
# Exercise both sides of the same per-attempt adapter recovery flag. Stop at
# the removal decision and at the first driver operation after a failed recheck.
reuse = SOURCE.index("if (reconciliation == VDISPLAY::catalog_policy::reconciliation::reuse)")
probe_start = SOURCE.index(";", SOURCE.index("render_adapter_request_provenance_matches(", reuse)) + 1
probe = SOURCE[probe_start:SOURCE.index("if (reclaimed_plan->action", probe_start)]
confirmation = SOURCE.index("      if (confirm_virtual_display_persistence(")
failure = SOURCE.index("\n      if (stop_token.stop_requested())", confirmation)
persist_failure = SOURCE[failure:SOURCE.index("      closeVDisplayDevice();", failure)]


PROGRAM = r'''
#include <algorithm>
#include <cstdint>
#include <iostream>
#include <limits>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>
#include "src/platform/windows/virtual_display_policy.h"

namespace display_device {
  enum class DeviceEnumerationDetail { Minimal, Full };
  struct Rational {
    std::uint32_t m_numerator = 0;
    std::uint32_t m_denominator = 1;
  };
  struct EnumeratedDevice {
    bool virtual_display = false;
    std::optional<std::uint64_t> stable_display_id;
    std::vector<Rational> m_supported_refresh_rates;
    bool m_info = true;
  };
  using EnumeratedDeviceList = std::vector<EnumeratedDevice>;
}

namespace sunshine_driver {
  inline constexpr std::uint32_t kMaxDisplayStateEntries = 16;
  inline constexpr std::uint32_t kDisplayStateKindTemporary = 2;
  inline constexpr std::uint32_t kDisplayStateKindPermanent = 1;
  struct DisplayStateEntry {
    std::uint32_t kind = 0;
    std::uint64_t display_id = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t refresh_rate_millihz = 0;
  };
  struct QueryDisplayStateResult {
    std::uint32_t entry_count = 0;
    DisplayStateEntry entries[16] {};
  };
  template<class T> struct ControlResult {
    bool success = true;
    T value {};
    int status = 0;
    unsigned long native_error = 0;
    bool ok() const { return success; }
  };
  struct ControlClient {
    bool query_succeeds = true;
    int unavailable = 0;
    QueryDisplayStateResult state {};
    ControlResult<QueryDisplayStateResult> query_display_state() {
      if (unavailable > 0) { --unavailable; return {false, {}}; }
      return {query_succeeds, state};
    }
  };
}

void log_control_failure(const char *, int, unsigned long) {}
namespace platf {
  std::string to_utf8(const std::wstring &) { return {}; }
}

namespace platf::display_helper {
  struct Coordinator {
    std::optional<display_device::EnumeratedDeviceList> devices;
    int unavailable = 0, empty = 0, full_unavailable = 0;
    bool deactivate_after_probe = false;
    static Coordinator &instance() { static Coordinator value; return value; }
    std::optional<display_device::EnumeratedDeviceList> enumerate_devices(
      display_device::DeviceEnumerationDetail detail
    ) {
      if (detail == display_device::DeviceEnumerationDetail::Full && full_unavailable > 0) {
        --full_unavailable;
        return std::nullopt;
      }
      if (unavailable > 0) { --unavailable; return std::nullopt; }
      if (empty > 0) { --empty; return display_device::EnumeratedDeviceList {}; }
      if (deactivate_after_probe) {
        deactivate_after_probe = false;
        auto before_revert = devices;
        devices->front().m_info = false;
        return before_revert;
      }
      return devices;
    }
  };
}

bool is_virtual_display_device(const display_device::EnumeratedDevice &device) {
  return device.virtual_display;
}
bool matches_virtual_display_id_identity(
  const display_device::EnumeratedDevice &device,
  std::uint64_t display_id
) {
  // The test's coordinator is the OS enumeration boundary. Its optional
  // stable ID represents the result of the production EDID+container-ID check.
  return device.stable_display_id && *device.stable_display_id == display_id;
}

namespace VDISPLAY_SUNSHINE {
#define BOOST_LOG(level) std::clog
  int waits = 0;
  bool wait_for_monitor_stop(std::stop_token token, std::chrono::milliseconds) {
    ++waits;
    return token.stop_requested();
  }
'''

PROGRAM += "\n".join((presence, presence_query, production_helper, session_plan))
PROGRAM += r'''
  std::optional<VDISPLAY::policy::reclaimed_display_plan> probe_session(
    sunshine_driver::ControlClient &client, std::uint64_t display_id,
    std::uint32_t width, std::uint32_t height, std::uint32_t requested_fps,
    bool reusable_with_current_provenance, bool requested_resolution_only,
    std::stop_token stop_token, bool &allow_driver_recovery
  ) {
    constexpr bool replace_existing = true;
''' + probe + r'''
    return reclaimed_plan;
  }

  std::optional<bool> reaches_driver_recovery(bool allow_driver_recovery, bool reused) {
    struct Result { bool reused_existing; std::optional<std::wstring> display_name; };
    const std::optional<Result> result = Result {reused, {}};
    constexpr int kMaxInitializationAttempts = 3, guid = 0;
    std::stop_token stop_token;
    const auto remove_virtual_display_impl = [](int, bool, std::stop_token) {};
    for (int attempt = 1; attempt <= kMaxInitializationAttempts; ++attempt) {
''' + persist_failure + r'''
      return true;
    }
    return std::nullopt;
  }

  bool invoke(
    sunshine_driver::ControlClient &client,
    std::uint64_t display_id,
    std::uint32_t width,
    std::uint32_t height,
    std::uint32_t refresh
  ) {
    // Isolate rate support with dimensions already verified by catalog inspection.
    return existing_virtual_display_supports_refresh(
      client, display_id, width, height, refresh, ExistingVirtualDisplayPresence::inactive, true
    ).value_or(false);
  }
}

int main() {
  constexpr std::uint64_t id = 0x617;
  constexpr std::uint32_t width = 1920;
  constexpr std::uint32_t height = 1280;
  constexpr std::uint32_t refresh = 1'000'000;
  int failures = 0;
  const auto expect = [&](bool actual, bool expected, const char *name) {
    if (actual != expected) {
      std::cerr << "FAIL: " << name << " expected=" << expected << " actual=" << actual << '\n';
      ++failures;
    }
  };
  auto &coordinator = platf::display_helper::Coordinator::instance();
  sunshine_driver::ControlClient client;
  client.state.entry_count = 1;
  client.state.entries[0] = {
    sunshine_driver::kDisplayStateKindTemporary, id, width, height, refresh
  };

  // The temporary driver's preferred descriptor is positive evidence when Full
  // Windows enumeration has no result or has no usable inactive-target modes.
  coordinator.devices = std::nullopt;
  expect(VDISPLAY_SUNSHINE::invoke(client, id, width, height, refresh), true,
         "exact driver descriptor survives unavailable Full enumeration");
  coordinator.devices = display_device::EnumeratedDeviceList {
    display_device::EnumeratedDevice {.virtual_display = true, .stable_display_id = id}
  };
  expect(VDISPLAY_SUNSHINE::invoke(client, id, width, height, refresh), true,
         "exact driver descriptor survives empty Full mode list");

  coordinator.devices = std::nullopt;
  client.state.entries[0].display_id = id + 1;
  expect(VDISPLAY_SUNSHINE::invoke(client, id, width, height, refresh), false,
         "wrong driver display ID is rejected");
  client.state.entries[0].display_id = id;
  client.state.entries[0].kind = sunshine_driver::kDisplayStateKindPermanent;
  expect(VDISPLAY_SUNSHINE::invoke(client, id, width, height, refresh), false,
         "permanent driver display is rejected");
  client.state.entries[0].kind = sunshine_driver::kDisplayStateKindTemporary;
  client.state.entries[0].width = width + 1;
  expect(VDISPLAY_SUNSHINE::invoke(client, id, width, height, refresh), false,
         "wrong driver descriptor width is rejected");
  client.state.entries[0].width = width;
  client.state.entries[0].height = height + 1;
  expect(VDISPLAY_SUNSHINE::invoke(client, id, width, height, refresh), false,
         "wrong driver descriptor height is rejected");
  client.state.entries[0].height = height;
  client.state.entries[0].refresh_rate_millihz = refresh - 1'000;
  expect(VDISPLAY_SUNSHINE::invoke(client, id, width, height, refresh), false,
         "wrong driver descriptor refresh is rejected");
  client.state.entries[0].refresh_rate_millihz = refresh;
  client.query_succeeds = false;
  expect(VDISPLAY_SUNSHINE::invoke(client, id, width, height, refresh), false,
         "failed driver state query is rejected");
  client.query_succeeds = true;
  client.state.entry_count = 0;
  expect(VDISPLAY_SUNSHINE::invoke(client, id, width, height, refresh), false,
         "omitted driver state entry does not certify a mode");
  client.state.entries[0].display_id = id + 1;
  client.state.entry_count = sunshine_driver::kMaxDisplayStateEntries + 1;
  expect(VDISPLAY_SUNSHINE::invoke(client, id, width, height, refresh), false,
         "truncated response without a match is bounded and rejected");
  client.state.entry_count = 1;
  client.state.entries[0].display_id = id;

  // A nonempty helper result is a definitive mode list: a driver descriptor
  // match must not override its explicit exclusion.
  coordinator.devices = display_device::EnumeratedDeviceList {
    display_device::EnumeratedDevice {
      .virtual_display = true,
      .stable_display_id = id,
      .m_supported_refresh_rates = {{60, 1}}
    }
  };
  expect(VDISPLAY_SUNSHINE::invoke(client, id, width, height, refresh), false,
         "nonempty helper list excluding requested refresh stays false");

  coordinator.devices = display_device::EnumeratedDeviceList {
    display_device::EnumeratedDevice {
      .virtual_display = true,
      .stable_display_id = id,
      .m_supported_refresh_rates = {{1'000, 1}}
    }
  };
  expect(VDISPLAY_SUNSHINE::invoke(client, id, width, height, refresh), true,
         "positive helper rate remains supported");
  // DISARM during the five-second REVERT grace leaves the securely reclaimed
  // monitor active. Exercise the full-catalog decision that precedes removal.
  using action = VDISPLAY::policy::reclaimed_display_action;
  bool allow_driver_recovery = true;
  const auto reclaim = [&](bool provenance = true, bool requested_only = false, std::stop_token stop = {}) {
    allow_driver_recovery = true;
    return VDISPLAY_SUNSHINE::probe_session(
      client, id, width, height, refresh, provenance, requested_only, stop, allow_driver_recovery);
  };
  for (bool empty : {false, true}) {
    auto &misses = empty ? coordinator.empty : coordinator.unavailable;
    misses = 1;
    expect(reclaim().value().action == action::reuse,
           true, "transient enumeration gap must not depart the active connector");
    misses = 100;
    VDISPLAY_SUNSHINE::waits = 0;
    expect(!reclaim() && !allow_driver_recovery, true, "persistent enumeration failure preserves the connector and adapter");
    expect(VDISPLAY_SUNSHINE::waits == 2, true, "enumeration retry is bounded");
    misses = 0;
  }
  std::stop_source stop;
  stop.request_stop();
  expect(!reclaim(true, false, stop.get_token()), true, "cancellation stops the probe");
  const auto resumed = reclaim().value();
  expect(resumed.action == action::reuse && resumed.preserve_device_identity && resumed.activation_apply_required,
         true, "fast resume keeps the active connector for session APPLY");
  expect(!VDISPLAY_SUNSHINE::reaches_driver_recovery(allow_driver_recovery, true),
         true, "a later persistence gap cannot restart the reclaimed adapter");
  expect(VDISPLAY_SUNSHINE::reaches_driver_recovery(true, false).has_value(),
         true, "normal creation retains driver recovery");
  client.unavailable = 1;
  expect(reclaim().value().action == action::reuse, true,
         "a transient driver descriptor failure does not depart the active connector");
  coordinator.devices->front().m_info = false;
  expect(reclaim().value().action == action::reuse, true, "completed restore keeps the inactive connector");
  // REVERT may finish between probes. Losing the active path does not make a
  // rate list sufficient evidence of the retained descriptor's resolution.
  coordinator.devices->front().m_info = true;
  coordinator.deactivate_after_probe = true;
  client.query_succeeds = false;
  expect(!reclaim(), true, "inactive refresh alone cannot certify full-catalog resolution");
  expect(coordinator.devices->front().m_info, false, "REVERT deactivated the display during probing");
  expect(reclaim(true, true).value().action == action::reuse, true,
         "requested-only catalog already proved resolution before this rate query");
  coordinator.devices->front().m_supported_refresh_rates.clear();
  expect(!reclaim() && !allow_driver_recovery, true, "missing inactive evidence cannot authorize removal");
  expect(!reclaim(true, true), true, "requested-only dimensions alone cannot establish a refresh mismatch");
  client.query_succeeds = true;
  client.unavailable = 1;
  expect(reclaim().value().action == action::reuse, true, "retry inactive descriptor before deciding to remove");
  coordinator.devices->front().m_info = true;
  coordinator.devices->front().m_supported_refresh_rates = {{0, 1}, {60, 0}};
  expect(reclaim().value().action == action::reuse, true, "invalid rates cannot disprove an exact driver mode");
  coordinator.devices->front().m_supported_refresh_rates.push_back({60, 1});
  expect(reclaim().value().action == action::recreate, true, "usable rates still establish a mismatch");
  coordinator.devices->front().m_supported_refresh_rates = {{1'000, 1}};
  coordinator.devices->front().stable_display_id = id + 1;
  coordinator.unavailable = 2;
  expect(!reclaim(), true, "one partial observation after failed probes cannot authorize removal");
  expect(reclaim().value().action == action::recreate, true, "a peer alone does not establish the requested target");
  coordinator.devices->front().stable_display_id = id;
  expect(reclaim(false).value().action == action::recreate, true, "active target requires adapter provenance");
  expect(reclaim(true, true).value().action == action::reuse, true, "requested-only reuse is preserved");
  coordinator.devices->front().m_supported_refresh_rates = {{60, 1}};
  expect(reclaim().value().action == action::recreate, true, "active target lacks the requested refresh");
  coordinator.devices->front().m_supported_refresh_rates = {{1'000, 1}};
  // A Windows rate match must not certify a descriptor of a different size:
  // the driver cannot switch the reused target to the new client resolution.
  client.state.entries[0].width = width + 16;
  expect(reclaim().value().action == action::recreate, true, "active target has the wrong resolution");
  expect(VDISPLAY_SUNSHINE::invoke(client, id, width, height, refresh), false,
         "positive helper rate with a different descriptor size is rejected");
  client.state.entries[0].width = width;
  client.state.entries[0].display_id = id + 1;
  expect(!reclaim(), true, "peer descriptor cannot prove active resolution or authorize departure");
  client.state.entries[0].display_id = id;
  client.query_succeeds = false;
  coordinator.unavailable = 1;
  VDISPLAY_SUNSHINE::waits = 0;
  expect(!reclaim(), true, "refresh alone cannot prove active resolution or authorize departure");
  expect(VDISPLAY_SUNSHINE::waits == 2, true, "driver and Windows probes share one retry budget");
  expect(VDISPLAY_SUNSHINE::invoke(client, id, width, height, refresh), true,
         "positive helper rate survives a failed descriptor query");
  client.query_succeeds = true;

  coordinator.devices = display_device::EnumeratedDeviceList {
    display_device::EnumeratedDevice {.virtual_display = true, .stable_display_id = id}
  };
  expect(VDISPLAY_SUNSHINE::invoke(client, id, width, height, 2'000'000), false,
         "no inferred 2x or 4x driver descriptor mode");

  client.state.entries[0].refresh_rate_millihz = refresh / 2;
  expect(!reclaim(), true, "missing Windows rates do not authorize departure for a possible multiplier mode");
  // A successful Minimal probe can be followed by a failed Full probe as
  // REVERT finishes. The descriptor alone cannot exclude a multiplier.
  coordinator.devices->front().m_info = false;
  coordinator.devices->front().m_supported_refresh_rates = {{1'000, 1}};
  coordinator.full_unavailable = 1;
  expect(reclaim().value().action == action::reuse, true,
         "retry a lost Full observation before replacing an inactive multiplier mode");
  for (const bool requested_only : {false, true}) {
    coordinator.full_unavailable = 3;
    expect(!reclaim(true, requested_only) && !allow_driver_recovery, true,
           "unavailable Full enumeration cannot prove an inactive mode mismatch");
  }
  coordinator.full_unavailable = 0;
  coordinator.devices->front().m_supported_refresh_rates = {{60, 1}};
  expect(reclaim().value().action == action::recreate, true,
         "confirmed inactive refresh mismatch still allows replacement");
  coordinator.devices->front().m_supported_refresh_rates = {{0, 1}, {60, 0}};
  expect(!reclaim(), true, "invalid rates cannot prove an inactive refresh mismatch");
  coordinator.devices->front().m_supported_refresh_rates.clear();
  expect(reclaim().value().action == action::recreate, true,
         "a consistently inactive target without GDI rates still uses the preferred mode");
  client.state.entries[0].refresh_rate_millihz = 0;
  expect(!reclaim(), true, "a missing preferred refresh cannot prove an inactive mismatch");
  coordinator.devices->front().m_info = true;
  client.state.entries[0].refresh_rate_millihz = refresh;
  client.state.entries[0].width = 0;
  expect(!reclaim(), true, "an incomplete descriptor cannot prove a resolution mismatch");
  client.state.entries[0].width = width;
  client.state.entries[1] = client.state.entries[0];
  client.state.entry_count = 2;
  expect(!reclaim(), true, "duplicate driver identities cannot authorize reuse or departure");
  client.state.entry_count = sunshine_driver::kMaxDisplayStateEntries + 1;
  expect(!reclaim(), true, "a truncated driver list cannot establish active resolution");
  client.state.entry_count = 1;

  const auto supported = VDISPLAY_SUNSHINE::invoke(client, id, width, height, refresh);
  const auto matching_provenance = VDISPLAY::policy::reclaimed_display_plan_for_session(
    true, true, supported, true
  );
  const auto stale_provenance = VDISPLAY::policy::reclaimed_display_plan_for_session(
    true, true, supported, false
  );
  expect(matching_provenance.action == VDISPLAY::policy::reclaimed_display_action::reuse,
         true, "descriptor-supported inactive plan reuses with matching provenance");
  expect(stale_provenance.action == VDISPLAY::policy::reclaimed_display_action::recreate,
         true, "descriptor-supported inactive plan recreates with mismatched provenance");

  std::cout << "Recovery mode fixture failures=" << failures << '\n';

  return failures == 0 ? 0 : 1;
}
'''


with tempfile.TemporaryDirectory(prefix="virtual-display-recovery-modes-") as temporary:
    directory = pathlib.Path(temporary)
    cpp = directory / "test.cpp"
    binary = directory / "test-recovery-modes"
    cpp.write_text(PROGRAM)
    subprocess.run(
        [
            "g++", "-std=c++20", "-Wall", "-Wextra", "-Werror",
            "-Wno-missing-field-initializers",
            "-I", str(ROOT), str(cpp), "-o", str(binary),
        ],
        check=True,
    )
    subprocess.run([str(binary)], check=True)
