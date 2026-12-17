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
#include <iostream>
#include <string_view>

using namespace std::literals;
#define BOOST_LOG(level) std::clog

constexpr std::uint32_t ab24 = 0x34324241;
constexpr std::uint64_t DRM_FORMAT_MOD_LINEAR = 0;
constexpr std::uint32_t GBM_BO_USE_RENDERING = 4;
constexpr auto implicit = egl::IMPLICIT_DMA_BUF_MODIFIER;

struct gbm_device {};
struct gbm_bo { std::uint64_t modifier; int planes, fd; };
gbm_bo legacy {implicit, 1, 11};
gbm_bo linear {DRM_FORMAT_MOD_LINEAR, 1, 12};
bool fail_allocation = false;
int linear_attempts = 0, legacy_attempts = 0, linear_destroys = 0;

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
uint32_t gbm_bo_get_offset(gbm_bo *bo, int plane) { assert(bo == &linear && plane == 0); return 128; }

struct zwp_linux_dmabuf_v1 {};
struct zwp_linux_buffer_params_v1 {};
struct zwlr_screencopy_frame_v1 { void *data; };
struct wl_buffer {};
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
zwp_linux_buffer_params_v1 params;
int submissions = 0, frame_destroys = 0, descriptor_destroys = 0;
const int params_listener = 0;

zwp_linux_buffer_params_v1 *zwp_linux_dmabuf_v1_create_params(zwp_linux_dmabuf_v1 *) { return &params; }
void zwp_linux_buffer_params_v1_add(zwp_linux_buffer_params_v1 *, int fd, uint32_t plane,
                                  uint32_t offset, uint32_t stride, uint32_t hi, uint32_t lo) {
  assert(plane == 0);
  submitted = {fd, offset, stride, (uint64_t{hi} << 32) | lo};
}
void zwp_linux_buffer_params_v1_create(zwp_linux_buffer_params_v1 *, int w, int h, uint32_t format, int flags) {
  assert(w == 64 && h == 32 && format == ab24 && flags == 0);
  ++submissions;
}
void zwp_linux_buffer_params_v1_add_listener(zwp_linux_buffer_params_v1 *, const int *, void *) {}
void zwp_linux_buffer_params_v1_destroy(zwp_linux_buffer_params_v1 *) {}
void *zwlr_screencopy_frame_v1_get_user_data(zwlr_screencopy_frame_v1 *frame) { return frame->data; }
void zwlr_screencopy_frame_v1_destroy(zwlr_screencopy_frame_v1 *) { ++frame_destroys; }
void wl_buffer_destroy(wl_buffer *) {}

struct dmabuf_t {
  enum { WAITING, READY, REINIT, RETRY } status = WAITING;
  struct gbm_device device;
  struct gbm_device *gbm_device = &device;
  gbm_bo *current_bo {};
  wl_buffer *current_wl_buffer {};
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
  void create_and_copy_dmabuf(zwlr_screencopy_frame_v1 *);
  static void buffer_params_failed(void *, zwp_linux_buffer_params_v1 *);
  void failed(zwlr_screencopy_frame_v1 *);
};

@METHODS@

int main(int argc, const char **argv) {
  assert(argc == 2);
  const std::string_view scenario = argv[1];
  dmabuf_t capture;
  zwlr_screencopy_frame_v1 frame {&capture};
  if (scenario == "unadvertised") capture.capture.linear_format = 0x34325258;
  if (scenario == "allocation") fail_allocation = true;
  if (scenario == "wrong-modifier") linear.modifier = implicit;
  if (scenario == "multi-plane") linear.planes = 2;
  if (scenario == "export") linear.fd = -1;
  capture.create_and_copy_dmabuf(&frame);
  assert(submissions == 1 && capture.status == dmabuf_t::WAITING);
  const auto &sd = capture.next.sd;
  if (scenario == "linear" || scenario == "params-rejected" || scenario == "copy-rejected") {
    assert(sd.modifier == DRM_FORMAT_MOD_LINEAR && sd.fds[0] == 12);
    assert(linear_attempts == 1 && legacy_attempts == 0);
    assert(sd.offsets[0] == 128 && sd.pitches[0] == 320 && sd.fds[1] == -1);
    if (scenario == "params-rejected") {
      capture.buffer_params_failed(&frame, &params);
      assert(frame_destroys == 0 && submissions == 2 && capture.status == dmabuf_t::WAITING);
    } else if (scenario == "copy-rejected") {
      capture.failed(&frame);
      assert(frame_destroys == 1 && submissions == 1 && capture.status == dmabuf_t::RETRY);
      zwlr_screencopy_frame_v1 retry {&capture};
      capture.status = dmabuf_t::WAITING;
      capture.create_and_copy_dmabuf(&retry);
      assert(submissions == 2);
    }
    if (scenario != "linear") {
      assert(descriptor_destroys == 1 && linear_destroys == 1 && legacy_attempts == 1 && linear_attempts == 1);
    }
  } else {
    assert(legacy_attempts == 1);
    assert(linear_attempts == (scenario == "unadvertised" ? 0 : 1));
    assert(linear_destroys == (scenario == "unadvertised" || scenario == "allocation" ? 0 : 1));
  }
  if (scenario != "linear") {
    assert(sd.modifier == implicit && sd.fds[0] == 11 && sd.offsets[0] == 0 && sd.pitches[0] == 256);
  }
  assert(submitted.fd == sd.fds[0] && submitted.pitch == sd.pitches[0]);
  assert(submitted.modifier == sd.modifier && submitted.offset == sd.offsets[0]);
  if (scenario == "params-rejected") {
    capture.buffer_params_failed(&frame, &params);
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
            for name in ("cleanup_gbm", "create_and_copy_dmabuf", "buffer_params_failed", "failed")
        ]
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        fixture = Path(tmp.name) / "fixture.cpp"
        cls.binary = Path(tmp.name) / "fixture"
        fixture.write_text(PROGRAM.replace("@METHODS@", "\n".join(methods)))
        subprocess.run([
            os.environ.get("WLGRAB_TEST_CXX", "c++"), "-std=c++23", "-I", root,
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
