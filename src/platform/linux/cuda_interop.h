/**
 * @file src/platform/linux/cuda_interop.h
 * @brief Scoped CUDA graphics mappings and 4:2:0 frame copies.
 */
#pragma once

#include <cstddef>

#include <ffnvcodec/dynlink_loader.h>

namespace cuda {
  // The function table, resource array, stream and current CUDA context must
  // outlive this scope. A failed explicit unmap is retried during unwinding.
  class graphics_mapping_t {
  public:
    graphics_mapping_t(CudaFunctions &functions, CUgraphicsResource *resources, unsigned int count, CUstream stream):
        functions(functions),
        resources(resources),
        count(count),
        stream(stream) {
    }

    graphics_mapping_t(const graphics_mapping_t &) = delete;
    graphics_mapping_t &operator=(const graphics_mapping_t &) = delete;

    ~graphics_mapping_t() {
      if (mapped) {
        unmap();
      }
    }

    CUresult map() {
      const auto status = functions.cuGraphicsMapResources(count, resources, stream);
      mapped = status == CUDA_SUCCESS;
      return status;
    }

    CUresult unmap() {
      if (!mapped) {
        return CUDA_SUCCESS;
      }
      const auto status = functions.cuGraphicsUnmapResources(count, resources, stream);
      if (status == CUDA_SUCCESS) {
        mapped = false;
      }
      return status;
    }

  private:
    CudaFunctions &functions;
    CUgraphicsResource *resources;
    unsigned int count;
    CUstream stream;
    bool mapped {false};
  };

  // Allocate a luma plane followed by its interleaved 4:2:0 chroma plane. An
  // odd width or height still needs a chroma sample for its last column or row.
  inline CUresult allocate_yuv420(CudaFunctions &functions, CUdeviceptr *surface, std::size_t *pitch, int width, int height, std::size_t bytes_per_sample) {
    return functions.cuMemAllocPitch(surface, pitch, (width + width % 2) * bytes_per_sample, height + (height + 1) / 2, 16);
  }

  // Copy one converted plane into a frame. The GL converter rounds chroma down
  // for an odd width or height, but the encoder reads the partial sample too,
  // so repeat the last converted column and row there.
  inline CUresult copy_plane(CudaFunctions &functions, CUarray source, CUdeviceptr target, std::size_t pitch, int width, int height, std::size_t step, int log2_w, int log2_h, CUstream stream) {
    const int columns = width >> log2_w;
    const int rows = height >> log2_h;
    // A one-pixel axis leaves no converted chroma texel to repeat.
    if (columns <= 0 || rows <= 0) {
      return static_cast<CUresult>(1);  // CUDA_ERROR_INVALID_VALUE in the driver API
    }
    const bool partial_column = columns << log2_w != width;
    const bool partial_row = rows << log2_h != height;

    for (int y = 0; y <= partial_row; ++y) {
      for (int x = 0; x <= partial_column; ++x) {
        CUDA_MEMCPY2D copy {};
        copy.srcMemoryType = CU_MEMORYTYPE_ARRAY;
        copy.srcArray = source;
        copy.srcXInBytes = x ? (columns - 1) * step : 0;
        copy.srcY = y ? rows - 1 : 0;
        copy.dstMemoryType = CU_MEMORYTYPE_DEVICE;
        copy.dstDevice = target;
        copy.dstPitch = pitch;
        copy.dstXInBytes = x ? columns * step : 0;
        copy.dstY = y ? rows : 0;
        copy.WidthInBytes = (x ? 1 : columns) * step;
        copy.Height = y ? 1 : rows;
        if (const auto status = functions.cuMemcpy2DAsync(&copy, stream); status != CUDA_SUCCESS) {
          return status;
        }
      }
    }
    return CUDA_SUCCESS;
  }
}  // namespace cuda
