export interface TouchSnapshot extends Pick<Gamepad, 'axes' | 'buttons'> {
  // Present only for a button transition. Advance it after a successful send.
  onSent?: () => void;
  discardTaps: () => void;
}

const up: GamepadButton = { pressed: false, touched: false, value: 0 };
const down: GamepadButton = { pressed: true, touched: true, value: 1 };

// Track the fingers currently down separately from the state accepted by the
// input channel. Two taps need a release between them, even on adjacent polls.
export class TouchGamepadState {
  readonly axes = [0, 0, 0, 0];
  readonly pressed = Array<boolean>(16).fill(false);
  private readonly pending = this.pressed.map(() => 0);
  private readonly reported = this.pressed.slice();

  press(index: number) {
    this.pressed[index] = true;
    this.pending[index]++;
  }

  release(index: number, cancelled: boolean) {
    this.pressed[index] = false;
    // Cancellation only withdraws the current finger's unreported press.
    if (cancelled && this.pending[index]) this.pending[index]--;
  }

  private discardTaps() {
    this.pending.fill(0);
    this.reported.fill(false);
  }

  reset() {
    this.axes.fill(0);
    this.pressed.fill(false);
    // A layout change can reset fingers without disconnecting the slot.
    // Keep the last accepted state until its release has actually been sent.
    this.pending.fill(0);
  }

  private markSent(buttons: readonly GamepadButton[]) {
    buttons.forEach(({ pressed }, index) => {
      this.reported[index] = pressed;
      if (pressed && this.pending[index]) this.pending[index]--;
    });
  }

  read(): TouchSnapshot {
    const buttons = this.pressed.map((held, index) => {
      const pressed = this.pending[index] ? !this.reported[index] : held;
      return pressed ? down : up;
    });
    const changed = buttons.some((button, index) => button.pressed !== this.reported[index]);
    return {
      axes: this.axes,
      buttons,
      discardTaps: () => this.discardTaps(),
      onSent: changed ? () => this.markSent(buttons) : undefined,
    };
  }
}
