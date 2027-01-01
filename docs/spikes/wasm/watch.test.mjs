import test from 'node:test';
import assert from 'node:assert/strict';
import { watcher } from './watch.mjs';

// A machine in a fake shared memory: 14 words (include/qemu/doing.h) at index 4, its interrupts at byte 128, its power at 132.
function machine() {
  const i32 = new Int32Array(new SharedArrayBuffer(256)), w = i32.subarray(4, 18);
  let clock = 0;
  w[7] = 1;
  w[9] = 128;
  w[13] = 132;
  const look = watcher(i32, 4, () => 'x.c', () => clock);
  return { w, i32, seconds: (n, each) => { let out; for (let i = 0; i < n; i++) { clock += 1000; each?.(); out = look() ?? out; } return out; } };
}

test('says once where a stopped machine stands', () => {
  const { w, seconds } = machine();
  const page = () => w[12]++;
  assert.equal(seconds(20, () => { page(); w[6]++; }), undefined);
  [w[0], w[1], w[2], w[10], w[11]] = [5, 2, 1, 200, 7];
  assert.match(seconds(6, page), /^the guest stopped: vCPU waits for graphics, main loop waits for the BQL.*graphics sleeps, BQL last taken at x.c:7/);
  assert.equal(seconds(20, page), undefined);
});

test('a sleeping guest and a paused machine have not stopped', () => {
  const { w, i32, seconds } = machine();
  const page = () => w[12]++;
  [w[0], w[1], w[8]] = [1, 1, -1];
  assert.equal(seconds(20, page), undefined);
  w[0] = 0;
  w[7] = 0;
  assert.equal(seconds(20, page), undefined);
  [w[0], w[7], i32[32], i32[33]] = [1, 1, 0x10, 1];  // in hibernation
  assert.equal(seconds(20, page), undefined);
  [i32[32], i32[33]] = [2, 0];  // asleep with an interrupt pending: a lost wake-up
  assert.match(seconds(6, page), /vCPU sleeps with interrupt 0x2 pending/);
});

test('the main loop sleeps too long, and the page’s own thread stops', () => {
  const late = machine();
  [late.w[0], late.w[1], late.w[8]] = [1, 1, 2000];
  assert.match(late.seconds(8, () => late.w[12]++), /main loop sleeps and is \d+ ms late/);
  const hung = machine();
  assert.match(hung.seconds(8, () => hung.w[6]++), /^the page’s thread stopped/);
  const hidden = machine();
  hidden.w[12] = -1;
  assert.equal(hidden.seconds(20), undefined);
});
