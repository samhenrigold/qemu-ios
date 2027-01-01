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
// APPS=FILE lists apps beside the iPod, to be installed while it runs (IT_INSTALL: contrib/it-install's build), as JSON:
//   [{ name, bundle, size, sha1, file, icon? }, or { name, copy } for legacystore.app's copy of that number]
// SETS=DIR has what was recorded for apps, SHA1-OF-THE-EXECUTABLE.tbs, .jsonl and .nand.json (sets.mjs).
// ARCHIVE=ORIGIN lists all of legacystore.app's apps, from there or from a copy of the site. A copy at http: is asked through
//   this server, as /archive/: a phone could not reach it. SYMBOLS=FILE: symbols.py's output, to check an app against.
// NET=MS:MBIT serves the NAND as over a line with that round trip and speed, NET=MS:MBIT:all everything.
// PACK=DIR serves what is fetched whole, and the saved state in its pieces, in brotli as a site would; DIR keeps the packed.
// MEM_EVERY=SECONDS logs the page process's memory footprint that often (WebKit: then each of page and GPU process).
import { execFile, spawn } from 'node:child_process';
import { createHash } from 'node:crypto';
import fs from 'node:fs';
import http from 'node:http';
import os from 'node:os';
import path from 'node:path';
import { pipeline } from 'node:stream/promises';
import { promisify } from 'node:util';
import { brotliCompress } from 'node:zlib';
import { LISTED, listFile, PAGE, pageAt, PIECE, RUN, runFile } from './paged-file.mjs';

const argv = process.argv.slice(2);
const chromeFlags = argv.splice(0, argv.findIndex((a) => !a.startsWith('--')));
const [modPath, ...args] = argv;
const env = Object.fromEntries(Object.entries(process.env).filter(([k]) => /^(SPIKE|IT)_/.test(k)));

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
const apps = process.env.APPS && JSON.parse(fs.readFileSync(process.env.APPS));
const site = process.env.ARCHIVE, through = site?.startsWith('http:'), symbols = process.env.SYMBOLS && '/symbols.txt';
const manifest = JSON.stringify({ archive: through ? '/archive' : site, symbols, apps, args, env, files, paged, state, stateSize: state && fs.statSync(state).size, dirs: [...dirs] });
const here = import.meta.dirname, build = path.dirname(path.resolve(modPath));
const routes = new Map([
  ['/', path.join(here, 'page.html')],
  ['/paged-file.mjs', path.join(here, 'paged-file.mjs')],
  ['/record.mjs', path.join(here, 'record.mjs')],
  ['/sets.mjs', path.join(here, 'sets.mjs')],
  ['/apps.mjs', path.join(here, 'apps.mjs')],
  ['/hooks.mjs', path.join(here, 'hooks.mjs')],
  ['/controls.mjs', path.join(here, 'controls.mjs')],
  ['/ipa.mjs', path.join(here, 'ipa.mjs')],
  ['/warm-programs.mjs', path.join(here, 'warm-programs.mjs')],
  ['/archive.mjs', path.join(here, 'archive.mjs')],
  ['/archive.css', path.join(here, 'archive.css')],
  ...(symbols ? [[symbols, process.env.SYMBOLS]] : []),
  ['/watch.mjs', path.join(here, 'watch.mjs')],
  ['/audio-worklet.mjs', path.join(here, 'audio-worklet.mjs')],
  ['/qemu-system-arm.js', path.join(build, 'qemu-system-arm.js')],
  ['/qemu-system-arm.wasm', path.join(build, 'qemu-system-arm.wasm')],
  ...[...files, ...(env.SPIKE_NAND ? [env.SPIKE_NAND] : []), ...(apps || []).flatMap((a) => [a.file, a.icon]).filter(Boolean)].map((f) => [`/f${f}`, f]),
]);
// The NAND in the order of paged-file.mjs, as a site would serve it from one file.
const chips = Object.entries(paged).map(([f, size]) => ({ fd: fs.openSync(f), pages: size / PAGE }));
const [roundTrip, mbit, all] = (process.env.NET ?? '0:Infinity').split(':').map((s) => (s === 'all' ? true : Number(s)));
const wait = (ms) => new Promise((done) => setTimeout(done, ms));
let lineFree = 0;
function readPages(first, count) {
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
const types = { '.html': 'text/html', '.css': 'text/css', '.js': 'text/javascript', '.mjs': 'text/javascript', '.wasm': 'application/wasm' };
const sent = { emulator: 0, files: 0, state: 0, NAND: 0 };

async function askSite(req, res) {
  const gone = new AbortController();
  res.on('close', () => gone.abort());
  try {
    const { range } = req.headers;
    const reply = await fetch(site + req.url.slice('/archive'.length), { headers: range ? { range } : {}, signal: gone.signal });
    for (const name of ['content-type', 'content-length', 'content-range', 'cache-control']) if (reply.headers.has(name)) res.setHeader(name, reply.headers.get(name));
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
  const url = decodeURIComponent(req.url);
  if (req.method === 'POST') {
    const body = await req.toArray().then(Buffer.concat, () => null);
    if (!body) return;  // the page went away while it sent this
    res.end();
    if (url === '/log') process.stderr.write(body);
    if (url.startsWith('/save/')) fs.writeFileSync(path.join(path.dirname(env.SPIKE_SHOT), path.basename(url)), body);
    if (url === '/shot') fs.writeFileSync(env.SPIKE_SHOT.replace(/\.ppm$/, '') + '.png', body);
    if (url === '/done' && !process.env.SERVE) {
      ended = Number(body);
      setTimeout(stop, 5000, ended).unref();  // a page that failed stays
    }
    return;
  }
  if (url === '/manifest.json') return res.end(manifest);
  if (url === '/alive' && !process.env.SERVE) {
    res.on('close', () => ended ?? stop(1, 'the page died'));
    return res.writeHead(200).flushHeaders();
  }
  const range = /^bytes=(\d+)-(\d+)$/.exec(req.headers.range ?? '');
  const [, asked, part] = /^(.*\.nand\.json)\.(\d+)$/.exec(url) ?? [, url];  // a piece of a list (paged-file.mjs)
  const set = process.env.SETS && /^\/sets\/([0-9a-f]{40}|common)\.(tbs|jsonl|nand\.json)$/.test(asked) && path.join(process.env.SETS, path.basename(asked));
  const run = /^\/nand\/(\d+)$/.exec(url), list = part && fs.existsSync(set || routes.get(asked) || '') && JSON.parse(fs.readFileSync(set || routes.get(asked)));
  if (run || (list && part * LISTED < list.length)) {
    let bytes = run ? runFile(readPages(run[1] * RUN, RUN)) : listFile(list, Number(part), (place) => readPages(place, 1));
    if (process.env.PACK) bytes = await pack(bytes);
    res.writeHead(200, { 'Content-Type': 'application/octet-stream', 'Content-Length': bytes.length, ...(process.env.PACK && { 'Content-Encoding': 'br' }) });
    sent.NAND += bytes.length;
    return sendSlowly(res, bytes);
  }
  const piece = /^\/state\/(\d+)$/.exec(url), file = piece ? state : set || routes.get(url);
  if (!file || !fs.existsSync(file)) return res.writeHead(404).end();
  const size = fs.statSync(file).size, first = piece ? piece[1] * PIECE : 0;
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
