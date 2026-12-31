import assert from 'node:assert/strict';
import { createHash, randomBytes } from 'node:crypto';
import http from 'node:http';
import test from 'node:test';
import { download } from './apps.mjs';

const file = randomBytes(300000), sha1 = createHash('sha1').update(file).digest('hex');
let cuts, asked, sent;
const server = http.createServer((req, res) => {
  asked++;
  if (req.url === '/gone') return res.writeHead(404).end();
  const from = req.url === '/ranges' ? Number(/\d+/.exec(req.headers.range ?? '0')[0]) : 0, body = file.subarray(from);
  res.writeHead(from ? 206 : 200, { 'Content-Length': body.length });
  const part = cuts-- > 0 ? body.subarray(0, 200000 - 50000 * asked) : body;
  sent += part.length;
  if (part === body) res.end(body);
  else res.write(part, () => setTimeout(() => res.destroy(), 20));
});
await new Promise((ready) => server.listen(0, '127.0.0.1', ready));
const at = (path, more) => ({ url: `http://127.0.0.1:${server.address().port}${path}`, size: file.length, sha1, ...more });
test.beforeEach(() => { cuts = asked = sent = 0; });
test.after(() => server.close());

for (const [path, bytes] of [['/', 150000 + 100000 + 300000], ['/ranges', 300000]]) {
  test(`a file that breaks off goes on, and the progress does not go back: ${path}`, async () => {
    const shown = [];
    cuts = 2;
    assert.deepEqual(Buffer.from(await (await download(at(path), (part) => shown.push(part), 3, 0)).arrayBuffer()), file);
    assert.deepEqual([asked, sent], [3, bytes]);
    assert.deepEqual(shown, shown.toSorted((a, b) => a - b));
    assert.equal(shown.at(-1), 1);
  });
}

test('one that never comes whole, is missing, or is another file is refused', async () => {
  cuts = 9;
  await assert.rejects(download(at('/'), () => {}, 2, 0));
  assert.equal(asked, 2);
  asked = cuts = 0;
  await assert.rejects(download(at('/gone'), () => {}), /404/);
  assert.equal(asked, 1);
  await assert.rejects(download(at('/', { sha1: '0'.repeat(40) }), () => {}), /not the file/);
  await assert.rejects(download(at('/', { size: 1000 }), () => {}), /not the file/);
});
