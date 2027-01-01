// The table that first-disk.mjs needs of a saved state: node first-places.mjs NAND-DIR OUT
import fs from 'node:fs';
import { Places, tableOf } from './first-disk.mjs';
import { placeOf } from './paged-file.mjs';

const [nand, out] = process.argv.slice(2), { chip_selects: chips, page_bytes, spare_bytes } = JSON.parse(fs.readFileSync(`${nand}/geometry.json`));
const size = page_bytes + spare_bytes, some = Buffer.alloc(2048 * size), places = new Places();
for (let chip = 0; chip < chips; chip++) {
  const fd = fs.openSync(`${nand}/cs${chip}.pages`);
  for (let page = 0, got; (got = Math.floor(fs.readSync(fd, some, 0, some.length, page * size) / size)); page += got) {
    for (let i = 0; i < got; i++) places.add(placeOf(chips, chip, page + i), some.subarray(i * size, (i + 1) * size));
  }
  fs.closeSync(fd);
}
const table = tableOf(places);
fs.writeFileSync(out, new Uint8Array(table.buffer));
console.log(`${places.at.size} pages of the disk`);
