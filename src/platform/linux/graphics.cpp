/**
 * @file src/platform/linux/graphics.cpp
 * @brief Definitions for graphics related functions.
 */
// standard includes
#include <atomic>
#include <fcntl.h>
#include <limits>
#include <mutex>

// local includes
#include "graphics.h"
#include "dmabuf_egl.h"
#include "src/file_handler.h"
#include "src/logging.h"
#include "src/video.h"
#if !defined(__FreeBSD__)
  #include "scoped_capability.h"
#endif

// platform includes
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>

extern "C" {
#include <libavutil/pixdesc.h>
}

// I want to have as little build dependencies as possible
// There aren't that many DRM_FORMAT I need to use, so define them here
//
// They aren't likely to change any time soon.
#define fourcc_code(a, b, c, d) ((std::uint32_t) (a) | ((std::uint32_t) (b) << 8) | ((std::uint32_t) (c) << 16) | ((std::uint32_t) (d) << 24))
#define fourcc_mod_code(vendor, val) ((((uint64_t) vendor) << 56) | ((val) & 0x00ffffffffffffffULL))
#define DRM_FORMAT_MOD_INVALID fourcc_mod_code(0, ((1ULL << 56) - 1))
#define DRM_FORMAT_ARGB8888 fourcc_code('A', 'R', '2', '4')
#define DRM_FORMAT_XRGB8888 fourcc_code('X', 'R', '2', '4')
#define DRM_FORMAT_ABGR8888 fourcc_code('A', 'B', '2', '4')
#define DRM_FORMAT_XBGR8888 fourcc_code('X', 'B', '2', '4')
#define DRM_FORMAT_RGBA8888 fourcc_code('R', 'A', '2', '4')
#define DRM_FORMAT_BGRA8888 fourcc_code('B', 'A', '2', '4')
#define DRM_FORMAT_ARGB2101010 fourcc_code('A', 'R', '3', '0')
#define DRM_FORMAT_XRGB2101010 fourcc_code('X', 'R', '3', '0')
#define DRM_FORMAT_ABGR2101010 fourcc_code('A', 'B', '3', '0')
#define DRM_FORMAT_XBGR2101010 fourcc_code('X', 'B', '3', '0')

#if !defined(SUNSHINE_SHADERS_DIR)  // for testing this needs to be defined in cmake as we don't do an install
  #define SUNSHINE_SHADERS_DIR SUNSHINE_ASSETS_DIR "/shaders/opengl"
#endif

using namespace std::literals;

namespace gl {
  namespace {
    std::mutex context_seed_mutex;
    GladGLContext context_seed {};
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC egl_image_target_texture_2d_seed = nullptr;

    GladGLContext initial_context_dispatch() {
      std::lock_guard lock {context_seed_mutex};
      return context_seed;
    }

    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC initial_egl_image_target_texture_2d() {
      std::lock_guard lock {context_seed_mutex};
      return egl_image_target_texture_2d_seed;
    }
  }  // namespace

  // OpenGL dispatch is context/vendor-specific. Each owner thread loads its own
  // table instead of rewriting pointers underneath active encoder threads. The
  // seed leaves legacy cross-thread cleanup with callable dispatch stubs even
  // though GL objects are still expected to be destroyed by their owner.
  thread_local GladGLContext ctx = initial_context_dispatch();

  static thread_local PFNGLEGLIMAGETARGETTEXTURE2DOESPROC egl_image_target_texture_2d_fn = initial_egl_image_target_texture_2d();

  bool load_context_dispatch() {
    GladGLContext loaded_context {};
    if (!gladLoadGLContext(&loaded_context, eglGetProcAddress)) {
      return false;
    }

    auto loaded_egl_image_target =
      (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC) (GLADapiproc) eglGetProcAddress("glEGLImageTargetTexture2DOES");
    ctx = loaded_context;
    egl_image_target_texture_2d_fn = loaded_egl_image_target;

    std::lock_guard lock {context_seed_mutex};
    context_seed = loaded_context;
    egl_image_target_texture_2d_seed = loaded_egl_image_target;
    return true;
  }

  PFNGLEGLIMAGETARGETTEXTURE2DOESPROC egl_image_target_texture_2d() {
    return egl_image_target_texture_2d_fn;
  }

  void drain_errors(const std::string_view &prefix) {
    GLenum err;
    while ((err = ctx.GetError()) != GL_NO_ERROR) {
      BOOST_LOG(error) << "GL: "sv << prefix << ": ["sv << util::hex(err).to_string_view() << ']';
    }
  }

  tex_t::~tex_t() {
    if (size() != 0) {
      ctx.DeleteTextures(size(), begin());
    }
  }

  tex_t tex_t::make(std::size_t count) {
    tex_t textures {count};

    ctx.GenTextures(textures.size(), textures.begin());

    float color[] = {0.0f, 0.0f, 0.0f, 1.0f};

    for (auto tex : textures) {
      gl::ctx.BindTexture(GL_TEXTURE_2D, tex);
      gl::ctx.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);  // x
      gl::ctx.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);  // y
      gl::ctx.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      gl::ctx.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      gl::ctx.TexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, color);
    }

    return textures;
  }

  frame_buf_t::~frame_buf_t() {
    if (begin()) {
      ctx.DeleteFramebuffers(size(), begin());
    }
  }

  frame_buf_t frame_buf_t::make(std::size_t count) {
    frame_buf_t frame_buf {count};

    ctx.GenFramebuffers(frame_buf.size(), frame_buf.begin());

    return frame_buf;
  }

  void frame_buf_t::copy(int id, int texture, int offset_x, int offset_y, int width, int height) {
    gl::ctx.BindFramebuffer(GL_FRAMEBUFFER, (*this)[id]);
    gl::ctx.ReadBuffer(GL_COLOR_ATTACHMENT0 + id);
    gl::ctx.BindTexture(GL_TEXTURE_2D, texture);
    gl::ctx.CopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, offset_x, offset_y, width, height);
  }

  std::string shader_t::err_str() {
    GLint length = 0;
    ctx.GetShaderiv(handle(), GL_INFO_LOG_LENGTH, &length);

    if (length <= 0) {
      return {};
    }

    std::string string;
    string.resize(static_cast<std::size_t>(length));

    GLsizei written = 0;
    ctx.GetShaderInfoLog(handle(), length, &written, string.data());

    string.resize(static_cast<std::size_t>(std::max<GLsizei>(written, 0)));

    return string;
  }

  util::Either<shader_t, std::string> shader_t::compile(const std::string_view &source, GLenum type) {
    shader_t shader;

    auto data = source.data();
    GLint length = source.length();

    shader._shader.el = ctx.CreateShader(type);
    ctx.ShaderSource(shader.handle(), 1, &data, &length);
    ctx.CompileShader(shader.handle());

    int status = 0;
    ctx.GetShaderiv(shader.handle(), GL_COMPILE_STATUS, &status);

    if (!status) {
      return shader.err_str();
    }

    return shader;
  }

  GLuint shader_t::handle() const {
    return _shader.el;
  }

  buffer_t buffer_t::make(util::buffer_t<GLint> &&offsets, const char *block, const std::string_view &data) {
    buffer_t buffer;
    buffer._block = block;
    buffer._size = data.size();
    buffer._offsets = std::move(offsets);

    ctx.GenBuffers(1, &buffer._buffer.el);
    ctx.BindBuffer(GL_UNIFORM_BUFFER, buffer.handle());
    ctx.BufferData(GL_UNIFORM_BUFFER, data.size(), (const std::uint8_t *) data.data(), GL_DYNAMIC_DRAW);

    return buffer;
  }

  GLuint buffer_t::handle() const {
    return _buffer.el;
  }

  const char *buffer_t::block() const {
    return _block;
  }

  void buffer_t::update(const std::string_view &view, std::size_t offset) {
    ctx.BindBuffer(GL_UNIFORM_BUFFER, handle());
    ctx.BufferSubData(GL_UNIFORM_BUFFER, offset, view.size(), (const void *) view.data());
  }

  void buffer_t::update(std::string_view *members, std::size_t count, std::size_t offset) {
    util::buffer_t<std::uint8_t> buffer {_size};

    for (int x = 0; x < count; ++x) {
      auto val = members[x];

      std::copy_n((const std::uint8_t *) val.data(), val.size(), &buffer[_offsets[x]]);
    }

    update(util::view(buffer.begin(), buffer.end()), offset);
  }

  std::string program_t::err_str() {
    GLint length = 0;
    ctx.GetProgramiv(handle(), GL_INFO_LOG_LENGTH, &length);

    if (length <= 0) {
      return {};
    }

    std::string string;
    string.resize(static_cast<std::size_t>(length));

    GLsizei written = 0;
    ctx.GetProgramInfoLog(handle(), length, &written, string.data());

    string.resize(static_cast<std::size_t>(std::max<GLsizei>(written, 0)));

    return string;
  }

  util::Either<program_t, std::string> program_t::link(const shader_t &vert, const shader_t &frag) {
    program_t program;

    program._program.el = ctx.CreateProgram();

    ctx.AttachShader(program.handle(), vert.handle());
    ctx.AttachShader(program.handle(), frag.handle());

    // p_handle stores a copy of the program handle, since program will be moved before
    // the fail guard function is called.
    auto fg = util::fail_guard([p_handle = program.handle(), &vert, &frag]() {
      ctx.DetachShader(p_handle, vert.handle());
      ctx.DetachShader(p_handle, frag.handle());
    });

    ctx.LinkProgram(program.handle());

    int status = 0;
    ctx.GetProgramiv(program.handle(), GL_LINK_STATUS, &status);

    if (!status) {
      return program.err_str();
    }

    return program;
  }

  void program_t::bind(const buffer_t &buffer) {
    ctx.UseProgram(handle());
    auto i = ctx.GetUniformBlockIndex(handle(), buffer.block());

    ctx.BindBufferBase(GL_UNIFORM_BUFFER, i, buffer.handle());
  }

  std::optional<buffer_t> program_t::uniform(const char *block, std::pair<const char *, std::string_view> *members, std::size_t count) {
    auto i = ctx.GetUniformBlockIndex(handle(), block);
    if (i == GL_INVALID_INDEX) {
      BOOST_LOG(error) << "Couldn't find index of ["sv << block << ']';
      return std::nullopt;
    }

    int size;
    ctx.GetActiveUniformBlockiv(handle(), i, GL_UNIFORM_BLOCK_DATA_SIZE, &size);

    bool error_flag = false;

    util::buffer_t<GLint> offsets {count};
    auto indices = (std::uint32_t *) alloca(count * sizeof(std::uint32_t));
    auto names = (const char **) alloca(count * sizeof(const char *));
    auto names_p = names;

    std::for_each_n(members, count, [names_p](auto &member) mutable {
      *names_p++ = std::get<0>(member);
    });

    std::fill_n(indices, count, GL_INVALID_INDEX);
    ctx.GetUniformIndices(handle(), count, names, indices);

    for (int x = 0; x < count; ++x) {
      if (indices[x] == GL_INVALID_INDEX) {
        error_flag = true;

        BOOST_LOG(error) << "Couldn't find ["sv << block << '.' << members[x].first << ']';
      }
    }

    if (error_flag) {
      return std::nullopt;
    }

    ctx.GetActiveUniformsiv(handle(), count, indices, GL_UNIFORM_OFFSET, offsets.begin());
    util::buffer_t<std::uint8_t> buffer {(std::size_t) size};

    for (int x = 0; x < count; ++x) {
      auto val = std::get<1>(members[x]);

      std::copy_n((const std::uint8_t *) val.data(), val.size(), &buffer[offsets[x]]);
    }

    return buffer_t::make(std::move(offsets), block, std::string_view {(char *) buffer.begin(), buffer.size()});
  }

  GLuint program_t::handle() const {
    return _program.el;
  }

}  // namespace gl

namespace gbm {
  device_destroy_fn device_destroy;
  create_device_fn create_device;

  int init() {
    static void *handle {nullptr};
    static bool funcs_loaded = false;

    if (funcs_loaded) {
      return 0;
    }

    if (!handle) {
      handle = dyn::handle({"libgbm.so.1", "libgbm.so"});
      if (!handle) {
        return -1;
      }
    }

    std::vector<std::tuple<GLADapiproc *, const char *>> funcs {
      {(GLADapiproc *) &device_destroy, "gbm_device_destroy"},
      {(GLADapiproc *) &create_device, "gbm_create_device"},
    };

    if (dyn::load(handle, funcs)) {
      return -1;
    }

    funcs_loaded = true;
    return 0;
  }
}  // namespace gbm

namespace egl {

  namespace {
    // GLAD's EGL and GL dispatch tables are process-global. Load each table
    // exactly once after a real display/context is available so a second
    // encoder session cannot rewrite function pointers while another session
    // is using them. Failed first attempts remain retryable.
    std::mutex egl_dispatch_mutex;
    bool egl_client_dispatch_loaded = false;
    bool egl_display_dispatch_loaded = false;

    bool ensure_loader_locked() {
      if (egl_client_dispatch_loaded) {
        return true;
      }
      if (!gladLoaderLoadEGL(EGL_NO_DISPLAY)) {
        BOOST_LOG(error) << "Failed to load EGL library symbols"sv;
        return false;
      }
      egl_client_dispatch_loaded = true;
      return true;
    }
  }  // namespace

  bool ensure_loader() {
    std::lock_guard lock {egl_dispatch_mutex};
    return ensure_loader_locked();
  }

  bool fail() {
    return eglGetError() != EGL_SUCCESS;
  }

  /**
   * @memberof egl::display_t
   */
  display_t make_display(std::variant<gbm::gbm_t::pointer, wl_display *, _XDisplay *> native_display) {
    // Keep initial display creation behind the same lock as the one process-wide
    // initialized-display reload. Once it succeeds, later calls skip the GLAD
    // write and the short initialization-only critical section is harmless.
    std::lock_guard dispatch_lock {egl_dispatch_mutex};
    if (!ensure_loader_locked()) {
      return nullptr;
    }

    int egl_platform;
    void *native_display_p;

    switch (native_display.index()) {
      case 0:
        egl_platform = EGL_PLATFORM_GBM_MESA;
        native_display_p = std::get<0>(native_display);
        break;
      case 1:
        egl_platform = EGL_PLATFORM_WAYLAND_KHR;
        native_display_p = std::get<1>(native_display);
        break;
      case 2:
        egl_platform = EGL_PLATFORM_X11_KHR;
        native_display_p = std::get<2>(native_display);
        break;
      default:
        BOOST_LOG(error) << "egl::make_display(): Index ["sv << native_display.index() << "] not implemented"sv;
        return nullptr;
    }

    // native_display.left() equals native_display.right()
    EGLDisplay raw_display = EGL_NO_DISPLAY;

    if (eglGetPlatformDisplayEXT) {
      raw_display = eglGetPlatformDisplayEXT(egl_platform, native_display_p, nullptr);
    } else if (eglGetPlatformDisplay) {
      raw_display = eglGetPlatformDisplay(egl_platform, native_display_p, nullptr);
    }

    if (raw_display == EGL_NO_DISPLAY) {
      BOOST_LOG(error) << "Couldn't open EGL display: ["sv
                       << util::hex(eglGetError()).to_string_view() << ']';
      return nullptr;
    }
    display_t display {raw_display};

    int major;
    int minor;
    if (!eglInitialize(display.get(), &major, &minor)) {
      BOOST_LOG(error) << "Couldn't initialize EGL display: ["sv << util::hex(eglGetError()).to_string_view() << ']';
      return nullptr;
    }

    if (!egl_display_dispatch_loaded) {
      if (!gladLoaderLoadEGL(display.get())) {
        BOOST_LOG(error) << "Failed to reload EGL for initialized display"sv;
        return nullptr;
      }
    }

    const char *extension_st = eglQueryString(display.get(), EGL_EXTENSIONS);
    const char *version = eglQueryString(display.get(), EGL_VERSION);
    const char *vendor = eglQueryString(display.get(), EGL_VENDOR);
    const char *apis = eglQueryString(display.get(), EGL_CLIENT_APIS);

    if (!extension_st) {
      BOOST_LOG(error) << "Couldn't query EGL display extensions"sv;
      return nullptr;
    }

    BOOST_LOG(debug) << "EGL: ["sv << vendor << "]: version ["sv << version << ']';
    BOOST_LOG(debug) << "API's supported: ["sv << apis << ']';

    const char *extensions[] {
      "EGL_KHR_create_context",
      "EGL_KHR_surfaceless_context",
      "EGL_EXT_image_dma_buf_import",
      "EGL_EXT_image_dma_buf_import_modifiers",
    };

    for (auto ext : extensions) {
      if (!std::strstr(extension_st, ext)) {
        BOOST_LOG(error) << "Missing extension: ["sv << ext << ']';
        return nullptr;
      }
    }
    egl_display_dispatch_loaded = true;

    return display;
  }

  std::optional<ctx_t> make_ctx(display_t::pointer display) {
    bool nice_warning = false;

    constexpr int conf_attr[] {
      EGL_RENDERABLE_TYPE,
      EGL_OPENGL_BIT,
      EGL_NONE
    };

    int count = 0;
    EGLConfig conf = nullptr;
    if (!eglChooseConfig(display, conf_attr, &conf, 1, &count)) {
      BOOST_LOG(error) << "Couldn't set config attributes: ["sv << util::hex(eglGetError()).to_string_view() << ']';
      return std::nullopt;
    }

    if (count == 0 || conf == nullptr) {
      BOOST_LOG(error) << "No EGL configuration supports OpenGL on the selected display"sv;
      return std::nullopt;
    }

    if (!eglBindAPI(EGL_OPENGL_API)) {
      BOOST_LOG(error) << "Couldn't bind API: ["sv << util::hex(eglGetError()).to_string_view() << ']';
      return std::nullopt;
    }

    const char *extension_st = eglQueryString(display, EGL_EXTENSIONS);

    std::vector<EGLint> attr;
    attr.push_back(EGL_CONTEXT_CLIENT_VERSION);
    attr.push_back(3);

    // Only add the high priority attribute if the driver explicitly supports it
    const bool high_priority_supported =
      extension_st && std::string_view(extension_st).contains("EGL_IMG_context_priority"sv);
    if (high_priority_supported) {
      BOOST_LOG(debug) << "EGL: High priority context supported"sv;
    }

    EGLContext raw_ctx = EGL_NO_CONTEXT;
#if !defined(__FreeBSD__)
    if (high_priority_supported) {
      platf::linux_security::scoped_effective_capability nice {CAP_SYS_NICE};
      if (nice.state() == platf::linux_security::scoped_effective_capability::state_e::failed) {
        BOOST_LOG(error) << "Failed to safely raise CAP_SYS_NICE for EGL context creation"sv;
        return std::nullopt;
      }
      if (nice.active()) {
        attr.push_back(EGL_CONTEXT_PRIORITY_LEVEL_IMG);
        attr.push_back(EGL_CONTEXT_PRIORITY_HIGH_IMG);
      } else {
        nice_warning = true;
        BOOST_LOG(debug) << "CAP_SYS_NICE is not permitted; creating an EGL context at default priority"sv;
      }
      attr.push_back(EGL_NONE);
      raw_ctx = eglCreateContext(display, conf, EGL_NO_CONTEXT, attr.data());
    } else {
      attr.push_back(EGL_NONE);
      raw_ctx = eglCreateContext(display, conf, EGL_NO_CONTEXT, attr.data());
    }
#else
    if (high_priority_supported) {
      attr.push_back(EGL_CONTEXT_PRIORITY_LEVEL_IMG);
      attr.push_back(EGL_CONTEXT_PRIORITY_HIGH_IMG);
    }
    attr.push_back(EGL_NONE);
    raw_ctx = eglCreateContext(display, conf, EGL_NO_CONTEXT, attr.data());
#endif
    if (raw_ctx == EGL_NO_CONTEXT) {
      BOOST_LOG(error) << "Couldn't create EGL context: ["sv << util::hex(eglGetError()).to_string_view() << ']';
      return std::nullopt;
    }

    ctx_t ctx {display, raw_ctx};

    EGLint actual_priority = EGL_CONTEXT_PRIORITY_MEDIUM_IMG;
    std::string actual_priority_str = "MEDIUM";
    if (eglQueryContext(display, raw_ctx, EGL_CONTEXT_PRIORITY_LEVEL_IMG, &actual_priority)) {
      if (actual_priority == EGL_CONTEXT_PRIORITY_HIGH_IMG) {
        actual_priority_str = "HIGH";
      }
      if (nice_warning) {
        BOOST_LOG(warning) << "EGL: context priority set to "sv << actual_priority_str << " but CAP_SYS_NICE capability is missing"sv;
      } else {
        BOOST_LOG(info) << "EGL: context priority set to "sv << actual_priority_str;
      }
    }

    if (!eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, raw_ctx)) {
      BOOST_LOG(error) << "Couldn't make current display"sv;
      return std::nullopt;
    }

    if (!gl::load_context_dispatch()) {
      BOOST_LOG(error) << "Couldn't load OpenGL library"sv;
      return std::nullopt;
    }
    if (!gl::egl_image_target_texture_2d()) {
      BOOST_LOG(warning) << "GL: glEGLImageTargetTexture2DOES not available; DMA-BUF import will fail"sv;
    }

    // GetString returns const GLubyte* (unsigned char*); convert to std::string safely (avoids sonar cpp:S6996).
    auto gl_string = [](const GLubyte *s) {
      std::string result;
      while (s && *s) {
        result += static_cast<char>(*s++);
      }
      return result;
    };
    const auto gl_vendor = gl_string(gl::ctx.GetString(GL_VENDOR));
    const auto gl_renderer = gl_string(gl::ctx.GetString(GL_RENDERER));
    const auto gl_version = gl_string(gl::ctx.GetString(GL_VERSION));
    const auto gl_shader = gl_string(gl::ctx.GetString(GL_SHADING_LANGUAGE_VERSION));
    BOOST_LOG(debug) << "GL: vendor: "sv << gl_vendor;
    BOOST_LOG(debug) << "GL: renderer: "sv << gl_renderer;
    BOOST_LOG(debug) << "GL: version: "sv << gl_version;
    BOOST_LOG(debug) << "GL: shader: "sv << gl_shader;

    gl::ctx.PixelStorei(GL_UNPACK_ALIGNMENT, 1);

    return ctx;
  }

  std::optional<rgb_t> import_source(display_t::pointer egl_display, const surface_descriptor_t &xrgb) {
    rgb_t rgb {
      egl_display,
      create_dmabuf_image(egl_display, xrgb),
      gl::tex_t::make(1)
    };

    if (!rgb->xrgb8) {
      const auto egl_error = eglGetError();
      BOOST_LOG(error) << "Couldn't import RGB Image: "sv << util::hex(egl_error).to_string_view()
                       << " (source DMA-BUF " << describe_surface_layout(xrgb) << ')';

      return std::nullopt;
    }

    gl::ctx.BindTexture(GL_TEXTURE_2D, rgb->tex[0]);
    if (!gl::egl_image_target_texture_2d()) {
      BOOST_LOG(error) << "glEGLImageTargetTexture2DOES is not available; cannot import RGB DMA-BUF"sv;
      return std::nullopt;
    }
    // GL errors are sticky. Discard errors from earlier conversion work so
    // only this DMA-BUF binding decides whether the import succeeded.
    while (gl::ctx.GetError() != GL_NO_ERROR) {
    }
    gl::egl_image_target_texture_2d()(GL_TEXTURE_2D, rgb->xrgb8);
    const auto import_error = gl::ctx.GetError();
    gl::ctx.BindTexture(GL_TEXTURE_2D, 0);

    if (import_error != GL_NO_ERROR) {
      static std::atomic_bool warned {false};
      if (!warned.exchange(true, std::memory_order_relaxed)) {
        BOOST_LOG(warning) << "GL rejected imported RGB DMA-BUF texture (fourcc="
                           << util::hex(xrgb.fourcc).to_string_view() << ", error="
                           << util::hex(import_error).to_string_view()
                           << ", modifier=" << util::hex(xrgb.modifier).to_string_view() << ").";
      }
      return std::nullopt;
    }

    return rgb;
  }

#if defined(__linux__)
  bool snapshot_device_t::copy(gpu_snapshot_t &snapshot, const std::string &node, const surface_descriptor_t &source, const gpu_snapshot_t::import_t &import) {
    if (!display) {
      if (node.empty() || std::chrono::steady_clock::now() < retry_after) {
        return false;
      }
      retry_after = std::chrono::steady_clock::now() + std::chrono::seconds(1);
      file_t opened {open(node.c_str(), O_RDWR | O_CLOEXEC)};
      if (opened.el < 0 || !gbm::create_device) {
        return false;
      }
      gbm::gbm_t device {gbm::create_device(opened.el)};
      if (!device || !(display = make_display(device.get()))) {
        return false;
      }
      gbm = std::move(device);
      fd = std::move(opened);
    }
    return snapshot.copy(display.get(), gbm.get(), source, import);
  }
#endif

  std::optional<rgb_t> rgb_import_t::prepare(display_t::pointer display, gbm::device *device, const surface_descriptor_t &surface) {
    bool context_restored = true;
    auto copy_source = [&](const auto &input) -> std::optional<rgb_t> {
#if defined(__linux__)
      // Don't overwrite a snapshot still sampled by the previous conversion.
      if (snapshot.has_output()) {
        gl::ctx.Finish();
      }
      const auto current = eglGetCurrentContext();
      const auto api = eglQueryAPI();
      std::optional<rgb_t> imported;
      snapshot.copy(display, device, input, [&](const auto &candidate) {
        imported = import_source(display, candidate);
        return imported.has_value();
      });
      context_restored = eglGetCurrentContext() == current && eglQueryAPI() == api;
      if (!context_restored) {
        BOOST_LOG(error) << "Couldn't restore GL context after the GPU DMA-BUF copy";
        return std::nullopt;
      }
      if (imported && !snapshot_logged) {
        BOOST_LOG(info) << "Using GPU DMA-BUF snapshot fallback for capture";
        snapshot_logged = true;
      }
      return imported;
#endif
      return std::nullopt;
    };
    return import_source_with_fallbacks(surface,
      [&](const auto &input) {
        auto direct = import_source(display, input);
#if defined(__linux__)
        if (direct && input.direct_import_required && !direct_logged) {
          BOOST_LOG(info) << "Using direct KMS framebuffer DMA-BUF import";
          direct_logged = true;
        }
#endif
        return direct;
      },
      copy_source,
      [&](const auto &input) { return context_restored ? upload_source(display, input) : std::nullopt; });
  }

  std::optional<rgb_t> upload_source(display_t::pointer egl_display, const surface_descriptor_t &xrgb) {
    if (!can_cpu_upload_surface(xrgb)) {
      BOOST_LOG(error) << "CPU DMA-BUF upload requires a linear framebuffer layout; managed implicit imports cannot be mapped safely.";
      return std::nullopt;
    }
    if (xrgb.direct_import_required) {
      static std::atomic_bool warned {false};
      if (!warned.exchange(true, std::memory_order_relaxed)) {
        BOOST_LOG(warning) << "Managed virtual framebuffer could not use GPU import or copy (fourcc="
                           << util::hex(xrgb.fourcc).to_string_view() << ", modifier="
                           << util::hex(xrgb.modifier).to_string_view()
                           << "); using the linear CPU upload fallback.";
      }
    }
    if (xrgb.fds[0] < 0 || xrgb.fds[1] >= 0 || xrgb.fds[2] >= 0 || xrgb.fds[3] >= 0 ||
        xrgb.width <= 0 || xrgb.height <= 0 || xrgb.pitches[0] % sizeof(std::uint32_t) ||
        static_cast<unsigned>(xrgb.width) > xrgb.pitches[0] / sizeof(std::uint32_t)) {
      return std::nullopt;
    }

    GLenum internal_format;
    GLenum external_format;
    GLenum external_type;
    switch (xrgb.fourcc) {
      case DRM_FORMAT_ARGB8888:
      case DRM_FORMAT_XRGB8888:
        internal_format = GL_RGBA8;
        external_format = GL_BGRA;
        external_type = GL_UNSIGNED_BYTE;
        break;
      case DRM_FORMAT_ABGR8888:
      case DRM_FORMAT_XBGR8888:
        internal_format = GL_RGBA8;
        external_format = GL_RGBA;
        external_type = GL_UNSIGNED_BYTE;
        break;
      // These DRM formats store alpha in the low byte. A packed upload
      // preserves their RGBA/BGRA bit order instead of treating alpha as red.
      case DRM_FORMAT_RGBA8888:
        internal_format = GL_RGBA8;
        external_format = GL_RGBA;
        external_type = GL_UNSIGNED_INT_8_8_8_8;
        break;
      case DRM_FORMAT_BGRA8888:
        internal_format = GL_RGBA8;
        external_format = GL_BGRA;
        external_type = GL_UNSIGNED_INT_8_8_8_8;
        break;
      case DRM_FORMAT_ARGB2101010:
      case DRM_FORMAT_XRGB2101010:
        internal_format = GL_RGB10_A2;
        external_format = GL_BGRA;
        external_type = GL_UNSIGNED_INT_2_10_10_10_REV;
        break;
      case DRM_FORMAT_ABGR2101010:
      case DRM_FORMAT_XBGR2101010:
        internal_format = GL_RGB10_A2;
        external_format = GL_RGBA;
        external_type = GL_UNSIGNED_INT_2_10_10_10_REV;
        break;
      default:
        BOOST_LOG(error) << "CPU DMA-BUF upload does not support fourcc "
                         << util::hex(xrgb.fourcc).to_string_view();
        return std::nullopt;
    }

    const auto row_bytes = static_cast<std::size_t>(xrgb.pitches[0]);
    const auto height = static_cast<std::size_t>(xrgb.height);
    const auto offset = static_cast<std::size_t>(xrgb.offsets[0]);
    const auto active_bytes = static_cast<std::size_t>(xrgb.width) * sizeof(std::uint32_t);
    const auto available = std::numeric_limits<std::size_t>::max() - offset;
    if (active_bytes > available || height - 1 > (available - active_bytes) / row_bytes) {
      return std::nullopt;
    }
    const auto mapped_size = offset + row_bytes * (height - 1) + active_bytes;
    struct stat backing {};
    if (fstat(xrgb.fds[0], &backing) || backing.st_size < 0 || static_cast<std::uintmax_t>(backing.st_size) < mapped_size) {
      return std::nullopt;
    }
    void *mapped = mmap(nullptr, mapped_size, PROT_READ, MAP_SHARED, xrgb.fds[0], 0);
    if (mapped == MAP_FAILED) {
      BOOST_LOG(error) << "Couldn't map RGB DMA-BUF for CPU upload: " << strerror(errno);
      return std::nullopt;
    }

    auto unmap = util::fail_guard([&] { munmap(mapped, mapped_size); });
    auto sync_access = [&](std::uint64_t flags) {
      dma_buf_sync sync {.flags = flags | DMA_BUF_SYNC_READ};
      int status;
      do {
        status = ioctl(xrgb.fds[0], DMA_BUF_IOCTL_SYNC, &sync);
      } while (status < 0 && (errno == EAGAIN || errno == EINTR));
      return status == 0;
    };
    if (!sync_access(DMA_BUF_SYNC_START)) {
      return std::nullopt;
    }
    auto finish_read = util::fail_guard([&] { sync_access(DMA_BUF_SYNC_END); });
    auto cleanup = util::fail_guard([&]() {
      gl::ctx.PixelStorei(GL_UNPACK_ROW_LENGTH, 0);
      gl::ctx.BindTexture(GL_TEXTURE_2D, 0);
    });

    rgb_t rgb {
      egl_display,
      EGL_NO_IMAGE,
      gl::tex_t::make(1)
    };
    gl::ctx.BindTexture(GL_TEXTURE_2D, rgb->tex[0]);
    gl::ctx.TexStorage2D(GL_TEXTURE_2D, 1, internal_format, xrgb.width, xrgb.height);
    gl::ctx.PixelStorei(GL_UNPACK_ROW_LENGTH, xrgb.pitches[0] / sizeof(std::uint32_t));
    gl::ctx.TexSubImage2D(
      GL_TEXTURE_2D,
      0,
      0,
      0,
      xrgb.width,
      xrgb.height,
      external_format,
      external_type,
      static_cast<const std::uint8_t *>(mapped) + offset
    );
    const auto upload_error = gl::ctx.GetError();
    finish_read.disable();
    if (!sync_access(DMA_BUF_SYNC_END)) {
      return std::nullopt;
    }
    if (upload_error != GL_NO_ERROR) {
      BOOST_LOG(error) << "CPU DMA-BUF texture upload failed: "
                       << util::hex(upload_error).to_string_view();
      return std::nullopt;
    }

    static std::atomic_bool warned {false};
    if (!warned.exchange(true, std::memory_order_relaxed)) {
      BOOST_LOG(warning) << "Using CPU DMA-BUF upload fallback for cross-device KMS capture.";
    }
    return rgb;
  }

  /**
   * @brief Create a black RGB texture of the specified image size.
   * @param img The image to use for texture sizing.
   * @return The new RGB texture.
   */
  rgb_t create_blank(platf::img_t &img) {
    rgb_t rgb {
      EGL_NO_DISPLAY,
      EGL_NO_IMAGE,
      gl::tex_t::make(1)
    };

    gl::ctx.BindTexture(GL_TEXTURE_2D, rgb->tex[0]);
    gl::ctx.TexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, img.width, img.height);
    gl::ctx.BindTexture(GL_TEXTURE_2D, 0);

    auto framebuf = gl::frame_buf_t::make(1);
    framebuf.bind(&rgb->tex[0], &rgb->tex[0] + 1);

    GLenum attachment = GL_COLOR_ATTACHMENT0;
    gl::ctx.DrawBuffers(1, &attachment);
    const GLuint rgb_black[] = {0, 0, 0, 0};
    gl::ctx.ClearBufferuiv(GL_COLOR, 0, rgb_black);

    gl_drain_errors;

    return rgb;
  }

  std::optional<nv12_t> import_target(display_t::pointer egl_display, std::array<file_t, nv12_img_t::num_fds> &&fds, const surface_descriptor_t &y, const surface_descriptor_t &uv) {
    auto y_attribs = surface_descriptor_to_egl_attribs(y);
    auto uv_attribs = surface_descriptor_to_egl_attribs(uv);

    nv12_t nv12 {
      egl_display,
      eglCreateImage(egl_display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, y_attribs.data()),
      eglCreateImage(egl_display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, uv_attribs.data()),
      gl::tex_t::make(2),
      gl::frame_buf_t::make(2),
      std::move(fds)
    };

    if (!nv12->r8 || !nv12->bg88) {
      BOOST_LOG(error) << "Couldn't import YUV target: "sv << util::hex(eglGetError()).to_string_view();

      return std::nullopt;
    }

    gl::ctx.BindTexture(GL_TEXTURE_2D, nv12->tex[0]);
    if (!gl::egl_image_target_texture_2d()) {
      BOOST_LOG(error) << "glEGLImageTargetTexture2DOES is not available; cannot import YUV DMA-BUF"sv;
      return std::nullopt;
    }
    gl::egl_image_target_texture_2d()(GL_TEXTURE_2D, nv12->r8);

    gl::ctx.BindTexture(GL_TEXTURE_2D, nv12->tex[1]);
    gl::egl_image_target_texture_2d()(GL_TEXTURE_2D, nv12->bg88);

    nv12->buf.bind(std::begin(nv12->tex), std::end(nv12->tex));

    GLenum attachments[] {
      GL_COLOR_ATTACHMENT0,
      GL_COLOR_ATTACHMENT1
    };

    for (int x = 0; x < sizeof(attachments) / sizeof(decltype(attachments[0])); ++x) {
      gl::ctx.BindFramebuffer(GL_FRAMEBUFFER, nv12->buf[x]);
      gl::ctx.DrawBuffers(1, &attachments[x]);

      const float y_black[] = {0.0f, 0.0f, 0.0f, 0.0f};
      const float uv_black[] = {0.5f, 0.5f, 0.5f, 0.5f};
      gl::ctx.ClearBufferfv(GL_COLOR, 0, x == 0 ? y_black : uv_black);
    }

    gl::ctx.BindFramebuffer(GL_FRAMEBUFFER, 0);

    gl_drain_errors;

    return nv12;
  }

  /**
   * @brief Create biplanar YUV textures to render into.
   * @param width Width of the target frame.
   * @param height Height of the target frame.
   * @param format Format of the target frame.
   * @return The new RGB texture.
   */
  std::optional<nv12_t> create_target(int width, int height, AVPixelFormat format) {
    nv12_t nv12 {
      EGL_NO_DISPLAY,
      EGL_NO_IMAGE,
      EGL_NO_IMAGE,
      gl::tex_t::make(2),
      gl::frame_buf_t::make(2),
    };

    GLint y_format;
    GLint uv_format;

    // Determine the size of each plane element
    auto fmt_desc = av_pix_fmt_desc_get(format);
    if (fmt_desc->comp[0].depth <= 8) {
      y_format = GL_R8;
      uv_format = GL_RG8;
    } else if (fmt_desc->comp[0].depth <= 16) {
      y_format = GL_R16;
      uv_format = GL_RG16;
    } else {
      BOOST_LOG(error) << "Unsupported target pixel format: "sv << format;
      return std::nullopt;
    }

    gl::ctx.BindTexture(GL_TEXTURE_2D, nv12->tex[0]);
    gl::ctx.TexStorage2D(GL_TEXTURE_2D, 1, y_format, width, height);

    gl::ctx.BindTexture(GL_TEXTURE_2D, nv12->tex[1]);
    gl::ctx.TexStorage2D(GL_TEXTURE_2D, 1, uv_format, width >> fmt_desc->log2_chroma_w, height >> fmt_desc->log2_chroma_h);

    nv12->buf.bind(std::begin(nv12->tex), std::end(nv12->tex));

    GLenum attachments[] {
      GL_COLOR_ATTACHMENT0,
      GL_COLOR_ATTACHMENT1
    };

    for (int x = 0; x < sizeof(attachments) / sizeof(decltype(attachments[0])); ++x) {
      gl::ctx.BindFramebuffer(GL_FRAMEBUFFER, nv12->buf[x]);
      gl::ctx.DrawBuffers(1, &attachments[x]);

      const float y_black[] = {0.0f, 0.0f, 0.0f, 0.0f};
      const float uv_black[] = {0.5f, 0.5f, 0.5f, 0.5f};
      gl::ctx.ClearBufferfv(GL_COLOR, 0, x == 0 ? y_black : uv_black);
    }

    gl::ctx.BindFramebuffer(GL_FRAMEBUFFER, 0);

    gl_drain_errors;

    return nv12;
  }

  void sws_t::apply_colorspace(const video::sunshine_colorspace_t &colorspace) {
    auto color_p = video::color_vectors_from_colorspace(colorspace, true);

    std::string_view members[] {
      util::view(color_p->color_vec_y),
      util::view(color_p->color_vec_u),
      util::view(color_p->color_vec_v),
      util::view(color_p->range_y),
      util::view(color_p->range_uv),
    };

    color_matrix.update(members, sizeof(members) / sizeof(decltype(members[0])));

    program[0].bind(color_matrix);
    program[1].bind(color_matrix);
  }

  void sws_t::apply_output_lut(const std::shared_ptr<const img_descriptor_t::gamma_lut_t> &lut, std::uint64_t serial) {
    if (serial == output_lut_serial) {
      return;
    }

    static constexpr std::array<std::array<std::uint16_t, 3>, 2> identity {{
      {{0, 0, 0}},
      {{65535, 65535, 65535}},
    }};
    const auto *data = identity.data();
    auto width = static_cast<GLsizei>(identity.size());
    if (lut && lut->size() >= 2) {
      data = lut->data();
      width = static_cast<GLsizei>(lut->size());
    }

    gl::ctx.ActiveTexture(GL_TEXTURE1);
    gl::ctx.BindTexture(GL_TEXTURE_2D, output_lut[0]);
    gl::ctx.TexImage2D(GL_TEXTURE_2D, 0, GL_RGB16, width, 1, 0, GL_RGB, GL_UNSIGNED_SHORT, data);
    gl::ctx.ActiveTexture(GL_TEXTURE0);
    output_lut_serial = serial;
  }

  std::optional<sws_t> sws_t::make(int in_width, int in_height, int out_width, int out_height, gl::tex_t &&tex) {
    sws_t sws;

    sws.serial = std::numeric_limits<std::uint64_t>::max();

    // Ensure aspect ratio is maintained
    auto scalar = std::fminf(out_width / (float) in_width, out_height / (float) in_height);
    auto out_width_f = in_width * scalar;
    auto out_height_f = in_height * scalar;

    // result is always positive
    auto offsetX_f = (out_width - out_width_f) / 2;
    auto offsetY_f = (out_height - out_height_f) / 2;

    sws.out_width = out_width_f;
    sws.out_height = out_height_f;

    sws.in_width = in_width;
    sws.in_height = in_height;

    sws.offsetX = offsetX_f;
    sws.offsetY = offsetY_f;

    auto width_i = 1.0f / sws.out_width;

    {
      const char *sources[] {
        SUNSHINE_SHADERS_DIR "/ConvertUV.frag",
        SUNSHINE_SHADERS_DIR "/ConvertUV.vert",
        SUNSHINE_SHADERS_DIR "/ConvertY.frag",
        SUNSHINE_SHADERS_DIR "/Scene.vert",
        SUNSHINE_SHADERS_DIR "/Scene.frag",
      };

      GLenum shader_type[2] {
        GL_FRAGMENT_SHADER,
        GL_VERTEX_SHADER,
      };

      constexpr auto count = sizeof(sources) / sizeof(const char *);

      util::Either<gl::shader_t, std::string> compiled_sources[count];

      bool error_flag = false;
      for (int x = 0; x < count; ++x) {
        auto &compiled_source = compiled_sources[x];
        auto shader_source = file_handler::read_file(sources[x]);

        if (shader_source.empty()) {
          BOOST_LOG(error) << "OpenGL shader source is missing, unreadable, or empty: ["sv << sources[x] << ']';
          error_flag = true;
          continue;
        }

        compiled_source = gl::shader_t::compile(shader_source, shader_type[x % 2]);
        gl_drain_errors;

        if (compiled_source.has_right()) {
          BOOST_LOG(error) << sources[x] << ": "sv << compiled_source.right();
          error_flag = true;
        }
      }

      if (error_flag) {
        return std::nullopt;
      }

      auto program = gl::program_t::link(compiled_sources[3].left(), compiled_sources[4].left());
      if (program.has_right()) {
        BOOST_LOG(error) << "GL linker: "sv << program.right();
        return std::nullopt;
      }

      // Cursor - shader
      sws.program[2] = std::move(program.left());

      program = gl::program_t::link(compiled_sources[1].left(), compiled_sources[0].left());
      if (program.has_right()) {
        BOOST_LOG(error) << "GL linker: "sv << program.right();
        return std::nullopt;
      }

      // UV - shader
      sws.program[1] = std::move(program.left());

      program = gl::program_t::link(compiled_sources[3].left(), compiled_sources[2].left());
      if (program.has_right()) {
        BOOST_LOG(error) << "GL linker: "sv << program.right();
        return std::nullopt;
      }

      // Y - shader
      sws.program[0] = std::move(program.left());
    }

    auto loc_width_i = gl::ctx.GetUniformLocation(sws.program[1].handle(), "width_i");
    sws.chroma_scale_location = gl::ctx.GetUniformLocation(sws.program[1].handle(), "chroma_scale");
    if (loc_width_i < 0 || sws.chroma_scale_location < 0) {
      BOOST_LOG(error) << "Couldn't find chroma sampling uniforms"sv;
      return std::nullopt;
    }

    gl::ctx.UseProgram(sws.program[1].handle());
    gl::ctx.Uniform1fv(loc_width_i, 1, &width_i);

    auto color_p = video::color_vectors_from_colorspace({video::colorspace_e::rec601, false, 8}, true);
    std::pair<const char *, std::string_view> members[] {
      std::make_pair("color_vec_y", util::view(color_p->color_vec_y)),
      std::make_pair("color_vec_u", util::view(color_p->color_vec_u)),
      std::make_pair("color_vec_v", util::view(color_p->color_vec_v)),
      std::make_pair("range_y", util::view(color_p->range_y)),
      std::make_pair("range_uv", util::view(color_p->range_uv)),
    };

    auto color_matrix = sws.program[0].uniform("ColorMatrix", members, sizeof(members) / sizeof(decltype(members[0])));
    if (!color_matrix) {
      return std::nullopt;
    }

    sws.color_matrix = std::move(*color_matrix);

    sws.tex = std::move(tex);

    sws.output_lut = gl::tex_t::make(1);
    gl::ctx.ActiveTexture(GL_TEXTURE1);
    gl::ctx.BindTexture(GL_TEXTURE_2D, sws.output_lut[0]);
    gl::ctx.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    gl::ctx.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    gl::ctx.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl::ctx.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    gl::ctx.ActiveTexture(GL_TEXTURE0);
    sws.output_lut_serial = std::numeric_limits<std::uint64_t>::max();
    sws.apply_output_lut({}, 0);

    for (auto index = 0; index < 2; ++index) {
      gl::ctx.UseProgram(sws.program[index].handle());
      const auto image_location = gl::ctx.GetUniformLocation(sws.program[index].handle(), "image");
      const auto lut_location = gl::ctx.GetUniformLocation(sws.program[index].handle(), "output_lut");
      if (image_location < 0 || lut_location < 0) {
        BOOST_LOG(error) << "Couldn't bind RGB conversion texture uniforms"sv;
        return std::nullopt;
      }
      gl::ctx.Uniform1i(image_location, 0);
      gl::ctx.Uniform1i(lut_location, 1);
    }

    sws.cursor_framebuffer = gl::frame_buf_t::make(1);
    sws.cursor_framebuffer.bind(&sws.tex[0], &sws.tex[1]);
    sws.copy_framebuffer = gl::frame_buf_t::make(1);

    sws.program[0].bind(sws.color_matrix);
    sws.program[1].bind(sws.color_matrix);

    gl::ctx.BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    gl_drain_errors;

    return sws;
  }

  int sws_t::blank(gl::frame_buf_t &fb, int offsetX, int offsetY, int width, int height) {
    auto f = [&]() {
      std::swap(offsetX, this->offsetX);
      std::swap(offsetY, this->offsetY);
      std::swap(width, this->out_width);
      std::swap(height, this->out_height);
    };

    f();
    auto fg = util::fail_guard(f);

    return convert(fb);
  }

  std::optional<sws_t> sws_t::make(int in_width, int in_height, int out_width, int out_height, AVPixelFormat format) {
    GLint gl_format;

    // Decide the bit depth format of the backing texture based the target frame format
    auto fmt_desc = av_pix_fmt_desc_get(format);
    switch (fmt_desc->comp[0].depth) {
      case 8:
        gl_format = GL_RGBA8;
        break;

      case 10:
        gl_format = GL_RGB10_A2;
        break;

      case 12:
        gl_format = GL_RGBA12;
        break;

      case 16:
        gl_format = GL_RGBA16;
        break;

      default:
        BOOST_LOG(error) << "Unsupported pixel format for EGL frame: "sv << (int) format;
        return std::nullopt;
    }

    auto tex = gl::tex_t::make(2);
    gl::ctx.BindTexture(GL_TEXTURE_2D, tex[0]);
    gl::ctx.TexStorage2D(GL_TEXTURE_2D, 1, gl_format, in_width, in_height);

    return make(in_width, in_height, out_width, out_height, std::move(tex));
  }

  void sws_t::load_ram(platf::img_t &img) {
    loaded_texture = tex[0];

    gl::ctx.BindTexture(GL_TEXTURE_2D, loaded_texture);
    gl::ctx.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, img.width, img.height, GL_BGRA, GL_UNSIGNED_BYTE, img.data);
  }

  void sws_t::load_vram(img_descriptor_t &img, int offset_x, int offset_y, int texture) {
    // When only a sub-part of the image must be encoded...
    const bool copy = offset_x || offset_y || img.sd.width != in_width || img.sd.height != in_height;
    if (copy) {
      copy_framebuffer.bind(&texture, &texture + 1);

      loaded_texture = tex[0];
      copy_framebuffer.copy(0, loaded_texture, offset_x, offset_y, in_width, in_height);
    } else {
      loaded_texture = texture;
    }

    if (img.data) {
      GLenum attachment = GL_COLOR_ATTACHMENT0;

      gl::ctx.BindFramebuffer(GL_FRAMEBUFFER, cursor_framebuffer[0]);
      gl::ctx.UseProgram(program[2].handle());

      // When a copy has already been made...
      if (!copy) {
        gl::ctx.BindTexture(GL_TEXTURE_2D, texture);
        gl::ctx.DrawBuffers(1, &attachment);

        gl::ctx.Viewport(0, 0, in_width, in_height);
        gl::ctx.DrawArrays(GL_TRIANGLES, 0, 3);

        loaded_texture = tex[0];
      }

      gl::ctx.BindTexture(GL_TEXTURE_2D, tex[1]);
      if (serial != img.serial) {
        serial = img.serial;

        gl::ctx.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, img.src_w, img.src_h, 0, GL_BGRA, GL_UNSIGNED_BYTE, img.data);
      }

      gl::ctx.Enable(GL_BLEND);

      gl::ctx.DrawBuffers(1, &attachment);

#ifndef NDEBUG
      auto status = gl::ctx.CheckFramebufferStatus(GL_FRAMEBUFFER);
      if (status != GL_FRAMEBUFFER_COMPLETE) {
        BOOST_LOG(error) << "Pass Cursor: CheckFramebufferStatus() --> [0x"sv << util::hex(status).to_string_view() << ']';
        return;
      }
#endif

      gl::ctx.Viewport(img.x, img.y, img.width, img.height);
      gl::ctx.DrawArrays(GL_TRIANGLES, 0, 3);

      gl::ctx.Disable(GL_BLEND);

      gl::ctx.BindTexture(GL_TEXTURE_2D, 0);
      gl::ctx.BindFramebuffer(GL_FRAMEBUFFER, 0);
    }
  }

  int sws_t::convert(gl::frame_buf_t &fb, int chroma_target_width, int chroma_target_height) {
    gl::ctx.ActiveTexture(GL_TEXTURE0);
    gl::ctx.BindTexture(GL_TEXTURE_2D, loaded_texture);

    GLenum attachments[] {
      GL_COLOR_ATTACHMENT0,
      GL_COLOR_ATTACHMENT1
    };

    for (int x = 0; x < sizeof(attachments) / sizeof(decltype(attachments[0])); ++x) {
      gl::ctx.BindFramebuffer(GL_FRAMEBUFFER, fb[x]);
      gl::ctx.DrawBuffers(1, &attachments[x]);

#ifndef NDEBUG
      auto status = gl::ctx.CheckFramebufferStatus(GL_FRAMEBUFFER);
      if (status != GL_FRAMEBUFFER_COMPLETE) {
        BOOST_LOG(error) << "Pass "sv << x << ": CheckFramebufferStatus() --> [0x"sv << util::hex(status).to_string_view() << ']';
        return -1;
      }
#endif

      gl::ctx.UseProgram(program[x].handle());
      int viewport_width = out_width / (x + 1);
      int viewport_height = out_height / (x + 1);
      if (x == 1) {
        // Extend only at a visible frame edge that the image fills. Keep
        // the existing viewport along any axis with letterboxing.
        const bool extend_x = offsetX == 0 && out_width == chroma_target_width && out_width % 2;
        const bool extend_y = offsetY == 0 && out_height == chroma_target_height && out_height % 2;
        // Counteract the change in viewport size for the existing samples.
        // The extra sample lands past the edge and the RGB texture clamps it.
        const float scale_x = extend_x && viewport_width > 0 ? (viewport_width + 1.0f) / viewport_width : 1.0f;
        const float scale_y = extend_y && viewport_height > 0 ? (viewport_height + 1.0f) / viewport_height : 1.0f;
        gl::ctx.Uniform2f(chroma_scale_location, scale_x, scale_y);
        viewport_width += extend_x;
        viewport_height += extend_y;
      }
      gl::ctx.Viewport(offsetX / (x + 1), offsetY / (x + 1), viewport_width, viewport_height);
      gl::ctx.DrawArrays(GL_TRIANGLES, 0, 3);
    }

    gl::ctx.BindTexture(GL_TEXTURE_2D, 0);

    gl::ctx.Flush();

    return 0;
  }
}  // namespace egl

void free_frame(AVFrame *frame) {
  av_frame_free(&frame);
}
