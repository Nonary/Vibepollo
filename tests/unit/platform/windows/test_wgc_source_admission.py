#!/usr/bin/env python3
"""Replay the production WGC callback and admission method with controlled clocks.

WinRT, GPU delivery/publication and snapshot boundaries are deterministic models;
the callback body, admission state/method and IPC rate-update guard are extracted
unchanged from the helper. This establishes source admission, not Windows overlay
acceptance. --source-file selects a helper using the same admission interface.
"""

import argparse
from pathlib import Path
import subprocess
import tempfile


def block(source, marker):
    start = source.index(marker)
    opening = source.index("{", start)
    depth = 1
    end = opening + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("repository", type=Path)
    parser.add_argument("compiler", nargs="?", default="c++")
    parser.add_argument("--source-file", type=Path)
    parser.add_argument("--case", choices=("all", "cadence"), default="all")
    parser.add_argument("--emit-cpp", type=Path, help="write the replay for inspection without compiling or running it")
    args = parser.parse_args()
    source = (args.source_file or args.repository / "tools/sunshine_wgc_capture.cpp").read_text()
    state_start = source.index("  std::mutex _frame_mutex;")
    state_end = source.index("  std::jthread _delivery_thread;", state_start)
    ipc = source[source.index("void handle_ipc_message("):]
    code = r'''
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <condition_variable>
#include <mutex>
#include <deque>
#include <iostream>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "src/platform/windows/wgc_capture_policy.h"
using namespace std::chrono_literals;
std::ostringstream log_output;
#define BOOST_LOG(level) log_output
struct LARGE_INTEGER { int64_t QuadPart = 0; };
void QueryPerformanceFrequency(LARGE_INTEGER *frequency) { frequency->QuadPart = 24'000'000; }
namespace winrt {
  struct hresult_error { int code() const { return -1; } std::string message() const { return "stub error"; } };
  std::string to_string(const std::string &text) { return text; }
}
namespace platf::dxgi {
  constexpr uint32_t WGC_IPC_FLAG_DRAIN_TO_LATEST = 1;
  constexpr uint32_t WGC_ACTIVITY_ADMISSION_MESSAGE_MAGIC = 0x57474341;
  struct activity_admission_data_t { uint32_t magic; int32_t admission_fps; };
}
struct { uint32_t flags = platf::dxgi::WGC_IPC_FLAG_DRAIN_TO_LATEST; } g_config;
std::atomic<int32_t> g_activity_admission_fps {60};
std::atomic<uint32_t> g_activity_admission_generation {0};
struct ReplayClock {
  using rep = int64_t;
  using period = std::nano;
  using duration = std::chrono::nanoseconds;
  using time_point = std::chrono::time_point<ReplayClock>;
  static constexpr bool is_steady = true;
  static inline duration time {};
  static time_point now() { return time_point(time); }
};
struct Direct3D11CaptureFrame {
  bool valid = false;
  int pixels = 0;
  int64_t source = 0;
  Direct3D11CaptureFrame(std::nullptr_t = nullptr) {}
  Direct3D11CaptureFrame(int64_t timestamp, int content): valid(true), pixels(content), source(timestamp) {}
  explicit operator bool() const { return valid; }
  int Surface() const { return pixels; }
  struct timestamp_t { int64_t ticks; int64_t count() const { return ticks; } };
  timestamp_t SystemRelativeTime() const { return {source}; }
};
struct Direct3D11CaptureFramePool {
  mutable std::deque<Direct3D11CaptureFrame> frames;
  Direct3D11CaptureFrame TryGetNextFrame() const {
    if (frames.empty()) return nullptr;
    auto result = frames.front(); frames.pop_front(); return result;
  }
};
struct Delivery { int pixels; uint64_t qpc; int64_t callback_ns; };
// Shadow only the clock name. Extracted production bodies remain unchanged.
namespace replay {
namespace std {
  using namespace ::std;
  namespace chrono { using namespace ::std::chrono; using steady_clock = ::ReplayClock; }
}
struct Manager {
// ADMISSION_STATE
  std::atomic<bool> _shutting_down {false};
  std::deque<std::chrono::steady_clock::time_point> _drop_timestamps;
  std::atomic<uint64_t> _frame_pool_empty_drops {0}, _activity_rate_limited_frames {0};
  std::vector<Delivery> admitted, snapshots;
  std::optional<Delivery> pending;
  uint32_t captured = 0, drained = 0, replaced = 0, checks = 0;
  uint32_t _current_buffer_size = 1, _max_buffer_size = 2;
// DRAIN_POLICY
  void record_frame_pool_pressure(std::chrono::steady_clock::time_point) {}
  void record_frame_arrival(uint32_t count) { ++captured; drained += count; }
  int _peak_outstanding = 0;
  std::chrono::steady_clock::time_point _last_quiet_start {};
  double approximate_extra_pool_latency_ms(uint32_t) { return 0; }
  void create_or_adjust_frame_pool(uint32_t size) {
    if (_deferred_frame) std::abort();
    _current_buffer_size = size;
  }
// POOL_PRESSURE
  void check_and_adjust_frame_buffer() { ++checks; }
  void queue_frame_for_delivery(Direct3D11CaptureFrame, int pixels, uint64_t qpc) {
    Delivery next {pixels, qpc, ReplayClock::time.count()};
    admitted.push_back(next);
    replaced += pending.has_value();
    pending = next;
  }
  void publish_and_snapshot() {
    if (pending) { snapshots.push_back(*pending); pending.reset(); }
  }
// PROCESS_FRAME
// ADMISSION_METHOD
};
}
void handle_admission_message(std::span<const uint8_t> message) {
// IPC_UPDATE
}
void update(int fps, bool valid_magic = true) {
  platf::dxgi::activity_admission_data_t packet {
    valid_magic ? platf::dxgi::WGC_ACTIVITY_ADMISSION_MESSAGE_MAGIC : 0, fps
  };
  handle_admission_message({reinterpret_cast<const uint8_t *>(&packet), sizeof(packet)});
}
int failures = 0, checks = 0;
void check(bool condition, const char *message) {
  ++checks;
  if (!condition) { ++failures; std::cerr << "FAIL: " << message << '\n'; }
}
bool submit(replay::Manager &manager, int64_t source, int64_t callback_ns, int pixels = 7, bool snapshot = true) {
  ReplayClock::time = std::chrono::nanoseconds(callback_ns);
  Direct3D11CaptureFramePool pool;
  pool.frames.emplace_back(source, pixels);
  const auto before = manager.admitted.size();
  manager.process_frame(pool);
  if (snapshot) manager.publish_and_snapshot();
  return manager.admitted.size() != before;
}
void reset(int fps = 60) {
  g_activity_admission_fps = fps; g_activity_admission_generation = 0;
  g_config.flags = platf::dxgi::WGC_IPC_FLAG_DRAIN_TO_LATEST;
}
void cadence(int source_fps, int ceiling, bool jitter) {
  reset(ceiling); replay::Manager manager;
  for (int index = 0; index < source_fps; ++index) {
    submit(manager, 10'000'000LL + index * 10'000'000LL / source_fps,
           5'000'000'000LL + index * 1'000'000'000LL / source_fps + (jitter && index % 2 ? 4'000'000 : 0), index);
  }
  std::cout << "source=" << source_fps << " ceiling=" << ceiling << " jitter=" << jitter
            << " admitted=" << manager.admitted.size() << '/' << source_fps << '\n';
  const auto expected = static_cast<size_t>(std::min(source_fps, ceiling));
  check(manager.admitted.size() >= expected && manager.admitted.size() <= expected + 1,
        "one second supplies the target with at most one extra startup frame at low caps");
  check(manager.snapshots.size() == manager.admitted.size(), "modeled publication/snapshot carries each admitted frame");
  check(manager._activity_rate_limited_frames + manager.admitted.size() + manager._deferred_due.has_value() ==
          static_cast<size_t>(source_fps), "diagnostics count only superseded frames");
  check(manager.captured == static_cast<uint32_t>(source_fps), "callback records each source frame before admission");
  for (const auto &frame : manager.snapshots) {
    const auto source = 10'000'000LL + frame.pixels * 10'000'000LL / source_fps;
    check(frame.qpc == static_cast<uint64_t>(source * 12 / 5), "publication retains compositor timestamp in non-10MHz QPC ticks");
  }
  if (source_fps <= ceiling) {
    for (int index = 0; index < source_fps && index < static_cast<int>(manager.snapshots.size()); ++index)
      check(manager.snapshots[index].pixels == index, "changing content survives callback admission in order");
  }
}
int main() {
  cadence(60, 60, true);
  if (CADENCE_ONLY) return failures ? 1 : 0;
  cadence(60, 60, false);
  cadence(120, 60, true);
  cadence(240, 60, false);
  cadence(144, 60, false);
  cadence(60, 30, true);
  cadence(60, 120, true);

  // 120 FPS at the desktop 240 FPS ceiling. A 5 ms shift every twentieth
  // frame makes short/long pairs which the old minimum gap rejected.
  for (int fps : {120, 240}) {
    reset(240); replay::Manager jittered;
    for (int i = 0; i < 1200; ++i) {
      auto stamp = 10'000'000LL + i * 10'000'000LL / fps;
      if (i % 20 == 0) stamp += fps == 120 ? 50'000 : 10'000;
      submit(jittered, stamp, stamp * 100, i);
    }
    check(jittered.snapshots.size() == 1200 && jittered._activity_rate_limited_frames == 0 &&
          !jittered._deferred_due, "short source gaps at or below cap pass immediately");
  }

  // Sustained desktop overload. Model callbacks winning ties with the timer,
  // then let the last input go idle while it is still over budget.
  reset(240); replay::Manager desktop;
  for (int i = 0; i < 4800; ++i) {
    auto stamp = 10'000'000LL + i * 10'000'000LL / 480;
    submit(desktop, stamp, stamp * 100, i);
    check(desktop.admitted.size() <= static_cast<size_t>(4 + i / 2),
          "sustained 480 Hz desktop stays within 240 FPS plus bounded startup");
  }
  check(desktop.admitted.size() >= 2400 && desktop._deferred_due.has_value(),
        "saturated source uses available slots and retains the final frame");
  if (desktop._deferred_due) {
    ReplayClock::time = desktop._deferred_due->time_since_epoch() - 1ns;
    desktop.flush_deferred_frame();
    check(desktop.admitted.back().pixels == 4798, "no early GPU copy of deferred frame");
    ReplayClock::time += 1ns;
    desktop.flush_deferred_frame();
    desktop.flush_deferred_frame();
    desktop.publish_and_snapshot();
    check(desktop.snapshots.back().pixels == 4799 &&
          desktop.snapshots.back().qpc == (10'000'000LL + 4799LL * 10'000'000 / 480) * 12 / 5 &&
          desktop.admitted.size() + desktop._activity_rate_limited_frames == 4800,
          "idle tail delivered once with matching pixels and source timestamp");
  }

  reset(240); replay::Manager burst;
  for (int i = 0; i < 10; ++i)
    submit(burst, 10'000'000 + i * 1000, 1'000'000'000 + i * 100'000, i);
  check(burst.admitted.size() == 4 && burst._activity_rate_limited_frames == 5,
        "burst keeps one pending frame without copying each replacement");
  ReplayClock::time += 5ms;
  burst.flush_deferred_frame();
  check(burst.admitted.size() == 5 && burst.admitted.back().pixels == 9,
        "latest burst frame survives idle without another callback");

  check(burst.try_increase_buffer_size(ReplayClock::now()) && burst._current_buffer_size == 2,
        "adaptive pool leaves a slot available under copy pressure");
  burst._current_buffer_size = burst._max_buffer_size = 1;
  burst._deferred_pool_pressure = true;
  check(!burst.try_increase_buffer_size(ReplayClock::now()) && burst._current_buffer_size == 1,
        "single-buffer VRR never grows under copy pressure");

  // Run the timer between callbacks at a non-integral multiple of the cap.
  // Its copies and immediate copies must spend the same budget.
  // Repeated timestamps must not refill that budget twice on recovery.
  for (int group : {1, 2, 3, 4}) {
    reset(240); replay::Manager fast;
    for (int i = 0; i < 10000; ++i) {
      const auto now = 1s + i * 1ms;
      if (fast._deferred_due && fast._deferred_due->time_since_epoch() < now) {
        ReplayClock::time = fast._deferred_due->time_since_epoch();
        fast.flush_deferred_frame();
        check(fast.admitted.back().pixels == i - 1, "timer always takes the most recent callback");
      }
      const auto source = 10'000'000 + (i / group) * group * 10'000;
      submit(fast, source, std::chrono::duration_cast<std::chrono::nanoseconds>(now).count(), i);
    }
    check(fast.admitted.size() >= 2400 && fast.admitted.size() <= 2404,
          "timer and callback together respect sustained desktop copy budget");
    fast._shutting_down = true;
    ReplayClock::time += 1s;
    auto before_stop = fast.admitted.size();
    fast.flush_deferred_frame();
    check(fast.admitted.size() == before_stop, "shutdown prevents delayed copy");
  }

  reset(); replay::Manager unchanged;
  for (int index = 0; index < 60; ++index)
    submit(unchanged, 10'000'000LL + index * 10'000'000LL / 60,
           1'000'000'000LL + index * 1'000'000'000LL / 60, 99);
  check(unchanged.admitted.size() == 60, "unchanged pixels with advancing source timestamps are not deduplicated");

  reset(); replay::Manager duplicates;
  submit(duplicates, 10'000'000, 1'000'000'000);
  for (int index = 1; index <= 10; ++index) submit(duplicates, 10'000'000, 1'000'000'000LL + index * 20'000'000, index);
  check(duplicates.admitted.size() == 11 && duplicates.snapshots.back().pixels == 10,
        "repeated timestamp uses bounded fallback and keeps changing content live");
  check(submit(duplicates, 10'166'667, 1'300'000'000), "fresh source recovers after repeated timestamp");

  for (int64_t invalid : {0LL, -1LL, 10'000'000LL}) {
    reset(); replay::Manager fallback;
    for (int index = 0; index < 1000; ++index) submit(fallback, invalid, 1'000'000'000LL + index * 1'000'000);
    check(fallback.admitted.size() <= 61 && fallback.admitted.size() >= 60,
          "invalid timestamps retain bounded arrival fallback");
  }

  reset(); replay::Manager recovery;
  submit(recovery, 10'000'000, 1'000'000'000);
  submit(recovery, 0, 1'001'000'000);
  check(!submit(recovery, 10'166'666, 1'002'000'000), "missing timestamp cannot refill budget");
  check(submit(recovery, 10'333'333, 1'003'000'000), "advancing source recovers after missing timestamp");
  check(!submit(recovery, 1, 1'004'000'000), "backwards timestamp does not reset budget");
  check(!submit(recovery, 166'668, 1'005'000'000), "first advancing stamp only reanchors after a reset");
  check(submit(recovery, 333'335, 1'006'000'000), "reset timeline recovers source-based admission");

  reset(); replay::Manager backwards;
  for (int index = 0; index < 1000; ++index)
    submit(backwards, 10'000'000 - index, 1'000'000'000LL + index * 1'000'000);
  check(backwards.admitted.size() <= 61 && backwards.admitted.size() >= 58, "persistently nonmonotonic source remains bounded and live");

  reset(); replay::Manager idle;
  submit(idle, 10'000'000, 1'000'000'000);
  check(submit(idle, 60'000'000, 6'000'000'000), "first fresh frame after idle admitted immediately");
  check(submit(idle, 60'000'001, 6'000'000'100), "idle allows normal short pair");
  check(!submit(idle, 60'000'002, 6'000'000'200), "idle cannot bank unlimited copies");
  check(submit(idle, 60'166'666, 6'001'000'000), "valid source gap after idle independent of callback gap");

  reset(); replay::Manager caps;
  submit(caps, 10'000'000, 1'000'000'000);
  update(30);
  check(g_activity_admission_fps == 30 && g_activity_admission_generation == 2, "production IPC changes explicit cap and generation");
  check(submit(caps, 20'000'000, 2'000'000'000), "cap update resets source admission state");
  check(submit(caps, 20'166'667, 2'100'000'000), "30 FPS budget admits a short pair");
  check(!submit(caps, 20'166'668, 2'100'000'100), "30 FPS cap applies to source despite long callback gap");
  check(submit(caps, 20'333'334, 2'101'000'000), "explicit 30 FPS source interval admitted");
  update(120);
  check(submit(caps, 20'333'334, 2'102'000'000), "higher cap generation also resets admission");
  check(submit(caps, 20'333'335, 2'102'000'001), "higher cap admits short pair");
  check(!submit(caps, 20'333'336, 2'102'000'002), "new cap has bounded startup");
  check(submit(caps, 20'416'668, 2'103'000'000), "explicit 120 FPS cap honors quantized source interval");
  update(0); update(-1); update(30, false);
  check(g_activity_admission_fps == 120 && g_activity_admission_generation == 4, "invalid IPC updates preserve current cap and generation");

  reset(240); replay::Manager transition;
  check(submit(transition, 30'000'000, 3'000'000'000), "transition fixture establishes old cadence state");
  g_activity_admission_generation.store(1, std::memory_order_release);
  g_activity_admission_fps.store(120, std::memory_order_relaxed);
  std::atomic<bool> reader_started = false, reader_finished = false;
  bool transition_admitted = false;
  std::jthread reader([&] {
    reader_started = true;
    transition_admitted = submit(transition, 30'041'667, 3'004'166'700);
    reader_finished = true;
  });
  while (!reader_started) std::this_thread::yield();
  std::this_thread::sleep_for(1ms);
  check(!reader_finished, "reader waits while cadence snapshot generation is odd");
  g_activity_admission_generation.store(2, std::memory_order_release);
  reader.join();
  check(transition_admitted, "completed cadence snapshot resets admission once");
  check(submit(transition, 30'083'334, 3'008'333'400), "new cap admits short pair");
  check(!submit(transition, 30'083'335, 3'008'333'500), "new cap limits sustained oversupply");
  update(480);
  check(submit(transition, 30'083'336, 3'008'333'600, 42), "promotion clears old debt immediately");
  ReplayClock::time += 1s;
  transition.flush_deferred_frame();
  check(transition.admitted.back().pixels == 42 && !transition._deferred_due, "stale timer cannot publish across promotion");

  reset(0); replay::Manager disabled;
  for (int index = 0; index < 10; ++index) submit(disabled, 0, 1'000'000'000 + index);
  check(disabled.admitted.size() == 10, "disabled admission cap preserves existing pass-through behavior");

  reset(); replay::Manager backlog;
  Direct3D11CaptureFramePool pool;
  for (int index = 0; index < 60; ++index) pool.frames.emplace_back(10'000'000LL + index * 10'000'000LL / 60, index);
  ReplayClock::time = 2s;
  backlog.process_frame(pool);
  check(backlog.admitted.size() == 1 && backlog.admitted.back().pixels == 59 && backlog.drained == 59,
        "production drain-to-latest retains only newest backlog frame");
  submit(backlog, 20'000'000, 2'020'000'000, 60, false);
  check(backlog.pending.has_value() && backlog.replaced == 1, "modeled blocked delivery remains one latest pending frame");
  backlog.publish_and_snapshot();
  check(backlog.snapshots.size() == 1 && backlog.snapshots[0].pixels == 60, "modeled slow snapshot sees latest frame without backlog replay");
  backlog.process_frame(pool);
  check(backlog._frame_pool_empty_drops == 1 && backlog.admitted.size() == 2, "empty pool never manufactures admitted frames");

  reset(); g_config.flags = 0; replay::Manager fifo;
  pool.frames.emplace_back(10'000'000, 1); pool.frames.emplace_back(10'166'667, 2);
  fifo.process_frame(pool);
  check(fifo.admitted.size() == 1 && fifo.admitted[0].pixels == 1 && pool.frames.size() == 1,
        "existing non-draining mode still retrieves one frame");
  std::cout << checks << " checks, " << failures << " failures\n";
  return failures ? 1 : 0;
}
'''
    replacements = {
        "// ADMISSION_STATE": source[state_start:state_end],
        "// DRAIN_POLICY": block(source, "  bool drain_to_latest() const"),
        "// POOL_PRESSURE": block(source, "  bool try_increase_buffer_size("),
        "// PROCESS_FRAME": block(source, "  void process_frame(Direct3D11CaptureFramePool"),
        "// ADMISSION_METHOD": (block(source, "  void schedule_activity_frame(") + "\n"
                               + block(source, "  void flush_deferred_frame(")),
        "// IPC_UPDATE": block(ipc, "  if (message.size() == sizeof(platf::dxgi::activity_admission_data_t))"),
        "CADENCE_ONLY": "true" if args.case == "cadence" else "false",
    }
    for marker, replacement in replacements.items():
        code = code.replace(marker, replacement)
    if args.emit_cpp:
        args.emit_cpp.write_text(code)
        return
    with tempfile.TemporaryDirectory(prefix="wgc-source-admission-") as directory:
        cpp = Path(directory) / "replay.cpp"
        executable = Path(directory) / "replay"
        cpp.write_text(code)
        subprocess.run([args.compiler, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-I", str(args.repository), str(cpp), "-o", str(executable)], check=True)
        subprocess.run([str(executable)], check=True)


if __name__ == "__main__":
    main()
