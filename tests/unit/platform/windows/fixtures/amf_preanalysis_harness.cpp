// Built by test_amf_preanalysis.py with extracted native AMF setup statements.
#include <components/VideoEncoderAV1.h>
#include <components/VideoEncoderHEVC.h>
#include <components/VideoEncoderVCE.h>

#include <iostream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string_view>

#include "src/amf/amf_lifecycle.h"

namespace {
  namespace lifecycle = amf::lifecycle;
  using amf::AMF_MEMORY_UNKNOWN;

  std::ostringstream driver_log;
#define BOOST_LOG(level) driver_log << #level << ": "

  struct properties_t {
    std::wstring_view rc;
    std::wstring_view pa;
    std::wstring_view capability;
    amf_int64 cbr;
  };

  struct fake_encoder_t {
    const properties_t &properties;
    std::map<std::string_view, std::string_view> settings;
    bool read_only_rate = false;
    bool initialized = false;
    amf_int64 rate = 0;
    amf_int64 depth = 0;
    amf_bool pa = false;

    AMF_RESULT SetProperty(std::wstring_view property, amf_int64 value) {
      if (property == properties.rc) {
        if (read_only_rate) return AMF_ACCESS_DENIED;
        rate = value;
      } else if (property == properties.pa) {
        const auto response = settings["pa_write"];
        if (response == "absent") return AMF_INVALID_ARG;
        if (response == "failed") return AMF_FAIL;
        if (response.starts_with("read-only")) return AMF_ACCESS_DENIED;
        pa = value != 0;
      } else if (property == AMF_PA_LOOKAHEAD_BUFFER_DEPTH) {
        if (settings["lookahead"] == "absent") return AMF_INVALID_ARG;
        if (settings["lookahead"] == "read-only") return AMF_ACCESS_DENIED;
        depth = value;
      } else {
        throw std::logic_error("unexpected AMF write");
      }
      return AMF_OK;
    }

    template<class T>
    AMF_RESULT GetProperty(std::wstring_view property, T *out) {
      if (property == properties.rc) {
        if ((!initialized && settings["rc_read"] == "private") ||
            (initialized && settings["rc_after"] == "private")) return AMF_ACCESS_DENIED;
        *out = static_cast<T>(rate);
      } else if (property == properties.pa) {
        if (settings["pa_write"] == "absent") return AMF_INVALID_ARG;
        if (initialized && settings["pa_after"] == "private") return AMF_ACCESS_DENIED;
        if (initialized && settings["pa_after"] == "failed") return AMF_FAIL;
        *out = static_cast<T>(pa);
      } else if (property == properties.capability) {
        *out = static_cast<T>(settings["capability"] != "absent");
      } else if (property == AMF_PA_LOOKAHEAD_BUFFER_DEPTH) {
        if (settings["lookahead"] == "absent") return AMF_INVALID_ARG;
        *out = static_cast<T>(depth);
      } else if (property == AMF_PA_ENGINE_TYPE) {
        return AMF_INVALID_ARG;
      } else {
        throw std::logic_error("unexpected AMF read");
      }
      return AMF_OK;
    }

    void Init() {
      initialized = true;
      if (settings["rc_after"] == "cbr") rate = properties.cbr;
      if (settings["pa_after"] == "on") pa = true;
      if (settings["pa_after"] == "off") pa = false;
    }
  };

  struct native_setup_t {
    struct {
      std::optional<int> rc_mode, preanalysis {1}, pa_lookahead_depth, input_queue_size, vbaq;
    } config;
    struct {
      int bit_depth = 8;
    } colorspace;
    int video_format;
    fake_encoder_t *encoder;

#include "state.inc"

    bool configure() {
      auto *encoder_caps = encoder;
#include "configure.inc"
      return true;
    }

    bool verify() {
#include "verify.inc"
      return true;
    }

    void print_surface_configuration() {
      constexpr unsigned D3D11_BIND_RENDER_TARGET = 1, D3D11_BIND_SHADER_RESOURCE = 2;
      struct { unsigned BindFlags; } input_surface_desc {};
      std::size_t active_input_surface_count;
#include "surface_flags.inc"
#include "surface_count.inc"
      if (encoder->rate == encoder->properties.cbr) {
        std::cout << "cbr";
      } else {
        std::cout << encoder->rate;
      }
      std::cout << ' ' << encoder->pa << ' ' << encoder->depth << ' ' << active_input_surface_count
                << ' ' << !!(input_surface_desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) << '\n';
    }
  };
}  // namespace

int main(int argc, char **argv) {
  if (argc < 3) return 2;
  const bool h264 = std::string_view {argv[1]} == "h264";
  const std::string_view scenario {argv[2]};
  const properties_t properties = h264 ?
    properties_t {AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD, AMF_VIDEO_ENCODER_PRE_ANALYSIS_ENABLE,
      AMF_VIDEO_ENCODER_CAP_PRE_ANALYSIS, AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_CBR} :
    properties_t {AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD, AMF_VIDEO_ENCODER_HEVC_PRE_ANALYSIS_ENABLE,
      AMF_VIDEO_ENCODER_HEVC_CAP_PRE_ANALYSIS, AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_CBR};
  const int peak = h264 ? static_cast<int>(AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_PEAK_CONSTRAINED_VBR) :
                         static_cast<int>(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_PEAK_CONSTRAINED_VBR);
  fake_encoder_t fake {properties};
  for (int i = 3; i < argc; ++i) {
    const std::string_view option {argv[i]};
    const auto separator = option.find('=');
    if (separator == std::string_view::npos) return 2;
    fake.settings.emplace(option.substr(0, separator), option.substr(separator + 1));
  }
  fake.read_only_rate = scenario.starts_with("read-only");
  fake.rate = scenario == "read-only-cbr" ? properties.cbr : peak;
  fake.pa = fake.settings["pa_write"] == "read-only-on";
  native_setup_t setup {.video_format = h264 ? 0 : 1, .encoder = &fake};
  setup.config.rc_mode = scenario == "explicit-peak" ? peak : static_cast<int>(properties.cbr);
  if (!setup.configure()) {
    std::cout << "configure rejected\n";
  } else {
    fake.Init();
    if (!setup.verify()) {
      std::cout << "verify rejected\n";
    } else {
      setup.print_surface_configuration();
    }
  }
  std::cerr << driver_log.str();
}
