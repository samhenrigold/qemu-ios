// node --test paged-file.test.mjs: random reads and writes match a plain buffer, and whole-chunk writes don't fetch.
import assert from 'node:assert/strict';
import test from 'node:test';
import { CHUNK, drainOps, pagedOps } from './paged-file.mjs';

const size = CHUNK * 3 + 4160;
const source = Uint8Array.from({ length: size }, (_, i) => (i >= CHUNK && i < 2 * CHUNK ? 0 : i * 31 + (i >> 8)));

test('matches a plain buffer', () => {
  const want = Int8Array.from(source);
  const ops = pagedOps(size, (a, b) => source.slice(a, b));
  let seed = 1;
  const random = (n) => (seed = (seed * 48271) % 2147483647) % n;
  for (let i = 0; i < 2000; i++) {
    const at = random(size), length = random(i % 10 ? 9000 : 2 * CHUNK), n = Math.min(length, size - at);
    const heap = new Int8Array(new SharedArrayBuffer(length + 7)).fill(i);
    if (i % 2) {
      want.set(heap.subarray(7, 7 + n), at);
      assert.equal(ops.write(null, heap, 7, length, at), n);
    } else {
      assert.equal(ops.read(null, heap, 7, length, at), n);
      assert.deepEqual(heap.slice(7, 7 + n), want.slice(at, at + n));
    }
  }
  assert.equal(ops.read(null, new Int8Array(8), 0, 8, size), 0);
});

test('fetches each chunk once, and none that is overwritten whole', () => {
  const fetched = [];
  const ops = pagedOps(size, (a, b) => (fetched.push(a / CHUNK), source.slice(a, b)));
  const heap = new Int8Array(2 * CHUNK);
  ops.write(null, heap, 0, CHUNK, CHUNK);
  ops.read(null, heap, 0, 2 * CHUNK, CHUNK);
  ops.read(null, heap, 0, 10, 2 * CHUNK);
  assert.deepEqual(fetched, [2]);
});

test('a written page is not fetched, and stays when its neighbours are', () => {
  const fetched = [], page = CHUNK / 16;
  const ops = pagedOps(size, (a, b) => (fetched.push(a / CHUNK), source.slice(a, b)));
  const heap = new Int8Array(2 * page).fill(7);
  ops.write(null, heap, 0, page, 2 * page);
  ops.write(null, new Int8Array(page), 0, page, 4 * page);
  ops.write(null, heap, 0, 1, 4 * page);
  ops.read(null, heap, 0, 2, 4 * page);
  assert.deepEqual([...heap.subarray(0, 2), fetched.length], [7, 0, 0]);
  ops.read(null, heap, 0, 2 * page, 2 * page);
  assert.deepEqual(fetched, [0]);
  assert.ok(heap.subarray(0, page).every((b) => b === 7));
  assert.deepEqual(Uint8Array.from(heap.subarray(page)), source.slice(3 * page, 4 * page));
  ops.write(null, new Int8Array(page), 0, page, 5 * page);
  ops.read(null, heap, 0, page, 5 * page);
  assert.ok(heap.subarray(0, page).every((b) => b === 0));
});

test('drains a file read in order, and refuses to go back', () => {
  const chunks = [source.slice(0, 5), source.slice(5, 5000), source.slice(5000, 5001), source.slice(5001, 9000)];
  const ops = drainOps(chunks), heap = new Int8Array(new SharedArrayBuffer(9000));
  assert.equal(ops.read(null, heap, 0, 3, 0), 3);
  assert.equal(chunks.length, 4);
  assert.equal(ops.read(null, heap, 3, 4998, 3), 4998);
  assert.equal(chunks.length, 1);
  assert.throws(() => ops.read(null, heap, 0, 1, 0));
  assert.equal(ops.read(null, heap, 5001, 9000, 5001), 3999);
  assert.equal(ops.read(null, heap, 0, 10, 9000), 0);
  assert.deepEqual(Uint8Array.from(heap), source.slice(0, 9000));
  assert.equal(chunks.length, 0);
});
