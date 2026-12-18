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
#include "src/platform/linux/kmsgrab_pacing.h"
#include <algorithm>
#include <atomic>
#include <array>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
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
  struct img_t {};
}
#define KITTY_WHILE_LOOP(init, condition, body) for (init; condition;) body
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

struct KmsSource {
  struct ImageEvent {
    bool ready = false;
    bool running() const { return true; }
    bool peek() const { return ready; }
    void raise(const std::shared_ptr<platf::img_t> &) { ready = true; }
  } images;
  std::atomic_bool retry_refresh {false};
  bool presentation_pending = false;
  std::optional<std::chrono::steady_clock::time_point> presentation_timestamp;
  platf::kms::pacing::presentation_latch_t presentation_latch;
  bool capture_starved = false;
  int refreshes = 0, idle_callbacks = 0;
  struct {
    bool enabled = false;
    bool event_capture_enabled() const { return enabled; }
  } presentation_mode;
  bool is_event_driven_capture() const { return presentation_mode.enabled; }

  @KMS_REFRESH@

  void tick(std::shared_ptr<platf::img_t> img, bool frame_captured) {
    const bool event_driven_capture = true;
    struct Context { ImageEvent *images; std::atomic_bool *refresh_requested; };
    std::vector<Context> capture_ctxs {{&images, &retry_refresh}};
    struct { std::optional<Context> pop(std::chrono::milliseconds) { return {}; } } contexts;
    auto *capture_ctx_queue = &contexts;
    auto *disp = this;
    auto callback = [&] {
      @CAPTURE_CALLBACK@
    };
    const auto generation = presentation_latch.capture_generation();
    callback();
    refreshes += presentation_latch.capture_generation() != generation;
  }

  bool next_image(bool moving) {
    if (moving) {
      tick(std::make_shared<platf::img_t>(), true);
    }
    for (int i = 0; i < 100 && !images.peek(); ++i) {
      if (presentation_pending) {
        presentation_latch.mark_delivered(presentation_latch.capture_generation());
        presentation_pending = presentation_latch.capture_ready();
        tick(std::make_shared<platf::img_t>(), true);
      } else {
        ++idle_callbacks;
        tick({}, false);
      }
    }
    return std::exchange(images.ready, false);
  }
};

encode_run_result_e attempt(
    const std::vector<Step> &steps, Queue *packets, int &frame_nr,
    [[maybe_unused]] int &consecutive_vaapi_failures, [[maybe_unused]] bool vaapi_session,
    KmsSource &kms) {
  avcodec_encode_session_t driver_session;
  auto *session = &driver_session;
  Stamp frame_timestamp, capture_timestamp, host_processing_timestamp;
  void *channel_data = nullptr;
  const bool native_amf_session = false;
  bool native_amf_runtime_failed = false;
  struct { int encoded = 0; } loop_stats;
  if (steps.front() == "init") return encode_run_result_e::initialization_failed;
  [[maybe_unused]] auto *disp = &kms;
  [[maybe_unused]] auto &refresh_requested = kms.retry_refresh;
  @REQUEST_AFTER_REBUILD@
  @PROGRESS@
  for (auto step : steps) {
    if (step == "rebuild" || step == "display") return encode_run_result_e::completed;
    const bool moving = step.starts_with("moving-");
    if (moving || step.starts_with("idle-")) {
      if (!kms.next_image(moving)) {
        kms.capture_starved = true;
        return encode_run_result_e::completed;
      }
      step.remove_prefix(moving ? 7 : 5);
    }
    driver_session.avcodec_ctx->step = step;
    [[maybe_unused]] const bool placeholder_input = step == "buffer-placeholder";
    auto *img = &step;
    @CONVERT_FAILURE@
    @SUBMIT@
  }
  return native_amf_runtime_failed ? encode_run_result_e::native_amf_failed : encode_run_result_e::completed;
}

std::chrono::steady_clock::time_point retry_now;

struct Capture {
  struct SourceContext {
    struct {
      unsigned changes = 0;
      unsigned generation() const { return changes; }
    } reinit_event;
  } source_ctx;

  struct Shutdown {
    Capture &capture;
    bool stopping = false, stop_on_wait = false;
    int reinit_attempt = 0, leases_at_reinit = 0;
    std::vector<int> delays;
    std::chrono::steady_clock::time_point wait_start;
    bool first_wait = true;

    void view(std::chrono::steady_clock::duration delay) {
      if (first_wait) {
        first_wait = false;
        wait_start = retry_now;
        delays.push_back(0);
      }
      if (stop_on_wait) {
        stopping = true;
        return;
      }
      if (capture.attempts == reinit_attempt && retry_now < wait_start + 10ms &&
          retry_now + delay >= wait_start + 10ms) {
        // Model reinit completing before the next poll once the only lease
        // belongs to the capture worker.
        leases_at_reinit = capture.producer_display.use_count();
        ++capture.source_ctx.reinit_event.changes;
      }
      retry_now += delay;
      delays.back() = std::chrono::duration_cast<std::chrono::milliseconds>(retry_now - wait_start).count();
    }
    explicit Shutdown(Capture &capture): capture {capture} {}
  } shutdown {*this};

  std::shared_ptr<int> producer_display = std::make_shared<int>(0);
  KmsSource kms;
  Queue queue;
  int attempts = 0, frame_nr = 1;

  void run(const std::vector<std::vector<Step>> &script, bool vaapi) {
    const struct { platf::mem_type_e dev_type; } formats {
      vaapi ? platf::mem_type_e::vaapi : platf::mem_type_e::other
    };
    [[maybe_unused]] const struct { decltype(&formats) platform_formats; } session_encoder {&formats};
    auto *shutdown_event = &shutdown;
    int consecutive_vaapi_failures = 0;
    for (const auto &steps : script) {
      if (shutdown.stopping) return;
      auto display = producer_display;
      const auto encode_result = attempt(steps, &queue, frame_nr, consecutive_vaapi_failures, vaapi, kms);
      ++attempts;
      if (kms.capture_starved) return;
      shutdown.first_wait = true;
      const auto initialization_cancelled = [&]() {
        return shutdown_event->stopping || std::find(steps.begin(), steps.end(), "reinit-during-import") != steps.end();
      };
      @RECOVERY@
    }
  }
};

int main(int argc, char **argv) {
  Capture capture;
  const Step mode = argv[1];
  capture.shutdown.stop_on_wait = mode == "stop";
  if (mode == "reinit-first") capture.shutdown.reinit_attempt = 1;
  if (mode == "reinit-second") capture.shutdown.reinit_attempt = 2;
  capture.kms.presentation_mode.enabled = mode == "kms";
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
  std::cout << '\n' << capture.shutdown.leases_at_reinit << ' '
            << capture.kms.refreshes << ' ' << capture.kms.idle_callbacks << '\n';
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
        capture = between(source, "auto push_captured_image_callback = ", "auto status = disp->capture(")
        callback = capture.split("#endif", 1)[1]
        input_only_end = "          std::this_thread::sleep_for(300ms);\n        }\n      }\n    }\n"
        after_input_only = run.split(input_only_end, 1)[1]
        kms = (root / "src/platform/linux/kmsgrab.cpp").read_text()
        snippets = {
            "KMS_REFRESH": between(kms, "      void request_refresh() override {", "      [[nodiscard]] bool is_event_driven_capture").replace(" override", ""),
            "CAPTURE_CALLBACK": callback[:callback.index("        if (!capture_ctx_queue->running())")],
            "REQUEST_AFTER_REBUILD": after_input_only[:after_input_only.index("    std::optional<std::chrono::steady_clock::time_point> encode_frame_timestamp;")],
            "AVCODEC": between(source, "  int encode_avcodec(", "  int encode_nvenc("),
            "ENCODE": between(source, "  int encode(\n", "#ifdef SUNSHINE_ENABLE_NV_TRUEHDR"),
            "RESULT": between(source, "  enum class encode_run_result_e", "  encode_run_result_e encode_run("),
            "PROGRESS": next((line for line in run.splitlines() if "std::optional<int64_t> first_vaapi_capture_pts;" in line), ""),
            "CONVERT_FAILURE": between(run, "          if (session->convert(*img))", "          // Direct WGC input"),
            "SUBMIT": submit[:submit.index("      // A dropped submission")],
            "RECOVERY": between(
                outer, "      if (encode_result == encode_run_result_e::native_nvenc_identity_failed)", "#ifdef _WIN32",
            ).replace("std::chrono::steady_clock::now()", "retry_now"),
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
            [os.environ.get("CXX", "c++"), "-std=c++23", "-Wall", "-Wextra", "-Werror", "-I", root, cpp, "-o", cls.binary],
            check=True,
        )

    def run_with_metrics(self, *steps, mode="vaapi"):
        run = subprocess.run([self.binary, mode, *steps], check=True, capture_output=True, text=True)
        attempts, delays, packets, metrics = run.stdout.splitlines()
        output = int(attempts), list(map(int, delays.split())), list(map(int, packets.split()))
        return output, tuple(map(int, metrics.split()))

    def run_script(self, *steps, mode="vaapi"):
        return self.run_with_metrics(*steps, mode=mode)[0]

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
        self.assertEqual(self.run_script("import", "frame", mode="stop"), (1, [0], []))

    def test_backoff_display_reinit(self):
        for mode, steps, delays in (
            ("reinit-first", ("import", "frame"), [10]),
            ("reinit-second", ("import", "import", "frame"), [100, 10]),
        ):
            with self.subTest(mode=mode):
                output, (leases, _, _) = self.run_with_metrics(*steps, mode=mode)
                self.assertEqual((output, leases), ((len(steps), delays, [1]), 1))

    def test_idle_kms_retry_recovers_after_transient_failure(self):
        output, (_, refreshes, idle_callbacks) = self.run_with_metrics(
            "moving-frame,moving-import", "idle-frame", mode="kms",
        )
        self.assertEqual((output, refreshes, idle_callbacks), ((2, [100], [1, 2]), 1, 1))

    def test_idle_kms_retry_is_bounded_when_failures_persist(self):
        for failure in ("import", "submit"):
            with self.subTest(failure=failure):
                output, (_, refreshes, idle_callbacks) = self.run_with_metrics(
                    f"moving-frame,moving-{failure}", f"idle-{failure}", f"idle-{failure}", "idle-frame", mode="kms",
                )
                self.assertEqual((output, refreshes, idle_callbacks), ((3, [100, 200], [1]), 2, 2))

    def test_moving_kms_satisfies_retry_without_forced_refresh(self):
        output, (_, refreshes, idle_callbacks) = self.run_with_metrics(
            "moving-frame,moving-import", "moving-frame", mode="kms",
        )
        self.assertEqual((output, refreshes, idle_callbacks), ((2, [100], [1, 2]), 0, 0))


if __name__ == "__main__":
    unittest.main()
