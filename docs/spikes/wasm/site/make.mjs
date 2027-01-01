#!/usr/bin/env node
// Makes the files of a site that worker.mjs serves: node make.mjs OUT BUILD DEVICE.json...
// DEVICE.json is what run-chrome.mjs writes for DESCRIBE= (make.sh has play.sh do it); the page shows the first.
// OUT/assets is the Worker's static files, and OUT/packs goes into the bucket: everything large, packed with brotli piece by
// piece and written one after the other into few objects, each named by what is in it. OUT/assets/x has an index for each Home
// state, by which the Worker finds a piece.
// Keep OUT. A visitor's iPod is what it wrote over its Home state's storage, so a Home state that was online once stays there for good:
// what OUT/homes has is not made again, and goes along with every later version. OLDER=DEVICE.json,... describes those that no new
// visitor gets any more (run-chrome.mjs), each at /AT/manifest.json for who kept an iPod of it. OUT/emulators has those that were online
// (upload.sh), by whose sha256 iPods were kept: each has to be this one or beside it (the README, "A kept iPod and a new build").
import { createHash } from 'node:crypto';
import { execFileSync } from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { promisify } from 'node:util';
import { brotliCompress, constants } from 'node:zlib';
import { hashOf, keepsOf, online } from '../serving.mjs';
import { LISTED, listFile, pageAt, PIECE, RUN, runFile } from '../paged-file.mjs';

const [out, buildDir, ...described] = process.argv.slice(2), here = path.join(import.meta.dirname, '..');
const MOST_PACK = 200e6;  // wrangler takes 300 MB in one object
// The page's own files: what page.html names, and what those name in turn. record.mjs is for recording here.
const PAGE = ['qemu-system-arm.js'];
for (const todo = ['page.html'], seen = new Set(['record.mjs']); todo.length;) {
  const text = fs.readFileSync(path.join(here, todo.shift()), 'utf8');
  for (const [, name] of text.matchAll(/['"`(]\.?\/([\w-]+\.(?:mjs|css|png))(?=['"`)#?])/g)) {
    if (seen.has(name) || name === 'home.png') continue;
    seen.add(name);
    PAGE.push(name);
    if (!name.endsWith('.png')) todo.push(name);
  }
}
const digest = (...bytes) => bytes.reduce((hash, b) => hash.update(b), createHash('sha256')).digest('hex');
const short = (...bytes) => digest(...bytes).slice(0, 20);
const assets = path.join(out, 'assets'), packs = path.join(out, 'packs'), homes = path.join(out, 'homes');
const write = (name, bytes) => {
  const to = path.join(assets, name);
  fs.mkdirSync(path.dirname(to), { recursive: true });
  fs.writeFileSync(to, bytes);
};

// Nothing of whoever makes this goes out: a build has the paths of the computer it was made on. As long as before, for what has them counts.
const user = os.userInfo().username, mine = [os.homedir(), `/${user}/`, `/${user}\0`];
function anonymous(bytes, name) {
  const copy = Buffer.from(bytes);
  for (let at; (at = copy.indexOf(os.homedir())) >= 0;) copy.fill('x', at + 1, at + os.homedir().length);
  for (const word of mine) if (copy.includes(word)) throw new Error(`${name} has ${JSON.stringify(word)} in it`);
  return copy;
}

// Packed pieces one after the other, in objects of MOST_PACK at most. Each is there once.
class Packs {
  done = [];
  #parts = [];
  #size = 0;
  #has = new Map();

  async add(pieces, quality = constants.BROTLI_MAX_QUALITY) {
    const packed = await Promise.all(pieces.map(async (bytes) => {
      const name = short(bytes), had = this.#has.get(name);
      if (had) return { name };
      this.#has.set(name, true);
      return { name, bytes: await promisify(brotliCompress)(bytes, { params: { [constants.BROTLI_PARAM_QUALITY]: quality } }) };
    }));
    for (const { name, bytes } of packed) {
      if (!bytes) continue;
      if (this.#size + bytes.length > MOST_PACK) this.#close();
      this.#has.set(name, [this.done.length, this.#size, bytes.length]);
      this.#parts.push(bytes);
      this.#size += bytes.length;
    }
    return packed.map(({ name }) => this.#has.get(name));
  }
  #close() {
    if (!this.#size) return;
    const name = `${short(...this.#parts)}.pack`, file = fs.openSync(path.join(packs, name), 'w');
    for (const part of this.#parts) fs.writeSync(file, part);
    fs.closeSync(file);
    this.done.push(name);
    [this.#parts, this.#size] = [[], 0];
  }
  end() {
    this.#close();
    return this.done;
  }
}
async function addAll(into, count, piece, most, quality) {
  const found = [];
  for (let n = 0; n < count; n += most) found.push(...await into.add(Array.from({ length: Math.min(most, count - n) }, (_, i) => piece(n + i)), quality));
  return found;
}

// The saved state and the storage of a Home state, as homes/AT.json and assets/x/AT.idx: for each piece of the state and then each
// run of the storage, its pack, where it begins there, and its length.
async function makeHome(d, at) {
  const into = new Packs(), began = performance.now(), state = fs.openSync(d.state), page = d.device.nandPage;
  const pieces = Math.ceil(d.stateSize / PIECE), chips = Object.keys(d.paged).sort().map((f) => fs.openSync(f)), runs = Object.values(d.paged)[0] / page * chips.length / RUN;
  if (!Number.isInteger(runs)) throw new Error(`${d.device.id}: a run is left over`);
  const ofState = await addAll(into, pieces, (n) => {
    const bytes = Buffer.alloc(Math.min(PIECE, d.stateSize - n * PIECE));
    fs.readSync(state, bytes, 0, bytes.length, n * PIECE);
    return anonymous(bytes, `${d.device.id}'s state`);
  }, 16);
  const ofStorage = await addAll(into, runs, (n) => {
    const bytes = Buffer.alloc(RUN * page);
    for (let i = 0; i < RUN; i++) {
      const [chip, place] = pageAt(chips.length, n * RUN + i);
      fs.readSync(chips[chip], bytes, i * page, page, place * page);
    }
    if (mine.some((word) => bytes.includes(word))) throw new Error(`${d.device.id}'s storage has this computer's user in run ${n}`);
    return runFile(bytes);
  }, 256, 9);  // a tenth of the time, and most of it is never asked for
  write(`x/${at}.idx`, new Uint8Array(Uint32Array.from([...ofState, ...ofStorage].flat()).buffer));
  const home = { at, device: d.device.id, state: pieces, nand: runs, packs: into.end() };
  fs.writeFileSync(path.join(homes, `${at}.json`), JSON.stringify(home));
  console.log(`${d.device.id}: ${at}, ${pieces} pieces and ${runs} runs in ${Math.round((performance.now() - began) / 1000)} s`);
}

for (const dir of [assets, packs, homes]) fs.mkdirSync(dir, { recursive: true });
const files = new Packs(), build = path.join(out, 'build');
// The page's own copy of the build, without the paths in it, and the older ones whose kept devices it takes.
fs.rmSync(build, { recursive: true, force: true });
fs.mkdirSync(build);
for (const name of fs.readdirSync(buildDir).filter((f) => /\.(js|wasm)$/.test(f))) fs.writeFileSync(path.join(build, name), anonymous(fs.readFileSync(path.join(buildDir, name)), name));
const { identity, goesOn, savesAs, reads } = keepsOf(build), emulators = path.join(out, 'emulators');
for (const was of fs.existsSync(emulators) ? fs.readFileSync(emulators, 'utf8').split('\n').filter(Boolean) : []) {
  if (!reads.includes(was)) throw new Error(`The emulator ${was} was online: who kept an iPod with it would start over. Put its wasm beside the build as takes-NAME.wasm`);
}
const wasm = fs.readFileSync(path.join(build, 'qemu-system-arm.wasm')), site = { files: {}, lists: {}, homes: {} };

// What is fetched whole: /f/NAME/FILE, by what is in it.
async function addFile(bytes, name) {
  const key = short(bytes);
  site.files[key] ??= (await files.add([bytes]))[0];
  return `/${key}/${name}`;
}
const wasmAt = `/f${await addFile(wasm, 'qemu-system-arm.wasm')}`;

const older = (process.env.OLDER ?? '').split(',').filter(Boolean);
const devices = [], all = [...described, ...older].map((f) => JSON.parse(fs.readFileSync(f)));
for (const d of all) d.at = hashOf(d.state).slice(0, 20);
for (const f of fs.readdirSync(homes)) {
  const { at, device } = JSON.parse(fs.readFileSync(path.join(homes, f)));
  if (!all.some((d) => d.at === at)) throw new Error(`${device}'s Home state ${at} was online: who kept an iPod of it would lose it. Name it in BEFORE`);
}
// Only now, so that what is there stays as it was if one is missing.
for (const old of fs.readdirSync(assets)) if (old !== 'x') fs.rmSync(path.join(assets, old), { recursive: true });
for (const d of all) if (!fs.existsSync(path.join(homes, `${d.at}.json`))) await makeHome(d, d.at);
for (const f of fs.readdirSync(homes)) {
  const { at, device, ...home } = JSON.parse(fs.readFileSync(path.join(homes, f)));
  site.homes[at] = home;
}
const manifests = [];
for (const d of all) {
  const { at, device } = d, page = device.nandPage, chips = Object.keys(d.paged).sort().map((f) => fs.openSync(f)), from = new Map();
  const pageOf = (place) => {
    const bytes = Buffer.alloc(page), [chip, n] = pageAt(chips.length, place);
    fs.readSync(chips[chip], bytes, 0, page, n * page);
    return bytes;
  };
  const lists = { ...(d.env.SPIKE_NAND && { home: d.env.SPIKE_NAND }), ...Object.fromEntries((d.sets && fs.existsSync(d.sets) ? fs.readdirSync(d.sets) : []).filter((f) => f.endsWith('.nand.json')).map((f) => [f.slice(0, -10), path.join(d.sets, f)])) };
  site.lists[at] = {};
  for (const [name, file] of Object.entries(lists)) {
    const list = JSON.parse(fs.readFileSync(file));
    if (list.length) site.lists[at][name] = await addAll(files, Math.ceil(list.length / LISTED), (n) => listFile(list, n, pageOf), 16);
  }
  // In the page every file has a name of its own, and none of this computer's.
  // The NOR it came with only has to be there: nor-rw has what is in it, and is what is read.
  const unread = d.args.join().includes('nor-rw=') && /,nor=([^,]+)/.exec(d.args.join())?.[1];
  for (const p of d.files) from.set(p, await addFile(p === unread ? Buffer.alloc(0) : anonymous(fs.readFileSync(p), p), path.basename(p)));
  const nand = path.dirname(Object.keys(d.paged)[0]), nandAt = path.posix.dirname(from.get(path.join(nand, 'geometry.json')));
  for (const p of Object.keys(d.paged)) from.set(p, `${nandAt}/${path.basename(p)}`);
  from.set(nand, nandAt).set(d.state, '/run/state.bin').set(d.env.SPIKE_SHOT, '/run/screen.ppm').set(path.join(path.dirname(d.env.SPIKE_SHOT), 'serial.log'), '/run/serial.log');
  if (d.env.SPIKE_NAND) from.set(d.env.SPIKE_NAND, '/run/home.nand.json');
  const named = [...from].sort((a, b) => b[0].length - a[0].length), rename = (text) => named.reduce((t, [a, b]) => t.replaceAll(a, b), text);
  const { install } = device, symbols = d.symbols && `/x/${short(fs.readFileSync(d.symbols))}.txt`;
  if (symbols) write(symbols, fs.readFileSync(d.symbols));
  const { args, any } = online(d.args.map(rename));
  const names = d.files.map((p) => from.get(p));
  manifests.push({
    at, args, files: names, state: '/run/state.bin', stateSize: d.stateSize, relay: any ? '/net' : undefined, symbols,
    device: { ...device, install: install && { device: install.device, os: install.os, families: install.families } },
    env: Object.fromEntries(Object.entries({ ...d.env, SPIKE_KEEP: '1' }).map(([k, v]) => [k, rename(v)])), paged: Object.fromEntries(Object.entries(d.paged).map(([p, size]) => [from.get(p), size])),
    dirs: [...new Set(['/run', ...names.map((p) => path.posix.dirname(p))])],
    bytes: d.files.reduce((sum, p) => sum + (p === unread ? 0 : fs.statSync(p).size), wasm.length + d.stateSize), identity: identity(d), home: hashOf(d.state), goesOn: goesOn(d, all), disks: [], olds: {}, archive: '/archive',
  });
  if (manifests.length > described.length) continue;
  devices.push({ id: device.id, name: device.name, os: device.os, install: install && { device: install.device, os: install.os } });
  const ppm = path.join(path.dirname(d.state), 'screen.ppm'), png = path.join(out, 'home.png');
  execFileSync('sips', ['-s', 'format', 'png', ppm, '--out', png], { stdio: 'ignore' });
  for (const to of manifests.length === 1 ? ['', `${device.id}/`] : [`${device.id}/`]) write(`${to}home.png`, fs.readFileSync(png));
  fs.rmSync(png);
}

site.packs = files.end();
for (const { sets } of all) {
  for (const f of sets && fs.existsSync(sets) ? fs.readdirSync(sets).filter((f) => /^[0-9a-f]{40}\.(tbs|jsonl)$/.test(f)) : []) write(`sets/${f}`, anonymous(fs.readFileSync(path.join(sets, f)), f));
}
manifests.forEach((m, i) => {
  const text = JSON.stringify({ ...m, devices });
  if (/\/Users\//.test(text) || mine.some((word) => text.includes(word))) throw new Error(`${m.device.id}'s manifest has a path of this computer: ${/.{40}\/Users\/.{60}/.exec(text)}`);
  for (const to of [m.at, ...(i < described.length ? [m.device.id] : []), ...(i ? [] : [''])]) write(path.join(to, 'manifest.json'), text);
});

// The page's own files go to a place of their own for each version, so that no two are ever mixed and a browser can keep them.
const from = (name) => (name === 'qemu-system-arm.js' ? path.join(build, name) : path.join(here, name));
const version = `/p/${short(...[...PAGE, 'page.html'].map((name) => fs.readFileSync(from(name))), wasmAt)}`;
const known = new RegExp(`(['"\`(])/(${[...PAGE, 'qemu-system-arm.wasm'].map((n) => n.replaceAll('.', '\\.')).join('|')})(?=['"\`)#?])`, 'g');
const moved = (text) => text.replace(known, (_, before, name) => before + (name.endsWith('.wasm') ? wasmAt : `${version}/${name}`));
for (const name of PAGE) write(path.join(version, name), name.endsWith('.png') ? fs.readFileSync(from(name)) : moved(fs.readFileSync(from(name), 'utf8')));
const html = moved(fs.readFileSync(path.join(here, 'page.html'), 'utf8')).replaceAll("from './", `from '${version}/`).replace('<script>', '<script>\n  globalThis.published = true;').replace('<title>', '<link rel="icon" href="data:,">\n<title>');
const left = [...html.matchAll(/(?:from|import\(|Worker\(|addModule\()\s*['"`](?!\/p\/)[^'"`]*/g)].map(([m]) => m).filter((m) => !m.includes('record.mjs'));
if (left.length) throw new Error(`the page still asks for ${left}`);
write('index.html', html);
fs.copyFileSync(path.join(here, 'licenses.html'), path.join(assets, 'licenses.html'));
write('again.html', '<!doctype html><script>location.replace(`/${location.hash}`)</script>\n');
write('x/site.json', JSON.stringify(site));
const FOR_EVER = '  ! Cache-Control\n  Cache-Control: public, max-age=31536000, immutable';
write('_headers', `/*
  Cross-Origin-Opener-Policy: same-origin
  Cross-Origin-Embedder-Policy: require-corp
  Cross-Origin-Resource-Policy: same-origin
  X-Content-Type-Options: nosniff
  X-Robots-Tag: noindex
  Referrer-Policy: same-origin
/again
  ! Cross-Origin-Opener-Policy
/p/*
${FOR_EVER}
/x/*.idx
${FOR_EVER}
/x/*.txt
${FOR_EVER}
`);
fs.writeFileSync(path.join(out, 'emulator'), `${savesAs}\n`);
const size = (dir) => fs.readdirSync(dir, { recursive: true, withFileTypes: true }).filter((f) => f.isFile()).reduce((sum, f) => sum + fs.statSync(path.join(f.parentPath, f.name)).size, 0);
const needed = new Set([...site.packs, ...Object.values(site.homes).flatMap((h) => h.packs)]);
for (const old of fs.readdirSync(packs)) if (!needed.has(old)) fs.rmSync(path.join(packs, old));
for (const h of fs.readdirSync(homes)) {
  const { at, device, packs: its } = JSON.parse(fs.readFileSync(path.join(homes, h)));
  console.log(`${device} (${at}): ${(its.reduce((sum, p) => sum + fs.statSync(path.join(packs, p)).size, 0) / 1e6).toFixed(1)} MB in ${its.length} packs`);
}
console.log(`emulator, boot files, sets and lists: ${(site.packs.reduce((sum, p) => sum + fs.statSync(path.join(packs, p)).size, 0) / 1e6).toFixed(1)} MB; static files: ${fs.readdirSync(assets, { recursive: true, withFileTypes: true }).filter((f) => f.isFile()).length}, ${(size(assets) / 1e6).toFixed(1)} MB`);
