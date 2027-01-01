// node --test worker.test.mjs: what the Worker gives out, refuses and passes on, without Cloudflare's runtime
import assert from 'node:assert/strict';
import test from 'node:test';
import worker from './worker.mjs';

const AT = 'a'.repeat(20), KEY = 'b'.repeat(20), SHA = 'c'.repeat(40);
const site = { packs: ['f.pack'], files: { [KEY]: [0, 5, 3] }, lists: { [AT]: { home: [[0, 8, 2]] } }, homes: { [AT]: { state: 2, nand: 3, packs: ['one.pack', 'two.pack'] } } };
const index = Uint32Array.from([0, 0, 10, 0, 10, 11, 0, 21, 12, 1, 0, 13, 1, 13, 14]);
const env = (asked = []) => ({
  ASSETS: { fetch: async (url) => (url.endsWith('site.json') ? Response.json(site) : url.endsWith(`/x/${AT}.idx`) ? new Response(index) : new Response('', { status: 404 })) },
  PACKS: { get: async (name, { range: { offset, length } }) => { asked.push([name, offset, length]); return { body: new Blob(['x'.repeat(length)]).stream() }; } },
  VISITOR: { limit: async ({ key }) => ({ success: key !== 'busy' }) },
});
const get = (path, headers = {}, method = 'GET', e = env()) => worker.fetch(new Request(`https://live.test${path}`, { method, headers }), e);

test('every piece comes from its place in its pack, and nothing else comes', async () => {
  const asked = [], e = env(asked);
  for (const path of [`/${AT}/state/1`, `/${AT}/nand/0`, `/${AT}/nand/2`, `/${AT}/sets/home.nand.json.0`, `/f/${KEY}/a.wasm`]) {
    const reply = await get(path, {}, 'GET', e);
    assert.equal(reply.status, 200, path);
    assert.equal(reply.headers.get('content-encoding'), 'br');
    assert.match(reply.headers.get('cache-control'), /immutable/);
    assert.equal((await reply.text()).length, Number(reply.headers.get('content-length')));
  }
  assert.deepEqual(asked, [['one.pack', 10, 11], ['one.pack', 21, 12], ['two.pack', 13, 14], ['f.pack', 8, 2], ['f.pack', 5, 3]]);
  assert.equal((await get(`/f/${KEY}/a.wasm`)).headers.get('content-type'), 'application/wasm');
  for (const path of [`/${AT}/state/2`, `/${AT}/nand/3`, `/${AT}/sets/home.nand.json.1`, `/${AT}/sets/${SHA}.nand.json.0`, `/${KEY}/nand/0`, `/f/${AT}/a`, '/f/constructor/a', '/archive/api/admin', '/archive/icon/../x', '/log', '/']) {
    const reply = await get(path);
    assert.equal(reply.status, 404, path);
    assert.equal(reply.headers.get('cache-control'), 'no-store');
  }
  assert.equal((await get('/log', {}, 'POST')).status, 405);
});

const answering = (t, answers) => {
  const asked = [];
  t.mock.method(globalThis, 'fetch', async (url, { headers } = {}) => {
    asked.push([`${url}`, headers?.Range]);
    const answer = answers.shift();
    return answer instanceof Response ? answer : new Response(answer.body ?? null, answer);
  });
  t.mock.timers.enable({ apis: ['setTimeout'] });
  return asked;
};
const to = (Location) => ({ status: 302, headers: { Location } });

test('an app comes from archive.org and from nowhere else, from where the visitor has it on', async (t) => {
  const asked = answering(t, [to('http://archive.org/download/a/b.ipa'), to('https://ia1.us.archive.org/b.ipa'), { status: 206, body: 'cd', headers: { 'Content-Range': 'bytes 2-3/4', 'Set-Cookie': 'x=1' } }]);
  const reply = await get('/archive/api/emulator/ipa/5', { Range: 'bytes=2-', Cookie: 'mine' });
  assert.deepEqual([reply.status, reply.headers.get('content-range'), reply.headers.get('set-cookie'), await reply.text()], [206, 'bytes 2-3/4', null, 'cd']);
  assert.deepEqual(asked, [['https://legacystore.app/ipa/5', undefined], ['https://archive.org/download/a/b.ipa', 'bytes=2-'], ['https://ia1.us.archive.org/b.ipa', 'bytes=2-']]);
  for (const place of ['https://archive.org.evil.test/b', 'https://evil.test/?archive.org', 'https://archive.org:8443/b', 'ftp://archive.org/b']) {
    t.mock.restoreAll();
    t.mock.timers.reset();
    assert.deepEqual([answering(t, [to(place)]), (await get('/archive/api/emulator/ipa/5')).status], [[['https://legacystore.app/ipa/5', undefined]], 502], place);
  }
});

test('what legacystore.app refuses stays refused, and an archive.org with too much to do is asked three times, slowly', async (t) => {
  answering(t, [{ status: 404 }]);
  assert.equal((await get('/archive/api/emulator/ipa/5')).status, 404);
  t.mock.restoreAll();
  t.mock.timers.reset();
  const asked = answering(t, [to('https://archive.org/b'), { status: 503 }, { status: 503 }, { status: 503 }]), reply = get('/archive/api/emulator/ipa/5'), turn = () => new Promise((done) => setImmediate(done));
  for (const [ms, count] of [[1999, 2], [1, 3], [5999, 3], [1, 4]]) {
    for (let i = 0; i < 5; i++) await turn();
    t.mock.timers.tick(ms);
    for (let i = 0; i < 5; i++) await turn();
    assert.equal(asked.length, count);
  }
  assert.deepEqual([(await reply).status, (await reply).headers.get('retry-after')], [503, '60']);
});

test('the list leads back here, and only pictures come as icons', async (t) => {
  answering(t, [new Response('{"icon_url":"https://legacystore.app/icon/1","next_url":"https://legacystore.app/api/emulator/apps?cursor=2"}', { headers: { 'Content-Type': 'application/json', 'Cache-Control': 'public, max-age=300' } }),
    new Response('png', { headers: { 'Content-Type': 'image/png' } }), new Response('<p>', { headers: { 'Content-Type': 'text/html' } })]);
  const list = await get('/archive/api/emulator/apps?device=x');
  assert.deepEqual([await list.text(), list.headers.get('cache-control')], ['{"icon_url":"/archive/icon/1","next_url":"/archive/api/emulator/apps?cursor=2"}', 'public, max-age=300']);
  const icon = `/archive/icon/${'0'.repeat(64)}`, picture = await get(icon);
  assert.deepEqual([picture.status, picture.headers.get('cross-origin-resource-policy')], [200, 'same-origin']);
  assert.equal((await get(icon)).status, 404);
});

test('the network is for this page alone, and not without end', async (t) => {
  const asked = answering(t, []), ask = (headers) => worker.fetch(new Request('https://live.test/net', { method: 'POST', headers, body: '{"method":"GET","url":"http://a.test/","headers":[]}\n' }), env());
  assert.equal((await ask({ 'Sec-Fetch-Site': 'cross-site', 'Sec-Fetch-Dest': 'empty' })).status, 403);
  assert.equal((await ask({ 'CF-Connecting-IP': 'busy', 'Sec-Fetch-Site': 'same-origin', 'Sec-Fetch-Dest': 'empty' })).status, 429);
  assert.deepEqual(asked, []);
});
