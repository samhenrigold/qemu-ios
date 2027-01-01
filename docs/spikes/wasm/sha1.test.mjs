import assert from 'node:assert/strict';
import { createHash, randomBytes } from 'node:crypto';
import test from 'node:test';
import { Sha1 } from './sha1.mjs';

test('the same as the whole at once, however it is cut', () => {
  for (const size of [0, 1, 55, 56, 63, 64, 65, 119, 120, 128, 100001]) {
    const bytes = randomBytes(size);
    for (const cut of [1, 63, 64, 65, 1000, size || 1]) {
      const sum = new Sha1();
      for (let at = 0; at < size; at += cut) sum.update(bytes.subarray(at, at + cut));
      assert.equal(sum.hex(), createHash('sha1').update(bytes).digest('hex'), `${size} in pieces of ${cut}`);
    }
  }
});
