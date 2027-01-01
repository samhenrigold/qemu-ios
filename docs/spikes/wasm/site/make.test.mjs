// node --test make.test.mjs: an emulator that was online, and is neither this one nor beside it, stops make.mjs before it touches anything.
import assert from 'node:assert';
import { spawnSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import test from 'node:test';

test('kept iPods of an emulator that was online are not forgotten', (t) => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'site-make.')), out = path.join(dir, 'out'), build = path.join(dir, 'build');
  t.after(() => fs.rmSync(dir, { recursive: true }));
  for (const made of [path.join(out, 'assets'), build]) fs.mkdirSync(made, { recursive: true });
  fs.writeFileSync(path.join(out, 'assets/index.html'), 'online');
  fs.writeFileSync(path.join(build, 'qemu-system-arm.js'), '');
  fs.writeFileSync(path.join(build, 'qemu-system-arm.wasm'), 'new');
  fs.writeFileSync(path.join(out, 'emulators'), `${createHash('sha256').update('old').digest('hex')}\n`);
  const make = () => spawnSync(process.execPath, [path.join(import.meta.dirname, 'make.mjs'), out, build], { encoding: 'utf8' }), index = () => fs.readFileSync(path.join(out, 'assets/index.html'), 'utf8');
  assert.match(make().stderr, /was online.*takes-NAME\.wasm/);
  assert.equal(index(), 'online');
  fs.writeFileSync(path.join(build, 'takes-old.wasm'), 'old');
  const { status, stderr } = make();
  assert.equal(status, 0, stderr);
  assert.notEqual(index(), 'online');
});
