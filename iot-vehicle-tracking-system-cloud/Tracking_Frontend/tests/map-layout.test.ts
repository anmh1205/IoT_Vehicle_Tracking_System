import assert from 'node:assert/strict';
import { test } from 'node:test';
import { offsetMapCenter, observeMapLayout, shouldRecenterDevice } from '../src/features/map/lib/map-layout';
import type { Point } from 'leaflet';

test('centers in the unobscured map and clamps the overlay to map width', () => {
  const point = { x: 1000, y: 500 } as Point;
  assert.deepEqual(offsetMapCenter(point, 368, 844), [1184, 500]);
  assert.deepEqual(offsetMapCenter(point, 0, 844), [1000, 500]);
  assert.deepEqual(offsetMapCenter(point, 1000, 844), [1422, 500]);
});

test('invalidates on observed layout changes and measures a hidden rail as zero', () => {
  let notify = () => {};
  let disconnected = false;
  const observed: unknown[] = [];
  const originalObserver = globalThis.ResizeObserver;
  const originalWindow = globalThis.window;
  globalThis.ResizeObserver = class {
    constructor(callback: () => void) { notify = callback; }
    observe(element: unknown) { observed.push(element); }
    disconnect() { disconnected = true; }
    unobserve() {}
  } as unknown as typeof ResizeObserver;
  globalThis.window = { addEventListener() {}, removeEventListener() {} } as unknown as Window & typeof globalThis;
  try {
    const container = { getBoundingClientRect: () => ({ left: 596, right: 1440 }) } as HTMLElement;
    let width = 368;
    const rail = { getBoundingClientRect: () => ({ left: 1440 - width, right: 1440, width }) } as HTMLElement;
    let invalidations = 0;
    const widths: number[] = [];
    const cleanup = observeMapLayout(container, rail, () => invalidations++, value => widths.push(value));
    width = 0;
    notify();
    assert.equal(invalidations, 2);
    assert.deepEqual(widths, [368, 0]);
    assert.deepEqual(observed, [container, rail]);
    cleanup();
    assert.equal(disconnected, true);
  } finally {
    globalThis.ResizeObserver = originalObserver;
    globalThis.window = originalWindow;
  }
});


test('a rail attached after the initial observer is measured and tracked through resizing', () => {
  let notify = () => {};
  const observed: unknown[] = [];
  const originalObserver = globalThis.ResizeObserver;
  const originalWindow = globalThis.window;
  globalThis.ResizeObserver = class {
    constructor(callback: () => void) { notify = callback; }
    observe(element: unknown) { observed.push(element); }
    disconnect() {}
    unobserve() {}
  } as unknown as typeof ResizeObserver;
  globalThis.window = { addEventListener() {}, removeEventListener() {} } as unknown as Window & typeof globalThis;
  try {
    const container = { getBoundingClientRect: () => ({ left: 596, right: 1440 }) } as HTMLElement;
    let width = 368;
    const rail = { getBoundingClientRect: () => ({ left: 1440 - width, right: 1440, width }) } as HTMLElement;
    const widths: number[] = [];
    const firstCleanup = observeMapLayout(container, null, () => {}, value => widths.push(value));
    firstCleanup();
    const secondCleanup = observeMapLayout(container, rail, () => {}, value => widths.push(value));
    width = 80;
    notify();
    assert.deepEqual(widths, [0, 368, 80]);
    assert.ok(observed.includes(rail));
    secondCleanup();
  } finally {
    globalThis.ResizeObserver = originalObserver;
    globalThis.window = originalWindow;
  }
});

test('an overlay change forces recentering even when the current animation is near the target', () => {
  const state = { sameDevice: true, focusRequested: false, moved: false,
    needsInitialZoom: false, overlayChanged: false, centerDistance: 0 };
  assert.equal(shouldRecenterDevice(state), false);
  assert.equal(shouldRecenterDevice({ ...state, overlayChanged: true }), true);
  assert.equal(shouldRecenterDevice({ ...state, focusRequested: true }), true);
});
