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
#include "src/platform/linux/kmsgrab_framebuffer.h"
#include "src/platform/linux/kmsgrab_pacing.h"
#include "src/video_capture_qualification.h"
#include <algorithm>
#include <atomic>
#include <barrier>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <iostream>
#include <latch>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace std::literals;
using video::frame_qualification_t;
namespace pacing = platf::kms::pacing;
using Clock = std::chrono::steady_clock;
using Stamp = std::optional<Clock::time_point>;
using Step = std::string_view;
Clock::time_point retry_now;
std::function<void()> before_retry_clock_read;
Clock::time_point read_retry_clock() {
  if (before_retry_clock_read) before_retry_clock_read();
  return retry_now;
}
#define BOOST_LOG(level) std::clog
#define AVERROR(error) (-(error))
constexpr int AV_ERROR_MAX_STRING_SIZE = 32, AVERROR_EOF = -99, AV_PKT_FLAG_KEY = 1, AV_FRAME_FLAG_KEY = 1;
constexpr int64_t AV_NOPTS_VALUE = INT64_MIN;

namespace platf {
  enum class mem_type_e { vaapi, other };
  struct img_t {
    std::uint64_t sequence = 0;
    int sd = 0;
    Stamp frame_timestamp {};
    std::uint64_t presentation_sequence = 0;
    Step step {};
  };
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
struct Packet { int64_t pts = 0; int flags = 0; int size = 1; };
struct Driver {
  Step step;
  int64_t pts = 0;
  bool emitted = false;
  std::function<void()> on_submit;
};
int avcodec_send_frame(Driver *driver, Frame *frame) {
  if (!frame) {
    driver->step = "drain";
    return 0;
  }
  driver->pts = frame->pts;
  driver->emitted = false;
  if (driver->on_submit) std::exchange(driver->on_submit, {})();
  return driver->step == "submit" ? -1 : 0;
}
int avcodec_receive_packet(Driver *driver, Packet *packet) {
  if (driver->emitted || driver->step.starts_with("buffer")) return AVERROR(EAGAIN);
  if (driver->step == "receive") return -1;
  driver->emitted = true;
  packet->pts = driver->pts - (driver->step == "delayed");
  if (driver->step == "empty") packet->size = 0;
  return 0;
}
const char *av_make_error_string(char *, int, int) { return "fake driver failure"; }

struct packet_raw_avcodec {
  Packet storage;
  Packet *av_packet = &storage;
  int64_t frame_index() const { return av_packet->pts; }
  int data_size() const { return av_packet->size; }
  Stamp frame_timestamp, capture_timestamp, host_processing_timestamp, packet_enqueue_timestamp;
  std::vector<std::pair<std::string_view, std::string_view>> *replacements = nullptr;
  void *channel_data = nullptr;
};
using packet_t = std::unique_ptr<packet_raw_avcodec>;
struct Queue {
  std::vector<int64_t> output;
  std::vector<int64_t> capture_times;
  void raise(packet_t packet) {
    output.push_back(packet->av_packet->pts);
    if (packet->capture_timestamp) {
      capture_times.push_back(std::chrono::duration_cast<std::chrono::milliseconds>(
        packet->capture_timestamp->time_since_epoch()).count());
    }
  }
};
namespace safe {
  struct mail_raw_t { template<class T> using queue_t = Queue *; };
}
namespace util {
  // The production event uses the shared pointer itself as its optional value.
  template<class T> using optional_t = T;
  template<class T> constexpr auto false_v = nullptr;
}
namespace safe {
  @IMAGE_EVENT@
}
namespace webrtc_stream {
  bool has_active_sessions() { return false; }
  void submit_video_packet(const packet_raw_avcodec &) {}
}

struct encode_session_t { virtual ~encode_session_t() = default; };
struct avcodec_encode_session_t : encode_session_t {
  std::unique_ptr<Driver> avcodec_ctx = std::make_unique<Driver>();
  video::submitted_qualifications_t submitted_qualifications;
  struct Device { Frame storage; Frame *frame = &storage; } storage;
  Device *device = &storage;
  struct Nal { std::array<char, 1> old {}, _new {}; } sps, vps;
  std::vector<std::pair<std::string_view, std::string_view>> replacements;
  int inject = 0;
  int convert(const platf::img_t &img) { return img.step == "import" || img.step == "reinit-during-import"; }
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
@BOOTSTRAP_STATE@

int drain_captured_frame() {
  struct Ticket : platf::capture_qualification_t {
    unsigned qualified = 0;
    std::uint32_t submitted(platf::capture_route_e) noexcept override { return 7; }
    void encoded(std::uint32_t generation) noexcept override { qualified = generation; }
    void cancel() noexcept override {}
  };
  auto ticket = std::make_shared<Ticket>();
  const auto qualification = video::matching_qualification(ticket, ticket, platf::capture_route_e::direct);
  avcodec_encode_session_t session;
  session.avcodec_ctx->step = "buffer";
  Queue queue;
  auto *packets = &queue;
  int64_t output_pts = AV_NOPTS_VALUE;
  if (encode(42, session, packets, nullptr, {}, {}, {}, qualification, &output_pts)) return 1;
  if (ticket->qualified || output_pts != AV_NOPTS_VALUE || !queue.output.empty()) return 2;
  if (encode_avcodec(42, session, packets, nullptr, {}, {}, {}, {}, true)) return 3;
  if (session.avcodec_ctx->step != "drain" || queue.output.size() != 1) return 4;
  std::cout << queue.output.front() << ' ' << ticket->qualified << '\n';
  return 0;
}

namespace egl {
  int create_blank(platf::img_t &) { return 0; }
}

struct VaapiTexture {
  std::uint64_t sequence = 0;
  int rgb = 0;
  struct { int get() const { return 0; } } display, gbm;
  struct {
    std::optional<int> prepare(int, int, int texture) { return texture; }
  } rgb_import;
  int convert(platf::img_t &img) {
    auto &descriptor = img;
    @VAAPI_IMPORT@
    return rgb;
  }
};

using capture_e = enum class CaptureStatus { ok, error, timeout, reinit };
using push_captured_image_cb_t = int;
using pull_free_image_cb_t = int;
namespace linux_capture_status { struct managed_capture_scope { ~managed_capture_scope() {} }; }

struct KmsSource {
  struct ImageEvent : safe::event_t<std::shared_ptr<platf::img_t>> {
    std::function<void()> after_view;
    auto view(std::chrono::milliseconds delay) {
      auto img = safe::event_t<std::shared_ptr<platf::img_t>>::view(delay);
      if (auto finish = std::exchange(after_view, {})) finish();
      return img;
    }
  };
  using img_event_t = std::shared_ptr<ImageEvent>;
  @CAPTURE_IMAGES@
  capture_images_t images {true, retry_now};
  bool presentation_pending = false;
  std::optional<std::chrono::steady_clock::time_point> presentation_timestamp;
  Clock::time_point retained_timestamp {};
  std::uint64_t presentation_sequence = 0, capture_sequence = 0;
  platf::kms::pacing::presentation_latch_t presentation_latch;
  bool capture_starved = false;
  bool queue_after_rejected_import = false;
  int refreshes = 0, idle_callbacks = 0;
  platf::kms::pacing::presentation_mode_t presentation_mode {true};
  mutable int encoder_mode_reads = 0;
  int fixed_rate_calls = 0;
  std::barrier<> *deactivation = nullptr;
  using framebuffer_gap_t = platf::kms::framebuffer_gap_t;
  framebuffer_gap_t framebuffer_gap;
  std::chrono::milliseconds queued_conversion_time {};
  Clock::time_point next_gap_topology_check {};
  int crtc_id = 1;
  std::string capture_output_id = "card0:DP-1";
  std::uint32_t capture_crtc_id = 7;
  std::uint64_t initial_presentation_sequence = 0;
  std::uint64_t sequence_at_reinit = 0;
  struct {
    bool requires_presentation_events() const { return true; }
  } card;
  enum class frame_export_e { ready };
  capture_e wait_for_presentation(std::chrono::milliseconds) { return capture_e::ok; }
  frame_export_e dequeue_presentation_frame() {
    presentation_sequence = sequence_at_reinit;
    return frame_export_e::ready;
  }
  @INITIALIZE_PRESENTATION@

  bool gap_topology_changed() { return false; }
  @GAP_STATUS@
  bool is_event_driven_capture() const {
    ++encoder_mode_reads;
    return presentation_mode.event_capture_enabled();
  }

  capture_e capture_presentation_events(int, int, bool *) {
    deactivation->arrive_and_wait();
    return capture_e::error;
  }
  capture_e capture_fixed_rate(int, int, bool *) {
    ++fixed_rate_calls;
    return capture_e::ok;
  }

  @KMS_CAPTURE@
  @KMS_REFRESH@

  struct Context { capture_images_t *images; };
  std::vector<Context> capture_ctxs {{&images}};
  struct ContextQueue {
    std::optional<Context> pending;
    auto pop(std::chrono::milliseconds) { return std::exchange(pending, std::nullopt); }
    bool running() const { return true; }
  };

  void discard_replaced_images(auto *display_wp) {
    ContextQueue contexts;
    auto *capture_ctx_queue = &contexts;
    @DRAIN_OLD_IMAGES@
  }

  void tick(std::shared_ptr<platf::img_t> img, bool frame_captured, std::optional<Context> joining = {}) {
    const bool event_driven_capture = presentation_mode.event_capture_enabled();
    ContextQueue contexts {joining};
    auto *capture_ctx_queue = &contexts;
    auto *disp = this;
    auto callback = [&] {
      @CAPTURE_CALLBACK@
    };
    const auto generation = presentation_latch.capture_generation();
    callback();
    refreshes += presentation_latch.capture_generation() != generation;
  }

  void export_presentation(std::shared_ptr<platf::img_t> img = std::make_shared<platf::img_t>()) {
    img->sequence = ++capture_sequence;
    img->frame_timestamp = retained_timestamp;
    if (presentation_mode.event_capture_enabled()) {
      img->presentation_sequence = presentation_sequence;
    }
    tick(std::move(img), true);
  }

  void present_next_frame(std::shared_ptr<platf::img_t> img = std::make_shared<platf::img_t>()) {
    ++presentation_sequence;
    retained_timestamp += 1ms;
    export_presentation(std::move(img));
  }

  void deliver_pending_presentation() {
    presentation_latch.mark_delivered(presentation_latch.capture_generation());
    presentation_pending = presentation_latch.capture_ready();
    export_presentation();
  }

  auto next_image(bool moving, bool start_gap, [[maybe_unused]] bool vaapi_session) {
    if (moving || start_gap) {
      present_next_frame();
    }
    if (start_gap) {
      framebuffer_status(framebuffer_gap_t::frame_e::missing);
      ++idle_callbacks;
      tick({}, false);
      retry_now += queued_conversion_time;
    }
    for (int i = 0; i < 100 && !images.peek(); ++i) {
      if (presentation_pending) {
        deliver_pending_presentation();
      } else {
        ++idle_callbacks;
        tick({}, false);
      }
    }
    [[maybe_unused]] const auto *disp = this;
    auto *images = &this->images;
    const auto image_wait_budget = 0ms;
    @POP_CAPTURE_IMAGE@
    return img;
  }

  void publish_frame(int sequence, Stamp timestamp = {}) {
    tick(std::make_shared<platf::img_t>(platf::img_t{static_cast<unsigned>(sequence), sequence, timestamp}), true);
  }
};

using capture_images_t = KmsSource::capture_images_t;

void request_retry_image(KmsSource &kms, bool vaapi_session) {
  [[maybe_unused]] auto *disp = &kms;
  auto *images = &kms.images;
  @REQUEST_AFTER_REBUILD@
}

int returning_output_admission(Step mode) {
  KmsSource::capture_images_t images {true, retry_now};
  const auto publish = [&](Step output, std::uint64_t sequence, int timestamp_ms) {
    auto img = std::make_shared<platf::img_t>();
    img->presentation_sequence = sequence;
    img->frame_timestamp = Clock::time_point {std::chrono::milliseconds {timestamp_ms}};
    images.raise(img, 7, sequence, output);
  };
  images.set_vaapi_capture_output("A");
  if (mode.starts_with("empty-return-")) {
    publish("A", 2, 11);
    images.pop_vaapi_frame(0ms);
    images.remember_vaapi_rejection({7, {2, Clock::time_point {11ms}}});
    images.discard();
    images.set_vaapi_capture_output("B");
    images.discard();  // B's selected capture never published a framebuffer.
    if (mode.find("third") != Step::npos) {
      images.set_vaapi_capture_output("C");
      images.discard();
    }
    const bool early = mode.find("early") != Step::npos;
    if (!early) images.set_vaapi_capture_output("A");
    if (mode.ends_with("-new")) publish("A", 3, 120);
    if (mode.ends_with("-retained")) publish("A", 2, 11);
    if (early) images.set_vaapi_capture_output("A");
    if (mode == "empty-return-exact") publish("A", 2, 11);
    std::cout << images.vaapi_frame_published_by(Clock::time_point {200ms}) << '\n';
    return 0;
  }
  publish("A", 11, 11);
  images.pop_vaapi_frame(0ms);
  images.remember_vaapi_rejection({7, {11, Clock::time_point {11ms}}});
  images.discard();
  if (mode == "published-roundtrip") {
    publish("B", 1, 50);  // The encoder never selects B.
    images.discard();
  }
  publish("A", 11, 11);
  const bool replay_eligible = images.vaapi_frame_published_by(Clock::time_point {200ms});
  publish("A", 12, 160);
  std::cout << replay_eligible << ' ' << images.vaapi_frame_published_by(Clock::time_point {200ms}) << '\n';
  return 0;
}

int unclaimed_reopen_deadline(Step mode) {
  KmsSource::capture_images_t images {true, retry_now};
  const auto publish = [&](Step output, std::uint64_t sequence, int source_ms, std::uint64_t opening) {
    auto img = std::make_shared<platf::img_t>();
    img->presentation_sequence = sequence;
    img->frame_timestamp = Clock::time_point {std::chrono::milliseconds {source_ms}};
    images.raise(img, 7, opening, output);
  };
  images.set_vaapi_capture_output("A");
  retry_now = Clock::time_point {1ms};
  publish("A", 1, 1, 1);
  images.pop_vaapi_frame(0ms);
  if (mode.starts_with("unclaimed-deadline-rejected")) {
    images.remember_vaapi_rejection({7, {1, Clock::time_point {1ms}}});
    const bool advance = mode != "unclaimed-deadline-rejected-same";
    const int sequence = advance ? 2 : 1;
    const int stamp = advance ? 260 : 1;
    retry_now = Clock::time_point {mode == "unclaimed-deadline-rejected-late" ? 310ms : 260ms};
    publish("A", sequence, stamp, 1);
    images.discard();
    retry_now = Clock::time_point {350ms};
    publish("A", sequence, stamp, sequence);
    images.begin_vaapi_attempt();
    std::cout << images.vaapi_frame_published_by(Clock::time_point {300ms}) << ' '
              << images.vaapi_frame_published_by(Clock::time_point {400ms}) << '\n';
    return 0;
  }
  images.discard();
  images.set_vaapi_capture_output("B");
  retry_now = Clock::time_point {10ms};
  publish("B", 1, 10, 1);
  if (mode != "unclaimed-deadline-retained") {
    if (mode == "unclaimed-deadline-opening") images.discard();
    retry_now = Clock::time_point {mode == "unclaimed-deadline-late" ? 310ms : 260ms};
    publish("B", 2, 260, mode == "unclaimed-deadline-opening" ? 2 : 1);
  }
  images.discard();
  if (mode == "unclaimed-deadline-empty") images.discard();
  if (mode == "unclaimed-deadline-peer") {
    retry_now = Clock::time_point {315ms};
    publish("B", 2, 260, 2);
    publish("B", 2, 260, 2);
    images.discard();
  }
  retry_now = Clock::time_point {350ms};
  if (mode == "unclaimed-deadline-stale") {
    publish("C", 1, 350, 1);
  } else if (mode == "unclaimed-deadline-retained") {
    publish("B", 1, 10, 1);
  } else {
    publish("B", 2, 260, 2);
  }
  images.begin_vaapi_attempt();
  std::cout << images.vaapi_frame_published_by(Clock::time_point {300ms}) << ' '
            << images.vaapi_frame_published_by(Clock::time_point {400ms}) << '\n';
  return 0;
}

namespace util {
  template<class F> struct fail_guard {
    F action;
    ~fail_guard() { action(); }
  };
}

struct RtpSession {
  struct {
    @RTP_SESSION@
    std::optional<int> cipher;
  } video {};
  struct {
    std::atomic<std::size_t> packets_sent {0}, bytes_sent {0};
  } stats;
};

struct RtpFrame { std::uint32_t tick; Stamp source_stamp; bool repeated; };

RtpFrame send_frame(RtpSession *session, Stamp source_stamp, Clock::time_point ratecontrol_next_frame_start = {}) {
  packet_raw_avcodec data;
  data.frame_timestamp = source_stamp;
  auto *packet = &data;
  const Clock::time_point video_epoch {};
  const std::size_t blocksize = 1400;
  struct video_packet_enc_prefix_t { char bytes[32]; };
  @RTP_ACCOUNT@
  @RTP_STAMP@
  frame_packets_accepted = 1;  // The fake socket accepts the frame.
  return {timestamp, packet->frame_timestamp, frame_is_dupe};
}

int idle_vaapi_retry_after_synthetic_repeat(bool fresh_presentation) {
  KmsSource::capture_images_t healthy_images {true, retry_now};
  KmsSource kms;
  kms.presentation_mode.activate();
  kms.capture_ctxs.push_back({&healthy_images});
  RtpSession recovering, healthy;
  kms.publish_frame(1, Clock::time_point {1000ms});
  send_frame(&recovering, kms.images.pop(0ms)->frame_timestamp);
  const auto first = send_frame(&healthy, healthy_images.pop(0ms)->frame_timestamp);

  const Clock::time_point retained_stamp {1040ms};
  kms.publish_frame(2, retained_stamp);
  kms.images.pop(0ms);  // This consumer's VAAPI import fails.
  const auto last_capture = send_frame(&healthy, healthy_images.pop(0ms)->frame_timestamp);
  const auto repeat = send_frame(&healthy, {}, Clock::time_point {1050ms});
  kms.images.consecutive_vaapi_failures = 1;
  request_retry_image(kms, true);

  const Clock::time_point fresh_stamp {1200ms};
  if (fresh_presentation) {
    kms.publish_frame(3, fresh_stamp);
  } else {
    kms.tick({}, false);
    if (kms.presentation_pending) {
      kms.presentation_latch.mark_delivered(kms.presentation_latch.capture_generation());
      kms.presentation_pending = kms.presentation_latch.capture_ready();
      kms.publish_frame(2, retained_stamp);
    }
  }
  const auto retry_image = kms.images.pop(0ms);
  const auto peer_image = healthy_images.pop(0ms);
  if (!retry_image || !peer_image) return 1;
  kms.tick({}, false);  // Both consumers already took the image.
  const auto retry = send_frame(&recovering, retry_image->frame_timestamp);
  const auto peer = send_frame(&healthy, peer_image->frame_timestamp);
  std::cout << kms.refreshes << ' ' << retry_image->sequence << ' ' << peer_image->sequence << '\n'
            << first.tick << ' ' << last_capture.tick << ' ' << repeat.tick << ' ' << peer.tick << ' ' << retry.tick << '\n'
            << repeat.repeated << ' ' << peer.repeated << ' '
            << (peer.source_stamp == (fresh_presentation ? fresh_stamp : retained_stamp)) << '\n';
  return 0;
}

int retry_during_kms_deactivation() {
  KmsSource kms;
  kms.presentation_mode.activate();
  std::barrier start(2);
  kms.deactivation = &start;
  std::jthread retry([&] {
    start.arrive_and_wait();
    kms.images.consecutive_vaapi_failures = 1;
    request_retry_image(kms, true);
  });
  const auto status = kms.capture(0, 0, nullptr);
  retry.join();
  kms.tick({}, false);
  // Report ownership as an ordinary assertion too so the test catches this
  // even on platforms without a usable ThreadSanitizer runtime.
  std::cout << (status == capture_e::error) << ' ' << kms.encoder_mode_reads << ' '
            << kms.fixed_rate_calls << ' ' << kms.refreshes << ' ' << kms.images.refresh_requested.load() << '\n';
  return 0;
}

encode_run_result_e attempt(
    const std::vector<Step> &steps, Queue *packets, int &frame_nr,
    bool vaapi_session, KmsSource &kms) {
  avcodec_encode_session_t driver_session;
  auto *session = &driver_session;
  auto *images = &kms.images;
  frame_qualification_t qualification;
  Stamp frame_timestamp, capture_timestamp, host_processing_timestamp;
  void *channel_data = nullptr;
  const bool native_amf_session = false;
  bool native_amf_runtime_failed = false;
  struct { int encoded = 0; } loop_stats;
  if (steps.front() == "init" || steps.front() == "slow-device" || steps.front() == "init-gap" || steps.front() == "slow-init") {
    if (steps.front() == "init-gap") {
      kms.framebuffer_status(KmsSource::framebuffer_gap_t::frame_e::missing);
    }
    return encode_run_result_e::initialization_failed;
  }
  if (steps.front().starts_with("queued-")) {
    kms.publish_frame(1);
  }
  request_retry_image(kms, vaapi_session);
  @PROGRESS@
  @BOOTSTRAP_INIT@
  for (auto step : steps) {
    if (step == "rebuild" || step == "display") return encode_run_result_e::completed;
    if (step == "idle-callback") {
      ++kms.idle_callbacks;
      kms.tick({}, false);
      continue;
    }
    const bool moving = step.starts_with("moving-");
    const bool queued = step.starts_with("queued-");
    const bool start_gap = step.starts_with("gap-");
    const bool retained = step.starts_with("retained-");
    const bool bootstrap_submit = step.starts_with("bootstrap-");
    std::shared_ptr<platf::img_t> img;
    if (retained) kms.export_presentation();  // A peer refreshes the retained frame.
    if (moving || queued || start_gap || retained || step.starts_with("idle-")) {
      img = kms.next_image(moving, start_gap, vaapi_session);
      if (!img) {
        kms.capture_starved = true;
        return encode_run_result_e::completed;
      }
      step.remove_prefix(step.find('-') + 1);
      if (queued) {
        kms.tick({}, false);
      }
    } else {
      img = std::make_shared<platf::img_t>();
      if (bootstrap_submit) {
        if (!bootstrap_state.should_encode_placeholder() || images->pop_vaapi_frame(0ms)) {
          throw std::logic_error("bootstrap submission requires an empty mailbox before first video");
        }
        step.remove_prefix(std::string_view("bootstrap-").size());
      }
    }
    if (step.ends_with("-with-fresh")) {
      step.remove_suffix(std::string_view("-with-fresh").size());
      if (step == "submit") {
        driver_session.avcodec_ctx->on_submit = [&] { kms.present_next_frame(); };
      } else {
        kms.present_next_frame();  // Capture publishes while the rejected input is in flight.
      }
    }
    frame_timestamp = capture_timestamp = img->frame_timestamp;
    driver_session.avcodec_ctx->step = step;
    const bool placeholder_input = bootstrap_submit || step == "buffer-placeholder";
    img->step = step;
    if (step == "import" && std::exchange(kms.queue_after_rejected_import, false)) {
      ++kms.presentation_sequence;
      kms.export_presentation();
    }
    @CONVERT_FAILURE@
    @SUBMIT@
  }
  return native_amf_runtime_failed ? encode_run_result_e::native_amf_failed : encode_run_result_e::completed;
}

struct Capture {
  enum class Reexport { none, retained, new_crtc, new_crtc_retained, new_timestamp, discard_old_frame };

  struct SourceContext {
    struct {
      unsigned changes = 0;
      unsigned generation() const { return changes; }
    } reinit_event;
  } source_ctx;

  struct Shutdown {
    Capture &capture;
    bool stopping = false, stop_on_wait = false;
    Stamp fresh_at, replacement_at, cancel_at, gap_at;
    Stamp opening_delivery_at;
    bool early_switch = false;
    bool reopen_switch = false, repeat_switch_frame = false, queue_reopen = false;
    bool publish_on_second_reopen = false;
    Stamp oversleep_at;
    bool contend_replacement = false;
    std::latch overwrite_locked {1}, finish_overwrite {1};
    std::jthread replacement;
    Clock::time_point restore_at {};
    std::chrono::nanoseconds gap_poll_interval {};
    std::array<Stamp, 2> peer_joins;
    std::array<KmsSource::capture_images_t, 2> peers {{{true, retry_now}, {true, retry_now}}};
    int reinit_attempt = 0, leases_at_reinit = 0;
    std::chrono::milliseconds reinit_after {10ms};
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
      auto wait_end = retry_now + delay;
      const auto reinit_at = wait_start + reinit_after;
      if (capture.attempts == reinit_attempt && retry_now < reinit_at && wait_end >= reinit_at) {
        retry_now = reinit_at;
        // Model reinit completing before the next poll once the only lease
        // belongs to the capture worker.
        leases_at_reinit = capture.producer_display.use_count();
        if (capture.reexport_on_reinit == Reexport::discard_old_frame) {
          capture.kms.present_next_frame();
          capture.kms.presentation_sequence = 1;
        }
        if (capture.publish_before_reopen) {
          if (capture.reexport_on_reinit == Reexport::retained) {
            capture.kms.presentation_sequence = capture.kms.sequence_at_reinit;
            capture.kms.export_presentation();
          } else {
            capture.kms.presentation_sequence = capture.kms.sequence_at_reinit - 1;
            if (capture.reexport_on_reinit == Reexport::new_crtc) {
              capture.kms.capture_crtc_id = capture.producer_display->capture_crtc_id + 1;
            }
            capture.kms.retained_timestamp = reinit_at - 1ms;
            capture.kms.present_next_frame();
          }
        }
        if (capture.inspect_replacement) capture.kms.publish_frame(1000);
        std::weak_ptr old_display {capture.producer_display};
        capture.kms.discard_replaced_images(&old_display);
        ++capture.source_ctx.reinit_event.changes;
        if (capture.inspect_replacement) {
          if (capture.immediate_replacement) {
            capture.kms.publish_frame(1);
          }
          capture.replacement_ready = true;
        }
        capture.producer_display = std::make_shared<Display>(*capture.producer_display);
        if (capture.switch_output) {
          capture.producer_display->capture_output_id = "card0:DP-2";
          capture.kms.capture_output_id = capture.producer_display->capture_output_id;
        }
        if (capture.reexport_on_reinit != Reexport::none && capture.reexport_on_reinit != Reexport::discard_old_frame) {
          if (capture.reexport_on_reinit == Reexport::new_crtc ||
              capture.reexport_on_reinit == Reexport::new_crtc_retained) {
            ++capture.producer_display->capture_crtc_id;
            capture.kms.capture_crtc_id = capture.producer_display->capture_crtc_id;
          }
          if (capture.reexport_on_reinit == Reexport::new_timestamp ||
              (capture.reexport_on_reinit == Reexport::new_crtc && capture.kms.sequence_at_reinit)) {
            capture.kms.retained_timestamp = reinit_at;
          }
          if (capture.kms.sequence_at_reinit) {
            capture.kms.initialize_presentation_events();
            capture.kms.presentation_sequence += capture.coalesced_presentations;
            capture.kms.retained_timestamp += capture.coalesced_presentations * 1ms;
          }
          if (!opening_delivery_at) capture.kms.export_presentation();
        }
        if (capture.switch_output && capture.reexport_on_reinit == Reexport::none) {
          capture.kms.presentation_sequence = 1;
          capture.kms.export_presentation();
          capture.kms.queue_after_rejected_import = true;
        }
        if (reopen_switch) {
          reopen_switch = false;
          reinit_attempt = 3;
          reinit_after = 150ms;
          if (repeat_switch_frame) capture.reexport_on_reinit = Reexport::new_crtc_retained;
          if (early_switch) {
            // Advance B during backoff, before the encoder selects it.
            retry_now = Clock::time_point {30ms};
            capture.kms.retained_timestamp = retry_now - 1ms;
            capture.kms.present_next_frame();
            capture.kms.sequence_at_reinit = 2;
            capture.reexport_on_reinit = Reexport::retained;
          }
          if (publish_on_second_reopen) {
            capture.publish_before_reopen = true;
            capture.reexport_on_reinit = Reexport::new_timestamp;
            capture.kms.sequence_at_reinit = 2;
          }
          if (!queue_reopen) opening_delivery_at = Clock::time_point {350ms};
        }
      }
      if (oversleep_at == wait_end) {
        wait_end += 6ms;
      }
      advance_capture(wait_end);
      delays.back() = std::chrono::duration_cast<std::chrono::milliseconds>(retry_now - wait_start).count();
    }

    void advance_capture(Clock::time_point wait_end) {
      const auto wait_begin = retry_now;
      if (opening_delivery_at && wait_begin < *opening_delivery_at && wait_end >= *opening_delivery_at) {
        retry_now = *std::exchange(opening_delivery_at, std::nullopt);
        capture.kms.deliver_pending_presentation();
      }
      // A peer can refresh the retained frame while this consumer waits.
      if (fresh_at == Clock::time_point {800ms} &&
          retry_now < Clock::time_point {400ms} && wait_end >= Clock::time_point {400ms}) {
        capture.kms.export_presentation();
      }
      for (std::size_t i = 0; i < peer_joins.size(); ++i) {
        const auto at = peer_joins[i];
        if (at && wait_begin < *at && wait_end >= *at) {
          retry_now = *at;
          capture.kms.tick({}, false, KmsSource::Context {&peers[i]});
          if (capture.kms.presentation_pending) {
            capture.kms.deliver_pending_presentation();
          }
        }
      }
      for (const auto at : {fresh_at, replacement_at}) {
        if (at && wait_begin < *at && wait_end >= *at) {
          retry_now = *at;
          if (contend_replacement && at == fresh_at) {
            // Hold the production event's mutex in the old image's deleter
            // while capture replaces that image at the startup deadline.
            capture.kms.present_next_frame(std::shared_ptr<platf::img_t>(new platf::img_t, [this](auto *img) {
              overwrite_locked.count_down();
              finish_overwrite.wait();
              delete img;
            }));
          } else if (contend_replacement) {
            replacement = std::jthread([&] { capture.kms.present_next_frame(); });
            overwrite_locked.wait();
            capture.kms.images.after_view = [&] {
              finish_overwrite.count_down();
              replacement.join();
            };
          } else {
            capture.kms.present_next_frame();
          }
        }
      }
      while (gap_at && wait_end >= *gap_at) {
        retry_now = *gap_at;
        const auto frame = retry_now >= restore_at ? KmsSource::framebuffer_gap_t::frame_e::acquired :
                                                   KmsSource::framebuffer_gap_t::frame_e::missing;
        if (capture.kms.framebuffer_status(frame) != capture_e::reinit) {
          if (gap_poll_interval == 0ns) {
            gap_at.reset();
          } else {
            *gap_at += gap_poll_interval;
          }
          continue;
        }
        leases_at_reinit = capture.producer_display.use_count();
        std::weak_ptr old_display {capture.producer_display};
        capture.kms.discard_replaced_images(&old_display);
        ++capture.source_ctx.reinit_event.changes;
        capture.kms.framebuffer_gap = {};
        capture.producer_display = std::make_shared<Display>(
          capture.producer_display->capture_output_id, capture.kms.framebuffer_gap.progress()
        );
        capture.kms.presentation_sequence = 1;
        capture.kms.export_presentation();
        gap_at.reset();
      }
      retry_now = wait_end;
      stopping = cancel_at && retry_now >= *cancel_at;
    }
    explicit Shutdown(Capture &capture): capture {capture} {}
  } shutdown {*this};

  struct Display {
    std::string capture_output_id;
    std::shared_ptr<const std::atomic<Clock::time_point>> gap;
    std::uint32_t capture_crtc_id = 7;
    auto framebuffer_gap_progress() const { return gap; }
  };
  KmsSource kms;
  std::shared_ptr<Display> producer_display = std::make_shared<Display>("card0:DP-1", kms.framebuffer_gap.progress());
  Queue queue;
  int attempts = 0, frame_nr = 1;
  bool switch_output = false;
  int coalesced_presentations = 0;
  bool activate_on_reopen = false;
  bool publish_before_reopen = false;
  Reexport reexport_on_reinit = Reexport::none;
  bool inspect_replacement = false, immediate_replacement = false, replacement_ready = false;
  std::chrono::milliseconds slow_init_time {110ms};
  std::chrono::milliseconds teardown_time {};
  Stamp observe_replacement_at;
  std::vector<int> textures;

  void display_replaced() {
    VaapiTexture vaapi;
    if (auto first = kms.images.pop(0ms)) {
      textures.push_back(vaapi.convert(*first));
    }
    for (int sequence = immediate_replacement ? 2 : 1; sequence <= 10; ++sequence) {
      kms.publish_frame(sequence);
      textures.push_back(vaapi.convert(*kms.images.pop(0ms)));
    }
    replacement_ready = false;
  }

  void run(const std::vector<std::vector<Step>> &script, bool vaapi) {
    const struct { platf::mem_type_e dev_type; } formats {
      vaapi ? platf::mem_type_e::vaapi : platf::mem_type_e::other
    };
    const struct { decltype(&formats) platform_formats; } session_encoder {&formats};
    auto *shutdown_event = &shutdown;
    auto *images = &kms.images;
    for (const auto &steps : script) {
      if (shutdown.stopping) return;
      if (activate_on_reopen && attempts == 1) {
        std::weak_ptr old_display {producer_display};
        kms.discard_replaced_images(&old_display);
        ++source_ctx.reinit_event.changes;
        kms.presentation_mode.activate();
        producer_display = std::make_shared<Display>(*producer_display);
        producer_display->capture_output_id = "card0:DP-2";
        kms.capture_output_id = producer_display->capture_output_id;
      }
      if (replacement_ready) display_replaced();
      if (source_ctx.reinit_event.changes && observe_replacement_at) {
        shutdown.advance_capture(*std::exchange(observe_replacement_at, std::nullopt));
      }
      auto display = producer_display;
      @BEFORE_DEVICE@
      if (steps.front() == "slow-device") shutdown.advance_capture(retry_now + 60ms);
      @CAPTURE_OUTPUT@
      if (steps.front() == "slow-init") shutdown.advance_capture(retry_now + slow_init_time);
      const auto encode_result = attempt(steps, &queue, frame_nr, vaapi, kms);
      ++attempts;
      if (attempts == 4 && teardown_time != 0ms && encode_result == encode_run_result_e::vaapi_runtime_failed) {
        // Model capture continuing during synchronous destruction of the failed encoder.
        shutdown.advance_capture(retry_now + teardown_time);
      }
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
  if (mode.starts_with("non-kms")) {
    capture.kms.capture_crtc_id = 0;
    capture.producer_display->capture_crtc_id = 0;
    capture.producer_display->gap.reset();
  }
  capture.shutdown.stop_on_wait = mode == "stop";
  if (mode.ends_with("-reopen") || mode.ends_with("-reopen-early")) {
    if (mode.ends_with("-early")) capture.observe_replacement_at = Clock::time_point {176ms};
    capture.shutdown.reinit_attempt = 2;
    capture.shutdown.fresh_at = Clock::time_point {145ms};
    capture.shutdown.replacement_at = Clock::time_point {175ms};
  }
  if (mode == "kms-established-reopen" || mode == "fixed-to-event") {
    capture.activate_on_reopen = mode == "fixed-to-event";
    if (!capture.activate_on_reopen) {
      capture.shutdown.reinit_attempt = 3;
      capture.observe_replacement_at = Clock::time_point {176ms};
    }
    capture.shutdown.fresh_at = Clock::time_point {145ms};
    capture.shutdown.replacement_at = Clock::time_point {capture.activate_on_reopen ? 350ms : 175ms};
  }
  if (mode.starts_with("kms-established-opening-")) {
    capture.publish_before_reopen = mode.ends_with("-before-discard");
    const bool retained = mode.find("-retained") != Step::npos;
    capture.kms.presentation_sequence = 10;
    capture.kms.retained_timestamp = Clock::time_point {10ms};
    capture.kms.sequence_at_reinit = retained || mode.find("-equal") != Step::npos ? 11 :
      mode.find("-restarted") != Step::npos || mode.find("-reassigned") != Step::npos ? 1 : 12;
    capture.coalesced_presentations = mode.ends_with("-coalesced") ? 1 : 0;
    capture.shutdown.reinit_attempt = 3;
    capture.shutdown.reinit_after = 30ms;
    capture.shutdown.opening_delivery_at = Clock::time_point {150ms};
    capture.reexport_on_reinit = retained || mode.find("-same-time") != Step::npos ?
      Capture::Reexport::retained : mode.find("-reassigned") != Step::npos ?
      Capture::Reexport::new_crtc : Capture::Reexport::new_timestamp;
  }
  if (mode.starts_with("kms-switch-opening-") || mode.starts_with("fixed-switch-opening-")) {
    capture.switch_output = true;
    capture.shutdown.reinit_attempt = 1;
    capture.reexport_on_reinit = Capture::Reexport::new_crtc;
    capture.kms.sequence_at_reinit = 1;
    capture.coalesced_presentations = mode.ends_with("-coalesced") ? 1 : 0;
    // B opens at 10 ms. Delay delivery until its third initialization,
    // or leave its mailbox empty through that failure for the no-input control.
    if (mode.starts_with("kms-switch-opening-reopen-")) {
      capture.shutdown.reopen_switch = true;
      capture.shutdown.early_switch = mode.find("-early") != Step::npos;
      capture.shutdown.repeat_switch_frame = mode.ends_with("-duplicate");
      capture.shutdown.queue_reopen = mode.ends_with("-queued");
      capture.shutdown.publish_on_second_reopen = mode.ends_with("-before-discard");
    } else if (!mode.ends_with("-already-queued")) {
      capture.shutdown.opening_delivery_at = Clock::time_point {mode.ends_with("-empty") ? 500ms : 350ms};
    }
  }
  if (mode.ends_with("-arrival")) capture.shutdown.fresh_at = Clock::time_point {350ms};
  if (mode.ends_with("-old-slot")) capture.shutdown.fresh_at = Clock::time_point {150ms};
  if (mode == "kms-fresh") capture.shutdown.fresh_at = Clock::time_point {800ms};
  if (mode == "kms-late") capture.shutdown.fresh_at = Clock::time_point {2000ms};
  if (mode == "kms-six-seconds") capture.shutdown.fresh_at = Clock::time_point {6000ms};
  if (mode == "kms-after-startup-deadline") capture.shutdown.fresh_at = Clock::time_point {9001ms};
  if (mode.starts_with("kms-peer")) {
    capture.shutdown.peer_joins[0] = Clock::time_point {mode == "kms-peer-early" ? 400ms : 800ms};
    capture.shutdown.cancel_at = Clock::time_point {2500ms};
  }
  if (mode == "kms-peer-failure") {
    capture.shutdown.peer_joins[1] = Clock::time_point {1000ms};
    capture.shutdown.fresh_at = Clock::time_point {1400ms};
  }
  if (mode == "kms-peer-later") capture.shutdown.peer_joins[1] = Clock::time_point {1800ms};
  if (mode == "kms-startup-peer-failure") capture.shutdown.peer_joins[0] = Clock::time_point {4000ms};
  if (mode.starts_with("kms-startup-teardown-") || mode.starts_with("kms-startup-reinit-") ||
      mode.starts_with("kms-startup-reassigned-")) {
    // The startup window ends at 9000 ms, including the 300 ms of backoff.
    capture.shutdown.fresh_at = Clock::time_point {mode.ends_with("-late-only") ? 9005ms : 8995ms};
    if (mode.ends_with("-replaced")) capture.shutdown.replacement_at = Clock::time_point {9005ms};
    if (mode.starts_with("kms-startup-teardown-")) {
      capture.shutdown.peer_joins[0] = Clock::time_point {8900ms};
      capture.teardown_time = 110ms;
    } else {
      capture.shutdown.reinit_attempt = 3;
      capture.shutdown.reinit_after = 8600ms;
      capture.reexport_on_reinit = mode.starts_with("kms-startup-reassigned-") ?
        Capture::Reexport::new_crtc : Capture::Reexport::discard_old_frame;
      capture.observe_replacement_at = Clock::time_point {9010ms};
    }
  }
  if (mode.starts_with("kms-failed-rebuild-")) {
    capture.shutdown.peer_joins[0] = Clock::time_point {50ms};
    if (mode == "kms-failed-rebuild-before") capture.shutdown.fresh_at = Clock::time_point {290ms};
    if (mode == "kms-failed-rebuild-after" || mode == "kms-failed-rebuild-stale") {
      capture.shutdown.fresh_at = Clock::time_point {310ms};
    }
    if (mode == "kms-failed-rebuild-stale") capture.shutdown.peer_joins[1] = Clock::time_point {250ms};
    if (mode.starts_with("kms-failed-rebuild-deadline-")) {
      // Resume at 506 ms, either during the final clock read or after a timed wait.
      if (mode.find("-descheduled-") != Step::npos) {
        before_retry_clock_read = [&] {
          if (retry_now == Clock::time_point {490ms}) {
            capture.shutdown.advance_capture(Clock::time_point {506ms});
          }
        };
      } else {
        capture.shutdown.oversleep_at = Clock::time_point {500ms};
      }
      if (mode.ends_with("-stale")) {
        capture.shutdown.peer_joins[1] = Clock::time_point {495ms};
      } else if (mode.ends_with("-gap")) {
        capture.shutdown.gap_at = Clock::time_point {495ms};
        capture.shutdown.restore_at = Clock::time_point {545ms};
        capture.shutdown.gap_poll_interval = 10ms;
      } else {
        capture.shutdown.fresh_at = Clock::time_point {mode.ends_with("-late") ? 505ms : 495ms};
        if (mode.ends_with("-replaced")) capture.shutdown.replacement_at = Clock::time_point {505ms};
        if (mode.ends_with("-cancel")) capture.shutdown.cancel_at = Clock::time_point {505ms};
      }
    }
    if (mode == "kms-failed-rebuild-cancel") capture.shutdown.cancel_at = Clock::time_point {330ms};
    if (mode == "kms-failed-rebuild-reinit") capture.shutdown.reinit_attempt = 3;
    if (mode == "kms-failed-rebuild-gap") {
      capture.shutdown.gap_at = Clock::time_point {310ms};
      capture.shutdown.restore_at = Clock::time_point {550ms};
      capture.shutdown.gap_poll_interval = 10ms;
    }
    if (mode.starts_with("kms-failed-rebuild-startup-deadline")) {
      if (!mode.ends_with("-initialized") && !mode.ends_with("-new-capture")) {
        capture.shutdown.peer_joins[1] = Clock::time_point {8900ms};
      }
      capture.shutdown.fresh_at = Clock::time_point {
        mode.ends_with("-late") ? 9005ms : mode.ends_with("-deadline") ? 9010ms : 8995ms
      };
      if (mode.ends_with("-replaced") || mode.ends_with("-initialized")) {
        capture.shutdown.replacement_at = Clock::time_point {9005ms};
      }
      if (mode.ends_with("-new-capture")) {
        capture.shutdown.reinit_attempt = 3;
        capture.reexport_on_reinit = Capture::Reexport::discard_old_frame;
        capture.shutdown.fresh_at = Clock::time_point {9005ms};
        capture.slow_init_time = 8700ms;
      }
    }
  }
  if (mode == "kms-startup-contended") {
    capture.shutdown.fresh_at = Clock::time_point {8991ms};
    capture.shutdown.replacement_at = Clock::time_point {9000ms};
    capture.shutdown.contend_replacement = true;
  }
  if (mode == "kms-two-rejected" || mode == "kms-retained-reinit") {
    capture.shutdown.fresh_at = Clock::time_point {400ms};
  }
  if (mode == "kms-hdr-handoff") {
    // Same KMS instance, opened at 1. Metadata changes after rejection
    // of 11 without restarting that CRTC's counter or changing its image.
    capture.kms.initial_presentation_sequence = 1;
    capture.kms.presentation_sequence = 10;
    capture.kms.retained_timestamp = Clock::time_point {10ms};
    capture.shutdown.reinit_attempt = 2;
    capture.reexport_on_reinit = Capture::Reexport::retained;
    capture.shutdown.fresh_at = Clock::time_point {160ms};
  }
  if (mode == "kms-retained-reinit") {
    capture.shutdown.reinit_attempt = 2;
    capture.reexport_on_reinit = Capture::Reexport::retained;
  }
  const bool reassigned_crtc = mode.starts_with("kms-reassigned-crtc");
  const bool recycled_crtc = mode.starts_with("kms-recycled-crtc-");
  const bool live_crtc = mode == "kms-live-crtc";
  if (reassigned_crtc || recycled_crtc || live_crtc || mode == "kms-reused-sequence") {
    capture.shutdown.reinit_attempt = 2;
    capture.reexport_on_reinit = reassigned_crtc ? Capture::Reexport::new_crtc :
      Capture::Reexport::new_timestamp;
    if (mode == "kms-reassigned-crtc-retained") {
      capture.reexport_on_reinit = Capture::Reexport::new_crtc_retained;
    }
    if (mode == "kms-recycled-crtc-retained-at-open" || mode == "kms-recycled-crtc-retained" ||
        mode == "kms-recycled-crtc-descheduled") {
      capture.reexport_on_reinit = Capture::Reexport::retained;
    }
    capture.shutdown.cancel_at = Clock::time_point {800ms};
  }
  if (mode.starts_with("kms-reassigned-crtc-") || recycled_crtc || live_crtc) {
    capture.kms.presentation_sequence = 10;
    capture.kms.retained_timestamp = Clock::time_point {10ms};
    capture.kms.sequence_at_reinit = live_crtc ? 12 : 1;
    if (mode.ends_with("-coalesced")) capture.coalesced_presentations = 1;
    if (mode.ends_with("-equal")) capture.coalesced_presentations = 10;
    if (mode == "kms-recycled-crtc-one-at-open") capture.kms.presentation_sequence = 0;
    if (mode == "kms-recycled-crtc-equal-at-open" || mode == "kms-recycled-crtc-retained-at-open") {
      capture.kms.sequence_at_reinit = 11;
    }
    if (mode.ends_with("-descheduled")) {
      // Initialization fails at 130 ms. Publish while the encoder is paused
      // before its first inspection of the replacement's progress at 146 ms.
      capture.slow_init_time = 20ms;
      capture.shutdown.fresh_at = Clock::time_point {145ms};
      before_retry_clock_read = [&, recovery_clock_reads = 0]() mutable {
        if (capture.attempts == 3 && ++recovery_clock_reads == 2) {
          capture.shutdown.advance_capture(Clock::time_point {146ms});
        }
      };
    }
    if (mode.ends_with("-fresh")) {
      capture.shutdown.fresh_at = Clock::time_point {125ms};
      capture.shutdown.replacement_at = Clock::time_point {135ms};
    }
  }
  if (mode == "kms-cancel") capture.shutdown.cancel_at = Clock::time_point {800ms};
  if (mode == "kms-reinit") capture.shutdown.reinit_attempt = 3;
  if (mode == "kms-display-switch" || mode == "kms-same-output-reinit") {
    capture.shutdown.reinit_attempt = 2;
    capture.switch_output = mode == "kms-display-switch";
  }
  if (mode.starts_with("kms-startup-gap")) {
    capture.shutdown.gap_at = Clock::time_point {mode.ends_with("-early") ? 1000ms : 4500ms};
    capture.shutdown.cancel_at = Clock::time_point {30s};
    if (mode.starts_with("kms-startup-gap-stalled")) {
      capture.shutdown.restore_at = Clock::time_point::max();
    } else if (mode == "kms-startup-gap-boundary") {
      capture.shutdown.gap_poll_interval = 16ms;
      capture.shutdown.restore_at = Clock::time_point {9499ms};
    } else {
      capture.shutdown.gap_poll_interval = 10ms;
      capture.shutdown.restore_at = Clock::time_point {6000ms};
    }
  }
  if (mode.ends_with("-gap-recover")) {
    capture.shutdown.gap_at = capture.shutdown.restore_at = Clock::time_point {450ms};
  }
  if (mode.starts_with("fixed-gap-poll-")) {
    // The gap starts after the first two retry waits. The queued third image
    // fails shortly after that snapshot, and KMS checks on its own cadence.
    const auto gap_started = Clock::time_point {300ms};
    capture.shutdown.gap_poll_interval = platf::kms::pacing::interval_from_frame_rate(60000, 1001);
    capture.shutdown.gap_at = gap_started + capture.shutdown.gap_poll_interval;
    capture.shutdown.restore_at = mode == "fixed-gap-poll-expired" ? Clock::time_point::max() :
      gap_started + (mode == "fixed-gap-poll-early" ? 4800ms : 4999ms);
    capture.kms.queued_conversion_time = mode == "fixed-gap-poll-later-failure" ? 10ms : 1ms;
  }
  if (mode.ends_with("-gap-cancel")) capture.shutdown.cancel_at = Clock::time_point {370ms};
  if (mode == "drain") return drain_captured_frame();
  if (mode == "deactivate") return retry_during_kms_deactivation();
  if (mode == "idle-rtp" || mode == "fresh-rtp") return idle_vaapi_retry_after_synthetic_repeat(mode == "fresh-rtp");
  if (mode.starts_with("empty-return-") || mode == "published-roundtrip" || mode == "direct-replay") {
    return returning_output_admission(mode);
  }
  if (mode.starts_with("unclaimed-deadline-")) return unclaimed_reopen_deadline(mode);
  if (mode.starts_with("reinit-first")) capture.shutdown.reinit_attempt = 1;
  if (mode.starts_with("reinit-second")) capture.shutdown.reinit_attempt = 2;
  capture.inspect_replacement = mode.ends_with("-late") || mode.ends_with("-ready");
  capture.immediate_replacement = mode.ends_with("-ready");
  if (mode.starts_with("kms")) capture.kms.presentation_mode.activate();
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
  for (auto texture : capture.textures) std::cout << texture << ' ';
  std::cout << '\n';
  for (auto time : capture.queue.capture_times) std::cout << time << ' ';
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
        capture = between(source, "auto push_captured_image_callback = ", "auto status = disp->capture(")
        callback = capture.split("#endif", 1)[1]
        input_only_end = "          std::this_thread::sleep_for(300ms);\n        }\n      }\n    }\n"
        after_input_only = run.split(input_only_end, 1)[1]
        kms = (root / "src/platform/linux/kmsgrab.cpp").read_text()
        stream = (root / "src/stream.cpp").read_text()
        vaapi = (root / "src/platform/linux/vaapi.cpp").read_text().split("class va_vram_t:", 1)[1]
        mailbox = (root / "src/thread_safe.h").read_text()
        reinit = source[source.index("auto status = disp->capture("):].split("case platf::capture_e::reinit:", 1)[1]
        snippets = {
            "IMAGE_EVENT": between(mailbox, "  namespace detail {", "  template<class T>\n  class alarm_raw_t"),
            "CAPTURE_IMAGES": between(source, "  struct capture_images_t:", "  struct capture_ctx_t {").replace(
                "std::chrono::steady_clock::now()", "retry_now",
            ),
            "VAAPI_IMPORT": between(vaapi, "      if (descriptor.sequence == 0)", "      sws.load_vram("),
            "DRAIN_OLD_IMAGES": reinit.split("            release_image_pool();", 1)[1].split("#ifdef _WIN32\n            // Every encoder", 1)[0],
            "KMS_CAPTURE": between(kms, "      capture_e capture(", "      bool commit_pending_capture_metadata").replace(" override", ""),
            "KMS_REFRESH": between(kms, "      void request_refresh() override {", "      [[nodiscard]] bool is_event_driven_capture").replace(" override", ""),
            "INITIALIZE_PRESENTATION": between(
                kms, "      void initialize_presentation_events() {", "        presentation_rate_limiter.reset();",
            ) + "      }",
            "GAP_STATUS": between(kms, "      capture_e framebuffer_status(", "\n      /**").replace("std::chrono::steady_clock::now()", "retry_now"),
            "CAPTURE_CALLBACK": callback[:callback.index("        if (!capture_ctx_queue->running())")],
            "REQUEST_AFTER_REBUILD": after_input_only[:after_input_only.index("    std::optional<std::chrono::steady_clock::time_point> encode_frame_timestamp;")],
            "RTP_SESSION": between(stream, "      std::uint32_t lowseq;", "      udp::endpoint peer;"),
            "RTP_ACCOUNT": between(stream, "      std::size_t frame_packets_accepted = 0;", "\n      try {"),
            "RTP_STAMP": between(stream, "        bool frame_is_dupe = false;", "\n        // PyroWave record framing:"),
            "AVCODEC": between(source, "  int encode_avcodec(", "  int encode_nvenc("),
            "ENCODE": between(source, "  int encode(\n", "#ifdef SUNSHINE_ENABLE_NV_TRUEHDR"),
            "RESULT": between(source, "  enum class encode_run_result_e", "  encode_run_result_e encode_run("),
            "BOOTSTRAP_STATE": between(source, "    struct encode_bootstrap_state_t", "    struct probe_cache_key_t"),
            "BOOTSTRAP_INIT": between(run, "    encode_bootstrap_state_t bootstrap_state", "    auto deliver_ready_amf_output"),
            "PROGRESS": between(run, "    std::optional<int64_t> first_vaapi_capture_pts;", "    encode_bootstrap_state_t bootstrap_state"),
            "POP_CAPTURE_IMAGE": between(run, "        auto img = ", "        raise_touch_port_if_geometry_changed(touch_port_event"),
            "CONVERT_FAILURE": between(run, "          if (session->convert(*img))", "          // Direct WGC input"),
            "SUBMIT": submit[:submit.index("      // A dropped submission")],
            "BEFORE_DEVICE": between(outer, "      const auto initialization_deadline", "      initialization_cancel_t initialization_cancelled").split("\n", 1)[1].replace("encoder.platform_formats", "session_encoder.platform_formats"),
            "CAPTURE_OUTPUT": between(outer, "      auto &session_encoder = *enc_ptr;\n", "      // absolute mouse coordinates").split("\n", 1)[1],
            "RECOVERY": between(
                outer, "      if (encode_result == encode_run_result_e::native_nvenc_identity_failed)", "#ifdef _WIN32",
            ).replace("std::chrono::steady_clock::now()", "read_retry_clock()"),
        }
        program = HARNESS
        for key, value in snippets.items():
            program = program.replace(f"@{key}@", value)
        temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temp.cleanup)
        cpp = Path(temp.name) / "fixture.cpp"
        cls.binary = cpp.with_suffix("")
        cpp.write_text(program)
        flags = ["-std=c++23", "-Wall", "-Wextra", "-Werror", "-pthread"]
        if os.environ.get("VAAPI_TEST_TSAN") == "1":
            flags += ["-fsanitize=thread", "-g", "-O1", "-fno-omit-frame-pointer"]
        subprocess.run([os.environ.get("CXX", "c++"), *flags, "-I", root, cpp, "-o", cls.binary], check=True)

    def run_with_metrics(self, *steps, mode="vaapi"):
        attempts, delays, packets, metrics, _, _ = self.run_fixture(mode, *steps)
        output = int(attempts), list(map(int, delays.split())), list(map(int, packets.split()))
        return output, tuple(map(int, metrics.split()))

    def run_fixture(self, *args):
        run = subprocess.run([self.binary, *args], capture_output=True, text=True, timeout=10)
        self.assertEqual(run.returncode, 0, run.stderr)
        return run.stdout.splitlines()

    def run_script(self, *steps, mode="vaapi"):
        return self.run_with_metrics(*steps, mode=mode)[0]

    def test_persistent_import_rejection(self):
        self.assertEqual(self.run_script(*["import"] * 6), (3, [100, 200], []))

    def test_persistent_submission_failure(self):
        self.assertEqual(self.run_script(*["submit"] * 6), (3, [100, 200], []))

    def test_empty_output_does_not_reset_budget(self):
        self.assertEqual(self.run_script("submit", "empty,submit", "submit", "frame"), (3, [100, 200], [2]))

    def test_buffered_capture_qualifies_only_when_drained(self):
        self.assertEqual(self.run_fixture("drain"), ["42 7"])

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

    def test_display_switch_after_two_failed_imports(self):
        self.assertEqual(
            self.run_script("moving-frame,moving-import", "moving-import", "idle-import", "idle-frame", mode="kms-display-switch"),
            (4, [100, 10, 100], [1, 2]),
        )
        self.assertEqual(
            self.run_script("moving-frame,moving-import", "moving-import", "moving-import", "moving-frame", mode="kms-same-output-reinit"),
            (3, [100, 10], [1]),
        )

    def test_same_output_reinit_reexports_last_rejected_presentation(self):
        for failure, pts in (("import", 2), ("submit", 5)):
            with self.subTest(failure=failure):
                output, (leases, _, _) = self.run_with_metrics(
                    f"moving-frame,moving-{failure}", f"moving-{failure}",
                    f"idle-{failure}", "idle-frame", mode="kms-retained-reinit",
                )
                self.assertEqual((output, leases), ((4, [100, 10, 290], [1, pts]), 1))

    def test_reused_sequence_does_not_hide_a_distinct_presentation(self):
        for mode in ("kms-reassigned-crtc", "kms-reused-sequence"):
            with self.subTest(mode=mode):
                self.assertEqual(
                    self.run_script("moving-frame,moving-import", "moving-import", "idle-import", mode=mode),
                    (3, [100, 10], [1]),
                )

    def test_idle_kms_retry_recovers_after_transient_failure(self):
        for failure, pts in (("import", 2), ("submit", 3)):
            with self.subTest(failure=failure):
                output, (_, refreshes, idle_callbacks) = self.run_with_metrics(
                    f"moving-frame,moving-{failure}", "idle-frame", mode="kms",
                )
                self.assertEqual((output, refreshes, idle_callbacks), ((2, [100], [1, pts]), 1, 1))

    def test_idle_vaapi_retry_after_synthetic_repeat(self):
        self.assertEqual(self.run_fixture("idle-rtp"), ["1 2 2", "90000 93600 94500 94501 93600", "1 0 1"])

    def test_fresh_presentation_satisfies_vaapi_retry_for_both_consumers(self):
        self.assertEqual(self.run_fixture("fresh-rtp"), ["0 3 3", "90000 93600 94500 108000 108000", "1 0 1"])

    def test_idle_kms_retry_is_bounded_when_failures_persist(self):
        for failure in ("import", "submit"):
            with self.subTest(failure=failure):
                output, (_, refreshes, idle_callbacks) = self.run_with_metrics(
                    f"moving-frame,moving-{failure}", f"idle-{failure}", f"idle-{failure}", "idle-frame", mode="kms-cancel",
                )
                self.assertEqual((output, refreshes, idle_callbacks), ((3, [100, 200, 500], [1]), 2, 2))

    def test_rejected_retained_frame_then_fresh_presentation(self):
        for failure, pts in (("import", 2), ("submit", 5)):
            with self.subTest(failure=failure):
                output, (_, refreshes, idle_callbacks) = self.run_with_metrics(
                    f"moving-frame,moving-{failure}", f"idle-{failure}", f"idle-{failure}", "idle-frame", mode="kms-fresh",
                )
                self.assertEqual((output, refreshes, idle_callbacks), ((4, [100, 200, 500], [1, pts]), 2, 2))

    def test_independent_refresh(self):
        for mode in ("kms-peer-early", "kms-peer"):
            with self.subTest(mode=mode):
                output, (_, refreshes, idle_callbacks) = self.run_with_metrics(
                    "moving-frame,moving-import", "idle-import", "idle-import", "idle-frame", mode=mode,
                )
                self.assertEqual((output, refreshes, idle_callbacks), ((4, [100, 200, 500], [1, 2]), 3, 2))

    def test_rejected_independent_refresh_waits_for_a_newer_presentation(self):
        output, (_, refreshes, idle_callbacks) = self.run_with_metrics(
            "moving-frame,moving-import", "idle-import", "idle-import", "idle-import", "idle-import", "idle-frame",
            mode="kms-peer-failure",
        )
        self.assertEqual((output, refreshes, idle_callbacks), ((6, [100, 200, 500, 500, 100], [1, 2]), 4, 2))

    def test_later_peer_export_after_transient_import_failure(self):
        output, (_, refreshes, idle_callbacks) = self.run_with_metrics(
            "moving-frame,moving-import", "idle-import", "idle-import", "idle-import", "idle-frame",
            mode="kms-peer-later",
        )
        self.assertEqual((output, refreshes, idle_callbacks), ((5, [100, 200, 500, 1000], [1, 2]), 4, 2))

    def test_two_rejected_presentations_then_fresh_presentation(self):
        for tail, packets in ((["idle-frame"], [1, 2]), (["idle-import", "moving-frame"], [1])):
            with self.subTest(tail=tail):
                self.assertEqual(
                    self.run_script(
                        "moving-frame,moving-import", "moving-import", "idle-import", *tail,
                        mode="kms-two-rejected",
                    ),
                    (4, [100, 200, 100], packets),
                )

    def test_unidentified_failure_keeps_original_budget(self):
        self.assertEqual(
            self.run_script("moving-frame,moving-import", "idle-import", "idle-receive", "idle-frame", mode="kms-fresh"),
            (3, [100, 200], [1]),
        )
        self.assertEqual(
            self.run_script("moving-frame,moving-import", "init", "moving-import", "idle-frame", mode="kms-two-rejected"),
            (3, [100, 200], [1]),
        )

    def test_unidentified_failure_between_rejections_of_same_presentation(self):
        for failure, intervening, pts in (("import", "init", 2), ("submit", "init", 4), ("import", "idle-receive", 3)):
            with self.subTest(failure=failure, intervening=intervening):
                self.assertEqual(
                    self.run_script(
                        f"moving-frame,moving-{failure}", intervening, f"idle-{failure}", "idle-frame",
                        mode="kms-two-rejected",
                    ),
                    (4, [100, 200, 100], [1, pts]),
                )

    def test_queued_fresh_frame_survives_one_failed_rebuild(self):
        for failure, pts in (("import", 1), ("submit", 3)):
            first = f"moving-{failure}"
            second = f"idle-{failure}-with-fresh"
            for order in ((second, "init"), ("init", second)):
                with self.subTest(failure=failure, order=order):
                    self.assertEqual(self.run_script(first, *order, "idle-frame", mode="kms"), (4, [100, 200], [pts]))

        for failure, pts in (("import", 2), ("submit", 4)):
            for timing, extra_wait in (("before", []), ("after", [10]), ("stale", [10])):
                with self.subTest(failure=failure, timing=timing):
                    self.assertEqual(
                        self.run_script(
                            f"moving-frame,moving-{failure}", f"idle-{failure}", "init", "idle-frame",
                            mode=f"kms-failed-rebuild-{timing}",
                        ),
                        (4, [100, 200, *extra_wait], [1, pts]),
                    )

            for timing, should_retry in (
                ("timely", True), ("replaced", True), ("late", False), ("stale", False), ("cancel", False),
                ("descheduled-timely", True), ("descheduled-late", False), ("descheduled-cancel", False),
            ):
                with self.subTest(failure=failure, deadline_publication=timing):
                    self.assertEqual(
                        self.run_script(
                            f"moving-frame,moving-{failure}", f"idle-{failure}", "init", "idle-frame",
                            mode=f"kms-failed-rebuild-deadline-{timing}",
                        ),
                        (
                            4 if should_retry else 3,
                            [100, 200, 190 if timing.startswith("descheduled-") else 206],
                            [1, pts] if should_retry else [1],
                        ),
                    )

    def test_failed_rebuild_frame_wait_is_interruptible(self):
        steps = ("moving-frame,moving-import", "idle-import", "init", "moving-frame")
        self.assertEqual(self.run_script(*steps, mode="kms-failed-rebuild-cancel"), (3, [100, 200, 30], [1]))
        output, (leases, _, _) = self.run_with_metrics(*steps, mode="kms-failed-rebuild-reinit")
        self.assertEqual((output, leases), ((4, [100, 200, 10], [1, 2]), 1))

    def test_failed_rebuild_frame_wait_keeps_startup_deadline(self):
        self.assertEqual(
            self.run_script(
                "moving-import", "idle-import", "idle-import", "init", "idle-frame",
                mode="kms-failed-rebuild-startup-deadline",
            ),
            (4, [100, 200, 8600, 100], []),
        )
        for timing, packets in (("timely", [1]), ("replaced", [1]), ("late", [])):
            with self.subTest(timing=timing):
                self.assertEqual(
                    self.run_script(
                        "moving-import", "idle-import", "idle-import", "slow-init", "idle-frame",
                        mode=f"kms-failed-rebuild-startup-deadline-{timing}",
                    ),
                    (5 if packets else 4, [100, 200, 8600], packets),
                )

    def test_failed_rebuild_frame_wait_clears_old_arrival_evidence(self):
        for timing, extra_steps, wait in (
            ("initialized", ("idle-buffer,rebuild",), 8700),
            ("new-capture", (), 10),
        ):
            with self.subTest(timing=timing):
                self.assertEqual(
                    self.run_script(
                        "moving-import", "idle-import", "idle-import", *extra_steps, "slow-init", "idle-frame",
                        mode=f"kms-failed-rebuild-startup-deadline-{timing}",
                    ),
                    (4 + len(extra_steps), [100, 200, wait], []),
                )

    def test_startup_arrival_survives_failed_encoder_teardown(self):
        for failure, pts in (("import", 1), ("submit", 5)):
            for timing in ("timely", "replaced", "late-only"):
                with self.subTest(failure=failure, timing=timing):
                    packets = [] if timing == "late-only" else [pts]
                    self.assertEqual(
                        self.run_script(
                            f"moving-{failure}", *[f"idle-{failure}"] * 3, "idle-frame",
                            mode=f"kms-startup-teardown-{timing}",
                        ),
                        (5 if packets else 4, [100, 200, 8600], packets),
                    )

    def test_startup_arrival_survives_capture_reinit(self):
        for timing in ("timely", "replaced", "late-only"):
            with self.subTest(timing=timing):
                # An old-generation frame arrives before discard in every case.
                packets = [] if timing == "late-only" else [1]
                output, (leases, _, _) = self.run_with_metrics(
                    "moving-import", "idle-import", "idle-import", "init", "idle-frame",
                    mode=f"kms-startup-reinit-{timing}",
                )
                self.assertEqual((output, leases), ((5 if packets else 4, [100, 200, 8600], packets), 1))

    def test_failed_rebuild_with_queued_frame_keeps_distinct_failure_limit(self):
        for third_failure in ("init", "idle-import"):
            with self.subTest(third_failure=third_failure):
                self.assertEqual(
                    self.run_script("moving-import", "idle-import-with-fresh", "init", third_failure, "moving-frame", mode="kms"),
                    (4, [100, 200], []),
                )

    def test_failed_rebuild_requires_a_newer_frame_in_the_current_capture(self):
        for second, mode, waits in (
            ("idle-import", "kms-retained-reinit", [100, 10, 200]),
            ("idle-import-with-fresh", "kms-reassigned-crtc", [100, 10]),
        ):
            with self.subTest(mode=mode):
                self.assertEqual(self.run_script("moving-import", second, "init", "idle-frame", mode=mode), (3, waits, []))

    def test_fresh_frames_on_reassigned_crtc_survive_failed_rebuild(self):
        for failure, pts in (("import", 1), ("submit", 3)):
            # Reject the same presentation twice. Reinitialize at 110 ms.
            for mode, expected in (
                ("kms-reassigned-crtc-fresh", (4, [100, 10], [pts], [112])),  # Publish 1, 2 and 3.
                ("kms-reassigned-crtc-coalesced", (4, [100, 10], [pts], [111])),  # Publish only 2.
                ("kms-reassigned-crtc-descheduled", (4, [100, 10], [pts], [111])),
                ("kms-reassigned-crtc-first", (4, [100, 10], [pts], [110])),
                ("kms-reassigned-crtc-retained", (3, [100, 10], [], [])),  # Retained at 11 ms.
                ("kms-recycled-crtc-fresh", (4, [100, 10], [pts], [112])),
                ("kms-recycled-crtc-coalesced", (4, [100, 10], [pts], [111])),
                ("kms-recycled-crtc-descheduled", (4, [100, 10], [pts], [12])),  # Retained 11 ms, then new 12 ms.
                ("kms-recycled-crtc-equal", (4, [100, 10], [pts], [120])),  # Publish the new sequence 11.
                ("kms-recycled-crtc-equal-at-open", (4, [100, 10], [pts], [110])),
                ("kms-recycled-crtc-one-at-open", (4, [100, 10], [pts], [110])),
                ("kms-recycled-crtc-retained-at-open", (3, [100, 10, 200], [], [])),
                # The sequence restarts at 1 after rejection of 11. Only a new
                # presentation timestamp makes that first queued image fresh.
                ("kms-recycled-crtc-reset-at-open", (4, [100, 10], [pts], [110])),
                ("kms-recycled-crtc-retained", (3, [100, 10, 200], [], [])),
                ("kms-live-crtc", (4, [100, 10], [pts], [110])),  # Observe and publish sequence 12.
            ):
                with self.subTest(failure=failure, mode=mode):
                    attempts, waits, packets, _, _, capture_times = self.run_fixture(
                        mode, f"moving-{failure}", f"idle-{failure}", "slow-init", "idle-frame",
                    )
                    self.assertEqual(
                        (int(attempts), list(map(int, waits.split())), list(map(int, packets.split())),
                         list(map(int, capture_times.split()))),
                        expected,
                    )

    def test_reassigned_crtc_progress_keeps_startup_deadline(self):
        for timing, packets in (("replaced", [1]), ("late-only", [])):
            with self.subTest(timing=timing):
                self.assertEqual(
                    self.run_script(
                        "moving-import", "idle-import", "idle-import", "init", "idle-frame",
                        mode=f"kms-startup-reassigned-{timing}",
                    ),
                    (5 if packets else 4, [100, 200, 8600], packets),
                )

    def test_reassigned_crtc_with_successful_encoder_rebuild(self):
        attempts, waits, packets, _, _, captures = self.run_fixture(
            "kms-reassigned-crtc-first", "moving-import", "idle-import", "idle-frame",
        )
        self.assertEqual(
            (attempts, waits.split(), packets.split(), captures.split()),
            ("3", ["100", "10"], ["1"], ["110"]),
        )

    def test_queued_fresh_frame_does_not_bypass_gap_handoff_after_failed_rebuild(self):
        steps = ("moving-import", "idle-import-with-fresh", "init-gap", "idle-frame")
        output, (leases, _, _) = self.run_with_metrics(*steps, mode="kms-gap-recover")
        self.assertEqual((output, leases), ((4, [100, 200, 150], [1]), 1))
        self.assertEqual(self.run_script(*steps, mode="kms-gap-cancel"), (3, [100, 200, 70], []))
        self.assertEqual(self.run_script(*steps, mode="kms-gap-stalled"), (3, [100, 200, 5000], []))

    def test_framebuffer_gap_can_start_during_failed_rebuild_frame_wait(self):
        for mode, wait in (
            ("kms-failed-rebuild-gap", 250),
            ("kms-failed-rebuild-deadline-descheduled-gap", 246),
        ):
            with self.subTest(mode=mode):
                output, (leases, _, _) = self.run_with_metrics(
                    "moving-frame,moving-import", "idle-import", "init", "idle-frame", mode=mode,
                )
                self.assertEqual((output, leases), ((4, [100, 200, wait], [1, 2]), 1))

    def test_captured_payload_clears_last_rejected_presentation(self):
        self.assertEqual(
            self.run_script(
                "moving-frame,moving-import", "idle-frame,retained-import", "moving-import", "moving-import",
                "moving-frame", mode="kms-cancel",
            ),
            (4, [100, 100, 200], [1, 2]),
        )

    def test_wait_for_presentation_releases_display_for_reinit(self):
        output, (leases, _, _) = self.run_with_metrics(
            "moving-frame,moving-import", "idle-import", "idle-import", "moving-frame", mode="kms-reinit",
        )
        self.assertEqual((output, leases), ((4, [100, 200, 10], [1, 2]), 1))

    def test_third_rejection_during_framebuffer_gap_resumes_output(self):
        for mode in ("kms", "fixed"):
            for failure, pts in (("import", 2), ("submit", 5)):
                with self.subTest(mode=mode, failure=failure):
                    output, (leases, _, _) = self.run_with_metrics(
                        f"moving-frame,moving-{failure}", f"moving-{failure}", f"gap-{failure}", "idle-frame",
                        mode=f"{mode}-gap-recover",
                    )
                    self.assertEqual((output, leases), ((4, [100, 200, 150], [1, pts]), 1))

    def test_fixed_rate_framebuffer_poll_can_recover_after_encoder_deadline(self):
        for scenario, wait in (("boundary", 5010), ("early", 4810), ("later-failure", 5000)):
            with self.subTest(scenario=scenario):
                output, (leases, _, _) = self.run_with_metrics(
                    "moving-frame,moving-import", "moving-import", "gap-import", "idle-frame",
                    mode=f"fixed-gap-poll-{scenario}",
                )
                self.assertEqual((output, leases), ((4, [100, 200, wait], [1, 2]), 1))

    def test_fixed_rate_gap_expiry_hands_off_to_capture(self):
        output, (leases, _, _) = self.run_with_metrics(
            "moving-frame,moving-import", "moving-import", "gap-import", mode="fixed-gap-poll-expired",
        )
        self.assertEqual((output, leases), ((3, [100, 200, 5010], [1]), 1))

    def test_same_output_rebuild_after_gap_keeps_failure_budget(self):
        for mode in ("kms", "fixed"):
            with self.subTest(mode=mode):
                self.assertEqual(
                    self.run_script(
                        "moving-frame,moving-import", "moving-import", "gap-import", "idle-import", "moving-frame",
                        mode=f"{mode}-gap-recover",
                    ),
                    (4, [100, 200, 150], [1]),
                )

    def test_third_rejection_without_gap_keeps_failure_limit(self):
        for mode in ("kms", "fixed"):
            for failure in ("import", "submit"):
                with self.subTest(mode=mode, failure=failure):
                    self.assertEqual(
                        self.run_script(
                            f"moving-frame,moving-{failure}", f"moving-{failure}", f"moving-{failure}", "moving-frame",
                            mode=mode,
                        ),
                        (3, [100, 200], [1]),
                    )

    def test_third_rejection_with_queued_fresh_frame_gets_one_bounded_attempt(self):
        for failure in ("import", "submit"):
            for established in (False, True):
                prefix = ("moving-frame," if established else "") + f"moving-{failure}"
                steps = (prefix, f"moving-{failure}", f"moving-{failure}-with-fresh")
                for replacement in ("idle-frame", f"idle-{failure}-with-fresh"):
                    with self.subTest(failure=failure, established=established, replacement=replacement):
                        tail = () if replacement == "idle-frame" else ("idle-frame",)
                        attempts, waits, _, _, _, captures = self.run_fixture(
                            "kms", *steps, replacement, *tail,
                        )
                        expected = [1] if established else []
                        if replacement == "idle-frame":
                            expected.append(5 if established else 4)
                        self.assertEqual(
                            (int(attempts), list(map(int, waits.split())), list(map(int, captures.split()))),
                            (4, [100, 200], expected),
                        )

    def test_fixed_rate_queued_frame_after_third_failure(self):
        for failure in ("import", "submit"):
            for established in (False, True):
                for replacement in ("idle-frame", f"idle-{failure}-with-fresh"):
                    with self.subTest(failure=failure, established=established, replacement=replacement):
                        prefix = ("moving-frame," if established else "") + f"moving-{failure}"
                        output = [1] if established else []
                        tail = ()
                        if replacement == "idle-frame":
                            output.append(1 + int(established) + (3 if failure == "submit" else 0))
                        else:
                            tail = ("idle-frame",)
                        self.assertEqual(
                            self.run_script(
                                prefix, f"moving-{failure}", f"moving-{failure}-with-fresh",
                                replacement, *tail, mode="fixed",
                            ),
                            (4, [100, 200], output),
                        )

    def test_fixed_rate_queued_frame_with_retry_budget_left(self):
        for failure, pts in (("import", 1), ("submit", 3)):
            with self.subTest(failure=failure):
                output, (_, refreshes, _) = self.run_with_metrics(
                    f"moving-{failure}", f"moving-{failure}-with-fresh", "idle-frame", mode="fixed",
                )
                self.assertEqual((output, refreshes), ((3, [100, 200], [pts]), 0))

    def assert_sequence_free_recovery(self, mode, steps, attempts, captured):
        count, waits, _, _, _, captures = self.run_fixture(mode, *steps)
        self.assertEqual(
            (int(count), list(map(int, waits.split())), list(map(int, captures.split()))),
            (attempts, [100, 200], captured),
        )

    def test_fixed_rate_queued_frame_after_failed_rebuild(self):
        for failure in ("import", "submit"):
            for established in (False, True):
                with self.subTest(failure=failure, established=established):
                    first = ("moving-frame," if established else "") + f"moving-{failure}"
                    steps = (first, f"moving-{failure}-with-fresh", "init", "idle-frame")
                    captured = [1, 4] if established else [3]
                    self.assert_sequence_free_recovery("fixed", steps, 4, captured)

    def test_fixed_rate_failed_rebuild_requires_queued_frame_and_stops_after_one_retry(self):
        for failure in ("import", "submit"):
            rejected = f"moving-{failure}"
            with self.subTest(failure=failure, replacement="absent"):
                steps = (rejected, rejected, "init", "moving-frame")
                self.assert_sequence_free_recovery("fixed", steps, 3, [])
            for final_failure in (f"idle-{failure}-with-fresh", "init"):
                with self.subTest(failure=failure, final_failure=final_failure):
                    steps = (rejected, f"{rejected}-with-fresh", "init", final_failure, "idle-frame")
                    self.assert_sequence_free_recovery("fixed", steps, 4, [])

    def test_fixed_rate_queued_frame_with_failed_rebuild_between_rejections(self):
        for failure in ("import", "submit"):
            with self.subTest(failure=failure):
                steps = (f"moving-{failure}", "init", f"moving-{failure}-with-fresh", "idle-frame")
                self.assert_sequence_free_recovery("fixed", steps, 4, [3])

    def test_non_kms_queued_frame_after_third_failure(self):
        for failure in ("import", "submit"):
            for established in (False, True):
                with self.subTest(failure=failure, established=established):
                    first = ("moving-frame," if established else "") + f"moving-{failure}"
                    steps = (first, f"moving-{failure}", f"moving-{failure}-with-fresh", "idle-frame")
                    captured = [1, 5] if established else [4]
                    self.assert_sequence_free_recovery("non-kms", steps, 4, captured)

    def test_non_kms_terminal_rejection_needs_queued_frame_and_stops_after_one_retry(self):
        for failure in ("import", "submit"):
            rejected = f"moving-{failure}"
            with self.subTest(failure=failure, replacement="absent"):
                steps = (rejected, rejected, rejected, "moving-frame")
                self.assert_sequence_free_recovery("non-kms", steps, 3, [])
            with self.subTest(failure=failure, replacement="rejected"):
                steps = (rejected, rejected, f"{rejected}-with-fresh", f"idle-{failure}-with-fresh", "idle-frame")
                self.assert_sequence_free_recovery("non-kms", steps, 4, [])

    def test_non_kms_queued_frame_with_retry_budget_left(self):
        for failure in ("import", "submit"):
            with self.subTest(failure=failure):
                steps = (f"moving-{failure}", f"moving-{failure}-with-fresh", "idle-frame")
                self.assert_sequence_free_recovery("non-kms", steps, 3, [3])

    def test_queued_frame_after_distinct_rejections_and_failed_rebuild(self):
        for failure in ("import", "submit"):
            for established in (False, True):
                for order in ("init-last", "init-between"):
                    with self.subTest(failure=failure, established=established, order=order):
                        prefix = ("moving-frame," if established else "") + f"moving-{failure}"
                        second = f"moving-{failure}-with-fresh"
                        steps = (second, "init") if order == "init-last" else ("init", second)
                        output = ([1] if established else []) + [1 + int(established) + (2 if failure == "submit" else 0)]
                        self.assertEqual(
                            self.run_script(prefix, *steps, "idle-frame", mode="kms"),
                            (4, [100, 200], output),
                        )

    def test_exhausted_rebuild_needs_queued_progress_and_spends_only_one_attempt(self):
        for second, replacement, attempts in (
            ("moving-import", "moving-frame", 3),
            ("moving-import-with-fresh", "idle-import-with-fresh", 4),
            ("moving-import-with-fresh", "init", 4),
        ):
            with self.subTest(second=second, replacement=replacement):
                self.assertEqual(
                    self.run_script("moving-import", second, "init", replacement, "idle-frame", mode="kms"),
                    (attempts, [100, 200], []),
                )
        self.assertEqual(
            self.run_script("moving-import", "moving-import", "init", "idle-frame", mode="kms-failed-rebuild-after"),
            (3, [100, 200], []),
        )

    def test_queued_frame_after_distinct_rejections_and_successful_rebuild(self):
        for failure, pts in (("import", 1), ("submit", 3)):
            with self.subTest(failure=failure):
                self.assertEqual(
                    self.run_script(f"moving-{failure}", f"moving-{failure}-with-fresh", "idle-frame", mode="kms"),
                    (3, [100, 200], [pts]),
                )

    def test_first_publication_during_device_creation(self):
        for mode in ("fixed", "non-kms", "kms"):
            with self.subTest(mode=mode):
                self.assert_sequence_free_recovery(mode + "-arrival", ("init", "init", "slow-device", "idle-frame"), 4, [1])

    def test_established_event_capture_keeps_replacement_progress(self):
        for mode, failure in (("kms-established-reopen", "init"), ("fixed-to-event", "slow-init")):
            with self.subTest(mode=mode):
                result = self.run_fixture(mode, "moving-frame,rebuild", "init", "init", failure, "idle-frame")
                self.assertEqual((int(result[0]), result[5].split()), (5, ["1", "3"]))
                exhausted = self.run_fixture(mode, "moving-frame,rebuild", "init", "init", failure, "init", "idle-frame")
                self.assertEqual((int(exhausted[0]), exhausted[5].split()), (5, ["1"]))

    def test_established_reopen_admits_advanced_opening_presentation(self):
        steps = ("moving-frame,rebuild", "init", "init", "slow-init", "idle-frame")
        for mode in ("advanced", "advanced-before-discard"):
            with self.subTest(mode=mode):
                attempts, waits, packets, _, _, captures = self.run_fixture("kms-established-opening-" + mode, *steps)
                self.assertEqual((attempts, waits.split(), packets.split(), captures.split()),
                                 ("5", ["100", "30"], ["1", "2"], ["11", "130"]))

    def test_new_opening_timestamp_with_restarted_or_reassigned_counter(self):
        steps = ("moving-frame,rebuild", "init", "init", "slow-init")
        for mode in ("restarted", "equal", "reassigned", "restarted-before-discard",
                     "equal-before-discard", "reassigned-before-discard"):
            with self.subTest(mode=mode):
                name = f"kms-established-opening-{mode}"
                result = self.run_fixture(name, *steps, "idle-frame")
                self.assertEqual((result[0], result[2].split(), result[5].split()), ("5", ["1", "2"], ["11", "130"]))
                exhausted = self.run_fixture(name, *steps, "init", "idle-frame")
                self.assertEqual((exhausted[0], exhausted[2].split()), ("5", ["1"]))

    def test_established_reopen_keeps_retained_frame_and_retry_boundaries(self):
        steps = ("moving-frame,rebuild", "init", "init", "slow-init")
        for mode in ("retained", "same-time", "retained-before-discard", "same-time-before-discard"):
            with self.subTest(mode=mode):
                result = self.run_fixture(f"kms-established-opening-{mode}", *steps, "idle-frame")
                self.assertEqual((result[0], result[2].split(), result[5].split()), ("4", ["1"], ["11"]))
        for mode in ("advanced", "advanced-before-discard"):
            with self.subTest(mode=mode):
                result = self.run_fixture(f"kms-established-opening-{mode}", *steps, "init", "idle-frame")
                self.assertEqual((result[0], result[2].split(), result[5].split()), ("5", ["1"], ["11"]))

    def test_established_reopen_admits_coalesced_delivery(self):
        result = self.run_fixture("kms-established-opening-coalesced",
                                  "moving-frame,rebuild", "init", "init", "slow-init", "idle-frame")
        self.assertEqual((result[0], result[2].split(), result[5].split()), ("5", ["1", "2"], ["11", "131"]))

    def test_early_reopen(self):
        for arrival in ("early-queued", "early-delayed"):
            for fail in ("moving-import", "moving-submit"):
                with self.subTest(arrival=arrival, fail=fail):
                    steps = ("kms-switch-opening-reopen-" + arrival, "moving-frame," + fail, "init", "init", "slow-init")
                    result = self.run_fixture(*steps, "idle-frame")
                    self.assertEqual((result[0], result[2].split(), result[5].split()), ("5", ["1", "3" if fail == "moving-submit" else "2"], ["1", "30"]))
                    exhausted = self.run_fixture(*steps, "init", "idle-frame")
                    self.assertEqual((exhausted[0], exhausted[2].split()), ("5", ["1"]))

    def test_new_output_reopens_before_first_claim(self):
        for arrival in ("queued", "delayed", "duplicate"):
            with self.subTest(arrival=arrival):
                result = self.run_fixture("kms-switch-opening-reopen-" + arrival,
                                          "moving-frame,moving-import", "init", "init", "slow-init", "idle-frame")
                # The third attempt's wait starts at 110 ms. Reopen 150 ms later.
                expected = ("4", ["1"], ["1"]) if arrival == "duplicate" else ("5", ["1", "2"], ["1", "260"])
                self.assertEqual((result[0], result[2].split(), result[5].split()), expected)

    def test_unclaimed_output_advance_before_discard_survives_reopen(self):
        steps = ("moving-frame,moving-import", "init", "init", "slow-init")
        recovered = self.run_fixture("kms-switch-opening-reopen-before-discard", *steps, "idle-frame")
        self.assertEqual((recovered[0], recovered[2].split(), recovered[5].split()),
                         ("5", ["1", "2"], ["1", "260"]))
        exhausted = self.run_fixture("kms-switch-opening-reopen-before-discard", *steps, "init", "idle-frame")
        self.assertEqual((exhausted[0], exhausted[2].split()), ("5", ["1"]))

    def test_unclaimed_reopen_retains_arrival_time_without_stale_credit(self):
        for mode, expected in (("fresh", "1 1"), ("late", "0 1"),
                               ("retained", "0 0"), ("stale", "0 1"),
                               ("opening", "1 1"), ("empty", "1 1"), ("peer", "1 1"),
                               ("rejected", "1 1"), ("rejected-late", "0 1"), ("rejected-same", "0 0")):
            with self.subTest(mode=mode):
                self.assertEqual(self.run_fixture("unclaimed-deadline-" + mode), [expected])

    def test_empty_output_roundtrip_preserves_newer_opening(self):
        self.assertEqual(self.run_fixture("empty-return-new"), ["1"])
        self.assertEqual(self.run_fixture("empty-return-exact"), ["0"])
        self.assertEqual(self.run_fixture("empty-return-empty"), ["0"])

    def test_returning_publication_is_independent_of_encoder_selection_order(self):
        for mode in ("early", "third", "third-early"):
            with self.subTest(mode=mode):
                self.assertEqual(self.run_fixture(f"empty-return-{mode}-retained"), ["0"])
                self.assertEqual(self.run_fixture(f"empty-return-{mode}-new"), ["1"])

    def test_published_roundtrip_rejects_exact_replay(self):
        self.assertEqual(self.run_fixture("published-roundtrip"), ["0 1"])
        self.assertEqual(self.run_fixture("direct-replay"), ["0 1"])

    def test_output_switch_first_frame_during_terminal_init(self):
        steps = ("moving-frame,moving-import", "init", "init", "slow-init", "idle-frame")
        for old_capture in ("kms", "fixed"):
            with self.subTest(old_capture=old_capture):
                result = self.run_fixture(f"{old_capture}-switch-opening-first", *steps)
                self.assertEqual((result[0], result[2].split(), result[5].split()), ("5", ["1", "2"], ["1", "10"]))

    def test_output_switch_coalesced_frame_during_terminal_init(self):
        result = self.run_fixture("kms-switch-opening-coalesced",
                                  "moving-frame,moving-import", "init", "init", "slow-init", "idle-frame")
        self.assertEqual((result[0], result[2].split(), result[5].split()), ("5", ["1", "2"], ["1", "11"]))

    def test_output_switch_frame_queued_before_encoder_wakeup(self):
        result = self.run_fixture("kms-switch-opening-already-queued",
                                  "moving-frame,moving-import", "init", "init", "init", "idle-frame")
        self.assertEqual((result[0], result[2].split(), result[5].split()), ("5", ["1", "2"], ["1", "10"]))

    def test_output_switch_terminal_init_without_publication(self):
        result = self.run_fixture("kms-switch-opening-empty",
                                  "moving-frame,moving-import", "init", "init", "slow-init", "idle-frame")
        self.assertEqual((result[0], result[2].split(), result[5].split()), ("4", ["1"], ["1"]))

    def test_output_switch_failed_final_retry_is_terminal(self):
        result = self.run_fixture("kms-switch-opening-first",
                                  "moving-frame,moving-import", "init", "init", "slow-init", "init", "idle-frame")
        self.assertEqual((result[0], result[2].split(), result[5].split()), ("5", ["1"], ["1"]))

    def test_replacement_precedes_encoder_wakeup(self):
        for mode in ("fixed", "non-kms"):
            for failure in ("moving-import", "moving-submit", "moving-receive"):
                with self.subTest(mode=mode, failure=failure):
                    result = self.run_fixture(mode + "-reopen-early", failure, failure, "init", "idle-frame")
                    self.assertEqual((int(result[0]), result[1].split(), result[5].split()), (4, ["100", "10"], ["4"]))

    def test_hdr_handoff_does_not_relabel_the_rejected_frame(self):
        for failure in ("import", "submit"):
            with self.subTest(failure=failure):
                result = self.run_fixture("kms-hdr-handoff", "moving-" + failure, "idle-" + failure, "init", "idle-frame")
                self.assertEqual((int(result[0]), result[5].split()), (4, ["12"]))

    def test_first_publication_during_failed_initialization(self):
        for mode in ("fixed", "non-kms", "kms"):
            with self.subTest(mode=mode):
                self.assert_sequence_free_recovery(mode + "-arrival", ("init", "init", "slow-init", "idle-frame"), 4, [1])
                self.assert_sequence_free_recovery(mode + "-old-slot", ("init", "init", "slow-init", "idle-frame"), 3, [])
                self.assert_sequence_free_recovery(mode + "-arrival", ("init", "init", "slow-init", "init", "idle-frame"), 4, [])

    def test_sequence_free_publications_after_same_output_reopen(self):
        for mode in ("fixed", "non-kms"):
            with self.subTest(mode=mode):
                result = self.run_fixture(mode + "-reopen", "moving-import", "moving-import", "slow-init", "idle-frame")
                self.assertEqual((int(result[0]), result[1].split(), result[5].split()), (4, ["100", "10"], ["4"]))

    def test_fresh_frame_during_failed_placeholder_or_receive(self):
        for mode in ("fixed", "non-kms", "kms"):
            for failure in ("bootstrap-submit", "moving-receive"):
                with self.subTest(mode=mode, failure=failure):
                    steps = ("moving-import", "moving-import")
                    captured = [3] if failure == "bootstrap-submit" else [4]
                    self.assert_sequence_free_recovery(mode, (*steps, failure + "-with-fresh", "idle-frame"), 4, captured)
                    self.assert_sequence_free_recovery(mode, (*steps, failure, "moving-frame"), 3, [])
                    self.assert_sequence_free_recovery(mode, (*steps, failure + "-with-fresh", "init", "idle-frame"), 4, [])

    def test_failed_bootstrap_submission_retries_only_with_a_queued_fresh_frame(self):
        steps = ("moving-import", "idle-import")
        self.assertEqual(
            self.run_script(*steps, "bootstrap-submit-with-fresh", "idle-frame", mode="kms"),
            (4, [100, 200], [2]),
        )
        self.assertEqual(
            self.run_script(*steps, "bootstrap-submit", "moving-frame", mode="kms"),
            (3, [100, 200], []),
        )

    def test_third_retained_rejection_preserves_a_queued_fresh_frame(self):
        for failure, pts in (("import", 1), ("submit", 4)):
            with self.subTest(failure=failure):
                self.assertEqual(
                    self.run_script(
                        f"moving-{failure}", f"idle-{failure}", f"idle-{failure}-with-fresh", "idle-frame", mode="kms",
                    ),
                    (4, [100, 200], [pts]),
                )

    def test_terminal_gap_wait_is_cancelable_and_bounded(self):
        for mode, wait in (("kms-gap-cancel", 70), ("kms-gap-stalled", 5000)):
            with self.subTest(mode=mode):
                self.assertEqual(
                    self.run_script("moving-frame,moving-import", "moving-import", "gap-import", "moving-frame", mode=mode),
                    (3, [100, 200, wait], [1]),
                )

    def test_startup_recovers_on_a_fresh_presentation(self):
        for mode, wait in (("kms-fresh", 500), ("kms-late", 1700), ("kms-startup-contended", 8700)):
            for failure, pts in (("import", 1), ("submit", 4)):
                with self.subTest(mode=mode, failure=failure):
                    output, (_, refreshes, idle_callbacks) = self.run_with_metrics(
                        f"moving-{failure}", f"idle-{failure}", f"idle-{failure}", "idle-frame", mode=mode,
                    )
                    self.assertEqual((output, refreshes, idle_callbacks), ((4, [100, 200, wait], [pts]), 2, 2))

    def test_startup_accepts_fresh_input_at_six_seconds(self):
        output, (_, refreshes, idle_callbacks) = self.run_with_metrics(
            "moving-submit", "idle-submit", "idle-submit", "idle-frame", mode="kms-six-seconds",
        )
        self.assertEqual((output, refreshes, idle_callbacks), ((4, [100, 200, 5700], [4]), 2, 2))

    def test_healthy_vaapi_startup_emits_without_recovery_wait(self):
        output, (_, refreshes, idle_callbacks) = self.run_with_metrics("moving-frame", mode="kms-six-seconds")
        self.assertEqual((output, refreshes, idle_callbacks), ((1, [], [1]), 0, 0))

    def test_startup_wait_for_a_fresh_presentation_times_out(self):
        for mode in ("kms", "kms-after-startup-deadline"):
            with self.subTest(mode=mode):
                self.assertEqual(
                    self.run_script("moving-import", "idle-import", "idle-import", "moving-frame", mode=mode),
                    (3, [100, 200, 8700], []),
                )

    def test_startup_gap_started_during_retained_frame_wait(self):
        # The 16 ms snapshots see the restored framebuffer at 9508 ms.
        for mode, wait in (("kms-startup-gap", 5700), ("kms-startup-gap-boundary", 9210)):
            for failure, pts in (("import", 1), ("submit", 4)):
                with self.subTest(mode=mode, failure=failure):
                    output, (leases, _, _) = self.run_with_metrics(
                        f"moving-{failure}", f"idle-{failure}", f"idle-{failure}", "idle-frame", mode=mode,
                    )
                    self.assertEqual((output, leases), ((4, [100, 200, wait], [pts]), 1))

    def test_startup_gap_stalls_during_retained_frame_wait(self):
        for mode, wait in (("kms-startup-gap-stalled", 9200), ("kms-startup-gap-stalled-early", 5700)):
            for failure in ("import", "submit"):
                with self.subTest(mode=mode, failure=failure):
                    self.assertEqual(
                        self.run_script(
                            f"moving-{failure}", f"idle-{failure}", f"idle-{failure}", "idle-frame",
                            mode=mode,
                        ),
                        (3, [100, 200, wait], []),
                    )

    def test_rejected_independent_refresh_does_not_extend_startup_wait(self):
        self.assertEqual(
            self.run_script(
                "moving-import", "idle-import", "idle-import", "idle-import", "moving-frame",
                mode="kms-startup-peer-failure",
            ),
            (4, [100, 200, 3700, 5000], []),
        )

    def test_shutdown_interrupts_startup_wait_for_a_fresh_presentation(self):
        self.assertEqual(
            self.run_script("moving-import", "idle-import", "idle-import", "moving-frame", mode="kms-cancel"),
            (3, [100, 200, 500], []),
        )

    def test_startup_wait_for_a_fresh_presentation_releases_display_for_reinit(self):
        output, (leases, _, _) = self.run_with_metrics(
            "moving-import", "idle-import", "idle-import", "moving-frame", mode="kms-reinit",
        )
        self.assertEqual((output, leases), ((4, [100, 200, 10], [1]), 1))

    def test_distinct_startup_rejections_keep_original_budget(self):
        self.assertEqual(
            self.run_script("moving-import", "moving-import", "moving-import", "moving-frame", mode="kms-fresh"),
            (3, [100, 200], []),
        )

    def test_moving_kms_satisfies_retry_without_forced_refresh(self):
        output, (_, refreshes, idle_callbacks) = self.run_with_metrics(
            "moving-frame,moving-import", "moving-frame", mode="kms",
        )
        self.assertEqual((output, refreshes, idle_callbacks), ((2, [100], [1, 2]), 0, 0))

    def test_frame_published_after_retry_request_is_consumed_before_idle_callback(self):
        output, (_, refreshes, idle_callbacks) = self.run_with_metrics(
            "moving-frame,moving-import", "moving-frame,idle-callback", mode="kms",
        )
        self.assertEqual((output, refreshes, idle_callbacks), ((2, [100], [1, 2]), 0, 1))

    def test_queued_frame_across_reinit(self):
        for delay, steps, delays in (
            ("first", ("import", "frame"), [10]),
            ("second", ("import", "import", "frame"), [100, 10]),
        ):
            for timing in ("late", "ready"):
                with self.subTest(delay=delay, replacement=timing):
                    _, waits, _, metrics, textures, _ = self.run_fixture(f"reinit-{delay}-{timing}", *steps)
                    self.assertEqual(list(map(int, waits.split())), delays)
                    self.assertEqual(int(metrics.split()[0]), 1)
                    self.assertEqual(list(map(int, textures.split())), list(range(1, 11)))

    def test_retry_during_kms_deactivation(self):
        self.assertEqual(list(map(int, self.run_fixture("deactivate")[0].split())), [1, 0, 0, 0, 0])

    def test_queued_frame_consumed_before_idle_callback(self):
        output, (_, refreshes, _) = self.run_with_metrics(
            "moving-frame,moving-import", "queued-frame", mode="kms",
        )
        self.assertEqual((output, refreshes), ((2, [100], [1, 2]), 0))


if __name__ == "__main__":
    unittest.main()
