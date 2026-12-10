/**
 * @file src/input.cpp
 * @brief Definitions for gamepad, keyboard, and mouse input handling.
 */
#include <cstdint>
extern "C" {
#include <moonlight-common-c/src/Input.h>
#include <moonlight-common-c/src/Limelight.h>
}

// standard includes
#include <atomic>
#include <bitset>
#include <chrono>
#include <cmath>
#include <list>
#include <thread>
#include <unordered_map>

// lib includes
#include <boost/endian/buffers.hpp>

// local includes
#include "config.h"
#include "globals.h"
#include "input.h"
#include "input_geometry_policy.h"
#include "input_scroll_policy.h"
#include "input_validation_policy.h"
#include "logging.h"
#include "mouse_input.h"
#include "platform/common.h"
#include "thread_pool.h"
#include "utility.h"

using namespace std::literals;

namespace input {

  constexpr auto MAX_GAMEPADS = std::min((std::size_t) platf::MAX_GAMEPADS, sizeof(std::int16_t) * 8);

  constexpr auto VKEY_SHIFT = 0x10;
  constexpr auto VKEY_LSHIFT = 0xA0;
  constexpr auto VKEY_RSHIFT = 0xA1;
  constexpr auto VKEY_CONTROL = 0x11;
  constexpr auto VKEY_LCONTROL = 0xA2;
  constexpr auto VKEY_RCONTROL = 0xA3;
  constexpr auto VKEY_MENU = 0x12;
  constexpr auto VKEY_LMENU = 0xA4;
  constexpr auto VKEY_RMENU = 0xA5;

  enum class button_state_e {
    NONE,  ///< No button state
    DOWN,  ///< Button is down
    UP  ///< Button is up
  };

  template<std::size_t N>
  int alloc_id(std::bitset<N> &gamepad_mask) {
    for (int x = 0; x < gamepad_mask.size(); ++x) {
      if (!gamepad_mask[x]) {
        gamepad_mask[x] = true;
        return x;
      }
    }

    return -1;
  }

  template<std::size_t N>
  void free_id(std::bitset<N> &gamepad_mask, int id) {
    gamepad_mask[id] = false;
  }

  /**
   * @brief Convert a little-endian netfloat to a native endianness float.
   * @param f Netfloat value.
   * @return The native endianness float value.
   */
  float from_netfloat(netfloat f) {
    return boost::endian::endian_load<float, sizeof(float), boost::endian::order::little>(f);
  }

  /**
   * @brief Convert a little-endian netfloat to a native endianness float and clamps it.
   * @param f Netfloat value.
   * @param min The minimium value for clamping.
   * @param max The maximum value for clamping.
   * @return Clamped native endianess float value.
   */
  float from_clamped_netfloat(netfloat f, float min, float max) {
    return std::clamp(from_netfloat(f), min, max);
  }

  struct held_key_t {
    uint16_t host_key;
    uint8_t flags;
    uint8_t modifiers;
  };

  struct host_key_t {
    unsigned owners = 0;
    uint16_t key = 0;
    uint8_t flags = 0;
  };
  // Keyboard devices are global, but presses and repeat timers belong to clients.
  static std::unordered_map<uint16_t, host_key_t> host_keys;
  static std::array<std::uint8_t, BUTTON_X2 + 1> mouse_press {};
  // The logical release may precede the host release by 10 ms. Keep ownership
  // until the host receives the release, including during session cleanup.
  static std::array<input_t *, BUTTON_X2 + 1> mouse_press_owner {};

  static platf::input_t platf_input;
  class platform_mouse_backend_t: public mouse_input::backend_t {
  public:
    explicit platform_mouse_backend_t(platf::input_t &input):
        _input(input) {}

    mouse_input::point_t position() const override {
      auto &input = const_cast<platf::input_t &>(_input);
      const auto position = platf::get_mouse_loc(input);
      return {
        static_cast<int>(position.x),
        static_cast<int>(position.y),
      };
    }

    void move_relative(mouse_input::point_t delta) override {
      platf::move_mouse(_input, delta.x, delta.y);
    }

    void move_absolute(const mouse_input::viewport_t &viewport, mouse_input::absolute_position_t position) override {
      const platf::touch_port_t port {viewport.offset_x, viewport.offset_y, viewport.width, viewport.height, 0, 0, viewport.output_name};
      platf::abs_mouse(_input, port, position.x, position.y);
    }

  private:
    platf::input_t &_input;
  };
  static std::unique_ptr<platform_mouse_backend_t> mouse_backend;
  static std::unique_ptr<mouse_input::controller_t> mouse_controller;
  static std::bitset<platf::MAX_GAMEPADS> gamepadMask {};

  void free_gamepad(platf::input_t &platf_input, int id) {
    platf::gamepad_update(platf_input, id, platf::gamepad_state_t {});
    platf::free_gamepad(platf_input, id);

    free_id(gamepadMask, id);
  }

  struct gamepad_t {
    gamepad_t():
        gamepad_state {},
        back_timeout_id {},
        id {-1},
        back_button_state {button_state_e::NONE} {
    }

    ~gamepad_t() {
      if (id >= 0) {
        task_pool.push([id = this->id]() {
          free_gamepad(platf_input, id);
        });
      }
    }

    platf::gamepad_state_t gamepad_state;
    bool guide_key_down = false;
    bool synthetic_home_down = false;

    thread_pool_util::ThreadPool::task_id_t back_timeout_id;
    thread_pool_util::ThreadPool::task_id_t home_release_id {};
    // Cancellation cannot recall a callback already dequeued by the worker.
    // Invalidate it when a timer is replaced or its controller is retired.
    std::uint64_t back_timeout_generation {};
    std::uint64_t home_release_generation {};

    int id;
    bool alloc_failed {};

    // What the client's arrival event said this controller is (both 0 for a controller that
    // arrived through a legacy state packet). They gate the Steam Controller attribute packet.
    std::uint8_t arrival_type {};
    std::uint16_t arrival_capabilities {};
    // A Steam Controller attribute packet that arrived before the slot existed. The client sends
    // it after the arrival event on the same reliable channel, so this should stay empty; holding
    // one packet until the arrival says whether it is wanted costs nothing.
    std::optional<platf::steam_controller_attributes_t> pending_steam_attributes;

    // When emulating the HOME button, we may need to artificially release the back button.
    // Afterwards, the gamepad state on sunshine won't match the state on Moonlight.
    // To prevent Sunshine from sending erroneous input data to the active application,
    // Sunshine forces the button to be in a specific state until the gamepad state matches that of
    // Moonlight once more.
    button_state_e back_button_state;
  };

  // Keep the keyboard binding separate from native Guide and the Back timer.
  // Controller packets and timer releases must not release a held bound key.
  void send_gamepad_state(const gamepad_t &gamepad) {
    auto state = gamepad.gamepad_state;
    if (gamepad.guide_key_down || gamepad.synthetic_home_down) {
      state.buttonFlags |= platf::HOME;
    }
    platf::gamepad_update(platf_input, gamepad.id, state);
  }

  void reset_gamepad(gamepad_t &gamepad) {
    ++gamepad.back_timeout_generation;
    ++gamepad.home_release_generation;
    if (gamepad.home_release_id) {
      task_pool.cancel(gamepad.home_release_id);
      gamepad.home_release_id = nullptr;
    }
    if (gamepad.back_timeout_id) {
      task_pool.cancel(gamepad.back_timeout_id);
      gamepad.back_timeout_id = nullptr;
    }
    if (gamepad.id >= 0) {
      free_gamepad(platf_input, gamepad.id);
      gamepad.id = -1;
    }
    gamepad.alloc_failed = false;
    gamepad.arrival_type = 0;
    gamepad.arrival_capabilities = 0;
    gamepad.pending_steam_attributes.reset();
    gamepad.gamepad_state = {};
    gamepad.guide_key_down = false;
    gamepad.synthetic_home_down = false;
    gamepad.back_button_state = button_state_e::NONE;
  }

  // Admission metadata is retained with queued packets. Permission changes
  // invalidate older Guide presses without changing other input permissions.
  struct queued_input_packet_t {
    std::vector<uint8_t> data;
    uint64_t guide_permission_state = 1;
    bool guide_press_allowed = true;
  };

  struct input_t {
    enum shortkey_e {
      CTRL = 0x1,  ///< Control key
      ALT = 0x2,  ///< Alt key
      SHIFT = 0x4,  ///< Shift key
      SHORTCUT = CTRL | ALT | SHIFT  ///< Shortcut combination
    };

    input_t(
      safe::mail_raw_t::event_t<input::touch_port_t> touch_port_event,
      platf::feedback_queue_t feedback_queue,
      input::guide_button_config_t guide_button
    ):
        shortcutFlags {},
        guide_button_key {guide_button.key},
        guide_button_controller {guide_button.controller},
        gamepads(MAX_GAMEPADS),
        client_context {platf::allocate_client_input_context(platf_input)},
        touch_port_event {std::move(touch_port_event)},
        feedback_queue {std::move(feedback_queue)},
        input_queue_task_scheduled {false},
        mouse_left_button_timeout {},
        touch_port {{0, 0, 0, 0}, 0, 0, 1.0f, 1.0f, 0, 0},
        accumulated_vscroll_delta {},
        accumulated_hscroll_delta {} {
    }

    // Keep track of alt+ctrl+shift key combo
    int shortcutFlags;
    std::unordered_map<uint16_t, held_key_t> keys;
    task_pool_util::TaskPool::task_id_t key_press_repeat_id {};
    uint16_t repeating_key = 0;

    // Captured from this session's effective app/client configuration at launch.
    // A later reload cannot retarget a held press or change its release key.
    const int guide_button_key;
    const int guide_button_controller;
    bool guide_key_pressed = false;

    std::vector<gamepad_t> gamepads;
    // Only the input worker owns gamepads; the control thread reads this summary.
    std::atomic_uint32_t allocated_gamepads {0};
    controller_speaker_pcm::owner_bindings speaker_bindings;
    std::unique_ptr<platf::client_input_t> client_context;

    safe::mail_raw_t::event_t<input::touch_port_t> touch_port_event;
    platf::feedback_queue_t feedback_queue;
    bool persist_gamepads = false;

    // Low bit permits synthetic Guide; upper bits identify permission changes.
    std::atomic_uint64_t guide_permission_state {1};
    std::list<queued_input_packet_t> input_queue;
    std::mutex input_queue_lock;
    std::atomic_bool input_queue_task_scheduled;
    // Protected by input_queue_lock; reset permanently closes this context.
    bool input_closed = false;

    geometry::transport_t geometry_transport;
    // The worker consumes only newer touch-port event versions.
    std::uint64_t observed_touch_port_event_generation {};

    thread_pool_util::ThreadPool::task_id_t mouse_left_button_timeout;
    bool mouse_left_button_delay = true;

    input::touch_port_t touch_port;

    int32_t accumulated_vscroll_delta;
    int32_t accumulated_hscroll_delta;
  };

  struct validated_input_packet_t {
    std::uint32_t magic = 0;
    std::size_t total_size = 0;
  };

  struct packet_size_bounds_t {
    std::size_t min_total_size = 0;
    std::size_t max_total_size = 0;
  };

  std::optional<packet_size_bounds_t> packet_size_bounds(std::uint32_t magic) {
    switch (magic) {
      case MOUSE_MOVE_REL_MAGIC_GEN5:
        return packet_size_bounds_t {sizeof(NV_REL_MOUSE_MOVE_PACKET), sizeof(NV_REL_MOUSE_MOVE_PACKET)};
      case MOUSE_MOVE_ABS_MAGIC:
        return packet_size_bounds_t {sizeof(NV_ABS_MOUSE_MOVE_PACKET), sizeof(NV_ABS_MOUSE_MOVE_PACKET)};
      case MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5:
      case MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5:
        return packet_size_bounds_t {sizeof(NV_MOUSE_BUTTON_PACKET), sizeof(NV_MOUSE_BUTTON_PACKET)};
      case SCROLL_MAGIC_GEN5:
        return packet_size_bounds_t {sizeof(NV_SCROLL_PACKET), sizeof(NV_SCROLL_PACKET)};
      case SS_HSCROLL_MAGIC:
        return packet_size_bounds_t {sizeof(SS_HSCROLL_PACKET), sizeof(SS_HSCROLL_PACKET)};
      case KEY_DOWN_EVENT_MAGIC:
      case KEY_UP_EVENT_MAGIC:
        return packet_size_bounds_t {sizeof(NV_KEYBOARD_PACKET), sizeof(NV_KEYBOARD_PACKET)};
      case UTF8_TEXT_EVENT_MAGIC:
        return packet_size_bounds_t {sizeof(NV_INPUT_HEADER), sizeof(NV_UNICODE_PACKET)};
      case MULTI_CONTROLLER_MAGIC_GEN5:
        return packet_size_bounds_t {sizeof(NV_MULTI_CONTROLLER_PACKET), sizeof(NV_MULTI_CONTROLLER_PACKET)};
      case SS_TOUCH_MAGIC:
        return packet_size_bounds_t {sizeof(SS_TOUCH_PACKET), sizeof(SS_TOUCH_PACKET)};
      case SS_PEN_MAGIC:
        return packet_size_bounds_t {sizeof(SS_PEN_PACKET), sizeof(SS_PEN_PACKET)};
      case SS_CONTROLLER_ARRIVAL_MAGIC:
        return packet_size_bounds_t {sizeof(SS_CONTROLLER_ARRIVAL_PACKET), sizeof(SS_CONTROLLER_ARRIVAL_PACKET)};
      case SS_CONTROLLER_TOUCH_MAGIC:
        return packet_size_bounds_t {sizeof(SS_CONTROLLER_TOUCH_PACKET), sizeof(SS_CONTROLLER_TOUCH_PACKET)};
      case SS_CONTROLLER_MOTION_MAGIC:
        return packet_size_bounds_t {sizeof(SS_CONTROLLER_MOTION_PACKET), sizeof(SS_CONTROLLER_MOTION_PACKET)};
      case SS_CONTROLLER_BATTERY_MAGIC:
        return packet_size_bounds_t {sizeof(SS_CONTROLLER_BATTERY_PACKET), sizeof(SS_CONTROLLER_BATTERY_PACKET)};
      case SS_STEAM_CONTROLLER_ATTRIBUTES_MAGIC:
        return packet_size_bounds_t {sizeof(SS_STEAM_CONTROLLER_ATTRIBUTES_PACKET), sizeof(SS_STEAM_CONTROLLER_ATTRIBUTES_PACKET)};
      default:
        return std::nullopt;
    }
  }

  std::optional<validated_input_packet_t> validate_packet(const std::vector<std::uint8_t> &input_data) {
    const auto payload = std::string_view {
      reinterpret_cast<const char *>(input_data.data()),
      input_data.size()
    };
    const auto declared_size = util::packet::read_u32_be(payload, 0);
    const auto magic = util::packet::read_u32_le(payload, sizeof(std::uint32_t));
    if (!declared_size || !magic) {
      BOOST_LOG(warning) << "Ignoring short input packet (" << input_data.size() << " bytes)";
      return std::nullopt;
    }

    const auto total_size = static_cast<std::size_t>(*declared_size) + sizeof(std::uint32_t);
    if (total_size != input_data.size()) {
      BOOST_LOG(warning) << "Ignoring malformed input packet for magic 0x" << util::hex(*magic).to_string_view()
                         << " (declared=" << total_size << ", actual=" << input_data.size() << ')';
      return std::nullopt;
    }

    const auto bounds = packet_size_bounds(*magic);
    if (!bounds) {
      BOOST_LOG(warning) << "Ignoring unknown input packet magic 0x" << util::hex(*magic).to_string_view();
      return std::nullopt;
    }

    if (total_size < bounds->min_total_size || total_size > bounds->max_total_size) {
      auto expected_size = std::to_string(bounds->min_total_size);
      if (bounds->min_total_size != bounds->max_total_size) {
        expected_size += "-" + std::to_string(bounds->max_total_size);
      }
      BOOST_LOG(warning) << "Ignoring malformed input packet for magic 0x" << util::hex(*magic).to_string_view()
                         << " (size=" << total_size << ", expected " << expected_size << ')';
      return std::nullopt;
    }

    return validated_input_packet_t {*magic, total_size};
  }

  /**
   * @brief Apply shortcut based on VKEY
   * @param keyCode The VKEY code
   * @return 0 if no shortcut applied, > 0 if shortcut applied.
   */
  inline int apply_shortcut(short keyCode) {
    constexpr auto VK_F1_LOCAL = 0x70;
    constexpr auto VK_F13_LOCAL = 0x7C;

    BOOST_LOG(verbose) << "Apply Shortcut: 0x"sv << util::hex((std::uint8_t) keyCode).to_string_view();

    if (keyCode >= VK_F1_LOCAL && keyCode <= VK_F13_LOCAL) {
      mail::man->event<int>(mail::switch_display)->raise(keyCode - VK_F1_LOCAL);
      return 1;
    }

    switch (keyCode) {
      case 0x4E /* VKEY_N */:
        display_cursor = !display_cursor;
        return 1;
    }

    return 0;
  }

  void print(PNV_REL_MOUSE_MOVE_PACKET packet) {
    BOOST_LOG(verbose)
      << "--begin relative mouse move packet--"sv << std::endl
      << "deltaX ["sv << util::endian::big(packet->deltaX) << ']' << std::endl
      << "deltaY ["sv << util::endian::big(packet->deltaY) << ']' << std::endl
      << "--end relative mouse move packet--"sv;
  }

  void print(PNV_ABS_MOUSE_MOVE_PACKET packet) {
    BOOST_LOG(verbose)
      << "--begin absolute mouse move packet--"sv << std::endl
      << "x      ["sv << util::endian::big(packet->x) << ']' << std::endl
      << "y      ["sv << util::endian::big(packet->y) << ']' << std::endl
      << "width  ["sv << util::endian::big(packet->width) << ']' << std::endl
      << "height ["sv << util::endian::big(packet->height) << ']' << std::endl
      << "--end absolute mouse move packet--"sv;
  }

  void print(PNV_MOUSE_BUTTON_PACKET packet) {
    BOOST_LOG(verbose)
      << "--begin mouse button packet--"sv << std::endl
      << "action ["sv << util::hex(packet->header.magic).to_string_view() << ']' << std::endl
      << "button ["sv << util::hex(packet->button).to_string_view() << ']' << std::endl
      << "--end mouse button packet--"sv;
  }

  void print(PNV_SCROLL_PACKET packet) {
    BOOST_LOG(verbose)
      << "--begin mouse scroll packet--"sv << std::endl
      << "scrollAmt1 ["sv << util::endian::big(packet->scrollAmt1) << ']' << std::endl
      << "--end mouse scroll packet--"sv;
  }

  void print(PSS_HSCROLL_PACKET packet) {
    BOOST_LOG(verbose)
      << "--begin mouse hscroll packet--"sv << std::endl
      << "scrollAmount ["sv << util::endian::big(packet->scrollAmount) << ']' << std::endl
      << "--end mouse hscroll packet--"sv;
  }

  void print(PNV_KEYBOARD_PACKET packet) {
    BOOST_LOG(verbose)
      << "--begin keyboard packet--"sv << std::endl
      << "keyAction ["sv << util::hex(packet->header.magic).to_string_view() << ']' << std::endl
      << "keyCode ["sv << util::hex(packet->keyCode).to_string_view() << ']' << std::endl
      << "modifiers ["sv << util::hex(packet->modifiers).to_string_view() << ']' << std::endl
      << "flags ["sv << util::hex(packet->flags).to_string_view() << ']' << std::endl
      << "--end keyboard packet--"sv;
  }

  void print(PNV_UNICODE_PACKET packet) {
    std::string text(packet->text, util::endian::big(packet->header.size) - sizeof(packet->header.magic));
    BOOST_LOG(verbose)
      << "--begin unicode packet--"sv << std::endl
      << "text ["sv << text << ']' << std::endl
      << "--end unicode packet--"sv;
  }

  void print(PNV_MULTI_CONTROLLER_PACKET packet) {
    // Moonlight spams controller packet even when not necessary
    BOOST_LOG(verbose)
      << "--begin controller packet--"sv << std::endl
      << "controllerNumber ["sv << packet->controllerNumber << ']' << std::endl
      << "activeGamepadMask ["sv << util::hex(packet->activeGamepadMask).to_string_view() << ']' << std::endl
      << "buttonFlags ["sv << util::hex((uint32_t) packet->buttonFlags | (packet->buttonFlags2 << 16)).to_string_view() << ']' << std::endl
      << "leftTrigger ["sv << util::hex(packet->leftTrigger).to_string_view() << ']' << std::endl
      << "rightTrigger ["sv << util::hex(packet->rightTrigger).to_string_view() << ']' << std::endl
      << "leftStickX ["sv << packet->leftStickX << ']' << std::endl
      << "leftStickY ["sv << packet->leftStickY << ']' << std::endl
      << "rightStickX ["sv << packet->rightStickX << ']' << std::endl
      << "rightStickY ["sv << packet->rightStickY << ']' << std::endl
      << "--end controller packet--"sv;
  }

  /**
   * @brief Prints a touch packet.
   * @param packet The touch packet.
   */
  void print(PSS_TOUCH_PACKET packet) {
    BOOST_LOG(verbose)
      << "--begin touch packet--"sv << std::endl
      << "eventType ["sv << util::hex(packet->eventType).to_string_view() << ']' << std::endl
      << "pointerId ["sv << util::hex(packet->pointerId).to_string_view() << ']' << std::endl
      << "x ["sv << from_netfloat(packet->x) << ']' << std::endl
      << "y ["sv << from_netfloat(packet->y) << ']' << std::endl
      << "pressureOrDistance ["sv << from_netfloat(packet->pressureOrDistance) << ']' << std::endl
      << "contactAreaMajor ["sv << from_netfloat(packet->contactAreaMajor) << ']' << std::endl
      << "contactAreaMinor ["sv << from_netfloat(packet->contactAreaMinor) << ']' << std::endl
      << "rotation ["sv << (uint32_t) packet->rotation << ']' << std::endl
      << "--end touch packet--"sv;
  }

  /**
   * @brief Prints a pen packet.
   * @param packet The pen packet.
   */
  void print(PSS_PEN_PACKET packet) {
    BOOST_LOG(verbose)
      << "--begin pen packet--"sv << std::endl
      << "eventType ["sv << util::hex(packet->eventType).to_string_view() << ']' << std::endl
      << "toolType ["sv << util::hex(packet->toolType).to_string_view() << ']' << std::endl
      << "penButtons ["sv << util::hex(packet->penButtons).to_string_view() << ']' << std::endl
      << "x ["sv << from_netfloat(packet->x) << ']' << std::endl
      << "y ["sv << from_netfloat(packet->y) << ']' << std::endl
      << "pressureOrDistance ["sv << from_netfloat(packet->pressureOrDistance) << ']' << std::endl
      << "contactAreaMajor ["sv << from_netfloat(packet->contactAreaMajor) << ']' << std::endl
      << "contactAreaMinor ["sv << from_netfloat(packet->contactAreaMinor) << ']' << std::endl
      << "rotation ["sv << (uint32_t) packet->rotation << ']' << std::endl
      << "tilt ["sv << (uint32_t) packet->tilt << ']' << std::endl
      << "--end pen packet--"sv;
  }

  /**
   * @brief Prints a controller arrival packet.
   * @param packet The controller arrival packet.
   */
  void print(PSS_CONTROLLER_ARRIVAL_PACKET packet) {
    BOOST_LOG(verbose)
      << "--begin controller arrival packet--"sv << std::endl
      << "controllerNumber ["sv << (uint32_t) packet->controllerNumber << ']' << std::endl
      << "type ["sv << util::hex(packet->type).to_string_view() << ']' << std::endl
      << "capabilities ["sv << util::hex(packet->capabilities).to_string_view() << ']' << std::endl
      << "supportedButtonFlags ["sv << util::hex(packet->supportedButtonFlags).to_string_view() << ']' << std::endl
      << "--end controller arrival packet--"sv;
  }

  /**
   * @brief Prints a controller touch packet.
   * @param packet The controller touch packet.
   */
  void print(PSS_CONTROLLER_TOUCH_PACKET packet) {
    BOOST_LOG(verbose)
      << "--begin controller touch packet--"sv << std::endl
      << "controllerNumber ["sv << (uint32_t) packet->controllerNumber << ']' << std::endl
      << "eventType ["sv << util::hex(packet->eventType).to_string_view() << ']' << std::endl
      << "pointerId ["sv << util::hex(packet->pointerId).to_string_view() << ']' << std::endl
      << "x ["sv << from_netfloat(packet->x) << ']' << std::endl
      << "y ["sv << from_netfloat(packet->y) << ']' << std::endl
      << "pressure ["sv << from_netfloat(packet->pressure) << ']' << std::endl
      << "--end controller touch packet--"sv;
  }

  /**
   * @brief Prints a controller motion packet.
   * @param packet The controller motion packet.
   */
  void print(PSS_CONTROLLER_MOTION_PACKET packet) {
    BOOST_LOG(verbose)
      << "--begin controller motion packet--"sv << std::endl
      << "controllerNumber ["sv << util::hex(packet->controllerNumber).to_string_view() << ']' << std::endl
      << "motionType ["sv << util::hex(packet->motionType).to_string_view() << ']' << std::endl
      << "x ["sv << from_netfloat(packet->x) << ']' << std::endl
      << "y ["sv << from_netfloat(packet->y) << ']' << std::endl
      << "z ["sv << from_netfloat(packet->z) << ']' << std::endl
      << "--end controller motion packet--"sv;
  }

  /**
   * @brief Prints a controller battery packet.
   * @param packet The controller battery packet.
   */
  void print(PSS_CONTROLLER_BATTERY_PACKET packet) {
    BOOST_LOG(verbose)
      << "--begin controller battery packet--"sv << std::endl
      << "controllerNumber ["sv << util::hex(packet->controllerNumber).to_string_view() << ']' << std::endl
      << "batteryState ["sv << util::hex(packet->batteryState).to_string_view() << ']' << std::endl
      << "batteryPercentage ["sv << util::hex(packet->batteryPercentage).to_string_view() << ']' << std::endl
      << "--end controller battery packet--"sv;
  }

  /**
   * @brief Prints a Steam Controller attributes packet.
   * @param packet The attributes packet.
   */
  void print(PSS_STEAM_CONTROLLER_ATTRIBUTES_PACKET packet) {
    BOOST_LOG(verbose)
      << "--begin steam controller attributes packet--"sv << std::endl
      << "controllerNumber ["sv << util::hex(packet->controllerNumber).to_string_view() << ']' << std::endl
      << "transport ["sv << util::hex(packet->transport).to_string_view() << ']' << std::endl
      << "validMask ["sv << util::hex(packet->validMask).to_string_view() << ']' << std::endl
      << "firmwareBuildTime ["sv << util::hex(util::endian::little(packet->firmwareBuildTime)).to_string_view() << ']' << std::endl
      << "bootloaderBuildTime ["sv << util::hex(util::endian::little(packet->bootloaderBuildTime)).to_string_view() << ']' << std::endl
      << "boardRevision ["sv << util::hex(util::endian::little(packet->boardRevision)).to_string_view() << ']' << std::endl
      << "capabilities ["sv << util::hex(util::endian::little(packet->capabilities)).to_string_view() << ']' << std::endl
      << "radioFirmwareBuildTime ["sv << util::hex(util::endian::little(packet->radioFirmwareBuildTime)).to_string_view() << ']' << std::endl
      << "dongleFirmwareBuildTime ["sv << util::hex(util::endian::little(packet->dongleFirmwareBuildTime)).to_string_view() << ']' << std::endl
      << "--end steam controller attributes packet--"sv;
  }

  void print(void *payload) {
    auto header = (PNV_INPUT_HEADER) payload;

    switch (util::endian::little(header->magic)) {
      case MOUSE_MOVE_REL_MAGIC_GEN5:
        print((PNV_REL_MOUSE_MOVE_PACKET) payload);
        break;
      case MOUSE_MOVE_ABS_MAGIC:
        print((PNV_ABS_MOUSE_MOVE_PACKET) payload);
        break;
      case MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5:
      case MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5:
        print((PNV_MOUSE_BUTTON_PACKET) payload);
        break;
      case SCROLL_MAGIC_GEN5:
        print((PNV_SCROLL_PACKET) payload);
        break;
      case SS_HSCROLL_MAGIC:
        print((PSS_HSCROLL_PACKET) payload);
        break;
      case KEY_DOWN_EVENT_MAGIC:
      case KEY_UP_EVENT_MAGIC:
        print((PNV_KEYBOARD_PACKET) payload);
        break;
      case UTF8_TEXT_EVENT_MAGIC:
        print((PNV_UNICODE_PACKET) payload);
        break;
      case MULTI_CONTROLLER_MAGIC_GEN5:
        print((PNV_MULTI_CONTROLLER_PACKET) payload);
        break;
      case SS_TOUCH_MAGIC:
        print((PSS_TOUCH_PACKET) payload);
        break;
      case SS_PEN_MAGIC:
        print((PSS_PEN_PACKET) payload);
        break;
      case SS_CONTROLLER_ARRIVAL_MAGIC:
        print((PSS_CONTROLLER_ARRIVAL_PACKET) payload);
        break;
      case SS_CONTROLLER_TOUCH_MAGIC:
        print((PSS_CONTROLLER_TOUCH_PACKET) payload);
        break;
      case SS_CONTROLLER_MOTION_MAGIC:
        print((PSS_CONTROLLER_MOTION_PACKET) payload);
        break;
      case SS_CONTROLLER_BATTERY_MAGIC:
        print((PSS_CONTROLLER_BATTERY_PACKET) payload);
        break;
      case SS_STEAM_CONTROLLER_ATTRIBUTES_MAGIC:
        print((PSS_STEAM_CONTROLLER_ATTRIBUTES_PACKET) payload);
        break;
    }
  }

  void passthrough(std::shared_ptr<input_t> &input, PNV_REL_MOUSE_MOVE_PACKET packet) {
    if (!config::input.mouse) {
      return;
    }

    input->mouse_left_button_delay = false;
    mouse_controller->move_relative({util::endian::big(packet->deltaX), util::endian::big(packet->deltaY)});
  }

  geometry::contact_event_e geometry_contact_event(const std::uint8_t event_type) {
    switch (event_type) {
      case LI_TOUCH_EVENT_HOVER:
        return geometry::contact_event_e::hover;
      case LI_TOUCH_EVENT_DOWN:
        return geometry::contact_event_e::down;
      case LI_TOUCH_EVENT_MOVE:
        return geometry::contact_event_e::move;
      case LI_TOUCH_EVENT_UP:
        return geometry::contact_event_e::up;
      case LI_TOUCH_EVENT_CANCEL:
        return geometry::contact_event_e::cancel;
      case LI_TOUCH_EVENT_CANCEL_ALL:
        return geometry::contact_event_e::cancel_all;
      default:
        return geometry::contact_event_e::other;
    }
  }

  void cancel_geometry_contacts(input_t &input) {
    if (!input.client_context) return;
    platf::touch_input_t touch {};
    touch.eventType = LI_TOUCH_EVENT_CANCEL_ALL;
    platf::touch_update(input.client_context.get(), {}, touch);
    platf::pen_input_t pen {};
    pen.eventType = LI_TOUCH_EVENT_CANCEL_ALL;
    platf::pen_update(input.client_context.get(), {}, pen);
  }

  void refresh_input_geometry(const std::shared_ptr<input_t> &input) {
    if (!input) return;
    {
      std::lock_guard<std::mutex> lock(input->input_queue_lock);
      if (input->input_closed) return;
    }
    const auto latest = input->touch_port_event->view_if_newer(input->observed_touch_port_event_generation);
    if (!latest) return;
    const platf::input_geometry_snapshot_t snapshot {
      latest->capture_generation,
      latest->geometry_sequence,
      latest->geometry_valid,
      latest->geometry_target,
      latest->offset_x,
      latest->offset_y,
      latest->env_width,
      latest->env_height,
    };
    input->geometry_transport.refresh_from_event(snapshot, input->touch_port, *latest, [&] {
      // Runs before replacing the map, on the serialized input worker.
      cancel_geometry_contacts(*input);
    });
  }

  /**
   * @brief Converts client coordinates on the specified surface into screen coordinates.
   * @param input The input context.
   * @param val The cartesian coordinate pair to convert.
   * @param size The size of the client's surface containing the value.
   * @return The host-relative coordinate pair if a touchport is available.
   */
  std::optional<std::pair<float, float>> client_to_touchport(std::shared_ptr<input_t> &input, const std::pair<float, float> &val, const std::pair<float, float> &size) {
    auto &touch_port = input->touch_port;
    if (!touch_port) {
      BOOST_LOG(verbose) << "Ignoring absolute input while capture geometry is unavailable"sv;
      return std::nullopt;
    }

    auto scalarX = touch_port.width / size.first;
    auto scalarY = touch_port.height / size.second;

    float x = std::clamp(val.first, 0.0f, size.first) * scalarX;
    float y = std::clamp(val.second, 0.0f, size.second) * scalarY;

    auto offsetX = touch_port.client_offsetX;
    auto offsetY = touch_port.client_offsetY;

    x = std::clamp(x, offsetX, (size.first * scalarX) - offsetX);
    y = std::clamp(y, offsetY, (size.second * scalarY) - offsetY);

    /*
    x and y here below have the coordinates of the surface of the streaming resolution,
    and are dependent on how that comes configured from the client (scalar_inv is calculated
    from the proportion of that and the device's **physical** size).
    */
    x = (x - offsetX) * touch_port.scalar_inv;
    y = (y - offsetY) * touch_port.scalar_inv;

    /*
    This final operation is a bit weird and has been brought about with lots of trial and error. A better
    way to do this may exist.

    Basically, this is what makes the touchscreen map to the coordinates inputtino expects properly.
    Since inputtino's dimensions are now logical (because scaling breaks everything otherwise), using the previous
    x and y coordinates would be incorrect when screens are scaled, because the touch port is smaller (or larger)
    by a factor (that factor is touch_port.scalar_tpcoords), and that factor must be used to account for that difference
    when moving the cursor. Otherwise, it will move either slower or faster than your finger proportionally to
    scalar_tpcoords, and be offset *inversely* proportionally to scalar_tpcoords. So you must account for both differences
    by multiplying and dividing.
    */
    // Linux input backends expect desktop-relative coordinates here.
    // Windows/macOS apply monitor offsets in platform code, so adding offsets here
    // would double-apply them and clamp input to edges.
#ifdef __linux__
    float final_x = (x + touch_port.offset_x * touch_port.scalar_tpcoords) / touch_port.scalar_tpcoords;
    float final_y = (y + touch_port.offset_y * touch_port.scalar_tpcoords) / touch_port.scalar_tpcoords;
#else
    float final_x = x / touch_port.scalar_tpcoords;
    float final_y = y / touch_port.scalar_tpcoords;
#endif
    return std::pair {final_x, final_y};
  }

  /**
   * @brief Multiply a polar coordinate pair by a cartesian scaling factor.
   * @param r The radial coordinate.
   * @param angle The angular coordinate (radians).
   * @param scalar The scalar cartesian coordinate pair.
   * @return The scaled radial coordinate.
   */
  float multiply_polar_by_cartesian_scalar(float r, float angle, const std::pair<float, float> &scalar) {
    // Convert polar to cartesian coordinates
    float x = r * std::cos(angle);
    float y = r * std::sin(angle);

    // Scale the values
    x *= scalar.first;
    y *= scalar.second;

    // Convert the result back to a polar radial coordinate
    return std::sqrt(std::pow(x, 2) + std::pow(y, 2));
  }

  std::pair<float, float> scale_client_contact_area(const std::pair<float, float> &val, uint16_t rotation, const std::pair<float, float> &scalar) {
    // If the rotation is unknown, we'll just scale both axes equally by using
    // a 45-degree angle for our scaling calculations
    float angle = rotation == LI_ROT_UNKNOWN ? (M_PI / 4) : (rotation * (M_PI / 180));

    // If we have a major but not a minor axis, treat the touch as circular
    float major = val.first;
    float minor = val.second != 0.0f ? val.second : val.first;

    // The minor axis is perpendicular to major axis so the angle must be rotated by 90 degrees
    return {multiply_polar_by_cartesian_scalar(major, angle, scalar), multiply_polar_by_cartesian_scalar(minor, angle + (M_PI / 2), scalar)};
  }

  void passthrough(std::shared_ptr<input_t> &input, PNV_ABS_MOUSE_MOVE_PACKET packet) {
    if (!config::input.mouse) {
      return;
    }

    input->mouse_left_button_delay = true;

    float x = util::endian::big(packet->x);
    float y = util::endian::big(packet->y);

    // Prevent divide by zero
    // Don't expect it to happen, but just in case
    if (!packet->width || !packet->height) {
      BOOST_LOG(warning) << "Moonlight passed invalid dimensions"sv;

      return;
    }

    auto width = (float) util::endian::big(packet->width);
    auto height = (float) util::endian::big(packet->height);

    auto tpcoords = client_to_touchport(input, {x, y}, {width, height});
    if (!tpcoords) {
      return;
    }

    auto &touch_port = input->touch_port;

    int touch_port_dim_x;
    int touch_port_dim_y;
    if (touch_port.env_logical_width != 0 && touch_port.env_logical_height != 0) {
      touch_port_dim_x = touch_port.env_logical_width;
      touch_port_dim_y = touch_port.env_logical_height;
    } else {
      touch_port_dim_x = touch_port.env_width;
      touch_port_dim_y = touch_port.env_height;
    }

    platf::touch_port_t abs_port {
      touch_port.offset_x,
      touch_port.offset_y,
      touch_port_dim_x,
      touch_port_dim_y
    };

    mouse_controller->move_absolute(
      {abs_port.offset_x, abs_port.offset_y, abs_port.width, abs_port.height, touch_port.output_name},
      {tpcoords->first, tpcoords->second}
    );
  }

  void passthrough(std::shared_ptr<input_t> &input, PNV_MOUSE_BUTTON_PACKET packet) {
    auto release = util::endian::little(packet->header.magic) == MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5;
    if (!config::input.mouse && !release) {
      return;
    }
    auto button = util::endian::big(packet->button);
    if (button <= 0 || button >= mouse_press.size()) {
      return;
    }
    if (button > 0 && button < mouse_press.size()) {
      // An overlapping press from another client may have been ignored below.
      // Its release must not change the accepted owner's logical state or
      // leave that owner's delayed host release without a responsible timer.
      if (release && mouse_press_owner[button] != input.get()) {
        return;
      }
      if (mouse_press[button] != release) {
        // button state is already what we want
        return;
      }

      mouse_press[button] = !release;
    }
    /**
     * When Moonlight sends mouse input through absolute coordinates,
     * it's possible that BUTTON_RIGHT is pressed down immediately after releasing BUTTON_LEFT.
     * As a result, Sunshine will left-click on hyperlinks in the browser before right-clicking
     *
     * This can be solved by delaying BUTTON_LEFT, however, any delay on input is undesirable during gaming
     * As a compromise, Sunshine will only put delays on BUTTON_LEFT when
     * absolute mouse coordinates have been sent.
     *
     * Try to make sure BUTTON_RIGHT gets called before BUTTON_LEFT is released.
     *
     * Keep the coordinate mode separate from the pending task so a mouse
     * move cannot discard the handle needed to cancel a delayed release.
     */
    if (button == BUTTON_LEFT && release && input->mouse_left_button_delay && !input->mouse_left_button_timeout) {
      auto f = [input]() {
        input->mouse_left_button_timeout = nullptr;
        if (mouse_press[BUTTON_LEFT] || mouse_press_owner[BUTTON_LEFT] != input.get()) {
          // A newer press must not be released by this old timer.
          return;
        }
        platf::button_mouse(platf_input, BUTTON_LEFT, true);
        mouse_press_owner[BUTTON_LEFT] = nullptr;
      };

      input->mouse_left_button_timeout = task_pool.pushDelayed(std::move(f), 10ms).task_id;

      return;
    }
    if (
      button == BUTTON_RIGHT && !release && input->mouse_left_button_delay &&
      input->mouse_left_button_timeout
    ) {
      platf::button_mouse(platf_input, BUTTON_RIGHT, false);
      platf::button_mouse(platf_input, BUTTON_RIGHT, true);

      mouse_press[BUTTON_RIGHT] = false;
      mouse_press_owner[BUTTON_RIGHT] = nullptr;

      return;
    }

    platf::button_mouse(platf_input, button, release);
    if (button > 0 && button < mouse_press_owner.size()) {
      mouse_press_owner[button] = release ? nullptr : input.get();
    }
  }

  short map_keycode(short keycode) {
    auto it = config::input.keybindings.find(keycode);
    if (it != std::end(config::input.keybindings)) {
      return it->second;
    }

    return keycode;
  }

  /**
   * @brief Update flags for keyboard shortcut combo's
   */
  inline void update_shortcutFlags(int *flags, short keyCode, bool release) {
    switch (keyCode) {
      case VKEY_SHIFT:
      case VKEY_LSHIFT:
      case VKEY_RSHIFT:
        if (release) {
          *flags &= ~input_t::SHIFT;
        } else {
          *flags |= input_t::SHIFT;
        }
        break;
      case VKEY_CONTROL:
      case VKEY_LCONTROL:
      case VKEY_RCONTROL:
        if (release) {
          *flags &= ~input_t::CTRL;
        } else {
          *flags |= input_t::CTRL;
        }
        break;
      case VKEY_MENU:
      case VKEY_LMENU:
      case VKEY_RMENU:
        if (release) {
          *flags &= ~input_t::ALT;
        } else {
          *flags |= input_t::ALT;
        }
        break;
    }
  }

  bool is_modifier(uint16_t keyCode) {
    switch (keyCode) {
      case VKEY_SHIFT:
      case VKEY_LSHIFT:
      case VKEY_RSHIFT:
      case VKEY_CONTROL:
      case VKEY_LCONTROL:
      case VKEY_RCONTROL:
      case VKEY_MENU:
      case VKEY_LMENU:
      case VKEY_RMENU:
        return true;
      default:
        return false;
    }
  }

  // Generic modifiers and their left-hand aliases address the same host key.
  uint16_t host_keycode(uint16_t key) {
    switch (key) {
      case VKEY_SHIFT:
        return VKEY_LSHIFT;
      case VKEY_CONTROL:
        return VKEY_LCONTROL;
      case VKEY_MENU:
        return VKEY_LMENU;
      default:
        return key;
    }
  }

  void refresh_shortcut_flags(input_t &input) {
    input.shortcutFlags = 0;
    for (const auto &[key, held] : input.keys) {
      // Match the host key injected at key-down, even if its mapping changes.
      update_shortcutFlags(&input.shortcutFlags, held.host_key, false);
    }
  }

  void release_key(const held_key_t &key) {
    auto it = host_keys.find(host_keycode(key.host_key));
    if (it != host_keys.end() && --it->second.owners == 0) {
      platf::keyboard_update(platf_input, it->second.key, true, it->second.flags);
      host_keys.erase(it);
    }
  }

  void send_key_and_modifiers(const held_key_t &key, int shortcut_flags) {
    // Synthetic modifiers are temporary. Never release a real host modifier
    // owned by this or another client (including a remapped ordinary key).
    uint8_t synthetic = 0;
    const auto inject = [&](uint8_t mask, int shortcut, uint16_t generic, uint16_t left, uint16_t right) {
      if ((key.modifiers & mask) && !(shortcut_flags & shortcut) &&
          !host_keys.contains(left) && !host_keys.contains(right)) {
        synthetic |= mask;
        platf::keyboard_update(platf_input, generic, false, key.flags);
      }
    };
    inject(MODIFIER_SHIFT, input_t::SHIFT, VKEY_SHIFT, VKEY_LSHIFT, VKEY_RSHIFT);
    inject(MODIFIER_CTRL, input_t::CTRL, VKEY_CONTROL, VKEY_LCONTROL, VKEY_RCONTROL);
    inject(MODIFIER_ALT, input_t::ALT, VKEY_MENU, VKEY_LMENU, VKEY_RMENU);
    platf::keyboard_update(platf_input, key.host_key, false, key.flags);
    if (synthetic & MODIFIER_SHIFT) {
      platf::keyboard_update(platf_input, VKEY_SHIFT, true, key.flags);
    }
    if (synthetic & MODIFIER_CTRL) {
      platf::keyboard_update(platf_input, VKEY_CONTROL, true, key.flags);
    }
    if (synthetic & MODIFIER_ALT) {
      platf::keyboard_update(platf_input, VKEY_MENU, true, key.flags);
    }
  }

  void repeat_key(std::shared_ptr<input_t> input, uint16_t key_code) {
    auto it = input->keys.find(key_code);
    if (it == input->keys.end()) {
      input->key_press_repeat_id = nullptr;
      return;
    }
    auto held = it->second;
    const auto &host = host_keys.at(host_keycode(held.host_key));
    held.host_key = host.key;
    held.flags = host.flags;
    // A HID keyboard repeats held keys in Windows. Sending repeated identical
    // HID downs has no effect, and re-sending temporary modifier transitions
    // around them would instead pulse those modifiers on every timer tick.
    bool native_repeat = false;
#ifdef _WIN32
    native_repeat = platf::keyboard_uses_native_repeat(platf_input, host.key);
#endif
    if (!native_repeat) send_key_and_modifiers(held, input->shortcutFlags);
    input->key_press_repeat_id = task_pool.pushDelayed(repeat_key, config::input.key_repeat_period, input, key_code).task_id;
  }

  bool passthrough_guide_key(input_t &input, uint16_t key_code, bool release, bool guide_press_allowed = true) {
    if (input.guide_button_key == 0 || key_code != input.guide_button_key) {
      return false;
    }
    if (input.guide_key_pressed == !release) {
      return true;
    }
    // Latch even an ignored press. Repeats must not activate a controller that
    // connects later, or one whose input was disabled at the initial press.
    input.guide_key_pressed = !release;
    if (input.guide_button_controller < 0 || input.guide_button_controller >= input.gamepads.size()) {
      return true;
    }
    auto &gamepad = input.gamepads[input.guide_button_controller];
    if (release) {
      if (gamepad.guide_key_down) {
        gamepad.guide_key_down = false;
        send_gamepad_state(gamepad);
      }
    } else if (guide_press_allowed && config::input.keyboard && config::input.controller && gamepad.id >= 0) {
      gamepad.guide_key_down = true;
      send_gamepad_state(gamepad);
    }
    // The bound key is consumed before remapping, shortcuts and host injection.
    // Only network packets enter here; synthesized controller output is never
    // fed back into the input queue or translated into host keyboard events.
    return true;
  }

  void passthrough(std::shared_ptr<input_t> &input, PNV_KEYBOARD_PACKET packet, bool guide_press_allowed = true) {
    const bool release = util::endian::little(packet->header.magic) == KEY_UP_EVENT_MAGIC;
    const uint16_t key_code = packet->keyCode & 0x00FF;
    if (passthrough_guide_key(*input, key_code, release, guide_press_allowed)) {
      return;
    }
    auto it = input->keys.find(key_code);
    if (release) {
      if (it == input->keys.end()) {
        return;
      }
      if (input->repeating_key == key_code) {
        task_pool.cancel(input->key_press_repeat_id);
        input->key_press_repeat_id = nullptr;
      }
      release_key(it->second);
      input->keys.erase(it);
      refresh_shortcut_flags(*input);
      return;
    }
    if (!config::input.keyboard || it != input->keys.end()) {
      return;
    }
    if (input->shortcutFlags == input_t::SHORTCUT && apply_shortcut(key_code) > 0) {
      return;
    }

    uint8_t synthetic_modifiers = 0;
    if (!is_modifier(key_code)) {
      // A held client modifier can be remapped to a different host key. Do not
      // reintroduce its original modifier from the packet's modifier mask.
      int client_modifier_flags = 0;
      for (const auto &[client_key, held] : input->keys) {
        update_shortcutFlags(&client_modifier_flags, client_key, false);
      }
      if (input->guide_key_pressed) {
        update_shortcutFlags(&client_modifier_flags, input->guide_button_key, false);
      }
      if ((packet->modifiers & MODIFIER_SHIFT) && !(client_modifier_flags & input_t::SHIFT)) {
        synthetic_modifiers |= MODIFIER_SHIFT;
      }
      if ((packet->modifiers & MODIFIER_CTRL) && !(client_modifier_flags & input_t::CTRL)) {
        synthetic_modifiers |= MODIFIER_CTRL;
      }
      if ((packet->modifiers & MODIFIER_ALT) && !(client_modifier_flags & input_t::ALT)) {
        synthetic_modifiers |= MODIFIER_ALT;
      }
    }
    // Save the exact host key and flags at key-down. Configuration or packet
    // flags may change before key-up or disconnect. Only repeat modifiers that
    // were synthetic at key-down, not real modifiers since released by the client.
    held_key_t held {
      static_cast<uint16_t>(map_keycode(key_code)),
      static_cast<uint8_t>(packet->flags),
      synthetic_modifiers,
    };
    input->keys.emplace(key_code, held);
    auto &host = host_keys[host_keycode(held.host_key)];
    if (host.owners++ == 0) {
      host.key = held.host_key;
      host.flags = held.flags;
      send_key_and_modifiers(held, input->shortcutFlags);
    }
    refresh_shortcut_flags(*input);
    task_pool.cancel(input->key_press_repeat_id);
    input->key_press_repeat_id = nullptr;
    input->repeating_key = key_code;
    bool native_repeat = false;
#ifdef _WIN32
    // The platform pins each held key to its initial route until release,
    // including when a failed VHF child is removed. Windows already repeats
    // VHF keys, so do not create a periodic no-op timer for those keys.
    native_repeat = platf::keyboard_uses_native_repeat(platf_input, host.key);
#endif
    if (!native_repeat && config::input.key_repeat_delay.count() > 0) {
      input->key_press_repeat_id = task_pool.pushDelayed(repeat_key, config::input.key_repeat_delay, input, key_code).task_id;
    }
  }

  /**
   * @brief Called to pass a vertical scroll message the platform backend.
   * @param input The input context pointer.
   * @param packet The scroll packet.
   */
  void passthrough(std::shared_ptr<input_t> &input, PNV_SCROLL_PACKET packet) {
    if (!config::input.mouse) {
      return;
    }

    bool full_ticks_only = !config::input.high_resolution_scrolling;
#ifdef _WIN32
    full_ticks_only = full_ticks_only || platf::mouse_requires_scroll_ticks(platf_input);
#endif
    if (!full_ticks_only) {
      const auto delta = scroll_policy::pass_through(input->accumulated_vscroll_delta, util::endian::big(packet->scrollAmt1));
      platf::scroll(platf_input, delta);
    } else {
      const auto full_ticks = scroll_policy::accumulate(input->accumulated_vscroll_delta, util::endian::big(packet->scrollAmt1));
      if (full_ticks) platf::scroll(platf_input, full_ticks);
    }
  }

  /**
   * @brief Called to pass a horizontal scroll message the platform backend.
   * @param input The input context pointer.
   * @param packet The scroll packet.
   */
  void passthrough(std::shared_ptr<input_t> &input, PSS_HSCROLL_PACKET packet) {
    if (!config::input.mouse) {
      return;
    }

    bool full_ticks_only = !config::input.high_resolution_scrolling;
#ifdef _WIN32
    full_ticks_only = full_ticks_only || platf::mouse_requires_scroll_ticks(platf_input);
#endif
    if (!full_ticks_only) {
      const auto delta = scroll_policy::pass_through(input->accumulated_hscroll_delta, util::endian::big(packet->scrollAmount));
      platf::hscroll(platf_input, delta);
    } else {
      const auto full_ticks = scroll_policy::accumulate(input->accumulated_hscroll_delta, util::endian::big(packet->scrollAmount));
      if (full_ticks) platf::hscroll(platf_input, full_ticks);
    }
  }

  void passthrough(PNV_UNICODE_PACKET packet) {
    if (!config::input.keyboard) {
      return;
    }

    int size = util::endian::big(packet->header.size) - sizeof(packet->header.magic);
    platf::unicode(platf_input, packet->text, size);
  }

  /**
   * @brief Hands decoded Steam Controller attributes to the platform when the arrival allows it.
   * @param gamepad The allocated slot the packet named.
   * @param attributes The decoded packet; its global index is filled in here.
   */
  void forward_steam_attributes(const gamepad_t &gamepad, platf::steam_controller_attributes_t attributes) {
    if (gamepad.arrival_type != LI_CTYPE_STEAM || !(gamepad.arrival_capabilities & LI_CCAP_STEAM_ATTRIBUTES)) {
      BOOST_LOG(debug) << "Ignoring Steam Controller attributes for controller ["sv << (std::uint32_t) attributes.id.clientRelativeIndex
                       << "]: not announced as a Steam Controller with LI_CCAP_STEAM_ATTRIBUTES"sv;
      return;
    }
    attributes.id.globalIndex = gamepad.id;
    platf::gamepad_attributes(platf_input, attributes);
  }

  /**
   * @brief Called to pass a controller arrival message to the platform backend.
   * @param input The input context pointer.
   * @param packet The controller arrival packet.
   */
  void passthrough(std::shared_ptr<input_t> &input, PSS_CONTROLLER_ARRIVAL_PACKET packet) {
    if (!config::input.controller) {
      return;
    }

    if (packet->controllerNumber < 0 || packet->controllerNumber >= input->gamepads.size()) {
      BOOST_LOG(warning) << "ControllerNumber out of range ["sv << packet->controllerNumber << ']';
      return;
    }

    // Binding is single-use, scoped to this input session and controller arrival.
    const auto speaker_owner = input->speaker_bindings.take(packet->controllerNumber);

    auto &gamepad = input->gamepads[packet->controllerNumber];
    if (gamepad.id >= 0) {
      BOOST_LOG(warning) << "ControllerNumber already allocated ["sv << packet->controllerNumber << ']';
      return;
    }
    // A new arrival is a new attempt, whatever an earlier one did.
    gamepad.alloc_failed = false;
    gamepad.arrival_type = packet->type;
    gamepad.arrival_capabilities = util::endian::little(packet->capabilities);

    platf::gamepad_arrival_t arrival {
      packet->type,
      util::endian::little(packet->capabilities),
      util::endian::little(packet->supportedButtonFlags),
      input->persist_gamepads,
      speaker_owner,
    };

    auto id = alloc_id(gamepadMask);
    if (id < 0) {
      // This arrival failed too: later packets are not pre-arrival attributes,
      // and any held reading must not carry over to the next allocation attempt.
      gamepad.alloc_failed = true;
      gamepad.pending_steam_attributes.reset();
      return;
    }

    // Allocate a new gamepad
    if (platf::alloc_gamepad(platf_input, {id, packet->controllerNumber}, arrival, input->feedback_queue)) {
      free_id(gamepadMask, id);
      gamepad.alloc_failed = true;
      gamepad.pending_steam_attributes.reset();
      return;
    }

    gamepad.id = id;
    input->allocated_gamepads.fetch_or(1u << packet->controllerNumber, std::memory_order_relaxed);

    if (gamepad.pending_steam_attributes) {
      auto attributes = *gamepad.pending_steam_attributes;
      gamepad.pending_steam_attributes.reset();
      forward_steam_attributes(gamepad, attributes);
    }
  }

  /**
   * @brief Copies a NUL-padded attribute string out of a packet, keeping only printable ASCII.
   * @details At most 15 characters are kept and the result is always NUL terminated; anything
   *          outside 0x20..0x7E becomes '?'. The driver applies the same rule, so what reaches
   *          the virtual device is exactly what is logged here.
   */
  void copy_steam_attribute_string(std::array<char, 16> &dst, const char (&src)[16]) {
    dst.fill('\0');
    for (std::size_t i = 0; i < dst.size() - 1 && src[i] != '\0'; ++i) {
      const auto c = static_cast<unsigned char>(src[i]);
      dst[i] = (c >= 0x20 && c <= 0x7E) ? static_cast<char>(c) : '?';
    }
  }

  /**
   * @brief Called to pass a Steam Controller attributes packet to the platform backend.
   * @details The packet carries what the client read from the real controller at link setup
   *          (firmware/bootloader build times, board revision, build id, serials). It is only
   *          honoured for a controller the arrival event announced as LI_CTYPE_STEAM with
   *          LI_CCAP_STEAM_ATTRIBUTES; a packet for anything else is dropped.
   * @param input The input context pointer.
   * @param packet The attributes packet.
   */
  void passthrough(std::shared_ptr<input_t> &input, PSS_STEAM_CONTROLLER_ATTRIBUTES_PACKET packet) {
    if (!config::input.controller) {
      return;
    }

    if (packet->controllerNumber >= input->gamepads.size()) {
      BOOST_LOG(warning) << "ControllerNumber out of range ["sv << (std::uint32_t) packet->controllerNumber << ']';
      return;
    }

    auto &gamepad = input->gamepads[packet->controllerNumber];

    platf::steam_controller_attributes_t attributes {};
    attributes.id = {gamepad.id, packet->controllerNumber};
    attributes.transport = packet->transport;
    attributes.valid_mask = packet->validMask;
    attributes.firmware_build_time = util::endian::little(packet->firmwareBuildTime);
    attributes.bootloader_build_time = util::endian::little(packet->bootloaderBuildTime);
    attributes.board_revision = util::endian::little(packet->boardRevision);
    attributes.capabilities = util::endian::little(packet->capabilities);
    attributes.radio_firmware_build_time = util::endian::little(packet->radioFirmwareBuildTime);
    attributes.dongle_firmware_build_time = util::endian::little(packet->dongleFirmwareBuildTime);
    copy_steam_attribute_string(attributes.build_id, packet->buildId);
    copy_steam_attribute_string(attributes.unit_serial, packet->unitSerial);
    copy_steam_attribute_string(attributes.board_serial, packet->boardSerial);

    if (gamepad.id < 0) {
      // Before the arrival event nothing says what this controller is; after a failed
      // allocation there is nothing to apply them to.
      if (!gamepad.alloc_failed) {
        gamepad.pending_steam_attributes = attributes;
      }
      return;
    }

    forward_steam_attributes(gamepad, attributes);
  }

  /**
   * @brief Normalizes coordinates to monitor-local logical touch dimensions.
   * @param touch_port The current touch port metadata.
   * @param coords The in/out coordinate pair to normalize.
   * @return The monitor-local touch port, or std::nullopt if dimensions are invalid.
   */
  std::optional<platf::touch_port_t> monitor_touch_port(const input::touch_port_t &touch_port, std::pair<float, float> &coords) {
    const float monitor_logical_w = (touch_port.width * touch_port.scalar_inv) / touch_port.scalar_tpcoords;
    const float monitor_logical_h = (touch_port.height * touch_port.scalar_inv) / touch_port.scalar_tpcoords;
    if (monitor_logical_w <= 0.0f || monitor_logical_h <= 0.0f) {
      BOOST_LOG(warning) << "Ignoring touch/pen input due to invalid logical touch dimensions"sv;
      return std::nullopt;
    }

    // Linux client_to_touchport() returns desktop-relative coordinates for
    // inputtino. Windows keeps monitor-local coordinates here and applies the
    // monitor offset when injecting the pointer.
#ifdef __linux__
    coords.first = (coords.first - touch_port.offset_x) / monitor_logical_w;
    coords.second = (coords.second - touch_port.offset_y) / monitor_logical_h;
#else
    coords.first = coords.first / monitor_logical_w;
    coords.second = coords.second / monitor_logical_h;
#endif

    return platf::touch_port_t {
      touch_port.offset_x,
      touch_port.offset_y,
      static_cast<int>(monitor_logical_w),
      static_cast<int>(monitor_logical_h),
      0,
      0,
      touch_port.output_name,
    };
  }

  /**
   * @brief Called to pass a touch message to the platform backend.
   * @param input The input context pointer.
   * @param packet The touch packet.
   */
  void passthrough(std::shared_ptr<input_t> &input, PSS_TOUCH_PACKET packet) {
    if (!config::input.mouse) {
      return;
    }

    const auto event = geometry_contact_event(packet->eventType);
    const auto pointer_id = util::endian::little(packet->pointerId);
    if (event == geometry::contact_event_e::cancel_all) {
      input->geometry_transport.touch(event, pointer_id, static_cast<bool>(input->touch_port));
      platf::touch_input_t cancel {};
      cancel.eventType = LI_TOUCH_EVENT_CANCEL_ALL;
      platf::touch_update(input->client_context.get(), {}, cancel);
      return;
    }
    if (input->geometry_transport.touch(event, pointer_id, static_cast<bool>(input->touch_port)) == geometry::contact_result_e::suppress) {
      return;
    }

    // Convert the client normalized coordinates to touchport coordinates
    auto coords = client_to_touchport(input, {from_clamped_netfloat(packet->x, 0.0f, 1.0f) * 65535.f, from_clamped_netfloat(packet->y, 0.0f, 1.0f) * 65535.f}, {65535.f, 65535.f});
    if (!coords) {
      return;
    }

    auto &touch_port = input->touch_port;

    auto abs_port = monitor_touch_port(touch_port, *coords);
    if (!abs_port) {
      return;
    }

    // Normalize rotation value to 0-359 degree range
    auto rotation = util::endian::little(packet->rotation);
    if (rotation != LI_ROT_UNKNOWN) {
      rotation %= 360;
    }

    // Normalize the contact area based on the touchport
    auto contact_area = scale_client_contact_area(
      {from_clamped_netfloat(packet->contactAreaMajor, 0.0f, 1.0f) * 65535.f,
       from_clamped_netfloat(packet->contactAreaMinor, 0.0f, 1.0f) * 65535.f},
      rotation,
      {abs_port->width / 65535.f, abs_port->height / 65535.f}
    );

    platf::touch_input_t touch {
      packet->eventType,
      rotation,
      pointer_id,
      coords->first,
      coords->second,
      from_clamped_netfloat(packet->pressureOrDistance, 0.0f, 1.0f),
      contact_area.first,
      contact_area.second,
    };

    platf::touch_update(input->client_context.get(), *abs_port, touch);
  }

  /**
   * @brief Called to pass a pen message to the platform backend.
   * @param input The input context pointer.
   * @param packet The pen packet.
   */
  void passthrough(std::shared_ptr<input_t> &input, PSS_PEN_PACKET packet) {
    if (!config::input.mouse) {
      return;
    }

    const auto event = geometry_contact_event(packet->eventType);
    if (event == geometry::contact_event_e::cancel_all) {
      input->geometry_transport.pen(event, static_cast<bool>(input->touch_port));
      platf::pen_input_t cancel {};
      cancel.eventType = LI_TOUCH_EVENT_CANCEL_ALL;
      platf::pen_update(input->client_context.get(), {}, cancel);
      return;
    }
    if (input->geometry_transport.pen(event, static_cast<bool>(input->touch_port)) == geometry::contact_result_e::suppress) {
      return;
    }

    // Convert the client normalized coordinates to touchport coordinates
    auto coords = client_to_touchport(input, {from_clamped_netfloat(packet->x, 0.0f, 1.0f) * 65535.f, from_clamped_netfloat(packet->y, 0.0f, 1.0f) * 65535.f}, {65535.f, 65535.f});
    if (!coords) {
      return;
    }

    auto &touch_port = input->touch_port;

    auto abs_port = monitor_touch_port(touch_port, *coords);
    if (!abs_port) {
      return;
    }

    // Normalize rotation value to 0-359 degree range
    auto rotation = util::endian::little(packet->rotation);
    if (rotation != LI_ROT_UNKNOWN) {
      rotation %= 360;
    }

    // Normalize the contact area based on the touchport
    auto contact_area = scale_client_contact_area(
      {from_clamped_netfloat(packet->contactAreaMajor, 0.0f, 1.0f) * 65535.f,
       from_clamped_netfloat(packet->contactAreaMinor, 0.0f, 1.0f) * 65535.f},
      rotation,
      {abs_port->width / 65535.f, abs_port->height / 65535.f}
    );

    platf::pen_input_t pen {
      packet->eventType,
      packet->toolType,
      packet->penButtons,
      packet->tilt,
      rotation,
      coords->first,
      coords->second,
      from_clamped_netfloat(packet->pressureOrDistance, 0.0f, 1.0f),
      contact_area.first,
      contact_area.second,
    };

    platf::pen_update(input->client_context.get(), *abs_port, pen);
  }

  /**
   * @brief Called to pass a controller touch message to the platform backend.
   * @param input The input context pointer.
   * @param packet The controller touch packet.
   */
  void passthrough(std::shared_ptr<input_t> &input, PSS_CONTROLLER_TOUCH_PACKET packet) {
    if (!config::input.controller) {
      return;
    }

    if (packet->controllerNumber < 0 || packet->controllerNumber >= input->gamepads.size()) {
      BOOST_LOG(warning) << "ControllerNumber out of range ["sv << packet->controllerNumber << ']';
      return;
    }

    auto &gamepad = input->gamepads[packet->controllerNumber];
    if (gamepad.id < 0) {
      BOOST_LOG(warning) << "ControllerNumber ["sv << packet->controllerNumber << "] not allocated"sv;
      return;
    }

    platf::gamepad_touch_t touch {
      {gamepad.id, packet->controllerNumber},
      packet->eventType,
      util::endian::little(packet->pointerId),
      from_clamped_netfloat(packet->x, 0.0f, 1.0f),
      from_clamped_netfloat(packet->y, 0.0f, 1.0f),
      from_clamped_netfloat(packet->pressure, 0.0f, 1.0f),
      packet->touchpadIndex,
    };

    platf::gamepad_touch(platf_input, touch);
  }

  /**
   * @brief Called to pass a controller motion message to the platform backend.
   * @param input The input context pointer.
   * @param packet The controller motion packet.
   */
  void passthrough(std::shared_ptr<input_t> &input, PSS_CONTROLLER_MOTION_PACKET packet) {
    if (!config::input.controller) {
      return;
    }

    if (packet->controllerNumber < 0 || packet->controllerNumber >= input->gamepads.size()) {
      BOOST_LOG(warning) << "ControllerNumber out of range ["sv << packet->controllerNumber << ']';
      return;
    }

    auto &gamepad = input->gamepads[packet->controllerNumber];
    if (gamepad.id < 0) {
      BOOST_LOG(warning) << "ControllerNumber ["sv << packet->controllerNumber << "] not allocated"sv;
      return;
    }

    platf::gamepad_motion_t motion {
      {gamepad.id, packet->controllerNumber},
      packet->motionType,
      from_netfloat(packet->x),
      from_netfloat(packet->y),
      from_netfloat(packet->z),
    };

    platf::gamepad_motion(platf_input, motion);
  }

  /**
   * @brief Called to pass a controller battery message to the platform backend.
   * @param input The input context pointer.
   * @param packet The controller battery packet.
   */
  void passthrough(std::shared_ptr<input_t> &input, PSS_CONTROLLER_BATTERY_PACKET packet) {
    if (!config::input.controller) {
      return;
    }

    if (packet->controllerNumber < 0 || packet->controllerNumber >= input->gamepads.size()) {
      BOOST_LOG(warning) << "ControllerNumber out of range ["sv << packet->controllerNumber << ']';
      return;
    }

    auto &gamepad = input->gamepads[packet->controllerNumber];
    if (gamepad.id < 0) {
      BOOST_LOG(warning) << "ControllerNumber ["sv << packet->controllerNumber << "] not allocated"sv;
      return;
    }

    platf::gamepad_battery_t battery {
      {gamepad.id, packet->controllerNumber},
      packet->batteryState,
      packet->batteryPercentage
    };

    platf::gamepad_battery(platf_input, battery);
  }

  void passthrough(std::shared_ptr<input_t> &input, PNV_MULTI_CONTROLLER_PACKET packet) {
    if (packet->controllerNumber < 0 || packet->controllerNumber >= input->gamepads.size()) {
      BOOST_LOG(warning) << "ControllerNumber out of range ["sv << packet->controllerNumber << ']';

      return;
    }

    // The mask is the client's full controller inventory. A removed controller
    // may never send another packet under its own controller number.
    for (std::size_t i = 0; i < input->gamepads.size(); ++i) {
      if (!(packet->activeGamepadMask & (1 << i)) &&
          (input->gamepads[i].id >= 0 || input->gamepads[i].back_timeout_id || input->gamepads[i].alloc_failed ||
           input->gamepads[i].pending_steam_attributes)) {
        reset_gamepad(input->gamepads[i]);
        input->allocated_gamepads.fetch_and(~(1u << i), std::memory_order_relaxed);
      }
    }

    // Inventory removal retires ownership even if a config reload disabled
    // controller forwarding while a bound Guide key or Back timer was held.
    // Do not allocate or forward any new controller state while disabled.
    if (!config::input.controller) {
      return;
    }

    auto &gamepad = input->gamepads[packet->controllerNumber];

    // If this is an event for a new gamepad, create the gamepad now. Ideally, the client would
    // send a controller arrival instead of this but it's still supported for legacy clients.
    if ((packet->activeGamepadMask & (1 << packet->controllerNumber)) && gamepad.id < 0 && !gamepad.alloc_failed) {
      auto id = alloc_id(gamepadMask);
      if (id < 0) {
        gamepad.alloc_failed = true;
        gamepad.pending_steam_attributes.reset();
        return;
      }

      if (platf::alloc_gamepad(platf_input, {id, (uint8_t) packet->controllerNumber}, {0, 0, 0, input->persist_gamepads}, input->feedback_queue)) {
        free_id(gamepadMask, id);
        gamepad.alloc_failed = true;
        gamepad.pending_steam_attributes.reset();
        BOOST_LOG(warning) << "ControllerNumber ["sv << packet->controllerNumber
                           << "] could not be allocated; ignoring its input until the client removes and re-adds it"sv;
        return;
      }

      gamepad.id = id;
      input->allocated_gamepads.fetch_or(1u << packet->controllerNumber, std::memory_order_relaxed);
    }

    // If this gamepad has not been initialized, ignore it.
    // This could happen when platf::alloc_gamepad fails
    if (gamepad.id < 0) {
      if (!gamepad.alloc_failed && (packet->activeGamepadMask & (1 << packet->controllerNumber))) {
        BOOST_LOG(warning) << "ControllerNumber ["sv << packet->controllerNumber << "] not allocated"sv;
      }
      return;
    }

    std::uint16_t bf = packet->buttonFlags;
    // buttonFlags2 is a `short` on the wire; the client masks the upper flags to 16 bits
    // (LE16((short)(buttonFlags >> 16))), so a flag at bit 15 of it (0x80000000 overall)
    // must not sign-extend into the lower half here.
    std::uint32_t bf2 = static_cast<std::uint16_t>(packet->buttonFlags2);
    platf::gamepad_state_t gamepad_state {
      bf | (bf2 << 16),
      packet->leftTrigger,
      packet->rightTrigger,
      packet->leftStickX,
      packet->leftStickY,
      packet->rightStickX,
      packet->rightStickY
    };

    auto bf_new = gamepad_state.buttonFlags;
    switch (gamepad.back_button_state) {
      case button_state_e::UP:
        if (!(platf::BACK & bf_new)) {
          gamepad.back_button_state = button_state_e::NONE;
        }
        gamepad_state.buttonFlags &= ~platf::BACK;
        break;
      case button_state_e::DOWN:
        if (platf::BACK & bf_new) {
          gamepad.back_button_state = button_state_e::NONE;
        }
        gamepad_state.buttonFlags |= platf::BACK;
        break;
      case button_state_e::NONE:
        break;
    }

    bf = gamepad_state.buttonFlags ^ gamepad.gamepad_state.buttonFlags;
    bf_new = gamepad_state.buttonFlags;

    if (platf::BACK & bf) {
      if (platf::BACK & bf_new) {
        // Don't emulate home button if timeout < 0
        if (config::input.back_button_timeout >= 0ms) {
          const auto generation = ++gamepad.back_timeout_generation;
          auto f = [input, controller = packet->controllerNumber, generation]() {
            auto &gamepad = input->gamepads[controller];
            if (gamepad.id < 0 || generation != gamepad.back_timeout_generation) return;
            gamepad.back_timeout_id = nullptr;

            // Force Back up without changing the client's native Home state.
            gamepad.back_button_state = button_state_e::UP;
            gamepad.gamepad_state.buttonFlags &= ~platf::BACK;
            send_gamepad_state(gamepad);

            gamepad.synthetic_home_down = true;
            send_gamepad_state(gamepad);
            if (gamepad.home_release_id) task_pool.cancel(gamepad.home_release_id);
            const auto release_generation = ++gamepad.home_release_generation;
            auto release = [input, controller, release_generation]() {
              auto &gamepad = input->gamepads[controller];
              if (gamepad.id < 0 || release_generation != gamepad.home_release_generation) return;
              gamepad.home_release_id = nullptr;
              gamepad.synthetic_home_down = false;
              send_gamepad_state(gamepad);
            };
            // The shared input worker must continue servicing mouse, keyboard,
            // controller packets and disconnects throughout the Home pulse.
            gamepad.home_release_id = task_pool.pushDelayed(std::move(release), 100ms).task_id;
          };

          gamepad.back_timeout_id = task_pool.pushDelayed(std::move(f), config::input.back_button_timeout).task_id;
        }
      } else if (gamepad.back_timeout_id) {
        ++gamepad.back_timeout_generation;
        task_pool.cancel(gamepad.back_timeout_id);
        gamepad.back_timeout_id = nullptr;
      }
    }

    gamepad.gamepad_state = gamepad_state;
    send_gamepad_state(gamepad);
  }

  enum class batch_result_e {
    batched,  ///< This entry was batched with the source entry
    not_batchable,  ///< Not eligible to batch but continue attempts to batch
    terminate_batch,  ///< Stop trying to batch with this entry
  };

  /**
   * @brief Batch two relative mouse messages.
   * @param dest The original packet to batch into.
   * @param src A later packet to attempt to batch.
   * @return The status of the batching operation.
   */
  batch_result_e batch(PNV_REL_MOUSE_MOVE_PACKET dest, PNV_REL_MOUSE_MOVE_PACKET src) {
    const auto dest_x = util::endian::big(dest->deltaX);
    const auto dest_y = util::endian::big(dest->deltaY);
    const auto src_x = util::endian::big(src->deltaX);
    const auto src_y = util::endian::big(src->deltaY);
    const auto reverses_direction = [](short first, short second) {
      return (first < 0 && second > 0) || (first > 0 && second < 0);
    };

    // The platform can clip the first move before applying a reversal.
    if (reverses_direction(dest_x, src_x) || reverses_direction(dest_y, src_y)) {
      return batch_result_e::terminate_batch;
    }

    short deltaX;
    short deltaY;
    if (__builtin_add_overflow(dest_x, src_x, &deltaX) ||
        __builtin_add_overflow(dest_y, src_y, &deltaY)) {
      return batch_result_e::terminate_batch;
    }

    // Take the sum of deltas
    dest->deltaX = util::endian::big(deltaX);
    dest->deltaY = util::endian::big(deltaY);
    return batch_result_e::batched;
  }

  /**
   * @brief Batch two absolute mouse messages.
   * @param dest The original packet to batch into.
   * @param src A later packet to attempt to batch.
   * @return The status of the batching operation.
   */
  batch_result_e batch(PNV_ABS_MOUSE_MOVE_PACKET dest, PNV_ABS_MOUSE_MOVE_PACKET src) {
    // Batching must only happen if the reference width and height don't change
    if (dest->width != src->width || dest->height != src->height) {
      return batch_result_e::terminate_batch;
    }

    // Take the latest absolute position
    *dest = *src;
    return batch_result_e::batched;
  }

  /**
   * @brief Batch two vertical scroll messages.
   * @param dest The original packet to batch into.
   * @param src A later packet to attempt to batch.
   * @return The status of the batching operation.
   */
  batch_result_e batch(PNV_SCROLL_PACKET dest, PNV_SCROLL_PACKET src) {
    short scrollAmt;

    // Batching is safe as long as the result doesn't overflow a 16-bit integer
    if (__builtin_add_overflow(util::endian::big(dest->scrollAmt1), util::endian::big(src->scrollAmt1), &scrollAmt)) {
      return batch_result_e::terminate_batch;
    }

    // Take the sum of delta
    dest->scrollAmt1 = util::endian::big(scrollAmt);
    dest->scrollAmt2 = util::endian::big(scrollAmt);
    return batch_result_e::batched;
  }

  /**
   * @brief Batch two horizontal scroll messages.
   * @param dest The original packet to batch into.
   * @param src A later packet to attempt to batch.
   * @return The status of the batching operation.
   */
  batch_result_e batch(PSS_HSCROLL_PACKET dest, PSS_HSCROLL_PACKET src) {
    short scrollAmt;

    // Batching is safe as long as the result doesn't overflow a 16-bit integer
    if (__builtin_add_overflow(util::endian::big(dest->scrollAmount), util::endian::big(src->scrollAmount), &scrollAmt)) {
      return batch_result_e::terminate_batch;
    }

    // Take the sum of delta
    dest->scrollAmount = util::endian::big(scrollAmt);
    return batch_result_e::batched;
  }

  /**
   * @brief Batch two controller state messages.
   * @param dest The original packet to batch into.
   * @param src A later packet to attempt to batch.
   * @return The status of the batching operation.
   */
  batch_result_e batch(PNV_MULTI_CONTROLLER_PACKET dest, PNV_MULTI_CONTROLLER_PACKET src) {
    // Do not allow batching if the active controllers change
    if (dest->activeGamepadMask != src->activeGamepadMask) {
      return batch_result_e::terminate_batch;
    }

    // We can only batch entries for the same controller, but allow batching attempts to continue
    // in case we have more packets for this controller later in the queue.
    if (dest->controllerNumber != src->controllerNumber) {
      return batch_result_e::not_batchable;
    }

    // Preserve trigger press/release edges as well as buttons. The virtual Steam
    // Controller synthesizes an additional full-pull click at 0xF0. Coalescing
    // across either boundary can erase a complete tap before the driver sees it.
    if (dest->buttonFlags != src->buttonFlags || dest->buttonFlags2 != src->buttonFlags2 ||
        (dest->leftTrigger == 0) != (src->leftTrigger == 0) ||
        (dest->rightTrigger == 0) != (src->rightTrigger == 0) ||
        (dest->leftTrigger >= 0xF0) != (src->leftTrigger >= 0xF0) ||
        (dest->rightTrigger >= 0xF0) != (src->rightTrigger >= 0xF0)) {
      return batch_result_e::terminate_batch;
    }

    // Take the latest state
    *dest = *src;
    return batch_result_e::batched;
  }

  /**
   * @brief Batch two touch messages.
   * @param dest The original packet to batch into.
   * @param src A later packet to attempt to batch.
   * @return The status of the batching operation.
   */
  batch_result_e batch(PSS_TOUCH_PACKET dest, PSS_TOUCH_PACKET src) {
    // Only batch hover or move events
    if (dest->eventType != LI_TOUCH_EVENT_MOVE &&
        dest->eventType != LI_TOUCH_EVENT_HOVER) {
      return batch_result_e::terminate_batch;
    }

    // Don't batch beyond state changing events
    if (src->eventType != LI_TOUCH_EVENT_MOVE &&
        src->eventType != LI_TOUCH_EVENT_HOVER) {
      return batch_result_e::terminate_batch;
    }

    // Batched events must be the same pointer ID
    if (dest->pointerId != src->pointerId) {
      return batch_result_e::not_batchable;
    }

    // The pointer must be in the same state
    if (dest->eventType != src->eventType) {
      return batch_result_e::terminate_batch;
    }

    // Take the latest state
    *dest = *src;
    return batch_result_e::batched;
  }

  /**
   * @brief Batch two pen messages.
   * @param dest The original packet to batch into.
   * @param src A later packet to attempt to batch.
   * @return The status of the batching operation.
   */
  batch_result_e batch(PSS_PEN_PACKET dest, PSS_PEN_PACKET src) {
    // Only batch hover or move events
    if (dest->eventType != LI_TOUCH_EVENT_MOVE &&
        dest->eventType != LI_TOUCH_EVENT_HOVER) {
      return batch_result_e::terminate_batch;
    }

    // Batched events must be the same type
    if (dest->eventType != src->eventType) {
      return batch_result_e::terminate_batch;
    }

    // Do not allow batching if the button state changes
    if (dest->penButtons != src->penButtons) {
      return batch_result_e::terminate_batch;
    }

    // Do not batch beyond tool changes
    if (dest->toolType != src->toolType) {
      return batch_result_e::terminate_batch;
    }

    // Take the latest state
    *dest = *src;
    return batch_result_e::batched;
  }

  /**
   * @brief Batch two controller touch messages.
   * @param dest The original packet to batch into.
   * @param src A later packet to attempt to batch.
   * @return The status of the batching operation.
   */
  batch_result_e batch(PSS_CONTROLLER_TOUCH_PACKET dest, PSS_CONTROLLER_TOUCH_PACKET src) {
    // Only batch hover or move events
    if (dest->eventType != LI_TOUCH_EVENT_MOVE &&
        dest->eventType != LI_TOUCH_EVENT_HOVER) {
      return batch_result_e::terminate_batch;
    }

    // We can only batch entries for the same controller, but allow batching attempts to continue
    // in case we have more packets for this controller later in the queue.
    if (dest->controllerNumber != src->controllerNumber) {
      return batch_result_e::not_batchable;
    }

    // Don't batch beyond state changing events
    if (src->eventType != LI_TOUCH_EVENT_MOVE &&
        src->eventType != LI_TOUCH_EVENT_HOVER) {
      return batch_result_e::terminate_batch;
    }

    // Each physical pad is its own pointer space: a dual-touchpad Steam Controller
    // client sends pointer id 0 on both pads, so a move on pad 1 must not replace
    // the queued move on pad 0 (that froze the left pad under backlog).
    if (dest->touchpadIndex != src->touchpadIndex) {
      return batch_result_e::not_batchable;
    }

    // Batched events must be the same pointer ID
    if (dest->pointerId != src->pointerId) {
      return batch_result_e::not_batchable;
    }

    // The pointer must be in the same state
    if (dest->eventType != src->eventType) {
      return batch_result_e::terminate_batch;
    }

    // Take the latest state
    *dest = *src;
    return batch_result_e::batched;
  }

  /**
   * @brief Batch two controller motion messages.
   * @param dest The original packet to batch into.
   * @param src A later packet to attempt to batch.
   * @return The status of the batching operation.
   */
  batch_result_e batch(PSS_CONTROLLER_MOTION_PACKET dest, PSS_CONTROLLER_MOTION_PACKET src) {
    // We can only batch entries for the same controller, but allow batching attempts to continue
    // in case we have more packets for this controller later in the queue.
    if (dest->controllerNumber != src->controllerNumber) {
      return batch_result_e::not_batchable;
    }

    // Batched events must be the same sensor
    if (dest->motionType != src->motionType) {
      return batch_result_e::not_batchable;
    }

    // Take the latest state
    *dest = *src;
    return batch_result_e::batched;
  }

  /**
   * @brief Batch two input messages.
   * @param dest The original packet to batch into.
   * @param src A later packet to attempt to batch.
   * @return The status of the batching operation.
   */
  batch_result_e batch(PNV_INPUT_HEADER dest, PNV_INPUT_HEADER src) {
    // We can only batch if the packet types are the same
    if (dest->magic != src->magic) {
      return batch_result_e::terminate_batch;
    }

    // We can only batch certain message types
    switch (util::endian::little(dest->magic)) {
      case MOUSE_MOVE_REL_MAGIC_GEN5:
        return batch((PNV_REL_MOUSE_MOVE_PACKET) dest, (PNV_REL_MOUSE_MOVE_PACKET) src);
      case MOUSE_MOVE_ABS_MAGIC:
        return batch((PNV_ABS_MOUSE_MOVE_PACKET) dest, (PNV_ABS_MOUSE_MOVE_PACKET) src);
      case SCROLL_MAGIC_GEN5:
        return batch((PNV_SCROLL_PACKET) dest, (PNV_SCROLL_PACKET) src);
      case SS_HSCROLL_MAGIC:
        return batch((PSS_HSCROLL_PACKET) dest, (PSS_HSCROLL_PACKET) src);
      case MULTI_CONTROLLER_MAGIC_GEN5:
        return batch((PNV_MULTI_CONTROLLER_PACKET) dest, (PNV_MULTI_CONTROLLER_PACKET) src);
      case SS_TOUCH_MAGIC:
        return batch((PSS_TOUCH_PACKET) dest, (PSS_TOUCH_PACKET) src);
      case SS_PEN_MAGIC:
        return batch((PSS_PEN_PACKET) dest, (PSS_PEN_PACKET) src);
      case SS_CONTROLLER_TOUCH_MAGIC:
        return batch((PSS_CONTROLLER_TOUCH_PACKET) dest, (PSS_CONTROLLER_TOUCH_PACKET) src);
      case SS_CONTROLLER_MOTION_MAGIC:
        return batch((PSS_CONTROLLER_MOTION_PACKET) dest, (PSS_CONTROLLER_MOTION_PACKET) src);
      default:
        // Not a batchable message type
        return batch_result_e::terminate_batch;
    }
  }

  /**
   * @brief Called on a thread pool thread to process an input message.
   * @param input The input context pointer.
   */
  void passthrough_next_message(std::shared_ptr<input_t> input) {
    // Geometry notifications share the input worker with packets and synthetic
    // repeats, so cancellation and map replacement remain serialized.
    refresh_input_geometry(input);

    // 'entry' backs the 'payload' pointer, so they must remain in scope together
    queued_input_packet_t entry;
    PNV_INPUT_HEADER payload;

    // Lock the input queue while batching, but release it before sending
    // the input to the OS. This avoids potentially lengthy lock contention
    // in the control stream thread while input is being processed by the OS.
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);

      // If all entries have already been processed, nothing to do
      if (input->input_queue.empty()) {
        input->input_queue_task_scheduled.store(false, std::memory_order_release);
        return;
      }

      // Pop off the first entry, which we will send
      entry = std::move(input->input_queue.front());
      payload = (PNV_INPUT_HEADER) entry.data.data();
      input->input_queue.pop_front();

      // Try to batch with remaining items on the queue
      auto i = input->input_queue.begin();
      while (!entry.data.empty() && i != input->input_queue.end()) {
        const auto &batchable_entry = *i;
        // Empty entries are ordered Guide neutralization after revocation.
        if (batchable_entry.data.empty()) {
          break;
        }
        auto batchable_payload = (PNV_INPUT_HEADER) batchable_entry.data.data();

        auto batch_result = batch(payload, batchable_payload);
        if (batch_result == batch_result_e::terminate_batch) {
          // Stop batching
          break;
        } else if (batch_result == batch_result_e::batched) {
          // Erase this entry since it was batched
          i = input->input_queue.erase(i);
        } else {
          // We couldn't batch this entry, but try to batch later entries.
          i++;
        }
      }
    }

    if (entry.data.empty()) {
      // Keep the consumed press latch until key-up. Native HOME and Back timer
      // state belong to the controller and survive retiring only this binding.
      for (auto &gamepad : input->gamepads) {
        if (gamepad.guide_key_down) {
          gamepad.guide_key_down = false;
          send_gamepad_state(gamepad);
        }
      }
    } else {
      // Print the final input packet
      input::print((void *) payload);

      // Send the batched input to the OS
      switch (util::endian::little(payload->magic)) {
        case MOUSE_MOVE_REL_MAGIC_GEN5:
          passthrough(input, (PNV_REL_MOUSE_MOVE_PACKET) payload);
          break;
        case MOUSE_MOVE_ABS_MAGIC:
          passthrough(input, (PNV_ABS_MOUSE_MOVE_PACKET) payload);
          break;
        case MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5:
        case MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5:
          passthrough(input, (PNV_MOUSE_BUTTON_PACKET) payload);
          break;
        case SCROLL_MAGIC_GEN5:
          passthrough(input, (PNV_SCROLL_PACKET) payload);
          break;
        case SS_HSCROLL_MAGIC:
          passthrough(input, (PSS_HSCROLL_PACKET) payload);
          break;
        case KEY_DOWN_EVENT_MAGIC:
        case KEY_UP_EVENT_MAGIC: {
          const auto permission_state = input->guide_permission_state.load(std::memory_order_acquire);
          const bool guide_press_allowed = entry.guide_press_allowed &&
                                           (permission_state & 1) != 0 &&
                                           entry.guide_permission_state == permission_state;
          passthrough(input, (PNV_KEYBOARD_PACKET) payload, guide_press_allowed);
          break;
        }
        case UTF8_TEXT_EVENT_MAGIC:
          passthrough((PNV_UNICODE_PACKET) payload);
          break;
        case MULTI_CONTROLLER_MAGIC_GEN5:
          passthrough(input, (PNV_MULTI_CONTROLLER_PACKET) payload);
          break;
        case SS_TOUCH_MAGIC:
          passthrough(input, (PSS_TOUCH_PACKET) payload);
          break;
        case SS_PEN_MAGIC:
          passthrough(input, (PSS_PEN_PACKET) payload);
          break;
        case controller_speaker_pcm::binding_magic:
          if (config::input.controller) {
            input->speaker_bindings.bind(entry.data, [&](std::uint16_t slot) {
              return slot < input->gamepads.size() && input->gamepads[slot].id < 0;
            });
          }
          break;
        case SS_CONTROLLER_ARRIVAL_MAGIC:
          passthrough(input, (PSS_CONTROLLER_ARRIVAL_PACKET) payload);
          break;
        case SS_CONTROLLER_TOUCH_MAGIC:
          passthrough(input, (PSS_CONTROLLER_TOUCH_PACKET) payload);
          break;
        case SS_CONTROLLER_MOTION_MAGIC:
          passthrough(input, (PSS_CONTROLLER_MOTION_PACKET) payload);
          break;
        case SS_CONTROLLER_BATTERY_MAGIC:
          passthrough(input, (PSS_CONTROLLER_BATTERY_PACKET) payload);
          break;
        case SS_STEAM_CONTROLLER_ATTRIBUTES_MAGIC:
          passthrough(input, (PSS_STEAM_CONTROLLER_ATTRIBUTES_PACKET) payload);
          break;
      }
    }

    bool schedule_next = false;
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      if (!input->input_queue.empty()) {
        schedule_next = true;
      } else {
        input->input_queue_task_scheduled.store(false, std::memory_order_release);
      }
    }
    if (schedule_next) {
      task_pool.push(passthrough_next_message, std::move(input));
    }
  }

  void update_guide_button_permissions(const std::shared_ptr<input_t> &input, const crypto::PERM &permission) {
    if (!input || input->guide_button_key == 0) {
      return;
    }
    const bool allowed = (permission & crypto::PERM::input_kbd) != crypto::PERM::_no &&
                         (permission & crypto::PERM::input_controller) != crypto::PERM::_no;
    bool schedule_input_task = false;
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      if (input->input_closed) {
        return;
      }
      const auto previous = input->guide_permission_state.load(std::memory_order_relaxed);
      if (((previous & 1) != 0) == allowed) {
        return;
      }
      const uint64_t current = ((previous + 2) & ~uint64_t {1}) | uint64_t {allowed};
      input->guide_permission_state.store(current, std::memory_order_release);
      if (!allowed) {
        input->input_queue.push_back({{}, current, false});
        schedule_input_task = !input->input_queue_task_scheduled.exchange(true, std::memory_order_acq_rel);
      }
    }
    if (schedule_input_task) {
      task_pool.push(passthrough_next_message, input);
    }
  }

  void input_geometry_refresh_tick(std::weak_ptr<input_t> weak_input) {
    auto input = weak_input.lock();
    if (!input) return;

    bool schedule_worker = false;
    {
      std::lock_guard<std::mutex> lock(input->input_queue_lock);
      if (input->input_closed) return;
      schedule_worker = geometry::request_serialized_worker_wake(input->input_queue_task_scheduled);
    }
    if (schedule_worker) task_pool.push(passthrough_next_message, input);

    // The recurring timer holds only a weak reference and stops when reset
    // seals the session input queue.
    task_pool.pushDelayed(input_geometry_refresh_tick, 50ms, weak_input);
  }

  void start_input_geometry_refresh(const std::shared_ptr<input_t> &input) {
    task_pool.pushDelayed(input_geometry_refresh_tick, 50ms, std::weak_ptr<input_t> {input});
  }

  /**
   * @brief Called on the control stream thread to queue an input message.
   * @param input The input context pointer.
   * @param input_data The input message.
   */
  void passthrough(std::shared_ptr<input_t> &input, std::vector<std::uint8_t> &&input_data, const crypto::PERM &permission) {
    bool schedule_input_task = false;
    // No input permissions at all
    if (!(permission & crypto::PERM::_all_inputs)) {
      return;
    }

    const auto packet = validate_packet(input_data);
    if (!packet) {
      return;
    }

    // Have some input permission
    // Otherwise have all input permission
    if ((permission & crypto::PERM::_all_inputs) != crypto::PERM::_all_inputs) {
      // Check permission
      switch (packet->magic) {
        case MULTI_CONTROLLER_MAGIC_GEN5:
        case SS_CONTROLLER_ARRIVAL_MAGIC:
        case SS_CONTROLLER_TOUCH_MAGIC:
        case SS_CONTROLLER_MOTION_MAGIC:
        case SS_CONTROLLER_BATTERY_MAGIC:
        case SS_STEAM_CONTROLLER_ATTRIBUTES_MAGIC:
          if (!(permission & crypto::PERM::input_controller)) {
            return;
          } else {
            break;
          }
        case MOUSE_MOVE_REL_MAGIC_GEN5:
        case MOUSE_MOVE_ABS_MAGIC:
        case MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5:
        case MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5:
        case SCROLL_MAGIC_GEN5:
        case SS_HSCROLL_MAGIC:
          if (!(permission & crypto::PERM::input_mouse)) {
            return;
          } else {
            break;
          }
        case KEY_DOWN_EVENT_MAGIC:
        case KEY_UP_EVENT_MAGIC:
        case UTF8_TEXT_EVENT_MAGIC:
          if (!(permission & crypto::PERM::input_kbd)) {
            return;
          } else {
            break;
          }
        case SS_TOUCH_MAGIC:
          if (!(permission & crypto::PERM::input_touch)) {
            return;
          } else {
            break;
          }
        case SS_PEN_MAGIC:
          if (!(permission & crypto::PERM::input_pen)) {
            return;
          } else {
            break;
          }
        default:
          // Unknown input event
          return;
      }
    }
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      if (input->input_closed) {
        return;
      }
      input->input_queue.push_back({
        std::move(input_data),
        input->guide_permission_state.load(std::memory_order_acquire),
        (permission & crypto::PERM::input_controller) != crypto::PERM::_no,
      });
      schedule_input_task = geometry::request_serialized_worker_wake(input->input_queue_task_scheduled);
    }
    if (schedule_input_task) {
      task_pool.push(passthrough_next_message, input);
    }
  }

#ifdef SUNSHINE_TESTS
  bool validate_packet_for_tests(const std::vector<std::uint8_t> &input_data) {
    return validate_packet(input_data).has_value();
  }

  std::optional<platf::touch_port_t> monitor_touch_port_for_tests(const input::touch_port_t &touch_port, std::pair<float, float> &coords) {
    return monitor_touch_port(touch_port, coords);
  }
#endif

  void reset(std::shared_ptr<input_t> &input) {
    if (!input) {
      return;
    }
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      if (input->input_closed) {
        return;
      }
      input->input_closed = true;
      input->input_queue.clear();
    }

    // Finish any in-flight packet on the single input worker, then release.
    // No producer may enqueue another press after the queue is sealed above.
    task_pool.push([input]() {
      task_pool.cancel(input->key_press_repeat_id);
      input->key_press_repeat_id = nullptr;
      task_pool.cancel(input->mouse_left_button_timeout);
      input->mouse_left_button_timeout = nullptr;
      for (int x = 1; x < mouse_press.size(); ++x) {
        if (mouse_press_owner[x] == input.get()) {
          platf::button_mouse(platf_input, x, true);
          mouse_press[x] = false;
          mouse_press_owner[x] = nullptr;
        }
      }
      for (const auto &[client_key, held] : input->keys) {
        release_key(held);
      }
      input->keys.clear();
      input->shortcutFlags = 0;
      input->guide_key_pressed = false;
      for (auto &gamepad : input->gamepads) {
        reset_gamepad(gamepad);
      }
      input->allocated_gamepads.store(0, std::memory_order_relaxed);
      if (input->client_context) {
        platf::touch_input_t touch {};
        touch.eventType = LI_TOUCH_EVENT_CANCEL_ALL;
        platf::touch_update(input->client_context.get(), {}, touch);
        platf::pen_input_t pen {};
        pen.eventType = LI_TOUCH_EVENT_CANCEL_ALL;
        platf::pen_update(input->client_context.get(), {}, pen);
        // Destroy per-client devices and cancel backend repeat timers on the
        // same worker, even if transport callbacks still retain input_t.
        input->client_context.reset();
      }
      input->accumulated_vscroll_delta = 0;
      input->accumulated_hscroll_delta = 0;
      BOOST_LOG(debug) << "Released disconnected client's keyboard, mouse, controllers, touch and pen input";
    });
  }

  class deinit_t: public platf::deinit_t {
  public:
    ~deinit_t() override {
      mouse_controller.reset();
      mouse_backend.reset();
      platf_input.reset();
    }
  };

  [[nodiscard]] std::unique_ptr<platf::deinit_t> init() {
    platf_input = platf::input();
    mouse_backend = std::make_unique<platform_mouse_backend_t>(platf_input);
    mouse_controller = std::make_unique<mouse_input::controller_t>(*mouse_backend);

    return std::make_unique<deinit_t>();
  }

  bool probe_gamepads() {
    auto input = static_cast<platf::input_t *>(platf_input.get());
    const auto gamepads = platf::supported_gamepads(input);
    for (auto &gamepad : gamepads) {
      if (gamepad.is_enabled && gamepad.name != "auto") {
        return false;
      }
    }
    return true;
  }

  bool has_gamepad(const std::shared_ptr<input_t> &input) {
    return input && input->allocated_gamepads.load(std::memory_order_relaxed) != 0;
  }

  std::shared_ptr<input_t> alloc(safe::mail_t mail, guide_button_config_t guide_button, bool persist_gamepads) {
    auto input = std::make_shared<input_t>(
      mail->event<input::touch_port_t>(mail::touch_port),
      mail->queue<platf::gamepad_feedback_msg_t>(mail::gamepad_feedback, platf::GAMEPAD_FEEDBACK_QUEUE_CAPACITY, false),
      guide_button
    );
    input->persist_gamepads = persist_gamepads;
    start_input_geometry_refresh(input);

    // Workaround to ensure new frames will be captured when a client connects
    task_pool.pushDelayed([]() {
      if (mouse_controller) {
        mouse_controller->move_relative({1, 1});
        mouse_controller->move_relative({-1, -1});
      }
    },
                          100ms);

    return input;
  }
}  // namespace input
