/** @file Session-owned SDR capture of an exact managed KWin output. */
#include "session_kwin_capture.h"
#include "session_kwin_frame.h"
#include "cuda.h"
#include "kmsgrab_managed_connector.h"
#include "misc.h"
#include "private_display.h"
#include "src/logging.h"
#include "src/video.h"
#include "vaapi.h"
#include "packaging/linux/vibepollo-session-capture-client.h"

#include <array>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <optional>
#include <string_view>

namespace platf::session_kwin_capture {
  using namespace std::chrono_literals;
  namespace {
    std::uint64_t generation() {
      const char *value = std::getenv("VIBEPOLLO_SESSION_GENERATION");
      if (!value || !*value) return 0;
      const auto end = value + std::strlen(value);
      std::uint64_t result = 0;
      const auto parsed = std::from_chars(value, end, result);
      return parsed.ec == std::errc {} && parsed.ptr == end ? result : 0;
    }

    class reader_t {
    public:
      bool start(const std::string &name, int width, int height, int fps) {
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        epoch = generation();
        if (!available() || !epoch || !vibepollo_session_capture_mode_valid(width, height, fps) ||
            vibepollo_open_kwin_capture(epoch, name.c_str(), width, height, fps, 2000, &control.el, &frames.el) != 0) return false;
        image_width = width;
        image_height = height;
        return next(deadline, first) == capture_e::ok;
      }

      capture_e check_control(std::chrono::steady_clock::time_point deadline) const {
        do {
          pollfd sockets[2] {{control.el, 0, 0}, {frames.el, 0, 0}};
          if (poll(sockets, 2, 0) < 0 && errno != EINTR) return capture_e::reinit;
          if ((sockets[0].revents | sockets[1].revents) & (POLLERR | POLLNVAL | POLLHUP)) return capture_e::reinit;
          switch (read_control(control.el, epoch)) {
            case control_e::current: return capture_e::ok;
            case control_e::revoked: return capture_e::reinit;
            case control_e::pending: break;
          }
        } while (std::chrono::steady_clock::now() < deadline);
        return capture_e::timeout;
      }

      capture_e next(std::chrono::steady_clock::time_point deadline, std::shared_ptr<std::uint8_t> &out) {
        pollfd sockets[2] {{control.el, POLLIN, 0}, {frames.el, POLLIN, 0}};
        for (;;) {
          const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
          if (remaining <= 0ms) return capture_e::timeout;
          const int n = poll(sockets, 2, static_cast<int>(remaining.count()));
          if (n < 0 && errno == EINTR) continue;
          if (n == 0) return capture_e::timeout;
          if (n < 0 || ((sockets[0].revents | sockets[1].revents) & (POLLERR | POLLNVAL | POLLHUP))) return capture_e::reinit;
          const auto state = check_control(deadline);
          if (state != capture_e::ok) return state;
          if (!(sockets[1].revents & POLLIN)) continue;
          out = receive_frame(frames.el, sequence, image_width, image_height);
          if (!out) return capture_e::reinit;
          ++sequence;
          return check_control(deadline);
        }
      }
      std::shared_ptr<std::uint8_t> first;
    private:
      file_t control, frames;
      std::uint64_t epoch {}, sequence {1};
      int image_width {}, image_height {};
    };

    struct image_t: img_t {
      std::shared_ptr<std::uint8_t> pixels;
    };

    class relay_display_t final: public display_t {
    public:
      relay_display_t(const output_t &output, mem_type_e type): mem_type(type) {
        input_output_name = output.name;
        captured_connector = output.name;
        width = output.width;
        height = output.height;
        offset_x = output.x;
        offset_y = output.y;
        logical_width = output.logical_width;
        logical_height = output.logical_height;
        env_width = output.desktop_width;
        env_height = output.desktop_height;
        env_logical_width = output.desktop_logical_width;
        env_logical_height = output.desktop_logical_height;
      }

      capture_e capture(const push_captured_image_cb_t &push, const pull_free_image_cb_t &pull, bool *) override {
        for (;;) {
          if (managed_capture_source) {
            const auto pending = linux_private_display::encoded_frame_gate(*managed_capture_source, true);
            // Start a new broker stream for a new layout. Bytes already queued
            // in this socket were captured under the previous transaction.
            if (pending && pending != encoded_frame_ticket) return capture_e::reinit;
          }
          auto frame = std::exchange(source.first, {});
          if (!frame) {
            const auto status = source.next(std::chrono::steady_clock::now() + 250ms, frame);
            if (status == capture_e::timeout) {
              if (!push(nullptr, false)) return capture_e::ok;
              continue;
            }
            if (status != capture_e::ok) return status;
          }
          std::shared_ptr<img_t> out;
          if (!pull(out) || !out) return capture_e::ok;
          const auto control = source.check_control(std::chrono::steady_clock::now() + 250ms);
          if (control == capture_e::timeout) {
            if (!push(nullptr, false)) return capture_e::ok;
            continue;
          }
          if (control != capture_e::ok) return control;
          auto &image = static_cast<image_t &>(*out);
          image.pixels = std::move(frame);
          image.data = image.pixels.get();
          image.frame_timestamp = std::chrono::steady_clock::now();
          image.host_processing_timestamp = image.frame_timestamp;
          image.capture_qualification = encoded_frame_ticket;
          if (!push(std::move(out), true)) return capture_e::ok;
        }
      }

      std::shared_ptr<img_t> alloc_img() override {
        auto image = std::make_shared<image_t>();
        image->capture_route = capture_route_e::session_sdr;
        image->width = width;
        image->height = height;
        image->pixel_pitch = 4;
        image->row_pitch = width * 4;
        return image;
      }
      int dummy_img(img_t *img) override {
        if (!img) return -1;
        auto &image = static_cast<image_t &>(*img);
        image.capture_qualification.reset();
        image.pixels = std::shared_ptr<std::uint8_t>(new std::uint8_t[std::size_t(width) * height * 4] {},
          std::default_delete<std::uint8_t[]> {});
        image.data = image.pixels.get();
        return 0;
      }
      std::unique_ptr<avcodec_encode_device_t> make_avcodec_encode_device(pix_fmt_e) override {
#ifdef SUNSHINE_BUILD_CUDA
        if (mem_type == mem_type_e::cuda) return cuda::make_avcodec_encode_device(width, height, false);
#endif
#ifdef SUNSHINE_BUILD_VAAPI
        if (mem_type == mem_type_e::vaapi) return va::make_avcodec_encode_device(width, height, false);
#endif
        return std::make_unique<avcodec_encode_device_t>();
      }
#ifdef SUNSHINE_BUILD_CUDA
      std::unique_ptr<nvenc_encode_device_t> make_nvenc_encode_device(pix_fmt_e format) override {
        if (mem_type != mem_type_e::cuda || format != pix_fmt_e::nv12) return nullptr;
        return cuda::make_nvenc_gl_encode_device(width, height, 0, 0, format, true);
      }
#endif
      reader_t source;
      std::optional<kms::managed_connector_t> managed_capture_source;
      std::shared_ptr<platf::capture_qualification_t> encoded_frame_ticket;
    private:
      mem_type_e mem_type;
    };
  }

  bool available() {
    const char *host = std::getenv("VIBEPOLLO_MACHINE_HOST");
    const char *session = std::getenv("VIBEPOLLO_SESSION_BACKEND");
    return host && std::string_view(host) == "1" && session && std::string_view(session) == "kwin" && generation();
  }

  bool has_frame(const std::string &name, int width, int height, int fps) {
    reader_t probe;
    return probe.start(name, width, height, fps);
  }

  bool supports(mem_type_e type, const video::config_t &config) {
    return available() && config.capture_source == video::capture_source_e::active_output && !config.dynamicRange &&
           !config.prefer_sdr_10bit && !config.rtx_hdr_active && !config.vrr_low_latency &&
           !config.chromaSamplingType && config.videoFormat != 3 && !config.shared_capture_pyrowave &&
           (type == mem_type_e::system || type == mem_type_e::cuda || type == mem_type_e::vaapi);
  }

  std::shared_ptr<display_t> open(mem_type_e type, const std::string &name, const video::config_t &config) {
    if (!supports(type, config)) return nullptr;
    const auto output = linux_private_display::session_sdr_output(name);
    if (!output) return nullptr;
    const auto source = kms::find_managed_connector(output->name);
    if (!source) return nullptr;
    auto display = std::make_shared<relay_display_t>(*output, type);
    display->managed_capture_source = source;
    display->encoded_frame_ticket = linux_private_display::encoded_frame_gate(*source, true);
    display->input_geometry_owner.store(display->encoded_frame_ticket);
    if (!display->source.start(output->name, output->width, output->height, config.framerate) ||
        !linux_private_display::session_sdr_reservation_current(name) ||
        kms::find_managed_connector(output->name) != source) return nullptr;
    BOOST_LOG(warning) << "Recovered SDR capture of reserved output [" << name << "] through the KWin session screencast (CPU upload).";
    return display;
  }
}
