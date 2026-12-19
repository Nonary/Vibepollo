#pragma once

#include <cstdint>

namespace platf::kwin_capture_relay {
  constexpr std::uint32_t magic = 0x56435246;
  constexpr std::uint16_t version = 1;

  // Each local seqpacket carries one immutable memfd of tightly packed pixels.
  // An acknowledgement contains only the sequence number, in native byte order.
  struct frame_t {
    std::uint32_t magic = kwin_capture_relay::magic;
    std::uint16_t version = kwin_capture_relay::version;
    std::uint16_t reserved = 0;
    std::uint64_t sequence;
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t stride;
    std::uint32_t fourcc;
  };
  static_assert(sizeof(frame_t) == 32);

  int run_worker(int argc, char **argv);
}
