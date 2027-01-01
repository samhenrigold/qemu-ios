import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import { createHash, randomBytes } from 'node:crypto';
import http from 'node:http';
import test from 'node:test';
import { download, Guest } from './apps.mjs';

globalThis.addEventListener ??= () => {};
Uint8Array.prototype.toBase64 ??= function () { return Buffer.from(this).toString('base64'); };  // Node has none yet
const file = randomBytes(300000), sha1 = createHash('sha1').update(file).digest('hex');
let cuts, asked, sent, crawling, open = 0, most;
const server = http.createServer((req, res) => {
  asked++;
  if (req.url === '/gone') return res.writeHead(404).end();
  if (req.url === '/refuses') return res.writeHead(429).end();
  const from = ['/ranges', '/crawls'].includes(req.url) ? Number(/\d+/.exec(req.headers.range ?? '0')[0]) : 0, body = file.subarray(from);
  res.writeHead(from ? 206 : 200, { 'Content-Length': body.length, Connection: 'close', ...(req.url === '/crawls' && { 'Accept-Ranges': 'bytes' }) });
  open++;
  res.on('close', () => open--);
  most = Math.max(most, open);
  if (crawling-- > 0) {
    let at = 0;
    const drip = setInterval(() => (at < body.length ? res.write(body.subarray(at, at += 2000)) : res.end()), 5);
    return res.on('close', () => clearInterval(drip));
  }
  const part = cuts-- > 0 ? body.subarray(0, 200000 - 50000 * asked) : body;
  sent += part.length;
  if (part === body) res.end(body);
  else res.write(part, () => setTimeout(() => res.destroy(), 20));
});
await new Promise((ready) => server.listen(0, '127.0.0.1', ready));
const at = (path, more) => ({ url: `http://127.0.0.1:${server.address().port}${path}`, size: file.length, sha1, ...more });
test.beforeEach(() => { cuts = asked = sent = crawling = most = 0; });
test.after(() => server.close());

for (const [path, bytes] of [['/', 150000 + 100000 + 300000], ['/ranges', 300000]]) {
  test(`a file that breaks off goes on, and the progress does not go back: ${path}`, async () => {
    const shown = [];
    let written = new Uint8Array();
    const to = {
      clear: () => { written = new Uint8Array(file.length); },
      write: (bytes, at) => written.set(bytes, at),
      whole: () => written,
    };
    cuts = 2;
    assert.deepEqual(Buffer.from(await download(at(path, { to }), (part) => shown.push(part), 3, 0)), file);
    assert.deepEqual([asked, sent], [3, bytes]);
    assert.deepEqual(shown, shown.toSorted((a, b) => a - b));
    assert.equal(shown.at(-1), 1);
  });
}

test('where a connection crawls, another brings the rest, one at a time, if the server can begin there', async () => {
  for (const [path, crawls, requests] of [['/crawls', 1, 2], ['/crawls', 2, 3], ['/crawls', 3, 3], ['/', 1, 1]]) {
    while (open) await new Promise((done) => setTimeout(done, 1));
    [asked, crawling, most] = [0, crawls, 0];
    const shown = [], got = await download(at(path), (part) => shown.push(part), 1, 0, 40);
    assert.deepEqual(Buffer.from(await got.arrayBuffer()), file);
    assert.deepEqual([asked, most], [requests, 1], `${path}, ${crawls} that crawl`);
    assert.deepEqual(shown, shown.toSorted((a, b) => a - b));
  }
});

test('one that never comes whole, is missing, or is another file is refused', async () => {
  cuts = 9;
  await assert.rejects(download(at('/'), () => {}, 2, 0));
  assert.equal(asked, 2);
  asked = cuts = 0;
  await assert.rejects(download(at('/gone'), () => {}), /404/);
  await assert.rejects(download(at('/refuses'), () => {}), /429/);
  assert.equal(asked, 2);
  await assert.rejects(download(at('/', { sha1: '0'.repeat(40) }), () => {}), /not the file/);
  await assert.rejects(download(at('/', { size: 1000 }), () => {}), /not the file/);
});

test('an installer that the guest kills is given up on, and its stream is closed', async () => {
  const guest = new Guest(), ops = [], heap = new Uint8Array(1 << 20);
  const ipa = new Blob([execFileSync('python3', ['-c', `
import io, sys, zipfile
out = io.BytesIO(); z = zipfile.ZipFile(out, 'w'); z.writestr('Payload/A.app/x', 'x' * 1000); z.close(); sys.stdout.buffer.write(out.getvalue())`])]);
  guest.stalled = 3;
  guest.M = {
    HEAPU8: heap,
    _spike_buffer: () => 0,
    _spike_send: (op, at, length) => {
      ops.push([String.fromCharCode(op), length]);
      const [id] = new TextDecoder().decode(heap.subarray(0, 40)).split(' ');
      if (op === 'r'.charCodeAt(0)) setTimeout(() => guest.onAgent(`${id} 0\n`));
      return 1;
    },
  };
  await assert.rejects(guest.install(guest.newStream(), async () => ipa, new Uint8Array(4)), /installer is gone/);
  assert.deepEqual([ops.find(([op]) => op === 'n'), ops.at(-1)], [['n', 1], ['n', 0]]);
  // One that can wait is not gone for as long as the visitor is at the iPod.
  let playing = true, over = false;
  const later = guest.install(guest.newStream(), async () => ipa, new Uint8Array(4), () => playing).catch((e) => e).finally(() => { over = true; });
  await new Promise((done) => setTimeout(done, 700));
  assert.equal(over, false);
  playing = false;
  assert.match((await later).message, /installer is gone/);
  // And gets no more of its app once it has made way, so that the next one's installer can read.
  ops.length = 0;
  await assert.rejects(guest.install(guest.newStream(), async () => ipa, new Uint8Array(4), () => false, () => true), /made way/);
  assert.deepEqual([ops.some(([op]) => op === 'b'), ops.at(-1)], [false, ['n', 0]]);
});
