/**
 * @file src/platform/linux/audio.cpp
 * @brief Definitions for audio control on Linux.
 */
// standard includes
#include <algorithm>
#include <bitset>
#include <charconv>
#include <optional>
#include <regex>
#include <sstream>
#include <thread>
#include <utility>

// lib includes
#include <gio/gio.h>
#include <nlohmann/json.hpp>
#include <pulse/error.h>
#include <pulse/pulseaudio.h>
#include <pulse/simple.h>

// local includes
#include "packaging/linux/vibepollo-session-protocol.h"
#include "src/config.h"
#include "src/logging.h"
#include "src/shutdown_phase.h"
#include "src/platform/common.h"
#include "audio_sink_status.h"
#include "display_helper_process.h"
#include "src/thread_safe.h"

namespace platf {
  using namespace std::literals;

  constexpr pa_channel_position_t position_mapping[] {
    PA_CHANNEL_POSITION_FRONT_LEFT,
    PA_CHANNEL_POSITION_FRONT_RIGHT,
    PA_CHANNEL_POSITION_FRONT_CENTER,
    PA_CHANNEL_POSITION_LFE,
    PA_CHANNEL_POSITION_REAR_LEFT,
    PA_CHANNEL_POSITION_REAR_RIGHT,
    PA_CHANNEL_POSITION_SIDE_LEFT,
    PA_CHANNEL_POSITION_SIDE_RIGHT,
  };

  std::string to_string(const char *name, const std::uint8_t *mapping, int channels) {
    std::stringstream ss;

    ss << "rate=48000 sink_name="sv << name << " format=float channels="sv << channels << " channel_map="sv;
    std::for_each_n(mapping, channels - 1, [&ss](std::uint8_t pos) {
      ss << pa_channel_position_to_string(position_mapping[pos]) << ',';
    });

    ss << pa_channel_position_to_string(position_mapping[mapping[channels - 1]]);

    ss << " sink_properties=device.description="sv << name;
    auto result = ss.str();

    BOOST_LOG(debug) << "null-sink args: "sv << result;
    return result;
  }

  struct mic_attr_t: public mic_t {
    util::safe_ptr<pa_simple, pa_simple_free> mic;

    capture_e sample(std::vector<float> &sample_buf) override {
      auto sample_size = sample_buf.size();

      auto buf = sample_buf.data();
      int status;
      if (pa_simple_read(mic.get(), buf, sample_size * sizeof(float), &status)) {
        BOOST_LOG(error) << "pa_simple_read() failed: "sv << pa_strerror(status);

        return capture_e::error;
      }

      return capture_e::ok;
    }
  };

  namespace {
    constexpr auto session_exec_path = "/usr/libexec/vibeshine/vibepollo-session-exec";

    void warn_silent_capture_sink(const std::string &sink, bool muted, bool zero_volume) {
      if (muted || zero_volume) {
        BOOST_LOG(warning) << "Audio capture sink [" << sink << "] is "
                           << (muted ? "muted" : "at zero volume")
                           << "; the stream may be silent. Check this output in the desktop audio settings."
                              " Its mute and volume settings have been preserved.";
      }
    }

    struct session_command_result_t {
      bool success {false};
      bool completion_unknown {false};
      bool timed_out {false};
      std::string stdout_text;
      std::string stderr_text;
    };

    std::string trim_session_output(std::string value) {
      const auto first = value.find_first_not_of(" \t\r\n");
      if (first == std::string::npos) {
        return {};
      }
      const auto last = value.find_last_not_of(" \t\r\n");
      return value.substr(first, last - first + 1);
    }

    GSubprocess *spawn_session_command(const std::vector<std::string> &command, GError **error) {
      std::vector<const gchar *> argv;
      argv.reserve(command.size() + 2);
      argv.push_back(session_exec_path);
      for (const auto &argument : command) {
        argv.push_back(argument.c_str());
      }
      argv.push_back(nullptr);

      return g_subprocess_newv(
        argv.data(),
        static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE),
        error
      );
    }

    session_command_result_t run_session_command(const std::vector<std::string> &command,
                                                  std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt) {
      session_command_result_t result;
      if (deadline && std::chrono::steady_clock::now() >= *deadline) {
        result.timed_out = true;
        return result;
      }
      GError *error = nullptr;
      auto *process = spawn_session_command(command, &error);
      if (!process) {
        if (error) {
          result.stderr_text = error->message;
          g_error_free(error);
        }
        return result;
      }
      if (deadline) {
        auto reply = linux_private_display::helper_process::communicate_until(process, *deadline, true);
        g_object_unref(process);
        return {reply.success, reply.completion_unknown, reply.timed_out,
                std::move(reply.stdout_text), std::move(reply.stderr_text)};
      }

      gchar *stdout_text = nullptr;
      gchar *stderr_text = nullptr;
      const auto communicated = g_subprocess_communicate_utf8(
        process, nullptr, nullptr, &stdout_text, &stderr_text, &error
      );
      if (stdout_text) {
        result.stdout_text = stdout_text;
        g_free(stdout_text);
      }
      if (stderr_text) {
        result.stderr_text = stderr_text;
        g_free(stderr_text);
      }
      if (!communicated && error) {
        if (!result.stderr_text.empty()) {
          result.stderr_text += ": ";
        }
        result.stderr_text += error->message;
        g_error_free(error);
      }
      result.success = communicated && g_subprocess_get_successful(process);
      result.completion_unknown = !communicated || !g_subprocess_get_if_exited(process) ||
        g_subprocess_get_exit_status(process) == VIBEPOLLO_SESSION_COMPLETION_UNKNOWN;
      g_object_unref(process);
      return result;
    }

    auto query_session_audio(const std::vector<std::string> &command, std::chrono::steady_clock::time_point deadline) {
      auto arguments = command;
      arguments.insert(arguments.begin(), session_exec_path);
      return audio_sink_status::query_until(arguments, deadline);
    }

    constexpr auto session_routing_first_attempt = std::chrono::milliseconds {300};
    constexpr auto session_routing_retry = std::chrono::milliseconds {600};
    constexpr auto session_inventory_final_attempt = std::chrono::milliseconds {1200};
    // Include the broker's relay delay for both pactl and metadata workers.
    constexpr auto session_relay_interval = std::chrono::milliseconds {200};
    constexpr auto session_operation_budget = std::chrono::seconds {2} + session_relay_interval;
    constexpr auto session_index_resolution_budget =
      session_routing_first_attempt + session_inventory_final_attempt + 2 * session_operation_budget;
    constexpr auto session_observation_budget = session_operation_budget + session_routing_retry;
    // Keep two broker poll intervals in the observation window for a retry.
    constexpr auto session_first_observation_budget = session_observation_budget - 2 * session_relay_interval;
    constexpr auto session_ownership_retry_interval = std::chrono::milliseconds {50};
    // Normal teardown has its own bound. During host shutdown earlier
    // services may have used most of the process watchdog already.
    constexpr auto session_cleanup_budget = std::chrono::milliseconds {10750};

    auto session_shutdown_limit() {
      return shutdown_phase::watchdog_deadline.load(std::memory_order_acquire) - std::chrono::milliseconds {500};
    }

    auto session_routing_deadline(bool retry = false) {
      // The broker can poll for another 200 ms after draining a worker's output.
      return std::chrono::steady_clock::now() + (retry ? session_routing_retry : session_routing_first_attempt);
    }

    std::optional<std::string> parse_session_preference(const auto &result) {
      std::istringstream lines {result.stdout_text};
      std::string line;
      if (!result.success || !std::getline(lines, line) || !line.starts_with("Found \"default\" metadata ")) {
        return std::nullopt;
      }
      if (!std::getline(lines, line)) {
        // The metadata object exists and has no configured audio sink.
        return std::string {};
      }

      // Accept the single-name value emitted by PipeWire and WirePlumber,
      // using the same sink-name alphabet as the broker.
      static const std::regex entry {
        R"pw(^update: id:0 key:'default\.configured\.audio\.sink' value:'\{\s*"name"\s*:\s*"([A-Za-z0-9_.@-]{1,127})"\s*\}' type:'Spa:String:JSON'$)pw"
      };
      std::smatch match;
      if (!std::regex_match(line, match, entry)) {
        return std::nullopt;
      }
      return match.str(1);
    }

    std::optional<std::string> configured_session_sink(std::chrono::steady_clock::time_point deadline) {
      return parse_session_preference(query_session_audio({"audio-default-preference"}, deadline));
    }

    std::optional<std::string> observe_session_sink(bool configured, std::chrono::steady_clock::time_point deadline) {
      if (configured) {
        return configured_session_sink(deadline);
      }
      const auto result = query_session_audio({"audio-get-default"}, deadline);
      if (result.success) {
        auto sink = trim_session_output(result.stdout_text);
        if (!sink.empty()) {
          return sink;
        }
      }
      return std::nullopt;
    }

    std::optional<std::string> current_session_sink(
      bool configured, bool confirmed_assignment = false,
      std::chrono::steady_clock::time_point limit = std::chrono::steady_clock::time_point::max()
    ) {
      const auto now = std::chrono::steady_clock::now();
      auto deadline = std::min(limit, now + session_first_observation_budget);
      const auto retry_deadline = std::min(limit, now + session_observation_budget);
      for (int attempt = 0; std::chrono::steady_clock::now() < deadline; ++attempt) {
        if (auto sink = observe_session_sink(configured, deadline)) {
          return sink;
        }
        if (!confirmed_assignment && attempt == 1) {
          break;
        }
        const auto now = std::chrono::steady_clock::now();
        if (confirmed_assignment && now < deadline) {
          std::this_thread::sleep_until(std::min(now + session_ownership_retry_interval, retry_deadline));
        }
        deadline = retry_deadline;
      }
      return std::nullopt;
    }

    bool session_inventory_contains(const std::string &inventory, const std::string &sink) {
      std::istringstream lines {inventory};
      for (std::string line; std::getline(lines, line);) {
        const auto first_tab = line.find('\t');
        const auto second_tab = first_tab == std::string::npos ? std::string::npos : line.find('\t', first_tab + 1);
        if (first_tab != std::string::npos && second_tab != std::string::npos &&
            line.substr(first_tab + 1, second_tab - first_tab - 1) == sink) {
          return true;
        }
      }
      return false;
    }

    enum class sink_route_e {
      absent,
      available,
      unavailable,
      unknown,
    };

    sink_route_e port_availability(const nlohmann::json &port) {
      if (port.contains("availability") && port["availability"].is_string()) {
        const auto &availability = port["availability"];
        if (availability == "not available") {
          return sink_route_e::unavailable;
        }
        // WirePlumber can select a route whose availability is explicitly unknown.
        if (availability == "available" || availability == "availability unknown") {
          return sink_route_e::available;
        }
      }
      return sink_route_e::unknown;
    }

    sink_route_e active_sink_route(const nlohmann::json &entry) {
      if (!entry.contains("active_port") || !entry.contains("ports") || !entry["ports"].is_array()) {
        return sink_route_e::unknown;
      }
      const auto &active = entry["active_port"];
      const auto &ports = entry["ports"];
      if (active.is_null()) {
        if (ports.empty()) {
          // Virtual sinks can be selected without a device port.
          return sink_route_e::available;
        }
        // Without a current route, WirePlumber considers the enumerated routes.
        bool selectable = false;
        for (const auto &port : ports) {
          if (!port.is_object() || !port.contains("name") || !port["name"].is_string() || port["name"] == "") {
            return sink_route_e::unknown;
          }
          const auto availability = port_availability(port);
          if (availability == sink_route_e::unknown) {
            return sink_route_e::unknown;
          }
          selectable = selectable || availability == sink_route_e::available;
        }
        return selectable ? sink_route_e::available : sink_route_e::unavailable;
      }
      if (!active.is_string()) {
        return sink_route_e::unknown;
      }
      for (const auto &port : ports) {
        if (port.is_object() && port.contains("name") && port["name"].is_string() && port["name"] == active) {
          return port_availability(port);
        }
      }
      return sink_route_e::unknown;
    }

    sink_route_e session_sink_route(const nlohmann::json &inventory, const std::string &sink) {
      if (!inventory.is_array()) {
        return sink_route_e::unknown;
      }
      for (const auto &entry : inventory) {
        if (!entry.is_object() || !entry.contains("name") || !entry["name"].is_string()) {
          return sink_route_e::unknown;
        }
        if (entry["name"] == sink) {
          return active_sink_route(entry);
        }
      }
      return sink_route_e::absent;
    }

    nlohmann::json session_sink_inventory(std::chrono::steady_clock::time_point limit) {
      // Let a slow inventory complete once, instead of spending two short
      // timeouts before issuing the identical request a third time.
      for (const auto budget : {session_operation_budget, session_routing_first_attempt, session_routing_retry}) {
        const auto deadline = std::chrono::steady_clock::now() + budget;
        const auto result = query_session_audio({"audio-list-sinks", "details"}, std::min(deadline, limit));
        if (result.success) {
          return nlohmann::json::parse(result.stdout_text, nullptr, false);
        }
      }
      return {};
    }

    struct session_sink_info_t {
      std::string name;
      bool available;
    };

    std::optional<session_sink_info_t> query_session_sink_info(const std::string &kind, const std::string &selector,
                                                              std::chrono::steady_clock::time_point deadline) {
      const auto result = query_session_audio({"audio-sink-info", kind, selector}, deadline);
      if (!result.success) {
        return std::nullopt;
      }
      std::istringstream lines {result.stdout_text};
      std::string name, route, extra;
      if (!std::getline(lines, name) || name.empty() || !std::getline(lines, route) || std::getline(lines, extra)) {
        return std::nullopt;
      }
      return session_sink_info_t {std::move(name), route == "available"};
    }

    bool session_host_route_available(const std::string &sink, std::chrono::steady_clock::time_point until) {
      // Resolve just the host first. A slow bulk inventory must not crowd
      // out the ownership check and the write that returns audio to the host.
      const auto now = std::chrono::steady_clock::now();
      const auto targeted = std::min(until, now + session_operation_budget);
      const auto info = query_session_sink_info("name", sink, targeted);
      if (info && info->name == sink) {
        return info->available;
      }
      return std::chrono::steady_clock::now() < until &&
             session_sink_route(session_sink_inventory(until), sink) == sink_route_e::available;
    }

    std::optional<std::string> resolve_session_sink(const std::string &sink, bool &unavailable) {
      std::uint32_t index {};
      const auto end = sink.data() + sink.size();
      const auto parsed = std::from_chars(sink.data(), end, index);
      if (parsed.ptr != end || parsed.ec == std::errc::invalid_argument) {
        return sink;
      }
      if (parsed.ec != std::errc {} || index == PA_INVALID_INDEX) {
        return std::nullopt;
      }

      // Allow longer individual reads without extending the total startup
      // budget when several broker queries time out in succession.
      const auto deadline = std::chrono::steady_clock::now() + session_index_resolution_budget;
      auto inventory = query_session_audio({"audio-list-sinks"}, session_routing_deadline());
      if (!inventory.success) {
        inventory = query_session_audio({"audio-list-sinks"}, std::chrono::steady_clock::now() + session_inventory_final_attempt);
      }
      bool saw_details = false;
      const auto detailed_name = [&]() -> std::optional<std::string> {
        // Resolve to a name before writing if the broker can still return a
        // detailed list. A later index-to-name lookup could see a reused index.
        const auto details = query_session_audio(
          {"audio-list-sinks", "details"}, std::min(deadline, std::chrono::steady_clock::now() + session_operation_budget)
        );
        saw_details = details.success;
        if (saw_details) {
          const auto sinks = nlohmann::json::parse(details.stdout_text, nullptr, false);
          if (sinks.is_array()) {
            for (const auto &entry : sinks) {
              if (entry.contains("index") && entry["index"].is_number_unsigned() &&
                  entry["index"].get<std::uint64_t>() == index &&
                  entry.contains("name") && entry["name"].is_string()) {
                auto name = entry["name"].get<std::string>();
                return name.find_first_not_of("0123456789") == std::string::npos ?
                  std::nullopt : std::optional<std::string> {std::move(name)};
              }
            }
          }
        }
        return std::nullopt;
      };
      if (!inventory.success) {
        if (auto name = detailed_name()) {
          return name;
        }
        // A detailed list can also predate the requested device.
        // Query by index before assigning by name. After the write the
        // index could already refer to a different sink.
        if (auto info = query_session_sink_info(
              "index", std::to_string(index), std::min(deadline, std::chrono::steady_clock::now() + session_operation_budget)
            );
            info && info->name.find_first_not_of("0123456789") != std::string::npos) {
          return std::move(info->name);
        }
        if (saw_details) {
          return std::nullopt;
        }
        // A broker restart can reject every command immediately. Retry only
        // discovery within the original budget, never a submitted assignment.
        for (auto pause = session_ownership_retry_interval; !inventory.success; pause = std::min(2 * pause, session_routing_retry)) {
          const auto retry_at = std::chrono::steady_clock::now() + pause;
          if (retry_at >= deadline) {
            break;
          }
          std::this_thread::sleep_until(retry_at);
          inventory = query_session_audio({"audio-list-sinks"}, std::min(deadline, session_routing_deadline(true)));
        }
        if (!inventory.success) {
          unavailable = true;
          return std::nullopt;
        }
      }
      const auto prefix = std::to_string(index) + '\t';
      std::istringstream lines {inventory.stdout_text};
      for (std::string line; std::getline(lines, line);) {
        if (line.starts_with(prefix)) {
          const auto name_end = line.find('\t', prefix.size());
          if (name_end != std::string::npos && name_end != prefix.size()) {
            auto name = line.substr(prefix.size(), name_end - prefix.size());
            if (name.find_first_not_of("0123456789") != std::string::npos) {
              return name;
            }
          }
        }
      }
      // A successfully enumerated list can predate a newly attached sink.
      // Confirm the index before assigning by name, never after dispatch.
      if (auto info = query_session_sink_info("index", std::to_string(index), std::min(deadline, std::chrono::steady_clock::now() + session_operation_budget));
          info && info->name.find_first_not_of("0123456789") != std::string::npos) {
        return std::move(info->name);
      }
      // A stale short list and a missing targeted helper still leave
      // the detailed inventory. No mutation has been submitted yet.
      auto resolved = detailed_name();
      unavailable = !saw_details;
      return resolved;
    }

    std::optional<std::string> session_channel_mapping(const std::uint8_t *mapping, const int channels) {
      if (!mapping || channels <= 0 || channels > static_cast<int>(std::size(position_mapping))) {
        return std::nullopt;
      }
      std::string serialized;
      for (int index = 0; index < channels; ++index) {
        if (mapping[index] >= channels || mapping[index] >= std::size(position_mapping)) {
          return std::nullopt;
        }
        if (index) {
          serialized.push_back(',');
        }
        serialized += std::to_string(mapping[index]);
      }
      return serialized;
    }

    class session_mic_t final: public mic_t {
    public:
      explicit session_mic_t(GSubprocess *process):
          process_ {process},
          output_ {g_subprocess_get_stdout_pipe(process)} {
        g_object_ref(output_);
      }

      capture_e sample(std::vector<float> &sample_buffer) override {
        gsize bytes_read = 0;
        GError *glib_error = nullptr;
        const auto bytes = sample_buffer.size() * sizeof(float);
        const auto success = g_input_stream_read_all(
          output_, sample_buffer.data(), bytes, &bytes_read, nullptr, &glib_error
        );
        if (!success || bytes_read != bytes) {
          BOOST_LOG(error) << "Session audio capture ended"
                           << (glib_error ? std::string {": "} + glib_error->message : std::string {});
          if (glib_error) {
            g_error_free(glib_error);
          }
          return capture_e::error;
        }
        return capture_e::ok;
      }

      ~session_mic_t() override {
        g_input_stream_close(output_, nullptr, nullptr);
        g_object_unref(output_);
        g_subprocess_force_exit(process_);
        g_subprocess_wait(process_, nullptr, nullptr);
        g_object_unref(process_);
      }

    private:
      GSubprocess *process_;
      GInputStream *output_;
    };

    class session_audio_control_t final: public audio_control_t {
    public:
      bool defer_capture_release_until_join() const override { return true; }

      int set_sink(const std::string &sink) override {
        auto request = sink;
        return set_sink_when(request, [] { return true; });
      }

      int set_sink_when(std::string &sink, const std::function<bool()> &claim) override {
        const auto snapshot_limit = std::chrono::steady_clock::now() + std::chrono::milliseconds {9250};
        bool unavailable = false;
        auto target = resolve_session_sink(sink, unavailable);
        if (unavailable) {
          return retry_sink_discovery;
        }
        if (!target) {
          BOOST_LOG(error) << "Couldn't resolve session audio sink index [" << sink << "]";
          return -1;
        }

        // A disconnect drops the request. A retry on this same connection
        // must not resolve a reused numeric index to another device.
        sink = *target;
        const bool placeholder = host_sink_.empty() || host_sink_ == "auto_null";
        // When identification left no usable preference, give metadata
        // its own turn on the next read-only attempt. Alternate so a native
        // server can still identify itself after a broker outage.
        const auto probe = std::exchange(next_snapshot_probe_, snapshot_probe_e::server_first);
        const bool preference_turn = probe != snapshot_probe_e::server_first;
        bool needs_preference = preference_turn;
        // Server identification and metadata can each fit within one
        // discovery attempt without fitting together. Carry a successful
        // PipeWire identification through one retry on the same control.
        bool identified = std::exchange(identified_pipewire_, false);
        bool legacy = false;
        const bool identify_first = probe == snapshot_probe_e::recovered_server && !identified &&
                                    !placeholder && owns_null_sink(*target);
        const auto pipewire = [](const auto &server) {
          return server.stdout_text.find("\nServer Name: PulseAudio (on PipeWire ") != std::string::npos;
        };
        if (!preference_turn) {
          auto server = query_session_audio({"audio-server-info"}, snapshot_limit);
          if (!server.success) {
            server = query_session_audio({"audio-server-info"}, snapshot_limit);
          }
          identified = server.success;
          needs_preference = !identified || pipewire(server);
          // Only an explicit rejection identifies a broker that predates
          // audio-server-info.
          legacy = !server.success &&
            server.stderr_text.starts_with("vibepollo-session-broker: rejected request 'audio-server-info' (argc=2, role=");
        }
        std::optional<std::string> preference;
        if (needs_preference) {
          // A recovered native server and an unrelated metadata graph
          // can both be slow. Start both reads on the same bounded turn,
          // so neither consumes the other's identification window.
          auto *metadata = identify_first ? spawn_session_command({"audio-default-preference"}, nullptr) : nullptr;
          if (metadata) {
            // A timeout on the first turn may have prevented even the
            // second probe from starting. Retry a failed probe while
            // the metadata read is in flight.
            const auto probe_until = snapshot_limit - session_routing_first_attempt;
            for (int attempt = 0; !identified && attempt < 2; ++attempt) {
              const auto server = query_session_audio({"audio-server-info"}, probe_until);
              identified = server.success;
              needs_preference = !identified || pipewire(server);
            }
            preference = parse_session_preference(
              linux_private_display::helper_process::communicate_until(metadata, snapshot_limit, true));
            g_object_unref(metadata);
          } else {
            preference = configured_session_sink(snapshot_limit);
          }
          if (needs_preference && !preference) {
            preference = configured_session_sink(snapshot_limit);
          }
          // A native PulseAudio server and an unrelated PipeWire graph
          // can coexist. Identify the setter before trusting metadata for
          // a live output or accepting the current monitor on retry.
          // Give recovered native routing a chance to identify itself.
          // With a sustained outage an owned monitor can still start
          // after the independent metadata attempt.
          const bool owned_monitor = preference_turn && owns_null_sink(*target) &&
                                     preference && *preference != *target;
          if (!identified && !legacy && (preference_turn || preference) &&
              (owned_monitor || !(placeholder && preference)) && std::chrono::steady_clock::now() < snapshot_limit) {
            const auto server = query_session_audio({"audio-server-info"}, snapshot_limit);
            identified = server.success;
            needs_preference = !identified || pipewire(server);
          }
          if (!needs_preference || legacy || (!identified && !placeholder && !owned_monitor)) {
            preference.reset();
          }
          if (needs_preference && !preference && (placeholder || !legacy)) {
            if (!preference_turn) {
              next_snapshot_probe_ = snapshot_probe_e::recovered_server;
            } else if (identify_first && std::chrono::steady_clock::now() >= snapshot_limit) {
              // Give slow metadata a full turn if the early server probe
              // and preference read did not fit together.
              next_snapshot_probe_ = snapshot_probe_e::preference_first;
            }
            identified_pipewire_ = next_snapshot_probe_ != snapshot_probe_e::server_first && identified;
            // A real fallback can hide HDMI too. Retry before changing any
            // preference. If metadata stays unavailable while a real host
            // returns, capture its live monitor without claiming a write.
            if (std::exchange(discovery_pending_, true) && !owns_null_sink(*target)) {
              auto active = observe_session_sink(false, std::min(snapshot_limit, std::chrono::steady_clock::now() + session_operation_budget));
              if (active && *active != "auto_null" && !owns_null_sink(*active)) {
                return host_monitor_available;
              }
            }
            return retry_sink_discovery;
          }
        }

        const bool clearing = *target == "@NONE@";
        if (!claim()) {
          return 0;
        }
        // Disconnect can start the ten-second join as the broker receives
        // this command. Bound the write and both observations together.
        const auto dispatched = std::chrono::steady_clock::now();
        const auto reconciliation_limit = dispatched + std::chrono::milliseconds {9250};
        const auto result = write_default_sink(*target, dispatched + std::chrono::milliseconds {8900});
        if (clearing && !preference) {
          // Honor automatic routing. Without preference metadata, the
          // effective default cannot distinguish policy from a newer choice.
          return result.success ? 0 : -1;
        }
        auto expected = clearing ? std::string {} : std::move(*target);
        if (!result.success && !result.completion_unknown) {
          return -1;
        }
        bool confirmed = result.success;
        if (result.completion_unknown) {
          const bool configured = preference.has_value();
          auto current = current_session_sink(configured, false, reconciliation_limit);
          // A worker can lose its reply while the audio server is still
          // processing its request. Sample through a short settling window
          // rather than treating two immediate old replies as conclusive.
          // A different selection ends the probe. Never replay the write or
          // claim a matching sink chosen later after a stable old response.
          const auto until = std::min(reconciliation_limit, session_routing_deadline(true));
          while (current && *current != expected && *current == preference.value_or(host_sink_)) {
            const auto next = std::chrono::steady_clock::now() + session_ownership_retry_interval;
            if (next >= until) {
              break;
            }
            std::this_thread::sleep_until(next);
            auto sample = observe_session_sink(configured, until);
            // A probe clipped by the local cutoff adds no evidence. A
            // failure before the cutoff leaves completion genuinely unknown.
            if (!sample && std::chrono::steady_clock::now() >= until) {
              break;
            }
            current = std::move(sample);
          }
          if (current && *current != expected) {
            return -1;
          }
          // Keep the snapshot for terminal cleanup if the broker is still
          // unreachable. The assignment itself remains unconfirmed.
          confirmed = current.has_value();
        }
        configured_before_ = std::move(preference);
        restore_if_current_ = std::move(expected);
        assignment_confirmed_ = confirmed;
        return confirmed ? 0 : -1;
      }

      int restore_sink(const std::string &sink) override {
        if (!restore_if_current_) {
          return 0;
        }
        const auto cleanup_started = std::chrono::steady_clock::now();
        cleanup_limit_ = std::min(session_shutdown_limit(), cleanup_started + session_cleanup_budget);
        // Leave a short unload window on a stalled ownership read.
        // Reserve a full operation only for optional additional retries.
        const auto removal_reserve = has_owned_modules() ? session_operation_budget : std::chrono::milliseconds {};
        auto limit = cleanup_limit_;
        // PulseAudio and older brokers only expose the effective default.
        auto original = configured_before_.value_or(sink);
        const bool can_restore_host = !host_sink_.empty() && host_sink_ != "auto_null" && !owns_null_sink(sink);
        if (configured_before_ && (original == "auto_null" || owns_null_sink(original))) {
          // A placeholder or a virtual sink we recreated is a stale preference.
          original = can_restore_host ? sink : std::string {};
        }
        if (original == *restore_if_current_ || (!configured_before_ && (sink.empty() || sink == "auto_null"))) {
          return 0;
        }
        std::optional<std::string> current;
        auto reading_started = std::chrono::steady_clock::now();
        bool restore_host_first = false;
        bool tight_inventory = false;
        const bool persistent = !restore_if_current_->empty() && !owns_null_sink(*restore_if_current_);
        bool original_available = false;
        if (configured_before_ && can_restore_host && !original.empty() && original != sink &&
            sink != *restore_if_current_ && session_shutdown_limit() - cleanup_started > 3 * session_operation_budget) {
          cleanup_limit_ = std::min(session_shutdown_limit(), cleanup_started + 6 * session_operation_budget);
          limit = cleanup_limit_;
          if (persistent && cleanup_limit_ - cleanup_started < 5 * session_operation_budget) {
            // Check the installed helper alongside the inventory. A query-only
            // build must never spend a write slot rejecting the paired request.
            auto *support = spawn_session_command({"audio-restore-supported"}, nullptr);
            const auto reply = run_session_command({"audio-list-sinks", "details"}, cleanup_started + session_operation_budget);
            const auto inventory = reply.success ? nlohmann::json::parse(reply.stdout_text, nullptr, false) : nlohmann::json {};
            const auto route = session_sink_route(inventory, sink);
            original_available = session_sink_route(inventory, original) == sink_route_e::available;
            restore_host_first = route == sink_route_e::available;
            const auto lookup_limit = cleanup_limit_ - 2 * session_operation_budget;
            if (route == sink_route_e::unknown && std::chrono::steady_clock::now() < lookup_limit) {
              const auto info = query_session_sink_info("name", sink, lookup_limit);
              restore_host_first = info && info->name == sink && info->available;
            }
            // The streaming target survives removal of our virtual sinks.
            begin_removal();
            tight_inventory = !original_available;

            // The query-only path must not serialize capability discovery
            // and ownership. Start the ownership read *after* inventory so
            // that a newer selection during enumeration always wins.
            bool paired_available = false;
            if (support) {
              const bool candidate = restore_host_first && !original_available;
              reading_started = std::chrono::steady_clock::now();
              auto *selection = candidate ? spawn_session_command({"audio-default-preference"}, nullptr) : nullptr;
              const auto until = candidate ? cleanup_started + session_observation_budget : reading_started;
              namespace helper = linux_private_display::helper_process;
              paired_available = helper::communicate_until(support, until, true).success;
              g_object_unref(support);
              if (selection) {
                // The paired worker must do its own check. Discard this
                // speculative read even when that worker later rejects.
                // A queued reply can predate a user switch during the
                // capability wait. Only reuse a still-pending observation.
                auto *pipe = g_subprocess_get_stdout_pipe(selection);
                const bool pending = !paired_available && G_IS_POLLABLE_INPUT_STREAM(pipe) &&
                  !g_pollable_input_stream_is_readable(G_POLLABLE_INPUT_STREAM(pipe));
                const auto deadline = pending ? std::min(limit, reading_started + session_first_observation_budget) :
                  std::chrono::steady_clock::now();
                const auto observed = helper::communicate_until(selection, deadline, true);
                g_object_unref(selection);
                if (pending) current = parse_session_preference(observed);
              }
            }
            if (restore_host_first && !original_available && paired_available) {
              // This worker observes ownership after inventory and checks
              // it again after HDMI promotion, on the same connection.
              // Share the remaining time across its stages.
              const auto cutoff = std::chrono::duration_cast<std::chrono::milliseconds>(limit.time_since_epoch()).count();
              const auto paired = run_session_command(
                {"audio-restore-preference", *restore_if_current_, sink, original, std::to_string(cutoff)}, limit);
              if (paired.success) {
                return 0;
              }
              if (paired.completion_unknown || paired.timed_out) {
                BOOST_LOG(warning) << "Could not confirm the final session audio preference";
                return -1;
              }
              // Only a confirmed rejection can fall back to a fresh
              // ownership check on the ordinary path.
            }
          } else {
            restore_host_first = session_host_route_available(sink, cleanup_limit_ - 3 * session_operation_budget);
          }
        }

        // A subprocess may sample the old selection well before it exits.
        // Always start the ownership read after the inventory is complete.
        // A stalled read must still leave one broker poll for the three
        // concurrent removals. A successful read can use that last poll
        // for a prompt write followed by removal under the same cutoff.
        const auto read_limit = has_owned_modules() && !removal_deadline_ ?
          limit - session_relay_interval : limit;
        if (!current) {
          reading_started = std::chrono::steady_clock::now();
          current = current_session_sink(configured_before_.has_value(), true, read_limit);
        }
        if (!current && configured_before_ && assignment_confirmed_) {
          // Reserve the write and removal budgets. A working effective
          // route alone cannot prove ownership of a hidden preference.
          // A persistent target survives unloading our virtual modules.
          // Overlap their removal with late metadata recovery in that case.
          if (!restore_if_current_->empty() && !owns_null_sink(*restore_if_current_)) {
            begin_removal();
            limit = cleanup_limit_;
          }
          const auto retry_limit = limit - session_operation_budget - (removal_deadline_ ? std::chrono::milliseconds {} : removal_reserve);
          while (!current && std::chrono::steady_clock::now() < retry_limit) {
            current = current_session_sink(true, true, retry_limit);
          }
        }
        if (!current) {
          BOOST_LOG(warning) << "Couldn't verify session audio routing before restore";
          return -1;
        }
        if (*current != *restore_if_current_) {
          return 0;
        }

        if (!configured_before_) {
          return write_default_sink(sink, cleanup_command_deadline(limit)).success ? 0 : -1;
        }

        cleanup_limit_ = std::min(cleanup_limit_, session_shutdown_limit());
        const auto now = std::chrono::steady_clock::now();
        // The optional promotion must leave room for verification and the
        // final preference write.
        const auto verify_budget = tight_inventory ? session_first_observation_budget : session_observation_budget;
        // With a query-only helper the first read measures the same
        // operation as the verification. Allow that latency plus one
        // broker poll when deciding whether promotion fits. Still reserve
        // both full writes and give verification all unused time below.
        const auto observed = std::chrono::ceil<std::chrono::milliseconds>(now - reading_started);
        const auto verify_reserve = tight_inventory ? std::min(verify_budget, observed + session_relay_interval) : verify_budget;
        if (restore_host_first && cleanup_limit_ - now < 2 * session_operation_budget + verify_reserve) {
          restore_host_first = false;
        }
        const auto &target = restore_host_first ? sink : original;
        auto restored = write_configured_sink(target, limit);
        // A promotion with an uncertain reply must still be observed.
        // Restoring the original preference is a distinct operation even
        // if that device has not yet returned. Never replay the promotion.
        if (restored.timed_out && !restored.completion_unknown) {
          return -1;
        }
        if (!restored.success && !restored.completion_unknown) {
          // Rejection is conclusive. Allow two lookups, revalidation
          // and a distinct setter, or a guarded promotion, verification
          // and final preference write. Reserve a separate slot to
          // remove virtual outputs. Never exceed the host deadline.
          cleanup_limit_ = std::min(session_shutdown_limit(),
                                    std::max(cleanup_limit_, std::chrono::steady_clock::now() + 5 * session_operation_budget));
          // If the streaming device survives removal, the cleanup jobs
          // can run concurrently with the remaining guarded operations.
          if (!restore_if_current_->empty() && !owns_null_sink(*restore_if_current_)) {
            begin_removal();
          }
          limit = cleanup_limit_;
          // A configured device can become available after an auto_null
          // snapshot. Verify that exact route, then recheck ownership.
          if (!target.empty() && !restore_host_first && !session_host_route_available(target, limit)) {
            return -1;
          }
          current = current_session_sink(true, true, limit);
          if (!current) {
            return -1;
          }
          if (current != restore_if_current_) {
            return 0;
          }
          restored = write_default_sink(target.empty() ? "@NONE@" : target, cleanup_command_deadline(limit));
        }
        if (!restore_host_first) {
          return restored.success ? 0 : -1;
        }

        // If both paths conclusively rejected the optional promotion,
        // the original preference still needs restoring. Recheck the
        // stream assignment instead of expecting the vanished speaker.
        const bool rejected = !restored.success && !restored.completion_unknown;
        const auto &expected = rejected ? *restore_if_current_ : sink;
        // Capture has ended. Once the host is restored, removal of our
        // virtual sinks can overlap the policy recheck and final write.
        // On an uncertain reply do not change the route under observation.
        if (restored.success) {
          begin_removal();
        }
        // A missing acknowledgement does not make two transient read
        // failures conclusive. Verify without repeating the promotion.
        // All remaining operations are required. Share one hard deadline
        // instead of reserving worst-case slots ahead of each read.
        const auto verify_until = tight_inventory
          ? std::min(cleanup_limit_ - session_operation_budget, std::chrono::steady_clock::now() + verify_budget)
          : std::min(cleanup_limit_, std::chrono::steady_clock::now() + verify_budget);
        do {
          current = current_session_sink(true, true, verify_until);
          if (rejected || restored.success || !current || *current != *restore_if_current_) {
            break;
          }
          // A reply can still show the previous streaming choice while
          // an unacknowledged promotion is settling. Observe, never replay.
          std::this_thread::sleep_until(std::min(verify_until, std::chrono::steady_clock::now() + session_ownership_retry_interval));
        } while (std::chrono::steady_clock::now() < verify_until);
        if (!current) {
          BOOST_LOG(warning) << "Couldn't verify session audio routing after restoring the host output";
          return -1;
        }
        if (*current != expected) {
          return restored.success || rejected ? 0 : -1;
        }
        begin_removal();
        const auto final_limit = std::min(cleanup_limit_, session_shutdown_limit());
        const auto final = write_configured_sink(original, final_limit);
        if (final.success) {
          return 0;
        }
        if (final.completion_unknown || final.timed_out) {
          return -1;
        }
        // A definite rejection permits one distinct conditional fallback.
        // Budget its two possible lookups, ownership check and setter
        // separately, still bounded by the actual shutdown watchdog.
        const auto fallback_limit = std::min(session_shutdown_limit(),
                                              std::chrono::steady_clock::now() + 4 * session_operation_budget);
        // Unload jobs are already in flight. Their responses can be
        // collected after the fallback without dispatching them again.
        removal_deadline_ = std::max(*removal_deadline_, fallback_limit);
        if (!session_host_route_available(original, fallback_limit)) {
          return -1;
        }
        current = current_session_sink(true, true, fallback_limit);
        if (!current) {
          return -1;
        }
        if (*current != expected) {
          return 0;
        }
        return write_default_sink(original, cleanup_command_deadline(fallback_limit)).success ? 0 : -1;
      }

      void reset_default_device(const std::string &sink) override {
        if (sink.empty()) {
          // The shared context skips restore_sink when it has no effective
          // default to pass. We can still restore a configured preference.
          restore_sink(sink);
        }
      }

      std::unique_ptr<mic_t> microphone(
        const std::uint8_t *mapping,
        int channels,
        std::uint32_t sample_rate,
        std::uint32_t frame_size,
        bool,
        bool
      ) override {
        const auto serialized_mapping = session_channel_mapping(mapping, channels);
        if (!serialized_mapping) {
          BOOST_LOG(error) << "Refusing invalid session audio channel mapping";
          return nullptr;
        }
        // Capture below uses @DEFAULT_MONITOR@ in the selected session. Read
        // that session's actual sink without changing the user's audio policy.
        audio_sink_status::inspect_session_capture(query_session_audio, warn_silent_capture_sink);
        std::vector<std::string> owned_argv {
          session_exec_path,
          "audio-capture",
          std::to_string(sample_rate),
          std::to_string(channels),
          std::to_string(frame_size),
          *serialized_mapping,
        };
        std::vector<const gchar *> argv;
        argv.reserve(owned_argv.size() + 1);
        for (const auto &argument : owned_argv) {
          argv.push_back(argument.c_str());
        }
        argv.push_back(nullptr);

        GError *glib_error = nullptr;
        auto *process = g_subprocess_newv(
          argv.data(),
          static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE),
          &glib_error
        );
        if (!process) {
          BOOST_LOG(error) << "Couldn't start session audio capture: "
                           << (glib_error ? glib_error->message : "unknown error");
          if (glib_error) {
            g_error_free(glib_error);
          }
          return nullptr;
        }
        return std::make_unique<session_mic_t>(process);
      }

      bool is_sink_available(const std::string &sink) override {
        const auto result = run_session_command({"audio-list-sinks"});
        return result.success && session_inventory_contains(result.stdout_text, sink);
      }

      std::optional<sink_t> sink_info() override {
        // An existing desktop catalog is also retained across reconnect.
        // Owning a module is independent of having sampled the route.
        const auto refresh_limit = std::exchange(catalog_initialized_, true)
          ? std::optional {std::min(session_shutdown_limit(), std::chrono::steady_clock::now() + std::chrono::milliseconds {9250})}
          : std::nullopt;
        nlohmann::json inventory;
        if (refresh_limit) {
          // Share the reconnect window with the default read. Do not
          // discard a live slow catalog by splitting it across attempts.
          const auto deadline = *refresh_limit - session_routing_first_attempt;
          for (int attempt = 0; attempt < 3 && std::chrono::steady_clock::now() < deadline; ++attempt) {
            const auto reply = run_session_command({"audio-list-sinks", "details"}, deadline);
            if (reply.success) {
              auto entries = nlohmann::json::parse(reply.stdout_text, nullptr, false);
              if (entries.is_array() && std::all_of(entries.begin(), entries.end(), [](const auto &entry) {
                    return entry.is_object() && entry.contains("name") && entry["name"].is_string() && entry["name"] != "";
                  })) {
                inventory = std::move(entries);
                break;
              }
            }
          }
          if (inventory.is_null()) {
            // The read window ended without proof that cached IDs still belong to us.
            index_ = {};
            return std::nullopt;
          }
        }
        const auto revalidate = [&](const char *name, std::optional<std::uint32_t> &loaded_index) -> std::optional<bool> {
          if (!refresh_limit) {
            return std::nullopt;
          }
          const auto found = std::find_if(inventory.begin(), inventory.end(), [name](const auto &entry) {
            return entry.is_object() && entry.contains("name") && entry["name"] == name;
          });
          const bool present = found != inventory.end();
          if (loaded_index && (!present || !found->contains("owner_module") || (*found)["owner_module"] != *loaded_index)) {
            loaded_index.reset();
          }
          return present;
        };
        // Validate all retained IDs even if the routing refresh failed,
        // since terminal teardown may still unload verified modules.
        const auto stereo_present = revalidate(stereo_name, index_.stereo);
        const auto surround51_present = revalidate(surround51_name, index_.surround51);
        const auto surround71_present = revalidate(surround71_name, index_.surround71);
        // Sample the route after inventory to keep the host snapshot fresh.
        // Give a slow default read the rest of the shared window, with
        // time left for a prompt retry.
        const auto first_default_deadline = refresh_limit
          ? std::optional {std::max(std::chrono::steady_clock::now(), *refresh_limit - session_routing_retry)}
          : std::nullopt;
        auto default_sink = run_session_command({"audio-get-default"}, first_default_deadline);
        if (!default_sink.success && refresh_limit) {
          default_sink = run_session_command({"audio-get-default"}, refresh_limit);
        }
        if (!default_sink.success) {
          BOOST_LOG(error) << "Couldn't read session default sink: " << default_sink.stderr_text;
          return std::nullopt;
        }

        sink_t sink;
        sink.host = trim_session_output(default_sink.stdout_text);
        host_sink_ = sink.host;
        discovery_pending_ = identified_pipewire_ = false;
        next_snapshot_probe_ = snapshot_probe_e::server_first;
        const bool stereo = ensure_null_sink(
          stereo_name, speaker::map_stereo, sizeof(speaker::map_stereo), index_.stereo, stereo_present, refresh_limit
        );
        const bool surround51 = ensure_null_sink(
          surround51_name, speaker::map_surround51, sizeof(speaker::map_surround51), index_.surround51, surround51_present, refresh_limit
        );
        const bool surround71 = ensure_null_sink(
          surround71_name, speaker::map_surround71, sizeof(speaker::map_surround71), index_.surround71, surround71_present, refresh_limit
        );
        if (stereo && surround51 && surround71) {
          sink.null = sink_t::null_t {stereo_name, surround51_name, surround71_name};
        }
        return sink;
      }

      ~session_audio_control_t() override {
        namespace helper = linux_private_display::helper_process;
        begin_removal();
        const std::optional<std::uint32_t> indices[] {index_.stereo, index_.surround51, index_.surround71};
        for (std::size_t i = 0; i < std::size(indices); ++i) {
          if (!indices[i]) {
            continue;
          }
          auto *process = removals_[i];
          const auto remaining = std::min(*removal_deadline_, session_shutdown_limit() + session_relay_interval);
          const auto result = process ? helper::communicate_until(process, remaining, true) : helper::result_t {};
          if (process) {
            g_object_unref(process);
          }
          if (!result.success) {
            BOOST_LOG(warning) << "Couldn't confirm removal of session audio module [" << *indices[i] << "]: " << result.stderr_text;
          }
        }
      }

    private:
      static constexpr auto stereo_name = "sink-sunshine-stereo";
      static constexpr auto surround51_name = "sink-sunshine-surround51";
      static constexpr auto surround71_name = "sink-sunshine-surround71";

      std::chrono::steady_clock::time_point cleanup_limit_ = std::chrono::steady_clock::time_point::max();
      std::optional<std::chrono::steady_clock::time_point> removal_deadline_;
      GSubprocess *removals_[3] {};

      void begin_removal() {
        if (removal_deadline_) {
          return;
        }
        // Routing stops 500 ms before the watchdog. A late route write
        // must still leave one relay poll to reap concurrent unloads.
        // Only removal can use that poll, leaving 300 ms for host exit.
        const auto shutdown_limit = session_shutdown_limit();
        const auto removal_limit = cleanup_limit_ >= shutdown_limit ?
          shutdown_limit + session_relay_interval : cleanup_limit_;
        removal_deadline_ = std::min(removal_limit, std::chrono::steady_clock::now() + session_cleanup_budget);
        const std::optional<std::uint32_t> indices[] {index_.stereo, index_.surround51, index_.surround71};
        for (std::size_t i = 0; i < std::size(indices); ++i) {
          if (indices[i]) {
            removals_[i] = spawn_session_command({"audio-remove-null", std::to_string(*indices[i])}, nullptr);
          }
        }
      }

      std::optional<std::string> configured_before_;
      std::optional<std::string> restore_if_current_;
      bool assignment_confirmed_ {false};
      bool catalog_initialized_ {false};
      bool discovery_pending_ {false};
      enum class snapshot_probe_e { server_first, recovered_server, preference_first };
      snapshot_probe_e next_snapshot_probe_ {snapshot_probe_e::server_first};
      bool identified_pipewire_ {false};
      std::string host_sink_;

      static std::chrono::steady_clock::time_point cleanup_command_deadline(std::chrono::steady_clock::time_point limit) {
        return std::min({limit, session_shutdown_limit(), std::chrono::steady_clock::now() + session_operation_budget});
      }

      session_command_result_t write_configured_sink(const std::string &sink, std::chrono::steady_clock::time_point limit) {
        const auto deadline = cleanup_command_deadline(limit);
        auto result = run_session_command({"audio-default-preference", sink}, deadline);
        if (result.completion_unknown) {
          BOOST_LOG(warning) << "Couldn't confirm the session's configured audio output: " << result.stderr_text;
        } else if (!result.success) {
          BOOST_LOG(error) << "Couldn't restore the session's configured audio output: " << result.stderr_text;
        }
        return result;
      }

      session_command_result_t write_default_sink(const std::string &sink,
                                                  std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt) {
        auto result = run_session_command({"audio-set-default", sink}, deadline);
        if (result.completion_unknown) {
          BOOST_LOG(warning) << "Couldn't confirm session default sink [" << sink << "]: " << result.stderr_text;
        } else if (!result.success) {
          BOOST_LOG(error) << "Couldn't set session default sink [" << sink << "]: " << result.stderr_text;
        }
        return result;
      }

      struct {
        std::optional<std::uint32_t> stereo;
        std::optional<std::uint32_t> surround51;
        std::optional<std::uint32_t> surround71;
      } index_;

      bool has_owned_modules() const {
        return index_.stereo || index_.surround51 || index_.surround71;
      }

      bool owns_null_sink(const std::string &sink) const {
        return (index_.stereo && sink == stereo_name) ||
               (index_.surround51 && sink == surround51_name) ||
               (index_.surround71 && sink == surround71_name);
      }

      bool ensure_null_sink(
        const char *name,
        const std::uint8_t *mapping,
        const int channels,
        std::optional<std::uint32_t> &loaded_index,
        std::optional<bool> present,
        std::optional<std::chrono::steady_clock::time_point> deadline
      ) {
        if (present ? *present : is_sink_available(name)) {
          return true;
        }
        const auto serialized_mapping = session_channel_mapping(mapping, channels);
        if (!serialized_mapping) {
          BOOST_LOG(warning) << "Refusing invalid session null-sink channel mapping";
          return false;
        }
        const std::string layout = channels == 2 ? "stereo" : channels == 6 ? "surround51" : "surround71";
        const auto result = run_session_command({"audio-create-null", layout, *serialized_mapping}, deadline);
        if (!result.success) {
          BOOST_LOG(warning) << "Couldn't create session virtual sink [" << name << "]: " << result.stderr_text;
          return false;
        }
        try {
          const auto index = std::stoul(trim_session_output(result.stdout_text));
          if (index >= PA_INVALID_INDEX) {
            return false;
          }
          loaded_index = static_cast<std::uint32_t>(index);
          return true;
        } catch (const std::exception &) {
          return false;
        }
      }
    };
  }  // namespace

  std::unique_ptr<mic_t> microphone(const std::uint8_t *mapping, int channels, std::uint32_t sample_rate, std::uint32_t frame_size, std::string source_name) {
    auto mic = std::make_unique<mic_attr_t>();

    pa_sample_spec ss {PA_SAMPLE_FLOAT32, sample_rate, (std::uint8_t) channels};
    pa_channel_map pa_map;

    pa_map.channels = channels;
    std::for_each_n(pa_map.map, pa_map.channels, [mapping](auto &channel) mutable {
      channel = position_mapping[*mapping++];
    });

    pa_buffer_attr pa_attr = {
      .maxlength = uint32_t(-1),
      .tlength = uint32_t(-1),
      .prebuf = uint32_t(-1),
      .minreq = uint32_t(-1),
      .fragsize = uint32_t(frame_size * channels * sizeof(float))
    };

    int status;

    mic->mic.reset(
      pa_simple_new(nullptr, "sunshine", pa_stream_direction_t::PA_STREAM_RECORD, source_name.c_str(), "sunshine-record", &ss, &pa_map, &pa_attr, &status)
    );

    if (!mic->mic) {
      auto err_str = pa_strerror(status);
      BOOST_LOG(error) << "pa_simple_new() failed: "sv << err_str;
      return nullptr;
    }

    return mic;
  }

  namespace pa {
    template<bool B, class T>
    struct add_const_helper;

    template<class T>
    struct add_const_helper<true, T> {
      using type = const std::remove_pointer_t<T> *;
    };

    template<class T>
    struct add_const_helper<false, T> {
      using type = const T *;
    };

    template<class T>
    using add_const_t = typename add_const_helper<std::is_pointer_v<T>, T>::type;

    template<class T>
    void pa_free(T *p) {
      pa_xfree(p);
    }

    using ctx_t = util::safe_ptr<pa_context, pa_context_unref>;
    using loop_t = util::safe_ptr<pa_mainloop, pa_mainloop_free>;
    using op_t = util::safe_ptr<pa_operation, pa_operation_unref>;
    using string_t = util::safe_ptr<char, pa_free<char>>;

    template<class T>
    using cb_simple_t = std::function<void(ctx_t::pointer, add_const_t<T> i)>;

    template<class T>
    void cb(ctx_t::pointer ctx, add_const_t<T> i, void *userdata) {
      auto &f = *(cb_simple_t<T> *) userdata;

      // Cannot similarly filter on eol here. Unless reported otherwise assume
      // we have no need for special filtering like cb?
      f(ctx, i);
    }

    template<class T>
    using cb_t = std::function<void(ctx_t::pointer, add_const_t<T> i, int eol)>;

    template<class T>
    void cb(ctx_t::pointer ctx, add_const_t<T> i, int eol, void *userdata) {
      auto &f = *(cb_t<T> *) userdata;

      // For some reason, pulseaudio calls this callback after disconnecting
      if (i && eol) {
        return;
      }

      f(ctx, i, eol);
    }

    void cb_i(ctx_t::pointer ctx, std::uint32_t i, void *userdata) {
      auto alarm = (safe::alarm_raw_t<int> *) userdata;

      alarm->ring(i);
    }

    void ctx_state_cb(ctx_t::pointer ctx, void *userdata) {
      auto &f = *(std::function<void(ctx_t::pointer)> *) userdata;

      f(ctx);
    }

    void success_cb(ctx_t::pointer ctx, int status, void *userdata) {
      assert(userdata != nullptr);

      auto alarm = (safe::alarm_raw_t<int> *) userdata;
      alarm->ring(status ? 0 : 1);
    }

    class server_t: public audio_control_t {
      enum ctx_event_e : int {
        ready,
        terminated,
        failed
      };

    public:
      loop_t loop;
      ctx_t ctx;
      std::string requested_sink;

      struct {
        std::uint32_t stereo = PA_INVALID_INDEX;
        std::uint32_t surround51 = PA_INVALID_INDEX;
        std::uint32_t surround71 = PA_INVALID_INDEX;
      } index;

      std::unique_ptr<safe::event_t<ctx_event_e>> events;
      std::unique_ptr<std::function<void(ctx_t::pointer)>> events_cb;

      std::thread worker;

      int init() {
        events = std::make_unique<safe::event_t<ctx_event_e>>();
        loop.reset(pa_mainloop_new());
        ctx.reset(pa_context_new(pa_mainloop_get_api(loop.get()), "sunshine"));

        events_cb = std::make_unique<std::function<void(ctx_t::pointer)>>([this](ctx_t::pointer ctx) {
          switch (pa_context_get_state(ctx)) {
            case PA_CONTEXT_READY:
              events->raise(ready);
              break;
            case PA_CONTEXT_TERMINATED:
              BOOST_LOG(debug) << "PulseAudio context terminated"sv;
              events->raise(terminated);
              break;
            case PA_CONTEXT_FAILED:
              BOOST_LOG(debug) << "PulseAudio context failed"sv;
              events->raise(failed);
              break;
            case PA_CONTEXT_CONNECTING:
              BOOST_LOG(debug) << "Connecting to pulseaudio"sv;
            case PA_CONTEXT_UNCONNECTED:
            case PA_CONTEXT_AUTHORIZING:
            case PA_CONTEXT_SETTING_NAME:
              break;
          }
        });

        pa_context_set_state_callback(ctx.get(), ctx_state_cb, events_cb.get());

        auto status = pa_context_connect(ctx.get(), nullptr, PA_CONTEXT_NOFLAGS, nullptr);
        if (status) {
          BOOST_LOG(error) << "Couldn't connect to pulseaudio: "sv << pa_strerror(status);
          return -1;
        }

        worker = std::thread {
          [](loop_t::pointer loop) {
            int retval;
            platf::set_thread_name("audio::pulseaudio");
            auto status = pa_mainloop_run(loop, &retval);

            if (status < 0) {
              BOOST_LOG(error) << "Couldn't run pulseaudio main loop"sv;
              return;
            }
          },
          loop.get()
        };

        auto event = events->pop();
        if (event == failed) {
          return -1;
        }

        return 0;
      }

      int load_null(const char *name, const std::uint8_t *channel_mapping, int channels) {
        auto alarm = safe::make_alarm<int>();

        op_t op {
          pa_context_load_module(
            ctx.get(),
            "module-null-sink",
            to_string(name, channel_mapping, channels).c_str(),
            cb_i,
            alarm.get()
          ),
        };

        alarm->wait();
        return *alarm->status();
      }

      int unload_null(std::uint32_t i) {
        if (i == PA_INVALID_INDEX) {
          return 0;
        }

        auto alarm = safe::make_alarm<int>();

        op_t op {
          pa_context_unload_module(ctx.get(), i, success_cb, alarm.get())
        };

        alarm->wait();

        if (*alarm->status()) {
          BOOST_LOG(error) << "Couldn't unload null-sink with index ["sv << i << "]: "sv << pa_strerror(pa_context_errno(ctx.get()));
          return -1;
        }

        return 0;
      }

      std::optional<sink_t> sink_info() override {
        constexpr auto stereo = "sink-sunshine-stereo";
        constexpr auto surround51 = "sink-sunshine-surround51";
        constexpr auto surround71 = "sink-sunshine-surround71";

        auto alarm = safe::make_alarm<int>();

        sink_t sink;

        // Count of all virtual sinks that are created by us
        int nullcount = 0;

        cb_t<pa_sink_info *> f = [&](ctx_t::pointer ctx, const pa_sink_info *sink_info, int eol) {
          if (!sink_info) {
            if (!eol) {
              BOOST_LOG(error) << "Couldn't get pulseaudio sink info: "sv << pa_strerror(pa_context_errno(ctx));

              alarm->ring(-1);
            }

            alarm->ring(0);
            return;
          }

          // Ensure Sunshine won't create a sink that already exists.
          if (!std::strcmp(sink_info->name, stereo)) {
            index.stereo = sink_info->owner_module;

            ++nullcount;
          } else if (!std::strcmp(sink_info->name, surround51)) {
            index.surround51 = sink_info->owner_module;

            ++nullcount;
          } else if (!std::strcmp(sink_info->name, surround71)) {
            index.surround71 = sink_info->owner_module;

            ++nullcount;
          }
        };

        op_t op {pa_context_get_sink_info_list(ctx.get(), cb<pa_sink_info *>, &f)};

        if (!op) {
          BOOST_LOG(error) << "Couldn't create card info operation: "sv << pa_strerror(pa_context_errno(ctx.get()));

          return std::nullopt;
        }

        alarm->wait();

        if (*alarm->status()) {
          return std::nullopt;
        }

        auto sink_name = get_default_sink_name();
        sink.host = sink_name;

        if (index.stereo == PA_INVALID_INDEX) {
          index.stereo = load_null(stereo, speaker::map_stereo, sizeof(speaker::map_stereo));
          if (index.stereo == PA_INVALID_INDEX) {
            BOOST_LOG(warning) << "Couldn't create virtual sink for stereo: "sv << pa_strerror(pa_context_errno(ctx.get()));
          } else {
            ++nullcount;
          }
        }

        if (index.surround51 == PA_INVALID_INDEX) {
          index.surround51 = load_null(surround51, speaker::map_surround51, sizeof(speaker::map_surround51));
          if (index.surround51 == PA_INVALID_INDEX) {
            BOOST_LOG(warning) << "Couldn't create virtual sink for surround-51: "sv << pa_strerror(pa_context_errno(ctx.get()));
          } else {
            ++nullcount;
          }
        }

        if (index.surround71 == PA_INVALID_INDEX) {
          index.surround71 = load_null(surround71, speaker::map_surround71, sizeof(speaker::map_surround71));
          if (index.surround71 == PA_INVALID_INDEX) {
            BOOST_LOG(warning) << "Couldn't create virtual sink for surround-71: "sv << pa_strerror(pa_context_errno(ctx.get()));
          } else {
            ++nullcount;
          }
        }

        if (sink_name.empty()) {
          BOOST_LOG(warning) << "Couldn't find an active default sink. Continuing with virtual audio only."sv;
        }

        if (nullcount == 3) {
          sink.null = std::make_optional(sink_t::null_t {stereo, surround51, surround71});
        }

        return std::make_optional(std::move(sink));
      }

      std::string get_default_sink_name() {
        std::string sink_name;
        auto alarm = safe::make_alarm<int>();

        cb_simple_t<pa_server_info *> server_f = [&](ctx_t::pointer ctx, const pa_server_info *server_info) {
          if (!server_info) {
            BOOST_LOG(error) << "Couldn't get pulseaudio server info: "sv << pa_strerror(pa_context_errno(ctx));
            alarm->ring(-1);
          }

          if (server_info->default_sink_name) {
            sink_name = server_info->default_sink_name;
          }
          alarm->ring(0);
        };

        op_t server_op {pa_context_get_server_info(ctx.get(), cb<pa_server_info *>, &server_f)};
        alarm->wait();
        // No need to check status. If it failed just return default name.
        return sink_name;
      }

      std::string get_monitor_name(const std::string &sink_name) {
        std::string monitor_name;
        auto alarm = safe::make_alarm<int>();

        if (sink_name.empty()) {
          return monitor_name;
        }

        cb_t<pa_sink_info *> sink_f = [&](ctx_t::pointer ctx, const pa_sink_info *sink_info, int eol) {
          if (!sink_info) {
            if (!eol) {
              BOOST_LOG(error) << "Couldn't get pulseaudio sink info for ["sv << sink_name
                               << "]: "sv << pa_strerror(pa_context_errno(ctx));
              alarm->ring(-1);
            }

            alarm->ring(0);
            return;
          }

          monitor_name = sink_info->monitor_source_name;
          warn_silent_capture_sink(sink_name, sink_info->mute, pa_cvolume_is_muted(&sink_info->volume));
        };

        op_t sink_op {pa_context_get_sink_info_by_name(ctx.get(), sink_name.c_str(), cb<pa_sink_info *>, &sink_f)};

        alarm->wait();
        // No need to check status. If it failed just return default name.
        BOOST_LOG(info) << "Found default monitor by name: "sv << monitor_name;
        return monitor_name;
      }

      std::unique_ptr<mic_t> microphone(const std::uint8_t *mapping, int channels, std::uint32_t sample_rate, std::uint32_t frame_size, bool continuous_audio, [[maybe_unused]] bool host_audio_enabled) override {
        // Sink choice priority:
        // 1. Last sink swapped to (usually the managed virtual sink)
        // 2. Config sink
        // 3. Default Sink
        // An attempt was made to always use default to match the switching mechanic,
        // but this happens right after the swap so the default returned by PA was not
        // the new one just set!
        auto sink_name = requested_sink;
        if (sink_name.empty()) {
          sink_name = config::audio.sink;
        }
        if (sink_name.empty()) {
          sink_name = get_default_sink_name();
        }

        return ::platf::microphone(mapping, channels, sample_rate, frame_size, get_monitor_name(sink_name));
      }

      bool is_sink_available(const std::string &sink) override {
        BOOST_LOG(warning) << "audio_control_t::is_sink_available() unimplemented: "sv << sink;
        return true;
      }

      int set_sink(const std::string &sink) override {
        auto alarm = safe::make_alarm<int>();

        BOOST_LOG(info) << "Setting default sink to: ["sv << sink << "]"sv;
        op_t op {
          pa_context_set_default_sink(
            ctx.get(),
            sink.c_str(),
            success_cb,
            alarm.get()
          ),
        };

        if (!op) {
          BOOST_LOG(error) << "Couldn't create set default-sink operation: "sv << pa_strerror(pa_context_errno(ctx.get()));
          return -1;
        }

        alarm->wait();
        if (*alarm->status()) {
          BOOST_LOG(error) << "Couldn't set default-sink ["sv << sink << "]: "sv << pa_strerror(pa_context_errno(ctx.get()));

          return -1;
        }

        requested_sink = sink;

        return 0;
      }

      ~server_t() override {
        unload_null(index.stereo);
        unload_null(index.surround51);
        unload_null(index.surround71);

        if (worker.joinable()) {
          pa_context_disconnect(ctx.get());

          KITTY_WHILE_LOOP(auto event = events->pop(), event != terminated && event != failed, {
            event = events->pop();
          })

          pa_mainloop_quit(loop.get(), 0);
          worker.join();
        }
      }
    };
  }  // namespace pa

  std::unique_ptr<audio_control_t> audio_control() {
    if (std::getenv("VIBEPOLLO_MACHINE_HOST")) {
      return std::make_unique<session_audio_control_t>();
    }
    auto audio = std::make_unique<pa::server_t>();

    if (audio->init()) {
      return nullptr;
    }

    return audio;
  }
}  // namespace platf
