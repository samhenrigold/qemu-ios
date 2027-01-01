import assert from 'node:assert/strict';
import test from 'node:test';
import { Fingers, GLASS, placeOnGlass, Stroke, Swings } from './controls.mjs';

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

test('a hand that shakes the phone is told from one that steers hard, walks or sets it down', () => {
  let seed = 1;
  const any = (least, most) => {
    seed = (seed * 48271) % 2147483647;
    return least + (most - least) * seed / 2147483647;
  };
  const shaken = (ms, at) => {
    const swings = new Swings(), noise = () => any(-.1, .1);
    for (let t = 0; t < ms; t += 16) if (swings.feel(at(t / 1000).map((g) => g + noise()), t) === 5) return true;
    return false;
  };
  const motions = {
    shake: () => {
      const hz = any(3.5, 6), strength = any(2.6, 3.5);
      return (t) => [t < 1 ? strength * Math.sin(2 * Math.PI * hz * t) : 0, -0.8, -0.5];
    },
    // To the side and back as fast as a hand does it, and the phone is pushed along with it.
    steer: () => {
      const hz = any(1, 3.5), most = any(20, 60) * Math.PI / 180, sharp = any(1, 6), push = any(0, 1);
      return (t) => {
        const side = Math.tanh(sharp * Math.sin(2 * Math.PI * hz * t)), roll = most * side;
        return [Math.sin(roll) + push * side, -Math.cos(roll) * .8, -Math.cos(roll) * .6];
      };
    },
    walk: () => {
      const hz = any(1.5, 2.5), up = any(.3, .8);
      return (t) => [.2 * Math.sin(Math.PI * hz * t), -1 - up * Math.sin(2 * Math.PI * hz * t) - up / 2 * Math.sin(4 * Math.PI * hz * t), -.3];
    },
    down: () => {
      const hz = any(10, 30), hit = any(2, 6), lasts = any(.02, .05);
      return (t) => [0, 0, -1 - (t > .5 ? hit * Math.exp((.5 - t) / lasts) * Math.cos(2 * Math.PI * hz * (t - .5)) : 0)];
    },
  };
  const counted = Object.entries(motions).map(([name, make]) => [name, Array.from({ length: 300 }, make).filter((at) => shaken(4000, at)).length]);
  assert.deepEqual(Object.fromEntries(counted), { shake: 300, steer: 0, walk: 0, down: 0 });
});

test('a touch lands where it is seen, however the picture is turned', () => {
  const across = 480, box = (turned) => (turned % 180 ? { x: 30, y: 50, width: 720, height: across } : { x: 30, y: 50, width: across, height: 720 });
  // The glass's upper left corner, in the window, for each turn: the picture is turned against the clock.
  const corner = { 0: [30, 50], 90: [30, 530], 180: [510, 770], 270: [750, 50] };
  // A point 32 to the right of it and 48 down, on the glass.
  const inside = { 0: [78, 122], 90: [102, 482], 180: [462, 698], 270: [678, 98] };
  for (const turned of [0, 90, 180, 270]) {
    for (const [[clientX, clientY], want] of [[corner[turned], [0, 0]], [inside[turned], [32, 48]]]) {
      assert.deepEqual(placeOnGlass({ clientX, clientY }, box(turned), across, turned).map(Math.round).map((v) => v + 0), want, `${turned}`);
    }
  }
});
