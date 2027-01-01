import assert from 'node:assert/strict';
import test from 'node:test';
import { Fingers, Shake, Stroke } from './controls.mjs';

const events = (stroke, steps, at = [160, 400], start = 0) => steps.flatMap(([dx, dy], i) => stroke.move(dx, dy, at, start + 16 * i));
const shape = (steps) => steps.map(([phase]) => phase).join('');

test('fingers: one that lifts frees its number, the others keep theirs', () => {
  const fingers = new Fingers();
  assert.deepEqual(['a', 'b', 'c'].map((id) => fingers.press(id)), [0, 1, 2]);
  assert.equal(fingers.release('a'), 0);
  assert.equal(fingers.of('b'), 1);
  assert.equal(fingers.press('d'), 0);
  for (const id of 'ef') fingers.press(id);
  assert.equal(fingers.press('sixth'), -1);
});

test('scroll: a flick is one finger that lifts at speed, and the inertia after it moves nothing', () => {
  const sizes = [4, 12, 22, 30, 28, 26, 24, 22, 20, 18, 16, 14, 12, 9, 6, 3, 1];
  const steps = events(new Stroke(), sizes.map((n) => [0, -n]));
  assert.match(shape(steps), /^dm+u$/);
  assert.ok(steps.length < sizes.length);
});

test('scroll: a slow drag stays down until it ends, and goes on past the edge from the other side', () => {
  const stroke = new Stroke(), steps = events(stroke, Array(60).fill([0, -5]), [160, 250]);
  assert.equal(shape(steps).replace(/m+/g, 'm'), 'dmudm');
  assert.deepEqual(stroke.end()[0][0], 'u');
  assert.deepEqual(stroke.end(), []);
});

test('scroll: a second flick during the first one\'s inertia counts', () => {
  const stroke = new Stroke(), flick = [10, 30, 28, 26, 24, 20, 16].map((n) => [-n, 0]);
  assert.match(shape(events(stroke, flick)), /^dm+u$/);
  assert.match(shape(events(stroke, flick.map(([x]) => [x * 2, 0]), [160, 240], 112)), /^dm+u$/);
});

test('shake: two hard pushes, once; neither a bump nor a walk', () => {
  const felt = (...samples) => {
    const shake = new Shake();
    return samples.filter(([t, force]) => shake.felt(force, t)).length;
  };
  assert.equal(felt([0, 25], [120, 30], [240, 28], [360, 30]), 1);
  assert.equal(felt([0, 40], [16, 35], [32, 20]), 0);
  assert.equal(felt(...Array.from({ length: 100 }, (_, i) => [i * 20, 6])), 0);
});
