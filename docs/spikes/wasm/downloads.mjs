// What the visitor can have from the iPod as files: its photos, songs, notes and crash reports, and what apps keep in Documents. Read from its disk as
// rescue.mjs reads an old one's, so the guest only has to write out what it holds. Names and contents are the guest's.
import { give } from './controls.mjs';
import { filesIn, fits, infoOf, PHOTO, whole } from './rescue.mjs';
import { rowsOf } from './sqlite.mjs';
import { NO_ARTIST } from './tags.mjs';

const MOST = 512 << 20, MOST_FILES = 20000;  // in one download
const EPOCH = 2082844800;  // seconds from 1904, where the disk's times begin, to 1970
const COCOA = 978307200;   // from 1970 to 2001, where those in a database do
const MOST_LIST = 32 << 20;  // bytes of a database

// [{ name, files: [[path, file]], of }] of those that have any; OF is missing for an app's. NOW is rescue.mjs's volume.
export async function offers(now) {
  const found = [];
  const photos = [...await filesIn(now, 'Media/DCIM')].filter(([name]) => PHOTO.test(name));
  if (photos.length) found.push({ name: 'Photos', files: photos, of: 'photos' });
  const notes = await filesIn(now, 'Library/Notes'), written = notes.get('notes.db') ?? notes.get('notes.sqlite');  // the second from iOS 4
  if (written) {
    const files = notesIn(await whole(written, MOST_LIST));
    if (files.length) found.push({ name: 'Notes', files, of: 'notes' });
  }
  const songs = await songsOf(now);
  if (songs.length) found.push({ name: 'Songs', files: songs, of: 'songs' });
  const reports = await filesIn(now, 'Library/Logs/CrashReporter');  // 1.0 writes none
  const apps = await now.at('Applications'), own = [];
  for (const container of apps?.folder ? await now.disk.list(apps.id) : []) {
    if (!container.folder) continue;
    const inside = await now.disk.list(container.id), app = inside.find((e) => e.folder && e.name.endsWith('.app')), documents = inside.find((e) => e.folder && e.name === 'Documents');
    if (!app || !documents) continue;
    const files = [];
    for await (const entry of now.disk.below(documents)) files.push(entry);
    if (!files.length) continue;
    const { CFBundleDisplayName: shown } = await infoOf(now.disk, app).catch(() => ({}));
    own.push({ name: typeof shown === 'string' && shown.trim() || app.name.slice(0, -4), files });
  }
  if (reports.size) own.push({ name: 'Crash Reports', files: [...reports] });
  return [...found, ...own.sort((a, b) => a.name.localeCompare(b.name))];
}

// Its function gives a file's name from a text and an extension, no two the same.
function namer() {
  const names = new Set();
  return (text, extension) => {
    const first = text.trim().split('\n')[0].replaceAll(/[/:\\\x00-\x1f\x7f]/g, ' ').slice(0, 60).replace(/^\.+/, '').trim() || 'Untitled';
    let name = first;
    for (let n = 2; names.has(name.toLowerCase()); n++) name = `${first} ${n}`;
    names.add(name.toLowerCase());
    return `${name}.${extension}`;
  };
}

// The songs, by their titles: the files have names of their own. Lists of 3.1 to 4.2, and before that the binary one.
async function songsOf(now) {
  const folder = 'Media/iTunes_Control/iTunes', read = async (path) => {
    const file = await now.at(`${folder}/${path}`);
    return file?.read && whole(file, MOST_LIST);
  };
  const items = await read('iTunes Library.itlp/Library.itdb'), places = await read('iTunes Library.itlp/Locations.itdb'), binary = await read('iTunesDB');
  const songs = items && places ? songsIn(items, places) : binary ? songsInBinary(binary) : [], nameOf = namer(), files = [];
  for (const { title, artist, place } of songs) {
    const file = fits(place) && await now.at(`Media/${place}`), extension = /\.(\w{1,4})$/.exec(place)?.[1];
    if (file?.read && extension) files.push([nameOf(artist && artist !== NO_ARTIST ? `${artist} - ${title}` : title, extension.toLowerCase()), file]);
  }
  return files;
}
const SONG = 1;  // of an item's kinds
// [{ title, artist, place }], the place below Media.
export function songsIn(items, places) {
  const folders = new Map([...rowsOf(places, 'base_location') ?? []].map(([id, , path]) => [id, path])), known = new Map();
  for (const [pid, , , kind, ...item] of rowsOf(items, 'item') ?? []) if (kind === SONG) known.set(pid, { title: `${item[39] ?? ''}`, artist: `${item[40] ?? ''}` });
  return [...rowsOf(places, 'location') ?? []].filter(([, pid, , base, name]) => known.has(pid) && folders.has(base) && name)
    .map(([, pid, , base, name]) => ({ ...known.get(pid), place: `${folders.get(base)}/${name}` }));
}
// The iTunesDB (contrib/it-media's itsong1x.h): chunks with a tag, the length of their head, and their own or how many follow.
export function songsInBinary(db) {
  const view = new DataView(db.buffer, db.byteOffset, db.length), word = (at) => view.getUint32(at, true), tag = (at) => String.fromCharCode(...db.subarray(at, at + 4)), songs = [];
  const size = (at) => {
    const head = word(at + 4), all = word(at + 8);
    if (head < 12 || all < head || at + all > db.length) throw new Error('songs: a chunk outside its list');
    return all;
  };
  for (let set = word(4); tag(0) === 'mhbd' && set < db.length; set += size(set)) {
    if (tag(set) !== 'mhsd' || word(set + 12) !== 1) continue;
    let at = set + word(set + 4);
    const count = word(at + 8);
    at += word(at + 4);
    for (let i = 0; i < count; i++) {
      const end = at + size(at), texts = {};
      for (let m = at + word(at + 4); m < end; m += size(m)) {
        if (word(m + 12) <= 4) texts[word(m + 12)] = new TextDecoder('utf-16le').decode(db.subarray(m + 40, m + Math.min(40 + word(m + 28), size(m))));
      }
      songs.push({ title: texts[1] ?? '', artist: texts[4] ?? '', place: (texts[2] ?? '').split(':').filter(Boolean).join('/') });
      at = end;
    }
  }
  return songs;
}

// A note's text is HTML, one div for each line. It's only ever written to a file.
export const plain = (html) => html.replace(/<(div|p)\b[^<>]*>\s*<br\b[^<>]*>\s*<\/\1>/gi, '\n').replace(/<(div|p|br)\b[^<>]*>/gi, '\n').replace(/<[^<>]*>/g, '')
  .replace(/&(?:#(\d{1,7})|(amp|lt|gt|quot|nbsp));/g, (_, code, name) => (name ? { amp: '&', lt: '<', gt: '>', quot: '"', nbsp: ' ' }[name] : code < 0x110000 ? String.fromCodePoint(code) : ''));
// Each note as a file, by its first line.
export function notesIn(db) {
  const old = rowsOf(db, 'note_bodies'), bodies = old ?? rowsOf(db, 'ZNOTEBODY') ?? [], times = new Map(), deleted = new Set(), nameOf = namer(), files = [];
  for (const [id, ...note] of rowsOf(db, old ? 'Note' : 'ZNOTE') ?? []) {
    times.set(id, old ? note[5] ?? note[1] : note[13]);
    if (!old && note[4]) deleted.add(id);
  }
  for (const [, ...body] of bodies) {
    const [id, html] = old ? body : [body[3], body[4]];
    if (deleted.has(id) || typeof html !== 'string') continue;
    const text = plain(html), bytes = new TextEncoder().encode(text);
    files.push([nameOf(text, 'txt'), { size: bytes.length, changed: (Number(times.get(id)) || 0) + COCOA + EPOCH, async *read() { yield bytes; } }]);
  }
  return files;
}

const CRC = Uint32Array.from({ length: 256 }, (_, n) => {
  for (let i = 0; i < 8; i++) n = n & 1 ? n >>> 1 ^ 0xedb88320 : n >>> 1;
  return n;
});
// A zip of FILES, not compressed: photos and most of what apps keep are already. Those with a path that leads elsewhere stay out.
export async function zip(files) {
  files = files.filter(([path]) => fits(path));
  if (files.length > MOST_FILES || files.reduce((sum, [, file]) => sum + file.size, 0) > MOST) throw new Error('too much for one download');
  const parts = [], list = [];
  let at = 0;
  for (const [path, file] of files) {
    const name = new TextEncoder().encode(path), time = new Date((file.changed - EPOCH) * 1000), content = [];
    let crc = ~0;
    for await (const bytes of file.read()) {
      for (const byte of bytes) crc = CRC[(crc ^ byte) & 255] ^ crc >>> 8;
      content.push(bytes);
    }
    const fields = new DataView(new ArrayBuffer(26));  // what the file's head and its entry in the list have in common
    [20, 0x800, 0, time.getHours() << 11 | time.getMinutes() << 5 | time.getSeconds() >> 1,
      Math.max(0, time.getFullYear() - 1980) << 9 | time.getMonth() + 1 << 5 | time.getDate()].forEach((value, i) => fields.setUint16(2 * i, value, true));
    [~crc, file.size, file.size].forEach((value, i) => fields.setUint32(10 + 4 * i, value, true));
    fields.setUint16(22, name.length, true);
    const entry = new DataView(new ArrayBuffer(14));
    entry.setUint32(10, at, true);
    parts.push('PK\x03\x04', fields.buffer, name, ...content);
    list.push('PK\x01\x02\x14\0', fields.buffer, entry.buffer, name);
    at += 30 + name.length + file.size;
  }
  const listed = new Blob(list), end = new DataView(new ArrayBuffer(18));
  end.setUint16(4, files.length, true);
  end.setUint16(6, files.length, true);
  end.setUint32(8, listed.size, true);
  end.setUint32(12, at, true);
  return new Blob([...parts, listed, 'PK\x05\x06', end.buffer], { type: 'application/zip' });
}

const TYPES = { png: 'image/png', jpg: 'image/jpeg', jpeg: 'image/jpeg', txt: 'text/plain', mp3: 'audio/mpeg', m4a: 'audio/mp4', wav: 'audio/wav' };
async function single(files) {
  const all = [];
  for (const [path, file] of files) {
    const parts = [], name = path.split('/').at(-1);
    for await (const bytes of file.read()) parts.push(bytes);
    all.push(new File(parts, name, { type: TYPES[name.split('.').at(-1).toLowerCase()] }));
  }
  return all;
}
const MOST_SHARED = 50;  // pictures that a phone's share sheet gets at once

// volumeOf(written) promises the volume of the iPod's disk, with what it has WRITTEN.
export function offerDownloads(guest, nand, volumeOf, log) {
  const panel = Object.assign(document.createElement('div'), { id: 'downloads', popover: 'auto' }), rows = document.createElement('ul');
  const coarse = matchMedia('(pointer: coarse)');
  panel.append(rows);
  document.body.append(panel);
  // Pages that are written later replace the ones here and do not change them.
  const read = async () => {
    await guest.agent('sync');
    return offers(await volumeOf(new Map(nand.written)));
  };
  const failed = (e) => {
    log(`page: downloads: ${e.message}`);
    rows.replaceChildren(Object.assign(document.createElement('li'), { textContent: 'Could not be read' }));
  };
  const show = async () => {
    rows.replaceChildren(document.createElement('progress'));
    panel.showPopover();
    const found = await read().catch(read);  // once more, for the guest may have been writing
    rows.replaceChildren(...found.map(({ name, files, of }) => {
      const row = document.createElement('li'), button = Object.assign(document.createElement('button'), { type: 'button', textContent: 'Download' });
      button.setAttribute('aria-label', `Download ${name}`);
      button.onclick = async () => {
        button.disabled = true;
        const alone = of && files.length === 1 || of === 'photos' && coarse.matches && files.length <= MOST_SHARED;
        await give(alone ? await single(files) : [new File([await zip(files)], `${name.replaceAll(/[/:\x00-\x1f]/g, ' ')}.zip`, { type: 'application/zip' })]).catch(failed);
        button.disabled = false;
      };
      row.append(Object.assign(document.createElement('span'), { textContent: name }), button);
      return row;
    }));
    if (!found.length) rows.replaceChildren(Object.assign(document.createElement('li'), { textContent: 'Nothing to download' }));
  };
  panel.addEventListener('toggle', (e) => { if (e.newState === 'closed') rows.replaceChildren(); });
  const item = Object.assign(document.createElement('button'), { type: 'button', textContent: 'Download', onclick: () => show().catch(failed) });
  document.getElementById('files').after(item);
}
