// Runs the wasm qemu-system-arm in headless Chrome with run-node.mjs's command line and environment:
//   node run-chrome.mjs [CHROME-FLAGS...] path/to/qemu-system-arm.mjs [qemu args...]
// V8 flags go in one argument: "--js-flags=--no-wasm-lazy-compilation --no-wasm-dynamic-tiering".
// Every file the arguments and SPIKE_*/IT_* variables name is fetched up front, except the NAND image: the page
// fetches its ranges as the guest reads them (paged-file.mjs). Nothing the guest writes reaches the disk.
// Uses Chrome for Testing, or the binary CHROME names: stock Chrome wakes the user's Google updater 20 s into a run.
// The page's log goes to stderr, its final canvas next to SPIKE_SHOT as a .png, the blocks of IT_TB_RECORD=/FILE as FILE. CHROME_SECS (900) is the time limit.
// MEM_EVERY=SECONDS logs the page process's memory footprint that often.
import { execFile, spawn } from 'node:child_process';
import fs from 'node:fs';
import http from 'node:http';
import os from 'node:os';
import path from 'node:path';

const argv = process.argv.slice(2);
const chromeFlags = argv.splice(0, argv.findIndex((a) => !a.startsWith('--')));
const [modPath, ...args] = argv;
const env = Object.fromEntries(Object.entries(process.env).filter(([k]) => /^(SPIKE|IT)_/.test(k)));

const files = [], paged = {}, dirs = new Set();
for (const p of new Set([...args, ...Object.values(env)].flatMap((a) => a.split(/[,=:]/)).filter((a) => a.startsWith('/')))) {
  const isDir = fs.statSync(p, { throwIfNoEntry: false })?.isDirectory();
  dirs.add(isDir ? p : path.dirname(p));
  for (const f of isDir ? fs.readdirSync(p).map((n) => path.join(p, n)) : [p]) {
    if (!fs.existsSync(f)) continue;
    if (f.endsWith('.pages')) paged[f] = fs.statSync(f).size;
    else files.push(f);
  }
}
const manifest = JSON.stringify({ args, env, files, paged, dirs: [...dirs] });
const here = import.meta.dirname, build = path.dirname(path.resolve(modPath));
const routes = new Map([
  ['/', path.join(here, 'page.html')],
  ['/paged-file.mjs', path.join(here, 'paged-file.mjs')],
  ['/audio-worklet.mjs', path.join(here, 'audio-worklet.mjs')],
  ['/qemu-system-arm.js', path.join(build, 'qemu-system-arm.js')],
  ['/qemu-system-arm.wasm', path.join(build, 'qemu-system-arm.wasm')],
  ...[...files, ...Object.keys(paged)].map((f) => [`/f${f}`, f]),
]);
const types = { '.html': 'text/html', '.js': 'text/javascript', '.mjs': 'text/javascript', '.wasm': 'application/wasm' };
const sent = { emulator: 0, files: 0, NAND: 0 };

const server = http.createServer(async (req, res) => {
  res.setHeader('Cross-Origin-Opener-Policy', 'same-origin');
  res.setHeader('Cross-Origin-Embedder-Policy', 'require-corp');
  const url = decodeURIComponent(req.url);
  if (req.method === 'POST') {
    const body = Buffer.concat(await req.toArray());
    res.end();
    if (url === '/log') process.stderr.write(body);
    if (url.startsWith('/save/')) fs.writeFileSync(path.join(path.dirname(env.SPIKE_SHOT), path.basename(url)), body);
    if (url === '/shot') fs.writeFileSync(env.SPIKE_SHOT.replace(/\.ppm$/, '') + '.png', body);
    if (url === '/done') stop(Number(body));
    return;
  }
  if (url === '/manifest.json') return res.end(manifest);
  if (url === '/alive') {
    res.on('close', () => stop(1, 'the page died'));
    return res.writeHead(200).flushHeaders();
  }
  const file = routes.get(url);
  if (!file) return res.writeHead(404).end();
  const size = fs.statSync(file).size;
  const range = /^bytes=(\d+)-(\d+)$/.exec(req.headers.range ?? '');
  const [start, end] = range ? [Number(range[1]), Number(range[2])] : [0, size - 1];
  if (start > end || end >= size) return res.writeHead(size ? 416 : 200).end();
  res.writeHead(range ? 206 : 200, {
    'Content-Type': types[path.extname(file)] ?? 'application/octet-stream', 'Content-Length': end - start + 1,
    ...(range && { 'Content-Range': `bytes ${start}-${end}/${size}` }),
  });
  sent[file in paged ? 'NAND' : url.startsWith('/f/') ? 'files' : 'emulator'] += end - start + 1;
  fs.createReadStream(file, { start, end }).pipe(res);
});
await new Promise((ready) => server.listen(0, '127.0.0.1', ready));

const profile = fs.mkdtempSync(path.join(os.tmpdir(), 'wasmspike-chrome.'));
const binary = process.env.CHROME ?? path.join(os.homedir(), '.cache/puppeteer/chrome/mac_arm-152.0.7977.75/chrome-mac-arm64',
  'Google Chrome for Testing.app/Contents/MacOS/Google Chrome for Testing');
const chrome = spawn(binary, [
  '--headless=new', `--user-data-dir=${profile}`, '--no-first-run', '--mute-audio', '--use-mock-keychain',
  '--disable-background-networking', '--disable-component-update', '--enable-logging=stderr', ...chromeFlags,
  `http://127.0.0.1:${server.address().port}/`,
], { stdio: ['ignore', 'ignore', 'inherit'] });

async function logMemory() {
  const run = (cmd, args) => new Promise((done) => execFile(cmd, args, (_, out) => done(out ?? '')));
  const pages = (await run('ps', ['-axo', 'pid=,ppid=,command='])).split('\n').map((l) => l.trim().split(/\s+/))
    .filter(([, ppid, ...cmd]) => Number(ppid) === chrome.pid && cmd.includes('--type=renderer')).map(([pid]) => pid);
  const sizes = await Promise.all(pages.map((pid) => run('top', ['-l', '1', '-pid', pid, '-stats', 'mem'])));
  const mb = sizes.map((out) => /(\d+)([KMG])\S*\s*$/.exec(out)).filter(Boolean).map(([, n, u]) => n * { K: 1 / 1024, M: 1, G: 1024 }[u]);
  if (mb.length) process.stderr.write(`page: memory t=${Math.round(performance.now() / 1000)} s ${Math.round(Math.max(...mb))} MB\n`);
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
  server.close();
  server.closeAllConnections();
}
chrome.on('exit', (code, signal) => {
  stop(1, `Chrome exited (${code ?? signal})`);
  clearTimeout(limit);
  clearInterval(memory);
  fs.rmSync(profile, { recursive: true, force: true, maxRetries: 5, retryDelay: 200 });
});
const limit = setTimeout(() => stop(1, 'time limit'), (process.env.CHROME_SECS ?? 900) * 1000);
for (const s of ['SIGINT', 'SIGTERM']) process.on(s, () => stop(1, s));
