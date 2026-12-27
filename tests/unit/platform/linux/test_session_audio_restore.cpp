#include "packaging/linux/vibepollo-session-protocol.h"
#include "src/app_audio_termination.h"
#include "src/shutdown_phase.h"
#include "src/audio_context.h"
#include "src/host_stream_control.h"
#include "src/platform/linux/display_helper_process.h"

#include <algorithm>
#include <bitset>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <future>
#include <gio/gio.h>
#include <iostream>
#include <map>
#include <nlohmann/json.hpp>
#include <regex>
#include <sstream>
#include <string_view>

#define BOOST_LOG(level) std::clog

namespace fixture_std {
  using namespace std;
  namespace chrono {
    using namespace std::chrono;
    struct steady_clock {
      using time_point = std::chrono::steady_clock::time_point;
      static inline time_point current {};
      static time_point now() { return current; }
    };
  }  // namespace chrono
  namespace this_thread {
    [[maybe_unused]] void sleep_until(chrono::steady_clock::time_point deadline) {
      chrono::steady_clock::current = deadline;
    }
  }
}  // namespace fixture_std

namespace platf {
  namespace {
    constexpr auto session_exec_path = "/fake/session-exec";
    constexpr auto streaming_sink = "sink-sunshine-stereo";
    constexpr auto surround_sink = "sink-sunshine-surround51";
    constexpr auto hdmi = "alsa_output.hdmi-stereo";
    constexpr auto preferred = "usb-speakers";
    constexpr unsigned PA_INVALID_INDEX = UINT32_MAX;
    namespace speaker {
      constexpr std::uint8_t map_stereo[2] {};
      constexpr std::uint8_t map_surround51[6] {};
      constexpr std::uint8_t map_surround71[8] {};
    }

    struct {
      bool pipewire = true;
      bool preference_metadata_unavailable = false;
      bool hdmi_present = true;
      int assignment_status = 0;
      bool apply_assignment = true;
      bool change_before_ack = false;
      bool change_after_clear = false;
      bool lose_late_ack_recheck = false;
      std::string immediate_selection;
      bool apply_after_first_read = false;
      unsigned stale_replies = 0;
      std::string pending_assignment;
      bool slow_snapshot = false;
      unsigned server_delay_ms = 0;
      unsigned preference_delay_ms = 0;
      std::function<void()> on_discovery;
      bool older_broker = false;
      bool fast_discovery_error = false;
      bool separate_metadata = false;
      bool vanished_speaker = false;
      bool redirect_on_rejection = false;
      std::string_view startup_fault;
      bool startup_timeout = false;
      unsigned server_reads = 0;
      unsigned preference_reads = 0;
      bool streaming_sink_present = false;
      bool fail_default_refresh = false;
      unsigned default_refresh_failures = 0;
      unsigned default_refresh_delay_ms = 0;
      unsigned malformed_inventory_replies = 0;
      bool preexisting_null_sinks = false;
      unsigned stereo_module = 0;
      unsigned stereo_creates = 0;
      bool reject_stereo_unload = false;
      bool preferred_present = false;
      bool change_after_host_restore = false;
      unsigned restore_inventory_failures = 0;
      bool legacy_host_lookup = false;
      unsigned restore_inventory_reads = 0;
      bool slow_restore_inventory = false;
      unsigned restore_inventory_delay_ms = 0;
      bool malformed_restore_inventory = false;
      std::function<void()> on_restore_inventory_reply;
      std::string host_write_sink;
      bool stale_inventory = false, stale_short = false, delay_promotion = false;
      bool delay_host_pactl = false;
      bool delay_host_ack = false;
      int host_write_status = 0;
      bool apply_host_write = true;
      bool lose_host_verification = false, permanent_read_loss = false;
      int final_write_status = 0;
      bool change_on_final_rejection = false;
      std::string_view preferred_port_availability;
      std::string_view hdmi_port_availability = "available";
      bool malformed_hdmi_availability = false;
      std::vector<std::string_view> hdmi_enumerated_ports;
      std::vector<std::string_view> preferred_enumerated_ports;
      bool slow_inventory = false;
      unsigned short_inventory_delay_ms = 0;
      unsigned detailed_inventory_delay_ms = 0;
      unsigned inventory_failures = 0;
      bool recover_inventory = false;
      unsigned inventory_reads = 0;
      unsigned ownership_failures = 0;
      unsigned ownership_reads = 0;
      unsigned ownership_delay_ms = 0;
      fixture_std::chrono::steady_clock::time_point ownership_available_at {};
      unsigned first_ownership_delay_ms = 0;
      bool sample_before_reply = false;
      bool switch_during_probe = false;
      bool paired_unavailable = false;
      unsigned support_delay_ms = 50;
      unsigned rejection_delay_ms = 0;
      bool paired_timeout = false;
      unsigned paired_attempts = 0;
      unsigned paired_observe_ms = 0;
      unsigned paired_echo_ms = 0;
      unsigned paired_sync_ms = 0;
      unsigned paired_restore_ms = 0;
      unsigned verification_delay_ms = 0;
      bool only_first_ownership_reply = false;
      bool numeric_details_unavailable = false;
      bool targeted_index_unavailable = false;
      bool replace_numeric_before_write = false;
      unsigned targeted_index_reads = 0;
      unsigned targeted_delay_ms = 0;
      unsigned restore_write_delay_ms = 0;
      unsigned terminal_delay_ms = 0;
      unsigned startup_delay_ms = 0;
      unsigned assignment_delay_ms = 0;
      std::function<void()> first_startup_query;
      std::function<void()> first_numeric_query;
      bool delay_write_ack_only = false;
      std::string effective = hdmi;
      std::string captured_sink;
      std::string preference = hdmi;
      std::string existing_virtual;
      std::vector<std::string> history;
      std::vector<std::string> default_writes;
      unsigned preference_writes = 0;
      bool stall_final_write = false;
      bool stall_stereo_unload = false;
      unsigned unload_delay_ms = 0;
      unsigned unload_attempts = 0;
      unsigned unloaded = 0;
      std::vector<std::string> removed_modules;

      bool available(const std::string &sink) const {
        return (sink == hdmi && hdmi_present && hdmi_port_availability != "not available") ||
               (sink == preferred && preferred_present) ||
               (sink == streaming_sink && streaming_sink_present) ||
               (!existing_virtual.empty() && sink == existing_virtual) ||
               sink == "controller" || sink == "headset" || sink == "other-speaker";
      }

      // WirePlumber promotes each configured choice in its stored history,
      // and clearing the configured preference clears the history.
      void configure(const std::string &sink) {
        preference = sink;
        if (sink.empty()) {
          history.clear();
        } else {
          std::erase(history, sink);
          history.insert(history.begin(), sink);
        }
      }

      void rescan() {
        effective = "controller";
        if (pipewire) {
          if (available(preference)) {
            effective = preference;
            return;
          }
          const auto stored = std::find_if(history.begin(), history.end(), [&](const auto &sink) { return available(sink); });
          if (stored != history.end()) effective = *stored;
        }
      }
    } desktop;

    struct broker_reply_t {
      int status = 0;
      std::string stdout_text;
      std::string stderr_text;
      unsigned delay_ms = 0;
      std::vector<std::string> pending_write {};
      fixture_std::chrono::steady_clock::time_point started_at = fixture_std::chrono::steady_clock::now();
    };

    std::string sink_with_port(std::string_view name, std::string_view availability, bool malformed = false) {
      auto entry = R"({"name":")" + std::string {name} +
        R"(","active_port":"main","ports":[{"name":"aux","availability":"available"},{"name":"main")";
      if (malformed) {
        entry += R"(,"availability":false)";
      } else if (!availability.empty()) {
        entry += R"(,"availability":")" + std::string {availability} + '"';
      }
      return entry + "}]}";
    }

    std::string sink_with_enumerated_ports(std::string_view name, const std::vector<std::string_view> &ports) {
      auto entry = R"({"name":")" + std::string {name} + R"(","active_port":null,"ports":[)";
      for (std::size_t index = 0; index < ports.size(); ++index) {
        if (index) entry += ',';
        entry += R"({"name":"port-)" + std::to_string(index) + '"';
        if (!ports[index].empty()) {
          entry += R"(,"availability":")" + std::string {ports[index]} + '"';
        }
        entry += '}';
      }
      return entry + "]}";
    }

    broker_reply_t broker_reply(const std::vector<std::string> &command) {
      const auto &verb = command[0];
      const bool reads_route = verb == "audio-get-default" ||
        (verb == "audio-default-preference" && command.size() == 1);
      if (reads_route && !desktop.default_writes.empty()) {
        if (desktop.ownership_failures) {
          --desktop.ownership_failures;
          return {1, {}, "No reply"};
        }
      }
      if (verb == "audio-restore-preference") {
        if (desktop.preference != command[1]) return {};
        ++desktop.preference_writes;
        desktop.configure(command[2]);
        desktop.rescan();
        if (desktop.change_after_host_restore) desktop.configure("controller");
        if (desktop.preference != command[2]) return {VIBEPOLLO_SESSION_COMPLETION_UNKNOWN, {}, {}};
        ++desktop.preference_writes;
        desktop.configure(command[3]);
        desktop.rescan();
        return {};
      }
      if (verb == "audio-server-info") {
        if (desktop.separate_metadata && desktop.server_reads <= 2) return {1, {}, "unavailable"};
        return {0, desktop.pipewire ? "Server String: fake\nServer Name: PulseAudio (on PipeWire 1.6.12)\n" :
                                        "Server String: fake\nServer Name: pulseaudio\n", {}};
      }
      if (verb == "audio-get-default") {
        if (desktop.fail_default_refresh) return {1, {}, "Default unavailable"};
        if (desktop.default_refresh_failures) {
          --desktop.default_refresh_failures;
          return {1, {}, "Default temporarily unavailable"};
        }
        return {0, desktop.effective + '\n', {}};
      }
      if (verb == "audio-capture") {
        desktop.captured_sink = desktop.effective;
        return {};
      }
      if (verb == "audio-sink-info" && command[1] == "index") {
        ++desktop.targeted_index_reads;
        if (desktop.recover_inventory) {
          desktop.short_inventory_delay_ms = 0;
          return {1, {}, {}};
        }
        if (desktop.targeted_index_unavailable || command[2] != "42") return {1, {}, {}};
        // Once the assignment is sent, this index can refer to another sink.
        return {0, desktop.default_writes.empty() ? "headset\navailable\n" : "other-speaker\navailable\n", {}};
      }
      if (verb == "audio-sink-info" && command[1] == "name") {
        if (desktop.legacy_host_lookup || command[2] != hdmi || !desktop.hdmi_present) return {1, {}, {}};
        if (desktop.malformed_hdmi_availability || desktop.hdmi_port_availability.empty() ||
            std::ranges::find(desktop.hdmi_enumerated_ports, "") != desktop.hdmi_enumerated_ports.end()) {
          return {0, command[2] + "\nunknown\n", {}};
        }
        return {0, command[2] + (desktop.available(hdmi) ? "\navailable\n" : "\nunavailable\n"), {}};
      }
      if (verb == "audio-list-sinks" && command.size() == 2 && command[1] == "details") {
        if (desktop.malformed_inventory_replies) {
          --desktop.malformed_inventory_replies;
          return {0, R"([{"invalid":true}])", {}};
        }
        if (desktop.default_writes.empty() && desktop.numeric_details_unavailable) return {1, {}, "No reply"};
        if (desktop.malformed_restore_inventory) return {0, "[", {}};
        if (desktop.stale_inventory && desktop.default_writes.empty()) return {0, "[]", {}};
        std::string inventory = R"([{"index":142,"name":"other-speaker","active_port":null,"ports":[]},{"index":42,"name":"headset","active_port":null,"ports":[]})";
        if (desktop.hdmi_present) {
          inventory += ',' + (desktop.hdmi_enumerated_ports.empty() ?
            sink_with_port(hdmi, desktop.hdmi_port_availability, desktop.malformed_hdmi_availability) :
            sink_with_enumerated_ports(hdmi, desktop.hdmi_enumerated_ports));
        }
        if (!desktop.preferred_enumerated_ports.empty()) {
          inventory += ',' + sink_with_enumerated_ports(preferred, desktop.preferred_enumerated_ports);
        } else if (!desktop.preferred_port_availability.empty()) {
          inventory += ',' + sink_with_port(preferred, desktop.preferred_port_availability);
        }
        if (desktop.preexisting_null_sinks) {
          inventory += R"(,{"name":"sink-sunshine-stereo","owner_module":77},{"name":"sink-sunshine-surround51","owner_module":78},{"name":"sink-sunshine-surround71","owner_module":79})";
        }
        if (desktop.streaming_sink_present) {
          inventory += R"(,{"name":"sink-sunshine-stereo","owner_module":)" + std::to_string(desktop.stereo_module) + '}';
        }
        if (desktop.stereo_creates) {
          inventory += R"(,{"name":"sink-sunshine-surround51","owner_module":102},{"name":"sink-sunshine-surround71","owner_module":103})";
        }
        return {0, inventory + ']', {}};
      }
      if (verb == "audio-list-sinks") {
        if (desktop.stale_inventory || desktop.stale_short) return {0, "142\tother-speaker\tfake\n", {}};
        std::string inventory = "142\tother-speaker\tfake\n42\theadset\tfake\n";
        if (desktop.hdmi_present) inventory += std::string {"11\t"} + hdmi + "\tfake\n";
        if (!desktop.preferred_port_availability.empty()) inventory += std::string {"12\t"} + preferred + "\tfake\n";
        if (!desktop.existing_virtual.empty()) {
          inventory += "77\t" + desktop.existing_virtual + "\tfake\n";
        }
        if (desktop.preexisting_null_sinks) {
          inventory += "77\tsink-sunshine-stereo\tfake\n78\tsink-sunshine-surround51\tfake\n79\tsink-sunshine-surround71\tfake\n";
        }
        return {0, std::move(inventory), {}};
      }
      if (verb == "audio-create-null") {
        if (command[1] == "stereo") {
          desktop.streaming_sink_present = true;
          desktop.stereo_module = desktop.stereo_creates++ ? 104 : 101;
          return {0, std::to_string(desktop.stereo_module) + '\n', {}};
        }
        return {0, command[1] == "stereo" ? "101\n" : command[1] == "surround51" ? "102\n" : "103\n", {}};
      }
      if (verb == "audio-remove-null") {
        ++desktop.unloaded;
        desktop.removed_modules.push_back(command[1]);
        if (command[1] == std::to_string(desktop.stereo_module)) {
          if (desktop.reject_stereo_unload) return {1, {}, "Module unload rejected"};
          desktop.streaming_sink_present = false;
          if (desktop.effective == streaming_sink) desktop.rescan();
        }
        return {0, {}, {}};
      }
      if (verb == "audio-set-default") {
        const bool assignment = desktop.default_writes.empty();
        desktop.default_writes.push_back(command[1]);
        const auto sink = command[1] == "42" ? "headset" : command[1];
        if (desktop.replace_numeric_before_write) {
          // pactl would resolve the reused index to a different device.
          if (command[1] == "42") desktop.effective = "other-speaker";
          return {1, {}, "Original sink disappeared"};
        }
        if (desktop.vanished_speaker && sink == "other-speaker") {
          if (desktop.redirect_on_rejection) {
            desktop.configure("controller");
            desktop.rescan();
          }
          return {1, {}, "No such entity"};
        }
        if (sink == "99" || sink == "auto_null" || (sink == hdmi && !desktop.hdmi_present) ||
            (sink == streaming_sink && !desktop.streaming_sink_present && !desktop.preexisting_null_sinks &&
             desktop.existing_virtual != streaming_sink)) {
          return {1, {}, "No such entity"};
        }
        if (!assignment || desktop.apply_assignment) {
          if (sink == "@NONE@") {
            desktop.configure({});
            desktop.rescan();
            if (desktop.change_after_clear) {
              desktop.configure("headset");
              desktop.effective = "headset";
            }
          } else if (assignment && desktop.apply_after_first_read) {
            desktop.pending_assignment = sink;
          } else {
            desktop.effective = sink;
            if (desktop.pipewire) desktop.configure(sink);
          }
        }
        if (assignment && desktop.change_before_ack) {
          desktop.preference = "unavailable.headset";
        }
        if (assignment && !desktop.immediate_selection.empty()) {
          desktop.configure(desktop.immediate_selection);
          desktop.effective = desktop.immediate_selection;
        }
        const auto status = assignment ? desktop.assignment_status : 0;
        return {status, {}, status ? "Assignment acknowledgement failed" : ""};
      }
      if (verb == "audio-default-preference" && !desktop.pipewire && command.size() == 1) {
        if (desktop.separate_metadata) return {0, "Found \"default\" metadata 32\n", {}};
        return {1, {}, "No PipeWire metadata on a native PulseAudio server"};
      }
      if (verb == "audio-default-preference" && desktop.pipewire) {
        if (command.size() == 1) {
          if (desktop.preference_metadata_unavailable) return {1, {}, "No metadata"};
          std::string output = "Found \"default\" metadata 32\n";
          if (!desktop.preference.empty()) {
            output += "update: id:0 key:'default.configured.audio.sink' value:'{ \"name\": \"" +
                      desktop.preference + "\" }' type:'Spa:String:JSON'\n";
          }
          if (!desktop.pending_assignment.empty() && desktop.stale_replies) {
            --desktop.stale_replies;
          } else if (!desktop.pending_assignment.empty()) {
            desktop.configure(desktop.pending_assignment);
            desktop.pending_assignment.clear();
            desktop.rescan();
            if (desktop.lose_late_ack_recheck) desktop.ownership_failures = 1;
          }
          return {0, std::move(output), {}};
        }
        if (command[1] == desktop.host_write_sink && !desktop.host_write_sink.empty()) {
          if (desktop.delay_promotion) desktop.pending_assignment = command[1];
          else if (desktop.apply_host_write) desktop.configure(command[1]);
          if (desktop.lose_host_verification) desktop.ownership_failures = desktop.permanent_read_loss ? 1000 : 2;
          if (desktop.change_after_host_restore) desktop.configure("controller");
          desktop.rescan();
          return {desktop.host_write_status, {}, "Host write acknowledgement failed"};
        }
        if (desktop.final_write_status && (command[1] == hdmi || command[1].empty())) {
          if (desktop.change_on_final_rejection) {
            desktop.configure("headset");
            desktop.rescan();
          }
          return {desktop.final_write_status, {}, "Final write failed"};
        }
        desktop.configure(command[1]);
        if (desktop.change_after_host_restore && command[1] == hdmi) {
          desktop.configure("other-speaker");
        }
        desktop.rescan();
        return {0, {}, {}};
      }
      std::abort();
    }

    // Let the production command runner interpret exit status, including 125.
    GSubprocess *fixture_spawn(const gchar *const *argv, GSubprocessFlags, GError **) {
      std::vector<std::string> command;
      for (auto arg = argv + 1; *arg; ++arg) command.emplace_back(*arg);
      unsigned delay = desktop.terminal_delay_ms;
      if (command[0] == "audio-restore-supported") {
        return reinterpret_cast<GSubprocess *>(new broker_reply_t {desktop.paired_unavailable ? 2 : 0, {}, {},
          desktop.paired_unavailable ? desktop.rejection_delay_ms : desktop.support_delay_ms});
      }
      if (command[0] == "audio-restore-preference") {
        ++desktop.paired_attempts;
        if (desktop.paired_unavailable) return reinterpret_cast<GSubprocess *>(new broker_reply_t {126, {}, {}, desktop.rejection_delay_ms});
        delay = desktop.paired_timeout ? 12000 : std::max(delay, desktop.restore_write_delay_ms);
        return reinterpret_cast<GSubprocess *>(new broker_reply_t {0, {}, {}, delay, std::move(command)});
      }
      if (command[0] == "audio-list-sinks" && command.size() == 2) {
        ++desktop.restore_inventory_reads;
        delay += desktop.restore_inventory_delay_ms;
        if (desktop.restore_inventory_failures) {
          --desktop.restore_inventory_failures;
          return reinterpret_cast<GSubprocess *>(new broker_reply_t {1, {}, {}, delay});
        }
      }
      if (command[0] == "audio-server-info") {
        ++desktop.server_reads;
        delay += desktop.server_delay_ms;
        if (desktop.fast_discovery_error) return reinterpret_cast<GSubprocess *>(new broker_reply_t {1, {}, {}, delay});
      }
      if (command[0] == "audio-get-default") {
        delay += desktop.default_refresh_delay_ms;
      }
      if (desktop.startup_delay_ms && command[0] != "audio-remove-null") {
        delay = desktop.startup_delay_ms;
        if (desktop.first_startup_query) std::exchange(desktop.first_startup_query, {})();
      }
      if (command[0] == "audio-default-preference" && command.size() == 1) {
        if (desktop.default_writes.empty()) {
          ++desktop.preference_reads;
          auto snapshot = broker_reply(command);
          snapshot.delay_ms = desktop.preference_delay_ms;
          return reinterpret_cast<GSubprocess *>(new broker_reply_t {std::move(snapshot)});
        }
        ++desktop.ownership_reads;
        delay += desktop.ownership_reads == 1 && desktop.first_ownership_delay_ms ?
          desktop.first_ownership_delay_ms : desktop.ownership_delay_ms;
        if (desktop.sample_before_reply) {
          auto snapshot = broker_reply(command);
          snapshot.delay_ms = delay;
          return reinterpret_cast<GSubprocess *>(new broker_reply_t {std::move(snapshot)});
        }
        // Sample the preference on delivery, like query_until. An already
        // completed reply is rechecked by the real adapter.
        return reinterpret_cast<GSubprocess *>(new broker_reply_t {0, {}, {}, delay, std::move(command)});
      }
      if (command[0] == "audio-remove-null") {
        ++desktop.unload_attempts;
        if (desktop.unload_delay_ms) delay = desktop.unload_delay_ms;
        if (desktop.stall_stereo_unload && command[1] == "101") {
          delay = 12000;
        }
        return reinterpret_cast<GSubprocess *>(new broker_reply_t {0, {}, {}, delay, std::move(command)});
      }
      if (command[0] == "audio-set-default" && desktop.default_writes.empty() && desktop.assignment_delay_ms) {
        delay = desktop.assignment_delay_ms;
      }
      if (command[0] == "audio-set-default" && desktop.delay_host_pactl && !desktop.default_writes.empty()) delay = 3000;
      if (command[0] == "audio-default-preference" && command.size() == 2) {
        ++desktop.preference_writes;
        if (desktop.restore_write_delay_ms) delay = desktop.restore_write_delay_ms;
        if (desktop.stall_final_write && desktop.preference_writes == 2) delay = 12000;
        if (desktop.delay_host_ack && desktop.preference_writes == 1) delay = 3000;
        if (delay && !desktop.delay_write_ack_only) {
          return reinterpret_cast<GSubprocess *>(new broker_reply_t {0, {}, {}, delay, std::move(command)});
        }
      }
      auto reply = broker_reply(command);
      reply.delay_ms = delay;
      return reinterpret_cast<GSubprocess *>(new broker_reply_t {std::move(reply)});
    }

    gboolean fixture_communicate(GSubprocess *process, const gchar *, GCancellable *,
                                 gchar **out, gchar **err, GError **) {
      auto &reply = *reinterpret_cast<broker_reply_t *>(process);
      fixture_std::chrono::steady_clock::current += std::chrono::milliseconds {reply.delay_ms};
      if (!reply.pending_write.empty()) reply = broker_reply(reply.pending_write);
      *out = g_strdup(reply.stdout_text.c_str());
      *err = g_strdup(reply.stderr_text.c_str());
      return true;
    }

    [[maybe_unused]] gboolean fixture_exited(GSubprocess *) { return true; }

    int fixture_status(GSubprocess *process) {
      return reinterpret_cast<broker_reply_t *>(process)->status;
    }

    gboolean fixture_success(GSubprocess *process) { return fixture_status(process) == 0; }

    void fixture_unref(GSubprocess *process) {
      delete reinterpret_cast<broker_reply_t *>(process);
    }
  }  // namespace

  namespace linux_private_display::helper_process {
    [[maybe_unused]] result_t fixture_communicate_until(GSubprocess *process, std::chrono::steady_clock::time_point deadline, bool) {
      using clock = fixture_std::chrono::steady_clock;
      auto &reply = *reinterpret_cast<broker_reply_t *>(process);
      if (!reply.pending_write.empty() && reply.pending_write[0] == "audio-restore-preference" &&
          desktop.paired_observe_ms) {
        const auto &cmd = reply.pending_write;
        const auto advance = [&](unsigned milliseconds) {
          clock::current = std::min(deadline, clock::now() + std::chrono::milliseconds {milliseconds});
          return clock::now() < deadline;
        };
        if (!advance(desktop.paired_observe_ms)) return {false, true, true, {}, "Worker observation timed out"};
        if (desktop.preference != cmd[1]) return {true, false, false, {}, {}};
        const auto budget = deadline - clock::now();
        if (cmd.size() == 4 || budget >= std::chrono::milliseconds {4400}) {
          ++desktop.preference_writes;
          desktop.configure(cmd[2]);
          desktop.rescan();
          if (desktop.change_after_host_restore) {
            desktop.configure("controller");
            desktop.rescan();
          }
          if (!advance(desktop.paired_echo_ms) || !advance(desktop.paired_sync_ms) || desktop.preference != cmd[2]) {
            return {false, false, true, {}, "Worker promotion could not be verified"};
          }
        }
        if (!advance(desktop.paired_restore_ms)) return {false, true, true, {}, "Worker restore timed out"};
        ++desktop.preference_writes;
        desktop.configure(cmd[3]);
        desktop.rescan();
        return {true, false, false, {}, {}};
      }
      if (reply.status == 2 && desktop.switch_during_probe) {
        desktop.switch_during_probe = false;
        desktop.configure("controller");
        desktop.rescan();
      }
      const auto finish = reply.started_at + std::chrono::milliseconds {reply.delay_ms};
      if (finish >= deadline) {
        clock::current = std::max(clock::now(), deadline);
        return {false, true, true, {}, "Worker reply timed out"};
      }
      clock::current = std::max(clock::now(), finish);
      if (reply.stdout_text.starts_with("[") && desktop.on_restore_inventory_reply) {
        std::exchange(desktop.on_restore_inventory_reply, {})();
      }
      if (!reply.pending_write.empty()) reply = broker_reply(reply.pending_write);
      return {reply.status == 0, false, reply.status == VIBEPOLLO_SESSION_COMPLETION_UNKNOWN,
              reply.stdout_text, reply.stderr_text};
    }
  }  // namespace linux_private_display::helper_process

  namespace {
    namespace audio_sink_status {
      [[maybe_unused]] constexpr auto query_budget = std::chrono::milliseconds {250};
      struct query_result_t {
        bool success;
        std::string stdout_text;
        std::string stderr_text {};
      };

      query_result_t query_until(const std::vector<std::string> &args, std::chrono::steady_clock::time_point deadline) {
        using clock = fixture_std::chrono::steady_clock;
        if (clock::now() >= deadline) return {false, {}};
        if (!desktop.default_writes.empty() &&
            (args[1] == "audio-get-default" || (args[1] == "audio-default-preference" && args.size() == 2))) {
          ++desktop.ownership_reads;
          if (desktop.only_first_ownership_reply && desktop.ownership_reads > 1) return {false, {}};
          const auto delay = desktop.preference_writes && desktop.verification_delay_ms ? desktop.verification_delay_ms :
            desktop.ownership_reads == 1 && desktop.first_ownership_delay_ms ?
            desktop.first_ownership_delay_ms : desktop.ownership_delay_ms;
          clock::current = std::min(deadline, clock::now() + std::chrono::milliseconds {delay});
          if (clock::now() < desktop.ownership_available_at) {
            clock::current = std::min(deadline, clock::now() + std::chrono::milliseconds {15});
            return {false, {}};
          }
        }
        if (desktop.slow_snapshot && desktop.default_writes.empty()) {
          clock::current += std::chrono::milliseconds {160};
        }
        if (desktop.default_writes.empty() && (args[1] == "audio-server-info" || args[1] == "audio-default-preference")) {
          auto &reads = args[1] == "audio-server-info" ? desktop.server_reads : desktop.preference_reads;
          ++reads;
          if (desktop.on_discovery) std::exchange(desktop.on_discovery, {})();
          clock::current = std::min(deadline, clock::now() + std::chrono::milliseconds {
            args[1] == "audio-server-info" ? desktop.server_delay_ms : desktop.preference_delay_ms
          });
          if (desktop.older_broker) return {false, {}, "vibepollo-session-broker: rejected request '" + args[1] + "' (argc=2, role=desktop)"};
          if (desktop.fast_discovery_error) return {false, {}};
          if (args[1] == desktop.startup_fault && reads == 1) {
            // Simulate a worker error or timeout even if the client
            // can still afford to retry before its own deadline.
            if (desktop.startup_timeout) clock::current += std::chrono::milliseconds {450};
            return {false, {}};
          }
        }
        if (args[1] == "audio-list-sinks") {
          if (desktop.default_writes.empty()) {
            // Count numeric resolution separately from inventory at cleanup.
            ++desktop.inventory_reads;
            if (desktop.first_numeric_query) std::exchange(desktop.first_numeric_query, {})();
            if (desktop.inventory_failures) {
              --desktop.inventory_failures;
              return {false, {}};
            }
            if (desktop.slow_inventory && desktop.inventory_reads == 1) {
              clock::current += std::chrono::milliseconds {450};
            }
            const auto delay = args.size() == 2 ? desktop.short_inventory_delay_ms : desktop.detailed_inventory_delay_ms;
            clock::current += std::chrono::milliseconds {delay};
          } else {
            ++desktop.restore_inventory_reads;
            if (desktop.restore_inventory_failures) {
              --desktop.restore_inventory_failures;
              return {false, {}};
            }
            if (desktop.slow_restore_inventory && desktop.restore_inventory_reads == 1) {
              clock::current += std::chrono::milliseconds {2400};
            }
            clock::current += std::chrono::milliseconds {desktop.restore_inventory_delay_ms};
          }
        }
        if (args[1] == "audio-sink-info") {
          clock::current += std::chrono::milliseconds {desktop.targeted_delay_ms};
        }
        clock::current += std::chrono::milliseconds {desktop.startup_delay_ms};
        clock::current = std::min(deadline, clock::now() + std::chrono::milliseconds {desktop.terminal_delay_ms});
        if (clock::now() >= deadline) {
          return {false, {}};
        }
        auto reply = broker_reply({args.begin() + 1, args.end()});
        return {reply.status == 0, std::move(reply.stdout_text)};
      }

      template<class Query, class Warn>
      void inspect_session_capture(Query &&, Warn &&) {
        if (desktop.startup_delay_ms) fixture_std::chrono::steady_clock::current += query_budget;
      }
    }

    [[maybe_unused]] void warn_silent_capture_sink(const std::string &, bool, bool) {}
    std::optional<std::string> session_channel_mapping(const std::uint8_t *, int) {
      return "0,1";
    }

    class session_mic_t final: public mic_t {
    public:
      explicit session_mic_t(GSubprocess *process) { fixture_unref(process); }
      capture_e sample(std::vector<float> &) override { return capture_e::error; }
    };

    bool fixture_readable(GSubprocess *process) {
      const auto &reply = *reinterpret_cast<broker_reply_t *>(process);
      return reply.started_at + std::chrono::milliseconds {reply.delay_ms} <= fixture_std::chrono::steady_clock::now();
    }

#undef G_IS_POLLABLE_INPUT_STREAM
#undef G_POLLABLE_INPUT_STREAM
#define G_IS_POLLABLE_INPUT_STREAM(pipe) true
#define G_POLLABLE_INPUT_STREAM(pipe) (pipe)
#define g_pollable_input_stream_is_readable fixture_readable
#define g_subprocess_get_stdout_pipe(process) (process)
#define std fixture_std
#define g_subprocess_newv fixture_spawn
#define g_subprocess_communicate_utf8 fixture_communicate
#define g_subprocess_get_if_exited fixture_exited
#define g_subprocess_get_exit_status fixture_status
#define g_subprocess_get_successful fixture_success
#define g_object_unref fixture_unref
#define communicate_until fixture_communicate_until
#include "session_audio_control.inc"
#undef communicate_until
#undef g_object_unref
#undef g_subprocess_get_successful
#undef g_subprocess_get_exit_status
#undef g_subprocess_get_if_exited
#undef g_subprocess_communicate_utf8
#undef g_subprocess_newv
#undef g_subprocess_get_stdout_pipe
#undef g_pollable_input_stream_is_readable
#undef G_IS_POLLABLE_INPUT_STREAM
#undef G_POLLABLE_INPUT_STREAM
#undef std
  }  // namespace
}  // namespace platf

void check(bool condition, const char *message) {
  if (!condition) {
    std::cerr << message << '\n';
    std::exit(1);
  }
}

namespace capture_fixture {
  using namespace audio;
  using namespace std::literals;
  namespace mail { constexpr int shutdown = 0; }
  namespace safe {
    struct mail_state_t {
      bool disconnected = false;
      template<class T> mail_state_t *event(int) { return this; }
      bool peek() const { return disconnected; }
      unsigned waits = 0;
      unsigned max_retries = 1;
      bool cancel_retry = false;
      bool view(std::chrono::seconds) {
        check(++waits <= max_retries && platf::desktop.default_writes.empty(), "retry must precede any write");
        platf::desktop.short_inventory_delay_ms = 0;
        platf::desktop.preference_metadata_unavailable = false;
        disconnected = cancel_retry;
        return disconnected;
      }
      void view() const { check(disconnected, "unexpected wait for disconnect"); }
    };
    using mail_t = std::shared_ptr<mail_state_t>;
  }
  struct config_t {
    enum { HIGH_QUALITY, CUSTOM_SURROUND_PARAMS, HOST_AUDIO, CONTINUOUS_AUDIO };
    std::bitset<4> flags;
    bool input_only = false;
    int channels = 2;
    int customStreamParams = 0;
    int packetDuration = 10;
  };
  const struct { const std::uint8_t *mapping; int channelCount, sampleRate; }
    stream_configs[] {{nullptr, 2, 48000}};
  int map_stream(int, bool) { return 0; }
  void apply_surround_params(auto &, int) {}
  namespace config { struct { std::string sink, virtual_sink; } audio; }
  namespace policy {
    struct sink_catalog_t { std::optional<std::string> host, stereo, surround51, surround71; };
    std::string select_stream_sink(const sink_catalog_t &sinks, const std::string &sink, const std::string &, int, bool host_audio) {
      return host_audio ? sink : *sinks.stereo;
    }
  }
  context_manager_t &context_manager() {
    static context_manager_t manager {{
      [] { return std::make_unique<platf::session_audio_control_t>(); },
      [] { return false; },
      [] { return std::string {}; },
      [](std::string_view) {}
    }};
    return manager;
  }
  void audio_owner_acquired() { context_manager().owner_acquired(); }
  void audio_owner_released() { context_manager().owner_released(); }
#include "capture_audio_startup.inc"

  void recover_capture(bool numeric, bool cancel) {
    auto &desktop = platf::desktop;
    auto mail = std::make_shared<safe::mail_state_t>();
    mail->cancel_retry = cancel;
    config_t cfg;
    cfg.flags[config_t::HOST_AUDIO] = true;
    config::audio.sink = numeric ? "42" : "headset";
    if (numeric) {
      desktop.short_inventory_delay_ms = 1500;
      desktop.numeric_details_unavailable = desktop.targeted_index_unavailable = true;
    } else {
      desktop.effective = "auto_null";
      desktop.preference_metadata_unavailable = true;
    }
    std::shared_ptr<void> hold;
    capture(mail, cfg, nullptr, true, &hold);
    check(mail->waits == 1 && desktop.default_writes.size() == (cancel ? 0u : 1u) &&
          desktop.captured_sink == (cancel ? "" : "headset"), "same client must recover or stop cleanly");
    hold.reset();
  }

  void capture_after_slow_discovery(std::string_view scenario) {
    auto &desktop = platf::desktop;
    auto mail = std::make_shared<safe::mail_state_t>();
    const bool cancel = scenario.ends_with("-cancel");
    const bool fast = scenario.ends_with("-fast");
    const bool native = scenario.ends_with("-native");
    const bool stalled = scenario.ends_with("-stalled");
    const bool slow_metadata = scenario.ends_with("-metadata-slow");
    desktop.pipewire = !native;
    desktop.effective = scenario.starts_with("capture-slow-discovery-real-") ? "controller" : "auto_null";
    desktop.hdmi_present = false;
    desktop.server_delay_ms = native ? 4600 : stalled || slow_metadata ? 12000 : fast ? 5000 : 6000;
    desktop.preference_delay_ms = slow_metadata ? 8000 : fast ? 4000 : 3500;
    if (cancel) mail->cancel_retry = true;
    std::shared_ptr<void> hold;
    capture(mail, {}, nullptr, true, &hold);
    check(mail->waits == (!fast && !native), "discovery must progress within the same connection");
    check(desktop.default_writes.size() == (cancel ? 0u : 1u) &&
          desktop.captured_sink == (cancel ? "" : platf::streaming_sink),
          "discovery must reach the stereo monitor unless disconnected");
    hold.reset();
    check(desktop.preference == platf::hdmi && desktop.unloaded == 3,
          "retain configured HDMI through fallback and remove owned modules");
  }

  void early_disconnect(bool numeric, bool during_resolution = false) {
    using clock = fixture_std::chrono::steady_clock;
    auto &desktop = platf::desktop;
    auto mail = std::make_shared<safe::mail_state_t>();
    if (during_resolution) {
      desktop.short_inventory_delay_ms = 1500;
      desktop.detailed_inventory_delay_ms = 2400;
      desktop.targeted_delay_ms = 1300;
      desktop.assignment_delay_ms = 5500;
      desktop.first_numeric_query = [&] { mail->disconnected = true; };
    } else {
      desktop.startup_delay_ms = numeric ? 1100 : 1190;
      desktop.first_startup_query = [&] { mail->disconnected = true; };
    }
    config_t cfg;
    cfg.flags[config_t::HOST_AUDIO] = numeric;
    config::audio.sink = "42";
    std::shared_ptr<void> hold;
    // Keep the shared context alive to verify another capture can still claim it.
    auto pending = during_resolution ? context_manager().acquire() : audio_ctx_ref_t {};
    const auto started = clock::now();
    auto video = std::thread([] {});
    auto audio = std::thread([&] { capture(mail, cfg, nullptr, true, &hold); });
    join_rtsp_capture(hold, video, audio, [] {}, [&]() -> std::shared_ptr<void> {
      return std::shared_ptr<void>(nullptr, [&](void *) {
        check(clock::now() - started < 10s, "a disconnect during slow startup exceeded the join deadline");
        check(desktop.unload_attempts == 0, "module cleanup must follow the watchdog");
      });
    }, [](join_stage_e) {});
    check(desktop.default_writes.empty() && desktop.captured_sink.empty(),
          "a disconnected capture must skip routing and capture");
    if (during_resolution) {
      check(mail->disconnected && desktop.inventory_reads > 0, "disconnect must arrive during index resolution");
      desktop.short_inventory_delay_ms = desktop.assignment_delay_ms = 0;
      check(context_manager().assign(*pending.get(), "42", false) == 0 &&
            desktop.default_writes == std::vector<std::string> {"headset"},
            "the next owner must be able to assign the resolved name");
      pending.release();
      check(desktop.effective == platf::hdmi, "releasing the next owner must restore HDMI");
    }
    check(desktop.unloaded == 3, "terminal release must remove all owned modules");
  }
}

namespace close_app_fixture {
  struct response_t {
    bool ok = false;
    bool sent = false;
    nlohmann::json body;
  };
  using resp_https_t = std::shared_ptr<response_t>;
  using req_https_t = std::shared_ptr<int>;
  using handler_t = std::function<void(resp_https_t, req_https_t)>;

  bool authenticate(resp_https_t, req_https_t) { return true; }
  bool validateContentType(resp_https_t, req_https_t, const char *) { return true; }
  int get_client_id(req_https_t) { return 1; }
  bool validate_csrf_token(resp_https_t, req_https_t, int) { return true; }
  void print_req(req_https_t) {}
  const char *normalize_route_pattern(const char *pattern) { return pattern; }
  void record_token_route(const char *, const char *) {}
  void bad_request(resp_https_t, req_https_t, const char *) { check(false, "unexpected request error"); }
  void send_response(resp_https_t response, const nlohmann::json &body) {
    response->ok = body.at("status").get<bool>();
    response->sent = true;
    response->body = body;
  }

  namespace nvhttp {
    std::mutex &stream_lifecycle_mutex() {
      static std::mutex mutex;
      return mutex;
    }
  }

  namespace proc {
#include "app_metadata_type.inc"
#include "app_metadata_snapshot.inc"
    struct proc_t {
      std::function<void()> cleanup;
      std::function<void()> after_app_id_read;
      int app_id = 0;
      int terminated = 0;
      std::atomic_uint64_t _app_instance {0};
      std::atomic_int _app_id {0};
      std::string _app_name;
      struct { std::string uuid; } _app;
#ifdef FIXTURE_APP_METADATA
#include "app_metadata_member.inc"
      std::shared_ptr<const app_metadata_t> current_app_metadata() const;
#endif
      int current_app_id() {
        const int id = _app_id.load();
        if (after_app_id_read) after_app_id_read();
        return id;
      }
      std::string get_last_run_app_name();
      std::string get_running_app_uuid();

      void launch(int id) {
        std::lock_guard lock {nvhttp::stream_lifecycle_mutex()};
        app_id = id;
        _app_id = id;
        _app_name = "Game";
        _app.uuid = "game-uuid";
#ifdef FIXTURE_APP_INSTANCE
        publish_app_instance();
#endif
      }

      void terminate(bool = false, bool = true, bool = false, bool lock_held = false) {
        std::unique_lock lock {nvhttp::stream_lifecycle_mutex(), std::defer_lock};
        if (!lock_held) lock.lock();
        terminated = std::exchange(app_id, 0);
#ifdef FIXTURE_APP_SNAPSHOT
        _app_metadata.begin_teardown();
#else
        _app_instance.store(0);
#endif
        if (cleanup) cleanup();
#include "clear_app_metadata.inc"
      }

      void publish_app_instance();
      std::uint64_t current_app_instance() const;
      bool terminate_if_current(std::uint64_t instance);
    } proc;

#include "close_app_instance.inc"
#include "app_metadata_getters.inc"
  }

  namespace thread_pool_util {
    struct ThreadPool {
      static inline std::vector<ThreadPool *> workers;
      std::vector<std::function<void()>> tasks;
      void start(int) { workers.push_back(this); }
      void push(std::function<void()> task) { tasks.push_back(std::move(task)); }
    };
  }

#include "close_app.inc"

  namespace rtsp_stream { int session_count_no_cleanup() { return 0; } }
  namespace webrtc_stream { int active_session_count() { return 0; } }
  namespace video { bool last_encoder_probe_failed() { return false; } }
#include "app_polling.inc"

  void close_while_polling() {
    auto &app = proc::proc;
    app.launch(42);
    std::promise<void> cleaning, finish, cleaned;
    auto proceed = finish.get_future();
    auto completion = cleaned.get_future();
    app.cleanup = [&] {
      cleaning.set_value();
      proceed.wait();
    };
    thread_pool_util::ThreadPool pool;
    auto close = std::make_shared<response_t>();
    auto request = std::make_shared<int>();
    closeApp(close, request, pool);
    auto worker = std::thread([&] {
      pool.tasks.front()();
      cleaned.set_value();
    });
    cleaning.get_future().wait();
    nlohmann::json apps;
    add_current_app(apps);
    check(apps.at("current_app") == "game-uuid", "apps polling must complete during cleanup");
    // Interleave termination with the old handler's separate ID and name reads.
    app.after_app_id_read = [&] {
      finish.set_value();
      completion.wait();
    };
    auto status = std::make_shared<response_t>();
    getSessionStatus(status, request);
    check(status->body.at("appRunning") == true && status->body.at("appName") == "Game",
          "session status must report one consistent app snapshot during cleanup");
    app.after_app_id_read = {};
    finish.set_value();
    while (completion.wait_for(std::chrono::seconds::zero()) != std::future_status::ready) {
      getSessionStatus(status, request);
      add_current_app(apps);
      const bool running = status->body.at("appRunning").get<bool>();
      check(status->body.at("appName") == (running ? "Game" : "") &&
            (apps.at("current_app") == "game-uuid" || apps.at("current_app") == ""),
            "polling during final release must see complete metadata");
    }
    worker.join();
    getSessionStatus(status, request);
    add_current_app(apps);
    check(close->ok && status->body.at("appRunning") == false && status->body.at("appName") == "" &&
          apps.at("current_app") == "", "polling must observe the app release after close completes");
  }

  void close_while_serving_requests(const std::function<void()> &restore_audio, unsigned expected_writes,
                                    int replacement = 0, bool nightly_busy = false) {
    struct {
      std::map<std::string, std::map<std::string, handler_t>> resource;
    } server;
    auto getNightlyUpdateMetadata = [](resp_https_t, req_https_t) {
      check(false, "the download must still be blocked when close responds");
    };
    auto &workers = thread_pool_util::ThreadPool::workers;
    workers.clear();
#include "close_app_routes.inc"
    register_api_route("^/lightweight$", "GET", [](resp_https_t response, req_https_t) { response->ok = true; });

    struct metadata_t { std::shared_ptr<void> audio_context_guard; };
    unsigned display_teardowns = 0;
    proc::proc.launch(42);
    proc::proc.cleanup = [&] {
      audio::begin_app_audio_termination(std::shared_ptr<metadata_t> {}, restore_audio);
      check(platf::desktop.preference_writes == expected_writes,
            "audio restoration decisions must finish before display teardown");
      ++display_teardowns;
    };
    const auto close = std::make_shared<response_t>();
    const auto lightweight = std::make_shared<response_t>();
    const auto request = std::make_shared<int>();
    thread_pool_util::ThreadPool *busy_worker = nullptr;
    if (nightly_busy) {
      server.resource.at("^/api/updates/nightly-metadata$").at("GET")(std::make_shared<response_t>(), request);
      for (auto *worker : workers) {
        if (!worker->tasks.empty()) busy_worker = worker;
      }
      check(busy_worker, "the download must be submitted to a worker");
    }
    server.resource.at("^/api/apps/close$").at("POST")(close, request);
    server.resource.at("^/lightweight$").at("GET")(lightweight, request);
    check(lightweight->ok && !close->sent && display_teardowns == 0,
          "an unrelated request must complete while the app close is pending on the worker");
    if (replacement) proc::proc.launch(replacement);
    for (auto *worker : workers) {
      if (worker != busy_worker) {
        for (auto &task : worker->tasks) task();
      }
    }
    if (replacement) {
      check(close->sent && !close->ok && display_teardowns == 0 && proc::proc.app_id == replacement,
            "a queued close must reject a replacement instance even if it reused the app ID");
    } else {
      check(close->ok && display_teardowns == 1 && proc::proc.terminated == 42,
            "the queued close must finish cleanup once before responding");
    }
    proc::proc.cleanup = {};
  }
}  // namespace close_app_fixture

void settle_assignment(std::string_view scenario) {
  using namespace std::chrono_literals;
  using namespace platf;
  const bool applied = scenario.ends_with("-applied");
  const bool unreadable = scenario.ends_with("-unreadable");
  const bool different = scenario.ends_with("-different");
  desktop.assignment_status = VIBEPOLLO_SESSION_COMPLETION_UNKNOWN;
  desktop.apply_assignment = applied || unreadable;
  desktop.apply_after_first_read = applied;
  desktop.stale_replies = 1;
  desktop.ownership_failures = unreadable ? 2 : 0;
  desktop.ownership_delay_ms = scenario.ends_with("-140") ? 140 : 130;
  if (different) desktop.immediate_selection = "controller";
  bool active = true;
  audio::context_manager_t manager {{
    [] { return std::make_unique<session_audio_control_t>(); },
    [&] { return active; }, [] { return std::string {}; }, [](std::string_view) {}
  }};
  manager.app_started();
  auto owner = manager.acquire();
  check(manager.assign(*owner.get(), "headset", false) == (applied ? 0 : -1),
        "confirm a late assignment only when observed within settlement");
  if (!applied && !unreadable && !different) {
    fixture_std::chrono::steady_clock::current += 15s;
    desktop.configure("headset");
    desktop.rescan();
  }
  owner.release();
  active = false;
  manager.app_termination_requested();
  const auto expected = applied || unreadable ? hdmi : different ? "controller" : "headset";
  check(desktop.preference == expected && desktop.effective == expected &&
        desktop.default_writes == std::vector<std::string> {"headset"} &&
        desktop.preference_writes == (applied || unreadable ? 1u : 0u) && desktop.unloaded == 3,
        "reconcile an observed assignment without claiming a later manual selection");
}

void restore_after_shutdown_drain(std::string_view scenario) {
  using namespace std::chrono_literals;
  using namespace platf;
  using clock = fixture_std::chrono::steady_clock;
  const bool usb = scenario.starts_with("shutdown-usb-");
  const bool newer = scenario.ends_with("-newer");
  const bool slow_inventory = scenario == "shutdown-hdmi-timeout";
  const bool uniform = scenario.ends_with("-uniform");
  desktop.hdmi_present = usb;
  desktop.effective = usb ? hdmi : "other-speaker";
  desktop.preference = usb ? preferred : hdmi;
  desktop.history = {desktop.preference, desktop.effective};
  bool active = true;
  audio::context_manager_t manager {{
    [] { return std::make_unique<session_audio_control_t>(); },
    [&] { return active; }, [] { return std::string {}; }, [](std::string_view) {}
  }};
  manager.app_started();
  auto owner = manager.acquire();
  check(manager.assign(*owner.get(), "headset", false) == 0, "assign the persistent stream sink");
  owner.release();
  check(desktop.effective == "headset" && desktop.unload_attempts == 0, "retain the route while paused");
  desktop.hdmi_present = true;
  desktop.ownership_delay_ms = usb ? uniform ? 1900 : 1600 : uniform ? 2150 : 2100;
  desktop.restore_write_delay_ms = desktop.unload_delay_ms = usb ? desktop.ownership_delay_ms : 2150;
  desktop.restore_inventory_delay_ms = slow_inventory ? 2400 : uniform ? desktop.ownership_delay_ms : usb ? 1700 : 2190;
  const bool direct = scenario == "shutdown-usb-asymmetric";
  // Same asymmetric timing with and without the paired worker.
  desktop.paired_unavailable = direct;
  if (scenario == "shutdown-usb-asymmetric-paired" || direct || scenario == "shutdown-usb-near" || scenario == "shutdown-hdmi-guard") {
    desktop.restore_inventory_delay_ms = scenario.starts_with("shutdown-usb-asymmetric") ? 2100 : usb ? 1800 : 1700;
    desktop.first_ownership_delay_ms = usb ? 0 : 150;
    desktop.ownership_delay_ms = scenario.starts_with("shutdown-usb-asymmetric") ? 1450 : usb ? 1650 : 1900;
    desktop.restore_write_delay_ms = usb && !scenario.starts_with("shutdown-usb-asymmetric") ? 1650 : 2150;
  }
  const bool vanished = scenario.starts_with("shutdown-hdmi-gone");
  if (vanished) {
    desktop.vanished_speaker = true;
    desktop.host_write_sink = "other-speaker";
    desktop.host_write_status = 126;
    desktop.apply_host_write = false;
    desktop.redirect_on_rejection = newer;
    desktop.ownership_delay_ms = desktop.restore_inventory_delay_ms = desktop.restore_write_delay_ms = 400;
  }
  if (scenario.ends_with("-verify-late")) {
    desktop.restore_inventory_delay_ms = 1700;
    desktop.first_ownership_delay_ms = 150;
    desktop.ownership_delay_ms = 1100;
    desktop.verification_delay_ms = 1900;
    desktop.restore_write_delay_ms = 2150;
  }
  desktop.paired_timeout = scenario == "shutdown-usb-paired-timeout";
  desktop.change_after_host_restore = scenario == "shutdown-usb-paired-switch";
  if (scenario == "shutdown-usb-delivery-newer") {
    desktop.restore_inventory_delay_ms = 1640;
    desktop.sample_before_reply = true;
  }
  if (scenario == "shutdown-usb-2000") {
    desktop.restore_inventory_delay_ms = desktop.ownership_delay_ms = desktop.restore_write_delay_ms = 2000;
  }
  if (scenario == "shutdown-usb-jitter1810") {
    desktop.restore_inventory_delay_ms = 1810;
    desktop.ownership_delay_ms = desktop.restore_write_delay_ms = 1650;
  }
  if (scenario == "shutdown-usb-fast-newer") {
    desktop.ownership_delay_ms = 100;
    desktop.restore_inventory_delay_ms = 140;
  }
  if (scenario == "shutdown-usb-near-newer") desktop.restore_inventory_delay_ms = 1640;
  if (scenario == "shutdown-usb-slowwrite") {
    desktop.restore_inventory_delay_ms = 1700;
    desktop.ownership_delay_ms = 1600;
    desktop.restore_write_delay_ms = 2150;
  }
  if (scenario.starts_with("shutdown-usb-staged")) {
    const bool slow = scenario.ends_with("-slow");
    const bool short_window = scenario.ends_with("-short");
    desktop.restore_inventory_delay_ms = slow ? 2100 : 1800;
    desktop.ownership_delay_ms = desktop.paired_observe_ms = slow ? 1450 : short_window ? 2400 : 1650;
    desktop.paired_echo_ms = desktop.paired_restore_ms = slow || short_window ? 2150 : 1650;
    desktop.paired_sync_ms = slow || short_window ? 100 : 0;
    desktop.change_after_host_restore = scenario.ends_with("-switch");
  }
  const bool no_worker = scenario.starts_with("shutdown-usb-no-worker");
  const bool four_second_drain = scenario.starts_with("shutdown-usb-query-only");
  if (no_worker || four_second_drain) {
    desktop.paired_unavailable = true;
    if (scenario.find("-delayed") != std::string_view::npos) desktop.rejection_delay_ms = 1650;
    const unsigned delay = no_worker ? 2150 : desktop.rejection_delay_ms ? 1640 : scenario.ends_with("-fast") ? 100 : 1650;
    desktop.restore_inventory_delay_ms = desktop.ownership_delay_ms = desktop.restore_write_delay_ms = delay;
  }
  if (scenario.starts_with("shutdown-usb-query-only-slow-capability")) {
    desktop.rejection_delay_ms = scenario.find("boundary") != std::string_view::npos ? 2799 :
                                 scenario.find("expired") != std::string_view::npos ? 3200 :
                                 scenario.find("near") != std::string_view::npos ? 2700 : 2500;
    desktop.restore_inventory_delay_ms = desktop.ownership_delay_ms = desktop.restore_write_delay_ms = 1650;
  }
  if (scenario == "shutdown-usb-no-worker-latency") desktop.rejection_delay_ms = 2150;
  if (scenario == "shutdown-usb-query-only-delayed-jitter") {
    desktop.restore_inventory_delay_ms = 1710;
    desktop.ownership_delay_ms = 1570;
    desktop.restore_write_delay_ms = 1650;
  }
  const bool paired_available = scenario.starts_with("shutdown-usb-paired-available");
  if (scenario.ends_with("-slow-support")) desktop.support_delay_ms = 2000;
  if (paired_available) {
    desktop.restore_inventory_delay_ms = 1640;
    desktop.ownership_delay_ms = desktop.paired_observe_ms = 2100;
    desktop.paired_echo_ms = desktop.paired_restore_ms = 1650;
    desktop.paired_sync_ms = 100;
  }
  if (scenario == "shutdown-usb-query-only-buffered-newer") {
    desktop.sample_before_reply = desktop.switch_during_probe = true;
    desktop.rejection_delay_ms = 2700;
    desktop.ownership_delay_ms = 100;
  }
  if (newer && !vanished && !desktop.switch_during_probe) {
    desktop.on_restore_inventory_reply = [] {
      desktop.configure("controller");
      desktop.rescan();
    };
  }
  const auto started = clock::now();
  shutdown_phase::watchdog_deadline.store(started + 15s);
  clock::current += (four_second_drain || paired_available) ? 4s : 6s;
  active = false;
  manager.app_termination_requested();
  if (desktop.paired_unavailable) check(!desktop.paired_attempts, "query-only builds skip the unsupported operation");
  if (paired_available) check(desktop.paired_attempts == 1, "use the supported paired worker across timing boundaries");
  if (no_worker || scenario.ends_with("-short")) {
    check(desktop.preference == (newer ? "controller" : preferred) &&
          desktop.preference_writes == (newer ? 0u : 1u) &&
          desktop.unloaded == 3 && clock::now() < started + 15s,
          "use the available time for the guarded USB restore without promoting HDMI");
    return;
  }
  if (desktop.paired_timeout || desktop.change_after_host_restore) {
    check(desktop.paired_attempts == 1 && desktop.default_writes.size() == 1 &&
          desktop.preference_writes == (desktop.paired_timeout ? 0u : 1u) &&
          desktop.preference == (desktop.paired_timeout ? "headset" : "controller") &&
          desktop.unloaded == 3 && clock::now() < started + 15s,
          "do not replay an uncertain paired write or override an intervening selection");
    return;
  }
  check(desktop.preference == (newer ? "controller" : usb ? preferred : hdmi) &&
        (direct || desktop.effective == (newer ? "controller" : hdmi)) &&
        desktop.preference_writes == (vanished ? newer ? 1u : 2u : newer ? 0u : usb && !direct ? 2u : 1u),
        "restore the verified host and preference without replacing a newer selection");
  check(desktop.unload_attempts == 3 && desktop.unloaded == 3 && clock::now() < started + 15s,
        "complete owned module cleanup within the supervised deadline");
  if (usb && !newer) {
    desktop.preferred_present = true;
    desktop.rescan();
    check(desktop.effective == preferred, "the absent preference must take over on return");
  }
}

void reconnect_retained_audio(std::string_view scenario) {
  using namespace platf;
  using namespace std::chrono_literals;
  using clock = fixture_std::chrono::steady_clock;
  bool active = true;
  audio::context_manager_t manager {{
    [] { return std::make_unique<session_audio_control_t>(); },
    [&] { return active; }, [] { return std::string {}; }, [](std::string_view) {}
  }};
  manager.app_started();
  {
    auto owner = manager.acquire();
    desktop.fast_discovery_error = true;
    check(manager.assign(*owner.get(), streaming_sink, false) == audio_control_t::retry_sink_discovery,
          "cancel read-only discovery before assigning the stream route");
  }
  check(desktop.unload_attempts == 0, "pause retains owned modules");
  desktop.fast_discovery_error = false;
  if (scenario.starts_with("retained-refresh-failed")) {
    const bool reused = scenario.ends_with("-reused");
    desktop.fail_default_refresh = desktop.stall_stereo_unload = true;
    if (reused) desktop.stereo_module = 105;
    std::shared_ptr<void> hold;
    const auto started = clock::now();
    std::thread video([] {});
    std::thread capture([&] {
      auto owner = manager.acquire(&hold);
      check(owner && !owner->control, "failed refresh must not offer a control to capture");
    });
    audio::join_rtsp_capture(hold, video, capture, [] {}, [&]() -> std::shared_ptr<void> {
      return std::shared_ptr<void>(nullptr, [&](void *) {
        check(clock::now() - started < 10s && desktop.unload_attempts == 0,
              "failed refresh must not unload modules during the join");
      });
    }, [](audio::join_stage_e) {});
    check(desktop.unload_attempts == (reused ? 2u : 3u) && clock::now() - started <= 10750ms &&
          (!reused || desktop.removed_modules == std::vector<std::string> {"102", "103"}),
          "owned module teardown runs once under its own deadline");
    return;
  }
  if (scenario.ends_with("-stall")) {
    desktop.default_refresh_delay_ms = 12000;
    const auto started = clock::now();
    auto owner = manager.acquire();
    check(!owner->control && clock::now() - started < 10s && desktop.unload_attempts == 0,
          "a stalled refresh with preexisting sinks must yield before the join deadline");
    return;
  }
  const bool disappeared = scenario == "retained-refresh-missing";
  const bool replaced = scenario == "retained-refresh-replaced" || scenario.ends_with("-malformed-reused");
  if (scenario.ends_with("-inventory")) desktop.restore_inventory_failures = 1;
  if (scenario.ends_with("-transients")) desktop.restore_inventory_failures = 2;
  if (scenario.ends_with("-long")) desktop.restore_inventory_delay_ms = 3000;
  if (scenario.ends_with("-malformed-reused")) desktop.malformed_inventory_replies = 1;
  if (scenario.ends_with("-slow")) desktop.restore_inventory_delay_ms = 2300;
  if (scenario.ends_with("-default")) desktop.default_refresh_failures = 1;
  if (scenario.ends_with("-default-slow")) desktop.default_refresh_delay_ms = 4000;
  if (disappeared) desktop.streaming_sink_present = false;
  if (replaced) desktop.stereo_module = 105;
  desktop.effective = desktop.preference = "controller";
  {
    auto owner = manager.acquire();
    check(owner->sink.host == "controller" && owner->sink.null &&
          manager.assign(*owner.get(), owner->sink.null->stereo, false) == 0,
          "reconnect refreshes the pause selection and assigns a live monitor");
    const auto mic = owner->control->microphone(speaker::map_stereo, 2, 48000, 480, false, false);
    check(mic && desktop.captured_sink == streaming_sink, "capture from the live stereo monitor");
  }
  active = false;
  manager.app_termination_requested();
  if (desktop.preexisting_null_sinks) {
    check(!desktop.unload_attempts && !desktop.stereo_creates && desktop.preference == "controller",
          "preexisting devices remain with the desktop");
    return;
  }
  check(desktop.unload_attempts == (replaced ? 2u : 3u) && desktop.stereo_creates == (disappeared ? 2u : 1u) &&
        (std::ranges::find(desktop.removed_modules, "101") != desktop.removed_modules.end()) == (!disappeared && !replaced) &&
        (std::ranges::find(desktop.removed_modules, "104") != desktop.removed_modules.end()) == disappeared &&
        std::ranges::find(desktop.removed_modules, "105") == desktop.removed_modules.end() &&
        desktop.preference == "controller", "only unload the stereo module still owned by this control");
}

void restore_late(bool newer, bool owned, bool stalled, std::string_view scenario) {
  using namespace platf;
  using namespace std::chrono_literals;
  using clock = fixture_std::chrono::steady_clock;
  desktop.preexisting_null_sinks = !owned;
  auto control = std::make_unique<session_audio_control_t>();
  const auto sink = control->sink_info();
  check(sink && sink->null && control->set_sink(streaming_sink) == 0, "assign the virtual sink");
  const auto started = clock::now();
  shutdown_phase::watchdog_deadline.store(started + 15s);
  clock::current += 12500ms;
  desktop.ownership_delay_ms = desktop.restore_write_delay_ms = 100;
  desktop.unload_delay_ms = 100;
  const bool delayed = scenario.starts_with("late-owned-delayed");
  if (delayed) {
    desktop.ownership_delay_ms = scenario.find("-read") != std::string_view::npos ? 1500 : 800;
    desktop.restore_write_delay_ms = 1600 - desktop.ownership_delay_ms;
  }
  if (stalled) desktop.ownership_failures = 1000;
  const bool last_reply = scenario.starts_with("late-owned-last-reply");
  if (last_reply) desktop.first_ownership_delay_ms = 1710;
  const bool late_removal = scenario.starts_with("late-owned-last-reply-removal");
  if (late_removal) {
    desktop.first_ownership_delay_ms = 1750;
    desktop.unload_delay_ms = 200;
  }
  if (scenario == "late-owned-first-stalled") desktop.first_ownership_delay_ms = 2100;
  if (newer) desktop.configure("controller");
  check(control->restore_sink(sink->host) == (stalled ? -1 : 0) && desktop.ownership_reads > 0 &&
        desktop.preference == (stalled ? streaming_sink : newer ? "controller" : hdmi) &&
        desktop.preference_writes == (newer || stalled ? 0u : 1u),
        "use the remaining shutdown time for a fresh ownership check and the guarded restore");
  control.reset();
  check(desktop.unload_attempts == (owned ? 3u : 0u) && desktop.unloaded == desktop.unload_attempts &&
        clock::now() <= started + (late_removal ? 14700ms : stalled || last_reply ? 14500ms : delayed ? 14200ms : owned ? 12800ms : 12700ms),
        "complete any owned removal under the same shutdown deadline");
}

void restore_native_stereo(bool newer, bool mixed, bool slow_metadata, bool delayed) {
  using namespace platf;
  desktop.pipewire = false;
  desktop.separate_metadata = mixed;
  desktop.preference.clear();
  auto control = std::make_unique<session_audio_control_t>();
  const auto sink = control->sink_info();
  check(sink && sink->null, "load the native stereo monitor");
  if (mixed) {
    desktop.server_delay_ms = 9500;
    check(control->set_sink(sink->null->stereo) == audio_control_t::retry_sink_discovery,
          "initial native discovery fails without writing");
    desktop.server_delay_ms = delayed ? 2300 : slow_metadata ? 1300 : 500;
    desktop.preference_delay_ms = slow_metadata ? 8000 : 0;
  }
  check(control->set_sink(sink->null->stereo) == 0, "assign the recovered native route");
  const auto mic = control->microphone(speaker::map_stereo, 2, 48000, 480, false, false);
  check(mic && desktop.captured_sink == streaming_sink, "capture the native stereo monitor");
  if (newer) desktop.effective = "headset";
  check(control->restore_sink(sink->host) == 0 && desktop.effective == (newer ? "headset" : hdmi) &&
        desktop.default_writes.size() == (newer ? 1u : 2u) && desktop.preference_writes == 0,
        "restore through native PulseAudio and preserve newer native routes");
}

int main(int argc, char **argv) {
  if (argc != 2) return 2;
  const std::string_view scenario {argv[1]};
  using namespace platf;

  if (scenario.starts_with("retained-refresh-")) {
    desktop.preexisting_null_sinks = scenario.starts_with("retained-refresh-preexisting");
    reconnect_retained_audio(scenario);
    return 0;
  }
  if (scenario.starts_with("late-no-modules") || scenario.starts_with("late-owned")) {
    restore_late(scenario.ends_with("-newer"), scenario.starts_with("late-owned"), scenario.ends_with("-stalled"), scenario);
    return 0;
  }
  if (scenario.starts_with("native-stereo-")) {
    restore_native_stereo(scenario.ends_with("-newer"), scenario != "native-stereo-prompt",
                          scenario.starts_with("native-stereo-slow-metadata"), scenario.find("-delayed") != std::string_view::npos);
    return 0;
  }
  if (scenario.starts_with("settle-assignment-")) {
    settle_assignment(scenario);
    return 0;
  }
  if (scenario.starts_with("shutdown-hdmi-") || scenario.starts_with("shutdown-usb-")) {
    restore_after_shutdown_drain(scenario);
    return 0;
  }
  if (scenario.starts_with("routing-")) {
    using namespace std::chrono_literals;
    using clock = fixture_std::chrono::steady_clock;
    bool active = true;
    audio::context_manager_t manager {{
      [] { return std::make_unique<session_audio_control_t>(); },
      [&] { return active; }, [] { return std::string {}; }, [](std::string_view) {}
    }};
    manager.app_started();
    const bool placeholder = scenario.starts_with("routing-snapshot");
    const bool pulse = scenario.starts_with("routing-pulse");
    const bool numeric = scenario.starts_with("routing-index");
    desktop.pipewire = !pulse;
    if (placeholder) {
      desktop.effective = "auto_null";
      desktop.hdmi_present = false;
      desktop.server_delay_ms = scenario == "routing-snapshot-slow" ? 700 : 400;
      desktop.preference_delay_ms = 700;
      if (scenario == "routing-snapshot-server-late") desktop.server_delay_ms = 1300;
      if (scenario == "routing-snapshot-preference-late") desktop.preference_delay_ms = 1400;
      if (scenario == "routing-snapshot-no-metadata") desktop.preference_metadata_unavailable = true;
    }
    if (numeric) {
      desktop.short_inventory_delay_ms = 1400;
      desktop.detailed_inventory_delay_ms = 2400;
      desktop.recover_inventory = scenario == "routing-index-outage";
      desktop.targeted_delay_ms = desktop.recover_inventory ? 0 : 1600;
    }
    if (scenario == "routing-index-stale-details") {
      desktop.detailed_inventory_delay_ms = desktop.targeted_delay_ms = 0;
      desktop.stale_inventory = true;
    }
    if (scenario == "routing-index-stale") {
      desktop.short_inventory_delay_ms = desktop.targeted_delay_ms = 0;
      desktop.stale_inventory = true;
    }
    if (scenario == "routing-slow-controller") {
      desktop.effective = "controller";
      desktop.server_delay_ms = desktop.preference_delay_ms = 1600;
    }
    if (scenario == "routing-controller-hidden") {
      desktop.effective = "controller";
      desktop.server_delay_ms = 1500;
    }
    const auto target = numeric ? "42" : "headset";
    if (scenario == "routing-active-returns") desktop.effective = "auto_null";
    if (scenario == "routing-fast-error" || scenario == "routing-metadata-returns") desktop.effective = "controller";
    if (scenario == "routing-pulse-mixed") desktop.separate_metadata = true;
    if (scenario == "routing-pulse-delayed") desktop.server_delay_ms = 1300;
    if (scenario == "routing-pulse-relay") desktop.server_delay_ms = 2250;
    if (scenario == "routing-pulse-long") desktop.server_delay_ms = 4600;
    if (scenario == "routing-snapshot-combined") {
      desktop.server_delay_ms = 5000;
      desktop.preference_delay_ms = 4000;
    }
    if (scenario == "routing-index-stale-unavailable") {
      desktop.stale_short = desktop.targeted_index_unavailable = desktop.numeric_details_unavailable = true;
      desktop.short_inventory_delay_ms = desktop.detailed_inventory_delay_ms = desktop.targeted_delay_ms = 0;
    }
    if (scenario == "routing-snapshot-relay") desktop.preference_delay_ms = 2250;
    if (scenario == "routing-index-stale-short") {
      desktop.stale_short = desktop.targeted_index_unavailable = true;
      desktop.short_inventory_delay_ms = desktop.detailed_inventory_delay_ms = desktop.targeted_delay_ms = 0;
    }
    auto owner = manager.acquire();
    if (scenario == "routing-index-stale-unavailable") {
      check(manager.assign(*owner.get(), target, false) == audio_control_t::retry_sink_discovery &&
            desktop.default_writes.empty(), "transiently missing index requires another read-only attempt");
      desktop.stale_short = false;
    }
    if (scenario == "routing-index-combined" || scenario == "routing-index-replaced") {
      const bool replaced = scenario == "routing-index-replaced";
      desktop.short_inventory_delay_ms = replaced ? 0 : 1400;
      desktop.detailed_inventory_delay_ms = 2400;
      desktop.targeted_delay_ms = 2100;
      desktop.server_delay_ms = 1300;
      desktop.preference_delay_ms = 1900;
      desktop.preference_metadata_unavailable = replaced;
      int waits = 0;
      const auto rc = manager.assign(*owner.get(), target, false, {}, false, [&] {
        check(++waits == 1, "discovery retry must progress beyond a resolved index");
        desktop.preference_metadata_unavailable = false;
        desktop.stale_inventory = true;
        desktop.targeted_index_unavailable = true;
        desktop.short_inventory_delay_ms = 0;
        return false;
      });
      check(rc == 0 && desktop.effective == "headset" && desktop.default_writes.size() == 1 &&
            desktop.inventory_reads == (replaced ? 1 : 3), "pin the resolved name across metadata retries");
    }
    if (scenario == "routing-pulse-reconnect") {
      desktop.fast_discovery_error = true;
      check(manager.assign(*owner.get(), target, false) == audio_control_t::retry_sink_discovery &&
            desktop.default_writes.empty(), "failed discovery must not claim the old host");
      owner.release();
      desktop.effective = "controller";
      desktop.fast_discovery_error = false;
      owner = manager.acquire();
      check(manager.assign(*owner.get(), target, false) == 0 && desktop.effective == target, "assign after reconnect");
      owner.release();
      active = false;
      manager.app_termination_requested();
      check(desktop.effective == "controller" && desktop.unloaded == 3, "restore the host selected while paused");
      return 0;
    }
    if (scenario == "routing-pulse-recovered" || scenario == "routing-pulse-numeric") {
      const bool indexed = scenario == "routing-pulse-numeric";
      desktop.fast_discovery_error = !indexed;
      if (indexed) {
        desktop.short_inventory_delay_ms = 1400;
        desktop.detailed_inventory_delay_ms = 2400;
        desktop.targeted_delay_ms = 2100;
        desktop.server_delay_ms = 4000;
      }
      int retries = 0;
      auto result = manager.assign(*owner.get(), indexed ? "42" : "headset", false, {}, true, [&] {
        desktop.fast_discovery_error = false;
        return ++retries > 1;
      });
      check(result == 0 && desktop.effective == "headset" && desktop.default_writes.size() == 1,
            "a recovered native server should route capture to the selected sink");
      owner.release();
      active = false;
      manager.app_termination_requested();
      check(desktop.effective == hdmi && desktop.unloaded == 3, "native recovery also restores HDMI");
      return 0;
    }
    if (scenario == "routing-fast-error") {
      desktop.fast_discovery_error = true;
      check(manager.assign(*owner.get(), target, false) == audio_control_t::retry_sink_discovery &&
            desktop.default_writes.empty(), "fast discovery failures cannot establish a legacy server");
      desktop.fast_discovery_error = false;
    }
    if (scenario == "routing-snapshot-no-metadata") {
      check(manager.assign(*owner.get(), target, false) != 0 && desktop.default_writes.empty(),
            "do not overwrite a hidden preference without a restorable route");
      desktop.preference_metadata_unavailable = false;
    }
    if (scenario == "routing-metadata-returns" || scenario == "routing-active-returns") {
      desktop.preference_metadata_unavailable = true;
      desktop.effective = scenario == "routing-active-returns" ? "auto_null" : "controller";
      check(manager.assign(*owner.get(), target, false) == audio_control_t::retry_sink_discovery &&
            desktop.default_writes.empty(), "a metadata outage must not erase hidden HDMI");
      if (scenario == "routing-active-returns") {
        desktop.effective = hdmi;
        check(manager.assign(*owner.get(), target, false) == audio_control_t::retry_sink_discovery &&
              desktop.default_writes.empty(), "a muted host must not fall back to audible playback");
        check(manager.assign(*owner.get(), target, false, {}, true) == 0 && desktop.default_writes.empty(),
              "use the recovered monitor without replacing an unknown desktop preference");
        check(manager.assign(*owner.get(), "another", false) == 0 && desktop.default_writes.empty(),
              "a later client cannot reroute an active monitor");
        return 0;
      }
      desktop.preference_metadata_unavailable = false;
    }
    if (scenario == "routing-index-recover") {
      desktop.short_inventory_delay_ms = 0;
      desktop.inventory_failures = 4;
      desktop.numeric_details_unavailable = true;
      desktop.targeted_index_unavailable = true;
      desktop.targeted_delay_ms = 0;
    }
    if (scenario == "routing-index-reconnect") {
      desktop.targeted_index_unavailable = true;
      check(manager.assign(*owner.get(), target, false) != 0 && desktop.default_writes.empty(),
            "a failed index lookup may not write");
      owner.release();
      desktop.targeted_index_unavailable = false;
      owner = manager.acquire();
    }
    if (scenario.starts_with("routing-clients")) {
      std::promise<void> started, release;
      auto ready = release.get_future();
      const bool retry = scenario.starts_with("routing-clients-retry");
      desktop.preference_metadata_unavailable = retry;
      if (!retry) desktop.on_discovery = [&] { started.set_value(); ready.wait(); };
      const bool cancel = scenario.ends_with("-cancel");
      std::atomic_bool disconnected = false;
      auto first = std::async(std::launch::async, [&] {
        return manager.assign(*owner.get(), surround_sink, false, [&] { return disconnected.load(); }, false, [&] {
          started.set_value();
          ready.wait();
          desktop.preference_metadata_unavailable = false;
          return disconnected.load();
        });
      });
      started.get_future().wait();
      auto second = std::async(std::launch::async, [&] { return manager.assign(*owner.get(), hdmi, false); });
      auto state = second.wait_for(75ms);
      disconnected = cancel;
      release.set_value();
      check(first.get() == 0 && second.get() == 0 && state == std::future_status::timeout,
            "the second client must wait for discovery");
      check(desktop.effective == (cancel ? hdmi : surround_sink), "wrong client claimed the shared route");
    } else if (scenario == "routing-slow-ack") {
      desktop.assignment_delay_ms = 8650;
      desktop.assignment_status = VIBEPOLLO_SESSION_COMPLETION_UNKNOWN;
      desktop.ownership_delay_ms = 2100;
      const auto start = clock::now();
      check(manager.assign(*owner.get(), target, false) != 0 && clock::now() - start < 10s,
            "a lost reply must defer slow reconciliation until after the join");
      desktop.ownership_delay_ms = 0;
    } else {
      check(manager.assign(*owner.get(), target, false) == 0 && desktop.effective == "headset",
            "the resolved headset must win before capture");
    }
    owner.release();
    desktop.hdmi_present = true;
    if (scenario == "routing-pulse-fallback" || scenario == "routing-pulse-selected") {
      // Device removal and an explicit user selection expose the same
      // effective route to this adapter. Never claim the controller.
      if (scenario == "routing-pulse-selected") desktop.configure("controller");
      desktop.effective = "controller";
      active = false;
      manager.app_termination_requested();
      check(desktop.effective == "controller" && desktop.default_writes == std::vector<std::string> {"headset"} &&
            desktop.unloaded == 3, "do not replace a native output whose ownership is unknown");
      return 0;
    }
    if (scenario == "routing-snapshot-reject") desktop.final_write_status = 126;
    if (scenario.ends_with("-retry")) {
      desktop.first_ownership_delay_ms = 3000;
      desktop.ownership_delay_ms = 350;
    }
    if (scenario == "routing-pulse-slow") desktop.terminal_delay_ms = 2000;
    if (scenario == "routing-late-unload") desktop.unload_delay_ms = 2500;
    if (scenario == "routing-wire-slow") desktop.ownership_delay_ms = 2150;
    if (scenario == "routing-wire-late" || scenario == "routing-pulse-late") desktop.ownership_delay_ms = 2350;
    active = false;
    manager.app_termination_requested();
    check(desktop.effective == hdmi && desktop.unloaded == 3, "HDMI and module cleanup must both complete");
    check(desktop.default_writes.size() <= 2, "do not replay an uncertain write");
    return 0;
  }
  if (scenario.starts_with("capture-retry-")) {
    capture_fixture::recover_capture(scenario.starts_with("capture-retry-index"), scenario.ends_with("-cancel"));
    return 0;
  }
  if (scenario.starts_with("capture-slow-discovery-")) {
    capture_fixture::capture_after_slow_discovery(scenario);
    return 0;
  }
  if (scenario.starts_with("startup-disconnect-")) {
    capture_fixture::early_disconnect(scenario.ends_with("-numeric"));
    return 0;
  }
  if (scenario == "disconnect-during-index-resolution") {
    capture_fixture::early_disconnect(true, true);
    return 0;
  }
  if (scenario == "metadata-transfer") {
#ifdef FIXTURE_APP_SNAPSHOT
    using namespace close_app_fixture::proc;
    app_metadata_snapshot_t source, destination;
    source.publish(std::make_shared<const app_metadata_t>(42, "Game", "game-uuid"), 123);
    const auto held = source.load();
    destination.take_from(source);
    if (source.load() || source.current_instance() || !held || destination.load() != held) return 1;
    if (destination.current_instance() != 123) return 1;
    destination.begin_teardown();
    if (destination.current_instance() || destination.load() != held) return 1;
    destination.publish(nullptr, 0);
    return destination.load() || held->id != 42 || held->name != "Game" || held->uuid != "game-uuid";
#else
    return 1;
#endif
  }
  if (scenario == "close-polling") {
    close_app_fixture::close_while_polling();
    return 0;
  }
  if (scenario == "close-replacement" || scenario == "close-relaunch" || scenario == "close-nightly-busy") {
    close_app_fixture::close_while_serving_requests([] {}, 0,
      scenario == "close-relaunch" ? 42 : scenario == "close-replacement" ? 43 : 0, true);
    return 0;
  }

  if (scenario.starts_with("direct-join-")) {
    using namespace std::chrono_literals;
    using clock = fixture_std::chrono::steady_clock;
    struct direct_audio_t final: audio_control_t {
      direct_audio_t(bool server_lost, bool &destroyed): server_lost {server_lost}, destroyed {destroyed} {}
      int set_sink(const std::string &) override { return 0; }
      std::unique_ptr<mic_t> microphone(const std::uint8_t *, int, std::uint32_t, std::uint32_t, bool, bool) override { return {}; }
      bool is_sink_available(const std::string &) override { return true; }
      std::optional<sink_t> sink_info() override { return sink_t {hdmi, std::nullopt}; }
      ~direct_audio_t() override {
        clock::current += server_lost ? 10500ms : 10ms;
        destroyed = true;
      }
      bool server_lost;
      bool &destroyed;
    };
    const bool server_lost = scenario == "direct-join-server-loss";
    bool destroyed = false;
    audio::context_manager_t manager {{
      [&] { return std::make_unique<direct_audio_t>(server_lost, destroyed); },
      [] { return false; }, [] { return std::string {}; }, [](std::string_view) {}
    }};
    std::shared_ptr<void> hold;
    auto ref = manager.acquire(&hold);
    auto capture = std::thread([ref = std::move(ref)]() mutable { ref.release(); });
    auto video = std::thread([] {});
    bool watchdog_expired = false;
    audio::join_rtsp_capture(hold, video, capture, [] {}, [&]() -> std::shared_ptr<void> {
      return std::shared_ptr<void>(nullptr, [&](void *) {
        check(destroyed, "the direct audio backend must finish destruction within the join watchdog scope");
        watchdog_expired = clock::now().time_since_epoch() >= 10s;
      });
    }, [](audio::join_stage_e) {});
    check(watchdog_expired == server_lost, "only stalled direct unload should reach the watchdog deadline");
    return 0;
  }

  if (scenario.starts_with("join-unload-")) {
    using namespace std::chrono_literals;
    using clock = fixture_std::chrono::steady_clock;
    audio::context_manager_t manager {{
      [] { return std::make_unique<session_audio_control_t>(); },
      [] { return false; },
      [] { return std::string {}; },
      [](std::string_view) {}
    }};
    std::shared_ptr<void> hold;
    auto ref = manager.acquire(&hold);
    check(manager.assign(*ref.get(), hdmi, false) == 0 && desktop.default_writes.empty(),
          "host playback must keep the existing default");
    desktop.stall_stereo_unload = scenario == "join-unload-stall";
    if (!desktop.stall_stereo_unload) desktop.terminal_delay_ms = scenario == "join-unload-slow-broker" ? 3000 :
      scenario == "join-unload-late" ? 2500 : 2000;
    const auto started = clock::now();
    auto capture = std::thread([ref = std::move(ref)]() mutable { ref.release(); });
    auto video = std::thread([] {});
    audio::join_rtsp_capture(hold, video, capture, [] {}, []() -> std::shared_ptr<void> {
      return std::shared_ptr<void>(nullptr, [](void *) {
        check(desktop.unload_attempts == 0, "unloading must run after the join watchdog is disarmed");
      });
    }, [](audio::join_stage_e) {});
    if (!desktop.stall_stereo_unload) {
      check(!hold && desktop.unloaded == 3 && desktop.unload_attempts == 3 && !desktop.streaming_sink_present,
            "an unchanged host route must still release its slow modules");
      return 0;
    }
    check(!hold && clock::now() - started <= 10750ms, "a stalled unload must release teardown within its deadline");
    check(desktop.unload_attempts == 3 && desktop.unloaded == 2 && desktop.streaming_sink_present,
          "a timed-out unload must not be repeated or block the remaining unloads");
    return 0;
  }

  const bool terminal_join = scenario.starts_with("fallback-join-");
  const bool snapshot_fault = scenario.starts_with("snapshot-");
  const bool delete_fault = scenario.starts_with("automatic-delete-");
  const bool automatic = scenario == "automatic" || scenario == "snapshot-preference-automatic" || delete_fault;
  const bool newer_after_snapshot = scenario == "snapshot-preference-newer";
  const bool delayed_hdmi = scenario == "delayed-hdmi" || scenario == "slow-delayed-hdmi" ||
    (snapshot_fault && !automatic && !newer_after_snapshot);
  const bool stale_auto_null = scenario.starts_with("stale-auto-null");
  const bool fallback = scenario.starts_with("fallback-");
  const bool close_app = scenario.starts_with("fallback-close-");
  const bool enumerated_preferred_usable = scenario == "fallback-enumerated-preferred-available" ||
    scenario == "fallback-enumerated-preferred-unknown";
  const bool enumerated_host_disconnected = scenario == "fallback-enumerated-host-disconnected";
  const bool fallback_available = scenario == "fallback-preferred-available" || enumerated_preferred_usable ||
    scenario.starts_with("fallback-returns-");
  const bool fallback_temporary = scenario.starts_with("fallback-temporary");
  const bool slow_host_lookup = scenario.starts_with("fallback-inventory-slow-targeted");
  const bool slow_host_inventory = scenario.starts_with("fallback-inventory-slow-details");
  const bool slow_host_disconnected = (slow_host_lookup || slow_host_inventory) && scenario.ends_with("-disconnected-virtual");
  const bool fallback_new = scenario == "fallback-new-virtual" ||
    ((slow_host_lookup || slow_host_inventory || close_app) && scenario.ends_with("-new-virtual"));
  const bool fallback_newer = scenario == "fallback-newer" || scenario == "fallback-host-unknown-newer" ||
    scenario == "fallback-inventory-unavailable-newer" ||
    scenario == "fallback-enumerated-host-newer" || scenario == "fallback-temporary-newer";
  const bool fallback_unverified = scenario == "fallback-host-absent" || slow_host_disconnected ||
    scenario == "fallback-inventory-unavailable-disconnected" ||
    scenario == "fallback-host-disconnected" || scenario == "fallback-host-port-missing" ||
    scenario == "fallback-host-port-malformed" || enumerated_host_disconnected ||
    scenario == "fallback-enumerated-host-malformed";
  const bool restore_ack = scenario.starts_with("fallback-ack-");
  const bool host_write_rejected = scenario.starts_with("fallback-host-write-reject-") || scenario == "fallback-join-rejected";
  const bool numeric = scenario.starts_with("numeric");
  const bool numeric_noinfo = scenario.starts_with("numeric-noinfo");
  const bool older_numeric_lookup = scenario == "numeric-noinfo-old-slow";
  const bool slow_short_inventory = scenario.starts_with("numeric-short-slow");
  const bool numeric_missing = scenario == "numeric-missing" || scenario == "numeric-short-slow-missing";
  const bool numeric_reused = scenario == "numeric-slow-reused";
  const bool numeric_late = scenario == "numeric-noinfo-all-slow" || numeric_reused;
  const bool numeric_late_details = scenario == "numeric-noinfo-details-1900-slow";
  const bool numeric_late_targeted = scenario == "numeric-noinfo-targeted-1900-slow";
  const bool slow_numeric_lookup = (numeric_late && !numeric_reused) || slow_short_inventory ||
    (numeric_noinfo && (scenario.ends_with("-slow") || scenario.ends_with("-slower")));
  const bool numeric_unverified = scenario == "numeric-noinfo-unverified";
  const bool numeric_new = scenario.starts_with("numeric-new-output") || scenario.starts_with("numeric-noinfo-new");
  const bool late_ack = scenario.starts_with("persistent-late-ack");
  const bool transient_outage = scenario.starts_with("transient-ownership-outage");
  const bool late_ack_recheck = scenario.starts_with("persistent-late-ack-recheck");
  const bool worker_signal = scenario.starts_with("worker-signal");
  const bool lost_ack = scenario.starts_with("lost-ack") || late_ack || worker_signal;
  const bool deferred_ack = scenario.starts_with("lost-ack-deferred");
  const bool unapplied = scenario == "lost-ack-unapplied" || scenario == "lost-ack-deferred-unapplied" ||
    scenario == "persistent-late-ack-unapplied" || scenario == "worker-signal-unapplied-later";
  const bool restore_delay = scenario.starts_with("persistent-restore-delay") || scenario == "restore-delay";
  const bool first_ownership_timeout = scenario.starts_with("persistent-restore-delay-first-timeout");
  const bool slow_restore_write = scenario.starts_with("persistent-slow-write");
  const bool restore_stall = scenario.starts_with("persistent-restore-stall") || scenario == "fallback-stall-virtual";
  const bool restore_write_failure = scenario.starts_with("persistent-restore-write-") ||
    scenario == "stale-auto-null-reject-virtual";
  const bool clear = scenario.starts_with("wire-clear") || scenario.starts_with("pulse-clear");
  const bool untrackable_clear = scenario.starts_with("pulse-clear");
  const bool stale_virtual = scenario.starts_with("stale-virtual");
  const bool absent_host = scenario == "stale-virtual-no-host" || scenario == "stale-auto-null-no-host";
  const bool preexisting_virtual = scenario == "preexisting-virtual" || scenario == "retry-double-owned-virtual" ||
    delete_fault || scenario == "fallback-persistent-virtual" || transient_outage ||
    (fallback && scenario.ends_with("-virtual")) || late_ack || restore_write_failure || restore_stall || worker_signal ||
    slow_restore_write ||
    scenario.starts_with("persistent-restore-delay") || scenario == "fallback-persistent-noinfo" ||
    scenario == "fallback-persistent-slow";
  const bool newer_preference = scenario == "new-preference" || scenario == "retry-new-preference" ||
    scenario == "retry-double-new-preference" ||
    scenario == "lost-ack-applied-then-new-preference" || scenario == "lost-ack-deferred-new-preference" ||
    scenario == "stale-virtual-new-preference" || newer_after_snapshot;
  const bool expects_assignment = scenario != "assignment-failed" && !unapplied && !deferred_ack && !late_ack_recheck &&
    scenario != "lost-ack-new-preference" && !numeric_missing && !numeric_unverified && !numeric_reused;
  std::string target = streaming_sink;
  if (numeric) {
    target = numeric_missing ? "99" : "42";
  } else if (clear) {
    target = "@NONE@";
  } else if (fallback && !fallback_temporary && !preexisting_virtual && !terminal_join) {
    target = "headset";
  }

  desktop.pipewire = !scenario.starts_with("pulse") && scenario.find("-pulse") == std::string_view::npos;
  desktop.preference_metadata_unavailable = scenario.starts_with("wire-clear-no-metadata");
  desktop.slow_snapshot = scenario == "slow-delayed-hdmi";
  desktop.older_broker = scenario == "older-broker";
  if (snapshot_fault) {
    desktop.startup_fault = scenario.starts_with("snapshot-server") ? "audio-server-info" : "audio-default-preference";
    desktop.startup_timeout = scenario.ends_with("-timeout");
  }
  desktop.slow_inventory = scenario == "numeric-inventory-timeout";
  if (scenario == "numeric-delay") desktop.short_inventory_delay_ms = 450;
  if (numeric_noinfo) desktop.short_inventory_delay_ms = 1300;
  if (slow_short_inventory) {
    desktop.short_inventory_delay_ms = scenario == "numeric-short-slow" || scenario == "numeric-short-slow-older" ? 750 : 1050;
    desktop.detailed_inventory_delay_ms = 1900;
    desktop.targeted_delay_ms = scenario.ends_with("-older") ? 0 : 1900;
  } else if (slow_numeric_lookup) {
    const unsigned delay = numeric_late_details || numeric_late_targeted ? 1900 :
      older_numeric_lookup ? 750 : scenario.find("-1600") != std::string_view::npos ? 1600 :
      scenario.ends_with("-slower") ? 1250 : 1050;
    desktop.detailed_inventory_delay_ms = numeric_late_targeted ? 0 : delay;
    desktop.targeted_delay_ms = delay;
  }
  if (numeric_late) {
    desktop.short_inventory_delay_ms = 1500;
    desktop.detailed_inventory_delay_ms = desktop.targeted_delay_ms = 1900;
  }
  desktop.replace_numeric_before_write = numeric_reused;
  desktop.numeric_details_unavailable = numeric_unverified || scenario.starts_with("numeric-noinfo-targeted") ||
    scenario.starts_with("numeric-noinfo-new-targeted");
  desktop.targeted_index_unavailable = numeric_unverified || older_numeric_lookup || (slow_short_inventory && scenario.ends_with("-older"));
  if (scenario.starts_with("numeric-noinfo-new")) desktop.immediate_selection = "other-speaker";
  desktop.inventory_failures = scenario == "numeric-inventory-transient" ? 1 : 0;
  if (stale_virtual || preexisting_virtual) {
    desktop.preference = scenario == "stale-virtual-stereo" ? streaming_sink : surround_sink;
    if (scenario == "preexisting-virtual") desktop.existing_virtual = surround_sink;
    else if (preexisting_virtual) desktop.existing_virtual = streaming_sink;
    if (!stale_virtual && scenario != "preexisting-virtual") desktop.preference = hdmi;
    if (absent_host) desktop.effective.clear();
  }
  if (stale_auto_null || fallback) {
    if (restore_ack) {
      // HDMI is preferred but absent. The active host is a different speaker.
      desktop.hdmi_present = false;
      desktop.preference = hdmi;
      desktop.effective = "other-speaker";
      desktop.host_write_sink = desktop.effective;
      desktop.host_write_status = scenario == "fallback-ack-rejected" ? 126 : VIBEPOLLO_SESSION_COMPLETION_UNKNOWN;
      desktop.apply_host_write = scenario != "fallback-ack-rejected" && scenario != "fallback-ack-unapplied";
      desktop.lose_host_verification = scenario == "fallback-ack-unverified" || scenario == "fallback-ack-applied-reads";
      desktop.permanent_read_loss = scenario == "fallback-ack-unverified";
      if (scenario == "fallback-ack-applied-unknown-reads") desktop.lose_host_verification = true;
      if (scenario == "fallback-ack-applied-reads") desktop.host_write_status = 0;
    } else {
      desktop.preference = stale_auto_null ? "auto_null" : preferred;
    }
    if (host_write_rejected) {
      desktop.host_write_sink = hdmi;
      desktop.host_write_status = 1;
      desktop.apply_host_write = false;
    }
    desktop.history = {desktop.preference, desktop.effective};
    if (preexisting_virtual) desktop.existing_virtual = streaming_sink;
    if (absent_host) desktop.effective = "auto_null";
  }
  if (delayed_hdmi || scenario == "empty-effective") {
    desktop.effective = delayed_hdmi ? "auto_null" : "";
    desktop.hdmi_present = false;
  } else if (automatic) {
    desktop.effective = "controller";
    desktop.preference.clear();
  }
  if (lost_ack || scenario == "assignment-failed") {
    desktop.assignment_status = lost_ack ? VIBEPOLLO_SESSION_COMPLETION_UNKNOWN : 1;
    desktop.apply_assignment = scenario != "assignment-failed" && !unapplied;
    desktop.change_before_ack = scenario == "lost-ack-new-preference";
    desktop.apply_after_first_read = late_ack;
    if (scenario == "persistent-late-ack-two-stale") desktop.stale_replies = 1;
    desktop.lose_late_ack_recheck = late_ack_recheck;
    if (deferred_ack) {
      desktop.ownership_failures = scenario == "lost-ack-deferred-unavailable" ? 1000 : 2;
    }
  }
  desktop.change_after_clear = clear && scenario.ends_with("-immediate");

  bool app_active = true;
  audio::context_manager_t manager {{
    [] { return std::make_unique<session_audio_control_t>(); },
    [&] { return app_active; },
    [&] { return absent_host ? std::string {"headset"} : std::string {}; },
    [](std::string_view) {}
  }};
  manager.app_started();
  int assignment_result;
  std::shared_ptr<void> rtsp_hold;
  audio::audio_ctx_ref_t capture_ref;
  {
    auto owner = [&] {
      if (!terminal_join) return manager.acquire();
      [[maybe_unused]] auto *join_hold = &rtsp_hold;
      [[maybe_unused]] auto context_manager = [&]() -> auto & { return manager; };
      [[maybe_unused]] auto get_audio_ctx_ref = [&] { return manager.acquire(); };
#include "capture_audio_ref.inc"
      return ref;
    }();
    manager.owner_acquired();
    if (desktop.preference_metadata_unavailable) {
      check(manager.assign(*owner.get(), target, false) == audio_control_t::retry_sink_discovery &&
            desktop.default_writes.empty(), "PipeWire must preserve HDMI until the preference can be read");
      desktop.preference_metadata_unavailable = false;
    }
    assignment_result = manager.assign(*owner.get(), target, false);
    if (slow_numeric_lookup && !numeric_missing) {
      check(assignment_result == 0, "a slow index lookup must allow assignment");
      const auto mic = owner->control->microphone(speaker::map_stereo, 2, 48000, 480, false, true);
      check(mic && desktop.captured_sink == (numeric_new ? "other-speaker" : "headset"),
            "a slow index lookup must allow capture from the selected monitor");
    }
    if (clear) {
      check(assignment_result == 0, "a supported explicit clear must succeed");
      const auto mic = owner->control->microphone(speaker::map_stereo, 2, 48000, 480, false, true);
      check(mic && desktop.captured_sink == (desktop.change_after_clear ? "headset" : "controller"),
            "an explicit clear must capture the automatic output or a newer user choice");
    }
    if (terminal_join) capture_ref = std::move(owner);
    manager.owner_released();
  }
  check(desktop.unloaded == 0, "a resumable disconnect must retain the audio control");
  if (delayed_hdmi) {
    auto owner = manager.acquire();
    manager.owner_acquired();
    check(manager.assign(*owner.get(), streaming_sink, false) == 0 && desktop.default_writes.size() == 1,
          "a resume must reclaim the existing route without taking a new snapshot");
    manager.owner_released();
  }
  if (scenario.starts_with("retry-")) {
    desktop.ownership_failures = scenario == "retry-unavailable" ? 1000 : scenario.starts_with("retry-double-") ? 2 : 1;
  }
  if (deferred_ack) {
    check(assignment_result == -1 && desktop.ownership_reads == 2,
          "two unavailable observations must leave assignment unconfirmed");
    check(desktop.default_writes.size() == 1 && desktop.preference_writes == 0,
          "an unconfirmed assignment must wait until terminal cleanup to reconcile");
  }
  if (newer_preference) {
    // The user selected a different output, but it is unavailable and the
    // effective sink has not changed yet.
    desktop.preference = "unavailable.headset";
  } else if (scenario == "pulse-new-output") {
    desktop.effective = "headset";
  } else if (scenario == "pulse-clear-new") {
    desktop.configure("headset");
    desktop.effective = "headset";
  } else if (numeric_new && !numeric_noinfo) {
    desktop.effective = "other-speaker";
    if (desktop.pipewire) desktop.preference = "other-speaker";
  } else if ((clear && scenario.ends_with("-new")) || (restore_delay && scenario.ends_with("-new")) ||
             (late_ack && scenario.ends_with("-new")) || scenario == "worker-signal-new" || fallback_new) {
    desktop.configure("headset");
    desktop.effective = "headset";
  } else if ((late_ack || worker_signal) && unapplied) {
    // The user later chooses the same sink as the failed assignment.
    desktop.configure(streaming_sink);
    desktop.rescan();
  }
  desktop.ownership_delay_ms = restore_delay ? 450 : scenario == "retry-timeout" ? 3000 : 0;
  if (scenario.starts_with("persistent-restore-delay-800")) desktop.ownership_delay_ms = 800;
  if (scenario.starts_with("persistent-restore-delay-700")) desktop.ownership_delay_ms = 700;
  if (scenario.starts_with("persistent-restore-delay-980")) desktop.ownership_delay_ms = 980;
  if (scenario.starts_with("persistent-restore-delay-1250")) desktop.ownership_delay_ms = 1250;
  if (scenario.starts_with("persistent-restore-delay-1600")) desktop.ownership_delay_ms = 1600;
  if (scenario.starts_with("persistent-restore-delay-1900")) desktop.ownership_delay_ms = 1900;
  if (first_ownership_timeout) {
    desktop.first_ownership_delay_ms = 3000;
    desktop.ownership_delay_ms = 210;
  }
  if (scenario == "persistent-restore-delay-first-only") {
    desktop.ownership_delay_ms = 210;
    desktop.only_first_ownership_reply = true;
  }
  if (restore_write_failure) {
    desktop.final_write_status = scenario.ends_with("-unknown") ? VIBEPOLLO_SESSION_COMPLETION_UNKNOWN : 126;
    desktop.change_on_final_rejection = scenario.ends_with("-changed");
    if (scenario.ends_with("-disconnected")) desktop.hdmi_port_availability = "not available";
  }
  if (delete_fault) {
    desktop.final_write_status = scenario.ends_with("-unknown") ? VIBEPOLLO_SESSION_COMPLETION_UNKNOWN : 1;
    desktop.change_on_final_rejection = scenario.ends_with("-newer");
  }

  desktop.preferred_present = fallback_available;
  if (fallback_available) desktop.preferred_port_availability = "available";
  if (scenario.starts_with("fallback-noinfo-")) desktop.preferred_port_availability = "invalid";
  if (scenario.starts_with("fallback-route-unavailable")) desktop.preferred_port_availability = "not available";
  if (scenario == "fallback-preferred-unknown") desktop.preferred_port_availability = "availability unknown";
  if (scenario.starts_with("fallback-host-unknown")) desktop.hdmi_port_availability = "availability unknown";
  if (scenario == "fallback-host-disconnected") desktop.hdmi_port_availability = "not available";
  if (scenario == "fallback-host-port-missing") desktop.hdmi_port_availability = {};
  desktop.malformed_hdmi_availability = scenario == "fallback-host-port-malformed";
  if (scenario.starts_with("fallback-enumerated-host-available")) {
    desktop.hdmi_enumerated_ports = {"not available", "available"};
  } else if (scenario.starts_with("fallback-enumerated-host-unknown") || scenario == "fallback-enumerated-host-newer") {
    desktop.hdmi_enumerated_ports = {"not available", "availability unknown"};
  } else if (enumerated_host_disconnected) {
    desktop.hdmi_port_availability = "not available";
    desktop.hdmi_enumerated_ports = {"not available", "not available"};
  } else if (scenario == "fallback-enumerated-host-malformed") {
    desktop.hdmi_enumerated_ports = {"available", ""};
  }
  if (scenario.starts_with("fallback-enumerated-preferred-disconnected")) {
    desktop.preferred_enumerated_ports = {"not available", "not available"};
  } else if (enumerated_preferred_usable) {
    desktop.preferred_enumerated_ports = {
      "not available", scenario.ends_with("-unknown") ? "availability unknown" : "available"
    };
  } else if (scenario == "fallback-enumerated-preferred-malformed") {
    desktop.preferred_enumerated_ports = {"not available", "invalid"};
  }
  if (scenario.starts_with("fallback-inventory-unavailable") || scenario == "fallback-host-write-reject-noinfo-virtual") {
    desktop.restore_inventory_failures = 6;
  }
  if (scenario == "fallback-inventory-unavailable-disconnected") desktop.hdmi_port_availability = "not available";
  // Exercise list-only brokers separately from targeted host inspection.
  desktop.legacy_host_lookup = scenario.starts_with("fallback-inventory-retry") ||
    scenario.starts_with("fallback-inventory-timeout") || scenario == "fallback-persistent-noinfo" ||
    scenario == "fallback-persistent-slow" || slow_host_inventory;
  if (scenario == "fallback-persistent-noinfo") desktop.restore_inventory_failures = 2;
  if (scenario.starts_with("fallback-inventory-retry")) desktop.restore_inventory_failures = 1;
  desktop.slow_restore_inventory = scenario.starts_with("fallback-inventory-timeout");
  if (scenario == "fallback-persistent-slow") desktop.restore_inventory_delay_ms = 450;
  if (slow_host_lookup) {
    const unsigned delay = scenario.find("-1600") != std::string_view::npos ? 1600 :
      scenario.find("-1250") != std::string_view::npos ? 1250 : 1050;
    desktop.restore_inventory_delay_ms = std::max(1300u, delay);
    desktop.targeted_delay_ms = delay;
  }
  if (slow_host_inventory) {
    desktop.restore_inventory_delay_ms = scenario.find("-1050") != std::string_view::npos ? 1050 : 750;
    desktop.targeted_delay_ms = 1900;
  }
  if (slow_host_disconnected) desktop.hdmi_port_availability = "not available";
  if (scenario.starts_with("fallback-close-delayed")) {
    desktop.restore_inventory_delay_ms = 750;
    desktop.ownership_delay_ms = 750;
    desktop.restore_write_delay_ms = 750;
  }
  desktop.malformed_restore_inventory = scenario == "fallback-inventory-malformed";
  if (scenario == "fallback-host-absent") desktop.hdmi_present = false;
  if (scenario == "fallback-ack-applied-absent") {
    desktop.delay_host_ack = desktop.delay_write_ack_only = true;
  }
  if (scenario == "fallback-ack-applied-pactl") {
    desktop.host_write_status = 126;
    desktop.apply_host_write = false;
    desktop.delay_host_pactl = true;
  }
  const bool returned_hdmi = scenario.starts_with("fallback-ack-returned");
  if (returned_hdmi) {
    desktop.hdmi_present = true;
    desktop.host_write_status = 0;
    desktop.delay_write_ack_only = desktop.delay_host_ack = scenario.starts_with("fallback-ack-returned-timeout");
    desktop.final_write_status = desktop.delay_host_ack ? 0 : scenario.ends_with("-unknown") ? VIBEPOLLO_SESSION_COMPLETION_UNKNOWN : 126;
    desktop.change_on_final_rejection = scenario.ends_with("-newer");
  }
  desktop.change_after_host_restore = fallback_newer || scenario == "fallback-ack-newer" ||
    scenario == "fallback-ack-returned-timeout-newer";
  if (scenario == "fallback-temporary-replug") {
    desktop.history = {streaming_sink, "controller", hdmi};
  }
  desktop.reject_stereo_unload = scenario == "fallback-temporary-unload";
  if (restore_stall) {
    desktop.restore_write_delay_ms = 3000;
    desktop.final_write_status = VIBEPOLLO_SESSION_COMPLETION_UNKNOWN;
    desktop.change_on_final_rejection = scenario.ends_with("-new");
    desktop.delay_write_ack_only = fallback || desktop.change_on_final_rejection;
    if (fallback) {
      desktop.host_write_sink = hdmi;
      desktop.host_write_status = VIBEPOLLO_SESSION_COMPLETION_UNKNOWN;
    }
  }
  if (slow_restore_write) {
    desktop.restore_write_delay_ms = scenario.starts_with("persistent-slow-write-1900") ? 1900 :
      scenario.starts_with("persistent-slow-write-1600") ? 1600 :
      scenario.ends_with("-800") ? 800 : 1050;
    desktop.delay_write_ack_only = scenario.ends_with("-ack");
    if (scenario.ends_with("-new")) desktop.configure("headset");
    desktop.rescan();
  }
  const bool uniform_close_delay = scenario == "fallback-close-uniform";
  const bool retained_shutdown = scenario.starts_with("fallback-temporary-shutdown-");
  const bool shutdown_budget_exhausted = scenario == "fallback-temporary-shutdown-budget-exhausted";
  if (terminal_join) desktop.terminal_delay_ms = 800;
  // Five sequential routing operations overlap module removal. Still exercise
  // the tray's extended response window above five seconds.
  if (uniform_close_delay) desktop.terminal_delay_ms = 1100;
  if (scenario == "fallback-temporary-shutdown-slow" || shutdown_budget_exhausted) desktop.terminal_delay_ms = 1700;
  if (scenario == "fallback-temporary-shutdown-drain" || scenario == "fallback-temporary-shutdown-nightly") {
    desktop.terminal_delay_ms = 1650;
  }
  if (scenario == "fallback-persistent-slow-both") {
    desktop.targeted_delay_ms = 2300;
    desktop.restore_inventory_delay_ms = 2000;
    desktop.ownership_delay_ms = 200;
  }
  if (scenario == "fallback-persistent-delayed-details") {
    desktop.restore_inventory_delay_ms = 2800;
    desktop.targeted_delay_ms = 1900;
    desktop.ownership_delay_ms = 1900;
    desktop.restore_write_delay_ms = 1900;
  }
  if (scenario == "fallback-temporary-shutdown-full") desktop.terminal_delay_ms = 1700;
  if (scenario == "fallback-inspection-virtual") {
    desktop.restore_inventory_delay_ms = desktop.targeted_delay_ms = 1900;
  }
  if (shutdown_budget_exhausted) {
    desktop.stall_final_write = true;
    desktop.ownership_delay_ms = 400;
    desktop.restore_write_delay_ms = 2100;
  }
  const auto cleanup_started = fixture_std::chrono::steady_clock::now();
  if (scenario.starts_with("fallback-ack-returned-slow") ||
      scenario.starts_with("fallback-ack-returned-timeout-slow")) desktop.terminal_delay_ms = 1800;
  const bool late_shutdown = scenario == "fallback-temporary-shutdown-short" ||
                             scenario == "fallback-temporary-shutdown-slower";
  if (scenario == "fallback-temporary-shutdown-asymmetric" || scenario == "fallback-temporary-shutdown-lookup") {
    shutdown_phase::watchdog_deadline.store(cleanup_started + std::chrono::seconds {9});
    if (scenario.ends_with("-lookup")) {
      desktop.legacy_host_lookup = true;
      desktop.terminal_delay_ms = 1900;
    } else {
      desktop.terminal_delay_ms = 1600;
      desktop.restore_write_delay_ms = 2100;
    }
  }
  if (late_shutdown || scenario == "fallback-temporary-shutdown-nightly") {
    // The HTTP workers have already used six seconds of the host watchdog.
    shutdown_phase::watchdog_deadline.store(cleanup_started + std::chrono::seconds {9});
    if (late_shutdown) desktop.terminal_delay_ms = scenario.ends_with("-slower") ? 2150 : 1900;
  }
  if (scenario.find("-tight") != std::string_view::npos) {
    shutdown_phase::watchdog_deadline.store(cleanup_started + std::chrono::seconds {9});
    desktop.terminal_delay_ms = scenario.ends_with("-headset") ? 1600 : 1200;
    if (scenario.ends_with("-overlap")) desktop.terminal_delay_ms = 1900;
    if (scenario.starts_with("fallback-ack-returned")) desktop.terminal_delay_ms = 1000;
    if (scenario.starts_with("fallback-host-write-reject")) {
      desktop.terminal_delay_ms = 200;
      desktop.ownership_delay_ms = 1300;
      desktop.restore_write_delay_ms = 1650;
    }
  }
  if (scenario == "lost-ack-deferred-applied-outage") {
    desktop.ownership_available_at = cleanup_started + std::chrono::milliseconds {150};
    desktop.unload_delay_ms = 700;
  }
  if (scenario == "fallback-persistent-tight-feasible") desktop.terminal_delay_ms = 1650;
  if (scenario == "fallback-persistent-tight-no-list") {
    desktop.terminal_delay_ms = 200;
    desktop.restore_inventory_failures = 1;
  }
  if (scenario.starts_with("fallback-ack-returned-tight-")) {
    desktop.final_write_status = 0;
    desktop.terminal_delay_ms = 0;
    const bool inventory = scenario.ends_with("-inventory");
    desktop.targeted_delay_ms = inventory ? 200 : 1200;
    desktop.restore_inventory_delay_ms = inventory ? 2100 : 0;
    desktop.ownership_delay_ms = inventory ? 2150 : 1600;
    desktop.restore_write_delay_ms = desktop.unload_delay_ms = 2150;
  }
  if (scenario == "fallback-persistent-drained-virtual") {
    shutdown_phase::watchdog_deadline.store(cleanup_started + std::chrono::seconds {9});
    desktop.terminal_delay_ms = 200;
  }
  if (scenario == "persistent-restore-write-slow" || scenario == "persistent-restore-write-details") {
    desktop.terminal_delay_ms = 2150;
    desktop.legacy_host_lookup = scenario.ends_with("-details");
  }
  if (scenario == "fallback-host-write-reject-slow-virtual") desktop.terminal_delay_ms = 1900;
  if (scenario == "fallback-ack-applied-stale") desktop.delay_promotion = true;
  if (transient_outage) {
    desktop.ownership_available_at = cleanup_started + std::chrono::milliseconds {
      scenario.starts_with("transient-ownership-outage-extended") ? 5700 :
      scenario.starts_with("transient-ownership-outage-long") ? 3400 : 150};
    if (scenario.starts_with("transient-ownership-outage-removal")) {
      desktop.ownership_available_at = cleanup_started + std::chrono::milliseconds {6500};
      desktop.unload_delay_ms = 700;
    }
    if (scenario.ends_with("-newer")) desktop.configure("headset");
    desktop.rescan();
  }
  const auto restore_audio = [&] {
    app_active = false;
    manager.app_termination_requested();
    if (uniform_close_delay) {
      check(desktop.unloaded == 3, "all owned modules must be released before display teardown");
    }
  };
  if (terminal_join) {
    using namespace std::chrono_literals;
    using clock = fixture_std::chrono::steady_clock;
    restore_audio();
    const bool capture_stalled = scenario == "fallback-join-stalled";
    auto capture = std::thread([ref = std::move(capture_ref), capture_stalled]() mutable {
      if (capture_stalled) clock::current += 10500ms;
      ref.release();
    });
    auto video = std::thread([] {});
    bool fatal = false;
    audio::join_rtsp_capture(rtsp_hold, video, capture, [] {}, [&]() -> std::shared_ptr<void> {
      return std::shared_ptr<void>(nullptr, [&](void *) {
        fatal = clock::now() - cleanup_started >= 10s;
        check(desktop.unloaded == 0 && desktop.preference_writes == 0,
              "audio cleanup must run after the join watchdog is disarmed");
      });
    }, [](audio::join_stage_e) {});
    check(fatal == capture_stalled, "the watchdog must cover a capture stall and exclude terminal routing");
    if (host_write_rejected) {
      check(desktop.restore_inventory_reads == 0, "rejection must reuse the targeted host check");
    }
  } else if (close_app) {
    close_app_fixture::close_while_serving_requests(restore_audio, fallback_new ? 0 : 2);
    if (uniform_close_delay) {
      using namespace std::chrono_literals;
      const auto elapsed = fixture_std::chrono::steady_clock::now() - cleanup_started;
      check(elapsed > 5s && elapsed < 8s, "retained audio cleanup should finish within the tray's Stop response window");
    }
  } else {
    restore_audio();
  }
  check(desktop.unloaded == (preexisting_virtual ? 2u : 3u),
        "terminal cleanup must unload only its own virtual sinks");
  if (scenario.starts_with("fallback-ack-returned-tight-")) {
    check(desktop.effective == hdmi && desktop.preference == hdmi &&
            fixture_std::chrono::steady_clock::now() - cleanup_started < std::chrono::seconds {9},
          "an optional history write must not displace a returned HDMI preference");
    return 0;
  }
  if (retained_shutdown) {
    using namespace std::chrono_literals;
    const auto drain = late_shutdown || scenario == "fallback-temporary-shutdown-nightly" ? 6s :
      scenario == "fallback-temporary-shutdown-drain" || scenario == "fallback-temporary-shutdown-full" ? 4s : 0s;
    check(fixture_std::chrono::steady_clock::now() - cleanup_started + drain < 15s,
          "retained audio cleanup must leave time before the host shutdown deadline");
    std::ranges::sort(desktop.removed_modules);
    check(desktop.removed_modules == std::vector<std::string> {"101", "102", "103"},
          "retained audio cleanup must remove all three owned modules");
    if (late_shutdown || scenario == "fallback-temporary-shutdown-asymmetric" ||
        scenario == "fallback-temporary-shutdown-lookup" || scenario == "fallback-temporary-shutdown-nightly") {
      check(desktop.preference == preferred && desktop.default_writes.size() == 1,
            "when time is short, preserve the original preference before policy history");
      return 0;
    }
    if (shutdown_budget_exhausted) {
      check(fixture_std::chrono::steady_clock::now() - cleanup_started <= 13s,
            "individual routing operations must share the terminal cleanup budget");
      check(desktop.preference == hdmi && desktop.effective == hdmi &&
            desktop.preference_writes == 2 && desktop.default_writes.size() == 1,
            "a timed-out final preference write must leave the verified host route without replay");
      return 0;
    }
  }
  if (delayed_hdmi || scenario == "empty-effective") {
    check(desktop.preference == hdmi, "terminal cleanup lost the original HDMI preference");
    check(desktop.effective == "controller", "the fake policy should use a fallback while HDMI is absent");
    desktop.hdmi_present = true;
    desktop.rescan();
    check(desktop.effective == hdmi, "the fake policy should select HDMI when it returns");
  } else if (newer_preference || scenario == "lost-ack-new-preference") {
    check(desktop.preference == "unavailable.headset" && desktop.preference_writes == 0,
          "restore overwrote a newer configured preference");
  } else if (delete_fault) {
    const std::string expected = scenario.ends_with("-newer") ? "headset" :
      scenario.ends_with("-unknown") ? streaming_sink : "controller";
    check(desktop.effective == expected && desktop.preference == (expected == "controller" ? "" : expected),
          "a rejected automatic restore must clear only the still-owned streaming preference");
    auto writes = std::vector<std::string> {streaming_sink};
    if (expected == "controller") writes.emplace_back("@NONE@");
    check(desktop.default_writes == writes && desktop.preference_writes == 1,
          "only a definite rejection while still owned may trigger the automatic fallback");
  } else if (automatic || absent_host) {
    check(desktop.preference.empty(), "cleanup must leave automatic output policy active");
  } else if (slow_restore_write) {
    const bool newer = scenario.ends_with("-new");
    check(desktop.effective == (newer ? "headset" : hdmi) && desktop.preference_writes == (newer ? 0u : 1u) &&
          desktop.default_writes.size() == 1, "a slow metadata write must restore HDMI once while still owned");
  } else if (restore_stall) {
    const std::string expected = fallback ? preferred : scenario.ends_with("-new") ? "headset" : streaming_sink;
    const unsigned writes = fallback ? 2u : 1u;
    check(fixture_std::chrono::steady_clock::now() - cleanup_started <= std::chrono::milliseconds {2200} * writes,
          "each distinct preference write must stay within its deadline");
    check(desktop.preference == expected && desktop.preference_writes == writes && desktop.default_writes.size() == 1,
          "confirm a promoted host before the original preference write, without replay");
  } else if (fallback_new) {
    check(desktop.preference == "headset" && desktop.preference_writes == 0,
          "a newer output selection must prevent any history writes");
  } else if (fallback_newer) {
    check(desktop.preference == "other-speaker" && desktop.effective == "other-speaker" && desktop.preference_writes == 1,
          "another choice after the host write must prevent overwriting it with the old preference");
  } else if (fallback_unverified) {
    check(desktop.preference == preferred && desktop.preference_writes == 1,
          "cleanup must make only the original preference write when the fallback is unavailable or unverified");
    if (scenario == "fallback-host-disconnected" || enumerated_host_disconnected ||
        slow_host_disconnected ||
        scenario == "fallback-inventory-unavailable-disconnected") {
      check(desktop.effective == target, "cleanup must leave the streaming target selected when the host is disconnected");
    }
  } else if (returned_hdmi) {
    const bool newer = scenario.ends_with("-newer");
    const bool unknown = scenario.ends_with("-unknown");
    const auto expected = newer ? (desktop.delay_host_ack ? "controller" : "headset") : unknown ? "other-speaker" : hdmi;
    check(desktop.preference == expected && desktop.effective == expected, "Reconcile the intermediate write and respect newer selections");
    check(desktop.default_writes.size() == (newer || unknown || desktop.delay_host_ack ? 1u : 2u) &&
          desktop.preference_writes == ((newer && desktop.delay_host_ack) || scenario == "fallback-ack-returned-tight" ? 1u : 2u), "Never replay an uncertain write");
  } else if (restore_ack) {
    if (scenario.starts_with("fallback-ack-applied") || scenario == "fallback-ack-rejected") {
      check(desktop.preference_writes == 2 && desktop.preference == hdmi && desktop.effective == "other-speaker" &&
            desktop.default_writes.size() == (desktop.apply_host_write ? 1u : 2u),
            "a confirmed host write must be followed by the original HDMI preference");
      desktop.hdmi_present = true;
      desktop.rescan();
      check(desktop.effective == hdmi, "HDMI must take over when it returns");
    } else {
      const auto &expected = !desktop.apply_host_write ? target :
        desktop.lose_host_verification ? desktop.host_write_sink : std::string {"controller"};
      check(desktop.preference_writes == 1 && desktop.preference == expected,
            "the final preference write requires confirmed intermediate ownership");
      if (desktop.lose_host_verification) {
        check(desktop.ownership_failures > 0 && desktop.ownership_failures < 998,
              "inconclusive ownership must retry within a finite window");
      }
    }
  } else if (fallback) {
    check(desktop.preference == preferred, "cleanup must retain the unavailable device's preference");
    check(desktop.effective == (fallback_available ? preferred : hdmi),
          "cleanup must return audio to a present preferred device or the prior host sink");
    if (scenario.starts_with("fallback-inventory-retry") || desktop.slow_restore_inventory) {
      check(desktop.restore_inventory_reads == 2, "the terminal inventory must use one fresh retry");
    }
    if (scenario == "fallback-persistent-noinfo") {
      check(desktop.restore_inventory_reads == 3, "two failures must allow one final inventory observation");
    }
    if (scenario == "fallback-persistent-slow") {
      check(desktop.restore_inventory_reads == 1, "a slow inventory should complete without a retry");
    }
    desktop.preferred_present = true;
    desktop.rescan();
    check(desktop.effective == preferred, "the preferred device must take over on return");
    desktop.preferred_present = false;
    desktop.rescan();
    check(desktop.effective == hdmi, "the host must outrank the streaming target on the next unplug");
    const bool paired = scenario == "fallback-host-write-reject-tight-virtual";
    if (paired) check(desktop.paired_attempts == 1, "the tight worker performs both metadata changes");
    check(desktop.preference_writes == 2 && desktop.default_writes.size() == (host_write_rejected && !paired ? 2u : 1u),
          "cleanup must promote the verified host before restoring the preferred output");
  } else if (restore_delay || late_ack || worker_signal || clear || restore_write_failure) {
    const bool newer = scenario.ends_with("-new") || scenario.ends_with("-immediate") || scenario.ends_with("-changed");
    const std::string expected = newer ? "headset" : untrackable_clear ? "controller" :
      unapplied || scenario.ends_with("-unknown") || scenario.ends_with("-disconnected") ? streaming_sink : hdmi;
    check(desktop.effective == expected, "terminal cleanup did not preserve the expected effective output");
    if (desktop.pipewire && !untrackable_clear) {
      check(desktop.preference == expected, "terminal cleanup did not preserve the expected configured preference");
    }
    if (untrackable_clear) {
      check(desktop.default_writes == std::vector<std::string> {"@NONE@"} && desktop.preference_writes == 0 &&
            desktop.preference == (newer ? "headset" : ""),
            "a clear without preference metadata must leave the automatic policy or a newer selection in place");
    } else if (restore_write_failure) {
      check(desktop.preference_writes == 1 && desktop.default_writes.size() == (expected == hdmi ? 2u : 1u),
            "only a definite rejection with verified ownership may fall back to pactl");
    } else if (restore_delay) {
      const unsigned expected_reads = first_ownership_timeout ? 2 : 1;
      const auto budget = std::chrono::milliseconds {first_ownership_timeout ? 2800 :
        desktop.ownership_delay_ms == 1900 ? 2200 : 1800};
      check(desktop.ownership_reads == expected_reads && fixture_std::chrono::steady_clock::now() - cleanup_started <= budget,
            "ownership recovery must use the first usable reply within the cleanup budget");
      if (!desktop.pipewire) {
        check(desktop.default_writes.size() == (newer ? 1u : 2u),
              "a newer PulseAudio output must prevent a restorative write");
      }
    }
  } else if (transient_outage) {
    const bool newer = scenario.ends_with("-newer");
    check(desktop.preference == (newer ? "headset" : hdmi) && desktop.effective == desktop.preference,
          "restore must wait for metadata to recover and honor the current preference");
    check(desktop.preference_writes == (newer ? 0u : 1u),
          "restore must write only while it still owns the streaming route");
  } else if (scenario == "retry-double-owned-virtual") {
    check(desktop.effective == hdmi && desktop.preference == hdmi,
          "terminal cleanup must move audio off the persistent virtual sink");
  } else if (preexisting_virtual) {
    check(desktop.preference == surround_sink && desktop.effective == surround_sink,
          "cleanup must restore a pre-existing virtual preference");
  } else if (stale_virtual || stale_auto_null) {
    check(desktop.preference == hdmi && desktop.effective == hdmi,
          "cleanup must restore HDMI instead of the temporary virtual sink");
  } else if (desktop.older_broker) {
    check(desktop.effective == hdmi && desktop.default_writes.size() == 2 && desktop.preference_writes == 0,
          "older brokers must still restore the effective host output");
  } else if (scenario == "pulse" || scenario.starts_with("retry-owned") || scenario.starts_with("retry-double-owned") ||
             scenario.starts_with("numeric-owned") || scenario.starts_with("numeric-inventory") ||
             scenario == "numeric-delay" || (slow_short_inventory && !numeric_missing) || (numeric_noinfo && !numeric_unverified && !numeric_new) ||
             scenario.starts_with("lost-ack-applied") || scenario.starts_with("lost-ack-deferred-applied")) {
    check(desktop.effective == hdmi, "terminal cleanup lost the available HDMI output");
  } else if (scenario == "pulse-new-output") {
    check(desktop.effective == "headset", "restore overwrote a newer PulseAudio output");
  } else if (numeric_reused) {
    check(desktop.default_writes == std::vector<std::string> {"headset"} && desktop.effective == hdmi,
          "a newly reused index must never receive the assignment");
  } else if (numeric_missing) {
    check(desktop.default_writes.empty() && desktop.preference_writes == 0,
          "an absent index must not change the output");
  } else if (numeric_unverified) {
    check(desktop.effective == hdmi && desktop.default_writes.empty() && desktop.preference_writes == 0,
          "an unreadable index must not cause a routing change that cannot be restored");
  } else if (numeric_new) {
    check(desktop.effective == "other-speaker" && desktop.default_writes.size() == 1 && desktop.preference_writes == 0,
          "restore overwrote a newer output after numeric assignment");
  } else if (scenario == "retry-unavailable" || scenario == "retry-timeout" || scenario == "assignment-failed" || unapplied ||
             scenario == "lost-ack-deferred-unavailable") {
    check(desktop.default_writes.size() == 1 && desktop.preference_writes == 0,
          "unconfirmed ownership must not cause a restorative write");
  } else {
    return 2;
  }

  check(assignment_result == (numeric_unverified ? audio_control_t::retry_sink_discovery : expects_assignment ? 0 : -1),
        "unexpected sink assignment result");
  if (scenario.starts_with("retry-")) {
    const unsigned expected_reads = scenario.starts_with("retry-double-") ? 3 : 2;
    const auto budget = std::chrono::milliseconds {900};
    check(scenario == "retry-unavailable" || scenario == "retry-timeout" ?
            desktop.ownership_reads >= 3 && fixture_std::chrono::steady_clock::now() - cleanup_started <= std::chrono::milliseconds {6350} :
            desktop.ownership_reads == expected_reads && fixture_std::chrono::steady_clock::now() - cleanup_started <= budget,
          "ownership recovery must remain bounded");
  }
  if (snapshot_fault) {
    const bool server_fault = desktop.startup_fault == "audio-server-info";
    check(desktop.server_reads == (server_fault ? 2u : 1u) && desktop.preference_reads == (server_fault ? 1u : 2u),
          "each unavailable snapshot observation must be retried once");
  } else if (!numeric_unverified && (desktop.older_broker || !desktop.pipewire)) {
    check(desktop.server_reads == (desktop.older_broker ? 2u : 1u) && desktop.preference_reads == (desktop.older_broker ? 2u : 0u),
          "native or unsupported servers must use effective-default routing");
  } else if (scenario == "automatic") {
    check(desktop.preference_reads == 1, "an observed empty preference must not be retried");
  }
  if (deferred_ack) {
    if (scenario == "lost-ack-deferred-unavailable" || scenario.ends_with("-outage")) {
      check(desktop.ownership_reads > 4 && fixture_std::chrono::steady_clock::now() - cleanup_started <
              std::chrono::seconds {10}, "terminal reads must retry transient outages within the deadline");
    } else {
      check(desktop.ownership_reads == 3, "terminal cleanup must re-observe an unconfirmed route");
    }
  }
  if (scenario.starts_with("numeric-inventory") || scenario == "numeric-delay") {
    check(desktop.inventory_reads == 2, "expected one fresh inventory query after failure");
  } else if (slow_short_inventory) {
    check(desktop.inventory_reads == (numeric_missing ? 3u : 2u) && desktop.targeted_index_reads == (numeric_missing ? 1u : 0u),
          "only an omitted index needs a targeted lookup after short inventory");
  } else if (scenario == "numeric-missing") {
    check(desktop.inventory_reads == 2 && desktop.targeted_index_reads == 1, "check short, targeted and detailed inventory once each for an omitted index");
  }
  if (lost_ack) {
    check(std::count(desktop.default_writes.begin(), desktop.default_writes.end(), streaming_sink) == 1,
          "a lost acknowledgement must not repeat the assignment");
  }
  if (numeric && expects_assignment && !numeric_unverified) {
    check(desktop.default_writes.front() == "headset", "assignment must use the resolved sink name");
  }
  if (desktop.numeric_details_unavailable) {
    check(desktop.targeted_index_reads == 1, "resolve the index before assigning and never look it up again");
  }
  if (older_numeric_lookup) {
    check(desktop.inventory_reads == 3 && desktop.targeted_index_reads == 0,
          "a slow detailed list must resolve the sink on an older broker");
  }
}
