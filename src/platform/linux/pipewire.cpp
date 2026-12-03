/**
 * @file src/platform/linux/pipewire.cpp
 * @brief Shared classes for pipewire-based capture methods.
 */
// standard includes
#include <fstream>
#include <utility>

// lib includes
#include <gio/gio.h>
#include <fcntl.h>
#include <gio/gunixfdlist.h>
#include <libdrm/drm_fourcc.h>
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <spa/param/video/type-info.h>
#include <spa/pod/builder.h>

// local includes
#include "cuda.h"
#include "graphics.h"
#include "hdr_policy.h"
#include "kwin_capture_sample.h"
#include "pipewire_buffer_pool.h"
#include "pipewire_cuda_policy.h"
#include "pipewire_format.h"
#include "private_display.h"
#include "src/main.h"
#include "src/platform/common.h"
#include "src/video.h"
#include "vaapi.h"
#include "vulkan_encode.h"
#include "wayland.h"

#if !PW_CHECK_VERSION(1, 6, 0)
constexpr int SPA_VIDEO_TRANSFER_SMPTE2084 = 14;
#endif

namespace {
  // Buffer and limit constants
  // Seven formats with up to 200 modifiers each exceed a 4 KiB pod builder.
  constexpr int SPA_POD_BUFFER_SIZE = 32768;
  constexpr int MAX_PARAMS = 200;
  constexpr int MAX_DMABUF_FORMATS = 200;
  constexpr int MAX_DMABUF_MODIFIERS = 200;
}  // namespace

using namespace std::literals;

namespace pipewire {
  struct image_t: egl::img_descriptor_t {
    // CPU frames remain owned by the image until the encoder returns it.
    std::vector<uint8_t> pixels;
#ifdef __linux__
    // The snapshot's EGL display and GBM device must outlive its allocations.
    std::shared_ptr<egl::snapshot_device_t> snapshot_device;
    egl::gpu_snapshot_t snapshot;
#endif
  };

  struct format_map_t {
    uint64_t fourcc;
    int32_t pw_format;
  };

  static constexpr std::array<format_map_t, 7> format_map = {{
    {DRM_FORMAT_XBGR2101010, SPA_VIDEO_FORMAT_xBGR_210LE},
    {DRM_FORMAT_BGRA1010102, SPA_VIDEO_FORMAT_ARGB_210LE},
    {DRM_FORMAT_RGBA1010102, SPA_VIDEO_FORMAT_ABGR_210LE},
    {DRM_FORMAT_ABGR2101010, SPA_VIDEO_FORMAT_RGBA_102LE},
    {DRM_FORMAT_ARGB2101010, SPA_VIDEO_FORMAT_BGRA_102LE},
    {DRM_FORMAT_ARGB8888, SPA_VIDEO_FORMAT_BGRA},
    {DRM_FORMAT_XRGB8888, SPA_VIDEO_FORMAT_BGRx},
  }};

  struct shared_state_t {
    std::atomic<int> negotiated_width {0};
    std::atomic<int> negotiated_height {0};
    std::atomic<int> color_primaries {0};
    std::atomic<int> transfer_function {0};
    std::atomic<int> pixel_format {0};
    std::atomic<int> color_range {0};
    std::atomic<int> color_matrix {0};
    std::atomic<bool> stream_dead {false};
    std::atomic<bool> initializing {true};
    pw_stream_state previous_state = PW_STREAM_STATE_UNCONNECTED;
    pw_stream_state current_state = PW_STREAM_STATE_UNCONNECTED;
    std::string err_msg;
  };

  struct stream_data_t {
    struct pw_stream *stream = nullptr;
    struct spa_hook stream_listener {};
    struct spa_video_info format {};
    struct pw_buffer *current_buffer = nullptr;
    buffer_pool_t producer_buffers;
    std::chrono::steady_clock::time_point current_buffer_processing_start;
    uint64_t drm_format = 0;
    std::shared_ptr<shared_state_t> shared;
    std::mutex frame_mutex;
    std::condition_variable frame_cv;
    std::optional<platf::kwin_capture_relay::mode_t> relay_mode;
    size_t local_stride = 0;
    bool frame_ready = false;
    // Two distinct memory pools
    std::vector<uint8_t> buffer_a;
    std::vector<uint8_t> buffer_b;
    // Points to the buffer currently owned by fill_img
    std::vector<uint8_t> *front_buffer;
    // Points to the buffer currently being written by on_process
    std::vector<uint8_t> *back_buffer;

    stream_data_t():
        front_buffer(&buffer_a),
        back_buffer(&buffer_b) {}

    // Called under the PipeWire loop lock and frame_mutex. remove_buffer
    // clears a destroyed buffer separately, without returning it to the pool.
    void return_pending_frame() {
      frame_ready = false;
      if (auto *pending = std::exchange(current_buffer, nullptr)) {
        pw_stream_queue_buffer(stream, pending);
      }
    }
  };

  struct dmabuf_format_info_t {
    int32_t format;
    uint64_t *modifiers;
    int n_modifiers;
  };

  class pipewire_t: public std::enable_shared_from_this<pipewire_t> {
    // The capture image pool retains its own reference after all encoders
    // have consumed a frame. Attach the buffer to the published reference,
    // so returning the buffer never depends on when the pool reuses an image.
    struct frame_lease_t {
      std::shared_ptr<pipewire_t> connection;
      std::shared_ptr<platf::img_t> image;
      buffer_pool_t::loan_t loan;

      ~frame_lease_t() {
        pw_thread_loop_lock(connection->loop);
        if (auto *buffer = connection->stream_data.producer_buffers.release(loan)) {
          pw_stream_queue_buffer(connection->stream_data.stream, buffer);
        }
        pw_thread_loop_unlock(connection->loop);

        // A synchronous encoder can receive the pooled image again on a
        // timeout when a new session joins. Its old pixels are now recycled.
        auto &descriptor = static_cast<image_t &>(*image);
        descriptor.reset();
        descriptor.sequence = 0;
      }
    };

  public:
    pipewire_t():
        loop(pw_thread_loop_new("Pipewire thread", nullptr)) {
      BOOST_LOG(debug) << "[pipewire] Start PW thread loop"sv;
      if (loop) {
        pw_thread_loop_start(loop);
      }
    }

    ~pipewire_t() {
      if (!loop) {
        return;
      }
      BOOST_LOG(debug) << "[pipewire] Destroying pipewire_t"sv;
      if (loop) {
        BOOST_LOG(debug) << "[pipewire] Stop PW thread loop"sv;
        pw_thread_loop_stop(loop);
      }
      try {
        cleanup_stream();
      } catch (const std::exception &e) {
        BOOST_LOG(error) << "[pipewire] Standard exception caught in ~pipewire_t: "sv << e.what();
      } catch (...) {
        BOOST_LOG(error) << "[pipewire] Unknown exception caught in ~pipewire_t"sv;
      }

      pw_thread_loop_lock(loop);

      if (core) {
        BOOST_LOG(debug) << "[pipewire] Disconnect PW core"sv;
        pw_core_disconnect(core);
        core = nullptr;
      }
      if (context) {
        BOOST_LOG(debug) << "[pipewire] Destroy PW context"sv;
        pw_context_destroy(context);
        context = nullptr;
      }

      pw_thread_loop_unlock(loop);

      if (fd >= 0) {
        BOOST_LOG(debug) << "[pipewire] Close pipewire_fd"sv;
        close(fd);
      }
      BOOST_LOG(debug) << "[pipewire] Stop PW thread loop"sv;
      pw_thread_loop_stop(loop);
      BOOST_LOG(debug) << "[pipewire] Destroy PW thread loop"sv;
      pw_thread_loop_destroy(loop);
    }

    std::mutex &frame_mutex() {
      return stream_data.frame_mutex;
    }

    std::condition_variable &frame_cv() {
      return stream_data.frame_cv;
    }

    bool is_frame_ready() const {
      return stream_data.frame_ready;
    }

    void set_frame_ready(bool ready) {
      stream_data.frame_ready = ready;
    }

    int init(const int stream_fd, const uint32_t stream_node, const uint64_t stream_object_serial, std::shared_ptr<shared_state_t> shared_state) {
      if (!loop) {
        if (stream_fd >= 0) {
          close(stream_fd);
        }
        return -1;
      }
      fd = stream_fd;
      node = stream_node;
      object_serial = stream_object_serial;
      stream_data.shared = std::move(shared_state);

      pw_thread_loop_lock(loop);
      auto unlock_loop = util::fail_guard([&]() {
        pw_thread_loop_unlock(loop);
      });
      BOOST_LOG(debug) << "[pipewire] Setup PW context"sv;
      context = pw_context_new(pw_thread_loop_get_loop(loop), nullptr, 0);
      if (context) {
        BOOST_LOG(debug) << "[pipewire] Connect PW context to fd"sv;
        if (fd >= 0) {
          core = pw_context_connect_fd(context, fd, nullptr, 0);
        } else {
          core = pw_context_connect(context, nullptr, 0);
        }
        if (core) {
          pw_core_add_listener(core, &core_listener, &core_events, nullptr);
        } else {
          BOOST_LOG(debug) << "[pipewire] Failed to connect to PW core. Error: "sv << errno << "(" << strerror(errno) << ")"sv;
          return -1;
        }
      } else {
        BOOST_LOG(debug) << "[pipewire] Failed to setup PW context. Error: "sv << errno << "(" << strerror(errno) << ")"sv;
        return -1;
      }

      return 0;
    }

    void cleanup_stream() {
      BOOST_LOG(debug) << "[pipewire] Cleaning up stream"sv;
      if (loop && stream_data.stream) {
        pw_thread_loop_lock(loop);

        // 1. Lock the frame mutex to stop fill_img
        BOOST_LOG(debug) << "[pipewire] Stop fill_img"sv;
        {
          std::scoped_lock lock(stream_data.frame_mutex);
          stream_data.return_pending_frame();
        }

        if (stream_data.stream) {
          BOOST_LOG(debug) << "[pipewire] Disconnect stream"sv;
          pw_stream_disconnect(stream_data.stream);
          BOOST_LOG(debug) << "[pipewire] Destroy stream"sv;
          pw_stream_destroy(stream_data.stream);
          stream_data.stream = nullptr;
        }

        pw_thread_loop_unlock(loop);
      }
    }

    int ensure_stream(const platf::mem_type_e mem_type, const uint32_t width, const uint32_t height, const uint32_t refresh_rate, const struct dmabuf_format_info_t *dmabuf_infos, const int n_dmabuf_infos, const bool display_is_nvidia) {
      pw_thread_loop_lock(loop);
      if (!stream_data.stream) {
        if (!core) {
          BOOST_LOG(debug) << "[pipewire] PW core not available. Cannot ensure stream."sv;
          pw_thread_loop_unlock(loop);
          return -1;
        }

        struct pw_properties *props = pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE, "Screen", nullptr);
        if (!props) {
          pw_thread_loop_unlock(loop);
          return -1;
        }
        if (stream_data.relay_mode) {
          pw_properties_set(props, "node.dont-fallback", "true");
          pw_properties_set(props, "node.dont-move", "true");
          pw_properties_set(props, PW_KEY_NODE_DONT_RECONNECT, "true");
        }
#ifdef PW_KEY_TARGET_OBJECT
        // If pipewire supports setting a PW_KEY_TARGET_OBJECT via object serial and the serial is valid (lower 32-bits not SPA_ID_INVALID, see PW_KEY_OBJECT_SERIAL docs), use it.
        if ((object_serial & SPA_ID_INVALID) != SPA_ID_INVALID) {
          BOOST_LOG(debug) << "[pipewire] Set PW stream target object to serial: "sv << object_serial;
          pw_properties_setf(props, PW_KEY_TARGET_OBJECT, "%" PRIu64, object_serial);
          node = PW_ID_ANY;  // Force pw_connect_stream to connect via object serial in PW_KEY_TARGET_OBJECT with this value.
        }
#endif

        BOOST_LOG(debug) << "[pipewire] Create PW stream"sv;
        stream_data.stream = pw_stream_new(core, "Apollo Video Capture", props);
        if (!stream_data.stream) {
          pw_thread_loop_unlock(loop);
          return -1;
        }
        pw_stream_add_listener(stream_data.stream, &stream_data.stream_listener, &stream_events, &stream_data);

        std::array<uint8_t, SPA_POD_BUFFER_SIZE> buffer;
        struct spa_pod_builder pod_builder = SPA_POD_BUILDER_INIT(buffer.data(), buffer.size());

        int n_params = 0;
        std::array<const struct spa_pod *, MAX_PARAMS> params;

        // Add preferred parameters for DMA-BUF with modifiers
        // Use DMA-BUF for VAAPI, or for CUDA when the display GPU is NVIDIA (pure NVIDIA system).
        // On hybrid GPU systems (Intel+NVIDIA), DMA-BUFs come from the Intel GPU and cannot
        // be imported into CUDA, so we fall back to memory buffers in that case.
        bool use_dmabuf = n_dmabuf_infos > 0 && (mem_type == platf::mem_type_e::vaapi ||
                                                 mem_type == platf::mem_type_e::vulkan ||
                                                 (mem_type == platf::mem_type_e::cuda && display_is_nvidia));
        if (use_dmabuf) {
          for (int i = 0; i < n_dmabuf_infos; i++) {
            if ((force_sdr_formats_ && !is_sdr_format(dmabuf_infos[i].format)) ||
                (force_hdr10_formats_ && dmabuf_infos[i].format != SPA_VIDEO_FORMAT_xBGR_210LE)) {
              continue;
            }
            auto format_param = build_format_parameter(&pod_builder, width, height, refresh_rate, dmabuf_infos[i].format, dmabuf_infos[i].modifiers, dmabuf_infos[i].n_modifiers);
            params[n_params] = format_param;
            n_params++;
          }
        }

        // Add fallback for memptr
        for (const auto &fmt : format_map) {
          if (force_hdr10_formats_) {
            // The current CPU conversion path assumes 8-bit BGR pixels.
            // HDR capture requires an importable 10-bit DMA-BUF.
            break;
          }
          if ((force_sdr_formats_ && !is_sdr_format(fmt.pw_format)) ||
              (force_hdr10_formats_ && fmt.pw_format != SPA_VIDEO_FORMAT_xBGR_210LE)) {
            continue;
          }
          auto format_param = build_format_parameter(&pod_builder, width, height, refresh_rate, fmt.pw_format, nullptr, 0);
          params[n_params] = format_param;
          n_params++;
        }
        BOOST_LOG(debug) << "[pipewire] Connect PW stream - fd: "sv << fd << " node: "sv << node << " object serial: "sv << object_serial;
        if (n_params == 0 || std::any_of(params.begin(), params.begin() + n_params, [](const auto *param) {
              return param == nullptr;
            }) ||
            pw_stream_connect(stream_data.stream, PW_DIRECTION_INPUT, node, (enum pw_stream_flags)(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
                (stream_data.relay_mode ? PW_STREAM_FLAG_DONT_RECONNECT : 0)), params.data(), n_params) < 0) {
          pw_thread_loop_unlock(loop);
          return -1;
        }
      }
      pw_thread_loop_unlock(loop);
      return 0;
    }

    static void close_img_fds(egl::img_descriptor_t *img_descriptor) {
      for (int &fd : img_descriptor->sd.fds) {
        if (fd >= 0) {
          close(fd);
          fd = -1;
        }
      }
    }

    static void fill_img_metadata(egl::img_descriptor_t *img_descriptor, struct spa_buffer *buf) {
      img_descriptor->frame_timestamp = std::chrono::steady_clock::now();

      struct spa_meta_header *h = static_cast<struct spa_meta_header *>(
        spa_buffer_find_meta_data(buf, SPA_META_Header, sizeof(*h))
      );
      if (h) {
        img_descriptor->seq = h->seq;
        img_descriptor->pts = h->pts;
      }

      if (buf->n_datas > 0) {
        img_descriptor->pw_flags = buf->datas[0].chunk->flags;
      }

      struct spa_meta_region *damage = static_cast<struct spa_meta_region *>(
        spa_buffer_find_meta_data(buf, SPA_META_VideoDamage, sizeof(*damage))
      );
      img_descriptor->pw_damage = (damage && damage->region.size.width > 0 && damage->region.size.height > 0) ? std::optional<bool>(true) : std::nullopt;
    }

    static bool fill_img_dmabuf(egl::img_descriptor_t *img_descriptor, struct spa_buffer *buf, const stream_data_t &d) {
      if (buf->n_datas > std::size(img_descriptor->sd.fds)) return false;
      img_descriptor->sd.width = d.format.info.raw.size.width;
      img_descriptor->sd.height = d.format.info.raw.size.height;
      img_descriptor->sd.modifier = d.format.info.raw.modifier;
      img_descriptor->sd.fourcc = d.drm_format;
      for (uint32_t i = 0; i < buf->n_datas; i++) {
        if (!buf->datas[i].chunk || buf->datas[i].type != SPA_DATA_DmaBuf ||
            (img_descriptor->sd.fds[i] = fcntl(buf->datas[i].fd, F_DUPFD_CLOEXEC, 0)) < 0) {
          close_img_fds(img_descriptor);
          return false;
        }
        img_descriptor->sd.pitches[i] = buf->datas[i].chunk->stride;
        img_descriptor->sd.offsets[i] = buf->datas[i].chunk->offset;
      }
      return true;
    }

    bool fill_img(std::shared_ptr<platf::img_t> &published_image) {
      auto *img = published_image.get();
      pw_thread_loop_lock(loop);
      auto unlock = util::fail_guard([&] { pw_thread_loop_unlock(loop); });
      std::scoped_lock lock(stream_data.frame_mutex);

      if (stream_data.shared && stream_data.shared->stream_dead.load()) {
        img->data = nullptr;
        close_img_fds(static_cast<egl::img_descriptor_t *>(img));
        return false;
      }

      if (!stream_data.current_buffer) {
        img->data = nullptr;
        return false;
      }

      struct spa_buffer *buf = stream_data.current_buffer->buffer;
      if (buf->datas[0].chunk->size != 0) {
        auto *img_descriptor = static_cast<egl::img_descriptor_t *>(img);
        fill_img_metadata(img_descriptor, buf);
        img_descriptor->host_processing_timestamp = stream_data.current_buffer_processing_start;
        if (buf->datas[0].type == SPA_DATA_DmaBuf) {
          if (!fill_img_dmabuf(img_descriptor, buf, stream_data)) return false;
          auto lease = std::make_shared<frame_lease_t>();
          lease->connection = shared_from_this();
          lease->image = published_image;
          const bool last_buffer = stream_data.producer_buffers.lend(*std::exchange(stream_data.current_buffer, nullptr), lease->loan);
          img_descriptor->borrowed_dmabuf = true;
          published_image = std::shared_ptr<platf::img_t>(std::move(lease), img);
          return last_buffer;
        } else {
          auto *owned_image = static_cast<image_t *>(img);
          owned_image->pixels.swap(*stream_data.front_buffer);
          img->data = owned_image->pixels.data();
          img->row_pitch = stream_data.local_stride;
        }
      }
      return false;
    }

    void set_negotiate_maxframerate(bool negotiate_maxframerate) {
      negotiate_maxframerate_ = negotiate_maxframerate;
    }

    void set_gamescope_requested_size(bool enabled) {
      gamescope_requested_size_ = enabled;
    }

    void set_force_hdr10_formats(bool enabled) {
      force_hdr10_formats_ = enabled;
    }

    void set_force_sdr_formats(bool enabled) {
      force_sdr_formats_ = enabled;
    }

    void configure_session_relay(platf::kwin_capture_relay::mode_t mode) {
      stream_data.relay_mode = mode;
      force_sdr_formats_ = true;
      negotiate_maxframerate_ = true;
    }

#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
    // Transfer an owned CPU sample and its negotiated format together. A
    // renegotiation or disconnect cannot replace either while the loop is locked.
    platf::capture_e take_sdr_memory_frame(uint32_t width, uint32_t height,
                                           std::vector<uint8_t> &pixels, size_t &stride, uint32_t &fourcc) {
      pw_thread_loop_lock(loop);
      auto unlock = util::fail_guard([&] { pw_thread_loop_unlock(loop); });
      std::scoped_lock lock(stream_data.frame_mutex);
      if (stream_data.shared->stream_dead.load()) return platf::capture_e::error;
      if (!std::exchange(stream_data.frame_ready, false) || !stream_data.current_buffer) {
        return platf::capture_e::timeout;
      }
      const auto &raw = stream_data.format.info.raw;
      const auto *buffer = stream_data.current_buffer->buffer;
      if (!stream_data.relay_mode || !stream_data.relay_mode->matches_format(raw) ||
          buffer->n_datas != 1 || stream_data.local_stride != width * 4U ||
          stream_data.front_buffer->size() != stream_data.local_stride * height) {
        return platf::capture_e::error;
      }
      stride = stream_data.local_stride;
      fourcc = raw.format == SPA_VIDEO_FORMAT_BGRA ? DRM_FORMAT_ARGB8888 : DRM_FORMAT_XRGB8888;
      pixels.swap(*stream_data.front_buffer);
      pw_stream_queue_buffer(stream_data.stream, std::exchange(stream_data.current_buffer, nullptr));
      return platf::capture_e::ok;
    }
#endif

  private:
    static bool is_sdr_format(int32_t format) {
      return format == SPA_VIDEO_FORMAT_BGRA || format == SPA_VIDEO_FORMAT_BGRx;
    }
    struct pw_thread_loop *loop;
    struct pw_context *context = nullptr;
    struct pw_core *core = nullptr;
    struct spa_hook core_listener {};
    struct stream_data_t stream_data;
    int fd = -1;
    uint32_t node = PW_ID_ANY;
    uint64_t object_serial = SPA_ID_INVALID;
    bool negotiate_maxframerate_ = true;
    bool gamescope_requested_size_ = false;
    bool force_sdr_formats_ = false;
    bool force_hdr10_formats_ = false;

    struct spa_pod *build_format_parameter(struct spa_pod_builder *b, uint32_t width, uint32_t height, uint32_t refresh_rate, int32_t format, uint64_t *modifiers, int n_modifiers) {
      struct spa_pod_frame object_frame;
      struct spa_pod_frame modifier_frame;
      std::array<struct spa_rectangle, 3> sizes;

      sizes[0] = SPA_RECTANGLE(width, height);  // Preferred
      sizes[1] = SPA_RECTANGLE(1, 1);
      sizes[2] = SPA_RECTANGLE(8192, 4096);

      spa_pod_builder_push_object(b, &object_frame, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
      spa_pod_builder_add(b, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video), 0);
      spa_pod_builder_add(b, SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), 0);
      spa_pod_builder_add(b, SPA_FORMAT_VIDEO_format, SPA_POD_Id(format), 0);
      if (stream_data.relay_mode) {
        spa_pod_builder_add(b, SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&sizes[0]), 0);
      } else {
        spa_pod_builder_add(b, SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&sizes[0], &sizes[1], &sizes[2]), 0);
      }
      if (gamescope_requested_size_) {
        // Valve's private SPA_FORMAT_VIDEO_requested_size property.
        spa_pod_builder_add(b, 0x70000, SPA_POD_Rectangle(&sizes[0]), 0);
      }
      add_framerate_parameters(b, negotiate_maxframerate_, stream_data.relay_mode ? refresh_rate : 0);

      if (format == SPA_VIDEO_FORMAT_xBGR_210LE) {
        spa_pod_builder_add(b, SPA_FORMAT_VIDEO_colorPrimaries, SPA_POD_Id(SPA_VIDEO_COLOR_PRIMARIES_BT2020), 0);
        spa_pod_builder_add(b, SPA_FORMAT_VIDEO_transferFunction, SPA_POD_Id(SPA_VIDEO_TRANSFER_SMPTE2084), 0);
        if (force_hdr10_formats_) {
          spa_pod_builder_add(b, SPA_FORMAT_VIDEO_colorMatrix, SPA_POD_Id(SPA_VIDEO_COLOR_MATRIX_RGB), 0);
          spa_pod_builder_add(b, SPA_FORMAT_VIDEO_colorRange, SPA_POD_Id(SPA_VIDEO_COLOR_RANGE_0_255), 0);
        }
      }

      if (n_modifiers) {
        spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_modifier, SPA_POD_PROP_FLAG_MANDATORY | SPA_POD_PROP_FLAG_DONT_FIXATE);
        spa_pod_builder_push_choice(b, &modifier_frame, SPA_CHOICE_Enum, 0);

        // Preferred value, we pick the first modifier be the preferred one
        spa_pod_builder_long(b, modifiers[0]);
        for (uint32_t i = 0; i < n_modifiers; i++) {
          spa_pod_builder_long(b, modifiers[i]);
        }

        spa_pod_builder_pop(b, &modifier_frame);
      }

      return static_cast<struct spa_pod *>(spa_pod_builder_pop(b, &object_frame));
    }

    static void on_core_info_cb([[maybe_unused]] void *user_data, const struct pw_core_info *pw_info) {
      BOOST_LOG(info) << "[pipewire] Connected to pipewire version "sv << pw_info->version;
    }

    static void on_core_error_cb([[maybe_unused]] void *user_data, const uint32_t id, const int seq, [[maybe_unused]] int res, const char *message) {
      BOOST_LOG(info) << "[pipewire] Pipewire Error, id:"sv << id << " seq:"sv << seq << " message: "sv << message;
    }

    constexpr static const struct pw_core_events core_events = {
      .version = PW_VERSION_CORE_EVENTS,
      .info = on_core_info_cb,
      .error = on_core_error_cb,
    };

    static void on_stream_state_changed(void *user_data, enum pw_stream_state old, enum pw_stream_state state, const char *err_msg) {
      BOOST_LOG(debug) << "[pipewire] PipeWire stream state: " << pw_stream_state_as_string(old)
                       << " -> " << pw_stream_state_as_string(state);

      auto *d = static_cast<stream_data_t *>(user_data);

      switch (state) {
        case PW_STREAM_STATE_PAUSED:
          if (d->shared && old == PW_STREAM_STATE_STREAMING && !d->shared->initializing.load()) {
            {
              std::scoped_lock lock(d->frame_mutex);
              d->return_pending_frame();
              d->shared->stream_dead.store(true);
              d->shared->current_state = state;
              d->shared->previous_state = old;
              d->shared->err_msg = "";
            }
            d->frame_cv.notify_all();
          }
          break;
        case PW_STREAM_STATE_ERROR:
          {
            std::scoped_lock lock(d->frame_mutex);
            d->shared->current_state = state;
            d->shared->previous_state = old;
            d->shared->err_msg = err_msg ? err_msg : "PipeWire stream error";
          }
          [[fallthrough]];
        case PW_STREAM_STATE_UNCONNECTED:
          if (d->shared) {
            d->shared->stream_dead.store(true);
            d->frame_cv.notify_all();
          }
          break;
        default:
          break;
      }
    }

    static void on_add_buffer(void *user_data, pw_buffer *buffer) {
      auto &data = *static_cast<stream_data_t *>(user_data);
      data.producer_buffers.add(*buffer);
    }

    static void on_remove_buffer(void *user_data, pw_buffer *buffer) {
      auto &data = *static_cast<stream_data_t *>(user_data);
      std::scoped_lock lock(data.frame_mutex);
      if (data.current_buffer == buffer) {
        data.current_buffer = nullptr;
        data.frame_ready = false;
      }
      data.producer_buffers.remove(*buffer);
    }

    static void on_process(void *user_data) {
      const auto processing_start = std::chrono::steady_clock::now();
      const auto d = static_cast<struct stream_data_t *>(user_data);
      struct pw_buffer *b = nullptr;

      // 1. Drain the queue: Always grab the most recent buffer
      while (struct pw_buffer *aux = pw_stream_dequeue_buffer(d->stream)) {
        if (b) {
          pw_stream_queue_buffer(d->stream, b);  // Return the older, unused buffer
        }
        b = aux;
      }

      if (!b) {
        return;
      }

      if (!d->format.info.raw.size.width || !d->format.info.raw.size.height ||
          !b->buffer || b->buffer->n_datas == 0 || !b->buffer->datas[0].chunk ||
          b->buffer->datas[0].chunk->size == 0 ||
          (b->buffer->datas[0].chunk->flags & SPA_CHUNK_FLAG_CORRUPTED)) {
        pw_stream_queue_buffer(d->stream, b);
        return;
      }

      if (d->relay_mode && (b->buffer->n_datas != 1 ||
          !d->relay_mode->copy_frame(b->buffer->datas[0], *d->back_buffer))) {
        pw_stream_queue_buffer(d->stream, b);
        d->shared->stream_dead = true;
        d->frame_cv.notify_all();
        return;
      }

      // 2. Fast Path: DMA-BUF
      if (b->buffer->datas[0].type == SPA_DATA_DmaBuf) {
        std::scoped_lock lock(d->frame_mutex);
        if (d->current_buffer) {
          pw_stream_queue_buffer(d->stream, d->current_buffer);
        }
        d->current_buffer = b;
        d->current_buffer_processing_start = processing_start;
        d->frame_ready = true;
      }
      // 3. Optimized Path: Software/MemPtr
      else if (b->buffer->datas[0].data != nullptr) {
        const auto &data = b->buffer->datas[0];
        size_t local_stride = d->format.info.raw.size.width * 4U;
        if (!d->relay_mode) {
          const size_t size = data.chunk->size;
          const size_t offset = data.chunk->offset;
          if (offset > data.maxsize || size > data.maxsize - offset || data.chunk->stride <= 0 ||
              static_cast<uint64_t>(data.chunk->stride) * d->format.info.raw.size.height > size) {
            pw_stream_queue_buffer(d->stream, b);
            return;
          }
          if (d->back_buffer->size() < size) d->back_buffer->resize(size);
          std::memcpy(d->back_buffer->data(), static_cast<const uint8_t *>(data.data) + offset, size);
          local_stride = data.chunk->stride;
        }

        {
          // Lock only for the pointer swap and state update
          std::scoped_lock lock(d->frame_mutex);
          if (d->current_buffer) {
            pw_stream_queue_buffer(d->stream, d->current_buffer);
          }
          std::swap(d->front_buffer, d->back_buffer);

          d->local_stride = local_stride;
          d->frame_ready = true;
          d->current_buffer = b;
          d->current_buffer_processing_start = processing_start;
        }

        // Keep the producer's metadata valid until this frame is replaced.
      } else {
        pw_stream_queue_buffer(d->stream, b);
        return;
      }

      d->frame_cv.notify_one();
    }

    static void on_param_changed(void *user_data, uint32_t id, const struct spa_pod *param) {
      if (id != SPA_PARAM_Format) return;
      const auto d = static_cast<struct stream_data_t *>(user_data);

      {
        std::scoped_lock lock(d->frame_mutex);
        d->return_pending_frame();
      }
      spa_video_info format {};
      if (!param || spa_format_parse(param, &format.media_type, &format.media_subtype) < 0 ||
          format.media_type != SPA_MEDIA_TYPE_video || format.media_subtype != SPA_MEDIA_SUBTYPE_raw ||
          spa_format_video_raw_parse(param, &format.info.raw) < 0) {
        d->format = {};
        d->drm_format = 0;
        if (d->shared) {
          d->shared->negotiated_width.store(0);
          d->shared->negotiated_height.store(0);
          d->shared->pixel_format.store(SPA_VIDEO_FORMAT_UNKNOWN);
          d->shared->color_primaries.store(SPA_VIDEO_COLOR_PRIMARIES_UNKNOWN);
          d->shared->transfer_function.store(SPA_VIDEO_TRANSFER_UNKNOWN);
          d->shared->color_range.store(SPA_VIDEO_COLOR_RANGE_UNKNOWN);
          d->shared->color_matrix.store(SPA_VIDEO_COLOR_MATRIX_UNKNOWN);
        }
        return;
      }
      if (d->relay_mode && !d->relay_mode->matches_format(format.info.raw)) {
        d->format = {};
        d->shared->stream_dead = true;
        d->frame_cv.notify_all();
        return;
      }
      d->format = format;

      BOOST_LOG(info) << "[pipewire] Video format: "sv << d->format.info.raw.format;
      BOOST_LOG(info) << "[pipewire] Size: "sv << d->format.info.raw.size.width << "x"sv << d->format.info.raw.size.height;
      BOOST_LOG(info) << "[pipewire] Color primaries: "sv << d->format.info.raw.color_primaries;
      BOOST_LOG(info) << "[pipewire] Transfer function: "sv << d->format.info.raw.transfer_function;
      if (d->format.info.raw.max_framerate.num == 0 && d->format.info.raw.max_framerate.denom == 1) {
        BOOST_LOG(info) << "[pipewire] Framerate (from compositor): 0/1 (variable rate capture)";
      } else {
        BOOST_LOG(info) << "[pipewire] Framerate (from compositor): "sv << d->format.info.raw.framerate.num << "/"sv << d->format.info.raw.framerate.denom;
        BOOST_LOG(info) << "[pipewire] Framerate (from compositor, max): "sv << d->format.info.raw.max_framerate.num << "/"sv << d->format.info.raw.max_framerate.denom;
      }

      int physical_w = d->format.info.raw.size.width;
      int physical_h = d->format.info.raw.size.height;

      if (d->shared) {
        d->shared->pixel_format.store(d->format.info.raw.format);
        d->shared->color_range.store(d->format.info.raw.color_range);
        d->shared->color_matrix.store(d->format.info.raw.color_matrix);
        int old_w = d->shared->negotiated_width.load();
        int old_h = d->shared->negotiated_height.load();
        int old_color_primaries = d->shared->color_primaries.load();
        int old_transfer_function = d->shared->transfer_function.load();

        if (physical_w != old_w || physical_h != old_h) {
          d->shared->negotiated_width.store(physical_w);
          d->shared->negotiated_height.store(physical_h);
        }

        if (d->format.info.raw.color_primaries != old_color_primaries || d->format.info.raw.transfer_function != old_transfer_function) {
          d->shared->color_primaries.store(d->format.info.raw.color_primaries);
          d->shared->transfer_function.store(d->format.info.raw.transfer_function);
        }
      }

      uint64_t drm_format = 0;
      for (const auto &fmt : format_map) {
        if (fmt.pw_format == d->format.info.raw.format) {
          drm_format = fmt.fourcc;
        }
      }
      d->drm_format = drm_format;

      uint32_t buffer_types = 0;
      if (spa_pod_find_prop(param, nullptr, SPA_FORMAT_VIDEO_modifier) != nullptr && d->drm_format) {
        BOOST_LOG(info) << "[pipewire] using DMA-BUF buffers"sv;
        buffer_types |= 1 << SPA_DATA_DmaBuf;
      } else {
        BOOST_LOG(info) << "[pipewire] using memory buffers"sv;
        buffer_types |= (1 << SPA_DATA_MemPtr) | (1 << SPA_DATA_MemFd);
      }

      // Ack the buffer type and metadata
      std::array<uint8_t, SPA_POD_BUFFER_SIZE> buffer;
      std::array<const struct spa_pod *, 3> params;
      int n_params = 0;
      struct spa_pod_builder pod_builder = SPA_POD_BUILDER_INIT(buffer.data(), buffer.size());
      auto buffer_param = static_cast<const struct spa_pod *>(spa_pod_builder_add_object(&pod_builder, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_dataType, SPA_POD_Int(buffer_types)));
      params[n_params] = buffer_param;
      n_params++;
      auto meta_param = static_cast<const struct spa_pod *>(spa_pod_builder_add_object(&pod_builder, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header), SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_header))));
      params[n_params] = meta_param;
      n_params++;
      int videoDamageRegionCount = 16;
      auto damage_param = static_cast<const struct spa_pod *>(spa_pod_builder_add_object(&pod_builder, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_VideoDamage), SPA_PARAM_META_size, SPA_POD_CHOICE_RANGE_Int(sizeof(struct spa_meta_region) * videoDamageRegionCount, sizeof(struct spa_meta_region) * 1, sizeof(struct spa_meta_region) * videoDamageRegionCount)));
      params[n_params] = damage_param;
      n_params++;

      pw_stream_update_params(d->stream, params.data(), n_params);
    }

    constexpr static const struct pw_stream_events stream_events = {
      .version = PW_VERSION_STREAM_EVENTS,
      .state_changed = on_stream_state_changed,
      .param_changed = on_param_changed,
      .add_buffer = on_add_buffer,
      .remove_buffer = on_remove_buffer,
      .process = on_process,
    };
  };

  class pipewire_display_t: public platf::display_t {
  public:
    ~pipewire_display_t() override {
      for (int i = 0; i < n_dmabuf_infos; ++i) {
        g_free(dmabuf_infos[i].modifiers);
      }
    }

    static bool init_pipewire_and_check_hwdevice_type(platf::mem_type_e hwdevice_type) {
      // Initialize pipewire to load necessary modules
      pw_init(nullptr, nullptr);

      // Check if we have a matching hwdevice_type
      switch (hwdevice_type) {
        using enum platf::mem_type_e;
        case system:
        case vaapi:
        case cuda:
        case vulkan:
          return true;
        default:
          return false;
      }
    }

    /**
     *  @brief Configure the pipewire stream
     *  @param display_name provide a stream for this display_name
     *  @param out_pipewire_fd set to the pipewire fd for the stream during function call (or -1 for using the local context)
     *  @param out_pipewire_node set to the pipewire node of the stream during function call (or PW_ID_ANY to refer to object_serial)
     *  @param out_pipewire_objectserial set the pipewire object serial of the stream during function call
     *  @returns 0 if the stream successfully configured
     */
    virtual int configure_stream(const std::string &display_name, int &out_pipewire_fd, uint32_t &out_pipewire_node, uint64_t &out_pipewire_objectserial) = 0;

    /**
     *  @brief Verify and update display parameters for logical dimensions, desktop dimensions and logical desktop dimensions (default is adapted from wlgrab)
     */
    virtual void verify_and_update_display_parameters() {
      // Query outputs directly using wayland wl::monitors()
      if (logical_height <= 0 || logical_width <= 0 || env_logical_height <= 0 || env_logical_width <= 0 || env_height <= 0 || env_width <= 0) {
        int desktop_width = 0;
        int desktop_height = 0;
        int desktop_logical_width = 0;
        int desktop_logical_height = 0;
        for (const auto &monitor : wl::monitors()) {
          BOOST_LOG(debug) << "[pipewire] Found output: '"sv << monitor->name << "' offset: "sv << monitor->viewport.offset_x << 'x' << monitor->viewport.offset_y << " resolution: "sv << monitor->viewport.width << 'x' << monitor->viewport.height << " logical resolution: "sv << monitor->viewport.logical_width << 'x' << monitor->viewport.logical_height;
          // If logical_width and logical_height are not valid try to update them to correct values by matching to monitor
          // position/dimension or position/logical dimensions here since we're iterating for maximum environment size anyway
          if ((logical_width <= 0 || logical_height <= 0) && monitor->viewport.offset_x == offset_x && monitor->viewport.offset_y == offset_y && ((monitor->viewport.width == width && monitor->viewport.height == height) || (monitor->viewport.logical_width == width && monitor->viewport.logical_height == height))) {
            this->logical_width = monitor->viewport.logical_width;
            this->logical_height = monitor->viewport.logical_height;
            BOOST_LOG(debug) << "[pipewire] Set logical resolution: "sv << logical_width << 'x' << logical_height;
          }
          // Update desktop dimensions to setup maximum environment size over all screens
          desktop_width = std::max(desktop_width, monitor->viewport.offset_x + monitor->viewport.width);
          desktop_height = std::max(desktop_height, monitor->viewport.offset_y + monitor->viewport.height);
          // Update desktop logical dimensions to setup maximum logical environment size over all screens
          desktop_logical_width = std::max(desktop_logical_width, monitor->viewport.offset_x + monitor->viewport.logical_width);
          desktop_logical_height = std::max(desktop_logical_height, monitor->viewport.offset_y + monitor->viewport.logical_height);
        }
        if (env_height <= 0 || env_width <= 0) {
          this->env_width = desktop_width;
          this->env_height = desktop_height;
          BOOST_LOG(debug) << "[pipewire] Set desktop resolution: "sv << env_width << 'x' << env_height;
        }
        if (env_logical_height <= 0 || env_logical_width <= 0) {
          this->env_logical_width = desktop_logical_width;
          this->env_logical_height = desktop_logical_height;
          BOOST_LOG(debug) << "[pipewire] Set desktop logical resolution: "sv << env_logical_width << 'x' << env_logical_height;
        }
      }
    }

    int init(platf::mem_type_e hwdevice_type, const std::string &display_name, const ::video::config_t &config) {
      // calculate frame interval we should capture at
      framerate = config.framerate;
      if (config.framerateX100 > 0) {
        AVRational fps_strict = ::video::framerateX100_to_rational(config.framerateX100);
        delay = std::chrono::nanoseconds(
          (static_cast<int64_t>(fps_strict.den) * 1'000'000'000LL) / fps_strict.num
        );
        BOOST_LOG(info) << "[pipewire] Requested frame rate [" << fps_strict.num << "/" << fps_strict.den << ", approx. " << av_q2d(fps_strict) << " fps]";
      } else {
        delay = std::chrono::nanoseconds {1s} / framerate;
        BOOST_LOG(info) << "[pipewire] Requested frame rate [" << framerate << "fps]";
      }
      mem_type = hwdevice_type;
#ifdef __linux__
      retained_inputs = config.shared_capture_pyrowave || ::video::consumer_is_pyrowave(config);
#endif
      source_is_private_display = platf::linux_private_display::is_private_output(display_name);

      if (get_dmabuf_modifiers() < 0) {
        return -1;
      }

      int pipewire_fd = -1;
      auto pipewire_node = PW_ID_ANY;  // Default for invalid stream from pipewire docs
      uint64_t pipewire_object_serial = SPA_ID_INVALID;  // Default for invalid stream from pipewire docs for PW_KEY_OBJECT_SERIAL
      // Fetch stream info
      if (configure_stream(display_name, pipewire_fd, pipewire_node, pipewire_object_serial) < 0 || (pipewire_node == PW_ID_ANY && (pipewire_object_serial & SPA_ID_INVALID) == SPA_ID_INVALID)) {
        BOOST_LOG(error) << "[pipewire] Could not find display with name: '"sv << display_name << "'";
        return -1;
      }
      BOOST_LOG(info) << "[pipewire] Streaming display '"sv << display_name << "' offset: "sv << offset_x << "x"sv << offset_y << " resolution: "sv << width << "x"sv << height;

      // Verify or update display parameters for streaming to ensure absolute touch inputs work as expected
      verify_and_update_display_parameters();

      framerate = config.framerate;

      if (!shared_state) {
        shared_state = std::make_shared<shared_state_t>();
      } else {
        shared_state->initializing.store(true);
        shared_state->stream_dead.store(false);
        shared_state->negotiated_width.store(0);
        shared_state->negotiated_height.store(0);
        shared_state->color_primaries.store(0);
        shared_state->transfer_function.store(0);
      }

      if (pipewire.init(pipewire_fd, pipewire_node, pipewire_object_serial, shared_state) < 0) {
        BOOST_LOG(error) << "[pipewire] Failed to init pipewire. pipewire_t::init() failed.";
        return -1;
      }

      // Start PipeWire now so format negotiation can proceed before capture start
      if (pipewire.ensure_stream(mem_type, width, height, framerate, dmabuf_infos.data(), n_dmabuf_infos, display_is_nvidia) < 0) {
        BOOST_LOG(error) << "[pipewire] Failed to ensure pipewire stream. pipewire_t::init() failed.";
        return -1;
      }

      // Wait for pipewire negotiation to finish so we have the proper negotiated dimensions
      const auto deadline = std::chrono::steady_clock::now() + 1500ms;
      auto stable_since = std::chrono::steady_clock::now();
      int negotiated_w = 0;
      int negotiated_h = 0;
      bool negotiated = false;
      while (std::chrono::steady_clock::now() < deadline && !shared_state->stream_dead.load()) {
        const int new_w = shared_state->negotiated_width.load();
        const int new_h = shared_state->negotiated_height.load();
        if (new_w != negotiated_w || new_h != negotiated_h) {
          negotiated_w = new_w;
          negotiated_h = new_h;
          stable_since = std::chrono::steady_clock::now();
        }
        if (negotiated_w > 0 && negotiated_h > 0 && negotiated_size_ready(negotiated_w, negotiated_h) &&
            std::chrono::steady_clock::now() - stable_since >= negotiated_size_settle_time()) {
          negotiated = true;
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
      if (!negotiated && negotiated_w > 0 && negotiated_h > 0 && !shared_state->stream_dead.load()) {
        // Older producers can ignore optional size requests. Keep their
        // negotiated native size; the encoder can still scale that image.
        BOOST_LOG(warning) << "[pipewire] Requested size did not settle; using the compositor's negotiated size."sv;
        negotiated = true;
      }
      if (!negotiated) {
        BOOST_LOG(error) << "[pipewire] Stream format negotiation did not complete."sv;
        return -1;
      }
      // Set width and height to the values negotiated by pipewire
      if (negotiated_w > 0 && negotiated_h > 0 && (negotiated_w != width || negotiated_h != height)) {
        width = negotiated_w;
        height = negotiated_h;
        BOOST_LOG(info) << "[pipewire] Using negotiated Resolution: "sv << width << "x" << height;

        // Reset and update display parameters for negotiated resolution
        env_width = 0;
        env_height = 0;
        logical_height = 0;
        logical_width = 0;
        env_logical_height = 0;
        env_logical_width = 0;
        verify_and_update_display_parameters();
      }

      shared_state->initializing.store(false);
      return 0;
    }

    platf::capture_e snapshot(const pull_free_image_cb_t &pull_free_image_cb, std::shared_ptr<platf::img_t> &img_out, std::chrono::milliseconds timeout, bool show_cursor) {
      // FIXME: show_cursor is ignored
      auto deadline = std::chrono::steady_clock::now() + timeout;
      int retries = 0;

      while (std::chrono::steady_clock::now() < deadline) {
        if (!wait_for_frame(deadline)) {
          return platf::capture_e::timeout;
        }

        if (!pull_free_image_cb(img_out)) {
          return platf::capture_e::interrupted;
        }

        auto *img_egl = static_cast<egl::img_descriptor_t *>(img_out.get());
        img_egl->reset();
        img_egl->data = nullptr;
        img_egl->pts.reset();
        img_egl->seq.reset();
        img_egl->pw_flags.reset();
#ifdef __linux__
        auto pooled_image = img_out;
        if (pipewire.fill_img(img_out) && retained_inputs) {
          // Clients can retain different last images while repeating frames.
          // Always leave the producer a buffer for its next presentation.
          auto &image = static_cast<image_t &>(*pooled_image);
          if (!image.snapshot_device) image.snapshot_device = snapshot_device;
          if (render_node.empty()) render_node = platf::resolve_render_device();
          egl::owned_surface_t owned;
          const bool copied = image.snapshot_device->copy(image.snapshot, render_node, img_egl->sd, [&](const auto &output) {
            owned.sd = output;
            std::fill_n(owned.sd.fds, std::size(owned.sd.fds), -1);
            for (size_t i = 0; i < std::size(output.fds); ++i) {
              if (output.fds[i] >= 0 && (owned.sd.fds[i] = fcntl(output.fds[i], F_DUPFD_CLOEXEC, 0)) < 0) {
                egl::reset_surface(owned.sd);
                return false;
              }
            }
            return true;
          });
          img_out = std::move(pooled_image);  // Releases the producer buffer after the copy completed.
          if (!copied) {
            BOOST_LOG(error) << "[pipewire] Could not copy the final producer DMA-BUF for a retained frame"sv;
            return platf::capture_e::error;
          }
          img_egl->sd = owned.release();
          // The pooled snapshot is writable again as soon as its last reader returns.
          img_egl->borrowed_dmabuf = true;
        }
#else
        // The Linux PyroWave encoder retains last frames indefinitely. BSD's
        // encoders return their loans on completion and use normal backpressure.
        pipewire.fill_img(img_out);
#endif

        // A dock change or compositor downscale can renegotiate while capture
        // is running. Recreate encoder surfaces before consuming that size.
        if (!capture_format_valid() || shared_state->negotiated_width.load() != width ||
            shared_state->negotiated_height.load() != height) {
          return platf::capture_e::reinit;
        }

        // Check if we got valid data (either DMA-BUF fd or memory pointer), then filter duplicates
        if ((img_egl->sd.fds[0] >= 0 || img_egl->data != nullptr) && !is_buffer_redundant(img_egl)) {
          // Update frame metadata
          update_metadata(img_egl, retries);
          return platf::capture_e::ok;
        }

        // No valid frame yet, or it was a duplicate
        img_out.reset();
        retries++;
      }
      return platf::capture_e::timeout;
    }

    std::shared_ptr<platf::img_t> alloc_img() override {
      // Note: this img_t type is also used for memory buffers
      auto img = std::make_shared<image_t>();

      img->width = width;
      img->height = height;
      img->pixel_pitch = 4;
      img->row_pitch = img->pixel_pitch * width;
      img->sequence = 0;
      img->serial = std::numeric_limits<decltype(img->serial)>::max();
      img->data = nullptr;
      std::fill_n(img->sd.fds, 4, -1);

      return img;
    }

    virtual bool check_stream_dead(platf::capture_e &out_status) {
      return false;  // Return to default stream dead handling.
    }

    platf::capture_e capture(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb, bool *cursor) override {
      auto next_frame = std::chrono::steady_clock::now();

      if (pipewire.ensure_stream(mem_type, width, height, framerate, dmabuf_infos.data(), n_dmabuf_infos, display_is_nvidia) < 0) {
        BOOST_LOG(error) << "[pipewire] Failed to ensure pipewire stream. capture() failed with error.";
        return platf::capture_e::error;
      }
      sleep_overshoot_logger.reset();

      while (true) {
        // Check if PipeWire signaled a dead stream
        if (shared_state->stream_dead.exchange(false)) {
          // Additional custom error-handling for subclasses on stream dead event
          if (platf::capture_e status; check_stream_dead(status)) {
            return status;
          }
          // Re-init the capture if the stream is dead for any other reason
          BOOST_LOG(warning) << "[pipewire] PipeWire stream disconnected. Forcing session reset."sv;
          return platf::capture_e::reinit;
        }

        // Advance to (or catch up with) next delay interval
        auto now = std::chrono::steady_clock::now();
        while (next_frame < now) {
          next_frame += delay;
        }

        if (next_frame > now) {
          std::this_thread::sleep_until(next_frame);
          sleep_overshoot_logger.first_point(next_frame);
          sleep_overshoot_logger.second_point_now_and_log();
        }

        std::shared_ptr<platf::img_t> img_out;
        switch (const auto status = snapshot(pull_free_image_cb, img_out, 1000ms, *cursor)) {
          case platf::capture_e::reinit:
          case platf::capture_e::error:
          case platf::capture_e::interrupted:
            pipewire.frame_cv().notify_all();
            return status;
          case platf::capture_e::timeout:
            if (!pull_free_image_cb(img_out)) {
              // Detect if shutdown is pending
              BOOST_LOG(debug) << "[pipewire] PipeWire: timeout -> interrupt nudge";
              pipewire.frame_cv().notify_all();
              return platf::capture_e::interrupted;
            }
            if (!push_captured_image_cb(std::move(img_out), false)) {
              BOOST_LOG(debug) << "[pipewire] PipeWire: !push_captured_image_cb -> ok";
              return platf::capture_e::ok;
            }
            break;
          case platf::capture_e::ok:
            if (!push_captured_image_cb(std::move(img_out), true)) {
              BOOST_LOG(debug) << "[pipewire] PipeWire: !push_captured_image_cb -> ok";
              return platf::capture_e::ok;
            }
            break;
          default:
            BOOST_LOG(error) << "[pipewire] Unrecognized capture status ["sv << std::to_underlying(status) << ']';
            return status;
        }
      }

      return platf::capture_e::ok;
    }

    std::unique_ptr<platf::avcodec_encode_device_t> make_avcodec_encode_device(platf::pix_fmt_e pix_fmt) override {
#ifdef SUNSHINE_BUILD_VAAPI
      if (mem_type == platf::mem_type_e::vaapi) {
        return va::make_avcodec_encode_device(width, height, n_dmabuf_infos > 0);
      }
#endif

#ifdef SUNSHINE_BUILD_VULKAN
      if (mem_type == platf::mem_type_e::vulkan && n_dmabuf_infos > 0) {
        return vk::make_avcodec_encode_device_vram(width, height, 0, 0);
      }
#endif

#ifdef SUNSHINE_BUILD_CUDA
      if (mem_type == platf::mem_type_e::cuda) {
        if (display_is_nvidia && n_dmabuf_infos > 0) {
          // Display GPU is NVIDIA - can use DMA-BUF directly
          return cuda::make_avcodec_gl_encode_device(width, height, 0, 0);
        } else {
          // Hybrid system (Intel display + NVIDIA encode) - use memory buffer path
          // DMA-BUFs from Intel GPU cannot be imported into CUDA
          return cuda::make_avcodec_encode_device(width, height, false);
        }
      }
#endif

      return std::make_unique<platf::avcodec_encode_device_t>();
    }

    int dummy_img(platf::img_t *img) override {
      if (!img) {
        return -1;
      }

      auto &owned = static_cast<image_t &>(*img);
      owned.pixels.assign(static_cast<std::size_t>(img->height) * img->row_pitch, 0);
      img->data = owned.pixels.data();
      return 0;
    }

    bool is_hdr() override {
      int color_primaries = shared_state->color_primaries.load();
      int transfer_function = shared_state->transfer_function.load();

      if (color_primaries == SPA_VIDEO_COLOR_PRIMARIES_BT2020 && transfer_function == SPA_VIDEO_TRANSFER_SMPTE2084) {
        return true;
      }

      return false;
    }

    bool get_hdr_metadata(SS_HDR_METADATA &metadata) override {
      int color_primaries = shared_state->color_primaries.load();
      int transfer_function = shared_state->transfer_function.load();

      if (color_primaries == SPA_VIDEO_COLOR_PRIMARIES_BT2020 && transfer_function == SPA_VIDEO_TRANSFER_SMPTE2084) {
        const auto &source = platf::linux_hdr::pipewire_mastering_metadata(source_is_private_display);
        for (std::size_t primary = 0; primary < source.display_primaries.size(); ++primary) {
          metadata.displayPrimaries[primary].x = source.display_primaries[primary].x;
          metadata.displayPrimaries[primary].y = source.display_primaries[primary].y;
        }
        metadata.whitePoint.x = source.white_point.x;
        metadata.whitePoint.y = source.white_point.y;
        metadata.maxDisplayLuminance = source.max_display_luminance;
        metadata.minDisplayLuminance = source.min_display_luminance;
        metadata.maxContentLightLevel = source.max_content_light_level;
        metadata.maxFrameAverageLightLevel = source.max_frame_average_light_level;
        metadata.maxFullFrameLuminance = source.max_full_frame_luminance;

        return true;
      }

      return false;
    }

  private:
    bool is_buffer_redundant(const egl::img_descriptor_t *img) {
      // Check for corrupted frame
      if (img->pw_flags.has_value() && (img->pw_flags.value() & SPA_CHUNK_FLAG_CORRUPTED)) {
        return true;
      }

      // If PTS is identical, only drop if damage metadata confirms no change
      if (img->pts.has_value() && last_pts.has_value() && img->pts.value() == last_pts.value()) {
        return img->pw_damage.has_value() && !img->pw_damage.value();
      }

      return false;
    }

    void update_metadata(egl::img_descriptor_t *img, int retries) {
      last_seq = img->seq;
      last_pts = img->pts;
      img->sequence = ++sequence;

      if (retries > 0) {
        BOOST_LOG(debug) << "[pipewire] Processed frame after " << retries << " redundant events."sv;
      }
    }

    bool wait_for_frame(std::chrono::steady_clock::time_point deadline) {
      std::unique_lock<std::mutex> lock(pipewire.frame_mutex());

      bool success = pipewire.frame_cv().wait_until(lock, deadline, [&] {
        return pipewire.is_frame_ready() || shared_state->stream_dead.load();
      });

      if (success) {
        pipewire.set_frame_ready(false);
        return true;
      }
      return false;
    }

    static bool pw_format_supported(uint64_t fourcc, std::array<EGLint, MAX_DMABUF_FORMATS> dmabuf_formats) {
      for (const auto &drm_format : dmabuf_formats) {
        if (drm_format == fourcc) {
          return true;
        }
      }
      return false;
    }

    void query_dmabuf_formats(EGLDisplay egl_display) {
      EGLint num_dmabuf_formats = 0;
      std::array<EGLint, MAX_DMABUF_FORMATS> dmabuf_formats = {0};
      eglQueryDmaBufFormatsEXT(egl_display, MAX_DMABUF_FORMATS, dmabuf_formats.data(), &num_dmabuf_formats);

      if (num_dmabuf_formats > MAX_DMABUF_FORMATS) {
        BOOST_LOG(warning) << "[pipewire] Some DMA-BUF formats are being ignored"sv;
      }

      for (const auto &fmt : format_map) {
        if (n_dmabuf_infos >= MAX_DMABUF_FORMATS) {
          break;
        }

        if (!pw_format_supported(fmt.fourcc, dmabuf_formats)) {
          continue;
        }

        EGLint num_modifiers = 0;
        std::array<EGLuint64KHR, MAX_DMABUF_MODIFIERS> mods = {0};
        eglQueryDmaBufModifiersEXT(egl_display, fmt.fourcc, MAX_DMABUF_MODIFIERS, mods.data(), nullptr, &num_modifiers);

        if (num_modifiers > MAX_DMABUF_MODIFIERS) {
          BOOST_LOG(warning) << "[pipewire] Some DMA-BUF modifiers are being ignored"sv;
        }

        dmabuf_infos[n_dmabuf_infos].format = fmt.pw_format;
        dmabuf_infos[n_dmabuf_infos].n_modifiers = MIN(num_modifiers, MAX_DMABUF_MODIFIERS);
        dmabuf_infos[n_dmabuf_infos].modifiers =
          static_cast<uint64_t *>(g_memdup2(mods.data(), sizeof(uint64_t) * dmabuf_infos[n_dmabuf_infos].n_modifiers));
        ++n_dmabuf_infos;
      }
    }

    int get_dmabuf_modifiers() {
      if (wl_display.init(wayland_display_name()) < 0) {
        return -1;
      }

      auto egl_display = egl::make_display(wl_display.get());
      if (!egl_display) {
        return -1;
      }
#ifdef __linux__
      if (retained_inputs) {
        // Optional Khronos device queries may be absent on older EGL stacks.
        // Resolve them on the compositor's EGL display, whose DMA-BUF layouts
        // we advertise, so a copy on a hybrid host stays on its render GPU.
        using query_display_t = EGLBoolean (GLAD_API_PTR *)(EGLDisplay, EGLint, EGLAttrib *);
        using query_device_t = const char *(GLAD_API_PTR *)(EGLDeviceEXT, EGLint);
        constexpr EGLint device_attribute = 0x322c;  // EGL_DEVICE_EXT
        constexpr EGLint render_node_attribute = 0x3377;  // EGL_DRM_RENDER_NODE_FILE_EXT
        const auto query_display = reinterpret_cast<query_display_t>(eglGetProcAddress("eglQueryDisplayAttribEXT"));
        const auto query_device = reinterpret_cast<query_device_t>(eglGetProcAddress("eglQueryDeviceStringEXT"));
        EGLAttrib device = 0;
        if (query_display && query_device && query_display(egl_display.get(), device_attribute, &device) && device) {
          const auto egl_device = reinterpret_cast<EGLDeviceEXT>(device);
          const char *extensions = query_device(egl_device, EGL_EXTENSIONS);
          if (extensions && std::string_view(extensions).find("EGL_EXT_device_drm_render_node") != std::string_view::npos) {
            if (const char *node = query_device(egl_device, render_node_attribute)) render_node = node;
          }
        }
      }
#endif

      // Trust the active Wayland EGL device rather than the machine-wide GPU
      // inventory. A KWin session can run on NVIDIA while an inactive Intel GPU
      // is also present; the old inventory heuristic incorrectly forced such
      // systems through the 8-bit CUDA RAM path. The queried EGL device is also
      // the one whose importable formats/modifiers we advertise to PipeWire.
      const char *egl_vendor = eglQueryString(egl_display.get(), EGL_VENDOR);
      display_is_nvidia = platf::linux_pipewire::egl_vendor_supports_cuda_dmabuf(
        egl_vendor ? std::string_view {egl_vendor} : std::string_view {}
      );
      if (display_is_nvidia) {
        BOOST_LOG(info) << "[pipewire] NVIDIA Wayland EGL device detected - DMA-BUF will be enabled for CUDA"sv;
      } else {
        BOOST_LOG(info) << "[pipewire] Non-NVIDIA Wayland EGL device detected - CUDA will use memory buffers"sv;
      }

      if (eglQueryDmaBufFormatsEXT && eglQueryDmaBufModifiersEXT) {
        query_dmabuf_formats(egl_display.get());
      }

      return 0;
    }

    platf::mem_type_e mem_type;
    wl::display_t wl_display;
    std::array<struct dmabuf_format_info_t, MAX_DMABUF_FORMATS> dmabuf_infos;
    int n_dmabuf_infos {0};
    bool display_is_nvidia = false;  // Track if display GPU is NVIDIA
    bool source_is_private_display = false;
#ifdef __linux__
    bool retained_inputs = false;
    std::string render_node;
    std::shared_ptr<egl::snapshot_device_t> snapshot_device = std::make_shared<egl::snapshot_device_t>();
#endif
    std::chrono::nanoseconds delay;
    std::optional<std::uint64_t> last_pts {};
    std::optional<std::uint64_t> last_seq {};
    std::uint64_t sequence {};
    uint32_t framerate;

  protected:
    virtual bool capture_format_valid() {
      return true;
    }

    virtual bool negotiated_size_ready(int, int) const {
      return true;
    }

    virtual std::chrono::milliseconds negotiated_size_settle_time() const {
      return 0ms;
    }

    virtual const char *wayland_display_name() const {
      return nullptr;
    }

    // Allow subclasses to access for pipewire requirements setup and stream dead checks
    std::shared_ptr<pipewire_t> connection = std::make_shared<pipewire_t>();
    pipewire_t &pipewire = *connection;
    std::shared_ptr<shared_state_t> shared_state;
  };
}  // namespace pipewire
