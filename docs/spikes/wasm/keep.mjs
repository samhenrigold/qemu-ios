// The iPod between visits, in the browser's private files; nothing of it leaves the browser. Two files take turns, each a
// description and then the memory, the devices, the GL bridge's pictures and the NOR of one moment. What the NAND held goes
// to the end of two logs, the page's and its controller's (spike-keep.c), each time only what was written since. A
// description is written last, and names all that belongs to it: what was cut short leaves the one before. It only fits the
// build and the saved state that IDENTITY names.
import { COLLECT_EVERY_MS, collectGarbage } from './collect.mjs';
import { kindOf, leaving } from './devices.mjs';

const SLOTS = ['kept-0', 'kept-1', 'kept-2'];  // the third while one of another build stays, until the visitor knows what it had
const STASH = ['kept-files', 'kept-files-1'];  // what apps had saved in a kept device of another build (rescue.mjs), until they have it back: the newest whole one
const LOGS = { nand: ['kept-nand-0', 'kept-nand-1', 'kept-nand-2'], phys: ['kept-phys-0', 'kept-phys-1', 'kept-phys-2'] };
const HEAD = 256 << 10, MOST_CHUNKS = 400;  // bytes of a description, and the chunks of a log it always has room for
const STASH_HEAD = 2 << 20;  // the same for the apps' files, of which there can be thousands
const SLACK = 16 << 20;  // bytes of a log that were written again since, before it is made anew
const BLOCK = 4 << 20;  // bytes of a part handled at once, so that none needs its size in one piece more than once
const RAM_PAGE = 4096, MAGIC = 0x6b656570;  // spike-keep.c's
const ERASED_BIT = 0x80000000;
const DAMAGED = 'not what was written', isDamage = (e) => e.message === DAMAGED || e.name === 'NotFoundError';  // others may pass

// Each device has its own place, here and among the apps that come back. The iPod touch 2G's are where the first visitors'
// are.
const FIRST = 'n72ap-7E18';
let device = { id: FIRST };
export const keepIn = (it) => { device = it; };
export const appsPlace = () => `/installed/${device.id === FIRST ? 'archive' : device.id}/`;
async function files() {
  const root = await navigator.storage.getDirectory();
  return device.id === FIRST ? root : root.getDirectoryHandle(device.id, { create: true });
}
// The .ipa of each installed app, by its bundle.
const IPAS = 'ipas';
export const ipaFiles = async () => (await files()).getDirectoryHandle(IPAS, { create: true });
export const digest = async (bytes) => Array.from(new Uint8Array(await crypto.subtle.digest('SHA-256', bytes)), (b) => b.toString(16).padStart(2, '0')).join('');

async function describe(root, name, size = HEAD) {
  const file = await root.getFileHandle(name).then((h) => h.getFile(), () => null);
  try {
    const head = new Uint8Array(await file.slice(0, size).arrayBuffer()), about = JSON.parse(new TextDecoder().decode(head.subarray(0, head.indexOf(0))));
    return { ...about, name, file };
  } catch {
    return null;
  }
}
const described = async (root) => (await Promise.all(SLOTS.map((name) => describe(root, name)))).filter(Boolean).sort((a, b) => b.at - a.at);

const stashIn = async (root) => (await Promise.all(STASH.map((name) => describe(root, name, STASH_HEAD)))).filter(Boolean).sort((a, b) => b.at - a.at)[0];

async function readPart(file, { at, size, sha256 }) {
  const bytes = new Uint8Array(await file.slice(at, at + size).arrayBuffer());
  if (bytes.length !== size || await digest(bytes) !== sha256) throw new Error(DAMAGED);
  return bytes;
}

// The newest one of another build, as { identity, home, written }: what it wrote over the disk of its saved state. Without
// written if none reads.
export async function findOld(identity, blank, log) {
  let found = null;
  const root = await files();
  for (const about of await described(root)) {
    if (about.identity === identity) continue;
    found ??= { name: about.name, identity: about.identity };
    try {
      const file = await (await root.getFileHandle(about.logs.nand.name)).getFile(), written = new Map();
      for (const chunk of about.logs.nand.chunks) unpackPages(await readPart(file, chunk), blank, written);
      return { name: about.name, identity: about.identity, home: about.home, given: about.given, written };
    } catch (e) {
      if (!isDamage(e)) throw Object.assign(e, { line: true });
      log(`page: an old one is damaged: ${about.name}: ${e.message}`);
    }
  }
  return found;
}
// What is kept for apps: [{ bundle, path, size, read() }].
export async function stashed() {
  const about = await stashIn(await files());
  return about ? about.parts.map(({ bundle, path, ...part }) => ({ bundle, path, size: part.size, sha256: part.sha256, read: () => readPart(about.file, part) })) : [];
}

// The build and the saved state that the newest one came from.
export const keptIdentity = async () => (await described(await files()))[0]?.identity;

// What the newest one showed, and how it was turned.
export async function keptPicture(identity) {
  const about = (await described(await files())).find((a) => a.identity === identity), part = about?.parts.find(({ name }) => name === 'picture');
  return part && { picture: new Blob([await readPart(about.file, part)], { type: 'image/png' }), facing: about.facing };
}

// The newest whole one, or null: { mem, dev, gl, nor, phys } in blocks, and the NAND's pages as a Map.
export async function findKept(identity, blank, log) {
  const root = await files();
  for (const about of await described(root)) {
    if (about.identity !== identity) continue;
    try {
      const found = { name: about.name, at: about.at, streams: about.streams, facing: about.facing, given: about.given, unseen: about.unseen, nand: new Map() };
      for (const { name, ...block } of about.parts) (found[name] ??= []).push(await readPart(about.file, block));
      const log = async (name) => (await root.getFileHandle(about.logs[name].name)).getFile(), nand = await log('nand'), phys = await log('phys');
      for (const chunk of about.logs.nand.chunks) unpackPages(await readPart(nand, chunk), blank, found.nand);
      found.phys = [];
      for (const chunk of about.logs.phys.chunks) found.phys.push(await readPart(phys, chunk));
      return found;
    } catch (e) {
      if (!isDamage(e)) throw e;
      log(`page: a kept iPod is damaged: ${about.name}: ${e}`);
      await eraseKept(about.name);  // so that the next save goes on from the one before
    }
  }
  return null;
}

export async function eraseKept(...names) {
  if (!names.length) names = [...SLOTS, ...LOGS.nand, ...LOGS.phys, ...STASH];
  const root = await files();
  for (const name of names) {
    await root.removeEntry(name).catch((e) => {
      if (e.name !== 'NotFoundError') throw e;
    });
  }
}

// PAGES, each [place, bytes]: how many, where (with ERASED_BIT where the iPod only erased one), and then the others' bytes.
export function packPages(pages, blank) {
  const head = new Uint32Array([pages.length, ...pages.map(([place, page]) => (page === blank ? (place | ERASED_BIT) >>> 0 : place))]);
  const full = pages.filter(([, page]) => page !== blank), out = new Uint8Array(head.byteLength + full.length * blank.length);
  out.set(new Uint8Array(head.buffer));
  full.forEach(([, page], i) => out.set(page, head.byteLength + i * blank.length));
  return out;
}
export function unpackPages(bytes, blank, written) {
  const [count] = new Uint32Array(bytes.buffer, 0, 1);
  let at = 4 + 4 * count;
  for (const place of new Uint32Array(bytes.buffer, 4, count)) {
    if (place & ERASED_BIT) written.set((place & ~ERASED_BIT) >>> 0, blank);
    else written.set(place, bytes.subarray(at, at += blank.length));
  }
}

// In the worker, which alone can have an access handle. One save: begin(), its blocks and the logs', end().
class Save {
  head = HEAD;
  logs = {};
  wrote = 0;

  // UNSEEN is { text, old }: what the visitor has not been told yet, and the slot of the one that stays until then.
  async begin({ identity, home, after, streams, facing, given, unseen }) {
    this.begun = performance.now();
    this.root = await files();
    const all = await described(this.root), [newest] = all, goesOn = after && newest?.at === after && newest.identity === identity;
    if (after && !goesOn) throw new Error('not the save before');  // erased, or another build's
    const stay = [newest, all.find(({ name }) => name === unseen?.old)].filter(Boolean), free = (names) => names.find((name) => !stay.some((s) => [s.name, s.logs?.nand.name, s.logs?.phys.name].includes(name)));
    this.about = { identity, home, given, unseen, streams, facing, at: (newest?.at ?? 0) + 1, parts: [], logs: {}, whole: goesOn ? newest.whole : undefined };
    this.slot = await this.open(free(SLOTS));
    this.slot.write(new Uint8Array(HEAD), { at: 0 });
    this.slot.flush();
    this.at = HEAD;
    for (const [name, files] of Object.entries(LOGS)) {
      const log = goesOn ? newest.logs[name] : { name: free(files), chunks: [] }, last = log.chunks.at(-1);
      this.about.logs[name] = log;
      const handle = await this.open(log.name), size = last ? last.at + last.size : 0;
      handle.truncate(size);
      this.logs[name] = { handle, size, chunks: log.chunks };
    }
  }

  async open(name) {
    this.root ??= await files();
    return (await this.root.getFileHandle(name, { create: true })).createSyncAccessHandle();
  }

  describe() {
    const text = new TextEncoder().encode(JSON.stringify(this.about)), head = new Uint8Array(this.head);
    if (text.length >= this.head) throw new Error('too many parts');
    head.set(text);
    this.slot.flush();
    this.slot.write(head, { at: 0 });
    this.slot.flush();
  }

  async put(handle, bytes, at) {
    const part = { at, size: bytes.length, sha256: await digest(bytes) };
    this.wrote += part.size;
    if (handle.write(bytes, { at }) !== bytes.length) throw new Error('no room');
    bytes.buffer.transfer(0);  // now, for WebKit collects it late
    return part;
  }

  async block({ name, bytes }) {
    const part = await this.put(this.slot, bytes, this.at);
    this.about.parts.push({ name, ...part });
    this.at += part.size;
  }

  async log({ name, bytes }) {
    const log = this.logs[name], chunk = await this.put(log.handle, bytes, log.size);
    log.chunks.push(chunk);
    log.size += chunk.size;
  }

  async picture({ picture }) {
    const canvas = new OffscreenCanvas(picture.width, picture.height);
    canvas.getContext('bitmaprenderer').transferFromImageBitmap(picture);
    const file = await canvas.convertToBlob().catch(() => null);  // a save without it is whole
    if (file) await this.block({ name: 'picture', bytes: new Uint8Array(await file.arrayBuffer()) });
  }

  fail() {
    throw new Error('the emulator could not save');
  }

  // LIVE is what the page's NAND holds now, in bytes.
  end({ live }) {
    this.slot.truncate(this.at);
    this.slot.flush();
    const logs = Object.values(this.logs), logged = logs.reduce((sum, l) => sum + l.size, 0), chunks = Math.max(...logs.map((l) => l.chunks.length));
    for (const { handle } of logs) handle.flush();
    this.about.whole ??= logged;
    this.describe();
    const wasteful = chunks >= MOST_CHUNKS || logged > 2 * Math.max(this.about.whole, live) + SLACK;
    return { at: wasteful ? undefined : this.about.at, chunks, logged, bytes: this.at, wrote: this.wrote, ms: performance.now() - this.begun };
  }

  close() {
    for (const handle of [this.slot, ...Object.values(this.logs).map((l) => l.handle)]) handle?.close();
  }
}
// The files of apps, in the worker too: begin(), each, end(). A head that is written last, as with a Save.
class Stash extends Save {
  head = STASH_HEAD;

  async begin() {
    const before = await stashIn(await files());
    this.about = { at: (before?.at ?? 0) + 1, parts: [] };
    this.slot = await this.open(STASH.find((name) => name !== before?.name));
    this.slot.write(new Uint8Array(this.head), { at: 0 });
    this.at = this.head;
  }

  async file({ bundle, path, bytes }) {
    const part = bytes.length ? await this.put(this.slot, bytes, this.at) : { at: this.at, size: 0, sha256: await digest(bytes) };
    this.about.parts.push({ bundle, path, ...part });
    this.at += part.size;
  }

  end() {
    this.slot.truncate(this.at);
    this.describe();
    return { stashed: this.about.parts.length };
  }
}
// BUNDLES have theirs back.
async function unstash(bundles) {
  const root = await files(), about = await stashIn(root);
  const parts = about?.parts.filter(({ bundle }) => !bundles.includes(bundle)) ?? [];
  if (!parts.length) return eraseKept(...STASH);
  const handle = await (await root.getFileHandle(about.name)).createSyncAccessHandle(), head = new Uint8Array(STASH_HEAD);
  new TextEncoder().encodeInto(JSON.stringify({ at: about.at, parts }), head);
  handle.write(head, { at: 0 });
  handle.flush();
  handle.close();
}
if (globalThis.WorkerGlobalScope && globalThis.name === 'keep') {
  keepIn({ id: location.hash.slice(1) });
  let save, last = Promise.resolve();
  const run = async ({ step, ...data }) => {
    if (step === 'erase') return postMessage(await eraseKept().then(() => ({ erased: true }), (e) => ({ error: `${e}` })));
    if (step === 'unstash') return unstash(data.bundles).catch(() => {});
    if (step === 'begin') save = data.files ? new Stash() : new Save();
    let done;
    try {
      if (!save.error) done = await save[step](data);
    } catch (e) {
      save.error = `${e}`;
    }
    if (data.more) postMessage({ more: true });
    if (step === 'file') postMessage(save.error ? { error: save.error } : { more: true });
    if (step !== 'end') return;
    save.close();
    postMessage(save.error ? { error: save.error } : done);
  };
  onmessage = ({ data }) => { last = last.then(() => run(data)); };
  setInterval(collectGarbage, COLLECT_EVERY_MS);
}

// One tab keeps the iPod: a second one starts without it, and leaves it alone. One that is loaded again may find the old
// page not gone yet.
export const claimKept = () => new Promise((done) => {
  navigator.locks.request(`kept ${device.id}`, { signal: AbortSignal.timeout(1000) }, () => {
    done(true);
    return new Promise(() => {});
  }).catch(() => done(false));
});

// A file that is written once, from start to end, and goes to each(bytes) in blocks as it comes: one in Emscripten's own
// file system is copied each time it grows, 500 MB for one of 60.
export function blockOps(each) {
  let block, filled = 0;
  return {
    write: (stream, buffer, offset, length) => {
      for (let done = 0; done < length;) {
        block ??= new Uint8Array(BLOCK);
        const n = Math.min(length - done, BLOCK - filled);
        block.set(buffer.subarray(offset + done, offset + done + n), filled);
        done += n;
        if ((filled += n) < BLOCK) continue;
        each(block);
        [block, filled] = [null, 0];
      }
      return length;
    },
    end: () => filled && each(block.slice(0, filled)),
  };
}

// And one of BLOCKS that is read once, from start to end: each goes when its last byte has been read.
export function readOps(blocks) {
  let start = 0;
  return {
    read: (stream, buffer, offset, length, position) => {
      if (position < start) throw new Error(`read at ${position}, but what is before ${start} is gone`);
      let done = 0;
      while (blocks.length && done < length) {
        const at = position + done - start, part = blocks[0].subarray(at, at + length - done);
        buffer.set(part, offset + done);
        done += part.length;
        if (at + part.length < blocks[0].length) break;
        start += blocks[0].length;
        blocks.shift().buffer.transfer(0);
      }
      return done;
    },
  };
}

// fill(put) gives each file, { bundle, path, bytes }, to put(), and stashed() finds them afterwards.
export async function stash(fill) {
  const worker = new Worker(`/keep.mjs#${device.id}`, { type: 'module', name: 'keep' });
  const ask = (message) => new Promise((done, failed) => {
    worker.onerror = () => failed(new Error('the worker'));
    worker.onmessage = ({ data }) => (data.error ? failed(new Error(data.error)) : done());
    worker.postMessage(message);
  });
  try {
    worker.postMessage({ step: 'begin', files: true });
    await fill((file) => ask({ step: 'file', ...file }));
    await ask({ step: 'end' });
  } finally {
    worker.terminate();
    const whole = await stashIn(await files());  // the one before, if there was no room for this one
    await eraseKept(...STASH.filter((name) => name !== whole?.name)).catch(() => {});
  }
}
// Those of other builds than IDENTITY. A save may be going on beside it.
export async function forgetOld(identity) {
  const all = await described(await files()), of = (abouts) => abouts.flatMap(({ name, logs }) => [name, logs?.nand.name, logs?.phys.name]);
  const ours = of(all.filter((about) => about.identity === identity)), names = of(all.filter((about) => about.identity !== identity)).filter((name) => name && !ours.includes(name));
  if (names.length) await eraseKept(...names);
}
export const isThere = async (slot, identity) => (await described(await files())).some(({ name, identity: whose }) => name === slot && whose !== identity);

// save() asks the emulator, which stands still until onKept is done; the NAND's pages follow while it runs, for they are
// never changed, only replaced.
function keeper({ guest, onKept, M, FS, withOps, nand, blank, nor, identity, home, unseen, kept, log }) {
  const worker = new Worker(`/keep.mjs#${device.id}`, { type: 'module', name: 'keep' }), tell = (message, ...given) => worker.postMessage(message, given);
  const waiting = [];
  let after = kept?.at, busy = false, again = false, ended = false, given = [], sizes, files, pages;
  const give = (step, name) => (bytes) => {
    sizes[name] = (sizes[name] ?? 0) + bytes.length;
    tell({ step, name, bytes }, bytes.buffer);
  };
  const save = () => {
    if (ended) return;
    again = busy;
    if (busy || !M._spike_send('s'.charCodeAt(0), 0, after ? 1 : 2)) return;
    busy = true;
    sizes = {};
    files = [['block', 'dev'], ['block', 'gl'], ['log', 'phys']].map(([step, name]) => {
      const ops = blockOps(give(step, name));
      withOps(`/keep.${name}`, 0, ops);
      return ops;
    });
    given = [...guest.given];
    tell({ step: 'begin', identity, home, given, unseen: unseen(), after, streams: { last: guest.streams.last, open: [...guest.streams.open] }, facing: guest.facing });
  };
  const more = () => {
    if (!pages.length) return tell({ step: 'end', live: nand.written.size * blank.length });
    const bytes = packPages(pages.splice(0, Math.floor(BLOCK / blank.length)), blank);
    tell({ step: 'log', name: 'nand', bytes, more: true }, bytes.buffer);
  };
  worker.onmessage = ({ data }) => {
    if (data.more) return more();
    busy = false;
    const retry = data.error && after;
    after = data.at;  // none after an error, or when the logs are longer than they're worth: the next time they're written whole
    if (data.error) log(`page: not kept: ${data.error}`);
    else log(`page: kept ${(data.bytes / 1e6).toFixed(1)} MB in ${data.ms.toFixed(0)} ms, the NAND's logs are ${(data.logged / 1e6).toFixed(1)} MB in ${data.chunks}`);
    if (again || retry) save();
    else if (data.wrote) onKept(data.wrote);
    if (data.wrote && given.length) {
      tell({ step: 'unstash', bundles: given });
      for (const bundle of given) guest.given.delete(bundle);
    }
    if (!busy) for (const done of waiting.splice(0)) done();
  };
  // COUNT pages of memory as spike-keep.c lists them AT; 0: the emulator could not.
  M.onKept = (at, count) => {
    for (const ops of files) ops.end();
    if (at) {
      const list = new Uint32Array(M.HEAPU8.buffer, at, 3 * count), head = new Uint32Array(2 + 2 * count), memory = blockOps(give('block', 'mem'));
      head.set([MAGIC, count]);
      for (let i = 0; i < count; i++) head.set([list[3 * i], list[3 * i + 1]], 2 + 2 * i);
      memory.write(null, new Uint8Array(head.buffer), 0, head.byteLength);
      for (let i = 0; i < count; i++) memory.write(null, M.HEAPU8, list[3 * i + 2], RAM_PAGE);
      memory.end();
      give('block', 'nor')(FS.readFile(nor));
      const screen = document.getElementById('screen');
      if (!screen.inert) {
        const still = new OffscreenCanvas(screen.width, screen.height);
        still.getContext('2d').drawImage(screen, 0, 0);
        const picture = still.transferToImageBitmap();
        tell({ step: 'picture', picture }, picture);
      }
    } else {
      tell({ step: 'fail' });
    }
    pages = (after ? [...nand.unsaved] : [...nand.written.keys()]).map((place) => [place, nand.written.get(place)]);
    nand.unsaved.clear();
    log(`page: to keep: ${Object.entries(sizes).map(([name, size]) => `${name} ${(size / 1e6).toFixed(1)}`).join(', ')}, nand ${(pages.length * blank.length / 1e6).toFixed(1)} MB`);
    more();
  };
  return {
    save,
    saved: () => new Promise((done) => (busy ? waiting.push(done) : done())),
    erase() {
      ended = true;
      return new Promise((done, fail) => {
        worker.onmessage = ({ data }) => {
          if (data.more) tell({ step: 'end', live: 0 });
          else if (data.erased) done();
          else if (data.error) fail(new Error(data.error));
        };
        tell({ step: 'erase' });
      });
    },
  };
}

const HOME_MS = 3500;  // from a press of Home until it is at rest
const LEAVE_MS = 2000;  // at most, for a save before another device is shown
const REST_MS = 5000;  // after the last touch
// Between two saves while the page is in sight, for a phone's storage and battery: a minute, and one for every 30 MB written.
const KEPT_MS = 60_000, KEPT_BYTES = 30e6;
const pauseAfter = (wrote) => KEPT_MS * Math.max(1, wrote / KEPT_BYTES);

// The iPod is kept when the page goes out of sight, for it may not come back. A page that is loaded again or closed is gone
// before such a save is written: so it is also kept when it has come to rest at Home, and when the visitor has done
// something and rests, unless there is sound, which would stutter.
export function keepIpod(guest, options) {
  if (options.kept) guest.goOn(options.kept.streams).catch((e) => options.log(`page: ${e.stack}`));
  let last = -KEPT_MS, pause = KEPT_MS;
  const { save, saved, erase } = keeper({ guest, onKept: (wrote) => { pause = pauseAfter(wrote); }, ...options });
  const keep = () => {
    last = performance.now();
    save();
  };
  document.addEventListener('visibilitychange', () => { if (document.hidden) keep(); });
  leaving.first = () => {
    keep();
    return Promise.race([saved(), new Promise((done) => setTimeout(done, LEAVE_MS))]);
  };
  const atHome = () => setTimeout(() => {
    if (!guest.playing() && !document.hidden && performance.now() - last > pause) keep();
  }, HOME_MS);
  setInterval(() => {
    const now = performance.now();
    if (!document.hidden && options.quiet() && guest.touched > Math.max(last, 0) && now - guest.touched > REST_MS && now - last > pause) keep();
  }, 1000);
  for (const home of document.querySelectorAll('#home, #shell .home')) home.addEventListener('click', atHome);
  document.getElementById('about').before(eraseButton(erase));
}

export function eraseButton(erase) {
  const name = kindOf(device), button = Object.assign(document.createElement('button'), { id: 'erase', textContent: `Erase ${name}` });
  button.onclick = async () => {
    if (!confirm(`Erase all apps, notes and other data on this ${name}?`)) return;
    await erase();
    const apps = await caches.open('installed');
    for (const { url } of await apps.keys()) if (new URL(url).pathname.startsWith(appsPlace())) await apps.delete(url);
    await (await files()).removeEntry(IPAS, { recursive: true }).catch(() => {});
    location.reload();
  };
  return button;
}
