// node --test paged-file.test.mjs
import assert from 'node:assert/strict';
import test from 'node:test';
import { drainOps, fetchBytes, Nand, pageAt, placeOf, RUN } from './paged-file.mjs';

const PAGE = 2048 + 64, CHIPS = 4, size = 512 * PAGE;
const source = Uint8Array.from({ length: size }, (_, i) => i * 31 + (i >> 8));
const chipPage = (chip, page) => source.slice(page * PAGE, (page + 1) * PAGE).map((b) => b ^ (chip * 85));

function nand(limit) {
  const fetched = [];
  const n = new Nand(CHIPS, size, limit, (first) => {
    fetched.push(first / RUN);
    const run = new Uint8Array(RUN * PAGE);
    for (let i = 0; i < RUN; i++) run.set(chipPage(...pageAt(CHIPS, first + i)), i * PAGE);
    return run;
  }, PAGE);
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

test('erased pages share their zeroes, and writing into one leaves the others', () => {
  const { n, fetched } = nand(100), ops = n.ops(0), heap = new Int8Array(PAGE);
  ops.write(null, new Int8Array(2 * PAGE), 0, 2 * PAGE, 4 * PAGE);
  ops.write(null, new Int8Array([7]), 0, 1, 4 * PAGE + 3);
  ops.read(null, heap, 0, PAGE, 4 * PAGE);
  assert.deepEqual([...heap.subarray(0, 5)], [0, 0, 0, 7, 0]);
  ops.read(null, heap, 0, PAGE, 5 * PAGE);
  assert.ok(heap.every((b) => b === 0));
  assert.deepEqual(fetched, []);
});

test('reads a file in order while it downloads, a few pieces ahead and no more', async () => {
  const size = 50e6, whole = Uint8Array.from({ length: size }, (_, i) => i * 31 + (i >> 12)), heap = new Uint8Array(size);
  let collected = 0;
  const fetched = [], again = new Error('again'), turn = () => new Promise((done) => setTimeout(done));
  const ops = drainOps(size, async (start, end) => {
    fetched.push(start);
    return whole.slice(start, end);
  }, () => collected++, () => again);
  assert.throws(() => ops.read(null, heap, 0, 3, 0), again);
  await turn();
  const ahead = fetched.length;
  let at = 0;
  for (let waits = 0; at < size;) {
    try {
      at += ops.read(null, heap, at, 32768 + 5, at);
    } catch (e) {
      assert.equal(e, again);
      assert.ok(waits++ < 100);
      await turn();
    }
    assert.ok(fetched.at(-1) <= at + ahead * 4 * 2 ** 20);
  }
  assert.ok(Buffer.from(heap).equals(Buffer.from(whole)));
  assert.equal(collected, 3);
  assert.equal(ops.read(null, heap, 0, 10, size), 0);
  assert.throws(() => ops.read(null, heap, 0, 1, 0), /gone/);
});

test('a run that starts with a byte order mark comes whole', () => {
  let file;
  globalThis.XMLHttpRequest = class {
    open() {}
    overrideMimeType() {}
    setRequestHeader(_, range) { this.range = range.match(/\d+/g).map(Number); }
    send() {
      const bytes = file.slice(this.range[0], this.range[1] + 1), [a, b, c] = bytes;
      const utf = a === 0xfe && b === 0xff ? 'utf-16be' : a === 0xff && b === 0xfe ? 'utf-16le' : a === 0xef && b === 0xbb && c === 0xbf ? 'utf-8' : null;
      this.status = 206;
      this.responseText = utf ? new TextDecoder(utf).decode(bytes) : String.fromCharCode(...Array.from(bytes, (v) => (v < 128 ? v : 0xf700 + v)));
    }
  };
  for (const start of [[], [0xfe, 0xff], [0xff, 0xfe, 0xff, 0xfe], [0xef, 0xbb, 0xbf], [0xfe, 0xff, 0xfe]]) {
    file = Uint8Array.from([9, ...start, ...Array.from({ length: 40 }, (_, i) => i * 7)]);
    assert.deepEqual(fetchBytes('/nand', 1, file.length), file.slice(1));
  }
});
