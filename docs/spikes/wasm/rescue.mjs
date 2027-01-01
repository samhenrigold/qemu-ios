// What was on a kept iPod that another build made, which this one cannot load: read from its disk, and given to the new one.
// The disk is the one of the saved state it came from, which the server keeps, with what the iPod wrote over it. What apps
// had saved they get when they are back, apps of the system before they first open, and photos are added like the visitor's own.
// The rest the page names, once. It is the iPod touch 2G's alone: the others' storage is not laid out like a disk.
import { openDisk } from './disk.mjs';
import { plist } from './ipa.mjs';
import { digest, findOld, stash, stashed } from './keep.mjs';
import { RUN } from './paged-file.mjs';

const MOST_FILE = 32 << 20, MOST_APP = 64 << 20, MOST_ALL = 256 << 20;  // bytes: larger ones are left out, the largest first
const BLOCK = 4096, HELD = 4096;  // pages that are held
const OWN = ['Documents', 'Library/Preferences'];
export const PHOTOS = 'com.apple.mobileslideshow', PHOTO = /^\d{3}APPLE\/[^./][^/]*\.(jpe?g|png)$/i;  // below Media/DCIM
// The apps of the system that get theirs, before they first open: it_install.c has the same. [words, [folder, what, its place there], ...]
export const SYSTEM = new Map([
  ['com.apple.mobilenotes', ['notes', ['Library/Notes', /./, 'Notes/']]],
  ['com.apple.mobilesafari', ['bookmarks', ['Library/Safari', /^Bookmarks\.plist$/, ''], ['Library/Preferences', /^com\.apple\.mobilesafari\.plist$/, '']]],
  ['com.apple.mobiletimer', ['world clocks', ['Library/Preferences', /^com\.apple\.mobiletimer\.plist$/, '']]],
  ['com.apple.springboard', ['alarms', ['Library/Preferences', /^com\.apple\.springboard\.plist$/, '']]],
  ['com.apple.weather', ['cities', ['Library/Preferences', /^com\.apple\.weather\.plist$/, '']]],
]);
const USER = ['private/var/mobile', 'mobile'];
// [words, folder, what, tables]: a database that the system writes by itself counts if one of its TABLES has a row, for the
// saved states' have none.
const NOT_YET = [
  ['contacts', 'Library/AddressBook', /^AddressBook\.sqlitedb$/, ['ABPerson']],
  ['calendar events', 'Library/Calendar', /^Calendar\.sqlitedb$/, ['Event', 'CalendarItem']],  // the second from iOS 5
  ['bookmarks', 'Library/Safari', /^Bookmarks\.db$/],  // from iOS 4
  ['voice memos', 'Media/Recordings', /\.(m4a|caf)$/i],
  ['songs', 'Media/iTunes_Control/Music', /./],
];

// fmss_generated_layout() (hw/arm/ipod_touch_fmss.c) puts the disk's block N at this place and N, in paged-file.mjs's order.
export const FIRST_BLOCK = 1024;

// fetchPages(n) promises run N, pages of BYTES, the state's own; WRITTEN has those that count instead.
export function blockReader(written, fetchPages, bytes) {
  const held = new Map();
  return async (first, count) => {
    const out = new Uint8Array(count * BLOCK), places = Array.from({ length: count }, (_, i) => FIRST_BLOCK + first + i);
    const runs = new Set(places.filter((p) => !written.has(p) && !held.has(p)).map((p) => p - p % RUN));
    await Promise.all([...runs].map(async (at) => {
      const pages = await fetchPages(at / RUN).catch((e) => { throw Object.assign(e, { line: true }); });
      for (let i = 0; i < RUN; i++) held.set(at + i, pages.subarray(i * bytes, (i + 1) * bytes));
    }));
    places.forEach((p, i) => out.set((written.get(p) ?? held.get(p)).subarray(0, BLOCK), i * BLOCK));
    while (held.size > HELD) held.delete(held.keys().next().value);
    return out;
  };
}

// The volume with the user's files, and their folder: the disk's table of partitions is in its block 2, and says where each begins.
export async function volume(readBlocks) {
  const table = new DataView((await readBlocks(2, 1)).buffer);
  for (let at = 0; at < 8 * 128; at += 128) {
    const first = Number(table.getBigUint64(at + 32, true)), last = Number(table.getBigUint64(at + 40, true));
    if (!(first > 2 && last > first && last < 1 << 24)) continue;
    const disk = await openDisk((n, count) => {
      if (first + n + count > last + 1) throw new Error('disk: outside its partition');
      return readBlocks(first + n, count);
    });
    for (const path of USER) if ((await disk.at(`${path}/Library`))?.folder) return { disk, at: (name) => disk.at(`${path}/${name}`) };
  }
  throw new Error('no user on that disk');
}

export const filesIn = async ({ disk, at }, path) => {
  const folder = await at(path), found = new Map();
  if (folder?.folder) for await (const [name, file] of disk.below(folder)) found.set(name, file);
  return found;
};
// An app's Info.plist, from the folder NAME.app.
export async function infoOf(disk, app) {
  const info = (await disk.list(app.id)).find((e) => e.name === 'Info.plist');
  return info ? plist(await whole(info, 1 << 20)) : {};
}

async function whole(file, most) {
  if (file.size > most) throw new Error(`${file.size} bytes`);
  const bytes = new Uint8Array(file.size);
  let at = 0;
  for await (const part of file.read()) {
    bytes.set(part, at);
    at += part.length;
  }
  return bytes;
}
// A path that leads nowhere else, here and in the guest's installer (contrib/it-install/install-stream.h).
export const fits = (path) => !/[\x00-\x1f\x7f]/.test(path) && path.split('/').every((p) => p && p !== '.' && p !== '..') && new TextEncoder().encode(path).length < 900;

// Whether one of an SQLite database's TABLES has a row. True too for a file that is not as it should be.
export function hasRows(db, tables) {
  const view = new DataView(db.buffer, db.byteOffset, db.length), size = view.getUint16(16) === 1 ? 65536 : view.getUint16(16), names = new TextDecoder();
  let left = 1000;  // pages
  const varint = (at) => {
    let value = 0;
    for (let i = 0; i < 9; i++) {
      const byte = view.getUint8(at++);
      value = value * 128 + (byte & 127);
      if (byte < 128) break;
    }
    return [value, at];
  };
  // each(where its record is) gets the cells of the table whose root is at that page.
  function walk(page, each) {
    if (!left--) throw new Error('database: too many pages');
    const from = (page - 1) * size, head = from + (page === 1 ? 100 : 0), kind = view.getUint8(head), cells = view.getUint16(head + 3);
    if (kind !== 5 && kind !== 13) throw new Error('database: not a table');
    for (let i = 0; i < cells; i++) {
      const cell = from + view.getUint16(head + (kind === 5 ? 12 : 8) + 2 * i);
      if (kind === 5) walk(view.getUint32(cell), each);
      else each(varint(varint(cell)[1])[1]);
    }
    if (kind === 5) walk(view.getUint32(head + 8), each);
  }
  try {
    const roots = [];
    walk(1, (record) => {
      let [length, at] = varint(record), value = record + length;
      const columns = [];
      while (at < record + length && columns.length < 4) {
        let type;
        [type, at] = varint(at);
        const bytes = type > 11 ? Math.floor((type - 12) / 2) : [0, 1, 2, 3, 4, 6, 8, 8, 0, 0, 0, 0][type];
        columns.push(db.subarray(value, value += bytes));
      }
      if (names.decode(columns[0]) === 'table' && tables.includes(names.decode(columns[1]))) roots.push(columns[3].reduce((n, b) => n * 256 + b, 0));
    });
    let rows = 0;
    for (const root of roots) walk(root, () => { rows++; });
    return !roots.length || rows > 0;
  } catch {
    return true;
  }
}

async function same(a, b) {
  if (!b || a.size !== b.size) return false;
  if (a.changed === b.changed) return true;
  const [one, other] = [await whole(a, MOST_FILE), await whole(b, MOST_FILE)];
  return one.every((byte, i) => byte === other[i]);
}

// each(bundle, path, bytes) gets every file that reads whole of the disk's apps, and of its notes and photos those that are
// not on the state's own disk, readBase(). It promises what does not come over, in words.
export async function readDisk(readBlocks, readBase, each, log) {
  const now = await volume(readBlocks), base = await volume(readBase), lost = new Set();
  let all = 0;
  async function take(bundle, found, what) {
    const given = [], left = new Set();
    let sum = 0;
    for (const [path, file] of found.sort(([, a], [, b]) => a.size - b.size)) {
      try {
        if (!fits(path)) throw new Error('its name');
        const bytes = await whole(file, Math.min(MOST_FILE, MOST_APP - sum, MOST_ALL - all - sum));
        sum += bytes.length;
        given.push([path, bytes]);
      } catch (e) {
        if (e.line) throw e;
        left.add(path);
        lost.add(what);
        log(`page: ${bundle}: left out ${path}: ${e.message}`);
      }
    }
    // A database that was being written is whole only together with its journal.
    const pair = (path) => (path.endsWith('-journal') ? path.slice(0, -8) : `${path}-journal`);
    const ok = given.filter(([path]) => !left.has(pair(path)));
    for (const [path, bytes] of ok) await each(bundle, path, bytes);
    all += sum;
    log(`page: ${bundle}: ${ok.length} files of its own, ${(sum / 1e6).toFixed(1)} MB`);
  }
  // What a damaged part of the disk says ends with that part; the line to the server ends it all, for another time.
  const part = async (what, read) => {
    try {
      await read();
    } catch (e) {
      if (e.line) throw e;
      lost.add(e.what ?? what);
      log(`page: ${e.what ?? what}: ${e.message}`);
    }
  };
  async function added(path, is = /./) {
    const before = await filesIn(base, path), found = [];
    for (const [name, file] of await filesIn(now, path)) if (is.test(name) && !await same(file, before.get(name))) found.push([name, file]);
    return found;
  }

  for (const [bundle, [what, ...places]] of SYSTEM) {
    await part(what, async () => {
      const found = [];
      let isNew = false;
      for (const [path, is, at] of places) {
        isNew ||= (await added(path, is)).length > 0;
        for (const [name, file] of await filesIn(now, path)) if (is.test(name)) found.push([at + name, file]);
      }
      if (isNew) await take(bundle, found, what);
    });
  }
  let containers = [];
  await part('what apps had saved', async () => {
    const folder = await now.at('Applications');
    if (folder?.folder) containers = (await now.disk.list(folder.id)).filter((e) => e.folder);
  });
  for (const container of containers) {
    await part('files of an app', async () => {
      const app = (await now.disk.list(container.id)).find((e) => e.folder && e.name.endsWith('.app'));
      if (!app) return;
      const what = `files of ${app.name.slice(0, -4)}`;
      const { CFBundleIdentifier: bundle } = await infoOf(now.disk, app);
      if (!/^[\w.-]{1,200}$/.test(bundle ?? '') || bundle === PHOTOS || SYSTEM.has(bundle)) throw Object.assign(new Error('its bundle identifier'), { what });
      const found = [];
      for (const own of OWN) {
        let at = container;
        for (const name of own.split('/')) at &&= (await now.disk.list(at.id)).find((e) => e.folder && e.name === name);
        if (at) for await (const [name, file] of now.disk.below(at)) found.push([`${own}/${name}`, file]);
      }
      await take(bundle, found, what);
    });
  }
  await part('photos', async () => {
    const found = (await added('Media/DCIM', /^\d{3}APPLE\/[^./][^/]*$/)).filter(([name]) => !/\.THM$/i.test(name)), is = ([name]) => PHOTO.test(name);
    if (!found.every(is)) lost.add('videos');
    if (found.some(is)) await take(PHOTOS, found.filter(is), 'photos');
  });
  for (const [what, path, is, tables] of NOT_YET) {
    await part(what, async () => {
      for (const [, file] of await added(path, is)) if (!tables || hasRows(await whole(file, MOST_FILE), tables)) lost.add(what);
    });
  }
  await part('the rest', async () => {
    const taken = (name) => [...SYSTEM.values()].some(([, ...places]) => places.some(([path, is]) => `Library/${name}`.startsWith(`${path}/`) && is.test(name.slice(path.length - 7))));
    const rest = (await added('Library', /^(?!Caches\/|Logs\/)/)).map(([name]) => name).filter((name) => !taken(name));
    log(`page: not taken from the old one's Library: ${rest.slice(0, 40).join(', ')}`);
  });
  lost.delete('the rest');
  return [...lost];
}

// Once at the start of a page that has no kept iPod of its own, as { files, lost, old }: what there is to give back, by bundle, from
// an older one or from an earlier visit that did not get to give it all back. LOST is what does not come over, null if there
// was none, and OLD its slot, which stays until forgetOld(). ASIDE is there if the
// storage has no room for both: aside(still) puts those away afterwards of which still(bundle) says so. False if the line to the server failed: then it has to stay too.
export async function bringBack({ identity, home, at, disks, olds, device }, blank, fetchPagesOf, log) {
  const old = await findOld(identity, blank, log);
  if (!old) return { files: await byBundle(), lost: null };
  const from = old.home ?? olds?.[old.identity], everything = { files: await byBundle(), lost: ['everything'], old: old.name };
  try {
    if (!old.written) throw new Error('damaged');
    if (!device.id.startsWith('n72ap')) throw new Error('not from this device');
    if (from !== home && !disks?.includes(from)) throw new Error('its disk is not here');
    const pages = fetchPagesOf(from === home ? at : from), read = (written) => blockReader(written, pages, device.nandPage);
    // An app that did not get its files back in the old one still has them coming, and not what it made without them.
    const before = await byBundle(old.given), held = [];
    for (const { bundle, path, read: bytes } of [...before.values()].flat()) held.push({ bundle, path, bytes: await bytes() });
    let lost;
    const fill = async (put) => {
      for (const file of held) await put(file);
      lost = await readDisk(read(old.written), read(new Map()), (bundle, path, bytes) => before.has(bundle) || put({ bundle, path, bytes }), log);
    };
    try {
      await stash(fill);
    } catch (e) {
      if (e.line) throw e;
      log(`page: in memory until the old one is gone: ${e.message}`);
      const held = [];
      await fill(async ({ bundle, path, bytes }) => held.push({ bundle, path, size: bytes.length, sha256: await digest(bytes), read: async () => bytes }));
      const aside = (still) => stash(async (put) => {
        for (const { bundle, path, read } of held) if (still(bundle)) await put({ bundle, path, bytes: await read() });
      });
      return { files: Map.groupBy(held, ({ bundle }) => bundle), lost, old: old.name, aside };
    }
    return { files: await byBundle(), lost, old: old.name };
  } catch (e) {
    log(`page: nothing read from the old one: ${e.message}`);
    return !e.line && everything;
  }
}
// Without those that GIVEN says have theirs.
export const byBundle = async (given = []) => Map.groupBy((await stashed().catch(() => [])).filter(({ bundle }) => !given.includes(bundle)), ({ bundle }) => bundle);

export function lostText(name, lost) {
  if (lost.includes('everything')) return `Your ${name} was updated. What was on it could not be brought over.`;
  const what = new Intl.ListFormat('en').format(lost);
  return `Your ${name} was updated. Settings and the Home screen start over.${what && ` ${what[0].toUpperCase()}${what.slice(1)} could not be brought over.`}`;
}
// Above the list, where there is one, until the visitor has closed it.
export function tell(text) {
  const said = Object.assign(document.createElement('p'), { className: 'said', role: 'status', textContent: text }), ok = Object.assign(document.createElement('button'), { type: 'button', textContent: 'OK' });
  said.append(ok);
  (document.querySelector('#archive header') ?? document.body).append(said);
  return new Promise((done) => {
    ok.onclick = () => {
      said.remove();
      done();
    };
  });
}
