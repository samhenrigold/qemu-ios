// The network that the guest's Wi-Fi is on, in the page (net/web.c hands over its Ethernet frames). It leases the guest an
// address as slirp does, and gives every name the proxy's address. A connection to the proxy of the guest's PAC
// (10.0.2.100:3128), or to any other port where a web server can be, ends here: its request goes to answer(), whose reply it gets.
// What the guest sends is untrusted: it is read within bounds, and it holds at most MOST_CONNECTIONS, each with little memory.
import { TlsServer } from './tls.mjs';

const GUEST = [10, 0, 2, 15], ROUTER = [10, 0, 2, 2], NAMES = [10, 0, 2, 3], PROXY = [10, 0, 2, 100], EVERYONE = [255, 255, 255, 255];
const MAC = [0x52, 0x55, 10, 0, 2, 2];
const OTHERS = [21, 22, 23, 25, 110, 143, 443, 465, 587, 993, 995, 5223];  // speak something else: apps are told at once
const MOST_CONNECTIONS = 48, MOST_NEW = 100;   // at once, and in a second
const MOST_REPLIES = 6;                        // at once: a browser may hold all of a reply that the guest doesn't read
const MOST_ASKED = 256 << 10, MOST_UNSENT = 128 << 10;   // bytes, of one connection
const MOST_FRAMES = 4096;                      // that wait for the emulator; the rest is lost, and sent again
const SEGMENT = 1460, WINDOW = 0xffff;
const MOST_AWAY = 10;                          // segments: of a longer burst the guest drops what comes after the first few
const TICK_MS = 200, SECOND = 5;               // and its ticks
const ASKING = 15, STUCK = 20, MOST_SECONDS = 600;   // seconds for a request, without an answer from the guest, and for all
const FIN = 1, SYN = 2, RST = 4, PSH = 8, ACK = 16;
const latin1 = (bytes) => bytes.reduce((text, byte) => text + String.fromCharCode(byte), ''), encode = (text) => Uint8Array.from(text, (c) => c.charCodeAt(0));
const same = (a, b) => b.every((byte, i) => a[i] === byte);

function checksum(...parts) {
  let sum = 0;
  for (const bytes of parts) for (let i = 0; i < bytes.length; i++) sum += i & 1 ? bytes[i] : bytes[i] << 8;
  while (sum > 0xffff) sum = (sum & 0xffff) + Math.floor(sum / 0x10000);
  return ~sum & 0xffff;
}

// The largest segment a guest's SYN asks for (option 2): over EDGE the first iPhone takes less than over Wi-Fi.
function largest(options) {
  for (let at = 0; options[at]; at += options[at] === 1 ? 1 : Math.max(2, options[at + 1] ?? 2)) {
    if (options[at] === 2 && at + 3 < options.length) return Math.min(SEGMENT, Math.max(200, options[at + 2] << 8 | options[at + 3]));
  }
  return SEGMENT;
}

class Connection {
  // Of ours: the sequence number after all that is queued, what is queued as segments, and how many of them are on their way.
  #end = Math.floor(Math.random() * 2 ** 32);
  #queue = [];
  #away = 0;
  #window = WINDOW;
  #stuck = 0;
  #again = 0;
  #idle = 0;
  #age = 0;
  #waiting = [];
  #said = '';
  #start = -1;
  #size = 0;
  #asked = false;
  #raw = null;
  #closed = { here: false, there: false };
  gone = new AbortController();

  constructor(send, serve, next, segment) {
    Object.assign(this, { send, serve, next, segment });
    this.#add(SYN);
  }
  tunnel(onData) {
    this.#raw = onData;
    this.#asked = true;
  }

  #add(flags, data = new Uint8Array()) {
    const at = this.#end;
    this.#end = (at + data.length + (flags & (SYN | FIN) ? 1 : 0)) >>> 0;
    this.#queue.push({ at, end: this.#end, flags, data });
    this.#pump();
  }
  #emit({ at, flags, data }) {
    this.send(at, this.next, flags | ACK, data);
  }
  #pump() {
    while (this.#away < Math.min(this.#queue.length, MOST_AWAY)) {
      const segment = this.#queue[this.#away], ahead = (segment.end - this.#queue[0].at) >>> 0;
      if (ahead > this.#window && (this.#away || !this.#idle)) return;  // tick() tries a window that stays closed
      this.#emit(segment);
      this.#away++;
    }
  }
  // What the guest is to get next. It takes no notice of a segment that is further on.
  get #now() {
    return this.#queue[this.#away]?.at ?? this.#end;
  }
  get unsent() {
    return this.#queue.length * this.segment;
  }
  async write(bytes) {
    this.gone.signal.throwIfAborted();
    for (let at = 0; at < bytes.length; at += this.segment) this.#add(PSH, bytes.slice(at, at + this.segment));
    while (this.unsent > MOST_UNSENT && !this.gone.signal.aborted) await new Promise((done) => this.#waiting.push(done));
    this.gone.signal.throwIfAborted();
  }
  end() {
    if (this.#closed.here || this.gone.signal.aborted) return;
    this.#closed.here = true;
    this.#add(FIN);
  }
  reset() {
    // It has taken all that is on its way, or none of it.
    for (const at of new Set([this.#now, this.#queue[0]?.at ?? this.#now])) this.send(at, this.next, RST | ACK);
    this.drop();
  }
  drop() {
    this.gone.abort();
    this.#queue = [];
    this.#wake();
  }
  #wake() {
    for (const done of this.#waiting.splice(0)) done();
  }

  take(at, acked, flags, window, data) {
    this.#idle = 0;
    if (flags & RST) return this.drop();
    if (flags & SYN) return this.#queue[0]?.flags & SYN ? this.#emit(this.#queue[0]) : undefined;
    if (flags & ACK) {
      // Three times the same answer to what came after a lost segment: that one again.
      if (!this.#away || data.length || acked !== this.#queue[0].at || window !== this.#window) this.#again = 0;
      else if (++this.#again === 3) this.#emit(this.#queue[0]);
      this.#window = window;
      while (this.#away && ((acked - this.#queue[0].end) | 0) >= 0) {
        this.#queue.shift();
        this.#away--;
        this.#stuck = 0;
      }
      const first = this.#queue[0], part = first ? (acked - first.at) >>> 0 : 0;
      if (this.#away && part && part < first.data.length) {  // it had no room for the rest
        this.#queue[0] = { ...first, at: acked, data: first.data.subarray(part) };
        this.#away = this.#stuck = 0;
      }
      if (this.unsent <= MOST_UNSENT) this.#wake();
    }
    if (data.length || flags & FIN) {
      if (at === this.next) {
        this.next = (this.next + data.length + (flags & FIN ? 1 : 0)) >>> 0;
        if (flags & FIN) this.#closed.there = true;
        if (data.length) {
          if (this.#raw) this.#raw(data);
          else if (!this.#asked) this.#hear(data);
        }
      }
      this.send(this.#now, this.next, ACK);
    }
    this.#pump();
    if (this.#closed.there && !this.#asked) this.reset();
    else if (this.#closed.there && this.#closed.here && !this.#queue.length) this.drop();
  }
  // The request: its head, and then as many bytes as that says.
  #hear(data) {
    const seen = Math.max(0, this.#said.length - 3);
    this.#said += latin1(data);
    if (this.#start < 0) {
      const end = this.#said.indexOf('\r\n\r\n', seen);
      if (end >= 0) [this.#start, this.#size] = [end + 4, Number(/\r\ncontent-length: *(\d{1,9})\r\n/i.exec(this.#said)?.[1] ?? 0)];
    }
    const whole = this.#start >= 0 && this.#said.length >= this.#start + this.#size;
    if (!whole && this.#said.length <= MOST_ASKED) return;
    this.#asked = true;
    this.serve(this, whole ? this.#said.slice(0, this.#start - 4) : null, this.#said.slice(this.#start, this.#start + this.#size));
    this.#said = '';
  }

  // What has no answer is sent again soon, and then ever more seldom.
  tick() {
    if (++this.#age > (this.#asked ? MOST_SECONDS : ASKING) * SECOND) return this.reset();
    if (!this.#queue.length) return;
    if (++this.#stuck > STUCK * SECOND) return this.reset();
    if (++this.#idle < 2 || this.#idle & (this.#idle - 1)) return;
    this.#away = 0;
    this.#pump();
  }
}

// A request as the guest's proxy or a web server gets it.
export function readRequest(head, body = '', scheme = 'http:', defaultHost = '') {
  const refuse = (status, text) => { throw Object.assign(new Error(text), { status }); };
  const [first, ...lines] = (head ?? refuse(431, 'Request Header Fields Too Large')).split('\r\n');
  const [, method, target] = /^([A-Z]+) (\S+) HTTP\/1\.[01]$/.exec(first) ?? refuse(400, 'Bad Request');
  if (method === 'CONNECT') refuse(501, 'Not Implemented');
  const headers = lines.map((line) => /^([\w-]+): *(.*?) *$/.exec(line)?.slice(1)).filter(Boolean);
  const host = headers.find(([name]) => /^host$/i.test(name))?.[1] || defaultHost;
  const url = URL.parse(target.startsWith('/') ? `${scheme}//${host}${target}` : target);
  if (url?.protocol !== scheme) refuse(400, 'Bad Request');
  url.hash = url.username = url.password = '';
  return { method, url: url.href, headers, body: encode(body) };
}

// answer({ method, url, headers, body }, signal) -> { status, headers, body }, a fetch's Response or the like.
export class Network {
  #connections = new Map();
  #guestMac = EVERYONE;
  #ticking;
  #new = 0;
  #ticks = 0;
  #replies = 0;
  #turns = [];

  // send(frame) is false while the emulator has no room.
  // log(what, address): the address only for a log that stays with the visitor.
  constructor(send, answer, log, ca = null) {
    Object.assign(this, { send, answer, log, ca });
  }

  onPacket = (frame) => {
    try {
      this.#ethernet(frame, new DataView(frame.buffer, frame.byteOffset, frame.byteLength));
    } catch (e) {
      if (!(e instanceof RangeError)) throw e;  // a frame that ends too soon
    }
  };

  #waiting = [];
  #send(type, parts, mac = this.#guestMac) {
    const frame = new Uint8Array(14 + parts.reduce((sum, part) => sum + part.length, 0));
    frame.set(mac);
    frame.set(MAC, 6);
    frame.set([type >> 8, type & 0xff], 12);
    let at = 14;
    for (const part of parts) {
      frame.set(part, at);
      at += part.length;
    }
    if (this.#waiting.length < MOST_FRAMES) this.#waiting.push(frame);
    if (this.#waiting.length === 1) this.#flush();
  }
  #flush() {
    while (this.#waiting.length && this.send(this.#waiting[0])) this.#waiting.shift();
    if (this.#waiting.length) setTimeout(() => this.#flush(), 4);
  }

  #ethernet(frame, view) {
    const type = view.getUint16(12);
    this.#guestMac = frame.slice(6, 12);
    if (type === 0x0806) this.#arp(frame, view);
    if (type !== 0x0800 || view.getUint8(14) >> 4 !== 4 || view.getUint16(20) & 0x3fff) return;
    const start = 14 + (view.getUint8(14) & 15) * 4, end = 14 + view.getUint16(16), from = frame.slice(26, 30), to = frame.slice(30, 34);
    if (end > frame.length || end < start + 8) return;
    const packet = frame.subarray(start, end), inner = new DataView(frame.buffer, frame.byteOffset + start, end - start);
    if (frame[23] === 17) this.#udp(packet, inner, from, to);
    if (frame[23] === 6) this.#tcp(packet, inner, from, to);
  }
  #arp(frame, view) {
    const wanted = frame.subarray(38, 42);
    if (view.getUint16(20) !== 1 || ![ROUTER, NAMES, PROXY].some((ip) => same(wanted, ip))) return;
    this.#send(0x0806, [[0, 1, 8, 0, 6, 4, 0, 2], MAC, wanted, frame.subarray(22, 32)]);
  }
  #ip(protocol, from, to, parts, mac) {
    const size = 20 + parts.reduce((sum, part) => sum + part.length, 0);
    const head = [0x45, 0, size >> 8, size & 0xff, 0, 0, 0x40, 0, 64, protocol, 0, 0, ...from, ...to], sum = checksum(head);
    head[10] = sum >> 8;
    head[11] = sum & 0xff;
    this.#send(0x0800, [head, ...parts], mac);
  }

  #udp(packet, view, from, to) {
    const port = view.getUint16(0), service = view.getUint16(2), said = packet.subarray(8);
    const reply = service === 67 ? this.#dhcp(said) : service === 53 ? this.#name(said) : null;
    if (!reply) return;
    const size = 8 + reply.length, head = [service >> 8, service & 0xff, port >> 8, port & 0xff, size >> 8, size & 0xff, 0, 0];
    this.#ip(17, service === 67 ? ROUTER : to, service === 67 ? EVERYONE : from, [head, reply]);
  }
  #dhcp(said) {
    const options = new Map();
    for (let at = 240; at < said.length && said[at] !== 255; at += said[at] ? 2 + said[at + 1] : 1) {
      if (said[at]) options.set(said[at], said.subarray(at + 2, at + 2 + said[at + 1]));
    }
    const asks = options.get(53)?.[0], wants = options.get(50);
    if (said[0] !== 1 || ![1, 3, 8].includes(asks)) return null;
    const refused = asks === 3 && wants && !same(wants, GUEST);
    const reply = new Uint8Array(300);
    reply.set([2, 1, 6, 0]);
    reply.set(said.subarray(4, 8), 4);
    if (!refused) reply.set(GUEST, 16);
    reply.set(said.subarray(28, 34), 28);
    reply.set([99, 130, 83, 99, 53, 1, asks === 1 ? 2 : refused ? 6 : 5, 54, 4, ...ROUTER,
      ...(refused ? [] : [51, 4, 0, 1, 0x51, 0x80, 1, 4, 255, 255, 255, 0, 3, 4, ...ROUTER, 6, 4, ...NAMES]), 255], 236);
    return reply;
  }
  #name(said) {
    let at = 12, labels = 0;
    for (; said[at]; at += 1 + said[at]) labels++;
    const question = said.subarray(12, at + 5), type = said[at + 1] << 8 | said[at + 2];
    if (said.length < at + 5 || said[2] & 0xf8 || said[5] !== 1) return null;
    const known = labels > 0, address = known && type === 1;
    return Uint8Array.from([...said.subarray(0, 2), 0x81, known ? 0x80 : 0x83, 0, 1, 0, Number(address), 0, 0, 0, 0, ...question,
      ...(address ? [0xc0, 12, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, ...PROXY] : [])]);
  }

  #tcp(packet, view, from, to) {
    const ports = packet.slice(0, 4), port = view.getUint16(2), at = view.getUint32(4), acked = view.getUint32(8), flags = packet[13];
    const data = packet.subarray((packet[12] >> 4) * 4), key = `${to}:${view.getUint32(0)}`, mac = this.#guestMac;  // an iPhone's Wi-Fi or its modem
    const send = (seq, ack, sends, bytes = []) => {
      const head = new Uint8Array(20), fields = new DataView(head.buffer), size = 20 + bytes.length;
      head.set([ports[2], ports[3], ports[0], ports[1]]);
      fields.setUint32(4, seq);
      fields.setUint32(8, ack);
      head.set([0x50, sends, WINDOW >> 8, WINDOW & 0xff], 12);
      fields.setUint16(16, checksum([...to, ...from, 0, 6, size >> 8, size & 0xff], head, bytes));
      this.#ip(6, to, from, [head, bytes], mac);
    };
    let connection = this.#connections.get(key);
    if (!connection) {
      if (flags & RST) return;
      const blocked = OTHERS.includes(port) && !(port === 443 && this.ca);
      if (!(flags & SYN) || flags & ACK || blocked || this.#connections.size >= MOST_CONNECTIONS || this.#new >= MOST_NEW) {
        send(flags & ACK ? acked : 0, at + data.length + (flags & (SYN | FIN) ? 1 : 0), flags & ACK ? RST : RST | ACK);
        return;
      }
      this.#new++;
      connection = new Connection(send, this.#serve, (at + 1) >>> 0, largest(packet.subarray(20, (packet[12] >> 4) * 4)));
      this.#connections.set(key, connection);
      connection.gone.signal.addEventListener('abort', () => this.#connections.delete(key));
      this.#ticking ??= setInterval(() => this.#tick(), TICK_MS);
      if (port === 443 && this.ca) this.#serveTls(connection, '');
      return;
    }
    connection.take(at, acked, flags, view.getUint16(14), data);
  }
  #tick() {
    if (!(this.#ticks++ % SECOND)) this.#new = 0;
    if (globalThis.document?.hidden) return;  // the machine rests too (hooks.mjs)
    for (const connection of this.#connections.values()) connection.tick();
    if (this.#connections.size) return;
    clearInterval(this.#ticking);
    this.#ticking = null;
  }

  #serveTls = async (connection, host) => {
    const { signal } = connection.gone;
    let said = '', start = -1, bodySize = 0, asked = false, srv;
    const onPlain = (bytes) => {
      if (asked) return;
      const seen = Math.max(0, said.length - 3);
      said += latin1(bytes);
      if (start < 0) {
        const end = said.indexOf('\r\n\r\n', seen);
        if (end >= 0) [start, bodySize] = [end + 4, Number(/\r\ncontent-length: *(\d{1,9})\r\n/i.exec(said)?.[1] ?? 0)];
      }
      const whole = start >= 0 && said.length >= start + bodySize;
      if (!whole && said.length <= MOST_ASKED) return;
      asked = true;
      const head = whole ? said.slice(0, start - 4) : null, body = said.slice(start, start + bodySize);
      said = '';
      this.#respond(connection, head, body, 'https:', srv.host, (b) => { srv.write(b); return Promise.resolve(); }, () => { srv.close(); connection.end(); });
    };
    try {
      const ca = await this.ca;
      signal.throwIfAborted();
      srv = new TlsServer(ca, host, (b) => { connection.write(b).catch(() => {}); }, onPlain, () => connection.reset());
      connection.tunnel((data) => srv.feed(data));
    } catch {
      if (!signal.aborted) connection.reset();
    }
  };

  #serve = async (connection, head, body) => {
    const connect = this.ca && head && /^CONNECT ([^\s:]+)(?::\d+)? HTTP\/1\.[01](?:\r\n|$)/.exec(head);
    if (connect) {
      await connection.write(encode('HTTP/1.0 200 Connection Established\r\n\r\n')).catch(() => {});
      return this.#serveTls(connection, connect[1]);
    }
    return this.#respond(connection, head, body, 'http:', '', (b) => connection.write(b), () => connection.end());
  };

  #respond = async (connection, head, body, scheme, defaultHost, write, end) => {
    const { signal } = connection.gone, began = performance.now();
    const start = (status, text, headers) => encode(`HTTP/1.0 ${status} ${text}\r\n${headers.map(([name, value]) => `${name}: ${value}\r\n`).join('')}Connection: close\r\n\r\n`);
    let request, size = 0, status, type = '', hasTurn, reader;
    try {
      request = readRequest(head, body, scheme, defaultHost);
      if (this.#replies >= MOST_REPLIES) await new Promise((done) => this.#turns.push(done));
      else this.#replies++;
      hasTurn = true;
      signal.throwIfAborted();
      const reply = await this.answer(request, signal);
      ({ status } = reply);
      type = [...reply.headers].find(([name]) => /^content-type$/i.test(name))?.[1].split(';')[0].slice(0, 40) ?? '';
      await write(start(status, 'OK', [...reply.headers]));
      reader = request.method !== 'HEAD' ? reply.body?.getReader() : null;
      for (let part; reader && !(part = await reader.read()).done;) {
        size += part.value.length;
        await write(part.value);
      }
      end();
    } catch (e) {
      if (signal.aborted) return;
      if (status) return connection.reset();
      status = e.status ?? 502;
      await write(start(status, 'Error', [['Content-Type', 'text/plain']])).then(end, () => {});
    } finally {
      reader?.cancel().catch(() => {});
      if (hasTurn && !this.#turns.length) this.#replies--;
      if (hasTurn) this.#turns.shift()?.();
      this.log(`${status} ${type}, ${size} bytes in ${(performance.now() - began).toFixed(0)} ms`, request ? `${request.method} ${request.url}` : head?.split('\r\n', 1)[0].slice(0, 200));
    }
  };
}

// The guest's TLS is too old for anybody, and ends nowhere here. So all is http: to the guest: what a page says of https: it reads as
// http:, also as scripts write it, and the relay finds out by which of the two a server is reached.
const TEXT = /^(text\/(html|css|javascript|xml)|application\/(javascript|x-javascript|json|ld\+json|xml|(xhtml|rss|atom)\+xml))\b/i;
const SECURE = /https(:(\\?\/){2})/gi, BEGUN = /h(t(t(p(s(:(\\?(\/\\?)?)?)?)?)?)?)?$/i;
const plain = (text) => text.replace(SECURE, 'http$1');
function withoutTls() {
  let kept = '';
  const pass = (part, out) => {
    const text = plain(kept + part);
    kept = part && (BEGUN.exec(text)?.[0] ?? '');
    out.enqueue(encode(text.slice(0, text.length - kept.length)));
  };
  return new TransformStream({ transform: (part, out) => pass(latin1(part), out), flush: (out) => pass('', out) });
}
// The guest keeps its cookies itself, and would not send a secure one by http:.
const asHere = ([name, value]) => [name, name === 'set-cookie' ? value.replace(/; *secure(?=;|$)/gi, '') : plain(value)];

const WHY = { name: 'The server can’t be found.', certificate: 'The server’s certificate isn’t valid.' };
const saying = (why) => new TextEncoder().encode(`<!DOCTYPE html><meta charset="utf-8"><title>Safari</title><meta name="viewport" content="width=device-width"><body style="font: 17px Helvetica; text-align: center; margin: 80px 20px">${WHY[why] ?? 'The server isn’t answering.'}`);

// The first line of a stream, and the stream of the rest.
async function firstLine(stream) {
  const reader = stream.getReader();
  let got = new Uint8Array(), end;
  while ((end = got.indexOf(10)) < 0) {
    const { done, value } = await reader.read();
    if (done) throw new Error('cut short');
    const more = new Uint8Array(got.length + value.length);
    more.set(got);
    more.set(value, got.length);
    got = more;
  }
  const rest = new ReadableStream({
    start: (out) => { if (got.length > end + 1) out.enqueue(got.subarray(end + 1)); },
    async pull(out) {
      const { done, value } = await reader.read();
      if (done) out.close();
      else out.enqueue(value);
    },
    cancel: (why) => reader.cancel(why),
  }, { highWaterMark: 0 });
  return [new TextDecoder().decode(got.subarray(0, end)), rest];
}

// Pictures of a kind that came after the guest, which the visitor's browser knows: as PNG where they are see-through, else as JPEG.
// Moving ones stand still. The guest shows no PNG of more than MOST_PIXELS. Nothing if the browser can't read one either.
const NEWER = /^image\/(webp|avif)\b/i, MOST_PIXELS = 2 << 20;
async function older(bytes, type) {
  const picture = await createImageBitmap(new Blob([bytes], { type })).catch(() => null);
  if (!picture) return null;
  const scale = Math.min(1, Math.sqrt(MOST_PIXELS / (picture.width * picture.height))), width = Math.max(1, Math.floor(picture.width * scale)), height = Math.max(1, Math.floor(picture.height * scale));
  const canvas = new OffscreenCanvas(width, height), context = canvas.getContext('2d', { willReadFrequently: true });
  context.drawImage(picture, 0, 0, width, height);
  picture.close();
  const { data } = context.getImageData(0, 0, width, height);
  let clear = false;
  for (let i = 3; i < data.length && !clear; i += 4) clear = data[i] < 255;
  return canvas.convertToBlob({ type: clear ? 'image/png' : 'image/jpeg', quality: 0.85 });
}

// The site's relay (relay.mjs), which reaches the servers that this page's own fetch may not.
export function byWayOf(relay) {
  const ways = new Map(), MOST_WAYS = 1000;
  return async ({ method, url, headers, body }, signal) => {
    const secure = url.startsWith('https:'), { host } = new URL(url);
    const asked = JSON.stringify({ method, url, headers, by: secure ? 'https:' : ways.get(host) });
    const reply = await fetch(relay, { method: 'POST', body: new Blob([asked, '\n', body]), headers: { 'Content-Type': 'application/octet-stream' }, signal, redirect: 'error', referrerPolicy: 'no-referrer' });
    if (!reply.ok) ways.delete(host);
    if (!reply.ok) return { status: reply.status, headers: [['Content-Type', 'text/html']], body: new Response(saying(await reply.text())).body };
    const [line, rest] = await firstLine(reply.body), said = JSON.parse(line), type = said.headers.find(([name]) => name === 'content-type')?.[1];
    if (ways.size >= MOST_WAYS) ways.clear();
    ways.set(host, said.by);
    const mapHeader = secure ? (h) => h : asHere;
    if (NEWER.test(type) && said.status === 200 && method !== 'HEAD') {
      const bytes = await new Response(rest).bytes(), picture = await older(bytes, type).catch(() => null);
      const kept = said.headers.filter(([name]) => !/^content-(type|length)$/.test(name)).map(mapHeader), as = picture ?? new Blob([bytes], { type });
      return { status: 200, headers: [...kept, ['content-type', as.type], ['content-length', `${as.size}`]], body: as.stream() };
    }
    const rewrite = !secure && TEXT.test(type), shown = said.headers.filter(([name]) => !rewrite || name !== 'content-length').map(mapHeader);
    return { status: said.status, headers: shown, body: rewrite ? rest.pipeThrough(withoutTls()) : rest };
  };
}
