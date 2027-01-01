import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import crypto from 'node:crypto';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import test from 'node:test';
import { placeOf } from './paged-file.mjs';
import { RUN } from './paged-file.mjs';
import { blockReader, FIRST_BLOCK, hasRows, lostText, PHOTOS, readDisk, SYSTEM } from './rescue.mjs';

const [NOTES] = SYSTEM.keys();

test('the disk lies where the emulator puts it', () => {
  for (const n of [0, 1, 5, 1023, 1024, 2047, 99999, 1835008]) {  // fmss_generated_layout()
    const r = Math.floor(n / 4), block = 2 * Math.floor(r / 256) + 2 + r % 2;
    assert.equal(placeOf(4, n % 4, block * 128 + Math.floor((r % 256) / 2)), FIRST_BLOCK + n);
  }
});

test('a database has rows or it has none', (t) => {
  const work = fs.mkdtempSync(path.join(os.tmpdir(), 'rows.')), db = path.join(work, 'db');
  t.after(() => fs.rmSync(work, { recursive: true, force: true }));
  // Enough tables that the list of them takes several pages, as in the iPod's calendar.
  const make = (sql) => execFileSync('python3', ['-c', `
import sqlite3, sys
c = sqlite3.connect(sys.argv[1], isolation_level=None); c.execute('pragma page_size=2048')
[c.execute('create table if not exists t%d(a, b, c, "a long name to fill the page with %d")' % (i, i)) for i in range(90)]
c.execute('create table if not exists Event(a, b)'); c.execute('insert into t5 values(1, 2, 3, 4)')
${sql}`, db]);
  make('');
  assert.equal(hasRows(fs.readFileSync(db), ['Event']), false);
  assert.equal(hasRows(fs.readFileSync(db), ['t5']), true);
  assert.equal(hasRows(fs.readFileSync(db), ['not there']), true);
  make("c.executemany('insert into Event values(?, ?)', [(i, 'x' * 900) for i in range(50)])");
  const bytes = fs.readFileSync(db);
  assert.equal(hasRows(bytes, ['Event']), true);
  for (let i = 0; i < 300; i++) {  // damaged: an answer, and soon
    const bad = Buffer.from(bytes);
    for (let k = 0; k < 20; k++) bad[Math.floor(Math.random() * bad.length * (k % 2 ? 1 : .05))] = Math.random() * 256;
    assert.equal(typeof hasRows(bad, ['Event']), 'boolean');
  }
});

test('what was saved comes over, nothing that is not whole does, and the rest is named', { skip: process.platform !== 'darwin' && 'needs hdiutil' }, async (t) => {
  const work = fs.mkdtempSync(path.join(os.tmpdir(), 'rescue.')), image = path.join(work, 'disk.dmg'), at = path.join(work, 'at');
  t.after(() => fs.rmSync(work, { recursive: true, force: true }));
  execFileSync('hdiutil', ['create', '-quiet', '-size', '120m', '-layout', 'NONE', '-fs', 'Case-sensitive HFS+', '-volname', 'test', '-type', 'UDIF', image]);
  const attach = () => execFileSync('hdiutil', ['attach', '-quiet', '-nobrowse', '-noautofsck', '-mountpoint', at, image]), detach = () => execFileSync('hdiutil', ['detach', '-quiet', '-force', at]);
  // The saved state's own disk: a photo and contacts that the iPod had from the start.
  const user = path.join(at, 'private/var/mobile'), save = (name, bytes) => {
    fs.mkdirSync(path.dirname(path.join(user, name)), { recursive: true });
    fs.writeFileSync(path.join(user, name), bytes);
  };
  attach();
  try {
    save('Media/DCIM/100APPLE/IMG_0001.JPG', 'from the start');
    save('Library/AddressBook/AddressBook.sqlitedb', 'nobody');
    save('Library/Calendar/Calendar.sqlitedb', 'nothing');
  } finally {
    detach();
  }
  const own = fs.readFileSync(image);
  attach();
  const apps = path.join(at, 'private/var/mobile/Applications'), want = {};
  const app = (id, bundle, files) => {
    fs.mkdirSync(path.join(apps, id, 'The Game.app'), { recursive: true });
    fs.writeFileSync(path.join(apps, id, 'The Game.app/Info.plist'), `<?xml version="1.0"?><plist><dict><key>CFBundleIdentifier</key><string>${bundle}</string></dict></plist>`);
    for (const [name, bytes] of Object.entries(files)) {
      fs.mkdirSync(path.dirname(path.join(apps, id, name)), { recursive: true });
      fs.writeFileSync(path.join(apps, id, name), bytes);
    }
  };
  const bytes = (n) => crypto.randomBytes(n);
  // A database in the middle of a write: its journal is on the disk, and what was written is not committed.
  const db = path.join(work, 'middle.db');
  execFileSync('python3', ['-c', `
import os, sqlite3, sys
c = sqlite3.connect(sys.argv[1], isolation_level=None); c.execute('pragma journal_mode=delete'); c.execute('pragma cache_size=2')
c.execute('create table t(n integer, s text)'); c.executemany('insert into t values(?, ?)', [(i, 'before' * 50) for i in range(500)])
c.execute('begin immediate'); c.execute("update t set s = 'after'"); c.execute('pragma cache_spill=1')
import shutil
shutil.copy(sys.argv[1], sys.argv[1] + '.copy'); shutil.copy(sys.argv[1] + '-journal', sys.argv[1] + '.copy-journal')`, db]);
  try {
    app('A', 'com.a.game', want['com.a.game'] = { 'Documents/save': bytes(5000), 'Documents/deep/er/level 1': bytes(1), 'Library/Preferences/com.a.game.plist': bytes(300), 'Documents/main.db': fs.readFileSync(`${db}.copy`), 'Documents/main.db-journal': fs.readFileSync(`${db}.copy-journal`) });
    fs.writeFileSync(path.join(apps, 'A/Documents/too large'), Buffer.alloc((32 << 20) + 1, 1));
    fs.mkdirSync(path.join(apps, 'A/Library/Caches'), { recursive: true });
    fs.writeFileSync(path.join(apps, 'A/Library/Caches/page'), bytes(100));
    fs.writeFileSync(path.join(apps, 'A/Documents/new\nline'), bytes(10));
    app('B', 'com.b.broken', { 'Documents/whole': bytes(20000), 'Documents/b.db': bytes(9000), 'Documents/b.db-journal': bytes(9000) });
    app('C', '../../evil', { 'Documents/save': bytes(10) });
    fs.mkdirSync(path.join(apps, 'D'));
    app('E', NOTES, { 'Documents/notes': 'not the notes' });
    save('Library/Notes/notes.db', 'the notes');
    save('Library/Preferences/com.apple.weather.plist', 'cities');
    save('Library/Safari/Bookmarks.plist', 'bookmarks');
    save('Library/Preferences/com.apple.mobilesafari.plist', 'deleted ones');
    save('Library/Preferences/com.apple.springboard.plist', 'written by itself');
    save('Media/DCIM/100APPLE/IMG_0002.JPG', 'a new one');
    save('Media/DCIM/100APPLE/.MISC/Info.plist', 'x');
    save('Library/AddressBook/AddressBook.sqlitedb', 'friend');
    fs.utimesSync(path.join(user, 'Library/Calendar/Calendar.sqlitedb'), 1, 1);
  } finally {
    detach();
  }
  // On the chips as the emulator has it: a table in block 2 and the volume from block 3 on, each block with its spare.
  const volume = fs.readFileSync(image), count = volume.length / 4096, table = Buffer.alloc(4096);
  table.writeBigUInt64LE(3n, 32);
  table.writeBigUInt64LE(BigInt(count + 2), 40);
  const pages = new Map(), blank = new Uint8Array(4160), put = (n, block) => {
    const page = new Uint8Array(4160);
    page.set(block);
    pages.set(FIRST_BLOCK + n, page);
  };
  const lay = (from) => {
    pages.clear();
    put(2, table);
    for (let i = 0; i < count; i++) put(3 + i, from.subarray(i * 4096, (i + 1) * 4096));
  };
  const fetchPages = async (n) => Buffer.concat(Array.from({ length: RUN }, (_, i) => pages.get(n * RUN + i) ?? blank));
  const read = async (written = new Map()) => {
    const got = {}, said = [];
    const from = (bytes) => async (first, n) => new Uint8Array(Buffer.concat(Array.from({ length: n }, (_, i) => (first + i === 2 ? table : bytes.subarray((first + i - 3) * 4096, (first + i - 2) * 4096)))));
    const lost = await readDisk(blockReader(written, fetchPages, 4160), from(own), (bundle, name, data) => { (got[bundle] ??= {})[name] = Buffer.from(data); }, (s) => said.push(s));
    return { got, said, lost };
  };
  lay(volume);
  const { got, said, lost } = await read();
  assert.deepEqual(Object.keys(got).sort(), ['com.a.game', NOTES, 'com.apple.mobilesafari', PHOTOS, 'com.apple.springboard', 'com.apple.weather', 'com.b.broken']);
  assert.deepEqual(got[NOTES], { 'Notes/notes.db': Buffer.from('the notes') });
  assert.deepEqual(got['com.apple.mobilesafari'], { 'Bookmarks.plist': Buffer.from('bookmarks'), 'com.apple.mobilesafari.plist': Buffer.from('deleted ones') });
  assert.match(said.at(-1), /Library: AddressBook\/AddressBook.sqlitedb$/);
  assert.deepEqual(got['com.apple.weather'], { 'com.apple.weather.plist': Buffer.from('cities') });
  assert.deepEqual(got[PHOTOS], { '100APPLE/IMG_0002.JPG': Buffer.from('a new one') });
  assert.equal(lostText('iPod', lost), 'Your iPod was updated. Settings and the Home screen start over. Files of The Game and contacts could not be brought over.');
  assert.equal(lostText('iPod', []), 'Your iPod was updated. Settings and the Home screen start over.');
  assert.deepEqual(got['com.a.game'], Object.fromEntries(Object.entries(want['com.a.game']).sort(([, a], [, b]) => a.length - b.length)));
  assert.equal(said.filter((s) => /left out/.test(s)).length, 2);

  // What SQLite makes of the two.
  fs.writeFileSync(path.join(work, 'back.db'), got['com.a.game']['Documents/main.db']);
  fs.writeFileSync(path.join(work, 'back.db-journal'), got['com.a.game']['Documents/main.db-journal']);
  assert.equal(`${execFileSync('python3', ['-c', `
import sqlite3, sys
c = sqlite3.connect(sys.argv[1]); print(c.execute('pragma integrity_check').fetchone()[0], c.execute("select count(*) from t where s like 'before%'").fetchone()[0])`, path.join(work, 'back.db')])}`.trim(), 'ok 500');

  // What the iPod wrote since counts.
  const where = volume.indexOf(got['com.a.game']['Documents/save']) / 4096;
  const { got: later } = await read(new Map([[FIRST_BLOCK + 3 + where, new Uint8Array(4160).fill(7)]]));
  assert.ok(later['com.a.game']['Documents/save'].subarray(0, 4096).every((b) => b === 7));

  // A journal that lies outside the volume takes its database with it.
  const name = Buffer.from('b.db-journal', 'utf16le').swap16();
  for (let at = volume.indexOf(name); at > 0; at = volume.indexOf(name, at + 1)) {
    const data = at - 6 + volume.readUInt16BE(at - 8);
    if (volume.readUInt16BE(data) === 2 && volume.readBigUInt64BE(data + 88) === 9000n) volume.writeUInt32BE(0xfffffff0, data + 88 + 16);
  }
  lay(volume);
  const { got: without } = await read();
  assert.deepEqual(Object.keys(without['com.b.broken']), ['Documents/whole']);
  assert.deepEqual(Object.keys(without['com.a.game']), Object.keys(got['com.a.game']));
});
