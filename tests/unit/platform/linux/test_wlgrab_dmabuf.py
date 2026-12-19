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
#include <atomic>
#include <cassert>
#include <chrono>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

using namespace std::literals;
#define BOOST_LOG(level) std::clog

constexpr std::uint32_t ab24 = 0x34324241;
constexpr std::uint64_t DRM_FORMAT_MOD_LINEAR = 0;
constexpr std::uint32_t GBM_BO_USE_RENDERING = 4;
constexpr auto implicit = egl::IMPLICIT_DMA_BUF_MODIFIER;
constexpr auto DRM_FORMAT_MOD_INVALID = implicit;
constexpr std::uint64_t tiled = 0x120000000000002a;
constexpr std::uint64_t tiled_alt = tiled + 1;
bool alt_advertised = false, alt_import_fails = false, alt_allocation_fails = false;
int alt_attempts = 0;
namespace egl { struct wayland_layout_consumer_t {}; @RETRY_STATE@; }
using egl::wayland_layout_consumer_t;
using retry_state_t = egl::wayland_layout_retry_t;
constexpr dev_t capture_node = 128;
std::optional<std::uint64_t> importable_modifier = DRM_FORMAT_MOD_LINEAR;
bool imports_both = false;
std::optional<std::uint64_t> unfilterable_modifier;
bool tile_import_fails = false, linear_import_fails = false, cpu_fails = false;
bool snapshot_succeeds = false, implicit_snapshot_succeeds = false;
bool egl_linear = true, egl_tiled = true, egl_tiled_external = false;
int egl_queries = 0;
int cpu_uploads = 0;
using VkFormatFeatureFlags = std::uint32_t;
constexpr VkFormatFeatureFlags VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT = 1;
constexpr VkFormatFeatureFlags VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT = 0x1000;

namespace import_diagnostics {
  @SAMPLING_HELPER@
}

namespace pyrowave::linux_gpu {
  struct core_t {
    static std::optional<bool> supports_capture_modifier(dev_t node, uint32_t format, uint64_t modifier, uint32_t width, uint32_t height) {
      assert(node == capture_node && format == ab24 && width == 64 && height == 32);
      if (!importable_modifier) return std::nullopt;
      if (modifier != *importable_modifier && !(imports_both && modifier == tiled) && !(alt_advertised && modifier == tiled_alt)) return false;
      struct {
        int drmFormatModifierPlaneCount = 1;
        VkFormatFeatureFlags drmFormatModifierTilingFeatures = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
      } mod;
      if (modifier != unfilterable_modifier) {
        mod.drmFormatModifierTilingFeatures |= VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
      }
      return @PROBE_FILTER@;
    }
  };
}

namespace Vulkan { using ImageHandle = std::unique_ptr<int>; }
namespace linear_upload {
  bool should_attempt_linear_upload(const egl::surface_descriptor_t &sd, bool ready) {
    return ready && sd.modifier == DRM_FORMAT_MOD_LINEAR && sd.fds[0] >= 0 && sd.fds[1] < 0;
  }
}
int format_for(uint32_t fourcc) { return fourcc; }
struct source_t {
  const egl::surface_descriptor_t *surface;
  std::function<bool(const egl::surface_descriptor_t &, const std::function<bool(const egl::surface_descriptor_t &)> &)> gpu_snapshot;
};

struct consumer_t {
  Vulkan::ImageHandle import(const egl::surface_descriptor_t &sd, std::string &, bool &ready) {
    ready = true;
    if (sd.modifier != implicit && sd.fds[0] >= 0 && !(sd.modifier == tiled && sd.fds[0] == 13 && tile_import_fails) &&
        !(sd.modifier == tiled_alt && alt_import_fails) &&
        !(sd.modifier == DRM_FORMAT_MOD_LINEAR && linear_import_fails) &&
        pyrowave::linux_gpu::core_t::supports_capture_modifier(capture_node, sd.fourcc, sd.modifier, sd.width, sd.height).value_or(false)) {
      return std::make_unique<int>(sd.fds[0]);
    }
    return {};
  }
  Vulkan::ImageHandle upload_linear_surface(const egl::surface_descriptor_t &sd, int, std::string &) {
    ++cpu_uploads;
    assert(sd.modifier == DRM_FORMAT_MOD_LINEAR);
    return cpu_fails ? nullptr : std::make_unique<int>(sd.fds[0]);
  }
  Vulkan::ImageHandle prepare_surface(const source_t &, std::string &, bool &);
};


struct gbm_device {};
struct EGLDisplayFake {
  explicit operator bool() const { return true; }
  void *get() const { return nullptr; }
};
namespace gbm { struct device; }
namespace egl { EGLDisplayFake make_display(gbm::device *) { return {}; } }
using EGLint = int;
using EGLBoolean = std::uint32_t;
using EGLuint64KHR = std::uint64_t;
bool eglQueryDmaBufModifiersEXT(void *, EGLint format, EGLint max, EGLuint64KHR *modifiers, EGLBoolean *external, EGLint *count) {
  assert(format == ab24);
  ++egl_queries;
  *count = egl_linear + egl_tiled + (egl_tiled && alt_advertised);
  if (!max) return true;
  assert(max == *count);
  int index = 0;
  if (egl_linear) {
    modifiers[index] = DRM_FORMAT_MOD_LINEAR;
    external[index++] = false;
  }
  if (egl_tiled) {
    modifiers[index] = tiled;
    external[index++] = egl_tiled_external;
    if (alt_advertised) {
      modifiers[index] = tiled_alt;
      external[index] = false;
    }
  }
  return true;
}
namespace platf { enum class mem_type_e { vaapi, system }; }
struct gbm_bo { std::uint64_t modifier; int planes, fd; };
gbm_bo legacy {implicit, 1, 11};
gbm_bo linear {DRM_FORMAT_MOD_LINEAR, 1, 12};
gbm_bo tiled_bo {tiled, 1, 13};
gbm_bo alternate_bo {tiled_alt, 1, 14};
uint32_t legacy_offset = 64;
int tiled_attempts = 0, tiled_destroys = 0;
bool fail_allocation = false, fail_default = false, one_buffer = false;
int capacity_errno = ENOMEM;
std::weak_ptr<void> pooled_export, snapshot_export;
bool default_exported = false, aux_on_reacquire = false;
int legacy_destroys = 0;
int linear_attempts = 0, legacy_attempts = 0, linear_destroys = 0, legacy_closes = 0;

gbm_bo *gbm_bo_create(gbm_device *, uint32_t w, uint32_t h, uint32_t format, uint32_t use) {
  assert(w == 64 && h == 32 && format == ab24 && use == GBM_BO_USE_RENDERING);
  if (!pooled_export.expired() || !snapshot_export.expired()) return nullptr;
  default_exported = false;
  ++legacy_attempts;
  if (aux_on_reacquire && legacy_attempts == 2) legacy = {tiled, 2, 11};
  return fail_default ? nullptr : &legacy;
}
gbm_bo *gbm_bo_create_with_modifiers2(gbm_device *, uint32_t w, uint32_t h, uint32_t format,
                                   const uint64_t *modifiers, unsigned count, uint32_t use) {
  assert(w == 64 && h == 32 && format == ab24 && use == GBM_BO_USE_RENDERING);
  assert(count == 1);
  auto allocate = [](gbm_bo *bo) -> gbm_bo * {
    if (one_buffer && (legacy_destroys < legacy_attempts || default_exported ||
                       !pooled_export.expired() || !snapshot_export.expired())) {
      if (capacity_errno) errno = capacity_errno;
      return nullptr;
    }
    return bo;
  };
  if (modifiers[0] == tiled) {
    ++tiled_attempts;
    return allocate(&tiled_bo);
  }
  if (modifiers[0] == tiled_alt) {
    ++alt_attempts;
    return alt_allocation_fails ? nullptr : allocate(&alternate_bo);
  }
  assert(modifiers[0] == DRM_FORMAT_MOD_LINEAR);
  ++linear_attempts;
  return allocate(fail_allocation ? nullptr : &linear);
}
void gbm_bo_destroy(gbm_bo *bo) {
  legacy_destroys += bo == &legacy;
  linear_destroys += bo == &linear;
  tiled_destroys += bo == &tiled_bo;
}
int gbm_bo_get_fd(gbm_bo *bo) {
  if (bo == &legacy) default_exported = bo->fd >= 0;
  return bo->fd;
}
int gbm_bo_get_plane_count(gbm_bo *bo) { return bo->planes; }
uint64_t gbm_bo_get_modifier(gbm_bo *bo) { return bo->modifier; }
uint32_t gbm_bo_get_stride(gbm_bo *bo) { return bo == &linear ? 320 : 256; }
uint32_t gbm_bo_get_offset(gbm_bo *bo, int plane) {
  assert(plane == 0);
  if (bo == &tiled_bo) return 4096;
  return bo == &linear ? 128 : legacy_offset;
}
int close_export(int fd) {
  assert(fd == legacy.fd && default_exported);
  default_exported = false;
  ++legacy_closes;
  return 0;
}
#define close close_export

struct zwp_linux_dmabuf_v1 {};
struct zwlr_screencopy_frame_v1 { void *data; bool destroyed = false; };
struct wl_buffer { int copies = 0, destroys = 0; };
struct zwp_linux_buffer_params_v1;
struct zwp_linux_buffer_params_v1_listener {
  void (*created)(void *, zwp_linux_buffer_params_v1 *, wl_buffer *);
  void (*failed)(void *, zwp_linux_buffer_params_v1 *);
};
struct zwp_linux_buffer_params_v1 {
  bool destroyed = false;
  const zwp_linux_buffer_params_v1_listener *listener = nullptr;
  void *data = nullptr;
  wl_buffer buffer;
};
struct interface_t {
  zwp_linux_dmabuf_v1 *dmabuf_interface {};
  std::vector<std::uint32_t> linear_dmabuf_formats;
  std::vector<std::pair<std::uint32_t, std::uint64_t>> dmabuf_modifiers;
  bool negotiates_dmabuf_modifiers() const { return true; }
  bool supports_linear_dmabuf(std::uint32_t format) const;
  bool supports_dmabuf_modifier(std::uint32_t format, std::uint64_t modifier) const;
  const auto &advertised_dmabuf_modifiers() const { return dmabuf_modifiers; }
};
struct submitted_plane_t {
  int fd {};
  uint32_t offset {}, pitch {};
  uint64_t modifier {};
} submitted;
std::array<zwp_linux_buffer_params_v1, 96> params;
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
    params.listener->created(params.data, &params, &params.buffer);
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
void zwlr_screencopy_frame_v1_copy(zwlr_screencopy_frame_v1 *frame, wl_buffer *buffer) {
  assert(frame && !frame->destroyed && buffer->destroys == 0);
  ++buffer->copies;
  ++copies;
}
void wl_buffer_destroy(wl_buffer *buffer) { ++buffer->destroys; }

struct wl_output { zwlr_screencopy_frame_v1 *frame; };

struct dmabuf_t {
  enum { WAITING, READY, REINIT, RETRY, DRAIN, ERROR } status = WAITING;
  struct gbm_device device;
  struct gbm_device *gbm_device = &device;
  gbm_bo *current_bo {};
  wl_buffer *current_wl_buffer {};
  zwlr_screencopy_frame_v1 *current_capture {};
  zwp_linux_buffer_params_v1 *pending_params {};
  std::vector<zwp_linux_buffer_params_v1 *> abandoned_params;
  std::optional<dev_t> render_node = capture_node;
  zwp_linux_dmabuf_v1 dmabuf;
  zwp_linux_dmabuf_v1 *dmabuf_interface = &dmabuf;
  interface_t capture {dmabuf_interface};
  const interface_t *capture_interface = &capture;
  bool using_linear_bo = false, linear_bo_rejected = false;
  bool using_explicit_bo = false, explicit_bo_rejected = false, using_compatible_default = false;
  std::vector<std::pair<std::uint32_t, std::uint64_t>> rejected_modifiers;
  enum class modifier_state_e { ready, retrying, rejected };
  std::map<std::pair<std::uint32_t, std::uint64_t>, modifier_state_e> modifier_states;
  @MODIFIER_API@
  @EGL_CACHE@
  std::map<std::uint32_t, std::shared_ptr<retry_state_t>> linear_retries;
  struct layout_retries_t {
    std::shared_ptr<retry_state_t> linear, gbm_default;
  };
  std::map<std::uint32_t, layout_retries_t> layout_retries;
  std::map<std::uint32_t, std::map<std::uint64_t, std::shared_ptr<retry_state_t>>> consumer_layout_failures;
  @CONSUMER_LAYOUT@;
  @CONSUMER_FORMAT@;
  std::map<std::uint32_t, consumer_format_t> consumer_formats;
  struct { uint32_t width = 64, height = 32, format = ab24; } dmabuf_info;
  struct frame_data_t {
    egl::surface_descriptor_t sd;
    std::shared_ptr<retry_state_t> linear_retry;
    bool layout_retry_allowed = false;
    std::shared_ptr<std::atomic_bool> recovery;
    std::chrono::steady_clock::time_point frame_timestamp;
    void destroy() { linear_retry.reset(); recovery.reset(); descriptor_destroys += sd.fds[0] >= 0; sd.fds[0] = -1; }
  } previous, next;
  frame_data_t *current_frame = &previous;
  bool init_gbm() { return true; }
  auto get_next_frame() { return current_frame == &next ? &previous : &next; }
  void cleanup_gbm();
  void cancel_frame();
  void abandon_frame();
  bool finish_params(zwp_linux_buffer_params_v1 *);
  void listen(const interface_t &, wl_output *output, bool) {
    current_capture = output->frame;
    using_linear_bo = false;
    using_explicit_bo = false;
    status = WAITING;
  }
  void ready(zwlr_screencopy_frame_v1 *, std::uint32_t, std::uint32_t, std::uint32_t);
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

namespace egl { int create_blank(int) { return 0; } }

namespace platf {
  enum class capture_e { timeout, reinit, ok, error };
  struct img_t {};
}
using pull_free_image_cb_t = int;

struct wlr_t {
  dmabuf_t &dmabuf;
  const interface_t &interface;
  wl_output *output;
  int width = 64, height = 32;
  struct {
    std::function<bool()> next_event;
    bool dispatch(std::chrono::milliseconds) { return next_event(); }
  } display;
  platf::mem_type_e mem_type = platf::mem_type_e::vaapi;
  @TRACK_MIX@
  @COMMIT_LAYOUT@
  platf::capture_e snapshot(const pull_free_image_cb_t &, std::shared_ptr<platf::img_t> &, std::chrono::milliseconds, bool);
};

struct test_clock {
  static std::chrono::steady_clock::time_point now() { return {}; }
};

@METHODS@

void start(dmabuf_t &capture, zwlr_screencopy_frame_v1 &frame) {
  capture.current_capture = &frame;
  capture.status = dmabuf_t::WAITING;
  auto &sd = capture.get_next_frame()->sd;
  sd.fourcc = capture.dmabuf_info.format;
  sd.width = capture.dmabuf_info.width;
  sd.height = capture.dmabuf_info.height;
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
void test_timeout(dmabuf_t &capture, zwlr_screencopy_frame_v1 &frame, std::string_view scenario) {
  wl_output output {&frame};
  wlr_t grab {capture, capture.capture, &output};
  std::shared_ptr<platf::img_t> image;
  grab.display.next_event = [&] {
    if (submissions == 0) {
      start(capture, frame);
      return true;
    }
    return false;
  };
  assert(grab.snapshot(0, image, 1s, false) == platf::capture_e::timeout);
  assert(frame.destroyed && capture.pending_params == nullptr && copies == 0);
  assert(capture.next.sd.fds[0] == -1 && descriptor_destroys == 1);

  auto deliver_old_reply = [&] {
    if (scenario == "timeout-failed") {
      assert(!params[0].destroyed);
      deliver_failed(params[0]);
      assert(params[0].destroyed && params[0].buffer.destroys == 0);
    } else {
      deliver_created(params[0]);
      assert(params[0].destroyed && params[0].buffer.destroys == 1);
    }
    assert(params[0].buffer.copies == 0);
  };
  if (scenario == "timeout-before") deliver_old_reply();

  zwlr_screencopy_frame_v1 replacement {&capture};
  output.frame = &replacement;
  grab.display.next_event = [&] {
    start(capture, replacement);
    assert(capture.pending_params == &params[1]);
    if (scenario != "timeout-before") deliver_old_reply();
    assert(capture.pending_params == &params[1] && capture.status == dmabuf_t::WAITING);
    assert(capture.current_capture == &replacement && !replacement.destroyed && capture.next.sd.fds[0] == 11);
    deliver_created(params[1]);
    assert(params[1].buffer.copies == 1 && params[1].buffer.destroys == 0 && copies == 1);
    capture.ready(&replacement, 0, 0, 0);
    return true;
  };
  assert(grab.snapshot(0, image, 1s, false) == platf::capture_e::ok);
  assert(replacement.destroyed && params[1].destroyed && params[1].buffer.destroys == 1);
  assert(capture.abandoned_params.empty());
}

void announce_modifier(interface_t &interface, std::uint32_t fourcc, std::uint64_t modifier) {
  dmabuf_modifier_event(&interface, interface.dmabuf_interface, fourcc, modifier >> 32, modifier & 0xffffffff);
}

struct retry_signal_t {
  std::shared_ptr<retry_state_t> wayland_layout_retry;
  bool wayland_layout_retry_allowed = false;
  std::shared_ptr<std::atomic_bool> wayland_recovery;
  @RETRY_METHODS@

  void receive(dmabuf_t::frame_data_t frame) {
    auto *img = this;
    auto *current_frame = &frame;
    @TRANSFER@
  }
};

struct encode_fixture_t {
  const std::shared_ptr<wayland_layout_consumer_t> layout_consumer_id = std::make_shared<wayland_layout_consumer_t>();
  retry_signal_t image;
  struct {
    int bytes_per_frame() const { return 100; }
  } budget;
  struct {
    int snapshots = 0;
    bool uploaded = false;
    bool encode(const source_t &source, int, int, int, int, std::string &detail, bool *failed = nullptr) {
      auto result = consumer_t {}.prepare_surface(source, detail, uploaded);
      if (failed) *failed = !result;
      return bool(result);
    }
  } encoder;
  int encode(const dmabuf_t::frame_data_t &frame) {
    image.receive(frame);
    auto *img = &image;
    auto *core = &encoder;
    source_t source {&frame.sd, [&](const auto &original, const auto &import) {
      ++encoder.snapshots;
      const bool implicit_source = implicit_snapshot_succeeds && original.modifier == implicit;
      if (!snapshot_succeeds && !implicit_source) return false;
      auto snapshot = original;
      snapshot.modifier = implicit_source ? tiled : DRM_FORMAT_MOD_LINEAR;
      snapshot.fds[0] = 99;
      return import(snapshot);
    }};
    std::string detail;
    const int boundary = 1, scratch = 0, packets = 0;
    bool capture_import_failed = false;
    @SKIP_QUEUED_FRAME@
    @ENCODE_FAILURE@
    @ENCODE_SUCCESS@
    return 0;
  }
};

void test_default_linear(dmabuf_t &capture, zwlr_screencopy_frame_v1 &frame, std::string_view scenario) {
  legacy.modifier = DRM_FORMAT_MOD_LINEAR;
  importable_modifier = tiled;
  if (scenario == "default-linear-unfilterable-tile") unfilterable_modifier = tiled;
  tile_import_fails = scenario == "default-linear-import-fails";
  cpu_fails = scenario == "default-linear-cpu-fails";

  start(capture, frame);
  deliver_created(params[0]);
  capture.ready(&frame, 0, 0, 0);
  encode_fixture_t encoder;
  const int result = encoder.encode(*capture.current_frame);
  if (tile_import_fails) {
    assert(result == 1 && cpu_uploads == 0 && encoder.encoder.snapshots == 1);
    assert(capture.current_frame->linear_retry && capture.current_frame->linear_retry->failed_consumer.load());
    assert(encoder.encode(*capture.current_frame) == 1 && encoder.encoder.snapshots == 1);
    zwlr_screencopy_frame_v1 replacement {&capture};
    start(capture, replacement);
    assert(submitted.modifier == DRM_FORMAT_MOD_LINEAR && submitted.fd == 11);
    deliver_created(params[1]);
    capture.ready(&replacement, 0, 0, 0);
    assert(encoder.encode(*capture.current_frame) == 0 && cpu_uploads == 1);
  } else if (cpu_fails) {
    assert(result == 0 && submitted.modifier == tiled && cpu_uploads == 0 && encoder.encoder.snapshots == 0);
  } else {
    assert(result == 0 && submitted.modifier == DRM_FORMAT_MOD_LINEAR && cpu_uploads == 1);
  }
}

void test_transient(dmabuf_t &capture, zwlr_screencopy_frame_v1 &first, std::string_view scenario) {
  legacy.modifier = tiled;
  importable_modifier = tiled;
  cpu_fails = scenario != "transient-persistent";
  start(capture, first);
  deliver_created(params[0]);
  capture.ready(&first, 0, 0, 0);
  expect_direct_import(capture.current_frame->sd, 11);

  zwlr_screencopy_frame_v1 next {&capture};
  start(capture, next);
  zwlr_screencopy_frame_v1 retry {&capture};
  if (scenario == "transient-params") {
    deliver_failed(params[1]);
    assert(!next.destroyed);
  } else {
    deliver_created(params[1]);
    capture.failed(&next);
    assert(next.destroyed && capture.status == dmabuf_t::RETRY);
    start(capture, retry);
  }
  assert(submitted.modifier == tiled && submissions == 3);
  if (scenario == "transient-persistent") {
    deliver_created(params[2]);
    capture.failed(&retry);
    zwlr_screencopy_frame_v1 alternative {&capture};
    start(capture, alternative);
    assert(submitted.modifier == DRM_FORMAT_MOD_LINEAR && submissions == 4);
    deliver_created(params[3]);
    capture.ready(&alternative, 0, 0, 0);
    assert(encode_fixture_t {}.encode(*capture.current_frame) == 0 && cpu_uploads == 1);
  } else {
    deliver_created(params[2]);
    capture.ready(scenario == "transient-params" ? &next : &retry, 0, 0, 0);
    expect_direct_import(capture.current_frame->sd, 11);
    assert(cpu_uploads == 0 && linear_attempts == 0);
  }
}

void test_implicit_recapture(dmabuf_t &capture, zwlr_screencopy_frame_v1 &first, std::string_view scenario) {
  imports_both = scenario == "recapture-snapshot";
  importable_modifier = imports_both ? DRM_FORMAT_MOD_LINEAR : tiled;
  // The direct linear attempt in the snapshot case fails allocation only.
  implicit_snapshot_succeeds = scenario == "recapture-implicit-snapshot";
  fail_allocation = scenario == "recapture-no-alloc" || implicit_snapshot_succeeds || imports_both;
  tile_import_fails = scenario != "recapture-direct";
  snapshot_succeeds = imports_both;

  start(capture, first);
  assert(submitted.modifier == tiled);
  deliver_created(params[0]);
  capture.ready(&first, 0, 0, 0);
  encode_fixture_t encoder;
  const auto status = encoder.encode(*capture.current_frame);
  if (snapshot_succeeds || !tile_import_fails) {
    assert(status == 0 && cpu_uploads == 0);
    assert(encoder.encoder.snapshots == int(snapshot_succeeds));
    assert(!capture.current_frame->linear_retry || !capture.current_frame->linear_retry->failed_consumer.load());
    return;
  }

  assert(status == 1 && capture.current_frame->linear_retry->failed_consumer.load() && encoder.encoder.snapshots == 1);
  zwlr_screencopy_frame_v1 retry {&capture};
  start(capture, retry);
  assert(tiled_attempts == 1 && linear_attempts == 1 && submissions == 2);
  assert(submitted.modifier == (fail_allocation ? implicit : DRM_FORMAT_MOD_LINEAR));
  deliver_created(params[1]);
  capture.ready(&retry, 0, 0, 0);
  assert(encoder.encode(*capture.current_frame) == (fail_allocation && !implicit_snapshot_succeeds ? -1 : 0));
  assert(cpu_uploads == (fail_allocation ? 0 : 1));
  if (implicit_snapshot_succeeds) assert(encoder.encoder.snapshots == 2);
  assert(submissions == 2);
  assert(!capture.current_frame->linear_retry || !capture.current_frame->linear_retry->failed_consumer.load());
}

void test_mixed(dmabuf_t &capture, zwlr_screencopy_frame_v1 &frame, std::string_view scenario) {
  legacy.modifier = DRM_FORMAT_MOD_LINEAR;
  importable_modifier = tiled;
  capture.egl_consumer = platf::mem_type_e::vaapi;
  const bool empty_inventory = scenario == "mixed-no-modifiers";
  egl_linear = scenario != "mixed-tiled-only" && !empty_inventory;
  egl_tiled = scenario != "mixed-linear-only" && !empty_inventory;
  egl_tiled_external = scenario == "mixed-external-only";
  start(capture, frame);
  const auto &sd = capture.next.sd;
  if (!egl_tiled || egl_tiled_external) {
    assert(sd.modifier == DRM_FORMAT_MOD_LINEAR && tiled_attempts == 0);
    assert(encode_fixture_t {}.encode(capture.next) == 0 && cpu_uploads == 1);
  } else {
    assert(sd.modifier == tiled && tiled_attempts == 1);
    expect_direct_import(sd, 13);
  }
  assert(egl_queries == (empty_inventory ? 1 : 2));
}

void test_first_failure(dmabuf_t &capture, zwlr_screencopy_frame_v1 &first, std::string_view scenario) {
  legacy.modifier = tiled;
  importable_modifier = tiled;
  cpu_fails = scenario != "first-persistent";
  start(capture, first);
  assert(submitted.fd == legacy.fd);
  zwlr_screencopy_frame_v1 second {&capture};
  auto *retry = &first;
  if (scenario == "first-params") {
    deliver_failed(params[0]);
    assert(!first.destroyed);
  } else {
    deliver_created(params[0]);
    capture.failed(&first);
    assert(capture.status == dmabuf_t::RETRY);
    start(capture, second);
    retry = &second;
  }
  assert(submitted.fd == legacy.fd && submitted.modifier == tiled && submissions == 2);
  if (scenario == "first-persistent") {
    deliver_failed(params[1]);
    assert(submitted.modifier == DRM_FORMAT_MOD_LINEAR && submissions == 3);
    deliver_created(params[2]);
    capture.ready(retry, 0, 0, 0);
    assert(encode_fixture_t {}.encode(*capture.current_frame) == 0 && cpu_uploads == 1);
  } else {
    deliver_created(params[1]);
    capture.ready(retry, 0, 0, 0);
    expect_direct_import(capture.current_frame->sd, legacy.fd);
    assert(linear_attempts == 0 && cpu_uploads == 0);
  }
}

void test_gbm_recovery(dmabuf_t &capture, zwlr_screencopy_frame_v1 &first, std::string_view scenario) {
  importable_modifier = tiled;
  tile_import_fails = scenario != "gbm-direct-tile";
  implicit_snapshot_succeeds = scenario != "gbm-default-fails";
  cpu_fails = scenario != "gbm-linear-ok";
  const bool linear_available = scenario == "gbm-linear-ok" || scenario == "gbm-linear-mmap-fails";
  start(capture, first);
  assert(submitted.modifier == tiled);
  deliver_created(params[0]);
  capture.ready(&first, 0, 0, 0);
  encode_fixture_t encoder;
  const int status = encoder.encode(*capture.current_frame);
  if (!tile_import_fails) {
    assert(status == 0 && encoder.encoder.snapshots == 0 && submissions == 1);
    return;
  }
  assert(status == 1 && encoder.encoder.snapshots == 1);
  assert(encoder.encode(*capture.current_frame) == 1 && encoder.encoder.snapshots == 1);
  zwlr_screencopy_frame_v1 retry {&capture};
  start(capture, retry);
  assert(submitted.modifier == (linear_available ? DRM_FORMAT_MOD_LINEAR : implicit));
  deliver_created(params[1]);
  capture.ready(&retry, 0, 0, 0);
  if (linear_available) {
    assert(encoder.encode(*capture.current_frame) == (cpu_fails ? 1 : 0) && cpu_uploads == 1);
    if (!cpu_fails) return;
    zwlr_screencopy_frame_v1 last {&capture};
    start(capture, last);
    assert(submitted.modifier == implicit && submissions == 3);
    deliver_created(params[2]);
    capture.ready(&last, 0, 0, 0);
  }
  assert(!capture.current_frame->layout_retry_allowed && tiled_attempts == 1);
  assert(encoder.encode(*capture.current_frame) == (implicit_snapshot_succeeds ? 0 : -1));
  assert(encoder.encoder.snapshots == (linear_available ? 3 : 2));
}

void test_linear_recovery(dmabuf_t &capture, zwlr_screencopy_frame_v1 &first, std::string_view scenario) {
  imports_both = true;
  linear_import_fails = scenario != "linear-runtime-ok";
  cpu_fails = linear_import_fails;
  tile_import_fails = scenario == "linear-runtime-both-fail";
  start(capture, first);
  assert(submitted.modifier == DRM_FORMAT_MOD_LINEAR);
  deliver_created(params[0]);
  capture.ready(&first, 0, 0, 0);
  encode_fixture_t encoder;
  if (!linear_import_fails) {
    expect_direct_import(capture.current_frame->sd, linear.fd);
    assert(encoder.encode(*capture.current_frame) == 0 && submissions == 1);
    assert(encoder.encoder.snapshots == 0 && tiled_attempts == 0 && cpu_uploads == 0);
    return;
  }

  const auto queued_linear = *capture.current_frame;
  assert(encoder.encode(queued_linear) == 1 && encoder.encoder.snapshots == 1 && cpu_uploads == 1);
  zwlr_screencopy_frame_v1 retry {&capture};
  start(capture, retry);
  assert(submitted.modifier == tiled && linear_attempts == 1 && tiled_attempts == 1);
  deliver_created(params[1]);
  capture.ready(&retry, 0, 0, 0);
  assert(encoder.encode(queued_linear) == 1 && encoder.encoder.snapshots == 1 && cpu_uploads == 1);
  if (!tile_import_fails) {
    assert(encoder.encode(*capture.current_frame) == 0 && encoder.encoder.snapshots == 1);
    return;
  }

  const auto queued_tile = *capture.current_frame;
  assert(encoder.encode(queued_tile) == 1 && encoder.encoder.snapshots == 2);
  zwlr_screencopy_frame_v1 last {&capture};
  start(capture, last);
  assert(submitted.modifier == implicit && submissions == 3 && tiled_attempts == 1 && linear_attempts == 1);
  deliver_created(params[2]);
  capture.ready(&last, 0, 0, 0);
  assert(encoder.encode(queued_tile) == 1 && encoder.encoder.snapshots == 2);
  assert(!capture.current_frame->layout_retry_allowed && encoder.encode(*capture.current_frame) == -1);
  assert(encoder.encoder.snapshots == 3 && cpu_uploads == 1);
}

struct egl_converter_t {
  struct { int *get() const { return nullptr; } } display, gbm;
  struct {
    int attempts = 0, external_copies = 0;
    bool fail_tiled = false;
    bool can_retry_layout() const { return true; }
    std::shared_ptr<wayland_layout_consumer_t> id = std::make_shared<wayland_layout_consumer_t>();
    const auto &layout_consumer_id() const { return id; }
    std::optional<int> prepare(int *, int *, const egl::surface_descriptor_t &sd) {
      ++attempts;
      if (sd.modifier == tiled && egl_tiled_external) {
        ++external_copies;
        return fail_tiled ? std::nullopt : std::optional(1);
      }
      const bool direct = (sd.modifier == tiled || sd.modifier == tiled_alt) ?
        egl_tiled && !(sd.modifier == tiled && fail_tiled) : egl_linear;
      return direct || (sd.modifier == DRM_FORMAT_MOD_LINEAR && !cpu_fails) ? std::optional(1) : std::nullopt;
    }
  } rgb_import;
  int rgb = 0, img = 0;
  unsigned sequence = 0;
  struct { bool repeats_previous = false; } converted_frame;
  struct : retry_signal_t {
    egl::surface_descriptor_t sd;
    unsigned sequence = 0;
  } descriptor;
  @EGL_CONVERT@

  int convert(const dmabuf_t::frame_data_t &frame) {
    ++descriptor.sequence;
    descriptor.sd = frame.sd;
    descriptor.receive(frame);
    return convert_frame();
  }
};

void test_shared_conversion(dmabuf_t &capture, zwlr_screencopy_frame_v1 &first, std::string_view scenario) {
  const bool runtime = scenario.starts_with("shared-runtime-");
  const bool failed = scenario == "shared-runtime-fail";
  const bool shared_linear = scenario == "shared-linear";
  capture.egl_consumer = platf::mem_type_e::vaapi;
  if (runtime) {
    legacy.modifier = DRM_FORMAT_MOD_LINEAR;
    importable_modifier = tiled;
  } else {
    imports_both = true;
    egl_linear = shared_linear;
    cpu_fails = scenario != "shared-tile-mappable";
  }
  start(capture, first);
  assert(submitted.modifier == (shared_linear ? DRM_FORMAT_MOD_LINEAR : tiled));
  deliver_created(params[0]);
  capture.ready(&first, 0, 0, 0);
  encode_fixture_t pyro;
  egl_converter_t egl;
  egl.rgb_import.fail_tiled = failed;
  assert(pyro.encode(*capture.current_frame) == 0 && pyro.encoder.snapshots == 0);
  assert(egl.convert(*capture.current_frame) == 0 && egl.converted_frame.repeats_previous == failed);
  if (!failed) {
    assert(submissions == 1 && !egl.converted_frame.repeats_previous);
    return;
  }

  // A queued frame with the same retry signal must skip conversion too.
  assert(egl.convert(*capture.current_frame) == 0 && egl.converted_frame.repeats_previous);
  assert(egl.rgb_import.attempts == 1 && pyro.encode(*capture.current_frame) == 1);
  zwlr_screencopy_frame_v1 retry {&capture};
  start(capture, retry);
  assert(submitted.fd == legacy.fd && submitted.modifier == DRM_FORMAT_MOD_LINEAR && submissions == 2);
  deliver_created(params[1]);
  capture.ready(&retry, 0, 0, 0);
  assert(egl.convert(*capture.current_frame) == 0 && !egl.converted_frame.repeats_previous);
  assert(pyro.encode(*capture.current_frame) == 0 && cpu_uploads == 1);
}

void test_prefer_direct(dmabuf_t &capture, zwlr_screencopy_frame_v1 &first, std::string_view scenario) {
  capture.egl_consumer = platf::mem_type_e::vaapi;
  importable_modifier = tiled;
  egl_linear = false;
  tile_import_fails = true;
  alt_import_fails = scenario == "prefer-both-tiles-fail";
  if (scenario == "prefer-linear-default") legacy.modifier = DRM_FORMAT_MOD_LINEAR;
  encode_fixture_t encoder;

  start(capture, first);
  assert(submitted.modifier == tiled);
  deliver_created(params[0]);
  capture.ready(&first, 0, 0, 0);
  assert(encoder.encode(*capture.current_frame) == 1);

  zwlr_screencopy_frame_v1 next {&capture};
  start(capture, next);
  assert(submitted.modifier == (alt_advertised ? tiled_alt : DRM_FORMAT_MOD_LINEAR));
  deliver_created(params[1]);
  capture.ready(&next, 0, 0, 0);
  if (alt_import_fails) {
    assert(encoder.encode(*capture.current_frame) == 1);
    zwlr_screencopy_frame_v1 last {&capture};
    start(capture, last);
    assert(submitted.modifier == DRM_FORMAT_MOD_LINEAR);
    deliver_created(params[2]);
    capture.ready(&last, 0, 0, 0);
  }
  assert(encoder.encode(*capture.current_frame) == 0);
  assert(cpu_uploads == int(!alt_advertised || alt_import_fails));
}

void test_consumer_default_retry(dmabuf_t &capture, zwlr_screencopy_frame_v1 &first, bool persistent) {
  capture.egl_consumer = platf::mem_type_e::vaapi;
  legacy.modifier = tiled;
  importable_modifier = tiled;
  egl_converter_t egl;
  encode_fixture_t encoder;
  start(capture, first);
  deliver_created(params[0]);
  capture.ready(&first, 0, 0, 0);
  assert(submitted.fd == legacy.fd && egl.convert(*capture.current_frame) == 0);
  const auto first_signal = capture.current_frame->linear_retry;
  const auto queued = *capture.current_frame;
  egl.rgb_import.fail_tiled = true;
  assert(egl.convert(*capture.current_frame) == 0 && first_signal->failed_consumer.load());

  zwlr_screencopy_frame_v1 retry {&capture};
  start(capture, retry);
  assert(submitted.fd == legacy.fd && submitted.modifier == tiled);
  deliver_created(params[1]);
  capture.ready(&retry, 0, 0, 0);
  assert(capture.current_frame->linear_retry != first_signal);
  assert(encoder.encode(queued) == 1 && first_signal->failed_consumer.load());

  egl.rgb_import.fail_tiled = persistent;
  assert(egl.convert(*capture.current_frame) == 0 && egl.converted_frame.repeats_previous == persistent);
  if (persistent) {
    zwlr_screencopy_frame_v1 alternate {&capture};
    start(capture, alternate);
    assert(submitted.modifier == tiled_alt && alt_attempts == 1);
    deliver_created(params[2]);
    capture.ready(&alternate, 0, 0, 0);
    assert(egl.convert(*capture.current_frame) == 0 && !egl.converted_frame.repeats_previous);
  }
  assert(encoder.encode(*capture.current_frame) == 0 && cpu_uploads == 0);
}

void test_no_default(dmabuf_t &capture, zwlr_screencopy_frame_v1 &first, std::string_view scenario) {
  legacy.fd = -1;
  importable_modifier = tiled;
  tile_import_fails = scenario != "no-default-success";
  alt_allocation_fails = scenario == "no-default-alt-unallocatable";
  encode_fixture_t encoder;
  start(capture, first);
  assert(submitted.modifier == tiled);
  deliver_created(params[0]);
  capture.ready(&first, 0, 0, 0);
  if (!alt_advertised) {
    assert(encoder.encode(*capture.current_frame) == (tile_import_fails ? -1 : 0));
    assert(!capture.current_frame->layout_retry_allowed && submissions == 1);
    return;
  }
  assert(encoder.encode(*capture.current_frame) == 1);
  zwlr_screencopy_frame_v1 second {&capture};
  wl_output output {&second};
  wlr_t grab {capture, capture.capture, &output};
  grab.display.next_event = [&] {
    start(capture, second);
    if (!alt_allocation_fails) {
      assert(submitted.modifier == tiled_alt);
      deliver_created(params[1]);
      capture.ready(&second, 0, 0, 0);
    }
    return true;
  };
  std::shared_ptr<platf::img_t> image;
  assert(grab.snapshot(0, image, 1s, false) == (alt_allocation_fails ? platf::capture_e::error : platf::capture_e::ok));
  if (!alt_allocation_fails) assert(encoder.encode(*capture.current_frame) == 0);
  assert(tiled_attempts == 1 && alt_attempts == 1);
}

auto capture_one(dmabuf_t &capture) {
  const int submission = submissions;
  zwlr_screencopy_frame_v1 frame {&capture};
  start(capture, frame);
  assert(submissions == submission + 1);
  deliver_created(params[submission]);
  capture.ready(&frame, 0, 0, 0);
  return *capture.current_frame;
}

platf::capture_e allocation_failure(dmabuf_t &capture, bool export_failure = false) {
  fail_default = !export_failure;
  if (export_failure) legacy.fd = -1;
  fail_allocation = alt_allocation_fails = true;
  tiled_bo.fd = -1;
  zwlr_screencopy_frame_v1 frame {&capture};
  wl_output output {&frame};
  wlr_t grab {capture, capture.capture, &output};
  grab.display.next_event = [&] {
    start(capture, frame);
    assert(frame.destroyed);
    return true;
  };
  std::shared_ptr<platf::img_t> image;
  return grab.snapshot(0, image, 1s, false);
}

void test_peer_lifetime(dmabuf_t &capture, std::string_view scenario) {
  capture.egl_consumer = platf::mem_type_e::vaapi;
  legacy.modifier = tiled;
  importable_modifier = tiled;
  encode_fixture_t pyro;
  egl_converter_t survivor;
  std::optional<egl_converter_t> peer {std::in_place};
  const auto first = capture_one(capture);
  assert(first.sd.fds[0] == legacy.fd && pyro.encode(first) == 0 && survivor.convert(first) == 0);
  const bool proven = scenario.starts_with("peer-proven");
  if (proven) assert(peer->convert(first) == 0);
  peer->rgb_import.fail_tiled = true;
  auto failed = capture_one(capture);
  const bool compositor = scenario == "peer-compositor";
  if (compositor) {
    // Both compositor attempts fail before the queued consumer reports back.
    zwlr_screencopy_frame_v1 frame {&capture};
    start(capture, frame);
    deliver_failed(params[2]);
    deliver_failed(params[3]);
    assert(submitted.modifier == DRM_FORMAT_MOD_LINEAR);
    deliver_created(params[4]);
    capture.ready(&frame, 0, 0, 0);
  }
  assert(peer->convert(failed) == 0 && peer->converted_frame.repeats_previous);
  if (proven) {
    failed = capture_one(capture);
    assert(failed.sd.modifier == tiled && pyro.encode(failed) == 0);
    assert(peer->convert(failed) == 0 && peer->converted_frame.repeats_previous);
  }
  if (scenario.starts_with("peer-miss")) {
    assert(allocation_failure(capture, scenario.ends_with("export")) == platf::capture_e::timeout);
    if (scenario.ends_with("twice")) {
      assert(allocation_failure(capture) == platf::capture_e::error);
      return;
    }
    legacy.fd = 11;
    fail_default = fail_allocation = false;
  }
  const bool stays = scenario.ends_with("stays") || scenario.starts_with("peer-miss");
  if (scenario == "peer-retired") peer.reset();
  if (peer) {
    const auto replacement = capture_one(capture);
    assert(replacement.sd.modifier == DRM_FORMAT_MOD_LINEAR);
    if (scenario == "peer-after-switch") {
      assert(peer->convert(replacement) == 0 && !peer->converted_frame.repeats_previous);
      assert(pyro.encode(replacement) == 0);
    }
    if (!stays) peer.reset();
  }
  const int before = cpu_uploads;
  for (int i = 0; i < 16; ++i) {
    const auto frame = capture_one(capture);
    assert(pyro.encode(failed) == 1 && pyro.encode(frame) == 0);
    assert(survivor.convert(frame) == 0 && !survivor.converted_frame.repeats_previous);
    if (peer) assert(peer->convert(frame) == 0 && !peer->converted_frame.repeats_previous);
    assert(frame.sd.modifier == ((stays || compositor) ? DRM_FORMAT_MOD_LINEAR : tiled));
  }
  assert(cpu_uploads - before == ((stays || compositor) ? 16 : 0));
  assert(allocation_failure(capture) == platf::capture_e::reinit);
}

void test_pinned_export(dmabuf_t &capture, std::string_view scenario) {
  one_buffer = true;
  if (scenario.starts_with("pinned-tile")) legacy.modifier = tiled;
  if (scenario != "pinned-tile") capacity_errno = 0;
  std::optional<encode_fixture_t> pyro {std::in_place};
  auto image = std::make_shared<dmabuf_t::frame_data_t>(capture_one(capture));
  assert(image->sd.fds[0] == legacy.fd && pyro->encode(*image) == 1 && pyro->encoder.snapshots == 1);
  // The pool and last_img share one export. The snapshot cache can pin a
  // separate duplicate. Neither is owned by the capture allocation anymore.
  capture.current_frame->sd.fds[0] = -1;
  auto last_img = image;
  auto queued = image;
  struct { decltype(queued) *images; } capture_ctxs[] {{&queued}};
  auto snapshot = std::make_shared<int>(legacy.fd);
  pooled_export = image;
  snapshot_export = snapshot;
  zwlr_screencopy_frame_v1 missed {&capture};
  wl_output output {&missed};
  wlr_t grab {capture, capture.capture, &output};
  grab.display.next_event = [&] { start(capture, missed); return true; };
  std::shared_ptr<platf::img_t> out;
  assert(grab.snapshot(0, out, 1s, false) == platf::capture_e::reinit);
  assert(missed.destroyed && submissions == 1 && legacy_closes == 0);
  image.reset();
  assert(!pooled_export.expired());
  last_img.reset();
  snapshot.reset();
  pyro.reset();
  assert(!pooled_export.expired() && snapshot_export.expired());
  auto *disp = &grab;
  wlr_t *display_wp = nullptr;
  struct { bool pending = true; void reset() { pending = false; } } reinit_event;
  do {
    @RESUME@
  } while (false);
  assert(display_wp == disp && !reinit_event.pending && pooled_export.expired());
  if (scenario == "pinned-persistent") {
    assert(allocation_failure(capture) == platf::capture_e::error && submissions == 1);
    assert(!grab.commit_pending_capture_metadata());
    return;
  }
  pyro.emplace();
  for (int i = 0; i < 3; ++i) {
    const auto frame = capture_one(capture);
    assert(frame.sd.modifier == DRM_FORMAT_MOD_LINEAR && pyro->encode(frame) == 0);
    assert(!grab.commit_pending_capture_metadata());
  }
  assert(pyro->encoder.snapshots == 0 && cpu_uploads == 0 && submissions == 4);
}

void test_implicit_offset(dmabuf_t &capture, std::string_view scenario) {
  legacy_offset = scenario == "offset-zero" ? 0 : 4096;
  one_buffer = scenario == "offset-reacquired";
  fail_allocation = true;
  const auto frame = capture_one(capture);
  assert(legacy_attempts == 1 + one_buffer && frame.sd.modifier == implicit && submitted.modifier == implicit);
  assert(frame.sd.offsets[0] == legacy_offset && submitted.offset == legacy_offset);
}

void test_switch_miss(dmabuf_t &capture, std::string_view scenario) {
  capture.egl_consumer = platf::mem_type_e::vaapi;
  legacy.modifier = DRM_FORMAT_MOD_LINEAR;
  importable_modifier = tiled;
  encode_fixture_t pyro;
  egl_converter_t egl;
  egl.rgb_import.fail_tiled = true;
  const auto tile = capture_one(capture);
  assert(tile.sd.modifier == tiled && pyro.encode(tile) == 0);
  const bool inflight = scenario == "switch-inflight";
  zwlr_screencopy_frame_v1 queued {&capture};
  if (inflight) {
    start(capture, queued);
    deliver_created(params[1]);
  }
  assert(egl.convert(tile) == 0 && egl.converted_frame.repeats_previous);
  if (inflight) {
    capture.ready(&queued, 0, 0, 0);
    assert(pyro.encode(*capture.current_frame) == 1);
  }

  if (scenario.starts_with("switch-pending")) {
    // Wayland has published a replacement, but neither encoder has run yet.
    const auto pending = capture_one(capture);
    assert(pending.sd.modifier == DRM_FORMAT_MOD_LINEAR && pyro.encode(tile) == 1);
    if (scenario == "switch-pending-confirmed") {
      assert(egl.convert(pending) == 0 && !egl.converted_frame.repeats_previous);
      assert(allocation_failure(capture) == platf::capture_e::reinit);
      return;
    }
    assert(allocation_failure(capture, scenario == "switch-pending-export") == platf::capture_e::timeout);
    legacy.fd = 11;
    fail_default = fail_allocation = false;
    const auto next = capture_one(capture);
    assert(next.sd.modifier == DRM_FORMAT_MOD_LINEAR && tiled_attempts == 1);
    if (scenario == "switch-pending-twice") {
      assert(allocation_failure(capture) == platf::capture_e::error);
      return;
    }
    assert(egl.convert(pending) == 0 && !egl.converted_frame.repeats_previous);
    assert(pyro.encode(pending) == 0 && pyro.encode(next) == 0);
    assert(allocation_failure(capture) == platf::capture_e::reinit);
    return;
  }
  assert(allocation_failure(capture, scenario == "switch-export") == platf::capture_e::timeout);
  assert(submissions == 1 + inflight && tiled_attempts == submissions && pyro.encode(tile) == 1);
  if (scenario == "switch-persistent") {
    assert(allocation_failure(capture) == platf::capture_e::error);
    assert(submissions == 1 && tiled_attempts == 1);
    return;
  }
  legacy.fd = 11;
  fail_default = fail_allocation = false;
  const auto replacement = capture_one(capture);
  assert(replacement.sd.modifier == DRM_FORMAT_MOD_LINEAR && tiled_attempts == 1 + inflight);
  assert(egl.convert(replacement) == 0 && !egl.converted_frame.repeats_previous);
  assert(pyro.encode(replacement) == 0 && cpu_uploads == 1);
  assert(allocation_failure(capture) == platf::capture_e::reinit);
}

void test_rejected_default(dmabuf_t &capture, bool limited) {
  legacy.modifier = DRM_FORMAT_MOD_LINEAR;
  one_buffer = limited;
  imports_both = linear_import_fails = cpu_fails = true;
  encode_fixture_t pyro;
  const auto first = capture_one(capture);
  assert(first.sd.fds[0] == legacy.fd && pyro.encode(first) == 1);
  assert(pyro.encoder.snapshots == 1 && cpu_uploads == 1);
  const auto retry = capture_one(capture);
  assert(retry.sd.modifier == tiled && pyro.encode(retry) == 0);
  assert(legacy_closes == 1 && pyro.encoder.snapshots == 1 && cpu_uploads == 1);
}

void test_capacity_rejection(dmabuf_t &capture, std::string_view scenario) {
  announce_modifier(capture.capture, ab24, implicit);
  one_buffer = true;
  if (scenario.ends_with("-tile")) legacy.modifier = tiled;
  else capacity_errno = 0;
  const bool timeout = scenario.starts_with("slot-timeout");
  const bool once = scenario == "slot-timeout-once";
  const bool copy = scenario.ends_with("-copy");
  const int misses = timeout && !once ? 2 : 1;
  zwlr_screencopy_frame_v1 frame {&capture};
  for (int i = 0; i < misses; ++i) {
    frame = {&capture};
    start(capture, frame);
    assert(submitted.modifier == legacy.modifier && submissions == i + 1);
    if (copy) deliver_created(params[i]);
    if (timeout) {
      capture.abandon_frame();
      assert(frame.destroyed);
    } else if (copy) {
      capture.failed(&frame);
      assert(frame.destroyed && capture.status == dmabuf_t::RETRY);
    } else {
      deliver_failed(params[i]);
      assert(!frame.destroyed && capture.status == dmabuf_t::WAITING);
    }
  }
  if (frame.destroyed) {
    frame = {&capture};
    start(capture, frame);
  }
  assert(submissions == misses + 1 && submitted.modifier == (once ? implicit : DRM_FORMAT_MOD_LINEAR));
  for (int i = 0; i < misses; ++i) {
    if (timeout && !copy) deliver_created(params[i]);
    assert(params[i].destroyed && params[i].buffer.copies == copy);
    assert(params[i].buffer.destroys == (timeout || copy));
  }
  assert(capture.abandoned_params.empty() && capture.pending_params == &params[misses]);
  deliver_created(params[misses]);
  capture.ready(&frame, 0, 0, 0);
  snapshot_succeeds = once;
  encode_fixture_t pyro;
  assert(pyro.encode(*capture.current_frame) == 0 && pyro.encoder.snapshots == int(once));
  assert(legacy_closes == !once && cpu_uploads == 0);
}

void test_aux_planes(dmabuf_t &capture, std::string_view scenario) {
  aux_on_reacquire = scenario == "aux-reacquired";
  if (!aux_on_reacquire) {
    legacy.modifier = tiled;
    legacy.planes = 2;
  }
  if (scenario == "aux-no-events") capture.capture.dmabuf_modifiers.clear();
  one_buffer = scenario == "aux-limited" || aux_on_reacquire;
  fail_allocation = scenario == "aux-unavailable" || aux_on_reacquire;
  zwlr_screencopy_frame_v1 frame {&capture};
  start(capture, frame);
  if (fail_allocation || scenario == "aux-no-events") {
    assert(!submissions && frame.destroyed && capture.status == dmabuf_t::REINIT);
    assert(!capture.current_bo && !capture.pending_params && capture.next.sd.fds[0] < 0);
    assert(legacy_attempts == 1 + aux_on_reacquire);
  } else {
    assert(submissions == 1 && submitted.modifier == DRM_FORMAT_MOD_LINEAR && linear_attempts == 1);
    deliver_created(params[0]);
    capture.ready(&frame, 0, 0, 0);
    assert(!capture.current_frame->layout_retry_allowed);
    expect_direct_import(capture.current_frame->sd, linear.fd);
  }
  assert(legacy_destroys == legacy_attempts && !default_exported);
}

void test_capacity_retry(dmabuf_t &capture, std::string_view scenario) {
  one_buffer = true;
  if (scenario.starts_with("capacity-tile")) legacy.modifier = tiled;
  if (!scenario.starts_with("capacity-tile") || scenario == "capacity-tile-no-errno") capacity_errno = 0;
  snapshot_succeeds = scenario.ends_with("-snapshot");
  fail_allocation = scenario.ends_with("-unavailable");
  encode_fixture_t pyro;
  const auto first = capture_one(capture);
  assert(first.sd.modifier == legacy.modifier && linear_attempts == 1 && legacy_closes == 0);
  if (scenario.ends_with("-queued")) {
    // Export fails on a second frame before the first snapshot fails.
    one_buffer = false;
    linear.fd = -1;
    const auto queued = capture_one(capture);
    assert(queued.sd.modifier == legacy.modifier && !queued.layout_retry_allowed);
    assert(pyro.encode(first) == 1 && pyro.encode(queued) == 1 && pyro.encoder.snapshots == 1);
    linear.fd = 12;
    one_buffer = true;
    assert(pyro.encode(capture_one(capture)) == 0 && submitted.modifier == DRM_FORMAT_MOD_LINEAR);
    return;
  }
  assert(pyro.encode(first) == (snapshot_succeeds ? 0 : 1) && pyro.encoder.snapshots == 1);
  if (snapshot_succeeds) return;

  const auto retry = capture_one(capture);
  assert(pyro.encode(first) == 1 && pyro.encoder.snapshots == 1);
  assert(retry.sd.modifier == (fail_allocation ? legacy.modifier : DRM_FORMAT_MOD_LINEAR));
  assert(pyro.encode(retry) == (fail_allocation ? -1 : 0));
  assert(legacy_closes == 1 && submissions == 2 && cpu_uploads == 0);
}

void test_one_buffer(dmabuf_t &capture, bool unavailable) {
  one_buffer = true;
  fail_allocation = snapshot_succeeds = unavailable;
  const auto frame = capture_one(capture);
  assert(frame.sd.modifier == (unavailable ? implicit : DRM_FORMAT_MOD_LINEAR));
  assert(linear_attempts == 2 && legacy_closes == 1 && legacy_attempts == (unavailable ? 2 : 1));
  encode_fixture_t pyro;
  assert(pyro.encode(frame) == 0 && pyro.encoder.snapshots == int(unavailable));
}

void test_external_tile(dmabuf_t &capture, std::string_view scenario) {
  capture.egl_consumer = platf::mem_type_e::vaapi;
  importable_modifier = tiled;
  egl_tiled_external = true;
  encode_fixture_t pyro;
  egl_converter_t egl;
  if (scenario == "gbm-external-alternative") {
    // With no default, the external-only tile is the only remaining retry.
    fail_default = alt_advertised = alt_import_fails = true;
    announce_modifier(capture.capture, ab24, tiled_alt);
    const auto direct = capture_one(capture);
    assert(direct.sd.modifier == tiled_alt && pyro.encode(direct) == 1);
  }
  const auto tile = capture_one(capture);
  assert(tile.sd.modifier == tiled && pyro.encode(tile) == 0);
  const bool failed = scenario == "gbm-external-failed";
  egl.rgb_import.fail_tiled = failed;
  assert(egl.convert(tile) == 0 && egl.converted_frame.repeats_previous == failed);
  assert(egl.rgb_import.external_copies == 1 && cpu_uploads == 0);
  if (failed) {
    implicit_snapshot_succeeds = true;
    const auto fallback = capture_one(capture);
    assert(fallback.sd.modifier == implicit && tiled_attempts == 1);
    assert(pyro.encode(fallback) == 0 && pyro.encoder.snapshots == 1);
    assert(egl.convert(fallback) == 0 && !egl.converted_frame.repeats_previous);
  }
}

void test_allocation_during_retry(dmabuf_t &capture) {
  capture.egl_consumer = platf::mem_type_e::vaapi;
  legacy.modifier = tiled;
  importable_modifier = tiled;
  encode_fixture_t pyro;
  egl_converter_t egl;
  const auto first = capture_one(capture);
  assert(first.sd.fds[0] == legacy.fd && pyro.encode(first) == 0 && egl.convert(first) == 0);
  egl.rgb_import.fail_tiled = true;
  const auto next = capture_one(capture);
  assert(pyro.encode(next) == 0 && egl.convert(next) == 0 && egl.converted_frame.repeats_previous);
  assert(allocation_failure(capture) == platf::capture_e::reinit);
}

void test_timeouts(dmabuf_t &capture, std::string_view scenario) {
  const bool params_late = scenario.starts_with("params-timeout-");
  const bool once = scenario == "params-timeout-once";
  const bool persistent = !once && !scenario.ends_with("-transient");
  legacy.modifier = DRM_FORMAT_MOD_LINEAR;
  importable_modifier = tiled;
  encode_fixture_t pyro;
  for (int i = 0; i < 5; ++i) {
    zwlr_screencopy_frame_v1 frame {&capture};
    wl_output output {&frame};
    wlr_t grab {capture, capture.capture, &output};
    const bool late_tile = persistent || (once ? i == 0 : i % 2 == 0);
    const bool fallback = persistent && i >= 2;
    const bool pending = params_late && late_tile && !fallback;
    grab.display.next_event = [&] {
      if (submissions == i) {
        start(capture, frame);
        if (!params_late || !late_tile || submitted.modifier != tiled) deliver_created(params[i]);
        return true;
      }
      if (submitted.modifier == tiled && late_tile) return false;
      capture.ready(&frame, 0, 0, 0);
      return true;
    };
    std::shared_ptr<platf::img_t> image;
    const auto status = grab.snapshot(0, image, 1s, false);
    assert(frame.destroyed && submitted.modifier == (fallback ? DRM_FORMAT_MOD_LINEAR : tiled));
    const bool failed = pending && scenario == "params-timeout-failed";
    if (pending) {
      assert(!params[i].destroyed && capture.abandoned_params.size() == 1);
      if (failed) deliver_failed(params[i]);
      else deliver_created(params[i]);
    }
    assert(params[i].destroyed && capture.abandoned_params.empty());
    assert(params[i].buffer.copies == !pending && params[i].buffer.destroys == !failed);
    if (fallback || !late_tile) {
      assert(status == platf::capture_e::ok && pyro.encode(*capture.current_frame) == 0);
    } else {
      assert(status == platf::capture_e::timeout && capture.get_next_frame()->sd.fds[0] == -1);
    }
  }
  assert(cpu_uploads == (persistent ? 3 : 0));
}

void test_subscriber_departure(dmabuf_t &capture, bool retire) {
  capture.egl_consumer = platf::mem_type_e::vaapi;
  legacy.modifier = tiled;
  importable_modifier = tiled;
  encode_fixture_t pyro;
  egl_converter_t peer;
  std::optional<egl_converter_t> original {std::in_place};
  const auto first = capture_one(capture);
  assert(original->convert(first) == 0 && peer.convert(first) == 0 && pyro.encode(first) == 0);
  original->rgb_import.fail_tiled = true;
  assert(original->convert(capture_one(capture)) == 0 && original->converted_frame.repeats_previous);
  if (retire) original.reset();
  for (int i = 0; i < 8; ++i) {
    const auto frame = capture_one(capture);
    assert(frame.sd.modifier == tiled && pyro.encode(frame) == 0);
    assert(peer.convert(frame) == 0 && !peer.converted_frame.repeats_previous);
    if (original) {
      original->rgb_import.fail_tiled = false;
      assert(original->convert(frame) == 0 && !original->converted_frame.repeats_previous);
    }
  }
  assert(allocation_failure(capture) == platf::capture_e::reinit);
}

void test_inflight_recovery(dmabuf_t &capture, std::string_view scenario) {
  importable_modifier = tiled;
  encode_fixture_t pyro;
  egl_converter_t egl;
  if (scenario == "inflight-old") {
    // An older linear frame and a replacement share the same layout signal.
    capture.egl_consumer = platf::mem_type_e::vaapi;
    imports_both = true;
    importable_modifier = DRM_FORMAT_MOD_LINEAR;
    const auto queued = capture_one(capture);
    legacy.modifier = tiled;
    legacy.fd = 13;
    tile_import_fails = true;
    assert(pyro.encode(capture_one(capture)) == 1);
    const auto replacement = capture_one(capture);
    assert(replacement.sd.modifier == DRM_FORMAT_MOD_LINEAR && queued.linear_retry == replacement.linear_retry);
    assert(egl.convert(queued) == 0 && !egl.converted_frame.repeats_previous);
    assert(allocation_failure(capture) == platf::capture_e::error);
    return;
  }

  const auto first = capture_one(capture);
  assert(first.sd.modifier == tiled);
  tile_import_fails = true;
  tiled_bo.fd = -1;
  fail_allocation = implicit_snapshot_succeeds = scenario == "inflight-implicit";
  const bool lag = scenario == "inflight-lag";
  if (lag) assert(pyro.encode(first) == 1);
  zwlr_screencopy_frame_v1 next {&capture};
  start(capture, next);
  assert(submitted.modifier == (fail_allocation ? implicit : DRM_FORMAT_MOD_LINEAR));
  deliver_created(params[1]);
  if (!lag) assert(pyro.encode(first) == 1);
  capture.ready(&next, 0, 0, 0);
  const auto replacement = *capture.current_frame;
  if (lag) {
    // Publish another layout before the linear replacement finishes importing.
    fail_allocation = true;
    assert(capture_one(capture).sd.modifier == implicit);
  }
  assert(pyro.encode(replacement) == 0);
  if (scenario == "inflight-next") assert(capture_one(capture).sd.modifier == DRM_FORMAT_MOD_LINEAR);
  assert(allocation_failure(capture) == platf::capture_e::reinit);
}

void test_explicit_retry(dmabuf_t &capture, bool persistent) {
  capture.egl_consumer = platf::mem_type_e::vaapi;
  importable_modifier = tiled;
  implicit_snapshot_succeeds = true;
  encode_fixture_t pyro;
  egl_converter_t egl;
  const auto first = capture_one(capture);
  assert(first.sd.fds[0] == tiled_bo.fd && pyro.encode(first) == 0 && egl.convert(first) == 0);
  egl.rgb_import.fail_tiled = true;
  const auto failed = capture_one(capture);
  const auto queued = capture_one(capture);
  assert(egl.convert(failed) == 0 && egl.converted_frame.repeats_previous);
  egl.rgb_import.fail_tiled = persistent;
  const int before_retry = tiled_attempts;
  const auto retry = capture_one(capture);
  assert(retry.linear_retry != failed.linear_retry && pyro.encode(queued) == 1);
  assert(pyro.encode(retry) == 0 && egl.convert(retry) == 0);
  if (persistent) {
    // PyroWave succeeded on the retry, but EGL never confirmed it.
    assert(retry.sd.modifier == tiled && egl.converted_frame.repeats_previous);
    const auto fallback = capture_one(capture);
    assert(fallback.sd.modifier == DRM_FORMAT_MOD_LINEAR && pyro.encode(fallback) == 0);
    assert(egl.convert(fallback) == 0 && !egl.converted_frame.repeats_previous && cpu_uploads == 1);
    return;
  }
  assert(!egl.converted_frame.repeats_previous);
  for (int i = 1; i < 20; ++i) {
    const auto frame = capture_one(capture);
    assert(pyro.encode(frame) == 0 && egl.convert(frame) == 0 && !egl.converted_frame.repeats_previous);
  }
  assert(cpu_uploads == 0 && pyro.encoder.snapshots == 0 && linear_attempts == 0);
  assert(retry.sd.modifier == tiled && tiled_attempts == before_retry + 20);
}

void test_only_layout_retry(dmabuf_t &capture) {
  fail_default = true;
  importable_modifier = tiled;
  encode_fixture_t pyro;
  assert(pyro.encode(capture_one(capture)) == 0);
  tile_import_fails = true;
  assert(pyro.encode(capture_one(capture)) == 1);
  const auto retry = capture_one(capture);
  assert(retry.sd.modifier == tiled && !retry.layout_retry_allowed);
  assert(pyro.encode(retry) == -1 && tiled_attempts == 3);
}

void test_later_allocation_failure(dmabuf_t &capture, std::string_view scenario) {
  legacy.modifier = scenario == "after-alt" || scenario == "after-fallback" ? implicit : tiled;
  importable_modifier = tiled;
  implicit_snapshot_succeeds = scenario == "after-fallback";
  egl_converter_t egl;
  encode_fixture_t pyro;
  auto original = capture_one(capture);
  if (scenario == "after-alt" || scenario == "after-fallback") {
    tile_import_fails = true;
    assert(pyro.encode(original) == 1);
  } else {
    assert(egl.convert(original) == 0);
    if (scenario == "after-retry") {
      egl.rgb_import.fail_tiled = true;
      assert(egl.convert(original) == 0 && egl.converted_frame.repeats_previous);
      egl.rgb_import.fail_tiled = false;
    }
  }
  const auto recovered_modifier = scenario == "after-alt" ? tiled_alt :
                                 scenario == "after-fallback" ? implicit : tiled;
  for (int i = 0; i < 5; ++i) {
    const auto frame = capture_one(capture);
    assert(pyro.encode(frame) == 0);
    if (scenario != "after-fallback") {
      assert(egl.convert(frame) == 0 && !egl.converted_frame.repeats_previous);
    }
    assert(submitted.modifier == recovered_modifier);
  }
  fail_default = true;
  alt_allocation_fails = true;
  tiled_bo.fd = -1;
  zwlr_screencopy_frame_v1 failed {&capture};
  start(capture, failed);
  assert(capture.status == dmabuf_t::REINIT);
}

void test_old_success_does_not_complete_recovery(dmabuf_t &capture) {
  importable_modifier = tiled;
  legacy.modifier = tiled;
  // No working plain allocation initially, so the alternate is selected.
  fail_default = true;
  tiled_bo.fd = -1;
  encode_fixture_t pyro;
  assert(pyro.encode(capture_one(capture)) == 0 && submitted.modifier == tiled_alt);

  fail_default = false;
  legacy.fd = 13;
  const auto default_frame = capture_one(capture);
  assert(submitted.fd == legacy.fd && submitted.modifier == tiled);
  tile_import_fails = true;
  assert(pyro.encode(default_frame) == 1);
  assert(capture_one(capture).sd.modifier == tiled_alt);

  fail_default = true;
  alt_allocation_fails = true;
  zwlr_screencopy_frame_v1 failed {&capture};
  start(capture, failed);
  assert(capture.status == dmabuf_t::ERROR);
}

void test_queued_failure_visibility(dmabuf_t &capture, std::string_view scenario) {
  importable_modifier = tiled;
  auto first = capture_one(capture);
  fail_default = true;
  auto queued = capture_one(capture);
  tile_import_fails = scenario != "queued-success";
  implicit_snapshot_succeeds = true;
  encode_fixture_t encoder;
  if (scenario == "queued-success") {
    assert(encoder.encode(first) == 0 && encoder.encode(queued) == 0);
    return;
  }
  if (scenario == "queued-terminal") {
    assert(encoder.encode(queued) == -1 && !first.linear_retry->failed_consumer.load());
    return;
  }
  assert(encoder.encode(first) == 1);
  assert(encoder.encode(queued) == 1 && encoder.encoder.snapshots == 1);
  assert(first.linear_retry == queued.linear_retry && !queued.layout_retry_allowed);
  fail_default = false;
  auto replacement = capture_one(capture);
  assert(submitted.modifier == implicit && encoder.encode(replacement) == 0);
}

void test_rearm_default_retry(dmabuf_t &capture, bool peer_only) {
  legacy.modifier = tiled;
  importable_modifier = tiled;
  egl_converter_t egl;
  encode_fixture_t pyro;
  auto frame = capture_one(capture);
  assert(egl.convert(frame) == 0 && pyro.encode(frame) == 0);
  for (int failure = 0; failure < 2; ++failure) {
    egl.rgb_import.fail_tiled = true;
    assert(egl.convert(frame) == 0 && egl.converted_frame.repeats_previous);
    const auto failed_signal = frame.linear_retry;
    frame = capture_one(capture);
    if (peer_only && failure == 1) {
      assert(submitted.modifier == tiled_alt && egl.convert(frame) == 0);
      return;
    }
    assert(submitted.fd == legacy.fd && submitted.modifier == tiled);
    assert(frame.linear_retry != failed_signal && pyro.encode(frame) == 0);
    if (!peer_only) {
      egl.rgb_import.fail_tiled = false;
      for (int i = 0; i < 63 && failure == 0; ++i) {
        assert(egl.convert(frame) == 0 && !egl.converted_frame.repeats_previous);
        frame = capture_one(capture);
        assert(submitted.modifier == tiled && pyro.encode(frame) == 0);
      }
    }
  }
  assert(egl.convert(frame) == 0 && !egl.converted_frame.repeats_previous && cpu_uploads == 0);
}

void test_egl_only_after_mixed_capture(dmabuf_t &mixed, zwlr_screencopy_frame_v1 &first) {
  legacy.modifier = tiled;
  mixed.egl_consumer = platf::mem_type_e::vaapi;
  egl_linear = false;
  cpu_fails = true;
  start(mixed, first);
  assert(submitted.modifier == DRM_FORMAT_MOD_LINEAR);
  deliver_created(params[0]);
  mixed.ready(&first, 0, 0, 0);
  assert(encode_fixture_t {}.encode(*mixed.current_frame) == 0);

  // The replacement has no PyroWave modifier negotiation.
  dmabuf_t egl_only;
  zwlr_screencopy_frame_v1 next {&egl_only};
  start(egl_only, next);
  assert(submitted.fd == legacy.fd && submitted.modifier == tiled && linear_attempts == 1 && tiled_attempts == 0);
  deliver_created(params[1]);
  egl_only.ready(&next, 0, 0, 0);
  egl_converter_t egl;
  assert(egl.convert(*egl_only.current_frame) == 0 && !egl.converted_frame.repeats_previous);
}

void test_rejected_modifier(dmabuf_t &capture, zwlr_screencopy_frame_v1 &frame, std::string_view scenario) {
  const bool reject_linear = scenario == "implicit-linear-rejected";
  const bool copy_rejected = scenario == "implicit-tile-copy-rejected";
  imports_both = reject_linear;
  if (!reject_linear) importable_modifier = tiled;

  start(capture, frame);
  assert(submitted.modifier == (reject_linear ? DRM_FORMAT_MOD_LINEAR : tiled));
  zwlr_screencopy_frame_v1 replacement {&capture};
  if (copy_rejected) {
    deliver_created(params[0]);
    capture.failed(&frame);
    assert(frame.destroyed && capture.status == dmabuf_t::RETRY);
    start(capture, replacement);
  } else {
    deliver_failed(params[0]);
    assert(!frame.destroyed && capture.status == dmabuf_t::WAITING);
  }
  assert(submissions == 2 && submitted.modifier == (reject_linear ? tiled : DRM_FORMAT_MOD_LINEAR));
  assert(linear_attempts == 1 && tiled_attempts == 1);
  deliver_created(params[1]);
  capture.ready(copy_rejected ? &replacement : &frame, 0, 0, 0);
  encode_fixture_t encoder;
  assert(encoder.encode(capture.next) == 0);
  assert(cpu_uploads == (reject_linear ? 0 : 1));
  assert(params[1].buffer.destroys == 1);
}

void test_shared_modifier(dmabuf_t &capture, zwlr_screencopy_frame_v1 &frame, std::string_view scenario) {
  if (scenario == "implicit-linear-allocation-fails" || scenario == "implicit-unfilterable-linear") {
    imports_both = true;
    fail_allocation = scenario == "implicit-linear-allocation-fails";
    if (!fail_allocation) unfilterable_modifier = DRM_FORMAT_MOD_LINEAR;
  } else {
    importable_modifier = tiled;
  }
  if (scenario == "implicit-tile-wrong-modifier") tiled_bo.modifier = implicit;
  if (scenario == "implicit-tile-multiplane") tiled_bo.planes = 2;
  if (scenario == "implicit-tile-export-fails") tiled_bo.fd = -1;

  start(capture, frame);
  assert(submissions == 1 && legacy_attempts == 1 && tiled_attempts == 1);
  const auto &sd = capture.next.sd;
  if (scenario == "implicit-tile-only" || scenario == "implicit-linear-not-importable" ||
      scenario == "implicit-linear-allocation-fails" || scenario == "implicit-tile-copy-rejected" ||
      scenario == "implicit-unfilterable-linear") {
    assert(linear_attempts == (scenario == "implicit-linear-allocation-fails" ? 1 : 0));
    assert(sd.modifier == tiled && submitted.modifier == tiled);
    assert(sd.offsets[0] == 4096 && submitted.offset == 4096);
    assert(sd.fds[0] == 13 && sd.fds[1] == -1 && submitted.fd == 13 && legacy_closes == 1);
    expect_direct_import(sd, 13);
    if (scenario == "implicit-tile-copy-rejected") {
      deliver_created(params[0]);
      assert(copies == 1);
      capture.failed(&frame);
      assert(capture.status == dmabuf_t::RETRY && params[0].buffer.destroys == 1);
      zwlr_screencopy_frame_v1 retry {&capture};
      start(capture, retry);
      assert(submissions == 2 && tiled_attempts == 1 && sd.modifier == implicit && sd.fds[0] == 11);
    }
  } else {
    assert(linear_attempts == 0 && tiled_destroys == 1 && legacy_closes == 0);
    assert(sd.modifier == implicit && submitted.modifier == implicit);
    assert(sd.fds[0] == 11 && sd.offsets[0] == legacy_offset && submitted.offset == legacy_offset);
  }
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
  constexpr std::uint32_t other_fourcc = 0x34325258;
  const bool timeout = scenario.starts_with("timeout-");
  const bool test_rejection = scenario == "implicit-tile-copy-rejected-with-linear" ||
                              scenario == "implicit-tile-params-rejected" || scenario == "implicit-linear-rejected";
  const bool allow_linear = test_rejection || scenario == "implicit-unfilterable-linear" ||
                            scenario == "implicit-linear-allocation-fails" || scenario == "implicit-linear-not-importable" ||
                            (!scenario.starts_with("implicit-") && scenario != "tiled-offset-no-linear" &&
                             scenario != "unadvertised" && !timeout && !scenario.starts_with("no-default") && !scenario.starts_with("queued-") &&
                             !scenario.starts_with("after-") && scenario != "old-success" && (!scenario.starts_with("gbm-") ||
                             scenario == "gbm-linear-ok" || scenario == "gbm-linear-mmap-fails"));
  announce_modifier(capture.capture, allow_linear ? ab24 : other_fourcc, DRM_FORMAT_MOD_LINEAR);
  announce_modifier(capture.capture, scenario == "CompositorLinearOnly" ? other_fourcc : ab24, tiled);
  alt_advertised = scenario == "prefer-persistent" || scenario == "prefer-both-tiles-fail" || scenario == "prefer-linear-default" ||
                   scenario == "consumer-default-persistent" || scenario.starts_with("no-default-alt") || scenario == "after-alt" || scenario == "rearm-peer" || scenario == "old-success";
  if (alt_advertised) announce_modifier(capture.capture, ab24, tiled_alt);
  if (scenario.starts_with("peer-")) {
    test_peer_lifetime(capture, scenario);
    return 0;
  }
  if (scenario.starts_with("pinned-")) {
    test_pinned_export(capture, scenario);
    return 0;
  }
  if (scenario.starts_with("offset-")) {
    test_implicit_offset(capture, scenario);
    return 0;
  }
  if (scenario.starts_with("one-buffer-")) {
    test_one_buffer(capture, scenario == "one-buffer-unavailable");
    return 0;
  }
  if (scenario.starts_with("gbm-external-")) {
    test_external_tile(capture, scenario);
    return 0;
  }
  if (scenario == "allocation-during-retry") {
    test_allocation_during_retry(capture);
    return 0;
  }
  if (scenario.starts_with("switch-")) {
    test_switch_miss(capture, scenario);
    return 0;
  }
  if (scenario.starts_with("rejected-default-")) {
    test_rejected_default(capture, scenario == "rejected-default-one");
    return 0;
  }
  if (scenario.starts_with("slot-")) {
    test_capacity_rejection(capture, scenario);
    return 0;
  }
  if (scenario.starts_with("aux-")) {
    test_aux_planes(capture, scenario);
    return 0;
  }
  if (scenario.starts_with("capacity-")) {
    test_capacity_retry(capture, scenario);
    return 0;
  }
  if (scenario.starts_with("copy-timeout-") || scenario.starts_with("params-timeout-")) {
    test_timeouts(capture, scenario);
    return 0;
  }
  if (scenario == "retire" || scenario == "stay") {
    test_subscriber_departure(capture, scenario == "retire");
    return 0;
  }
  if (scenario.starts_with("inflight-")) {
    test_inflight_recovery(capture, scenario);
    return 0;
  }
  if (scenario.starts_with("explicit-")) {
    test_explicit_retry(capture, scenario == "explicit-persistent");
    return 0;
  }
  if (scenario == "old-success") {
    test_old_success_does_not_complete_recovery(capture);
    return 0;
  }
  if (scenario.starts_with("after-")) {
    test_later_allocation_failure(capture, scenario);
    return 0;
  }
  if (scenario.starts_with("queued-")) {
    test_queued_failure_visibility(capture, scenario);
    return 0;
  }
  if (scenario.starts_with("rearm-")) {
    test_rearm_default_retry(capture, scenario == "rearm-peer");
    return 0;
  }
  if (scenario.starts_with("prefer-")) {
    test_prefer_direct(capture, frame, scenario);
    return 0;
  }
  if (scenario.starts_with("consumer-default-")) {
    test_consumer_default_retry(capture, frame, scenario == "consumer-default-persistent");
    return 0;
  }
  if (scenario == "no-default-retry") {
    test_only_layout_retry(capture);
    return 0;
  }
  if (scenario.starts_with("no-default")) {
    test_no_default(capture, frame, scenario);
    return 0;
  }
  if (scenario == "egl-only-after-mixed") {
    test_egl_only_after_mixed_capture(capture, frame);
    return 0;
  }
  if (scenario.starts_with("linear-runtime-")) {
    test_linear_recovery(capture, frame, scenario);
    return 0;
  }
  if (scenario.starts_with("first-")) {
    test_first_failure(capture, frame, scenario);
    return 0;
  }
  if (scenario.starts_with("gbm-")) {
    test_gbm_recovery(capture, frame, scenario);
    return 0;
  }
  if (scenario.starts_with("shared-")) {
    test_shared_conversion(capture, frame, scenario);
    return 0;
  }
  if (scenario.starts_with("transient-")) {
    test_transient(capture, frame, scenario);
    return 0;
  }
  if (scenario.starts_with("recapture-")) {
    test_implicit_recapture(capture, frame, scenario);
    return 0;
  }
  if (scenario.starts_with("mixed-")) {
    test_mixed(capture, frame, scenario);
    return 0;
  }
  if (scenario.starts_with("default-linear-")) {
    test_default_linear(capture, frame, scenario);
    return 0;
  }
  if (test_rejection) {
    test_rejected_modifier(capture, frame, scenario == "implicit-tile-copy-rejected-with-linear" ? "implicit-tile-copy-rejected" : scenario);
    return 0;
  }
  if (scenario.starts_with("implicit-")) {
    announce_modifier(capture.capture, ab24, implicit);
    test_shared_modifier(capture, frame, scenario);
    return 0;
  }
  if (scenario == "tiled-offset-no-linear") {
    importable_modifier = tiled;
    legacy.modifier = tiled;
    legacy_offset = 4096;
    start(capture, frame);
    assert(capture.next.sd.offsets[0] == 4096 && submitted.offset == 4096);
    assert(submitted.fd == 11 && submitted.modifier == tiled && tiled_attempts == 0 && linear_attempts == 0);
    expect_direct_import(capture.next.sd, 11);
    return 0;
  }
  if (timeout) {
    test_timeout(capture, frame, scenario);
    return 0;
  }
  if (scenario == "CompositorLinearOnly" || scenario == "BothAcceptDefault") {
    imports_both = true;
    legacy.modifier = tiled;
    start(capture, frame);
    if (scenario == "CompositorLinearOnly" && submitted.modifier != DRM_FORMAT_MOD_LINEAR) {
      deliver_failed(params[0]);
    } else {
      deliver_created(params[0]);
    }
    assert(copies == 1 && capture.status == dmabuf_t::WAITING);
    const bool use_linear = scenario == "CompositorLinearOnly";
    assert(linear_attempts == (use_linear ? 1 : 0));
    assert(submitted.modifier == (use_linear ? DRM_FORMAT_MOD_LINEAR : tiled));
    expect_direct_import(capture.next.sd, use_linear ? 12 : 11);
    capture.ready(&frame, 0, 0, 0);
    assert(params[0].buffer.destroys == 1 && capture.status == dmabuf_t::READY);
    return 0;
  }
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
    assert(!capture.linear_bo_rejected && !capture.explicit_bo_rejected && capture.rejected_modifiers.empty());
    assert(copies == 0 && descriptor_destroys == 1);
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
    assert(sd.modifier == implicit && sd.fds[0] == 11 && sd.offsets[0] == legacy_offset && sd.pitches[0] == 256);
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
            for name in ("cleanup_gbm", "create_and_copy_dmabuf", "buffer_params_created", "buffer_params_failed", "failed", "ready", "cancel_frame")
        ]
        for signature in (
            "bool dmabuf_t::keep_default_bo(", "bool dmabuf_t::use_compatible_default(", "void dmabuf_t::consumer_format_t::update_recovery(", "void dmabuf_t::consumer_format_t::note_ready(", "bool dmabuf_t::finish_params(", "void dmabuf_t::abandon_frame(",
            "bool interface_t::supports_dmabuf_modifier(", "bool interface_t::supports_linear_dmabuf(",
            "std::optional<bool> dmabuf_t::probed_modifier_support(", "bool dmabuf_t::modifier_rejected(",
            "void dmabuf_t::reject_current_modifier(",
        ):
            if signature in source:
                methods.append(method(source, signature))
        for name in ("egl_modifier_support", "query_egl_modifiers"):
            signature = next(line.strip() for line in source.splitlines() if f" dmabuf_t::{name}(" in line)
            methods.append(method(source, signature))
        create = "create_and_copy_dmabuf()" if "void dmabuf_t::create_and_copy_dmabuf()" in source else "create_and_copy_dmabuf(&frame)"
        importer = (source_root / "src/platform/linux/pyrowave_core.cpp").read_text()
        methods.append(method(importer, "Vulkan::ImageHandle prepare_surface(").replace("prepare_surface(", "consumer_t::prepare_surface(", 1))
        modifier_event = method(source, ".modifier = [](").removeprefix(".modifier = ")
        methods.append(f"const auto dmabuf_modifier_event = {modifier_event};")
        grabber = (source_root / "src/platform/linux/wlgrab.cpp").read_text()
        snapshot = method(grabber, "platf::capture_e snapshot(")
        worker = method((source_root / "src/video.cpp").read_text(), "void captureThread(")
        transfer_start = grabber.index("img->wayland_layout_retry =")
        transfer = grabber[transfer_start:grabber.index("img->frame_timestamp =", transfer_start)]
        methods.append(snapshot.replace("snapshot(", "wlr_t::snapshot(", 1).replace("std::chrono::steady_clock::now()", "test_clock::now()"))
        diagnostics = (source_root / "src/platform/linux/pyrowave_import_diagnostics.h").read_text()
        sampling_helper = method(diagnostics, "inline bool supports_linear_sampling(") if "inline bool supports_linear_sampling(" in diagnostics else ""
        probe = method(importer, "void core_t::remember_capture_modifiers(")
        # Run the production probe's plane/feature gate with fake modifier data.
        probe_filter = probe.split("if (mod.drmFormatModifierPlaneCount", 1)[1].split(") {", 1)[0]
        probe_filter = "!(mod.drmFormatModifierPlaneCount" + probe_filter + ")"
        encoder = (source_root / "src/platform/linux/pyrowave_encode.cpp").read_text()
        encode_failure = method(encoder, "if (!core->encode(")
        skip_queued = "if (img->wayland_linear_retry && img->wayland_linear_retry->failed_consumer.load())"
        if "if (img->wayland_layout_retry_pending())" in encoder:
            skip_queued = "if (img->wayland_layout_retry_pending())"
        skip_queued_frame = method(encoder, skip_queued) if skip_queued in encoder else ""
        encode_success = "if (img) {\n          img->mark_wayland_layout_working("
        encode_success = encode_success + ("layout_consumer_id);" if "mark_wayland_layout_working(layout_consumer_id)" in encoder else ");")
        encode_success = method(encoder, encode_success) if encode_success in encoder else ""
        descriptor = (source_root / "src/platform/linux/graphics.h").read_text()
        retry_methods = "\n".join(
            method(descriptor, signature)
            for signature in ("bool wayland_layout_retry_pending(", "bool request_wayland_layout_retry(", "void mark_wayland_layout_working(")
            if signature in descriptor
        )
        header = (source_root / "src/platform/linux/wayland.h").read_text()
        modifier_api = header[header.index("    std::optional<bool> probed_modifier_support("):header.index("    void create_and_copy_dmabuf(")]
        egl_cache = header[header.index("    std::optional<platf::mem_type_e> egl_consumer;"):header.index("    struct consumer_layout_t")]
        method_code = "\n".join(methods).replace("->layout_retry", "->linear_retry").replace("->linear_retry_allowed", "->layout_retry_allowed")
        vaapi = (source_root / "src/platform/linux/vaapi.cpp").read_text().split("class va_vram_t:", 1)[1]
        convert = method(vaapi, "int convert(")
        start = convert.index("converted_frame = {}") if "converted_frame = {}" in convert else convert.index("if (descriptor.sequence == 0)")
        egl_convert = "int convert_frame() {" + convert[start:convert.index("sws.load_vram(")] + "return 0; }"
        if "bool wayland_layout_retry_allowed" not in descriptor:
            method_code = method_code.replace("next_frame->linear_retry.reset();", "next_frame->linear_retry.reset(); next_frame->layout_retry_allowed = false;")
            method_code = method_code.replace("next_frame->linear_retry = layout.signal;", "next_frame->linear_retry = layout.signal; next_frame->layout_retry_allowed = true;")
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        fixture = Path(tmp.name) / "fixture.cpp"
        cls.binary = Path(tmp.name) / "fixture"
        fixture.write_text(PROGRAM.replace("@METHODS@", method_code).replace("@CREATE@", create)
                           .replace("@MODIFIER_API@", modifier_api).replace("@EGL_CACHE@", egl_cache)
                           .replace("@TRACK_MIX@", method(grabber, "bool tracks_capture_codec_mix(").replace(" override", ""))
                           .replace("@RESUME@", method(worker, "if (disp->commit_pending_capture_metadata())"))
                           .replace("@COMMIT_LAYOUT@", method(grabber, "bool commit_pending_capture_metadata(").replace(" override", ""))
                           .replace("@ENCODE_SUCCESS@", encode_success)
                           .replace("@TRANSFER@", transfer.replace("->layout_retry)", "->linear_retry)"))
                           .replace("@RETRY_STATE@", method(descriptor, "struct wayland_layout_retry_t {"))
                           .replace("@CONSUMER_LAYOUT@", method(header, "struct consumer_layout_t {"))
                           .replace("@CONSUMER_FORMAT@", method(header, "struct consumer_format_t {"))
                           .replace("@SAMPLING_HELPER@", sampling_helper).replace("@PROBE_FILTER@", probe_filter)
                           .replace("@ENCODE_FAILURE@", encode_failure).replace("@SKIP_QUEUED_FRAME@", skip_queued_frame)
                           .replace("@RETRY_METHODS@", retry_methods).replace("@EGL_CONVERT@", egl_convert))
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

    def test_releases_late_buffers_across_capture_timeouts(self):
        for scenario in ("timeout-before", "timeout-after", "timeout-failed"):
            with self.subTest(scenario=scenario):
                self.exercise(scenario)

    def test_uses_linear_when_compositor_rejects_tiled_default(self):
        self.exercise("CompositorLinearOnly")

    def test_preserves_tiled_default_when_both_accept_it(self):
        self.exercise("BothAcceptDefault")

    def test_implicit_shared_tile_only(self):
        self.exercise("implicit-tile-only")

    def test_shared_tile_when_linear_cannot_provide_direct_import(self):
        for scenario in ("implicit-linear-allocation-fails", "implicit-linear-not-importable"):
            with self.subTest(scenario=scenario):
                self.exercise(scenario)

    def test_invalid_explicit_tile_preserves_implicit_fallback(self):
        for scenario in ("implicit-tile-wrong-modifier", "implicit-tile-multiplane", "implicit-tile-export-fails"):
            with self.subTest(scenario=scenario):
                self.exercise(scenario)

    def test_explicit_tiled_copy_rejection_retries_legacy(self):
        self.exercise("implicit-tile-copy-rejected")

    def test_tiled_offset_without_linear_advertised(self):
        self.exercise("tiled-offset-no-linear")

    def test_default_linear_unfilterable_tile(self):
        self.exercise("default-linear-unfilterable-tile")

    def test_implicit_unfilterable_linear(self):
        self.exercise("implicit-unfilterable-linear")

    def test_default_linear_import_fails(self):
        self.exercise("default-linear-import-fails")

    def test_default_linear_cpu_fails(self):
        self.exercise("default-linear-cpu-fails")

    def test_implicit_tile_params_rejected(self):
        self.exercise("implicit-tile-params-rejected")

    def test_implicit_tile_copy_rejected(self):
        self.exercise("implicit-tile-copy-rejected-with-linear")

    def test_implicit_linear_rejected(self):
        self.exercise("implicit-linear-rejected")

    def test_transient_no_cpu(self):
        self.exercise("transient-copy")

    def test_transient_params(self):
        self.exercise("transient-params")

    def test_persistent(self):
        self.exercise("transient-persistent")

    def test_implicit_fail(self):
        self.exercise("recapture-failed-import")

    def test_implicit_no_alloc(self):
        self.exercise("recapture-no-alloc")

    def test_implicit_snapshot_regression(self):
        self.exercise("recapture-implicit-snapshot")

    def test_implicit_direct(self):
        self.exercise("recapture-direct")

    def test_snapshot(self):
        self.exercise("recapture-snapshot")

    def test_mixed_linear_only(self):
        self.exercise("mixed-linear-only")

    def test_mixed_both(self):
        self.exercise("mixed-both")

    def test_mixed_tiled_only(self):
        self.exercise("mixed-tiled-only")

    def test_mixed_egl_external_texture_only(self):
        self.exercise("mixed-external-only")

    def test_mixed_egl_empty_modifier_list(self):
        self.exercise("mixed-no-modifiers")

    def test_first_params(self):
        self.exercise("first-params")

    def test_first_copy(self):
        self.exercise("first-copy")

    def test_first_persistent(self):
        self.exercise("first-persistent")

    def test_tile_no_linear(self):
        self.exercise("gbm-tile-only")

    def test_linear_mmap_fails(self):
        self.exercise("gbm-linear-mmap-fails")

    def test_default_is_unusable(self):
        self.exercise("gbm-default-fails")

    def test_direct_tile(self):
        self.exercise("gbm-direct-tile")

    def test_linear_upload_ok(self):
        self.exercise("gbm-linear-ok")

    def test_shared_tile(self):
        self.exercise("shared-tile")

    def test_shared_tile_mappable(self):
        self.exercise("shared-tile-mappable")

    def test_shared_linear(self):
        self.exercise("shared-linear")

    def test_mixed_runtime_fail(self):
        self.exercise("shared-runtime-fail")

    def test_mixed_tile_ok(self):
        self.exercise("shared-runtime-ok")

    def test_linear_fails(self):
        self.exercise("linear-runtime-fail")

    def test_issue882(self):
        self.exercise("linear-runtime-ok")

    def test_both_fail(self):
        self.exercise("linear-runtime-both-fail")

    def test_egl_only_after_mixed_capture(self):
        self.exercise("egl-only-after-mixed")

    def test_persistent_prefers_shared_tile(self):
        self.exercise("prefer-persistent")

    def test_cpu_only_linear_default_does_not_displace_shared_tile(self):
        self.exercise("prefer-linear-default")

    def test_single(self):
        self.exercise("prefer-single")

    def test_both_tiles_failed(self):
        self.exercise("prefer-both-tiles-fail")

    def test_transient_single(self):
        self.exercise("consumer-default-transient")

    def test_persistent_default(self):
        self.exercise("consumer-default-persistent")

    def test_no_default(self):
        self.exercise("no-default")

    def test_no_default_success(self):
        self.exercise("no-default-success")

    def test_no_default_alt(self):
        self.exercise("no-default-alt")

    def test_no_default_alt_unallocatable(self):
        self.exercise("no-default-alt-unallocatable")

    def test_peer_miss_stay(self):
        self.exercise("peer-miss-stay")

    def test_peer_miss_export(self):
        self.exercise("peer-miss-export")

    def test_peer_miss_twice(self):
        self.exercise("peer-miss-twice")

    def test_peer_retired(self):
        self.exercise("peer-retired")

    def test_peer_proven(self):
        self.exercise("peer-proven")

    def test_peer_after_switch(self):
        self.exercise("peer-after-switch")

    def test_peer_stays(self):
        self.exercise("peer-stays")

    def test_peer_proven_stays(self):
        self.exercise("peer-proven-stays")

    def test_pinned_implicit(self):
        self.exercise("pinned-implicit")

    def test_pinned_tile(self):
        self.exercise("pinned-tile")

    def test_pinned_tile_zero(self):
        self.exercise("pinned-tile-zero")

    def test_pinned_persistent(self):
        self.exercise("pinned-persistent")

    def test_offset_implicit(self):
        self.exercise("offset-implicit")

    def test_offset_reacquired(self):
        self.exercise("offset-reacquired")

    def test_offset_zero(self):
        self.exercise("offset-zero")

    def test_peer_compositor(self):
        self.exercise("peer-compositor")

    def test_after_retry(self):
        self.exercise("after-retry")

    def test_after_alt(self):
        self.exercise("after-alt")

    def test_after_fallback(self):
        self.exercise("after-fallback")

    def test_no_history(self):
        self.exercise("after-no-history")

    def test_queued_gap(self):
        self.exercise("queued-gap")

    def test_queued_terminal(self):
        self.exercise("queued-terminal")

    def test_queued_success(self):
        self.exercise("queued-success")

    def test_twice(self):
        self.exercise("rearm-twice")

    def test_peer(self):
        self.exercise("rearm-peer")

    def test_old_success_does_not_complete_recovery(self):
        self.exercise("old-success")

    def test_one_buffer_fits_explicit_allocation(self):
        self.exercise("one-buffer-linear")

    def test_one_buffer_reacquires_legacy_for_snapshot(self):
        self.exercise("one-buffer-unavailable")

    def test_mixed_external_tile_without_linear(self):
        self.exercise("gbm-external-only")

    def test_external_tile_counts_as_a_retry_after_direct_failure(self):
        self.exercise("gbm-external-alternative")

    def test_failed_external_copy_returns_to_default(self):
        self.exercise("gbm-external-failed")

    def test_allocation_failure_during_proven_layout_retry(self):
        self.exercise("allocation-during-retry")

    def test_consecutive_copy_timeouts_fall_back_to_linear(self):
        self.exercise("copy-timeout-persistent")

    def test_success_resets_copy_timeout_retry(self):
        self.exercise("copy-timeout-transient")

    def test_late_params(self):
        self.exercise("params-timeout-created")

    def test_late_failure(self):
        self.exercise("params-timeout-failed")

    def test_late_once(self):
        self.exercise("params-timeout-once")

    def test_success_resets_params_timeout_retry(self):
        self.exercise("params-timeout-transient")

    def test_single_miss_on_switch(self):
        for scenario in ("switch-allocation", "switch-export"):
            with self.subTest(scenario=scenario):
                self.exercise(scenario)

    def test_miss_with_rejected_frame_in_flight(self):
        self.exercise("switch-inflight")

    def test_persistent_miss(self):
        self.exercise("switch-persistent")

    def test_one_rejected(self):
        self.exercise("rejected-default-one")

    def test_two_rejected(self):
        self.exercise("rejected-default-two")

    def test_one_no_errno(self):
        self.exercise("capacity-retry")

    def test_no_errno_snapshot_succeeds(self):
        self.exercise("capacity-snapshot")

    def test_queued_implicit_frame_observes_failed_snapshot(self):
        self.exercise("capacity-queued")

    def test_no_errno_persistent(self):
        self.exercise("capacity-unavailable")

    def test_pending(self):
        self.exercise("switch-pending")

    def test_pending_export(self):
        self.exercise("switch-pending-export")

    def test_confirmed(self):
        self.exercise("switch-pending-confirmed")

    def test_pending_twice(self):
        self.exercise("switch-pending-twice")

    def test_implicit_rejected(self):
        self.exercise("slot-params")

    def test_implicit_copy(self):
        self.exercise("slot-copy")

    def test_implicit_late(self):
        for scenario in ("slot-timeout-params", "slot-timeout-copy"):
            with self.subTest(scenario=scenario):
                self.exercise(scenario)

    def test_implicit_late_once(self):
        self.exercise("slot-timeout-once")

    def test_tiled_default_rejected(self):
        for scenario in ("slot-params-tile", "slot-timeout-tile"):
            with self.subTest(scenario=scenario):
                self.exercise(scenario)

    def test_wrong_tile(self):
        self.exercise("capacity-tile")

    def test_wrong_no_errno(self):
        self.exercise("capacity-tile-no-errno")

    def test_wrong_snapshot(self):
        self.exercise("capacity-tile-snapshot")

    def test_wrong_tile_exhaustion(self):
        self.exercise("capacity-tile-unavailable")

    def test_queued_tile_observes_failed_snapshot(self):
        self.exercise("capacity-tile-queued")

    def test_aux_limited(self):
        self.exercise("aux-limited")

    def test_aux_normal(self):
        self.exercise("aux-normal")

    def test_aux_unavailable(self):
        self.exercise("aux-unavailable")

    def test_aux_reacquired(self):
        self.exercise("aux-reacquired")

    def test_aux_without_modifier_events(self):
        self.exercise("aux-no-events")

    def test_retire(self):
        self.exercise("retire")

    def test_stay(self):
        self.exercise("stay")

    def test_during(self):
        self.exercise("inflight-linear")

    def test_during_implicit(self):
        self.exercise("inflight-implicit")

    def test_during_next(self):
        self.exercise("inflight-next")

    def test_lag(self):
        self.exercise("inflight-lag")

    def test_old_inflight(self):
        self.exercise("inflight-old")

    def test_explicit_transient(self):
        self.exercise("explicit-transient")

    def test_explicit_persistent(self):
        self.exercise("explicit-persistent")

    def test_only_working_layout_retries_once(self):
        self.exercise("no-default-retry")
