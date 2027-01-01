import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import test from 'node:test';
import { rowsOf } from './sqlite.mjs';

test('a table reads as SQLite itself reads it, and a damaged file ends with an error or with rows', (t) => {
  const work = fs.mkdtempSync(path.join(os.tmpdir(), 'rows.')), db = path.join(work, 'db');
  t.after(() => fs.rmSync(work, { recursive: true, force: true }));
  const rows = JSON.parse(execFileSync('python3', ['-c', `
import json, sqlite3, sys
c = sqlite3.connect(sys.argv[1]); c.execute('pragma page_size=1024'); c.execute('create table t(id integer primary key, a, b text, c)')
lengths = list(range(900, 1100)) + [0, 1, 5000, 70000]   # about where a text no longer fits its page, and far beyond
numbers = [0, 1, -1, 127, -128, 128, -32769, 8388608, -2147483649, 2**40, -2**47, 1.5, -0.25, None]
c.executemany('insert into t values(?, ?, ?, ?)', [(i * 3, numbers[i % len(numbers)], ('ü%d ' % i * n)[:n], 'end') for i, n in enumerate(lengths)]); c.commit()
print(json.dumps(c.execute('select * from t').fetchall()))`, db], { maxBuffer: 1 << 24 }));
  const bytes = new Uint8Array(fs.readFileSync(db));
  assert.deepEqual([...rowsOf(bytes, 't')].map(([id, , ...rest]) => [id, ...rest]), rows);
  assert.equal(rowsOf(bytes, 'none'), null);
  let ended = 0;
  for (let i = 0; i < 400; i++) {
    const bad = bytes.slice(), from = i % 2 ? 0 : Math.floor(Math.random() * (bad.length - 2000));
    for (let k = 0; k < 12; k++) bad[from + Math.floor(Math.random() * 2000)] = Math.random() * 256;
    try {
      for (const row of rowsOf(bad, 't') ?? []) ended += row.length > 0;
    } catch (e) {
      assert.ok(e instanceof RangeError || /^database: /.test(e.message), e.stack);
    }
  }
  assert.ok(ended);
});
