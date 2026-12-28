"""Exercise the native SDR relay's admission and KScreen retirement transaction."""

from pathlib import Path
import subprocess
import sys
import tempfile


root = Path(sys.argv[1]).resolve()
linux = root / "src/platform/linux"
display = (linux / "private_display.cpp").read_text()
capture = (linux / "session_kwin_capture.cpp").read_text()


def definition(source, signature):
    start = source.index(signature)
    opening = source.index("{", start)
    depth = 1
    for end in range(opening + 1, len(source)):
        depth += (source[end] == "{") - (source[end] == "}")
        if depth == 0:
            return source[start:end + 1]
    raise ValueError(signature)


# Include the production calls that are allowed to change the topology. Merely
# testing retire_after_frame in isolation misses a subsequent KScreen disable.
transaction = display.split("bool apply_session(", 1)[1]
start = transaction.index("const auto relay_frame_ready =")
end = transaction.index("if (rtsp_stream::hdr_capture_required", start)
program = r"""
#include "src/framegen_policy.h"
#include "src/platform/linux/display_power.h"
#include "src/platform/linux/private_display_restore_policy.h"
#include <cassert>
#include "src/platform/linux/private_display_encoded_frame.h"
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <thread>
#include <set>
#include <string>
#include <vector>

using platf::kms::managed_connector_t;
using platf::capture_route_e;
using platf::linux_private_display::encoded_frame_gate_t;
namespace nvhttp { std::mutex &stream_lifecycle_mutex() { static std::mutex mutex; return mutex; } }
namespace kms {
  using ::managed_connector_t;
  const std::filesystem::path broker_card = "/sys/devices/faux/vibeshine/drm/card2";
  std::uint32_t target_id = 43, stale_id = 44;
  std::optional<managed_connector_t> find_managed_connector(const std::string &name) {
    if (name == "Virtual-1") return managed_connector_t {broker_card, name, target_id};
    if (name == "Virtual-2") return managed_connector_t {broker_card, name, stale_id};
    return std::nullopt;
  }
}
namespace display_target {
  bool borrowed = false;
  struct leases_t { bool begin_mutation() const { return !borrowed; } };
  leases_t leases() { return {}; }
}
namespace display_power {
  using platf::display_power::observation_t;
  using observer_t = std::function<bool(const observation_t &)>;
  using keep_running_t = std::function<bool()>;
  std::function<void(const observer_t &, const keep_running_t &)> events;
  auto retain_screen() { return std::make_shared<int>(1); }
  void observe_events(const observer_t &callback, const keep_running_t &keep_running) { events(callback, keep_running); }
}
namespace stream::session { bool has_capture_runtime_owner() { return true; } }
namespace mode_policy { bool managed_connector_name(const std::string &name) { return name.starts_with("Virtual-"); } }
struct TestClock {
  static inline std::chrono::steady_clock::time_point current;
  static auto now() { return current; }
};
constexpr auto restore_operation_timeout = std::chrono::seconds(30);
struct restore_context_t {
  std::chrono::steady_clock::time_point deadline;
  std::function<bool()> valid;
};
const restore_context_t *restore_context = nullptr;
namespace util {
  template<class F> struct fail_guard {
    F action;
    ~fail_guard() { action(); }
  };
}
namespace restore_policy = platf::linux_private_display::restore_policy;
#define SUNSHINE_BUILD_SESSION_KWIN_CAPTURE
#define SUNSHINE_BUILD_DRM
#define BOOST_LOG(level) std::clog

struct json {
  std::string name;
  bool active = true, hdr = false;
  std::vector<json> outputs;
  int priority = 2, x = 1920, y = 0;
  static json object() { return {}; }
  bool operator==(const json &) const = default;
  json value(std::string_view key, const json &fallback) const { return key == "pos" ? *this : fallback; }
  const auto &operator[](const char *) const { return outputs; }
  std::string value(std::string_view key, std::string fallback) const {
    if (key == "name") return name;
    if (key == "currentModeId") return "1920x1080";
    return fallback;
  }
  int value(std::string_view key, int fallback) const { return key == "priority" ? priority : key == "x" ? x : key == "y" ? y : fallback; }
  double value(std::string_view, double fallback) const { return fallback; }
  bool value(std::string_view key, bool fallback) const { return key == "hdr" ? hdr : fallback; }
};
namespace linux_hdr { bool observed_wcg(const json *) { return false; } }
namespace display_device { using Rational = std::pair<unsigned, unsigned>; }
bool connected(const json &) { return true; }
bool enabled(const json &out) { return out.active; }
std::pair<int,int> mode_size(const json &, const std::string &) { return {1920,1080}; }
std::optional<int> mode_refresh_hz(const json &, const std::string &) { return 120; }
bool is_managed_output(const std::string &name) { return name == "Virtual-1" || name == "Virtual-2"; }
const json *find_output(const json &config, const std::string &name) {
  for (const auto &output : config.outputs) if (output.name == name) return &output;
  return nullptr;
}
std::optional<platf::input_geometry_snapshot_t> output_input_geometry(const json &current, const std::string &name, auto) {
  // The restore component exercises KScreen parsing. This transaction fixture
  // supplies the observed mapping and checks when the worker publishes it.
  const auto *target = find_output(current, name);
  if (!target || !target->active) return std::nullopt;
  platf::input_geometry_snapshot_t mapping;
  mapping.offset_x = target->x;
  mapping.offset_y = target->y;
  mapping.output_logical_width = 1920;
  for (const auto &output : current.outputs) {
    if (output.active) mapping.desktop_logical_width = std::max(mapping.desktop_logical_width, output.x + 1920);
  }
  return mapping;
}
namespace config {
  struct { std::string capture = "kms"; } video;
  struct { std::chrono::milliseconds ping_timeout {30000}; } stream;
}
namespace rtsp_stream {
  struct launch_session_t {
    std::string virtual_display_device_id = "Virtual-1";
    std::optional<std::string> exclusive_private_capture = "card2:Virtual-1";
    int fps = 120;
    std::shared_ptr<platf::capture_qualification_t> capture_qualification;
    bool enable_hdr{}, prefer_sdr_10bit{}, client_vrr_requested{}, framegen_fixed_refresh{};
  };
}
namespace video {
  @CAPTURE_SOURCE@;
  struct config_t {
    capture_source_e capture_source = capture_source_e::active_output;
    int dynamicRange{}, chromaSamplingType{}, videoFormat{};
    bool prefer_sdr_10bit{}, rtx_hdr_active{}, vrr_low_latency{}, shared_capture_pyrowave{};
  };
}
enum class mem_type_e { system, cuda, vaapi, vulkan };
namespace session_kwin_capture {
  @OUTPUT@;
  bool session_available = true;
  bool available() { return session_available; }
  std::optional<std::string> unique_managed_connector(const std::string &name) {
    return name == "Virtual-1" && session_available ? std::optional {"/sys/class/drm/card2-Virtual-1"} : std::nullopt;
  }
  int samples = 0, valid_samples = 0, expected_fps = 120;
  std::function<void()> on_sample;
  bool has_frame(const std::string &target, int w, int h, int fps) {
    assert(target == "Virtual-1" && w == 1920 && h == 1080 && fps == expected_fps);
    if (on_sample) on_sample();
    return ++samples <= valid_samples;
  }
  @SUPPORTS@
}
@STREAM_MILLIHZ@
@CAPTURE_FPS@
@ALLOW@
@HAS_FRAME@

@PENDING@;
struct Fixture {
  @RESERVATION@;
  reservation_t reservation {"Virtual-1", managed_connector_t {kms::broker_card, "Virtual-1", 43}};
  struct manager_t {
    std::atomic<std::shared_ptr<pending_retirement_t>> pending_retirement {}, protected_retirement {};
    std::uint64_t next_retirement_generation = 0;
    // The test clock runs each scheduled production worker explicitly.
    struct { bool submit(std::uint64_t, const auto &) const { return true; } } retirement_dispatcher;
    struct {
      std::function<void(std::stop_token)> task;
      bool submit(std::uint64_t, std::function<void(std::stop_token)> next) {
        task = std::move(next);
        return true;
      }
    } exclusive_watch_dispatcher;
    std::uint64_t next_exclusive_watch = 0;
    std::atomic<std::uint64_t> cleanup_generation {1};
    std::mutex mutex;
    std::map<std::string, reservation_t> reservations;
    std::optional<json> snapshot;
    std::shared_ptr<void> retained_screen_hold;
  } manager;
  auto &state() { return manager; }
  @RESERVED@
  @CURRENT_CONNECTOR@
  @CURRENT_RESERVATION@
  @SDR_OUTPUT@
  @PUBLISHED@
  @CAPTURE_START_ERROR@
  bool defer_exclusive_retirement = true;
  std::string identity = "shared";
  std::set<std::string> previous_physical {"DP-1"};
  std::map<std::string, kms::managed_connector_t> unused_managed;
  bool replace_stale_after_disable = false, unexpected_output_lit = false;
  int stale_disables = 0, stale_enables = 0;
  bool identity_matches = true, prepared_unchanged = true, replace_second_monitor = false;
  std::map<std::string, std::string> physical_ids {{"DP-1", "original-DP-1"}, {"DP-2", "original-DP-2"}};
  static std::vector<std::string> output_activation_arguments(const json &, const json *, const std::string &name) {
    return {"output." + name + ".enable"};
  }
  @DISCARD@
  @START@
  auto physical_connector_identities(const json &) const {
    return physical_ids;
  }
  void restore_prepared_priority(const pending_retirement_t &) {
    live.outputs[0].priority = 2;
    live.outputs[1].priority = 1;
  }
  bool unused_managed_matches(const std::string &name, const kms::managed_connector_t &expected) const {
    return kms::find_managed_connector(name) == expected;
  }
  bool physical_identity_matches(const pending_retirement_t &pending, const json &) const {
    if (!identity_matches) return false;
    for (const auto &[name, expected] : pending.unused_managed) {
      if (!unused_managed_matches(name, expected)) return false;
    }
    return true;
  }
  @OLD_PREPARED_MATCH@
  @PREPARED_MATCH@
  @RECONNECTED@
  @TARGET_MATCH@
  @TARGET_PLACED@
  @QUALIFIED_ROUTE@
  @ORIGINAL_OUTPUT@
  @ROLLBACK@
  @REPAIR@
  @START_WATCH@
  @FINISH@
  void encoded(capture_route_e route = capture_route_e::session_sdr) {
    const auto gate = manager.pending_retirement.load()->gate;
    assert(gate->matches(*reservation.managed_connector, route == capture_route_e::session_sdr));
    const auto proof = video::matching_qualification(session.capture_qualification, gate, route);
    assert(proof);
    proof.encoded();
  }
  void check_control(bool expired = false) {
    const auto pending = manager.pending_retirement.load();
    assert(pending);
    finish_encoded_retirement(pending, std::chrono::steady_clock::now() + std::chrono::seconds(expired ? -1 : 3), {});
  }
  void observe_reconnect(const std::function<void()> &change, bool before_ready = false) {
    auto task = std::move(manager.exclusive_watch_dispatcher.task);
    using kind = display_power::observation_t::kind_e;
    display_power::events = [&](const auto &emit, const auto &keep_running) {
      if (before_ready) change();
      if (!keep_running() || !emit({kind::baseline_ready, {}, {}}) || !keep_running()) return;
      change();
      if (!emit({kind::topology, "DP-3", {}}) || !keep_running()) return;
      // The observer may receive another notification from the repair itself.
      if (emit({kind::topology, "DP-1", {}})) (void) keep_running();
    };
    if (task) task({});
    else change();  // Baseline lacks a watcher, but KWin still changes the layout.
    display_power::events = {};
  }
  rtsp_stream::launch_session_t session;
  json live {"", true, false, {{"Virtual-1"}, {"DP-1"}}};
  bool exclusive = true, kms = false, verified = true;
  bool physical_output_lit = false;
  int disable_commands = 0, priority_commands = 0;
  std::set<std::string> private_names {"Virtual-1"};
  std::set<std::string> retiring_outputs {"DP-1"};
  std::vector<std::string> retirement_arguments {"output.DP-1.disable"};
  std::string target_prefix = "output.Virtual-1.";
  void add_unused_managed_output() {
    live.outputs.push_back({"Virtual-2"});
    private_names.insert("Virtual-2");
    retiring_outputs.insert("Virtual-2");
    unused_managed.emplace("Virtual-2", *kms::find_managed_connector("Virtual-2"));
    retirement_arguments.push_back("output.Virtual-2.disable");
  }
  Fixture() {
    kms::target_id = 43;
    kms::stale_id = 44;
    session_kwin_capture::samples = 0;
    session_kwin_capture::expected_fps = 120;
    session_kwin_capture::valid_samples = 2;
    manager.reservations[identity] = reservation;
    manager.snapshot = live;
    TestClock::current = {};
  }
  bool target_matches(const json &current) const {
    const auto *output = find_output(current, session.virtual_display_device_id);
    return output && output->active;
  }
  std::optional<json> query_configuration() const { return std::optional {live}; }
  bool wait_for_configuration(const auto &check) const { return check(live); }
  bool has_retirement_frame(const json &out, const std::optional<managed_connector_t> &managed) const { return kms && managed && out.name == "Virtual-1"; }
  bool execute_configuration(const std::vector<std::string> &commands, const char *) {
    for (const auto &command : commands) {
      if (command == "output.DP-1.disable") {
        ++disable_commands;
        live.outputs[1].active = false;
        if (unexpected_output_lit) live.outputs.push_back({"DP-3"});
      }
      else if (command == "output.Virtual-1.priority.1") { ++priority_commands; live.outputs[0].priority = 1; }
      else if (command == "output.Virtual-1.position.0,0") live.outputs[0].x = 0;
      else if (command == "output.Virtual-1.position.1920,0") live.outputs[0].x = 1920;
      else if (command == "output.DP-1.enable") live.outputs[1].active = true;
      else if (command == "output.Virtual-2.disable") {
        assert(live.outputs.at(2).name == "Virtual-2");
        ++stale_disables;
        live.outputs[2].active = false;
        if (replace_stale_after_disable) ++kms::stale_id;
      }
      else if (command == "output.Virtual-2.enable") {
        assert(live.outputs.at(2).name == "Virtual-2");
        ++stale_enables;
        live.outputs[2].active = true;
      }
      else if (command == "output.DP-2.disable") {
        live.outputs[2].active = false;
        if (replace_second_monitor) physical_ids["DP-2"] = "replacement-DP-2";
      }
      else assert(false);
    }
    return true;
  }
  bool reactivate_retired_outputs(const json &, const std::set<std::string> &) {
    live.outputs[1].active = true; return true;
  }
  static bool process_shutdown_preserve_requested() { return false; }
  static bool restore_allowed() { return !restore_context || restore_context->valid(); }
  static bool connector_is_connected(const std::string &name) { return name == "DP-1" || name == "DP-3"; }
  bool wait_for_capture_publication(const std::string &output, const std::optional<std::string> &target) const {
    assert(output == session.virtual_display_device_id && target == session.exclusive_private_capture);
    return kms;
  }
  bool use_current_output() const { return false; }
  bool apply() {
    const auto configuration = query_configuration();
    const bool verified_hdr_enabled = live.outputs[0].hdr;
    [[maybe_unused]] auto verified_target = live.outputs[0];
    @TRANSACTION@
    return true;
  }
  void assert_physical_preserved() const {
    assert(disable_commands == 0 && live.outputs[1].active);
  }
};
int main() {
  using session_kwin_capture::supports;
  using memory = mem_type_e;
  {
    Fixture fixture;
    for (const auto *target : {"Virtual-1", "card2:Virtual-1"}) {
      assert(fixture.is_reserved_output(target));
      assert(fixture.current_sdr_connector(target) == fixture.reservation.managed_connector);
      const auto output = fixture.session_sdr_output(target);
      assert(output && output->name == "Virtual-1");
      assert(fixture.session_sdr_frame_published(target, fixture.session.fps));
    }
    for (const auto *other : {"card7:Virtual-1", "card2:Virtual-2", "DP-1"}) {
      assert(!fixture.is_reserved_output(other));
      assert(!fixture.session_sdr_output(other));
      assert(!fixture.session_sdr_frame_published(other, fixture.session.fps));
    }
    assert(session_kwin_capture::samples == 2);
    // The same card and connector label can be reused by a new DRM object.
    ++kms::target_id;
    assert(!fixture.session_sdr_reservation_current("card2:Virtual-1"));
    assert(!fixture.session_sdr_output("card2:Virtual-1"));
    auto &lease = fixture.manager.reservations.at(fixture.identity);
    lease.managed_connector = kms::find_managed_connector(lease.name);
    assert(fixture.session_sdr_reservation_current("card2:Virtual-1"));
    // A replacement may become fully leased while KWin supplies the first frame.
    session_kwin_capture::on_sample = [&] {
      ++kms::target_id;
      lease.managed_connector = kms::find_managed_connector(lease.name);
    };
    ++session_kwin_capture::valid_samples;
    assert(!fixture.session_sdr_frame_published("card2:Virtual-1", fixture.session.fps));
    session_kwin_capture::on_sample = {};
    assert(session_kwin_capture::samples == 3);
  }
  struct cadence_t { int launch_fps; unsigned expected_millihz; int expected_fps; };
  for (const auto &[launch_fps, expected_millihz, expected_fps] : {
         cadence_t {59940, 59940, 60}, {60000, 60000, 60}, {60, 60000, 60},
         {1000, 1000000, 1000}, {1000000, 1000000, 1000}}) {
    Fixture fixture;
    auto &session = fixture.session;
    session.fps = launch_fps;
    // KScreen accepts exact fractional rates when display configuration is disabled.
    display_device::Rational refresh;
    @DISABLED_REFRESH@
    assert((refresh == display_device::Rational {expected_millihz, 1000u}));
    // Both admission checks and both delayed retirement samples use whole FPS.
    session_kwin_capture::expected_fps = expected_fps;
    session_kwin_capture::valid_samples = 4;
    assert(!fixture.capture_start_error(session));
    assert(session_kwin_capture::samples == 1);
    assert(fixture.apply() && fixture.manager.pending_retirement.load()->fps == expected_fps);
    assert(session_kwin_capture::samples == 2);
    fixture.encoded();
    fixture.check_control();
    assert(session_kwin_capture::samples == 4);
    assert(fixture.disable_commands == 1 && !fixture.live.outputs[1].active);
  }
  for (int codec : {0,1,2}) {
    Fixture fixture;
    assert(fixture.apply() && fixture.physical_output_lit);
    assert(fixture.priority_commands == 1 && session_kwin_capture::samples == 1);
    video::config_t request {};
    request.videoFormat = codec;
    for (auto type : {memory::system, memory::cuda, memory::vaapi}) assert(supports(type, request));
    fixture.assert_physical_preserved();
    assert(fixture.session.capture_qualification);
    // The relay preflight supplied a frame, but the negotiated encoder has yet
    // to emit a packet. Only the exact production ticket can permit retirement.
    session_kwin_capture::valid_samples = 3;
    fixture.encoded();
    fixture.check_control();
    assert(fixture.disable_commands == 1 && !fixture.live.outputs[1].active);
  }
  for (int route = 0; route < 9; ++route) {
    Fixture fixture;
    // RTSP negotiates these fields only after the private display setup.
    assert(fixture.apply());
    video::config_t request {};
    auto type = memory::cuda;
    switch (route) {
      case 0: request.chromaSamplingType = 1; break;
      case 1: type = memory::vulkan; break;
      case 2: request.videoFormat = 3; break;
      case 3: request.shared_capture_pyrowave = true; break;
      case 4: request.dynamicRange = 1; break;
      case 5: request.prefer_sdr_10bit = true; break;
      case 6: request.vrr_low_latency = true; break;
      case 7: request.capture_source = video::capture_source_e::synthetic_black; break;
      case 8: request.capture_source = video::capture_source_e::exact_output; break;
    }
    assert(!supports(type, request));
    const auto armed = fixture.manager.pending_retirement.load();
    assert(armed && fixture.manager.protected_retirement.load() == armed);
    fixture.check_control(true);
    fixture.assert_physical_preserved();
    assert(!fixture.manager.pending_retirement.load());
    assert(fixture.manager.protected_retirement.load() == armed);
  }
  for (int failure = 0; failure < 7; ++failure) {
    Fixture fixture;
    switch (failure) {
      case 0: session_kwin_capture::valid_samples = 0; break;
      case 1: fixture.verified = false; break;
      case 2: fixture.live.outputs[0].active = false; break;
      case 3: fixture.live.outputs[0].hdr = true; break;
      case 4: fixture.session.client_vrr_requested = true; break;
      case 5: fixture.session.enable_hdr = true; break;
      case 6: fixture.live.outputs[0].name = "Virtual-2"; break;
    }
    assert(!fixture.apply());
    fixture.assert_physical_preserved();
  }
  Fixture revoked;
  ++kms::target_id;
  session_kwin_capture::session_available = false;
  assert(!revoked.apply());
  revoked.assert_physical_preserved();
  session_kwin_capture::session_available = true;
  Fixture direct;
  direct.kms = true;
  assert(direct.apply() && direct.priority_commands == 1 && session_kwin_capture::samples == 0);
  direct.assert_physical_preserved();
  direct.encoded(capture_route_e::direct);
  direct.check_control();
  assert(!direct.manager.pending_retirement.load() && !direct.manager.protected_retirement.load());
  assert(direct.disable_commands == 1 && !direct.live.outputs[1].active);
  auto committed_geometry = direct.session.capture_qualification->input_geometry();
  assert(committed_geometry && committed_geometry->valid && committed_geometry->offset_x == 0 &&
         committed_geometry->desktop_logical_width == 1920);

  // KWin can reload the layout before the negotiated frame arrives. The
  // returning DP-3 stays disabled and remains outside the retirement set.
  {
    Fixture pending_reconnect;
    pending_reconnect.kms = true;
    assert(pending_reconnect.apply());
    pending_reconnect.live.outputs.push_back({"DP-3", false});
    pending_reconnect.live.outputs[0].priority = 2;
    pending_reconnect.live.outputs[1].x = 0;
    pending_reconnect.assert_physical_preserved();
    pending_reconnect.encoded(capture_route_e::direct);
    pending_reconnect.check_control();
    assert(pending_reconnect.disable_commands == 1 && !pending_reconnect.live.outputs[1].active);
    assert(!pending_reconnect.live.outputs[2].active && pending_reconnect.live.outputs[0].priority == 1);
  }
  // The same reconnect after retirement can re-enable the physical screen
  // underneath Virtual-1, while capture is still using the correct output.
  for (bool before_ready : {false, true}) {
    Fixture reconnected;
    reconnected.kms = true;
    assert(reconnected.apply());
    reconnected.encoded(capture_route_e::direct);
    reconnected.check_control();
    reconnected.observe_reconnect([&] {
      reconnected.live.outputs[1].active = true;
      reconnected.live.outputs[0].x = 1920;
      reconnected.live.outputs[0].priority = 2;
    }, before_ready);
    assert(reconnected.disable_commands == 2 && !reconnected.live.outputs[1].active);
    assert(reconnected.live.outputs[0].x == 0 && reconnected.live.outputs[0].priority == 1);
    const auto geometry = reconnected.session.capture_qualification->input_geometry();
    assert(geometry && geometry->valid && geometry->offset_x == 0 && geometry->desktop_logical_width == 1920);
  }
  {
    Fixture immediate;
    immediate.kms = true;
    immediate.defer_exclusive_retirement = false;
    immediate.live.outputs[0].priority = 1;
    immediate.retirement_arguments.push_back("output.Virtual-1.position.0,0");
    assert(immediate.apply() && !immediate.manager.pending_retirement.load());
    immediate.observe_reconnect([&] { immediate.live.outputs[1].active = true; });
    assert(immediate.disable_commands == 2 && !immediate.live.outputs[1].active);
  }
  for (int scenario = 0; scenario < 8; ++scenario) {
    Fixture guarded;
    guarded.kms = true;
    assert(guarded.apply());
    guarded.encoded(capture_route_e::direct);
    guarded.check_control();
    guarded.observe_reconnect([&] {
      guarded.live.outputs[1].active = true;
      if (scenario == 0) ++guarded.manager.cleanup_generation;
      if (scenario == 1) guarded.manager.reservations["peer"] = {"Virtual-2", kms::find_managed_connector("Virtual-2")};
      if (scenario == 2) guarded.kms = false;
      if (scenario == 3) ++kms::target_id;
      if (scenario == 4) TestClock::current += std::chrono::seconds(11);
      if (scenario == 5) display_target::borrowed = true;
      if (scenario == 6) guarded.live.outputs[0].active = false;
      if (scenario == 7) guarded.live.outputs.push_back({"DP-3"}); // Absent from the restore baseline.
    });
    assert(guarded.disable_commands == 1 && guarded.live.outputs[1].active);
    display_target::borrowed = false;
  }
  {
    Fixture repair_rollback;
    repair_rollback.kms = true;
    assert(repair_rollback.apply());
    repair_rollback.encoded(capture_route_e::direct);
    repair_rollback.check_control();
    repair_rollback.observe_reconnect([&] {
      repair_rollback.live.outputs[1].active = true;
      repair_rollback.unexpected_output_lit = true;
    });
    assert(repair_rollback.disable_commands == 2 && repair_rollback.live.outputs[1].active);
    assert(repair_rollback.live.outputs[2].active);
    const auto geometry = repair_rollback.session.capture_qualification->input_geometry();
    assert(geometry && geometry->valid);
  }

  for (bool start_on_kms : {false, true}) {
    Fixture switched;
    switched.kms = start_on_kms;
    assert(switched.apply());
    switched.kms = !start_on_kms;
    session_kwin_capture::valid_samples = start_on_kms ? 2 : 0;
    switched.encoded(start_on_kms ? capture_route_e::session_sdr : capture_route_e::direct);
    switched.check_control();
    assert(switched.disable_commands == 1 && !switched.live.outputs[1].active);
  }

  for (int scenario = 0; scenario < 5; ++scenario) {
    Fixture fixture;
    assert(fixture.apply());
    fixture.encoded();
    if (scenario == 0) fixture.session.capture_qualification->cancel();
    if (scenario == 1) fixture.identity_matches = false;
    if (scenario == 2) fixture.prepared_unchanged = false;
    if (scenario == 3) fixture.manager.reservations.clear();
    if (scenario == 4) session_kwin_capture::valid_samples = 1;
    fixture.check_control();
    fixture.assert_physical_preserved();
  }
  // A different unowned virtual output from the original topology remains
  // available until the negotiated encoder proves the requested display.
  Fixture unused;
  unused.add_unused_managed_output();
  unused.kms = true;
  assert(unused.apply());
  assert(!unused.stale_disables && unused.live.outputs[2].active);
  unused.assert_physical_preserved();
  unused.encoded();
  unused.check_control();
  assert(unused.disable_commands == 1 && unused.stale_disables == 1);
  assert(!unused.live.outputs[1].active && !unused.live.outputs[2].active);

  // A failed post-modeset probe restores both actual retired scanouts.
  Fixture rollback_unused;
  rollback_unused.add_unused_managed_output();
  assert(rollback_unused.apply());
  rollback_unused.encoded();
  rollback_unused.check_control();
  assert(rollback_unused.disable_commands == 1 && rollback_unused.stale_disables == 1);
  assert(rollback_unused.live.outputs[1].active && rollback_unused.live.outputs[2].active);
  assert(rollback_unused.stale_enables == 1);
  auto restored_geometry = rollback_unused.session.capture_qualification->input_geometry();
  assert(restored_geometry && restored_geometry->valid && restored_geometry->offset_x == 1920 &&
         restored_geometry->desktop_logical_width == 3840);

  Fixture new_output;
  new_output.add_unused_managed_output();
  new_output.kms = true;
  new_output.unexpected_output_lit = true;
  assert(new_output.apply());
  new_output.encoded();
  new_output.check_control();
  assert(new_output.disable_commands == 1 && new_output.stale_disables == 1);
  assert(new_output.live.outputs[1].active && new_output.live.outputs[2].active);
  assert(new_output.live.outputs[3].active);  // Preserve the new owner.

  // A new DRM object can reuse the old virtual connector's name. Even when
  // the normal session loses capture, rollback may only touch the old lease.
  Fixture changed_unused;
  changed_unused.add_unused_managed_output();
  changed_unused.replace_stale_after_disable = true;
  assert(changed_unused.apply());
  changed_unused.encoded();
  changed_unused.check_control();
  assert(changed_unused.stale_disables == 1 && changed_unused.stale_enables == 0);
  assert(changed_unused.live.outputs[1].active && !changed_unused.live.outputs[2].active);

  Fixture changed_before_retirement;
  changed_before_retirement.add_unused_managed_output();
  assert(changed_before_retirement.apply());
  ++kms::stale_id;
  changed_before_retirement.encoded();
  changed_before_retirement.check_control();
  assert(!changed_before_retirement.stale_disables && changed_before_retirement.live.outputs[2].active);

  // If a peer acquires the previous virtual output during negotiation, the
  // pending exclusive transition cannot disable that new owner's output.
  Fixture reserved;
  reserved.add_unused_managed_output();
  assert(reserved.apply());
  reserved.manager.reservations["new-client"].managed_connector = *kms::find_managed_connector("Virtual-2");
  reserved.encoded();
  reserved.check_control();
  reserved.assert_physical_preserved();
  assert(!reserved.stale_disables && reserved.live.outputs[2].active);

  Fixture during_retirement;
  assert(during_retirement.apply());
  // First guard succeeds, then the post-modeset relay frame disappears.
  during_retirement.encoded();
  during_retirement.check_control();
  assert(during_retirement.disable_commands == 1 && during_retirement.live.outputs[1].active);
  assert(during_retirement.live.outputs[0].x == 1920);
  Fixture replaced;
  replaced.previous_physical.insert("DP-2");
  replaced.live.outputs.push_back({"DP-2"});
  replaced.replace_second_monitor = true;
  assert(replaced.apply());
  replaced.encoded();
  replaced.check_control();
  assert(replaced.live.outputs[1].active && !replaced.live.outputs[2].active);
  assert(replaced.live.outputs[0].x == 1920);
}
"""
for key, body in {
    "CAPTURE_SOURCE": definition((root / "src/video_capture_source.h").read_text(), "enum class capture_source_e"),
    "OUTPUT": definition((linux / "session_kwin_capture.h").read_text(), "struct output_t"),
    "RESERVATION": definition(display, "struct reservation_t {"),
    "RESERVED": definition(display, "bool is_reserved_output("),
    # Bind the production manager lookups to this fixture's live reservation map.
    "CURRENT_CONNECTOR": definition(display, "std::optional<kms::managed_connector_t> current_sdr_connector("),
    "CURRENT_RESERVATION": definition(display, "bool session_sdr_reservation_current("),
    "SDR_OUTPUT": definition(display, "std::optional<session_kwin_capture::output_t> session_sdr_output("),
    "PUBLISHED": definition(display, "bool session_sdr_frame_published("),
    # Give admission an empty DRM sysfs tree so it must try the session worker.
    "CAPTURE_START_ERROR": definition(display, "std::optional<std::string> capture_start_error(").replace('"/sys/class/drm"', '"."'),
    "STREAM_MILLIHZ": definition(display, "std::uint32_t session_stream_millihz("),
    "CAPTURE_FPS": definition(display, "int session_capture_fps("),
    "OLD_PREPARED_MATCH": definition(display, "bool prepared_outputs_unchanged(const pending_retirement_t &")
    .replace("return unchanged(pending.prepared", "return prepared_unchanged && unchanged(pending.prepared")
    if "bool prepared_outputs_unchanged(const pending_retirement_t &" in display else "",
    "PREPARED_MATCH": definition(display, "bool prepared_outputs_unchanged(const json &")
    .replace("return unchanged(prepared", "return prepared_unchanged && unchanged(prepared")
    if "bool prepared_outputs_unchanged(const json &" in display else "",
    "RECONNECTED": definition(display, "bool inactive_physical_output_reconnected(") if "bool inactive_physical_output_reconnected(" in display else "",
    "TARGET_MATCH": definition(display, "bool retirement_target_matches(") if "bool retirement_target_matches(" in display else "",
    "TARGET_PLACED": definition(display, "bool exclusive_target_placed(") if "bool exclusive_target_placed(" in display else "",
    "REPAIR": definition(display, "bool repair_exclusive_layout(") if "bool repair_exclusive_layout(" in display else "",
    "START_WATCH": definition(display, "void start_exclusive_layout_watch(")
    .replace("[&manager, identity", "[this, &manager, identity")
    .replace("std::chrono::steady_clock", "TestClock") if "void start_exclusive_layout_watch(" in display else "",
    "QUALIFIED_ROUTE": definition(display, "bool qualified_route_ready("),
    "DISABLED_REFRESH": next(line.strip() for line in transaction.splitlines() if "refresh = display_device::Rational" in line),
    "PENDING": definition(display, "struct pending_retirement_t {"),
    "DISCARD": definition(display, "void discard_encoded_retirement("),
    # Production uses process-wide control functions. Bind the same calls to
    # this fixture instance with the simulated KScreen and scheduler.
    "START": definition(display, "bool start_encoded_retirement(").replace("[pending, deadline", "[this, pending, deadline"),
    "ORIGINAL_OUTPUT": definition(display, "bool original_retirement_output("),
    "ROLLBACK": definition(display, "bool rollback_encoded_retirement("),
    "FINISH": definition(display, "void finish_encoded_retirement(").replace("[pending, route =", "[this, pending, route ="),
    "TRANSACTION": transaction[start:end].replace("[source = *reservation.managed_connector", "[this, source = *reservation.managed_connector"),
    "SUPPORTS": definition(capture, "bool supports("),
    "ALLOW": definition(display, "bool normal_sdr_recovery_allowed("),
    "HAS_FRAME": definition(display, "bool has_session_sdr_frame("),
}.items():
    program = program.replace("@" + key + "@", body)

with tempfile.TemporaryDirectory() as tmp:
    source = Path(tmp) / "relay.cpp"
    binary = Path(tmp) / "relay"
    source.write_text(program)
    subprocess.run([sys.argv[2], "-std=c++23", "-I", root, source, "-o", binary], check=True)
    subprocess.run([binary], cwd=tmp, check=True)
