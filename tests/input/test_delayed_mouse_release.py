#!/usr/bin/env python3
"""Compile the production mouse/reset handlers with a deterministic input worker.

Run directly with Python; no platform backend, Moonlight, or configured build is
needed. --source can point at an older input.cpp to verify regression failures.
"""
import argparse
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def function(source, signature):
    start = source.index(signature)
    brace = source.index('{', start)
    depth = 1
    end = brace + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


PRELUDE = r'''
#include "src/input_session_config.h"
#include <algorithm>
#include <array>
#include <bitset>
#include <atomic>
#include <thread>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <optional>
#include <deque>
#include <functional>
#include <iostream>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
using namespace std::chrono_literals;
struct worker_t {
  using task_id_t = void *;
  struct timer_t { task_id_t task_id; };
  std::deque<std::function<void()>> tasks;
  std::map<task_id_t, std::function<void()>> timers;
  std::map<task_id_t, std::chrono::milliseconds> due_at;
  std::chrono::milliseconds now {};
  std::uintptr_t next_id = 10;
  void push(std::function<void()> f) { tasks.push_back(std::move(f)); }
  template<class Function, class Duration, class... Args>
  timer_t pushDelayed(Function f, Duration delay, Args... args) {
    std::function<void()> callback = [=] { f(args...); };
    auto id = reinterpret_cast<task_id_t>(++next_id);
    timers.emplace(id, std::move(callback));
    due_at.emplace(id, now + std::chrono::duration_cast<std::chrono::milliseconds>(delay));
    return {id};
  }
  bool cancel(task_id_t id) { due_at.erase(id); return timers.erase(id) != 0; }
  bool step() {
    if (!tasks.empty()) {
      auto f = std::move(tasks.front()); tasks.pop_front(); f();
      return true;
    }
    auto due = std::min_element(due_at.begin(), due_at.end(),
      [](const auto &a, const auto &b) { return a.second < b.second; });
    if (due == due_at.end() || due->second > now) return false;
    auto f = std::move(timers.at(due->first));
    cancel(due->first);
    f();
    return true;
  }
  void drain() {
    while (step()) {}
  }
  std::function<void()> take_timer() {
    assert(timers.size() == 1);
    auto f = std::move(timers.begin()->second); timers.clear(); due_at.clear(); return f;
  }
  void fire() { take_timer()(); }
} task_pool;
namespace thread_pool_util { using ThreadPool = worker_t; }
namespace task_pool_util { using TaskPool = worker_t; }
#define DISABLE_LEFT_BUTTON_DELAY ((worker_t::task_id_t) 0x01)
#define ENABLE_LEFT_BUTTON_DELAY nullptr
constexpr int BUTTON_LEFT = 1, BUTTON_RIGHT = 3, BUTTON_X2 = 5;
constexpr int MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5 = 1;
namespace config { struct {
  bool mouse = true, keyboard = true, controller = true;
  int guide_button_key = 0, guide_button_controller = 0;
  std::chrono::milliseconds key_repeat_delay {0}, key_repeat_period {10}, back_button_timeout {1000};
  std::unordered_map<short, short> keybindings;
} input; }
#define BOOST_LOG(level) std::clog
constexpr int LI_TOUCH_EVENT_CANCEL_ALL = 4;
constexpr int KEY_UP_EVENT_MAGIC = 2;
constexpr int MODIFIER_SHIFT = 1, MODIFIER_CTRL = 2, MODIFIER_ALT = 4;
constexpr int VKEY_SHIFT = 0x10, VKEY_LSHIFT = 0xA0, VKEY_RSHIFT = 0xA1;
constexpr int VKEY_CONTROL = 0x11, VKEY_LCONTROL = 0xA2, VKEY_RCONTROL = 0xA3;
constexpr int VKEY_MENU = 0x12, VKEY_LMENU = 0xA4, VKEY_RMENU = 0xA5;
struct keyboard_packet { struct { int magic; } header; char flags; short keyCode; char modifiers; };
using PNV_KEYBOARD_PACKET = keyboard_packet *;
int apply_shortcut(short key) { return key == 0x70; }
struct held_key_t { uint16_t host_key; uint8_t flags; uint8_t modifiers; };
struct host_key_t { unsigned owners = 0; uint16_t key = 0; uint8_t flags = 0; };
std::unordered_map<uint16_t, host_key_t> host_keys;
namespace platf {
  using input_t = int;
  struct gamepad_state_t {
    uint32_t buttonFlags = 0;
    uint8_t lt = 0, rt = 0;
    int16_t lsX = 0, lsY = 0, rsX = 0, rsY = 0;
  };
  constexpr int BACK = 0x20, HOME = 0x400;
  struct client_input_t { static inline int destroyed = 0; ~client_input_t() { ++destroyed; } };
  struct touch_input_t { int eventType = 0; };
  struct pen_input_t { int eventType = 0; };
  struct touch_port_t {};
  int touch_cancels = 0, pen_cancels = 0;
  void touch_update(client_input_t *, touch_port_t, touch_input_t t) { assert(t.eventType == LI_TOUCH_EVENT_CANCEL_ALL); ++touch_cancels; }
  void pen_update(client_input_t *, touch_port_t, pen_input_t p) { assert(p.eventType == LI_TOUCH_EVENT_CANCEL_ALL); ++pen_cancels; }
  std::vector<int> freed_gamepads;
  std::vector<std::pair<int, gamepad_state_t>> gamepad_events;
  void gamepad_update(int, int id, gamepad_state_t state) { gamepad_events.emplace_back(id, state); }
  void free_gamepad(int, int id) { freed_gamepads.push_back(id); }
}
std::bitset<16> gamepadMask;
void free_id(std::bitset<16> &mask, int id) { mask[id] = false; }
enum class button_state_e { NONE, DOWN, UP };
struct gamepad_t {
  int id = -1;
  bool alloc_failed = false;
  std::uint8_t arrival_type = 0;
  std::uint16_t arrival_capabilities = 0;
  std::optional<int> pending_steam_attributes;
  worker_t::task_id_t back_timeout_id = nullptr;
  platf::gamepad_state_t gamepad_state;
  bool guide_key_down = false;
  bool synthetic_home_down = false;
  worker_t::task_id_t home_release_id = nullptr;
  std::uint64_t back_timeout_generation = 0, home_release_generation = 0;
  button_state_e back_button_state = button_state_e::NONE;
};
namespace util::endian {
  template<class T> T big(T value) { return value; }
  template<class T> T little(T value) { return value; }
}
struct button_packet { struct { int magic; } header; int button; };
using PNV_MOUSE_BUTTON_PACKET = button_packet *;
struct relative_packet { int deltaX, deltaY; };
using PNV_REL_MOUSE_MOVE_PACKET = relative_packet *;
struct controller_t {
  void move_relative(std::array<int, 2>) {}
} controller;
auto mouse_controller = &controller;
struct input_t {
  enum { CTRL = 1, ALT = 2, SHIFT = 4, SHORTCUT = 7 };
  int shortcutFlags = 0;
  std::unordered_map<uint16_t, held_key_t> keys;
  worker_t::task_id_t key_press_repeat_id = nullptr;
  uint16_t repeating_key = 0;
  // Fake backend constructor; compile the production field initializers below.
  explicit input_t(input::guide_button_config_t guide_button = {config::input.guide_button_key, config::input.guide_button_controller}):
      guide_button_key {guide_button.key},
      guide_button_controller {guide_button.controller} {}
  const int guide_button_key;
  const int guide_button_controller;
  bool guide_key_pressed = false;
  bool input_closed = false;
  std::vector<gamepad_t> gamepads {16};
  std::atomic_uint32_t allocated_gamepads {0};
  // Stands in for controller_speaker_pcm::owner_bindings: no speaker binding is ever queued here.
  struct { std::uint64_t take(std::uint8_t) { return 0; } } speaker_bindings;
  std::unique_ptr<platf::client_input_t> client_context;
  int accumulated_vscroll_delta = 0, accumulated_hscroll_delta = 0;
  worker_t::task_id_t mouse_left_button_timeout = nullptr;
  std::chrono::steady_clock::time_point mouse_left_release_deadline;
  bool mouse_left_button_delay = true;
  std::mutex input_queue_lock;
  std::list<int> input_queue;
};
std::array<std::uint8_t, BUTTON_X2 + 1> mouse_press {};
std::array<input_t *, BUTTON_X2 + 1> mouse_press_owner {};
worker_t::task_id_t key_press_repeat_id {};
std::unordered_map<int, bool> key_press;
int platf_input;
int vk_from_kpid(int x) { return x; }
int flags_from_kpid(int) { return 0; }
struct event_t {
  int button; bool release;
  bool operator==(const event_t &) const = default;
};
std::vector<event_t> events;
namespace platf {
  void button_mouse(int, int button, bool release) { events.push_back({button, release}); }
  struct keyboard_event_t { int key; bool release; int flags; bool operator==(const keyboard_event_t &) const = default; };
  std::vector<keyboard_event_t> keyboard_events;
  void keyboard_update(int, int key, bool release, int flags) { keyboard_events.push_back({key, release, flags}); }
}
'''

def production_prelude(source):
    """Use the actual production tracking arrays, including their bounds."""
    import re
    prelude = PRELUDE
    if '  struct queued_input_packet_t {' in source:
        start = source.index('  struct queued_input_packet_t {')
        end = source.index('\n  struct input_t {', start)
        prelude = prelude.replace('struct input_t {', source[start:end] + '\nstruct input_t {')
        prelude = prelude.replace('  std::list<int> input_queue;', '  std::list<queued_input_packet_t> input_queue;\n  std::atomic_uint64_t guide_permission_state {1};\n  std::atomic_bool input_queue_task_scheduled {false};\n  int feedback_queue = 0;\n  bool persist_gamepads = false;')
    for name in ('mouse_press', 'mouse_press_owner'):
        pattern = rf'(?:static )?std::array<[^;]+> {name} {{}};'
        declaration = re.search(pattern, source)
        if declaration:
            prelude = re.sub(pattern, declaration.group(), prelude)
    # Keep this fake backend constructor's value transfers identical to the
    # production constructor. Session selection is tested through the real
    # config resolver and allocation adapters in test_guide_session_config.py.
    for name in ('guide_button_key', 'guide_button_controller'):
        pattern = rf'{name} \{{guide_button\.[^}}]+\}}'
        initializer = re.search(pattern, source)
        if initializer:
            prelude = re.sub(pattern, initializer.group(), prelude)
    return prelude


TESTS = r'''
void button(std::shared_ptr<input_t> &input, int code, bool release) {
  button_packet packet {{release ? MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5 : 0}, code};
  passthrough(input, &packet);
}
void click(std::shared_ptr<input_t> &input) {
  button(input, BUTTON_LEFT, false);
  button(input, BUTTON_LEFT, true);
}
void expect(std::initializer_list<event_t> wanted) {
  if (events != std::vector<event_t>(wanted)) {
    std::cerr << "Unexpected host mouse events:";
    for (auto event : events) std::cerr << ' ' << event.button << (event.release ? " up" : " down");
    std::cerr << '\n'; std::exit(1);
  }
}
int main(int argc, char **argv) {
  assert(argc == 2);
  auto a = std::make_shared<input_t>();
  auto b = std::make_shared<input_t>();
  std::string test = argv[1];
  if (test == "cancelled_release") {
    click(a); reset(a); task_pool.drain();
    expect({{1, false}, {1, true}});
    assert(task_pool.timers.empty());
  } else if (test == "completed_release") {
    click(a); task_pool.fire(); reset(a); task_pool.drain();
    expect({{1, false}, {1, true}});
  } else if (test == "running_release") {
    click(a);
    auto running = task_pool.take_timer(); // cancellation can no longer find it
    reset(a); running(); task_pool.drain(); // single worker finishes it first
    expect({{1, false}, {1, true}});
  } else if (test == "queued_release") {
    button(a, 1, false);
    task_pool.push([&] { button(a, 1, true); });
    reset(a); task_pool.drain();
    expect({{1, false}, {1, true}});
    assert(task_pool.timers.empty());
  } else if (test == "relative_move_pending") {
    click(a); relative_packet move {1, 0}; passthrough(a, &move);
    reset(a); task_pool.drain();
    expect({{1, false}, {1, true}});
    assert(task_pool.timers.empty());
  } else if (test == "relative_release_immediate") {
    relative_packet move {1, 0}; passthrough(a, &move); click(a);
    expect({{1, false}, {1, true}});
    assert(task_pool.timers.empty());
  } else if (test == "right_click_order") {
    click(a); button(a, BUTTON_RIGHT, false); button(a, BUTTON_RIGHT, true);
    task_pool.fire(); reset(a); task_pool.drain();
    expect({{1, false}, {3, false}, {3, true}, {1, true}});
  } else if (test == "relative_right_press") {
    click(a); relative_packet move {1, 0}; passthrough(a, &move);
    button(a, BUTTON_RIGHT, false); task_pool.fire();
    expect({{1, false}, {3, false}, {1, true}});
    reset(a); task_pool.drain();
    expect({{1, false}, {3, false}, {1, true}, {3, true}});
  } else if (test == "newer_client_pending_release") {
    click(a); click(b); reset(a); task_pool.drain();
    expect({{1, false}, {1, false}});
    task_pool.fire(); expect({{1, false}, {1, false}, {1, true}});
  } else if (test == "newer_client_press_reset") {
    click(a); button(b, 1, false); reset(a); task_pool.drain();
    expect({{1, false}, {1, false}});
    reset(b); task_pool.drain();
    expect({{1, false}, {1, false}, {1, true}});
  } else if (test == "newer_client_press_timer") {
    click(a); button(b, 1, false); task_pool.fire(); reset(a); task_pool.drain();
    expect({{1, false}, {1, false}});
    assert(a->mouse_left_button_timeout == nullptr);
    reset(b); task_pool.drain();
    expect({{1, false}, {1, false}, {1, true}});
  } else if (test == "newer_press_timer") {
    click(a); button(a, 1, false); task_pool.fire();
    expect({{1, false}, {1, false}});
    assert(a->mouse_left_button_timeout == nullptr);
    button(a, 1, true); task_pool.fire();
    expect({{1, false}, {1, false}, {1, true}});
  } else if (test == "reset_is_serialized") {
    click(a); reset(a);
    assert(task_pool.timers.size() == 1); // no cross-thread cancellation
    task_pool.drain(); expect({{1, false}, {1, true}});
  } else if (test == "reset_discards_buffered_packets") {
    a->input_queue.emplace_back(); reset(a); task_pool.drain();
    assert(a->input_queue.empty());
  } else if (test == "overlapping_client_releases_first") {
    button(a, 1, false); button(b, 1, false); button(b, 1, true);
    // Reproduce the old foreign timer running before the owner's release.
    if (!task_pool.timers.empty()) task_pool.fire();
    button(a, 1, true);
    if (!task_pool.timers.empty()) task_pool.fire();
    expect({{1, false}, {1, true}});
    assert(mouse_press_owner[1] == nullptr && !mouse_press[1]);
  } else if (test == "overlapping_client_disconnects_first") {
    button(a, 1, false); button(b, 1, false); button(b, 1, true);
    reset(b); task_pool.drain(); expect({{1, false}});
    assert(mouse_press[1] && mouse_press_owner[1] == a.get());
    button(a, 1, true); task_pool.fire(); expect({{1, false}, {1, true}});
  } else if (test == "overlapping_owner_disconnects_first") {
    button(a, 1, false); button(b, 1, false);
    reset(a); task_pool.drain(); button(b, 1, true);
    expect({{1, false}, {1, true}});
    assert(task_pool.timers.empty() && mouse_press_owner[1] == nullptr);
  } else if (test == "overlapping_owner_releases_first") {
    button(a, 1, false); button(b, 1, false);
    button(a, 1, true); button(b, 1, true); task_pool.fire();
    expect({{1, false}, {1, true}});
    assert(task_pool.timers.empty() && mouse_press_owner[1] == nullptr);
  } else if (test == "foreign_release_after_newer_press") {
    click(a); button(b, 1, false); button(a, 1, true);
    task_pool.fire(); reset(a); task_pool.drain();
    expect({{1, false}, {1, false}});
    assert(mouse_press[1] && mouse_press_owner[1] == b.get());
    button(b, 1, true); task_pool.fire();
    expect({{1, false}, {1, false}, {1, true}});
  } else if (test == "foreign_relative_release") {
    relative_packet move {1, 0}; passthrough(a, &move); passthrough(b, &move);
    button(a, 1, false); button(b, 1, false); button(b, 1, true);
    expect({{1, false}});
    button(a, 1, true); expect({{1, false}, {1, true}});
    assert(task_pool.timers.empty());
  } else if (test == "foreign_right_release") {
    button(a, BUTTON_RIGHT, false); button(b, BUTTON_RIGHT, false);
    button(b, BUTTON_RIGHT, true); expect({{3, false}});
    reset(b); task_pool.drain(); expect({{3, false}});
    button(a, BUTTON_RIGHT, true); expect({{3, false}, {3, true}});
  } else { return 2; }
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', type=Path, default=ROOT / 'src/input.cpp')
    args = parser.parse_args()
    source = args.source.read_text()
    handlers = '\n'.join(function(source, signature) for signature in (
        'void passthrough(std::shared_ptr<input_t> &input, PNV_REL_MOUSE_MOVE_PACKET packet)',
        'void finish_mouse_left_release(',
        'void passthrough(std::shared_ptr<input_t> &input, PNV_MOUSE_BUTTON_PACKET packet',
        'uint16_t host_keycode(uint16_t key)',
        'void release_key(const held_key_t &key)',
        'void free_gamepad(platf::input_t &platf_input, int id)',
        'void reset_gamepad(gamepad_t &gamepad)',
        'void reset(std::shared_ptr<input_t> &input)',
    ) if signature in source)
    cases = [
        'cancelled_release', 'completed_release', 'running_release', 'queued_release',
        'relative_move_pending', 'relative_release_immediate', 'right_click_order',
        'relative_right_press', 'newer_client_pending_release',
        'newer_client_press_reset', 'newer_client_press_timer', 'newer_press_timer',
        'reset_is_serialized', 'reset_discards_buffered_packets',
        'overlapping_client_releases_first', 'overlapping_client_disconnects_first',
        'overlapping_owner_disconnects_first', 'overlapping_owner_releases_first',
        'foreign_release_after_newer_press', 'foreign_relative_release',
        'foreign_right_release',
    ]
    failures = []
    with tempfile.TemporaryDirectory(prefix='delayed-mouse-release-') as temp:
        cpp = Path(temp) / 'test.cpp'
        binary = Path(temp) / 'test'
        cpp.write_text(production_prelude(source) + handlers + TESTS)
        subprocess.run(['c++', '-I', str(ROOT), '-std=c++20', '-Wall', '-Wextra', '-Wno-sign-compare', '-Wno-unused-const-variable',
                        str(cpp), '-o', str(binary)], check=True)
        for case in cases:
            result = subprocess.run([str(binary), case], capture_output=True, text=True)
            print(f'{"PASS" if result.returncode == 0 else "FAIL"}: {case}')
            if result.returncode:
                failures.append(case)
                print(result.stderr, end='')
    print(f'{len(cases) - len(failures)}/{len(cases)} passed')
    return bool(failures)


if __name__ == '__main__':
    raise SystemExit(main())
