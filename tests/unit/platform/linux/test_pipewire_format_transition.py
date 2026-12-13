"""Exercise the live PipeWire callbacks with real SPA formats and a recorded buffer queue."""

import pathlib
import shlex
import subprocess
import sys
import tempfile


def before(source, start, end):
    begin = source.index(start)
    return source[begin:source.index(end, begin)]


def main():
    root = pathlib.Path(sys.argv[1])
    compiler = sys.argv[2]
    source = (root / "src/platform/linux/pipewire.cpp").read_text()
    types = before(source, "  struct format_map_t {", "  struct dmabuf_format_info_t {")
    removal = before(source, "    static void on_add_buffer(", "    static void on_process(")
    format_change = before(source, "    static void on_param_changed(", "    constexpr static const struct pw_stream_events")
    program = r'''
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>
#include <libdrm/drm_fourcc.h>
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include "src/platform/linux/kwin_capture_sample.h"
#include "src/platform/linux/pipewire_buffer_pool.h"

using namespace std::literals;
namespace pipewire {
std::vector<pw_buffer *> returned;
int updates = 0;
int record_return(pw_stream *, pw_buffer *buffer) {
    returned.push_back(buffer);
    return 0;
}
int record_update(pw_stream *, const spa_pod **, uint32_t) {
    ++updates;
    return 0;
}
#define pw_stream_queue_buffer record_return
#define pw_stream_update_params record_update
#define BOOST_LOG(level) if constexpr (false) std::clog
constexpr int SPA_POD_BUFFER_SIZE = 32768;
'''
    program += types + removal + format_change + r'''
}

int main() {
    using namespace pipewire;
    stream_data_t data;
    data.shared = std::make_shared<shared_state_t>();
    pw_buffer old_frame{}, new_frame{};
    on_add_buffer(&data, &old_frame);
    on_add_buffer(&data, &new_frame);
    std::array<uint8_t, 512> storage{};
    spa_pod_builder builder = SPA_POD_BUILDER_INIT(storage.data(), storage.size());
    spa_video_info_raw raw{};
    raw.format = SPA_VIDEO_FORMAT_BGRA;
    raw.size = SPA_RECTANGLE(2560, 1440);
    raw.color_primaries = SPA_VIDEO_COLOR_PRIMARIES_BT709;
    raw.transfer_function = SPA_VIDEO_TRANSFER_BT709;
    raw.color_range = SPA_VIDEO_COLOR_RANGE_0_255;
    raw.color_matrix = SPA_VIDEO_COLOR_MATRIX_RGB;
    const auto *format = spa_format_video_raw_build(&builder, SPA_PARAM_Format, &raw);
    assert(format);

    data.format.info.raw.size = SPA_RECTANGLE(1920, 1080);
    data.current_buffer = &old_frame;
    data.frame_ready = true;
    on_param_changed(&data, SPA_PARAM_Buffers, nullptr);
    assert(returned.empty() && updates == 0);
    assert(data.frame_ready && data.current_buffer == &old_frame);
    assert(data.format.info.raw.size.width == 1920);

    on_param_changed(&data, SPA_PARAM_Format, format);
    assert(returned.size() == 1 && returned.front() == &old_frame && updates == 1);
    assert(!data.frame_ready && !data.current_buffer);
    assert(data.format.info.raw.size.width == 2560 && data.drm_format == DRM_FORMAT_ARGB8888);
    assert(data.shared->negotiated_width == 2560 && data.shared->negotiated_height == 1440);
    assert(data.shared->color_primaries == SPA_VIDEO_COLOR_PRIMARIES_BT709);

    data.current_buffer = &new_frame;
    data.frame_ready = true;
    on_param_changed(&data, SPA_PARAM_Format, nullptr);
    assert(returned.size() == 2 && returned.back() == &new_frame && updates == 1);
    assert(!data.frame_ready && !data.current_buffer && !data.drm_format);
    assert(!data.format.info.raw.size.width && !data.format.info.raw.size.height);
    assert(!data.shared->negotiated_width && !data.shared->negotiated_height);
    assert(data.shared->pixel_format == SPA_VIDEO_FORMAT_UNKNOWN);
    assert(data.shared->color_primaries == SPA_VIDEO_COLOR_PRIMARIES_UNKNOWN);
    assert(data.shared->transfer_function == SPA_VIDEO_TRANSFER_UNKNOWN);
    assert(data.shared->color_range == SPA_VIDEO_COLOR_RANGE_UNKNOWN);
    assert(data.shared->color_matrix == SPA_VIDEO_COLOR_MATRIX_UNKNOWN);

    data.current_buffer = &old_frame;
    data.frame_ready = true;
    on_remove_buffer(&data, &old_frame);
    assert(returned.size() == 2 && !data.frame_ready && !data.current_buffer);
    on_param_changed(&data, SPA_PARAM_Format, format);
    assert(returned.size() == 2 && updates == 2);
    // A mode-pinned relay must accept the requested format and stop if the producer resizes.
    data.relay_mode = platf::kwin_capture_relay::mode_t{2560, 1440, 60};
    on_param_changed(&data, SPA_PARAM_Format, format);
    assert(!data.shared->stream_dead && updates == 3);
    raw.size = SPA_RECTANGLE(1920, 1080);
    const auto *resized = spa_format_video_raw_build(&builder, SPA_PARAM_Format, &raw);
    assert(resized);
    data.current_buffer = &new_frame;
    data.frame_ready = true;
    on_param_changed(&data, SPA_PARAM_Format, resized);
    assert(data.shared->stream_dead && updates == 3);
    assert(!data.frame_ready && !data.current_buffer && !data.format.info.raw.size.width);
    assert(returned.size() == 3 && returned.back() == &new_frame);
    on_remove_buffer(&data, &new_frame);
}
'''
    flags = shlex.split(subprocess.check_output(
        ["pkg-config", "--cflags", "libpipewire-0.3", "libdrm"], text=True
    ))
    with tempfile.TemporaryDirectory(prefix="pipewire-format-") as directory:
        executable = pathlib.Path(directory) / "callbacks"
        subprocess.run(
            [compiler, "-std=c++20", "-I", str(root), *flags, "-x", "c++", "-", "-o", executable],
            input=program, text=True, check=True
        )
        subprocess.run([executable], check=True)


if __name__ == "__main__":
    main()
