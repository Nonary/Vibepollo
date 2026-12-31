import assert from 'node:assert/strict';
import test, { type TestContext } from 'node:test';
import { attachBrowserGamepadCapture } from '../utils/webrtc/browserGamepad.ts';
import { TouchGamepadState } from '../utils/webrtc/touchGamepad.ts';

test('adjacent taps submit a release between presses, including after a rejected release', () => {
  const pad = new TouchGamepadState();
  const tap = () => {
    pad.press(0);
    pad.release(0, false);
  };
  const poll = () => {
    const snapshot = pad.read();
    snapshot.onSent?.();
    return snapshot.buttons[0].pressed;
  };
  tap();
  assert.equal(poll(), true);
  tap();
  assert.equal(pad.read().buttons[0].pressed, false);
  assert.deepEqual([poll(), poll(), poll()], [false, true, false]);

  tap();
  tap();
  pad.press(0);
  pad.release(0, true);
  assert.deepEqual([poll(), poll(), poll(), poll()], [true, false, true, false]);
});

test('cancellation only clears its own press and reset drops held and pending inputs', () => {
  const pad = new TouchGamepadState();
  pad.axes[0] = 1;
  pad.press(6);
  pad.press(0);
  pad.release(0, true);
  const first = pad.read();
  assert.equal(first.buttons[0].pressed, false);
  assert.equal(first.buttons[6].value, 1);
  first.onSent?.();
  pad.release(6, true);
  assert.equal(pad.read().buttons[6].value, 0);
  pad.press(7);
  pad.release(7, false);
  pad.press(1);
  pad.reset();
  assert.deepEqual(pad.read().axes, [0, 0, 0, 0]);
  assert.ok(pad.read().buttons.every((button) => !button.pressed));
});

test('a tap immediately after a layout reset still releases the previous press', () => {
  const pad = new TouchGamepadState();
  pad.press(0);
  pad.read().onSent?.();
  pad.reset();
  pad.press(0);
  pad.release(0, false);
  for (const expected of [false, true, false]) {
    const snapshot = pad.read();
    assert.equal(snapshot.buttons[0].pressed, expected);
    snapshot.onSent?.();
  }
});

function setupCapture(context: TestContext) {
  const originalWindow = Object.getOwnPropertyDescriptor(globalThis, 'window');
  const originalNavigator = Object.getOwnPropertyDescriptor(globalThis, 'navigator');
  let frame: (() => void) | undefined;
  let timer: (() => void) | undefined;
  const poll = () => {
    const callback = frame;
    assert.ok(callback);
    frame = undefined;
    callback();
  };
  const retry = () => {
    const callback = timer;
    timer = undefined;
    callback?.();
    return Boolean(callback);
  };
  const physical = { id: 'DualSense', index: 0, connected: true, buttons: [], axes: [0] };
  const touch = new TouchGamepadState();
  touch.axes[0] = 1;
  touch.axes[3] = -1;
  touch.press(6);
  const tap = () => {
    touch.press(0);
    touch.release(0, false);
  };
  const messages: Record<string, unknown>[] = [];
  const options = { shown: true, writable: true, rejectDisconnect: false };
  Object.defineProperty(globalThis, 'window', {
    configurable: true,
    value: Object.assign(new EventTarget(), {
      requestAnimationFrame(callback: () => void) {
        assert.equal(frame, undefined);
        frame = callback;
        return 0;
      },
      cancelAnimationFrame() {
        frame = undefined;
      },
      setTimeout(callback: () => void) {
        assert.equal(timer, undefined);
        timer = callback;
        return 1;
      },
      clearTimeout() {
        timer = undefined;
      },
    }),
  });
  const browser = {};
  Object.defineProperty(globalThis, 'navigator', { configurable: true, value: browser });
  const capture = attachBrowserGamepadCapture(
    (input) => {
      if (options.rejectDisconnect && input.type === 'gamepad_disconnect') return false;
      if (options.writable) messages.push(input);
      return options.writable;
    },
    { touch: () => (options.shown ? touch.read() : null) },
  );
  context.after(() => {
    capture?.stop();
    for (const [name, descriptor] of [
      ['navigator', originalNavigator],
      ['window', originalWindow],
    ] as const) {
      if (descriptor) Object.defineProperty(globalThis, name, descriptor);
      else Reflect.deleteProperty(globalThis, name);
    }
  });
  assert.ok(capture);
  return { browser, capture, messages, options, physical, poll, retry, tap, touch };
}

test('blur retries disconnects without polling controllers or waiting for focus', (context) => {
  const { browser, capture, messages, options, poll, retry } = setupCapture(context);
  window.dispatchEvent(new Event('gamepadconnected'));
  poll();
  assert.equal(messages.at(-1)?.lt, 255);
  messages.length = 0;
  options.writable = false;
  capture.setPaused(true);
  let reads = 0;
  Object.assign(browser, {
    getGamepads() {
      reads++;
      return [];
    },
  });
  assert.equal(retry(), true);
  options.writable = true;
  assert.equal(retry(), true);
  assert.equal(retry(), false);
  assert.equal(reads, 0);
  assert.deepEqual(messages.map((m) => m.type), ['gamepad_disconnect']);
  assert.equal(messages[0].activeMask, 0);
});

test('resume retires pending owners before reuse and stop cancels retries', (context) => {
  const { capture, messages, options, poll, retry, touch } = setupCapture(context);
  poll();
  options.writable = false;
  capture.setPaused(true);
  touch.reset();
  capture.setPaused(false);
  assert.equal(retry(), false);
  options.writable = true;
  messages.length = 0;
  poll();
  assert.deepEqual(messages.map((m) => m.type), [
    'gamepad_disconnect',
    'gamepad_connect',
    'gamepad_state',
  ]);
  assert.equal(messages.at(-1)?.lt, 0);
  options.writable = false;
  capture.setPaused(true);
  capture.stop();
  assert.equal(retry(), false);
});

test('touch retries a rejected connection and tap without the Gamepad API', (context) => {
  const { messages, options, poll, tap, touch } = setupCapture(context);
  tap();
  options.writable = false;
  poll();
  assert.equal(touch.read().buttons[0].pressed, true);
  options.writable = true;
  poll();
  assert.equal(touch.read().buttons[0].pressed, false);
  const first = messages.at(-1)!;
  assert.equal(first.id, 0);
  assert.equal(first.activeMask, 1);
  assert.equal(first.buttons, 4096);
  assert.equal(first.lt, 255);
  assert.equal(first.lsX, 32767);
  assert.equal(first.rsY, 32767);

  poll();
  tap();
  options.writable = false;
  poll();
  assert.equal(touch.read().buttons[0].pressed, true);
  options.writable = true;
  poll();
  assert.equal(touch.read().buttons[0].pressed, false);
  poll();
  assert.deepEqual(messages.slice(-3).map((m) => m.buttons), [0, 4096, 0]);
});

test('touch waits for its previous slot to disconnect before moving', (context) => {
  const { browser, messages, options, physical, poll, tap } = setupCapture(context);
  poll();
  Object.assign(browser, { getGamepads: () => [physical] });
  messages.length = 0;
  tap();
  options.rejectDisconnect = true;
  poll();
  assert.equal(messages.length, 0);
  options.rejectDisconnect = false;
  poll();
  assert.deepEqual(
    messages.map(({ type, id, activeMask }) => [type, id, activeMask]),
    [
      ['gamepad_disconnect', 0, 2],
      ['gamepad_connect', 0, undefined],
      ['gamepad_state', 0, 3],
      ['gamepad_connect', 1, undefined],
      ['gamepad_state', 1, 3],
    ],
  );
  assert.equal(messages[1].gamepadType, 2);
  assert.equal(messages[3].gamepadType, 1);
  assert.equal(messages[4].buttons, 4096);
});

test('reopening touch finishes a rejected disconnect before reconnecting', (context) => {
  const { browser, messages, options, physical, poll } = setupCapture(context);
  Object.assign(browser, { getGamepads: () => [physical] });
  poll();
  // The physical pad can successfully report the removal in its mask
  // even if the touch disconnect itself is rejected. Reopening immediately
  // still requires a new arrival so the host knows the controller type.
  options.shown = false;
  options.rejectDisconnect = true;
  physical.axes = [0.5];
  poll();
  assert.equal(messages.at(-1)?.activeMask, 1);
  options.shown = true;
  options.rejectDisconnect = false;
  messages.length = 0;
  poll();
  assert.deepEqual(
    messages.map((input) => input.type),
    ['gamepad_disconnect', 'gamepad_connect', 'gamepad_state'],
  );

  options.shown = false;
  options.writable = false;
  poll();
  options.writable = true;
  poll();
  assert.equal(messages.at(-1)?.type, 'gamepad_disconnect');
  assert.equal(messages.at(-1)?.id, 1);
  assert.equal(messages.at(-1)?.activeMask, 1);
});

test('full slots discard old taps and shutdown clears all controllers', (context) => {
  const { browser, capture, messages, physical, poll, tap, touch } = setupCapture(context);
  tap();
  const full = Array.from({ length: 16 }, (_, index) => ({ ...physical, index }));
  Object.assign(browser, { getGamepads: () => full });
  poll();
  assert.equal(touch.read().buttons[0].pressed, false);
  assert.equal(messages.at(-1)?.activeMask, 0xffff);
  Object.assign(browser, { getGamepads: () => [physical] });
  messages.length = 0;
  poll();
  assert.equal(messages.find((m) => m.type === 'gamepad_state' && m.id === 1)?.buttons, 0);
  capture.release();
  for (const input of messages.slice(-2)) {
    assert.equal(input.buttons, 0);
    assert.equal(input.lt, 0);
    assert.equal(input.lsX, 0);
    assert.equal(input.rsY, 0);
  }
  capture.stop();
  for (const input of messages.slice(-2)) {
    assert.equal(input.type, 'gamepad_disconnect');
    assert.equal(input.activeMask, 0);
  }
});
