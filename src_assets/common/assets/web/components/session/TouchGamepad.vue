<script setup lang="ts">
import { computed, ref, onMounted, onBeforeUnmount, watch } from 'vue';
import { useI18n } from 'vue-i18n';
const { t } = useI18n();
const label = (key: string) => t('ui.browser_stream.gamepad.' + key);

const profiles = {
  Xbox: [19, 0.93, 0.3, 60],
  Mobile: [19.5, 0.9, 0.16, 46],
  iPad: [20, 0.9, 0.6, 55],
};
type Profile = keyof typeof profiles;
const profile = ref<Profile>('Xbox');
const active = ref(false),
  locked = ref(true),
  menu = ref(false);
const box = ref<HTMLElement>(),
  rail = ref<HTMLElement>(),
  mode = ref<HTMLButtonElement>();
const width = ref(0),
  height = ref(0),
  base = ref(0);
const axes = ref([0, 0, 0, 0]);
const buttons = ref(
  Array.from({ length: 17 }, () => ({ pressed: false, touched: false, value: 0 })),
);
const held = new Map<number | string, string>();
const swipeLocked = computed(() => active.value && locked.value);
const compact = computed(() => width.value < 760);
// Keep taps between frames until one poll successfully submits them.
const pending = new Set<number>();
function consumeTaps() {
  pending.clear();
}
function read() {
  if (!active.value) return null;
  const snapshot = pending.size ? buttons.value.slice() : buttons.value;
  for (const index of pending) snapshot[index] = { pressed: true, touched: true, value: 1 };
  return {
    id: 'Xbox Touch',
    axes: axes.value,
    buttons: snapshot,
    connected: true,
    consumeTaps: pending.size ? consumeTaps : undefined,
  };
}
defineExpose({ read, active, swipeLocked, compact });

function choose(name: Profile) {
  profile.value = name;
  try {
    localStorage.setItem('vp.pad.profile', name);
  } catch {
    /* Storage is optional. */
  }
  menu.value = false;
  reset();
  mode.value?.focus({ preventScroll: true });
}

const labels = [
  'A',
  'B',
  'X',
  'Y',
  'LB',
  'RB',
  'LT',
  'RT',
  '⧉',
  '☰',
  'L3',
  'R3',
  '▲',
  '▼',
  '◀',
  '▶',
];
const titles = computed(() => [
  ...labels.slice(0, 8),
  label('view'),
  label('start'),
  'L3',
  'R3',
  label('up'),
  label('down'),
  label('left'),
  label('right'),
]);
const colors = ['#82fa91', '#ff7676', '#72baff', '#ffd65c'];
const layout = computed(() => {
  const w = width.value,
    h = height.value;
  const [cols, spread, inset, limit] = profiles[profile.value];
  const u = Math.min(
    Math.max(1, h - base.value - 50) / (7.66 + inset),
    w / (w < h ? 15 : cols),
    limit,
  );
  const controls: {
    key: string;
    style: Record<string, string>;
    kind: string;
    title: string;
    label: string;
  }[] = [];
  function place(
    k: number | 'LS' | 'RS',
    x: number,
    y: number,
    d: number,
    right = false,
    size = d,
  ) {
    const stick = typeof k === 'string';
    controls.push({
      key: String(k),
      kind: stick ? 'stick' : k >= 12 ? 'cross' : k >= 10 ? 'small' : k >= 4 ? 'bar' : 'face',
      title: stick ? (k === 'LS' ? label('left_stick') : label('right_stick')) : titles.value[k],
      label: stick ? '' : labels[k],
      style: {
        left: (right ? w - (x + inset) * u : (x + inset) * u) - (d * u) / 2 + 'px',
        bottom: base.value + (y + inset - size / 2) * u + 'px',
        width: d * u + 'px',
        height: size * u + 'px',
        color: stick ? '' : colors[k] || '',
      },
    });
  }
  for (const right of [false, true]) {
    place(right ? 7 : 6, 1.32, 7.03, 1.83, right, 0.97);
    place(right ? 5 : 4, 3.43, 7.03, 1.83, right, 0.97);
    place(right ? 11 : 10, 1.28, 1.28, 1.06, right);
  }
  const outer = 2.11,
    inner = 4.31,
    upper = 4.53,
    lower = 1.94;
  place('LS', outer, upper, 3.03 * spread);
  place('RS', inner, lower, 2.94 * spread, true);
  for (const [k, x, y] of [
    [12, 0, 1],
    [13, 0, -1],
    [14, -1, 0],
    [15, 1, 0],
  ])
    place(k, inner + x * 1.06, lower + y * 1.06, 0.96);
  for (const [k, x, y] of [
    [0, 0, -1],
    [1, -1, 0],
    [2, 1, 0],
    [3, 0, 1],
  ])
    place(k, outer + x * 1.23, upper + y * 1.23, 1.08, true);

  return { controls, u };
});
function measure() {
  if (!box.value || !rail.value) return;
  const w = box.value.clientWidth;
  const h = box.value.clientHeight;
  const bottom =
    rail.value.offsetHeight + Math.max(9, parseFloat(getComputedStyle(rail.value).bottom) || 9) + 5;
  if (w === width.value && h === height.value && bottom === base.value) return;
  reset();
  width.value = w;
  height.value = h;
  base.value = bottom;
}
let observer: ResizeObserver;
onMounted(() => {
  try {
    const saved = localStorage.getItem('vp.pad.profile');
    if (saved && Object.hasOwn(profiles, saved)) profile.value = saved as Profile;
  } catch {
    /* Storage is optional. */
  }
  measure();
  observer = new ResizeObserver(measure);
  observer.observe(box.value!);
  observer.observe(rail.value!);
  window.addEventListener('blur', reset);
  document.addEventListener('visibilitychange', reset);
});
onBeforeUnmount(() => {
  observer.disconnect();
  window.removeEventListener('blur', reset);
  document.removeEventListener('visibilitychange', reset);
  reset();
});
watch(active, () => {
  locked.value = true;
  menu.value = false;
  reset();
});

function stickAxis(key: string) {
  return key === 'LS' ? 0 : 2;
}
function stickStyle(key: string) {
  const axis = stickAxis(key);
  return {
    transform: 'translate(' + axes.value[axis] * 47 + '%,' + axes.value[axis + 1] * 47 + '%)',
  };
}
function move(e: PointerEvent) {
  const key = held.get(e.pointerId);
  if (key !== 'LS' && key !== 'RS') return;
  const el = (e.target as HTMLElement).closest('button');
  if (!el) return;
  const r = el.getBoundingClientRect(),
    x = e.clientX - r.left - r.width / 2,
    y = e.clientY - r.top - r.height / 2;
  const scale = Math.max(0.245 * r.width, Math.hypot(x, y), 1),
    axis = stickAxis(key);
  axes.value[axis] = x / scale;
  axes.value[axis + 1] = y / scale;
}
function setButton(key: string, pressed: boolean) {
  const b = buttons.value[Number(key)];
  if (b) {
    b.pressed = b.touched = pressed;
    b.value = Number(pressed);
  }
}
function press(e: PointerEvent | KeyboardEvent) {
  const key = (e.target as HTMLElement).closest('button')?.dataset.k;
  if (!active.value || !key) return;
  const button = buttons.value[Number(key)];
  if (e instanceof KeyboardEvent) {
    if (!button || !['Enter', ' '].includes(e.key)) return;
    e.preventDefault();
    if (e.repeat) return;
  } else if (e.button !== 0 || (!button && key !== 'LS' && key !== 'RS')) return;
  const id = e instanceof KeyboardEvent ? e.key : e.pointerId;
  if (held.has(id) || [...held.values()].includes(key)) return;
  held.set(id, key);
  if (button) pending.add(Number(key));
  setButton(key, true);
  if (e instanceof PointerEvent) {
    e.preventDefault();
    try {
      (e.target as HTMLElement).setPointerCapture(e.pointerId);
      move(e);
    } catch {
      release(id, true);
    }
  }
}
function release(id: string | number, cancelled = false) {
  const key = held.get(id);
  if (!key) return;
  if (cancelled) pending.delete(Number(key));
  held.delete(id);
  if (key === 'LS' || key === 'RS') {
    const axis = stickAxis(key);
    axes.value[axis] = axes.value[axis + 1] = 0;
  } else setButton(key, false);
}
function releaseKeys() {
  release(' ', true);
  release('Enter', true);
}
function reset() {
  pending.clear();
  for (const id of held.keys()) release(id);
}
function closeMenu() {
  menu.value = false;
  mode.value?.focus();
}
</script>
<template>
  <div
    ref="box"
    id="vp-pad"
    :style="{ '--u': layout.u + 'px' }"
    @pointerdown.stop="press"
    @pointermove.stop="move"
    @pointerup.stop="release($event.pointerId)"
    @pointercancel.stop="release($event.pointerId, true)"
    @lostpointercapture.stop="release($event.pointerId, true)"
    @keydown.stop="press"
    @keydown.esc="closeMenu"
    @keyup.stop="release($event.key)"
    @focusout="releaseKeys"
    @contextmenu.stop.prevent
    @dblclick.stop.prevent
    @click.stop
    @wheel.stop
    @touchstart.stop
    @touchmove.stop
    @touchend.stop
  >
    <div v-if="active" class="surface">
      <button
        v-for="c in layout.controls"
        :key="c.key"
        type="button"
        :data-k="c.key"
        :class="[c.kind, { down: buttons[Number(c.key)]?.pressed }]"
        :style="c.style"
        :title="c.title"
        :aria-label="c.title"
      >
        <i v-if="c.kind === 'stick'" :style="stickStyle(c.key)" /><template v-else>{{
          c.label
        }}</template>
      </button>
    </div>
    <div ref="rail" class="rail" :class="{ compact }">
      <button
        type="button"
        data-k="toggle"
        :aria-pressed="active"
        :aria-label="active ? label('hide') : label('show')"
        @click="active = !active"
      >
        <svg
          width="25"
          height="22"
          viewBox="0 0 28 24"
          fill="none"
          stroke="currentColor"
          stroke-width="2"
          stroke-linecap="round"
        >
          <path d="M9 5h10q4 0 5 5l2 8q-1 5-5 2l-4-4h-6l-4 4q-5 3-5-2l2-8q1-5 5-5Z" />
          <path d="M6 11h5m-2.5-2.5v5M18 12h.2M21 9h.2" /></svg
        ><span v-if="!active">{{ label('name') }}</span>
      </button>
      <template v-if="active">
        <button
          type="button"
          ref="mode"
          data-k="mode"
          :aria-label="label('layout')"
          :aria-expanded="menu"
          @click="menu = !menu"
        >
          {{ profile }} ▾
        </button>
        <button
          v-for="k in [8, 9]"
          :key="k"
          type="button"
          :data-k="k"
          :class="{ down: buttons[k].pressed }"
          :aria-label="titles[k]"
          :title="titles[k]"
        >
          {{ labels[k] }}
        </button>
        <button
          type="button"
          data-k="lock"
          :aria-pressed="locked"
          :aria-label="locked ? label('unlock') : label('lock')"
          @click="locked = !locked"
        >
          {{ locked ? '🔒' : '🔓' }}
        </button>
      </template>
    </div>
    <div v-if="menu" class="modes">
      <button
        v-for="(_, name) in profiles"
        :key="name"
        type="button"
        :data-k="name"
        :aria-pressed="name === profile"
        @click="choose(name)"
      >
        {{ name === 'iPad' ? label('tablet') : name }}
      </button>
    </div>
  </div>
</template>
<style scoped>
#vp-pad {
  position: absolute;
  inset: 0;
  pointer-events: none;
  z-index: 80;
  isolation: isolate;
}

* {
  box-sizing: border-box;
  touch-action: none;
  user-select: none;
  -webkit-user-select: none;
  -webkit-touch-callout: none;
  -webkit-tap-highlight-color: transparent;
}

button {
  position: absolute;
  pointer-events: auto;
  display: grid;
  place-items: center;
  cursor: pointer;
  color: #fff;
  background: rgba(9, 17, 26, 0.59);
  border: 1.5px solid #fff8;
  border-radius: 50%;
  padding: 0;
  box-shadow:
    0 2px 6px #0004,
    inset 0 1px 2px #fff2;
  font: 700 calc(0.36 * var(--u)) / 1 system-ui;
  text-shadow: 0 1px 3px #000b;
}
button:focus-visible {
  outline: 3px solid #60e7ff;
  outline-offset: 2px;
}
button.down,
button:active {
  background: #dffaffdc;
  color: #121922 !important;
  text-shadow: none;
  border-color: white;
}
.rail {
  pointer-events: none;
  position: absolute;
  bottom: max(9px, env(safe-area-inset-bottom));
  left: max(12px, env(safe-area-inset-left));
  display: flex;
  gap: 5px;
  align-items: center;
}
.rail button,
.modes button {
  position: relative;
  border-radius: 14px;
  /* The measured rail height determines --u. Keep it independent of --u. */
  height: 44px;
  min-width: 40px;
  padding: 0 10px;
  font: 650 13px system-ui;
  background: #0a121ee6;
}
.rail button:active,
.modes button:active {
  background: white;
}
.rail button[aria-pressed='true'] {
  color: #a6f6cf;
  border-color: #7ee6b2;
}
.modes {
  position: absolute;
  bottom: calc(58px + env(safe-area-inset-bottom));
  left: max(12px, env(safe-area-inset-left));
  display: flex;
  gap: 4px;
  background: #0a111ef5;
  border-radius: 15px;
  padding: 5px;
  white-space: nowrap;
  z-index: 2;
  pointer-events: auto;
}
.modes button {
  border: 0;
}
.modes button[aria-pressed='true'] {
  background: #aaefce;
  color: #10271e;
  text-shadow: none;
}
.stick {
  background: radial-gradient(circle, #13192344 0 48%, #151d2a88 49%);
  border: 2px solid #ffffff72;
}
.stick i {
  display: block;
  width: 52%;
  height: 52%;
  border-radius: 50%;
  background: radial-gradient(circle at 45% 28%, #506176ec, #162336ed 75%);
  box-shadow: 0 3px 8px #0007;
  border: 2px solid #fffb;
  pointer-events: none;
}
.cross {
  border-radius: 22%;
  font-size: calc(0.31 * var(--u));
}
.bar {
  border-radius: 30%;
  font-size: calc(0.31 * var(--u));
}
.face {
  font-size: calc(0.5 * var(--u));
  font-weight: 800;
  border-color: currentColor;
  background: #0a1221bb;
}
.small {
  font-size: calc(0.28 * var(--u));
}
svg {
  pointer-events: none;
}

.rail button[data-k='toggle'] {
  display: flex;
  gap: 7px;
  background: #082a27;
  color: #bfffe8;
  border: 1px solid #79edc3;
  min-height: 40px;
}

.rail button[data-k='toggle'][aria-pressed='true'] {
  background: #215647;
}
.rail.compact button {
  height: 34px;
}
.rail.compact {
  gap: 3px;
}
.rail button[data-k='lock'] {
  font-size: 17px;
}
.rail button[data-k='lock'][aria-pressed='true'] {
  background: #123d35;
}
.surface {
  opacity: 0.83;
}
.rail button[data-k='8'],
.rail button[data-k='9'] {
  font-size: 18px;
}
.rail button {
  cursor: pointer;
}
.rail.compact button {
  min-width: 32px;
  padding: 0 5px;
}
.rail.compact button[data-k='mode'] {
  font-size: 12px;
}
.modes {
  flex-wrap: wrap;
  max-width: calc(100% - 24px);
}
.stick i {
  opacity: 0.84;
}
.rail.compact button[data-k='toggle'] {
  min-height: 34px;
}
</style>
