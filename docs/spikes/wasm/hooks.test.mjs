import assert from 'node:assert/strict';
import test from 'node:test';
import { edit } from './hooks.mjs';

test('typing: what a key, a deletion, an accent and an emoji change', () => {
  assert.deepEqual(edit('.', '.a'), { remove: 0, add: 'a' });
  assert.deepEqual(edit('.', ''), { remove: 1, add: '' });
  assert.deepEqual(edit('.n', '.ñ'), { remove: 1, add: 'ñ' });
  assert.deepEqual(edit('.😀', '.😁'), { remove: 1, add: '😁' });
});
