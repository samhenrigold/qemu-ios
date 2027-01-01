import assert from 'node:assert/strict';
import test from 'node:test';
import { copiesAfter } from './archive.mjs';

const copy = (ipa_id, sha1 = `${ipa_id}`, architectures = ['armv6'], install_status = 'installable') => ({ ipa_id, sha1, architectures, install_status });
const versions = [
  { version: '3.0', minimum_os_version: '7.0', copies: [copy(30, '30', ['arm64'])] },
  { version: '1.7.4', minimum_os_version: '3.0', copies: [copy(1, 'bad'), copy(2, 'bad'), copy(3), copy(4, '3'), copy(5, '5', ['armv7']), copy(6, '6', ['armv6'], 'encrypted')] },
  { version: '1.6', minimum_os_version: '3.0', copies: [copy(16)] },
  { version: '1.10', minimum_os_version: '4.0', copies: [copy(10)] },
  { version: '1.7.1', minimum_os_version: '2.0', copies: [copy(11)] },
];
const ids = (...of) => copiesAfter(versions, ...of).map((c) => c.ipa_id);
test('after a damaged copy: another of that version, then the newest before it, each file once', () => {
  assert.deepEqual(ids({ version: '1.7.4', min_os: '3.0' }, 'Damaged', new Set(['bad']), 6), [3, 11, 16]);
  assert.deepEqual(ids({ version: '1.10', min_os: '4.0' }, 'Damaged', new Set(['10', '3']), 6), [1, 11, 16]);
});
test('after one that needs a newer iOS than it says: the newest that asks for less', () => {
  assert.deepEqual(ids({ version: '1.7.4', min_os: '3.0' }, 'Needs a newer iOS', new Set(['3']), 6), [11]);
});
