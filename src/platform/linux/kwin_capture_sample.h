#pragma once

#include "packaging/linux/vibepollo-session-protocol.h"
#include "private_display_mode_policy.h"

#include <cstring>
#include <spa/buffer/buffer.h>
#include <spa/param/video/raw.h>
#include <vector>

namespace platf::kwin_capture_relay {
  struct mode_t {
    uint32_t width;
    uint32_t height;
    uint32_t fps;

    bool supports_rate(double hz) const {
      return hz >= fps || linux_private_display::mode_policy::refresh_matches(hz, fps);
    }

    bool matches_output(int32_t w, int32_t h, int32_t millihz, int32_t original_millihz) const {
      return w > 0 && h > 0 && static_cast<uint32_t>(w) == width && static_cast<uint32_t>(h) == height &&
             millihz > 0 && supports_rate(millihz / 1000.0) &&
             linux_private_display::mode_policy::refresh_matches(millihz / 1000.0, original_millihz / 1000.0);
    }

    bool matches_format(const spa_video_info_raw &raw) const {
      const auto supports = [&](spa_fraction rate) {
        return rate.num == 0 || (rate.denom && supports_rate(static_cast<double>(rate.num) / rate.denom));
      };
      return raw.size.width == width && raw.size.height == height &&
             (raw.format == SPA_VIDEO_FORMAT_BGRA || raw.format == SPA_VIDEO_FORMAT_BGRx) &&
             raw.color_primaries != SPA_VIDEO_COLOR_PRIMARIES_BT2020 &&
             (raw.transfer_function == SPA_VIDEO_TRANSFER_UNKNOWN ||
              raw.transfer_function == SPA_VIDEO_TRANSFER_SRGB ||
              raw.transfer_function == SPA_VIDEO_TRANSFER_BT709 ||
              raw.transfer_function == SPA_VIDEO_TRANSFER_GAMMA22) &&
             supports(raw.framerate) && supports(raw.max_framerate);
    }

    // The frame is always allocated from the broker-validated mode. Check the
    // complete producer layout before reading pixels or growing the vector.
    bool copy_frame(const spa_data &plane, std::vector<uint8_t> &pixels) const {
      if (!vibepollo_session_capture_mode_valid(width, height, fps) || !plane.data || !plane.chunk ||
          (plane.type != SPA_DATA_MemFd && plane.type != SPA_DATA_MemPtr)) return false;
      const auto &chunk = *plane.chunk;
      const auto row_size = width * 4U;
      if (chunk.stride < static_cast<int32_t>(row_size) || chunk.offset > plane.maxsize ||
          chunk.size > plane.maxsize - chunk.offset || (chunk.flags & SPA_CHUNK_FLAG_CORRUPTED)) return false;
      const uint64_t end_of_rows = static_cast<uint64_t>(height - 1U) * chunk.stride + row_size;
      if (end_of_rows > chunk.size || chunk.size > VIBEPOLLO_SESSION_CAPTURE_MAX_PIXELS * 4U) return false;
      const auto *source = static_cast<const uint8_t *>(plane.data) + chunk.offset;
      pixels.resize(static_cast<size_t>(row_size) * height);
      if (static_cast<uint32_t>(chunk.stride) == row_size) {
        std::memcpy(pixels.data(), source, pixels.size());
      } else {
        for (size_t y = 0; y < height; ++y) {
          std::memcpy(pixels.data() + y * row_size, source + y * chunk.stride, row_size);
        }
      }
      return true;
    }
  };
}  // namespace platf::kwin_capture_relay
