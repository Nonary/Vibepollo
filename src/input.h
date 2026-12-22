/**
 * @file src/input.h
 * @brief Declarations for gamepad, keyboard, and mouse input handling.
 */
#pragma once

// standard includes
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <utility>
#include <vector>

// local includes
#include "crypto.h"
#include "input_session_config.h"
#include "platform/common.h"
#include "thread_safe.h"

namespace input {
  struct input_t;
  struct touch_port_t;

  void print(void *input);
  /**
   * @brief Permanently close a client's input queue and release its host input on the input worker.
   * @details Safe to call repeatedly. Allocate a new context before accepting a new session's input.
   */
  void reset(std::shared_ptr<input_t> &input);
  void passthrough(std::shared_ptr<input_t> &input, std::vector<std::uint8_t> &&input_data, const crypto::PERM &permission, std::uint32_t features = 0);
  void passthrough_controller_mic(std::shared_ptr<input_t> &input, std::span<const std::uint8_t> packet, const crypto::PERM &permission);
  // Order Guide neutralization on the input worker after a live permission loss.
  // Queued Guide presses retain admission permission and the permission generation.
  void update_guide_button_permissions(const std::shared_ptr<input_t> &input, const crypto::PERM &permission);

#ifdef SUNSHINE_TESTS
  bool validate_packet_for_tests(const std::vector<std::uint8_t> &input_data);
#endif

  [[nodiscard]] std::unique_ptr<platf::deinit_t> init();

  bool probe_gamepads();

  std::shared_ptr<input_t> alloc(safe::mail_t mail, guide_button_config_t guide_button, bool persist_gamepads = false);

  /**
   * @brief Whether any gamepad slot of this input context is currently allocated.
   * @details Reads an atomic summary published by the input worker; no gamepad state is shared.
   */
  bool has_gamepad(const std::shared_ptr<input_t> &input);

  struct touch_port_t: public platf::touch_port_t {
    int env_width;
    int env_height;

    // Offset x and y coordinates of the client
    float client_offsetX;
    float client_offsetY;

    float scalar_inv;
    float scalar_tpcoords;

    int env_logical_width;
    int env_logical_height;

    std::uint64_t capture_generation = 0;
    std::uint64_t geometry_sequence = 0;
    bool geometry_valid = true;
    platf::input_geometry_target_identity_t geometry_target;

    explicit operator bool() const {
      return geometry_valid && width != 0 && height != 0 && env_width != 0 && env_height != 0;
    }
  };

  /**
   * @brief Scale the ellipse axes according to the provided size.
   * @param val The major and minor axis pair.
   * @param rotation The rotation value from the touch/pen event.
   * @param scalar The scalar cartesian coordinate pair.
   * @return The major and minor axis pair.
   */
  std::pair<float, float> scale_client_contact_area(const std::pair<float, float> &val, uint16_t rotation, const std::pair<float, float> &scalar);
}  // namespace input
