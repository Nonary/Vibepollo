#!/usr/bin/env python3
"""Exercise Back-to-Home pulses on the production shared input worker paths.

The existing disconnect harness compiles the real packet handlers and reset
functions. Its deterministic timers let other input and disconnects run between
Home press and release, including callbacks already removed from the timer queue.
Use --source with an older input.cpp as a regression control.
"""
import test_disconnect_release as harness

def discovery_handlers(source):
    boundary = r'''
using PNV_INPUT_HEADER = decltype(keyboard_packet::header) *;
struct relative_move { decltype(keyboard_packet::header) header; short deltaX, deltaY; };
struct absolute_move { decltype(keyboard_packet::header) header; short x, y, width, height; };
int motion_total = 0;
bool charge_for_movement = false;
std::function<void()> complete_discovery;
bool discovery_started = false;
bool discovery_succeeds = false;
std::vector<std::pair<int, bool>> delivered_packets;
namespace platf {
  bool start_keyboard_mouse(input_t &, std::function<void()> ready) {
    if (std::exchange(discovery_started, true)) return false;
    complete_discovery = std::move(ready);
    return true;
  }
}
void dispatch_input_packet(std::shared_ptr<input_t> &input, queued_input_packet_t &entry) {
  auto *header = reinterpret_cast<PNV_INPUT_HEADER>(entry.data.data());
  delivered_packets.emplace_back(header->magic, discovery_succeeds);
  if (header->magic == KEY_DOWN_EVENT_MAGIC || header->magic == KEY_UP_EVENT_MAGIC) {
    passthrough(input, reinterpret_cast<PNV_KEYBOARD_PACKET>(entry.data.data()) @GUIDE@);
  } else if (header->magic == MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5 || header->magic == MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5) {
    passthrough(input, reinterpret_cast<PNV_MOUSE_BUTTON_PACKET>(entry.data.data()) @TIME@);
  } else if (header->magic == MOUSE_MOVE_REL_MAGIC_GEN5) {
    motion_total += reinterpret_cast<relative_move *>(entry.data.data())->deltaX;
  } else if (header->magic == MOUSE_MOVE_ABS_MAGIC) {
    input->mouse_left_button_delay = true;
  }
  if (charge_for_movement && (header->magic == MOUSE_MOVE_REL_MAGIC_GEN5 || header->magic == MOUSE_MOVE_ABS_MAGIC)) {
    task_pool.now += 2ms;
  }
}
'''
    boundary = boundary.replace('@GUIDE@', ', true, entry.guide_pressed_at_deferral'
                                if 'guide_pressed_at_deferral' in source else '')
    boundary = boundary.replace('@TIME@', ', entry.received_at' if 'received_at' in source else '')
    if 'batch(previous, payload)' in source:
        boundary += r'''
using PNV_ABS_MOUSE_MOVE_PACKET = absolute_move *;
''' + harness.function(source, 'enum class batch_result_e {') + ';\n'
        for marker in ('PNV_REL_MOUSE_MOVE_PACKET', 'PNV_ABS_MOUSE_MOVE_PACKET'):
            body = harness.function(source, 'batch_result_e batch(' + marker)
            boundary += '\n' + body.replace('PNV_REL_MOUSE_MOVE_PACKET', 'relative_move *') + '\n'
        boundary += r'''
batch_result_e batch(PNV_INPUT_HEADER a, PNV_INPUT_HEADER b) {
  if (a->magic == b->magic && a->magic == MOUSE_MOVE_REL_MAGIC_GEN5)
    return batch(reinterpret_cast<relative_move *>(a), reinterpret_cast<relative_move *>(b));
  if (a->magic == b->magic && a->magic == MOUSE_MOVE_ABS_MAGIC)
    return batch(reinterpret_cast<absolute_move *>(a), reinterpret_cast<absolute_move *>(b));
  return batch_result_e::terminate_batch;
}
'''
    declarations = ('static std::list<std::pair<std::weak_ptr<input_t>, queued_input_packet_t>> '
                    'deferred_keyboard_mouse;')
    assert declarations in source
    return boundary + declarations + '\n' + '\n'.join(harness.function(source, marker) for marker in (
        'static void drain_deferred_keyboard_mouse(',
        'static bool defer_keyboard_mouse(',
    )) + r'''
void connect(std::shared_ptr<input_t> &, int, int, int);
platf::gamepad_state_t state(const std::shared_ptr<input_t> &);
bool home(const std::shared_ptr<input_t> &);
'''

harness.TESTS = r'''
void connect(std::shared_ptr<input_t> &input, int mask, int flags = 0, int x = 0) {
  controller_packet p {}; p.controllerNumber = 0; p.activeGamepadMask = mask;
  p.buttonFlags = flags; p.leftStickX = x; passthrough(input, &p);
}
void key(std::shared_ptr<input_t> &input, bool release = false) {
  keyboard_packet p {{release ? KEY_UP_EVENT_MAGIC : 0}, 0, 124, 0}; passthrough(input, &p);
}
platf::gamepad_state_t state(const std::shared_ptr<input_t> &input) {
  for (auto it = platf::gamepad_events.rbegin(); it != platf::gamepad_events.rend(); ++it)
    if (it->first == input->gamepads[0].id) return it->second;
  std::abort();
}
bool home(const std::shared_ptr<input_t> &input) { return state(input).buttonFlags & platf::HOME; }
void pulse(std::shared_ptr<input_t> &input, int flags = 0) {
  connect(input, 1, platf::BACK | flags); task_pool.fire();
}
int main(int argc, char **argv) {
  assert(argc == 2);
  config::input.guide_button_key = 124;
  auto a = std::make_shared<input_t>();
  const std::string test = argv[1];
  if (test == "pulse_does_not_block_worker") {
    pulse(a); assert(home(a)); assert(task_pool.timers.size() == 1);
    bool serviced = false;
    task_pool.push([&] {
      button_packet p {{0}, BUTTON_RIGHT}; passthrough(a, &p);
      connect(a, 1, 0x1000, 321); serviced = true;
    });
    task_pool.drain();
    assert(serviced && home(a) && state(a).lsX == 321);
    assert((events == std::vector<event_t>{{BUTTON_RIGHT, false}}));
    task_pool.fire(); assert(!home(a));
    assert(state(a).buttonFlags == 0x1000 && state(a).lsX == 321);
  } else if (test == "native_home_survives_release") {
    pulse(a, platf::HOME); assert(home(a));
    task_pool.fire(); assert(home(a));
    connect(a, 1); assert(!home(a));
  } else if (test == "native_home_latest_state") {
    pulse(a); connect(a, 1, platf::HOME); task_pool.fire(); assert(home(a));
    connect(a, 1); assert(!home(a));
  } else if (test == "native_release_during_pulse") {
    pulse(a, platf::HOME); connect(a, 1); assert(home(a));
    task_pool.fire(); assert(!home(a));
  } else if (test == "guide_outlives_synthetic_home") {
    pulse(a); key(a); task_pool.fire(); assert(home(a));
    key(a, true); assert(!home(a));
  } else if (test == "synthetic_home_outlives_guide") {
    connect(a, 1); key(a); pulse(a); key(a, true); assert(home(a));
    task_pool.fire(); assert(!home(a));
  } else if (test == "disconnect_during_pulse") {
    pulse(a); reset(a); task_pool.drain();
    assert(a->gamepads[0].id == -1 && task_pool.timers.empty());
    assert(platf::gamepad_events.back().second.buttonFlags == 0);
  } else if (test == "removed_controller_cancels_release") {
    pulse(a); connect(a, 0);
    assert(task_pool.timers.empty() && a->gamepads[0].id == -1);
    connect(a, 1, platf::HOME); assert(home(a));
  } else if (test == "dequeued_release_cannot_touch_reallocated_slot") {
    pulse(a); auto stale = task_pool.take_timer();
    connect(a, 0); connect(a, 1, platf::HOME);
    auto count = platf::gamepad_events.size(); stale();
    assert(home(a) && count == platf::gamepad_events.size());
  } else if (test == "dequeued_back_cannot_touch_reallocated_slot") {
    connect(a, 1, platf::BACK); auto stale = task_pool.take_timer();
    connect(a, 0); connect(a, 1);
    auto count = platf::gamepad_events.size(); stale();
    assert(!home(a) && count == platf::gamepad_events.size() && task_pool.timers.empty());
  } else if (test == "released_back_cancels_dequeued_timeout") {
    connect(a, 1, platf::BACK); auto stale = task_pool.take_timer();
    connect(a, 1); auto count = platf::gamepad_events.size(); stale();
    assert(!home(a) && count == platf::gamepad_events.size() && task_pool.timers.empty());
  } else if (test == "old_release_cannot_shorten_new_pulse") {
    pulse(a); auto old_release = task_pool.take_timer();
    connect(a, 1); connect(a, 1, platf::BACK); task_pool.fire();
    assert(home(a)); auto count = platf::gamepad_events.size(); old_release();
    assert(home(a) && count == platf::gamepad_events.size());
    task_pool.fire(); assert(!home(a));
  } else if (test == "back_release_still_cancels_long_press") {
    connect(a, 1, platf::BACK); connect(a, 1);
    assert(task_pool.timers.empty() && !home(a));
@DISCOVERY_CASES@
  } else return 2;
}
'''

DISCOVERY_TEST = r'''
template<class Packet>
void admit(std::shared_ptr<input_t> &input, const Packet &packet, std::chrono::milliseconds at) {
  const auto *bytes = reinterpret_cast<const uint8_t *>(&packet);
  queued_input_packet_t entry{{bytes, bytes + sizeof(packet)}};
  @RECEIVED_AT@
  if (!defer_keyboard_mouse(input, entry)) dispatch_input_packet(input, entry);
}

void replay_case(std::string_view test) {
  config::input.guide_button_key = VKEY_LCONTROL;
  config::input.back_button_timeout = 120ms;
  auto input = std::make_shared<input_t>();
  auto peer = std::make_shared<input_t>();
  if (test == "guide_released_before_discovery" || test == "guide_pressed_after_admission") {
    connect(input, 1, 0, 0);
    const bool consumed = test == "guide_released_before_discovery";
    if (consumed) admit(input, keyboard_packet{{KEY_DOWN_EVENT_MAGIC}, 0, VKEY_LCONTROL, 0}, 0ms);
    admit(input, keyboard_packet{{KEY_DOWN_EVENT_MAGIC}, 0, 0x41, MODIFIER_CTRL}, 1ms);
    admit(input, keyboard_packet{{KEY_UP_EVENT_MAGIC}, 0, 0x41, 0}, 2ms);
    admit(input, keyboard_packet{{consumed ? KEY_UP_EVENT_MAGIC : KEY_DOWN_EVENT_MAGIC}, 0, VKEY_LCONTROL, 0}, 3ms);
    assert(home(input) != consumed && platf::keyboard_events.empty());
    complete_discovery(); task_pool.drain();
    if (consumed) {
      assert((platf::keyboard_events == std::vector<platf::keyboard_event_t>{{0x41,false,0},{0x41,true,0}}));
    } else {
      assert(platf::keyboard_events.size() == 4 && platf::keyboard_events[0].key == VKEY_CONTROL);
    }
    return;
  }
  if (test == "right_hold_after_deferred_left_up" || test == "nearby_deferred_right_click" ||
      test == "right_hold_during_movement_burst") {
    const bool near = test == "nearby_deferred_right_click";
    const bool burst = test == "right_hold_during_movement_burst";
    if (burst) {
      charge_for_movement = true;
      for (short i = 0; i < 96; ++i) {
        task_pool.now = std::chrono::milliseconds(i);
        admit(input, absolute_move{{MOUSE_MOVE_ABS_MAGIC}, i, i, 100, 100}, task_pool.now);
      }
      task_pool.now = 100ms;
      complete_discovery();
    } else {
      admit(input, absolute_move{{MOUSE_MOVE_ABS_MAGIC}, 1, 1, 100, 100}, 0ms);
    }
    auto advance = [&](std::chrono::milliseconds to) {
      if (burst) {
        while (task_pool.now < to) {
          if (!task_pool.step()) task_pool.now += 1ms;
        }
      }
    };
    advance(115ms);
    admit(input, button_packet{{MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5}, BUTTON_LEFT}, 115ms);
    advance(135ms);
    admit(input, button_packet{{MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5}, BUTTON_LEFT}, 135ms);
    advance(210ms);
    admit(input, button_packet{{MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5}, BUTTON_RIGHT}, near ? 140ms : 210ms);
    if (!burst) {
      task_pool.now = 400ms;
      complete_discovery();
    }
    task_pool.drain();
    if (near) {
      task_pool.now += 10ms; task_pool.drain();
      assert((events == std::vector<event_t>{{1,false},{3,false},{3,true},{1,true}}));
    } else {
      assert((events == std::vector<event_t>{{1,false},{1,true},{3,false}}));
      assert(mouse_press[BUTTON_RIGHT] && mouse_press_owner[BUTTON_RIGHT] == input.get());
      admit(input, button_packet{{MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5}, BUTTON_RIGHT}, 410ms);
      assert((events.back() == event_t{3,true}));
    }
    return;
  }
  const bool short_press = test == "short_back_during_burst";
  const bool alternate_sessions = test == "back_during_unbatchable_burst";
  connect(input, 1, platf::BACK, 0);
  for (int i = 0; i < 96; ++i) {
    task_pool.now = std::chrono::milliseconds(i);
    admit(alternate_sessions && i % 2 ? peer : input, relative_move{{MOUSE_MOVE_REL_MAGIC_GEN5}, 1, 0}, task_pool.now);
  }
  task_pool.now = 100ms;
  charge_for_movement = true;
  complete_discovery();
  const auto release_at = short_press ? 110ms : 210ms;
  while (task_pool.now < release_at) {
    if (!task_pool.step()) task_pool.now += 1ms;
  }
  task_pool.push([&] { connect(input, 1, 0, 0); });
  task_pool.drain();
  task_pool.now += 101ms;
  task_pool.drain();
  unsigned home_edges = 0;
  bool previous_home = false;
  for (const auto &event : platf::gamepad_events) {
    const bool current_home = (event.second.buttonFlags & platf::HOME) != 0;
    if (current_home && !previous_home) ++home_edges;
    previous_home = current_home;
  }
  assert(home_edges == (short_press ? 0u : 1u) && state(input).buttonFlags == 0);
  assert(motion_total == 96 && delivered_packets.size() == (alternate_sessions ? 96u : 1u));
}

void discovery_case(std::string_view test) {
  auto active = std::make_shared<input_t>();
  auto other = std::make_shared<input_t>();
  const bool short_hold = test == "short_back_and_disconnect_during_discovery";
  const bool slow_success = test == "back_during_slow_discovery";
  config::input.back_button_timeout = slow_success ? 100ms : 120ms;
  connect(active, 1, platf::BACK, 0);

  admit(active, relative_move{{MOUSE_MOVE_REL_MAGIC_GEN5}, 1, 0}, 0ms);
  for (int magic : {KEY_DOWN_EVENT_MAGIC, KEY_UP_EVENT_MAGIC}) {
    keyboard_packet key{{magic}, 0, 0x41, 0};
    const auto *bytes = reinterpret_cast<const uint8_t *>(&key);
    queued_input_packet_t packet{{bytes, bytes + sizeof(key)}};
    assert(defer_keyboard_mouse(other, packet));
  }
  assert(complete_discovery && delivered_packets.empty());

  // Advance Back and Home timers while completion is withheld. At 240 ms
  // the 100 ms shortcut and pulse have expired. At 210 ms after a 120 ms
  // shortcut, Back is released while Home is still held.
  if (!short_hold) {
    task_pool.fire();
    assert(home(active));
    if (slow_success) task_pool.fire();
  }
  connect(active, 1, 0, 0);
  if (!task_pool.timers.empty()) task_pool.fire();
  assert(state(active).buttonFlags == 0 && task_pool.timers.empty());
  int home_edges = 0;
  bool previous_home = false;
  for (const auto &event : platf::gamepad_events) {
    const bool current_home = (event.second.buttonFlags & platf::HOME) != 0;
    if (current_home && !previous_home) ++home_edges;
    previous_home = current_home;
  }
  assert(home_edges == (short_hold ? 0 : 1));

  if (short_hold) {
    reset(other);
    task_pool.drain();
  }
  assert(delivered_packets.empty());
  discovery_succeeds = slow_success || short_hold;
  complete_discovery();
  task_pool.drain();
  assert(delivered_packets.size() == (short_hold ? 1 : 3));
  assert(delivered_packets[0] == std::make_pair(MOUSE_MOVE_REL_MAGIC_GEN5, discovery_succeeds));
  if (!short_hold) {
    assert(delivered_packets[1] == std::make_pair(KEY_DOWN_EVENT_MAGIC, discovery_succeeds));
    assert(delivered_packets[2] == std::make_pair(KEY_UP_EVENT_MAGIC, discovery_succeeds));
  }
  assert(platf::keyboard_events.size() == (short_hold ? 0 : 2));
}
'''

DISCOVERY_CASES = r'''
  } else if (test == "back_during_slow_discovery" || test == "back_during_failed_discovery" ||
             test == "short_back_and_disconnect_during_discovery") {
    discovery_case(test);
  } else if (test == "back_during_burst" || test == "back_during_unbatchable_burst" ||
             test == "short_back_during_burst" ||
             test == "guide_released_before_discovery" || test == "guide_pressed_after_admission" ||
             test == "right_hold_after_deferred_left_up" || test == "nearby_deferred_right_click" ||
             test == "right_hold_during_movement_burst") {
    replay_case(test);
'''

if __name__ == '__main__':
    def build_tests(source, tests):
        if 'static bool defer_keyboard_mouse(' not in source:
            return tests.replace('@DISCOVERY_CASES@', '')
        received_at = ('entry.received_at = std::chrono::steady_clock::time_point(at);'
                       if 'received_at' in source else '(void) at;')
        return (discovery_handlers(source) + DISCOVERY_TEST.replace('@RECEIVED_AT@', received_at)
                + tests.replace('@DISCOVERY_CASES@', DISCOVERY_CASES))

    raise SystemExit(harness.main(build_tests))
