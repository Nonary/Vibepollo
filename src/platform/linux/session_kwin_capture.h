#pragma once

#include "src/platform/common.h"

#include <memory>
#include <string>

namespace video { struct config_t; }

namespace platf::session_kwin_capture {
  struct output_t {
    std::string name;
    int width, height;
    int x, y, logical_width, logical_height;
    int desktop_width, desktop_height, desktop_logical_width, desktop_logical_height;
  };

  bool available();
  bool supports(mem_type_e type, const video::config_t &config);
  bool has_frame(const std::string &name, int width, int height, int fps);
  std::shared_ptr<display_t> open(mem_type_e type, const std::string &name, const video::config_t &config);
}
