// The iPod in the visitor's hands: fingers on the glass, a computer's trackpad and keys, tilt and shake, and the buttons.
// Places on the glass are the guest's: 320 by 480, upright however the picture is turned.

const FINGERS = 5;            // the digitizer's
const PRESS_MS = 100;         // the guest looks that long before it takes a button for pressed
const PINCH_APART = 0.12, PINCH_LEAST = 0.01, PINCH_MOST = 0.6;  // of the width, from the middle: the Mac app's
const WHEEL_ENDS = 120;       // ms without a wheel event: the browser does not tell that the fingers left
const clamp = (value, least, most) => Math.min(Math.max(value, least), most);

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
      const along = Math.abs(dx) >= Math.abs(dy) ? 0 : 1, half = [160, 240][along], ahead = [dx, dy][along] > 0 ? Math.min : Math.max;
      this.#point[along] = ahead(at[along], half);
      steps.push(['d', ...this.#point]);
    }
    const [x, y] = [this.#point[0] + dx, this.#point[1] + dy];
    this.#point = [clamp(x, 0, 319), clamp(y, 0, 479)];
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

// A shake is two hard pushes a moment apart; putting the phone down is one.
export class Shake {
  #first = -Infinity;
  #shaken = -Infinity;

  felt(force, now) {
    if (force < 14 || now - this.#shaken < 1500) return false;
    const since = now - this.#first;
    if (since < 80) return false;
    this.#first = now;
    if (since > 600) return false;
    this.#first = -Infinity;
    this.#shaken = now;
    return true;
  }
}

export function takeControls(M, log) {
  const canvas = document.getElementById('screen'), fingers = new Fingers();
  const send = (op, x = 0, y = 0) => M._spike_live(op.charCodeAt(0), op.charCodeAt(1) || 0, Math.round(x), Math.round(y));
  const at = (e) => [e.offsetX * 320 / canvas.clientWidth, e.offsetY * 480 / canvas.clientHeight];
  const finger = (phase, id, x, y) => {
    const n = phase === 'd' ? fingers.press(id) : phase === 'u' ? fingers.release(id) : fingers.of(id);
    if (n >= 0) send(`${phase}${n}`, clamp(x, 0, 319), clamp(y, 0, 479));
  };
  const still = (e) => e.preventDefault();

  canvas.addEventListener('pointerdown', (e) => {
    if (e.button) return;
    canvas.setPointerCapture(e.pointerId);
    finger('d', e.pointerId, ...at(e));
  });
  canvas.addEventListener('pointermove', (e) => finger('m', e.pointerId, ...at(e)));
  for (const up of ['pointerup', 'pointercancel']) canvas.addEventListener(up, (e) => finger('u', e.pointerId, ...at(e)));

  // The trackpad's pinch: Chrome's is a wheel with Ctrl, Safari's its own events, which a phone sends as well.
  let apart = 0, middle, ending;
  const pinch = (phase) => {
    for (const side of [-1, 1]) finger(phase, `pinch${side}`, middle[0] + side * apart * 320, middle[1]);
    if (phase === 'u') apart = 0;
  };
  const pinchTo = (e, width) => {
    const starts = !apart;
    if (starts) middle = at(e);
    if (starts) apart = PINCH_APART;
    if (starts) pinch('d');
    apart = clamp(width(apart), PINCH_LEAST, PINCH_MOST);
    pinch('m');
  };
  const pinchEnds = () => { if (apart) pinch('u'); };
  const onPhone = matchMedia('(pointer: coarse)');
  for (const type of ['gesturestart', 'gesturechange', 'gestureend']) {
    canvas.addEventListener(type, (e) => {
      still(e);
      if (onPhone.matches) return;
      if (type === 'gestureend') pinchEnds();
      else pinchTo(e, () => PINCH_APART * e.scale);
    });
  }

  const stroke = new Stroke();
  const drag = (steps) => steps.forEach(([phase, x, y]) => finger(phase, 'scroll', x, y));
  canvas.addEventListener('wheel', (e) => {
    still(e);
    clearTimeout(ending);
    if (e.ctrlKey) {
      pinchTo(e, (now) => now * Math.exp(-clamp(e.deltaY, -25, 25) / 100));
      ending = setTimeout(pinchEnds, WHEEL_ENDS);
      return;
    }
    const line = e.deltaMode ? 16 : 1, scale = canvas.clientWidth / 320 / line, turn = Number(canvas.dataset.turn ?? 0) * Math.PI / 180;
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
      element.setPointerCapture(e.pointerId);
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
  const shake = () => send('j');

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
  item('Sleep', 'l');
  const louder = [item('Volume Up', '+'), item('Volume Down', '-')];
  if (!onPhone.matches) item('Shake', shake);
  home.after(more, menu);
  menu.addEventListener('click', (e) => { if (e.target !== menu && !louder.includes(e.target)) menu.hidePopover(); });
  menu.addEventListener('beforetoggle', () => {
    const { top, right } = more.getBoundingClientRect();
    Object.assign(menu.style, { right: `${innerWidth - right}px`, bottom: `${innerHeight - top + 8}px`, maxHeight: `${top - 16}px` });
  });

  followMotion(send, shake, log);

  const KEYS = { h: 'h', l: 'l', '=': '+', '+': '+', '-': '-' }, arrows = new Set();
  const roll = (from) => ((Number(canvas.dataset.turn ?? 0) + from + 540) % 360) - 180;
  const tilt = () => send('a', roll(25 * (arrows.has('ArrowLeft') - arrows.has('ArrowRight'))), 25 * (arrows.has('ArrowDown') - arrows.has('ArrowUp')));
  for (const type of ['keydown', 'keyup']) {
    addEventListener(type, (e) => {
      if (e.repeat || e.metaKey || e.ctrlKey || e.altKey || e.target.closest?.('#archive, #menu')) return;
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

// A phone's own tilt and shake, once a touch has let Safari ask for them. The angles are the inverse of
// include/hw/arm/ipod-attitude.h.
function followMotion(send, shake, log) {
  const degrees = (a) => Math.round(a * 180 / Math.PI), shaken = new Shake();
  let last = '';
  const follow = ({ acceleration, accelerationIncludingGravity, timeStamp }) => {
    const { x, y, z } = accelerationIncludingGravity ?? {}, g = Math.hypot(x, y, z);
    if (x == null) return;  // a computer's
    if (shaken.felt(acceleration?.x == null ? Math.abs(g - 9.81) : Math.hypot(acceleration.x, acceleration.y, acceleration.z), timeStamp)) shake();
    if (!g) return;
    const angles = [degrees(Math.atan2(-x, -y)), degrees(Math.asin(-z / g))];
    if (`${angles}` !== last) send('a', ...angles);
    last = `${angles}`;
  };
  if (!window.DeviceMotionEvent?.requestPermission) {
    addEventListener('devicemotion', follow);
    return;
  }
  // Safari asks only from a finished tap: touchend or click, and not pointerup.
  const ask = (e) => !e.target.closest?.('#archive') && DeviceMotionEvent.requestPermission().then((answer) => {
    log(`page: motion ${answer}`);
    for (const type of ['touchend', 'click']) removeEventListener(type, ask, true);
    if (answer === 'granted') addEventListener('devicemotion', follow);
  }, (e) => log(`page: motion not asked: ${e}`));
  for (const type of ['touchend', 'click']) addEventListener(type, ask, true);
}
