#include <gtest/gtest.h>
#include <vulkan/vulkan_core.h>

#include <pyrowave.h>

#include <algorithm>
#include <cstdint>
#include <vector>

namespace {
  class PyroWaveStaticDetail: public ::testing::Test {
  protected:
    static constexpr int width = 512, height = 256;
    static constexpr int luma_size = width * height;

    pyrowave_device device = nullptr;
    pyrowave_encoder encoder = nullptr;
    pyrowave_decoder decoder = nullptr;

    void SetUp() override {
      auto result = pyrowave_create_default_device(&device);
      if (result == PYROWAVE_ERROR_NO_VULKAN) GTEST_SKIP() << "No Vulkan device";
      ASSERT_EQ(result, PYROWAVE_SUCCESS);
      pyrowave_encoder_create_info enc {device, width, height, PYROWAVE_CHROMA_SUBSAMPLING_420};
      result = pyrowave_encoder_create(&enc, &encoder);
      if (result == PYROWAVE_ERROR_GENERIC) GTEST_SKIP() << "Device does not support the PyroWave encoder";
      ASSERT_EQ(result, PYROWAVE_SUCCESS);
      pyrowave_decoder_create_info dec {device, width, height, PYROWAVE_CHROMA_SUBSAMPLING_420, false};
      ASSERT_EQ(pyrowave_decoder_create(&dec, &decoder), PYROWAVE_SUCCESS);
    }

    void round_trip(std::vector<std::uint8_t> &pixels, size_t budget) {
      pyrowave_cpu_buffer frame {
        {pixels.data(), pixels.data() + luma_size, pixels.data() + luma_size * 5 / 4},
        {width, width / 2, width / 2}, {luma_size, luma_size / 4, luma_size / 4},
        width, height, PYROWAVE_CPU_BUFFER_FORMAT_YUV420P,
      };
      const pyrowave_rate_control rate {budget};
      ASSERT_EQ(pyrowave_encoder_encode_cpu(encoder, &frame, &rate), PYROWAVE_SUCCESS);

      std::vector<std::uint8_t> bits(budget);
      size_t count = 0;
      ASSERT_EQ(pyrowave_encoder_compute_num_packets(encoder, UINT32_MAX, &count), PYROWAVE_SUCCESS);
      ASSERT_EQ(count, 1u);
      pyrowave_packet packet {};
      ASSERT_EQ(pyrowave_encoder_packetize(encoder, &packet, UINT32_MAX, &count, bits.data(), bits.size()), PYROWAVE_SUCCESS);
      ASSERT_EQ(count, 1u);
      ASSERT_LE(size_t(packet.offset) + packet.size, budget);
      ASSERT_EQ(pyrowave_decoder_push_packet(decoder, bits.data() + packet.offset, packet.size), PYROWAVE_SUCCESS);
      ASSERT_TRUE(pyrowave_decoder_decode_is_ready(decoder, false));
      std::fill(pixels.begin(), pixels.end(), 0);
      ASSERT_EQ(pyrowave_decoder_decode_cpu_buffer_synchronous(decoder, &frame), PYROWAVE_SUCCESS);
    }

    void TearDown() override {
      if (decoder) pyrowave_decoder_destroy(decoder);
      if (encoder) pyrowave_encoder_destroy(encoder);
      if (device) pyrowave_device_destroy(device);
    }
  };

  TEST_F(PyroWaveStaticDetail, PreservesLowContrastEdgesAtFixedBudget) {
    // Both regions compete for the same bytes. The left is textured, the right
    // contains a faint two-code-value pattern on top of brighter edges.
    std::vector<std::uint8_t> pixels(luma_size * 3 / 2, 128);
    for (int y = 0; y < height; ++y) {
      for (int x = 0; x < width; ++x) {
        std::uint32_t noise = x * 0x9e3779b9u + y * 0x85ebca6bu;
        noise ^= noise >> 16;
        noise *= 0x7feb352du;
        noise ^= noise >> 15;
        const int background = 104 + (x / 32 % 2) * 24 + (y / 24 % 2) * 16;
        const int detail = x < width / 2 ? int(noise % 65) : ((x / 2 + y / 3) % 2) * 2;
        pixels[y * width + x] = std::uint8_t(background + detail);
      }
    }
    const auto source = pixels;
    ASSERT_NO_FATAL_FAILURE(round_trip(pixels, 44 * 1024));

    // Project the decoded horizontal gradients onto the source gradients.
    // Exact reproduction has gain 1. The unweighted discard scored about 0.49.
    double correlation = 0.0, source_energy = 0.0;
    for (int y = 8; y < height - 8; ++y) {
      for (int x = width / 2 + 9; x < width - 8; ++x) {
        const int i = y * width + x;
        const int edge = source[i] - source[i - 1];
        correlation += edge * (pixels[i] - pixels[i - 1]);
        source_energy += edge * edge;
      }
    }
    EXPECT_GT(correlation / source_energy, 0.70);
  }

  TEST_F(PyroWaveStaticDetail, PricesIncrementalLossAtFixedBudget) {
    // The fine strokes and the textured ramps compete for different bitplanes.
    // Comparing each coarser quantizer with the finest one repeatedly charges
    // it for losses the preceding quantizer has already incurred.
    std::vector<std::uint8_t> pixels(luma_size * 3 / 2, 128);
    for (int y = 0; y < height; ++y) {
      for (int x = 0; x < width; ++x) {
        std::uint32_t noise = (x / 3) * 0x9e3779b9u + (y / 3) * 0x85ebca6bu;
        noise ^= noise >> 16;
        noise *= 0x7feb352du;
        noise ^= noise >> 15;
        const int ramp = 48 + (x + 2 * y) / 8 % 48 + (x / 57 + y / 89) % 3 * 16;
        const int stroke = (x / 13 + y / 3) % 5 == 0 ? 40 : 0;
        pixels[y * width + x] = std::uint8_t(ramp + stroke + noise % 10);
      }
    }
    const auto source = pixels;
    ASSERT_NO_FATAL_FAILURE(round_trip(pixels, 18 * 1024));
    double squared_error = 0.0;
    for (int i = 0; i < luma_size; ++i) {
      const int error = source[i] - pixels[i];
      squared_error += error * error;
    }
    EXPECT_LT(squared_error / luma_size, 26.5);
  }
}  // namespace
