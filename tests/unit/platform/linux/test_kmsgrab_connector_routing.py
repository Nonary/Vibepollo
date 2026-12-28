"""Exercise KMS connector binding, touch output selection and pre-delivery routing."""
from pathlib import Path
import subprocess
import sys
import tempfile
from test_kmsgrab_hdr_worker import function

root = Path(sys.argv[1]).resolve()
source = (root / "src/platform/linux/kmsgrab.cpp").read_text()
touch = (root / "src/platform/linux/input/inputtino_touch.cpp").read_text()
retry = (root / "src/platform/linux/input/inputtino_touch_mapping.h").read_text()
retry = retry[retry.index("namespace platf::touch"):].replace(
    "std::chrono::steady_clock::now()", "mapping_clock"
)
baseline = "bool process_touch(" not in touch
device_history = "device_assignments_t" in retry
worker = function(touch, "  struct worker_t {")
if baseline:
    # Give the pinned worker the same synchronous test entry point. Its
    # dequeue-to-injection code is copied verbatim from run().
    start = worker.index("        associate_output(port);")
    end = worker.index("\n      }\n    }", start)
    worker = worker[:-1] + "\n    void process_touch(const touch_port_t &port, const touch_input_t &touch) {\n" + worker[start:end] + "\n    }\n}"
start = source.index("            qualified_connector = card_qualified;")
bind = source[start:source.index("            direct_import_required", start)]
refresh = function(source, "      inline capture_e refresh(")
frame_checks = refresh[refresh.index("        fb_t fb;"):refresh.index("        if (pending_exported_frame) {")]
program = r"""
#include "src/platform/linux/kmsgrab_framebuffer.h"
#include "packaging/linux/vibepollo-touch-map-policy.h"
#include "src/platform/linux/private_display_encoded_frame.h"
#include "src/platform/linux/session_backend.h"
#include "src/platform/linux/session_kwin_connector.h"
#include "src/input_geometry_policy.h"
#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <fstream>
#include <mutex>
#include <optional>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>
using namespace std::literals;
std::chrono::steady_clock::time_point mapping_clock {};
""" + retry + r"""
#define BOOST_LOG(level) std::ostringstream()
namespace linux_display = platf::linux_display;
using platf::kms::framebuffer_gap_t;
using platf::kms::managed_connector_t;
const auto sysfs = std::filesystem::absolute("sys");
const managed_connector_t broker_output {sysfs / "devices/faux/vibeshine/drm/card2", "Virtual-1", 17};
const auto physical_card = sysfs / "devices/pci/drm/card0";
std::optional<managed_connector_t> find_managed_connector(const std::string &name) {
  return name == broker_output.name ? std::optional {broker_output} : std::nullopt;
}
namespace session_kwin_capture {
  auto unique_drm_connector(const std::string &name) {
    return platf::session_kwin_capture::unique_drm_connector(name, sysfs);
  }
  auto unique_managed_connector(const std::string &name) {
    return platf::session_kwin_capture::unique_managed_connector(name, sysfs);
  }
}
""" + ("" if baseline else r"""
namespace platf::session_kwin_capture {
  bool verified_physical_connector(const std::string &name, const std::filesystem::path &card, uint32_t id) {
    return platf::session_kwin_capture::verified_physical_connector(name, card, id, sysfs);
  }
}
""") + r"""
namespace platf {
""" + function((root / "src/platform/common.h").read_text(), "  struct touch_port_t {") + r""";
""" + function((root / "src/platform/common.h").read_text(), "  struct touch_input_t {") + r""";
  struct display_t {
    int width = 2340, height = 1080, offset_x = 0, offset_y = 0;
    int env_width = width, env_height = height;
    int logical_width = 0, logical_height = 0, env_logical_width = 0, env_logical_height = 0;
    std::string input_output_name;
    touch_port_t::output_source_e input_output_source = touch_port_t::output_source_e::compositor;
""" + ("" if baseline else r"""
    std::optional<touch_port_t::physical_connector_t> input_physical_connector;
""") + r"""
    std::uint64_t recovery_capture_instance = 1;
    std::optional<input_geometry_snapshot_t> input_geometry_snapshot() const { return std::nullopt; }
  };
}
namespace input {
""" + function((root / "src/input.h").read_text(), "  struct touch_port_t:") + r""";
}
struct config_t { int width = 2340, height = 1080; };
""" + function((root / "src/video.cpp").read_text(), "  input::touch_port_t make_port(") + r"""
""" + function((root / "src/input.cpp").read_text(), "  std::optional<platf::touch_port_t> monitor_touch_port(") + r"""
namespace linux_private_display {
  using platf::linux_private_display::encoded_frame_gate_t;
  std::shared_ptr<encoded_frame_gate_t> pending_retirement;
  std::shared_ptr<platf::capture_qualification_t> encoded_frame_gate(const managed_connector_t &source) {
    return pending_retirement && pending_retirement->matches(source, false) ? pending_retirement : nullptr;
  }
}
enum class capture_e { ok, reinit, timeout, error };
constexpr int DRM_MODE_CONNECTED = 1;
constexpr unsigned DRM_MODE_CONNECTOR_VIRTUAL = 15;
struct property_t { std::string name; };
using prop_t = std::shared_ptr<property_t>;
using props_t = std::vector<std::pair<prop_t, std::uint64_t>>;
prop_t drmModeGetProperty(int, unsigned id) { return std::make_shared<property_t>(id == 1 ? "CRTC_ID" : "HDR_OUTPUT_METADATA"); }
struct framebuffer { unsigned handles[4] = {123}; };
using fb_t = std::shared_ptr<framebuffer>;
struct plane { unsigned crtc_id, fb_id = 123; };
using plane_t = std::shared_ptr<plane>;
unsigned plane_crtc = 7;
plane_t drmModeGetPlane(int, int) { return std::make_shared<plane>(plane_crtc); }
struct card_t {
  struct port { unsigned crtc_id, connector_id; bool connected; std::string name; unsigned type = 0; };
  const port original {7, 17, true, "DP-1"}, replacement {7, 18, true, "HDMI-A-1"};
  std::vector<port> ports {original};
  struct { int el = 9; } fd;
  bool connected = true, atomic = true, reroute_at_sample = false;
  std::filesystem::path sysfs_card;
  bool presentation_events = false;
  bool matches_sysfs_card(const std::filesystem::path &expected) const { return sysfs_card == expected; }
  std::filesystem::path sysfs_card_path() const { return sysfs_card; }
  bool requires_presentation_events() const { return presentation_events; }
  unsigned route = 7, live_reads = 0, encoder_reads = 0, frame_reads = 0;
  std::uint32_t ids[2] {1, 2};
  std::uint64_t values[2] {7, 0};
  struct state { int connection; unsigned encoder_id, count_props; std::uint32_t *props; std::uint64_t *prop_values; };
  struct encoder_t { unsigned crtc_id; };
  std::optional<state> connector(unsigned id) {
    assert(id == original.connector_id); ++live_reads; values[0] = route;
    return state {connected ? DRM_MODE_CONNECTED : 0, 4, atomic ? 2u : 1u, ids + !atomic, values + !atomic};
  }
  std::optional<encoder_t> encoder(unsigned) { ++encoder_reads; return encoder_t {route}; }
  auto monitors() { return ports; }
  props_t connector_props(unsigned) { return {}; }
  fb_t fb(plane *) { ++frame_reads; if (reroute_at_sample) route = 8; return std::make_shared<framebuffer>(); }
"""
for signature in ("      std::vector<std::pair<prop_t, std::uint64_t>> read_properties(",
                  "      std::optional<std::uint64_t> prop_value_by_name(",
                  "      std::optional<std::vector<std::pair<prop_t, std::uint64_t>>> routed_connector_props("):
    program += function(source, signature) + "\n"
program += """
};
using platf::touch_port_t;
struct capture: platf::display_t {
  card_t card;
  bool qualified_connector = false, pending_exported_frame = false;
  unsigned crtc_id = 7, plane_id = 2;
  std::optional<unsigned> connector_id;
  std::optional<managed_connector_t> managed_capture_source;
  std::atomic<std::shared_ptr<platf::capture_qualification_t>> input_geometry_owner;
  std::optional<std::uint64_t> hdr_metadata_blob_id;
  struct { capture_e refresh(int, auto, auto, bool) { return capture_e::ok; } } hdr_metadata_generation;
  bool sdr_capture_allowed() { return true; }
  framebuffer_gap_t framebuffer_gap;
  std::chrono::steady_clock::time_point next_gap_topology_check;
  bool gap_topology_changed() { return false; }
""" + function(source, "      std::shared_ptr<platf::capture_qualification_t> current_encoded_frame_gate() const") + "\n" + function(source, "      capture_e framebuffer_status(") + "\n" + function(source, "      capture_e acquire_plane_framebuffer(") + """
  int open(bool card_qualified, const std::string &name = "DP-1") {
    struct selected { std::string connector_name; };
    std::optional<selected> selected_monitor {selected {name}};
""" + bind + """
    return 0;
  }
  capture_e frame() {
    std::chrono::steady_clock::time_point frame_timestamp;
""" + frame_checks + """
    return capture_e::ok;
  }
};
enum { LI_TOUCH_EVENT_DOWN, LI_TOUCH_EVENT_UP, LI_TOUCH_EVENT_MOVE, LI_TOUCH_EVENT_CANCEL,
       LI_TOUCH_EVENT_CANCEL_ALL, LI_TOUCH_EVENT_HOVER, LI_TOUCH_EVENT_HOVER_LEAVE };

namespace platf::touch {
  struct touchscreen_t;
  thread_local touchscreen_t *mapping_device;
  struct touchscreen_t {
    std::string node = "event27";
    std::string assignment = "DP-1";
    std::vector<std::string> taps;
    std::vector<std::string> requests;
    std::vector<std::string> writes;
    bool output_available = true;
    bool launch_available = true;
    int failure_before_write = 0;
    int reply_after_write = 0;
    std::function<void()> after_write;

    std::vector<std::string> get_nodes() {
      mapping_device = this;
      return {"/dev/input/" + node};
    }
    void place_finger(uint32_t, float, float, float, int) {
      taps.push_back(assignment);
    }
    void release_finger(uint32_t) {}
  };
  struct GSubprocess {
    std::string target;
    std::vector<const char *> prior;
  };
  using GSubprocessFlags = int;
  constexpr int G_SUBPROCESS_FLAGS_STDOUT_SILENCE = 1, G_SUBPROCESS_FLAGS_STDERR_SILENCE = 2;
  GSubprocess *g_subprocess_new(int, void *, const char *broker, const char *verb,
                              const char *node, const char *target, std::nullptr_t) {
    assert(std::string_view(broker) == "/usr/libexec/vibeshine/vibepollo-session-exec");
    assert(std::string_view(verb) == "touch-map" && node == mapping_device->node);
    mapping_device->requests.emplace_back(target);
    if (!mapping_device->launch_available) return nullptr;
    return new GSubprocess {target, {}};
  }
  GSubprocess *g_subprocess_newv(const char *const *args, int, void *) {
    auto *process = g_subprocess_new(0, nullptr, args[0], args[1], args[2], args[3], nullptr);
    if (!process) return nullptr;
    for (auto prior = args + 4; *prior; ++prior) process->prior.push_back(*prior);
    return process;
  }
  GSubprocess *g_subprocess_new(int, void *, const char *, const char *, const char *, std::nullptr_t) {
    assert(false && "Unexpected standalone touch mapper");
    return nullptr;
  }
  void g_subprocess_force_exit(GSubprocess *) {}
  void g_object_unref(GSubprocess *process) { delete process; }
  int wait_for_mapping(GSubprocess *process) {
    if (!mapping_device->output_available) return 1;
    if (mapping_device->failure_before_write) return mapping_device->failure_before_write;
""" + ("" if baseline else r"""
    switch (touch_map_choose_assignment(mapping_device->assignment.c_str(), process->target.c_str(),
                                        process->prior.size(), process->prior.data())) {
      case TOUCH_MAP_ALREADY_MAPPED: return 0;
      case TOUCH_MAP_KEEP_ASSIGNMENT: return TOUCH_MAP_ASSIGNMENT_UNCHANGED;
      case TOUCH_MAP_ASSIGNMENT_UNKNOWN: return 1;
      case TOUCH_MAP_WRITE: break;
    }
""") + r"""
    mapping_device->writes.push_back(process->target);
    mapping_device->assignment = process->target;
    if (mapping_device->after_write) mapping_device->after_write();
#ifdef TOUCH_MAP_ASSIGNMENT_WRITTEN
    if (!process->prior.empty() && !mapping_device->reply_after_write) return TOUCH_MAP_ASSIGNMENT_WRITTEN;
#endif
    return mapping_device->reply_after_write;
  }
  struct worker_t;
  struct input_raw_t {
""" + (r"""
    retired_assignments_t retired_touch_assignments;
""" if device_history else "" if baseline else r"""
    managed_assignments_t managed_touch_assignments;
""") + r"""
  };
  struct client_input_raw_t {
    explicit client_input_raw_t(input_raw_t *input): global(input)
""" + (r"""
        , touch_assignments(input->retired_touch_assignments)
""" if device_history else "") + r"""
    {}
    input_raw_t *global;
""" + (r"""
    device_assignments_t touch_assignments;
    std::optional<touch_port_t::physical_connector_t> checked_touch_connector;
""" if device_history else "") + r"""
    std::optional<touchscreen_t> touch {std::in_place};
    bool mapped_managed_touch_output = false;
    std::shared_ptr<worker_t> touch_worker;
  };
  namespace { void inject_touch(client_input_raw_t *, const touch_input_t &); }
""" + worker + r""";
  namespace {
""" + function(touch, "    void inject_touch(client_input_raw_t *raw, const touch_input_t &touch) {") + r"""
  }
""" + function(touch, "  void update(client_input_raw_t *raw,") + r"""
}

struct touch_stream {
  platf::touch::input_raw_t input;
  input::geometry::transport_t geometry;
  input::touch_port_t active {};
  std::optional<platf::touch::client_input_raw_t> client;
  std::unique_ptr<capture> display;
  std::uint64_t generation = 0;

  explicit touch_stream(platf::touch::input_raw_t *host = nullptr):
      client(std::in_place, host ? host : &input) {}

  void open(bool managed, std::string correlated_name = {}, bool hdmi = false) {
    display = std::make_unique<capture>();
    display->card.sysfs_card = managed ? broker_output.sysfs_card : physical_card;
    display->card.presentation_events = managed;
    display->input_output_name = std::move(correlated_name);
    if (managed) {
      display->card.ports = {display->card.replacement, {7, 17, true, "Virtual-1", DRM_MODE_CONNECTOR_VIRTUAL}};
    } else if (hdmi) {
      display->card.ports = {display->card.replacement};
    }
    assert(display->open(true, managed ? "Virtual-1" : hdmi ? "HDMI-A-1" : "DP-1") == 0);
    const auto port = make_port(display.get(), {});
    const platf::input_geometry_snapshot_t snapshot {++generation, 1, true, {}, 0, 0, port.env_width, port.env_height};
    geometry.refresh_from_event(snapshot, active, port, [&] {
      platf::touch::update(&*client, {}, {.eventType = LI_TOUCH_EVENT_CANCEL_ALL});
      assert(!client->touch_worker);
    });
  }
  void reconnect(std::string assignment) {
    client.emplace(&input);
    client->touch->node = "event28";
    client->touch->assignment = std::move(assignment);
  }
  void contact(std::uint8_t type) {
    std::pair coords {800.0f, 400.0f};
    const auto port = monitor_touch_port(active, coords);
    assert(port);
    if (!client->touch_worker) client->touch_worker = std::make_shared<platf::touch::worker_t>(&*client);
    client->touch_worker->process_touch(*port, {.eventType = type, .pointerId = 1, .x = coords.first, .y = coords.second});
  }
  std::string tap() {
    auto &device = *client->touch;
    const auto old_taps = device.taps.size();
    contact(LI_TOUCH_EVENT_DOWN);
    contact(LI_TOUCH_EVENT_UP);
    return device.taps.size() > old_taps ? device.taps.back() : "";
  }
};

void return_to_physical() {
  touch_stream stream;
  stream.open(true);
  assert(stream.tap() == "Virtual-1");
  stream.open(false);
  assert(stream.tap() == "DP-1");
  assert((stream.client->touch->requests == std::vector<std::string> {"Virtual-1", "DP-1"}));
}

void existing_routes() {
  touch_stream physical;
  physical.open(false);
  assert(physical.tap() == "DP-1" && physical.client->touch->requests.empty());
  touch_stream stream;
  stream.open(true);
  assert(stream.tap() == "Virtual-1");
  stream.open(false, "DP-7");
  assert(stream.tap() == "DP-7");
  assert((stream.client->touch->requests == std::vector<std::string> {"Virtual-1", "DP-7"}));
}

void lost_completion() {
  for (int status : {1, 125, -1}) {
    touch_stream stream;
    stream.open(true);
    auto &device = *stream.client->touch;
    device.reply_after_write = status < 0 ? 1 : status;
    if (status < 0) {
      device.after_write = [&] {
        // Model cancellation arriving while the child is reporting the write.
        auto &worker = *stream.client->touch_worker;
        std::lock_guard lock(worker.mutex);
        worker.stopping = true;
      };
    }
    stream.tap();
    assert(device.writes == std::vector<std::string> {"Virtual-1"});
    device.reply_after_write = 0;
    device.after_write = {};
    stream.open(false);
    assert(stream.tap() == "DP-1");
    assert((device.writes == std::vector<std::string> {"Virtual-1", "DP-1"}));
    assert((device.requests == std::vector<std::string> {"Virtual-1", "DP-1"}));
  }
}

void restored_assignment() {
  touch_stream stream;
  touch_stream sibling(&stream.input);
  sibling.client->touch->node = "event29";
  stream.open(true);
  assert(stream.tap() == "Virtual-1");
  stream.reconnect("Virtual-1");
  stream.open(false);
  assert(stream.tap() == "DP-1");
  assert(stream.client->touch->writes == std::vector<std::string> {"DP-1"});
  sibling.open(false);
  assert(sibling.tap() == "DP-1" && sibling.client->touch->requests.empty());
}

void restored_controls() {
  touch_stream stream;
  stream.open(true);
  assert(stream.tap() == "Virtual-1");
  stream.reconnect("DP-1");
  stream.open(false);
  assert(stream.tap() == "DP-1" && stream.client->touch->writes.empty());
  stream.reconnect("Virtual-1");
  stream.open(true);
  assert(stream.tap() == "Virtual-1");
  stream.open(false, "DP-7");
  assert(stream.tap() == "DP-7");
}

void manual_assignment() {
  touch_stream fresh;
  fresh.client->touch->assignment = "HDMI-A-1";
  fresh.open(false);
  assert(fresh.tap() == "HDMI-A-1" && fresh.client->touch->requests.empty());
  touch_stream stream;
  stream.open(true);
  assert(stream.tap() == "Virtual-1");
  stream.reconnect("HDMI-A-1");
  stream.open(false);
  assert(stream.tap() == "HDMI-A-1" && stream.client->touch->writes.empty());
  mapping_clock += 5100ms;
  assert(stream.tap() == "HDMI-A-1" && stream.client->touch->writes.empty());
  assert((stream.client->touch->requests == std::vector<std::string> {"DP-1", "DP-1"}));
}

void prewrite_failure() {
  for (const auto *assignment : {"DP-1", "HDMI-A-1"}) {
    touch_stream stream;
    auto &device = *stream.client->touch;
    device.assignment = assignment;
    device.output_available = false;
    stream.open(true);
    assert(stream.tap() == assignment && device.writes.empty());
    stream.open(false);
    device.output_available = true;
    assert(stream.tap() == assignment && device.writes.empty());
  }
}

void failed_physical_transition(bool move_after_retry) {
  touch_stream stream;
  stream.open(true);
  assert(stream.tap() == "Virtual-1");
  stream.open(false);
  auto &device = *stream.client->touch;
  device.output_available = false;
  if (move_after_retry) {
    stream.contact(LI_TOUCH_EVENT_DOWN);
    assert(device.taps.size() == 1);
  } else {
    assert(stream.tap().empty());
  }
  device.output_available = true;
  if (!move_after_retry) assert(stream.tap().empty());
  mapping_clock += 5100ms;
  if (move_after_retry) {
    stream.contact(LI_TOUCH_EVENT_MOVE);
    stream.contact(LI_TOUCH_EVENT_UP);
    assert(device.taps.size() == 1);
  }
  assert(stream.tap() == "DP-1");
  assert((device.requests == std::vector<std::string> {"Virtual-1", "DP-1", "DP-1"}));
}

void already_physical() {
  touch_stream stream;
  stream.open(true);
  assert(stream.tap() == "Virtual-1");
  stream.open(false);
  assert(stream.tap() == "DP-1");
  stream.client->touch->output_available = false;
  mapping_clock += 5100ms;
  assert(stream.tap() == "DP-1");
  assert((stream.client->touch->requests == std::vector<std::string> {"Virtual-1", "DP-1", "DP-1"}));
}

void duplicate_connector(const std::filesystem::path &drm_class, bool remove_duplicate) {
  touch_stream stream;
  stream.open(true);
  assert(stream.tap() == "Virtual-1");
  const auto duplicate = drm_class / "card1-DP-1";
  std::filesystem::create_directory(duplicate);
  std::ofstream(duplicate / "status") << "disconnected\n";
  stream.open(false);
  assert(!session_kwin_capture::unique_drm_connector("DP-1"));
  assert(stream.tap().empty() && stream.client->touch->requests.size() == 1);
  if (!remove_duplicate) {
    touch_stream fresh;
    fresh.open(false);
    assert(fresh.tap() == "DP-1" && fresh.client->touch->requests.empty());
    stream.open(false, "DP-7");
    assert(stream.tap() == "DP-7");
  }
  std::filesystem::remove(duplicate / "status");
  std::filesystem::remove(duplicate);
  if (remove_duplicate) {
    const auto selected = physical_card / "card0-DP-1";
    assert(session_kwin_capture::unique_drm_connector("DP-1") == selected);
    assert(stream.display->frame() == capture_e::ok);
    mapping_clock += 5100ms;
    assert(stream.tap() == "DP-1");
    assert((stream.client->touch->requests == std::vector<std::string> {"Virtual-1", "DP-1"}));
  }
}

void second_physical_switch() {
  touch_stream stream;
  auto &device = *stream.client->touch;
  device.assignment = "HDMI-A-1";
  stream.open(true);
  assert(stream.tap() == "Virtual-1");
  stream.open(false);
  assert(stream.tap() == "DP-1");
  stream.open(false, {}, true);
  assert(stream.tap() == "HDMI-A-1");
  mapping_clock += 5100ms;
  assert(stream.tap() == "HDMI-A-1");
  stream.open(false, {}, true);
  assert(stream.tap() == "HDMI-A-1");
  assert((device.writes == std::vector<std::string> {"Virtual-1", "DP-1", "HDMI-A-1"}));
}

void manual_physical_control() {
  touch_stream stream;
  auto &device = *stream.client->touch;
  stream.open(true);
  assert(stream.tap() == "Virtual-1");
  device.assignment = "DP-1";
  stream.open(false);
  assert(stream.tap() == "DP-1");
  stream.open(false, {}, true);
  assert(stream.tap() == "DP-1");
  assert(device.writes == std::vector<std::string> {"Virtual-1"});
}

void second_physical_failure() {
  touch_stream stream;
  auto &device = *stream.client->touch;
  stream.open(true);
  assert(stream.tap() == "Virtual-1");
  stream.open(false);
  assert(stream.tap() == "DP-1");
  stream.open(false, {}, true);
  device.output_available = false;
  assert(stream.tap().empty());
  device.output_available = true;
  assert(stream.tap().empty());
  mapping_clock += 5100ms;
  assert(stream.tap() == "HDMI-A-1");
}

void managed_no_write(bool unsupported, bool manual) {
  touch_stream stream;
  auto &device = *stream.client->touch;
  if (manual) device.assignment = "Virtual-1";
  device.launch_available = unsupported;
  device.failure_before_write = unsupported ? 3 : 0;
  stream.open(true);
  stream.tap();
  stream.open(false);
  if (manual) {
    device.launch_available = true;
    device.failure_before_write = 0;
  }
  assert(stream.tap() == (manual ? "Virtual-1" : "DP-1"));
  mapping_clock += 5100ms;
  assert(stream.tap() == (manual ? "Virtual-1" : "DP-1"));
  assert(device.writes.empty() && device.requests == std::vector<std::string> {"Virtual-1"});
}

void later_managed_launch() {
  touch_stream stream;
  auto &device = *stream.client->touch;
  stream.open(true);
  device.launch_available = false;
  assert(stream.tap() == "DP-1");
  device.launch_available = true;
  mapping_clock += 5100ms;
  assert(stream.tap() == "Virtual-1");
  stream.open(false);
  assert(stream.tap() == "DP-1");
  assert((device.writes == std::vector<std::string> {"Virtual-1", "DP-1"}));
}

void restore_empty_assignment(bool manual) {
  touch_stream stream;
  auto &device = *stream.client->touch;
  stream.open(true);
  assert(stream.tap() == "Virtual-1");
  stream.open(false);
  assert(stream.tap() == "DP-1");
  device.assignment = manual ? "HDMI-A-1" : "";
  const std::string expected = manual ? "HDMI-A-1" : "DP-1";
  mapping_clock += 5100ms;
  assert(stream.tap() == expected);
  mapping_clock += 5100ms;
  assert(stream.tap() == expected);
  assert(device.writes.size() == (manual ? 2 : 3));
}

void independent_sibling(const std::filesystem::path &drm_class, bool manual, bool ambiguous) {
  touch_stream primary;
  touch_stream sibling(&primary.input);
  auto &device = *sibling.client->touch;
  device.node = "event28";
  device.assignment = manual ? "Virtual-1" : "DP-1";
  primary.open(true);
  assert(primary.tap() == "Virtual-1");
  if (ambiguous) std::filesystem::create_directory(drm_class / "card1-DP-1");
  device.output_available = manual || ambiguous;
  sibling.open(false);
  const std::string expected = manual ? "Virtual-1" : "DP-1";
  assert(sibling.tap() == expected);
  mapping_clock += 5100ms;
  assert(sibling.tap() == expected);
  assert(device.requests.empty() && device.writes.empty());
  if (ambiguous) std::filesystem::remove(drm_class / "card1-DP-1");
}

void reset_physical_worker(bool reopen, bool different_connector) {
  touch_stream stream;
  auto &device = *stream.client->touch;
  stream.open(true);
  assert(stream.tap() == "Virtual-1");
  stream.open(false);
  assert(stream.tap() == "DP-1");
  device.output_available = false;
  if (reopen) {
    stream.open(false, {}, different_connector);
  } else {
    platf::touch::update(&*stream.client, {}, {.eventType = LI_TOUCH_EVENT_CANCEL_ALL});
  }
  const std::string expected = different_connector ? "" : "DP-1";
  assert(stream.tap() == expected);
  mapping_clock += 5100ms;
  assert(stream.tap() == expected);
}

void connector_identity() {
  touch_stream stream;
  stream.open(true);
  assert(stream.tap() == "Virtual-1");
  stream.open(false);
  const auto selected = physical_card / "card0-DP-1";
  std::ofstream(selected / "connector_id") << "18\n";
  assert(stream.tap().empty() && stream.client->touch->requests.size() == 1);
  std::ofstream(selected / "connector_id") << "17\n";
  std::ofstream(selected / "status") << "disconnected\n";
  mapping_clock += 5100ms;
  assert(stream.tap().empty() && stream.client->touch->requests.size() == 1);
  std::ofstream(selected / "status") << "connected\n";
  mapping_clock += 5100ms;
  assert(stream.tap() == "DP-1");
}

int main(int argc, char **argv) {
  const auto drm_class = sysfs / "class/drm";
  std::filesystem::create_directories(drm_class);
  for (const auto &connector : {broker_output.sysfs_card / "card2-Virtual-1", physical_card / "card0-DP-1"}) {
    std::filesystem::create_directories(connector);
    std::filesystem::create_symlink(connector, drm_class / connector.filename());
    std::ofstream(connector / "connector_id") << "17\n";
    std::ofstream(connector / "status") << "connected\n";
  }
  const auto hdmi = physical_card / "card0-HDMI-A-1";
  std::filesystem::create_directory(hdmi);
  std::filesystem::create_symlink(hdmi, drm_class / hdmi.filename());
  std::ofstream(hdmi / "connector_id") << "18\n";
  std::ofstream(hdmi / "status") << "connected\n";
  unsetenv("WAYLAND_DISPLAY");
  setenv("VIBEPOLLO_MACHINE_HOST", "1", 1);
  setenv("VIBEPOLLO_SESSION_BACKEND", "kwin", 1);
  const std::string_view test = argc == 2 ? argv[1] : "all";
  const std::pair<std::string_view, std::function<void()>> routes[] = {
    {"switch", return_to_physical},
    {"control", existing_routes},
    {"lost-completion", lost_completion},
    {"restored", restored_assignment},
    {"restored-controls", restored_controls},
    {"manual", manual_assignment},
    {"prewrite", prewrite_failure},
    {"physical-fails", [] { failed_physical_transition(false); }},
    {"orphan-move", [] { failed_physical_transition(true); }},
    {"already-physical", already_physical},
    {"duplicate-removed", [&] { duplicate_connector(drm_class, true); }},
    {"ambiguous", [&] { duplicate_connector(drm_class, false); }},
    {"connector-identity", connector_identity},
    {"second-physical", second_physical_switch},
    {"manual-physical", manual_physical_control},
    {"second-physical-failure", second_physical_failure},
    {"no-child", [] { managed_no_write(false, false); }},
    {"unsupported", [] { managed_no_write(true, false); }},
    {"no-child-manual", [] { managed_no_write(false, true); }},
    {"unsupported-manual", [] { managed_no_write(true, true); }},
    {"later-managed-launch", later_managed_launch},
    {"restore-empty", [] { restore_empty_assignment(false); }},
    {"preserve-manual", [] { restore_empty_assignment(true); }},
    {"sibling-manual", [&] { independent_sibling(drm_class, true, false); }},
    {"sibling-ambiguous", [&] { independent_sibling(drm_class, false, true); }},
    {"sibling-failure", [&] { independent_sibling(drm_class, false, false); }},
    {"cancel-physical", [] { reset_physical_worker(false, false); }},
    {"reopen-physical", [] { reset_physical_worker(true, false); }},
    {"changed-physical", [] { reset_physical_worker(true, true); }},
  };
  for (const auto &[name, test_route] : routes) {
    if (test == name || test == "all") test_route();
    if (test == name) return 0;
  }
  assert(test == "all");
  capture lost; lost.card.ports = {lost.card.replacement};
  assert(lost.open(true) == -1);
  capture mirrored; mirrored.card.ports.push_back(mirrored.card.replacement);
  assert(mirrored.open(true) == 0 && mirrored.connector_id == mirrored.card.original.connector_id);
  auto check_private_connector = [](const std::filesystem::path &card, unsigned id, bool events, bool recognized,
                                    bool owns_geometry, std::string_view touch_output, const std::string &correlated_output = "") {
    capture managed;
    managed.card.sysfs_card = card;
    managed.card.presentation_events = events;
    managed.input_output_name = correlated_output;
    // The clone on the same CRTC precedes the selected broker output.
    managed.card.ports = {managed.card.replacement, {7, id, true, broker_output.name, DRM_MODE_CONNECTOR_VIRTUAL}};
    assert(managed.open(true, broker_output.name) == 0 && managed.connector_id == id);
    assert(managed.managed_capture_source == (recognized ? std::optional {broker_output} : std::nullopt));
    assert(managed.input_geometry_owner.load() == (owns_geometry ? linux_private_display::pending_retirement : nullptr));
    const auto port = make_port(&managed, {});
    assert(port.output_name == touch_output);
    assert(!port.env_logical_width && !port.env_logical_height && port.scalar_tpcoords == 1.0f);
    platf::touch::mapping_retry_t retry;
    assert(retry.begin(port.output_name, std::getenv("VIBEPOLLO_MACHINE_HOST") != nullptr, {}) ==
           (!touch_output.empty() && std::getenv("VIBEPOLLO_MACHINE_HOST") != nullptr));
  };
  auto &retirement = linux_private_display::pending_retirement;
  retirement = std::make_shared<linux_private_display::encoded_frame_gate_t>(broker_output, false);
  check_private_connector(broker_output.sysfs_card, 17, true, true, true, "Virtual-1");
  check_private_connector(broker_output.sysfs_card, 17, true, true, true, "Virtual-7", "Virtual-7");
  check_private_connector(broker_output.sysfs_card.parent_path() / "card0", 17, true, false, false, "");
  check_private_connector(broker_output.sysfs_card, 19, true, false, false, "");
  check_private_connector(broker_output.sysfs_card, 17, false, false, false, "");
  retirement->cancel();
  check_private_connector(broker_output.sysfs_card, 17, true, true, false, "Virtual-1");
  const auto duplicate = drm_class / "card0-Virtual-1";
  std::filesystem::create_directory(duplicate);
  check_private_connector(broker_output.sysfs_card, 17, true, true, false, "");
  std::filesystem::remove(duplicate);
  setenv("VIBEPOLLO_SESSION_BACKEND", "hyprland-kms", 1);
  check_private_connector(broker_output.sysfs_card, 17, true, true, false, "");
  unsetenv("VIBEPOLLO_MACHINE_HOST");
  setenv("VIBEPOLLO_SESSION_BACKEND", "kwin", 1);
  check_private_connector(broker_output.sysfs_card, 17, true, true, false, "");

  for (bool atomic : {true, false}) {
    for (bool event : {true, false}) {
      capture live; live.card.atomic = atomic; live.pending_exported_frame = event;
      assert(live.open(true) == 0 && live.frame() == capture_e::ok);
      assert(live.card.live_reads == 1 && live.card.encoder_reads == !atomic);
      assert(live.card.frame_reads == !event);
      if (event) live.card.route = 8;
      else live.card.reroute_at_sample = true;
      assert(live.frame() == capture_e::reinit);
      live.card.reroute_at_sample = false; live.card.route = 7; live.card.connected = false;
      assert(live.frame() == capture_e::reinit);
    }
  }
  plane_crtc = 8;
  assert(mirrored.frame() == capture_e::reinit && mirrored.card.frame_reads == 0);
  plane_crtc = 7;
  capture normal; normal.card.ports = {normal.card.replacement};
  assert(normal.open(false) == 0 && normal.frame() == capture_e::ok && normal.card.live_reads == 0);
}
"""
with tempfile.TemporaryDirectory() as work:
    cpp, binary = Path(work) / "route.cpp", Path(work) / "route"
    cpp.write_text(program)
    subprocess.run([sys.argv[2], "-std=c++20", "-pthread", "-I", str(root), cpp, "-o", binary], check=True)
    subprocess.run([binary, *sys.argv[3:]], cwd=work, check=True)
    print(f"KMS connector routing assertions passed ({', '.join(sys.argv[3:]) or 'all'})")
