"""Exercise the production screencopy buffer path with fake GBM and Wayland calls."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest


def method(source, signature):
    start = source.index(signature)
    opening = source.index("{", start)
    depth = 1
    for end in range(opening + 1, len(source)):
        depth += (source[end] == "{") - (source[end] == "}")
        if depth == 0:
            return source[start:end + 1]
    raise ValueError(signature)


PROGRAM = r"""
#include "src/platform/linux/dmabuf_surface.h"
#include <cassert>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <string_view>

using namespace std::literals;
#define BOOST_LOG(level) std::clog

constexpr std::uint32_t ab24 = 0x34324241;
constexpr std::uint64_t DRM_FORMAT_MOD_LINEAR = 0;
constexpr std::uint32_t GBM_BO_USE_RENDERING = 4;
constexpr auto implicit = egl::IMPLICIT_DMA_BUF_MODIFIER;
constexpr auto DRM_FORMAT_MOD_INVALID = implicit;
constexpr std::uint64_t tiled = 42;
constexpr dev_t capture_node = 128;
std::optional<std::uint64_t> importable_modifier = DRM_FORMAT_MOD_LINEAR;

namespace pyrowave::linux_gpu {
  struct core_t {
    static std::optional<bool> supports_capture_modifier(dev_t node, uint32_t format, uint64_t modifier, uint32_t width, uint32_t height) {
      assert(node == capture_node && format == ab24 && width == 64 && height == 32);
      if (!importable_modifier) return std::nullopt;
      return modifier == *importable_modifier;
    }
  };
}

namespace Vulkan { using ImageHandle = std::unique_ptr<int>; }
namespace linear_upload {
  bool should_attempt_linear_upload(const egl::surface_descriptor_t &, bool) { return false; }
}
int format_for(uint32_t fourcc) { return fourcc; }
struct source_t {
  const egl::surface_descriptor_t *surface;
  std::function<bool(const egl::surface_descriptor_t &, const std::function<bool(const egl::surface_descriptor_t &)> &)> gpu_snapshot;
};

struct consumer_t {
  Vulkan::ImageHandle import(const egl::surface_descriptor_t &sd, std::string &, bool &ready) {
    ready = true;
    if (sd.modifier != implicit && sd.fds[0] >= 0 && sd.modifier == importable_modifier) {
      return std::make_unique<int>(sd.fds[0]);
    }
    return {};
  }
  Vulkan::ImageHandle upload_linear_surface(const egl::surface_descriptor_t &, int, std::string &) {
    assert(false);
    return {};
  }
  Vulkan::ImageHandle prepare_surface(const source_t &, std::string &, bool &);
};


struct gbm_device {};
struct gbm_bo { std::uint64_t modifier; int planes, fd; };
gbm_bo legacy {implicit, 1, 11};
gbm_bo linear {DRM_FORMAT_MOD_LINEAR, 1, 12};
bool fail_allocation = false;
int linear_attempts = 0, legacy_attempts = 0, linear_destroys = 0, legacy_closes = 0;

gbm_bo *gbm_bo_create(gbm_device *, uint32_t w, uint32_t h, uint32_t format, uint32_t use) {
  assert(w == 64 && h == 32 && format == ab24 && use == GBM_BO_USE_RENDERING);
  ++legacy_attempts;
  return &legacy;
}
gbm_bo *gbm_bo_create_with_modifiers2(gbm_device *, uint32_t w, uint32_t h, uint32_t format,
                                   const uint64_t *modifiers, unsigned count, uint32_t use) {
  assert(w == 64 && h == 32 && format == ab24 && use == GBM_BO_USE_RENDERING);
  assert(count == 1 && modifiers[0] == DRM_FORMAT_MOD_LINEAR);
  ++linear_attempts;
  return fail_allocation ? nullptr : &linear;
}
void gbm_bo_destroy(gbm_bo *bo) { linear_destroys += bo == &linear; }
int gbm_bo_get_fd(gbm_bo *bo) { return bo->fd; }
int gbm_bo_get_plane_count(gbm_bo *bo) { return bo->planes; }
uint64_t gbm_bo_get_modifier(gbm_bo *bo) { return bo->modifier; }
uint32_t gbm_bo_get_stride(gbm_bo *bo) { return bo == &linear ? 320 : 256; }
uint32_t gbm_bo_get_offset(gbm_bo *bo, int plane) {
  assert(plane == 0);
  return bo == &linear ? 128 : 64;
}
int close_export(int fd) { assert(fd == legacy.fd); ++legacy_closes; return 0; }
#define close close_export

struct zwp_linux_dmabuf_v1 {};
struct zwlr_screencopy_frame_v1 { void *data; bool destroyed = false; };
struct wl_buffer {};
struct zwp_linux_buffer_params_v1;
struct zwp_linux_buffer_params_v1_listener {
  void (*created)(void *, zwp_linux_buffer_params_v1 *, wl_buffer *);
  void (*failed)(void *, zwp_linux_buffer_params_v1 *);
};
struct zwp_linux_buffer_params_v1 {
  bool destroyed = false;
  const zwp_linux_buffer_params_v1_listener *listener = nullptr;
  void *data = nullptr;
};
struct interface_t {
  zwp_linux_dmabuf_v1 *dmabuf_interface {};
  std::uint32_t linear_format = ab24;
  bool supports_linear_dmabuf(std::uint32_t format) const { return linear_format == format; }
};
struct submitted_plane_t {
  int fd {};
  uint32_t offset {}, pitch {};
  uint64_t modifier {};
} submitted;
std::array<zwp_linux_buffer_params_v1, 3> params;
wl_buffer buffer;
int submissions = 0, frame_destroys = 0, descriptor_destroys = 0, copies = 0;
extern const zwp_linux_buffer_params_v1_listener params_listener;

zwp_linux_buffer_params_v1 *zwp_linux_dmabuf_v1_create_params(zwp_linux_dmabuf_v1 *) {
  return &params.at(submissions);
}
void zwp_linux_buffer_params_v1_add(zwp_linux_buffer_params_v1 *, int fd, uint32_t plane,
                                  uint32_t offset, uint32_t stride, uint32_t hi, uint32_t lo) {
  assert(plane == 0);
  submitted = {fd, offset, stride, (uint64_t{hi} << 32) | lo};
}
void zwp_linux_buffer_params_v1_create(zwp_linux_buffer_params_v1 *, int w, int h, uint32_t format, int flags) {
  assert(w == 64 && h == 32 && format == ab24 && flags == 0);
  ++submissions;
}
void zwp_linux_buffer_params_v1_add_listener(zwp_linux_buffer_params_v1 *params,
                                             const zwp_linux_buffer_params_v1_listener *listener, void *data) {
  params->listener = listener;
  params->data = data;
}
void zwp_linux_buffer_params_v1_destroy(zwp_linux_buffer_params_v1 *params) { params->destroyed = true; }
void deliver_created(zwp_linux_buffer_params_v1 &params) {
  if (!params.destroyed) {
    params.listener->created(params.data, &params, &buffer);
  }
}
void deliver_failed(zwp_linux_buffer_params_v1 &params) {
  if (!params.destroyed) {
    params.listener->failed(params.data, &params);
  }
}
void *zwlr_screencopy_frame_v1_get_user_data(zwlr_screencopy_frame_v1 *frame) {
  assert(!frame->destroyed);
  return frame->data;
}
void zwlr_screencopy_frame_v1_destroy(zwlr_screencopy_frame_v1 *frame) {
  assert(!frame->destroyed);
  frame->destroyed = true;
  ++frame_destroys;
}
void zwlr_screencopy_frame_v1_copy(zwlr_screencopy_frame_v1 *frame, wl_buffer *) {
  assert(!frame->destroyed);
  ++copies;
}
void wl_buffer_destroy(wl_buffer *) {}

struct dmabuf_t {
  enum { WAITING, READY, REINIT, RETRY } status = WAITING;
  struct gbm_device device;
  struct gbm_device *gbm_device = &device;
  gbm_bo *current_bo {};
  wl_buffer *current_wl_buffer {};
  zwlr_screencopy_frame_v1 *current_capture {};
  zwp_linux_buffer_params_v1 *pending_params {};
  std::optional<dev_t> render_node = capture_node;
  zwp_linux_dmabuf_v1 dmabuf;
  zwp_linux_dmabuf_v1 *dmabuf_interface = &dmabuf;
  interface_t capture {dmabuf_interface};
  const interface_t *capture_interface = &capture;
  bool using_linear_bo = false, linear_bo_rejected = false;
  struct { uint32_t width = 64, height = 32, format = ab24; } dmabuf_info;
  struct {
    egl::surface_descriptor_t sd;
    void destroy() { descriptor_destroys += sd.fds[0] >= 0; sd.fds[0] = -1; }
  } next;
  bool init_gbm() { return true; }
  auto get_next_frame() { return &next; }
  void cleanup_gbm();
  void cancel_frame();
  bool keep_default_bo(gbm_bo *) const;
  void create_and_copy_dmabuf(zwlr_screencopy_frame_v1 *);
  void create_and_copy_dmabuf();
  static void buffer_params_created(void *, zwp_linux_buffer_params_v1 *, wl_buffer *);
  static void buffer_params_failed(void *, zwp_linux_buffer_params_v1 *);
  void failed(zwlr_screencopy_frame_v1 *);
};
const zwp_linux_buffer_params_v1_listener params_listener {
  dmabuf_t::buffer_params_created,
  dmabuf_t::buffer_params_failed,
};

@METHODS@

void start(dmabuf_t &capture, zwlr_screencopy_frame_v1 &frame) {
  capture.current_capture = &frame;
  capture.status = dmabuf_t::WAITING;
  capture.@CREATE@;
}

void expect_direct_import(const egl::surface_descriptor_t &descriptor, int expected_fd) {
  int snapshots = 0;
  source_t source {&descriptor, [&](const auto &, const auto &) { ++snapshots; return false; }};
  bool uploaded = false;
  std::string error;
  auto image = consumer_t {}.prepare_surface(source, error, uploaded);
  assert(image && *image == expected_fd && snapshots == 0 && !uploaded);
}
int main(int argc, const char **argv) {
  assert(argc == 2);
  const std::string_view scenario = argv[1];
  dmabuf_t capture;
  zwlr_screencopy_frame_v1 frame {&capture};
  if (scenario == "tiled-only" || scenario == "linear-only" || scenario == "unknown") {
    legacy.modifier = tiled;
    if (scenario == "tiled-only") importable_modifier = tiled;
    if (scenario == "unknown") importable_modifier.reset();
  }
  if (scenario == "unadvertised") capture.capture.linear_format = 0x34325258;
  if (scenario == "allocation") fail_allocation = true;
  if (scenario == "wrong-modifier") linear.modifier = implicit;
  if (scenario == "multi-plane") linear.planes = 2;
  if (scenario == "export") linear.fd = -1;
  start(capture, frame);
  assert(submissions == 1 && capture.status == dmabuf_t::WAITING);
  const auto &sd = capture.next.sd;
  if (scenario == "tiled-only" || scenario == "unknown") {
    assert(sd.modifier == tiled && legacy_attempts == 1 && linear_attempts == 0);
    assert(sd.offsets[0] == 64 && submitted.offset == 64 && submitted.modifier == tiled);
    if (scenario == "tiled-only") expect_direct_import(sd, 11);
    return 0;
  }
  if (scenario.starts_with("early-")) {
    capture.failed(&frame);
    assert(params[0].destroyed && frame.destroyed && capture.status == dmabuf_t::REINIT);
    assert(!capture.linear_bo_rejected && copies == 0 && descriptor_destroys == 1);
    zwlr_screencopy_frame_v1 replacement {&capture};
    start(capture, replacement);
    if (scenario == "early-created") deliver_created(params[0]);
    else deliver_failed(params[0]);
    assert(submissions == 2 && copies == 0 && frame_destroys == 1);
    assert(capture.status == dmabuf_t::WAITING && capture.next.sd.fds[0] == 12);
    deliver_created(params[1]);
    assert(copies == 1);
    return 0;
  }
  if (scenario == "linear" || scenario == "linear-only" || scenario == "params-rejected" || scenario == "copy-rejected") {
    assert(sd.modifier == DRM_FORMAT_MOD_LINEAR && sd.fds[0] == 12);
    assert(linear_attempts == 1 && legacy_attempts == 1 && legacy_closes == 1);
    assert(submitted.fd == 12 && submitted.modifier == DRM_FORMAT_MOD_LINEAR && submitted.offset == 128);
    if (scenario == "linear-only" || scenario == "linear") expect_direct_import(sd, 12);
    assert(sd.offsets[0] == 128 && sd.pitches[0] == 320 && sd.fds[1] == -1);
    if (scenario == "params-rejected") {
      deliver_failed(params[0]);
      assert(frame_destroys == 0 && submissions == 2 && capture.status == dmabuf_t::WAITING);
    } else if (scenario == "copy-rejected") {
      deliver_created(params[0]);
      assert(copies == 1);
      capture.failed(&frame);
      assert(frame_destroys == 1 && submissions == 1 && capture.status == dmabuf_t::RETRY);
      zwlr_screencopy_frame_v1 retry {&capture};
      start(capture, retry);
      assert(submissions == 2);
    }
    if (scenario == "params-rejected" || scenario == "copy-rejected") {
      assert(descriptor_destroys == 1 && linear_destroys == 1 && legacy_attempts == 2 && linear_attempts == 1);
    }
  } else {
    assert(legacy_attempts == 1);
    assert(linear_attempts == (scenario == "unadvertised" ? 0 : 1));
    assert(linear_destroys == (scenario == "unadvertised" || scenario == "allocation" ? 0 : 1));
  }
  if (scenario != "linear" && scenario != "linear-only") {
    assert(sd.modifier == implicit && sd.fds[0] == 11 && sd.offsets[0] == 0 && sd.pitches[0] == 256);
  }
  assert(submitted.fd == sd.fds[0] && submitted.pitch == sd.pitches[0]);
  assert(submitted.modifier == sd.modifier && submitted.offset == sd.offsets[0]);
  if (scenario == "params-rejected") {
    deliver_failed(params[1]);
    assert(sd.fds[0] == -1 && descriptor_destroys == 2);
    assert(submissions == 2 && frame_destroys == 1 && capture.status == dmabuf_t::REINIT);
  }
}
"""


class WlgrabDmabufTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        root = Path(__file__).resolve().parents[4]
        source_root = Path(os.environ.get("WLGRAB_TEST_SOURCE", root))
        source = (source_root / "src/platform/linux/wayland.cpp").read_text()
        methods = [
            method(source, f"void dmabuf_t::{name}(")
            for name in ("cleanup_gbm", "create_and_copy_dmabuf", "buffer_params_created", "buffer_params_failed", "failed")
        ]
        for signature in ("void dmabuf_t::cancel_frame(", "bool dmabuf_t::keep_default_bo("):
            if signature in source:
                methods.append(method(source, signature))
        create = "create_and_copy_dmabuf()" if "void dmabuf_t::create_and_copy_dmabuf()" in source else "create_and_copy_dmabuf(&frame)"
        importer = (source_root / "src/platform/linux/pyrowave_core.cpp").read_text()
        methods.append(method(importer, "Vulkan::ImageHandle prepare_surface(").replace("prepare_surface(", "consumer_t::prepare_surface(", 1))
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        fixture = Path(tmp.name) / "fixture.cpp"
        cls.binary = Path(tmp.name) / "fixture"
        fixture.write_text(PROGRAM.replace("@METHODS@", "\n".join(methods)).replace("@CREATE@", create))
        subprocess.run([
            os.environ.get("WLGRAB_TEST_CXX", "c++"), "-std=c++23", "-DSUNSHINE_ENABLE_PYROWAVE", "-I", root,
            fixture, "-o", cls.binary,
        ], check=True)

    def exercise(self, scenario):
        result = subprocess.run([self.binary, scenario], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_exports_advertised_explicit_modifier_and_plane_layout(self):
        self.exercise("linear")

    def test_other_fourcc_does_not_enable_linear(self):
        self.exercise("unadvertised")

    def test_unusable_explicit_allocation_uses_legacy_buffer(self):
        for scenario in ("allocation", "wrong-modifier", "multi-plane", "export"):
            with self.subTest(scenario=scenario):
                self.exercise(scenario)

    def test_params_failure_retries_legacy_on_same_frame(self):
        self.exercise("params-rejected")

    def test_copy_failure_retries_legacy_on_next_frame(self):
        self.exercise("copy-rejected")

    def test_keeps_vulkan_importable_tiled_default(self):
        self.exercise("tiled-only")

    def test_selects_directly_importable_linear_when_default_is_unsupported(self):
        self.exercise("linear-only")

    def test_keeps_explicit_default_when_gpu_capability_is_unknown(self):
        self.exercise("unknown")

    def test_early_frame_failure_retires_params_before_replacement(self):
        for scenario in ("early-created", "early-failed"):
            with self.subTest(scenario=scenario):
                self.exercise(scenario)
