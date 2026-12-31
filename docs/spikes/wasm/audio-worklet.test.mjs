// node --test audio-worklet.test.mjs: what the page plays when the emulator is late, ahead, or was never listened to.
import assert from 'node:assert/strict';
import test from 'node:test';

globalThis.AudioWorkletProcessor = class {};
globalThis.registerProcessor = () => {};
const { Ring } = await import('./audio-worklet.mjs');

const frames = 1024, BLOCK = 128;
function setup(written = 0) {
  const memory = new SharedArrayBuffer(16 + frames * 4), state = new Int32Array(memory, 8, 2), samples = new Int16Array(memory, 16);
  state[0] = written;
  const ring = new Ring({ memory, at: 8, frames, lead: 256, most: 512 });
  const heard = [];
  return {
    ring, heard, state,
    write(n) {  // each frame is its own number, so order and repeats show
      for (let i = 0; i < n; i++, state[0]++) samples.set([state[0], -(state[0] << 16 >> 16)], (state[0] & (frames - 1)) * 2);
    },
    play(blocks = 1) {
      for (let i = 0; i < blocks; i++) {
        const left = new Float32Array(BLOCK).fill(9), right = new Float32Array(BLOCK).fill(9);
        ring.pull(left, right);
        assert.deepEqual(right.map((v) => 0 - v), left.map((v) => v + 0));
        heard.push(...left.map((v) => v * 32768));
      }
    },
  };
}
const range = (from, n) => Array.from({ length: n }, (_, i) => from + i);
const silence = (n) => Array(n).fill(0);

test('a stream waits for its lead, then plays every frame once', () => {
  const t = setup();
  t.state[1] = 1;
  t.write(BLOCK);
  t.play();
  for (let i = 0; i < 40; i++) {
    t.write(BLOCK);
    t.play();
  }
  assert.deepEqual(t.heard, [...silence(BLOCK), ...range(0, 40 * BLOCK)]);
  assert.equal(t.ring.dropouts, 0);
});

test('a stream that runs dry is one dropout, however long, and repeats nothing', () => {
  const t = setup();
  t.state[1] = 1;
  t.write(300);
  t.play(10);
  t.write(256);
  t.play(2);
  assert.deepEqual(t.heard, [...range(0, 300), ...silence(10 * BLOCK - 300), ...range(300, 256)]);
  assert.equal(t.ring.dropouts, 1);
});

test('a sound shorter than the lead plays once it has ended', () => {
  const t = setup();
  t.state[1] = 1;
  t.write(100);
  t.play();
  t.state[1] = 0;
  t.play(2);
  assert.deepEqual(t.heard, [...silence(BLOCK), ...range(0, 100), ...silence(BLOCK * 2 - 100)]);
  assert.equal(t.ring.dropouts, 0);
});

test('a backlog is skipped, also one larger than the ring and across the counter wrap', () => {
  const t = setup(0x7ffffff0);
  t.state[1] = 1;
  for (let i = 0; i < 50; i++) t.write(BLOCK);
  t.play(2);
  const newest = 0x7ffffff0 + 50 * BLOCK;
  assert.deepEqual(t.heard, range(newest - 256, 256).map((v) => v << 16 >> 16));
  assert.equal(t.ring.skipped, 50 * BLOCK - 256);
});
