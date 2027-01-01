import assert from 'node:assert/strict';
import test from 'node:test';
import { newest, othersWithApps, whyNot } from './devices.mjs';

const device = (id, name, os, install = true) => ({ id, name, os, install });
const devices = [device('b', 'iPod touch (2nd generation)', '3.1.3'), device('e', 'iPod touch (10th)', '10.0'), device('a', 'iPhone', '1.0', null), device('c', 'iPod touch (2nd generation)', '4.2.1'), device('d', 'iPod touch (3rd generation)', '5.1.1')];

test('an app goes to another device that has an App Store, the oldest first, and by numbers', () => {
  assert.deepEqual(othersWithApps(devices[0], devices).map((d) => d.id), ['c', 'd', 'e']);
  assert.equal(newest(devices[0], devices).id, 'e');
  assert.equal(newest(devices[1], devices), undefined);
});

test('what an app lacks is the version, or else the device', () => {
  assert.equal(whyNot({ min_os: '4.3' }, devices[0], devices[4]), 'Needs iOS 4.3');
  assert.equal(whyNot({ min_os: '10.0' }, devices[4], devices[1]), 'Needs iOS 10.0');
  assert.equal(whyNot({ min_os: '3.1.3' }, devices[0], devices[4]), 'Needs iPod touch (3rd generation)');
  assert.equal(whyNot({ min_os: null }, devices[0], devices[4]), 'Needs iPod touch (3rd generation)');
});
