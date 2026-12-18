"""Run the production VAAPI retry path with fake capture, FFmpeg and waits."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest


def between(source, start, end):
    start = source.index(start)
    return source[start:source.index(end, start)]


HARNESS = r"""
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

using namespace std::literals;
using Stamp = std::optional<std::chrono::steady_clock::time_point>;
using Step = std::string_view;
#define BOOST_LOG(level) std::clog
#define AVERROR(error) (-(error))
constexpr int AV_ERROR_MAX_STRING_SIZE = 32, AVERROR_EOF = -99, AV_PKT_FLAG_KEY = 1, AV_FRAME_FLAG_KEY = 1;
constexpr int64_t AV_NOPTS_VALUE = INT64_MIN;

namespace platf {
  enum class mem_type_e { vaapi, other };
}
namespace logging {
  template<class T> struct min_max_avg_periodic_logger {
    min_max_avg_periodic_logger(auto...) {}
    void collect_and_log(T) {}
  };
}
constexpr int debug = 0;

struct Frame { int64_t pts = 0; int flags = 0; };
struct Packet { int64_t pts = 0; int flags = 0; };
struct Driver {
  Step step;
  int64_t pts = 0;
  bool emitted = false;
};
int avcodec_send_frame(Driver *driver, Frame *frame) {
  driver->pts = frame->pts;
  driver->emitted = false;
  return driver->step == "submit" ? -1 : 0;
}
int avcodec_receive_packet(Driver *driver, Packet *packet) {
  if (driver->emitted || driver->step.starts_with("buffer")) return AVERROR(EAGAIN);
  driver->emitted = true;
  packet->pts = driver->pts - (driver->step == "delayed");
  return 0;
}
const char *av_make_error_string(char *, int, int) { return "fake driver failure"; }

struct packet_raw_avcodec {
  Packet storage;
  Packet *av_packet = &storage;
  Stamp frame_timestamp, capture_timestamp, host_processing_timestamp, packet_enqueue_timestamp;
  std::vector<std::pair<std::string_view, std::string_view>> *replacements = nullptr;
  void *channel_data = nullptr;
};
using packet_t = std::unique_ptr<packet_raw_avcodec>;
struct Queue {
  std::vector<int64_t> output;
  void raise(packet_t packet) { output.push_back(packet->av_packet->pts); }
};
namespace safe {
  struct mail_raw_t { template<class T> using queue_t = Queue *; };
}
namespace webrtc_stream {
  bool has_active_sessions() { return false; }
  void submit_video_packet(const packet_raw_avcodec &) {}
}

struct encode_session_t { virtual ~encode_session_t() = default; };
struct avcodec_encode_session_t : encode_session_t {
  std::unique_ptr<Driver> avcodec_ctx = std::make_unique<Driver>();
  struct Device { Frame storage; Frame *frame = &storage; } storage;
  Device *device = &storage;
  struct Nal { std::array<char, 1> old {}, _new {}; } sps, vps;
  std::vector<std::pair<std::string_view, std::string_view>> replacements;
  int inject = 0;
  int convert(Step step) { return step == "import" || step == "reinit-during-import"; }
};
struct nvenc_encode_session_t : encode_session_t {};
struct amf_encode_session_t : encode_session_t {};
int encode_nvenc(auto&&...) { return 0; }
int encode_amf(auto&&...) { return 0; }
namespace cbs {
  auto make_sps_h264(Driver *, Packet *) { return avcodec_encode_session_t{}; }
  auto make_sps_hevc(Driver *, Packet *) { return avcodec_encode_session_t{}; }
}

@AVCODEC@
@ENCODE@
@RESULT@

encode_run_result_e attempt(
    const std::vector<Step> &steps, Queue *packets, int &frame_nr,
    [[maybe_unused]] int &consecutive_vaapi_failures, [[maybe_unused]] bool vaapi_session) {
  avcodec_encode_session_t driver_session;
  auto *session = &driver_session;
  Stamp frame_timestamp, capture_timestamp, host_processing_timestamp;
  void *channel_data = nullptr;
  const bool native_amf_session = false;
  bool native_amf_runtime_failed = false;
  struct { int encoded = 0; } loop_stats;
  @PROGRESS@
  for (auto step : steps) {
    if (step == "init") return encode_run_result_e::initialization_failed;
    if (step == "rebuild" || step == "display") return encode_run_result_e::completed;
    driver_session.avcodec_ctx->step = step;
    [[maybe_unused]] const bool placeholder_input = step == "buffer-placeholder";
    auto *img = &step;
    @CONVERT_FAILURE@
    @SUBMIT@
  }
  return native_amf_runtime_failed ? encode_run_result_e::native_amf_failed : encode_run_result_e::completed;
}

struct Capture {
  struct {
    bool stopping = false, stop_on_wait = false;
    std::vector<int> delays;
    void view(std::chrono::milliseconds delay) {
      delays.push_back(delay.count());
      stopping = stop_on_wait;
    }
  } shutdown;
  Queue queue;
  int attempts = 0, frame_nr = 1;

  void run(const std::vector<std::vector<Step>> &script, bool vaapi) {
    const struct { platf::mem_type_e dev_type; } formats {
      vaapi ? platf::mem_type_e::vaapi : platf::mem_type_e::other
    };
    [[maybe_unused]] const struct { decltype(&formats) platform_formats; } session_encoder {&formats};
    [[maybe_unused]] auto *shutdown_event = &shutdown;
    int consecutive_vaapi_failures = 0;
    for (const auto &steps : script) {
      if (shutdown.stopping) return;
      const auto encode_result = attempt(steps, &queue, frame_nr, consecutive_vaapi_failures, vaapi);
      ++attempts;
      [[maybe_unused]] const auto initialization_cancelled = [&]() {
        return std::find(steps.begin(), steps.end(), "reinit-during-import") != steps.end();
      };
      @RECOVERY@
    }
  }
};

int main(int argc, char **argv) {
  Capture capture;
  const Step mode = argv[1];
  capture.shutdown.stop_on_wait = mode == "stop";
  std::vector<std::vector<Step>> script;
  for (int i = 2; i < argc; ++i) {
    Step steps = argv[i];
    auto &attempt_steps = script.emplace_back();
    for (auto comma = steps.find(','); comma != Step::npos; comma = steps.find(',')) {
      attempt_steps.push_back(steps.substr(0, comma));
      steps.remove_prefix(comma + 1);
    }
    attempt_steps.push_back(steps);
  }
  capture.run(script, mode != "other");
  std::cout << capture.attempts << '\n';
  for (auto delay : capture.shutdown.delays) std::cout << delay << ' ';
  std::cout << '\n';
  for (auto pts : capture.queue.output) std::cout << pts << ' ';
  std::cout << '\n';
}
"""


class VaapiPersistentFailureRecovery(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        root = Path(__file__).resolve().parents[4]
        source = (root / "src/video.cpp").read_text()
        run = between(source, "  encode_run_result_e encode_run(", "  input::touch_port_t make_port(")
        outer = between(source, "  void capture_async(", "  void capture(")
        before_submit = "        ++loop_stats.gate_skipped;\n        continue;\n      }\n"
        submit = run.split(before_submit, 1)[1]
        snippets = {
            "AVCODEC": between(source, "  int encode_avcodec(", "  int encode_nvenc("),
            "ENCODE": between(source, "  int encode(\n", "#ifdef SUNSHINE_ENABLE_NV_TRUEHDR"),
            "RESULT": between(source, "  enum class encode_run_result_e", "  encode_run_result_e encode_run("),
            "PROGRESS": next((line for line in run.splitlines() if "std::optional<int64_t> first_vaapi_capture_pts;" in line), ""),
            "CONVERT_FAILURE": between(run, "          if (session->convert(*img))", "          // Direct WGC input"),
            "SUBMIT": submit[:submit.index("      // A dropped submission")],
            "RECOVERY": between(outer, "      if (encode_result == encode_run_result_e::native_nvenc_identity_failed)", "#ifdef _WIN32"),
        }
        program = HARNESS
        for key, value in snippets.items():
            program = program.replace(f"@{key}@", value)
        temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temp.cleanup)
        cpp = Path(temp.name) / "fixture.cpp"
        cls.binary = cpp.with_suffix("")
        cpp.write_text(program)
        subprocess.run(
            [os.environ.get("CXX", "c++"), "-std=c++23", "-Wall", "-Wextra", "-Werror", cpp, "-o", cls.binary],
            check=True,
        )

    def run_script(self, *steps, mode="vaapi"):
        run = subprocess.run([self.binary, mode, *steps], check=True, capture_output=True, text=True)
        attempts, delays, packets = run.stdout.splitlines()
        return int(attempts), list(map(int, delays.split())), list(map(int, packets.split()))

    def test_persistent_import_rejection(self):
        self.assertEqual(self.run_script(*["import"] * 6), (3, [100, 200], []))

    def test_persistent_submission_failure(self):
        self.assertEqual(self.run_script(*["submit"] * 6), (3, [100, 200], []))

    def test_transient_import_recovery_and_later_failures(self):
        self.assertEqual(self.run_script("import", "frame"), (2, [100], [1]))
        self.assertEqual(
            self.run_script("import", "buffer,delayed,submit", "import", "import", "frame"),
            (4, [100, 100, 200], [1]),
        )

    def test_buffered_input_and_delayed_placeholder_do_not_reset_budget(self):
        self.assertEqual(
            self.run_script("import", "buffer-placeholder,delayed,submit", "buffer,submit", "frame"),
            (3, [100, 200], [1]),
        )

    def test_failed_initialization_after_runtime_failure_uses_same_budget(self):
        self.assertEqual(self.run_script("submit", "init", "init", "frame"), (3, [100, 200], []))

    def test_display_and_bitrate_rebuilds_do_not_consume_retry_attempts(self):
        self.assertEqual(self.run_script("rebuild", "display", "reinit-during-import", "frame"), (4, [], [1]))
        self.assertEqual(self.run_script("import", "rebuild", "display", "import", "frame"), (5, [100, 200], [1]))
        self.assertEqual(self.run_script(*["submit"] * 4, mode="other"), (4, [], []))

    def test_shutdown_interrupts_backoff(self):
        self.assertEqual(self.run_script("import", "frame", mode="stop"), (1, [100], []))


if __name__ == "__main__":
    unittest.main()
