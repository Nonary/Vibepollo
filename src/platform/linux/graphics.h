/**
 * @file src/platform/linux/graphics.h
 * @brief Declarations for graphics related functions.
 */
#pragma once

// standard includes
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string_view>

// lib includes
#include <glad/egl.h>
#include <glad/gl.h>

// local includes
#include "dmabuf_surface.h"
#if defined(__linux__)
  #include "gpu_snapshot.h"
#endif
#include "misc.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/utility.h"
#include "src/video_colorspace.h"

#define SUNSHINE_STRINGIFY_HELPER(x) #x
#define SUNSHINE_STRINGIFY(x) SUNSHINE_STRINGIFY_HELPER(x)
#define gl_drain_errors_helper(x) gl::drain_errors(x)
#define gl_drain_errors gl_drain_errors_helper(__FILE__ ":" SUNSHINE_STRINGIFY(__LINE__))

extern "C" int close(int __fd);

// X11 Display
extern "C" struct _XDisplay;

struct AVFrame;
void free_frame(AVFrame *frame);

using frame_t = util::safe_ptr<AVFrame, free_frame>;

namespace gl {
  extern thread_local GladGLContext ctx;

  // glEGLImageTargetTexture2DOES (GL_OES_EGL_image) is not part of desktop GL —
  // it is a GLES extension that must be loaded manually via eglGetProcAddress.
  // GLeglImageOES is typedef void* per the Khronos spec (gl.xml).
  using PFNGLEGLIMAGETARGETTEXTURE2DOESPROC = void (*)(GLenum target, void *image);
  PFNGLEGLIMAGETARGETTEXTURE2DOESPROC egl_image_target_texture_2d();

  void drain_errors(const std::string_view &prefix);

  class tex_t: public util::buffer_t<GLuint> {
    using util::buffer_t<GLuint>::buffer_t;

  public:
    tex_t(tex_t &&) = default;
    tex_t &operator=(tex_t &&) = default;

    ~tex_t();

    static tex_t make(std::size_t count);
  };

  class frame_buf_t: public util::buffer_t<GLuint> {
    using util::buffer_t<GLuint>::buffer_t;

  public:
    frame_buf_t(frame_buf_t &&) = default;
    frame_buf_t &operator=(frame_buf_t &&) = default;

    ~frame_buf_t();

    static frame_buf_t make(std::size_t count);

    inline void bind(std::nullptr_t, std::nullptr_t) {
      int x = 0;
      for (auto fb : (*this)) {
        ctx.BindFramebuffer(GL_FRAMEBUFFER, fb);
        ctx.FramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + x, 0, 0);

        ++x;
      }
      return;
    }

    template<class It>
    void bind(It it_begin, It it_end) {
      using namespace std::literals;
      if (std::distance(it_begin, it_end) > size()) {
        BOOST_LOG(warning) << "To many elements to bind"sv;
        return;
      }

      int x = 0;
      std::for_each(it_begin, it_end, [&](auto tex) {
        ctx.BindFramebuffer(GL_FRAMEBUFFER, (*this)[x]);
        ctx.BindTexture(GL_TEXTURE_2D, tex);

        ctx.FramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + x, tex, 0);

        ++x;
      });
    }

    /**
     * Copies a part of the framebuffer to texture
     */
    void copy(int id, int texture, int offset_x, int offset_y, int width, int height);
  };

  class shader_t {
    KITTY_USING_MOVE_T(shader_internal_t, GLuint, std::numeric_limits<GLuint>::max(), {
      if (el != std::numeric_limits<GLuint>::max()) {
        ctx.DeleteShader(el);
      }
    });

  public:
    std::string err_str();

    static util::Either<shader_t, std::string> compile(const std::string_view &source, GLenum type);

    GLuint handle() const;

  private:
    shader_internal_t _shader;
  };

  class buffer_t {
    KITTY_USING_MOVE_T(buffer_internal_t, GLuint, std::numeric_limits<GLuint>::max(), {
      if (el != std::numeric_limits<GLuint>::max()) {
        ctx.DeleteBuffers(1, &el);
      }
    });

  public:
    static buffer_t make(util::buffer_t<GLint> &&offsets, const char *block, const std::string_view &data);

    GLuint handle() const;

    const char *block() const;

    void update(const std::string_view &view, std::size_t offset = 0);
    void update(std::string_view *members, std::size_t count, std::size_t offset = 0);

  private:
    const char *_block;

    std::size_t _size;

    util::buffer_t<GLint> _offsets;

    buffer_internal_t _buffer;
  };

  class program_t {
    KITTY_USING_MOVE_T(program_internal_t, GLuint, std::numeric_limits<GLuint>::max(), {
      if (el != std::numeric_limits<GLuint>::max()) {
        ctx.DeleteProgram(el);
      }
    });

  public:
    std::string err_str();

    static util::Either<program_t, std::string> link(const shader_t &vert, const shader_t &frag);

    void bind(const buffer_t &buffer);

    std::optional<buffer_t> uniform(const char *block, std::pair<const char *, std::string_view> *members, std::size_t count);

    GLuint handle() const;

  private:
    program_internal_t _program;
  };
}  // namespace gl

namespace gbm {
  struct device;
  typedef void (*device_destroy_fn)(device *gbm);
  typedef device *(*create_device_fn)(int fd);

  extern device_destroy_fn device_destroy;
  extern create_device_fn create_device;

  using gbm_t = util::dyn_safe_ptr<device, &device_destroy>;

  int init();

}  // namespace gbm

namespace egl {
  using display_t = util::dyn_safe_ptr_v2<void, EGLBoolean, &eglTerminate>;

  struct rgb_img_t {
    display_t::pointer display;
    EGLImage xrgb8;

    gl::tex_t tex;
  };

  struct nv12_img_t {
    display_t::pointer display;
    EGLImage r8;
    EGLImage bg88;

    gl::tex_t tex;
    gl::frame_buf_t buf;

    // sizeof(va::DRMPRIMESurfaceDescriptor::objects) / sizeof(va::DRMPRIMESurfaceDescriptor::objects[0]);
    static constexpr std::size_t num_fds = 4;

    std::array<file_t, num_fds> fds;
  };

  KITTY_USING_MOVE_T(rgb_t, rgb_img_t, , {
    if (el.xrgb8) {
      eglDestroyImage(el.display, el.xrgb8);
    }
  });

  KITTY_USING_MOVE_T(nv12_t, nv12_img_t, , {
    if (el.r8) {
      eglDestroyImage(el.display, el.r8);
    }

    if (el.bg88) {
      eglDestroyImage(el.display, el.bg88);
    }
  });

  KITTY_USING_MOVE_T(ctx_t, (std::tuple<display_t::pointer, EGLContext>), , {
    TUPLE_2D_REF(disp, ctx, el);
    if (ctx) {
      eglMakeCurrent(disp, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
      eglDestroyContext(disp, ctx);
    }
  });

  /** Load the process-wide EGL dispatch table when platform initialization did not. */
  bool ensure_loader();

  display_t make_display(std::variant<gbm::gbm_t::pointer, wl_display *, _XDisplay *> native_display);
  std::optional<ctx_t> make_ctx(display_t::pointer display);

  std::optional<rgb_t>
    import_source(
      display_t::pointer egl_display,
      const surface_descriptor_t &xrgb
    );

  /** Upload a linear DMA-BUF through the CPU for explicitly compatible capture sources. */
  std::optional<rgb_t>
    upload_source(
      display_t::pointer egl_display,
      const surface_descriptor_t &xrgb
    );

#if defined(__linux__)
  // A Vulkan encoder opens EGL on its selected DRM node only after direct import fails.
  class snapshot_device_t {
  public:
    bool copy(gpu_snapshot_t &snapshot, const std::string &node, const surface_descriptor_t &source, const gpu_snapshot_t::import_t &import);

  private:
    std::chrono::steady_clock::time_point retry_after {};
    file_t fd;
    gbm::gbm_t gbm;
    display_t display;
  };
#endif

  // Each encoder owns its identity. Queued images and the capture producer
  // can observe its retirement without extending the encoder's lifetime.
  struct wayland_layout_consumer_t {};

  // Keep the fallback state on the encoder/capture GL owner thread.
  class rgb_import_t {
  public:
    std::optional<rgb_t> prepare(display_t::pointer display, gbm::device *device, const surface_descriptor_t &surface);
    bool can_retry_layout() const { return context_restored; }
    const auto &layout_consumer_id() const { return consumer_id; }

  private:
    bool context_restored = true;
    std::shared_ptr<wayland_layout_consumer_t> consumer_id = std::make_shared<wayland_layout_consumer_t>();
#if defined(__linux__)
    gpu_snapshot_t snapshot;
    bool snapshot_logged = false;
    bool direct_logged = false;
#endif
  };

  rgb_t create_blank(platf::img_t &img);

  std::optional<nv12_t> import_target(
    display_t::pointer egl_display,
    std::array<file_t, nv12_img_t::num_fds> &&fds,
    const surface_descriptor_t &y,
    const surface_descriptor_t &uv
  );

  /**
   * @brief Creates biplanar YUV textures to render into.
   * @param width Width of the target frame.
   * @param height Height of the target frame.
   * @param format Format of the target frame.
   * @return The new RGB texture.
   */
  std::optional<nv12_t> create_target(int width, int height, AVPixelFormat format);

  class cursor_t: public platf::img_t {
  public:
    int x;
    int y;
    int src_w;
    int src_h;

    unsigned long serial;

    std::vector<std::uint8_t> buffer;
  };

  struct wayland_layout_retry_t {
    struct failure_t {
      std::weak_ptr<wayland_layout_consumer_t> consumer;
      bool worked_for_consumer;
      bool worked_for_any;
    };
    std::atomic<std::shared_ptr<const failure_t>> failed_consumer;

    bool request(const std::shared_ptr<wayland_layout_consumer_t> &consumer, bool allowed) {
      std::lock_guard lock(mutex);
      if (failed_consumer.load()) {
        return true;
      }
      const bool proven = successful_consumers.contains(consumer);
      if (!allowed && !proven) {
        return false;
      }
      // Keep the failure visible to all queued frames even after retirement.
      failed_consumer.store(std::make_shared<failure_t>(consumer, proven, !successful_consumers.empty()));
      return true;
    }

    void mark_working(const std::shared_ptr<wayland_layout_consumer_t> &consumer) {
      std::lock_guard lock(mutex);
      if (!failed_consumer.load() && successful_consumers.insert(consumer).second) {
        std::erase_if(successful_consumers, [](const auto &id) { return id.expired(); });
      }
    }

  private:
    std::mutex mutex;
    std::set<std::weak_ptr<wayland_layout_consumer_t>, std::owner_less<>> successful_consumers;
  };

  // Allow cursor and the underlying image to be kept together
  class img_descriptor_t: public cursor_t {
  public:
    ~img_descriptor_t() {
      reset();
    }

    void reset() {
      reset_surface(sd);
      wayland_layout_retry.reset();
      wayland_recovery.reset();
      wayland_layout_retry_allowed = false;
    }

    surface_descriptor_t sd;
    std::string capture_render_device;
    // Shared by queued wlgrab frames that can request another capture layout.
    std::shared_ptr<wayland_layout_retry_t> wayland_layout_retry;
    bool wayland_layout_retry_allowed = false;
    // Shared only by frames published during the same recovery attempt.
    std::shared_ptr<std::atomic_bool> wayland_recovery;

    bool wayland_layout_retry_pending() const {
      return wayland_layout_retry && wayland_layout_retry->failed_consumer.load();
    }

    bool request_wayland_layout_retry(const std::shared_ptr<wayland_layout_consumer_t> &consumer) const {
      return wayland_layout_retry && wayland_layout_retry->request(consumer, wayland_layout_retry_allowed);
    }

    void mark_wayland_layout_working(const std::shared_ptr<wayland_layout_consumer_t> &consumer) const {
      if (wayland_layout_retry) {
        wayland_layout_retry->mark_working(consumer);
      }
      if (wayland_recovery) {
        wayland_recovery->store(true);
      }
    }

    int capture_offset_x = 0;
    int capture_offset_y = 0;

    // Increment sequence when new rgb_t needs to be created
    std::uint64_t sequence;

    using gamma_lut_t = std::vector<std::array<std::uint16_t, 3>>;
    std::shared_ptr<const gamma_lut_t> crtc_gamma_lut;
    std::uint64_t crtc_gamma_lut_serial {};

    // Frame is vertically flipped (GL convention)
    bool y_invert {false};

    // PipeWire metadata
    std::optional<uint64_t> pts;
    std::optional<uint64_t> seq;
    std::optional<bool> pw_damage;
    std::optional<uint32_t> pw_flags;
  };

  class sws_t {
  public:
    static std::optional<sws_t> make(int in_width, int in_height, int out_width, int out_height, gl::tex_t &&tex);
    static std::optional<sws_t> make(int in_width, int in_height, int out_width, int out_height, AVPixelFormat format);

    // Convert the loaded image into the first two framebuffers
    int convert(gl::frame_buf_t &fb);

    // Make an area of the image black
    int blank(gl::frame_buf_t &fb, int offsetX, int offsetY, int width, int height);

    void load_ram(platf::img_t &img);
    void load_vram(img_descriptor_t &img, int offset_x, int offset_y, int texture);

    void apply_colorspace(const video::sunshine_colorspace_t &colorspace);
    void apply_output_lut(const std::shared_ptr<const img_descriptor_t::gamma_lut_t> &lut, std::uint64_t serial);

    // The first texture is the monitor image.
    // The second texture is the cursor image
    gl::tex_t tex;
    gl::tex_t output_lut;

    // The cursor image will be blended into this framebuffer
    gl::frame_buf_t cursor_framebuffer;
    gl::frame_buf_t copy_framebuffer;

    // Y - shader, UV - shader, Cursor - shader
    gl::program_t program[3];
    gl::buffer_t color_matrix;

    int out_width;
    int out_height;
    int in_width;
    int in_height;
    int offsetX;
    int offsetY;

    // Pointer to the texture to be converted to nv12
    int loaded_texture;

    // Store latest cursor for load_vram
    std::uint64_t serial;
    std::uint64_t output_lut_serial;
  };

  bool fail();
}  // namespace egl
