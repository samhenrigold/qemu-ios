// The disk of the first iPhone (S5L8900). Its storage has no order of its own: each page says in its spare bytes which page of
// the disk it is, and how old its block. For a saved state's own pages that is read once, into a table
// (first-places.mjs); those written since have theirs with them.
import { openDisk } from './disk.mjs';
import { pageReader, userOf } from './rescue.mjs';

const DATA = 2048, PAGE = DATA + 64;
const USED = 0x40, NONE = 0xffffffff;
const VOLUME = 3;  // the disk's page where its one partition begins
const FLIP = 0xff;  // a page is kept with every bit turned (storage_format in geometry.json)

// Calls each(lpn, age) for a page of the disk. BYTES: a whole page, or its spare bytes.
function spareOf(bytes, each) {
  const spare = new DataView(bytes.buffer, bytes.byteOffset + bytes.length - 64, 64);
  if ((spare.getUint8(9) ^ FLIP) === USED) each(~spare.getUint32(0, true) >>> 0, ~spare.getUint32(4, true) >>> 0);
}
// The newest page for each of the disk's: of the youngest block, and in one the last, which has the highest place.
export class Places {
  #ages = new Map();
  at = new Map();
  add(place, bytes) {
    spareOf(bytes, (lpn, age) => {
      const had = this.#ages.get(lpn) ?? -1;
      if (age < had || age === had && place < this.at.get(lpn)) return;
      this.#ages.set(lpn, age);
      this.at.set(lpn, place);
    });
  }
}
export function tableOf(places) {
  const table = new Uint32Array(1 + [...places.at.keys()].reduce((a, b) => Math.max(a, b), 0)).fill(NONE);
  for (const [lpn, place] of places.at) table[lpn] = place;
  return table;
}

// The volume with the user's files: TABLE is the saved state's, and the others are rescue.mjs's.
export async function firstVolume(written, fetchPages, table) {
  const since = new Places(), pagesAt = pageReader(written, fetchPages, PAGE);
  for (const [place, page] of written) since.add(place, page);
  const disk = await openDisk(async (first, count) => {
    const lpns = Array.from({ length: 2 * count }, (_, i) => VOLUME + 2 * first + i), out = new Uint8Array(lpns.length * DATA);
    const places = lpns.map((lpn) => since.at.get(lpn) ?? table[lpn] ?? NONE), pages = await pagesAt(places.filter((p) => p !== NONE));
    lpns.forEach((lpn, i) => {
      if (places[i] === NONE) return;
      const page = pages.shift();
      let is = NONE;
      spareOf(page, (n) => { is = n; });
      if (is !== lpn) throw new Error('disk: a page that is another');
      for (let k = 0; k < DATA; k++) out[i * DATA + k] = page[k] ^ FLIP;
    });
    return out;
  });
  const found = await userOf(disk, ['private/var/root']);
  if (!found) throw new Error('no user on that disk');
  return found;
}
