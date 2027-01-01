import assert from 'node:assert/strict';
import test from 'node:test';
import { blockOps, packPages, readOps, unpackPages } from './keep.mjs';

test('the pages the iPod wrote come back as they were, the erased ones without their bytes, and the later ones count', () => {
  const blank = new Uint8Array(4160), page = (n) => new Uint8Array(4160).fill(n), back = new Map();
  const written = new Map([[7, page(1)], [0, blank], [2000000, page(3)], [5, blank]]);
  const first = packPages([...written], blank);
  assert.equal(first.length, 4 + 4 * 4 + 2 * 4160);
  written.set(7, blank).set(5, page(9));
  const second = packPages([...written].filter(([place]) => place === 5 || place === 7), blank);
  for (const bytes of [first, second]) unpackPages(bytes, blank, back);
  assert.deepEqual(back, written);
  assert.equal(back.get(7), blank);
});

test('what goes out in blocks comes in again, by reads of other sizes', () => {
  const bytes = new Uint8Array(9 << 20).map((_, i) => i * 7), blocks = [], out = blockOps((block) => blocks.push(block)), back = new Uint8Array(bytes.length);
  for (let at = 0; at < bytes.length; at += 1000003) out.write(null, bytes, at, Math.min(1000003, bytes.length - at));
  out.end();
  assert.deepEqual(blocks.map((b) => b.length), [4 << 20, 4 << 20, 1 << 20]);
  const { read } = readOps(blocks);
  let at = 0;
  for (let n; (n = read(null, back, at, Math.min(777777, back.length - at), at)); at += n);
  assert.equal(at, bytes.length);
  assert.equal(Buffer.compare(back, bytes), 0);
});
