#include "src/audio_context.h"

#include <chrono>
#include <cstdlib>
#include <gio/gio.h>
#include <iostream>
#include <regex>
#include <sstream>
#include <string_view>

#define BOOST_LOG(level) std::clog

namespace platf {
  namespace {
    constexpr auto session_exec_path = "/fake/session-exec";
    constexpr auto streaming_sink = "sink-sunshine-stereo";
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
      bool assignment_fails = false;
      bool streaming_sink_present = false;
      std::string effective = hdmi;
      std::string preference = hdmi;
      std::vector<std::string> default_writes;
      unsigned preference_writes = 0;
      unsigned unloaded = 0;

      void rescan() {
        if (preference == hdmi && hdmi_present) {
          effective = hdmi;
        } else if (preference == streaming_sink && streaming_sink_present) {
          effective = streaming_sink;
        } else {
          effective = "controller";
        }
      }
    } desktop;

    struct session_command_result_t {
      bool success = false;
      std::string stdout_text;
      std::string stderr_text;
    };

    session_command_result_t run_session_command(const std::vector<std::string> &command) {
      const auto &verb = command[0];
      if (verb == "audio-server-info") {
        return {true, desktop.pipewire ? "Server String: fake\nServer Name: PulseAudio (on PipeWire 1.6.12)\n" :
                                        "Server String: fake\nServer Name: pulseaudio\n", {}};
      }
      if (verb == "audio-get-default") {
        return {true, desktop.effective + '\n', {}};
      }
      if (verb == "audio-list-sinks") {
        return {true, {}, {}};
      }
      if (verb == "audio-create-null") {
        if (command[1] == "stereo") desktop.streaming_sink_present = true;
        return {true, command[1] == "stereo" ? "101\n" : command[1] == "surround51" ? "102\n" : "103\n", {}};
      }
      if (verb == "audio-remove-null") {
        ++desktop.unloaded;
        if (command[1] == "101") {
          desktop.streaming_sink_present = false;
          if (desktop.effective == streaming_sink) desktop.rescan();
        }
        return {true, {}, {}};
      }
      if (verb == "audio-set-default") {
        const auto &sink = command[1];
        desktop.default_writes.push_back(sink);
        if (sink == "auto_null" || (sink == hdmi && !desktop.hdmi_present) ||
            (sink == streaming_sink && desktop.assignment_fails)) {
          return {false, {}, "No such entity"};
        }
        desktop.effective = sink;
        if (desktop.pipewire) desktop.preference = sink;
        return {true, {}, {}};
      }
      if (verb == "audio-default-preference" && desktop.pipewire) {
        if (command.size() == 1) {
          std::string output = "Found \"default\" metadata 32\n";
          if (!desktop.preference.empty()) {
            output += "update: id:0 key:'default.configured.audio.sink' value:'{ \"name\": \"" +
                      desktop.preference + "\" }' type:'Spa:String:JSON'\n";
          }
          return {true, std::move(output), {}};
        }
        desktop.preference = command[1];
        ++desktop.preference_writes;
        desktop.rescan();
        return {true, {}, {}};
      }
      std::abort();
    }

    namespace audio_sink_status {
      constexpr auto query_budget = std::chrono::milliseconds {250};
      [[maybe_unused]] session_command_result_t query_until(
        const std::vector<std::string> &args, std::chrono::steady_clock::time_point) {
        return run_session_command({args.begin() + 1, args.end()});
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

#include "session_audio_control.inc"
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

  if (scenario == "delayed-hdmi" || scenario == "empty-effective") {
    desktop.effective = scenario == "delayed-hdmi" ? "auto_null" : "";
    desktop.hdmi_present = false;
  } else if (scenario == "automatic") {
    desktop.effective = "controller";
    desktop.preference.clear();
  } else if (scenario == "pulse" || scenario == "pulse-new-output") {
    desktop.pipewire = false;
  } else if (scenario == "assignment-failed") {
    desktop.assignment_fails = true;
  }

  bool app_active = true;
  audio::context_manager_t manager {{
    [] { return std::make_unique<session_audio_control_t>(); },
    [&] { return app_active; },
    [] { return std::string {}; },
    [](std::string_view) {}
  }};
  manager.app_started();
  {
    auto owner = manager.acquire();
    manager.owner_acquired();
    const int result = manager.assign(*owner.get(), streaming_sink, false);
    check(result == (desktop.assignment_fails ? -1 : 0), "unexpected sink assignment result");
    manager.owner_released();
  }
  check(desktop.unloaded == 0, "a resumable disconnect must retain the audio control");
  if (scenario == "delayed-hdmi") {
    auto owner = manager.acquire();
    manager.owner_acquired();
    check(manager.assign(*owner.get(), streaming_sink, false) == 0 && desktop.default_writes.size() == 1,
          "a resume must reclaim the existing route without taking a new snapshot");
    manager.owner_released();
  }
  if (scenario == "new-preference") {
    // The user selected a different output, but it is unavailable and the
    // effective sink has not changed yet.
    desktop.preference = "unavailable.headset";
  } else if (scenario == "pulse-new-output") {
    desktop.effective = "headset";
  }

  app_active = false;
  manager.app_termination_requested();
  check(desktop.unloaded == 3, "terminal cleanup must unload its three virtual sinks");
  if (scenario == "delayed-hdmi" || scenario == "empty-effective") {
    check(desktop.preference == hdmi, "terminal cleanup lost the original HDMI preference");
    check(desktop.effective == "controller", "the fake policy should use a fallback while HDMI is absent");
    desktop.hdmi_present = true;
    desktop.rescan();
    check(desktop.effective == hdmi, "the fake policy should select HDMI when it returns");
  } else if (scenario == "new-preference") {
    check(desktop.preference == "unavailable.headset", "restore overwrote a newer configured preference");
  } else if (scenario == "automatic") {
    check(desktop.preference.empty(), "restore replaced the original automatic output policy");
  } else if (scenario == "pulse") {
    check(desktop.effective == hdmi, "PulseAudio lost the available saved output");
  } else if (scenario == "pulse-new-output") {
    check(desktop.effective == "headset", "restore overwrote a newer PulseAudio output");
  } else if (scenario == "assignment-failed") {
    check(desktop.default_writes.size() == 1 && desktop.preference_writes == 0,
          "a failed sink assignment must not claim restoration ownership");
  } else {
    return 2;
  }
}
