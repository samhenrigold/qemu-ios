// node --test --test-force-exit network.test.mjs: a guest's side of the wire against Network, and what the site's relay lets through.
import assert from 'node:assert';
import test from 'node:test';
import { byWayOf, Network, readRequest } from './network.mjs';
import { archive, bucket, hosts, relay } from './relay.mjs';
import { answers } from './services.mjs';

const SYN = 2, RST = 4, ACK = 16, FIN = 1;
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
  constructor(answer, { lose = () => false, port = 3128 } = {}) {
    Object.assign(this, { lose, port });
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
    const p = Buffer.alloc(20 + data.length);
    p.writeUInt16BE(50000, 0); p.writeUInt16BE(this.port, 2); p.writeUInt32BE(at, 4); p.writeUInt32BE(this.next, 8);
    p[12] = 0x50; p[13] = flags; p.writeUInt16BE(this.window, 14);
    p.set(data, 20);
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
  assert.deepEqual(asked, { method: 'GET', url: 'http://plain.test/a?b', agent: 'Safari/1', body: new Uint8Array() });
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

test('a reply that breaks off or is too long ends in a reset, not as if it were whole', async () => {
  const broken = new ReadableStream({ start(c) { c.enqueue(bytes('half')); }, pull() { throw new Error(); } });
  for (const body of [broken, new ReadableStream({ pull(c) { c.enqueue(new Uint8Array(1 << 20)); } })]) {
    const guest = new Guest(page(body));
    await guest.ask('GET http://plain.test/ HTTP/1.0\r\n\r\n');
    assert(guest.flags & RST && !(guest.flags & FIN));
  }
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

test('only reading is served, and only on the ports of the web', async () => {
  for (const [request, status] of [['PUT http://a.test/ HTTP/1.1\r\nContent-Length: 1\r\n\r\nx', 501], ['POST http://a.test/ HTTP/1.1\r\nContent-Length: 70000\r\n\r\n' + 'x'.repeat(66000), 431], ['CONNECT a.test:443 HTTP/1.0\r\n\r\n', 501], ['nonsense\r\n\r\n', 400], [`GET http://a.test/ HTTP/1.1\r\nA: ${'a'.repeat(70000)}`, 431]]) {
    const guest = new Guest(() => assert.fail());
    assert.match(await guest.ask(request), new RegExp(`^HTTP/1.0 ${status} `));
  }
  for (const port of [22, 25, 443]) {
    const guest = new Guest(() => assert.fail(), { port });
    await guest.ask('');
    assert(guest.flags & RST);
  }
  assert.equal(readRequest('GET /x HTTP/1.1\r\nhost: a.test').url, 'http://a.test/x');
  for (const target of ['https://a.test/', 'http://me:pw@a.test/', 'file:///etc/passwd']) assert.throws(() => readRequest(`GET ${target} HTTP/1.1`));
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
  udp([10, 0, 2, 3], 53, query('sams-mac', 1));
  await later();
  const [a, aaaa, plain] = guest.said.map((p) => p.subarray(42));
  assert.deepEqual([...a.subarray(-4)], [10, 0, 2, 100]);
  assert.deepEqual([a[7], aaaa[7], aaaa[3] & 15, plain[3] & 15], [1, 0, 0, 3]);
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

const from = (url, headers = { 'sec-fetch-site': 'same-origin', 'sec-fetch-dest': 'empty' }, method = 'GET') => new Request(`https://site.example/net?url=${encodeURIComponent(url)}`, { method, headers });

test('the relay asks only its places, and only for the site itself', async () => {
  const asked = [], fetch = async (href) => { asked.push(href); return new Response('x', { headers: { 'Set-Cookie': 'a=b', 'Content-Type': 'text/html' } }); };
  const answer = relay({ places: [hosts({ 'plain.test': 'http://127.0.0.1:9' })], fetch });
  for (const url of ['http://other.test/', 'http://127.0.0.1/', 'http://2130706433/', 'http://0x7f.1/', 'http://[::1]/', 'http://localhost/', 'http://10.0.0.1/', 'http://plain.test:22/', 'http://a:b@plain.test/',
    'https://plain.test/', 'file:///etc/passwd', 'http://plain.test.evil.test/', 'http://constructor/', 'http://__proto__/', '', `http://plain.test/${'a'.repeat(3000)}`]) {
    assert([400, 403].includes((await answer(from(url))).status), url);
  }
  for (const headers of [{}, { 'sec-fetch-site': 'cross-site', 'sec-fetch-dest': 'empty' }, { 'sec-fetch-site': 'same-origin', 'sec-fetch-dest': 'document' }]) assert.equal((await answer(from('http://plain.test/', headers))).status, 403);
  assert.equal((await answer(from('http://plain.test/', undefined, 'POST'))).status, 405);
  assert.deepEqual(asked, []);
  const reply = await answer(from('http://plain.test/a/../b?c#d'));
  assert.deepEqual(asked, ['http://127.0.0.1:9/b?c']);
  assert.equal(reply.headers.get('set-cookie'), null);
  assert.equal(reply.headers.get('content-type'), 'application/octet-stream');
  assert.match(reply.headers.get('content-security-policy'), /sandbox/);
  assert.equal(reply.headers.get('x-net-type'), 'text/html');
});

test('the archive sends on to another day, and a page that moved is told to the guest; nothing leads out of it', async () => {
  const at = (day, url) => `https://web.archive.org/web/${day}id_/${url}`, moves = {
    [at('20100401', 'http://www.apple.com/')]: at('20100331143834', 'http://www.apple.com:80/'),
    [at('20100401', 'http://old.com/')]: at('20100402000000', 'https://www.new.com/x'),
    [at('20100401', 'http://out.com/')]: 'http://169.254.169.254/latest', [at('20100401', 'http://out.org/')]: 'https://web.archive.org.evil.com/web/1id_/http://out.org/',
    [at('20100401', 'http://up.com/')]: 'https://web.archive.org/web/1id_/../../save/http://up.com/',
  };
  const asked = [], answer = relay({ places: [archive('20100401')], fetch: async (href) => { asked.push(href); return moves[href] ? new Response(null, { status: 302, headers: { Location: moves[href] } }) : new Response('page'); } });
  assert.equal(await (await answer(from('http://www.apple.com/'))).text(), 'page');
  const moved = await answer(from('http://old.com/'));
  assert.deepEqual([moved.headers.get('x-net-status'), moved.headers.get('x-net-location')], ['302', 'http://www.new.com/x']);
  for (const url of ['http://out.com/', 'http://out.org/', 'http://up.com/']) assert.equal((await answer(from(url))).status, 502);
  assert.equal((await answer(from('http://printer.local/'))).status, 403);
  assert(asked.every((href) => href.startsWith('https://web.archive.org/web/20100')));
});

test('a reply is cut off at its most, and requests at their rate', async () => {
  const endless = () => new Response(new ReadableStream({ pull(c) { c.enqueue(new Uint8Array(1 << 20)); } }));
  const reply = await relay({ places: [hosts({ 'a.test': '' })], fetch: async () => endless() })(from('http://a.test/'));
  await assert.rejects(reply.arrayBuffer());
  assert.equal((await relay({ places: [hosts({ 'a.test': '' })], allow: () => false, fetch: () => assert.fail() })(from('http://a.test/'))).status, 429);
  let now = 0;
  const allow = bucket(2, 3, () => now);
  assert.deepEqual([1, 2, 3, 4].map(() => allow('a')), [true, true, true, false]);
  now = 0.5;
  assert.deepEqual([allow('a'), allow('a'), allow('b')], [true, false, true]);
});

// The page's fetch, which reaches whatever the visitor's computer does: their router too.
const SAFARI = 'User-Agent: Mozilla/5.0 (iPod) Version/4.0 Mobile/7E18 Safari/528.16\r\n';
test('no request of the guest has the page fetch an address the guest chose', async (t) => {
  const asked = [], site = relay({ places: [hosts({ 'plain.test': 'http://127.0.0.1:9' })], fetch: async () => new Response(null, { status: 302, headers: { Location: 'http://192.168.1.1/admin' } }) });
  t.mock.method(globalThis, 'fetch', async (href, options) => {
    asked.push(href);
    assert.equal(options.redirect, 'error');
    return site(from(new URL(href, 'https://site.example').searchParams.get('url')));
  });
  const inside = ['http://127.0.0.1/', 'http://localhost:8080/', 'http://192.168.1.1/', 'http://10.0.2.2/', 'http://169.254.169.254/', 'http://[fe80::1]/', 'http://router.local/', 'http://router/', 'http://0/', 'http://2130706433/', 'http://0177.0.0.1/'];
  for (const url of inside) for (const line of [`GET ${url}`, `GET /\r\nHost: ${new URL(url).host}`]) {
    const [first, host = ''] = line.split('\r\n'), guest = new Guest(answers(byWayOf('/net')));
    assert.match(await guest.ask(`${first} HTTP/1.1\r\n${host && `${host}\r\n`}${SAFARI}\r\n`), /^HTTP\/1.0 400 |^HTTP\/1.0 403 .*This page isn/s, line);
  }
  const moved = await new Guest(answers(byWayOf('/net'))).ask(`GET http://plain.test/ HTTP/1.1\r\n${SAFARI}\r\n`);
  assert.match(moved, /^HTTP\/1.0 302 OK\r\nLocation: http:\/\/192.168.1.1\/admin\r\n/);  // the guest asks again, and is refused as above
  assert(asked.length && asked.every((href) => href.startsWith('/net?url=')));
});

test('an app that is not Safari gets no further, and a service that ended says so', async (t) => {
  t.mock.method(globalThis, 'fetch', () => assert.fail());
  for (const [request, status] of [['GET http://plain.test/?udid=1 HTTP/1.1\r\nUser-Agent: Game/1.0 CFNetwork/459\r\n\r\n', 503], ['GET http://gdata.youtube.com/feeds HTTP/1.1\r\n\r\n', 410], ['POST http://plain.test/ HTTP/1.1\r\nContent-Length: 1\r\n\r\nx', 501]]) {
    assert.match(await new Guest(answers(byWayOf('/net'))).ask(request), new RegExp(`^HTTP/1.0 ${status} `));
  }
});

test('a page links by http: only, wherever its bytes are cut', async (t) => {
  const page = 'a https://x.test/ HTTPS://y.test/ https http', at = [3, 5, 8, 9, 30];
  const body = () => new ReadableStream({ start(c) { [0, ...at].forEach((from, i) => c.enqueue(bytes(page.slice(from, at[i])))); c.close(); } });
  for (const [type, seen] of [['text/html; charset=utf-8', 'a http://x.test/ http://y.test/ https http'], ['image/png', page]]) {
    t.mock.method(globalThis, 'fetch', async () => new Response(body(), { headers: { 'X-Net-Status': '200', 'X-Net-Type': type } }));
    const reply = await new Guest(answers(byWayOf('/net'))).ask(`GET http://plain.test/ HTTP/1.1\r\n${SAFARI}\r\n`);
    assert.equal(reply.slice(reply.indexOf('\r\n\r\n') + 4), seen);
  }
});

test('a place that is asked too much is left alone for as long as it says', async (t) => {
  t.mock.timers.enable({ apis: ['Date'] });
  let asked = 0;
  const answer = relay({ places: [hosts({ 'a.test': '' })], fetch: async () => { asked++; return new Response('busy', { status: 429, headers: { 'Retry-After': '30' } }); } });
  const states = [];
  for (const wait of [0, 29000, 2000]) {
    t.mock.timers.tick(wait);
    const reply = await answer(from('http://a.test/'));
    states.push(reply.headers.get('x-net-status') ?? reply.status);
  }
  assert.deepEqual([states, asked], [['429', 429, '429'], 2]);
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
