#pragma once

#include <filesystem>

namespace assets {
#ifdef __APPLE__
  const char *root();
#else
  inline constexpr const char *root() {
    return SUNSHINE_ASSETS_DIR;
  }
#endif

  inline std::filesystem::path path(const std::filesystem::path &relative_path) {
    return std::filesystem::path {root()} / relative_path;
  }
}
