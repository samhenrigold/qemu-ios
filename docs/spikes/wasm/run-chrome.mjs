// Runs the wasm qemu-system-arm in headless Chrome with run-node.mjs's command line and environment:
//   node run-chrome.mjs [CHROME-FLAGS...] path/to/qemu-system-arm.mjs [qemu args...]
// V8 flags go in one argument: "--js-flags=--no-wasm-lazy-compilation --no-wasm-dynamic-tiering".
// Every file the arguments and SPIKE_*/IT_* variables name is fetched up front, except the NAND image: the page
// fetches its pages as the guest reads them (paged-file.mjs), those of SPIKE_NAND ahead of it, and drops a state's bytes as it reads them. Nothing the guest writes reaches the disk.
// WEBKIT=path/to/webkit-host runs the page in the system's WebKit instead (webkit-host.swift).
// Uses Chrome for Testing, or the binary CHROME names: stock Chrome wakes the user's Google updater 20 s into a run.
// The page's log goes to stderr, its final canvas next to SPIKE_SHOT as a .png, the blocks of IT_TB_RECORD=/FILE as
// FILE. CHROME_SECS (900) is the time limit.
// SERVE=PORT only serves the page there, for a browser of your own, until it is stopped (play.sh).
// DEVICE=FILE describes the device to the page (machine.py, which run.sh calls).
// DEVICES=FILE,FILE... serves several, each as DESCRIBE=FILE wrote it instead of serving it: the page shows the first, or the one
//   its address names (devices.mjs). play.sh devices does both.
// APPS=FILE lists apps beside the iPod, to be installed while it runs (IT_INSTALL: contrib/it-install's build), as JSON:
//   [{ name, bundle, size, sha1, file, icon? }, or { name, copy } for legacystore.app's copy of that number]
// SETS=DIR has what was recorded for apps, SHA1-OF-THE-EXECUTABLE.tbs, .jsonl and .nand.json (sets.mjs). The last is a device's own,
//   from the SETS that DESCRIBE was given.
// ARCHIVE=ORIGIN lists all of legacystore.app's apps, from there or from a copy of the site. A copy at http: is asked through
//   this server, as /archive/: a phone could not reach it. SYMBOLS=FILE: symbols.py's output, to check an app against
//   (default: the device's install.symbols).
// NET=MS:MBIT serves the NAND as over a line with that round trip and speed, NET=MS:MBIT:all everything.
// PACK=DIR serves what is fetched whole, and the saved state in its pieces, in brotli as a site would; DIR keeps the packed.
// WEB=any gives the guest a network (network.mjs), and what it asks for goes through this server as it would through the site
//   (relay.mjs), to anything this computer reaches. NAME=ORIGIN after it, for tests, is a server under a name of its own. SPIKE_NET=1 logs addresses.
// MEM_EVERY=SECONDS logs the page process's memory footprint that often (WebKit: then each of page and GPU process).
import { execFile, execFileSync, spawn } from 'node:child_process';
import { createHash } from 'node:crypto';
import fs from 'node:fs';
import http from 'node:http';
import os from 'node:os';
import path from 'node:path';
import { Readable } from 'node:stream';
import { pipeline } from 'node:stream/promises';
import { promisify } from 'node:util';
import { brotliCompress } from 'node:zlib';
import { LISTED, listFile, pageAt, PIECE, RUN, runFile } from './paged-file.mjs';
import { relay } from './relay.mjs';

const argv = process.argv.slice(2);
const chromeFlags = argv.splice(0, argv.findIndex((a) => !a.startsWith('--')));
const [modPath, ...args] = argv;
const web = process.env.WEB?.split(' '), answer = web?.[0] === 'any' && relay({ hosts: Object.fromEntries(web.slice(1).map((name) => name.split('='))) });
const env = Object.fromEntries(Object.entries(process.env).filter(([k]) => /^(SPIKE|IT)_/.test(k)));

function describe() {
  const files = [], paged = {}, dirs = new Set();
  const state = args[args.indexOf('-incoming') + 1]?.match(/^file:(.*)/)?.[1];
  for (const p of new Set([...args, ...Object.values(env)].flatMap((a) => a.split(/[,=:]/)).filter((a) => a.startsWith('/')))) {
    const isDir = fs.statSync(p, { throwIfNoEntry: false })?.isDirectory();
    dirs.add(isDir ? p : path.dirname(p));
    for (const f of isDir ? fs.readdirSync(p).map((n) => path.join(p, n)) : [p]) {
      if (!fs.existsSync(f)) continue;
      if (f.endsWith('.pages')) paged[f] = fs.statSync(f).size;
      else if (f !== state && f !== env.SPIKE_NAND) files.push(f);
    }
  }
  const apps = process.env.APPS && JSON.parse(fs.readFileSync(process.env.APPS)), device = JSON.parse(fs.readFileSync(process.env.DEVICE));
  const symbols = process.env.SYMBOLS ?? device.install?.symbols;
  return { device, symbols, sets: process.env.SETS, apps, args, env, files, paged, state, stateSize: state && fs.statSync(state).size, dirs: [...dirs] };
}
if (process.env.DESCRIBE) {
  fs.writeFileSync(process.env.DESCRIBE, JSON.stringify(describe()));
  process.exit();
}
const site = process.env.ARCHIVE, through = site?.startsWith('http:');
const served = process.env.DEVICES ? process.env.DEVICES.split(',').map((f) => JSON.parse(fs.readFileSync(f))) : [describe()];
const devices = served.map(({ device: { id, name, os, install } }) => ({ id, name, os, install: install && { device: install.device, os: install.os } }));
const hashOf = (...files) => files.reduce((hash, file) => hash.update(fs.readFileSync(file)), createHash('sha256')).digest('hex');
// OLDER=FILE,FILE... has the same for Home states that are served only to those who kept a device that came from them. Each
// has its place by its contents.
const older = (process.env.OLDER ?? '').split(',').filter(Boolean).map((f) => JSON.parse(fs.readFileSync(f))), homes = [...served, ...older];
for (const d of served) d.at = d.device.id;
for (const d of older) d.at = hashOf(d.state);
// What each showed when its state was saved (save-home.py), which the page has until the iPod is there.
const pictures = new Map(), made = fs.mkdtempSync(path.join(os.tmpdir(), 'wasmspike-home.'));
for (const { at, state } of homes) {
  const ppm = state && path.join(path.dirname(state), 'screen.ppm'), png = path.join(made, `${at}.png`);
  if (!ppm || !fs.existsSync(ppm)) continue;
  execFileSync('sips', ['-s', 'format', 'png', ppm, '--out', png], { stdio: 'ignore' });
  pictures.set(at, fs.readFileSync(png));
}
fs.rmSync(made, { recursive: true });
const shot = served[0].env.SPIKE_SHOT, here = import.meta.dirname, build = path.dirname(path.resolve(modPath));
const routes = new Map([
  ['/', path.join(here, 'page.html')],
  ['/paged-file.mjs', path.join(here, 'paged-file.mjs')],
  ['/record.mjs', path.join(here, 'record.mjs')],
  ['/sets.mjs', path.join(here, 'sets.mjs')],
  ['/apps.mjs', path.join(here, 'apps.mjs')],
  ['/hooks.mjs', path.join(here, 'hooks.mjs')],
  ['/keep.mjs', path.join(here, 'keep.mjs')],
  ['/rescue.mjs', path.join(here, 'rescue.mjs')],
  ['/downloads.mjs', path.join(here, 'downloads.mjs')],
  ['/first-disk.mjs', path.join(here, 'first-disk.mjs')],
  ['/sqlite.mjs', path.join(here, 'sqlite.mjs')],
  ['/disk.mjs', path.join(here, 'disk.mjs')],
  ['/controls.mjs', path.join(here, 'controls.mjs')],
  ['/carrier.mjs', path.join(here, 'carrier.mjs')],
  ['/ipa.mjs', path.join(here, 'ipa.mjs')],
  ['/network.mjs', path.join(here, 'network.mjs')],
  ['/services.mjs', path.join(here, 'services.mjs')],
  ['/warm-programs.mjs', path.join(here, 'warm-programs.mjs')],
  ['/archive.mjs', path.join(here, 'archive.mjs')],
  ['/archive.css', path.join(here, 'archive.css')],
  ...['stage.mjs', 'sheet.mjs', 'sheet-physics.mjs', 'ipod-frame.png', 'iphone-frame.png'].map((f) => [`/${f}`, path.join(here, f)]),
  ['/devices.mjs', path.join(here, 'devices.mjs')],
  ['/watch.mjs', path.join(here, 'watch.mjs')],
  ['/collect.mjs', path.join(here, 'collect.mjs')],
  ['/audio-worklet.mjs', path.join(here, 'audio-worklet.mjs')],
  ['/qemu-system-arm.js', path.join(build, 'qemu-system-arm.js')],
  ['/qemu-system-arm.wasm', path.join(build, 'qemu-system-arm.wasm')],
  ...homes.flatMap(({ files, env, apps }) => [...files, ...(apps || []).flatMap((a) => [a.file, a.icon])].filter(Boolean)).map((f) => [`/f${f}`, f]),
]);
// What a kept device (keep.mjs) has to come from: this build and its saved state, by what is in them, so that a copy does.
// saves-as.wasm beside the build is an older one whose kept devices it takes, and which takes its: see the README for when.
const savesAs = ['saves-as.wasm', 'qemu-system-arm.wasm'].map((name) => path.join(build, name)).find((file) => fs.existsSync(file));
const identity = ({ state }) => hashOf(savesAs, ...(state ? [state] : []));
// takes-NAME.wasm are older ones whose kept devices go on in this build, each over the Home state it came from. So do
// those of saves-as.wasm, where the Home state is a newer one now.
const takes = fs.readdirSync(build).filter((f) => /^(takes-.*|saves-as)\.wasm$/.test(f)).map((f) => path.join(build, f));
const goesOn = (now) => Object.fromEntries(homes.filter((d) => d.device.id === now.device.id && d.state).flatMap((d) => takes.map((wasm) => [hashOf(wasm, d.state), `/${d.at}/manifest.json`])).filter(([whose]) => whose !== identity(now)));
// DISKS=DIR has the saved states that were served before, page-home-NAME, and the builds from before saves named their state,
// build-NAME: the page reads what apps saved from a kept device of an older build (rescue.mjs), which has only what was
// written over its state's disk. A save names the state by its contents; those first ones named build and state together.
const disks = {}, olds = {}, had = process.env.DISKS ? fs.readdirSync(process.env.DISKS) : [];
const builds = had.filter((f) => f.startsWith('build-')).map((f) => path.join(process.env.DISKS, f, 'qemu-system-arm.wasm')).filter((f) => fs.existsSync(f));
for (const name of had.filter((f) => f.startsWith('page-home-'))) {
  const dir = path.join(process.env.DISKS, name), state = path.join(dir, 'state.bin'), nand = path.join(dir, 'nand');
  if (!fs.existsSync(state)) continue;
  const home = hashOf(state), chips = fs.readdirSync(nand).filter((f) => f.endsWith('.pages')).sort(), { page_bytes, spare_bytes } = JSON.parse(fs.readFileSync(path.join(nand, 'geometry.json')));
  const nandPage = page_bytes + spare_bytes;
  disks[home] = { device: { id: home, nandPage }, chips: chips.map((f) => ({ fd: fs.openSync(path.join(nand, f)), pages: fs.statSync(path.join(nand, f)).size / nandPage })) };
  for (const wasm of builds) olds[hashOf(wasm, state)] = home;
}
// The NAND in the order of paged-file.mjs, as a site would serve it from one file.
for (const d of homes) {
  const machine = d.args.indexOf('-M') + 1, on = answer && !d.args[machine].includes(',wifi=off');  // a state without the card (machine.py) stays without a network
  if (on) d.args[machine] = `${d.args[machine].replace(',wifi=on', '')},wifi=on`;
  if (on) d.args.push('-netdev', 'user,id=wifi0');
  const edge = answer && d.args[machine].startsWith('iPhone-2G');  // its modem's own line, which no saved state knows of
  if (edge) d.args.push('-netdev', 'user,id=cell0');
  const symbols = d.symbols && `/${d.at}/symbols.txt`;
  if (symbols) routes.set(symbols, d.symbols);
  if (process.env.SPIKE_KEEP) d.env.SPIKE_KEEP = process.env.SPIKE_KEEP;
  const bytes = [...d.files, path.join(build, 'qemu-system-arm.wasm')].reduce((sum, f) => sum + fs.statSync(f).size, d.stateSize ?? 0);
  d.manifest = JSON.stringify({ ...d, relay: on || edge ? '/net' : undefined, bytes, identity: identity(d), goesOn: goesOn(d), home: d.state && hashOf(d.state), disks: Object.keys(disks), olds, symbols, devices, archive: through ? '/archive' : site });
  d.chips = Object.entries(d.paged).map(([f, size]) => ({ fd: fs.openSync(f), pages: size / d.device.nandPage }));
}
const [roundTrip, mbit, all] = (process.env.NET ?? '0:Infinity').split(':').map((s) => (s === 'all' ? true : Number(s)));
const wait = (ms) => new Promise((done) => setTimeout(done, ms));
let lineFree = 0;
function readPages({ chips, device: { nandPage: PAGE } }, first, count) {
  const run = Buffer.alloc(count * PAGE);
  for (let i = 0; i < count; i++) {
    const [chip, page] = pageAt(chips.length, first + i);
    fs.readSync(chips[chip].fd, run, i * PAGE, PAGE, page * PAGE);
  }
  return run;
}
async function sendSlowly(res, bytes) {
  if (roundTrip) await wait(roundTrip);
  for (let at = 0; at < bytes.length && !res.destroyed; at += 1 << 16) {
    const part = bytes.subarray(at, at + (1 << 16));
    lineFree = Math.max(lineFree, performance.now()) + part.length * 8 / mbit / 1000;
    if (lineFree > performance.now()) await wait(lineFree - performance.now());
    res.write(part);
  }
  res.end();
}
async function pack(bytes) {
  const file = path.join(process.env.PACK, `${createHash('sha1').update(bytes).digest('hex')}.br`);
  if (!fs.existsSync(file)) fs.writeFileSync(file, await promisify(brotliCompress)(bytes));  // as small as it gets, by default
  return fs.readFileSync(file);
}
const types = { '.html': 'text/html', '.css': 'text/css', '.js': 'text/javascript', '.png': 'image/png', '.mjs': 'text/javascript', '.wasm': 'application/wasm' };
const sent = { emulator: 0, files: 0, state: 0, NAND: 0 };

async function askSite(req, res) {
  const gone = new AbortController();
  res.on('close', () => gone.abort());
  try {
    const { range } = req.headers;
    const reply = await fetch(site + req.url.slice('/archive'.length), { headers: range ? { range } : {}, signal: gone.signal });
    for (const name of ['content-type', 'content-length', 'content-range', 'accept-ranges', 'cache-control']) if (reply.headers.has(name)) res.setHeader(name, reply.headers.get(name));
    if (reply.headers.get('content-type')?.startsWith('application/json')) {
      res.removeHeader('content-length');
      return res.writeHead(reply.status).end((await reply.text()).replaceAll(site, '/archive'));
    }
    res.writeHead(reply.status);
    if (reply.body) await pipeline(reply.body, res);
    else res.end();
  } catch (e) {
    if (res.headersSent) res.destroy();
    else res.writeHead(502).end();
  }
}

let ended;  // the page's exit code, once it goes by itself
const server = http.createServer(async (req, res) => {
  if (req.url === '/again') return res.writeHead(200, { 'Content-Type': 'text/html' }).end('<script>location.replace(`/${location.hash}`)</script>');
  // Out of the page's browsing context group and into another: Safari takes a new process each way and ends the first.
  if (req.url === '/leave') return res.writeHead(200, { 'Content-Type': 'text/html' }).end('<script>location.replace("/left")</script>');
  res.setHeader('Cross-Origin-Opener-Policy', 'same-origin');
  res.setHeader('Cross-Origin-Embedder-Policy', 'require-corp');
  if (req.url === '/left') {
    if (!process.env.SERVE) setTimeout(stop, 500, ended);
    return res.writeHead(200, { 'Content-Type': 'text/html' }).end();
  }
  if (through && req.method === 'GET' && req.url.startsWith('/archive/')) return askSite(req, res);
  if (answer && req.url === '/net') {
    const gone = new AbortController();
    res.on('close', () => gone.abort());
    const reply = await answer(new Request(`http://${req.headers.host}/net`, { method: req.method, headers: req.headers, signal: gone.signal, ...(req.method === 'POST' && { body: Readable.toWeb(req), duplex: 'half' }) }));
    res.writeHead(reply.status, Object.fromEntries(reply.headers));
    return reply.body ? pipeline(reply.body, res).catch(() => {}) : res.end();
  }
  const url = decodeURIComponent(req.url);
  if (req.method === 'POST') {
    const body = await req.toArray().then(Buffer.concat, () => null);
    if (!body) return;  // the page went away while it sent this
    res.end();
    if (url === '/log') process.stderr.write(body);
    if (url.startsWith('/save/')) fs.writeFileSync(path.join(path.dirname(shot), path.basename(url)), body);
    if (url === '/shot') fs.writeFileSync(shot.replace(/\.ppm$/, '') + '.png', body);
    if (url === '/done' && !process.env.SERVE) {
      ended = Number(body);
      setTimeout(stop, 5000, ended).unref();  // a page that failed stays
    }
    return;
  }
  const [, id, asked] = /^\/(?:([\w-]+)\/)?(manifest\.json|home\.png)$/.exec(url) ?? [];
  const d = id ? homes.find(({ at }) => at === id) : served[0];
  if (asked && !d) return res.writeHead(404).end();
  if (asked === 'manifest.json') return res.end(d.manifest);
  if (asked === 'home.png') {
    const picture = pictures.get(d.at);
    res.writeHead(picture ? 200 : 404, { 'Content-Type': 'image/png' });
    return all ? sendSlowly(res, picture ?? Buffer.alloc(0)) : res.end(picture);
  }
  if (url === '/alive' && !process.env.SERVE) {
    res.on('close', () => ended ?? stop(1, 'the page died'));
    return res.writeHead(200).flushHeaders();
  }
  const range = /^bytes=(\d+)-(\d+)$/.exec(req.headers.range ?? '');
  // The storage of a device, or of an old saved state, in files: see paged-file.mjs.
  const [, of, run, name, part] = /^\/([\w-]+)\/(?:nand\/(\d+)|sets\/([0-9a-f]{40}|common|home)\.nand\.json\.(\d+))$/.exec(url) ?? [];
  if (of) {
    const d = homes.find(({ at }) => at === of) ?? (run && disks[of]), file = d && (name === 'home' ? d.env.SPIKE_NAND : name && d.sets && path.join(d.sets, `${name}.nand.json`));
    const list = file && fs.existsSync(file) ? JSON.parse(fs.readFileSync(file)) : [];
    if (!d || (run ? run * RUN >= d.chips.length * d.chips[0]?.pages : part * LISTED >= list.length)) return res.writeHead(404).end();
    let bytes = run ? runFile(readPages(d, run * RUN, RUN)) : listFile(list, Number(part), (place) => readPages(d, place, 1));
    if (process.env.PACK) bytes = await pack(bytes);
    res.writeHead(200, { 'Content-Type': 'application/octet-stream', 'Content-Length': bytes.length, ...(process.env.PACK && { 'Content-Encoding': 'br' }) });
    sent.NAND += bytes.length;
    return sendSlowly(res, bytes);
  }
  const set = process.env.SETS && /^\/sets\/[0-9a-f]{40}\.(tbs|jsonl)$/.test(url) && path.join(process.env.SETS, path.basename(url));
  const [, whose, piece] = /^\/([\w-]+)\/state\/(\d+)$/.exec(url) ?? [];
  const file = piece ? homes.find(({ at }) => at === whose)?.state : set || routes.get(url);
  if (!file || !fs.existsSync(file)) return res.writeHead(404).end();
  const size = fs.statSync(file).size, first = piece ? piece * PIECE : 0;
  const [start, end] = range ? [Number(range[1]), Number(range[2])] : [first, Math.min(size, piece ? first + PIECE : size) - 1];
  if (start > end || end >= size) return res.writeHead(size ? 416 : 200).end();
  const head = { 'Content-Type': types[path.extname(file)] ?? 'application/octet-stream', ...(range && { 'Content-Range': `bytes ${start}-${end}/${size}` }) };
  const kind = piece ? 'state' : url.startsWith('/f/') ? 'files' : 'emulator', packs = process.env.PACK && !range && !/\.(ipa|png|jpg)$/.test(file);
  if (packs || all) {
    let bytes = fs.readFileSync(file).subarray(start, end + 1);
    if (packs) [bytes, head['Content-Encoding']] = [await pack(bytes), 'br'];
    res.writeHead(range ? 206 : 200, { ...head, 'Content-Length': bytes.length });
    sent[kind] += bytes.length;
    return sendSlowly(res, bytes);
  }
  res.writeHead(range ? 206 : 200, { ...head, 'Content-Length': end - start + 1 });
  sent[kind] += end - start + 1;
  fs.createReadStream(file, { start, end }).pipe(res);
});
await new Promise((ready) => server.listen(process.env.SERVE ?? 0, '127.0.0.1', ready));
if (process.env.SERVE) await new Promise(() => {});

const profile = fs.mkdtempSync(path.join(os.tmpdir(), 'wasmspike-chrome.'));
const binary = process.env.CHROME ?? path.join(os.homedir(), '.cache/puppeteer/chrome/mac_arm-152.0.7977.75/chrome-mac-arm64',
  'Google Chrome for Testing.app/Contents/MacOS/Google Chrome for Testing');
const url = `http://127.0.0.1:${server.address().port}/`;
const webkit = process.env.WEBKIT;
const chrome = webkit ? spawn(webkit, [url], { stdio: ['ignore', 'pipe', 'inherit'] }) : spawn(binary, [
  '--headless=new', `--user-data-dir=${profile}`, '--no-first-run', '--mute-audio', '--use-mock-keychain',
  '--disable-background-networking', '--disable-component-update', '--enable-logging=stderr', ...chromeFlags, url,
], { stdio: ['ignore', 'ignore', 'inherit'] });

const webkitPids = [];
chrome.stdout?.on('data', (out) => {
  const pids = [...`${out}`.matchAll(/^pid (\d+)/gm)].map((m) => m[1]);
  if (!pids.length) return;
  webkitPids.push(...pids);
  process.stderr.write(`page: processes ${webkitPids.join(' ')}\n`);
});

async function logMemory() {
  const run = (cmd, args) => new Promise((done) => execFile(cmd, args, (_, out) => done(out ?? '')));
  const pages = webkit ? webkitPids : (await run('ps', ['-axo', 'pid=,ppid=,command='])).split('\n').map((l) => l.trim().split(/\s+/))
    .filter(([, ppid, ...cmd]) => Number(ppid) === chrome.pid && cmd.includes('--type=renderer')).map(([pid]) => pid);
  const sizes = await Promise.all(pages.map((pid) => run('top', ['-l', '1', '-pid', pid, '-stats', 'mem'])));
  const mb = sizes.map((out) => /(\d+)([KMG])\S*\s*$/.exec(out)).filter(Boolean).map(([, n, u]) => n * { K: 1 / 1024, M: 1, G: 1024 }[u]);
  if (mb.length) process.stderr.write(`page: memory t=${Math.round(performance.now() / 1000)} s ${Math.round(Math.max(...mb))} MB, each ${mb.map(Math.round).join(' ')}\n`);
}
const memory = process.env.MEM_EVERY && setInterval(logMemory, process.env.MEM_EVERY * 1000);

let stopping = false;
function stop(code, why) {
  if (stopping) return;
  stopping = true;
  if (why) process.stderr.write(`page: ${why}\n`);
  process.stderr.write(`page: transferred ${Object.entries(sent).map(([k, n]) => `${k} ${(n / 1e6).toFixed(1)} MB`).join(', ')}\n`);
  process.exitCode = code;
  chrome.kill();
  setTimeout(() => chrome.kill('SIGKILL'), 5000).unref();  // Chrome ignores the first at times
  server.close();
  server.closeAllConnections();
}
chrome.on('exit', (code, signal) => {
  stop(1, `${webkit ? 'webkit-host' : 'Chrome'} exited (${code ?? signal})`);
  clearTimeout(limit);
  clearInterval(memory);
  fs.rmSync(profile, { recursive: true, force: true, maxRetries: 5, retryDelay: 200 });
});
const limit = setTimeout(() => stop(1, 'time limit'), (process.env.CHROME_SECS ?? 900) * 1000);
for (const s of ['SIGINT', 'SIGTERM']) process.on(s, () => stop(1, s));
