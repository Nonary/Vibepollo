/** @file src/platform/linux/pyrowave_core.h
 * @brief Vulkan PyroWave encoder, independent of capture and network lifetimes.
 */
#pragma once
#include "gpu_snapshot.h"
#include "truehdr.h"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <sys/types.h>
#include <string>
#include <vector>

namespace pyrowave::linux_gpu {
  struct config_t {
    int width = 0, height = 0;
    bool yuv444 = false, ten_bit = false, hdr = false;
    std::array<float, 12> matrix {};
    std::string render_device;
    std::string truehdr_runtime;
    bool truehdr_external_sync = true;  // False selects the compatibility CPU-fence path.
  };

  struct source_t {
    const egl::surface_descriptor_t *surface = nullptr;
    std::function<bool(const egl::surface_descriptor_t &, const egl::gpu_snapshot_t::import_t &)> gpu_snapshot;
    // RAM capture and test images are BGRA8. Stride is in bytes.
    const std::uint8_t *pixels = nullptr;
    int width = 0, height = 0, stride = 0;
    int offset_x = 0, offset_y = 0;
    bool y_invert = false;
    // Capture color state is independent of framebuffer component precision.
    // An 8-bit KMS framebuffer can already contain BT.2020/PQ pixels.
    bool hdr10 = false;
    bool truehdr_enabled = false;
    int sdr_brightness = 0;
    platf::linux_truehdr::settings_t truehdr_settings {};
    const std::uint8_t *cursor = nullptr;
    int cursor_width = 0, cursor_height = 0;
    int cursor_x = 0, cursor_y = 0, cursor_dst_width = 0, cursor_dst_height = 0;
    const std::vector<std::array<std::uint16_t, 3>> *lut = nullptr;
  };

  struct packet_t {
    std::size_t offset, size;
  };

  class core_t {
  public:
    static std::unique_ptr<core_t> create(const config_t &config, std::string &error);
    // Called after stream/probe users drain, while the process deadline is live.
    static void shutdown();
    ~core_t();
    bool using_truehdr_external_sync() const;
    // Publish capabilities only from a successful probe on the specified DRM node.
    void remember_capture_modifiers() const;
    static std::optional<bool> supports_capture_modifier(dev_t node, std::uint32_t fourcc, std::uint64_t modifier, std::uint32_t width, std::uint32_t height);
    bool encode(const source_t &source, std::size_t budget, std::size_t boundary, std::vector<std::uint8_t> &bitstream, std::vector<packet_t> &packets, std::string &error, bool *capture_import_failed = nullptr);

  private:
    struct impl_t;
    core_t();
    std::unique_ptr<impl_t> impl;
  };
}  // namespace pyrowave::linux_gpu
