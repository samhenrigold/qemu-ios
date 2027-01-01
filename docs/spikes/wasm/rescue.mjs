// What apps had saved in a kept iPod that another build made, which this one cannot load: read from its disk and given to the
// apps when they are back. The disk is the one of the saved state it came from, which the server keeps, with what the iPod
// wrote over it. It is the iPod touch 2G's alone: the others' storage is not laid out like a disk.
import { openDisk } from './disk.mjs';
import { plist } from './ipa.mjs';
import { findOld, forgetOld, stash, stashed } from './keep.mjs';

const MOST_FILE = 32 << 20, MOST_APP = 64 << 20, MOST_ALL = 256 << 20;  // bytes: larger ones are left out, the largest first
const BLOCK = 4096, RUN = 16, HELD = 4096;  // pages that come together, and that are held
const OWN = ['Documents', 'Library/Preferences'];

// fmss_generated_layout() (hw/arm/ipod_touch_fmss.c) puts the disk's block N at this place and N, in paged-file.mjs's order.
export const FIRST_BLOCK = 1024;

// fetchPages(place, count) promises pages of BYTES, the state's own; WRITTEN has those that count instead.
export function blockReader(written, fetchPages, bytes) {
  const held = new Map();
  return async (first, count) => {
    const out = new Uint8Array(count * BLOCK), places = Array.from({ length: count }, (_, i) => FIRST_BLOCK + first + i);
    const runs = new Set(places.filter((p) => !written.has(p) && !held.has(p)).map((p) => p - p % RUN));
    await Promise.all([...runs].map(async (at) => {
      const pages = await fetchPages(at, RUN).catch((e) => { throw Object.assign(e, { line: true }); });
      for (let i = 0; i < RUN; i++) held.set(at + i, pages.subarray(i * bytes, (i + 1) * bytes));
    }));
    places.forEach((p, i) => out.set((written.get(p) ?? held.get(p)).subarray(0, BLOCK), i * BLOCK));
    while (held.size > HELD) held.delete(held.keys().next().value);
    return out;
  };
}

// The volume with the apps: the disk's table of partitions is in its block 2, and says where each begins.
async function volume(readBlocks) {
  const table = new DataView((await readBlocks(2, 1)).buffer);
  for (let at = 0; at < 8 * 128; at += 128) {
    const first = Number(table.getBigUint64(at + 32, true)), last = Number(table.getBigUint64(at + 40, true));
    if (!(first > 2 && last > first && last < 1 << 24)) continue;
    const disk = await openDisk((n, count) => {
      if (first + n + count > last + 1) throw new Error('disk: outside its partition');
      return readBlocks(first + n, count);
    });
    for (const path of ['private/var/mobile/Applications', 'mobile/Applications']) {
      const folder = await disk.at(path);
      if (folder?.folder) return { disk, folder };
    }
  }
  throw new Error('no apps on that disk');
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
// Whether the guest's installer takes it (contrib/it-install/install-stream.h).
const fits = (path) => !/[\x00-\x1f\x7f]/.test(path) && path.split('/').every((p) => p && p !== '.' && p !== '..') && new TextEncoder().encode(path).length < 900;

// each(bundle, path, bytes) gets every file of every app that reads whole.
export async function readApps(readBlocks, each, log) {
  const { disk, folder } = await volume(readBlocks);
  let all = 0;
  for (const container of await disk.list(folder.id)) {
    if (!container.folder) continue;
    try {
      const inside = await disk.list(container.id), app = inside.find((e) => e.folder && e.name.endsWith('.app'));
      const info = app && (await disk.list(app.id)).find((e) => e.name === 'Info.plist'), bundle = info && plist(await whole(info, 1 << 20)).CFBundleIdentifier;
      if (!/^[\w.-]{1,200}$/.test(bundle ?? '')) continue;
      const found = [], left = new Set();
      for (const own of OWN) {
        const at = await own.split('/').reduce(async (from, name) => (await disk.list((await from)?.id ?? 0)).find((e) => e.folder && e.name === name), container);
        if (at) for await (const [name, file] of disk.below(at)) found.push([`${own}/${name}`, file]);
      }
      const given = [];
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
          log(`page: ${bundle}: left out ${path}: ${e.message}`);
        }
      }
      // A database that was being written is whole only together with its journal.
      const pair = (path) => (path.endsWith('-journal') ? path.slice(0, -8) : `${path}-journal`);
      const ok = given.filter(([path]) => !left.has(pair(path)));
      for (const [path, bytes] of ok) await each(bundle, path, bytes);
      all += sum;
      log(`page: ${bundle}: ${ok.length} files of its own, ${(sum / 1e6).toFixed(1)} MB`);
    } catch (e) {
      if (e.line) throw e;  // the line to the server, not the disk: another time
      log(`page: an app's files do not read: ${e.message}`);
    }
  }
}

// Once at the start of a page that has no kept iPod of its own: the apps' files by bundle, from an older one or from an
// earlier visit that did not get to give them all back. False if the line to the server failed: then the old one has to stay.
export async function bringBack({ identity, home, disks, olds, device }, blank, fetchPagesOf, log) {
  const old = device.id.startsWith('n72ap') && await findOld(identity, blank).catch((e) => log(`page: the old one is damaged: ${e.message}`));
  if (old) {
    const from = old.home ?? olds?.[old.identity], files = [];
    try {
      if (from !== home && !disks?.includes(from)) throw new Error('its disk is not here');
      await readApps(blockReader(old.written, fetchPagesOf(from === home ? device.id : from), device.nandPage), async (bundle, path, bytes) => { files.push({ bundle, path, bytes }); }, log);
      // An app that did not get its files back in the old one still has them coming, and not what it made without them.
      const before = await byBundle(old.given), all = files.filter(({ bundle }) => !before.has(bundle));
      for (const { read, ...file } of [...before.values()].flat()) all.push({ ...file, bytes: await read() });
      if (all.length) {
        await stash(all).catch(async (e) => {  // no room for both: then without the old one
          log(`page: the apps' files: ${e.message}`);
          await forgetOld();
          await stash(all);
        });
      } else await forgetOld();
    } catch (e) {
      log(`page: nothing read from the old one: ${e.message}`);
      if (e.line) return false;
    }
  }
  return byBundle();
}
// Without those that GIVEN says have theirs.
export const byBundle = async (given = []) => Map.groupBy((await stashed().catch(() => [])).filter(({ bundle }) => !given.includes(bundle)), ({ bundle }) => bundle);
