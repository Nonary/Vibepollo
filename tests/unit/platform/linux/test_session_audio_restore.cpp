#include "packaging/linux/vibepollo-session-protocol.h"
#include "src/audio_context.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <gio/gio.h>
#include <iostream>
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
}  // namespace fixture_std

namespace platf {
  namespace {
    constexpr auto session_exec_path = "/fake/session-exec";
    constexpr auto streaming_sink = "sink-sunshine-stereo";
    constexpr auto surround_sink = "sink-sunshine-surround51";
    constexpr auto hdmi = "alsa_output.hdmi-stereo";
    constexpr unsigned PA_INVALID_INDEX = UINT32_MAX;
    namespace speaker {
      constexpr std::uint8_t map_stereo[2] {};
      constexpr std::uint8_t map_surround51[6] {};
      constexpr std::uint8_t map_surround71[8] {};
    }

    struct {
      bool pipewire = true;
      bool hdmi_present = true;
      int assignment_status = 0;
      bool apply_assignment = true;
      bool change_before_ack = false;
      bool slow_snapshot = false;
      bool streaming_sink_present = false;
      bool slow_inventory = false;
      unsigned inventory_failures = 0;
      unsigned inventory_reads = 0;
      unsigned ownership_failures = 0;
      unsigned ownership_reads = 0;
      std::string effective = hdmi;
      std::string preference = hdmi;
      std::string existing_virtual;
      std::vector<std::string> default_writes;
      unsigned preference_writes = 0;
      unsigned unloaded = 0;

      void rescan() {
        if (pipewire && preference == hdmi && hdmi_present) {
          effective = hdmi;
        } else if (pipewire && preference == streaming_sink && streaming_sink_present) {
          effective = streaming_sink;
        } else if (pipewire && !existing_virtual.empty() && preference == existing_virtual) {
          effective = existing_virtual;
        } else {
          effective = "controller";
        }
      }
    } desktop;

    struct broker_reply_t {
      int status = 0;
      std::string stdout_text;
      std::string stderr_text;
    };

    broker_reply_t broker_reply(const std::vector<std::string> &command) {
      const auto &verb = command[0];
      const bool reads_route = verb == "audio-get-default" ||
        (verb == "audio-default-preference" && command.size() == 1);
      if (reads_route && !desktop.default_writes.empty()) {
        ++desktop.ownership_reads;
        if (desktop.ownership_failures) {
          --desktop.ownership_failures;
          return {1, {}, "No reply"};
        }
      }
      if (verb == "audio-server-info") {
        return {0, desktop.pipewire ? "Server String: fake\nServer Name: PulseAudio (on PipeWire 1.6.12)\n" :
                                        "Server String: fake\nServer Name: pulseaudio\n", {}};
      }
      if (verb == "audio-get-default") {
        return {0, desktop.effective + '\n', {}};
      }
      if (verb == "audio-list-sinks") {
        std::string inventory = "142\tother-speaker\tfake\n42\theadset\tfake\n";
        if (!desktop.existing_virtual.empty()) {
          inventory += "77\t" + desktop.existing_virtual + "\tfake\n";
        }
        return {0, std::move(inventory), {}};
      }
      if (verb == "audio-create-null") {
        if (command[1] == "stereo") desktop.streaming_sink_present = true;
        return {0, command[1] == "stereo" ? "101\n" : command[1] == "surround51" ? "102\n" : "103\n", {}};
      }
      if (verb == "audio-remove-null") {
        ++desktop.unloaded;
        if (command[1] == "101") {
          desktop.streaming_sink_present = false;
          if (desktop.effective == streaming_sink) desktop.rescan();
        }
        return {0, {}, {}};
      }
      if (verb == "audio-set-default") {
        const bool assignment = desktop.default_writes.empty();
        desktop.default_writes.push_back(command[1]);
        const auto sink = command[1] == "42" ? "headset" : command[1];
        if (sink == "99" || sink == "auto_null" || (sink == hdmi && !desktop.hdmi_present)) {
          return {1, {}, "No such entity"};
        }
        if (!assignment || desktop.apply_assignment) {
          desktop.effective = sink;
          if (desktop.pipewire) desktop.preference = sink;
        }
        if (assignment && desktop.change_before_ack) {
          desktop.preference = "unavailable.headset";
        }
        const auto status = assignment ? desktop.assignment_status : 0;
        return {status, {}, status ? "Assignment acknowledgement failed" : ""};
      }
      if (verb == "audio-default-preference" && desktop.pipewire) {
        if (command.size() == 1) {
          std::string output = "Found \"default\" metadata 32\n";
          if (!desktop.preference.empty()) {
            output += "update: id:0 key:'default.configured.audio.sink' value:'{ \"name\": \"" +
                      desktop.preference + "\" }' type:'Spa:String:JSON'\n";
          }
          return {0, std::move(output), {}};
        }
        desktop.preference = command[1];
        ++desktop.preference_writes;
        desktop.rescan();
        return {0, {}, {}};
      }
      std::abort();
    }

    // Let the production command runner interpret exit status, including 125.
    GSubprocess *fixture_spawn(const gchar *const *argv, GSubprocessFlags, GError **) {
      std::vector<std::string> command;
      for (auto arg = argv + 1; *arg; ++arg) command.emplace_back(*arg);
      return reinterpret_cast<GSubprocess *>(new broker_reply_t {broker_reply(command)});
    }

    gboolean fixture_communicate(GSubprocess *process, const gchar *, GCancellable *,
                                 gchar **out, gchar **err, GError **) {
      const auto &reply = *reinterpret_cast<broker_reply_t *>(process);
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

    namespace audio_sink_status {
      [[maybe_unused]] constexpr auto query_budget = std::chrono::milliseconds {250};
      struct query_result_t {
        bool success;
        std::string stdout_text;
      };

      query_result_t query_until(const std::vector<std::string> &args, std::chrono::steady_clock::time_point deadline) {
        using clock = fixture_std::chrono::steady_clock;
        if (desktop.slow_snapshot && desktop.default_writes.empty()) {
          clock::current += std::chrono::milliseconds {160};
        }
        if (args[1] == "audio-list-sinks") {
          // Only the numeric resolution query is bounded. The three startup
          // module checks have already used the synchronous inventory path.
          ++desktop.inventory_reads;
          if (desktop.inventory_failures) {
            --desktop.inventory_failures;
            return {false, {}};
          }
          if (desktop.slow_inventory && desktop.inventory_reads == 1) {
            clock::current += std::chrono::milliseconds {450};
          }
        }
        if (clock::now() >= deadline) {
          return {false, {}};
        }
        auto reply = broker_reply({args.begin() + 1, args.end()});
        return {reply.status == 0, std::move(reply.stdout_text)};
      }

      template<class Query, class Warn>
      void inspect_session_capture(Query &&, Warn &&) {}
    }

    [[maybe_unused]] void warn_silent_capture_sink(const std::string &, bool, bool) {}
    std::optional<std::string> session_channel_mapping(const std::uint8_t *, int) {
      return "0,1";
    }

    class session_mic_t final: public mic_t {
    public:
      explicit session_mic_t(GSubprocess *) {}
      capture_e sample(std::vector<float> &) override { return capture_e::error; }
    };

#define std fixture_std
#define g_subprocess_newv fixture_spawn
#define g_subprocess_communicate_utf8 fixture_communicate
#define g_subprocess_get_if_exited fixture_exited
#define g_subprocess_get_exit_status fixture_status
#define g_subprocess_get_successful fixture_success
#define g_object_unref fixture_unref
#include "session_audio_control.inc"
#undef g_object_unref
#undef g_subprocess_get_successful
#undef g_subprocess_get_exit_status
#undef g_subprocess_get_if_exited
#undef g_subprocess_communicate_utf8
#undef g_subprocess_newv
#undef std
  }  // namespace
}  // namespace platf

void check(bool condition, const char *message) {
  if (!condition) {
    std::cerr << message << '\n';
    std::exit(1);
  }
}

int main(int argc, char **argv) {
  if (argc != 2) return 2;
  const std::string_view scenario {argv[1]};
  using namespace platf;

  const bool delayed_hdmi = scenario == "delayed-hdmi" || scenario == "slow-delayed-hdmi";
  const bool numeric = scenario.starts_with("numeric");
  const bool lost_ack = scenario.starts_with("lost-ack");
  const bool deferred_ack = scenario.starts_with("lost-ack-deferred");
  const bool unapplied = scenario == "lost-ack-unapplied" || scenario == "lost-ack-deferred-unapplied";
  const bool stale_virtual = scenario.starts_with("stale-virtual");
  const bool absent_host = scenario == "stale-virtual-no-host";
  const bool preexisting_virtual = scenario == "preexisting-virtual";
  const bool newer_preference = scenario == "new-preference" || scenario == "retry-new-preference" ||
    scenario == "lost-ack-applied-then-new-preference" || scenario == "lost-ack-deferred-new-preference" ||
    scenario == "stale-virtual-new-preference";
  const bool expects_assignment = scenario != "assignment-failed" && !unapplied && !deferred_ack &&
    scenario != "lost-ack-new-preference" && scenario != "numeric-missing";
  const std::string target = scenario == "numeric-missing" ? "99" : numeric ? "42" : streaming_sink;

  desktop.pipewire = !scenario.starts_with("pulse") && !scenario.ends_with("-pulse");
  desktop.slow_snapshot = scenario == "slow-delayed-hdmi";
  desktop.slow_inventory = scenario == "numeric-inventory-timeout";
  desktop.inventory_failures = scenario == "numeric-inventory-transient" ? 1 : 0;
  if (stale_virtual || preexisting_virtual) {
    desktop.preference = scenario == "stale-virtual-stereo" ? streaming_sink : surround_sink;
    if (preexisting_virtual) desktop.existing_virtual = surround_sink;
    if (absent_host) desktop.effective.clear();
  }
  if (delayed_hdmi || scenario == "empty-effective") {
    desktop.effective = delayed_hdmi ? "auto_null" : "";
    desktop.hdmi_present = false;
  } else if (scenario == "automatic") {
    desktop.effective = "controller";
    desktop.preference.clear();
  }
  if (lost_ack || scenario == "assignment-failed") {
    desktop.assignment_status = lost_ack ? VIBEPOLLO_SESSION_COMPLETION_UNKNOWN : 1;
    desktop.apply_assignment = scenario != "assignment-failed" && !unapplied;
    desktop.change_before_ack = scenario == "lost-ack-new-preference";
    if (deferred_ack) {
      desktop.ownership_failures = scenario == "lost-ack-deferred-unavailable" ? 4 : 2;
    }
  }

  bool app_active = true;
  audio::context_manager_t manager {{
    [] { return std::make_unique<session_audio_control_t>(); },
    [&] { return app_active; },
    [&] { return absent_host ? std::string {"headset"} : std::string {}; },
    [](std::string_view) {}
  }};
  manager.app_started();
  int assignment_result;
  {
    auto owner = manager.acquire();
    manager.owner_acquired();
    assignment_result = manager.assign(*owner.get(), target, false);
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
    desktop.ownership_failures = scenario == "retry-unavailable" ? 3 : 1;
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
  } else if (scenario.starts_with("numeric-new-output")) {
    desktop.effective = "other-speaker";
    if (desktop.pipewire) desktop.preference = "other-speaker";
  }

  app_active = false;
  manager.app_termination_requested();
  check(desktop.unloaded == (preexisting_virtual ? 2u : 3u),
        "terminal cleanup must unload only its own virtual sinks");
  if (delayed_hdmi || scenario == "empty-effective") {
    check(desktop.preference == hdmi, "terminal cleanup lost the original HDMI preference");
    check(desktop.effective == "controller", "the fake policy should use a fallback while HDMI is absent");
    desktop.hdmi_present = true;
    desktop.rescan();
    check(desktop.effective == hdmi, "the fake policy should select HDMI when it returns");
  } else if (newer_preference || scenario == "lost-ack-new-preference") {
    check(desktop.preference == "unavailable.headset" && desktop.preference_writes == 0,
          "restore overwrote a newer configured preference");
  } else if (scenario == "automatic" || absent_host) {
    check(desktop.preference.empty(), "cleanup must leave automatic output policy active");
  } else if (preexisting_virtual) {
    check(desktop.preference == surround_sink && desktop.effective == surround_sink,
          "cleanup must restore a pre-existing virtual preference");
  } else if (stale_virtual) {
    check(desktop.preference == hdmi && desktop.effective == hdmi,
          "cleanup must restore HDMI instead of the temporary virtual sink");
  } else if (scenario == "pulse" || scenario.starts_with("retry-owned") ||
             scenario.starts_with("numeric-owned") || scenario.starts_with("numeric-inventory") ||
             scenario.starts_with("lost-ack-applied") || scenario.starts_with("lost-ack-deferred-applied")) {
    check(desktop.effective == hdmi, "terminal cleanup lost the available HDMI output");
  } else if (scenario == "pulse-new-output") {
    check(desktop.effective == "headset", "restore overwrote a newer PulseAudio output");
  } else if (scenario == "numeric-missing") {
    check(desktop.default_writes.empty() && desktop.preference_writes == 0,
          "an absent index must not change the output");
  } else if (scenario.starts_with("numeric-new-output")) {
    check(desktop.effective == "other-speaker" && desktop.default_writes.size() == 1 && desktop.preference_writes == 0,
          "restore overwrote a newer output after numeric assignment");
  } else if (scenario == "retry-unavailable" || scenario == "assignment-failed" || unapplied ||
             scenario == "lost-ack-deferred-unavailable") {
    check(desktop.default_writes.size() == 1 && desktop.preference_writes == 0,
          "unconfirmed ownership must not cause a restorative write");
  } else {
    return 2;
  }

  check(assignment_result == (expects_assignment ? 0 : -1), "unexpected sink assignment result");
  if (scenario.starts_with("retry-")) {
    check(desktop.ownership_reads == 2, "expected exactly one ownership retry");
  }
  if (deferred_ack) {
    const unsigned expected_reads = scenario == "lost-ack-deferred-unavailable" ? 4 : 3;
    check(desktop.ownership_reads == expected_reads, "terminal cleanup must re-observe an unconfirmed route");
  }
  if (scenario.starts_with("numeric-inventory")) {
    check(desktop.inventory_reads == 2, "expected one fresh inventory query after failure");
  } else if (scenario == "numeric-missing") {
    check(desktop.inventory_reads == 1, "a successful inventory without the index must not be retried");
  }
  if (lost_ack) {
    check(std::count(desktop.default_writes.begin(), desktop.default_writes.end(), streaming_sink) == 1,
          "a lost acknowledgement must not repeat the assignment");
  }
  if (numeric && expects_assignment) {
    check(desktop.default_writes.front() == "headset", "assignment must use the resolved sink name");
  }
}
