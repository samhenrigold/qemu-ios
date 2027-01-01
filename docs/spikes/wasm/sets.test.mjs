import assert from 'node:assert/strict';
import http from 'node:http';
import test from 'node:test';
import { fetchAtMost, programsIn } from './sets.mjs';

const good = { vertex: 'v', fragment: 'f', blend: true, blendFunc: [1, 771, 1, 771], equation: [32774, 32774], mask: 7, depthTest: false, depthWrite: false, depth: true, shape: 4 };

test('a list keeps its whole lines, whatever else is in it', () => {
  const bad = [{ ...good, vertex: 1 }, { ...good, blendFunc: [1, 2, 3] }, { ...good, equation: 'ab' }, { ...good, depth: 1 }, { ...good, shape: 7 }, { ...good, mask: undefined }, null, 5, []];
  const text = ['{"vertex":"cut', ...bad.map((p) => JSON.stringify(p)), JSON.stringify(good), ''].join('\n');
  assert.deepEqual(programsIn(text), [good]);
  assert.equal(programsIn(`${JSON.stringify(good)}\n`.repeat(2000)).length, 500);
});

test('a file that is missing or goes on for ever is none', async () => {
  const server = http.createServer((req, res) => {
    if (req.url === '/none') return res.writeHead(404).end();
    res.writeHead(200);
    if (req.url === '/some') return res.end('abc');
    const more = () => { while (!res.destroyed && res.write(Buffer.alloc(10000))); };
    res.on('drain', more);
    more();
  });
  await new Promise((ready) => server.listen(0, '127.0.0.1', ready));
  const at = (path) => `http://127.0.0.1:${server.address().port}${path}`;
  assert.equal(await fetchAtMost(at('/none'), 100), undefined);
  assert.equal(await fetchAtMost(at('/endless'), 100000), undefined);
  assert.equal(new TextDecoder().decode(await fetchAtMost(at('/some'), 3)), 'abc');
  server.closeAllConnections();
  server.close();
});
