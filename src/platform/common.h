/**
 * @file src/platform/common.h
 * @brief Declarations for common platform specific utilities.
 */
#pragma once

// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

// lib includes
#include <boost/core/noncopyable.hpp>
#ifndef _WIN32
  #include <boost/asio.hpp>
#endif

// local includes
#include "audio.h"
#include "src/controller_speaker_pcm.h"
#include "src/dualsense_controls_protocol.h"
#include "src/input_geometry_snapshot.h"
#include "src/boost_process_shim.h"
#include "src/config.h"
#include "src/amf/amf_initialization_policy.h"
#include "src/host_stats_types.h"
#include "src/logging.h"
#include "src/thread_safe.h"
#include "src/utility.h"
#include "src/video_colorspace.h"

extern "C" {
#include <moonlight-common-c/src/Limelight.h>
}
#include "src/steam_controller_protocol.h"

using namespace std::literals;

struct sockaddr;
struct AVFrame;
struct AVBufferRef;
struct AVHWFramesContext;
struct AVCodecContext;
struct AVDictionary;

namespace video {
  struct config_t;
}  // namespace video

namespace nvenc {
  class nvenc_base;
}

namespace amf {
  class amf_encoder;
}

namespace platf {
  class display_t;

  struct adapter_id_t {
    std::int32_t high_part = 0;
    std::uint32_t low_part = 0;

    bool operator==(const adapter_id_t &) const = default;
  };

  // Limited by bits in activeGamepadMask
  constexpr auto MAX_GAMEPADS = 16;

  constexpr std::uint32_t DPAD_UP = 0x0001;
  constexpr std::uint32_t DPAD_DOWN = 0x0002;
  constexpr std::uint32_t DPAD_LEFT = 0x0004;
  constexpr std::uint32_t DPAD_RIGHT = 0x0008;
  constexpr std::uint32_t START = 0x0010;
  constexpr std::uint32_t BACK = 0x0020;
  constexpr std::uint32_t LEFT_STICK = 0x0040;
  constexpr std::uint32_t RIGHT_STICK = 0x0080;
  constexpr std::uint32_t LEFT_BUTTON = 0x0100;
  constexpr std::uint32_t RIGHT_BUTTON = 0x0200;
  constexpr std::uint32_t HOME = 0x0400;
  constexpr std::uint32_t A = 0x1000;
  constexpr std::uint32_t B = 0x2000;
  constexpr std::uint32_t X = 0x4000;
  constexpr std::uint32_t Y = 0x8000;
  constexpr std::uint32_t PADDLE1 = 0x010000;
  constexpr std::uint32_t PADDLE2 = 0x020000;
  constexpr std::uint32_t PADDLE3 = 0x040000;
  constexpr std::uint32_t PADDLE4 = 0x080000;
  constexpr std::uint32_t TOUCHPAD_BUTTON = 0x100000;
  constexpr std::uint32_t MISC_BUTTON = 0x200000;
  // Moonlight extension (LI_CCAP_GRIP_SENSE): the Steam Controller (2026)'s capacitive
  // grip sensors, "held" rather than pressed. Only the VHF Steam Controller profile
  // consumes them; every other backend ignores the two bits.
  constexpr std::uint32_t LEFT_GRIP_TOUCH = LEFT_GRIP_TOUCH_FLAG;
  constexpr std::uint32_t RIGHT_GRIP_TOUCH = RIGHT_GRIP_TOUCH_FLAG;
  // Moonlight extension (LI_CCAP_STICK_TOUCH): capacitive touch of the Steam Controller's
  // sticks, held rather than pressed. Same consumer as the grips.
  constexpr std::uint32_t LEFT_STICK_TOUCH = LEFT_STICK_TOUCH_FLAG;
  constexpr std::uint32_t RIGHT_STICK_TOUCH = RIGHT_STICK_TOUCH_FLAG;
  // LI_CCAP_SC26_BUTTONS: independent physical pad and trigger end-stop clicks.
  constexpr std::uint32_t LEFT_PAD_CLICK = LEFT_PAD_CLICK_FLAG;
  constexpr std::uint32_t RIGHT_PAD_CLICK = RIGHT_PAD_CLICK_FLAG;
  constexpr std::uint32_t LEFT_TRIGGER_CLICK = LEFT_TRIGGER_CLICK_FLAG;
  constexpr std::uint32_t RIGHT_TRIGGER_CLICK = RIGHT_TRIGGER_CLICK_FLAG;

  struct supported_gamepad_t {
    std::string name;
    bool is_enabled;
    std::string reason_disabled;
  };

  enum class gamepad_feedback_e {
    rumble,  ///< Rumble
    rumble_triggers,  ///< Rumble triggers
    set_motion_event_state,  ///< Set motion event state
    set_rgb_led,  ///< Set RGB LED
    set_adaptive_triggers,  ///< Set adaptive triggers
    haptics_pcm,  ///< 5 ms of 48 kHz S16LE stereo actuator samples
    steam_haptic,  ///< A Steam Controller (2026) haptic output report, verbatim (Vibepollo extension)
    steam_settings,  ///< A Steam Controller (2026) settings write, verbatim (Vibepollo extension)
    speaker_pcm,  ///< Independent 5 ms controller speaker samples
    dualsense_output,  ///< DualSense extended outputs (player LEDs, brightness, mic LED, volumes)
  };

  struct gamepad_feedback_msg_t {
    static gamepad_feedback_msg_t make_rumble(std::uint16_t id, std::uint16_t lowfreq, std::uint16_t highfreq) {
      gamepad_feedback_msg_t msg;
      msg.type = gamepad_feedback_e::rumble;
      msg.id = id;
      msg.data.rumble = {lowfreq, highfreq};
      return msg;
    }

    static gamepad_feedback_msg_t make_rumble_triggers(std::uint16_t id, std::uint16_t left, std::uint16_t right) {
      gamepad_feedback_msg_t msg;
      msg.type = gamepad_feedback_e::rumble_triggers;
      msg.id = id;
      msg.data.rumble_triggers = {left, right};
      return msg;
    }

    static gamepad_feedback_msg_t make_motion_event_state(std::uint16_t id, std::uint8_t motion_type, std::uint16_t report_rate) {
      gamepad_feedback_msg_t msg;
      msg.type = gamepad_feedback_e::set_motion_event_state;
      msg.id = id;
      msg.data.motion_event_state.motion_type = motion_type;
      msg.data.motion_event_state.report_rate = report_rate;
      return msg;
    }

    static gamepad_feedback_msg_t make_rgb_led(std::uint16_t id, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
      gamepad_feedback_msg_t msg;
      msg.type = gamepad_feedback_e::set_rgb_led;
      msg.id = id;
      msg.data.rgb_led = {r, g, b};
      return msg;
    }

    static gamepad_feedback_msg_t make_adaptive_triggers(std::uint16_t id, uint8_t event_flags, uint8_t type_left, uint8_t type_right, const std::array<uint8_t, 10> &left, const std::array<uint8_t, 10> &right) {
      gamepad_feedback_msg_t msg;
      msg.type = gamepad_feedback_e::set_adaptive_triggers;
      msg.id = id;
      msg.data.adaptive_triggers = {.event_flags = event_flags, .type_left = type_left, .type_right = type_right, .left = left, .right = right};
      return msg;
    }

    /**
     * @brief A Steam Controller (2026) haptic output report for a client that has the real pads.
     * @param length Bytes of `report` that carry the controller's report, its id included.
     * @param report The report as the host wrote it: 0x80 rumble, 0x81 pulse, 0x82 command, ...
     */
    static gamepad_feedback_msg_t make_steam_haptic(std::uint16_t id, std::uint8_t length, const std::array<std::uint8_t, 12> &report) {
      gamepad_feedback_msg_t msg;
      msg.type = gamepad_feedback_e::steam_haptic;
      msg.id = id;
      msg.data.steam_haptic.length = length;
      msg.data.steam_haptic.report = report;
      return msg;
    }

    /**
     * @brief A Steam Controller (2026) settings write for a client that drives the real controller.
     * @param command 0x87 SET_SETTINGS_VALUES (1..9 triples) or 0x8E LOAD_DEFAULT_SETTINGS (none).
     * @param count Triples valid in `triples`.
     * @param triples `(id, lo, hi)` triples as Steam wrote them.
     */
    static gamepad_feedback_msg_t make_steam_settings(std::uint16_t id, std::uint8_t command, std::uint8_t count, const std::array<std::uint8_t, 27> &triples) {
      gamepad_feedback_msg_t msg;
      msg.type = gamepad_feedback_e::steam_settings;
      msg.id = id;
      msg.data.steam_settings.command = command;
      msg.data.steam_settings.count = count;
      msg.data.steam_settings.triples = triples;
      return msg;
    }

    static gamepad_feedback_msg_t make_dualsense_output(
      std::uint16_t id, const dualsense_controls::output_payload &payload,
      std::weak_ptr<controller_speaker_pcm::producer_epoch> epoch = {}
    ) {
      gamepad_feedback_msg_t msg;
      msg.type = gamepad_feedback_e::dualsense_output;
      msg.id = id;
      msg.data.dualsense_output = payload;
      msg.dualsense_output_epoch = std::move(epoch);
      return msg;
    }

    gamepad_feedback_e type;
    std::uint16_t id;
    // Internal provenance for bounded host-side ViGEm send-result diagnostics.
    bool from_vigem {false};
    // Invalidated on detach/rebind/reset, including messages already popped.
    std::weak_ptr<controller_speaker_pcm::producer_epoch> speaker_epoch;
    // Extended feedback follows the controller binding even when PCM resets.
    std::weak_ptr<controller_speaker_pcm::producer_epoch> dualsense_output_epoch;

    union {
      controller_speaker_pcm::block speaker;

      struct {
        std::uint32_t sequence;
        std::array<std::uint8_t, 960> samples;
      } haptics;
      struct {
        std::uint16_t lowfreq;
        std::uint16_t highfreq;
      } rumble;

      struct {
        std::uint16_t left_trigger;
        std::uint16_t right_trigger;
      } rumble_triggers;

      struct {
        std::uint16_t report_rate;
        std::uint8_t motion_type;
      } motion_event_state;

      struct {
        std::uint8_t r;
        std::uint8_t g;
        std::uint8_t b;
      } rgb_led;

      struct {
        uint16_t controllerNumber;
        uint8_t event_flags;
        uint8_t type_left;
        uint8_t type_right;
        std::array<uint8_t, 10> left;
        std::array<uint8_t, 10> right;
      } adaptive_triggers;

      struct {
        std::uint8_t length;
        std::array<std::uint8_t, 12> report;
      } steam_haptic;

      struct {
        std::uint8_t command;
        std::uint8_t count;
        std::array<std::uint8_t, 27> triples;
      } steam_settings;

      dualsense_controls::output_payload dualsense_output;
    } data;
  };

  using feedback_queue_t = safe::mail_raw_t::queue_t<gamepad_feedback_msg_t>;

  // The verbatim payloads above are sized by literal so the tests/input harnesses can slice
  // them standalone; the protocol header is the authority they must agree with.
  static_assert(sizeof(gamepad_feedback_msg_t::data.steam_haptic.report) == STEAM_HAPTIC_REPORT_MAX);
  static_assert(sizeof(gamepad_feedback_msg_t::data.steam_settings.triples) == STEAM_SETTINGS_PAYLOAD_SIZE);

  // Per controller: seven raw haptic states/stops, eight conventional states,
  // and one DualSense output state. Reserve another 16 slots for settings.
  // Ordinary events can use spare capacity, up to their own limit of 32.
  inline constexpr std::uint32_t GAMEPAD_FEEDBACK_QUEUE_CAPACITY = 16 * 16 + 16;

  // Return a stop key including both report family and actuator mask.
  // Keep families distinct: do not assume their hardware stop effects are interchangeable.
  inline unsigned steam_haptic_stop_key(const unsigned char *report, unsigned length) {
    if (length >= 10 && report[0] == 0x80 &&
            report[4] == 0 && report[5] == 0 && report[7] == 0 && report[8] == 0) {
        return (0x80u << 2) | 3;
    }
    if (length < 2 || report[1] > 2) return 0;
    if ((length >= 8 && report[0] == 0x81 &&
            ((report[2] == 0 && report[3] == 0) || (report[6] == 0 && report[7] == 0))) ||
            (length >= 4 && report[0] == 0x82 && report[2] == 0)) {
        return (static_cast<unsigned>(report[0]) << 2) | (report[1] == 2 ? 3 : 1u << report[1]);
    }
    return 0;
  }

  inline unsigned gamepad_feedback_state_key(const gamepad_feedback_msg_t &msg) {
    if (msg.id >= 16) return 0;
    unsigned subkey = 0;
    switch (msg.type) {
      case gamepad_feedback_e::rumble:
      case gamepad_feedback_e::rumble_triggers:
      case gamepad_feedback_e::set_rgb_led:
        break;
      case gamepad_feedback_e::set_motion_event_state:
        subkey = msg.data.motion_event_state.motion_type;
        if (subkey != 1 && subkey != 2) return 0;
        break;
      case gamepad_feedback_e::set_adaptive_triggers:
        subkey = msg.data.adaptive_triggers.event_flags & 0x0c;
        if (subkey == 0) return 0;
        break;
      case gamepad_feedback_e::steam_haptic: {
        const auto &h = msg.data.steam_haptic;
        // Periodic 0x80 is state even when nonzero; pulse/command starts are events.
        subkey = h.length >= 10 && h.report[0] == 0x80 ? (0x80u << 2) | 3 :
            steam_haptic_stop_key(h.report.data(), h.length);
        if (subkey == 0) return 0;
        break;
      }
      case gamepad_feedback_e::dualsense_output:
        if ((msg.data.dualsense_output.valid_mask & dualsense_controls::out_all_mask) == 0) return 0;
        break;
      default: return 0;
    }
    return ((static_cast<unsigned>(msg.type) + 1) << 16) | subkey;
  }

  inline bool raise_gamepad_feedback(safe::queue_t<gamepad_feedback_msg_t> &queue, gamepad_feedback_msg_t msg) {
    const auto key = gamepad_feedback_state_key(msg);
    const auto id = msg.id;
    return queue.raise_latest_classed(std::move(msg), [key, id](auto &latest, const auto &pending) {
      if (key == 0 || pending.id != id || gamepad_feedback_state_key(pending) != key) return false;
      if (latest.type == gamepad_feedback_e::dualsense_output) {
        using namespace dualsense_controls;
        auto &out = latest.data.dualsense_output;
        const auto &prev = pending.data.dualsense_output;
        const auto missing = prev.valid_mask & ~out.valid_mask;
        if (missing & out_player_leds) out.player_leds = prev.player_leds;
        if (missing & out_led_brightness) out.led_brightness = prev.led_brightness;
        if (missing & out_mic_led) out.mic_led = prev.mic_led;
        if (missing & out_speaker_volume) out.speaker_volume = prev.speaker_volume;
        if (missing & out_headphone_volume) out.headphone_volume = prev.headphone_volume;
        out.valid_mask |= prev.valid_mask;
      }
      return true;
    }, [](const auto &pending) { return gamepad_feedback_state_key(pending) != 0; }, 32,
      [](const auto &pending) { return pending.type == gamepad_feedback_e::steam_settings; }, 16);
  }

  /**
   * @brief Whether two feedback messages carry the same state for the same controller.
   * @details Only the state types the legacy backends deduplicate are compared; anything else is
   *          never a duplicate.
   */
  inline bool gamepad_feedback_same_value(const gamepad_feedback_msg_t &a, const gamepad_feedback_msg_t &b) {
    if (a.type != b.type || a.id != b.id) return false;
    switch (a.type) {
      case gamepad_feedback_e::rumble:
        return a.data.rumble.lowfreq == b.data.rumble.lowfreq && a.data.rumble.highfreq == b.data.rumble.highfreq;
      case gamepad_feedback_e::rumble_triggers:
        return a.data.rumble_triggers.left_trigger == b.data.rumble_triggers.left_trigger &&
               a.data.rumble_triggers.right_trigger == b.data.rumble_triggers.right_trigger;
      case gamepad_feedback_e::set_motion_event_state:
        return a.data.motion_event_state.motion_type == b.data.motion_event_state.motion_type &&
               a.data.motion_event_state.report_rate == b.data.motion_event_state.report_rate;
      case gamepad_feedback_e::set_rgb_led:
        return a.data.rgb_led.r == b.data.rgb_led.r && a.data.rgb_led.g == b.data.rgb_led.g && a.data.rgb_led.b == b.data.rgb_led.b;
      case gamepad_feedback_e::set_adaptive_triggers:
        return a.data.adaptive_triggers.event_flags == b.data.adaptive_triggers.event_flags &&
               a.data.adaptive_triggers.type_left == b.data.adaptive_triggers.type_left &&
               a.data.adaptive_triggers.type_right == b.data.adaptive_triggers.type_right &&
               a.data.adaptive_triggers.left == b.data.adaptive_triggers.left &&
               a.data.adaptive_triggers.right == b.data.adaptive_triggers.right;
      default:
        return false;
    }
  }

  /**
   * @brief Hands a legacy backend's (ViGEm, inputtino) feedback to the client mailbox, deduplicated
   *        against the last message that backend delivered.
   * @details The message takes the coalesced state-key admission of raise_gamepad_feedback(), and
   *          `last` is updated only once the mailbox accepted it: a rejected message leaves the
   *          cache stale, so the next callback with the same value is not suppressed as already
   *          delivered. With every producer coalesced, each (controller, state key) is pending at
   *          most once, and all 256 state keys plus 16 reserved settings chunks fit the
   *          mailbox, so a state message is only ever rejected by a stopped mailbox.
   * @return Whether the message is pending or was already delivered.
   */
  inline bool raise_gamepad_feedback_deduped(safe::queue_t<gamepad_feedback_msg_t> &queue, const gamepad_feedback_msg_t &msg, gamepad_feedback_msg_t &last) {
    if (gamepad_feedback_same_value(last, msg)) return true;
    if (!raise_gamepad_feedback(queue, msg)) return false;
    last = msg;
    return true;
  }

  namespace speaker {
    enum speaker_e {
      FRONT_LEFT,  ///< Front left
      FRONT_RIGHT,  ///< Front right
      FRONT_CENTER,  ///< Front center
      LOW_FREQUENCY,  ///< Low frequency
      BACK_LEFT,  ///< Back left
      BACK_RIGHT,  ///< Back right
      SIDE_LEFT,  ///< Side left
      SIDE_RIGHT,  ///< Side right
      MAX_SPEAKERS,  ///< Maximum number of speakers
    };

    constexpr std::uint8_t map_stereo[] {
      FRONT_LEFT,
      FRONT_RIGHT
    };
    constexpr std::uint8_t map_surround51[] {
      FRONT_LEFT,
      FRONT_RIGHT,
      FRONT_CENTER,
      LOW_FREQUENCY,
      BACK_LEFT,
      BACK_RIGHT,
    };
    constexpr std::uint8_t map_surround71[] {
      FRONT_LEFT,
      FRONT_RIGHT,
      FRONT_CENTER,
      LOW_FREQUENCY,
      BACK_LEFT,
      BACK_RIGHT,
      SIDE_LEFT,
      SIDE_RIGHT,
    };
  }  // namespace speaker

  enum class mem_type_e {
    system,  ///< System memory
    vaapi,  ///< VAAPI
    dxgi,  ///< DXGI
    cuda,  ///< CUDA
    videotoolbox,  ///< VideoToolbox
    vulkan,  ///< Vulkan
    unknown  ///< Unknown
  };

  enum class pix_fmt_e {
    yuv420p,  ///< YUV 4:2:0
    yuv420p10,  ///< YUV 4:2:0 10-bit
    nv12,  ///< NV12
    p010,  ///< P010
    ayuv,  ///< AYUV
    yuv444p16,  ///< Planar 10-bit (shifted to 16-bit) YUV 4:4:4
    y410,  ///< Y410
    unknown  ///< Unknown
  };

  inline std::string_view from_pix_fmt(pix_fmt_e pix_fmt) {
    using namespace std::literals;
#define _CONVERT(x) \
  case pix_fmt_e::x: \
    return #x##sv
    switch (pix_fmt) {
      _CONVERT(yuv420p);
      _CONVERT(yuv420p10);
      _CONVERT(nv12);
      _CONVERT(p010);
      _CONVERT(ayuv);
      _CONVERT(yuv444p16);
      _CONVERT(y410);
      _CONVERT(unknown);
    }
#undef _CONVERT

    return "unknown"sv;
  }

  // Dimensions for touchscreen input
  struct touch_port_t {
    int offset_x, offset_y;
    int width, height;
    int logical_width, logical_height;
    std::string output_name; // Compositor connector for native touch association.
  };

  // These values must match Limelight-internal.h's SS_FF_* constants!
  namespace platform_caps {
    typedef uint32_t caps_t;

    constexpr caps_t pen_touch = 0x01;  // Pen and touch events
    constexpr caps_t controller_touch = 0x02;  // Controller touch events
  };  // namespace platform_caps

  struct gamepad_state_t {
    std::uint32_t buttonFlags;
    std::uint8_t lt;
    std::uint8_t rt;
    std::int16_t lsX;
    std::int16_t lsY;
    std::int16_t rsX;
    std::int16_t rsY;
  };

  struct gamepad_id_t {
    // The global index is used when looking up gamepads in the platform's
    // gamepad array. It identifies gamepads uniquely among all clients.
    int globalIndex;

    // The client-relative index is the controller number as reported by the
    // client. It must be used when communicating back to the client via
    // the input feedback queue.
    std::uint8_t clientRelativeIndex;
  };

  struct gamepad_arrival_t {
    std::uint8_t type;
    std::uint16_t capabilities;
    std::uint32_t supportedButtons;
    bool persist_after_disconnect = false;
    std::uint64_t speaker_owner = 0;
  };

  struct gamepad_touch_t {
    gamepad_id_t id;
    std::uint8_t eventType;
    std::uint32_t pointerId;
    float x;
    float y;
    float pressure;
    // Which physical touchpad the event belongs to (LI_CCAP_DUAL_TOUCHPAD clients send 0 and 1;
    // everything else sends 0). Backends with a single pad ignore it.
    std::uint8_t touchpadIndex;
  };

  struct gamepad_motion_t {
    gamepad_id_t id;
    std::uint8_t motionType;

    // Accel: m/s^2
    // Gyro: deg/s
    float x;
    float y;
    float z;
  };

  struct gamepad_battery_t {
    gamepad_id_t id;
    std::uint8_t state;
    std::uint8_t percentage;
  };

  struct gamepad_audio_status_t {
    gamepad_id_t id;
    std::uint8_t flags;  ///< dualsense_controls::audio_* bits (byte 54 of DS5 USB input report)
  };

  struct gamepad_mic_audio_t {
    gamepad_id_t id;
    std::uint32_t sequence;
    std::uint16_t sample_count;
    std::vector<std::uint8_t> opus_payload;
    std::chrono::steady_clock::time_point received_at;
  };

  /**
   * @brief The real Steam Controller's firmware attributes, relayed by the client for a virtual one.
   * @details `valid_mask` holds the client's `LI_SCATTR_*` bits: a field means something only when
   *          its bit is set. The strings are printable ASCII and NUL terminated.
   */
  struct steam_controller_attributes_t {
    gamepad_id_t id;
    std::uint8_t transport;  ///< LI_SCATTR_TRANSPORT_* (informational)
    std::uint8_t valid_mask;  ///< LI_SCATTR_* bits
    std::uint32_t firmware_build_time;  ///< unix seconds
    std::uint32_t bootloader_build_time;  ///< unix seconds
    std::uint32_t board_revision;
    std::uint32_t capabilities;
    std::uint32_t radio_firmware_build_time;  ///< unix seconds, 0 when absent
    std::uint32_t dongle_firmware_build_time;  ///< unix seconds, 0 when absent (puck only)
    std::array<char, 16> build_id;
    std::array<char, 16> unit_serial;
    std::array<char, 16> board_serial;
  };

  struct touch_input_t {
    std::uint8_t eventType;
    std::uint16_t rotation;  // Degrees (0..360) or LI_ROT_UNKNOWN
    std::uint32_t pointerId;
    float x;
    float y;
    float pressureOrDistance;  // Distance for hover and pressure for contact
    float contactAreaMajor;
    float contactAreaMinor;
  };

  struct pen_input_t {
    std::uint8_t eventType;
    std::uint8_t toolType;
    std::uint8_t penButtons;
    std::uint8_t tilt;  // Degrees (0..90) or LI_TILT_UNKNOWN
    std::uint16_t rotation;  // Degrees (0..360) or LI_ROT_UNKNOWN
    float x;
    float y;
    float pressureOrDistance;  // Distance for hover and pressure for contact
    float contactAreaMajor;
    float contactAreaMinor;
  };

  class deinit_t {
  public:
    virtual ~deinit_t() = default;
  };

  struct img_t: std::enable_shared_from_this<img_t> {
  public:
    img_t() = default;

    img_t(img_t &&) = delete;
    img_t(const img_t &) = delete;
    img_t &operator=(img_t &&) = delete;
    img_t &operator=(const img_t &) = delete;

    std::uint8_t *data {};
    std::int32_t width {};
    std::int32_t height {};
    std::int32_t pixel_pitch {};
    std::int32_t row_pitch {};

    std::optional<std::chrono::steady_clock::time_point> frame_timestamp;
    std::optional<std::chrono::steady_clock::time_point> host_processing_timestamp;
    std::optional<std::chrono::steady_clock::time_point> capture_pacing_timestamp;

    virtual ~img_t() = default;
  };

  /**
   * @brief The capture frame a convert() call actually read.
   * @details A capture image that aliases a texture the capture source keeps rewriting
   *          (direct WGC encoder input) can hold newer pixels than its own timestamps by
   *          the time an encoder reads it, or pixels the encoder has already converted.
   */
  struct converted_frame_t {
    bool repeats_previous = false;  ///< Do not encode these pixels: they were already converted from an earlier image, or the frame they belong to could not be identified.
    std::optional<std::chrono::steady_clock::time_point> frame_timestamp;  ///< Replaces the image's frame timestamp when set.
    std::optional<std::chrono::steady_clock::time_point> host_processing_timestamp;  ///< Replaces the image's host processing timestamp when set.
  };

  struct encode_device_t {
    virtual ~encode_device_t() = default;

    virtual int convert(platf::img_t &img) = 0;

    converted_frame_t converted_frame;  ///< What the last convert() read; each call resets it.

    video::sunshine_colorspace_t colorspace;
    bool rtx_hdr_active = false;

    virtual bool supports_rtx_hdr() const {
#ifdef _WIN32
      return true;
#else
      return false;
#endif
    }

    // Authoritative HDR metadata for the stream, resolved once at device creation so the
    // control-channel HDR mode message and the bitstream mastering-display SEI always agree,
    // and so no consumer re-queries a display that may transiently read SDR during a reinit.
    // Only meaningful when colorspace is HDR.
    bool hdr_metadata_valid = false;
    SS_HDR_METADATA hdr_metadata {};
  };

  struct avcodec_encode_device_t: encode_device_t {
    void *data {};
    AVFrame *frame {};

    virtual bool initialize_hardware_device() {
      return true;
    }

    virtual std::shared_ptr<display_t> release_display_lease_for_initialization() {
      return {};
    }

    virtual void restore_display_lease_after_initialization(std::shared_ptr<display_t> display) {
      (void) display;
    }

    virtual bool is_codec_supported(std::string_view name, const video::config_t &config) {
      (void) name;
      (void) config;
      return true;
    }

    int convert(platf::img_t &img) override {
      return -1;
    }

    virtual void apply_colorspace() {
    }

    /**
     * @brief Set the frame to be encoded.
     * @note Implementations must take ownership of 'frame'.
     */
    virtual int set_frame(AVFrame *frame, AVBufferRef *hw_frames_ctx) {
      BOOST_LOG(error) << "Illegal call to hwdevice_t::set_frame(). Did you forget to override it?";
      return -1;
    };

    /**
     * @brief Initialize the hwframes context.
     * @note Implementations may set parameters during initialization of the hwframes context.
     */
    virtual void init_hwframes(AVHWFramesContext *frames) {};

    /**
     * @brief Provides a hook for allow platform-specific code to adjust codec options.
     * @note Implementations may set or modify codec options prior to codec initialization.
     */
    virtual void init_codec_options(AVCodecContext *ctx, AVDictionary **options) {};

    /**
     * @brief Prepare to derive a context.
     * @note Implementations may make modifications required before context derivation
     */
    virtual int prepare_to_derive_context(int hw_device_type) {
      return 0;
    };
  };

  struct nvenc_encode_device_t: encode_device_t {
    virtual bool init_encoder(const video::config_t &client_config, const video::sunshine_colorspace_t &colorspace) = 0;

    virtual bool prepare_to_destroy() {
      return true;
    }

    nvenc::nvenc_base *nvenc = nullptr;
  };

  struct amf_encode_device_t: encode_device_t {
    // Set only by the AMF runtime/component boundary; D3D/capture preparation
    // failures must never authorize an implementation fallback.
    ::amf::lifecycle::initialization_failure_e initialization_failure = ::amf::lifecycle::initialization_failure_e::device_or_capture;
    // Native backends prepare only non-driver state on the capture thread.
    // D3D/AMF construction is invoked by the bounded initialization worker.
    virtual bool initialize_hardware_device() {
      return true;
    }
    virtual bool init_encoder(const video::config_t &client_config, const video::sunshine_colorspace_t &colorspace) = 0;
    virtual bool finish_encoder_initialization(const video::config_t &client_config, const video::sunshine_colorspace_t &colorspace) {
      (void) client_config;
      (void) colorspace;
      return true;
    }

    // Native AMF initialization is watchdog-bounded. A timed-out worker must not
    // retain the capture display generation forever; Windows detaches this lease
    // while Init runs and restores it only after successful ownership transfer.
    virtual std::shared_ptr<display_t> release_display_lease_for_initialization() {
      return {};
    }
    virtual void restore_display_lease_after_initialization(std::shared_ptr<display_t> display) {
      (void) display;
    }

    amf::amf_encoder *amf = nullptr;
  };

  class display_t {
  public:
    std::uint64_t recovery_capture_instance {0};
    /**
     * @brief Callback for when a new image is ready.
     * When display has a new image ready or a timeout occurs, this callback will be called with the image.
     * If a frame was captured, frame_captured will be true. If a timeout occurred, it will be false.
     * @retval true On success
     * @retval false On break request
     */
    using push_captured_image_cb_t = std::function<bool(std::shared_ptr<img_t> &&img, bool frame_captured)>;

    /**
     * @brief Get free image from pool.
     * Calls must be synchronized.
     * Blocks until there is free image in the pool or capture is interrupted.
     * @retval true On success, img_out contains free image
     * @retval false When capture has been interrupted, img_out contains nullptr
     */
    using pull_free_image_cb_t = std::function<bool(std::shared_ptr<img_t> &img_out)>;

    // Capture backends that can preserve frames while absolute-input geometry
    // changes publish their latest immutable mapping here. Other backends keep
    // using the ordinary display fields and their existing reinit behavior.
    virtual std::optional<input_geometry_snapshot_t> input_geometry_snapshot() const {
      return std::nullopt;
    }

    display_t() noexcept:
        offset_x {0},
        offset_y {0},
        env_width {0},
        env_height {0},
        env_logical_width {0},
        env_logical_height {0},
        width {0},
        height {0},
        logical_width {0},
        logical_height {0} {
    }

    /**
     * @brief Capture a frame.
     * @param push_captured_image_cb The callback that is called with captured image,
     * must be called from the same thread as capture()
     * @param pull_free_image_cb Capture backends call this callback to get empty image from the pool.
     * If backend uses multiple threads, calls to this callback must be synchronized.
     * Calls to this callback and push_captured_image_cb must be synchronized as well.
     * @param cursor A pointer to the flag that indicates whether the cursor should be captured as well.
     * @retval capture_e::ok When stopping
     * @retval capture_e::error On error
     * @retval capture_e::reinit When need of reinitialization
     */
    virtual capture_e capture(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb, bool *cursor) = 0;

    virtual std::shared_ptr<img_t> alloc_img() = 0;

    virtual int dummy_img(img_t *img) = 0;

    /**
     * @brief Produce encoder-compatible black frames without opening a capture target.
     * @details Remote Input needs a protocol video stream on every platform, but the
     *          capture lifetime and pacing are platform-independent. Subclasses only
     *          provide their native image allocation and dummy-image initialization.
     */
    capture_e capture_synthetic_black(
      const push_captured_image_cb_t &push_captured_image_cb,
      const pull_free_image_cb_t &pull_free_image_cb,
      int frame_rate
    ) {
      const auto cadence = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::seconds {1}) /
                           std::max(1, frame_rate);

      for (;;) {
        std::shared_ptr<img_t> image;
        if (!pull_free_image_cb(image) || !image) {
          return capture_e::ok;
        }
        if (dummy_img(image.get()) != 0) {
          return capture_e::error;
        }

        const auto captured_at = std::chrono::steady_clock::now();
        image->frame_timestamp = captured_at;
        image->host_processing_timestamp = captured_at;
        if (!push_captured_image_cb(std::move(image), true)) {
          return capture_e::ok;
        }

        std::this_thread::sleep_for(std::max(
          cadence,
          std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::milliseconds {1})
        ));
      }
    }

    virtual std::unique_ptr<avcodec_encode_device_t> make_avcodec_encode_device(pix_fmt_e pix_fmt) {
      return nullptr;
    }

    // Windows legacy AMF alone needs D3D creation deferred into its watchdog.
    // Other AVCodec backends retain their established synchronous behavior.
    virtual std::unique_ptr<avcodec_encode_device_t> make_deferred_avcodec_encode_device(pix_fmt_e pix_fmt) {
      return nullptr;
    }

    virtual std::unique_ptr<nvenc_encode_device_t> make_nvenc_encode_device(pix_fmt_e pix_fmt) {
      return nullptr;
    }

    virtual std::unique_ptr<amf_encode_device_t> make_amf_encode_device(pix_fmt_e pix_fmt) {
      return nullptr;
    }

    virtual bool is_hdr() {
      return false;
    }

    virtual void prepare_for_reinit() {
    }

    /**
     * @brief Commit a source metadata change after all old encoders are gone.
     * @details Called only after capture has returned reinit and all old
     * encoder sessions/references have been released. A backend may then advance
     * its metadata generation and retain its capture resources. False requests
     * the usual complete display recreation. Never use this for a mode change.
     */
    virtual bool commit_pending_capture_metadata() {
      return false;
    }

    /**
     * @brief Ask a sparse capture source for one fresh image.
     * @details Fixed-rate sources may ignore this because another image is
     *          already scheduled.
     */
    virtual void request_refresh() {
    }

    /**
     * @brief Whether capture delivery is driven by source presentation events.
     * @details Event-driven sources need explicit refresh requests when a new
     *          consumer joins. Fixed-rate sources retain the normal queue flow.
     */
    [[nodiscard]] virtual bool is_event_driven_capture() const {
      return false;
    }

    virtual bool get_hdr_metadata(SS_HDR_METADATA &metadata) {
      std::memset(&metadata, 0, sizeof(metadata));
      return false;
    }

    /**
     * @brief Check that a given codec is supported by the display device.
     * @param name The FFmpeg codec name (or similar for non-FFmpeg codecs).
     * @param config The codec configuration.
     * @return `true` if supported, `false` otherwise.
     */
    virtual bool is_codec_supported(std::string_view name, const ::video::config_t &config) {
      return true;
    }

    /**
     * @brief Return the adapter that owns this initialized capture display.
     * @details Platforms without a stable adapter identity leave this empty;
     * callers must preserve their established platform-level cache identity.
     */
    virtual std::optional<adapter_id_t> capture_adapter_id() const {
      return std::nullopt;
    }

    virtual ~display_t() = default;

    // Offsets for when streaming a specific monitor. By default, they are 0.
    int offset_x, offset_y;
    int env_width, env_height;
    int env_logical_width, env_logical_height;

    int width, height;
    int logical_width, logical_height;
    std::string input_output_name;
#ifdef __linux__
    // Connector actually opened, used to verify explicit switches before delivering frames.
    std::string captured_connector;
#endif

  protected:
    // collect capture timing data (at loglevel debug)
    logging::time_delta_periodic_logger sleep_overshoot_logger = {debug, "Frame capture sleep overshoot"};
  };

  void freeInput(void *);

  using input_t = util::safe_ptr<void, freeInput>;

  std::filesystem::path appdata();

  std::string get_mac_address(const std::string_view &address);

  std::string get_local_ip_for_gateway();

  std::string from_sockaddr(const sockaddr *const);
  std::pair<std::uint16_t, std::string> from_sockaddr_ex(const sockaddr *const);

  std::unique_ptr<audio_control_t> audio_control();

  /**
   * @brief Get the display_t instance for the given hwdevice_type.
   * If display_name is empty, use the first monitor that's compatible you can find
   * If you require to use this parameter in a separate thread, make a copy of it.
   * @param hwdevice_type The type of hardware device memory to use for display capture.
   * @param display_name The name of the monitor that SHOULD be displayed
   * @param config Stream configuration
   * @return The display_t instance based on hwdevice_type.
   */
  std::shared_ptr<display_t> display(
    mem_type_e hwdevice_type,
    const std::string &display_name,
    const video::config_t &config,
    const std::optional<adapter_id_t> &required_adapter = std::nullopt
  );

  // A list of names accepted as display_name. Omitting the memory type asks
  // the active platform capture backend for its unfiltered/default view.
  std::vector<std::string> display_names(mem_type_e hwdevice_type = mem_type_e::unknown);

  /**
   * @brief Check if GPUs/drivers have changed since the last call to this function.
   * @return `true` if a change has occurred or if it is unknown whether a change occurred.
   */
  bool needs_encoder_reenumeration();

  namespace bp = boost_process_shim;

  bp::child run_command(bool elevated, bool interactive, const std::string &cmd, boost::filesystem::path &working_dir, const bp::environment &env, FILE *file, std::error_code &ec, bp::group *group);

  enum class thread_priority_e : int {
    low,  ///< Low priority
    normal,  ///< Normal priority
    high,  ///< High priority
    critical  ///< Critical priority
  };
  void adjust_thread_priority(thread_priority_e priority);

  /**
   * @brief Name the current thread for use with development tools.
   * @note On Linux this will be truncated after 15 characters.
   */
  void set_thread_name(std::string_view name);

  void enable_mouse_keys();

  // Allow OS-specific actions to be taken to prepare for streaming
  void streaming_will_start();
  void streaming_will_stop();

  void restart();

  /**
   * @brief Set an environment variable.
   * @param name The name of the environment variable.
   * @param value The value to set the environment variable to.
   * @return 0 on success, non-zero on failure.
   */
  int set_env(const std::string &name, const std::string &value);

  /**
   * @brief Unset an environment variable.
   * @param name The name of the environment variable.
   * @return 0 on success, non-zero on failure.
   */
  int unset_env(const std::string &name);

  struct buffer_descriptor_t {
    const char *buffer;
    size_t size;

    // Constructors required for emplace_back() prior to C++20
    buffer_descriptor_t(const char *buffer, size_t size):
        buffer(buffer),
        size(size) {
    }

    buffer_descriptor_t():
        buffer(nullptr),
        size(0) {
    }
  };

  struct batched_send_info_t {
    // Optional headers to be prepended to each packet
    const char *headers;
    size_t header_size;

    // One or more data buffers to use for the payloads
    //
    // NB: Data buffers must be aligned to payload size!
    std::vector<buffer_descriptor_t> &payload_buffers;
    size_t payload_size;

    // The offset (in header+payload message blocks) in the header and payload
    // buffers to begin sending messages from
    size_t block_offset;

    // The number of header+payload message blocks to send
    size_t block_count;

    std::uintptr_t native_socket;
    boost::asio::ip::address &target_address;
    uint16_t target_port;
    boost::asio::ip::address &source_address;

    // Checked between bounded retries after temporary send-buffer pressure.
    std::function<bool()> send_cancelled {};
    // Output: a rejected segmented batch may be retried as individual packets.
    // Terminal errors, cancellation and exhausted pressure retries forbid that.
    bool allow_fallback {true};
    // Windows only: a segmented message repeatedly would block. The video
    // sender can try individual datagrams on a later frame.
    bool segmented_send_would_block {false};
    // Native error from the failed batch (zero when no socket error is available).
    int socket_error {0};

    /**
     * @brief Returns a payload buffer descriptor for the given payload offset.
     * @param offset The offset in the total payload data (bytes).
     * @return Buffer descriptor describing the region at the given offset.
     */
    buffer_descriptor_t buffer_for_payload_offset(ptrdiff_t offset) {
      for (const auto &desc : payload_buffers) {
        if (offset < desc.size) {
          return {
            desc.buffer + offset,
            desc.size - offset,
          };
        } else {
          offset -= desc.size;
        }
      }
      return {};
    }
  };

  bool send_batch(batched_send_info_t &send_info);

  struct send_info_t {
    const char *header;
    size_t header_size;
    const char *payload;
    size_t payload_size;

    std::uintptr_t native_socket;
    boost::asio::ip::address &target_address;
    uint16_t target_port;
    boost::asio::ip::address &source_address;
    std::function<bool()> send_cancelled {};
    // Windows video recovery attempts each datagram once on the shared sender.
    bool retry_on_pressure {true};
    // Native error from the failed datagram.
    int socket_error {0};
  };

  bool send(send_info_t &send_info);

  enum class qos_data_type_e : int {
    audio,  ///< Audio
    video  ///< Video
  };

  /**
   * @brief Enable QoS on the given socket for traffic to the specified destination.
   * @param native_socket The native socket handle.
   * @param address The destination address for traffic sent on this socket.
   * @param port The destination port for traffic sent on this socket.
   * @param data_type The type of traffic sent on this socket.
   * @param dscp_tagging Specifies whether to enable DSCP tagging on outgoing traffic.
   */
  std::unique_ptr<deinit_t> enable_socket_qos(uintptr_t native_socket, boost::asio::ip::address &address, uint16_t port, qos_data_type_e data_type, bool dscp_tagging);

  /**
   * @brief Open a url in the default web browser.
   * @param url The url to open.
   */
  void open_url(const std::string &url);

  /**
   * @brief Attempt to gracefully terminate a process group.
   * @param native_handle The native handle of the process group.
   * @return `true` if termination was successfully requested.
   */
  bool request_process_group_exit(std::uintptr_t native_handle);

  /**
   * @brief Check if a process group still has running children.
   * @param native_handle The native handle of the process group.
   * @return `true` if processes are still running.
   */
  bool process_group_running(std::uintptr_t native_handle);

  input_t input();
  /**
   * @brief Get the current mouse position on screen
   * @param input The input_t instance to use.
   * @return Screen coordinates of the mouse.
   * @examples
   * auto [x, y] = get_mouse_loc(input);
   * @examples_end
   */
  util::point_t get_mouse_loc(input_t &input);
  void move_mouse(input_t &input, int deltaX, int deltaY);
  void abs_mouse(input_t &input, const touch_port_t &touch_port, float x, float y);
  void button_mouse(input_t &input, int button, bool release);
  void scroll(input_t &input, int distance);
  void hscroll(input_t &input, int distance);
#ifdef _WIN32
  // The active Windows HID backend accepts only whole wheel detents.
  bool mouse_requires_scroll_ticks(input_t &input);
  // HID keyboard keys use the Windows keyboard stack's own repeat handling.
  bool keyboard_uses_native_repeat(input_t &input, std::uint16_t key);
#endif
  void keyboard_update(input_t &input, uint16_t modcode, bool release, uint8_t flags);
  void gamepad_update(input_t &input, int nr, const gamepad_state_t &gamepad_state);
  void unicode(input_t &input, char *utf8, int size);

  typedef deinit_t client_input_t;

  /**
   * @brief Allocate a context to store per-client input data.
   * @param input The global input context.
   * @return A unique pointer to a per-client input data context.
   */
  std::unique_ptr<client_input_t> allocate_client_input_context(input_t &input);

  /**
   * @brief Send a touch event to the OS.
   * @param input The client-specific input context.
   * @param touch_port The current viewport for translating to screen coordinates.
   * @param touch The touch event.
   */
  void touch_update(client_input_t *input, const touch_port_t &touch_port, const touch_input_t &touch);

  /**
   * @brief Send a pen event to the OS.
   * @param input The client-specific input context.
   * @param touch_port The current viewport for translating to screen coordinates.
   * @param pen The pen event.
   */
  void pen_update(client_input_t *input, const touch_port_t &touch_port, const pen_input_t &pen);

  /**
   * @brief Send a gamepad touch event to the OS.
   * @param input The global input context.
   * @param touch The touch event.
   */
  void gamepad_touch(input_t &input, const gamepad_touch_t &touch);

  /**
   * @brief Send a gamepad motion event to the OS.
   * @param input The global input context.
   * @param motion The motion event.
   */
  void gamepad_motion(input_t &input, const gamepad_motion_t &motion);

  /**
   * @brief Send a gamepad battery event to the OS.
   * @param input The global input context.
   * @param battery The battery event.
   */
  void gamepad_battery(input_t &input, const gamepad_battery_t &battery);

  /**
   * @brief Reports DualSense 3.5 mm headset jack & mic mute state to the virtual controller.
   */
  void gamepad_audio_status(input_t &input, const gamepad_audio_status_t &status);

  /**
   * @brief Feeds an Opus-encoded controller microphone frame to the virtual controller's USB mic endpoint.
   */
  void gamepad_mic_audio(input_t &input, const gamepad_mic_audio_t &audio);

  /**
   * @brief Hands the real Steam Controller's firmware attributes to the virtual controller.
   * @details Only a backend that presents a Steam Controller has a use for them (Steam then sees
   *          the real firmware build instead of the virtual device's defaults); every other
   *          backend ignores the call.
   * @param input The global input context.
   * @param attributes The attributes, decoded and sanitised by the input layer.
   */
  void gamepad_attributes(input_t &input, const steam_controller_attributes_t &attributes);

  /**
   * @brief Create a new virtual gamepad.
   * @param input The global input context.
   * @param id The gamepad ID.
   * @param metadata Controller metadata from client (empty if none provided).
   * @param feedback_queue The queue for posting messages back to the client.
   * @return 0 on success.
   */
  int alloc_gamepad(input_t &input, const gamepad_id_t &id, const gamepad_arrival_t &metadata, feedback_queue_t feedback_queue);
  void free_gamepad(input_t &input, int nr);

  /**
   * @brief Get the supported platform capabilities to advertise to the client.
   * @return Capability flags.
   */
  platform_caps::caps_t get_capabilities();

  inline constexpr std::string_view SERVICE_NAME = "Apollo";
  inline constexpr std::string_view SERVICE_TYPE = "_nvstream._tcp";

  namespace publish {
    [[nodiscard]] std::unique_ptr<deinit_t> start();
  }

  [[nodiscard]] std::unique_ptr<deinit_t> init();

  /**
   * @brief Returns the current computer name in UTF-8.
   * @return Computer name or a placeholder upon failure.
   */
  std::string get_host_name();

  /**
   * @brief Gets the supported gamepads for this platform backend.
   * @details This may be called prior to `platf::input()`!
   * @param input Pointer to the platform's `input_t` or `nullptr`.
   * @return Vector of gamepad options and status.
   */
  std::vector<supported_gamepad_t> &supported_gamepads(input_t *input);

  struct high_precision_timer: private boost::noncopyable {
    virtual ~high_precision_timer() = default;

    /**
     * @brief Sleep for the duration
     * @param duration Sleep duration
     */
    virtual void sleep_for(const std::chrono::nanoseconds &duration) = 0;

    /**
     * @brief Check if platform-specific timer backend has been initialized successfully
     * @return `true` on success, `false` on error
     */
    virtual operator bool() = 0;
  };

  /**
   * @brief Create platform-specific timer capable of high-precision sleep
   * @return A unique pointer to timer
   */
  std::unique_ptr<high_precision_timer> create_high_precision_timer();

  std::string
    get_clipboard();

  bool
    set_clipboard(const std::string &content);

  /**
   * @brief Factory for the platform-specific host stats provider.
   *
   * Always returns a usable provider; on platforms without a real
   * implementation, it returns a stub that emits empty samples.
   */
  std::unique_ptr<host_stats_provider_t>
    create_host_stats_provider();

  /** Resolve the render device path used for hardware encoding. */
  std::string resolve_render_device();
  bool has_elevated_privileges(bool all_caps = true);
  [[nodiscard]] bool drop_elevated_privileges(bool all_caps = true);
  [[nodiscard]] bool drop_effective_elevated_privileges(bool all_caps = true);

}  // namespace platf
