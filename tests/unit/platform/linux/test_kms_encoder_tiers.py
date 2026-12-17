"""Run each production KMS frame-preparation path with deterministic driver failures."""

from pathlib import Path
import subprocess
import sys
import tempfile


def method(source, signature):
    start = source.index(signature)
    opening = source.index("{", start)
    depth = 1
    for end in range(opening + 1, len(source)):
        depth += (source[end] == "{") - (source[end] == "}")
        if depth == 0:
            return source[start:end + 1]
    raise ValueError(signature)


root = Path(sys.argv[1]).resolve()
platform = root / "src/platform/linux"
read = lambda name: (platform / name).read_text()
graphics = method(read("graphics.cpp"), "std::optional<rgb_t> rgb_import_t::prepare")
header = read("graphics.h")
retry = "\n".join(method(header, signature) for signature in (
    "bool wayland_layout_retry_pending(", "bool request_wayland_layout_retry(", "void mark_wayland_layout_working(")
    if signature in header)
if "failed_consumer" not in header:
    retry = retry.replace("->failed.load()", "->failed_consumer.load()").replace("->failed.store(true)", "->failed_consumer.store(1)").replace(
        "->worked.store(true)", "->successful_imports.fetch_add(1)")
vulkan = method(read("vulkan_encode.cpp"), "bool prepare_source(")
pyro = method(read("pyrowave_core.cpp"), "Vulkan::ImageHandle prepare_surface(")

# Exercise the frame/sequence gate used by each GL encoder, including the
# actual call into rgb_import_t. Stop at color conversion after import.
methods = []
for name, file, owner in [
    ("nvenc", "cuda.cpp", "class gl_cuda_nvenc_t"),
    ("ffmpeg_cuda", "cuda.cpp", "class gl_cuda_vram_t"),
    ("vaapi", "vaapi.cpp", "class va_vram_t"),
]:
    convert = method(read(file).split(owner, 1)[1], "int convert(")
    start = convert.index("converted_frame = {}")
    end = convert.index("sws.load_vram(", start)
    methods.append(f"int {name}() {{ {convert[start:end]} return rgb; }}")

ram = method(read("kmsgrab.cpp").split("class display_ram_t:", 1)[1], "capture_e snapshot(")
ram = ram[ram.index("auto rgb_opt ="):ram.index("auto &rgb =")]
assert "prepare_source(descriptor.sd, submission_slot)" in method(read("vulkan_encode.cpp"), "int convert(")
assert "d.prepare_surface(s," in method(read("pyrowave_core.cpp"), "bool core_t::encode(")
assert "snapshot_device.copy(snapshot, snapshot_render_device, frame, import)" in read("pyrowave_encode.cpp")

program = r"""
#include "src/platform/linux/dmabuf_surface.h"
#include <atomic>
#include <cassert>
#include <fcntl.h>
#include <functional>
#include <iostream>
#include <optional>
#include <string>

using Surface = egl::surface_descriptor_t;
int tier;
std::string calls;
const Surface *original;
int direct(const Surface &s) {
  if (&s == original) { calls += 'D'; return tier == 1 ? 1 : 0; }
  calls += 'I';
  return tier == 2 ? 2 : 0;
}
template<class F> bool snapshot_copy(const Surface &s, const F &accept) {
  assert(&s == original);
  calls += 'G';
  auto output = s;
  return accept(output);
}
int upload(const Surface &s) { assert(&s == original); calls += 'C'; return 3; }
struct Handle { int *get() const { return nullptr; } };
namespace gbm { using device = int; }
namespace gl { struct { void Finish() {} } ctx; }
int current_context = 1, current_api = 1;
bool lose_context = false, lose_api = false;
int eglGetCurrentContext() { return current_context; }
int eglQueryAPI() { return current_api; }
#define BOOST_LOG(level) std::clog
namespace egl {
  struct display_t { using pointer = int*; };
  using rgb_t = int;
  struct rgb_import_t {
    struct { bool has_output() { return false; }
      bool copy(int*, int*, const Surface &s, const auto &accept) {
        const bool result = snapshot_copy(s, accept);
        if (lose_context) current_context = 0;
        if (lose_api) current_api = 0;
        return result;
      }
    } snapshot;
    bool snapshot_logged = false;
    bool direct_logged = false;
    bool context_restored = true;
    bool can_retry_layout() const { return context_restored; }
    std::uint64_t layout_consumer_id() const { return 1; }
    std::optional<int> prepare(int*, int*, const Surface&);
  };
  std::optional<int> import_source(int*, const Surface &s) {
    if (int result = direct(s)) return result;
    return std::nullopt;
  }
  std::optional<int> upload_source(int*, const Surface &s) { return upload(s); }
  int create_blank(int) { return 0; }
  @GRAPHICS@
}
struct retry_state_t {
  std::atomic_uint64_t failed_consumer {0};
  std::atomic_uint64_t successful_imports {0};
  const std::uint64_t consumer_to_confirm = 0;
};
struct Gl {
  egl::rgb_import_t rgb_import;
  Handle display, gbm;
  int img = 0, rgb = 0;
  unsigned sequence = 0;
  struct { bool repeats_previous = false; } converted_frame;
  struct {
    Surface sd;
    unsigned sequence = 0;
    std::shared_ptr<retry_state_t> wayland_layout_retry;
    bool wayland_layout_retry_allowed = false;
    @RETRY@
  } descriptor;
  @METHODS@
  int ram() {
    struct { Surface &sd; } surface {descriptor.sd};
    struct capture_e { enum { error = -1 }; };
    @RAM@
    return *rgb_opt;
  }
};
struct Vk {
  struct { int sources[1]; } cmd;
  int snapshots[1], snapshot_node;
  struct { bool copy(int, int, const Surface &s, const auto &accept) { return snapshot_copy(s, accept); } } snapshot_device;
  bool import_dmabuf(const Surface &s, int &out) { return (out = direct(s)); }
  bool upload_source(const Surface &s, int &out) { return (out = upload(s)); }
  @VULKAN@
};
namespace Vulkan { using ImageHandle = std::shared_ptr<int>; }
namespace linear_upload { bool should_attempt_linear_upload(const Surface &s, bool ready) { return ready && s.modifier == 0; } }
struct Pyro {
  struct source_t { const Surface *surface; std::function<bool(const Surface&,const std::function<bool(const Surface&)>&)> gpu_snapshot; };
  Vulkan::ImageHandle import(const Surface &s, std::string&, bool &ready) { ready = true; int value = direct(s); return value ? std::make_shared<int>(value) : nullptr; }
  int format_for(unsigned) { return 0; }
  Vulkan::ImageHandle upload_linear_surface(const Surface &s, int, std::string&) { return std::make_shared<int>(upload(s)); }
  @PYRO@
};
int main() {
  Gl gl;
  Vk vk {};
  Pyro pyro;
  auto &s = gl.descriptor.sd;
  original = &s;
  s.direct_import_required = true;
  s.fds[0] = open("/dev/zero", O_RDONLY);
  auto exercise = [&](const char *name, auto run) {
    for (auto [route, modifier, expected, trace] : {
        std::tuple{1, 0ULL, 1, "D"}, {2, 0ULL, 2, "DGI"}, {3, 0ULL, 3, "DGIC"},
        {3, egl::IMPLICIT_DMA_BUF_MODIFIER + 0ULL, -1, "DGI"}, {3, 42ULL, -1, "DGI"},
        {2, 42ULL, 2, "DGI"}, {1, 0ULL, 1, "D"}}) {
      tier = route; s.modifier = modifier; ++gl.descriptor.sequence; calls.clear();
      assert(run() == expected && calls == trace);
    }
    std::cout << name << ": direct, GPU, CPU, unsafe layout rejection and recovery passed\n";
  };
  exercise("Native NVENC", [&] { return gl.nvenc(); });
  exercise("FFmpeg NVENC", [&] { return gl.ffmpeg_cuda(); });
  exercise("VAAPI", [&] { return gl.vaapi(); });
  exercise("Software KMS capture", [&] { return gl.ram(); });
  exercise("Vulkan Video", [&] { return vk.prepare_source(s, 0) ? vk.cmd.sources[0] : -1; });
  exercise("PyroWave", [&] {
    Pyro::source_t frame {&s, [](const auto &input,const auto &accept) { return snapshot_copy(input, accept); }};
    bool uploaded = false; std::string error;
    auto image = pyro.prepare_surface(frame, error, uploaded);
    assert(uploaded == (image && *image == 3));
    return image ? *image : -1;
  });
  auto test_layout_retry_with_restored_context = [&](auto run) {
    auto &signal = gl.descriptor.wayland_layout_retry;
    signal = std::make_shared<retry_state_t>();
    gl.descriptor.wayland_layout_retry_allowed = true;
    tier = 3; s.modifier = 42; ++gl.descriptor.sequence; calls.clear();
    assert(run() == 0 && calls == "DGI" && gl.converted_frame.repeats_previous && signal->failed_consumer.load());
    ++gl.descriptor.sequence; calls.clear();
    assert(run() == 0 && calls.empty() && gl.converted_frame.repeats_previous);
    signal.reset();
    tier = 1; s.modifier = 0; ++gl.descriptor.sequence;
    assert(run() == 1 && calls == "D" && !gl.converted_frame.repeats_previous);
  };
  test_layout_retry_with_restored_context([&] { return gl.nvenc(); });
  test_layout_retry_with_restored_context([&] { return gl.ffmpeg_cuda(); });
  test_layout_retry_with_restored_context([&] { return gl.vaapi(); });
  std::cout << "Three EGL consumers passed layout retry, queued frame skip, and resumed conversion\n";
  auto test_snapshot_restore_failure = [&](auto run) {
    auto &signal = gl.descriptor.wayland_layout_retry;
    for (bool context_failure : {false, true}) {
      signal = std::make_shared<retry_state_t>();
      gl.descriptor.wayland_layout_retry_allowed = true;
      lose_context = context_failure;
      lose_api = !context_failure;
      // Use linear to check that an invalid context prevents CPU upload too.
      tier = 3; s.modifier = 0; ++gl.descriptor.sequence; calls.clear();
      assert(run() == -1 && calls == "DGI" && !gl.converted_frame.repeats_previous && !signal->failed_consumer.load());
      lose_context = lose_api = false;
      current_context = current_api = 1;
    }
    signal.reset();
  };
  test_snapshot_restore_failure([&] { return gl.nvenc(); });
  test_snapshot_restore_failure([&] { return gl.ffmpeg_cuda(); });
  test_snapshot_restore_failure([&] { return gl.vaapi(); });
  std::cout << "Three EGL consumers terminated on context or API restore failure\n";
  close(s.fds[0]);
}
"""
program = "#include <memory>\n#include <tuple>\n" + program
for key, value in dict(GRAPHICS=graphics, RETRY=retry, METHODS="\n".join(methods), RAM=ram, VULKAN=vulkan, PYRO=pyro).items():
    program = program.replace("@" + key + "@", value)
with tempfile.TemporaryDirectory() as tmp:
    source = Path(tmp) / "routes.cpp"
    binary = Path(tmp) / "routes"
    source.write_text(program)
    subprocess.run([sys.argv[2], "-std=c++23", "-I", root, source, "-o", binary], check=True)
    subprocess.run([binary], check=True)
