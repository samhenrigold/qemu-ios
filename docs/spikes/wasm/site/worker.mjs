// What the page's site answers itself; what make.mjs has put into made/assets is served before this is asked, and is free.
// Storage, saved states and all else that is large lies packed in the bucket, piece after piece in few objects.
import { relay } from '../relay.mjs';

const ARCHIVE = 'https://legacystore.app';
const ALWAYS = { 'Cross-Origin-Resource-Policy': 'same-origin', 'X-Content-Type-Options': 'nosniff', 'X-Robots-Tag': 'noindex' };
const FOR_EVER = 'public, max-age=31536000, immutable';
const WAITS_MS = [2000, 6000];  // before archive.org is asked again, when it has too much to do
const HOPS = 5;

const say = (status, text, headers = {}) => new Response(text, { status, headers: { ...ALWAYS, 'Content-Type': 'text/plain', 'Cache-Control': 'no-store', ...headers } });
const none = () => say(404, 'Not found');

// The indexes that make.mjs writes, which are this version's own static files: read once for as long as this copy of the Worker lives.
const read = new Map();
function asset(env, name, as) {
  if (!read.has(name)) {
    read.set(name, env.ASSETS.fetch(`https://site${name}`).then((reply) => (reply.ok ? reply[as]() : Promise.reject(new Error(`${name}: ${reply.status}`)))).catch((e) => {
      read.delete(name);
      throw e;
    }));
  }
  return read.get(name);
}

// shortcut: each piece is read from the bucket every time, some 40 ms more than a static file, turn on Workers Cache (wrangler 4.69) if it is slow elsewhere
async function piece(env, pack, offset, length, type = 'application/octet-stream') {
  const object = await env.PACKS.get(pack, { range: { offset, length } });
  if (!object) return say(503, 'Not there yet');
  return new Response(object.body, { encodeBody: 'manual', headers: { ...ALWAYS, 'Content-Type': type, 'Content-Encoding': 'br', 'Content-Length': length, 'Cache-Control': FOR_EVER } });
}
async function stored(env, { at, state, run, list, part, key, name }) {
  const site = await asset(env, '/x/site.json', 'json'), ofSite = (found) => (found ? piece(env, site.packs[found[0]], found[1], found[2], name?.endsWith('.wasm') ? 'application/wasm' : undefined) : none());
  if (key) return ofSite(Object.hasOwn(site.files, key) && site.files[key]);
  if (list) return ofSite(Object.hasOwn(site.lists, at) && Object.hasOwn(site.lists[at], list) && site.lists[at][list][part]);
  const home = Object.hasOwn(site.homes, at) && site.homes[at];
  if (!home || (state ? state >= home.state : run >= home.nand)) return none();
  const places = new Uint32Array(await asset(env, `/x/${at}.idx`, 'arrayBuffer')), n = 3 * (state ? Number(state) : home.state + Number(run));
  return piece(env, home.packs[places[n]], places[n + 1], places[n + 2]);
}

// legacystore.app's list, and its icons, which most caches still have without the header that this page needs.
async function archive(path, search) {
  const icon = path.startsWith('/icon/');
  const reply = await fetch(ARCHIVE + path + search, icon ? { cf: { cacheEverything: true, cacheTtlByStatus: { '200-299': 31536000, '404': 300 } } } : {});
  const headers = { ...ALWAYS, 'Content-Type': reply.headers.get('Content-Type') ?? 'application/octet-stream' };
  if (!icon) return new Response((await reply.text()).replaceAll(ARCHIVE, '/archive'), { status: reply.status, headers: { ...headers, 'Cache-Control': reply.headers.get('Cache-Control') ?? 'no-store' } });
  if (!reply.ok || !headers['Content-Type'].startsWith('image/')) return none();
  return new Response(reply.body, { headers: { ...headers, 'Cache-Control': FOR_EVER } });
}

// An app's file. legacystore.app says where it is, or refuses; what archive.org sends passes through as it comes.
async function download(id, range) {
  const headers = /^bytes=\d+-\d*$/.test(range ?? '') ? { Range: range } : {};
  let at = new URL(`${ARCHIVE}/ipa/${id}`);
  for (let hop = 0, waited = 0; hop < HOPS;) {
    const reply = await fetch(at, { headers: at.origin === ARCHIVE ? {} : headers, redirect: 'manual' });
    if ([429, 503].includes(reply.status) && waited < WAITS_MS.length) {
      await reply.body?.cancel();
      await new Promise((done) => setTimeout(done, WAITS_MS[waited++]));
      continue;
    }
    if (reply.status >= 300 && reply.status < 400 && reply.headers.has('Location')) {
      await reply.body?.cancel();
      at = new URL(reply.headers.get('Location'), at);
      if (at.protocol === 'http:') at.protocol = 'https:';
      if (!/(^|\.)archive\.org$/.test(at.hostname) || at.protocol !== 'https:' || at.port) return say(502, 'Not at archive.org');
      hop++;
      continue;
    }
    if (at.origin === ARCHIVE || ![200, 206, 416].includes(reply.status)) {
      await reply.body?.cancel();
      return reply.status === 404 ? none() : say([429, 503].includes(reply.status) ? 503 : 502, 'archive.org did not send the file', { 'Retry-After': '60' });
    }
    const passed = Object.fromEntries(['Content-Length', 'Content-Range', 'Accept-Ranges', 'ETag', 'Last-Modified'].flatMap((name) => (reply.headers.has(name) ? [[name, reply.headers.get(name)]] : [])));
    return new Response(reply.body, { status: reply.status, headers: { ...ALWAYS, ...passed, 'Content-Type': 'application/octet-stream', 'Cache-Control': 'no-store' } });
  }
  return say(502, 'Sent on too often');
}

// How relay.mjs reaches a server from here. What a fetch() here could not reach comes as a page of Cloudflare's with one of these numbers.
const FAILED = { 521: 'ECONNREFUSED', 522: 'ETIMEDOUT', 523: 'EHOSTUNREACH', 525: 'ERR_SSL_HANDSHAKE', 526: 'CERT_INVALID', 530: 'ENOTFOUND' };
async function reach(href, { method, headers, body, signal }) {
  const refused = (code) => Object.assign(new Error(code), { code });
  let reply;
  try {
    reply = await fetch(href, { method, headers, body, signal, redirect: 'manual' });
  } catch (e) {
    if (signal.aborted) throw e;
    throw refused(/certificate/i.test(e.message) ? 'CERT_INVALID' : /DNS|resolve/i.test(e.message) ? 'ENOTFOUND' : 'ECONNREFUSED');
  }
  if (FAILED[reply.status] && reply.headers.get('Server') === 'cloudflare') {
    await reply.body?.cancel();
    throw refused(FAILED[reply.status]);
  }
  // The body comes unpacked.
  const packed = reply.headers.has('Content-Encoding');
  const fields = [...reply.headers].filter(([name]) => name !== 'set-cookie' && !(packed && /^content-(encoding|length)$/.test(name)));
  return { status: reply.status, headers: [...fields, ...reply.headers.getSetCookie().map((value) => ['set-cookie', value])], body: reply.body ?? new Blob([]).stream() };
}
// In the runtime's own hands: to count the bytes here took twice the CPU time.
// shortcut: a reply that doesn't say how long it is ends only with the page's ten minutes, count here if that is ever used against us
function pass(head, body) {
  const { readable, writable } = new IdentityTransformStream(), first = writable.getWriter();
  first.write(head).then(() => {
    first.releaseLock();
    return body.pipeTo(writable);
  }).catch(() => {});
  return readable;
}
const ask = relay({ reach, pass });

const NAMES = [
  [/^\/f\/([0-9a-f]{20})\/([\w.-]+)$/, (env, [key, name]) => stored(env, { key, name })],
  [/^\/([0-9a-f]{20})\/state\/(\d{1,4})$/, (env, [at, state]) => stored(env, { at, state })],
  [/^\/([0-9a-f]{20})\/nand\/(\d{1,6})$/, (env, [at, run]) => stored(env, { at, run })],
  [/^\/([0-9a-f]{20})\/sets\/([0-9a-f]{40}|common|home)\.nand\.json\.(\d{1,3})$/, (env, [at, list, part]) => stored(env, { at, list, part })],
  [/^\/archive(\/api\/emulator\/apps|\/api\/v1\/genres|\/api\/v1\/apps\/\w+\/versions|\/icon\/[0-9a-f]{64})$/, (env, [path], { url }) => archive(path, new URL(url).search)],
  [/^\/archive\/api\/emulator\/ipa\/(\d{1,12})$/, (env, [id], { headers }) => download(id, headers.get('Range'))],
];

export default {
  async fetch(request, env) {
    const { pathname } = new URL(request.url);
    if (pathname === '/net') {
      const { success } = await env.VISITOR.limit({ key: request.headers.get('CF-Connecting-IP') ?? '' });
      return success ? ask(request) : say(429, 'Too many requests', { 'Retry-After': '60' });
    }
    if (request.method !== 'GET') return say(405, 'GET only');
    for (const [name, answer] of NAMES) {
      const found = name.exec(pathname);
      if (found) return answer(env, found.slice(1), request);
    }
    return none();
  },
};
