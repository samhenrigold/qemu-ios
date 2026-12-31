// node --test paged-file.test.mjs
import assert from 'node:assert/strict';
import test from 'node:test';
import { drainOps, Nand, PAGE, pageAt, placeOf, RUN } from './paged-file.mjs';

const CHIPS = 4, size = 512 * PAGE;
const source = Uint8Array.from({ length: size }, (_, i) => i * 31 + (i >> 8));
const chipPage = (chip, page) => source.slice(page * PAGE, (page + 1) * PAGE).map((b) => b ^ (chip * 85));

function nand(limit) {
  const fetched = [];
  const n = new Nand(CHIPS, size, limit, (first) => {
    fetched.push(first / RUN);
    const run = new Uint8Array(RUN * PAGE);
    for (let i = 0; i < RUN; i++) run.set(chipPage(...pageAt(CHIPS, first + i)), i * PAGE);
    return run;
  });
  return { n, fetched };
}

test('every page has one place, and pages the guest reads in a row have places in a row', () => {
  const places = new Set();
  for (let chip = 0; chip < CHIPS; chip++) {
    for (let page = 0; page < 512; page++) {
      const place = placeOf(CHIPS, chip, page);
      assert.deepEqual(pageAt(CHIPS, place), [chip, page]);
      places.add(place);
    }
  }
  assert.equal(places.size, CHIPS * 512);
  assert.ok(Math.max(...places) < CHIPS * 512);
  const row = [[0, 5], [1, 5], [2, 5], [3, 5], [0, 133], [1, 133], [2, 133], [3, 133], [0, 6]];
  assert.deepEqual(row.map(([c, p]) => placeOf(CHIPS, c, p) - placeOf(CHIPS, 0, 5)), [0, 1, 2, 3, 4, 5, 6, 7, 8]);
});

test('matches plain buffers with few pages kept', () => {
  const { n } = nand(20);
  const want = [0, 1, 2, 3].map((c) => Int8Array.from(source, (b) => b ^ (c * 85)));
  const ops = want.map((_, c) => n.ops(c));
  let seed = 1;
  const random = (m) => (seed = (seed * 48271) % 2147483647) % m;
  for (let i = 0; i < 2000; i++) {
    const chip = random(CHIPS), at = random(size), length = random(i % 10 ? 9000 : 40000), m = Math.min(length, size - at);
    const heap = new Int8Array(new SharedArrayBuffer(length + 7)).fill(i);
    if (i % 2) {
      want[chip].set(heap.subarray(7, 7 + m), at);
      assert.equal(ops[chip].write(null, heap, 7, length, at), m);
    } else {
      assert.equal(ops[chip].read(null, heap, 7, length, at), m);
      assert.deepEqual(heap.slice(7, 7 + m), want[chip].slice(at, at + m));
    }
  }
  assert.equal(ops[0].read(null, new Int8Array(8), 0, 8, size), 0);
  assert.ok(n.held.size <= 20);
});

test('fetches only what is not there', () => {
  const { n, fetched } = nand(100), heap = new Int8Array(PAGE);
  const read = (chip, page) => n.ops(chip).read(null, heap, 0, PAGE, page * PAGE);
  n.ops(0).write(null, heap, 0, PAGE, 0);
  read(0, 0);
  n.hold(placeOf(CHIPS, 1, 300), chipPage(1, 300));
  read(1, 300);
  assert.deepEqual(fetched, []);
  read(1, 0);
  read(3, 129);
  assert.deepEqual(fetched, [0]);
  assert.deepEqual([...n.read], [[0, 0], [1, 300], [1, 0], [3, 129]].map((p) => placeOf(CHIPS, ...p)));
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
