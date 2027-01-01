import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import test from 'node:test';
import { zip } from './downloads.mjs';

test('others can open the zip, and no name in it leads out of its folder', async (t) => {
  const work = fs.mkdtempSync(path.join(os.tmpdir(), 'zip.')), at = path.join(work, 'a.zip'), big = Buffer.alloc(3e6, 'photo'), changed = 2082844800 + Date.UTC(2010, 1, 2, 12, 30, 20) / 1000;
  t.after(() => fs.rmSync(work, { recursive: true, force: true }));
  const file = (...parts) => ({ size: parts.reduce((sum, p) => sum + p.length, 0), changed, async *read() { for (const p of parts) yield new Uint8Array(p); } });
  fs.writeFileSync(at, Buffer.from(await (await zip([['saves/level 1', file(big.subarray(0, 1e6), big.subarray(1e6))], ['日本.txt', file(Buffer.from('ü'))], ['empty', file()], ['../out', file(Buffer.from('x'))], ['a//b', file()]])).arrayBuffer()));
  const [names, same, time] = JSON.parse(execFileSync('python3', ['-c', `
import json, sys, zipfile
z = zipfile.ZipFile(sys.argv[1]); assert z.testzip() is None
print(json.dumps([z.namelist(), z.read('saves/level 1') == b'photo' * 600000, z.getinfo('empty').date_time]))`, at]));
  assert.deepEqual(names, ['saves/level 1', '日本.txt', 'empty']);
  assert.ok(same);
  assert.equal(new Date(time[0], time[1] - 1, ...time.slice(2)).getTime(), Date.UTC(2010, 1, 2, 12, 30, 20));
});
