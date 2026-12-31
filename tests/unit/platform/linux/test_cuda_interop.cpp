/**
 * @file tests/unit/platform/linux/test_cuda_interop.cpp
 * @brief CUDA graphics mapping lifetimes and 4:2:0 frame copies, without a GPU.
 */
#include "../../../tests_common.h"

#include <src/platform/linux/cuda_interop.h>

#include <algorithm>
#include <cstring>
#include <tuple>
#include <vector>

namespace {
  // ffnvcodec intentionally exposes only a subset of CUDA's error names.
  constexpr auto invalid_value = static_cast<CUresult>(1);
  constexpr auto invalid_context = static_cast<CUresult>(201);

  class CudaInterop: public testing::Test {
  protected:
    static inline CudaInterop *active;
    CudaFunctions functions {};
    CUgraphicsResource resources[2] {};
    CUstream stream = reinterpret_cast<CUstream>(0x100);
    CUresult map_result = CUDA_SUCCESS;
    CUresult unmap_result = CUDA_SUCCESS;
    int maps = 0;
    int unmaps = 0;

    void SetUp() override {
      active = this;
      functions.cuGraphicsMapResources = [](unsigned int count, CUgraphicsResource *resources, CUstream stream) {
        EXPECT_EQ(count, 2u);
        EXPECT_EQ(resources, active->resources);
        EXPECT_EQ(stream, active->stream);
        ++active->maps;
        return active->map_result;
      };
      functions.cuGraphicsUnmapResources = [](unsigned int count, CUgraphicsResource *resources, CUstream stream) {
        EXPECT_EQ(count, 2u);
        EXPECT_EQ(resources, active->resources);
        EXPECT_EQ(stream, active->stream);
        ++active->unmaps;
        return active->unmap_result;
      };
    }
  };

  TEST_F(CudaInterop, UnmapsOnEarlyConversionFailure) {
    const auto convert = [&] {
      cuda::graphics_mapping_t mapping {functions, resources, 2, stream};
      EXPECT_EQ(mapping.map(), CUDA_SUCCESS);
      // A plane lookup or asynchronous copy submission failed after mapping.
      return invalid_value;
    };
    EXPECT_EQ(convert(), invalid_value);
    EXPECT_EQ(maps, 1);
    EXPECT_EQ(unmaps, 1);
  }

  TEST_F(CudaInterop, DoesNotUnmapFailedMap) {
    map_result = invalid_context;
    {
      cuda::graphics_mapping_t mapping {functions, resources, 2, stream};
      EXPECT_EQ(mapping.map(), invalid_context);
    }
    EXPECT_EQ(unmaps, 0);
  }

  TEST_F(CudaInterop, SuccessfulConversionUnmapsExactlyOnce) {
    {
      cuda::graphics_mapping_t mapping {functions, resources, 2, stream};
      ASSERT_EQ(mapping.map(), CUDA_SUCCESS);
      EXPECT_EQ(mapping.unmap(), CUDA_SUCCESS);
    }
    EXPECT_EQ(unmaps, 1);
  }

  TEST_F(CudaInterop, RetriesFailedUnmapDuringCleanup) {
    {
      cuda::graphics_mapping_t mapping {functions, resources, 2, stream};
      ASSERT_EQ(mapping.map(), CUDA_SUCCESS);
      unmap_result = CUDA_ERROR_UNKNOWN;
      EXPECT_EQ(mapping.unmap(), CUDA_ERROR_UNKNOWN);
      unmap_result = CUDA_SUCCESS;
    }
    EXPECT_EQ(unmaps, 2);
  }

  TEST_F(CudaInterop, CleanupDoesNotLoopOnDriverFailure) {
    {
      cuda::graphics_mapping_t mapping {functions, resources, 2, stream};
      ASSERT_EQ(mapping.map(), CUDA_SUCCESS);
      unmap_result = invalid_context;
    }
    EXPECT_EQ(unmaps, 1);
  }

  // Host memory stand-in for the encoder input surface and the GL textures.
  class CudaFrameCopy: public testing::Test {
  protected:
    struct plane_t {
      std::size_t row_bytes;
      std::size_t rows;
      std::size_t texel_bytes;
      std::vector<std::uint8_t> data;
    };

    static constexpr std::uint8_t unwritten = 0xEE;
    static inline CudaFrameCopy *active;
    CudaFunctions functions {};
    CUstream stream = reinterpret_cast<CUstream>(0x100);
    std::vector<std::uint8_t> surface;
    std::size_t surface_row_bytes = 0;
    int copies = 0;
    int failing_copy = 0;

    void SetUp() override {
      active = this;
      functions.cuMemAllocPitch = [](CUdeviceptr *pointer, std::size_t *pitch, std::size_t row_bytes, std::size_t rows, unsigned int element_bytes) {
        if (element_bytes != 4 && element_bytes != 8 && element_bytes != 16) {
          return invalid_value;
        }
        // The driver pads rows, so the pitch is wider than the requested row.
        *pitch = row_bytes + 64;
        active->surface_row_bytes = row_bytes;
        active->surface.assign(*pitch * rows, unwritten);
        *pointer = reinterpret_cast<CUdeviceptr>(active->surface.data());
        return CUDA_SUCCESS;
      };
      functions.cuMemcpy2DAsync = [](const CUDA_MEMCPY2D *copy, CUstream stream) {
        EXPECT_EQ(stream, active->stream);
        if (++active->copies == active->failing_copy) {
          return invalid_context;
        }
        if (copy->srcMemoryType != CU_MEMORYTYPE_ARRAY || copy->dstMemoryType != CU_MEMORYTYPE_DEVICE) {
          return invalid_value;
        }
        const auto &source = *reinterpret_cast<const plane_t *>(copy->srcArray);
        // Like the driver, reject partial texels and reads outside the array.
        if (copy->srcXInBytes % source.texel_bytes || copy->WidthInBytes % source.texel_bytes ||
            copy->srcXInBytes + copy->WidthInBytes > source.row_bytes || copy->srcY + copy->Height > source.rows) {
          return invalid_value;
        }
        const auto start = copy->dstDevice - reinterpret_cast<CUdeviceptr>(active->surface.data());
        for (std::size_t row = 0; row < copy->Height; ++row) {
          const auto target = start + (copy->dstY + row) * copy->dstPitch + copy->dstXInBytes;
          if (copy->dstXInBytes + copy->WidthInBytes > active->surface_row_bytes || target + copy->WidthInBytes > active->surface.size()) {
            ADD_FAILURE() << "copy overruns the encoder surface";
            return invalid_value;
          }
          std::memcpy(&active->surface[target], &source.data[(copy->srcY + row) * source.row_bytes + copy->srcXInBytes], copy->WidthInBytes);
        }
        return CUDA_SUCCESS;
      };
    }

    static CUarray array(const plane_t &plane) {
      return reinterpret_cast<CUarray>(const_cast<plane_t *>(&plane));
    }

    // A texture as the GL converter leaves it. Neighbouring texels and the bytes within one all differ.
    static plane_t converted(int width, int height, int texel_bytes) {
      plane_t plane {static_cast<std::size_t>(width * texel_bytes), static_cast<std::size_t>(height), static_cast<std::size_t>(texel_bytes), {}};
      for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
          for (int byte = 0; byte < texel_bytes; ++byte) {
            plane.data.push_back(static_cast<std::uint8_t>((x * 7 + y * 13 + byte * 53) % 200));
          }
        }
      }
      return plane;
    }
  };

  class CudaFrameSizes: public CudaFrameCopy, public testing::WithParamInterface<std::tuple<std::pair<int, int>, int>> {};

  TEST_P(CudaFrameSizes, EveryPixelTheEncoderReadsHoldsThePicture) {
    const auto [size, sample_bytes] = GetParam();
    const auto [width, height] = size;
    const auto luma = converted(width, height, sample_bytes);
    const auto chroma = converted(width / 2, height / 2, 2 * sample_bytes);

    CUdeviceptr surface_pointer {};
    std::size_t pitch {};
    ASSERT_EQ(cuda::allocate_yuv420(functions, &surface_pointer, &pitch, width, height, sample_bytes), CUDA_SUCCESS);
    ASSERT_EQ(cuda::copy_plane(functions, array(luma), surface_pointer, pitch, width, height, sample_bytes, 0, 0, stream), CUDA_SUCCESS);
    for (std::size_t offset = 0; offset < surface.size(); ++offset) {
      if (offset / pitch >= static_cast<std::size_t>(height) || offset % pitch >= luma.row_bytes) {
        ASSERT_EQ(surface[offset], unwritten) << "luma written outside its plane at row " << offset / pitch << ", byte " << offset % pitch;
      }
    }
    ASSERT_EQ(cuda::copy_plane(functions, array(chroma), surface_pointer + pitch * height, pitch, width, height, 2 * sample_bytes, 1, 1, stream), CUDA_SUCCESS);

    const auto matches = [&](const plane_t &plane, std::size_t surface_row, int column, int source_column, int source_row) {
      const auto offset = surface_row * pitch + column * plane.texel_bytes;
      return offset + plane.texel_bytes <= surface.size() &&
             std::equal(&surface[offset], &surface[offset] + plane.texel_bytes, &plane.data[source_row * plane.row_bytes + source_column * plane.texel_bytes]);
    };
    for (int y = 0; y < height; ++y) {
      for (int x = 0; x < width; ++x) {
        ASSERT_TRUE(matches(luma, y, x, x, y)) << "luma at " << x << ',' << y;
        // The chroma sample shared by this pixel, or its nearest converted neighbour at an odd edge.
        ASSERT_TRUE(matches(chroma, height + y / 2, x / 2, std::min(x / 2, width / 2 - 1), std::min(y / 2, height / 2 - 1))) << "chroma at " << x << ',' << y;
      }
    }

    if (width % 2 == 0 && height % 2 == 0) {
      EXPECT_EQ(copies, 2);
    }
  }

  TEST_F(CudaFrameCopy, RejectsEmptyChromaBeforeSubmittingCopies) {
    const auto chroma = converted(1, 1, 2);
    CUdeviceptr target {};
    std::size_t pitch {};
    ASSERT_EQ(cuda::allocate_yuv420(functions, &target, &pitch, 2, 2, 1), CUDA_SUCCESS);
    for (const auto &[width, height] : {std::pair {1, 2}, std::pair {2, 1}}) {
      copies = 0;
      failing_copy = 1;
      EXPECT_EQ(cuda::copy_plane(functions, array(chroma), target, pitch, width, height, 2, 1, 1, stream), invalid_value);
      EXPECT_EQ(copies, 0);
    }
  }

  TEST_F(CudaFrameCopy, StopsAtTheFirstFailedCopy) {
    const auto chroma = converted(159, 89, 2);
    CUdeviceptr surface_pointer {};
    std::size_t pitch {};
    ASSERT_EQ(cuda::allocate_yuv420(functions, &surface_pointer, &pitch, 319, 179, 1), CUDA_SUCCESS);
    // An odd width and height take four copies: the plane, its last column, its last row and the corner.
    for (failing_copy = 1; failing_copy <= 4; ++failing_copy) {
      copies = 0;
      EXPECT_EQ(cuda::copy_plane(functions, array(chroma), surface_pointer + pitch * 179, pitch, 319, 179, 2, 1, 1, stream), invalid_context);
      EXPECT_EQ(copies, failing_copy);
    }
  }

  INSTANTIATE_TEST_SUITE_P(
    FrameSizes,
    CudaFrameSizes,
    testing::Combine(
      testing::Values(std::pair {320, 180}, std::pair {320, 179}, std::pair {319, 180}, std::pair {319, 179}),
      testing::Values(1, 2)
    )
  );
}  // namespace
