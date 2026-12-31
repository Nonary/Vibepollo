"""Exercise VAAPI surface import and draw geometry with fake driver calls."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest


def between(source, start, end):
    start = source.index(start)
    return source[start:source.index(end, start)]


HARNESS = r"""
#include "src/platform/linux/dmabuf_surface.h"
#include <iostream>
#include <type_traits>

constexpr int GL_TEXTURE0 = 0, GL_TEXTURE_2D = 1, GL_COLOR_ATTACHMENT0 = 2,
  GL_COLOR_ATTACHMENT1 = 3, GL_FRAMEBUFFER = 4, GL_TRIANGLES = 5;

using GLenum = unsigned;

namespace gl {
  using frame_buf_t = std::array<int, 2>;
  struct {
    float scale_x = 1, scale_y = 1;

    void ActiveTexture(int) {}
    void BindTexture(int, int) {}
    void BindFramebuffer(int, int) {}
    void DrawBuffers(int, const GLenum *) {}
    void UseProgram(int) {}
    void Uniform2f(int, float x, float y) { scale_x = x; scale_y = y; }
    void Viewport(int x, int y, int w, int h) {
      std::cout << x << ' ' << y << ' ' << w << ' ' << h << ' '
                << scale_x << ' ' << scale_y << '\n';
    }
    void DrawArrays(int, int, int) {}
    void Flush() {}
  } ctx;
}

namespace platf { struct img_t {}; }

namespace egl {
  struct sws_t {
    int out_width, out_height, offsetX, offsetY;
    int loaded_texture = 1, chroma_scale_location = 1;
    @CHROMA_TARGET_FIELDS@
    struct { int handle() { return 0; } } program[2];

    @CONVERT_DECLARATION@
    void load_ram(platf::img_t &) {}
  };

  @CONVERT@

  void print_descriptors(unsigned width, unsigned height, bool ten_bit) {
    struct {
      unsigned width, height;
      struct { int fd; std::uint64_t drm_format_modifier; } objects[2];
      struct {
        unsigned drm_format, num_planes, object_index[1], pitch[1], offset[1];
      } layers[2];
    } prime {width, height, {{9, 11}, {15, 17}},
             {{ten_bit ? 16u : 8u, 1, {0}, {8192}, {64}},
              {ten_bit ? 32u : 88u, 1, {1}, {8448}, {128}}}};

    @DESCRIPTORS@
    for (const auto &sd : sds) {
      std::cout << sd.width << ' ' << sd.height << ' ' << sd.fourcc << ' '
                << sd.fds[0] << ' ' << sd.fds[1] << ' ' << sd.pitches[0] << ' '
                << sd.offsets[0] << ' ' << sd.modifier << '\n';
    }
  }
}

struct Vaapi {
  egl::sws_t sws;
  struct { int width, height; } *frame;
  struct { gl::frame_buf_t buf; } *nv12;

  void set_target() {
    @VAAPI_TARGET@
  }
  @VAAPI_CONVERT@
};

int main(int argc, char **argv) {
  if (argc == 4) {
    egl::print_descriptors(std::stoi(argv[1]), std::stoi(argv[2]), std::stoi(argv[3]));
    return 0;
  }

  egl::sws_t sws {std::stoi(argv[3]), std::stoi(argv[4]), std::stoi(argv[5]), std::stoi(argv[6])};
  std::remove_pointer_t<decltype(Vaapi::frame)> frame {std::stoi(argv[1]), std::stoi(argv[2])};
  std::remove_pointer_t<decltype(Vaapi::nv12)> nv12 {};
  if (argc == 7) {
    Vaapi vaapi {sws, &frame, &nv12};
    vaapi.set_target();
    platf::img_t image;
    return vaapi.convert(image);
  }
  return sws.convert(nv12.buf); // Shared converter with an internally allocated CUDA target.
}
"""


class VaapiChromaGeometry(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        root = Path(__file__).resolve().parents[4]
        platform = root / "src/platform/linux"
        graphics = (platform / "graphics.cpp").read_text()
        header = (platform / "graphics.h").read_text()
        vaapi = (platform / "vaapi.cpp").read_text()
        replacements = {
            "CHROMA_TARGET_FIELDS": between(header, "int chroma_target_width", "int out_width;"),
            "VAAPI_TARGET": between(vaapi, "sws.chroma_target_width", "this->nv12 ="),
            "CONVERT_DECLARATION": between(header, "int convert(gl::frame_buf_t", ";") + ";",
            "CONVERT": between(graphics, "int sws_t::convert(", "\n}  // namespace egl"),
            "DESCRIPTORS": between(vaapi, "egl::surface_descriptor_t sds[2]", "auto nv12_opt"),
            "VAAPI_CONVERT": between(vaapi.split("class va_ram_t:", 1)[1], "int convert(", "\n  };").replace(" override {", " {", 1),
        }
        program = HARNESS
        for key, value in replacements.items():
            program = program.replace(f"@{key}@", value)
        with_temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(with_temp.cleanup)
        source = Path(with_temp.name) / "geometry.cpp"
        cls.binary = source.with_suffix("")
        source.write_text(program)
        subprocess.run(
            [os.environ.get("CXX", "c++"), "-std=c++23", "-DNDEBUG", "-I", root, source, "-o", cls.binary],
            check=True,
        )

    def run_harness(self, *args):
        result = subprocess.check_output([self.binary, *map(str, args)], text=True)
        return [line.split() for line in result.splitlines()]

    def test_import_preserves_exporter_layout(self):
        for width, height, uv, ten_bit in (
            (2190, 1179, (1095, 590), False),
            (2191, 1179, (1096, 590), True),
            (2208, 1184, (1104, 592), True),
        ):
            with self.subTest(width=width, height=height, ten_bit=ten_bit):
                y_plane, uv_plane = self.run_harness(width, height, int(ten_bit))
                self.assertEqual(list(map(int, y_plane)), [width, height, 16 if ten_bit else 8, 9, -1, 8192, 64, 11])
                self.assertEqual(list(map(int, uv_plane)), [*uv, 32 if ten_bit else 88, 15, -1, 8448, 128, 17])

    def assert_draw(self, args, y_viewport, uv_viewport, scale=(1, 1)):
        y, uv = self.run_harness(*args)
        self.assertEqual(tuple(map(int, y[:4])), y_viewport)
        self.assertEqual(tuple(map(int, uv[:4])), uv_viewport)
        for axis, (actual, expected) in enumerate(zip(uv[4:], scale)):
            self.assertAlmostEqual(float(actual), expected, places=5, msg=f"axis {axis}")

    def test_vaapi_draw_fills_odd_edges_without_rescaling_interior(self):
        self.assert_draw((2190, 1179, 2190, 1179, 0, 0), (0, 0, 2190, 1179), (0, 0, 1095, 590), (1, 590 / 589))
        self.assert_draw((2191, 1179, 2191, 1179, 0, 0), (0, 0, 2191, 1179), (0, 0, 1096, 590), (1096 / 1095, 590 / 589))
        self.assert_draw((1, 1, 1, 1, 0, 0), (0, 0, 1, 1), (0, 0, 1, 1))

    def test_even_letterboxed_and_cuda_draws_preserve_existing_geometry(self):
        self.assert_draw((1920, 1080, 1920, 1080, 0, 0), (0, 0, 1920, 1080), (0, 0, 960, 540))
        self.assert_draw((2190, 1179, 2190, 1167, 0, 6), (0, 6, 2190, 1167), (0, 3, 1095, 583))
        self.assert_draw((2190, 1179, 2190, 1179, 0, 0, "cuda"), (0, 0, 2190, 1179), (0, 0, 1095, 589))


if __name__ == "__main__":
    unittest.main()
