#!/usr/bin/env python3
"""Compile unchanged production batching and queue dispatch with recording edges.

Uses real Moonlight wire packets and production endian conversion. No desktop,
configured application build, or platform injection is required. --source-file
can select the original input.cpp to demonstrate the regression.
"""
import argparse
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def function(source, signature):
    start = source.index(signature)
    brace = source.index('{', start)
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


PRELUDE = r'''
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <iostream>
#include <list>
#include <stdexcept>
#include "src/utility.h"
#include "src/controller_speaker_pcm.h"
#include "src/dualsense_controls_protocol.h"
#include "src/dualsense_mic_audio.h"
#include "src/input_validation_policy.h"
extern "C" {
#include <moonlight-common-c/src/Input.h>
#include <moonlight-common-c/src/Limelight.h>
}
#include "src/steam_controller_protocol.h"
namespace platf {
  struct gamepad_id_t { int global; std::uint8_t client; };
  struct gamepad_audio_status_t { gamepad_id_t id; std::uint8_t flags; };
  struct gamepad_mic_audio_t {
    gamepad_id_t id;
    std::uint32_t sequence;
    std::uint16_t sample_count;
    std::vector<std::uint8_t> opus_payload;
    std::chrono::steady_clock::time_point received_at;
  };
  std::uint8_t status = 0;
  std::vector<std::uint32_t> delivered;
  std::chrono::steady_clock::time_point mic_receive_clock;
  std::chrono::steady_clock::time_point received_at;
  void gamepad_audio_status(int, const gamepad_audio_status_t &event) { status = event.flags; }
  void gamepad_mic_audio(int, const gamepad_mic_audio_t &event) {
    received_at = event.received_at;
    if (!(status & dualsense_controls::audio_mic_muted)) delivered.push_back(event.sequence);
  }
}
namespace config { struct { bool controller = true; } input; }
struct worker_t {
  std::deque<std::function<void()>> tasks;
  template<class Function, class... Args>
  void push(Function function, Args... args) {
    tasks.emplace_back([=]() mutable { function(std::move(args)...); });
  }
  void drain() {
    while (!tasks.empty()) {
      auto function = std::move(tasks.front());
      tasks.pop_front();
      function();
    }
  }
} task_pool;
namespace input {
  constexpr int MAX_GAMEPADS = 16;
  int platf_input;
  using bytes_t = std::vector<std::uint8_t>;
  std::vector<bytes_t> dispatched;
  @QUEUED_PACKET@
  struct input_t {
    std::list<queued_input_packet_t> input_queue;
    std::mutex input_queue_lock;
    std::atomic_bool input_queue_task_scheduled {false};
    std::atomic_uint64_t guide_permission_state {1};
    bool input_closed = false;
    struct gamepad_t {
      int id = -1;
      bool guide_key_down = false;
      bool alloc_failed = false;
      std::optional<std::uint8_t> pending_audio_status;
    };
    std::vector<gamepad_t> gamepads {16};
    struct bindings_t {
      template<class Predicate> void bind(const bytes_t &, Predicate) {
        throw std::runtime_error("unexpected speaker binding");
      }
    } speaker_bindings;
  };
  void send_gamepad_state(const input_t::gamepad_t &) {}
  void refresh_input_geometry(const std::shared_ptr<input_t> &) {}
  void print(void *) {}
  namespace geometry {
    bool request_serialized_worker_wake(std::atomic_bool &scheduled) { return !scheduled.exchange(true); }
  }
  auto validate_packet(const bytes_t &data) { return validation::validate_packet(data).packet; }
  // Only the OS/platform edge is replaced. Capture the exact packet passed by
  // the production switch, including its size, magic, and network byte order.
  template<class Packet>
  void passthrough(std::shared_ptr<input_t> &, Packet *packet, bool = true) {
    const auto begin = reinterpret_cast<const std::uint8_t *>(packet);
    dispatched.emplace_back(begin, begin + sizeof(Packet));
  }
  void passthrough(PNV_UNICODE_PACKET packet) {
    const auto begin = reinterpret_cast<const std::uint8_t *>(packet);
    dispatched.emplace_back(begin, begin + sizeof(*packet));
  }
'''

TESTS = r'''
} // namespace input
#if TEST_CONTROLLER_MIC
struct session_t {
  std::shared_ptr<input::input_t> input;
  struct { int controlProtocolType; std::uint32_t mlFeatureFlags; } config;
  crypto::PERM permission = crypto::PERM::input_controller;
};
const auto dispatch_mic = @MIC_HANDLER@;
#endif
using namespace input;
int failures = 0;
void check(bool condition, const std::string &message) {
  if (!condition) { ++failures; std::cerr << "FAIL: " << message << '\n'; }
}
template<class Packet> bytes_t bytes(const Packet &packet) {
  const auto begin = reinterpret_cast<const std::uint8_t *>(&packet);
  return {begin, begin + sizeof(packet)};
}
template<class Packet> Packet packet(std::uint32_t magic) {
  Packet result {};
  result.header.size = util::endian::big(static_cast<std::uint32_t>(sizeof(Packet) - 4));
  result.header.magic = util::endian::little(magic);
  return result;
}
NV_REL_MOUSE_MOVE_PACKET move(short x, short y) {
  auto result = packet<NV_REL_MOUSE_MOVE_PACKET>(MOUSE_MOVE_REL_MAGIC_GEN5);
  result.deltaX = util::endian::big(x);
  result.deltaY = util::endian::big(y);
  return result;
}
NV_SCROLL_PACKET vertical(short amount) {
  auto result = packet<NV_SCROLL_PACKET>(SCROLL_MAGIC_GEN5);
  result.scrollAmt1 = result.scrollAmt2 = util::endian::big(amount);
  result.zero3 = util::endian::big<short>(0x1234);
  return result;
}
SS_HSCROLL_PACKET horizontal(short amount) {
  auto result = packet<SS_HSCROLL_PACKET>(SS_HSCROLL_MAGIC);
  result.scrollAmount = util::endian::big(amount);
  return result;
}
NV_MOUSE_BUTTON_PACKET button(bool down) {
  auto result = packet<NV_MOUSE_BUTTON_PACKET>(down ? MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5 : MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5);
  result.button = 1;
  return result;
}
NV_KEYBOARD_PACKET key(bool down) {
  auto result = packet<NV_KEYBOARD_PACKET>(down ? KEY_DOWN_EVENT_MAGIC : KEY_UP_EVENT_MAGIC);
  result.keyCode = util::endian::little<short>(0x41);
  return result;
}
template<class Packet>
void expect_batch(Packet destination, Packet source, const Packet &expected,
                  batch_result_e wanted, const std::string &name) {
  const auto before_source = bytes(source);
  // Exercise the actual header dispatch, not just a test arithmetic helper.
  const auto result = batch(reinterpret_cast<PNV_INPUT_HEADER>(&destination),
                            reinterpret_cast<PNV_INPUT_HEADER>(&source));
  check(result == wanted, name + ": result");
  check(bytes(destination) == bytes(expected), name + ": complete destination");
  check(bytes(source) == before_source, name + ": unchanged source");
}
void arithmetic_tests() {
  struct safe_case_t { short first, second, sum; const char *name; };
  for (const auto &test : {
         safe_case_t {120, 30, 150, "positive"},
         safe_case_t {-120, -30, -150, "negative"},
         safe_case_t {120, -120, 0, "cancellation"},
         safe_case_t {0, 0, 0, "zero"},
         safe_case_t {32760, 7, 32767, "upper boundary"},
         safe_case_t {-32760, -8, -32768, "lower boundary"},
         safe_case_t {32767, -32768, -1, "opposite extremes"}}) {
    expect_batch(move(test.first, test.second), move(test.second, test.first),
                 move(test.sum, test.sum), batch_result_e::batched, std::string("relative ") + test.name);
    expect_batch(vertical(test.first), vertical(test.second), vertical(test.sum),
                 batch_result_e::batched, std::string("vertical ") + test.name);
    expect_batch(horizontal(test.first), horizontal(test.second), horizontal(test.sum),
                 batch_result_e::batched, std::string("horizontal ") + test.name);
  }
  for (const auto &test : {safe_case_t {32767, 1, 0, "positive overflow"},
                           safe_case_t {-32768, -1, 0, "negative overflow"}}) {
    expect_batch(move(test.first, 100), move(test.second, 1), move(test.first, 100),
                 batch_result_e::terminate_batch, std::string("relative X ") + test.name);
    expect_batch(move(100, test.first), move(1, test.second), move(100, test.first),
                 batch_result_e::terminate_batch, std::string("relative Y ") + test.name);
    expect_batch(move(test.first, test.first), move(test.second, test.second), move(test.first, test.first),
                 batch_result_e::terminate_batch, std::string("relative XY ") + test.name);
    expect_batch(vertical(test.first), vertical(test.second), vertical(test.first),
                 batch_result_e::terminate_batch, std::string("vertical ") + test.name);
    expect_batch(horizontal(test.first), horizontal(test.second), horizontal(test.first),
                 batch_result_e::terminate_batch, std::string("horizontal ") + test.name);
  }
}
void expect_queue(std::initializer_list<bytes_t> queued, std::initializer_list<bytes_t> expected,
                  const std::string &name) {
  auto context = std::make_shared<input_t>();
  for (const auto &data : queued) context->input_queue.push_back({data, 1, true});
  dispatched.clear();
  task_pool.push(passthrough_next_message, context);
  task_pool.drain();
  check(dispatched == std::vector<bytes_t>(expected), name + ": dispatched packet order/content");
  check(context->input_queue.empty(), name + ": queue drained");
  check(!context->input_queue_task_scheduled.load(), name + ": worker flag cleared");
  check(task_pool.tasks.empty(), name + ": no duplicate worker tasks");
}
void queue_tests() {
  expect_queue({bytes(move(120, -4)), bytes(move(30, 2)), bytes(move(-10, 3))},
               {bytes(move(140, 1))}, "adjacent relative");
  expect_queue({bytes(vertical(120)), bytes(vertical(-30)), bytes(vertical(10))},
               {bytes(vertical(100))}, "adjacent vertical");
  expect_queue({bytes(horizontal(-120)), bytes(horizontal(30)), bytes(horizontal(-10))},
               {bytes(horizontal(-100))}, "adjacent horizontal");
  expect_queue({bytes(move(32760, 0)), bytes(move(7, 0)), bytes(move(1, 1)), bytes(move(2, 2))},
               {bytes(move(32767, 0)), bytes(move(3, 3))}, "relative overflow preserves safe prefix");
  expect_queue({bytes(move(100, -32768)), bytes(move(1, -1)), bytes(move(2, -2))},
               {bytes(move(100, -32768)), bytes(move(3, -3))}, "relative Y overflow preserves both axes");
  expect_queue({bytes(vertical(32767)), bytes(vertical(1)), bytes(vertical(2))},
               {bytes(vertical(32767)), bytes(vertical(3))}, "vertical overflow leaves later packets");
  expect_queue({bytes(horizontal(-32768)), bytes(horizontal(-1)), bytes(horizontal(-2))},
               {bytes(horizontal(-32768)), bytes(horizontal(-3))}, "horizontal overflow leaves later packets");
  expect_queue({bytes(move(1, 2)), bytes(button(true)), bytes(move(3, 4)), bytes(button(false))},
               {bytes(move(1, 2)), bytes(button(true)), bytes(move(3, 4)), bytes(button(false))},
               "mouse button boundaries");
  expect_queue({bytes(move(1, 2)), bytes(key(true)), bytes(move(3, 4)), bytes(key(false))},
               {bytes(move(1, 2)), bytes(key(true)), bytes(move(3, 4)), bytes(key(false))},
               "keyboard boundaries");
  expect_queue({bytes(vertical(1)), bytes(horizontal(2)), bytes(vertical(3)), bytes(horizontal(4))},
               {bytes(vertical(1)), bytes(horizontal(2)), bytes(vertical(3)), bytes(horizontal(4))},
               "scroll axis boundaries");
  expect_queue({bytes(move(1, 2)), bytes(vertical(1)), bytes(move(3, 4))},
               {bytes(move(1, 2)), bytes(vertical(1)), bytes(move(3, 4))}, "move scroll boundaries");
  expect_queue({bytes(button(true)), bytes(button(true)), bytes(button(false))},
               {bytes(button(true)), bytes(button(true)), bytes(button(false))}, "nonbatchable messages");
  expect_queue({}, {}, "empty queue");
}

#if TEST_CONTROLLER_MIC
void audio_queue_tests() {
  const auto controller = crypto::PERM::input_controller;
  const auto extended = dualsense_controls::session_feature;
  const auto microphone = dualsense_mic_audio::session_feature;
  const auto muted = dualsense_controls::audio_mic_muted;
  auto context = std::make_shared<input_t>();
  const auto status = [&](std::uint8_t flags, std::uint32_t features, crypto::PERM permission) {
    passthrough(context, {0, 0, 0, 8, 0x0a, 0, 0, 0x55, 0, flags, 0, 0}, permission@FEATURES@);
    (void) features;
  };
  const auto mic = [&](std::uint8_t seq) {
    const std::array<std::uint8_t, 13> wire {1, 1, 0, 0, seq, 0, 0, 0, 0xc0, 3, 1, 0, 0xaa};
    passthrough_controller_mic(context, wire, controller);
  };

  status(muted, 0, controller);
  task_pool.drain();
  check(!context->gamepads[0].pending_audio_status, "unnegotiated status never reaches a waiting slot");
  context->gamepads[0].id = 5;
  status(muted, 0, controller);
  task_pool.drain();
  check(platf::status == 0, "a live slot needs negotiation");
  platf::status = 0;
  status(muted, extended, crypto::PERM::input_mouse);
  task_pool.drain();
  check(platf::status == 0, "a live slot needs controller permission");
  status(1, extended, controller);
  task_pool.drain();
  check(platf::status == 1, "negotiated extended controls deliver jack status");

  status(0, microphone, controller);
  status(muted, microphone, controller);
  mic(1);
  task_pool.drain();
  check(platf::status == muted && platf::delivered.empty(), "earlier mute drops the microphone frame despite backlog");
  platf::delivered.clear();
  status(muted, microphone, controller);
  status(0, microphone, controller);
  const auto fresh_received_at = std::chrono::steady_clock::time_point {std::chrono::seconds(1)};
  platf::mic_receive_clock = fresh_received_at;
  mic(2);
  platf::mic_receive_clock += std::chrono::milliseconds(220);
  task_pool.drain();
  check(platf::delivered == std::vector<std::uint32_t>{2}, "earlier unmute allows the first fresh microphone frame");
  check(platf::received_at == fresh_received_at, "dispatch retains the control thread's receive time through a worker stall");

  platf::delivered.clear();
  session_t session {context, {1, microphone}};
  const std::array<std::uint8_t, 13> wire {1, 1, 0, 0, 3, 0, 0, 0, 0xc0, 3, 1, 0, 0xaa};
  const std::string_view payload {reinterpret_cast<const char *>(wire.data()), wire.size()};
  dispatch_mic(&session, payload);
  task_pool.drain();
  check(platf::delivered.empty(), "legacy control protocol rejects microphone audio");
  platf::delivered.clear();
  dispatched.clear();
  passthrough(context, bytes(packet<NV_MULTI_CONTROLLER_PACKET>(MULTI_CONTROLLER_MAGIC_GEN5)), controller@LEGACY_FEATURES@);
  task_pool.drain();
  check(dispatched.size() == 1, "legacy controller input is still dispatched");
  session.config.controlProtocolType = 13;
  dispatch_mic(&session, payload);
  task_pool.drain();
  check(platf::delivered == std::vector<std::uint32_t>{3}, "negotiated protocol 13 dispatches the microphone packet");
  platf::delivered.clear();
  for (bool mute_first : {false, true}) {
    if (mute_first) {
      status(muted, microphone, controller);
    }
    mic(4);
    config::input.controller = false;
    task_pool.drain();
    check(platf::delivered.empty(), mute_first ? "disabling controller input drops queued audio behind a mute"
                                             : "disabling controller input drops an already admitted microphone frame");
    platf::delivered.clear();
    config::input.controller = true;
  }
  status(0, microphone, controller);
  mic(5);
  task_pool.drain();
  check(platf::delivered == std::vector<std::uint32_t>{5}, "re-enabling controller input admits fresh unmuted audio");
  context->input_closed = true;
  mic(6);
  task_pool.drain();
  check(platf::delivered == std::vector<std::uint32_t>{5}, "closed contexts discard microphone packets");
}
#endif
int main() {
  static_assert(sizeof(short) == 2);
  arithmetic_tests();
  queue_tests();
#if TEST_CONTROLLER_MIC
  audio_queue_tests();
#endif
  if (failures) { std::cerr << failures << " batching checks failed\n"; return 1; }
  std::cout << "Production input batching and dispatch checks passed\n";
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source-file', type=Path, default=ROOT / 'src/input.cpp')
    parser.add_argument('--stream-source', type=Path, default=ROOT / 'src/stream.cpp')
    parser.add_argument('--moonlight-root', type=Path, default=ROOT / 'third-party')
    parser.add_argument('--compiler', default='g++')
    parser.add_argument('--json-include', default='', help='Semicolon-separated CMake JSON dependency include paths')
    parser.add_argument('--sanitize', action='store_true')
    args = parser.parse_args()
    source = args.source_file.read_text(encoding='utf-8')
    signatures = (
        '  enum class batch_result_e {',
        '  batch_result_e batch(PNV_REL_MOUSE_MOVE_PACKET',
        '  batch_result_e batch(PNV_ABS_MOUSE_MOVE_PACKET',
        '  batch_result_e batch(PNV_SCROLL_PACKET',
        '  batch_result_e batch(PSS_HSCROLL_PACKET',
        '  batch_result_e batch(PNV_MULTI_CONTROLLER_PACKET',
        '  batch_result_e batch(PSS_TOUCH_PACKET',
        '  batch_result_e batch(PSS_PEN_PACKET',
        '  batch_result_e batch(PSS_CONTROLLER_TOUCH_PACKET',
        '  batch_result_e batch(PSS_CONTROLLER_MOTION_PACKET',
        '  batch_result_e batch(PNV_INPUT_HEADER',
        '  void passthrough_next_message(std::shared_ptr<input_t> input)',
        '  void queue_input(',
        '  void passthrough(std::shared_ptr<input_t> &input, std::vector<std::uint8_t> &&input_data',
        '  void passthrough_controller_mic(',
    )
    bodies = [function(source, signature) for signature in signatures if signature in source]
    if signatures[-1] in source:
        bodies[-1] = bodies[-1].replace('std::chrono::steady_clock::now()', 'platf::mic_receive_clock')
    parser_source = (ROOT / 'src/dualsense_mic_audio.cpp').read_text(encoding='utf-8')
    mic_parser = parser_source[parser_source.index('namespace dualsense_mic_audio {'):parser_source.index('  slot_buffer::slot_buffer()')] + '}\n'
    stream = args.stream_source.read_text(encoding='utf-8')
    handler_marker = 'server->map(dualsense_mic_audio::packet_type, '
    test_mic = 'void passthrough_controller_mic(' in source and handler_marker in stream
    mic_handler = function(stream, handler_marker).removeprefix(handler_marker) if test_mic else ''
    has_features = 'std::uint32_t features)' in source
    tests = TESTS.replace('@MIC_HANDLER@', mic_handler).replace('@FEATURES@', ', features' if has_features else '')
    tests = tests.replace('@LEGACY_FEATURES@', ', 0' if has_features else '')
    prelude = PRELUDE.replace('namespace platf {', mic_parser + '\nnamespace platf {', 1)
    prelude = prelude.replace('@QUEUED_PACKET@', function(source, '  struct queued_input_packet_t {') + ';')
    bodies[0] += ';'
    with tempfile.TemporaryDirectory(prefix='input-batching-') as temporary:
        build = Path(temporary)
        cpp, executable = build / 'test.cpp', build / 'test'
        cpp.write_text(prelude + '\n'.join(bodies) + tests, encoding='utf-8')
        flags = ['-fsanitize=address,undefined', '-fno-omit-frame-pointer'] if args.sanitize else []
        includes = [flag for directory in args.json_include.split(';') if directory for flag in ('-I', directory)]
        subprocess.run([args.compiler, '-std=c++23', '-O0', '-g', '-Wall', '-Wextra', '-Werror',
                        '-Wno-missing-field-initializers', f'-DTEST_CONTROLLER_MIC={int(test_mic)}',
                        *flags, *includes, '-I', str(ROOT), '-I', str(args.moonlight_root),
                        str(cpp), str(ROOT / 'src/input_validation_policy.cpp'), '-o', str(executable)], check=True)
        subprocess.run([str(executable)], check=True, timeout=30)


if __name__ == '__main__':
    main()
