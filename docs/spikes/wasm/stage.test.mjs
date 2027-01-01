import assert from 'node:assert/strict';
import test from 'node:test';
import { arrange } from './stage.mjs';
import { pickTargetDetent, resolveDetents } from './sheet-physics.mjs';

const body = { width: 400, height: 700, x: 200, y: 340 };

test('the iPod fills the room, on its side too, and its own Home button has a place', () => {
  assert.deepEqual(arrange([400, 1000], body, 0, 'fit', 1.5).box, [400, 700]);
  assert.deepEqual(arrange([700, 1000], body, 90, 'fit', 1.5).box, [700, 400]);
  assert.deepEqual(arrange([1000, 480 * 1.5 + 66], null, 180, 'fit', 2).box, [480, 720]);
  assert.deepEqual(arrange([480 * 1.5 + 66, 1000], null, 270, 'fit', 2).box, [720, 480]);
});

test('it is a little smaller where that makes it sharp, and otherwise as large as it can be', () => {
  const at = (width, zoom, ratio = 3) => { const { scale, sharp } = arrange([width, 5000], null, 0, zoom, ratio); return [scale, sharp]; };
  assert.deepEqual(at(330, 'fit'), [1, true]);
  assert.deepEqual(at(360, 'fit'), [1.125, false]);
  assert.deepEqual(at(100, 'fit', 1), [0.3125, false]);
  assert.deepEqual(at(5000, '0.5', 2), [0.5, true]);
  assert.deepEqual(at(5000, '0.5'), [0.5, false]);
});

test('the sheet goes where it is thrown', () => {
  const two = [{ id: 'medium', height: '52%', minViewportHeight: 620 }, { id: 'large', height: '90%' }], resolvedDetents = resolveDetents(two, 800);
  const to = (currentHeight, velocityY) => pickTargetDetent({ currentHeight, velocityY, resolvedDetents, dismissible: true })?.id;
  assert.equal(to(416, 0), 'medium');
  assert.equal(to(450, -1.5), 'large');
  assert.equal(to(700, 1.2), 'medium');
  assert.equal(to(400, 1), undefined);
  assert.deepEqual(resolveDetents(two, 400).map(({ id }) => id), ['large']);
});
