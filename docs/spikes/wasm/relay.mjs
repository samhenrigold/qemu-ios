// The site's end of the guest's network (network.mjs): one GET for the site's own page, from a fixed list of places. It never
// connects to an address that the request chose, sends nothing of the visitor's, and follows no redirect out of its places.
const MOST = 8 << 20, MOST_ADDRESS = 2048, WAIT_MS = 20000, REDIRECTS = 4, REST_S = 60;
const NAME = /^(?=.{1,253}$)([a-z0-9]([a-z0-9-]*[a-z0-9])?\.)+[a-z]([a-z0-9-]*[a-z0-9])?$/;  // has a dot, and is no IPv4 address
const PRIVATE = /\.(local|localhost|internal|lan|home|arpa|test|invalid|onion)$/;

// A place turns the guest's address into the one to ask, or into nothing.
// hosts: { NAME: ORIGIN }, each name's server.
export const hosts = (origins) => ({ hostname, pathname, search }) => (Object.hasOwn(origins, hostname) ? { href: origins[hostname] + pathname + search } : null);

// The web as web.archive.org has it from about that day (yyyymmdd). It sends the reader on to the nearest day it has.
const ARCHIVE = 'https://web.archive.org/web/';
export const archive = (day) => ({ hostname, href }) => (PRIVATE.test(hostname) ? null : {
  href: `${ARCHIVE}${day}id_/${href}`,
  original: (to) => (to.startsWith(ARCHIVE) ? /^\d{1,14}id_\/(https?:\/.*)$/.exec(to.slice(ARCHIVE.length))?.[1] : null),
});

const plain = (url) => URL.parse(url)?.href.replace(/^https:/, 'http:').replace(/^(http:\/\/[^/:]+):80\//, '$1/');

// allow(request) -> false: too many. MOST bytes, then the reply breaks off.
export const relay = ({ places, allow = () => true, fetch = globalThis.fetch }) => {
  let restUntil = 0;  // a place that says it is asked too much is left alone for as long as it says, and so are the others
  return async (request) => {
    const say = (status, text) => new Response(text, { status, headers: { 'Content-Type': 'text/plain', 'Cache-Control': 'no-store', 'Cross-Origin-Resource-Policy': 'same-origin' } });
    if (request.method !== 'GET') return say(405, 'GET only');
    if (request.headers.get('sec-fetch-site') !== 'same-origin' || request.headers.get('sec-fetch-dest') !== 'empty') return say(403, 'For this site only');
    const asked = new URL(request.url).searchParams.get('url') ?? '', url = asked.length <= MOST_ADDRESS && URL.parse(asked);
    if (!url || url.protocol !== 'http:' || url.port || url.username || url.password || !NAME.test(url.hostname)) return say(400, 'Not an address');
    const place = places.map((find) => find(url)).find(Boolean);
    if (!place) return say(403, 'Not available');
    if (Date.now() < restUntil || !await allow(request)) return say(429, 'Too many requests');

    const signal = AbortSignal.any([request.signal, AbortSignal.timeout(WAIT_MS)]);
    let { href } = place, reply, location = null;
    try {
      for (let n = 0; ; n++) {
        reply = await fetch(href, { redirect: 'manual', signal, headers: { 'User-Agent': 'LegacyStore/1.0', Accept: '*/*' } });
        location = reply.status >= 300 && reply.status < 400 ? reply.headers.get('location') : null;
        if (location === null || !place.original) break;
        const next = URL.parse(location, href)?.href ?? '', original = place.original(next);
        if (!original) return say(502, 'Sent elsewhere');
        location = plain(original);
        if (location !== plain(url.href)) break;
        if (n === REDIRECTS) return say(502, 'Sent in circles');
        await reply.body?.cancel();
        href = next;
        location = null;
      }
    } catch {
      return say(502, 'Not reached');
    }
    if (reply.status === 429 || reply.status === 503) restUntil = Date.now() + 1000 * (Number(reply.headers.get('retry-after')) || REST_S);
    if (Number(reply.headers.get('content-length')) > MOST) return say(502, 'Too large');
    let size = 0;
    const counted = reply.body?.pipeThrough(new TransformStream({
      transform(part, out) {
        if ((size += part.length) > MOST) out.error(new Error('Too large'));
        else out.enqueue(part);
      },
    }));
    return new Response(counted, {
      headers: {
        // As a page it would be one of this site's, with this site's rights.
        'Content-Type': 'application/octet-stream', 'X-Content-Type-Options': 'nosniff', 'Content-Security-Policy': "default-src 'none'; sandbox", 'Content-Disposition': 'attachment',
        'Cross-Origin-Resource-Policy': 'same-origin', 'Cache-Control': reply.status === 200 ? 'private, max-age=3600' : 'no-store',
        'X-Net-Status': `${reply.status}`, 'X-Net-Type': reply.headers.get('content-type') ?? '', ...(location && { 'X-Net-Location': location }),
      },
    });
  };
};

// So many a second and so many at once for each key. shortcut: counts in one process, use the host's own limiter on a site with many
export function bucket(perSecond, most, now = () => performance.now() / 1000) {
  const left = new Map();
  return (key) => {
    const t = now(), was = left.get(key) ?? { n: most, t }, n = Math.min(most, was.n + (t - was.t) * perSecond);
    left.delete(key);
    if (left.size > 10000) left.delete(left.keys().next().value);
    left.set(key, { n: n >= 1 ? n - 1 : n, t });
    return n >= 1;
  };
}
