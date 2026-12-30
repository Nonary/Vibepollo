"""Compile actual snapshot adapters against a recording display controller.

The Windows API boundary is modeled; no display or driver is accessed. Use
--prepare-only PATH to inspect the generated translation unit without compiling.
"""
import argparse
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
    brace = source.index("{", start)
    end, depth = brace + 1, 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


def program(root):
    v2 = (root / "src/platform/windows/display_helper_v2/win_display_settings.cpp").read_text()
    legacy = (root / "tools/display_settings_helper.cpp").read_text()
    access_wait = function(v2, "bool WinDisplaySettings::wait_for_display_api_access(")
    access_wait = access_wait.replace("std::this_thread::sleep_until", "display_device_->sleep_until")
    saver_check = function(v2, "bool nonsecure_screensaver_running(")
    adapters = access_wait + "\n" + "\n".join(function(v2, signature) for signature in [
        "ApplyStatus WinDisplaySettings::map_apply_result(",
        "void WinDisplaySettings::prepare_apply_desktop(",
        "ApplyStatus WinDisplaySettings::apply(const SingleDisplayConfiguration &config",
        "ApplyStatus WinDisplaySettings::apply_topology(const ActiveTopology &topology,",
        "bool WinDisplaySettings::apply_snapshot_settings(const Snapshot &snapshot,",
        "bool WinDisplaySettings::apply_snapshot_hdr_states(const Snapshot &snapshot)",
        "bool WinDisplaySettings::apply_snapshot_with_layouts(const Snapshot &snapshot, const codec::layout_rotation_map_t *layout_rotations)",
    ])
    adapters = adapters.replace("std::chrono::steady_clock::now()", "display_device_->now")
    legacy_adapter = function(legacy, "bool apply_snapshot(const display_device::DisplaySettingsSnapshot &snap, const layout_rotation_map_t *layout_rotations = nullptr)")
    return r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "src/platform/windows/display_helper_borrow_gate.h"
#include "src/platform/windows/display_snapshot_restore.h"
using namespace std::chrono_literals;
namespace display_helper::borrow {
  inline std::atomic<bool> &helper_process() { static std::atomic<bool> value {false}; return value; }
  class native_mutation_scope_t {
  public:
    static native_mutation_scope_t enter(bool wait) {
      native_mutation_scope_t result;
      result.scope_ = wait ? process_gate().wait_enter() : process_gate().try_enter();
      return result;
    }
    explicit operator bool() const { return static_cast<bool>(scope_); }
  private:
    gate_t::scope_t scope_;
  };
}
namespace display_device {
  enum class DisplayRecoveryBehavior { Skip };
  struct DisplayRecoveryBehaviorGuard { explicit DisplayRecoveryBehaviorGuard(DisplayRecoveryBehavior) {} };
  struct DisplaySettingsSnapshot {
    std::vector<std::vector<std::string>> m_topology {{"A"}, {"B"}};
    std::map<std::string, int> m_modes {{"A", 120}, {"B", 60}};
    std::map<std::string, std::optional<bool>> m_hdr_states {{"A", false}, {"B", true}};
    std::string m_primary_device = "A";
    std::map<std::string, int> m_origins {{"A", 0}, {"B", 1920}};
  };
}
struct SingleDisplayConfiguration { std::string m_device_id; };
using Snapshot = display_device::DisplaySettingsSnapshot;
using HdrMap = decltype(Snapshot::m_hdr_states);
using Topology = decltype(Snapshot::m_topology);
using ActiveTopology = Topology;
using layout_rotation_map_t = std::map<std::string, int>;
namespace codec { using layout_rotation_map_t = ::layout_rotation_map_t; }
struct Log { template<class T> Log &operator<<(const T &) { return *this; } };
#define BOOST_LOG(level) Log{}
template<class T> std::string format_map_keys(const T &) { return {}; }
std::string format_topology(const Topology &) { return {}; }
enum class ApplyStatus { Ok, VerificationFailed, HelperUnavailable, Fatal, Retryable, HdrStateFailed };
using BOOL = int;
constexpr BOOL FALSE = 0, TRUE = 1;
constexpr int SPI_GETSCREENSAVERRUNNING = 1, SPI_GETSCREENSAVESECURE = 2;
bool running = false;
std::optional<bool> secure;
int dismissals = 0;
bool SystemParametersInfoW(int query, int, BOOL *value, int) {
  if (query == SPI_GETSCREENSAVESECURE && !secure) return false;
  *value = query == SPI_GETSCREENSAVERRUNNING ? running : *secure;
  return true;
}
''' + saver_check + r'''
void dismiss_screensaver() { ++dismissals; running = false; }
struct Device {
  std::vector<std::string> calls;
  std::string failed, thrown;
  HdrMap hdr;
  Topology topology;
  bool ignore_hdr = false;
  std::chrono::steady_clock::time_point now {};
  std::chrono::milliseconds detach_delay {}, settings_delay {};
  std::function<bool()> api_access = [] { return true; };
  bool isApiAccessAvailable() { return api_access(); }
  void sleep_until(std::chrono::steady_clock::time_point until) { now = std::max(now, until); }
  bool call(const std::string &stage) {
    calls.push_back(stage);
    if (stage == "detach") now += detach_delay;
    if (stage == "settings") now += settings_delay;
    if (thrown == stage) throw std::runtime_error(stage);
    return failed != stage;
  }
  bool setTopology(const Topology &value) {
    if (!call("topology")) return false;
    topology = value;
    return true;
  }
  Topology getCurrentTopology() { return topology; }
  bool isTopologyTheSame(const Topology &a, const Topology &b) { return a == b; }
  bool setDisplayModesExactTemporary(const auto &) { return call("modes"); }
  bool setAsPrimary(const std::string &) { hdr.clear(); return call("primary"); }
  bool setDisplayOrigin(const std::string &id, int) { hdr.clear(); return call("origin:" + id); }
  bool setHdrStates(const HdrMap &states) {
    if (!call("hdr")) return false;
    if (!ignore_hdr) for (const auto &[id, state] : states) hdr[id] = state;
    return true;
  }
  HdrMap getCurrentHdrStates(const std::set<std::string> &) {
    return call("hdr-readback") ? hdr : HdrMap {};
  }
  bool rotate() { hdr.clear(); return call("rotation"); }
};
namespace boost {
  bool iequals(const std::string &a, const std::string &b) { return a == b; }
}
namespace display_device {
  enum class QueryType { Active };
  struct SettingsManagerInterface {
    enum class ApplyResult {
      Ok, ApiTemporarilyUnavailable, DevicePrepFailed, PrimaryDevicePrepFailed,
      DisplayModePrepFailed, HdrStatePrepFailed, PersistenceSaveFailed
    };
  };
  namespace win_utils {
    std::optional<std::size_t> getSourceIndex(const auto &, const auto &) { return std::nullopt; }
  }
}
struct WinApi {
  struct Path {
    struct { int refreshRate; } targetInfo;
  };
  struct Mode { int sourceMode; };
  struct DisplayConfig {
    std::vector<Path> m_paths;
    std::vector<Mode> m_modes;
  };

  std::optional<DisplayConfig> queryDisplayConfig(display_device::QueryType) { return std::nullopt; }
  std::string getDeviceId(const Path &) { return {}; }
};
namespace display_helper::clone_group {
  void detach_before_apply(Device &device, WinApi &, const std::string &) { device.call("detach"); }
}
using ApplyResult = display_device::SettingsManagerInterface::ApplyResult;
struct SettingsManager {
  std::shared_ptr<Device> device;
  std::vector<ApplyResult> results {};

  ApplyResult applySettings(const SingleDisplayConfiguration &) {
    if (!device->call("settings")) return ApplyResult::DevicePrepFailed;
    if (results.empty()) return ApplyResult::Ok;
    const auto result = results.front();
    results.erase(results.begin());
    return result;
  }
};
struct WinDisplaySettings {
  std::shared_ptr<Device> display_device_ = std::make_shared<Device>();
  bool initialized = true;
  std::shared_ptr<WinApi> win_api_ = std::make_shared<WinApi>();
  std::unique_ptr<SettingsManager> settings_manager_ = std::make_unique<SettingsManager>(SettingsManager {display_device_});
  std::mutex settings_mutex_ {};
  std::map<std::string, int> verified_sources_ {}, verified_refreshes_ {};
  std::map<std::string, bool> verified_hdr_states_ {};
  bool ensure_initialized() { return initialized; }
  ApplyStatus map_apply_result(ApplyResult) const;
  static constexpr auto kDisplayApiAccessWait = 3000ms;
  void prepare_apply_desktop(const std::function<bool()> &);
  bool wait_for_display_api_access(const std::function<bool()> &cancelled) const {
    return wait_for_display_api_access(cancelled, display_device_->now + kDisplayApiAccessWait);
  }
  bool wait_for_display_api_access(const std::function<bool()> &, std::chrono::steady_clock::time_point) const;
  ApplyStatus apply(const SingleDisplayConfiguration &, const std::function<bool()> &);
  ApplyStatus apply_topology(const ActiveTopology &, const std::function<bool()> & = {});
  bool apply_layout_rotations(const layout_rotation_map_t &) { return display_device_->rotate(); }
  bool apply_snapshot_settings(const Snapshot &, const std::function<bool()> & = {});
  bool apply_snapshot_hdr_states(const Snapshot &);
  bool apply_snapshot_with_layouts(const Snapshot &, const layout_rotation_map_t *);
};
ADAPTERS
struct Legacy {
  std::shared_ptr<Device> m_dd = std::make_shared<Device>();
  bool initialized = true;
  bool ensure_initialized() { return initialized; }
  bool apply_layout_rotations(const layout_rotation_map_t &) { return m_dd->rotate(); }
LEGACY
};
int main() {
  int cases = 0;
  for (auto protection : {std::optional<bool>{false}, std::optional<bool>{true}, std::optional<bool>{}}) {
    WinDisplaySettings adapter;
    auto &device = *adapter.display_device_;
    running = true;
    secure = protection;
    dismissals = 0;
    device.api_access = [] { return !running; };
    adapter.prepare_apply_desktop({});
    assert(device.now.time_since_epoch() == (protection == false ? 100ms : 0ms));
    adapter.wait_for_display_api_access({});
    assert(dismissals == (protection == false ? 1 : 0));
    assert(device.now.time_since_epoch() == (protection == false ? 100ms : 3000ms));
    running = false;
    ++cases;
  }
  const layout_rotation_map_t rotations {{"A", 90}};
  for (const bool legacy : {false, true}) {
    auto apply = [&](Device &device, const Snapshot &snapshot, bool rotate = true, bool initialized = true) {
      auto shared = std::shared_ptr<Device>(&device, [](Device *) {});
      if (legacy) {
        Legacy adapter {shared, initialized};
        return adapter.apply_snapshot(snapshot, rotate ? &rotations : nullptr);
      }
      WinDisplaySettings adapter {shared, initialized};
      return adapter.apply_snapshot_with_layouts(snapshot, rotate ? &rotations : nullptr);
    };
    for (const bool rotate : {false, true}) {
      Device device;
      Snapshot snapshot;
      assert(apply(device, snapshot, rotate));
      auto expected = std::vector<std::string> {"topology", "modes", "primary", "origin:A", "origin:B"};
      if (rotate) expected.push_back("rotation");
      expected.insert(expected.end(), {"hdr", "hdr-readback"});
      assert(device.calls == expected);
      assert(device.hdr == snapshot.m_hdr_states);
      ++cases;
    }
    for (const auto &failure : {"topology", "modes", "primary", "origin:A", "origin:B", "rotation", "hdr", "hdr-readback"}) {
      Device device;
      device.failed = failure;
      assert(!apply(device, Snapshot {}));
      assert(device.calls.back() == failure);
      ++cases;
    }
    for (const auto &thrown : {"topology", "modes", "primary", "origin:A", "rotation", "hdr", "hdr-readback"}) {
      Device device;
      device.thrown = thrown;
      assert(!apply(device, Snapshot {}));
      assert(device.calls.back() == thrown);
      ++cases;
    }
    Device ineffective;
    ineffective.ignore_hdr = true;
    assert(!apply(ineffective, Snapshot {}));
    ++cases;
    Device uninitialized;
    assert(!apply(uninitialized, Snapshot {}, true, false));
    assert(uninitialized.calls.empty());
    ++cases;
    Snapshot unknown;
    unknown.m_hdr_states = {{"A", std::nullopt}};
    Device no_color;
    assert(apply(no_color, unknown));
    assert(no_color.calls.back() == "rotation");
    ++cases;
  }
  for (const bool cancel_on_access : {false, true}) {
    for (const bool topology : {true, false}) {
      WinDisplaySettings adapter;
      auto &device = *adapter.display_device_;
      const Snapshot snapshot;
      bool cancelled = false;
      int access_probes = 0;
      device.api_access = [&] {
        if (++access_probes == 1) return false;
        cancelled = cancel_on_access;
        return true;
      };
      const auto is_cancelled = [&] { return cancelled; };
      if (topology) {
        const auto status = adapter.apply_topology(snapshot.m_topology, is_cancelled);
        assert(status == (cancel_on_access ? ApplyStatus::Fatal : ApplyStatus::Ok));
      } else {
        assert(adapter.apply_snapshot_settings(snapshot, is_cancelled) == !cancel_on_access);
      }
      assert(access_probes == 2);
      assert(device.calls.empty() == cancel_on_access);
      ++cases;
    }
  }
  {
    WinDisplaySettings adapter;
    auto &device = *adapter.display_device_;
    device.api_access = [] { return false; };
    device.failed = "topology";
    assert(adapter.apply_topology(Snapshot {}.m_topology) == ApplyStatus::VerificationFailed);
    assert(device.now == std::chrono::steady_clock::time_point {} + 3000ms);
    assert(device.calls == std::vector<std::string> {"topology"});
    ++cases;
  }
  for (const bool cancel_on_access : {false, true}) {
    WinDisplaySettings adapter;
    auto &device = *adapter.display_device_;
    bool cancelled = false;
    int access_probes = 0;
    device.api_access = [&] {
      if (++access_probes == 1) return false;
      cancelled = cancel_on_access;
      return true;
    };
    const auto status = adapter.apply(SingleDisplayConfiguration {}, [&] { return cancelled; });
    const auto expected_calls = cancel_on_access ? std::vector<std::string> {} : std::vector<std::string> {"detach", "settings"};
    assert(status == (cancel_on_access ? ApplyStatus::Fatal : ApplyStatus::Ok));
    assert(device.calls == expected_calls);
    assert(access_probes == 2);
    ++cases;
  }
  {
    WinDisplaySettings adapter;
    auto &device = *adapter.display_device_;
    device.api_access = [] { return false; };
    const auto deadline = device.now + 100ms;
    assert(adapter.apply(SingleDisplayConfiguration {}, [&] { return device.now >= deadline; }) == ApplyStatus::Fatal);
    assert(device.now == deadline);
    assert(device.calls.empty());
    ++cases;
  }
  for (const bool cancel : {false, true}) {
    WinDisplaySettings adapter;
    auto &device = *adapter.display_device_;
    // The desktop changes hands after the successful initial access check.
    int probes = 0;
    device.api_access = [&] { return ++probes != 2; };
    adapter.settings_manager_->results = {ApplyResult::ApiTemporarilyUnavailable};
    const auto deadline = device.now + 100ms;
    const auto status = adapter.apply({}, [&] { return cancel && device.now >= deadline; });
    assert(status == (cancel ? ApplyStatus::Fatal : ApplyStatus::Ok));
    assert(device.now == deadline);
    assert(device.calls == (cancel ? std::vector<std::string>{"detach", "settings"} :
                                    std::vector<std::string>{"detach", "settings", "settings"}));
    ++cases;
  }
  for (const auto failure : {ApplyResult::ApiTemporarilyUnavailable, ApplyResult::PersistenceSaveFailed}) {
    WinDisplaySettings adapter;
    adapter.settings_manager_->results = {failure, failure};
    assert(adapter.apply({}, {}) == ApplyStatus::Retryable);
    const auto &calls = adapter.display_device_->calls;
    assert(std::count(calls.begin(), calls.end(), "settings") ==
           (failure == ApplyResult::ApiTemporarilyUnavailable ? 2 : 1));
    ++cases;
  }
  for (const bool initially_accessible : {false, true}) {
    WinDisplaySettings adapter;
    auto &device = *adapter.display_device_;
    device.api_access = [first = initially_accessible]() mutable { return std::exchange(first, false); };
    adapter.settings_manager_->results = {ApplyResult::ApiTemporarilyUnavailable};
    assert(adapter.apply({}, {}) == ApplyStatus::Retryable);
    assert(device.now.time_since_epoch() == 3000ms);
    assert(std::count(device.calls.begin(), device.calls.end(), "settings") == 1);
    ++cases;
  }
  {
    WinDisplaySettings adapter;
    auto &device = *adapter.display_device_;
    // Access briefly returns two seconds into the original three-second wait.
    device.api_access = [probes = 0]() mutable { return ++probes == 21; };
    adapter.settings_manager_->results = {ApplyResult::ApiTemporarilyUnavailable};
    assert(adapter.apply({}, {}) == ApplyStatus::Retryable);
    assert(device.now.time_since_epoch() == 3000ms);
    ++cases;
  }
  for (const auto delay : {2950ms, 3000ms, 3100ms}) {
    WinDisplaySettings adapter;
    auto &device = *adapter.display_device_;
    // SettingsManager itself can consume the remaining access budget. Even
    // if the next access probe succeeds, a late retry must not start.
    device.settings_delay = delay;
    device.api_access = [delay, probes = 0]() mutable { return ++probes != 2 || delay >= 3000ms; };
    adapter.settings_manager_->results = {ApplyResult::ApiTemporarilyUnavailable};
    assert(adapter.apply({}, {}) == ApplyStatus::Retryable);
    assert(device.now.time_since_epoch() == std::max(delay, 3000ms));
    assert(device.calls == (std::vector<std::string>{"detach", "settings"}));
    ++cases;
  }
  {
    WinDisplaySettings adapter;
    auto &device = *adapter.display_device_;
    // The final access check can itself finish too late to retry.
    device.api_access = [&, probes = 0]() mutable {
      if (++probes == 2) device.now += 3001ms;
      return true;
    };
    adapter.settings_manager_->results = {ApplyResult::ApiTemporarilyUnavailable};
    assert(adapter.apply({}, {}) == ApplyStatus::Retryable);
    assert(device.calls == (std::vector<std::string>{"detach", "settings"}));
    ++cases;
  }
  {
    WinDisplaySettings adapter;
    auto &device = *adapter.display_device_;
    device.detach_delay = 100ms;
    const auto deadline = device.now + 100ms;
    assert(adapter.apply({}, [&] { return device.now >= deadline; }) == ApplyStatus::Fatal);
    assert(device.calls == std::vector<std::string>{"detach"});
    ++cases;
  }
  std::cout << cases << " recording-controller adapter cases passed\n";
}
'''.replace("ADAPTERS", adapters).replace("LEGACY", legacy_adapter)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("repo", nargs="?", type=Path, default=Path(__file__).resolve().parents[2])
    parser.add_argument("--compiler", default="g++")
    parser.add_argument("--prepare-only", type=Path)
    args = parser.parse_args()
    root = args.repo.resolve()
    source = program(root)
    if args.prepare_only:
        args.prepare_only.parent.mkdir(parents=True, exist_ok=True)
        args.prepare_only.write_text(source)
        return
    with tempfile.TemporaryDirectory(prefix="display-snapshot-backend-") as temporary:
        directory = Path(temporary)
        cpp = directory / "test.cpp"
        cpp.write_text(source)
        binary = directory / "test"
        subprocess.run([args.compiler, "-std=c++23", "-Wall", "-Wextra", "-Werror", "-I", str(root), str(cpp), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    main()
