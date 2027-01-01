// The iPod in the visitor's hands: fingers on the glass, a computer's trackpad and keys, tilt and shake, and the buttons.
// Places on the glass are the guest's, in points, upright however the picture is turned.

import { devicePicker, kindOf } from './devices.mjs';

export const GLASS = { width: 320, height: 480 };
const FINGERS = 5;            // the digitizer's
const PRESS_MS = 100;         // the guest looks that long before it takes a button for pressed
// A trackpad's pinch starts with the fingers close to open, and far apart to close. In points, across what is on the glass,
// whose ends may be bars that would take a finger. iPhone OS 3 zooms by how far they move and not by the ratio: e-fold for
// so many points, measured in Photos.
const PINCH_OPENS = 30, PINCH_CLOSES = 290, PINCH_LEAST = 6, ZOOMS_IN_3 = 370;
const GRAVITY = 9.81, SHAKE_G = 2;
// iPhone OS looks ten times a second. A push wakes it, and it takes for a shake what then differs each time, for less than
// a second, and ends.
const PUSH_MS = 100, SHAKE = [1, 0, 0, 0, 1, 0, -1, 0, 1, 0, -1, 0, 0, 0];
// A hand's shake: so strong, one after the other within these times, so many. Steering, steps and a phone set down stay out.
const SWING_G = 2, SWING_MS = [50, 180], SWINGS = 5;
const WHEEL_ENDS = 120;       // ms without a wheel event: the browser does not tell that the fingers left
const clamp = (value, least, most) => Math.min(Math.max(value, least), most);
const onGlass = (x, y) => [clamp(x, 0, GLASS.width - 1), clamp(y, 0, GLASS.height - 1)];

// The device around its picture, in the picture's pixels, and where in it the picture's middle is: the Mac app's flat art,
// which archive.css draws. Where there is a mouse and the whole of it fits, its own buttons are the page's.
const BODIES = {
  'ipod-touch': { width: 397, height: 710, x: 198.5, y: 355 },
  'ipod-touch-1': { width: 395, height: 706, x: 197.5, y: 353 },
  iphone: { width: 379, height: 727, x: 191, y: 369 },
};
const EDGE = 12;

// Each of the iPod's pixels gets a whole number of the screen's, and its edges fall between two of them. data-turn is how
// far its picture is turned (hooks.mjs).
export function fitScreen() {
  const canvas = document.getElementById('screen'), ratio = devicePixelRatio, coarse = matchMedia('(pointer: coarse)').matches;
  const box = canvas.parentElement, alone = box === document.body;  // archive.mjs gives it a box of its own
  const beside = alone && coarse && innerWidth > innerHeight;  // Home, as in the page's style
  const turned = Number(canvas.dataset.turn ?? 0), across = turned % 180 !== 0;
  const fits = (width, height, [w, h]) => ratio * Math.min(width / (across ? h : w), height / (across ? w : h));
  const shell = BODIES[document.body.dataset.body], device = box.parentElement;
  const room = shell && [Math.max(shell.x, shell.width - shell.x), Math.max(shell.y, shell.height - shell.y)].map((half) => 2 * half + EDGE);
  const whole = alone || coarse || !shell ? 0 : Math.floor(fits(device.clientWidth, device.clientHeight, room));
  const body = whole >= ratio;
  document.body.classList.toggle('with-body', body);
  const width = box.clientWidth - (beside ? 208 : 0), height = alone ? innerHeight - (coarse && !beside ? 64 : 0) : box.clientHeight;
  const most = fits(width, height, [GLASS.width, GLASS.height]);
  const scale = body ? whole : Math.floor(most) || most;  // smaller than its own pixels rather than cut off
  box.style.setProperty('--pixel', `${scale / ratio}px`);
  box.style.setProperty('--turn', `${-turned}deg`);
  for (const [name, n] of Object.entries(shell ?? {})) box.style.setProperty(`--${name}`, n);
  canvas.style.width = `${GLASS.width * scale / ratio}px`;
  canvas.style.height = `${GLASS.height * scale / ratio}px`;
  canvas.style.rotate = `${-turned}deg`;
  const aside = (GLASS.height - GLASS.width) / 2 * scale / ratio;
  canvas.style.margin = across ? `${-aside}px ${aside}px` : '';
  canvas.style.translate = '';
  const { x, y } = canvas.getBoundingClientRect(), off = (at) => (Math.round((at) * ratio) - at * ratio) / ratio;
  canvas.style.translate = `${off(x + scrollX)}px ${off(y + scrollY)}px`;
}

// Each finger has the lowest number that is free, for as long as it is down.
export class Fingers {
  #ids = Array(FINGERS).fill(null);

  press(id) {
    const n = this.#ids.indexOf(null);
    if (n >= 0) this.#ids[n] = id;
    return n;
  }

  of(id) {
    return this.#ids.indexOf(id);
  }

  release(id) {
    const n = this.of(id);
    if (n >= 0) this.#ids[n] = null;
    return n;
  }
}

// A scroll as one finger that drags the content, like the Mac app's ScrollDrag: down under the pointer, but with half the
// glass ahead of it. The browser does not say when the fingers left the trackpad and only its own inertia goes on. Ever
// smaller steps at speed tell that: the finger lifts there, the guest's inertia takes over, and the rest is dropped.
// At the edge a finger that is not done starts again on the other side.
export class Stroke {
  #point = null;
  #thrown = false;
  #falling = 0;
  #size = 0;
  #most = 0;
  #last = -Infinity;

  move(dx, dy, at, now) {
    const size = Math.hypot(dx, dy), since = now - this.#last, steps = [];
    if (!size) return steps;
    if (since > WHEEL_ENDS || size > this.#size * 1.5 + 2) {
      this.#falling = this.#most = 0;
      this.#thrown = false;
    }
    this.#falling = size <= this.#size ? this.#falling + 1 : 0;
    this.#most = Math.max(this.#most, size);
    this.#size = size;
    this.#last = now;
    if (this.#thrown) return steps;
    if (!this.#point) {
      this.#point = [...at];
      const along = Math.abs(dx) >= Math.abs(dy) ? 0 : 1, half = [GLASS.width, GLASS.height][along] / 2, ahead = [dx, dy][along] > 0 ? Math.min : Math.max;
      this.#point[along] = ahead(at[along], half);
      steps.push(['d', ...this.#point]);
    }
    const [x, y] = [this.#point[0] + dx, this.#point[1] + dy];
    this.#point = onGlass(x, y);
    steps.push(['m', ...this.#point]);
    const fast = size / Math.max(Math.min(since, 50), 8) > 0.5, edge = x !== this.#point[0] || y !== this.#point[1];
    if (fast && size < this.#most * 0.9 && this.#falling >= (edge ? 2 : 4)) this.#thrown = true;
    return this.#thrown || edge ? [...steps, ...this.end()] : steps;
  }

  end() {
    const point = this.#point;
    this.#point = null;
    return point ? [['u', ...point]] : [];
  }
}

// A hand that shakes the phone: how many pushes back and forth so far, SWINGS of them at the end; 0 while it only moves.
export class Swings {
  #held = null;
  #last = null;
  #at = -Infinity;
  #count = 0;

  feel(g, now) {
    this.#held = this.#held?.map((along, i) => along + (g[i] - along) / 20) ?? g;
    const push = g.map((along, i) => along - this.#held[i]), back = this.#last?.reduce((sum, along, i) => sum + along * push[i], 0) < 0;
    if (Math.hypot(...push) < SWING_G) return 0;
    const since = now - this.#at, goesOn = this.#count < SWINGS && since < SWING_MS[1];
    if (goesOn && (!back || since < SWING_MS[0])) return this.#count;
    this.#count = goesOn ? this.#count + 1 : 1;
    this.#last = push;
    this.#at = now;
    return this.#count;
  }
}

// Where on the glass a place in the window is, for a picture of that width before it is turned, in a box that holds it
// turned.
export function placeOnGlass({ clientX, clientY }, { x, y, width, height }, across, turned) {
  const angle = turned * Math.PI / 180, points = GLASS.width / across;
  const right = (clientX - x - width / 2) * points, down = (clientY - y - height / 2) * points;
  return [GLASS.width / 2 + right * Math.cos(angle) - down * Math.sin(angle), GLASS.height / 2 + right * Math.sin(angle) + down * Math.cos(angle)];
}

// Until the screen shows what the iPod draws, it is inert, and nothing of this reaches the guest.
export function takeControls(guest, { device, devices }, log) {
  const canvas = document.getElementById('screen'), fingers = new Fingers();
  const send = (op, x = 0, y = 0) => canvas.inert || guest.M._spike_live(op.charCodeAt(0), op.charCodeAt(1) || 0, Math.round(x), Math.round(y));
  const at = (e) => placeOnGlass(e, canvas.getBoundingClientRect(), canvas.clientWidth, Number(canvas.dataset.turn ?? 0));
  const finger = (phase, id, x, y) => {
    const n = phase === 'd' ? fingers.press(id) : phase === 'u' ? fingers.release(id) : fingers.of(id);
    if (n >= 0) send(`${phase}${n}`, ...onGlass(x, y));
  };
  const still = (e) => e.preventDefault();
  const capture = (element, { pointerId }) => {
    try {
      element.setPointerCapture(pointerId);
    } catch {}  // it is gone already
  };

  canvas.addEventListener('pointerdown', (e) => {
    if (e.button || menu.matches(':popover-open')) return;  // that one closes the menu
    capture(canvas, e);
    finger('d', e.pointerId, ...at(e));
  });
  canvas.addEventListener('pointermove', (e) => finger('m', e.pointerId, ...at(e)));
  for (const up of ['pointerup', 'pointercancel']) canvas.addEventListener(up, (e) => finger('u', e.pointerId, ...at(e)));

  // The trackpad's pinch: Chrome's is a wheel with Ctrl, Safari's its own events, which a phone sends as well.
  let apart = 0, middle, along, ending;
  const pinch = (phase) => {
    for (const side of [-1, 1]) finger(phase, `pinch${side}`, ...middle.map((place, i) => place + (i === along ? side * apart / 2 : 0)));
    if (phase === 'u') apart = 0;
  };
  const pinchBy = (e, change) => {
    if (!apart) {
      if (change === 1) return;
      middle = at(e);
      along = Number(canvas.dataset.turn ?? 0) % 180 ? 1 : 0;
      const room = 2 * Math.min(middle[along], [GLASS.width, GLASS.height][along] - middle[along]);
      apart = change > 1 ? PINCH_OPENS : clamp(room, PINCH_OPENS, PINCH_CLOSES);
      pinch('d');
    }
    apart = clamp(device.os.startsWith('3.') ? apart + ZOOMS_IN_3 * Math.log(change) : apart * change, PINCH_LEAST, [GLASS.width, GLASS.height][along]);
    pinch('m');
  };
  const pinchEnds = () => { if (apart) pinch('u'); };
  const onPhone = matchMedia('(pointer: coarse)');
  let scale = 1;
  for (const type of ['gesturestart', 'gesturechange', 'gestureend']) {
    canvas.addEventListener(type, (e) => {
      still(e);
      if (onPhone.matches) return;
      if (type === 'gestureend') pinchEnds();
      else pinchBy(e, type === 'gesturestart' ? 1 : e.scale / scale);
      scale = type === 'gesturechange' ? e.scale : 1;
    });
  }

  const stroke = new Stroke();
  const drag = (steps) => steps.forEach(([phase, x, y]) => finger(phase, 'scroll', x, y));
  canvas.addEventListener('wheel', (e) => {
    still(e);
    clearTimeout(ending);
    if (e.ctrlKey) {
      pinchBy(e, Math.exp(-clamp(e.deltaY, -25, 25) / 100));
      ending = setTimeout(pinchEnds, WHEEL_ENDS);
      return;
    }
    const line = e.deltaMode ? 16 : 1, scale = canvas.clientWidth / GLASS.width / line, turn = Number(canvas.dataset.turn ?? 0) * Math.PI / 180;
    const [dx, dy] = [-e.deltaX / scale, -e.deltaY / scale], [cos, sin] = [Math.cos(turn), Math.sin(turn)];
    drag(stroke.move(dx * cos - dy * sin, dx * sin + dy * cos, at(e), e.timeStamp));
    ending = setTimeout(() => drag(stroke.end()), WHEEL_ENDS);
  }, { passive: false });

  // A button of the iPod's: on the page, or a key.
  const held = new Map();
  const press = (op) => {
    if (held.has(op)) return;
    held.set(op, performance.now());
    send(`${op}d`);
  };
  const letGo = (op) => {
    if (!held.has(op)) return;
    const pressed = held.get(op);
    held.delete(op);
    setTimeout(() => send(`${op}u`), Math.max(0, pressed + PRESS_MS - performance.now()));
  };
  const button = (element, op) => {
    element.addEventListener('pointerdown', (e) => {
      if (e.button) return;
      capture(element, e);
      press(op);
    });
    for (const up of ['pointerup', 'pointercancel']) element.addEventListener(up, () => letGo(op));
    // From the keyboard, which presses no pointer.
    element.addEventListener('click', (e) => {
      if (e.detail) return;
      press(op);
      letGo(op);
    });
  };
  // In g, as the phone's own sensor has them: x to the right, y up, z out of the glass.
  let felt = '';
  const feel = (...g) => {
    if (canvas.inert) return;
    const [x, y, z] = g.map((along) => clamp(Math.round(along * 64), -128, 127));
    if (felt === (felt = `${[x, y, z]}`)) return;  // a phone that lies still tells it 60 times a second
    guest.M._spike_live(119, z & 255, x, y);
  };
  // Back and forth across gravity, then held as before. A phone's shake becomes this too: of a hand's own pushes, looked at
  // ten times a second, 3.1.3 takes few. So the strong ones wait until it is clear what they are.
  let shaking;
  const shake = () => {
    if (shaking) return;
    const start = performance.now(), roll = Number(canvas.dataset.turn ?? 0) * Math.PI / 180;
    shaking = setInterval(() => {
      const push = SHAKE_G * SHAKE[Math.floor((performance.now() - start) / PUSH_MS)];
      if (!isNaN(push)) return feel(push * Math.cos(roll) - Math.sin(roll), -push * Math.sin(roll) - Math.cos(roll), push / 2);
      clearInterval(shaking);
      shaking = null;
      tilt();
    }, 15);
  };

  const shell = document.createElement('div');
  shell.id = 'shell';
  const hasVolume = device.buttons.includes('volume');
  for (const [name, op] of [['Home', 'h'], ['Sleep', 'l'], ...(hasVolume ? [['Volume Up', '+'], ['Volume Down', '-']] : [])]) {
    const element = Object.assign(document.createElement('button'), { type: 'button', ariaLabel: name, className: name.toLowerCase().replace(' ', '-') });
    button(element, op);
    shell.append(element);
  }
  canvas.before(shell);
  // The iPhone's switch, which is at either end. On the page it is in two places.
  const switches = [];
  const ringer = (element) => {
    switches.push(element);
    element.ariaPressed = false;
    element.addEventListener('click', () => {
      const silent = element.ariaPressed !== 'true';
      for (const one of switches) one.ariaPressed = silent;
      send(silent ? 'id' : 'iu');
    });
    return element;
  };
  if (device.buttons.includes('ringer')) shell.append(ringer(Object.assign(document.createElement('button'), { type: 'button', ariaLabel: 'Silent', className: 'ringer' })));

  const home = document.getElementById('home'), more = document.createElement('button'), menu = document.createElement('div');
  button(home, 'h');
  Object.assign(more, { id: 'more', type: 'button', ariaLabel: 'More', popoverTargetElement: menu });
  Object.assign(menu, { id: 'menu', popover: 'auto' });
  const item = (text, does) => {
    const element = Object.assign(document.createElement('button'), { type: 'button', textContent: text });
    menu.append(element);
    if (does.length === 1) button(element, does);
    else element.onclick = does;
    return element;
  };
  item('Screenshot', () => takePicture(canvas, kindOf(device)).catch((e) => log(`page: screenshot: ${e}`)));
  const louder = hasVolume ? [item('Volume Up', '+'), item('Volume Down', '-')] : [];
  const onBody = [item('Sleep', 'l'), ...louder];
  if (device.buttons.includes('ringer')) onBody.push(ringer(item('Silent', () => {})));
  for (const element of onBody) element.className = 'on-body';
  if (!onPhone.matches && device.agent) item('Shake', shake);  // no iPhone OS before 2.0 tells an app of it
  home.after(more, menu);
  const picker = devicePicker(device, devices);
  more.after(picker);
  picker.hidden = devices.length < 2;
  menu.addEventListener('click', (e) => { if (e.target.matches('button') && !louder.includes(e.target)) menu.hidePopover(); });
  menu.addEventListener('beforetoggle', () => {
    const { top, bottom, left, right } = more.getBoundingClientRect(), above = top > innerHeight / 2 || right > innerWidth / 2;
    Object.assign(menu.style, above ? { inset: `auto ${innerWidth - right}px ${innerHeight - top + 8}px auto`, maxHeight: `${top - 16}px` }
      : { inset: `${bottom + 8}px auto auto ${left}px`, maxHeight: `${innerHeight - bottom - 16}px` });
  });

  const swings = new Swings();
  followMotion((...g) => {
    if (shaking) return;
    const count = swings.feel(g, performance.now());
    if (!count) feel(...g);
    else if (count === SWINGS) shake();
  }, log);

  const KEYS = { h: 'h', l: 'l', '=': '+', '+': '+', '-': '-' }, arrows = new Set();
  const roll = (from) => ((Number(canvas.dataset.turn ?? 0) + from + 540) % 360) - 180;
  const tilt = () => send('a', roll(25 * (arrows.has('ArrowLeft') - arrows.has('ArrowRight'))), 25 * (arrows.has('ArrowDown') - arrows.has('ArrowUp')));
  for (const type of ['keydown', 'keyup']) {
    addEventListener(type, (e) => {
      if (e.repeat || e.metaKey || e.ctrlKey || e.altKey || e.target.closest?.('#archive, #menu, #devices, #carrier')) return;
      const down = type === 'keydown';
      if (KEYS[e.key]) (down ? press : letGo)(KEYS[e.key]);
      if (e.key === 's' && down) shake();
      if (!e.key.startsWith('Arrow')) return;
      still(e);
      arrows[down ? 'add' : 'delete'](e.key);
      tilt();
    });
  }
}

// The picture as it is seen, in the iPod's own pixels: shared from a phone, saved on a computer.
// To the visitor: a phone can put pictures with its photos, if their tap is not too long ago.
export async function give(files) {
  if (matchMedia('(pointer: coarse)').matches && navigator.canShare?.({ files })) {
    const shared = await navigator.share({ files }).then(() => true, (e) => e.name === 'AbortError');
    if (shared) return;
  }
  for (const file of files) {
    const link = Object.assign(document.createElement('a'), { href: URL.createObjectURL(file), download: file.name });
    link.click();
    setTimeout(() => URL.revokeObjectURL(link.href), 60000);
  }
}
async function takePicture(canvas, kind) {
  const turned = Number(canvas.dataset.turn ?? 0), [w, h] = turned % 180 ? [canvas.height, canvas.width] : [canvas.width, canvas.height];
  const picture = new OffscreenCanvas(w, h), context = picture.getContext('2d');
  context.translate(w / 2, h / 2);
  context.rotate(-turned * Math.PI / 180);
  context.drawImage(canvas, -canvas.width / 2, -canvas.height / 2);
  const time = new Date(Date.now() - new Date().getTimezoneOffset() * 60000).toISOString().slice(0, 19).replace('T', ' at ').replaceAll(':', '.');
  await give([new File([await picture.convertToBlob({ type: 'image/png' })], `${kind} ${time}.png`, { type: 'image/png' })]);
}

// What a phone feels, which the iPod then feels, once a touch has let Safari ask for it.
function followMotion(feel, log) {
  const follow = ({ accelerationIncludingGravity }) => {
    const { x, y, z } = accelerationIncludingGravity ?? {};
    if (x != null) feel(x / GRAVITY, y / GRAVITY, z / GRAVITY);  // a computer has none
  };
  if (!window.DeviceMotionEvent?.requestPermission) {
    addEventListener('devicemotion', follow);
    return;
  }
  // Safari asks only from a finished tap: touchend or click, and not pointerup.
  const ask = (e) => !e.target.closest?.('#archive') && !document.getElementById('screen').inert && DeviceMotionEvent.requestPermission().then((answer) => {
    log(`page: motion ${answer}`);
    for (const type of ['touchend', 'click']) removeEventListener(type, ask, true);
    if (answer === 'granted') addEventListener('devicemotion', follow);
  }, (e) => log(`page: motion not asked: ${e}`));
  for (const type of ['touchend', 'click']) addEventListener(type, ask, true);
}
