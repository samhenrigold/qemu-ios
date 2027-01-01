// The site's end of the guest's network (network.mjs): it asks for what the page wants asked, for the site's own page only. It
// keeps and logs nothing: addresses, cookies and what was typed on a page go through it in the clear. They come in a request's
// body and not in its address, which a server in front of this may log.
// A question and its answer are a line of JSON each, { method, url, headers, by } and { status, headers, by }, and then the bytes.
// by: http: or https:, by which the server was reached, for the page's next question.

const MOST_ASKED = 1 << 20, MOST = 32 << 20, WAIT_MS = 30000, TURNS = 3;
const HOP = /^(connection|proxy-.*|keep-alive|te|trailer|transfer-encoding|upgrade|expect|host|content-length|accept-encoding)$/i;
const NO_WAY = /^(ECONNREFUSED|ECONNRESET|EHOSTUNREACH|ENETUNREACH|EPROTO|ETIMEDOUT|ERR_SSL_.*|ERR_TLS_.*|CERT_.*|.*_CERT.*|UNABLE_TO_.*)$/;
const NAME = /^[!#$%&'*+.^`|~\w-]+$/, VALUE = /^[\t\x20-\x7e\x80-\xff]*$/;
const CERTIFICATE = /CERT|UNABLE_TO_|ALTNAME/, NO_NAME = /^(ENOTFOUND|EAI_AGAIN)$/;

const withScheme = (url, by) => Object.assign(new URL(url), { protocol: by });
const samePage = (a, b) => withScheme(a, 'http:').href === withScheme(b, 'http:').href;

// A page elsewhere says https: of itself: what the guest says of it as http: has to match.
const asThere = (headers, by) => headers.filter(([name]) => !HOP.test(name))
  .map(([name, value]) => [name, by === 'https:' && /^(referer|origin)$/i.test(name) ? value.replace(/^http:/, 'https:') : value]);

// reach(href, { method, headers, body, signal }) asks a server, and follows nothing: ask.mjs has Node's, site/worker.mjs a Worker's.
// It promises { status, headers: [[name, value], ...], body }, unpacked, or fails with an error that has Node's code.
// pass(head, body) promises the two as one stream, and ends it at MOST bytes of body if it can.
// hosts: { NAME: ORIGIN } are names of this server's own, for tests.
function counted(head, body) {
  let size = 0;
  const { readable, writable } = new TransformStream({
    start: (out) => out.enqueue(head),
    transform(part, out) {
      if ((size += part.length) > MOST) out.error(new Error('Too large'));
      else out.enqueue(part);
    },
  });
  body.pipeTo(writable).catch(() => {});
  return readable;
}
export const relay = ({ reach, pass = counted, hosts = {} }) => async (request) => {
  const say = (status, text) => new Response(text, { status, headers: { 'Content-Type': 'text/plain', 'Cache-Control': 'no-store' } });
  if (request.method !== 'POST') return say(405, 'POST only');
  if (request.headers.get('sec-fetch-site') !== 'same-origin' || request.headers.get('sec-fetch-dest') !== 'empty') return say(403, 'For this site only');
  if (Number(request.headers.get('content-length')) > MOST_ASKED) return say(413, 'Too large');
  let asked, url, body;
  try {
    const bytes = new Uint8Array(await request.arrayBuffer()), end = bytes.indexOf(10);
    if (bytes.length > MOST_ASKED) return say(413, 'Too large');
    asked = JSON.parse(new TextDecoder().decode(bytes.subarray(0, end)));
    url = new URL(asked.url);
    if (bytes.length > end + 1) body = bytes.subarray(end + 1);
    if (!asked.headers.every(([name, value]) => NAME.test(name) && VALUE.test(value))) throw new Error('not a header');
  } catch {
    return say(400, 'Not a question');
  }
  const own = Object.hasOwn(hosts, url.hostname) && hosts[url.hostname];
  // Secure first: a server that has both would only send the guest there. What is known not to work is not tried again.
  const left = own ? ['http:'] : ['https:', 'http:'].filter((by) => !asked.by || by === asked.by);
  const late = AbortSignal.timeout(WAIT_MS), gone = new AbortController(), stop = () => gone.abort();
  request.signal.addEventListener('abort', stop);
  late.addEventListener('abort', stop);
  let reply, by, failed;
  for (let turn = 0; turn < TURNS && left.length; turn++) {
    by = left.shift();
    try {
      const href = own ? own + url.pathname + url.search : withScheme(url, by).href;
      reply = await reach(href, { method: asked.method, headers: asThere(asked.headers, by), body, signal: gone.signal });
    } catch (e) {
      const code = e.code ?? e.errors?.[0]?.code ?? '';
      failed ??= NO_NAME.test(code) ? 'name' : CERTIFICATE.test(code) ? 'certificate' : 'answer';
      if (gone.signal.aborted || !NO_WAY.test(code) || (body && code === 'ECONNRESET')) break;  // it may have come there
      continue;
    }
    // Sent to the same page by the other way: the guest can't tell the two apart.
    const to = reply.status > 299 && reply.status < 400 && URL.parse(reply.headers.find(([name]) => name === 'location')?.[1], withScheme(url, by));
    if (!to || to.protocol === by || !/^https?:$/.test(to.protocol) || !samePage(to, url)) break;
    by = to.protocol;
    if (body || turn === TURNS - 1) break;
    await reply.body?.cancel();
    reply = null;
    left.unshift(by);
  }
  late.removeEventListener('abort', stop);
  if (!reply) return say(502, failed ?? 'answer');

  const headers = reply.headers.filter(([name]) => name === 'content-length' || (!HOP.test(name) && !/^(strict-transport-security|alt-svc)$/.test(name)));
  if (Number(headers.find(([name]) => name === 'content-length')?.[1]) > MOST) {
    await reply.body?.cancel();
    return say(502, 'answer');
  }
  const head = new TextEncoder().encode(`${JSON.stringify({ status: reply.status, headers, by })}\n`);
  // As a page it would be one of this site's, with this site's rights.
  return new Response(pass(head, reply.body), { headers: { 'Content-Type': 'application/octet-stream', 'X-Content-Type-Options': 'nosniff', 'Content-Security-Policy': "default-src 'none'; sandbox", 'Cache-Control': 'no-store' } });
};
