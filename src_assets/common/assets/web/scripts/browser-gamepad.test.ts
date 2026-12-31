import assert from 'node:assert/strict';
import test from 'node:test';
import { attachBrowserGamepadCapture } from '../utils/webrtc/browserGamepad.ts';

test('touch shares physical slots, retries taps and disconnects, and releases all slots', () => {
  const originalWindow = Object.getOwnPropertyDescriptor(globalThis, 'window');
  const originalNavigator = Object.getOwnPropertyDescriptor(globalThis, 'navigator');
  let poll!: () => void;
  const physical = { id: 'DualSense', index: 0, connected: true, buttons: [], axes: [] };
  let pendingTap = true;
  const touch = {
    id: 'Xbox Touch',
    connected: true,
    axes: [1, 0, 0, -1],
    buttons: Array.from({ length: 17 }, (_, i) => ({
      pressed: false,
      touched: false,
      value: i === 6 ? 1 : 0,
    })),
  };
  const messages: Record<string, unknown>[] = [];
  let shown = true;
  let writable = true;
  Object.defineProperty(globalThis, 'window', {
    configurable: true,
    value: Object.assign(new EventTarget(), {
      requestAnimationFrame(callback: () => void) {
        poll = callback;
        return 1;
      },
      cancelAnimationFrame() {},
    }),
  });
  const browser = {};
  Object.defineProperty(globalThis, 'navigator', { configurable: true, value: browser });
  const capture = attachBrowserGamepadCapture(
    (input) => {
      if (writable) messages.push(input);
      return writable;
    },
    {
      touch: () => {
        if (!shown) return null;
        if (!pendingTap) return touch;
        const buttons = touch.buttons.slice();
        buttons[0] = { pressed: true, touched: true, value: 1 };
        return { ...touch, buttons, consumeTaps: () => (pendingTap = false) };
      },
    },
  );
  try {
    assert.ok(capture);
    writable = false;
    poll();
    assert.equal(pendingTap, true);
    writable = true;
    poll();
    assert.equal(pendingTap, false);
    const first = messages.at(-1)!;
    assert.equal(first.id, 0);
    assert.equal(first.activeMask, 1);
    assert.equal(first.buttons, 4096);
    assert.equal(first.lt, 255);
    assert.equal(first.lsX, 32767);
    assert.equal(first.rsY, 32767);

    poll();
    pendingTap = true;
    writable = false;
    poll();
    assert.equal(pendingTap, true);
    writable = true;
    poll();
    assert.equal(pendingTap, false);
    poll();
    assert.deepEqual(messages.slice(-3).map((m) => m.buttons), [0, 4096, 0]);

    Object.assign(browser, { getGamepads: () => [physical] });
    messages.length = 0;
    writable = false;
    poll();
    writable = true;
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

    shown = false;
    writable = false;
    poll();
    writable = true;
    poll();
    assert.equal(messages.at(-1)?.type, 'gamepad_disconnect');
    assert.equal(messages.at(-1)?.id, 1);
    assert.equal(messages.at(-1)?.activeMask, 1);

    shown = true;
    pendingTap = true;
    const full = Array.from({ length: 16 }, (_, index) => ({ ...physical, index }));
    Object.assign(browser, { getGamepads: () => full });
    poll();
    assert.equal(pendingTap, false);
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
  } finally {
    capture?.stop();
    for (const [name, descriptor] of [
      ['navigator', originalNavigator],
      ['window', originalWindow],
    ] as const) {
      if (descriptor) Object.defineProperty(globalThis, name, descriptor);
      else Reflect.deleteProperty(globalThis, name);
    }
  }
});
