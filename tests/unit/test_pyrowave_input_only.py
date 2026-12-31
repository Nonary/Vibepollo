"""Exercise the production PyroWave encode loop of an input-only session.

Compile encode_run_pyrowave() from src/video.cpp against fakes, with a source that
publishes frames at the stream rate like the synthetic Remote Input display.
"""
import pathlib
import subprocess
import sys
import tempfile


root = pathlib.Path(sys.argv[1]).resolve()
compiler = sys.argv[2]
source = (root / "src/video.cpp").read_text(encoding="utf-8")

start = source.index("  bool encode_run_pyrowave(")
end = source.index("\n  }\n", start) + len("\n  }\n")
loop = source[start:end]

program = r'''
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>
using namespace std::literals;

struct NullLog { template<class T> NullLog &operator<<(const T &) { return *this; } };
#define BOOST_LOG(level) NullLog {}

namespace util {
  template<class F> struct guard_t { F f; ~guard_t() { f(); } };
  template<class F> guard_t<F> fail_guard(F f) { return {std::move(f)}; }
}

namespace safe {
  template<class T> class event_t {
  public:
    using status_t = std::conditional_t<std::is_same_v<T, bool>, std::optional<bool>,
      std::conditional_t<std::is_constructible_v<bool, T> && !std::is_arithmetic_v<T>, T, std::optional<T>>>;
    void raise(T value) {
      { std::lock_guard lock(mutex); status = std::move(value); }
      changed.notify_all();
    }
    bool peek() { std::lock_guard lock(mutex); return bool(status); }
    template<class D> status_t pop(D delay) {
      std::unique_lock lock(mutex);
      changed.wait_for(lock, delay, [&] { return bool(status) || stopped; });
      return std::exchange(status, status_t {});
    }
    status_t pop() { return pop(0ms); }
    bool running() { std::lock_guard lock(mutex); return !stopped; }
    void stop() { { std::lock_guard lock(mutex); stopped = true; } changed.notify_all(); }
    template<class F> void raise_latest(T value, F) { raise(std::move(value)); }
  private:
    std::mutex mutex;
    std::condition_variable changed;
    status_t status {};
    bool stopped = false;
  };
  using signal_t = event_t<bool>;
}

namespace input { struct touch_port_t {}; }
namespace platf {
  struct img_t {
    std::optional<std::chrono::steady_clock::time_point> frame_timestamp, host_processing_timestamp;
    int capture_qualification = 0, capture_route = 0;
    bool dummy = false;
  };
  struct display_t {
    std::shared_ptr<img_t> alloc_img() { return std::make_shared<img_t>(); }
    int dummy_img(img_t *img) { img->dummy = true; return 0; }
  };
  void enable_mouse_keys() {}
}

namespace pyrowave {
  namespace policy {
    enum class framing_e { length_prefixed, records };
    struct detail_fec_t { int percentage = 0; int frame_wire_budget = 0; };
    struct detail_fec_controller_t {
      explicit detail_fec_controller_t(int) {}
      template<class... A> detail_fec_t observe(A &&...) { return {}; }
    };
  }
  namespace host {
    struct session_params_t {
      int width, height; bool yuv444; int colorspace; bool rtx_hdr, high_queue_priority;
      int framerate, bitrate_kbps; policy::framing_e framing; int packetsize;
      std::size_t frame_header_bytes; int critical_fec_percentage; std::size_t min_parity_shards; bool critical_fec;
    };
    std::atomic_int encodes {0}, dummy_encodes {0}, skips {0};
    struct encoder_t {
      int encode(platf::img_t &img, std::vector<std::uint8_t> &out, std::size_t &critical) {
        ++encodes;
        if (img.dummy) ++dummy_encodes;
        if (skips > 0) { --skips; return 1; }
        out.assign(16, 0); critical = 16;
        return 0;
      }
      void set_bitrate(int) {}
      void on_frame(std::chrono::steady_clock::time_point) {}
    };
    std::unique_ptr<encoder_t> make_encoder(const session_params_t &, std::shared_ptr<platf::display_t>) {
      return std::make_unique<encoder_t>();
    }
  }
}

namespace config {
  struct { double minimum_fps_target = 20; } video;
  struct { int pyrowave_critical_fec_percentage = 20; } stream;
  bool get_pyrowave_high_priority() { return true; }
}

namespace video {
  using sunshine_colorspace_t = int;
  struct hdr_info_raw_t {};
  using hdr_info_t = std::unique_ptr<hdr_info_raw_t>;
  using img_event_t = std::shared_ptr<safe::event_t<std::shared_ptr<platf::img_t>>>;
  struct packet_raw_generic {
    packet_raw_generic(std::vector<std::uint8_t> &&, int index, bool): frame_index {index} {}
    int frame_index; void *channel_data = nullptr; std::size_t pyrowave_critical_bytes = 0;
    int pyrowave_detail_fec_percentage = 0, pyrowave_frame_wire_budget = 0;
    std::optional<std::chrono::steady_clock::time_point> frame_timestamp, host_processing_timestamp;
    std::optional<std::chrono::steady_clock::time_point> packet_enqueue_timestamp;
  };
  using packet_t = std::unique_ptr<packet_raw_generic>;
  struct config_t {
    int width = 64, height = 64, chromaSamplingType = 1; bool rtx_hdr_active = false;
    int framerate = 120, bitrate = 1000, client_requested_bitrate = 1000;
    pyrowave::policy::framing_e pyrowave_framing = pyrowave::policy::framing_e::records;
    int packetsize = 1392; std::size_t pyrowave_frame_header_bytes = 8, pyrowave_min_parity_shards = 2;
    int capture_qualification = 0; bool input_only = false;
  };
  struct frame_qualification_t { explicit operator bool() const { return false; } void encoded() {} };
  frame_qualification_t matching_qualification(int, int, int) { return {}; }
  bool is_placeholder_capture_image(const platf::img_t &) { return false; }
  std::mutex encode_session_teardown_mutex;
  std::atomic_int packets_sent {0};
}

// One mailbox per event type is enough: the loop only looks them up by name.
struct mail_t {
  safe::event_t<bool> shutdown, idr;
  safe::event_t<int> dynamic_bitrate;
  safe::event_t<input::touch_port_t> touch_port;
  safe::event_t<video::hdr_info_t> hdr;
  safe::event_t<std::pair<std::int64_t, std::int64_t>> invalidate_ref_frames;
};
struct packets_t {
  template<class F> void raise_latest(video::packet_t packet, F) { if (packet) ++video::packets_sent; }
};
namespace mail {
  enum shutdown_e { shutdown }; enum idr_e { idr }; enum bitrate_e { dynamic_bitrate };
  enum touch_e { touch_port }; enum hdr_e { hdr };
  enum rfi_e { invalidate_ref_frames }; enum packets_e { video_packets };
}
struct mailbox_t {
  mail_t raw;
  template<class> auto *event(mail::shutdown_e) { return &raw.shutdown; }
  template<class> auto *event(mail::idr_e) { return &raw.idr; }
  template<class> auto *event(mail::bitrate_e) { return &raw.dynamic_bitrate; }
  template<class> auto *event(mail::touch_e) { return &raw.touch_port; }
  template<class> auto *event(mail::hdr_e) { return &raw.hdr; }
  template<class> auto *event(mail::rfi_e) { return &raw.invalidate_ref_frames; }
  packets_t packets;
  template<class> packets_t *queue(mail::packets_e) { return &packets; }
};
namespace safe { using mail_t = std::shared_ptr<mailbox_t>; }
namespace mail { auto man = std::make_shared<mailbox_t>(); }

namespace video {
  template<class... A> void raise_touch_port_if_geometry_changed(A &&...) {}
  template<class... A> void raise_hdr_info_if_changed(A &&...) {}

PRODUCTION_LOOP
}

int failures = 0;
void check(bool ok, const std::string &what) {
  std::cout << (ok ? "PASS: " : "FAIL: ") << what << " (encodes=" << pyrowave::host::encodes
            << ", packets=" << video::packets_sent << ")" << std::endl;
  if (!ok) ++failures;
}

struct session_t {
  safe::mail_t mail = std::make_shared<mailbox_t>();
  video::img_event_t images = std::make_shared<safe::event_t<std::shared_ptr<platf::img_t>>>();
  safe::signal_t reinit;
  video::config_t config;
  int frame_nr = 1;
  bool result = false;
  std::atomic_bool done {false};
  std::thread producer, worker;

  explicit session_t(bool input_only) {
    pyrowave::host::encodes = pyrowave::host::dummy_encodes = video::packets_sent = 0;
    config.input_only = input_only;
    producer = std::thread([this] {
      while (!done) {
        images->raise(std::make_shared<platf::img_t>());
        std::this_thread::sleep_for(8ms);
      }
    });
    run();
  }
  void run() {
    worker = std::thread([this] {
      std::optional<video::hdr_info_raw_t> last_hdr;
      result = video::encode_run_pyrowave(frame_nr, mail, images, config, 1000, 0,
        std::make_shared<platf::display_t>(), 0, reinit, nullptr, nullptr, last_hdr);
    });
  }
  ~session_t() {
    done = true;
    producer.join();
    if (worker.joinable()) { mail->raw.shutdown.raise(true); worker.join(); }
  }
};

int main() {
  using pyrowave::host::encodes;
  {
    session_t session {false};
    std::this_thread::sleep_for(700ms);
    check(encodes >= 15, "a normal session encodes captured frames");
  }
  {
    session_t session {true};
    std::this_thread::sleep_for(1200ms);
    check(encodes == 1 && video::packets_sent == 1, "an input-only session sends one frame and goes idle");
    check(pyrowave::host::dummy_encodes == encodes, "the input-only frame is the dummy image");

    session.mail->raw.idr.raise(true);
    std::this_thread::sleep_for(900ms);
    check(encodes == 2 && video::packets_sent == 2, "an IDR request resends the frame once");

    session.reinit.raise(true);
    session.worker.join();
    check(session.result, "capture reinitialization continues the session");
    session.reinit.pop();
    session.run();
    std::this_thread::sleep_for(700ms);
    check(encodes == 3 && video::packets_sent == 3, "the new capture source gets one frame");

    session.mail->raw.shutdown.raise(true);
    const auto stopping = std::chrono::steady_clock::now();
    session.worker.join();
    check(!session.result && std::chrono::steady_clock::now() - stopping < 1s, "shutdown ends the idle session");
  }
  {
    pyrowave::host::skips = 3;
    session_t session {true};
    std::this_thread::sleep_for(1200ms);
    check(encodes == 4 && video::packets_sent == 1, "skipped encodes are retried until one frame is sent");
  }
  {
    pyrowave::host::skips = 1000000;
    session_t session {true};
    std::this_thread::sleep_for(500ms);
    check(encodes >= 1 && encodes <= 12 && video::packets_sent == 0, "retries of a skipped encode are paced");
  }
  pyrowave::host::skips = 0;
  return failures ? 1 : 0;
}
'''
if program.count("PRODUCTION_LOOP") != 1:
    raise AssertionError("expected exactly one production seam")
program = program.replace("PRODUCTION_LOOP", loop)

with tempfile.TemporaryDirectory(prefix="pyrowave-input-only-") as temporary:
    path = pathlib.Path(temporary)
    cpp, executable = path / "test.cpp", path / "test.exe"
    cpp.write_text(program, encoding="utf-8")
    if pathlib.Path(compiler).stem.lower() == "cl":
        command = [compiler, "/nologo", "/std:c++20", "/EHsc", "/O2", "/utf-8", str(cpp),
                   f"/Fe:{executable}", f"/Fo:{path / 'test.obj'}"]
    else:
        command = [compiler, "-std=c++20", "-O2", "-pthread", str(cpp), "-o", str(executable)]
    subprocess.run(command, check=True)
    subprocess.run([str(executable)], check=True, timeout=30)

print("Production PyroWave input-only loop stays idle, serves IDR requests and stops cleanly")
