/**
 * @file src/platform/linux/private_display.cpp
 * @brief Private streaming output management for Linux/KWin.
 */

#include "private_display.h"
#include "session_kwin_connector.h"
#include "session_backend.h"
#include "private_display_capacity.h"
#include "private_display_capture_policy.h"
#ifdef SUNSHINE_BUILD_DRM
  #include "kmsgrab.h"
#endif
#include "display_restore_capture.h"

#include "display_helper_process.h"
#include "display_power.h"
#include "display_restore_dispatcher.h"
#include "hdr_policy.h"
#include "kmsgrab_framebuffer.h"
#include "kmsgrab_managed_connector.h"
#include "private_display_cleanup_policy.h"
#include "private_display_configuration_policy.h"
#include "private_display_diagnostic_policy.h"
#include "private_display_emergency_policy.h"
#include "private_display_encoded_frame.h"
#include "private_display_input_geometry.h"
#include "private_display_handoff_policy.h"
#include "private_display_recovery_policy.h"
#include "private_display_mode_client.h"
#include "private_display_mode_policy.h"
#include "private_display_restore_policy.h"
#include "private_display_restore_transaction.h"
#include "private_display_resume_policy.h"
#include "private_display_snapshot_policy.h"
#include "src/config.h"
#include "src/display_device.h"
#include "src/framegen_policy.h"
#include "src/logging.h"
#include "src/nvhttp.h"
#include "src/platform/common.h"
#include "src/process.h"
#include "src/remote_display_topology.h"
#include "src/rtsp.h"
#include "src/session_display_policy.h"
#include "src/state_storage.h"
#include "src/stream.h"
#include "src/virtual_display_scale.h"

#include <algorithm>
#include <limits>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <display_device/json.h>
#include <filesystem>
#include <fstream>
#include <gio/gio.h>
#include <map>
#include <mutex>
#include <nlohmann/json.hpp>
#include <set>
#include <shared_mutex>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <virtual_display/driver/linux_control_client.h>

namespace platf::linux_private_display {
  namespace {
    using json = nlohmann::json;

    constexpr auto output_publication_timeout = std::chrono::seconds {3};
    constexpr auto output_verification_timeout = std::chrono::seconds {3};
    constexpr auto helper_reply_timeout = std::chrono::seconds {10};
    constexpr auto connector_reply_timeout = std::chrono::seconds {8};
    constexpr auto restore_operation_timeout = std::chrono::seconds {30};
    static_assert(std::atomic_bool::is_always_lock_free);
    std::atomic_bool preserve_for_process_shutdown {false};
    std::atomic_bool helper_completion_unknown {false};
    std::shared_mutex topology_mutation_gate;

    using command_result_t = helper_process::result_t;

    struct restore_context_t {
      std::chrono::steady_clock::time_point deadline;
      std::function<bool()> valid;
    };
    thread_local const restore_context_t *restore_context = nullptr;

    bool restore_allowed() {
      return !helper_completion_unknown.load(std::memory_order_acquire) &&
             (!restore_context ||
              (std::chrono::steady_clock::now() < restore_context->deadline && restore_context->valid()));
    }

    std::vector<std::string> capture_output_names() {
      auto deadline = std::chrono::steady_clock::now() + output_verification_timeout;
      if (restore_context) deadline = std::min(deadline, restore_context->deadline);
      return platf::display_names_for_restore(platf::mem_type_e::unknown, deadline, [] {
        return !process_shutdown_preserve_requested() && restore_allowed();
      });
    }

    bool helper_budget_available(std::chrono::steady_clock::duration budget) {
      return restore_allowed() && (!restore_context ||
             restore_context->deadline - std::chrono::steady_clock::now() >= budget);
    }

    struct reservation_t {
      std::string name;
      // Keep the card and DRM connector object acquired by this reservation,
      // including while the output is unpublished or shared with another client.
      std::optional<kms::managed_connector_t> managed_connector;
      std::optional<std::string> disabled_dummy_identity;
      bool enabled_dummy_for_session {false};
      bool cleanup_pending {false};
      std::optional<std::uint32_t> prepared_by;

      bool matches_capture_target(const std::string &target) const {
        return target == name || (managed_connector && target == managed_connector->sysfs_card.filename().string() + ':' + name);
      }

      bool still_present() const {
        return !managed_connector || kms::find_managed_connector(name) == managed_connector;
      }
    };

    struct composed_scanout_t {
      std::string name;
      json mode;
      std::optional<kms::managed_connector_t> managed_connector;
      bool owned_client;
    };

    struct pending_retirement_t {
      std::shared_ptr<encoded_frame_gate_t> gate;
      std::string identity;
      // Only outputs lit before this transaction can be disabled after proof.
      json before, prepared;
      std::map<std::string, std::string> physical_ids;
      std::set<std::string> physical;
      std::map<std::string, kms::managed_connector_t> unused_managed;
      int fps;

      std::set<std::string> retiring_outputs() const {
        auto names = physical;
        for (const auto &[name, connector] : unused_managed) names.insert(name);
        return names;
      }
    };

    struct state_t {
      std::mutex mutex;
      std::optional<json> snapshot;
      // The latest verified physical geometry left by a temporary restore guard.
      std::optional<recovery_policy::staged_layout_t<json>> staged_layout;
      bool snapshot_loaded {false};
      bool snapshot_legacy_record {false};
      bool snapshot_greeter_handoff {false};
      std::map<std::string, std::string> snapshot_physical_identities;
      std::map<std::string, reservation_t> reservations;
      std::vector<composed_scanout_t> composed_scanouts;
      std::optional<std::uint64_t> whole_desktop_restore_generation;
      linux_private_display_capture::reserved_connector_t reserved_capture;
      std::map<std::string, double> retained_scales;
      std::set<std::string> newly_connected_reservations;
      // KDE's idle screen-off reconfigures every GPU. On NVIDIA it wedged GSP
      // while only a retained private output was lit and no client remained,
      // so a layout without lit physical screens keeps this during the idle
      // retention period and any scheduled restore attempts.
      std::shared_ptr<void> retained_screen_hold;
      std::atomic<std::uint64_t> cleanup_generation {0};
      std::atomic<std::uint64_t> reset_generation {0};
      std::atomic<std::shared_ptr<pending_retirement_t>> pending_retirement;
      std::atomic<std::shared_ptr<pending_retirement_t>> protected_retirement;
      std::uint64_t next_retirement_generation = 0; // Under manager.mutex.
      restore_dispatcher_t retirement_dispatcher;
      // Destroy/join the worker before its snapshot, generation and mutex.
      restore_dispatcher_t restore_dispatcher {[] {
        BOOST_LOG(error) << "Linux display helper: asynchronous restore failed with an exception.";
      }};
      std::mutex recovery_monitor_mutex;
      std::jthread recovery_monitor;
      bool recovery_monitor_stopping {false};
    };

    state_t &state() {
      static state_t value;
      return value;
    }

    bool broker_socket_ready() {
      struct stat attributes {};
      return lstat("/run/vibeshine/vkms-control.sock", &attributes) == 0 &&
             S_ISSOCK(attributes.st_mode) && attributes.st_uid == 0 &&
             (attributes.st_mode & 0007) == 0;
    }

    bool broker_set_connected(const std::string &output_name, const bool connected) {
      auto target_mutation = display_target::leases().begin_mutation();
      if (!target_mutation) return false;
      if (linux_display::hyprland_kms_session()) return false;
      // The control client waits longer than the broker's mutation/stop bound.
      // Reserve that entire interval rather than shortening its safe drain.
      if (!helper_budget_available(connector_reply_timeout)) return false;
      const auto producer_mutation = display_power::acquire_broker_mutation();
      if (!producer_mutation) return false;
      static const virtual_display::driver::LinuxControlClient client;
      const auto result = client.set_connector(output_name, connected);
      if (!result.ok()) {
        target_mutation.completion_unknown();
        display_power::broker_mutation_completion_unknown(producer_mutation);
        BOOST_LOG(error) << "Linux private display: broker rejected "
                         << (connected ? "connect" : "disconnect") << " for " << output_name
                         << ": " << virtual_display::driver::to_string(result.status)
                         << (result.detail.empty() ? std::string {} : " (" + result.detail + ")");
        return false;
      }
      return true;
    }

    std::optional<std::string> doctor_path() {
      auto *path = g_find_program_in_path("kscreen-doctor");
      if (!path) {
        return std::nullopt;
      }
      std::string result {path};
      g_free(path);
      return result;
    }

    command_result_t run_doctor(const std::vector<std::string> &arguments, const bool mutating = false) {
      command_result_t result;
      auto target_mutation = mutating ? display_target::leases().begin_mutation() : display_target::registry_t::mutation_t {};
      if (mutating && !target_mutation) { result.stderr_text = "Exact target borrowers still hold display leases."; return result; }
      if (linux_display::hyprland_kms_session()) {
        result.stderr_text = "KScreen operations are unsupported by the Hyprland KMS backend";
        return result;
      }
      if (!helper_budget_available(helper_reply_timeout)) {
        result.stderr_text = "display helper fenced, restore superseded, or insufficient reply budget";
        return result;
      }
      const auto executable = doctor_path();
      if (!executable) {
        result.stderr_text = "kscreen-doctor was not found in PATH";
        return result;
      }

      std::vector<std::string> owned_argv;
      owned_argv.reserve(arguments.size() + 2);
      if (std::getenv("VIBEPOLLO_MACHINE_HOST")) {
        owned_argv.emplace_back("/usr/libexec/vibeshine/vibepollo-session-exec");
        owned_argv.emplace_back(arguments.size() == 1 && arguments.front() == "-j" ? "display-query" : "display-apply");
      } else {
        owned_argv.push_back(*executable);
      }
      if (!std::getenv("VIBEPOLLO_MACHINE_HOST") || owned_argv.back() == "display-apply") {
        owned_argv.insert(owned_argv.end(), arguments.begin(), arguments.end());
      }
      std::vector<const gchar *> argv;
      argv.reserve(owned_argv.size() + 1);
      for (const auto &arg : owned_argv) {
        argv.push_back(arg.c_str());
      }
      argv.push_back(nullptr);

      std::shared_lock<std::shared_mutex> mutation_admission;
      if (mutating) {
        if (process_shutdown_preserve_requested()) {
          result.success = true;
          return result;
        }
        mutation_admission = std::shared_lock {topology_mutation_gate};
        if (process_shutdown_preserve_requested()) {
          result.success = true;
          return result;
        }
      }

      // Revalidate after admission: a concurrent mutation may have fenced
      // helper completion, or the queued restore was superseded meanwhile.
      if (!helper_budget_available(helper_reply_timeout)) {
        result.stderr_text = "display helper admission superseded or fenced";
        return result;
      }
      GError *spawn_error = nullptr;
      GSubprocess *process = g_subprocess_newv(
        argv.data(),
        static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE),
        &spawn_error
      );
      if (!process) {
        if (spawn_error) {
          result.stderr_text = spawn_error->message;
          g_error_free(spawn_error);
        }
        return result;
      }
      // Admission closes once the exact helper exists. Its KScreen request is
      // allowed to drain outside the gate up to the helper reply deadline:
      // shutdown fences later mutations without cancelling an admitted one.
      if (mutation_admission.owns_lock()) {
        mutation_admission.unlock();
      }

      auto deadline = std::chrono::steady_clock::now() + helper_reply_timeout;
      result = helper_process::communicate_until(process, deadline, std::getenv("VIBEPOLLO_MACHINE_HOST") != nullptr);
      if (mutating && result.completion_unknown) {
        target_mutation.completion_unknown();
        helper_completion_unknown.store(true, std::memory_order_release);
        // Publish the fail-closed state before waiting for admitted work to
        // drain. New local helpers reject at their final admission check.
        std::unique_lock mutation_barrier {topology_mutation_gate};
        BOOST_LOG(error) << "Linux display helper: completion could not be confirmed; refusing further display mutations until host restart.";
      }
      g_object_unref(process);
      return result;
    }

    std::optional<json> query_configuration() {
      const auto result = run_doctor({"-j"});
      if (!result.success) {
        BOOST_LOG(warning) << "Linux private display: unable to query KScreen: " << result.stderr_text;
        return std::nullopt;
      }
      try {
        auto value = json::parse(result.stdout_text);
        if (!value.contains("outputs") || !value["outputs"].is_array()) {
          throw std::runtime_error("KScreen response has no outputs array");
        }
        if (!std::ranges::all_of(value["outputs"], [](const auto &output) { return output.is_object(); })) {
          throw std::runtime_error("KScreen response contains a malformed output");
        }
        return value;
      } catch (const std::exception &error) {
        BOOST_LOG(warning) << "Linux private display: invalid KScreen JSON: " << error.what();
        return std::nullopt;
      }
    }

    template<typename Predicate>
    bool wait_for_configuration(Predicate &&predicate, const bool require_stability = false) {
      const auto deadline = std::chrono::steady_clock::now() + output_verification_timeout;
      linux_hdr::output_state_stabilizer_t stabilizer;
      do {
        if (!restore_allowed()) return false;
        const auto configuration = query_configuration();
        const bool matches = configuration && predicate(*configuration);
        if (matches && (!require_stability || stabilizer.observe(true))) {
          return true;
        }
        if (require_stability && !matches) {
          (void) stabilizer.observe(false);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      } while (std::chrono::steady_clock::now() < deadline);
      return false;
    }

    const json *find_output(const json &configuration, const std::string &name) {
      for (const auto &output : configuration["outputs"]) {
        if (output.value("name", std::string {}) == name) {
          return &output;
        }
      }
      return nullptr;
    }

    bool connected(const json &output) {
      return output.value("connected", false);
    }

    bool enabled(const json &output) {
      return output.value("enabled", false);
    }

    json physical_topology_signature(const json &configuration) {
      std::vector<std::pair<std::string, json>> outputs;
      const auto values = configuration.find("outputs");
      if (values == configuration.end() || !values->is_array()) return nullptr;
      for (const auto &output : *values) {
        if (!output.is_object()) continue;
        const auto name = output.value("name", std::string {});
        if (name.empty() || mode_policy::managed_connector_name(name)) continue;
        outputs.emplace_back(name, output);
      }
      std::ranges::sort(outputs, [](const auto &left, const auto &right) { return left.first < right.first; });
      json result = json::array();
      for (const auto &[_, output] : outputs) result.push_back(output);
      return result;
    }

    std::vector<std::string> discover_managed_outputs() {
      std::vector<std::string> result;
      std::error_code error;
      const std::filesystem::path drm_class {"/sys/class/drm"};
      for (std::filesystem::directory_iterator it {drm_class, error}, end; !error && it != end; it.increment(error)) {
        const auto filename = it->path().filename().string();
        if (!filename.starts_with("card")) {
          continue;
        }
        const auto separator = filename.find('-');
        if (separator == std::string::npos || separator + 1 >= filename.size()) {
          continue;
        }
        const auto resolved = std::filesystem::canonical(it->path(), error);
        if (error) {
          error.clear();
          continue;
        }
        const auto resolved_text = resolved.string();
        if (resolved_text.find("/devices/faux/vibeshine") == std::string::npos) {
          continue;
        }
        result.push_back(filename.substr(separator + 1));
      }
      std::sort(result.begin(), result.end());
      result.erase(std::unique(result.begin(), result.end()), result.end());
      return result;
    }

    std::vector<std::string> configured_outputs() {
      if (linux_display::hyprland_kms_session()) return {};
      if (!config::video.dd.virtual_display_outputs.empty()) {
        return config::video.dd.virtual_display_outputs;
      }
      return discover_managed_outputs();
    }

    bool is_managed_output(const std::string &name) {
      const auto managed = discover_managed_outputs();
      return std::find(managed.begin(), managed.end(), name) != managed.end();
    }

    std::optional<json> wait_for_output_publication(const std::string &name) {
      const auto deadline = std::chrono::steady_clock::now() + output_publication_timeout;
      do {
        if (auto configuration = query_configuration()) {
          if (const auto *output = find_output(*configuration, name); output && connected(*output)) {
            return configuration;
          }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      } while (std::chrono::steady_clock::now() < deadline);
      return std::nullopt;
    }

    bool connect_managed_output(const std::string &name) {
      if (process_shutdown_preserve_requested()) {
        return false;
      }
      {
        std::shared_lock mutation_admission {topology_mutation_gate};
        if (process_shutdown_preserve_requested()) {
          return false;
        }
        if (!broker_set_connected(name, true)) {
          return false;
        }
      }
      return true;
    }

    bool disconnect_managed_output(const std::string &name) {
      if (process_shutdown_preserve_requested()) {
        return true;
      }
      std::shared_lock mutation_lock {topology_mutation_gate};
      if (process_shutdown_preserve_requested()) {
        return true;
      }
      return !is_managed_output(name) || broker_set_connected(name, false);
    }

    bool disconnect_reserved_output(const kms::managed_connector_t &connector) {
      std::shared_lock lock {topology_mutation_gate};
      return restore_policy::disconnect_reserved_connector(
        [&] { return is_managed_output(connector.name); },
        [&] { return kms::find_managed_connector(connector.name) == connector; },
        [&] { return !process_shutdown_preserve_requested() && restore_allowed() && broker_set_connected(connector.name, false); },
        [&] {
          lock.unlock();
          return wait_for_configuration([&](const json &observed) {
            const auto *output = find_output(observed, connector.name);
            return !output || !connected(*output);
          });
        });
    }

    std::string connector_sysfs_path(const std::string &name, bool allow_unique_virtual = false) {
      std::error_code error;
      const std::filesystem::path drm_class {"/sys/class/drm"};
      const auto suffix = "-" + name;
      std::vector<std::filesystem::path> matching_connectors;
      for (std::filesystem::directory_iterator it {drm_class, error}, end; !error && it != end; it.increment(error)) {
        const auto filename = it->path().filename().string();
        if (!filename.ends_with(suffix)) {
          continue;
        }
        const auto card_name = filename.substr(0, filename.size() - suffix.size());
        if (!card_name.starts_with("card") || card_name.size() == 4 ||
            !std::ranges::all_of(card_name.substr(4), [](const unsigned char value) { return std::isdigit(value); })) {
          continue;
        }
        const auto resolved = std::filesystem::canonical(it->path(), error);
        if (!error && resolved.string().find("/devices/faux/vibeshine/") != std::string::npos) {
          return it->path().string();
        }
        error.clear();
        matching_connectors.push_back(it->path());
      }

      // A unique physical connector needs no broker ownership check. The broker
      // deliberately recognizes only Vibepollo's Virtual-N pool, so querying it
      // for HDMI/DP connectors both produces a false error and prevents restore
      // verification from observing an already-active physical output.
      if (error || (!allow_unique_virtual && name.starts_with("Virtual-"))) return {};
      if (matching_connectors.size() == 1) return matching_connectors.front().string();
      return linux_private_display_capture::unique_connected_connector(matching_connectors).string();
    }

    bool connector_is_connected(const std::string &name) {
      const auto path = connector_sysfs_path(name);
      if (path.empty()) {
        return false;
      }
      std::ifstream status {std::filesystem::path {path} / "status"};
      std::string value;
      return status >> value && value == "connected";
    }

    recovery_policy::connector_state_t recovery_connector_state(
      const std::string &name,
      const std::map<std::string, display_power::dpms_state_t> &dpms_states
    ) {
      const auto path = connector_sysfs_path(name);
      if (path.empty() || is_managed_output(name)) return {};
      recovery_policy::connector_state_t result;
      std::ifstream status {std::filesystem::path {path} / "status"};
      std::string value;
      if (!(status >> value) || (value != "connected" && value != "disconnected")) return result;
      result.known = true;
      result.connected = value == "connected";
      std::ifstream enabled {std::filesystem::path {path} / "enabled"};
      if (enabled >> value) {
        if (value == "enabled" || value == "disabled") {
          result.enabled_known = true;
          result.enabled = value == "enabled";
        }
      }
      const auto compositor_dpms = dpms_states.find(name);
      if (compositor_dpms != dpms_states.end() && compositor_dpms->second.known) {
        result.dpms_known = true;
        result.dpms_on = compositor_dpms->second.on;
      } else {
        // Some drivers expose the connector's legacy DPMS state here. Keep it
        // as a fallback observation; enabled alone never fabricates a wake.
        std::ifstream dpms {std::filesystem::path {path} / "dpms"};
        if (dpms >> value) {
          if (value == "On") {
            result.dpms_known = true;
            result.dpms_on = true;
          } else if (value == "Off" || value == "Standby" || value == "Suspend") {
            result.dpms_known = true;
            result.dpms_on = false;
          }
        }
      }
      return result;
    }

    std::map<std::string, std::string> managed_connector_identities() {
      std::map<std::string, std::string> result;
      for (const auto &name : discover_managed_outputs()) {
        const auto path = connector_sysfs_path(name);
        if (path.empty()) continue;
        std::error_code error;
        const auto resolved = std::filesystem::canonical(path, error);
        if (!error && resolved.string().find("/devices/faux/vibeshine/") != std::string::npos) {
          result.emplace(name, resolved.string());
        }
      }
      return result;
    }

    bool managed_connector_identity_matches(const std::string &name, const std::string &identity) {
      const auto path = connector_sysfs_path(name);
      if (path.empty()) return false;
      std::error_code error;
      const auto resolved = std::filesystem::canonical(path, error);
      return !error && resolved.string() == identity &&
             resolved.string().find("/devices/faux/vibeshine/") != std::string::npos;
    }

    bool managed_connector_verified_disconnected(const std::string &name, const std::string &identity) {
      std::error_code error;
      const std::filesystem::path drm_class {"/sys/class/drm"};
      const auto suffix = "-" + name;
      std::optional<std::filesystem::path> exact_node;
      for (std::filesystem::directory_iterator it {drm_class, error}, end; !error && it != end; it.increment(error)) {
        const auto filename = it->path().filename().string();
        if (!filename.starts_with("card") || !filename.ends_with(suffix)) continue;
        const auto resolved = std::filesystem::canonical(it->path(), error);
        if (error) return false;
        if (resolved.string() == identity &&
            resolved.string().find("/devices/faux/vibeshine/") != std::string::npos) {
          exact_node = it->path();
          break;
        }
      }
      if (error) return false;
      if (!exact_node) return true;
      std::ifstream status {*exact_node / "status"};
      std::string value;
      if (!(status >> value) || (value != "connected" && value != "disconnected")) return false;
      const bool kernel_disconnected = value == "disconnected";
      const auto configuration = query_configuration();
      if (!configuration) return false;
      const auto *output = find_output(*configuration, name);
      const bool compositor_inactive = !output || !connected(*output);
      return recovery_policy::managed_connector_retired(
        true, true, kernel_disconnected, compositor_inactive);
    }

    bool reserved_connector_verified_disconnected(const kms::managed_connector_t &connector) {
      const auto &card = connector.sysfs_card;
      return kms::find_managed_connector(connector.name) == connector &&
             managed_connector_verified_disconnected(connector.name, (card / (card.filename().string() + "-" + connector.name)).string());
    }

    bool connector_hdr_capable(const std::string &name) {
      const auto path = connector_sysfs_path(name);
      if (path.empty()) {
        return false;
      }
      std::ifstream input {std::filesystem::path {path} / "edid", std::ios::binary};
      std::vector<std::uint8_t> edid;
      char value;
      while (input.get(value)) {
        edid.push_back(static_cast<std::uint8_t>(value));
      }
      if (linux_hdr::edid_supports_hdr10(edid)) {
        return true;
      }

      // The managed Vibepollo DRM device has a fixed HDR10 EDID. Keep its
      // capability stable while the connector is deliberately disconnected:
      // the kernel exposes no EDID bytes in that dormant state.
      std::error_code error;
      const auto resolved = std::filesystem::canonical(path, error);
      return !error && resolved.string().find("/devices/faux/vibeshine/") != std::string::npos;
    }

    bool output_hdr_capable(const json *output, const std::string &name) {
      (void) output;
      return connector_hdr_capable(name);
    }

    std::set<std::string> private_output_set() {
      const auto outputs = configured_outputs();
      return {outputs.begin(), outputs.end()};
    }

    bool execute_configuration(const std::vector<std::string> &arguments, const std::string_view operation) {
      if (arguments.empty()) {
        return true;
      }
      const auto result = run_doctor(arguments, true);
      if (!configuration_policy::command_succeeded(result.success, result.stdout_text, result.stderr_text) ||
          mode_policy::doctor_reported_failure(result.stdout_text) ||
          mode_policy::doctor_reported_failure(result.stderr_text)) {
        BOOST_LOG(error) << "Linux private display: KScreen " << operation << " failed: "
                         << result.stdout_text << result.stderr_text;
        return false;
      }
      return true;
    }

    double floating_point(const display_device::FloatingPoint &value) {
      if (const auto *number = std::get_if<double>(&value)) {
        return *number;
      }
      const auto &rational = std::get<display_device::Rational>(value);
      return rational.m_denominator == 0 ? 0.0 :
                                           static_cast<double>(rational.m_numerator) / rational.m_denominator;
    }

    std::optional<double> mode_refresh_hz(const json &output, const std::string &mode_id) {
      if (mode_id.empty()) {
        return std::nullopt;
      }
      const auto modes = output.find("modes");
      if (modes == output.end() || !modes->is_array()) {
        return std::nullopt;
      }
      for (const auto &mode : *modes) {
        if (!mode.is_object()) {
          continue;
        }
        const auto id = mode.find("id");
        if (id == mode.end() || !id->is_string() || id->get_ref<const std::string &>() != mode_id) {
          continue;
        }
        const auto refresh = mode.find("refreshRate");
        if (refresh == mode.end() || !refresh->is_number()) {
          return std::nullopt;
        }
        const auto value = refresh->get<double>();
        return std::isfinite(value) && value > 0.0 ? std::optional<double> {value} : std::nullopt;
      }
      return std::nullopt;
    }

    double output_refresh(const json &output) {
      const auto current_id = output.value("currentModeId", std::string {});
      for (const auto &mode : output.value("modes", json::array())) {
        if (mode.value("id", std::string {}) == current_id) {
          return mode.value("refreshRate", 0.0);
        }
      }
      return 0.0;
    }

    std::string best_mode_id(
      const json &output,
      const std::optional<display_device::Resolution> &resolution,
      const std::optional<display_device::FloatingPoint> &refresh_rate
    ) {
      std::string best;
      double best_score = std::numeric_limits<double>::max();
      const bool prefer_highest = refresh_rate && floating_point(*refresh_rate) >= 9999.0;
      for (const auto &mode : output.value("modes", json::array())) {
        const auto size = mode.value("size", json::object());
        const auto width = size.value("width", 0u);
        const auto height = size.value("height", 0u);
        if (resolution && (width != resolution->m_width || height != resolution->m_height)) {
          continue;
        }
        const auto hz = mode.value("refreshRate", 0.0);
        double score = 0.0;
        if (prefer_highest) {
          score = -hz;
        } else if (refresh_rate) {
          score = std::abs(hz - floating_point(*refresh_rate));
        }
        if (score < best_score) {
          best_score = score;
          best = mode.value("id", std::string {});
        }
      }
      return best;
    }

    std::pair<std::uint32_t, std::uint32_t> mode_size(const json &output, const std::string &mode_id) {
      for (const auto &mode : output.value("modes", json::array())) {
        if (mode.value("id", std::string {}) == mode_id) {
          const auto size = mode.value("size", json::object());
          return {size.value("width", 0u), size.value("height", 0u)};
        }
      }
      const auto size = output.value("size", json::object());
      return {size.value("width", 0u), size.value("height", 0u)};
    }

    bool mode_matches_refresh(
      const json &output,
      const std::string &mode_id,
      const display_device::FloatingPoint &refresh_rate
    ) {
      for (const auto &mode : output.value("modes", json::array())) {
        if (mode.value("id", std::string {}) == mode_id) {
          return mode_policy::refresh_matches(
            mode.value("refreshRate", 0.0),
            floating_point(refresh_rate)
          );
        }
      }
      return false;
    }

    bool admit_requested_mode(
      std::optional<json> &configuration,
      const std::string &name,
      const display_device::Resolution &resolution,
      const display_device::FloatingPoint &refresh
    ) {
      const auto hz = floating_point(refresh);
      if (!std::isfinite(hz) || hz < 1.0 || hz > 1000.0) {
        BOOST_LOG(error) << "Linux private display: requested refresh is outside the managed display limits: " << hz;
        return false;
      }
      const mode_policy::requested_mode_t request {
        resolution.m_width, resolution.m_height,
        static_cast<std::uint32_t>(std::lround(hz * 1000.0)),
      };
      BOOST_LOG(info) << "Linux private display: requesting " << request.width << 'x' << request.height
                      << '@' << request.refresh_millihz << " mHz on " << name << '.';
      {
        std::shared_lock mutation_admission {topology_mutation_gate};
        if (process_shutdown_preserve_requested() || !restore_allowed()) return false;
        const auto admitted = request_managed_mode(name, request);
        if (!admitted.success) {
          BOOST_LOG(error) << "Linux private display: " << admitted.detail;
          return false;
        }
      }
      // A mode catalog hotplug is asynchronous in KWin. Do not select a nearby
      // preset or reuse a stale mode id while the exact request is publishing.
      const auto deadline = std::chrono::steady_clock::now() + output_publication_timeout;
      do {
        if (process_shutdown_preserve_requested()) return false;
        auto current = query_configuration();
        const auto *output = current ? find_output(*current, name) : nullptr;
        if (output && connected(*output)) {
          const auto candidate = best_mode_id(*output, resolution, refresh);
          if (!candidate.empty() && mode_matches_refresh(*output, candidate, refresh)) {
            configuration = std::move(current);
            return true;
          }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds {50});
      } while (std::chrono::steady_clock::now() < deadline);
      BOOST_LOG(error) << "Linux private display: KScreen did not publish the admitted "
                       << request.width << 'x' << request.height << '@' << request.refresh_millihz
                       << " mHz mode on " << name << '.';
      return false;
    }

    std::pair<int, int> logical_size(const json &output) {
      const auto size = output.value("size", json::object());
      const auto scale = std::max(0.25, output.value("scale", 1.0));
      return {
        static_cast<int>(std::ceil(size.value("width", 0) / scale)),
        static_cast<int>(std::ceil(size.value("height", 0) / scale))
      };
    }

    struct phased_configuration_t {
      std::vector<std::string> activate;
      std::vector<std::string> deactivate;
      std::vector<std::string> guard_activate;
      std::optional<std::string> guard_output;
    };

    std::vector<std::string> output_activation_arguments(
      const json &saved,
      const json *present,
      const std::string &name
    ) {
      const auto mode = restore_policy::select_restore_mode(saved, present);
      if (!mode) {
        BOOST_LOG(warning) << "Linux private display: no current mode can verify the saved configuration for " << name << "; retaining the saved output for later recovery.";
        return {};
      }
      const auto prefix = "output." + name + ".";
      std::vector<std::string> arguments {prefix + "enable", prefix + "mode." + *mode};
      // KScreen serializes Output::Rotation as flags, while the doctor takes names.
      static const std::map<int, std::string> rotations {
        {1, "none"}, {2, "left"}, {4, "inverted"}, {8, "right"},
        {16, "flipped"}, {32, "flipped90"}, {64, "flipped180"}, {128, "flipped270"},
      };
      if (const auto rotation = rotations.find(saved.value("rotation", 1)); rotation != rotations.end()) {
        arguments.push_back(prefix + "rotation." + rotation->second);
      }
      arguments.push_back(prefix + "scale." + std::to_string(saved.value("scale", 1.0)));
      const auto pos = saved.value("pos", json::object());
      arguments.push_back(prefix + "position." + std::to_string(pos.value("x", 0)) + "," + std::to_string(pos.value("y", 0)));
      const auto priority = saved.value("priority", 0);
      if (priority > 0) {
        arguments.push_back(prefix + "priority." + std::to_string(priority));
      }
      if (saved.contains("hdr") && output_hdr_capable(present, name)) {
        arguments.push_back(prefix + "hdr." + std::string(saved.value("hdr", false) ? "enable" : "disable"));
      }
      const auto saved_wcg = linux_hdr::observed_wcg(&saved);
      const auto current_wcg = linux_hdr::observed_wcg(present);
      if (saved_wcg && current_wcg && saved_wcg != current_wcg && is_managed_output(name)) {
        arguments.push_back(prefix + (*saved_wcg ? "wcg.enable" : "wcg.disable"));
      }
      return arguments;
    }

    phased_configuration_t restore_arguments(
      const json &snapshot,
      const json &current,
      const std::set<std::string> &retiring_outputs
    ) {
      phased_configuration_t arguments;
      const auto private_names = private_output_set();
      bool restored_non_private = false;
      std::set<std::string> snapshot_names;
      std::vector<restore_policy::candidate_t> guard_candidates;
      std::map<std::string, std::vector<std::string>> activation_by_output;

      for (const auto &saved : snapshot["outputs"]) {
        const auto name = saved.value("name", std::string {});
        if (name.empty()) {
          if (enabled(saved)) {
            guard_candidates.push_back({name, true, false, false, false});
          }
          continue;
        }
        snapshot_names.insert(name);
        if (mode_policy::managed_connector_name(name)) continue;
        const auto *present = find_output(current, name);
        const bool is_connected = present && connected(*present);
        if (!is_connected || !connected(saved)) {
          continue;
        }
        const auto prefix = "output." + name + ".";
        if (!enabled(saved)) {
          arguments.deactivate.push_back(prefix + "disable");
          continue;
        }
        auto activation = output_activation_arguments(saved, present, name);
        if (activation.empty()) continue;
        guard_candidates.push_back({name, true, true, false, retiring_outputs.contains(name)});
        restored_non_private = true;
        arguments.activate.insert(arguments.activate.end(), activation.begin(), activation.end());
        activation_by_output.emplace(name, std::move(activation));
      }

      arguments.guard_output = restore_policy::select_guard(guard_candidates);
      if (arguments.guard_output) {
        const auto activation = restore_policy::guard_activation(arguments.guard_output, activation_by_output);
        if (activation) {
          arguments.guard_activate = *activation;
        } else {
          BOOST_LOG(error) << "Linux private display: selected restore guard " << *arguments.guard_output
                           << " has no activation transaction; preserving the current private scanout.";
          arguments.guard_output.reset();
        }
      }

      if (restored_non_private) {
        for (const auto &name : private_names) {
          if (!snapshot_names.contains(name)) {
            if (const auto *present = find_output(current, name); present && connected(*present)) {
              arguments.deactivate.push_back("output." + name + ".disable");
            }
          }
        }
      }
      return arguments;
    }

    bool wait_for_snapshot_activation(const json &snapshot, const bool final = false,
                                      const json *alternate = nullptr, json *matched = nullptr) {
      const auto managed = discover_managed_outputs();
      const std::set<std::string> managed_outputs {managed.begin(), managed.end()};
      return wait_for_configuration([&](const json &current) {
        if (!restore_policy::snapshot_matches(snapshot, current, final, managed_outputs) &&
            !(alternate && restore_policy::snapshot_matches(*alternate, current, final, managed_outputs))) return false;
        if (matched) *matched = current;
        return true;
      }, final);
    }

    bool capture_output_available(const std::string &name, const std::optional<std::string> &kms_target,
                                  std::chrono::steady_clock::time_point deadline) {
#ifdef SUNSHINE_BUILD_DRM
      if (kms_target) {
        if (restore_context) deadline = std::min(deadline, restore_context->deadline);
        const auto outputs = kms_capture_targets(mem_type_e::unknown, {deadline, [] {
          return !process_shutdown_preserve_requested() && restore_allowed();
        }});
        return std::ranges::find(outputs, *kms_target) != outputs.end();
      }
#endif
      const auto outputs = capture_output_names();
      return std::ranges::find(outputs, name) != outputs.end();
    }

    bool wait_for_capture_publication(const std::string &name, const std::optional<std::string> &kms_target = std::nullopt) {
      const auto deadline = std::chrono::steady_clock::now() + output_verification_timeout;
      do {
        if (!restore_allowed()) return false;
        if (capture_output_available(name, kms_target, deadline)) {
          return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      } while (std::chrono::steady_clock::now() < deadline);
      return false;
    }

    bool has_retirement_frame(const json &output, const std::optional<kms::managed_connector_t> &managed_connector) {
      const auto name = output.value("name", std::string {});
      if (!connected(output) || !enabled(output) || name.empty()) return false;
#ifdef SUNSHINE_BUILD_DRM
      if (managed_connector && (config::video.capture.empty() || config::video.capture == "kms")) {
        const auto mode = output.value("currentModeId", std::string {});
        const auto [width, height] = mode_size(output, mode);
        const auto refresh_hz = mode_refresh_hz(output, mode);
        return managed_connector->name == name && refresh_hz &&
               kms::has_completed_frame(*managed_connector, width, height, *refresh_hz, output.value("hdr", false));
      }
#endif
      const auto outputs = capture_output_names();
      return std::ranges::find(outputs, name) != outputs.end();
    }

    // WebRTC supplies whole Hz up to 1000 inclusive. GameStream supplies at least 10000 mHz.
    std::uint32_t session_stream_millihz(const rtsp_stream::launch_session_t &session) {
      const auto rate = static_cast<std::uint32_t>(std::max(0, session.fps));
      return rate <= 1000 ? rate * 1000 : rate;
    }

    int session_capture_fps(const rtsp_stream::launch_session_t &session) {
      return framegen::rounded_fps_from_millihz(session_stream_millihz(session));
    }

    bool normal_sdr_recovery_allowed(const rtsp_stream::launch_session_t &session) {
#ifdef SUNSHINE_BUILD_SESSION_KWIN_CAPTURE
      return session_kwin_capture::available() && !session.enable_hdr && !session.prefer_sdr_10bit &&
             !session.client_vrr_requested && !session.framegen_fixed_refresh &&
             (config::video.capture.empty() || config::video.capture == "kms");
#else
      return false;
#endif
    }

    bool has_session_sdr_frame(const json &output, const rtsp_stream::launch_session_t &session) {
#ifdef SUNSHINE_BUILD_SESSION_KWIN_CAPTURE
      if (normal_sdr_recovery_allowed(session) && !output.value("hdr", true) &&
          connected(output) && enabled(output) && output.value("name", std::string {}) == session.virtual_display_device_id) {
        const auto mode = output.value("currentModeId", std::string {});
        const auto [width, height] = mode_size(output, mode);
        const auto managed = session_kwin_capture::unique_managed_connector(session.virtual_display_device_id);
        return managed && session_kwin_capture::has_frame(session.virtual_display_device_id, width, height, session_capture_fps(session)) &&
               session_kwin_capture::unique_managed_connector(session.virtual_display_device_id) == managed;
      }
#endif
      return false;
    }

    // A successful disable can cause a second modeset which loses the target
    // frame. Restore only outputs this transaction retired. Other clients keep
    // their scanouts, and ordinary teardown still owns the full saved layout.
    bool reactivate_retired_outputs(const json &before, const std::set<std::string> &retiring) {
      if (process_shutdown_preserve_requested() || !restore_allowed()) return false;
      const auto current = query_configuration();
      if (!current) return false;
      std::set<std::string> expected;
      std::vector<std::string> arguments;
      for (const auto &name : retiring) {
        const auto *saved = find_output(before, name);
        const auto *present = find_output(*current, name);
        if (!saved || !connected(*saved) || !enabled(*saved) || !present || !connected(*present)) continue;
        expected.insert(name);
        if (!enabled(*present)) {
          auto activation = output_activation_arguments(*saved, present, name);
          // The monitor's old mode may have disappeared. Enabling its current
          // preferred mode still restores a local desktop on this connector.
          if (activation.empty()) activation.push_back("output." + name + ".enable");
          arguments.insert(arguments.end(), activation.begin(), activation.end());
        }
      }
      if (!execute_configuration(arguments, "restore outputs after capture failure")) return false;
      return wait_for_configuration([&](const json &observed) {
        return std::ranges::all_of(expected, [&](const std::string &name) {
          const auto *output = find_output(observed, name);
          return output && connected(*output) && enabled(*output);
        });
      });
    }

    std::string reservation_identity(const rtsp_stream::launch_session_t &session, const bool shared) {
      if (shared) {
        return "shared";
      }
      if (!session.normal_vdd_owner_uuid.empty()) {
        return "client:" + session.normal_vdd_owner_uuid;
      }
      if (!session.client_uuid.empty()) {
        return "client:" + session.client_uuid;
      }
      if (!session.unique_id.empty()) {
        return "client:" + session.unique_id;
      }
      return "session:" + std::to_string(session.id);
    }

    std::string client_reservation_identity(const std::string &client_uuid) {
      return "client:" + client_uuid;
    }

    std::optional<double> retained_scale(state_t &manager, const std::string &identity) {
      if (const auto saved = manager.retained_scales.find(identity); saved != manager.retained_scales.end()) {
        return saved->second;
      }
      const auto saved = statefile::load_virtual_display_scale(identity);
      if (saved) {
        manager.retained_scales.emplace(identity, *saved);
      }
      return saved;
    }

    void remember_scale(state_t &manager, const std::string &identity, const json *output) {
      if (!output || !connected(*output) || !enabled(*output)) {
        return;
      }
      const auto scale = output->value("scale", 0.0);
      if (!std::isfinite(scale) || scale < 0.25 || scale > 5.0) {
        return;
      }
      manager.retained_scales.insert_or_assign(identity, scale);
      statefile::save_virtual_display_scale(identity, scale);
    }

    void remember_reserved_scales(state_t &manager, const json &configuration) {
      for (const auto &[identity, reservation] : manager.reservations) {
        remember_scale(manager, identity, find_output(configuration, reservation.name));
      }
    }

    std::string snapshot_owner() {
      const auto *uid = std::getenv("VIBEPOLLO_SESSION_UID");
      const auto *role = std::getenv("VIBEPOLLO_SESSION_ROLE");
      return std::string {uid ? uid : std::to_string(getuid())} + ":" + (role ? role : "standalone");
    }

    handoff_policy::context_t snapshot_handoff_context() {
      handoff_policy::context_t context;
      const auto *machine = std::getenv("VIBEPOLLO_MACHINE_HOST");
      const auto *role = std::getenv("VIBEPOLLO_SESSION_ROLE");
      const auto *generation = std::getenv("VIBEPOLLO_SESSION_GENERATION");
      context.machine_host = machine && std::string_view {machine} == "1";
      context.role = role ? role : "";
      if (!context.machine_host || !generation) return context;
      const std::string_view text {generation};
      const auto parsed = std::from_chars(text.data(), text.data() + text.size(), context.generation);
      if (parsed.ec != std::errc {} || parsed.ptr != text.data() + text.size()) context.generation = 0;
      std::ifstream boot {"/proc/sys/kernel/random/boot_id"};
      boot >> context.boot_id;
      return context;
    }

    std::map<std::string, std::string> physical_connector_identities(const json &configuration) {
      std::map<std::string, std::string> result;
      for (const auto &output : configuration["outputs"]) {
        const auto name = output.value("name", std::string {});
        if (!connected(output) || mode_policy::managed_connector_name(name)) continue;
        const auto path = connector_sysfs_path(name);
        if (path.empty()) continue;
        std::error_code error;
        const auto resolved = std::filesystem::canonical(path, error);
        if (error) continue;
        std::ifstream edid {std::filesystem::path {path} / "edid", std::ios::binary};
        std::string bytes;
        char value;
        constexpr std::string_view hex {"0123456789abcdef"};
        while (edid.get(value) && bytes.size() <= 8192) {
          const auto byte = static_cast<unsigned char>(value);
          bytes.push_back(hex[byte >> 4]);
          bytes.push_back(hex[byte & 15]);
        }
        if (!edid.eof() || bytes.size() < 256 || bytes.size() > 8192) continue;
        result.emplace(name, resolved.string() + ":" + bytes);
      }
      return result;
    }

    bool same_disabled_dummy(const reservation_t &lease, const json &configuration) {
      const auto ids = physical_connector_identities(configuration);
      const auto identity = ids.find(lease.name);
      return identity != ids.end() && identity->second == lease.disabled_dummy_identity;
    }

    void note_dummy_activation(state_t &manager, const json &configuration, const std::string &name) {
      const auto *output = find_output(configuration, name);
      if (!output || !connected(*output) || enabled(*output)) return;
      const bool has_disabled_lease = std::ranges::any_of(manager.reservations, [&](const auto &entry) {
        return entry.second.name == name && entry.second.disabled_dummy_identity.has_value();
      });
      if (!has_disabled_lease) return;
      const auto ids = physical_connector_identities(configuration);
      const auto identity = ids.find(name);
      // A transient EDID read failure cannot discharge the original lease.
      // Recheck that identity before any disable, even when activation was blind.
      for (auto &[_, reservation] : manager.reservations) {
        if (reservation.name == name && reservation.disabled_dummy_identity &&
            (identity == ids.end() || reservation.disabled_dummy_identity == identity->second)) {
          reservation.enabled_dummy_for_session = true;
        }
      }
    }

    void discard_encoded_retirement() {
      if (const auto pending = state().pending_retirement.exchange(nullptr)) pending->gate->cancel();
    }

    bool unused_managed_matches(const std::string &name, const kms::managed_connector_t &expected) {
      // KScreen commands select a connector by name. A second DRM card with
      // the same name makes it unsafe to switch either one with that command.
      return session_kwin_capture::unique_managed_connector(name).has_value() &&
             kms::find_managed_connector(name) == expected;
    }

    bool original_retirement_output(const pending_retirement_t &pending, const std::string &name,
                                    const std::map<std::string, std::string> &physical_ids, const json &current) {
      if (std::ranges::count_if(current["outputs"], [&](const auto &output) {
            return connected(output) && output.value("name", std::string {}) == name;
          }) != 1) return false;
      if (const auto it = pending.unused_managed.find(name); it != pending.unused_managed.end()) {
        return unused_managed_matches(name, it->second);
      }
      const auto original = pending.physical_ids.find(name), actual = physical_ids.find(name);
      return original != pending.physical_ids.end() && actual != physical_ids.end() && actual->second == original->second;
    }

    bool physical_identity_matches(const pending_retirement_t &pending, const json &current) {
      const auto actual = physical_connector_identities(current);
      const auto retiring = pending.retiring_outputs();
      std::set<std::string> seen;
      for (const auto &output : current["outputs"]) {
        if (!connected(output)) continue;
        const auto name = output.value("name", std::string {});
        if (!seen.insert(name).second && (retiring.contains(name) || name == pending.gate->source.name)) return false;
        if (enabled(output) && name != pending.gate->source.name && !retiring.contains(name)) return false;
      }
      return std::ranges::all_of(retiring, [&](const auto &name) {
        return original_retirement_output(pending, name, actual, current);
      });
    }

    void restore_prepared_priority(const pending_retirement_t &pending) {
      if (process_shutdown_preserve_requested() || !restore_allowed()) return;
      const auto observed = query_configuration();
      if (!observed) return;
      // Enabling virtual-primary reordered priorities, but did not move the
      // previous displays. Restore the former primary only while it is the
      // same connector. Keep the app and its virtual output.
      const auto actual_ids = physical_connector_identities(*observed);
      for (const auto &name : pending.retiring_outputs()) {
        const auto *saved = find_output(pending.before, name);
        const auto *now = find_output(*observed, name);
        if (!saved || saved->value("priority", 0) != 1 || !now || !connected(*now) || !enabled(*now)) continue;
        if (original_retirement_output(pending, name, actual_ids, *observed) && now->value("priority", 0) != 1) {
          (void) execute_configuration({"output." + name + ".priority.1"}, "restore display priority");
        }
      }
    }

    bool rollback_encoded_retirement(const pending_retirement_t &pending) {
      if (process_shutdown_preserve_requested() || !restore_allowed()) return false;
      const auto current = query_configuration();
      if (!current) return false;
      const auto physical_ids = physical_connector_identities(*current);
      std::vector<std::string> restore;
      std::set<std::string> surviving;
      for (const auto &name : pending.retiring_outputs()) {
        const auto *saved = find_output(pending.before, name);
        const auto *output = find_output(*current, name);
        if (!saved || !output || !connected(*output) || !original_retirement_output(pending, name, physical_ids, *current)) continue;
        surviving.insert(name);
        if (!enabled(*output)) {
          auto activation = output_activation_arguments(*saved, output, name);
          if (activation.empty()) activation.push_back("output." + name + ".enable");
          restore.insert(restore.end(), activation.begin(), activation.end());
        }
      }
      const auto &source = pending.gate->source;
      if (!restore.empty() && kms::find_managed_connector(source.name) == source) {
        // Retirement moved the virtual target to (0,0). Move it back next to
        // the original physical desktop in the same modeset that reactivates it.
        const auto *interim = find_output(pending.prepared, source.name);
        const auto *active = find_output(*current, source.name);
        if (interim && active && enabled(*active)) {
          const auto pos = interim->value("pos", json::object());
          restore.push_back("output." + source.name + ".position." + std::to_string(pos.value("x", 0)) +
                            "," + std::to_string(pos.value("y", 0)));
        }
      }
      if (surviving.empty() || !execute_configuration(restore, "restore physical outputs after encoded retirement")) return false;
      restore_prepared_priority(pending);
      return wait_for_configuration([&](const json &observed) {
        return std::ranges::all_of(surviving, [&](const auto &name) {
          const auto *output = find_output(observed, name);
          return output && connected(*output) && enabled(*output);
        });
      });
    }

    bool qualified_route_ready(const pending_retirement_t &pending, const json &current, capture_route_e route) {
      const auto &source = pending.gate->source;
      const auto *saved = find_output(pending.prepared, source.name);
      const auto *output = find_output(current, source.name);
      if (!saved || !output || !connected(*output) || !enabled(*output) ||
          kms::find_managed_connector(source.name) != source ||
          output->value("currentModeId", std::string {}) != saved->value("currentModeId", std::string {}) ||
          output->value("hdr", false) != saved->value("hdr", false) ||
          linux_hdr::observed_wcg(output) != linux_hdr::observed_wcg(saved) ||
          std::abs(output->value("scale", 1.0) - saved->value("scale", 1.0)) >= 0.01) return false;
      if (route == capture_route_e::direct) return has_retirement_frame(*output, source);
#ifdef SUNSHINE_BUILD_SESSION_KWIN_CAPTURE
      const auto [width, height] = mode_size(*output, output->value("currentModeId", std::string {}));
      return !output->value("hdr", true) &&
             session_kwin_capture::has_frame(source.name, width, height, pending.fps) &&
             kms::find_managed_connector(source.name) == source;
#else
      return false;
#endif
    }

    bool prepared_outputs_unchanged(const pending_retirement_t &pending, const json &current) {
      // A hotplug or a manual change between launch and ANNOUNCE supersedes
      // our plan, even if all original connector names are still present.
      const auto unchanged = [](const json &before, const json &after) {
        for (const auto &output : before["outputs"]) {
          if (!connected(output) || !enabled(output)) continue;
          const auto *other = find_output(after, output.value("name", std::string {}));
          if (!other || !connected(*other) || !enabled(*other) ||
              output.value("pos", json::object()) != other->value("pos", json::object()) ||
              output.value("priority", 0) != other->value("priority", 0) ||
              output.value("currentModeId", std::string {}) != other->value("currentModeId", std::string {}) ||
              output.value("hdr", false) != other->value("hdr", false) ||
              output.value("scale", 1.0) != other->value("scale", 1.0)) return false;
        }
        return true;
      };
      return unchanged(pending.prepared, current) && unchanged(current, pending.prepared);
    }

    void finish_encoded_retirement(const std::shared_ptr<pending_retirement_t> &pending,
                                   std::chrono::steady_clock::time_point deadline, std::stop_token stop) {
      auto &manager = state();
      const auto current = [&] { return !stop.stop_requested() && !process_shutdown_preserve_requested() &&
                                        manager.pending_retirement.load() == pending && restore_allowed(); };
      // Wait on the control worker; the packet and capture paths only read a
      // ticket or change its atomic state. No transport thread waits for KWin.
      while (current() && !pending->gate->acknowledged_route() && !pending->gate->cancelled() &&
             std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
      }
      std::unique_lock lifecycle {nvhttp::stream_lifecycle_mutex(), std::defer_lock};
      while (current() && !lifecycle.try_lock()) std::this_thread::sleep_for(std::chrono::milliseconds(25));
      if (!current()) return;
      auto cleanup = util::fail_guard([&] {
        auto expected = pending;
        manager.pending_retirement.compare_exchange_strong(expected, nullptr);
        pending->gate->cancel();
      });
      auto mutation = display_target::leases().begin_mutation();
      if (!mutation) return;
      const auto &source = pending->gate->source;
      {
        std::lock_guard lock {manager.mutex};
        const auto owner = manager.reservations.find(pending->identity);
        if (owner == manager.reservations.end() || owner->second.managed_connector != source ||
            std::ranges::any_of(manager.reservations, [&](const auto &peer) {
              return peer.second.managed_connector != source;
            })) return;
      }
      const auto proof = pending->gate->acknowledged_route();
      const auto may_retire = [&] {
        return current() && proof && pending->gate->acknowledged_route() == proof && std::chrono::steady_clock::now() < deadline;
      };
      const auto before = query_configuration();
      if (!before || !prepared_outputs_unchanged(*pending, *before)) return;
      if (!may_retire() || !physical_identity_matches(*pending, *before) || !qualified_route_ready(*pending, *before, proof->route)) {
        if (current()) restore_prepared_priority(*pending);
        return;
      }
      std::vector<std::string> retirement_arguments;
      const auto retiring = pending->retiring_outputs();
      for (const auto &name : retiring) retirement_arguments.push_back("output." + name + ".disable");
      retirement_arguments.push_back("output." + source.name + ".position.0,0");
      const auto checked = query_configuration();
      if (!checked || !prepared_outputs_unchanged(*pending, *checked) || !physical_identity_matches(*pending, *checked)) return;
      if (!may_retire()) {
        if (current()) restore_prepared_priority(*pending);
        return;
      }
      // Absolute input must not reach the old desktop while KWin is moving
      // the target. On either commit or rollback, publish the observed
      // mapping for this exact capture. A failed readback leaves it invalid.
      pending->gate->update_input_geometry(std::nullopt);
      const auto refresh_geometry = [&] {
        if (!current() || kms::find_managed_connector(source.name) != source) return;
        const auto observed = query_configuration();
        if (!observed) return;
        const auto *target = find_output(*observed, source.name);
        const auto *prepared = find_output(pending->prepared, source.name);
        if (!target || !prepared || target->value("currentModeId", std::string {}) != prepared->value("currentModeId", std::string {}) ||
            target->value("rotation", 1) != prepared->value("rotation", 1)) return;
        pending->gate->update_input_geometry(output_input_geometry(*observed, source.name, mode_size));
      };
      const bool retired = execute_configuration(retirement_arguments, "retire physical displays after negotiated encode");
      if (!retired || !wait_for_configuration([&](const json &observed) {
            return current() && pending->gate->acknowledged_route() == proof && qualified_route_ready(*pending, observed, proof->route) &&
                   std::ranges::none_of(observed["outputs"], [&](const json &output) {
                     return connected(output) && enabled(output) && output.value("name", std::string {}) != source.name;
                   }) && std::ranges::all_of(pending->unused_managed, [&](const auto &item) {
                     return unused_managed_matches(item.first, item.second);
                   }) && std::ranges::all_of(retiring, [&](const auto &name) {
                     const auto *output = find_output(observed, name);
                     return output && connected(*output) && !enabled(*output);
                   });
          }) || !current() || !pending->gate->commit(*proof)) {
        if (current() && !rollback_encoded_retirement(*pending))
          BOOST_LOG(error) << "Linux private display: could not confirm rollback after encoded display retirement.";
        refresh_geometry();
        return;
      }
      refresh_geometry();
      if (current()) {
        auto expected = pending;
        manager.protected_retirement.compare_exchange_strong(expected, nullptr);
        auto hold = display_power::retain_screen();
        std::lock_guard lock {manager.mutex};
        if (manager.snapshot && !manager.retained_screen_hold) manager.retained_screen_hold = std::move(hold);
        BOOST_LOG(info) << "Linux private display: retired previous displays after a negotiated frame on " << source.name;
      }
    }

    bool start_encoded_retirement(const std::shared_ptr<pending_retirement_t> &pending) {
      auto &manager = state();
      std::lock_guard lock {manager.mutex};
      std::shared_ptr<pending_retirement_t> empty;
      if (!manager.pending_retirement.compare_exchange_strong(empty, pending)) return false;
      // A timeout or a cancelled transport can leave its paused app holding
      // the normal display. Composed peers still cannot retire its physicals.
      manager.protected_retirement.store(pending);
      // The negotiation timeout includes pending HTTP launch, RTSP ANNOUNCE
      // and initial capture. Physical scanouts always survive expiry.
      const auto timeout = std::clamp(config::stream.ping_timeout, std::chrono::milliseconds(30000),
                                      std::chrono::milliseconds(120000));
      if (manager.retirement_dispatcher.submit(++manager.next_retirement_generation,
            [pending, deadline = std::chrono::steady_clock::now() + timeout](std::stop_token stop) {
              finish_encoded_retirement(pending, deadline, stop);
            })) return true;
      discard_encoded_retirement();
      return false;
    }

    bool persist_snapshot(const json &snapshot, const bool restore_pending = true, const bool greeter_handoff = false,
                          const std::map<std::string, std::string> *handoff_identities = nullptr) {
      json record {{"version", 1}, {"owner", snapshot_owner()}, {"restore_pending", restore_pending}, {"topology", snapshot}};
      const auto context = snapshot_handoff_context();
      if (context.machine_host && context.generation && !context.boot_id.empty()) {
        record["machine_handoff"] = {{"boot_id", context.boot_id}, {"generation", context.generation},
                                     {"role", context.role}, {"physical_identities", handoff_identities ?
                                       *handoff_identities : physical_connector_identities(snapshot)}};
      }
      if (greeter_handoff) record["greeter_handoff"] = true;
      return statefile::save_linux_display_snapshot(record.dump());
    }

    bool load_snapshot_if_needed(state_t &manager) {
      if (manager.snapshot_loaded) {
        return true;
      }
      manager.snapshot_loaded = true;
      if (const auto saved = statefile::load_linux_display_snapshot()) {
        bool restore_pending = false;
        auto snapshot = snapshot_policy::decode<json>(*saved, snapshot_owner(), &restore_pending, &manager.snapshot_legacy_record);
        if (!snapshot) {
          const auto current = query_configuration();
          if (current) {
            snapshot = handoff_policy::adopt(*saved, snapshot_owner(), snapshot_handoff_context(), *current,
                                             physical_connector_identities(*current));
          }
          if (snapshot) {
            const auto identities = json::parse(*saved).at("machine_handoff").at("physical_identities").get<std::map<std::string, std::string>>();
            // Rebind durable intent before a new session can acquire outputs.
            // Carry the identities actually validated above; a fresh EDID read
            // must not bless a replacement monitor with the greeter's layout.
            if (!persist_snapshot(*snapshot, true, true, &identities)) {
              manager.snapshot_loaded = false;
              BOOST_LOG(error) << "Linux private display: cannot persist the greeter topology handoff; refusing display acquisition.";
              return false;
            }
            manager.snapshot = std::move(snapshot);
            manager.snapshot_greeter_handoff = true;
            manager.snapshot_physical_identities = identities;
            BOOST_LOG(info) << "Linux private display: adopted pending physical topology from the preceding machine greeter.";
          } else {
            BOOST_LOG(warning) << "Linux private display: ignoring unusable or different-session saved topology.";
          }
        } else if (restore_pending) {
          const auto context = snapshot_handoff_context();
          if (context.machine_host && context.role == "greeter") {
            const auto current = query_configuration();
            const auto refreshed = current ? handoff_policy::refresh_greeter_generation(
              *saved, snapshot_owner(), context, *current, physical_connector_identities(*current)) : std::nullopt;
            if (refreshed && !statefile::save_linux_display_snapshot(refreshed->dump())) {
              manager.snapshot_loaded = false;
              BOOST_LOG(error) << "Linux private display: cannot persist the rebound greeter generation; refusing display acquisition.";
              return false;
            }
          }
          const auto record = json::parse(*saved, nullptr, false);
          const auto handoff = record.find("greeter_handoff");
          const bool greeter_handoff = handoff != record.end() && handoff->is_boolean() && handoff->get<bool>();
          std::map<std::string, std::string> identities;
          if (greeter_handoff) {
            try {
              identities = record.at("machine_handoff").at("physical_identities").get<std::map<std::string, std::string>>();
            } catch (...) {
              manager.snapshot_loaded = false;
              BOOST_LOG(error) << "Linux private display: invalid persisted greeter handoff identities; refusing display acquisition.";
              return false;
            }
          }
          manager.snapshot = std::move(snapshot);
          manager.snapshot_greeter_handoff = greeter_handoff;
          manager.snapshot_physical_identities = std::move(identities);
        }
      }
      return true;
    }

    json staged_layout_signature(const json &configuration) {
      return restore_policy::staged_layout_signature(physical_topology_signature(configuration));
    }

    bool snapshot_configuration_if_needed(state_t &manager, const json &configuration) {
      if (!load_snapshot_if_needed(manager)) return false;
      if (manager.snapshot && manager.staged_layout &&
          manager.staged_layout->destination_for(staged_layout_signature(configuration))) return true;
      bool refreshed = false;
      if (!handoff_policy::capture(manager.snapshot, configuration, private_output_set(), !manager.reservations.empty(), manager.snapshot_greeter_handoff, [&](const json &snapshot) {
            refreshed = persist_snapshot(snapshot);
            return refreshed;
          })) {
        BOOST_LOG(error) << "Linux private display: cannot persist the desktop before changing outputs.";
        return false;
      }
      if (refreshed) {
        manager.staged_layout.reset();
        manager.snapshot_greeter_handoff = false;
        manager.snapshot_physical_identities.clear();
      }
      return true;
    }

    std::optional<std::string> reserve_output(
      state_t &manager,
      const std::string &identity,
      const bool no_active_sessions,
      const bool reuse_active_reservation = true
    ) {
      // Check ownership before a new client can claim a previously released name.
      manager.reserved_capture.forget_if_released(manager.reservations, &reservation_t::name);
      const auto connect = [&](const std::string &name) {
        const auto configuration = query_configuration();
        // Refresh idle preferences and persist ownership before hotplug.
        if (!configuration || !snapshot_configuration_if_needed(manager, *configuration)) {
          BOOST_LOG(error) << "Linux private display: cannot save the desktop before connecting " << name << '.';
          return restore_policy::connection_result_e::failed;
        }
        return restore_policy::connect_with_snapshot_and_publication(manager.snapshot, [&]() {
          return manager.snapshot;
        }, [&] {
          return connect_managed_output(name);
        }, [&] {
          if (wait_for_output_publication(name)) return true;
          BOOST_LOG(error) << "Linux private display: " << name
                           << " did not publish in KScreen after broker connection; preserving the admitted connector and saved topology for guarded restoration.";
          return false;
        });
      };
      // A later launch can cancel an accepted whole-desktop restore. Reuse
      // its unowned slot through the usual exact reservation checks, without
      // disconnecting what may still be the last working scanout.
      if (!manager.reservations.contains(identity)) {
        const auto &pool = config::video.dd.virtual_display_outputs;
        for (auto it = manager.reservations.begin(); it != manager.reservations.end(); ++it) {
          const auto &lease = it->second;
          if (!lease.cleanup_pending || (!pool.empty() && std::ranges::find(pool, lease.name) == pool.end())) continue;
          if (std::ranges::any_of(manager.reservations, [&](const auto &entry) {
                return entry.first != it->first && entry.second.name == lease.name;
              })) continue;
          if (lease.managed_connector) {
            if (!lease.still_present()) continue;
          } else {
            const auto current = query_configuration();
            if (pool.empty() || !current || !same_disabled_dummy(lease, *current)) continue;
          }
          if (manager.newly_connected_reservations.erase(it->first)) manager.newly_connected_reservations.insert(identity);
          auto slot = manager.reservations.extract(it);
          slot.key() = identity;
          manager.reservations.insert(std::move(slot));
          break;
        }
      }
      if (const auto existing = manager.reservations.find(identity); existing != manager.reservations.end()) {
        const auto &reservation = existing->second;
        if (!reservation.still_present()) return std::nullopt;
        if (const auto configuration = query_configuration()) {
          if (const auto *output = find_output(*configuration, reservation.name); output && connected(*output)) {
            return reservation.name;
          }
        }
        if (reservation.managed_connector) {
          const auto connection = connect(reservation.name);
          if (connection != restore_policy::connection_result_e::failed) {
            manager.newly_connected_reservations.insert(identity);
            if (connection == restore_policy::connection_result_e::published) return reservation.name;
          }
          // Keep the acquired identity through failed and unpublished reconnects.
          // A replacement connector must be acquired by a new reservation.
          return std::nullopt;
        }
        // A failed observation cannot give a paused game a different connector.
        if (reservation.cleanup_pending || manager.reserved_capture.bound_to(existing->second.name)) return std::nullopt;
        manager.reservations.erase(existing);
      }

      // A Linux compositor owns one global desktop topology. While another stream is
      // active, keep capturing the already-active private desktop instead of modesetting
      // a second per-client connector and invalidating the first stream's exclusive layout.
      if (reuse_active_reservation && !no_active_sessions && !manager.reservations.empty()) {
        const auto &active_output = manager.reservations.begin()->second;
        if (!active_output.still_present()) return std::nullopt;
        if (const auto configuration = query_configuration()) {
          if (const auto *output = find_output(*configuration, active_output.name); output && connected(*output) && enabled(*output)) {
            manager.reservations.emplace(identity, active_output);
            return active_output.name;
          }
        }
      }

      std::set<std::string> used;
      for (const auto &[_, output] : manager.reservations) {
        used.insert(output.name);
      }
      if (linux_display::hyprland_kms_session()) return std::nullopt;
      const auto managed_outputs = discover_managed_outputs();
      const auto candidates = config::video.dd.virtual_display_outputs.empty() ? managed_outputs : config::video.dd.virtual_display_outputs;
      for (const auto &candidate : candidates) {
        if (used.contains(candidate)) continue;
        if (std::ranges::find(managed_outputs, candidate) != managed_outputs.end()) {
          const auto connector = kms::find_managed_connector(candidate);
          if (!connector) continue;
          const auto connection = connect(candidate);
          if (connection != restore_policy::connection_result_e::failed) {
            manager.reservations.emplace(identity, reservation_t {
              .name = candidate,
              .managed_connector = connector,
              .cleanup_pending = connection != restore_policy::connection_result_e::published,
            });
            manager.newly_connected_reservations.insert(identity);
            if (connection == restore_policy::connection_result_e::published) return candidate;
            return std::nullopt;
          }
          continue;
        }
        if (const auto configuration = query_configuration()) {
          if (const auto *output = find_output(*configuration, candidate); output && connected(*output)) {
            std::optional<std::string> disabled_dummy;
            if (!enabled(*output)) {
              const auto physical = physical_connector_identities(*configuration);
              if (const auto it = physical.find(candidate); it != physical.end()) disabled_dummy = it->second;
            }
            manager.reservations.emplace(identity, reservation_t {
              .name = candidate,
              .disabled_dummy_identity = std::move(disabled_dummy),
            });
            return candidate;
          }
        }
      }
      return std::nullopt;
    }
  }  // namespace

  void restore_after_failed_preparation() {
    const auto delay = cleanup_policy::failed_preparation_restore_delay(
      proc::proc.current_app_id() > 0,
      config::video.dd.config_revert_on_disconnect,
      config::video.dd.paused_virtual_display_timeout_secs,
      config::video.dd.config_revert_delay);
    if (delay) schedule_revert(*delay, "failed display preparation");
  }

  bool initialize() {
    auto target_mutation = display_target::leases().begin_mutation();
    if (!target_mutation) return false;
    if (process_shutdown_preserve_requested()) {
      return false;
    }
    const auto private_names = private_output_set();
    if (private_names.empty()) {
      BOOST_LOG(info) << "Linux private display: no managed or explicitly reserved outputs are provisioned.";
      return false;
    }

    auto configuration = query_configuration();
    if (!configuration) {
      return false;
    }

    auto &manager = state();
    std::lock_guard lock {manager.mutex};
    if (!load_snapshot_if_needed(manager)) return false;
    const auto startup = snapshot_policy::prepare_startup(manager.snapshot, *configuration, private_names, [](const json &snapshot) {
      return persist_snapshot(snapshot, false);
    }, manager.snapshot_legacy_record);
    if (startup == snapshot_policy::startup_action_e::recover) {
      // Hot-unplug can precede KWin's final baseline reapply. The durable
      // marker owns that unfinished restore even after every private output
      // has disconnected; never refresh it from the interrupted topology.
      schedule_revert({}, "recover saved topology after host restart");
      BOOST_LOG(info) << "Linux private display: queued saved topology recovery for the current session.";
      return true;
    }
    if (startup == snapshot_policy::startup_action_e::failed) {
      return false;
    }

    // A normal idle pool is dormant, but a restart may follow a failed
    // compositor handoff. Never hot-unplug the last framebuffer that the
    // selected capture backend can actually enumerate.
    const auto managed_outputs = discover_managed_outputs();
    const std::set<std::string> managed_names {managed_outputs.begin(), managed_outputs.end()};
    std::set<std::string> preserved_private_outputs;
    for (const auto &name : managed_outputs) {
      // Each hotplug may load a different remembered KWin topology. Never
      // reuse the previous connector's guard observation for another unplug.
      configuration = query_configuration();
      if (!configuration) return false;
      const auto *output = find_output(*configuration, name);
      if (!output || !connected(*output)) continue;
      const auto capture_outputs = capture_output_names();
      std::set<std::string> physical_names;
      for (const auto &present : (*configuration)["outputs"]) {
        const auto physical_name = present.value("name", std::string {});
        if (connected(present) && enabled(present) && !private_names.contains(physical_name)) physical_names.insert(physical_name);
      }
      const auto guard = restore_policy::select_capture_ready_guard(*configuration, physical_names, capture_outputs);
      if (!guard) {
        preserved_private_outputs.insert(name);
        BOOST_LOG(warning) << "Linux private display: preserving connected " << name
                           << " during startup because no physical capture output is ready.";
        continue;
      }
      if (!restore_policy::retire_with_capture_guard(true, [&] { return guard; }, [&](const std::string &guard_name) {
            const auto current = query_configuration();
            const auto *physical = current ? find_output(*current, guard_name) : nullptr;
            return physical && connected(*physical) && enabled(*physical);
          }, [] {
            return !process_shutdown_preserve_requested() && restore_allowed();
          }, [&] { return disconnect_managed_output(name); })) {
        BOOST_LOG(error) << "Linux private display: could not safely disconnect stale pool output " << name << '.';
        return false;
      }
      if (!wait_for_configuration([&](const json &current) {
            const auto *present = find_output(current, name);
            return !present || !connected(*present);
          }, true)) {
        BOOST_LOG(error) << "Linux private display: startup hotplug did not settle for " << name << "; preserving remaining connectors.";
        return false;
      }
    }

    configuration = query_configuration();
    if (!configuration) {
      return false;
    }

    std::set<std::string> physical_names;
    for (const auto &output : (*configuration)["outputs"]) {
      const auto name = output.value("name", std::string {});
      if (connected(output) && enabled(output) && !private_names.contains(name)) physical_names.insert(name);
    }
    if (!physical_names.empty()) {
      std::vector<std::string> disable_stale;
      for (const auto &name : private_names) {
        if (preserved_private_outputs.contains(name)) {
          continue;
        }
        // Managed connectors were already hot-unplugged through the broker.
        // KScreen can briefly retain a stale JSON object after that hotplug;
        // do not send a modeset to an output which no longer exists.
        if (managed_names.contains(name)) {
          continue;
        }
        if (const auto *output = find_output(*configuration, name); output && connected(*output) && enabled(*output)) {
          disable_stale.push_back("output." + name + ".disable");
        }
      }
      if (!disable_stale.empty() && !restore_policy::retire_with_capture_guard(true, [&]() -> std::optional<std::string> {
            const auto current = query_configuration();
            if (!current) return std::nullopt;
            const auto capture_outputs = capture_output_names();
            return restore_policy::select_capture_ready_guard(*current, physical_names, capture_outputs);
          }, [&](const std::string &guard) {
            const auto current = query_configuration();
            const auto *output = current ? find_output(*current, guard) : nullptr;
            return output && connected(*output) && enabled(*output);
          }, [] {
            return !process_shutdown_preserve_requested() && restore_allowed();
          }, [&] {
            return execute_configuration(disable_stale, "startup cleanup");
          })) {
        return false;
      }
    }

    BOOST_LOG(info) << "Linux private display: ready with " << private_names.size() << " private output(s).";
    return true;
  }

  prepare_result_t prepare_session(
    rtsp_stream::launch_session_t &session,
    const bool no_active_sessions,
    const bool allow_display_changes
  ) {
    auto target_mutation = display_target::leases().begin_mutation();
    if (!target_mutation) return {.requested = true, .error = "Exact target borrowers still hold display leases."};
    prepare_result_t result;
    session.exclusive_private_capture.reset();

    if (!session.display_power_guard) {
      session.display_power_guard = display_power::acquire();
    }
    if (!session.display_power_guard) {
      result.requested = true;
      result.error = "The desktop display could not be woken for streaming";
      session.virtual_display_failed = true;
      return result;
    }
    const auto mode = session.virtual_display_mode_override.value_or(config::video.virtual_display_mode);
    const bool config_requests_virtual = mode != config::video_t::virtual_display_mode_e::disabled;
    const bool client_requests_virtual = session.client_virtual_display_override.value_or(session.client_requests_virtual_display);
    const bool explicit_physical = session.client_virtual_display_override && !*session.client_virtual_display_override;
    const bool app_requests_virtual = session.virtual_display;
    result.requested = app_requests_virtual || client_requests_virtual || (config_requests_virtual && !explicit_physical);
    if (session.output_name_override && !session.output_name_override->empty() && !app_requests_virtual && !client_requests_virtual) {
      // An app's virtual output alias must respect the paired client's earlier physical choice.
      result.requested = session.display_preparation_client_virtual_override != false &&
                         proc::display_policy::virtual_display_override(session).value_or(false);
    }

    session.virtual_display = false;
    session.virtual_display_failed = false;
    session.virtual_display_device_id.clear();
    session.virtual_display_ready_since.reset();
    session.virtual_display_hdr_enabled.reset();
    session.virtual_display_recreated_on_demand = false;
    session.virtual_display_needs_resume_apply = false;
    if (!result.requested) {
      return result;
    }

    cleanup_policy::prepare_with_restore_on_failure(cancel_scheduled_revert, [&] {
      auto &manager = state();
      std::lock_guard lock {manager.mutex};
      const bool shared = mode == config::video_t::virtual_display_mode_e::shared;
      const auto identity = reservation_identity(session, shared);
      const auto previous = manager.reservations.find(identity);
      const bool had_reservation = previous != manager.reservations.end();
      const bool already_bound = had_reservation && manager.reserved_capture.bound_to(previous->second.name);
      result.reused_private_capture = already_bound && !previous->second.cleanup_pending;
      const auto output_name = reserve_output(manager, identity, no_active_sessions, shared);
      if (!output_name) {
        result.error = "No unreserved Linux private display could be connected";
      } else {
        const auto configuration = query_configuration();
        const auto *output = configuration ? find_output(*configuration, *output_name) : nullptr;
        if (!output || !connected(*output)) {
          result.error = "The leased Linux private display was not published by KScreen";
        }
#ifdef SUNSHINE_BUILD_DRM
        const auto layout = session.virtual_display_layout_override.value_or(config::video.virtual_display_layout);
        if (result.error.empty() && (config::video.capture.empty() || config::video.capture == "kms") &&
            linux_private_display_capture::exclusive_output(layout == config::video_t::virtual_display_layout_e::exclusive,
                                                           *output_name, manager.reservations, &reservation_t::name)) {
          session.exclusive_private_capture = manager.reserved_capture.bind(*output_name, [](const std::string &name) {
            return connector_sysfs_path(name, true);
          });
          const auto &reservation = manager.reservations.at(identity);
          if (!session.exclusive_private_capture || !reservation.still_present() ||
              (reservation.managed_connector && !reservation.matches_capture_target(*session.exclusive_private_capture))) {
            result.error = "Could not identify the DRM card for private streaming display '" + *output_name + "'.";
          } else if (already_bound) {
            const auto status = manager.reserved_capture.connection_status();
            // A disconnected connector can keep its old CRTC until the compositor processes hotplug.
            const bool available = status ? *status : capture_output_available(
              *output_name, session.exclusive_private_capture, std::chrono::steady_clock::now() + output_verification_timeout);
            if (!available) {
              result.error = "Reserved private streaming display '" + *session.exclusive_private_capture + "' is unavailable.";
            }
          }
        }
#endif
        if (!result.error.empty()) {
          if (!had_reservation) {
            manager.reservations.at(identity).cleanup_pending = true;
          }
          // Guarded restoration handles new acquisitions. A failed resume leaves
          // a previously qualified reservation with its original owner.
          session.virtual_display_failed = true;
          return false;
        }
        // Reusing a live monitor never gives this launch rollback authority.
        // A pending lease, however, has already lost its previous owner.
        auto &lease = manager.reservations.at(identity);
        lease.prepared_by = (!had_reservation || lease.cleanup_pending) ? std::optional {session.id} : std::nullopt;
        lease.cleanup_pending = false;
        result.active = true;
        result.output_name = *output_name;
        session.virtual_display = true;
        session.virtual_display_device_id = *output_name;
        const bool capture_available = capture_output_available(*output_name, session.exclusive_private_capture, std::chrono::steady_clock::now() + output_verification_timeout);
        session.virtual_display_recreated_on_demand =
          resume_policy::requires_apply(
            manager.newly_connected_reservations.contains(identity),
            enabled(*output),
            capture_available
          );
        const auto guard = manager.protected_retirement.load();
        const bool unqualified_resume = no_active_sessions && guard && guard->identity == identity &&
          guard->gate->source.name == *output_name && std::ranges::any_of(guard->physical, [&](const auto &name) {
            const auto *prior = find_output(*configuration, name);
            return prior && connected(*prior) && enabled(*prior);
          });
        if (unqualified_resume) discard_encoded_retirement();
        session.virtual_display_needs_resume_apply = session.virtual_display_recreated_on_demand || unqualified_resume;
        if (enabled(*output) && !capture_available) {
          BOOST_LOG(warning) << "Linux private display: " << *output_name
                             << " is enabled in KScreen but unavailable to capture; requiring activation before resume.";
        }
        if (enabled(*output) && capture_available && (!allow_display_changes || shared)) {
          const bool requested_hdr = rtsp_stream::effective_hdr_requested(session);
          const bool current_hdr = output_hdr_capable(output, *output_name) && output->value("hdr", false);
          if (rtsp_stream::hdr_capture_required(session, config::video) && !current_hdr) session.force_sdr = true;
          session.virtual_display_hdr_enabled = requested_hdr && current_hdr;
          session.virtual_display_ready_since = std::chrono::steady_clock::now();
        }
      }
      return result.active;
    }, restore_after_failed_preparation);

    if (!result.active) {
      session.virtual_display_failed = true;
      BOOST_LOG(error) << "Linux private display: " << result.error;
    } else {
      BOOST_LOG(info) << "Linux private display: reserved " << result.output_name
                      << " for client '" << session.client_name << "'.";
    }
    return result;
  }

  std::optional<std::string> capture_start_error(const rtsp_stream::launch_session_t &session) {
#ifdef SUNSHINE_BUILD_DRM
    if (const auto &target = session.exclusive_private_capture) {
      const auto separator = target->find(':');
      const auto entry = target->substr(0, separator) + '-' + session.virtual_display_device_id;
      std::ifstream enabled {std::filesystem::path {"/sys/class/drm"} / entry / "enabled"};
      std::string value;
      if (enabled >> value && value == "enabled") return std::nullopt;

      if (wait_for_capture_publication(session.virtual_display_device_id, target)) return std::nullopt;
#ifdef SUNSHINE_BUILD_SESSION_KWIN_CAPTURE
      if (normal_sdr_recovery_allowed(session) && session_sdr_frame_published(*target, session_capture_fps(session))) return std::nullopt;
#endif
      return "Private streaming display '" + *target + "' is unavailable for capture.";
    }
#endif
    return std::nullopt;
  }

  bool apply_session(rtsp_stream::launch_session_t &session) {
    auto target_mutation = display_target::leases().begin_mutation();
    if (!target_mutation) return false;
    if (!session.virtual_display || session.virtual_display_device_id.empty()) {
      return true;
    }
    if (const auto pending = state().pending_retirement.load()) {
      if (!pending->gate->cancelled() && pending->gate->source.name == session.virtual_display_device_id) {
        // The owner already prepared this target. Joining/resuming cannot
        // disable its previous monitors or qualify the owner's negotiation.
        return publish_current_session_state(session);
      }
      return false;
    }

    diagnostic_policy::trace_t diagnostic_trace;
    std::optional<display_device::Resolution> diagnostic_requested_resolution;
    std::optional<double> diagnostic_requested_refresh_hz;
    std::optional<display_device::Resolution> diagnostic_selected_mode_size;
    std::optional<double> diagnostic_selected_mode_refresh_hz;
    std::optional<double> diagnostic_expected_refresh_hz;
    std::optional<double> diagnostic_expected_scale;
    std::optional<bool> diagnostic_expected_hdr;
    std::optional<bool> expected_wcg;
    std::string diagnostic_refresh_selection = "unresolved";
    std::string_view diagnostic_last_readback_stage = "not_observed";
    std::string diagnostic_mode_id;
    std::string diagnostic_current_mode_id;
    std::optional<std::pair<std::uint32_t, std::uint32_t>> diagnostic_current_mode_size;
    std::optional<double> diagnostic_current_refresh_hz;
    std::optional<double> diagnostic_current_scale;
    std::optional<bool> diagnostic_current_hdr;

    const auto observe_readback = [&](const bool query_available, const json *output, const bool during_fallback = false) {
      diagnostic_current_mode_id.clear();
      diagnostic_current_mode_size.reset();
      diagnostic_current_refresh_hz.reset();
      diagnostic_current_scale.reset();
      diagnostic_current_hdr.reset();

      diagnostic_policy::readback_facts_t facts;
      facts.query_available = query_available;
      facts.requested_mode_known = !diagnostic_mode_id.empty();
      facts.output_present = output != nullptr;
      if (output) {
        const auto connection = output->find("connected");
        facts.connection_observed = connection != output->end() && connection->is_boolean();
        if (facts.connection_observed) {
          facts.output_connected = connection->get<bool>();
        }
        const auto enabled_value = output->find("enabled");
        facts.enabled_observed = enabled_value != output->end() && enabled_value->is_boolean();
        if (facts.enabled_observed) {
          facts.output_enabled = enabled_value->get<bool>();
        }
        const auto observed_mode_id = diagnostic_policy::current_mode_id(*output);
        facts.mode_id_observed = observed_mode_id.has_value();
        if (observed_mode_id) {
          diagnostic_current_mode_id = *observed_mode_id;
          diagnostic_current_mode_size = diagnostic_policy::current_mode_size(*output, diagnostic_current_mode_id);
          diagnostic_current_refresh_hz = mode_refresh_hz(*output, diagnostic_current_mode_id);
        }
        const auto scale_value = output->find("scale");
        if (scale_value != output->end() && scale_value->is_number()) {
          const auto scale = scale_value->get<double>();
          if (std::isfinite(scale)) {
            diagnostic_current_scale = scale;
          }
        }
        const auto hdr_value = output->find("hdr");
        if (hdr_value != output->end() && hdr_value->is_boolean()) {
          diagnostic_current_hdr = hdr_value->get<bool>();
        }

        if (facts.mode_id_observed && !diagnostic_mode_id.empty()) {
          facts.mode_id_matches = diagnostic_current_mode_id == diagnostic_mode_id;
        }
        facts.size_required = diagnostic_requested_resolution.has_value();
        facts.size_observed = diagnostic_current_mode_size.has_value();
        if (diagnostic_requested_resolution) {
          facts.size_matches = facts.size_observed &&
                               diagnostic_current_mode_size->first == diagnostic_requested_resolution->m_width &&
                               diagnostic_current_mode_size->second == diagnostic_requested_resolution->m_height;
        }
        facts.refresh_required = diagnostic_refresh_selection != "unspecified";
        facts.refresh_expected = diagnostic_expected_refresh_hz.has_value();
        facts.refresh_observed = diagnostic_current_refresh_hz.has_value();
        if (diagnostic_expected_refresh_hz && diagnostic_current_refresh_hz) {
          facts.refresh_matches = mode_policy::refresh_matches(
            *diagnostic_current_refresh_hz,
            *diagnostic_expected_refresh_hz
          );
        }
        facts.scale_required = diagnostic_expected_scale.has_value();
        facts.scale_observed = diagnostic_current_scale.has_value();
        if (diagnostic_expected_scale && diagnostic_current_scale) {
          facts.scale_matches = std::abs(*diagnostic_current_scale - *diagnostic_expected_scale) < 0.01;
        }
        facts.hdr_required = diagnostic_expected_hdr.has_value();
        facts.hdr_observed = diagnostic_current_hdr.has_value();
        if (diagnostic_expected_hdr && diagnostic_current_hdr) {
          facts.hdr_matches = *diagnostic_current_hdr == *diagnostic_expected_hdr;
        }
      }
      diagnostic_policy::record_readback(diagnostic_trace, facts, during_fallback);
      diagnostic_last_readback_stage = during_fallback ? "fallback" : "kscreen_readback";
    };

    const auto log_mode_diagnostic = [&](const std::string_view outcome) {
      const auto resolution_override = session.resolution_override ?
                                         std::to_string(session.resolution_override->width) + "x" +
                                           std::to_string(session.resolution_override->height) :
                                         "none";
      const auto requested_resolution = diagnostic_requested_resolution ?
                                          std::to_string(diagnostic_requested_resolution->m_width) + "x" +
                                            std::to_string(diagnostic_requested_resolution->m_height) :
                                          "unresolved";
      const auto selected_resolution = diagnostic_selected_mode_size ?
                                         std::to_string(diagnostic_selected_mode_size->m_width) + "x" +
                                           std::to_string(diagnostic_selected_mode_size->m_height) :
                                         "unavailable";
      const auto requested_refresh_hz = diagnostic_refresh_selection == "prefer_highest" ?
                                          "highest" : diagnostic_requested_refresh_hz ?
                                            std::to_string(*diagnostic_requested_refresh_hz) :
                                            "unspecified";
      const auto selected_refresh_hz = diagnostic_selected_mode_refresh_hz ?
                                         std::to_string(*diagnostic_selected_mode_refresh_hz) :
                                         "unavailable";
      const auto expected_refresh_hz = diagnostic_expected_refresh_hz ?
                                         std::to_string(*diagnostic_expected_refresh_hz) :
                                         "unavailable";
      const auto current_mode_size = diagnostic_current_mode_size ?
                                       std::to_string(diagnostic_current_mode_size->first) + "x" +
                                         std::to_string(diagnostic_current_mode_size->second) :
                                       "unavailable";
      const auto current_refresh_hz = diagnostic_current_refresh_hz ?
                                        std::to_string(*diagnostic_current_refresh_hz) :
                                        "unavailable";
      const auto current_scale = diagnostic_current_scale ?
                                   std::to_string(*diagnostic_current_scale) :
                                   "unavailable";
      const auto current_hdr = diagnostic_current_hdr ?
                                 (*diagnostic_current_hdr ? "true" : "false") :
                                 "unavailable";
      const auto expected_scale = diagnostic_expected_scale ?
                                    std::to_string(*diagnostic_expected_scale) :
                                    "unspecified";
      const auto expected_hdr = diagnostic_expected_hdr ?
                                  (*diagnostic_expected_hdr ? "true" : "false") :
                                  "unspecified";
      BOOST_LOG(info) << "Linux private display [" << session.id << "]: mode_diagnostic outcome=" << outcome
                      << " output=" << session.virtual_display_device_id
                      << " rtsp_viewport=" << session.width << 'x' << session.height
                      << " stream_fps=" << session.fps
                      << " client_display_mode_override=" << (session.client_display_mode_override ? "true" : "false")
                      << " client_display_refresh_millihz=" << session.client_display_refresh_millihz
                      << " resolution_override=" << resolution_override
                      << " requested_kscreen_resolution=" << requested_resolution
                      << " selected_mode_resolution=" << selected_resolution
                      << " requested_refresh_hz=" << requested_refresh_hz
                      << " selected_mode_refresh_hz=" << selected_refresh_hz
                      << " expected_readback_refresh_hz=" << expected_refresh_hz
                      << " refresh_selection=" << diagnostic_refresh_selection
                      << " primary_apply=" << diagnostic_policy::name(diagnostic_trace.primary)
                      << " isolated_layout_retry=" << diagnostic_policy::name(diagnostic_trace.isolated_layout_retry)
                      << " hdr_activation=" << diagnostic_policy::name(diagnostic_trace.hdr_activation)
                      << " pre_fallback_readback=" << diagnostic_policy::name(diagnostic_trace.pre_fallback_readback)
                      << " final_readback=" << diagnostic_policy::name(diagnostic_trace.readback)
                      << " fallback_readback=" << diagnostic_policy::name(diagnostic_trace.fallback_readback)
                      << " fallback=" << diagnostic_policy::name(diagnostic_trace.fallback)
                      << " requested_mode_id=" << (diagnostic_mode_id.empty() ? "unavailable" : diagnostic_mode_id)
                      << " last_observed_stage=" << diagnostic_last_readback_stage
                      << " last_observed_mode_id=" << (diagnostic_current_mode_id.empty() ? "unavailable" : diagnostic_current_mode_id)
                      << " last_observed_mode_size=" << current_mode_size
                      << " last_observed_refresh_hz=" << current_refresh_hz
                      << " last_observed_scale=" << current_scale
                      << " expected_scale=" << expected_scale
                      << " last_observed_hdr=" << current_hdr
                      << " expected_hdr=" << expected_hdr << '.';
    };

    const auto run_session_configuration = [&](
                                             const std::vector<std::string> &arguments,
                                             const std::string_view operation,
                                             const diagnostic_policy::configuration_e diagnostic_operation
                                           ) {
      if (arguments.empty()) {
        return true;
      }
      const bool succeeded = execute_configuration(arguments, operation);
      diagnostic_policy::record_configuration_result(diagnostic_trace, succeeded, diagnostic_operation);
      BOOST_LOG(info) << "Linux private display [" << session.id << "]: KScreen operation=" << operation
                      << " result=" << (succeeded ? "succeeded" : "failed") << '.';
      return succeeded;
    };

    auto &manager = state();
    const auto display_mode = session.virtual_display_mode_override.value_or(config::video.virtual_display_mode);
    const auto identity = reservation_identity(session, display_mode == config::video_t::virtual_display_mode_e::shared);
    reservation_t reservation;
    {
      std::lock_guard lock {manager.mutex};
      const auto it = manager.reservations.find(identity);
      if (it == manager.reservations.end() || it->second.name != session.virtual_display_device_id) return false;
      reservation = it->second;
    }
    if (!reservation.still_present()) return false;
    const auto use_current_output = [&]() {
      // Capture availability is authoritative. A failed KScreen query or
      // preference verification must not veto a still-capturable output.
      // Keep the leased target: another client's display is not a substitute.
      diagnostic_policy::begin_fallback(diagnostic_trace);
      diagnostic_trace.fallback = diagnostic_policy::fallback_e::not_used;
      if (!reservation.still_present() || !wait_for_capture_publication(session.virtual_display_device_id, session.exclusive_private_capture)) {
        diagnostic_trace.fallback = diagnostic_policy::fallback_choice(false);
        BOOST_LOG(error) << "Linux private display: no usable current capture output on "
                         << session.virtual_display_device_id << '.';
        log_mode_diagnostic("no_capture_output");
        return false;
      }
      const auto current = query_configuration();
      const auto *output = current ? find_output(*current, session.virtual_display_device_id) : nullptr;
      observe_readback(current.has_value(), output, true);
      diagnostic_trace.fallback = diagnostic_policy::fallback_choice(true);
      if (output) {
        const bool current_hdr = output->value("hdr", false) &&
                                 output_hdr_capable(nullptr, session.virtual_display_device_id);
        if (current_hdr && expected_wcg == true && linux_hdr::observed_wcg(output) != true) {
          BOOST_LOG(warning) << "Linux private display: HDR wide color gamut could not be verified on "
                             << session.virtual_display_device_id << '.';
        }
        if (rtsp_stream::hdr_capture_required(session, config::video) && !current_hdr) {
          session.force_sdr = true;
        }
        session.virtual_display_hdr_enabled = current_hdr;
      } else {
        // Unknown metadata is not proof of SDR. Let capture/encoder probing
        // determine the usable format instead of claiming an applied HDR state.
        session.virtual_display_hdr_enabled.reset();
      }
      session.virtual_display_ready_since = std::chrono::steady_clock::now();
      session.virtual_display_recreated_on_demand = false;
      session.virtual_display_needs_resume_apply = true;
      BOOST_LOG(warning) << "Linux private display: continuing capture on " << session.virtual_display_device_id
                         << " with its current settings after display configuration failed.";
      log_mode_diagnostic("current_settings_fallback");
      return true;
    };

    auto configuration = query_configuration();
    if (!configuration) {
      return use_current_output();
    }
    const auto *target_before = find_output(*configuration, session.virtual_display_device_id);
    if (!target_before || !connected(*target_before)) {
      BOOST_LOG(error) << "Linux private display: reserved output disappeared: " << session.virtual_display_device_id;
      return use_current_output();
    }

    std::set<std::string> reserved_outputs;
    std::optional<double> saved_scale;
    bool newly_connected = false;
    {
      std::lock_guard lock {manager.mutex};
      if (!snapshot_configuration_if_needed(manager, *configuration)) {
        observe_readback(true, target_before);
        log_mode_diagnostic("snapshot_failed");
        return false;
      }
      for (const auto &[_, peer] : manager.reservations) {
        reserved_outputs.insert(peer.name);
      }
      newly_connected = manager.newly_connected_reservations.contains(identity);
      if (config::video.dd.virtual_display_scale_percent == 0 &&
          (newly_connected || !enabled(*target_before))) {
        saved_scale = retained_scale(manager, identity);
      }
    }


    auto effective_video = config::video;
    effective_video.output_name = session.virtual_display_device_id;
    effective_video.dd.configuration_option = proc::display_policy::effective_preparation(
      config::video.dd.configuration_option, session
    );
    const auto parsed = display_device::parse_configuration(effective_video, session);
    if (std::holds_alternative<display_device::failed_to_parse_tag_t>(parsed)) {
      BOOST_LOG(error) << "Linux private display: failed to parse the requested display mode.";
      return use_current_output();
    }

    std::optional<display_device::Resolution> resolution;
    std::optional<display_device::FloatingPoint> refresh;
    std::optional<bool> parsed_hdr_state;
    if (const auto *request = std::get_if<display_device::SingleDisplayConfiguration>(&parsed)) {
      resolution = request->m_resolution;
      refresh = request->m_refresh_rate;
      if (request->m_hdr_state) {
        parsed_hdr_state = *request->m_hdr_state == display_device::HdrState::Enabled;
      }
    } else {
      resolution = display_device::Resolution {
        static_cast<unsigned int>(std::max(1, session.resolution_override ? session.resolution_override->width : session.width)),
        static_cast<unsigned int>(std::max(1, session.resolution_override ? session.resolution_override->height : session.height))
      };
      refresh = display_device::Rational {std::max(1000u, session_stream_millihz(session)), 1000u};
    }

    diagnostic_requested_resolution = resolution;
    const bool prefer_highest = refresh && floating_point(*refresh) >= 9999.0;
    if (refresh && !prefer_highest) {
      diagnostic_requested_refresh_hz = floating_point(*refresh);
    }
    diagnostic_refresh_selection = prefer_highest ? "prefer_highest" : refresh ? "requested" : "unspecified";

    auto mode_id = best_mode_id(*target_before, resolution, refresh);
    if (mode_policy::should_admit_requested_mode(
          resolution.has_value(),
          refresh.has_value(),
          prefer_highest,
          is_managed_output(session.virtual_display_device_id)
        )) {
      if (!admit_requested_mode(configuration, session.virtual_display_device_id, *resolution, *refresh)) {
        return use_current_output();
      }
      target_before = find_output(*configuration, session.virtual_display_device_id);
      if (!target_before) {
        return use_current_output();
      }
      mode_id = best_mode_id(*target_before, resolution, refresh);
    }
    diagnostic_mode_id = mode_id;
    if (!mode_id.empty()) {
      const auto [width, height] = mode_size(*target_before, mode_id);
      if (width > 0 && height > 0) {
        diagnostic_selected_mode_size = display_device::Resolution {width, height};
      }
      diagnostic_selected_mode_refresh_hz = mode_refresh_hz(*target_before, mode_id);
    }
    diagnostic_expected_refresh_hz = diagnostic_policy::expected_refresh_hz(
      diagnostic_requested_refresh_hz,
      diagnostic_selected_mode_refresh_hz,
      prefer_highest
    );
    if (mode_id.empty() || (resolution && refresh && !prefer_highest &&
                            is_managed_output(session.virtual_display_device_id) &&
                            !mode_matches_refresh(*target_before, mode_id, *refresh))) {
      BOOST_LOG(error) << "Linux private display: no compatible mode is available for "
                       << session.virtual_display_device_id;
      return use_current_output();
    }

    const auto private_names = private_output_set();
    const auto layout = session.virtual_display_layout_override.value_or(config::video.virtual_display_layout);
    // Remote Monitor peers retain their own connectors independently of the
    // normal game's exclusive preference. With no peer, preserve the ordinary
    // exclusive behavior.
    const bool has_reserved_peer = std::any_of(reserved_outputs.begin(), reserved_outputs.end(), [&](const auto &name) {
      return name != session.virtual_display_device_id;
    });
    const bool exclusive = layout == config::video_t::virtual_display_layout_e::exclusive && !has_reserved_peer;
    const bool primary = layout == config::video_t::virtual_display_layout_e::extended_primary ||
                         layout == config::video_t::virtual_display_layout_e::extended_primary_isolated;
    const bool isolated = layout == config::video_t::virtual_display_layout_e::extended_isolated ||
                          layout == config::video_t::virtual_display_layout_e::extended_primary_isolated;
    const auto target_prefix = "output." + session.virtual_display_device_id + ".";
    std::vector<std::string> arguments {
      target_prefix + "enable",
      target_prefix + "mode." + mode_id,
      target_prefix + "vrrpolicy.always",
    };
    std::set<std::string> retiring_outputs;
    std::vector<std::string> retirement_arguments;
    int interim_right_edge = 0;
    std::set<std::string> previous_physical;
    std::map<std::string, kms::managed_connector_t> unused_managed;

    const auto [mode_width, mode_height] = mode_size(*target_before, mode_id);
    const double target_scale = virtual_display_scale::effective_factor(
      config::video.dd.virtual_display_scale_percent,
      mode_width,
      mode_height,
      target_before->value("scale", 1.0),
      saved_scale
    );
    diagnostic_expected_scale = target_scale;
    arguments.push_back(target_prefix + "scale." + std::to_string(target_scale));

    int right_edge = 0;
    int bottom_edge = 0;
    int last_priority = 0;
    bool physical_output_lit = false;
    for (const auto &output : (*configuration)["outputs"]) {
      const auto name = output.value("name", std::string {});
      if (name == session.virtual_display_device_id || !connected(output)) {
        continue;
      }
      const auto prefix = "output." + name + ".";
      const bool is_private = private_names.contains(name);
      if (is_private ? !reserved_outputs.contains(name) : exclusive) {
        retiring_outputs.insert(name);
        retirement_arguments.push_back(prefix + "disable");
        if (enabled(output)) {
          if (const auto managed = kms::find_managed_connector(name)) {
            unused_managed.emplace(name, *managed);
          } else if (!mode_policy::managed_connector_name(name)) {
            previous_physical.insert(name);
          }
          const auto pos = output.value("pos", json::object());
          interim_right_edge = std::max(interim_right_edge, pos.value("x", 0) + logical_size(output).first);
        }
        continue;
      }
      if (enabled(output)) {
        physical_output_lit = physical_output_lit || !is_private;
        const auto pos = output.value("pos", json::object());
        const auto [width, height] = logical_size(output);
        right_edge = std::max(right_edge, pos.value("x", 0) + width);
        bottom_edge = std::max(bottom_edge, pos.value("y", 0) + height);
        last_priority = std::max(last_priority, output.value("priority", 0));
        if (!is_private && primary && output.value("priority", 0) > 0) {
          arguments.push_back(prefix + "priority." + std::to_string(output.value("priority", 0) + 1));
        }
      }
    }

#ifdef SUNSHINE_BUILD_DRM
    const bool defer_exclusive_retirement = exclusive && !previous_physical.empty() &&
      reservation.managed_connector && session.role == remote_session::role_e::game &&
      (config::video.capture.empty() || config::video.capture == "kms");
#else
    constexpr bool defer_exclusive_retirement = false;
#endif
    if (exclusive) {
      // KWin must present on the private connector while the previous desktop
      // still works. Move it to the origin when the exclusive topology commits.
      if (interim_right_edge > 0) {
        arguments.push_back(target_prefix + "position." + std::to_string(interim_right_edge) + ",0");
      }
      auto &placement = retirement_arguments.empty() ? arguments : retirement_arguments;
      placement.push_back(target_prefix + "position.0,0");
      if (!defer_exclusive_retirement) placement.push_back(target_prefix + "priority.1");
    } else {
      int x = right_edge;
      int y = 0;
      if (isolated) {
        const auto max_size = (*configuration).value("screen", json::object()).value("maxSize", json::object());
        const auto mode = std::find_if(target_before->at("modes").begin(), target_before->at("modes").end(), [&](const json &candidate) {
          return candidate.value("id", std::string {}) == mode_id;
        });
        const auto size = mode != target_before->at("modes").end() ? mode->value("size", json::object()) : json::object();
        x = std::max(right_edge, max_size.value("width", 64000) - static_cast<int>(size.value("width", 0) / target_scale));
        y = std::max(bottom_edge, max_size.value("height", 64000) - static_cast<int>(size.value("height", 0) / target_scale));
      }
      arguments.push_back(target_prefix + "position." + std::to_string(x) + "," + std::to_string(y));
      arguments.push_back(target_prefix + "priority." + std::to_string(primary ? 1 : std::max(1, last_priority + 1)));
    }

    const bool hdr_capable = output_hdr_capable(target_before, session.virtual_display_device_id);
    const auto hdr_policy = linux_hdr::resolve_output_state(
      parsed_hdr_state,
      hdr_capable,
      hdr_capable && target_before->value("hdr", false)
    );
    diagnostic_expected_hdr = hdr_policy.command;
    const bool separate_hdr = linux_hdr::requires_post_modeset_transaction(hdr_policy.command);
    if (hdr_policy.command && !separate_hdr) {
      arguments.push_back(target_prefix + "hdr.disable");
    }
    std::vector<std::string> hdr_arguments;
    if (separate_hdr) {
      hdr_arguments.push_back(target_prefix + "hdr.enable");
    }
    if (hdr_policy.command && linux_hdr::observed_wcg(target_before) && is_managed_output(session.virtual_display_device_id)) {
      // KWin can use PQ with native EDID primaries until WCG is enabled.
      // The HDR encoder expects the managed output to use BT.2020.
      expected_wcg = hdr_policy.command;
      auto &color_arguments = separate_hdr ? hdr_arguments : arguments;
      color_arguments.push_back(target_prefix + (*expected_wcg ? "wcg.enable" : "wcg.disable"));
    }
    const std::vector<std::string> hdr_rearm_arguments = linux_hdr::requires_hdr_rearm(hdr_policy.command, newly_connected) ?
      std::vector<std::string> {target_prefix + "hdr.disable"} :
      std::vector<std::string> {};
    const bool require_hdr_stability = !hdr_rearm_arguments.empty();
    arguments.insert(arguments.end(), hdr_rearm_arguments.begin(), hdr_rearm_arguments.end());
    if (!hdr_policy.command && parsed_hdr_state.value_or(false) && !hdr_capable) {
      BOOST_LOG(warning) << "Linux private display: " << session.virtual_display_device_id
                         << " does not advertise HDR10; the verified session will use SDR.";
    }

    if (!run_session_configuration(arguments, "apply", diagnostic_policy::configuration_e::primary)) {
      if (!isolated) {
        return use_current_output();
      }
      BOOST_LOG(warning) << "Linux private display: compositor rejected isolated placement; using an adjacent private output.";
      arguments.erase(
        std::remove_if(arguments.begin(), arguments.end(), [&](const std::string &arg) {
          return arg.starts_with(target_prefix + "position.");
        }),
        arguments.end()
      );
      arguments.push_back(target_prefix + "position." + std::to_string(right_edge) + ",0");
      if (!run_session_configuration(
            arguments,
            "isolated-layout fallback",
            diagnostic_policy::configuration_e::isolated_layout_retry
          )) {
        return use_current_output();
      }
    }
    if (reservation.disabled_dummy_identity) {
      std::lock_guard lock {manager.mutex};
      note_dummy_activation(manager, *configuration, session.virtual_display_device_id);
    }

    // A newly enabled output can expose its requested HDR bit before KWin has
    // committed the mode and color pipeline. First settle the topology, then
    // apply HDR in its own KScreen transaction so it cannot be lost behind the
    // modeset. This also leaves no unapplied composite transaction for KDE's
    // HDR calibration UI to inherit.
    const auto base_matches = [&](const json &current) {
      const auto *output = find_output(current, session.virtual_display_device_id);
      observe_readback(true, output);
      return output && connected(*output) && enabled(*output) &&
             output->value("currentModeId", std::string {}) == mode_id &&
             std::abs(output->value("scale", 1.0) - target_scale) < 0.01;
    };
    // Mode/scale publication is only an ordering barrier for the following
    // HDR transaction. Requiring three fresh kscreen-doctor processes here
    // adds seconds to every launch without strengthening the final HDR gate.
    if (separate_hdr && !wait_for_configuration([&](const json &current) {
          const auto *output = find_output(current, session.virtual_display_device_id);
          return output && linux_hdr::ready_for_hdr_activation(
                             base_matches(current), require_hdr_stability, output->value("hdr", false));
        })) {
      BOOST_LOG(error) << "Linux private display: timed out stabilizing mode/scale state on "
                       << session.virtual_display_device_id << '.';
      return use_current_output();
    }
    if (!run_session_configuration(hdr_arguments, "HDR activation", diagnostic_policy::configuration_e::hdr_activation)) {
      return use_current_output();
    }

    bool verified_hdr_enabled = false;
    const auto target_matches = [&](const json &current) {
      const auto *output = find_output(current, session.virtual_display_device_id);
      if (!base_matches(current)) {
        return false;
      }
      if ((hdr_policy.command && output->value("hdr", false) != *hdr_policy.command) ||
          !linux_hdr::wcg_matches(expected_wcg, linux_hdr::observed_wcg(output))) {
        return false;
      }
      verified_hdr_enabled = hdr_capable && output->value("hdr", false);
      return true;
    };
    const bool verified = wait_for_configuration(target_matches, require_hdr_stability);

    const auto relay_frame_ready = [&] {
      if (!normal_sdr_recovery_allowed(session) || process_shutdown_preserve_requested() || !restore_allowed()) return false;
      const auto current = query_configuration();
      return reservation.managed_connector && reservation.still_present() && current && target_matches(*current) &&
             has_session_sdr_frame(*find_output(*current, session.virtual_display_device_id), session) && reservation.still_present();
    };
    if (!verified || (retirement_arguments.empty() && !wait_for_capture_publication(session.virtual_display_device_id, session.exclusive_private_capture) && !relay_frame_ready())) {
      BOOST_LOG(error) << "Linux private display: timed out verifying mode/HDR/WCG/scale or capture state on "
                       << session.virtual_display_device_id << '.';
      return use_current_output();
    }

    if (defer_exclusive_retirement) {
      const bool kms_ready = wait_for_configuration([&](const json &current) {
        return target_matches(current) && has_retirement_frame(*find_output(current, session.virtual_display_device_id), reservation.managed_connector);
      });
      const bool relay_ready = !kms_ready && relay_frame_ready();
      if ((!kms_ready && !relay_ready) || !restore_allowed()) return false;
      auto pending = std::make_shared<pending_retirement_t>(pending_retirement_t {
        .gate = std::make_shared<encoded_frame_gate_t>(*reservation.managed_connector, normal_sdr_recovery_allowed(session) && !verified_hdr_enabled),
        .identity = identity, .before = *configuration,
        .physical_ids = physical_connector_identities(*configuration), .physical = previous_physical,
        .unused_managed = std::move(unused_managed), .fps = session_capture_fps(session)
      });
      // The physical desktop stays enabled while the actual negotiated encoder
      // opens. Make the target primary before app launch for initial placement.
      if (!execute_configuration({target_prefix + "priority.1"}, "temporary private display primary")) {
        restore_prepared_priority(*pending);
        return false;
      }
      const auto prepared = query_configuration();
      if (!prepared || !target_matches(*prepared) || find_output(*prepared, session.virtual_display_device_id)->value("priority", 0) != 1) {
        restore_prepared_priority(*pending);
        return false;
      }
      pending->prepared = *prepared;
      pending->gate->update_input_geometry(output_input_geometry(*prepared, pending->gate->source.name, mode_size));
      if (!start_encoded_retirement(pending)) {
        restore_prepared_priority(*pending);
        return false;
      }
      session.capture_qualification = pending->gate;
      physical_output_lit = true;
    } else if (!retirement_arguments.empty()) {
      const auto frame_ready = [&](const json &current) {
        return target_matches(current) && has_retirement_frame(*find_output(current, session.virtual_display_device_id), reservation.managed_connector);
      };
      const auto result = restore_policy::retire_after_frame(true,
        [&] { return wait_for_configuration(frame_ready); },
        [] { return !process_shutdown_preserve_requested() && restore_allowed(); },
        [&] { return execute_configuration(retirement_arguments, "private display topology retirement"); },
        [&] {
          return wait_for_configuration([&](const json &current) {
            return frame_ready(current) && std::ranges::none_of(retiring_outputs, [&](const std::string &name) {
              const auto *output = find_output(current, name);
              return output && connected(*output) && enabled(*output);
            });
          });
        });
      if (result == restore_policy::retirement_e::no_frame) {
        if (!relay_frame_ready()) {
          BOOST_LOG(error) << "Linux private display: no completed capture frame at the verified mode on "
                           << session.virtual_display_device_id << "; preserving the previous outputs.";
          return false;
        }
        // RTSP hasn't negotiated the encoder or pixel format yet. Keep the
        // previous outputs available throughout this screencast recovery.
        if (exclusive && (!restore_allowed() ||
            !execute_configuration({target_prefix + "priority.1"}, "private display SDR priority") ||
            !relay_frame_ready())) return false;
        physical_output_lit = std::ranges::any_of((*configuration)["outputs"], [&](const auto &output) {
          return connected(output) && enabled(output) && !private_names.contains(output.value("name", std::string {}));
        });
        BOOST_LOG(warning) << "Linux private display: using KWin SDR capture on " << session.virtual_display_device_id
                           << " while keeping the existing outputs enabled.";
      } else if (result != restore_policy::retirement_e::verified) {
        BOOST_LOG(error) << "Linux private display: could not verify " << session.virtual_display_device_id
                         << " after retiring the previous outputs.";
        if (!reactivate_retired_outputs(*configuration, retiring_outputs)) {
          BOOST_LOG(error) << "Linux private display: could not confirm reactivation of the previous outputs.";
        }
        return false;
      }
    }

    if (rtsp_stream::hdr_capture_required(session, config::video) && !verified_hdr_enabled) {
      session.force_sdr = true;
    }
    log_mode_diagnostic("verified");
    session.virtual_display_hdr_enabled = verified_hdr_enabled;
    session.virtual_display_ready_since = std::chrono::steady_clock::now();
    session.virtual_display_recreated_on_demand = false;
    session.virtual_display_needs_resume_apply = false;
    bool needs_screen_hold = false;
    {
      std::lock_guard lock {manager.mutex};
      manager.newly_connected_reservations.erase(identity);
      // A lit physical screen keeps normal idle behavior.
      if (physical_output_lit) manager.retained_screen_hold.reset();
      needs_screen_hold = !physical_output_lit && !manager.retained_screen_hold;
    }
    if (needs_screen_hold) {
      auto hold = display_power::retain_screen();
      std::lock_guard lock {manager.mutex};
      // A restore may have completed while the helper became ready.
      if (hold && manager.snapshot && !manager.retained_screen_hold) {
        manager.retained_screen_hold = std::move(hold);
        BOOST_LOG(info) << "Linux private display: blocking idle screen-off until the physical topology is restored.";
      }
    }
    BOOST_LOG(info) << "Linux private display: applied private output " << session.virtual_display_device_id
                    << " at " << std::lround(target_scale * 100.0) << "% scale.";
    return true;
  }

  bool publish_current_session_state(rtsp_stream::launch_session_t &session) {
    if (!session.virtual_display || session.virtual_display_device_id.empty()) {
      return false;
    }
    const auto configuration = query_configuration();
    const auto *output = configuration ? find_output(*configuration, session.virtual_display_device_id) : nullptr;
    if (!output || !connected(*output) || !enabled(*output)) {
      return false;
    }
    const bool requested_hdr = rtsp_stream::effective_hdr_requested(session);
    const bool current_hdr = output_hdr_capable(output, session.virtual_display_device_id) && output->value("hdr", false);
    if (rtsp_stream::hdr_capture_required(session, config::video) && !current_hdr) session.force_sdr = true;
    session.virtual_display_hdr_enabled = requested_hdr && current_hdr;
    session.virtual_display_ready_since = std::chrono::steady_clock::now();
    return true;
  }

  void request_process_shutdown_preserve() noexcept {
    preserve_for_process_shutdown.store(true, std::memory_order_release);
    // Drain only bounded mutation-admission sections. KScreen helpers which
    // were already spawned drain outside the gate to their normal deadline;
    // the signal thread can publish shutdown without waiting for their reply.
    std::unique_lock mutation_barrier {topology_mutation_gate};
  }

  bool process_shutdown_preserve_requested() noexcept {
    return preserve_for_process_shutdown.load(std::memory_order_acquire);
  }

  bool remote_create_or_reclaim(
    const std::string &client_uuid,
    const remote_display_topology::mode_t &mode
  ) {
    auto target_mutation = display_target::leases().begin_mutation();
    if (!target_mutation) return false;
    (void) mode;
    if (client_uuid.empty()) {
      return false;
    }
    auto &manager = state();
    std::lock_guard lock {manager.mutex};
    // Remote Monitor bypasses prepare_session(). Invalidate an earlier idle
    // restore under the same lock which publishes its connector reservation.
    const auto generation = manager.cleanup_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    manager.restore_dispatcher.cancel(generation);
    const auto output = reserve_output(
      manager,
      client_reservation_identity(client_uuid),
      false,
      false
    );
    if (!output) {
      BOOST_LOG(error) << "Linux Remote Monitor: no private connector is available for client '"
                       << client_uuid << "'.";
      return false;
    }
    auto &lease = manager.reservations.at(client_reservation_identity(client_uuid));
    lease.cleanup_pending = false;
    lease.prepared_by.reset();
    BOOST_LOG(info) << "Linux Remote Monitor: client '" << client_uuid
                    << "' owns private connector " << *output << ".";
    return true;
  }

  void remote_resolve_mode(
    const std::string &client_uuid,
    remote_display_topology::mode_t &mode
  ) {
    const auto output_name = output_for_client(client_uuid);
    const auto configuration = query_configuration();
    const auto *output = output_name && configuration ? find_output(*configuration, *output_name) : nullptr;
    const bool capable = output_name && output_hdr_capable(output, *output_name);

    // Mirror display_device::parse_configuration() on the coordinator's
    // effective copy. In particular, disabled means preserve the current host
    // state; it must not be reinterpreted as the retained client's desired HDR.
    if (rtsp_stream::rtx_hdr_enabled(config::video)) {
      mode.hdr = false;
    } else if (config::video.dd.wa.dummy_plug_hdr10) {
      mode.hdr = true;
    } else if (config::video.dd.hdr_option == config::video_t::dd_t::hdr_option_e::disabled) {
      mode.hdr = capable && output && output->value("hdr", false);
      return;
    }

    if (mode.hdr && !capable) {
      mode.hdr = false;
      BOOST_LOG(warning) << "Linux Remote Monitor: the reserved private output for client '"
                         << client_uuid << "' cannot apply HDR; downgrading this stream to SDR.";
    }
  }

  static bool retire_reservation(state_t &manager, std::map<std::string, reservation_t>::iterator reservation) {
    const auto &lease = reservation->second;
    const auto &name = lease.name;
    const bool shared = std::ranges::any_of(manager.reservations, [&](const auto &entry) {
      return entry.first != reservation->first && entry.second.name == name;
    });
    if (!shared && (lease.managed_connector || lease.enabled_dummy_for_session)) {
      // An accepted whole-desktop restore retains the platform reservation,
      // even while the coordinator retires its last logical role.
      if (manager.whole_desktop_restore_generation == manager.cleanup_generation.load(std::memory_order_acquire)) {
        reservation->second.cleanup_pending = true;
        return true;
      }
      if (const auto configuration = query_configuration()) {
        remember_scale(manager, reservation->first, find_output(*configuration, name));
      }
      const auto current = query_configuration();
      if (!current) return false;
      const auto *departing = find_output(*current, name);
      if (lease.managed_connector) {
        if (!lease.still_present()) return false;
        if ((!departing || !connected(*departing)) && reserved_connector_verified_disconnected(*lease.managed_connector)) {
          manager.newly_connected_reservations.erase(reservation->first);
          manager.reservations.erase(reservation);
          return true;
        }
      } else if (!departing || !connected(*departing)) {
        manager.newly_connected_reservations.erase(reservation->first);
        manager.reservations.erase(reservation);
        return true;
      }
      std::vector<composed_scanout_t> survivors;
      std::ranges::copy_if(manager.composed_scanouts, std::back_inserter(survivors),
        [&](const auto &entry) { return entry.name != name; });
      const auto survivors_ready = [&](const json &observed) {
        const auto captures = capture_output_names();
        return restore_policy::capture_ready_for_composition(survivors, [&](const auto &entry) {
          const auto *output = find_output(observed, entry.name);
          return output && std::ranges::find(captures, entry.name) != captures.end() &&
                 restore_policy::retirement_survivor_ready(entry.mode, *output, [&] {
                   return has_retirement_frame(*output, entry.managed_connector);
                 });
        });
      };
      if (!survivors_ready(*current)) return false;
      if (lease.managed_connector) {
        if (!disconnect_reserved_output(*lease.managed_connector)) return false;
      } else if (enabled(*departing)) {
        if (!same_disabled_dummy(lease, *current) || preserve_physical_for_encoded_owner(name)) return false;
        if (!execute_configuration({"output." + name + ".disable"}, "restore disabled private dummy") ||
            !wait_for_configuration([&](const json &observed) {
              const auto *output = find_output(observed, name);
              return (!output || !connected(*output) || !enabled(*output)) && survivors_ready(observed);
            })) {
          // The modeset itself can stop presentation on the qualified peer.
          // Recover only this lease's scanout and leave the release pending.
          if (same_disabled_dummy(lease, *current)) {
            reactivate_retired_outputs(*current, {name});
          }
          return false;
        }
      }
    }
    const auto guard = manager.protected_retirement.load();
    if (!shared && guard && guard->gate->source.name == name) {
      discard_encoded_retirement();
      manager.protected_retirement.store(nullptr);
    }
    manager.newly_connected_reservations.erase(reservation->first);
    manager.reservations.erase(reservation);
    return true;
  }

  bool remote_apply_composed_topology(
    const std::vector<remote_display_topology::node_t> &nodes
  ) {
    auto target_mutation = display_target::leases().begin_mutation();
    if (!target_mutation) return false;
    if (process_shutdown_preserve_requested()) {
      return true;
    }
    // An empty composition occurs when a headless final owner releases. The
    // saved pre-stream topology is the authoritative way to disable its output.
    if (nodes.empty()) {
      auto &manager = state();
      std::lock_guard lock {manager.mutex};
      manager.composed_scanouts.clear();
      const bool accepted = revert();
      if (accepted) manager.whole_desktop_restore_generation = manager.cleanup_generation.load(std::memory_order_acquire);
      return accepted;
    }

    auto configuration = query_configuration();
    if (!configuration) {
      return false;
    }

    struct desired_output_t {
      std::string name;
      std::string identity;
      std::optional<kms::managed_connector_t> managed_connector;
      remote_display_topology::node_t node;
      bool owned_client {false};
      std::string mode_id;
      double scale {1.0};
      std::optional<bool> expected_wcg;
    };

    auto &manager = state();
    std::lock_guard lock {manager.mutex};
    manager.whole_desktop_restore_generation.reset();
    manager.composed_scanouts.clear();
    const auto generation = manager.cleanup_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    manager.restore_dispatcher.cancel(generation);
    if (!snapshot_configuration_if_needed(manager, *configuration)) {
      return false;
    }

    std::vector<desired_output_t> desired;
    std::map<std::string, std::size_t> desired_indexes;
    for (const auto &node : nodes) {
      std::string output_name;
      std::optional<kms::managed_connector_t> managed_connector;
      const bool owned_client = !node.physical && !node.preexisting;
      if (owned_client) {
        const auto reservation = manager.reservations.find(client_reservation_identity(node.id));
        if (reservation == manager.reservations.end()) {
          BOOST_LOG(error) << "Linux Remote Monitor: composed client '" << node.id
                           << "' has no private connector reservation.";
          return false;
        }
        if (!reservation->second.still_present()) return false;
        output_name = reservation->second.name;
        managed_connector = reservation->second.managed_connector;
      } else {
        output_name = node.device_id.empty() ? node.id : node.device_id;
        if (node.preexisting && !node.physical) {
          // A normal game's shared display is a baseline node in this
          // composition. Its reservation still owns the exact managed target.
          const auto reservation = std::ranges::find_if(manager.reservations, [&](const auto &entry) {
            return entry.second.name == output_name && entry.second.managed_connector.has_value();
          });
          if (reservation != manager.reservations.end()) {
            if (!reservation->second.still_present()) return false;
            managed_connector = reservation->second.managed_connector;
          }
        }
      }

      const auto *output = find_output(*configuration, output_name);
      if (!output || !connected(*output)) {
        BOOST_LOG(error) << "Linux Remote Monitor: composed output disappeared: " << output_name;
        return false;
      }

      desired_output_t entry {
        .name = output_name,
        .identity = owned_client ? client_reservation_identity(node.id) : std::string {},
        .managed_connector = std::move(managed_connector),
        .node = node,
        .owned_client = owned_client,
      };
      if (const auto existing = desired_indexes.find(output_name); existing != desired_indexes.end()) {
        // A normal stream and Remote Monitor owned by the same paired client
        // deliberately resolve to one connector. The explicit client node owns
        // its requested mode and placement.
        if (owned_client || !desired[existing->second].owned_client) {
          desired[existing->second] = std::move(entry);
        }
      } else {
        desired_indexes.emplace(output_name, desired.size());
        desired.push_back(std::move(entry));
      }
    }

    for (auto &entry : desired) {
      if (!entry.owned_client) {
        continue;
      }
      const auto *output = find_output(*configuration, entry.name);
      if (!output || !connected(*output)) {
        BOOST_LOG(error) << "Linux Remote Monitor: output disappeared during requested-mode admission: " << entry.name;
        return false;
      }
      const auto resolution = display_device::Resolution {
        static_cast<unsigned int>(std::max(1, entry.node.configured_mode.width)),
        static_cast<unsigned int>(std::max(1, entry.node.configured_mode.height)),
      };
      const display_device::FloatingPoint refresh = display_device::Rational {
        static_cast<unsigned int>(std::max(1, entry.node.configured_mode.refresh_hz)),
        1,
      };
      entry.mode_id = best_mode_id(*output, resolution, refresh);
      if (is_managed_output(entry.name) &&
          (entry.mode_id.empty() || !mode_matches_refresh(*output, entry.mode_id, refresh))) {
        if (!admit_requested_mode(configuration, entry.name, resolution, refresh)) {
          return false;
        }
        output = find_output(*configuration, entry.name);
        if (!output) return false;
        entry.mode_id = best_mode_id(*output, resolution, refresh);
        if (entry.mode_id.empty() || !mode_matches_refresh(*output, entry.mode_id, refresh)) {
          BOOST_LOG(error) << "Linux Remote Monitor: custom mode was not accepted on " << entry.name;
          return false;
        }
      }
    }

    for (const auto &entry : desired) {
      if (entry.owned_client && entry.mode_id.empty()) {
        BOOST_LOG(error) << "Linux Remote Monitor: no " << entry.node.configured_mode.width
                         << 'x' << entry.node.configured_mode.height << '@'
                         << entry.node.configured_mode.refresh_hz << " mode is available on "
                         << entry.name << ".";
        return false;
      }
    }

    const auto min_x = std::min_element(desired.begin(), desired.end(), [](const auto &lhs, const auto &rhs) {
                         return lhs.node.x < rhs.node.x;
                       })->node.x;
    const auto min_y = std::min_element(desired.begin(), desired.end(), [](const auto &lhs, const auto &rhs) {
                         return lhs.node.y < rhs.node.y;
                       })->node.y;

    std::size_t primary_index = desired.size();
    for (std::size_t i = 0; i < desired.size(); ++i) {
      if (desired[i].node.primary) {
        primary_index = i;
        break;
      }
    }
    if (primary_index == desired.size()) {
      for (std::size_t i = 0; i < desired.size(); ++i) {
        if (const auto *output = find_output(*configuration, desired[i].name); output && output->value("priority", 0) == 1) {
          primary_index = i;
          break;
        }
      }
    }
    if (primary_index == desired.size()) {
      primary_index = 0;
    }

    std::set<std::string> desired_names;
    std::vector<std::string> activate_arguments;
    std::vector<std::string> hdr_rearm_arguments;
    std::vector<std::string> hdr_arguments;
    bool departing_scanout = false;
    int next_priority = 2;
    for (std::size_t i = 0; i < desired.size(); ++i) {
      auto &entry = desired[i];
      desired_names.insert(entry.name);
      const auto prefix = "output." + entry.name + ".";
      activate_arguments.push_back(prefix + "enable");
      if (entry.owned_client) {
        activate_arguments.push_back(prefix + "mode." + entry.mode_id);
        activate_arguments.push_back(prefix + "vrrpolicy.always");
        const auto *output = find_output(*configuration, entry.name);
        const auto saved_scale =
          config::video.dd.virtual_display_scale_percent == 0 && output &&
              (manager.newly_connected_reservations.contains(entry.identity) || !enabled(*output)) ?
            retained_scale(manager, entry.identity) :
            std::nullopt;
        entry.scale = virtual_display_scale::effective_factor(
          config::video.dd.virtual_display_scale_percent,
          static_cast<std::uint32_t>(std::max(1, entry.node.configured_mode.width)),
          static_cast<std::uint32_t>(std::max(1, entry.node.configured_mode.height)),
          output ? output->value("scale", 1.0) : 1.0,
          saved_scale
        );
        activate_arguments.push_back(prefix + "scale." + std::to_string(entry.scale));
        if (const auto *output = find_output(*configuration, entry.name); output_hdr_capable(output, entry.name)) {
          if (linux_hdr::requires_hdr_rearm(
                entry.node.configured_mode.hdr,
                manager.newly_connected_reservations.contains(entry.identity)
              )) {
            hdr_rearm_arguments.push_back(prefix + "hdr.disable");
          }
          const bool hdr_enabled = entry.node.configured_mode.hdr;
          auto &color_arguments = hdr_enabled ? hdr_arguments : activate_arguments;
          color_arguments.push_back(prefix + (hdr_enabled ? "hdr.enable" : "hdr.disable"));
          if (config::video.dd.hdr_option != config::video_t::dd_t::hdr_option_e::disabled &&
              linux_hdr::observed_wcg(output) && is_managed_output(entry.name)) {
            entry.expected_wcg = hdr_enabled;
            color_arguments.push_back(prefix + (hdr_enabled ? "wcg.enable" : "wcg.disable"));
          }
        } else if (entry.node.configured_mode.hdr) {
          BOOST_LOG(error) << "Linux Remote Monitor: " << entry.name
                           << " does not advertise HDR10 capability.";
          return false;
        }
      }
      activate_arguments.push_back(prefix + "position." + std::to_string(entry.node.x - min_x) + "," + std::to_string(entry.node.y - min_y));
      activate_arguments.push_back(prefix + "priority." + std::to_string(i == primary_index ? 1 : next_priority++));
    }

    // Apply only the requested layout. Outputs absent from its baseline can
    // include reconnected physical monitors or unrelated virtual displays.
    // The coordinator's separate release callback owns connector retirement.
    activate_arguments.insert(activate_arguments.end(), hdr_rearm_arguments.begin(), hdr_rearm_arguments.end());
    if (!execute_configuration(activate_arguments, "Remote Monitor topology activation")) {
      return false;
    }
    for (const auto &entry : desired) {
      if (entry.owned_client) note_dummy_activation(manager, *configuration, entry.name);
    }

    const auto topology_matches = [&](const json &current) {
      return std::ranges::all_of(desired, [&](const auto &entry) {
        const auto *output = find_output(current, entry.name);
        if (!output || !connected(*output) || !enabled(*output)) {
          return false;
        }
        return !entry.owned_client ||
               (output->value("currentModeId", std::string {}) == entry.mode_id &&
                std::abs(output->value("scale", 1.0) - entry.scale) < 0.01);
      });
    };
    // This observation orders the HDR transaction after the modeset. The
    // final verification below is the phase that must remain stable.
    if (!hdr_arguments.empty() && !wait_for_configuration([&](const json &current) {
          return topology_matches(current) && std::ranges::all_of(desired, [&](const auto &entry) {
            if (!entry.owned_client || !linux_hdr::requires_hdr_rearm(
                                         entry.node.configured_mode.hdr,
                                         manager.newly_connected_reservations.contains(entry.identity)
                                       )) {
              return true;
            }
            const auto *output = find_output(current, entry.name);
            return output && !output->value("hdr", false);
          });
        })) {
      BOOST_LOG(error) << "Linux Remote Monitor: timed out stabilizing the pre-HDR output state.";
      return false;
    }
    if (!execute_configuration(hdr_arguments, "Remote Monitor HDR activation")) {
      return false;
    }
    const auto composed_modes_match = [&](const json &current) {
      return topology_matches(current) && std::ranges::all_of(desired, [&](const auto &entry) {
        if (!entry.owned_client) {
          return true;
        }
        const auto *output = find_output(current, entry.name);
        return (!output_hdr_capable(output, entry.name) ||
                output->value("hdr", false) == entry.node.configured_mode.hdr) &&
               linux_hdr::wcg_matches(entry.expected_wcg, linux_hdr::observed_wcg(output));
      });
    };
    std::optional<json> qualified_layout;
    const bool verified = wait_for_configuration([&](const json &current) {
      departing_scanout = restore_policy::composition_has_departing_scanout(current, desired_names, [&](const auto &name) {
        return std::ranges::any_of(manager.reservations, [&](const auto &reservation) {
          return reservation.second.name == name &&
                 (reservation.second.managed_connector || reservation.second.enabled_dummy_for_session);
        });
      });
      if (!composed_modes_match(current)) return false;
      qualified_layout = current;
      return true;
    }, !hdr_rearm_arguments.empty());
    if (!verified) {
      BOOST_LOG(error) << "Linux Remote Monitor: timed out verifying the composed mode/HDR/WCG/scale state.";
      return false;
    }
    const auto frames_ready = [&](const json &current) {
      if (!composed_modes_match(current)) return false;
      // Every client keeps its leased connector. A working peer cannot stand
      // in for a newly enabled private output which has never presented.
      return restore_policy::capture_ready_for_composition(desired, [&](const auto &entry) {
        return has_retirement_frame(*find_output(current, entry.name), entry.managed_connector);
      });
    };
    if (!restore_allowed() || (departing_scanout && !wait_for_configuration(frames_ready)) ||
        process_shutdown_preserve_requested() || !restore_allowed()) {
      BOOST_LOG(error) << "Linux Remote Monitor: capture readiness was not confirmed; preserving the previous outputs.";
      return false;
    }
    for (const auto &entry : desired) {
      manager.composed_scanouts.push_back({
        entry.name, *find_output(*qualified_layout, entry.name), entry.managed_connector, entry.owned_client,
      });
    }
    // Invalidate the old transition only after the composed layout succeeds.
    // Its independent protection for a retained normal owner survives.
    discard_encoded_retirement();
    for (const auto &entry : desired) {
      if (entry.owned_client) {
        manager.reservations.at(entry.identity).prepared_by.reset();
        manager.newly_connected_reservations.erase(entry.identity);
      }
    }
    for (auto it = manager.reservations.begin(); it != manager.reservations.end();) {
      const auto reservation = it++;
      if (reservation->second.cleanup_pending && !desired_names.contains(reservation->second.name)) {
        (void) retire_reservation(manager, reservation);
      }
    }
    BOOST_LOG(info) << "Linux Remote Monitor: applied a " << desired.size()
                    << "-output composed desktop.";
    return true;
  }

  std::optional<std::string> remote_exact_capture_output(
    const std::string &client_uuid,
    const remote_display_topology::mode_t &mode
  ) {
    const auto owned_output = output_for_client(client_uuid);
    if (!owned_output) {
      return std::nullopt;
    }

    // KScreen's command is synchronous, but KWin's screencast output registry
    // can trail it briefly. Readiness is exact and bounded; never fall back to
    // another connector while the requested one is still publishing.
    for (int attempt = 0; attempt < 20; ++attempt) {
      const auto configuration = query_configuration();
      if (configuration) {
        if (const auto *output = find_output(*configuration, *owned_output); output && connected(*output) && enabled(*output)) {
          const auto size = output->value("size", json::object());
          const bool mode_matches =
            size.value("width", 0) == mode.width &&
            size.value("height", 0) == mode.height &&
            static_cast<int>(std::lround(output_refresh(*output))) == mode.refresh_hz &&
            output->value("hdr", false) == mode.hdr;
          if (mode_matches) {
            const auto capture_outputs = capture_output_names();
            if (std::find(capture_outputs.begin(), capture_outputs.end(), *owned_output) != capture_outputs.end()) {
              return owned_output;
            }
          }
        }
      }
      if (attempt + 1 < 20) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      }
    }
    return std::nullopt;
  }

  std::optional<display_target::observation_t> observe_exact_target(const display_target::descriptor_t &target) {
    if (target.platform != display_target::platform_e::linux_drm || helper_completion_unknown.load(std::memory_order_acquire)) return std::nullopt;
    const auto power_hold = display_power::acquire_borrow_inhibit();
    if (!power_hold) return std::nullopt;
    const auto configuration = query_configuration();
    if (!configuration) return std::nullopt;
    const auto captures = capture_output_names();
    auto &manager = state();
    std::lock_guard lock {manager.mutex};
    std::optional<display_target::observation_t> match;
    for (const auto &output : (*configuration)["outputs"]) {
      const auto name = output.value("name", std::string {});
      if (name.empty() || !connected(output) || !enabled(output)) continue;
      const auto path = connector_sysfs_path(name);
      std::error_code error;
      const auto canonical = path.empty() ? std::filesystem::path {} : std::filesystem::canonical(path, error);
      if (error || canonical.empty() || canonical.string() != target.exact_id) continue;
      const bool managed = is_managed_output(name);
      if (target.kind == display_target::kind_e::physical && managed) return std::nullopt;
      if (target.kind == display_target::kind_e::shared_virtual) {
        const auto shared = manager.reservations.find("shared");
        if (!managed || shared == manager.reservations.end() || shared->second.name != name ||
            !shared->second.managed_connector || !shared->second.still_present()) return std::nullopt;
      }
      if (std::ranges::find(captures, name) == captures.end() || match) return std::nullopt;
      const auto size = output.value("size", json::object());
      const auto refresh = output_refresh(output) * 1000.0;
      if (!std::isfinite(refresh) || refresh <= 0 || refresh > 1000000) return std::nullopt;
      match = display_target::observation_t {target,
        {size.value("width", 0), size.value("height", 0), static_cast<std::uint32_t>(std::llround(refresh)), output.value("hdr", false)}, name, power_hold};
    }
    return match;
  }

  bool remote_remove_owned_display(const std::string &client_uuid) {
    auto target_mutation = display_target::leases().begin_mutation();
    if (!target_mutation) return false;
    if (process_shutdown_preserve_requested()) {
      return true;
    }
    auto &manager = state();
    std::lock_guard lock {manager.mutex};
    const auto reservation = manager.reservations.find(client_reservation_identity(client_uuid));
    if (reservation == manager.reservations.end()) {
      return true;
    }
    return retire_reservation(manager, reservation);
  }

  bool release_rejected_preparation(const std::string &client_uuid, const std::uint32_t session_id) {
    auto target_mutation = display_target::leases().begin_mutation();
    auto &manager = state();
    std::lock_guard lock {manager.mutex};
    const auto reservation = manager.reservations.find(client_reservation_identity(client_uuid));
    if (reservation == manager.reservations.end() || reservation->second.prepared_by != session_id) return true;
    reservation->second.prepared_by.reset();
    reservation->second.cleanup_pending = true;
    return target_mutation && !process_shutdown_preserve_requested() && retire_reservation(manager, reservation);
  }

  bool preserve_physical_for_encoded_owner(const std::string &name) {
    const auto guard = state().protected_retirement.load();
    return guard && guard->physical.contains(name);
  }

  std::shared_ptr<capture_qualification_t> encoded_frame_gate(const kms::managed_connector_t &source, bool session_sdr) {
    const auto pending = state().pending_retirement.load();
    return pending && pending->gate->matches(source, session_sdr) ? pending->gate : nullptr;
  }

  bool is_kernel_output(const std::string &output_name) {
    return is_managed_output(output_name);
  }

  bool is_private_output(const std::string &output_name) {
    return private_output_set().contains(output_name);
  }

  bool is_reserved_output(const std::string &output_name) {
    auto &manager = state();
    std::lock_guard lock {manager.mutex};
    return std::ranges::any_of(manager.reservations, [&](const auto &reservation) {
      return reservation.second.matches_capture_target(output_name);
    });
  }

#ifdef SUNSHINE_BUILD_SESSION_KWIN_CAPTURE
  static std::optional<kms::managed_connector_t> current_sdr_connector(const std::string &capture_target) {
    auto &manager = state();
    std::lock_guard lock {manager.mutex};
    for (const auto &[identity, reservation] : manager.reservations) {
      if (reservation.managed_connector && reservation.matches_capture_target(capture_target) &&
          reservation.still_present() && session_kwin_capture::unique_managed_connector(reservation.name))
        return reservation.managed_connector;
    }
    return {};
  }

  bool session_sdr_reservation_current(const std::string &capture_target) {
    return current_sdr_connector(capture_target).has_value();
  }

  std::optional<session_kwin_capture::output_t> session_sdr_output(const std::string &capture_target) {
    if (!session_kwin_capture::available()) return {};
    const auto reserved = current_sdr_connector(capture_target);
    if (!reserved) return {};
    const auto &name = reserved->name;
    const auto config = query_configuration();
    if (!config) return {};
    const auto geometry = output_input_geometry(*config, name, mode_size);
    const auto *target = find_output(*config, name);
    if (!geometry || !target || target->value("hdr", true)) return {};
    const auto mode = target->value("currentModeId", std::string {});
    const auto refresh = mode_refresh_hz(*target, mode);
    if (!refresh || *refresh > 1000 || current_sdr_connector(capture_target) != reserved) return {};
    const auto [width, height] = mode_size(*target, mode);
    return session_kwin_capture::output_t {
      name, static_cast<int>(width), static_cast<int>(height), geometry->offset_x, geometry->offset_y,
      geometry->output_logical_width, geometry->output_logical_height, geometry->desktop_width, geometry->desktop_height,
      geometry->desktop_logical_width, geometry->desktop_logical_height
    };
  }

  bool session_sdr_frame_published(const std::string &name, int fps) {
    if (!(config::video.capture.empty() || config::video.capture == "kms")) return false;
    const auto source = current_sdr_connector(name);
    if (!source) return false;
    const auto output = session_sdr_output(name);
    return output && session_kwin_capture::has_frame(output->name, output->width, output->height, fps) &&
           current_sdr_connector(name) == source;
  }
#endif

  std::optional<std::string> output_for_client(const std::string &client_uuid) {
    auto &manager = state();
    std::lock_guard lock {manager.mutex};
    const auto reservation = manager.reservations.find(client_reservation_identity(client_uuid));
    return reservation == manager.reservations.end() ? std::nullopt : std::make_optional(reservation->second.name);
  }

  static bool revert_locked(
    state_t &manager,
    restore_transaction::result_e *failure_result = nullptr,
    const recovery_policy::target_policy_e target_policy = recovery_policy::target_policy_e::saved_baseline,
    json *observed_topology = nullptr,
    const std::map<std::string, std::string> *allowed_managed_identities = nullptr,
    const bool require_dpms_on_before_retirement = false,
    std::vector<std::string> *failed_managed_retirements = nullptr,
    json *verified_physical_topology_before_retirement = nullptr,
    json *selected_recovery_target = nullptr
  ) {
    auto target_mutation = display_target::leases().begin_mutation();
    if (!target_mutation) return false;
    discard_encoded_retirement();
    if (failure_result) *failure_result = restore_transaction::result_e::cancelled;
    if (process_shutdown_preserve_requested()) {
      return false;
    }
    if (!restore_allowed()) return false;
    const auto private_names = private_output_set();
    if (!manager.snapshot && manager.reservations.empty() && private_names.empty()) {
      return true;
    }
    const auto current = query_configuration();
    if (current) {
      if (observed_topology) *observed_topology = *current;
      remember_reserved_scales(manager, *current);
    }
    if (!current || !restore_allowed()) {
      return false;
    }
    // Hardware dummies stay physically connected. Restore their saved state
    // in the desktop plan, never through broker unplug and disappearance.
    std::set<std::string> reserved_outputs;
    for (const auto &[_, reservation] : manager.reservations) {
      if (reservation.managed_connector) {
        reserved_outputs.insert(reservation.name);
      } else if (reservation.enabled_dummy_for_session) {
        const auto *output = find_output(*current, reservation.name);
        if (output && connected(*output) && enabled(*output) && !same_disabled_dummy(reservation, *current)) return false;
      }
    }
    if (!load_snapshot_if_needed(manager)) return false;
    auto restore_snapshot = manager.snapshot;
    const bool has_enabled_physical_output = std::ranges::any_of((*current)["outputs"], [](const auto &output) {
      return output.value("connected", false) && output.value("enabled", false) &&
             !mode_policy::managed_connector_name(output.value("name", std::string {}));
    });
    const auto effective_target_policy = manager.snapshot_greeter_handoff ?
      recovery_policy::target_policy_e::automatic_recovery : target_policy;
    const auto *staged_destination = manager.staged_layout ?
      manager.staged_layout->destination_for(staged_layout_signature(*current)) : nullptr;
    const bool preserve_live_physical_layout = !staged_destination && recovery_policy::select_target(
      effective_target_policy, has_enabled_physical_output) == recovery_policy::target_e::live_physical_layout;
    if (preserve_live_physical_layout) {
      // Automatic recovery must respect physical choices made while an older
      // snapshot was stranded. Keep the durable intent untouched until this
      // live baseline has completed the guarded handoff below.
      restore_snapshot = snapshot_policy::live_fallback(*current, private_names);
      if (!restore_snapshot) {
        BOOST_LOG(warning) << "Linux private display: automatic recovery has no enabled physical baseline; preserving saved topology.";
        return false;
      }
    } else if (staged_destination) {
      restore_snapshot = *staged_destination;
    }
    if (manager.snapshot_greeter_handoff && !preserve_live_physical_layout && restore_snapshot &&
        !handoff_policy::physical_identities_match(*restore_snapshot, *current,
                                                  manager.snapshot_physical_identities,
                                                  physical_connector_identities(*current))) {
      BOOST_LOG(warning) << "Linux private display: physical monitor identity changed after greeter handoff; preserving saved topology.";
      return false;
    }
    auto managed = discover_managed_outputs();
    if (allowed_managed_identities) {
      std::erase_if(managed, [&](const auto &name) {
        const auto expected = allowed_managed_identities->find(name);
        return expected == allowed_managed_identities->end() ||
               !managed_connector_identity_matches(name, expected->second);
      });
    }
    if (!snapshot_policy::restore_needed(restore_snapshot, *current, {managed.begin(), managed.end()}, !manager.reservations.empty())) {
      // Nothing acquired display ownership and no managed orphan remains.
      // The user's current idle layout is authoritative.
      return true;
    }
    const auto use_live_fallback = [&] {
      const auto fallback = snapshot_policy::live_fallback(*current, private_names);
      if (!fallback || !persist_snapshot(*fallback)) {
        return false;
      }
      manager.snapshot = *fallback;
      restore_snapshot = *fallback;
      BOOST_LOG(info) << "Linux private display: recovering with the live enabled physical topology.";
      return true;
    };
    if (!restore_snapshot && !use_live_fallback()) {
      // No historical intent remains. Do not guess which deliberately
      // disabled physical monitor should be enabled, or retire the last image.
      BOOST_LOG(warning) << "Linux private display: no saved or active physical topology can guard connector release; preserving the current private scanout.";
      manager.protected_retirement.store(nullptr);
      manager.reservations.clear();
      manager.newly_connected_reservations.clear();
      return false;
    }
    // Restart has no process-local reservations, but its orphan connectors
    // still need retirement once a distinct saved guard is capture-ready.
    const auto remember_orphans = [&] {
      const auto orphaned = snapshot_policy::retiring_outputs(
        *restore_snapshot,
        *current,
        std::set<std::string> {managed.begin(), managed.end()}
      );
      reserved_outputs.insert(orphaned.begin(), orphaned.end());
    };
    remember_orphans();
    // A preceding explicit removal or a failed earlier attempt can have
    // already unplugged a reserved slot. Do not stage a guard for that slot.
    std::erase_if(reserved_outputs, [&](const auto &name) {
      const auto *present = find_output(*current, name);
      if (present && connected(*present)) return false;
      const auto reservation = std::ranges::find_if(manager.reservations, [&](const auto &entry) {
        return entry.second.name == name && entry.second.managed_connector.has_value();
      });
      return reservation != manager.reservations.end() &&
             reserved_connector_verified_disconnected(*reservation->second.managed_connector);
    });
    auto arguments = restore_arguments(*restore_snapshot, *current, reserved_outputs);
    if (!arguments.guard_output && !preserve_live_physical_layout && use_live_fallback()) {
      restore_snapshot = manager.snapshot;
      remember_orphans();
      arguments = restore_arguments(*restore_snapshot, *current, reserved_outputs);
    }
    if (!arguments.guard_output) {
      if (!restore_allowed()) return false;
      if (failure_result) *failure_result = restore_transaction::result_e::no_guard;
      BOOST_LOG(warning) << "Linux private display: no distinct connected saved output can guard topology restore; preserving the current private scanout and saved topology.";
      manager.protected_retirement.store(nullptr);
      manager.reservations.clear();
      manager.newly_connected_reservations.clear();
      return false;
    }
    struct operations_t {
      const std::map<std::string, std::string> *allowed_managed_identities;
      bool automatic_recovery;
      bool require_dpms_on_before_retirement;
      std::optional<std::string> guard_output;
      std::vector<std::string> *failed_managed_retirements;
      json *verified_physical_topology_before_retirement;
      const json &destination;
      std::optional<recovery_policy::staged_layout_t<json>> &staged_layout;
      json verified_physical_topology;
      bool topology_deactivation_applied {false};
      std::optional<json> staged_guard;

      void note_staged_guard(const json &guard) {
        staged_guard = guard;
      }

      // Save the observation that verified staging, before capture or final
      // placement can fail and exhaust the remaining helper budget.
      void remember_staging(const json &observed) {
        if (staged_guard && restore_policy::snapshot_matches(*staged_guard, observed)) {
          staged_layout = recovery_policy::staged_layout_t {staged_layout_signature(observed), destination};
        }
      }

      phased_configuration_t plan(const json &snapshot, const json &current, const std::set<std::string> &retiring) {
        return restore_arguments(snapshot, current, retiring);
      }
      bool configure(const std::vector<std::string> &arguments, const char *phase) {
        const bool configured = execute_configuration(arguments, phase);
        if (configured && std::string_view {phase} == "topology restore deactivation") {
          topology_deactivation_applied = true;
        }
        return configured;
      }
      bool wait_snapshot(const json &snapshot, const bool final, const json *alternate = nullptr) {
        if (!staged_guard || final) return wait_for_snapshot_activation(snapshot, final, alternate);
        json observed;
        if (!wait_for_snapshot_activation(snapshot, false, alternate, &observed)) return false;
        remember_staging(observed);
        return true;
      }
      bool wait_capture(const std::string &name) {
        if (!wait_for_capture_publication(name)) return false;
        if (automatic_recovery && topology_deactivation_applied && verified_physical_topology.is_null()) {
          const auto fresh = query_configuration();
          if (!fresh) return false;
          verified_physical_topology = physical_topology_signature(*fresh);
          if (verified_physical_topology_before_retirement) {
            *verified_physical_topology_before_retirement = verified_physical_topology;
          }
        }
        return true;
      }
      bool disconnect(const std::string &name) {
        if (automatic_recovery) {
          if (!restore_allowed()) return false;
          const auto fresh = query_configuration();
          if (!fresh || verified_physical_topology.is_null()) return false;
          const auto physical = physical_topology_signature(*fresh);
          if (!recovery_policy::topology_still_matches(verified_physical_topology, physical)) {
            if (!staged_guard || !recovery_policy::remembered_guard_position(
                  verified_physical_topology, physical, (*staged_guard)["outputs"].front(), destination)) return false;
            verified_physical_topology = physical;
            if (verified_physical_topology_before_retirement) *verified_physical_topology_before_retirement = physical;
          }
          if (!guard_output || !wait_for_capture_publication(*guard_output) || !restore_allowed()) return false;
          const auto power_deadline = restore_context ? restore_context->deadline :
            std::chrono::steady_clock::now() + helper_reply_timeout;
          const auto dpms_states = display_power::query_dpms_states(power_deadline);
          const auto no_dpms_states = std::map<std::string, display_power::dpms_state_t> {};
          bool guard_power_known_on = false;
          for (const auto &output : verified_physical_topology) {
            if (!output.is_object() || !output.value("connected", false) || !output.value("enabled", false)) continue;
            const auto physical_name = output.value("name", std::string {});
            if (physical_name.empty() || mode_policy::managed_connector_name(physical_name)) continue;
            const auto observed_power = recovery_connector_state(
              physical_name, dpms_states ? *dpms_states : no_dpms_states);
            if (!observed_power.dpms_known) continue;
            if (!observed_power.dpms_on) return false;
            if (physical_name == *guard_output) guard_power_known_on = true;
          }
          if (require_dpms_on_before_retirement && !guard_power_known_on) return false;
        }
        if (allowed_managed_identities) {
          const auto expected = allowed_managed_identities->find(name);
          if (expected == allowed_managed_identities->end() ||
              !managed_connector_identity_matches(name, expected->second)) {
            if (failed_managed_retirements) failed_managed_retirements->push_back(name);
            return false;
          }
        }
        const bool disconnected = disconnect_managed_output(name);
        if (!disconnected && failed_managed_retirements) failed_managed_retirements->push_back(name);
        return disconnected;
      }
      bool wait_disconnected(const std::set<std::string> &names) {
        const bool gone = wait_for_configuration([&](const json &configuration) {
          return std::ranges::all_of(names, [&](const auto &name) {
            const auto *output = find_output(configuration, name);
            return !output || !connected(*output);
          });
        }, true);
        if (!gone && failed_managed_retirements) {
          failed_managed_retirements->insert(failed_managed_retirements->end(), names.begin(), names.end());
        }
        return gone;
      }
      std::optional<json> query() {
        auto settled = query_configuration();
        if (settled) remember_staging(*settled);
        return settled;
      }
      bool allowed() {
        return !process_shutdown_preserve_requested() && restore_allowed();
      }
    } operations {
      allowed_managed_identities,
      effective_target_policy == recovery_policy::target_policy_e::automatic_recovery,
      require_dpms_on_before_retirement,
      arguments.guard_output,
      failed_managed_retirements,
      verified_physical_topology_before_retirement,
      *restore_snapshot,
      manager.staged_layout,
    };
    if (selected_recovery_target) *selected_recovery_target = *restore_snapshot;
    const auto result = restore_transaction::perform_guarded_restore(*restore_snapshot, *current, reserved_outputs, operations);
    if (result != restore_transaction::result_e::restored) {
      if (failure_result) *failure_result = result;
      BOOST_LOG(warning) << "Linux private display: " << restore_transaction::result_name(result)
                         << "; preserving the saved topology and remaining connector ownership for recovery.";
      return false;
    }
    if (!restore_allowed() || !statefile::save_linux_display_snapshot(std::nullopt)) {
      return false;
    }
    manager.snapshot.reset();
    manager.staged_layout.reset();
    manager.snapshot_greeter_handoff = false;
    manager.snapshot_physical_identities.clear();
    manager.protected_retirement.store(nullptr);
    manager.reservations.clear();
    manager.newly_connected_reservations.clear();
    manager.retained_screen_hold.reset();
    BOOST_LOG(info) << "Linux private display: restored the pre-stream output topology.";
    return true;
  }

  namespace {
    struct failed_restore_incident_t {
      recovery_policy::incident_t policy;
      std::vector<std::string> physical_outputs;
      std::map<std::string, std::string> managed_connector_identities;
    };

    enum class recovery_check_e { current, busy, stale };
    enum class recovery_enqueue_e { queued, busy, stale };

    bool recovery_owner_active() {
      // The stream query covers pending launches, startup, active capture and
      // teardown. A paused app can retain its managed identity after capture
      // ends, so automatic recovery parks until that identity is released.
      return stream::session::has_capture_runtime_owner() ||
             proc::proc.current_app_id() > 0 ||
             remote_display_topology::instance().has_live_managed_client_identity() ||
             !remote_display_topology::instance().protected_remote_monitor_client_ids().empty() ||
             nvhttp::has_remote_role_owner();
    }

    std::vector<std::string> recovery_physical_outputs(const json &snapshot, const json &observed) {
      std::vector<std::string> result;
      auto append = [&](const json &configuration, const bool enabled_only) {
        if (!configuration.is_object()) return;
        const auto outputs = configuration.find("outputs");
        if (outputs == configuration.end() || !outputs->is_array()) return;
        for (const auto &output : *outputs) {
          if (!output.is_object()) continue;
          const auto name = output.value("name", std::string {});
          if (!name.empty() && (!enabled_only || output.value("enabled", false)) &&
              !mode_policy::managed_connector_name(name)) {
            result.push_back(name);
          }
        }
      };
      append(snapshot, true);
      append(observed, false);
      std::ranges::sort(result);
      result.erase(std::unique(result.begin(), result.end()), result.end());
      return result;
    }

    void stop_recovery_monitor(state_t &manager) {
      std::jthread worker;
      {
        std::lock_guard lock {manager.recovery_monitor_mutex};
        manager.recovery_monitor_stopping = true;
        if (manager.recovery_monitor.joinable()) {
          manager.recovery_monitor.request_stop();
          worker = std::move(manager.recovery_monitor);
        }
      }
      if (worker.joinable()) worker.join();
    }

    recovery_check_e recovery_incident_current(state_t &manager, const failed_restore_incident_t &incident) {
      if (process_shutdown_preserve_requested() ||
          helper_completion_unknown.load(std::memory_order_acquire) ||
          manager.cleanup_generation.load(std::memory_order_acquire) != incident.policy.cleanup_generation ||
          snapshot_owner() != incident.policy.session_owner) {
        return recovery_check_e::stale;
      }
      std::unique_lock lock {manager.mutex, std::try_to_lock};
      if (!lock.owns_lock()) return recovery_check_e::busy;
      return manager.snapshot && manager.snapshot->dump() == incident.policy.snapshot_identity
               ? recovery_check_e::current
               : recovery_check_e::stale;
    }

    recovery_enqueue_e enqueue_failed_restore_recovery(
      state_t &manager,
      failed_restore_incident_t &incident,
      const bool dpms_wake_observed
    ) {
      // Match the normal teardown lock order and inspect the broad caller and
      // retained-monitor ownership before atomically validating the generation
      // under the display mutex. A launch after this point must acquire the
      // lifecycle gate before applying its display plan.
      std::unique_lock lifecycle_lock {nvhttp::stream_lifecycle_mutex(), std::try_to_lock};
      if (!lifecycle_lock.owns_lock()) return recovery_enqueue_e::busy;
      if (recovery_owner_active()) return recovery_enqueue_e::stale;
      std::unique_lock display_lock {manager.mutex, std::try_to_lock};
      if (!display_lock.owns_lock()) return recovery_enqueue_e::busy;
      if (!manager.snapshot || manager.snapshot->dump() != incident.policy.snapshot_identity) return recovery_enqueue_e::stale;
      if (!recovery_policy::may_start(
            incident.policy,
            manager.cleanup_generation.load(std::memory_order_acquire),
            snapshot_owner(),
            manager.snapshot->dump(),
            !helper_completion_unknown.load(std::memory_order_acquire),
            false,
            false,
            process_shutdown_preserve_requested())) {
        return recovery_enqueue_e::stale;
      }
      incident.policy.attempted = true;
      const auto generation = incident.policy.cleanup_generation;
      const auto expected_owner = incident.policy.session_owner;
      const auto expected_snapshot = incident.policy.snapshot_identity;
      const auto managed_identities = incident.managed_connector_identities;
      const bool accepted = manager.restore_dispatcher.submit(generation,
        [generation, expected_owner, expected_snapshot, managed_identities, dpms_wake_observed](std::stop_token stop) {
          auto &manager = state();
          stream::session::cleanup_reservation_t cleanup_reservation;
          static constexpr std::array<std::chrono::milliseconds, 0> no_retry_delays {};
          const auto result = cleanup_policy::run_delayed_restore_with_retries(
            nvhttp::stream_lifecycle_mutex(), manager.mutex, manager.cleanup_generation, generation,
            [] { return recovery_owner_active(); },
            [&](const std::uint64_t claimed_generation, const auto deadline) {
              const restore_context_t context {deadline, [&] {
                return !stop.stop_requested() && !process_shutdown_preserve_requested() &&
                       manager.cleanup_generation.load(std::memory_order_acquire) == claimed_generation;
              }};
              restore_context = &context;
              auto context_guard = util::fail_guard([] { restore_context = nullptr; });
              if (snapshot_owner() != expected_owner || !manager.snapshot ||
                  manager.snapshot->dump() != expected_snapshot) {
                return false;
              }
              restore_transaction::result_e failure = restore_transaction::result_e::cancelled;
              json observed_before_restore;
              json verified_physical_layout;
              json selected_recovery_target;
              std::vector<std::string> failed_retirements;
              const auto power_deadline = deadline;
              if (!revert_locked(manager, &failure,
                                 recovery_policy::target_policy_e::automatic_recovery,
                                 &observed_before_restore,
                                 &managed_identities,
                                 dpms_wake_observed,
                                 &failed_retirements,
                                 &verified_physical_layout,
                                 &selected_recovery_target)) {
                const bool connector_cleanup_failure =
                  recovery_policy::solely_virtual_cleanup_failed(
                    failure == restore_transaction::result_e::connector_disconnect_failed,
                    failure == restore_transaction::result_e::connector_disappearance_failed);
                std::ranges::sort(failed_retirements);
                failed_retirements.erase(std::unique(failed_retirements.begin(), failed_retirements.end()),
                                         failed_retirements.end());
                if (!connector_cleanup_failure || failed_retirements.empty() ||
                    !observed_before_restore.contains("outputs") || verified_physical_layout.is_null() || recovery_owner_active() ||
                    !restore_allowed()) return false;

                // The fallback is limited to connectors whose exact retirement
                // failed in the guarded transaction. It is allowed only while
                // KScreen still reports the same verified physical layout.
                auto fresh = query_configuration();
                if (!fresh || !recovery_policy::topology_still_matches(
                                verified_physical_layout, physical_topology_signature(*fresh))) return false;
                const auto guard = std::find_if(verified_physical_layout.begin(),
                  verified_physical_layout.end(), [](const auto &output) {
                    return output.is_object() && output.value("connected", false) &&
                           output.value("enabled", false) &&
                           !mode_policy::managed_connector_name(output.value("name", std::string {}));
                  });
                if (guard == verified_physical_layout.end()) return false;
                const auto guard_name = guard->value("name", std::string {});
                if (guard_name.empty() || !wait_for_capture_publication(guard_name) || !restore_allowed()) return false;
                auto power = display_power::query_dpms_states(power_deadline);
                const auto no_dpms_states = std::map<std::string, display_power::dpms_state_t> {};
                auto guard_power = recovery_connector_state(guard_name, power ? *power : no_dpms_states);
                if (guard_power.dpms_known && !guard_power.dpms_on) return false;
                if (dpms_wake_observed && (!guard_power.dpms_known || !guard_power.dpms_on)) {
                  return false;
                }

                for (const auto &name : failed_retirements) {
                  if (!restore_allowed() || recovery_owner_active()) return false;
                  const auto identity = managed_identities.find(name);
                  if (identity == managed_identities.end() ||
                      !managed_connector_identity_matches(name, identity->second)) return false;
                  fresh = query_configuration();
                  if (!fresh || !recovery_policy::topology_still_matches(
                                  verified_physical_layout, physical_topology_signature(*fresh)) ||
                      !wait_for_capture_publication(guard_name) || !restore_allowed()) return false;
                  power = display_power::query_dpms_states(power_deadline);
                  guard_power = recovery_connector_state(guard_name, power ? *power : no_dpms_states);
                  if (guard_power.dpms_known && !guard_power.dpms_on) return false;
                  if (dpms_wake_observed && (!guard_power.dpms_known || !guard_power.dpms_on)) {
                    return false;
                  }
                  if (!disconnect_managed_output(name)) return false;
                  const auto verify_deadline = std::chrono::steady_clock::now() + output_verification_timeout;
                  if (!wait_for_configuration([&](const json &configuration) {
                        const auto *output = find_output(configuration, name);
                        return !output || !connected(*output);
                      }, true) || std::chrono::steady_clock::now() > verify_deadline) return false;
                  if (!managed_connector_verified_disconnected(name, identity->second)) return false;
                  fresh = query_configuration();
                  if (!fresh || !recovery_policy::topology_still_matches(
                                  verified_physical_layout, physical_topology_signature(*fresh)) || !restore_allowed()) return false;
                }
                for (const auto &name : failed_retirements) {
                  const auto identity = managed_identities.find(name);
                  if (identity == managed_identities.end() ||
                      !managed_connector_verified_disconnected(name, identity->second)) return false;
                }
                if (!fresh || selected_recovery_target.is_null() ||
                    !restore_policy::snapshot_matches(selected_recovery_target, *fresh, true)) return false;
                if (!wait_for_capture_publication(guard_name) || !restore_allowed() || recovery_owner_active() ||
                    !statefile::save_linux_display_snapshot(std::nullopt)) return false;
                manager.snapshot.reset();
                manager.staged_layout.reset();
                manager.snapshot_greeter_handoff = false;
                manager.snapshot_physical_identities.clear();
                manager.protected_retirement.store(nullptr);
                manager.reservations.clear();
                manager.newly_connected_reservations.clear();
                manager.retained_screen_hold.reset();
              }
              auto reset_generation = manager.reset_generation.load(std::memory_order_acquire);
              if (reset_generation && reset_generation <= claimed_generation && restore_allowed()) {
                if (!statefile::save_linux_display_snapshot(std::nullopt)) return false;
                manager.retained_scales.clear();
                statefile::clear_virtual_display_scales();
                (void) manager.reset_generation.compare_exchange_strong(reset_generation, 0, std::memory_order_acq_rel);
              }
              return true;
            }, [] {
              return !process_shutdown_preserve_requested() &&
                     !helper_completion_unknown.load(std::memory_order_acquire);
            }, no_retry_delays, stop, restore_operation_timeout, [](const std::uint64_t) {
              if (!process_shutdown_preserve_requested() && !stream::session::has_capture_runtime_owner()) {
                remote_display_topology::instance().complete_restored_normal_game_cleanup();
              }
            });
          if (result == cleanup_policy::result_e::restored) {
            BOOST_LOG(info) << "Linux display helper: one-shot guarded recovery completed.";
          } else {
            BOOST_LOG(warning) << "Linux display helper: one-shot guarded recovery did not complete; preserving the saved topology.";
          }
        });
      if (!accepted) {
        incident.policy.attempted = false;
        return recovery_enqueue_e::busy;
      }
      return recovery_enqueue_e::queued;
    }

    void start_failed_restore_monitor(state_t &manager, failed_restore_incident_t incident) {
      std::jthread previous;
      {
        std::lock_guard lock {manager.recovery_monitor_mutex};
        if (manager.recovery_monitor_stopping || process_shutdown_preserve_requested()) return;
        if (manager.recovery_monitor.joinable()) {
          manager.recovery_monitor.request_stop();
          previous = std::move(manager.recovery_monitor);
        }
      }
      if (previous.joinable()) previous.join();

      std::lock_guard lock {manager.recovery_monitor_mutex};
      if (manager.recovery_monitor_stopping || process_shutdown_preserve_requested()) return;
      manager.recovery_monitor = std::jthread([&manager, incident = std::move(incident)](std::stop_token stop) mutable {
        recovery_policy::run_monitor_safely([&] {
          recovery_policy::wake_event_tracker_t events;
          recovery_policy::topology_change_tracker_t<json> physical_topology_events;
          std::map<std::string, display_power::dpms_state_t> sampled_dpms;
          bool ready = false;
          bool dpms_wake_observed = false;
          display_power::observe_events([&](const display_power::observation_t &event) {
            const auto incident_state = recovery_incident_current(manager, incident);
            if (incident_state == recovery_check_e::stale) return false;
            if (event.kind == display_power::observation_t::kind_e::power) {
              sampled_dpms[event.output] = event.power;
              const auto sample = recovery_connector_state(event.output, sampled_dpms);
              if (!ready) {
                events.prime(event.output, sample);
                return true;
              }
              const auto edge = events.observe(event.output, sample);
              if (!edge) return true;
              dpms_wake_observed = dpms_wake_observed || edge.dpms_woke;
            } else if (event.kind == display_power::observation_t::kind_e::topology) {
              if (!ready || mode_policy::managed_connector_name(event.output)) return true;
            }
            const auto observed_topology = query_configuration();
            std::optional<json> observed_physical_signature;
            if (observed_topology) {
              auto signature = physical_topology_signature(*observed_topology);
              if (!signature.is_null()) observed_physical_signature = std::move(signature);
            }
            if (event.kind == display_power::observation_t::kind_e::baseline_ready) {
              ready = true;
              if (observed_physical_signature) physical_topology_events.prime(*observed_physical_signature);
              return true;
            }
            const bool topology_changed = physical_topology_events.observe(observed_physical_signature);
            if (incident_state == recovery_check_e::busy || (!dpms_wake_observed && !topology_changed)) return true;
            {
              const restore_context_t context {
                std::chrono::steady_clock::now() + helper_reply_timeout + output_verification_timeout,
                [&] {
                  return !stop.stop_requested() && !process_shutdown_preserve_requested() &&
                         manager.cleanup_generation.load(std::memory_order_acquire) == incident.policy.cleanup_generation;
                }
              };
              restore_context = &context;
              auto context_guard = util::fail_guard([] { restore_context = nullptr; });
              const auto &current = observed_topology;
              if (current) {
                const bool physical_target_verified = std::ranges::any_of(
                  current->value("outputs", json::array()), [&](const auto &output) {
                    if (!output.is_object() || !output.value("connected", false) ||
                        mode_policy::managed_connector_name(output.value("name", std::string {}))) return false;
                    const auto name = output.value("name", std::string {});
                    const auto connector = recovery_connector_state(name, sampled_dpms);
                    if (!connector.present() ||
                        (connector.dpms_known && !connector.dpms_on)) return false;
                    return !dpms_wake_observed || connector.dpms_known;
                  });
                if (physical_target_verified) {
                  const auto queued = enqueue_failed_restore_recovery(manager, incident, dpms_wake_observed);
                  if (queued == recovery_enqueue_e::queued || queued == recovery_enqueue_e::stale) return false;
                }
              }
            }
            return true;
          }, [&] {
            return !stop.stop_requested() && !process_shutdown_preserve_requested() &&
                   manager.cleanup_generation.load(std::memory_order_acquire) == incident.policy.cleanup_generation;
          });
        }, [](const std::string_view detail) {
          if (detail.empty()) {
            BOOST_LOG(error) << "Linux display recovery monitor stopped after an unknown exception; saved topology is retained.";
          } else {
            BOOST_LOG(error) << "Linux display recovery monitor stopped: " << detail << "; saved topology is retained.";
          }
        });
      });
    }
  }  // namespace

  static bool dispatch_restore(std::chrono::milliseconds delay, std::string reason, bool reset) {
    if (process_shutdown_preserve_requested()) {
      return true;
    }
    auto &manager = state();
    const auto generation = manager.cleanup_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (reset) {
      // Coalescing later restores must retain an accepted persistence reset.
      auto previous = manager.reset_generation.load(std::memory_order_acquire);
      while (previous < generation &&
             !manager.reset_generation.compare_exchange_weak(previous, generation, std::memory_order_acq_rel)) {}
    }
    const bool accepted = manager.restore_dispatcher.submit(generation,
      [generation, reason = std::move(reason)](std::stop_token stop) {
        auto &manager = state();
        stream::session::cleanup_reservation_t cleanup_reservation;
        constexpr std::array retry_delays {std::chrono::milliseconds(250), std::chrono::milliseconds(1000)};
        unsigned attempt = 0;
        std::optional<restore_transaction::result_e> last_transaction_failure;
        std::optional<failed_restore_incident_t> failed_incident;
        std::uint64_t last_claimed_generation = 0;
        json last_observed_topology;
        const auto result = cleanup_policy::run_delayed_restore_with_retries(
          nvhttp::stream_lifecycle_mutex(), manager.mutex, manager.cleanup_generation, generation,
          [] {
            // Normal paused apps may reach their display timeout. Retained
            // Remote Monitors remain owners even without an active transport.
            return stream::session::has_capture_runtime_owner() || display_target::leases().has_borrowers() ||
                   !remote_display_topology::instance().protected_remote_monitor_client_ids().empty();
          },
          [&](const std::uint64_t claimed_generation, const auto deadline) {
            ++attempt;
            last_claimed_generation = claimed_generation;
            last_transaction_failure.reset();
            failed_incident.reset();
            last_observed_topology = json {};
            const restore_context_t context {deadline, [&] {
              return !stop.stop_requested() && !process_shutdown_preserve_requested() &&
                     manager.cleanup_generation.load(std::memory_order_acquire) == claimed_generation;
            }};
            restore_context = &context;
            auto context_guard = util::fail_guard([] { restore_context = nullptr; });
            BOOST_LOG(info) << "Linux display helper: restoring outputs (reason=" << reason << ", attempt=" << attempt << ").";
            restore_transaction::result_e failure_result = restore_transaction::result_e::cancelled;
            json observed_topology;
            if (!revert_locked(manager, &failure_result,
                               recovery_policy::target_policy_e::saved_baseline,
                               &observed_topology)) {
              if (failure_result != restore_transaction::result_e::cancelled) {
                last_transaction_failure = failure_result;
                if (observed_topology.contains("outputs")) {
                  last_observed_topology = std::move(observed_topology);
                }
                if (!helper_completion_unknown.load(std::memory_order_acquire) &&
                    manager.snapshot && snapshot_policy::valid(*manager.snapshot)) {
                  failed_restore_incident_t candidate;
                  candidate.policy.cleanup_generation = claimed_generation;
                  candidate.policy.session_owner = snapshot_owner();
                  candidate.policy.snapshot_identity = manager.snapshot->dump();
                  candidate.policy.restore_callback_claimed = true;
                  candidate.policy.transaction_failed = true;
                  candidate.policy.helper_completion_known = true;
                  candidate.physical_outputs = recovery_physical_outputs(*manager.snapshot, last_observed_topology);
                  candidate.managed_connector_identities = managed_connector_identities();
                  if (!candidate.physical_outputs.empty() && !candidate.managed_connector_identities.empty()) {
                    failed_incident = std::move(candidate);
                  }
                }
              }
              return false;
            }
            auto reset_generation = manager.reset_generation.load(std::memory_order_acquire);
            if (reset_generation && reset_generation <= claimed_generation && restore_allowed()) {
              if (!statefile::save_linux_display_snapshot(std::nullopt)) {
                return false;
              }
              manager.retained_scales.clear();
              statefile::clear_virtual_display_scales();
              (void) manager.reset_generation.compare_exchange_strong(reset_generation, 0, std::memory_order_acq_rel);
            }
            return true;
          }, [] {
            return !process_shutdown_preserve_requested() &&
                   !display_target::leases().completion_uncertain() &&
                   !helper_completion_unknown.load(std::memory_order_acquire);
          }, retry_delays, stop, restore_operation_timeout, [](const std::uint64_t) {
            // The lifecycle gate is still held and the display mutex released.
            // Only a verified restore can retire ended logical roles; live
            // capture and retained Remote Monitors remain protected.
            if (!process_shutdown_preserve_requested() && !stream::session::has_capture_runtime_owner()) {
              remote_display_topology::instance().complete_restored_normal_game_cleanup();
            }
          }, [&manager](bool) {
            if (!process_shutdown_preserve_requested()) manager.retained_screen_hold.reset();
          });
        if (result == cleanup_policy::result_e::failed) {
          BOOST_LOG(error) << "Linux display helper: restore failed; preserving saved topology (reason=" << reason << ").";
          const auto current_generation = manager.cleanup_generation.load(std::memory_order_acquire);
          if (last_transaction_failure && failed_incident && last_claimed_generation != 0 &&
              recovery_policy::failed_claim_is_current(last_claimed_generation, current_generation) &&
              !helper_completion_unknown.load(std::memory_order_acquire) &&
              !process_shutdown_preserve_requested()) {
            // The incident was bound while the claimed callback held both
            // lifecycle and display gates; avoid a second lock race that could
            // silently discard a valid recovery ticket.
            start_failed_restore_monitor(manager, std::move(*failed_incident));
          }
        } else if (result == cleanup_policy::result_e::restored) {
          BOOST_LOG(info) << "Linux display helper: restore completed (reason=" << reason << ").";
        } else {
          BOOST_LOG(debug) << "Linux display helper: restore superseded or still owned (reason=" << reason << ").";
        }
      }, std::max(delay, std::chrono::milliseconds::zero()));
    if (!accepted) BOOST_LOG(warning) << "Linux display helper: restore request was not accepted.";
    return accepted;
  }

  // The lifecycle gate protects the owner sample. Recheck a maintenance
  // claim under the display lock in case a newer request has taken over.
  static void release_idle_screen_hold(bool capture_runtime_owned, std::optional<std::uint64_t> claim) {
    if (capture_runtime_owned || display_target::leases().has_borrowers() ||
        remote_display_topology::instance().has_live_managed_client_identity()) return;
    auto &manager = state();
    std::lock_guard lock {manager.mutex};
    if (!process_shutdown_preserve_requested() &&
        (!claim || manager.cleanup_generation.load(std::memory_order_acquire) == *claim)) {
      manager.retained_screen_hold.reset();
    }
  }

  void release_fenced_idle_screen_hold(bool capture_runtime_owned) {
    if (display_target::leases().completion_uncertain()) release_idle_screen_hold(capture_runtime_owned, std::nullopt);
  }

  bool revert() {
    return dispatch_restore({}, "immediate restore", false);
  }

  bool reset_persistence() {
    return dispatch_restore({}, "reset display persistence", true);
  }

  void schedule_revert(const std::chrono::milliseconds delay, std::string reason) {
    (void) dispatch_restore(delay, std::move(reason), false);
  }

  void cancel_scheduled_revert() {
    auto &manager = state();
    const auto generation = manager.cleanup_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    manager.restore_dispatcher.cancel(generation);
  }

  void shutdown_restore_worker(bool drain) {
    auto &manager = state();
    // A passive recovery waiter must never keep standalone shutdown's drain
    // alive. Sysfs polling checks stop every two seconds; a single in-flight
    // KScreen query can delay the join by at most its ten-second reply bound.
    discard_encoded_retirement();
    manager.protected_retirement.store(nullptr);
    manager.retirement_dispatcher.stop();
    stop_recovery_monitor(manager);
    if (drain) manager.restore_dispatcher.drain();
    manager.restore_dispatcher.stop();
  }

  static bool recover_emergency_physical_display() {
    if (!restore_allowed()) return false;
    auto current = query_configuration();
    if (!current || !restore_allowed()) return false;
    if (emergency_policy::physical_active(*current)) return true;
    // The explicit emergency action authorizes activating a disabled monitor.
    // Keep failed saved intent intact; this is a temporary usable desktop.
    for (const auto &candidate : emergency_policy::physical_candidates(*current)) {
      if (!restore_allowed()) return false;
      current = query_configuration();
      if (!current || !restore_allowed()) return false;
      if (emergency_policy::physical_active(*current)) return true;
      const auto name = candidate.value("name", std::string {});
      const auto *present = find_output(*current, name);
      if (!present || !connected(*present)) continue;
      const auto arguments = output_activation_arguments(candidate, present, name);
      if (arguments.empty() || !execute_configuration(arguments, "emergency physical recovery")) continue;
      if (wait_for_snapshot_activation(json {{"outputs", json::array({candidate})}})) {
        BOOST_LOG(info) << "Linux private display: emergency recovery activated physical output " << name << '.';
        return true;
      }
    }
    BOOST_LOG(warning) << "Linux private display: emergency recovery could not verify an active physical output.";
    return false;
  }

  termination_result_t terminate_all() {
    auto target_mutation = display_target::leases().begin_mutation();
    if (!target_mutation) return {};
    if (linux_display::hyprland_kms_session()) return {};
    auto &manager = state();
    stream::session::cleanup_reservation_t cleanup_reservation;
    const auto generation = manager.cleanup_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    manager.restore_dispatcher.cancel(generation);
    termination_result_t result;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds {90};
    // Maintenance cancelled the idle worker. Settle its screen hold even
    // when completion is uncertain, without lifting the native mutation fence.
    const auto settle_idle_power = [&](std::uint64_t claimed_generation) {
      if (!result.topology_restored) release_idle_screen_hold(stream::session::has_capture_runtime_owner(), claimed_generation);
    };
    const auto outcome = cleanup_policy::run_delayed_restore(
      nvhttp::stream_lifecycle_mutex(), manager.mutex, manager.cleanup_generation, generation,
      [] { return true; },
      [&] {
        const auto claimed_generation = generation + 1;
        auto valid = [&] {
          return !process_shutdown_preserve_requested() &&
                 manager.cleanup_generation.load(std::memory_order_acquire) == claimed_generation;
        };
        restore_context_t context {std::min(deadline, std::chrono::steady_clock::now() + restore_operation_timeout), valid};
        restore_context = &context;
        auto context_guard = util::fail_guard([] { restore_context = nullptr; });
        manager.reset_generation.store(0, std::memory_order_release);
        // Discover the entire driver pool, not only configured or reserved slots.
        // Never send disconnect commands for physical or other drivers' outputs.
        const auto outputs = discover_managed_outputs();
        const auto terminated = cleanup_policy::terminate_outputs(outputs,
          [&] {
            context.deadline = std::min(deadline, std::chrono::steady_clock::now() + restore_operation_timeout);
            const bool restored = revert_locked(manager);
            context.deadline = deadline;
            return restored;
          },
          [](const std::string &name) { return disconnect_managed_output(name); },
          [&](const auto &names) {
            const auto verify_deadline = std::min(deadline, std::chrono::steady_clock::now() + output_verification_timeout);
            do {
              if (!restore_allowed()) return false;
              const bool disconnected = std::ranges::all_of(names, [](const auto &name) {
                const auto path = connector_sysfs_path(name);
                if (path.empty()) return false;
                std::ifstream status {std::filesystem::path {path} / "status"};
                std::string value;
                return status >> value && value == "disconnected";
              });
              if (disconnected) return true;
              std::this_thread::sleep_for(std::chrono::milliseconds {50});
            } while (std::chrono::steady_clock::now() < verify_deadline);
            return false;
          }, [&] { return valid() && restore_allowed(); });
        result = {terminated.topology_restored, terminated.virtual_displays_removed};
        if (result.virtual_displays_removed) {
          result.physical_display_recovered = recover_emergency_physical_display();
          manager.protected_retirement.store(nullptr);
          manager.reservations.clear();
          manager.newly_connected_reservations.clear();
        }
        return result.virtual_displays_removed;
      }, {}, deadline, [&](const std::uint64_t claimed_generation) {
        // Drop logical owners only after verified removal and outside the display
        // lock. This avoids compositor callbacks recreating a terminated output.
        remote_display_topology::instance().shutdown(true);
        settle_idle_power(claimed_generation);
      }, cleanup_policy::admission_e::override_owners, settle_idle_power);
    result.virtual_displays_removed = outcome == cleanup_policy::result_e::restored;
    BOOST_LOG(info) << "Linux private display: terminal cleanup removed=" << result.virtual_displays_removed
                    << ", restored=" << result.topology_restored << '.';
    return result;
  }

  bool capable() {
    return doctor_path().has_value() && !configured_outputs().empty();
  }

  bool ready() {
    if (!doctor_path() || !broker_socket_ready()) {
      return false;
    }
    for (const auto &name : configured_outputs()) {
      if (is_managed_output(name)) {
        // A dormant managed connector is healthy only while both its kernel
        // node and the root-owned control endpoint exist. This remains a
        // passive readiness check; actual IPC is reserved for transitions.
        if (!connector_sysfs_path(name).empty()) {
          return true;
        }
        continue;
      }
      if (connector_is_connected(name)) {
        return true;
      }
    }
    return false;
  }

  bool hdr_capable() {
    return std::ranges::any_of(configured_outputs(), connector_hdr_capable);
  }

  bool kernel_hdr_pool_available() {
    return std::ranges::any_of(configured_outputs(), connector_hdr_capable);
  }

  bool kernel_pool_available() {
    if (linux_display::hyprland_kms_session()) return false;
    return !discover_managed_outputs().empty();
  }

  std::vector<std::string> private_output_names() {
    return configured_outputs();
  }

  std::size_t client_output_capacity() {
    return configured_client_output_capacity(configured_outputs(), discover_managed_outputs(), connector_is_connected);
  }

  std::optional<display_device::EnumeratedDeviceList> enumerate_devices(
    const display_device::DeviceEnumerationDetail detail
  ) {
    const auto configuration = query_configuration();
    if (!configuration) {
      return std::nullopt;
    }
    display_device::EnumeratedDeviceList result;
    for (const auto &output : (*configuration)["outputs"]) {
      if (!connected(output)) {
        continue;
      }
      display_device::EnumeratedDevice device;
      device.m_device_id = output.value("name", std::string {});
      device.m_display_name = device.m_device_id;
      device.m_friendly_name = is_managed_output(device.m_device_id) ?
                                 "Vibepollo Private Display (" + device.m_device_id + ")" :
                                 device.m_device_id;
      device.m_monitor_device_path = connector_sysfs_path(device.m_device_id);
      if (detail == display_device::DeviceEnumerationDetail::Full && enabled(output)) {
        display_device::EnumeratedDevice::Info info;
        const auto size = output.value("size", json::object());
        info.m_resolution = {
          size.value("width", 0u),
          size.value("height", 0u),
        };
        info.m_resolution_scale = output.value("scale", 1.0);
        info.m_refresh_rate = output_refresh(output);
        info.m_primary = output.value("priority", 0) == 1;
        const auto pos = output.value("pos", json::object());
        info.m_origin_point = {pos.value("x", 0), pos.value("y", 0)};
        if (output_hdr_capable(&output, device.m_device_id)) {
          info.m_hdr_state = output.value("hdr", false) ? display_device::HdrState::Enabled : display_device::HdrState::Disabled;
        }
        device.m_info = info;
        std::set<unsigned int> refresh_millihz;
        for (const auto &mode : output.value("modes", json::array())) {
          refresh_millihz.insert(static_cast<unsigned int>(std::round(mode.value("refreshRate", 0.0) * 1000.0)));
        }
        for (const auto value : refresh_millihz) {
          device.m_supported_refresh_rates.push_back({value, 1000});
        }
      }
      result.push_back(std::move(device));
    }
    return result;
  }

  std::string enumerate_devices_json(const display_device::DeviceEnumerationDetail detail) {
    const auto devices = enumerate_devices(detail);
    if (!devices) {
      return "[]";
    }
    return display_device::toJson(*devices, std::nullopt);
  }
}  // namespace platf::linux_private_display
