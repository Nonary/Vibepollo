/**
 * @file src/platform/linux/wayland.cpp
 * @brief Definitions for Wayland capture.
 */
// standard includes
#include <algorithm>
#include <cerrno>
#include <cstdlib>

// platform includes
#include <drm_fourcc.h>
#include <fcntl.h>
#include <gbm.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-util.h>
#include <xf86drm.h>

// local includes
#include "cuda.h"
#include "graphics.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/round_robin.h"
#include "src/utility.h"
#include "wayland.h"
#include "wayland_observation.h"
#if defined(__linux__) && defined(SUNSHINE_ENABLE_PYROWAVE)
  #include "pyrowave_core.h"
#endif

extern const wl_interface wl_output_interface;

using namespace std::literals;

// Disable warning for converting incompatible functions
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wpmf-conversions"

namespace wl {

  // Helper to call C++ method from wayland C callback
  template<class T, class Method, Method m, class... Params>
  static auto classCall(void *data, Params... params) -> decltype(((*reinterpret_cast<T *>(data)).*m)(params...)) {
    return ((*reinterpret_cast<T *>(data)).*m)(params...);
  }

#define CLASS_CALL(c, m) classCall<c, decltype(&c::m), &c::m>

  // Define buffer params listener
  static const struct zwp_linux_buffer_params_v1_listener params_listener = {
    .created = dmabuf_t::buffer_params_created,
    .failed = dmabuf_t::buffer_params_failed
  };

  int display_t::init(const char *display_name) {
    if (!display_name) {
      display_name = std::getenv("WAYLAND_DISPLAY");
    }

    if (!display_name) {
      BOOST_LOG(error) << "[wayland] Environment variable WAYLAND_DISPLAY has not been defined"sv;
      return -1;
    }

    display_internal.reset(wl_display_connect(display_name));
    if (!display_internal) {
      BOOST_LOG(error) << "[wayland] Couldn't connect to Wayland display: "sv << display_name;
      return -1;
    }

    BOOST_LOG(info) << "[wayland] Found display ["sv << display_name << ']';

    return 0;
  }

  void display_t::roundtrip() {
    wl_display_roundtrip(display_internal.get());
  }

  int display_t::init_until(std::chrono::steady_clock::time_point deadline, const std::function<bool()> &allowed) {
    display_internal.reset(platf::wayland_observation::connect_until(deadline, allowed));
    return display_internal ? 0 : -1;
  }

  bool display_t::roundtrip_until(std::chrono::steady_clock::time_point deadline, const std::function<bool()> &allowed) {
    return platf::wayland_observation::roundtrip_until(display_internal.get(), deadline, allowed);
  }

  /**
   * @brief Waits up to the specified timeout to dispatch new events on the wl_display.
   * @param timeout The timeout in milliseconds.
   * @return `true` if new events were dispatched or `false` if the timeout expired.
   */
  bool display_t::dispatch(std::chrono::milliseconds timeout) {
    // Check if any events are queued already. If not, flush
    // outgoing events, and prepare to wait for readability.
    if (wl_display_prepare_read(display_internal.get()) == 0) {
      wl_display_flush(display_internal.get());

      // Wait for an event to come in
      struct pollfd pfd = {};
      pfd.fd = wl_display_get_fd(display_internal.get());
      pfd.events = POLLIN;
      if (poll(&pfd, 1, timeout.count()) == 1 && (pfd.revents & POLLIN)) {
        // Read the new event(s)
        wl_display_read_events(display_internal.get());
      } else {
        // We timed out, so unlock the queue now
        wl_display_cancel_read(display_internal.get());
        return false;
      }
    }

    // Dispatch any existing or new pending events
    wl_display_dispatch_pending(display_internal.get());
    return true;
  }

  wl_registry *display_t::registry() {
    return wl_display_get_registry(display_internal.get());
  }

  inline monitor_t::monitor_t(wl_output *output):
      output {output},
      wl_listener {
        &CLASS_CALL(monitor_t, wl_geometry),
        &CLASS_CALL(monitor_t, wl_mode),
        &CLASS_CALL(monitor_t, wl_done),
        &CLASS_CALL(monitor_t, wl_scale),
      },
      xdg_listener {
        &CLASS_CALL(monitor_t, xdg_position),
        &CLASS_CALL(monitor_t, xdg_size),
        &CLASS_CALL(monitor_t, xdg_done),
        &CLASS_CALL(monitor_t, xdg_name),
        &CLASS_CALL(monitor_t, xdg_description)
      } {
  }

  inline void monitor_t::xdg_name(zxdg_output_v1 *, const char *name) {
    this->name = name;

    BOOST_LOG(info) << "[wayland] Name: "sv << this->name;
  }

  void monitor_t::xdg_description(zxdg_output_v1 *, const char *description) {
    this->description = description;

    BOOST_LOG(info) << "[wayland] Found monitor: "sv << this->description;
  }

  void monitor_t::xdg_position(zxdg_output_v1 *, std::int32_t x, std::int32_t y) {
    viewport.offset_x = x;
    viewport.offset_y = y;

    BOOST_LOG(info) << "[wayland] Offset: "sv << x << 'x' << y;
  }

  void monitor_t::xdg_size(zxdg_output_v1 *, std::int32_t width, std::int32_t height) {
    viewport.logical_width = width;
    viewport.logical_height = height;
    BOOST_LOG(info) << "[wayland] Logical size: "sv << width << 'x' << height;
  }

  void monitor_t::wl_mode(
    wl_output *wl_output,
    std::uint32_t flags,
    std::int32_t width,
    std::int32_t height,
    std::int32_t refresh
  ) {
    viewport.width = width;
    viewport.height = height;

    BOOST_LOG(info) << "[wayland] Resolution: "sv << width << 'x' << height;
  }

  void monitor_t::listen(zxdg_output_manager_v1 *output_manager) {
    auto xdg_output = zxdg_output_manager_v1_get_xdg_output(output_manager, output);
    zxdg_output_v1_add_listener(xdg_output, &xdg_listener, this);
    wl_output_add_listener(output, &wl_listener, this);
  }

  interface_t::interface_t() noexcept
      :
      screencopy_manager {nullptr},
      dmabuf_interface {nullptr},
      output_manager {nullptr},
      listener {
        &CLASS_CALL(interface_t, add_interface),
        &CLASS_CALL(interface_t, del_interface)
      } {
  }

  void interface_t::listen(wl_registry *registry, bool prefer_linear_dmabuf) {
    this->prefer_linear_dmabuf = prefer_linear_dmabuf;
    wl_registry_add_listener(registry, &listener, this);
  }

  bool interface_t::supports_dmabuf_modifier(std::uint32_t format, std::uint64_t modifier) const {
    return std::ranges::find(dmabuf_modifiers, std::pair {format, modifier}) != dmabuf_modifiers.end();
  }

  void interface_t::add_interface(
    wl_registry *registry,
    std::uint32_t id,
    const char *interface,
    std::uint32_t version
  ) {
    BOOST_LOG(debug) << "[wayland] Available interface: "sv << interface << '(' << id << ") version "sv << version;

    if (!std::strcmp(interface, wl_output_interface.name)) {
      BOOST_LOG(info) << "[wayland] Found interface: "sv << interface << '(' << id << ") version "sv << version;
      monitors.emplace_back(
        std::make_unique<monitor_t>(
          (wl_output *) wl_registry_bind(registry, id, &wl_output_interface, 2)
        )
      );
    } else if (!std::strcmp(interface, zxdg_output_manager_v1_interface.name)) {
      BOOST_LOG(info) << "[wayland] Found interface: "sv << interface << '(' << id << ") version "sv << version;
      output_manager = (zxdg_output_manager_v1 *) wl_registry_bind(registry, id, &zxdg_output_manager_v1_interface, version);

      this->interface[XDG_OUTPUT] = true;
    } else if (!std::strcmp(interface, zwlr_screencopy_manager_v1_interface.name)) {
      BOOST_LOG(info) << "[wayland] Found interface: "sv << interface << '(' << id << ") version "sv << version;
      screencopy_manager = (zwlr_screencopy_manager_v1 *) wl_registry_bind(registry, id, &zwlr_screencopy_manager_v1_interface, version);

      this->interface[WLR_EXPORT_DMABUF] = true;
    } else if (!std::strcmp(interface, zwp_linux_dmabuf_v1_interface.name)) {
      BOOST_LOG(info) << "[wayland] Found interface: "sv << interface << '(' << id << ") version "sv << version;
      // Version 3 advertises format/modifier pairs directly. Capture creates
      // off-screen buffers and has no wl_surface to request feedback for.
      const bool listen_for_modifiers = prefer_linear_dmabuf && version >= ZWP_LINUX_DMABUF_V1_MODIFIER_SINCE_VERSION;
      const auto bind_version = listen_for_modifiers ? ZWP_LINUX_DMABUF_V1_MODIFIER_SINCE_VERSION : version;
      dmabuf_interface = (zwp_linux_dmabuf_v1 *) wl_registry_bind(registry, id, &zwp_linux_dmabuf_v1_interface, bind_version);
      if (listen_for_modifiers) {
        static const zwp_linux_dmabuf_v1_listener dmabuf_listener {
          .format = [](void *, zwp_linux_dmabuf_v1 *, std::uint32_t) {},
          .modifier = [](void *data, zwp_linux_dmabuf_v1 *, std::uint32_t format, std::uint32_t hi, std::uint32_t lo) {
            static_cast<interface_t *>(data)->dmabuf_modifiers.emplace_back(format, (std::uint64_t {hi} << 32) | lo);
          },
        };
        zwp_linux_dmabuf_v1_add_listener(dmabuf_interface, &dmabuf_listener, this);
      }

      this->interface[LINUX_DMABUF] = true;
    }
  }

  void interface_t::del_interface(wl_registry *registry, uint32_t id) {
    BOOST_LOG(info) << "[wayland] Delete: "sv << id;
  }

  // Initialize GBM
  bool dmabuf_t::init_gbm() {
    if (gbm_device) {
      return true;
    }

    render_path = platf::resolve_render_device();
    int drm_fd = open(render_path.c_str(), O_RDWR);
    if (drm_fd < 0) {
      BOOST_LOG(error) << "[wayland] Failed to open DRM render node: "sv << render_path;
      return false;
    }

    gbm_device = gbm_create_device(drm_fd);
    if (!gbm_device) {
      close(drm_fd);
      BOOST_LOG(error) << "[wayland] Failed to create GBM device"sv;
      return false;
    }

    gbm_render_fd = drm_fd;
    struct stat node {};
    if (fstat(drm_fd, &node) == 0 && S_ISCHR(node.st_mode)) {
      render_node = node.st_rdev;
    }
    return true;
  }

  void dmabuf_t::abandon_frame() {
    // Track deadlines for every retryable submission, including a plain
    // buffer kept for a snapshot when an explicit allocation didn't fit.
    if ((pending_params || current_wl_buffer) && get_next_frame()->layout_retry) {
      reject_current_modifier(true);
    }
    // A create request may already have produced a wl_buffer. Keep receiving
    // its reply on this connection so we can destroy that buffer.
    if (pending_params) {
      abandoned_params.push_back(std::exchange(pending_params, nullptr));
    }
    cancel_frame();
  }

  bool dmabuf_t::finish_params(zwp_linux_buffer_params_v1 *params) {
    const bool active = params == pending_params;
    if (active) {
      pending_params = nullptr;
    } else {
      std::erase(abandoned_params, params);
    }
    zwp_linux_buffer_params_v1_destroy(params);
    return active;
  }

  void dmabuf_t::cancel_frame() {
    // Destroy the params proxy first so queued replies cannot refer to
    // the old capture or submit a copy for its replacement.
    if (pending_params) {
      zwp_linux_buffer_params_v1_destroy(pending_params);
      pending_params = nullptr;
    }
    if (current_capture) {
      zwlr_screencopy_frame_v1_destroy(current_capture);
      current_capture = nullptr;
    }
    cleanup_gbm();
    get_next_frame()->destroy();
  }

  // Cleanup GBM
  void dmabuf_t::cleanup_gbm() {
    if (current_bo) {
      gbm_bo_destroy(current_bo);
      current_bo = nullptr;
    }

    if (current_wl_buffer) {
      wl_buffer_destroy(current_wl_buffer);
      current_wl_buffer = nullptr;
    }
  }

  dmabuf_t::dmabuf_t():
      status {READY},
      frames {},
      current_frame {&frames[0]},
      listener {
        &CLASS_CALL(dmabuf_t, buffer),
        &CLASS_CALL(dmabuf_t, flags),
        &CLASS_CALL(dmabuf_t, ready),
        &CLASS_CALL(dmabuf_t, failed),
        &CLASS_CALL(dmabuf_t, damage),
        &CLASS_CALL(dmabuf_t, linux_dmabuf),
        &CLASS_CALL(dmabuf_t, buffer_done),
      } {
  }

  // Start capture
  void dmabuf_t::listen(
    const interface_t &capture_interface,
    wl_output *output,
    bool blend_cursor
  ) {
    this->capture_interface = &capture_interface;
    // Reset state
    shm_info.supported = false;
    dmabuf_info.supported = false;

    // Create new frame
    current_capture = zwlr_screencopy_manager_v1_capture_output(
      capture_interface.screencopy_manager,
      blend_cursor ? 1 : 0,
      output
    );

    zwlr_screencopy_frame_v1_add_listener(current_capture, &listener, this);

    status = WAITING;
  }

  dmabuf_t::~dmabuf_t() {
    cancel_frame();
    for (auto *params : abandoned_params) {
      zwp_linux_buffer_params_v1_destroy(params);
    }

    for (auto &frame : frames) {
      frame.destroy();
    }

    if (gbm_device) {
      gbm_device_destroy(gbm_device);
      // GBM borrows its caller's DRM descriptor.
      close(gbm_render_fd);
    }
  }

  // Buffer format callback
  void dmabuf_t::buffer(
    zwlr_screencopy_frame_v1 *frame,
    uint32_t format,
    uint32_t width,
    uint32_t height,
    uint32_t stride
  ) {
    shm_info.supported = true;
    shm_info.format = format;
    shm_info.width = width;
    shm_info.height = height;
    shm_info.stride = stride;
  }

  // DMA-BUF format callback
  void dmabuf_t::linux_dmabuf(
    zwlr_screencopy_frame_v1 *frame,
    std::uint32_t format,
    std::uint32_t width,
    std::uint32_t height
  ) {
    dmabuf_info.supported = true;
    dmabuf_info.format = format;
    dmabuf_info.width = width;
    dmabuf_info.height = height;
  }

  // Flags callback
  void dmabuf_t::flags(zwlr_screencopy_frame_v1 *frame, std::uint32_t flags) {
    y_invert = flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT;
    BOOST_LOG(verbose) << "Frame flags: "sv << flags << (y_invert ? " (y_invert)" : "");
  }

  std::optional<bool> dmabuf_t::probed_modifier_support(std::uint64_t modifier) const {
#if defined(__linux__) && defined(SUNSHINE_ENABLE_PYROWAVE)
    if (render_node) {
      const auto &info = dmabuf_info;
      return pyrowave::linux_gpu::core_t::supports_capture_modifier(*render_node, info.format, modifier, info.width, info.height);
    }
#endif
    return std::nullopt;
  }

  std::optional<dmabuf_t::egl_modifiers_t> dmabuf_t::query_egl_modifiers() {
    auto *device = gbm_device;
#ifdef SUNSHINE_BUILD_CUDA
    file_t cuda_fd;
    std::unique_ptr<struct gbm_device, decltype(&gbm_device_destroy)> cuda_gbm {nullptr, gbm_device_destroy};
    if (egl_consumer == platf::mem_type_e::cuda) {
      // Match the render node used by the GL-to-CUDA encoder.
      if (cuda::init() || (cuda_fd = cuda::open_drm_fd_for_cuda_device(0)).el < 0) {
        return std::nullopt;
      }
      cuda_gbm.reset(gbm_create_device(cuda_fd.el));
      if (!cuda_gbm) {
        return std::nullopt;
      }
      device = cuda_gbm.get();
    }
#endif
    auto display = egl::make_display(reinterpret_cast<gbm::device *>(device));
    EGLint count = 0;
    if (!display || !eglQueryDmaBufModifiersEXT ||
        !eglQueryDmaBufModifiersEXT(display.get(), dmabuf_info.format, 0, nullptr, nullptr, &count) || count < 0) {
      return std::nullopt;
    }
    egl_modifiers_t importable;
    if (count == 0) {
      return importable;
    }
    std::vector<EGLuint64KHR> modifiers(count);
    std::vector<EGLBoolean> external_only(count);
    if (!eglQueryDmaBufModifiersEXT(display.get(), dmabuf_info.format, count, modifiers.data(), external_only.data(), &count)) {
      return std::nullopt;
    }
    for (EGLint i = 0; i < count && static_cast<std::size_t>(i) < modifiers.size(); ++i) {
      importable.emplace(modifiers[i], external_only[i] ? egl_import_e::external_only : egl_import_e::direct);
    }
    return importable;
  }

  std::optional<dmabuf_t::egl_import_e> dmabuf_t::egl_modifier_support(std::uint64_t modifier) {
    if (!egl_consumer) {
      return egl_import_e::direct;
    }
    auto [entry, inserted] = egl_modifiers.try_emplace(dmabuf_info.format);
    if (inserted) {
      entry->second = query_egl_modifiers();
    }
    if (!entry->second) {
      return std::nullopt;
    }
    const auto &modifiers = *entry->second;
    const auto it = modifiers.find(modifier);
    return it == modifiers.end() ? egl_import_e::unsupported : it->second;
  }

  bool dmabuf_t::keep_default_bo(gbm_bo *bo) {
    const auto modifier = gbm_bo_get_modifier(bo);
    return modifier != DRM_FORMAT_MOD_INVALID && gbm_bo_get_plane_count(bo) == 1 && !modifier_rejected(modifier) &&
           capture_interface->supports_dmabuf_modifier(dmabuf_info.format, modifier) &&
           probed_modifier_support(modifier).value_or(true) &&
           egl_modifier_support(modifier).value_or(egl_import_e::direct) == egl_import_e::direct;
  }

  bool dmabuf_t::modifier_rejected(std::uint64_t modifier) const {
    const auto state = modifier_states.find({dmabuf_info.format, modifier});
    if (state != modifier_states.end() && state->second == modifier_state_e::rejected) {
      return true;
    }
    const auto format = consumer_formats.find(dmabuf_info.format);
    if (format == consumer_formats.end()) {
      return false;
    }
    const auto layout = format->second.layouts.find(modifier);
    return layout != format->second.layouts.end() && layout->second.rejected;
  }

  void dmabuf_t::reject_current_modifier(bool timed_out) {
    const auto key = std::pair {dmabuf_info.format, get_next_frame()->sd.modifier};
    // Even a new layout gets one missed deadline. ready() resets the retry.
    auto [state, first_failure] = modifier_states.try_emplace(
      key, (timed_out || using_compatible_default) ? modifier_state_e::retrying : modifier_state_e::rejected
    );
    if (!first_failure) {
      // Screencopy can fail transiently. Give a previously working layout one retry.
      state->second = state->second == modifier_state_e::ready ? modifier_state_e::retrying : modifier_state_e::rejected;
    }
  }

  void dmabuf_t::consumer_format_t::update_recovery() {
    if (recovery && recovery->load()) {
      // Only consumption confirms the switch. Publishing a frame can race
      // with the next allocation while the replacement is still queued.
      recovery.reset();
      retry_allocation = false;
      if (capacity == capacity_e::draining) {
        capacity = capacity_e::prefer_explicit;
      }
    }

    bool has_rejection = false;
    for (auto &[modifier, layout] : layouts) {
      const auto failure = layout.signal->failed_consumer.load();
      if (!failure) {
        continue;
      }

      // A deliberate drain retires every encoder. Keep exclusions through
      // that switch, otherwise reconsider a departed encoder's layout now.
      if (failure->consumer.expired() && capacity != capacity_e::draining) {
        layout = {};
        continue;
      }
      if (layout.rejected) {
        has_rejection = true;
        continue;
      }

      if (modifier != DRM_FORMAT_MOD_INVALID && failure->worked_for_consumer) {
        // Only the failing encoder's own success earns a fresh attempt. Queued
        // frames retain the failed signal even if we select this modifier again.
        layout = {};
      } else {
        layout.rejected = true;
        has_rejection = true;
        // A peer's successful use of the default justifies one allocation
        // retry, but cannot rearm the failing encoder's import retry.
        retry_allocation = layout.had_fallback || (layout.retained_default && failure->worked_for_any);
      }

      // Only a rejection starts recovery. A new failure during recovery still
      // supersedes acknowledgements from previously queued frames.
      if (layout.rejected || recovery) {
        recovery = std::make_shared<std::atomic_bool>(false);
      }
    }
    if (!has_rejection) {
      recovery.reset();
      retry_allocation = false;
    }
  }

  // DMA-BUF creation helper
  void dmabuf_t::create_and_copy_dmabuf() {
    if (!init_gbm()) {
      BOOST_LOG(error) << "Failed to initialize GBM"sv;
      cancel_frame();
      status = REINIT;
      return;
    }

    auto allocate_default = [&] {
      current_bo = gbm_bo_create(gbm_device, dmabuf_info.width, dmabuf_info.height, dmabuf_info.format, GBM_BO_USE_RENDERING);
      // The screencopy request below exports only plane zero. Check both
      // the initial allocation and any fallback reacquired after a retry.
      if (current_bo && capture_interface->negotiates_dmabuf_modifiers() && gbm_bo_get_plane_count(current_bo) != 1) {
        cleanup_gbm();
      }
      return current_bo ? gbm_bo_get_fd(current_bo) : -1;
    };
    int fd = allocate_default();
    constexpr std::uint64_t linear = DRM_FORMAT_MOD_LINEAR;
    auto &format = consumer_formats[dmabuf_info.format];
    format.update_recovery();
    const auto advertised = capture_interface->advertised_dmabuf_modifiers();
    const bool linear_allowed = capture_interface->supports_dmabuf_modifier(dmabuf_info.format, linear) && !modifier_rejected(linear);
    const bool has_default = fd >= 0;
    const auto default_modifier = has_default ? gbm_bo_get_modifier(current_bo) : DRM_FORMAT_MOD_INVALID;
    bool retry_without_default = false;
    using_compatible_default = has_default && !advertised.empty() && keep_default_bo(current_bo);
    auto candidate_import = [&](std::uint64_t modifier) {
      if (modifier_rejected(modifier) || !probed_modifier_support(modifier).value_or(false)) {
        return egl_import_e::unsupported;
      }
      return egl_modifier_support(modifier).value_or(egl_import_e::unsupported);
    };
    bool using_explicit_bo = using_compatible_default;
    if (!advertised.empty() && !using_explicit_bo) {
      auto release_default = [&] {
        if (fd >= 0) {
          close(std::exchange(fd, -1));
        }
        cleanup_gbm();
        retry_without_default = false;
      };
      auto try_modifier = [&](std::uint64_t modifier) {
        if (fd >= 0 && default_modifier == modifier && gbm_bo_get_plane_count(current_bo) == 1) {
          return true;
        }
        // A rejected or unexportable default must not occupy the last slot.
        // During recovery give the remaining layouts the slot before falling
        // back to an implicit buffer for a final GPU snapshot.
        if (current_bo && (fd < 0 || modifier_rejected(default_modifier) ||
                           format.capacity == consumer_format_t::capacity_e::prefer_explicit ||
                           (format.recovery && default_modifier == DRM_FORMAT_MOD_INVALID))) {
          release_default();
        }
        auto allocate = [&] {
          errno = 0;
          return gbm_bo_create_with_modifiers2(gbm_device, dmabuf_info.width, dmabuf_info.height, dmabuf_info.format, &modifier, 1, GBM_BO_USE_RENDERING);
        };
        std::unique_ptr<gbm_bo, decltype(&gbm_bo_destroy)> candidate {allocate(), gbm_bo_destroy};
        if (!candidate && current_bo) {
          if (errno == ENOMEM && default_modifier == DRM_FORMAT_MOD_INVALID) {
            release_default();
            candidate.reset(allocate());
          } else if (errno == ENOMEM || errno == 0) {
            // Preserve the default's snapshot route. If capture or import
            // fails, retry without holding another plain allocation.
            retry_without_default = true;
          }
        }
        if (!candidate || gbm_bo_get_modifier(candidate.get()) != modifier || gbm_bo_get_plane_count(candidate.get()) != 1) {
          return false;
        }
        const int candidate_fd = gbm_bo_get_fd(candidate.get());
        if (candidate_fd < 0) {
          return false;
        }
        release_default();
        current_bo = candidate.release();
        fd = candidate_fd;
        return true;
      };

      auto try_tiled = [&](egl_import_e import) {
        for (const auto &[format, modifier] : advertised) {
          if (format == dmabuf_info.format && modifier != linear && modifier != DRM_FORMAT_MOD_INVALID &&
              candidate_import(modifier) == import && try_modifier(modifier)) {
            return true;
          }
        }
        return false;
      };

      const bool try_linear_first = linear_allowed && candidate_import(linear) == egl_import_e::direct;
      using_explicit_bo = (try_linear_first && try_modifier(linear)) || try_tiled(egl_import_e::direct);

      // Preserve the linear upload fallback when no known direct layout works.
      if (!using_explicit_bo && linear_allowed && !try_linear_first) {
        using_explicit_bo = try_modifier(linear);
      }
      if (!using_explicit_bo && egl_consumer) {
        // The GPU snapshot can sample GL_TEXTURE_EXTERNAL_OES after a 2D import fails.
        using_explicit_bo = try_tiled(egl_import_e::external_only);
      }
      if (has_default && !current_bo) {
        // All explicit candidates failed after we freed the plain buffer.
        fd = allocate_default();
      }
    }
    if (fd < 0) {
      cancel_frame();
      // Preserve exclusions across one miss while switching to a previously
      // exportable fallback. Reinitialization would forget the rejection.
      format.update_recovery();
      if (format.recovery && std::exchange(format.retry_allocation, false)) {
        status = RETRY;
        return;
      }
      // A failed snapshot can leave the old export pinned in both the
      // image pool and the encoder. Drain those owners once per FourCC.
      if (format.recovery && format.capacity == consumer_format_t::capacity_e::normal &&
          std::ranges::any_of(format.layouts, [](const auto &entry) {
            return entry.second.rejected && entry.second.capacity_fallback;
          })) {
        format.capacity = consumer_format_t::capacity_e::draining;
        status = DRAIN;
        return;
      }
      BOOST_LOG(error) << "Failed to allocate or export GBM buffer"sv;
      status = format.recovery ? ERROR : REINIT;
      return;
    }

    const auto stride = gbm_bo_get_stride(current_bo);
    const auto modifier = gbm_bo_get_modifier(current_bo);
    const auto offset = gbm_bo_get_plane_count(current_bo) == 1 ? gbm_bo_get_offset(current_bo, 0) : 0;

    // Store in surface descriptor for later use
    auto next_frame = get_next_frame();
    next_frame->sd.fds[0] = fd;
    next_frame->sd.pitches[0] = stride;
    next_frame->sd.offsets[0] = offset;
    next_frame->sd.modifier = modifier;
    next_frame->layout_retry.reset();
    next_frame->layout_retry_allowed = false;
    if (using_explicit_bo) {
      auto &layout = format.layouts[modifier];
      if (has_default && default_modifier == modifier) {
        layout.retained_default = true;
      } else if (has_default && !modifier_rejected(default_modifier)) {
        layout.had_fallback = true;
      }
      next_frame->layout_retry = layout.signal;
      next_frame->layout_retry_allowed = has_default || (linear_allowed && modifier != linear) ||
        std::ranges::any_of(advertised, [&](const auto &entry) {
          return entry.first == dmabuf_info.format && entry.second != modifier &&
                 entry.second != DRM_FORMAT_MOD_INVALID && candidate_import(entry.second) != egl_import_e::unsupported;
        });
    } else if ((retry_without_default || format.layouts.contains(modifier)) && !modifier_rejected(modifier)) {
      // Queued plain buffers must see an earlier failed snapshot even if
      // only the first frame was eligible to retry without the default.
      auto &layout = format.layouts[modifier];
      layout.capacity_fallback |= retry_without_default;
      next_frame->layout_retry = layout.signal;
      next_frame->layout_retry_allowed = retry_without_default;
    }

    // Create linux-dmabuf buffer
    pending_params = zwp_linux_dmabuf_v1_create_params(capture_interface->dmabuf_interface);
    zwp_linux_buffer_params_v1_add(pending_params, fd, 0, offset, stride, modifier >> 32, modifier & 0xffffffff);
    zwp_linux_buffer_params_v1_add_listener(pending_params, &params_listener, this);
    zwp_linux_buffer_params_v1_create(pending_params, dmabuf_info.width, dmabuf_info.height, dmabuf_info.format, 0);
  }

  // Buffer done callback - time to create buffer
  void dmabuf_t::buffer_done(zwlr_screencopy_frame_v1 *frame) {
    auto next_frame = get_next_frame();

    // Prefer DMA-BUF if supported
    if (dmabuf_info.supported && capture_interface->dmabuf_interface) {
      // Store format info first
      next_frame->sd.fourcc = dmabuf_info.format;
      next_frame->sd.width = dmabuf_info.width;
      next_frame->sd.height = dmabuf_info.height;

      // Create and start copy
      create_and_copy_dmabuf();
    } else if (shm_info.supported) {
      // SHM fallback would go here
      BOOST_LOG(warning) << "[wayland] SHM capture not implemented"sv;
      cancel_frame();
      status = REINIT;
    } else {
      BOOST_LOG(error) << "[wayland] No supported buffer types"sv;
      cancel_frame();
      status = REINIT;
    }
  }

  // Buffer params created callback
  void dmabuf_t::buffer_params_created(
    void *data,
    struct zwp_linux_buffer_params_v1 *params,
    struct wl_buffer *buffer
  ) {
    auto self = static_cast<dmabuf_t *>(data);
    if (!self->finish_params(params)) {
      wl_buffer_destroy(buffer);
      return;
    }
    self->current_wl_buffer = buffer;
    zwlr_screencopy_frame_v1_copy(self->current_capture, buffer);
  }

  // Buffer params failed callback
  void dmabuf_t::buffer_params_failed(
    void *data,
    struct zwp_linux_buffer_params_v1 *params
  ) {
    auto self = static_cast<dmabuf_t *>(data);
    if (!self->finish_params(params)) {
      return;
    }
    if (self->get_next_frame()->layout_retry) {
      self->reject_current_modifier();
      self->cleanup_gbm();
      self->get_next_frame()->destroy();
      // The frame has not received a copy request yet and can still be used.
      self->create_and_copy_dmabuf();
      return;
    }

    BOOST_LOG(error) << "[wayland] Failed to create buffer from params"sv;
    self->cancel_frame();
    self->status = REINIT;
  }

  // Ready callback
  void dmabuf_t::ready(
    zwlr_screencopy_frame_v1 *frame,
    std::uint32_t tv_sec_hi,
    std::uint32_t tv_sec_lo,
    std::uint32_t tv_nsec
  ) {
    // Frame is ready for use, GBM buffer now contains screen content
    current_frame->destroy();
    current_frame = get_next_frame();
    // Imports can fail while the compositor is copying this frame. Include
    // every replacement published since the failure, even a plain GBM buffer.
    auto &format = consumer_formats.at(dmabuf_info.format);
    format.update_recovery();
    current_frame->recovery = format.recovery;
    if (current_frame->layout_retry) {
      modifier_states.insert_or_assign({current_frame->sd.fourcc, current_frame->sd.modifier}, modifier_state_e::ready);
    }

    std::uint64_t sec = (std::uint64_t(tv_sec_hi) << 32) | tv_sec_lo;
    auto ready_ts = std::chrono::seconds(sec) + std::chrono::nanoseconds(tv_nsec);
    current_frame->frame_timestamp = std::chrono::steady_clock::time_point {
      std::chrono::duration_cast<std::chrono::steady_clock::duration>(ready_ts)
    };

    // Keep the GBM buffer alive but destroy the Wayland objects
    if (current_wl_buffer) {
      wl_buffer_destroy(current_wl_buffer);
      current_wl_buffer = nullptr;
    }

    cleanup_gbm();

    zwlr_screencopy_frame_v1_destroy(current_capture);
    current_capture = nullptr;
    status = READY;
  }

  // Failed callback
  void dmabuf_t::failed(zwlr_screencopy_frame_v1 *frame) {
    const bool retry = current_wl_buffer && get_next_frame()->layout_retry;
    if (retry) {
      reject_current_modifier();
    }
    cancel_frame();

    if (retry) {
      // A copy request can only be issued once per screencopy frame.
      status = RETRY;
      return;
    }

    BOOST_LOG(error) << "[wayland] Frame capture failed"sv;
    status = REINIT;
  }

  // Only called if using zwlr_screencopy_frame_v1_copy_with_damage()
  void dmabuf_t::damage(
    zwlr_screencopy_frame_v1 *frame,
    std::uint32_t x,
    std::uint32_t y,
    std::uint32_t width,
    std::uint32_t height
  ) {};

  void frame_t::destroy() {
    layout_retry.reset();
    recovery.reset();
    for (auto x = 0; x < 4; ++x) {
      if (sd.fds[x] >= 0) {
        close(sd.fds[x]);

        sd.fds[x] = -1;
      }
    }
  }

  frame_t::frame_t() {
    // File descriptors aren't open
    std::fill_n(sd.fds, 4, -1);
  };

  std::vector<std::unique_ptr<monitor_t>> monitors(const char *display_name) {
    display_t display;

    if (display.init(display_name)) {
      return {};
    }

    interface_t interface;
    interface.listen(display.registry());

    display.roundtrip();

    if (!interface[interface_t::XDG_OUTPUT]) {
      BOOST_LOG(error) << "[wayland] Missing Wayland wire XDG_OUTPUT"sv;
      return {};
    }

    for (auto &monitor : interface.monitors) {
      monitor->listen(interface.output_manager);
    }

    display.roundtrip();

    return std::move(interface.monitors);
  }

  static bool validate() {
    display_t display;

    return display.init() == 0;
  }

  int init() {
    static bool validated = validate();

    return !validated;
  }

}  // namespace wl

#pragma GCC diagnostic pop
