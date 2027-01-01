// The site's end of the guest's network (network.mjs): it asks for what the page wants asked, for the site's own page only. It
// keeps and logs nothing: addresses, cookies and what was typed on a page go through it in the clear. They come in a request's
// body and not in its address, which a server in front of this may log.
// A question and its answer are a line of JSON each, { method, url, headers, by } and { status, headers, by }, and then the bytes.
// by: http: or https:, by which the server was reached, for the page's next question.
const MOST_ASKED = 1 << 20, MOST = 32 << 20, WAIT_MS = 30000, TURNS = 3;
const HOP = /^(connection|proxy-.*|keep-alive|te|trailer|transfer-encoding|upgrade|expect|host|content-length|accept-encoding)$/i;
const NO_WAY = /^(ECONNREFUSED|ECONNRESET|EHOSTUNREACH|ENETUNREACH|EPROTO|UND_ERR_CONNECT_TIMEOUT|ERR_SSL_.*|ERR_TLS_.*|CERT_.*|.*_CERT.*|UNABLE_TO_.*)$/;
const CERTIFICATE = /CERT|UNABLE_TO_|ALTNAME/, NO_NAME = /^(ENOTFOUND|EAI_AGAIN)$/;

const withScheme = (url, by) => Object.assign(new URL(url), { protocol: by });
const samePage = (a, b) => withScheme(a, 'http:').href === withScheme(b, 'http:').href;

// A page elsewhere says https: of itself: what the guest says of it as http: has to match.
function asThere(headers, by) {
  const sent = new Headers();
  for (const [name, value] of headers) {
    if (!HOP.test(name)) sent.append(name, by === 'https:' && /^(referer|origin)$/i.test(name) ? value.replace(/^http:/, 'https:') : value);
  }
  return sent;
}

// hosts: { NAME: ORIGIN } are names of this server's own, for tests.
export const relay = ({ hosts = {}, fetch = globalThis.fetch } = {}) => async (request) => {
  const say = (status, text) => new Response(text, { status, headers: { 'Content-Type': 'text/plain', 'Cache-Control': 'no-store' } });
  if (request.method !== 'POST') return say(405, 'POST only');
  if (request.headers.get('sec-fetch-site') !== 'same-origin' || request.headers.get('sec-fetch-dest') !== 'empty') return say(403, 'For this site only');
  if (Number(request.headers.get('content-length')) > MOST_ASKED) return say(413, 'Too large');
  let asked, url, body;
  try {
    const bytes = new Uint8Array(await request.arrayBuffer()), end = bytes.indexOf(10);
    asked = JSON.parse(new TextDecoder().decode(bytes.subarray(0, end)));
    url = new URL(asked.url);
    if (bytes.length > end + 1) body = bytes.subarray(end + 1);
    asThere(asked.headers, '');
  } catch {
    return say(400, 'Not a question');
  }
  const own = Object.hasOwn(hosts, url.hostname) && hosts[url.hostname];
  // Secure first: a server that has both would only send the guest there. What is known not to work is not tried again.
  const ways = own ? ['http:'] : ['https:', 'http:'].filter((by) => !asked.by || by === asked.by);
  const late = AbortSignal.timeout(WAIT_MS), gone = new AbortController(), stop = () => gone.abort();
  request.signal.addEventListener('abort', stop);
  late.addEventListener('abort', stop);
  let reply, by, failed;
  for (let turn = 0; turn < TURNS && ways.length; turn++) {
    by = ways.shift();
    try {
      const href = own ? own + url.pathname + url.search : withScheme(url, by).href;
      reply = await fetch(href, { method: asked.method, headers: asThere(asked.headers, by), body, redirect: 'manual', signal: gone.signal });
    } catch (e) {
      const code = e.cause?.code ?? e.cause?.errors?.[0]?.code ?? '';
      failed ??= NO_NAME.test(code) ? 'name' : CERTIFICATE.test(code) ? 'certificate' : 'answer';
      if (gone.signal.aborted || !NO_WAY.test(code) || (body && code === 'ECONNRESET')) break;  // it may have come there
      continue;
    }
    // Sent to the same page by the other way: the guest can't tell the two apart.
    const to = reply.status > 299 && reply.status < 400 && URL.parse(reply.headers.get('location'), withScheme(url, by));
    if (!to || to.protocol === by || !/^https?:$/.test(to.protocol) || !samePage(to, url)) break;
    by = to.protocol;
    if (body || turn === TURNS - 1) break;
    await reply.body?.cancel();
    reply = null;
    ways.unshift(by);
  }
  late.removeEventListener('abort', stop);
  if (!reply) return say(502, failed ?? 'answer');

  const headers = [...reply.headers].filter(([name]) => !HOP.test(name) && !/^(set-cookie|content-encoding|strict-transport-security|alt-svc)$/.test(name));
  if (!reply.headers.has('content-encoding') && reply.headers.has('content-length')) headers.push(['content-length', reply.headers.get('content-length')]);
  for (const cookie of reply.headers.getSetCookie()) headers.push(['set-cookie', cookie]);
  let size = 0;
  const { readable, writable } = new TransformStream({
    start: (out) => out.enqueue(new TextEncoder().encode(`${JSON.stringify({ status: reply.status, headers, by })}\n`)),
    transform(part, out) {
      if ((size += part.length) > MOST) out.error(new Error('Too large'));
      else out.enqueue(part);
    },
  });
  (reply.body ?? new Response('').body).pipeTo(writable).catch(() => {});
  // As a page it would be one of this site's, with this site's rights.
  return new Response(readable, { headers: { 'Content-Type': 'application/octet-stream', 'X-Content-Type-Options': 'nosniff', 'Content-Security-Policy': "default-src 'none'; sandbox", 'Cache-Control': 'no-store' } });
};
