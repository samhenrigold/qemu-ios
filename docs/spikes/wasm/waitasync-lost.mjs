// WebKit loses wake-ups of Atomics.waitAsync: notify() takes the waiter off the list, but its promise never settles.
//   node waitasync-lost.mjs WEBKIT-HOST SECONDS PAIRS      (webkit-host.swift, or any program that opens the URL it is given)
// Two plain workers hand each other jobs as Emscripten's mailbox does (thread_mailbox.c, libpthread.js): the sender posts
// a job, notifies if no notice is pending, and waits for the job. A job not done in 3 s was lost.
// 2026-12-31, WebKit 22626.1.17.11.6, macOS 27.3 (26C62), M-series Mac: each of 4 pairs lost one after 11,000 to 85,000 jobs;
// with RELAY=1, where a message through the page replaces waitAsync, none in 2.3 million. GARBAGE and PAUSE (ms) vary the load.
import http from 'node:http'; import { spawn } from 'node:child_process';
const [host, secs, pairs] = [process.argv[2], +process.argv[3], +process.argv[4]];
const receiver = `
let i32, self = 0;
const NONE = 0, RECEIVED = 1, PENDING = 2;   // [0] the word waited on, always 7; [1] notification; [2] jobs posted; [3] jobs done; [4] callbacks
function await_() { if (RELAY) return; const w = Atomics.waitAsync(i32, 0, 7); w.value.then(check); }
let junk = [];
function check() {
  Atomics.add(i32, 4, 1);
  await_();
  Atomics.store(i32, 1, RECEIVED);
  while (Atomics.load(i32, 3) < Atomics.load(i32, 2)) { for (let k = 0; k < GARBAGE; k++) junk = [junk.length, new Uint8Array(64)]; Atomics.add(i32, 3, 1); Atomics.notify(i32, 3); }
  Atomics.compareExchange(i32, 1, RECEIVED, NONE);
}
onmessage = ({ data }) => { if (data === 'check') return check(); i32 = data; await_(); postMessage('ready'); };`;
const sender = `
onmessage = ({ data: [i32, id, ms] }) => {
  const end = performance.now() + ms; let n = 0;
  while (performance.now() < end) {
    const job = Atomics.add(i32, 2, 1) + 1; n++;
    if (Atomics.exchange(i32, 1, 2) !== 2) RELAY ? postMessage('check') : Atomics.notify(i32, 0);
    for (let seen; (seen = Atomics.load(i32, 3)) < job;) {
      if (Atomics.wait(i32, 3, seen, 3000) === 'timed-out' && Atomics.load(i32, 3) < job) {
        const flag = Atomics.load(i32, 1), calls = Atomics.load(i32, 4), woken = Atomics.notify(i32, 0);
        Atomics.wait(i32, 3, Atomics.load(i32, 3), 1000);
        postMessage(\`pair \${id}: LOST after \${n} jobs, \${calls} callbacks; flag \${flag}; notifying again woke \${woken}, done then: \${Atomics.load(i32, 3) >= job}\`); return;
      }
    }
    if (PAUSE) Atomics.wait(i32, 5, 0, Math.random() * PAUSE);
  }
  postMessage(\`pair \${id}: \${n} jobs, none lost\`);
};`;
const env = (s) => s.replaceAll('GARBAGE', process.env.GARBAGE ?? '20').replaceAll('RELAY', process.env.RELAY ?? '0').replaceAll('PAUSE', process.env.PAUSE ?? '0');
const page = `<script type=module>
const log = (s) => fetch('/log', { method: 'POST', body: s });
await log(navigator.userAgent);
const url = (s) => URL.createObjectURL(new Blob([s], { type: 'text/javascript' }));
await Promise.all(Array.from({ length: ${pairs} }, (_, id) => new Promise((done) => {
  const i32 = new Int32Array(new SharedArrayBuffer(64)); i32[0] = 7;
  const r = new Worker(url(${JSON.stringify(env(receiver))})), s = new Worker(url(${JSON.stringify(env(sender))}));
  r.onmessage = () => s.postMessage([i32, id, ${secs * 1000}]);
  s.onmessage = ({ data }) => data === 'check' ? r.postMessage(data) : log(data).then(done);
  r.onerror = s.onerror = (e) => log('error ' + e.message).then(done);
  r.postMessage(i32);
})));
fetch('/done');
</script>`;
const server = http.createServer(async (q, r) => {
  let b = ''; for await (const c of q) b += c;
  if (q.url === '/log') console.log(b);
  r.writeHead(200, { 'content-type': 'text/html', 'cross-origin-opener-policy': 'same-origin', 'cross-origin-embedder-policy': 'require-corp' }).end(q.url === '/' ? page : '');
  if (q.url === '/done') { app.kill(); process.exit(0); }
}).listen(0, '127.0.0.1', () => { globalThis.app = spawn(host, [...(process.env.FLAGS?.split(' ') ?? []), `http://127.0.0.1:${server.address().port}/`], { stdio: 'ignore' }); });
setTimeout(() => { console.log('time limit'); app.kill(); process.exit(1); }, secs * 1000 + 20000);
