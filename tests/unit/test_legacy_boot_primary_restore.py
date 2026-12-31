"""Exercise actual legacy boot/session recovery with a recording controller.

Only OS/storage-loading collaborators are replaced. Recovery, eligibility,
stable-read/quiet-period gates, cancellation, and filesystem tier promotion are
extracted from production. Hard-coded clock/sleep leaves use a virtual clock.
--legacy-source supports before/after negative controls; --emit-only prepares
the translation unit and extraction manifest without compiling or running it.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import tempfile


def function(source, signature):
    tokens = re.findall(r"[A-Za-z_]\w*|::|[^\w\s]", signature)
    match = re.search(r"\s*".join(re.escape(token) for token in tokens), source)
    if match is None:
        raise ValueError(f"Production function not found: {signature}")
    start = match.start()
    # Default arguments such as std::stop_token st = {} contain braces before
    # the function body. Finish the parameter list before looking for it.
    end = source.index("(", start) + 1
    parentheses = 1
    while parentheses:
        parentheses += (source[end] == "(") - (source[end] == ")")
        end += 1
    end = source.index("{", end) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--repo", type=Path, default=Path(__file__).resolve().parents[2])
parser.add_argument("--legacy-source", type=Path)
parser.add_argument("--compiler", default="g++")
parser.add_argument("--emit-only", type=Path)
parser.add_argument("--cases", help="Comma-separated case names; defaults to every case")
args = parser.parse_args()
path = args.legacy_source or args.repo / "tools/display_settings_helper.cpp"
legacy = path.read_text()
manifest = {"source": str(path), "source_sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
            "extractions": {}}


def extract(signature):
    original = function(legacy, signature)
    transformed = original.replace("std::chrono::steady_clock", "FixtureClock").replace(
        "std::this_thread::sleep_for", "fixture_sleep")
    manifest["extractions"][signature] = {
        "original_sha256": hashlib.sha256(original.encode()).hexdigest(),
        "compiled_sha256": hashlib.sha256(transformed.encode()).hexdigest(),
        "clock_leaf_substitutions": original.count("std::chrono::steady_clock")
        + original.count("std::this_thread::sleep_for"),
    }
    return transformed


controller_methods = "\n".join(extract(signature) for signature in (
    "static std::string normalize_device_id(", "static bool contains_ci(",
    "static bool equals_ci(", "static bool is_virtual_display_device(",
    "static bool is_active_display_device(",
))
# Keep the loader's real availability and exclusion filtering after the fake file read.
loader = function(legacy, "std::optional<LoadedSnapshot> load_display_settings_snapshot_with_metadata(")
loader_signature = loader[:loader.index("      std::error_code ec;")]
loader_filter = loader[loader.index("      if (raw_topology)"):]
if "static bool is_required_physical_id(" in legacy:
    controller_methods += extract("static bool is_required_physical_id(")
if "bool no_other_physical_display_active(" in legacy:
    controller_methods += extract("bool no_other_physical_display_active(")
elif "bool only_virtual_displays_active(" in legacy:
    controller_methods += extract("bool only_virtual_displays_active(")
if "bool golden_target_matches(" in legacy:
    service_snapshot_checks = extract("static std::set<std::string> snapshot_device_set(") + extract("bool golden_target_matches(")
else:
    service_snapshot_checks = ""
for signature in ("bool golden_ready_to_commit(", "bool session_tiers_unavailable("):
    if signature in legacy:
        service_snapshot_checks += extract(signature)
if "live_desktop_to_preserve(" in legacy:
    controller_methods += extract(
        "std::optional<display_device::DisplaySettingsSnapshot> live_desktop_to_preserve(")
service_methods = service_snapshot_checks + "\n".join(extract(signature) for signature in (
    "static display_device::ActiveTopology canonical_topology(",
    "static bool equal_snapshots_strict(", "bool read_stable_snapshot(",
    "bool quiet_period(", "bool promote_current_snapshot_to_previous(",
    "void clear_session_restore_snapshots_after_golden(",
    "bool apply_session_snapshot_from_path(", "bool try_restore_once_if_valid(",
))
service_methods += "\ntemplate<typename CancelPredicate>\n" + extract("static bool wait_with_cancel(")
for signature in ("std::set<std::string> known_present_devices(", "bool should_skip_golden(",
                  "bool apply_golden_and_confirm("):
    service_methods += "\n" + extract(signature)
deferred_bookkeeping = "enum class RestoredSnapshot" in legacy
snapshot_declaration = ""
if deferred_bookkeeping:
    snapshot_declaration = re.search(r"enum class RestoredSnapshot[^;]+;", legacy).group()
    retry_type = re.search(r"struct GoldenRetry \{.*?\n    \};", legacy, re.S)
    if retry_type:
        snapshot_declaration += "\n" + retry_type.group() + "\nGoldenRetry golden_retry;"
    service_methods = snapshot_declaration + "\n" + service_methods + "\n" + extract("void commit_restored_snapshot(")

restore_types = restore_methods = initial_attempt = retry_attempt = completion = ""
capture_at_apply = disarm = ""
has_restore_completion = "bool confirm_restore_attempt(" in legacy
worker = ""
if has_restore_completion:
    worker = legacy[legacy.index("  class ShellRefreshWorker"):legacy.index("  // Simple framed protocol")]
    poller = function(legacy, "static void restore_poll_proc(")
    statements = re.findall(
        r"(?m)^[ \t]*(?:attempt = self->current_restore_attempt\([^;]+;|"
        r"self->begin_restore_stage_reconciliation\([^;]+;|"
        r"(?:initial_success|success) = self->try_restore_once_if_valid\([^;]+;)", poller)
    assert len(statements) == 6
    initial_attempt = "\n".join(statements[:3]).replace("initial_success =", "success =")
    retry_attempt = "\n".join(statements[3:])
    completion = re.search(r"self->confirm_restore_attempt\([^()\n]+restored_snapshot\)", poller).group()
    restore_methods = "\n".join(extract(signature) for signature in (
        "bool begin_restore_stage_reconciliation(", "RestoreAttempt restore_attempt_locked(",
        "RestoreAttempt current_restore_attempt(", "bool confirm_restore_attempt(",
        "static bool path_exists(", "bool capture_current_snapshot(", "bool save_snapshot_with_retry(",
    ))
    # Drive the production polling loop with the same clock and snapshot store.
    publish = "void publish_restore_exit(" if "void publish_restore_exit(" in legacy else "void publish_restored_status("
    restore_methods += "\n" + "\n".join(extract(signature) for signature in (
        "void reset_restore_backoff(", "void register_restore_failure(", "bool await_restore_backoff(",
        "bool finish_restore_stage_reconciliation(", "void clear_restore_origin(",
        "void finish_cancelled_restore(", "void poll_restore_exit(", publish, "static void restore_poll_proc(",
    ))
    restore_types += legacy[legacy.index("    static constexpr auto kRestoreWindowPrimary"):
                            legacy.index("    static constexpr auto kReconnectExitGrace")]
    restore_types += legacy[legacy.index("    std::atomic<size_t> restore_backoff_index"):
                            legacy.index("    // IPC command queue")]
    capture_at_apply = extract("if (!ServiceState::path_exists(state.session_current_path))")
    disarm_begin = legacy.index("    } else if (type == MsgType::Disarm) {")
    disarm_end = legacy.index("    } else if (type == MsgType::SnapshotCurrent) {", disarm_begin)
    disarm = legacy[legacy.index("\n", disarm_begin):disarm_end]
    for name in ("RestoreAttempt", "RestoreExit"):
        start = legacy.index(f"struct {name} {{")
        restore_types += legacy[start:legacy.index("};", start) + 2] + "\n"
boot = legacy[legacy.index('Display helper started in restore mode (--restore flag)'):]
assignment = re.search(r"state\.preserve_active_physical_primary\.store\([^;]+;", boot)
boot_assignment = assignment.group() if assignment else "(void) state;"
# A missing pre-fix startup flag must cause a runtime regression, not an
# extraction/compilation failure. The old recovery methods never read this stub.
field = re.search(r"std::atomic<bool> preserve_active_physical_primary\s*\{[^}]*\};", legacy)
flag_declaration = field.group() if field else "std::atomic<bool> preserve_active_physical_primary {false};"
manifest["boot_assignment"] = boot_assignment
manifest["flag_declaration"] = flag_declaration
restore_arguments = "{}, 7"
if "bool golden_first, bool prefer_golden_if_missing" in service_methods:
    restore_arguments += ", state.always_restore_from_golden, state.prefer_golden_if_current_missing"
try_restore = f"return state.try_restore_once_if_valid({restore_arguments});"
if deferred_bookkeeping:
    restore_arguments += ", restored_snapshot"
    if retry_type:
        restore_arguments += ", state.golden_retry"
    try_restore = f"""
    ServiceState::RestoredSnapshot restored_snapshot {{}};
    if (!state.try_restore_once_if_valid({restore_arguments})) return false;
    state.commit_restored_snapshot(restored_snapshot);
    return true;
    """

program = ("#define TEST_RESTORE_OPTION_CHANGES\n" if has_restore_completion else "") + r'''
#include "src/platform/windows/legacy_restore_event_policy.h"
#include "src/platform/windows/recovery_status.h"
#include <mutex>
#include <algorithm>
#include <array>
#include <condition_variable>
#include <atomic>
#include <cassert>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <latch>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>
using namespace std::chrono_literals;
namespace fs = std::filesystem;
struct FixtureClock {
  static inline std::chrono::steady_clock::time_point value {};
  static auto now() { return value; }
};
void fixture_sleep(std::chrono::milliseconds duration) { FixtureClock::value += duration; }
struct NullLog { template<class T> NullLog &operator<<(const T &) { return *this; } };
#define BOOST_LOG(level) NullLog {}
namespace display_device {
  using ActiveTopology = std::vector<std::vector<std::string>>;
  enum class DeviceEnumerationDetail { Minimal };
  struct EnumeratedDevice {
    std::string m_device_id, m_display_name, m_friendly_name;
    struct Edid { std::string m_manufacturer_id; };
    std::optional<Edid> m_edid;
    std::optional<int> m_info;
  };
  using EnumeratedDeviceList = std::vector<EnumeratedDevice>;
  struct DisplaySettingsSnapshot {
    ActiveTopology m_topology;
    std::map<std::string, int> m_modes;
    std::map<std::string, std::optional<bool>> m_hdr_states;
    std::string m_primary_device;
    std::map<std::string, std::pair<int, int>> m_origins;
    bool operator==(const DisplaySettingsSnapshot &) const = default;
  };
  bool equalDisplayModes(const auto &a, const auto &b) { return a == b; }
}
using Snapshot = display_device::DisplaySettingsSnapshot;
Snapshot snapshot(std::initializer_list<std::string> ids) {
  Snapshot result;
  for (const auto &id : ids) { result.m_topology.push_back({id}); result.m_modes[id] = 60; }
  if (!ids.size()) return result;
  result.m_primary_device = *ids.begin();
  return result;
}
struct DisplayController {
  using layout_rotation_map_t = std::map<std::string, int>;
  struct LoadedSnapshot {
    Snapshot snapshot;
    int snapshot_version = 2;
    bool has_layout_data = false;
    layout_rotation_map_t layout_rotations;
  };
  static constexpr int snapshot_layout_version_latest = 2;
  Snapshot live;
  display_device::EnumeratedDeviceList devices;
  std::map<std::string, LoadedSnapshot> files;
  std::vector<std::string> exclusions;
  layout_rotation_map_t live_rotations;
  std::vector<Snapshot> applied;
  mutable int captures = 0;
  mutable int enumerations = 0;
  std::function<void(int)> on_capture;
  std::function<void(int)> on_enumerate;
  std::function<void()> on_apply, on_restore_enumeration;
  std::function<void(const fs::path &)> on_snapshot_load;
  bool apply_succeeds = true, validation_succeeds = true;
  bool enumeration_known = true;
  Snapshot snapshot() const {
    ++captures;
    if (on_capture) on_capture(captures);
    return live;
  }
  bool is_topology_valid(const Snapshot &s) const {
    std::set<std::string> ids;
    if (s.m_topology.empty()) return false;
    for (const auto &group : s.m_topology) {
      if (group.empty() || group.size() > 2) return false;
      for (const auto &id : group) if (id.empty() || !ids.insert(id).second) return false;
    }
    return true;
  }
  auto enumerate_nonempty_devices_known(display_device::DeviceEnumerationDetail) const
      -> std::optional<display_device::EnumeratedDeviceList> {
    ++enumerations;
    if (on_enumerate) on_enumerate(enumerations);
    if (!enumeration_known || devices.empty()) return std::nullopt;
    return devices;
  }
  std::vector<std::string> enum_all_device_ids() const {
    std::vector<std::string> ids;
    for (const auto &device : devices) ids.push_back(device.m_device_id);
    return ids;
  }
  std::optional<std::set<std::string>> required_physical_restore_device_ids(std::initializer_list<fs::path>) {
    return std::set<std::string> {};
  }
  std::optional<std::set<std::string>> present_physical_restore_device_ids() {
    if (on_restore_enumeration) on_restore_enumeration();
    return std::set<std::string> {"A", "B", "C"};
  }
  auto snapshot_exclusions_copy() const { return exclusions; }
  auto missing_devices_for_topology(const display_device::ActiveTopology &topology) const {
    std::vector<std::string> missing;
    for (const auto &group : topology) for (const auto &id : group) {
      if (std::none_of(devices.begin(), devices.end(), [&](const auto &d) {
            return normalize_device_id(d.m_device_id) == normalize_device_id(id);
          })) missing.push_back(id);
    }
    return missing;
  }
  auto enumerate_devices(display_device::DeviceEnumerationDetail) const { return devices; }
  ''' + loader_signature + r'''
    if (on_snapshot_load) on_snapshot_load(path);
    std::ifstream input(path);
    const std::string marker {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    const auto found = files.find(marker);
    if (found == files.end()) return std::nullopt;
    auto [snap, snapshot_version, has_layout_data, layout_rotations] = found->second;
''' + loader_filter + r'''
  std::optional<Snapshot> load_display_settings_snapshot(const fs::path &path) const {
    const auto loaded = load_display_settings_snapshot_with_metadata(path);
    if (!loaded) return std::nullopt;
    return loaded->snapshot;
  }
  std::function<void(const display_device::ActiveTopology &)> on_validate;
  bool validate_topology_with_os(const auto &topology) const {
    if (on_validate) on_validate(topology);
    return validation_succeeds;
  }
  std::string signature(const Snapshot &) const { return "recorded"; }
  auto snapshot_layout_rotations() const { return live_rotations; }
  bool current_layout_matches(const layout_rotation_map_t &expected) const { return live_rotations == expected; }
  bool apply_snapshot(const Snapshot &s, const layout_rotation_map_t *rotations = nullptr) {
    applied.push_back(s);
    if (!apply_succeeds) return false;
    live = s;
    if (rotations) live_rotations = *rotations;
    if (on_apply) on_apply();
    return true;
  }
  bool save_display_settings_snapshot_to_file(const fs::path &path) {
    const std::string marker = "pre-apply";
    files[marker] = {live, 2, true, live_rotations};
    return static_cast<bool>(std::ofstream(path) << marker);
  }
''' + controller_methods + r'''
};
std::function<void()> refresh_shell_after_display_change;
''' + worker + r'''
struct ServiceState {
  DisplayController controller;
  fs::path session_current_path, session_previous_path, golden_path;
  std::atomic<bool> always_restore_from_golden {false}, prefer_golden_if_current_missing {true};
  std::atomic<bool> restore_requested {true}, restore_attempted_unconfirmed {false}, session_saved {true};
  std::atomic<bool> exit_after_revert {false};
  std::atomic<uint64_t> restore_cancel_generation {7};
  std::atomic<long long> last_session_restore_success_ms {0};
''' + flag_declaration + r'''
#ifdef TEST_RESTORE_OPTION_CHANGES
''' + restore_types + r'''
  enum class RestoreWindow { Primary, Event };
  std::atomic<RestoreWindow> restore_active_window {RestoreWindow::Primary};
  std::atomic<long long> restore_active_until_ms {0}, last_restore_event_ms {0};
  std::atomic<bool> restore_poll_active {true}, event_pump_running {true}, retry_revert_on_topology {false};
  std::atomic<bool> running {true};
  std::atomic<bool> *running_flag = &running;
  std::condition_variable restore_event_cv;
  unsigned restore_publications_pending = 0;
  struct Pump { void stop() {} } event_pump;
  struct Refresh {
    int requests = 0;
    ShellRefreshWorker *worker = nullptr;
    void request() { ++requests; if (worker) worker->request(); }
    bool idle() const { return !worker || worker->idle(); }
  } shell_refresh;
  bool restore_event_flag = false;
  std::atomic<bool> command_worker_stop {false};
  int unresolved = 0;
  static void delete_restore_scheduled_task() {}
  bool reconcile_deferred_physical_return(uint64_t) { return false; }
  bool deferred_physical_return_waiting_for_quiet_period() { return false; }
  std::function<void()> on_wait;
  bool wait_for_restore_event(std::stop_token, std::chrono::milliseconds timeout) {
    fixture_sleep(timeout);
    assert(FixtureClock::now().time_since_epoch() < 4min);
    if (on_wait) on_wait();
    return false;
  }
  void publish_recovery_status(display_helper::recovery_status::status value, uint64_t ticket,
                               uint64_t generation, uint64_t epoch) {
    assert(!restore_requested && !restore_poll_active);
    assert(recovery_status.publish(value, ticket, generation, epoch) == (ticket != 0));
  }
  std::mutex restore_event_mutex, recovery_status_mutex, golden_snapshot_mutex;
  display_helper::recovery_status::policy recovery_status;
  display_helper::legacy_restore_event_policy::deferred_physical_return_t deferred_physical_return;
  std::optional<RestoreExit> pending_restore_exit;
  std::optional<uint64_t> restore_exit_origin_epoch;
  std::atomic<uint64_t> restore_origin_epoch {1};
  std::atomic<bool> restore_stage_running {false};
  std::atomic<long long> deferred_physical_return_ready_ms {0};
  uint64_t connected_epoch = 1;
  uint64_t current_connection_epoch() const { return connected_epoch; }
  static long long steady_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(FixtureClock::now().time_since_epoch()).count();
  }
#endif
  int golden_fallbacks = 0;
  void clear_golden_restore_status(const char *) {}
  void reset_pending_golden_session_fallbacks() { golden_fallbacks = 0; }
  int note_pending_golden_session_fallback() { return ++golden_fallbacks; }
  void register_unresolved_golden_restore_request(const char *) {
#ifdef TEST_RESTORE_OPTION_CHANGES
    ++unresolved;
#endif
  }
  void note_golden_restore_issue(const char *) {}
''' + service_methods + r'''
#ifdef TEST_RESTORE_OPTION_CHANGES
''' + restore_methods + r'''
  void supersede_recovery_status() { recovery_status.supersede(); }
  void stop_restore_polling() {
    std::lock_guard lock(restore_event_mutex);
    ++restore_cancel_generation;
    restore_requested = false;
    restore_attempted_unconfirmed = false;
  }
  void disarm_restore_requests(const char *) { stop_restore_polling(); }
  bool run_attempt(bool retry) {
    auto *self = this;
    const uint64_t guard_generation = restore_cancel_generation;
    std::stop_token st;
    auto attempt = current_restore_attempt(guard_generation, restore_origin_epoch);
    ''' + ("RestoredSnapshot restored_snapshot {};" if deferred_bookkeeping else "") + r'''
    bool success;
    if (retry) {
      ''' + retry_attempt + r'''
    } else {
      ''' + initial_attempt + r'''
    }
    return success && ''' + completion + r''';
  }
#endif
};
#ifdef TEST_RESTORE_OPTION_CHANGES
void capture_apply_baseline(ServiceState &state) {
  state.stop_restore_polling();
''' + capture_at_apply + r'''
}
void disarm_restore(ServiceState &state, std::span<const uint8_t> payload) {
''' + disarm + r'''
}
#endif
void configure_boot(ServiceState &state) {
''' + boot_assignment + r'''
}
std::string contents(const fs::path &p) {
  std::ifstream input(p);
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}
struct Fixture {
  ServiceState state;
  fs::path directory;
  Fixture(const fs::path &root, const std::string &name) : directory(root / name) {
    FixtureClock::value = {};
    fs::create_directories(directory);
    state.session_current_path = directory / "current.json";
    state.session_previous_path = directory / "previous.json";
    state.golden_path = directory / "golden.json";
    state.controller.live = snapshot({"A", "B", "C"});
    for (const auto &id : {"A", "B", "C", "DUMMY"}) {
      state.controller.devices.push_back({id, "DISPLAY_" + std::string(id), "Physical", {}, 1});
    }
  }
  void save(const fs::path &path, const Snapshot &s, const std::string &marker) {
    state.controller.files[marker] = {s, 2, true, {{"B", 90}}};
    std::ofstream(path) << marker;
  }
  bool run() { ''' + try_restore + r''' }
};
void preserves_boot_history(const fs::path &root, bool previous) {
  Fixture f(root, previous ? "previous" : "current");
  configure_boot(f.state);
  f.save(f.state.session_current_path, previous ? snapshot({"MISSING"}) : snapshot({"B", "C"}), "current-marker");
  f.save(f.state.session_previous_path, previous ? snapshot({"B", "C"}) : snapshot({"MISSING"}), "previous-marker");
  const auto before = f.state.controller.live;
  assert(f.run());
  assert(f.state.controller.applied.empty());
  assert(f.state.controller.live == before);
  assert(contents(f.state.session_current_path) == "current-marker");
  assert(contents(f.state.session_previous_path) == "previous-marker");
}
void drift_or_cancel(const fs::path &root, bool cancel) {
  Fixture f(root, cancel ? "cancel" : "drift");
  configure_boot(f.state);
  f.save(f.state.session_current_path, snapshot({"B", "C"}), "current-marker");
  f.save(f.state.session_previous_path, snapshot({"MISSING"}), "previous-marker");
  f.state.controller.on_capture = [&](int capture) {
    if (cancel) f.state.restore_cancel_generation.store(8);
    else if (capture > 1) ++f.state.controller.live.m_modes["A"];
  };
  assert(!f.run());
  assert(f.state.controller.applied.empty());
  assert(contents(f.state.session_current_path) == "current-marker");
  assert(contents(f.state.session_previous_path) == "previous-marker");
}
void invalid_saved_topology(const fs::path &root) {
  Fixture f(root, "invalid_saved");
  configure_boot(f.state);
  auto invalid = snapshot({"B", "C"});
  invalid.m_topology.push_back({"B"});
  f.save(f.state.session_current_path, invalid, "current-marker");
  f.save(f.state.session_previous_path, snapshot({"MISSING"}), "previous-marker");
  assert(!f.run());
  assert(f.state.controller.applied.empty());
  assert(contents(f.state.session_current_path) == "current-marker");
  assert(contents(f.state.session_previous_path) == "previous-marker");
}
void late_preservation_transition(const fs::path &root, const std::string &kind) {
  Fixture f(root, kind);
  configure_boot(f.state);
  const bool previous = kind == "late_virtual_previous";
  f.save(f.state.session_current_path, previous ? snapshot({"MISSING"}) : snapshot({"B", "C"}), "current-marker");
  f.save(f.state.session_previous_path, previous ? snapshot({"B", "C"}) : snapshot({"MISSING"}), "previous-marker");
  const auto add_virtual = [&] {
    f.state.controller.devices.push_back({"V", "DISPLAY_V", "Sunshine Virtual Display", {}, 1});
  };
  f.state.controller.on_capture = [&](int capture) {
    // Capture 5 is the first quiet-period read, after the expected desktop
    // already passed the initial two stable reads. This is the review repro.
    if (capture == 5) {
      if (kind == "late_virtual" || kind == "late_virtual_previous") {
        f.state.controller.live = snapshot({"A", "B", "C", "V"});
        f.state.controller.live.m_primary_device = "V";
        add_virtual();
      } else if (kind == "late_physical") {
        f.state.controller.live.m_modes["A"] = 120;
      } else if (kind == "late_cancel") {
        f.state.restore_cancel_generation.store(8);
      } else if (kind == "late_stop") {
        f.state.restore_requested.store(false);
      } else if (kind == "late_golden") {
        f.state.always_restore_from_golden.store(true);
      }
    }
    // Capture 13 is the completion eligibility read after the quiet interval.
    if (capture == 13 && kind == "late_exclusion") {
      f.state.controller.exclusions = {" a "};
    }
  };
  f.state.controller.on_enumerate = [&](int enumeration) {
    if (enumeration == 2) {
      if (kind == "virtual_during_revalidation") add_virtual();
      else if (kind == "cancel_during_revalidation") f.state.restore_cancel_generation.store(8);
    }
  };
  assert(!f.run());
  assert(f.state.controller.applied.empty());
  assert(contents(f.state.session_current_path) == "current-marker");
  assert(contents(f.state.session_previous_path) == "previous-marker");
}
void exact_restore_control(const fs::path &root, const std::string &kind) {
  Fixture f(root, kind);
  configure_boot(f.state);
  auto baseline = snapshot({"B", "C"});
  if (kind == "ordinary" || kind == "exclusive") {
    f.state.preserve_active_physical_primary.store(false);
    // Ordinary IPC REVERT also sets this: it is not proof of boot recovery.
    f.state.exit_after_revert.store(true);
    if (kind == "exclusive") baseline = snapshot({"B"});
  } else if (kind == "golden" || kind == "golden_missing") {
    f.state.always_restore_from_golden.store(true);
    if (kind == "golden") f.save(f.state.golden_path, snapshot({"B"}), "golden-marker");
  } else if (kind == "excluded") {
    f.state.controller.exclusions = {" a "};
  } else if (kind == "primary_in_baseline") {
    baseline = snapshot({"A", "B"});
  } else if (kind == "dummy" || kind == "partial_baseline") {
    f.state.controller.live = kind == "dummy" ? snapshot({"DUMMY"}) : snapshot({"DUMMY", "B"});
    baseline = snapshot({"A", "B", "C"});
    for (auto &device : f.state.controller.devices) {
      if (device.m_device_id == "A" || device.m_device_id == "C") {
        device.m_display_name.clear(); device.m_info.reset();
      }
    }
  } else if (kind == "virtual" || kind == "virtual_primary") {
    f.state.controller.devices.push_back({"V", "DISPLAY_V", "Sunshine Virtual Display", {}, 1});
    f.state.controller.live.m_topology.push_back({"V"});
    f.state.controller.live.m_modes["V"] = 60;
    if (kind == "virtual_primary") f.state.controller.live.m_primary_device = "V";
  } else if (kind == "unknown_enumeration") {
    f.state.controller.enumeration_known = false;
  } else if (kind == "missing_primary_mode") {
    f.state.controller.live.m_modes.erase("A");
  } else if (kind == "inactive_primary") {
    auto &a = f.state.controller.devices.front(); a.m_display_name.clear(); a.m_info.reset();
  } else if (kind == "invalid_live") {
    f.state.controller.live.m_topology.clear();
  } else { assert(false && "unknown control"); }
  f.save(f.state.session_current_path, baseline, "current-marker");
  f.save(f.state.session_previous_path, snapshot({"MISSING"}), "previous-marker");
  assert(f.run());
  assert(!f.state.controller.applied.empty());
  assert(f.state.controller.live == (kind == "golden" ? snapshot({"B"}) : baseline));
  assert(!fs::exists(f.state.session_current_path));
  if (kind == "golden") assert(!fs::exists(f.state.session_previous_path));
  else assert(contents(f.state.session_previous_path) == "current-marker");
  assert(f.state.always_restore_from_golden.load() == (kind == "golden" || kind == "golden_missing"));
}
#ifdef TEST_RESTORE_OPTION_CHANGES
void restore_option_change(const fs::path &root, const std::string &name) {
  Fixture f(root, name);
  FixtureClock::value += 100s;
  const auto current = snapshot({"B", "C"});
  const auto previous = snapshot({"C"});
  const auto golden = snapshot({"A"});
  f.save(f.state.session_current_path, current, "current-marker");
  f.save(f.state.session_previous_path, previous, "previous-marker");
  f.save(f.state.golden_path, golden, "golden-marker");
  const bool equivalent = name.starts_with("options_equivalent_");
  const bool to_golden = name.starts_with("options_to_golden_");
  const bool during_apply = equivalent || name.find("_apply_") != std::string::npos;
  const bool retry = name.ends_with("_retry");
  f.state.always_restore_from_golden = !equivalent && !to_golden;
  f.state.recovery_status.begin(7, 7, 1);
  bool reissued = false;
  const auto reissue = [&] {
    if (reissued) return;
    reissued = true;
    std::lock_guard lock(f.state.restore_event_mutex);
    f.state.always_restore_from_golden = to_golden;
    f.state.restore_origin_epoch = 2;
    f.state.recovery_status.begin(8, 7, 2);
  };
  if (during_apply) f.state.controller.on_apply = reissue;
  else f.state.controller.on_restore_enumeration = reissue;

  const bool confirmed = f.state.run_attempt(retry);
  assert(reissued);
  if (during_apply && !equivalent) {
    assert(!confirmed && !f.state.pending_restore_exit);
    assert(f.state.last_session_restore_success_ms == 0);
    assert(contents(f.state.session_current_path) == "current-marker");
    assert(contents(f.state.session_previous_path) == "previous-marker");
    assert(f.state.run_attempt(true));
  } else {
    assert(confirmed);
  }
  assert(f.state.pending_restore_exit && f.state.pending_restore_exit->epoch == 2);
  const auto &applied = f.state.controller.applied;
  assert(applied.size() == (during_apply && !equivalent ? 2 : 1));
  assert(applied.back() == (to_golden ? golden : current));
  assert(!fs::exists(f.state.session_current_path));
  if (to_golden) {
    assert(!fs::exists(f.state.session_previous_path));
    assert(f.state.last_session_restore_success_ms == 0);
  } else {
    assert(contents(f.state.session_previous_path) == "current-marker");
    assert(f.state.last_session_restore_success_ms != 0);
  }
}

void interim_session_fallback(const fs::path &root, const std::string &name) {
  Fixture f(root, name);
  FixtureClock::value += 100s;
  auto current = snapshot({"B"});
  auto previous = current;
  previous.m_modes["B"] = 50;
  const auto golden = snapshot({"MISSING"});
  f.save(f.state.session_current_path, current, "current-marker");
  f.save(f.state.session_previous_path, previous, "previous-marker");
  f.save(f.state.golden_path, golden, "golden-marker");
  f.state.always_restore_from_golden = true;
  f.state.recovery_status.begin(7, 7, 1);
  const bool cancel = name == "fallback_cancel";
  const bool supersede = name == "fallback_superseded";
  const bool unconfirmed = name == "fallback_unconfirmed";
  const bool retry = name.ends_with("_retry");
  bool interrupted = false;
  if (cancel || supersede) {
    f.state.controller.on_snapshot_load = [&](const fs::path &path) {
      if (!interrupted && path == f.state.golden_path && !f.state.controller.applied.empty()) {
        interrupted = true;
        if (cancel) {
          f.state.stop_restore_polling();
        } else {
          std::lock_guard lock(f.state.restore_event_mutex);
          f.state.prefer_golden_if_current_missing = false;
        }
      }
    };
  }
  if (unconfirmed) f.state.controller.apply_succeeds = false;

  assert(!f.state.run_attempt(retry));
  assert(!f.state.pending_restore_exit);
  if (cancel || supersede || unconfirmed) {
    assert(f.state.last_session_restore_success_ms == 0);
    assert(unconfirmed || interrupted);
    assert(contents(f.state.session_current_path) == "current-marker");
    assert(contents(f.state.session_previous_path) == "previous-marker");
    return;
  }

  assert(f.state.last_session_restore_success_ms != 0);
  assert(f.state.restore_requested && f.state.controller.live == current);
  if (name == "fallback_golden_returns") {
    f.state.controller.devices.push_back({"MISSING", "DISPLAY_MISSING", "Physical", {}, 1});
    assert(f.state.run_attempt(true));
    assert(f.state.controller.live == golden);
    assert(!fs::exists(f.state.session_current_path) && !fs::exists(f.state.session_previous_path));
    return;
  }
  auto desktop = current;
  desktop.m_modes["B"] = 75;
  f.state.controller.live = desktop;
  if (name.starts_with("fallback_disarm")) {
    const uint8_t force = 1;
    disarm_restore(f.state, std::span(&force, 1));
    assert(!f.state.restore_requested);
  }
  capture_apply_baseline(f.state);
  f.state.controller.live.m_modes["B"] = 144;
  f.state.restore_requested = true;
  assert(!f.state.run_attempt(true));
  assert(f.state.controller.live == desktop);
  assert(contents(f.state.session_previous_path) == "pre-apply");
}

void golden_after_rejection(const fs::path &root, const std::string &name) {
  Fixture f(root, name);
  auto &state = f.state;
  auto &display = state.controller;
  const auto session = snapshot({"B"});
  auto golden = snapshot({"A", "C"});
  f.save(state.session_current_path, session, "session");
  f.save(state.golden_path, golden, "golden");
  state.always_restore_from_golden = true;
  state.recovery_status.begin(7, 7, 1);
  display.on_apply = [&] {
    if (display.live == golden) display.live.m_modes["A"] = 50;
  };
  assert(!state.run_attempt(false));
  assert((display.applied == std::vector<Snapshot> {golden, golden, session}));
  assert(display.live == session && contents(state.session_previous_path) == "session");
  display.applied.clear();
  display.on_apply = {};

  if (name == "rejected_converged") {
    display.live = golden;
    assert(state.run_attempt(true));
    assert(display.applied.empty() && !fs::exists(state.session_previous_path));
    return;
  }
  if (name == "rejected_changed_mode" || name == "rejected_changed_origin") {
    if (name == "rejected_changed_mode") golden.m_modes["A"] = 75;
    else golden.m_origins["C"] = {1920, 0};
    display.files.at("golden").snapshot = golden;
  } else if (name == "rejected_changed_rotation") {
    display.files.at("golden").layout_rotations = {{"A", 90}};
  } else {
    std::erase_if(display.devices, [](const auto &d) { return d.m_device_id == "C"; });
    if (name == "rejected_excluded") {
      display.exclusions = {" c "};
      golden = snapshot({"A"});
    } else {
      if (name == "rejected_all_missing") {
        std::erase_if(display.devices, [](const auto &d) { return d.m_device_id == "A"; });
      }
      assert(!state.run_attempt(true));
      assert(state.restore_requested && !state.pending_restore_exit);
      assert(display.applied.empty() && display.live == session);
      assert(contents(state.session_previous_path) == "session");
      if (name == "rejected_all_missing") return;
      display.devices.push_back({"C", "", "Physical", {}, {}});
    }
  }
  assert(state.run_attempt(true));
  assert(display.applied == std::vector<Snapshot> {golden});
  assert(display.live == golden && !fs::exists(state.session_previous_path));
  if (name == "rejected_changed_rotation") assert(display.live_rotations.at("A") == 90);
}

void golden_verification(const fs::path &root, const std::string &name) {
  Fixture f(root, name);
  auto &state = f.state;
  auto &display = state.controller;
  const auto session = snapshot({"B"});
  const auto golden = snapshot({"A", "C"});
  const auto devices = display.devices;
  auto unplug = [&] { std::erase_if(display.devices, [](const auto &d) { return d.m_device_id == "C"; }); };
  unplug();
  f.save(state.session_previous_path, session, "session");
  f.save(state.golden_path, golden, "golden");
  state.recovery_status.begin(7, 7, 1);

  if (name.starts_with("validation_")) {
    bool probed = false;
    display.on_validate = [&](const auto &topology) {
      if (topology != snapshot({"A"}).m_topology) return;
      probed = true;
      if (name == "validation_return") display.devices = devices;
      if (name == "validation_excluded") display.exclusions = {" c "};
    };
    assert(state.run_attempt(false) && probed);
    const bool incomplete = name == "validation_missing";
    const auto expected = incomplete ? session : (name == "validation_return" ? golden : snapshot({"A"}));
    assert(display.applied == std::vector<Snapshot> {expected});
    assert(fs::exists(state.session_previous_path) == incomplete);
    return;
  }

  std::erase_if(display.devices, [](const auto &d) { return d.m_device_id == "A"; });
  state.always_restore_from_golden = true;
  display.files.at("golden").layout_rotations = {{"C", 90}};
  display.on_apply = [&] { display.devices = devices; };
  assert(!state.run_attempt(false) && display.live == session);
  display.applied.clear();
  if (name.starts_with("final_")) {
    bool reloaded = false;
    display.on_snapshot_load = [&](const fs::path &path) {
      if (path != state.golden_path || display.applied.empty()) return;
      reloaded = true;
      // C stays connected and loadable, but may no longer be active.
      if (name == "final_inactive") {
        display.live = snapshot({"A"});
        display.devices[2].m_display_name.clear();
        display.devices[2].m_info.reset();
      }
      if (name == "final_rotation") display.live_rotations["C"] = 0;
      if (name == "final_mode") display.live.m_modes["A"] = 50;
    };
    const bool stable = name == "final_stable";
    assert(state.run_attempt(true) == stable && reloaded);
    assert(state.pending_restore_exit.has_value() == stable);
    if (stable) {
      assert(display.live == golden && !fs::exists(state.session_previous_path));
    } else {
      assert(state.restore_requested && contents(state.session_previous_path) == "session");
      assert(state.recovery_status.value() == display_helper::recovery_status::status::active);
    }
    return;
  }
  int samples = 0;
  display.on_apply = [&] {
    samples = 0;
    if ((name == "quiet_retry" || name == "quiet_cancel") && display.applied.size() == 1) {
      display.live.m_modes["A"] = 50;
    }
  };
  if (name == "quiet_existing") {
    display.live = golden;
    display.live_rotations = {{"C", 90}};
  }
  display.on_capture = [&](int) {
    if (name == "quiet_cancel") {
      // Cancel during the pre-retry check after two clamped samples.
      if (!display.applied.empty() && ++samples == 3) state.stop_restore_polling();
      return;
    }
    // The existing-layout path also samples presence and the pre-apply signature.
    if (display.live != golden || ++samples != (name == "quiet_existing" ? 5 : 3)) return;
    if (name == "quiet_stable") return;
    if (name == "quiet_rotation") {
      display.live_rotations["C"] = 0;
    } else {
      unplug();
      display.live = snapshot({"A"});
    }
  };
  const bool success = state.run_attempt(true);
  if (name == "quiet_stable") {
    assert(success && display.live == golden && !fs::exists(state.session_previous_path));
  } else {
    assert(!success && !state.pending_restore_exit && contents(state.session_previous_path) == "session");
    if (name == "quiet_cancel") assert(display.applied.size() == 1);
    else {
      assert(state.restore_requested && display.live == session);
      assert(std::count(display.applied.begin(), display.applied.end(), golden) ==
             (name == "quiet_existing" ? 0 : name == "quiet_drop" ? 1 : 2));
    }
  }
}

void partial_golden(const fs::path &root, const std::string &name) {
  Fixture f(root, name);
  auto &state = f.state;
  auto &display = state.controller;
  const auto golden = snapshot({"A", "C"});
  const auto primary = snapshot({"A"});
  const auto session = snapshot({"B"});
  display.live = snapshot({"V"});
  display.devices = {{"V", "DISPLAY_V", "Sunshine Virtual Display", {}, 1},
                     {"A", "", "Physical", {}, {}}, {"B", "", "Physical", {}, {}}};
  const bool disconnected = name.starts_with("partial_disconnected");
  const auto &tier = name.ends_with("_current") ? state.session_current_path : state.session_previous_path;
  if (disconnected) {
    display.devices.pop_back();
    f.save(tier, session, "session");
    if (name.ends_with("_both")) f.save(state.session_current_path, snapshot({"D"}), "other");
  }
  if (name == "partial_no_active") {
    display.devices.erase(display.devices.begin());
    display.live = {};
  }
  if (name == "partial_unknown") display.enumeration_known = false;
  if (name == "partial_unreadable") std::ofstream(state.session_current_path) << "unreadable";
  const bool backup = name == "partial_backup" || name == "partial_mixed";
  if (backup) f.save(state.session_previous_path, session, "session");
  if (name == "partial_mixed") f.save(state.session_current_path, snapshot({"D"}), "other");
  if (name == "partial_excluded") display.exclusions = {" c "};
  if (name == "partial_physical") display.devices[2].m_info = 1;
  if (name == "partial_invalid") display.validation_succeeds = false;
  f.save(state.golden_path, name == "partial_no_primary" ? snapshot({"C", "A"}) : golden, "golden");
  state.always_restore_from_golden = !name.ends_with("_session_first");
  state.recovery_status.begin(7, 7, 1);
  if (name.ends_with("_boot") || name == "partial_boot_invalid" || name.starts_with("partial_retry")) {
    configure_boot(state);
    state.restore_origin_epoch = state.connected_epoch = 0;
    state.recovery_status.supersede();
    state.restore_active_until_ms = 120000;
    display.on_apply = [&] {
      display.devices[0].m_display_name.clear();
      display.devices[0].m_info.reset();
      display.devices[1].m_info = 1;
      if (name.starts_with("partial_retry") && display.applied.size() == 1) display.live.m_modes["A"] = 50;
    };
    if (name == "partial_boot_invalid") {
      state.on_wait = [&] {
        if (!display.validation_succeeds) return;
        display.devices.push_back({"C", "", "Physical", {}, {}});
        display.validation_succeeds = false;
      };
    }
    if (name.starts_with("partial_retry_")) {
      display.on_validate = [&](const auto &) {
        if (display.applied.empty()) return;
        if (name == "partial_retry_user") {
          display.live = session;
          display.devices[2].m_info = 1;
        }
        if (name == "partial_retry_mode") display.live.m_modes["A"] = 75;
        if (name == "partial_retry_rotation") display.live_rotations["A"] = 90;
        if (name == "partial_retry_cancel") ++state.restore_cancel_generation;
        if (name == "partial_retry_target") display.files.at("golden").snapshot.m_modes["A"] = 120;
        if (name == "partial_retry_unknown") display.enumeration_known = false;
      };
      assert(!state.run_attempt(false));
      assert(display.applied == std::vector<Snapshot> {primary});
      if (name == "partial_retry_user") assert(display.live == session);
      if (name == "partial_retry_mode") assert(display.live.m_modes.at("A") == 75);
      if (name == "partial_retry_rotation") assert(display.live_rotations.at("A") == 90);
      assert(!state.pending_restore_exit && !state.golden_retry.fallback && state.shell_refresh.requests == 0);
      return;
    }
    ServiceState::restore_poll_proc({}, &state);
    state.poll_restore_exit();
    assert(!state.running && state.unresolved == 1 && state.steady_now_ms() >= 120000);
    assert(display.applied == std::vector<Snapshot>(name == "partial_retry" ? 2 : 1, primary));
    assert(display.live == primary && contents(state.golden_path) == "golden");
    assert(state.shell_refresh.requests == 1);
    if (disconnected) assert(contents(state.session_previous_path) == "session");
    return;
  }
  const bool complete = state.run_attempt(false);
  if (name == "partial_physical" || name == "partial_no_primary" || name == "partial_invalid" ||
      name == "partial_unknown" || name == "partial_unreadable") {
    assert(!complete && display.applied.empty());
    return;
  }
  assert(display.applied == std::vector<Snapshot> {backup ? session : primary});
  assert(complete == (name == "partial_excluded"));
  if (complete) return;
  assert(!state.pending_restore_exit && state.restore_requested && contents(state.golden_path) == "golden");
  if (backup) assert(contents(state.session_previous_path) == "session");
  if (disconnected) assert(contents(tier) == "session");
  if (name == "partial_mixed" || name.ends_with("_both")) assert(contents(state.session_current_path) == "other");
  display.devices.push_back({"C", "", "Physical", {}, {}});
  assert(state.run_attempt(true) && display.live == golden && display.applied.size() == 2);
}

void refresh_order(const fs::path &root, const std::string &name) {
  Fixture f(root, name);
  auto &state = f.state;
  auto &display = state.controller;
  const bool partial = name == "refresh_partial";
  const bool unchanged = name == "refresh_unchanged";
  const bool failed = name == "refresh_failure";
  const bool terminal = name == "refresh_terminal";
  const bool boot = name == "refresh_boot";
  const std::string target = partial ? "A" : "B";
  display.devices = {{"V", "DISPLAY_V", "Sunshine Virtual Display", {}, 1}, {target, "", "Physical", {}, {}}};
  display.live = snapshot({"V"});
  if (!partial) f.save(state.session_current_path, snapshot({"B"}), "session");
  if (!terminal) f.save(state.golden_path, snapshot({"A", "C"}), "golden");
  const auto activate = [&] {
    display.devices[0].m_info.reset();
    display.devices[0].m_display_name.clear();
    display.devices[1].m_info = 1;
  };
  if (unchanged) {
    activate();
    display.live = snapshot({"B"});
    display.live_rotations = {{"B", 90}};
  }
  display.apply_succeeds = !failed;
  display.on_apply = activate;
  state.always_restore_from_golden = true;
  state.restore_active_until_ms = 120000;
  if (boot) {
    configure_boot(state);
    state.restore_origin_epoch = state.connected_epoch = 0;
  } else {
    state.recovery_status.begin(7, 7, 1);
  }

  // Hold an older APPLY broadcast after it samples the desktop. Only the
  // production restore paths can enqueue a subsequent notification.
  std::latch sampled {1}, release {1};
  std::vector<std::string> notifications;
  refresh_shell_after_display_change = [&] {
    notifications.push_back(display.live.m_primary_device);
    if (notifications.size() == 1) {
      sampled.count_down();
      release.wait();
    }
  };
  {
    ShellRefreshWorker worker;
    state.shell_refresh.worker = &worker;
    worker.request();
    sampled.wait();
    ServiceState::restore_poll_proc({}, &state);
    state.poll_restore_exit();
    assert(state.running);
    release.count_down();
  }
  refresh_shell_after_display_change = {};
  state.shell_refresh.worker = nullptr;
  state.poll_restore_exit();
  assert(state.running == (!boot && !terminal));
  assert(state.shell_refresh.requests == (failed || unchanged ? 0 : 1));
  std::vector<std::string> expected {unchanged ? "B" : "V"};
  if (!failed && !unchanged) expected.push_back(target);
  assert(notifications == expected);
  if (!boot) {
    using display_helper::recovery_status::status;
    assert(state.recovery_status.value() == (terminal ? status::restored : status::failed));
  }
}

void export_during_restore(const fs::path &root, const std::string &name) {
  Fixture f(root, name);
  auto &state = f.state;
  auto &display = state.controller;
  const auto golden = snapshot({"A", "C"});
  display.live = snapshot({"A"});
  f.save(state.session_previous_path, snapshot({"B"}), "backup");
  f.save(state.golden_path, golden, "golden");
  display.files.at("golden").layout_rotations.clear();
  state.always_restore_from_golden = name != "export_session_first";
  state.recovery_status.begin(7, 7, 1);
  int validations = 0;
  bool validated_new = false;
  display.on_validate = [&](const auto &topology) {
    if (topology == snapshot({"A"}).m_topology) validated_new = true;
    if (++validations != 1) return;
    if (name == "export_exclusion") display.exclusions = {"C"};
    else if (name != "export_unchanged" && name != "export_late") display.files.at("golden").snapshot = display.live;
  };
  if (name == "export_late") {
    display.on_apply = [&] { display.files.at("golden").snapshot = snapshot({"A"}); };
    assert(!state.run_attempt(false) && !state.pending_restore_exit);
    assert(contents(state.session_previous_path) == "backup");
    return;
  }
  assert(state.run_attempt(false));
  if (name == "export_unchanged") {
    assert(display.applied == std::vector<Snapshot> {golden});
  } else {
    assert(display.applied.empty() && display.live == snapshot({"A"}) && validated_new);
  }
}

void missing_golden_poll(const fs::path &root, const std::string &name) {
  using display_helper::recovery_status::status;
  Fixture f(root, name);
  auto &state = f.state;
  auto &display = state.controller;
  const auto session = snapshot({"B"});
  const auto golden = snapshot({"A", "C"});
  const auto devices = display.devices;
  std::erase_if(display.devices, [](const auto &d) { return d.m_device_id != "B"; });
  f.save(state.session_current_path, session, "session");
  if (name != "poll_no_file") f.save(state.golden_path, golden, "golden");
  state.always_restore_from_golden = true;
  const bool boot = name.starts_with("poll_boot");
  const bool autonomous = name == "poll_autonomous" || name == "poll_newer_live";
  const bool manual = name.starts_with("poll_manual");
  if (boot) {
    configure_boot(state);
    state.restore_origin_epoch = state.connected_epoch = 0;
  } else if (autonomous) {
    state.restore_exit_origin_epoch = 1;
    state.command_worker_stop = true;
  } else {
    state.recovery_status.begin(7, 7, 1);
  }
  state.restore_active_until_ms = std::chrono::milliseconds(ServiceState::kRestoreWindowPrimary).count();
  int waits = 0, probes = 0;
  state.on_wait = [&] {
    ++waits;
    if (manual && waits > 1) assert(display.live.m_modes.at("B") == 75);
    if (waits == 2 && name == "poll_manual_invalid_then_valid") display.validation_succeeds = true;
    if (name == "poll_manual_complete" && waits == 2) {
      display.devices = devices;
    }
    if (name == "poll_extended" && waits == 3) display.devices = devices;
    if (waits != 1) return;
    assert(display.live == session && contents(state.session_previous_path) == "session");
    if (name == "poll_lost") display.live = snapshot({"DUMMY"});
    if (manual) display.live.m_modes["B"] = 75;
    if (name.starts_with("poll_manual_")) display.devices.push_back({"A", "", "Physical", {}, {}});
    if (name.starts_with("poll_manual_invalid")) {
      display.devices.push_back({"C", "", "Physical", {}, {}});
      display.validation_succeeds = false;
    }
    if (name == "poll_newer_live") {
      state.connected_epoch = 2;
      state.command_worker_stop = false;
    }
    if (name == "poll_boot_return") display.devices = devices;
    if (name == "poll_reconnect") {
      display.live.m_modes["B"] = 75;
      state.restore_origin_epoch = state.connected_epoch = 2;
      state.recovery_status.begin(8, 7, 2);
    }
    if (name == "poll_extended") {
      // The second attempt crosses the original deadline as a new window opens.
      state.restore_active_until_ms = state.steady_now_ms() + 100;
      display.on_restore_enumeration = [&] {
        if (waits == 1) state.restore_active_until_ms = state.steady_now_ms() + 30000;
      };
    }
    if (name == "poll_return") display.devices = devices;
    if (name == "poll_second_probe") {
      display.on_snapshot_load = [&](const fs::path &path) {
        if (path == state.golden_path && ++probes == 2) display.devices = devices;
      };
    }
  };
  ServiceState::restore_poll_proc({}, &state);
  assert(!state.restore_requested && !state.restore_poll_active);
  state.poll_restore_exit();
  if (boot || autonomous) {
    assert(state.running == (name == "poll_newer_live"));
    assert(state.recovery_status.value() == status::unknown);
    if (name == "poll_boot_return") {
      assert(display.live == golden && !fs::exists(state.session_previous_path));
    } else {
      assert(state.steady_now_ms() >= 120000 && state.unresolved == 1);
      assert(display.live == session && contents(state.session_previous_path) == "session");
    }
    return;
  }
  if (name == "poll_manual_complete" || name == "poll_manual_invalid_then_valid") {
    assert(state.recovery_status.value() == status::restored && display.live == golden);
    assert((display.applied == std::vector<Snapshot> {session, golden}));
    return;
  }
  if (name == "poll_no_file" || name == "poll_return" || name == "poll_second_probe" || name == "poll_extended") {
    assert(state.recovery_status.value() == status::restored);
    assert(display.live == (name == "poll_no_file" ? session : golden));
    assert(waits == (name == "poll_no_file" ? 0 : name == "poll_extended" ? 3 : 1));
    return;
  }
  assert(state.running && state.recovery_status.value() == status::failed && state.event_pump_running);
  const bool reconnected = name == "poll_reconnect";
  const auto epoch = reconnected ? 2 : 1;
  assert(state.recovery_status.query(reconnected ? 8 : 7, 7, epoch, 7, epoch,
                                     state.restore_poll_active, false, true) == status::failed);
  assert(state.recovery_status.parked());
  assert(state.steady_now_ms() >= 120000 && !state.pending_restore_exit);
  assert(contents(state.session_previous_path) == "session");
  assert(display.live.m_modes.at("B") == (manual ? 75 : 60));
  assert(display.applied.size() == (name == "poll_lost" || reconnected ? 2u : 1u));
}

void retry_after_fallback(const fs::path &root, const std::string &name) {
  Fixture f(root, name);
  FixtureClock::value += 100s;
  auto &state = f.state;
  auto &display = state.controller;
  const auto session = snapshot({"B"});
  const auto golden = snapshot({"G"});
  const bool previous_only = name == "retry_session_previous";
  f.save(previous_only ? state.session_previous_path : state.session_current_path, session, "session");
  f.save(state.golden_path, golden, "golden");
  state.always_restore_from_golden = true;
  state.recovery_status.begin(7, 7, 1);

  // G is missing on the first probe but returns while B is restored, so
  // the golden snapshot is loadable when the helper checks it again.
  const auto return_monitor = [&] {
    display.devices.push_back({"G", "DISPLAY_G", "Physical", {}, 1});
  };
  display.on_apply = return_monitor;
  assert(!state.run_attempt(false));
  assert(state.restore_requested && !state.pending_restore_exit && display.live == session);
  assert(!fs::exists(state.session_current_path) && contents(state.session_previous_path) == "session");
  display.on_apply = {};
  display.applied.clear();

  if (name == "retry_clamped" || name == "retry_clamped_manual") {
    if (name == "retry_clamped_manual") display.live.m_modes["B"] = 75;
    display.on_apply = [&] {
      if (display.live == golden) display.live.m_modes["G"] = 50;
    };
    assert(!state.run_attempt(true));
    assert((display.applied == std::vector<Snapshot> {golden, golden, session}));
    assert(display.live == session);
    display.applied.clear();
    const auto fallback_time = FixtureClock::now();
    auto expected = session;
    if (name == "retry_clamped_manual") {
      expected.m_modes["B"] = 75;
      display.live = expected;
    }
    for (int poll = 0; poll < 2; ++poll) {
      FixtureClock::value += 5s;
      assert(!state.run_attempt(true));
      assert(display.applied.empty() && display.live == expected);
      assert(state.restore_requested && !state.pending_restore_exit);
      assert(contents(state.session_previous_path) == "session");
    }
    // Confirming B again must not slide the deadline forward.
    FixtureClock::value = fallback_time + 60s;
    display.on_apply = {};
    assert(state.run_attempt(true));
    assert(display.applied == std::vector<Snapshot> {golden});
    assert(display.live == golden && !fs::exists(state.session_previous_path));
    return;
  }

  int probes = 0;
  const bool during_poll = name == "retry_return_during_poll";
  const bool expired = name == "retry_session_expired";
  if (during_poll) {
    display.devices.pop_back();
    display.on_snapshot_load = [&](const fs::path &path) {
      if (path == state.golden_path && ++probes == 2) return_monitor();
    };
  } else {
    // Reissue REVERT during backoff, leaving prefer_golden_if_current_missing enabled.
    FixtureClock::value += expired ? 60s : 5s;
    state.always_restore_from_golden = false;
    if (name == "retry_session_reconnected") state.restore_origin_epoch = 2;
    state.recovery_status.begin(8, 7, state.restore_origin_epoch);
  }
  assert(state.run_attempt(true));
  assert(state.pending_restore_exit && state.pending_restore_exit->epoch == state.restore_origin_epoch);
  if (during_poll || expired) {
    assert(display.live == golden && !fs::exists(state.session_previous_path));
  } else {
    assert(display.applied.empty() && display.live == session);
    assert(contents(state.session_previous_path) == "session");
  }
}
#endif

int main(int argc, char **argv) {
  assert(argc == 3);
  const fs::path root(argv[1]);
  const std::string name(argv[2]);
  if (name == "boot_current") preserves_boot_history(root, false);
  else if (name == "boot_previous") preserves_boot_history(root, true);
  else if (name == "drift") drift_or_cancel(root, false);
  else if (name == "cancel") drift_or_cancel(root, true);
  else if (name == "invalid_saved") invalid_saved_topology(root);
  else if (name.starts_with("late_") || name.ends_with("_during_revalidation")) late_preservation_transition(root, name);
#ifdef TEST_RESTORE_OPTION_CHANGES
  else if (name.starts_with("options_")) restore_option_change(root, name);
  else if (name.starts_with("fallback_")) interim_session_fallback(root, name);
  else if (name.starts_with("rejected_")) golden_after_rejection(root, name);
  else if (name.starts_with("export_")) export_during_restore(root, name);
  else if (name.starts_with("partial_") && name != "partial_baseline") partial_golden(root, name);
  else if (name.starts_with("poll_")) missing_golden_poll(root, name);
  else if (name.starts_with("refresh_")) refresh_order(root, name);
  else if (name.starts_with("quiet_") || name.starts_with("validation_") || name.starts_with("final_")) golden_verification(root, name);
  else if (name.starts_with("retry_")) retry_after_fallback(root, name);
#endif
  else exact_restore_control(root, name);
  std::cout << name << ": pass\n";
}
'''

cases = ["boot_current", "boot_previous", "drift", "cancel", "invalid_saved", "ordinary", "exclusive",
         "golden", "golden_missing", "excluded", "primary_in_baseline", "dummy",
         "partial_baseline", "virtual", "virtual_primary", "unknown_enumeration",
         "missing_primary_mode", "inactive_primary", "invalid_live", "late_virtual",
         "late_virtual_previous", "late_physical", "late_cancel", "late_stop", "late_golden",
         "late_exclusion", "virtual_during_revalidation", "cancel_during_revalidation"]
if has_restore_completion:
    cases += [f"options_to_{target}_{timing}_{attempt}" for target in ("session", "golden")
              for timing in ("enumeration", "apply") for attempt in ("initial", "retry")]
    cases += [f"options_equivalent_{attempt}" for attempt in ("initial", "retry")]
    cases += [f"fallback_{command}_{attempt}" for command in ("apply", "disarm") for attempt in ("initial", "retry")]
    cases += ["fallback_cancel", "fallback_superseded", "fallback_unconfirmed", "fallback_golden_returns"]
    cases += ["rejected_partial", "rejected_all_missing", "rejected_excluded",
              "rejected_changed_mode", "rejected_changed_rotation", "rejected_changed_origin", "rejected_converged"]
    cases += ["retry_session_current", "retry_session_reconnected", "retry_session_previous",
              "retry_session_expired", "retry_clamped", "retry_return_during_poll"]
    cases += ["validation_return", "validation_missing", "validation_excluded",
              "quiet_existing", "quiet_drop", "quiet_retry", "quiet_stable", "quiet_cancel", "quiet_rotation",
              "poll_timeout", "poll_manual", "poll_lost", "poll_return", "poll_second_probe", "poll_no_file",
              "poll_extended", "poll_reconnect", "poll_manual_partial", "poll_manual_complete",
              "poll_boot_timeout", "poll_autonomous", "poll_boot_return", "poll_newer_live"]
    cases += ["partial_only", "partial_session_first", "partial_backup", "partial_excluded",
              "partial_no_primary", "partial_physical", "partial_boot", "partial_invalid", "export_changed", "export_session_first",
              "export_exclusion", "export_unchanged", "export_late"]
    cases += ["partial_disconnected_current", "partial_disconnected_previous", "partial_disconnected_session_first",
              "partial_disconnected_boot", "partial_disconnected_both", "partial_mixed", "partial_no_active",
              "partial_unknown", "partial_unreadable", "partial_retry_target", "partial_retry_unknown",
              "final_inactive", "final_rotation", "final_mode", "final_stable",
              "poll_manual_invalid", "poll_manual_invalid_then_valid", "partial_boot_invalid", "retry_clamped_manual",
              "partial_retry", "partial_retry_user", "partial_retry_mode", "partial_retry_rotation", "partial_retry_cancel",
              "refresh_session", "refresh_partial", "refresh_boot", "refresh_failure", "refresh_terminal", "refresh_unchanged"]
if args.cases:
    selected = args.cases.split(",")
    if any(name not in cases for name in selected):
        parser.error("Unknown case")
    cases = selected
if args.emit_only:
    args.emit_only.write_text(program)
    args.emit_only.with_suffix(".json").write_text(json.dumps(manifest, indent=2) + "\n")
    print(f"Prepared {len(cases)} cases; no compiler or test process invoked")
else:
    with tempfile.TemporaryDirectory(prefix="legacy-boot-primary-") as temporary:
        directory = Path(temporary)
        source = directory / "fixture.cpp"
        source.write_text(program)
        binary = directory / "fixture"
        subprocess.run([args.compiler, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-pthread",
                        "-I", str(args.repo), str(source), "-o", str(binary)], check=True)
        results = []
        for case in cases:
            result = subprocess.run([str(binary), str(directory), case], capture_output=True, text=True)
            results.append({"case": case, "exit": result.returncode,
                            "stdout": result.stdout, "stderr": result.stderr})
        print(json.dumps({"cases": len(results), "failures": sum(r["exit"] != 0 for r in results),
                          "results": results}, indent=2))
        raise SystemExit(any(result["exit"] != 0 for result in results))
