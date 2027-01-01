// node --test --test-force-exit network.test.mjs: a guest's side of the wire against Network, and what the site's relay lets through.
import assert from 'node:assert';
import { once } from 'node:events';
import http from 'node:http';
import test from 'node:test';
import { gzipSync } from 'node:zlib';
import { byWayOf, Network, readRequest } from './network.mjs';
import { ask } from './ask.mjs';
import { relay } from './relay.mjs';
import { answers } from './services.mjs';

const SYN = 2, RST = 4, ACK = 16, FIN = 1;
// Guests that never hang up would keep the clock of their network, and this process, going.
const { setInterval } = globalThis;
globalThis.setInterval = (...args) => setInterval(...args).unref();
const later = (ms = 0) => new Promise((done) => setTimeout(done, ms));
const text = (bytes) => Buffer.from(bytes).toString('latin1');
const bytes = (s) => Buffer.from(s, 'latin1');

// A guest with one TCP connection. lose(n) drops the nth segment with data that comes to it.
class Guest {
  got = [];
  said = [];
  next = 0;
  at = 0xfffffff0;  // goes past 2^32 soon
  window = 65535;
  flags = 0;
  seen = 0;
  early = new Map();
  constructor(answer, { lose = () => false, port = 3128, mss } = {}) {
    Object.assign(this, { lose, port, options: mss ? [1, 3, 3, 0, 2, 4, mss >> 8, mss & 255] : [] });
    this.network = new Network((frame) => { queueMicrotask(() => this.take(frame)); return true; }, answer, () => {});
  }
  put(protocol, to, payload) {
    const frame = Buffer.alloc(34 + payload.length);
    frame.set([2, 0, 0, 0, 0, 2, 2, 0, 0, 0, 0, 1, 8, 0, 0x45]);
    frame.writeUInt16BE(20 + payload.length, 16);
    frame[23] = protocol;
    frame.set([10, 0, 2, 15, ...to], 26);
    frame.set(payload, 34);
    this.network.onPacket(new Uint8Array(frame));
  }
  tcp(flags, data = [], at = this.at) {
    const options = flags & SYN ? this.options : [], size = 20 + options.length, p = Buffer.alloc(size + data.length);
    p.writeUInt16BE(50000, 0); p.writeUInt16BE(this.port, 2); p.writeUInt32BE(at, 4); p.writeUInt32BE(this.next, 8);
    p[12] = size / 4 << 4; p[13] = flags; p.writeUInt16BE(this.window, 14);
    p.set(options, 20); p.set(data, size);
    this.at = (at + data.length + (flags & (SYN | FIN) ? 1 : 0)) >>> 0;
    this.put(6, [10, 0, 2, 100], p);
  }
  take(frame) {
    const p = Buffer.from(frame);
    if (p.readUInt16BE(12) !== 0x0800 || p[23] !== 6) return this.said.push(p);
    const sum = [...p.subarray(26, 34), 0, 6, 0, p.length - 34, ...p.subarray(34)];
    sum[10] = (p.length - 34) >> 8; sum[11] = (p.length - 34) & 255;
    let total = 0;
    sum.forEach((b, i) => { total += i & 1 ? b : b << 8; });
    while (total > 65535) total = (total & 65535) + (total >>> 16);
    assert.equal(total, 65535, 'checksum');
    const at = p.readUInt32BE(38), flags = p[47], data = p.subarray(54);
    if (data.length && this.lose(this.seen++)) return;
    if (!(flags & SYN) && ((at - this.next) | 0) > 0) {
      if (flags & RST) return;
      this.early.set(at, frame);
      return this.tcp(ACK);
    }
    this.flags |= flags;
    if (flags & RST) return;
    if (flags & SYN) this.next = at;
    if (data.length && !this.window) return this.tcp(ACK);
    if (at !== this.next || !(data.length || flags & (SYN | FIN))) return;
    this.next = (at + data.length + (flags & (SYN | FIN) ? 1 : 0)) >>> 0;
    this.got.push(data);
    const held = this.early.get(this.next);
    this.early.delete(this.next);
    if (held) this.take(held);
    else this.tcp(ACK);
  }
  get reply() { return Buffer.concat(this.got).toString('latin1'); }
  async ask(request) {
    this.tcp(SYN);
    await later();
    for (let i = 0; i < request.length; i += 50) this.tcp(ACK, bytes(request.slice(i, i + 50)));
    for (let i = 0; i < 400 && !(this.flags & (FIN | RST)); i++) await later(20);
    return this.reply;
  }
}
const page = (body, headers = {}) => async () => new Response(body, { headers });

test('a request in pieces gets its reply, and the connection is let go', async () => {
  let asked;
  const guest = new Guest(async (request) => { asked = request; return new Response('hello', { headers: { 'Content-Type': 'text/html' } }); });
  const reply = await guest.ask('GET http://plain.test/a?b HTTP/1.1\r\nHost: plain.test\r\nUser-Agent: Safari/1\r\nCookie: secret\r\n\r\n');
  assert.deepEqual(asked, { method: 'GET', url: 'http://plain.test/a?b', headers: [['Host', 'plain.test'], ['User-Agent', 'Safari/1'], ['Cookie', 'secret']], body: new Uint8Array() });
  assert.equal(reply, 'HTTP/1.0 200 OK\r\ncontent-type: text/html\r\nConnection: close\r\n\r\nhello');
  guest.tcp(FIN | ACK);
  await later(5);
  guest.flags = 0;
  guest.tcp(ACK, [1]);
  await later(5);
  assert(guest.flags & RST);
});

test('a long reply goes through a small window, and a lost segment is sent again at once', async (t) => {
  t.mock.timers.enable({ apis: ['setInterval'] });
  const body = Buffer.alloc(300000, 'abcdefghij\n');
  const guest = new Guest(page(body), { lose: (n) => n === 40 || n === 90 });
  guest.window = 8000;
  const reply = await guest.ask('GET http://plain.test/ HTTP/1.0\r\n\r\n');
  assert.equal(reply.slice(reply.indexOf('\r\n\r\n') + 4), body.toString());
});

// As a real one: what it has not read yet takes from its window, and what does not fit it cuts off.
class SlowReader extends Guest {
  room = 10000;
  constructor(answer) {
    super(answer);
    Object.defineProperty(this, 'window', { get: () => this.room });
  }
  take(frame) {
    const p = Buffer.from(frame), at = p.readUInt32BE(38), data = p.subarray(54);
    if (p[23] !== 6 || !data.length || at !== this.next) return super.take(frame);
    const part = data.subarray(0, this.room);
    this.room -= part.length;
    this.next = (at + part.length) >>> 0;
    this.got.push(part);
    this.tcp(ACK);
  }
  read() {
    this.room = 10000;
    this.tcp(ACK);
  }
}
test('no segment is larger than the guest asked for', async () => {
  const body = 'x'.repeat(5000), guest = new Guest(async () => new Response(body), { mss: 984 });
  guest.tcp(SYN);
  await later();
  guest.tcp(ACK, bytes('GET http://a.test/ HTTP/1.1\r\nHost: a.test\r\n\r\n'));
  await later(50);
  assert.ok(guest.reply.endsWith(body));
  assert.equal(Math.max(...guest.got.map((data) => data.length)), 984);
});

test('a guest that reads slowly is never waited for longer than it takes', async (t) => {
  t.mock.timers.enable({ apis: ['setInterval'] });  // nothing is sent again by the clock
  const body = Buffer.alloc(200000, 'abcdefghij\n'), guest = new SlowReader(page(body));
  guest.tcp(SYN);
  await later();
  guest.tcp(ACK, bytes('GET http://plain.test/ HTTP/1.0\r\n\r\n'));
  for (let i = 0; i < 100 && !(guest.flags & FIN); i++) {
    await later(1);
    guest.read();
  }
  assert.equal(guest.reply.slice(guest.reply.indexOf('\r\n\r\n') + 4), body.toString());
});

test('a closed window holds the reply until the guest opens it', async () => {
  const guest = new Guest(page('x'.repeat(5000)));
  const asked = guest.ask('GET http://plain.test/ HTTP/1.0\r\n\r\n');
  guest.window = 0;
  await later(300);
  assert(guest.reply.length < 5000);
  guest.window = 65535;
  guest.tcp(ACK);
  assert((await asked).endsWith('x'.repeat(5000)));
});

test('a guest that stops reading is told at the place it has come to', async (t) => {
  t.mock.timers.enable({ apis: ['setInterval'] });
  const guest = new Guest(page('x'.repeat(300000)));
  Object.defineProperty(guest, 'window', { get: () => (guest.got.length > 20 ? 0 : 65535) });
  guest.tcp(SYN);
  await later();
  guest.tcp(ACK, bytes('GET http://plain.test/ HTTP/1.0\r\n\r\n'));
  for (let i = 0; i < 40 && !(guest.flags & RST); i++) { t.mock.timers.tick(1000); await later(2); }
  assert(guest.flags & RST);
});

test('a reply that breaks off ends in a reset, not as if it were whole', async () => {
  const broken = new ReadableStream({ start(c) { c.enqueue(bytes('half')); }, pull() { throw new Error(); } });
  const guest = new Guest(page(broken));
  await guest.ask('GET http://plain.test/ HTTP/1.0\r\n\r\n');
  assert(guest.flags & RST && !(guest.flags & FIN));
});

test('the guest closing the connection ends the fetch', async () => {
  let ended;
  const guest = new Guest((request, signal) => new Promise((_, fail) => signal.addEventListener('abort', () => { ended = true; fail(signal.reason); })));
  guest.ask('GET http://plain.test/ HTTP/1.0\r\n\r\n');
  await later(20);
  guest.tcp(RST);
  assert(ended);
  guest.flags = FIN;
});

test('what is no request is told so, and what speaks something else is refused at once', async () => {
  for (const [request, status] of [['POST http://a.test/ HTTP/1.1\r\nContent-Length: 300000\r\n\r\n' + 'x'.repeat(270000), 431], ['CONNECT a.test:443 HTTP/1.0\r\n\r\n', 501], ['nonsense\r\n\r\n', 400], [`GET http://a.test/ HTTP/1.1\r\nA: ${'a'.repeat(270000)}`, 431]]) {
    const guest = new Guest(() => assert.fail());
    assert.match(await guest.ask(request), new RegExp(`^HTTP/1.0 ${status} `));
  }
  for (const port of [22, 25, 443]) {
    const guest = new Guest(() => assert.fail(), { port });
    await guest.ask('');
    assert(guest.flags & RST);
  }
  assert.equal(readRequest('GET /x HTTP/1.1\r\nhost: a.test').url, 'http://a.test/x');
  for (const target of ['https://a.test/', 'file:///etc/passwd']) assert.throws(() => readRequest(`GET ${target} HTTP/1.1`));
});

test('an address by DHCP, names, and ARP for the three addresses here', async () => {
  const guest = new Guest();
  const udp = (to, port, data) => guest.put(17, to, Buffer.concat([Buffer.from([0, 68, port >> 8, port & 255, 0, 0, 0, 0]), data]));
  const ask = (kind, ...options) => { const d = Buffer.alloc(260); d.set([1, 1, 6, 0, 9, 8, 7, 6]); d.set([99, 130, 83, 99, 53, 1, kind, ...options, 255], 236); return d; };
  udp([255, 255, 255, 255], 67, ask(1));
  udp([255, 255, 255, 255], 67, ask(3, 50, 4, 10, 0, 2, 15));
  udp([255, 255, 255, 255], 67, ask(3, 50, 4, 192, 168, 0, 9));
  await later();
  assert.deepEqual(guest.said.map((p) => [[...p.subarray(46, 50)], [...p.subarray(58, 62)], p[42 + 242]]), [[[9, 8, 7, 6], [10, 0, 2, 15], 2], [[9, 8, 7, 6], [10, 0, 2, 15], 5], [[9, 8, 7, 6], [0, 0, 0, 0], 6]]);
  guest.said = [];
  const query = (name, type) => Buffer.from([1, 2, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, ...name.split('.').flatMap((l) => [l.length, ...bytes(l)]), 0, 0, type, 0, 1]);
  udp([10, 0, 2, 3], 53, query('www.apple.com', 1));
  udp([10, 0, 2, 3], 53, query('www.apple.com', 28));
  udp([10, 0, 2, 3], 53, query('router', 1));
  await later();
  const [a, aaaa, plain] = guest.said.map((p) => p.subarray(42));
  assert.deepEqual([...a.subarray(-4)], [10, 0, 2, 100]);
  assert.deepEqual([a[7], aaaa[7], aaaa[3] & 15, plain[3] & 15], [1, 0, 0, 0]);
  assert.deepEqual([...plain.subarray(-4)], [10, 0, 2, 100]);
  guest.said = [];
  const arp = (ip) => guest.network.onPacket(Uint8Array.from([...Array(6).fill(255), 2, 0, 0, 0, 0, 1, 8, 6, 0, 1, 8, 0, 6, 4, 0, 1, 2, 0, 0, 0, 0, 1, 10, 0, 2, 15, 0, 0, 0, 0, 0, 0, ...ip]));
  for (const last of [2, 3, 100, 15, 77]) arp([10, 0, 2, last]);
  await later();
  assert.deepEqual(guest.said.map((p) => p[31]), [2, 3, 100]);
});

test('a frame of rubbish does nothing worse than nothing', async () => {
  const guest = new Guest(page(''));
  let seed = 1;
  const random = () => (seed = (seed * 48271) % 2147483647) % 256;
  for (let i = 0; i < 30000; i++) {
    const frame = Uint8Array.from({ length: random() }, random);
    if (i % 4) frame.set([8, i % 8 === 1 ? 6 : 0, 0x45, 0, 0, frame.length - 14, 0, 0, 0, 0, 64, i & 8 ? 6 : 17].slice(0, Math.max(0, frame.length - 12)), Math.min(12, frame.length));
    if (i % 3 === 0 && frame.length > 38) frame.set([0, [53, 67, 80][i % 9 / 3]], 36);
    guest.network.onPacket(frame);
  }
});

// The page's end and the site's together: what a server gets, and what the guest does.
const ours = { 'sec-fetch-site': 'same-origin', 'sec-fetch-dest': 'empty' };
function joined(t, reach, hosts) {
  const site = relay({ hosts, reach: ask, ...(reach && { reach: async (...asked) => {
    const reply = await reach(...asked);
    return { status: reply.status, headers: [...reply.headers], body: reply.body ?? new Response('').body };
  } }) });
  t.mock.method(globalThis, 'fetch', (href, { body, signal }) => site(new Request(`https://site.example${href}`, { method: 'POST', body, signal, duplex: 'half', headers: ours })));
  const pages = answers(byWayOf('/net'));
  return (request) => new Guest(pages).ask(request);
}
const refused = (code) => Object.assign(new Error(code), { code });
const body = (reply) => reply.slice(reply.indexOf('\r\n\r\n') + 4);

test('a server is reached by https: where it can be, and by http: where not, and that is remembered', async (t) => {
  const asked = [], ask = joined(t, async (href) => {
    asked.push(href);
    if (href.startsWith('https://old')) throw refused('ECONNREFUSED');
    return new Response('page');
  });
  for (const url of ['http://new.test/a?b=c', 'http://new.test/2', 'http://old.test/', 'http://old.test/2', 'http://192.168.1.1/', 'http://router/']) assert.equal(body(await ask(`GET ${url} HTTP/1.1\r\n\r\n`)), 'page');
  assert.deepEqual(asked, ['https://new.test/a?b=c', 'https://new.test/2', 'https://old.test/', 'http://old.test/', 'http://old.test/2', 'https://192.168.1.1/', 'https://router/']);
});

test('a redirect to the same page by the other way is followed, and any other is the guest\'s', async (t) => {
  const moves = { 'https://plain.test/': 'http://plain.test/', 'https://a.test/': 'https://www.a.test/?q=https://b.test/', 'https://loop.test/': 'http://loop.test/', 'http://loop.test/': 'https://loop.test/' };
  const ask = joined(t, async (href) => (moves[href] ? new Response(null, { status: 302, headers: { Location: moves[href] } }) : new Response(href)));
  assert.equal(body(await ask('GET http://plain.test/ HTTP/1.1\r\n\r\n')), 'http://plain.test/');
  assert.match(await ask('GET http://a.test/ HTTP/1.1\r\n\r\n'), /^HTTP\/1.0 302 OK\r\nlocation: http:\/\/www.a.test\/\?q=http:\/\/b.test\/\r\n/);
  assert.match(await ask('GET http://loop.test/ HTTP/1.1\r\n\r\n'), /^HTTP\/1.0 302 /);
});

test('a form is sent once, with the guest\'s cookies, and what the server sets is kept by the guest', async (t) => {
  const asked = [], ask = joined(t, async (href, { method, headers, body }) => {
    asked.push([method, href, body && text(body), headers.map(([name, value]) => `${name}: ${value}`)]);
    return new Response(null, { status: 303, headers: new Headers([['Set-Cookie', 'a=1; Path=/; Secure; HttpOnly'], ['Set-Cookie', 'b=2; Expires=Fri, 01 Jan 2038 00:00:00 GMT; secure'], ['Strict-Transport-Security', 'max-age=1']]) });
  });
  const reply = await ask('POST http://a.test/in HTTP/1.1\r\nHost: a.test\r\nCookie: a=0\r\nReferer: http://a.test/form\r\nOrigin: http://a.test\r\nUser-Agent: Safari/1\r\nAccept-Encoding: gzip\r\nProxy-Connection: keep-alive\r\nContent-Type: application/x-www-form-urlencoded\r\nContent-Length: 12\r\n\r\nq=1&p=%C3%A9');
  assert.deepEqual(asked, [['POST', 'https://a.test/in', 'q=1&p=%C3%A9', ['Cookie: a=0', 'Referer: https://a.test/form', 'Origin: https://a.test', 'User-Agent: Safari/1', 'Content-Type: application/x-www-form-urlencoded']]]);
  assert.match(reply, /\r\nset-cookie: a=1; Path=\/; HttpOnly\r\nset-cookie: b=2; Expires=Fri, 01 Jan 2038 00:00:00 GMT\r\n/);
  assert.doesNotMatch(reply, /strict-transport/i);
});

test('the guest reads http: wherever a page says https:', async (t) => {
  const page = 'é https://x.test/ HTTPS://y.test/ "https:\\/\\/z.test" https http', at = [3, 5, 8, 9, 30, 44, 46, 48];
  const cut = () => new ReadableStream({ start(c) { const all = Buffer.from(page); [0, ...at].forEach((from, i) => c.enqueue(all.subarray(from, at[i]))); c.close(); } });
  for (const [type, seen] of [['text/html; charset=utf-8', page.replaceAll(/https(?=:)/gi, 'http')], ['image/png', page]]) {
    const reply = await joined(t, async () => new Response(cut(), { headers: { 'Content-Type': type, 'Content-Length': `${Buffer.byteLength(page)}` } }))('GET http://plain.test/ HTTP/1.1\r\n\r\n');
    assert.equal(Buffer.from(body(reply), 'latin1').toString(), seen);
    assert.equal(/content-length/i.test(reply), type[0] === 'i');
  }
});

test('what was packed comes unpacked, from a real server', async (t) => {
  let asked;
  const server = http.createServer((req, res) => (asked = req.rawHeaders) && res.writeHead(200, { 'Content-Type': 'text/css', 'Content-Encoding': 'gzip' }).end(gzipSync('a {}'.repeat(1000)))).listen(0, '127.0.0.1');
  await once(server, 'listening');
  const reply = await joined(t, null, { 'plain.test': `http://127.0.0.1:${server.address().port}` })('GET http://plain.test/ HTTP/1.1\r\nUser-Agent: Safari/1\r\n\r\n');
  assert.deepEqual(asked.filter((_, i) => i % 2 === 0), ['User-Agent', 'Accept-Encoding', 'Host', 'Connection']);
  server.close();
  server.closeAllConnections();
  assert.equal(body(reply), 'a {}'.repeat(1000));
  assert.doesNotMatch(reply, /content-(encoding|length)/i);
});

test('a picture the guest does not know comes as one it does, and as it is where the browser cannot read it', async (t) => {
  const ask = joined(t, async () => new Response('webp', { headers: { 'Content-Type': 'image/webp', 'Content-Length': '4', ETag: '"1"' } })), put = (name, value) => { globalThis[name] = value; t.after(() => { delete globalThis[name]; }); };
  let alpha = 255, size;
  put('createImageBitmap', async () => ({ width: 4000, height: 2000, close() {} }));
  put('OffscreenCanvas', class {
    constructor(...of) { size = of; }
    getContext = () => ({ drawImage() {}, getImageData: () => ({ data: [0, 0, 0, 255, 0, 0, 0, alpha] }) });
    convertToBlob = async ({ type }) => new Blob([type], { type });
  });
  const get = () => ask('GET http://plain.test/a.webp HTTP/1.1\r\n\r\n');
  assert.match(await get(), /\r\netag: "1"\r\ncontent-type: image\/jpeg\r\ncontent-length: 10\r\n.*\r\n\r\nimage\/jpeg$/s);
  assert(size[0] * size[1] <= 2 << 20 && Math.abs(size[0] / size[1] - 2) < 0.01);
  alpha = 0;
  assert.equal(body(await get()), 'image/png');
  globalThis.createImageBitmap = async () => { throw new Error(); };
  assert.match(await get(), /content-type: image\/webp\r\n.*\r\n\r\nwebp$/s);
});

test('a server that cannot be reached is said so, in words', async (t) => {
  for (const [code, words] of [['ENOTFOUND', 'found'], ['ETIMEDOUT', 'answering'], ['CERT_HAS_EXPIRED', 'certificate']]) {
    assert.match(await joined(t, async () => { throw refused(code); })('GET http://gone.test/ HTTP/1.1\r\n\r\n'), new RegExp(`^HTTP/1.0 502 .*The server.*${words}`, 's'));
  }
});

test('the relay answers this site\'s own page, ends with it, and holds no more than its most', async () => {
  const question = (headers, asked = { method: 'GET', url: 'http://a.test/', headers: [] }, signal) => new Request('https://site.example/net', { method: 'POST', headers, body: `${JSON.stringify(asked)}\n`, signal });
  const never = relay({ reach: () => assert.fail() });
  for (const headers of [{}, { ...ours, 'sec-fetch-site': 'cross-site' }, { ...ours, 'sec-fetch-dest': 'document' }]) assert.equal((await never(question(headers))).status, 403);
  for (const asked of [null, {}, { method: 'GET', url: 'x', headers: [] }, { method: 'GET', url: 'http://a.test/', headers: [['a', 'b\r\nc: d']] }]) assert.equal((await never(question(ours, asked))).status, 400);
  const page = new AbortController();
  let ended;
  const waiting = relay({ reach: (_, { signal }) => new Promise((_, fail) => signal.addEventListener('abort', () => { ended = true; fail(signal.reason); })) })(question(ours, undefined, page.signal));
  await later(20);
  page.abort();
  await waiting;
  assert(ended);
  const endless = new ReadableStream({ pull(c) { c.enqueue(new Uint8Array(1 << 20)); } });
  const reply = await relay({ reach: async () => ({ status: 200, headers: [], body: endless }) })(question(ours));
  assert.match(reply.headers.get('content-security-policy'), /sandbox/);
  await assert.rejects(reply.arrayBuffer());
});

// Thousands of connections from one guest, by hand: seconds pass by tick().
test('a guest that wants too much gets its share, and nothing of it stays', async (t) => {
  t.mock.timers.enable({ apis: ['setInterval'] });
  const sent = [], acks = new Map(), held = { bodies: 0, most: 0, open: 0 };
  let room = true;
  const huge = async (request, signal) => {
    held.most = Math.max(held.most, ++held.open);
    signal.addEventListener('abort', () => held.open--);
    return new Response(new ReadableStream({ pull(c) { held.bodies += 65536; c.enqueue(new Uint8Array(65536)); } }, { highWaterMark: 0 }));
  };
  const network = new Network((frame) => room && Boolean(sent.push(frame)), huge, () => {});
  const put = (port, flags, text = '', at = 1, ack = acks.get(port) ?? 0) => {
    const frame = Buffer.alloc(54 + text.length);
    frame.set([8, 0, 0x45, 0, 0, 40 + text.length], 12);
    frame.writeUInt16BE(40 + text.length, 16);
    frame.set([6], 23); frame.set([10, 0, 2, 15, 10, 0, 2, 100], 26);
    frame.writeUInt16BE(port, 34); frame.writeUInt16BE(80, 36); frame.writeUInt32BE(at, 38); frame.writeUInt32BE(ack, 42);
    frame.set([0x50, flags, 0xff, 0xff], 46); frame.set(bytes(text), 54);
    network.onPacket(new Uint8Array(frame));
  };
  const opened = () => sent.splice(0).filter((f) => {
    const p = Buffer.from(f);
    if (f[47] !== (SYN | ACK)) return false;
    acks.set(p.readUInt16BE(36), (p.readUInt32BE(38) + 1) >>> 0);
    return true;
  }).length;
  const seconds = (n) => t.mock.timers.tick(n * 1000);

  for (let port = 1; port <= 5000; port++) put(port, SYN);
  assert.equal(opened(), 48);
  for (let port = 1; port <= 48; port++) put(port, ACK, 'GET / HTT', 2);  // and no more
  seconds(14);
  put(6000, SYN);
  assert.equal(opened(), 0);
  seconds(2);
  opened();
  for (let port = 1; port <= 48; port++) put(port, SYN);
  assert.equal(opened(), 48);

  for (let port = 1; port <= 48; port++) put(port, ACK, 'GET /huge HTTP/1.0\r\n\r\n', 2);  // and never reads
  await later(50);
  assert.equal(held.most, 6);
  assert(held.bodies <= 6 * 4 * 65536, `${held.bodies}`);
  for (let i = 0; i < 48 && network; i++) { seconds(21); await later(2); }
  assert.equal(held.open, 0);
  assert(held.bodies <= 48 * 4 * 65536, `${held.bodies}`);

  room = false;  // the emulator takes nothing
  sent.length = 0;
  for (let i = 0; i < 20000; i++) put(i % 60000 + 1, ACK, 'x');
  room = true;
  await later(20);
  assert(sent.length <= 4096 && sent.length > 0, `${sent.length}`);
});
