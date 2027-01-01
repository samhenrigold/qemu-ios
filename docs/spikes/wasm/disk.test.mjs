import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import crypto from 'node:crypto';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import test from 'node:test';
import { openDisk } from './disk.mjs';

const mac = process.platform === 'darwin', work = mac && fs.mkdtempSync(path.join(os.tmpdir(), 'disk.'));
const sum = (bytes) => crypto.createHash('sha1').update(bytes).digest('hex'), random = (n) => crypto.randomBytes(n);
const readAll = async (file) => {
  const parts = [];
  for await (const bytes of file.read()) parts.push(Buffer.from(bytes));
  return Buffer.concat(parts);
};
const over = (image) => openDisk(async (first, count) => new Uint8Array(image.subarray(first * 4096, (first + count) * 4096)));

// A volume as macOS makes it: like the iPod's, with blocks of 4 KB, no journal, and names that differ by their case.
function volume(fill) {
  const image = path.join(work, 'disk.dmg'), at = path.join(work, 'at');
  fs.rmSync(image, { force: true });
  execFileSync('hdiutil', ['create', '-quiet', '-size', '60m', '-layout', 'NONE', '-fs', 'Case-sensitive HFS+', '-volname', 'test', '-type', 'UDIF', image]);
  execFileSync('hdiutil', ['attach', '-quiet', '-nobrowse', '-noautofsck', '-mountpoint', at, image]);
  try {
    fill(at);
  } finally {
    execFileSync('hdiutil', ['detach', '-quiet', '-force', at]);
  }
  return fs.readFileSync(image);
}

test('files of a volume, also one in many pieces; a deleted one is not there', { skip: !mac && 'needs hdiutil' }, async () => {
  const wanted = new Map(), put = (at, name, bytes) => {
    fs.mkdirSync(path.dirname(path.join(at, name)), { recursive: true });
    fs.writeFileSync(path.join(at, name), bytes);
    wanted.set(name, sum(bytes));
  };
  const image = volume((at) => {
    put(at, 'Documents/empty', random(0));
    put(at, 'Documents/a name with ü and 日本', random(5000));
    put(at, 'Documents/exactly', random(8192));
    for (let i = 0; i < 400; i++) put(at, `many/${i}`, random(10 + i));
    fs.writeFileSync(path.join(at, 'deleted'), random(9000));
    fs.rmSync(path.join(at, 'deleted'));
    fs.symlinkSync('/etc/passwd', path.join(at, 'Documents/link'));
    // Nearly full, then every second small file goes, and what comes next has only the gaps between them.
    fs.mkdirSync(path.join(at, 'filler'));
    let n = 0;
    try {
      for (;; n++) fs.writeFileSync(path.join(at, `filler/${n}`), Buffer.alloc(4096, n));
    } catch {}
    execFileSync('sync');
    for (let i = 0; i < n; i += 2) fs.rmSync(path.join(at, `filler/${i}`));
    execFileSync('sync');
    put(at, 'Documents/in pieces', random(1500000));
  });
  const disk = await over(image), found = new Map();
  for await (const [name, file] of disk.below(await disk.at('Documents'))) found.set(`Documents/${name}`, file);
  for await (const [name, file] of disk.below(await disk.at('many'))) found.set(`many/${name}`, file);
  assert.deepEqual([...found.keys()].map((n) => n.normalize()).sort(), [...wanted.keys()].map((n) => n.normalize()).sort());
  for (const [name, file] of found) assert.equal(sum(await readAll(file)), [...wanted].find(([n]) => n.normalize() === name.normalize())[1], name);
  assert.equal(await disk.at('deleted'), null);
  const name = Buffer.from('in pieces', 'utf16le').swap16(), record = (() => { for (let at = image.indexOf(name); at > 0; at = image.indexOf(name, at + 1)) { const data = at - 6 + image.readUInt16BE(at - 8); if (image.readUInt16BE(data) === 2) return data; } })();
  assert.ok(Array.from({ length: 8 }, (_, i) => image.readUInt32BE(record + 88 + 20 + 8 * i)).reduce((a, b) => a + b) < image.readUInt32BE(record + 88 + 12), 'more than eight pieces');
  assert.equal(await disk.at('Documents/empty/below'), null);
  fs.writeFileSync(path.join(work, 'image'), image);
});

test('a damaged volume ends with an error or with files, never without an end', { skip: !mac && 'needs hdiutil' }, async () => {
  const good = fs.readFileSync(path.join(work, 'image')), head = good.subarray(1024);
  const places = [[1024, 512]];  // the volume's header, and its trees, where the numbers are
  for (const at of [192, 272]) for (let i = 0; i < 2; i++) places.push([head.readUInt32BE(at + 16 + 8 * i) * 4096, Math.min(head.readUInt32BE(at + 20 + 8 * i), 24) * 4096]);
  let errors = 0, whole = 0;
  for (let round = 0; round < 400; round++) {
    const image = Buffer.from(good);
    for (let i = 0; i < 1 + round % 40; i++) {
      const [at, size] = places[crypto.randomInt(places.length)];
      if (size) image[at + crypto.randomInt(size)] = [0, 255, crypto.randomInt(256)][crypto.randomInt(3)];
    }
    let blocks = 0;
    try {
      const disk = await openDisk(async (first, count) => {
        assert.ok((blocks += count) < 200000, 'it reads on and on');
        return new Uint8Array(image.subarray(first * 4096, (first + count) * 4096));
      }), from = await disk.at('Documents');
      if (from) for await (const [, file] of disk.below(from)) for await (const bytes of file.read()) assert.ok(bytes.length <= 1 << 20);
      whole++;
    } catch (e) {
      if (e.code === 'ERR_ASSERTION') throw e;
      errors++;
    }
  }
  assert.ok(errors > 20 && whole > 20, `${errors} errors, ${whole} whole`);
});
if (mac) test.after(() => fs.rmSync(work, { recursive: true, force: true }));
