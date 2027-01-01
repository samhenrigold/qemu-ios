// node --test paged-file.test.mjs
import assert from 'node:assert/strict';
import test from 'node:test';
import { Ahead, drainOps, fetchBytes, Nand, pageAt, placeOf, placesIn, RUN } from './paged-file.mjs';

const PAGE = 2048 + 64, CHIPS = 4, size = 512 * PAGE;
const source = Uint8Array.from({ length: size }, (_, i) => i * 31 + (i >> 8));
const chipPage = (chip, page) => source.slice(page * PAGE, (page + 1) * PAGE).map((b) => b ^ (chip * 85));

function nand(limit) {
  const fetched = [];
  const n = new Nand(CHIPS, size, limit, (first, count) => {
    fetched.push(first / RUN);
    const run = new Uint8Array(count * PAGE);
    for (let i = 0; i < count; i++) run.set(chipPage(...pageAt(CHIPS, first + i)), i * PAGE);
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
  assert.deepEqual([...n.read], [[1, 300], [1, 0], [3, 129]].map((p) => placeOf(CHIPS, ...p)));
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

test('the run gets longer while the guest reads on, and is short again elsewhere', () => {
  const asked = [], n = new Nand(CHIPS, size, 300, (first, count) => {
    asked.push([first, count]);
    return new Uint8Array(count * PAGE);
  }, PAGE);
  for (let place = 0; place < 120; place++) n.page(place);
  for (const place of [1000, 500, 2040]) n.page(place);
  assert.deepEqual(asked, [[0, 16], [16, 32], [48, 64], [112, 128], [992, 16], [496, 16], [2032, 16]]);
  n.page(1010);
  assert.deepEqual(asked.at(-1), [1008, 16]);
});

test('recorded pages come ahead: in few requests, in the order they were read, and never in place of a write', async () => {
  const asked = [], { n, fetched } = nand(500), heap = new Int8Array(PAGE).fill(7);
  let busy = true, now = 0, most = 0;
  const ahead = new Ahead(n, async (first, count) => {
    asked.push([first, count]);
    most = Math.max(most, ++now);
    await new Promise((done) => setTimeout(done, 5));
    now--;
    const bytes = new Uint8Array(count * PAGE);
    for (let i = 0; i < count; i++) bytes.set(chipPage(...pageAt(CHIPS, first + i)), i * PAGE);
    return bytes;
  }, () => busy);
  n.ops(0).write(null, heap, 0, PAGE, 0);  // place 0
  const done = ahead.add([900, 905, 0, 1, 2, 11, 400, ...Array.from({ length: 100 }, (_, i) => 600 + i)]);
  await new Promise((later) => setTimeout(later, 20));
  assert.deepEqual(asked, []);
  busy = false;
  await done;
  assert.deepEqual(asked, [[900, 6], [1, 2], [11, 1], [400, 1], [600, 64], [664, 36]]);
  assert.ok(most <= 3);
  assert.equal(n.page(0)[0], 7);
  assert.deepEqual(n.page(900), chipPage(...pageAt(CHIPS, 900)));
  assert.ok(!n.lacks(901) && n.lacks(899));
  assert.deepEqual(fetched, []);
});

test('an answer that is too short, or none, leaves nothing behind', async () => {
  for (const answer of [async () => new Uint8Array(100), async () => { throw new Error('offline'); }]) {
    const { n } = nand(100), ahead = new Ahead(n, answer, () => false);
    await assert.rejects(ahead.add([1, 100, 200, 300, 400]));
    assert.equal(n.held.size, 0);
  }
  await new Ahead(nand(100).n, null, () => false).add([]);
});

test('a list names pages there are, each once, and only so many', () => {
  assert.deepEqual(placesIn('[3, 3, -1, 2.5, "1", null, 10, 9]', 10), [3, 9]);
  assert.deepEqual(placesIn('{"length": 5}', 10), []);
  assert.equal(placesIn(JSON.stringify(Array.from({ length: 20000 }, (_, i) => i)), 1e6).length, 8192);
});
