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
    "bool existing_virtual_display_supports_refresh(",
)
helper_takes_client = "ControlClient" in production_helper.split("{", 1)[0]
presence_start = SOURCE.index("enum class ExistingVirtualDisplayPresence")
presence = SOURCE[presence_start:SOURCE.index("};", presence_start) + 2]
presence_query = extract_function(SOURCE, "ExistingVirtualDisplayPresence existing_virtual_display_presence(")
probe_start = SOURCE.index("auto existing_presence = existing_virtual_display_presence(")
probe = SOURCE[probe_start:SOURCE.index("const bool requested_refresh_available =", probe_start)]
plan_start = SOURCE.index("const bool requested_refresh_available =")
session_plan = SOURCE[plan_start:SOURCE.index(");", SOURCE.index("const auto reclaimed_plan =", plan_start)) + 2]


PROGRAM = r'''
#include <algorithm>
#include <cstdint>
#include <iostream>
#include <limits>
#include <optional>
#include <stop_token>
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
    QueryDisplayStateResult state {};
    ControlResult<QueryDisplayStateResult> query_display_state() {
      return {query_succeeds, state};
    }
  };
}

void log_control_failure(const char *, int, unsigned long) {}

namespace platf::display_helper {
  struct Coordinator {
    std::optional<display_device::EnumeratedDeviceList> devices;
    int unavailable = 0, empty = 0;
    static Coordinator &instance() { static Coordinator value; return value; }
    std::optional<display_device::EnumeratedDeviceList> enumerate_devices(
      display_device::DeviceEnumerationDetail
    ) {
      if (unavailable > 0) { --unavailable; return std::nullopt; }
      if (empty > 0) { --empty; return display_device::EnumeratedDeviceList {}; }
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

PROGRAM += presence + "\n" + presence_query + "\n" + production_helper
PROGRAM += r'''
  std::optional<ExistingVirtualDisplayPresence> probe_session(
    std::uint64_t display_id, bool &allow_driver_recovery, std::stop_token stop_token = {}
  ) {
    constexpr bool replace_existing = true, requested_resolution_only = false;
''' + probe + r'''
    return existing_presence;
  }

  auto reclaim_session(
    sunshine_driver::ControlClient &client, std::uint64_t display_id,
    std::uint32_t width, std::uint32_t height, std::uint32_t requested_fps,
    ExistingVirtualDisplayPresence existing_presence,
    bool reusable_with_current_provenance = true, bool requested_resolution_only = false
  ) {
    constexpr bool replace_existing = true;
''' + session_plan + r'''
    return reclaimed_plan;
  }

  bool invoke(
    sunshine_driver::ControlClient &client,
    std::uint64_t display_id,
    std::uint32_t width,
    std::uint32_t height,
    std::uint32_t refresh
  ) {
#if HELPER_TAKES_CLIENT
    return existing_virtual_display_supports_refresh(client, display_id, width, height, refresh);
#else
    (void) client;
    (void) width;
    (void) height;
    return existing_virtual_display_supports_refresh(display_id, refresh);
#endif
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
#if HELPER_TAKES_CLIENT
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
#else
  std::cout << "BASELINE: descriptor-field rejection cases await the production ControlClient overload.\n";
#endif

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
  using presence = VDISPLAY_SUNSHINE::ExistingVirtualDisplayPresence;
  using action = VDISPLAY::policy::reclaimed_display_action;
  const auto reclaim = [&](presence state, bool provenance = true, bool requested_only = false) {
    return VDISPLAY_SUNSHINE::reclaim_session(client, id, width, height, refresh, state, provenance, requested_only);
  };
  for (bool empty : {false, true}) {
    auto &misses = empty ? coordinator.empty : coordinator.unavailable;
    bool allow_driver_recovery = true;
    misses = 1;
    const auto recovered = VDISPLAY_SUNSHINE::probe_session(id, allow_driver_recovery);
    expect(recovered == presence::active && reclaim(*recovered).action == action::reuse,
           true, "transient enumeration gap must not depart the active connector");
    misses = 100;
    VDISPLAY_SUNSHINE::waits = 0;
    expect(!VDISPLAY_SUNSHINE::probe_session(id, allow_driver_recovery) && !allow_driver_recovery,
           true, "persistent enumeration failure preserves the owned connector and adapter");
    expect(VDISPLAY_SUNSHINE::waits == 2, true, "enumeration retry is bounded");
    misses = 0;
  }
  bool allow_driver_recovery = true;
  std::stop_source stop;
  stop.request_stop();
  coordinator.unavailable = 1;
  expect(!VDISPLAY_SUNSHINE::probe_session(id, allow_driver_recovery, stop.get_token()),
         true, "cancellation stops the probe before the next enumeration");
  expect(VDISPLAY_SUNSHINE::probe_session(id + 1, allow_driver_recovery) == presence::missing,
         true, "a peer alone does not establish the requested target");
  const auto resumed = reclaim(presence::active);
  expect(resumed.action == action::reuse && resumed.preserve_device_identity && resumed.activation_apply_required,
         true, "fast resume keeps the active connector for session APPLY");
  expect(reclaim(presence::inactive).action == action::reuse, true, "completed restore keeps the inactive connector");
  expect(reclaim(presence::missing).action == action::recreate, true, "missing full-catalog target is not active");
  expect(reclaim(presence::active, false).action == action::recreate, true, "active target requires adapter provenance");
  expect(reclaim(presence::active, true, true).action == action::reuse, true, "requested-only reuse is preserved");
  coordinator.devices->front().m_supported_refresh_rates = {{60, 1}};
  expect(reclaim(presence::active).action == action::recreate, true, "active target lacks the requested refresh");
  coordinator.devices->front().m_supported_refresh_rates = {{1'000, 1}};
#if HELPER_TAKES_CLIENT
  // A Windows rate match must not certify a descriptor of a different size:
  // the driver cannot switch the reused target to the new client resolution.
  client.state.entries[0].width = width + 16;
  expect(reclaim(presence::active).action == action::recreate, true, "active target has the wrong resolution");
  expect(VDISPLAY_SUNSHINE::invoke(client, id, width, height, refresh), false,
         "positive helper rate with a different descriptor size is rejected");
  client.state.entries[0].width = width;
  client.state.entries[0].display_id = id + 1;
  expect(reclaim(presence::active).action == action::recreate, true, "peer descriptor cannot prove active resolution");
  client.state.entries[0].display_id = id;
  client.query_succeeds = false;
  expect(reclaim(presence::active).action == action::recreate, true, "refresh alone cannot prove active resolution");
  expect(VDISPLAY_SUNSHINE::invoke(client, id, width, height, refresh), true,
         "positive helper rate survives a failed descriptor query");
  client.query_succeeds = true;
#endif

  coordinator.devices = display_device::EnumeratedDeviceList {
    display_device::EnumeratedDevice {.virtual_display = true, .stable_display_id = id}
  };
  expect(VDISPLAY_SUNSHINE::invoke(client, id, width, height, 2'000'000), false,
         "no inferred 2x or 4x driver descriptor mode");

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
            f"-DHELPER_TAKES_CLIENT={int(helper_takes_client)}",
            "-I", str(ROOT), str(cpp), "-o", str(binary),
        ],
        check=True,
    )
    subprocess.run([str(binary)], check=True)
