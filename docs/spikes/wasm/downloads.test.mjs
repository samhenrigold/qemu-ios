import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import test from 'node:test';
import { notesIn, songsIn, songsInBinary, zip } from './downloads.mjs';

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

test('each note is a file with its text, by its first line', async (t) => {
  const work = fs.mkdtempSync(path.join(os.tmpdir(), 'notes.'));
  t.after(() => fs.rmSync(work, { recursive: true, force: true }));
  const make = (name, sql) => {
    execFileSync('python3', ['-c', 'import sqlite3, sys; c = sqlite3.connect(sys.argv[1]); c.executescript(sys.argv[2])', path.join(work, name), sql]);
    return new Uint8Array(fs.readFileSync(path.join(work, name)));
  };
  const read = async (db) => Promise.all(notesIn(db).map(async ([name, file]) => {
    for await (const bytes of file.read()) return [name, new TextDecoder().decode(bytes), file.changed - 2082844800];
  }));
  // The tables of 3.1.3 and of 4.2.1, and what Notes writes into them.
  const old = make('notes.db', `CREATE TABLE Note (ROWID INTEGER PRIMARY KEY AUTOINCREMENT, creation_date INTEGER, title TEXT, summary TEXT, contains_cjk INTEGER, modification_date INTEGER, author TEXT, content_type INTEGER);
    CREATE TABLE note_bodies (note_id INTEGER, data, UNIQUE(note_id));
    INSERT INTO Note VALUES(1, 100, 'Milk & eggs', '', 0, 200, '', 0), (2, 100, 'Milk & eggs', '', 0, NULL, '', 0), (3, 0, '', '', 0, 0, '', 0);
    INSERT INTO note_bodies VALUES(1, 'Milk &amp; eggs<div>&lt;b&gt;bold&lt;/b&gt; moves</div><div><br></div><div>end</div>'), (2, 'Milk &amp; eggs'), (3, '<div>../a/b:c</div>');`);
  assert.deepEqual(await read(old), [['Milk & eggs.txt', 'Milk & eggs\n<b>bold</b> moves\n\nend', 978307400], ['Milk & eggs 2.txt', 'Milk & eggs', 978307300], ['a b c.txt', '\n../a/b:c', 978307200]]);
  const later = make('notes.sqlite', `CREATE TABLE ZNOTE (Z_PK INTEGER PRIMARY KEY, Z_ENT INTEGER, Z_OPT INTEGER, ZCONTENTTYPE INTEGER, ZDELETEDFLAG INTEGER, ZINTEGERID INTEGER, ZCONTAINSCJK INTEGER, ZEXTERNALSERVERINTID INTEGER, ZEXTERNALFLAGS INTEGER, ZISBOOKKEEPINGENTRY INTEGER, ZSTORE INTEGER, ZBODY INTEGER, ZCREATIONDATE TIMESTAMP, ZMODIFICATIONDATE TIMESTAMP);
    CREATE TABLE ZNOTEBODY (Z_PK INTEGER PRIMARY KEY, Z_ENT INTEGER, Z_OPT INTEGER, ZOWNER INTEGER, ZCONTENT VARCHAR);
    INSERT INTO ZNOTE VALUES(1, 3, 1, 0, 0, 10, 0, -4294967296, 0, 0, 1, 5, 1, 50.5), (2, 3, 1, 0, 1, 11, 0, 0, 0, 0, 1, 6, 1, 2);
    INSERT INTO ZNOTEBODY VALUES(5, 4, 1, 1, 'here'), (6, 4, 1, 2, 'deleted');`);
  assert.deepEqual(await read(later), [['here.txt', 'here', 978307250.5]]);
});

test('each song of both kinds of library has its title and its file', (t) => {
  const work = fs.mkdtempSync(path.join(os.tmpdir(), 'songs.'));
  t.after(() => fs.rmSync(work, { recursive: true, force: true }));
  const make = (name, sql) => {
    execFileSync('python3', ['-c', 'import sqlite3, sys; c = sqlite3.connect(sys.argv[1]); c.executescript(sys.argv[2])', path.join(work, name), sql]);
    return new Uint8Array(fs.readFileSync(path.join(work, name)));
  };
  // The first 44 columns of 3.1.3's and 4.2.1's table, of which the others are only numbered here.
  const items = make('Library.itdb', `CREATE TABLE item (pid INTEGER NOT NULL, c1, media_kind INTEGER, ${Array.from({ length: 39 }, (_, i) => `c${i + 3}`)}, title TEXT, artist TEXT, PRIMARY KEY (pid));
    INSERT INTO item (pid, media_kind, title, artist) VALUES (-3511671162416106459, 1, 'One', 'A'), (1604065805555591466, 1, 'Two', NULL), (3, 2, 'A film', NULL);`);
  const places = make('Locations.itdb', `CREATE TABLE location (item_pid INTEGER NOT NULL, sub_id INTEGER NOT NULL, base_location_id INTEGER, location TEXT, PRIMARY KEY (item_pid, sub_id));
    CREATE TABLE base_location (id INTEGER PRIMARY KEY, path TEXT);
    INSERT INTO location VALUES (1604065805555591466, 0, 1, 'b.mp3'), (-3511671162416106459, 0, 1, 'a.m4a'), (3, 0, 1, 'c.m4v');
    INSERT INTO base_location VALUES (1, 'LightTouch/x');`);
  assert.deepEqual(songsIn(items, places), [{ title: 'Two', artist: '', place: 'LightTouch/x/b.mp3' }, { title: 'One', artist: 'A', place: 'LightTouch/x/a.m4a' }]);

  const made = path.join(work, 'library'), source = path.join(import.meta.dirname, '../../../contrib/it-media/itsong1x.h');
  fs.writeFileSync(`${made}.c`, `#include "${source}"
#include <stdio.h>
int main(void) { struct song s = { "First \u00e9", ":iTunes_Control:Music:F00:LT1.m4a", "AAC audio file", "M4A ", "Someone", NULL, 1, 2, 3, 4 }; size_t n, m;
  uint8_t *a = with_song(NULL, 0, &s, &n), *b; s.title = "Second"; s.location = ":iTunes_Control:Music:F00:LT2.mp3"; b = with_song(a, n, &s, &m); fwrite(b, 1, m, stdout); return 0; }`);
  execFileSync('cc', ['-o', made, `${made}.c`]);
  const library = new Uint8Array(execFileSync(made));
  assert.deepEqual(songsInBinary(library), [{ title: 'First é', artist: 'Someone', place: 'iTunes_Control/Music/F00/LT1.m4a' }, { title: 'Second', artist: 'Someone', place: 'iTunes_Control/Music/F00/LT2.mp3' }]);
  assert.throws(() => songsInBinary(library.subarray(0, 900)));
});
