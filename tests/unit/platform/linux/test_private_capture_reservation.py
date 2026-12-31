"""Exercise reservation and rollback with KScreen temporarily losing a two-GPU connector."""
from pathlib import Path
import subprocess
import sys
import tempfile

root = Path(sys.argv[1])
private = (root / "src/platform/linux/private_display.cpp").read_text()
backend = (root / "src/platform/linux/display_backend.cpp").read_text()


def section(source, start, end):
    begin = source.index(start)
    return source[begin:source.index(end, begin)]


reservation = section(private, "    struct reservation_t {", "    struct pending_retirement_t {")
dummy_activation = section(private, "    bool same_disabled_dummy(", "    void discard_encoded_retirement(")
retire = section(private, "  static bool retire_reservation(", "  bool remote_apply_composed_topology(")
reject = section(private, "  bool release_rejected_preparation(", "  bool preserve_physical_for_encoded_owner(")
restore = private[private.index("  static bool revert_locked("):]
reservation_plan = section(restore, "    std::set<std::string> reserved_outputs;", "    if (!load_snapshot_if_needed(manager))")
lookup = section(private, "    std::string connector_sysfs_path(", "    bool connector_is_connected(")
reserve = section(private, "    std::optional<std::string> reserve_output(", "  }  // namespace")
prepare = section(private, "      const auto previous = manager.reservations.find(identity);",
                  "        result.active = true;")
rollback = section(backend, "  void prepared_display_t::rollback(", "  const backend_t &backend()")
program = r"""
#include "src/platform/linux/private_display_capture_policy.h"
#include "src/platform/linux/kmsgrab_managed_connector.h"
#include "src/platform/linux/private_display_restore_policy.h"
#include "src/display_target_lease.h"
#include <cassert>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <iostream>
#include <set>
using namespace platf;
using json = int;
#define BOOST_LOG(level) std::cerr
#define SUNSHINE_BUILD_DRM 1
std::filesystem::path drm_class_fixture;
namespace platf::linux_private_display::restore_policy {
// Both scanouts keep their mode. Only frame delivery changes on disable.
bool retirement_survivor_ready(int, int, auto frame) { return frame(); }
}
namespace restore_policy = platf::linux_private_display::restore_policy;
"""
program += reservation
program += r"""
struct state_t {
  std::mutex mutex;
  std::vector<composed_scanout_t> composed_scanouts;
  std::atomic<std::uint64_t> cleanup_generation {0};
  std::optional<std::uint64_t> whole_desktop_restore_generation;
  struct guard_t { struct { std::string name; } source; };
  struct retirement_t { guard_t *gate; };
  std::atomic<retirement_t *> protected_retirement {nullptr};
  std::map<std::string, reservation_t> reservations;
  linux_private_display_capture::reserved_connector_t reserved_capture;
  std::set<std::string> newly_connected_reservations;
  std::optional<int> snapshot;
};
state_t &state() { static state_t manager; return manager; }
bool published = true;
bool dummy_on = true, lose_frame = false;
std::map<std::string, std::string> identities {{"DP-1", "original"}};
auto physical_connector_identities(int) { return identities; }
int reads, fail_read;
std::optional<int> query_configuration() {
  if (++reads == fail_read) return std::nullopt;
  return 1;
}
const int *find_output(const int &config, const std::string &name) {
  static const int peer = 2;
  if (name == "Virtual-2") return &peer;
  return published && name == "DP-1" ? &config : nullptr;
}
bool connected(int) { return true; }
bool enabled(int output) { return output == 2 || dummy_on; }
bool process_shutdown_preserve_requested() { return false; }
std::string client_reservation_identity(const std::string &client) { return client; }
void discard_encoded_retirement() {}
void remember_scale(state_t &, const std::string &, const int *) {}
bool reserved_connector_verified_disconnected(const auto &) { std::abort(); }
bool disconnect_reserved_output(const auto &) { std::abort(); }
bool preserve_physical_for_encoded_owner(const std::string &) { return false; }
std::vector<std::string> capture_output_names() { return {"Virtual-2"}; }
bool has_retirement_frame(int, const auto &) { return !lose_frame || dummy_on; }
bool execute_configuration(const std::vector<std::string> &args, const char *) {
  assert(args == std::vector<std::string>{"output.DP-1.disable"});
  dummy_on = false;
  return true;
}
bool wait_for_configuration(auto check) { return check(1); }
bool reactivate_retired_outputs(int, const std::set<std::string> &outputs) {
  assert(outputs == std::set<std::string>{"DP-1"});
  dummy_on = true;
  return true;
}
bool snapshot_configuration_if_needed(state_t &, int) { std::abort(); }
bool connect_managed_output(const std::string &) { std::abort(); }
bool wait_for_output_publication(const std::string &) { std::abort(); }
namespace linux_display {
bool hyprland_kms_session() { return false; }
}
std::vector<std::string> discover_managed_outputs() { return {}; }
namespace config {
struct video_t {
  enum class virtual_display_layout_e { exclusive };
  virtual_display_layout_e virtual_display_layout {virtual_display_layout_e::exclusive};
  struct { std::vector<std::string> virtual_display_outputs {"DP-1"}; } dd;
  std::string capture;
} video;
}
constexpr auto output_verification_timeout = std::chrono::seconds(3);
bool stale_crtc {};
bool capture_output_available(const std::string &, const std::optional<std::string> &, std::chrono::steady_clock::time_point) {
  return stale_crtc;
}
struct result_t { std::string error; bool reused_private_capture {}; };
"""
program += lookup.replace('"/sys/class/drm"', "drm_class_fixture") + dummy_activation + reserve + retire + reject
program += r"""
bool plan_unplugs(state_t &manager, std::set<std::string> &expected) {
  auto current = query_configuration();
""" + reservation_plan + r"""
  expected = reserved_outputs;
  return true;
}
bool prepare(state_t &manager, const std::string &identity, std::string &target, bool &reused) {
  struct {
    std::uint32_t id {47};
    std::optional<config::video_t::virtual_display_layout_e> virtual_display_layout_override;
    std::optional<std::string> exclusive_private_capture;
    bool virtual_display_failed {};
  } session;
  result_t result;
  bool no_active_sessions = true, shared = false;
  reads = 0;
"""
program += prepare + r"""
    target = session.exclusive_private_capture.value_or("");
    reused = result.reused_private_capture;
    return true;
  }
  return false;
}
int immediate, scheduled;
int token_rollbacks, token_releases;
namespace platf::linux_private_display {
  void restore_after_failed_preparation() { ++scheduled; }
}
namespace remote_display_topology {
  struct coordinator_t {
    bool rollback_normal_game_identity(const std::string &, std::uint64_t) { ++token_rollbacks; return true; }
    void release_normal_game_identity(const std::string &, std::uint64_t token) {
      assert(token == 48);
      ++token_releases;
    }
  };
  coordinator_t &instance() { static coordinator_t coordinator; return coordinator; }
}
struct backend_t { void revert() const { ++immediate; } };
const backend_t &backend();
struct prepared_display_t { bool owns_output, reused_private_capture; void rollback(bool) const; };
"""
transport = (root / "src/nvhttp.cpp").read_text()
program += section(transport, "    void rollback_new_linux_display_identity(", "    linux_normal_identity_result_e reserve_linux_normal_display_identity(")
program += rollback + r"""
const backend_t &backend() { static backend_t instance; return instance; }
int main(int, char **argv) {
  drm_class_fixture = argv[1];
  auto status = [](int card, const char *value) {
    auto path = drm_class_fixture / ("card" + std::to_string(card) + "-DP-1");
    std::filesystem::create_directories(path);
    std::ofstream(path / "status") << value;
  };
  auto &manager = state();
  std::string target;
  bool reused {};
  status(0, "connected"); status(1, "disconnected");
  assert(prepare(manager, "owner", target, reused) && target == "card0:DP-1" && !reused);
  status(0, "disconnected");
  published = false;
  assert(!prepare(manager, "owner", target, reused));
  assert(manager.reservations.at("owner").name == "DP-1");
  published = true;
  fail_read = 2; // KScreen confirms the reservation, then its validation query fails.
  assert(!prepare(manager, "owner", target, reused));
  assert(manager.reservations.contains("owner"));
  fail_read = 0;
  status(1, "connected");
  stale_crtc = true;
  assert(!prepare(manager, "owner", target, reused));
  assert(manager.reservations.contains("owner"));
  status(0, "unknown");
  assert(prepare(manager, "owner", target, reused) && target == "card0:DP-1" && reused);
  stale_crtc = false;
  assert(!prepare(manager, "owner", target, reused));
  status(0, "connected");
  assert(prepare(manager, "owner", target, reused) && target == "card0:DP-1" && reused);
  prepared_display_t{true, reused}.rollback(true);
  assert(immediate == 0 && scheduled == 1);

  // Reusing this reservation in another capture mode also preserves its prior owner on abort.
  config::video.capture = "x11";
  assert(prepare(manager, "owner", target, reused) && target.empty() && reused);
  prepared_display_t{true, reused}.rollback(true);
  assert(immediate == 0 && scheduled == 2);
  config::video.capture.clear();

  manager.reservations.clear(); // Real release ends the old pin.
  status(0, "disconnected");
  fail_read = 2;
  assert(!prepare(manager, "fresh", target, reused));
  assert(manager.reservations.at("fresh").cleanup_pending);
  fail_read = 0;
  assert(prepare(manager, "fresh", target, reused) && target == "card1:DP-1" && !reused);
  prepared_display_t{true, reused}.rollback(true);
  prepared_display_t{true, true}.rollback(false);
  prepared_display_t{false, false}.rollback(true);
  assert(immediate == 2 && scheduled == 2);
  // An RTSP token created for an existing WebRTC reservation can be retired independently.
  rollback_new_linux_display_identity("owner", 47, true);
  assert(token_rollbacks == 1 && token_releases == 0);
  rollback_new_linux_display_identity("owner", 48, false);
  assert(token_rollbacks == 1 && token_releases == 1);

  // Only the launch that obtained a new slot can release it on rejection.
  assert(release_rejected_preparation("fresh", 46) && manager.reservations.contains("fresh"));
  assert(release_rejected_preparation("fresh", 47) && manager.reservations.empty());
  dummy_on = false;
  assert(reserve_output(manager, "monitor", false, false) == "DP-1");
  assert(prepare(manager, "monitor", target, reused));
  assert(release_rejected_preparation("monitor", 47));
  assert(!manager.reservations.at("monitor").cleanup_pending);

  // Losing EDID during activation must not forget that this dummy was off.
  identities.clear();
  note_dummy_activation(manager, 1, "DP-1");
  dummy_on = true;
  manager.composed_scanouts.push_back({"Virtual-2", 2, std::nullopt, true});
  auto release = [&] { return retire_reservation(manager, manager.reservations.find("monitor")); };
  identities["DP-1"] = "replacement";
  assert(!release() && dummy_on);
  identities["DP-1"] = "original";
  manager.reservations.emplace("mirror", manager.reservations.at("monitor"));
  assert(retire_reservation(manager, manager.reservations.find("mirror")) && dummy_on);
  lose_frame = true;
  assert(!release() && dummy_on && manager.reservations.contains("monitor"));
  lose_frame = false;
  assert(release() && !dummy_on);

  // A superseding client can take over the only transferred slot without
  // turning off the scanout that still protects the desktop.
  assert(reserve_output(manager, "monitor", false, false) == "DP-1");
  note_dummy_activation(manager, 1, "DP-1");
  dummy_on = true;
  manager.whole_desktop_restore_generation = 0;
  assert(release() && manager.reservations.at("monitor").cleanup_pending);
  std::set<std::string> unplugs;
  assert(plan_unplugs(manager, unplugs) && unplugs.empty());
  identities.clear();
  assert(!plan_unplugs(manager, unplugs));
  identities["DP-1"] = "original";
  manager.reservations.emplace("virtual", reservation_t{
    "Virtual-1", kms::managed_connector_t{"card0", "Virtual-1", 1}});
  assert(plan_unplugs(manager, unplugs) && unplugs == std::set<std::string>{"Virtual-1"});
  manager.reservations.erase("virtual");
  ++manager.cleanup_generation;
  assert(prepare(manager, "successor", target, reused));
  assert(dummy_on && !manager.reservations.contains("monitor"));
  assert(!manager.reservations.at("successor").cleanup_pending);
}
"""
with tempfile.TemporaryDirectory() as scratch:
    work = Path(scratch)
    cpp, exe = work / "reservation.cpp", work / "reservation"
    cpp.write_text(program)
    subprocess.run([sys.argv[2], "-std=c++20", "-I", str(root), cpp, "-o", exe], check=True)
    subprocess.run([exe, work], check=True)
