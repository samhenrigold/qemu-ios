// What the visitor can have from the iPod as files: its photos and notes, and what apps keep in Documents. Read from its disk as
// rescue.mjs reads an old one's, so the guest only has to write out what it holds. Names and contents are the guest's.
import { give } from './controls.mjs';
import { blockReader, filesIn, fits, infoOf, PHOTO, volume, whole } from './rescue.mjs';
import { rowsOf } from './sqlite.mjs';

const MOST = 512 << 20, MOST_FILES = 20000;  // in one download
const EPOCH = 2082844800;  // seconds from 1904, where the disk's times begin, to 1970
const COCOA = 978307200;   // from 1970 to 2001, where those in a database do
const MOST_NOTES = 32 << 20;

// [{ name, files: [[path, file]], of }] of those that have any; OF is missing for an app's.
export async function offers(readBlocks) {
  const now = await volume(readBlocks), found = [];
  const photos = [...await filesIn(now, 'Media/DCIM')].filter(([name]) => PHOTO.test(name));
  if (photos.length) found.push({ name: 'Photos', files: photos, of: 'photos' });
  const notes = await filesIn(now, 'Library/Notes'), written = notes.get('notes.db') ?? notes.get('notes.sqlite');  // the second from iOS 4
  if (written) {
    const files = notesIn(await whole(written, MOST_NOTES));
    if (files.length) found.push({ name: 'Notes', files, of: 'notes' });
  }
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
  return [...found, ...own.sort((a, b) => a.name.localeCompare(b.name))];
}

// A note's text is HTML, one div for each line. It's only ever written to a file.
export const plain = (html) => html.replace(/<(div|p)\b[^<>]*>\s*<br\b[^<>]*>\s*<\/\1>/gi, '\n').replace(/<(div|p|br)\b[^<>]*>/gi, '\n').replace(/<[^<>]*>/g, '')
  .replace(/&(?:#(\d{1,7})|(amp|lt|gt|quot|nbsp));/g, (_, code, name) => (name ? { amp: '&', lt: '<', gt: '>', quot: '"', nbsp: ' ' }[name] : code < 0x110000 ? String.fromCodePoint(code) : ''));
// Each note as a file, by its first line.
export function notesIn(db) {
  const old = rowsOf(db, 'note_bodies'), bodies = old ?? rowsOf(db, 'ZNOTEBODY') ?? [], times = new Map(), deleted = new Set(), names = new Set(), files = [];
  for (const [id, ...note] of rowsOf(db, old ? 'Note' : 'ZNOTE') ?? []) {
    times.set(id, old ? note[5] ?? note[1] : note[13]);
    if (!old && note[4]) deleted.add(id);
  }
  for (const [, ...body] of bodies) {
    const [id, html] = old ? body : [body[3], body[4]];
    if (deleted.has(id) || typeof html !== 'string') continue;
    const text = plain(html), bytes = new TextEncoder().encode(text), first = text.trim().split('\n')[0].replaceAll(/[/:\\\x00-\x1f\x7f]/g, ' ').slice(0, 60).replace(/^\.+/, '').trim() || 'Note';
    let name = first;
    for (let n = 2; names.has(name.toLowerCase()); n++) name = `${first} ${n}`;
    names.add(name.toLowerCase());
    files.push([`${name}.txt`, { size: bytes.length, changed: (Number(times.get(id)) || 0) + COCOA + EPOCH, async *read() { yield bytes; } }]);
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

const TYPES = { png: 'image/png', jpg: 'image/jpeg', jpeg: 'image/jpeg', txt: 'text/plain' };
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

// fetchRun(n) promises a run of the state's own NAND.
export function offerDownloads(guest, nand, fetchRun, pageBytes, log) {
  const panel = Object.assign(document.createElement('div'), { id: 'downloads', popover: 'auto' }), rows = document.createElement('ul');
  const coarse = matchMedia('(pointer: coarse)');
  panel.append(rows);
  document.body.append(panel);
  // Pages that are written later replace the ones here and do not change them.
  const read = async () => {
    await guest.agent('sync');
    return offers(blockReader(new Map(nand.written), fetchRun, pageBytes));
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
