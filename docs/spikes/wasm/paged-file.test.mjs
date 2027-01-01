// node --test paged-file.test.mjs
import assert from 'node:assert/strict';
import test from 'node:test';
import { drainOps, fetchListed, fetchRead, fetchRun, LISTED, listFile, Nand, pageAt, placeOf, readLate, RUN, runFile } from './paged-file.mjs';

const PAGE = 2048 + 64, CHIPS = 4, size = 512 * PAGE;
const source = Uint8Array.from({ length: size }, (_, i) => i * 31 + (i >> 8));
const chipPage = (chip, page) => source.slice(page * PAGE, (page + 1) * PAGE).map((b) => b ^ (chip * 85));

function nand(limit) {
  const fetched = [];
  const n = new Nand(CHIPS, size, limit, (number) => {
    fetched.push(number);
    const run = new Uint8Array(RUN * PAGE);
    for (let i = 0; i < RUN; i++) run.set(chipPage(...pageAt(CHIPS, number * RUN + i)), i * PAGE);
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
  const { n } = nand(70);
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
  assert.ok(n.held.size <= 70);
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
    for (let i = fetched.length % 3; i; i--) await turn();  // they come in another order
    return whole.slice(start, end);
  }, () => collected++, () => again);
  assert.throws(() => ops.read(null, heap, 0, 3, 0), again);
  const ahead = fetched.length;
  assert.equal(ahead, 4);  // at once
  let at = 0;
  for (let waits = 0; at < size;) {
    try {
      at += ops.read(null, heap, at, 32768 + 5, at);
    } catch (e) {
      assert.equal(e, again);
      assert.ok(waits++ < 100);
      await turn();
    }
    assert.ok(fetched.at(-1) < at + ahead * 4 * 2 ** 20);
  }
  assert.ok(Buffer.from(heap).equals(Buffer.from(whole)));
  assert.equal(collected, 3);
  assert.equal(ops.read(null, heap, 0, 10, size), 0);
  assert.throws(() => ops.read(null, heap, 0, 1, 0), /gone/);
});

test('a run whose pages start with a byte order mark comes whole, and another length is refused', () => {
  let file;
  globalThis.XMLHttpRequest = class {
    open() {}
    overrideMimeType() {}
    send() {
      const [a, b, c] = file, utf = a === 0xfe && b === 0xff ? 'utf-16be' : a === 0xff && b === 0xfe ? 'utf-16le' : a === 0xef && b === 0xbb && c === 0xbf ? 'utf-8' : null;
      this.status = 200;
      this.responseText = utf ? new TextDecoder(utf).decode(file) : Array.from(file, (v) => String.fromCharCode(v < 128 ? v : 0xf700 + v)).join('');
    }
  };
  for (const start of [[], [0xfe, 0xff], [0xff, 0xfe], [0xef, 0xbb, 0xbf]]) {
    const pages = source.slice(0, RUN * PAGE);
    pages.set(start);
    file = runFile(pages);
    assert.deepEqual(fetchRun('/nand/0', PAGE), pages);
  }
  file = file.subarray(1);
  assert.throws(() => fetchRun('/nand/0', PAGE), /bytes/);
});

test('the pages of a list come ahead, never in place of a write, and wait while the line is taken', async () => {
  const { n, fetched } = nand(2000), heap = new Int8Array(PAGE).fill(7), list = [900, 3, 0, ...Array.from({ length: 2 * LISTED }, (_, i) => 1000 + i)], asked = [];
  let taken = true;
  n.ops(0).write(null, heap, 0, PAGE, 0);  // place 0
  const done = fetchListed(n, async (piece) => {
    asked.push(piece);
    return listFile(list, piece, (place) => chipPage(...pageAt(CHIPS, place)));
  }, () => taken);
  await new Promise((later) => setTimeout(later, 20));
  assert.deepEqual(asked, []);
  taken = false;
  assert.equal(await done, list.length);
  assert.deepEqual(asked, [0, 1, 2]);
  assert.equal(n.page(0)[0], 7);
  for (const place of list.filter(Boolean)) assert.deepEqual(n.page(place), chipPage(...pageAt(CHIPS, place)));
  assert.deepEqual(fetched, []);
});

test('a piece that is cut short, or names pages that are not there, leaves nothing behind', async () => {
  const good = listFile([1, 2], 0, () => new Uint8Array(PAGE)), high = good.slice(), many = good.slice();
  new Uint32Array(high.buffer, 0, 2)[1] = CHIPS * 512;
  new Uint32Array(many.buffer, 0, 1)[0] = 1000;
  for (const piece of [good.subarray(0, 2000), new Uint8Array(4), new Uint8Array(0), high, many]) {
    const { n } = nand(100);
    await assert.rejects(fetchListed(n, async () => piece, () => false));
    assert.equal(n.held.size, 0);
  }
});

test('what came ahead stays until it is read, and what was read goes first', async () => {
  const { n, fetched } = nand(3 * RUN), list = Array.from({ length: RUN }, (_, i) => 10 * RUN + i);
  await fetchListed(n, async () => listFile(list, 0, (place) => chipPage(...pageAt(CHIPS, place))), () => false);
  for (const run of [0, 1, 2, 3, 4, 5]) assert.deepEqual(n.page(run * RUN + 5), chipPage(...pageAt(CHIPS, run * RUN + 5)));
  assert.deepEqual(n.page(10 * RUN), chipPage(...pageAt(CHIPS, 10 * RUN)));
  assert.deepEqual(fetched, [0, 1, 2, 3, 4, 5]);
  assert.ok(n.held.size + n.unread.size <= 3 * RUN);
});

test('what a visit read late is there before the next one reads it, and of each piece only that', async () => {
  const first = nand(4 * RUN), buffer = new Int8Array(PAGE), at = (place) => pageAt(CHIPS, place), read = ({ n }, place) => n.ops(at(place)[0]).read(null, buffer, 0, PAGE, at(place)[1] * PAGE);
  const places = [9 * RUN, 5, 6, RUN + 3, 5];
  first.n.holdUnread(9 * RUN, new Uint8Array(PAGE));  // from a list
  for (const place of places) read(first, place);
  const stored = readLate('not a list', first.n.late, first.n.pages);
  assert.deepEqual(stored, [5, 6, RUN + 3]);
  assert.deepEqual(readLate([1, -1, 1.5, 'x', first.n.pages, 2, 3], [], first.n.pages, 2), [2, 3]);
  const second = nand(4 * RUN), runs = [];
  second.n.ops(at(6)[0]).write(null, buffer, 0, PAGE, at(6)[1] * PAGE);
  const got = await fetchRead(second.n, stored, async (n) => {
    runs.push(n);
    const run = new Uint8Array(RUN * PAGE);
    for (let i = 0; i < RUN; i++) run.set(chipPage(...at(n * RUN + i)), i * PAGE);
    return run;
  }, () => false);
  assert.deepEqual([got, runs, second.n.unread.size], [2, [0, 1], 2]);
  read(second, RUN + 3);
  assert.deepEqual(buffer, new Int8Array(chipPage(...at(RUN + 3)).buffer));
  assert.equal(second.fetched.length, 0);
});

test('the guest is told of every page that comes and goes, and a piece it can wait for is asked for once', async () => {
  const { n, fetched } = nand(70), here = new Set(), ops = [0, 1, 2, 3].map((c) => n.ops(c)), buffer = new Int8Array(PAGE);
  n.onHere = (place, is) => (is ? here.add(place) : here.delete(place));
  const agrees = () => { for (let place = 0; place < n.pages; place++) assert.equal(here.has(place), !n.lacks(place), `place ${place}`); };
  let seed = 7;
  const next = (most) => (seed = (seed * 1103515245 + 12345) % 2 ** 31) % most;
  for (let i = 0; i < 300; i++) {
    const at = next(512) * PAGE + next(2) * 64, length = Math.min(PAGE, size - at);
    if (next(3)) ops[next(4)].read(null, buffer, 0, length, at);
    else ops[next(4)].write(null, buffer, 0, length, at);
    if (i % 20 === 0) agrees();
  }
  const place = [...Array(n.pages).keys()].find((p) => n.lacks(p)), runs = [];
  const later = async (run) => {
    runs.push(run);
    return new Uint8Array(RUN * PAGE);
  };
  await assert.rejects(n.want(place, async () => { throw new Error('offline'); }));
  const before = fetched.length;
  await Promise.all([n.want(place, later), n.want(place, later)]);
  assert.deepEqual(runs, [Math.floor(place / RUN)]);
  agrees();
  assert.ok(here.has(place));
  ops[pageAt(CHIPS, place)[0]].read(null, buffer, 0, PAGE, pageAt(CHIPS, place)[1] * PAGE);
  assert.equal(fetched.length, before);
});
