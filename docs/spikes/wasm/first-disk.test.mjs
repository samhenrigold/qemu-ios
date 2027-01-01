import assert from 'node:assert';
import test from 'node:test';
import { Places, tableOf } from './first-disk.mjs';

const page = (lpn, age, kind = 0x40) => {
  const bytes = new Uint8Array(2112).fill(0xff), spare = new DataView(bytes.buffer, 2048);
  spare.setUint32(0, ~lpn >>> 0, true);
  spare.setUint32(4, ~age >>> 0, true);
  spare.setUint8(9, kind ^ 0xff);
  return bytes;
};
test('the newest page of each: by its block, then by its place, in whatever order they come', () => {
  const places = new Places(), add = (...all) => all.forEach(([place, ...of]) => places.add(place, page(...of)));
  add([10, 2, 5], [30, 2, 5], [20, 2, 5], [40, 2, 4], [7, 0, 1], [50, 0, 9, 0x41]);
  places.add(60, new Uint8Array(2112));  // erased
  assert.deepEqual([...tableOf(places)], [7, 0xffffffff, 30]);
});
