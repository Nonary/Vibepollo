#!/usr/bin/env python3
"""Exercise the production encoder probe with delayed setup and a fake clock."""

import argparse
from pathlib import Path
import subprocess
import tempfile


HARNESS = r"""
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string_view>
#include <thread>

#ifndef _WIN32
#define _WIN32
#endif
#define BOOST_LOG(level) probe_log

using namespace std::chrono_literals;
using namespace std::literals;
std::ostringstream probe_log;
std::chrono::steady_clock::time_point clock_now;
std::chrono::seconds setup_delay, frame_delay;
int setups, submissions;
bool emit_packet, valid_packet;
bool cancel_after_setup, shutdown_requested;
auto probe_now() { return clock_now; }

namespace util {
  template<class T> using optional_t = std::optional<T>;
  template<class T> constexpr T false_v {};
  template<class Callback> struct fail_guard {
    Callback callback;
    ~fail_guard() { callback(); }
  };
}
namespace amf::lifecycle {
  enum class initialization_failure_e { device_or_capture, encoder_create, encoder_init };
}
namespace platf {
  struct display_t {
    int width = 1920, height = 1080;
    auto alloc_img() { return std::make_unique<int>(); }
    bool dummy_img(int *) { return false; }
  };
}
struct encoder_t {
  using codec_flags_t = int;
  int flags = 0;
};
struct config_t { int videoFormat, dynamicRange; };
struct encode_session_t {
  virtual ~encode_session_t() = default;
  bool convert(int) { return false; }
  void request_idr_frame() {}
};
struct amf_encode_session_t : encode_session_t {};
encoder_t nvenc, amdvce_experimental, amdvce_ffmpeg, other_encoder;
std::mutex encode_session_teardown_mutex;
constexpr int OWNER_THREAD_TEARDOWN = 1, VUI_PARAMS = 1;
constexpr int AV_CODEC_ID_H264 = 0, AV_CODEC_ID_H265 = 1;

struct packet_t {
  virtual ~packet_t() = default;
  bool is_idr() { return valid_packet; }
};
struct packet_raw_avcodec : packet_t { int av_packet; };
namespace cbs { bool validate_sps(int, int) { return true; } }
struct packet_queue {
  bool ready = false;
  bool peek() { return ready; }
  auto pop() { return std::make_unique<packet_t>(); }
};
namespace mail { constexpr int video_packets = 0; }
namespace safe {
  struct signal_t { bool peek() { return shutdown_requested; } };
  struct mail_raw_t {
    template<class T> auto queue(int) { return std::make_shared<packet_queue>(); }
  };
}

auto make_encode_device(platf::display_t &, const encoder_t &, const config_t &) {
  return std::make_unique<int>();
}
template<class... Args> auto make_encode_session(Args &&...) {
  ++setups;
  clock_now += setup_delay;
  shutdown_requested = cancel_after_setup;
  return std::make_unique<encode_session_t>();
}
struct legacy_session_t { std::unique_ptr<encode_session_t> session; };
template<class... Args> std::optional<legacy_session_t> make_legacy_amf_session_bounded(Args &&...) {
  return std::nullopt;
}
void destroy_legacy_amf_session_bounded(std::unique_ptr<encode_session_t> &, std::string_view) {}
void destroy_encode_session_bounded(std::unique_ptr<encode_session_t> &, std::string_view) {}
bool encode(int64_t, encode_session_t &, const std::shared_ptr<packet_queue> &queue,
            void *, int, int, int) {
  ++submissions;
  clock_now += frame_delay;
  queue->ready = emit_packet;
  return false;
}
"""

CASES = r"""
void require(bool condition, const char *message) {
  if (!condition) { std::cerr << message << '\n'; std::exit(1); }
}

int main() {
  auto display = std::make_shared<platf::display_t>();
  auto run = [&](const encoder_t &encoder, config_t config, bool output = true, bool idr = true) {
    clock_now = {};
    setup_delay = 128s;
    frame_delay = 30s;
    setups = submissions = 0;
    emit_packet = output;
    valid_packet = idr;
    shutdown_requested = false;
    safe::signal_t shutdown;
    bool amf_retry = false;
    return validate_config(display, encoder, config, &shutdown, {}, amf_retry);
  };

  require(run(nvenc, {1, 1}) == VUI_PARAMS && setups == 1 && submissions == 1,
          "Slow Main10 setup must still submit and verify a frame");
  require(run(nvenc, {1, 1}, false) == -1 && setups == 3 && submissions == 2,
          "Main10 retries must share one submission deadline");
  require(run(nvenc, {1, 1}, true, false) == -1 && submissions > 0,
          "Main10 remains unsupported if the probe receives an invalid packet");
  require(run(nvenc, {1, 0}) == -1 && submissions == 0,
          "NVENC SDR keeps its existing deadline");
  require(run(other_encoder, {1, 1}) == -1 && submissions == 0,
          "Other encoders keep their existing deadlines");
  require(run(amdvce_experimental, {1, 1}) == -1 && setups == 1 && submissions == 0,
          "AMF setup and retries remain subject to the original deadline");
  clock_now = {};
  setups = submissions = 0;
  safe::signal_t shutdown;
  bool amf_retry = false;
  require(validate_config(display, nvenc, {1, 1}, &shutdown, {}, amf_retry, clock_now + 5s) == -1 &&
          setups == 1 && submissions == 0,
          "Main10 must not reset the stream startup budget after slow setup");
  cancel_after_setup = true;
  require(run(nvenc, {1, 1}) == -1 && setups == 1 && submissions == 0,
          "A shutdown during Main10 setup cancels the probe before it submits a frame");
}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("repository", type=Path)
    parser.add_argument("compiler", nargs="+")
    parser.add_argument("--source-file", type=Path)
    args, compiler_flags = parser.parse_known_args()
    source = (args.source_file or args.repository / "src/video.cpp").read_text(encoding="utf-8")
    start = source.index("  int validate_config(")
    end = source.index("\n  }\n", start) + len("\n  }\n")
    probe = source[start:end].replace("std::chrono::steady_clock::now()", "probe_now()")
    with tempfile.TemporaryDirectory() as scratch:
        cpp = Path(scratch) / "probe.cpp"
        exe = Path(scratch) / "probe.exe"
        cpp.write_text(HARNESS + probe + CASES, encoding="utf-8")
        subprocess.run(
            [*args.compiler, *compiler_flags, "-std=c++20", "-Wall", "-Wextra", "-Werror",
             str(cpp), "-pthread", "-o", str(exe)],
            check=True,
        )
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
