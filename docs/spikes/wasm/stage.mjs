// The page around the iPod: the bar above it, its frame, how large and which way up it is, and the sheet with the apps.
import { GLASS } from './controls.mjs';
import { devicePicker } from './devices.mjs';
import { makeSheet } from './sheet.mjs';
import { SPRING_DURATION_MS, SPRING_EASING } from './sheet-physics.mjs';

const ZOOMS = ['0.5', '1', '2'];
// What the visitor chose, for the next page too: another device is one.
export const view = { zoom: 'fit', bezels: true, auto: true };
try {
  Object.assign(view, JSON.parse(localStorage.view ?? '{}'));
} catch {}
const choose = (change) => {
  Object.assign(view, change);
  try {
    localStorage.view = JSON.stringify(view);
  } catch {}
  fitScreen();
};

// The device around its picture, in the picture's points, and where in it the picture's middle is. In ipod-frame.png,
// 737 x 1318, the picture's 480 points are 905 high. iphone-frame.png is the Mac app's (Board.swift), and has one pixel for
// each point. archive.css draws the first iPod touch.
const POINT = 905 / 480;
const BODIES = {
  'ipod-touch': { width: 737 / POINT, height: 1318 / POINT, x: 372 / POINT, y: 659.5 / POINT },
  'ipod-touch-1': { width: 395, height: 706, x: 197.5, y: 353 },
  iphone: { width: 383, height: 729, x: 193, y: 370 },
};
const AROUND = [20, 12], HOME = 66;  // px beside and above the iPod, and for a Home button of its own
const NEARLY = 0.9;  // so much of the most it could be is large enough, where that makes it sharp

// How large the picture is in that room, and where its middle is from the middle of the iPod, upright. It is sharp where
// each of its pixels gets a whole number of the screen's.
export function arrange([width, height], body, turned, zoom, ratio) {
  const across = turned % 180 !== 0, home = body ? 0 : HOME, { width: w, height: h, x, y } = body || { ...GLASS, x: GLASS.width / 2, y: GLASS.height / 2 };
  const fit = across ? Math.min((width - home) / h, height / w) : Math.min(width / w, (height - home) / h);
  const pixels = ratio * (zoom === 'fit' ? fit : zoom), whole = Math.floor(pixels + 0.01), sharp = whole > 0 && whole >= pixels * (zoom === 'fit' ? NEARLY : 0.99);
  const scale = (sharp ? whole : pixels) / ratio;
  return { scale, sharp, box: (across ? [h, w] : [w, h]).map((n) => n * scale), off: [x - w / 2, y - h / 2].map((n) => n * scale) };
}

// data-turn is how far the iPod is turned (hooks.mjs).
export function fitScreen() {
  const canvas = document.getElementById('screen'), glass = canvas.parentElement, around = document.getElementById('view');
  if (!around?.clientWidth) return;
  around.style.overflow = view.zoom === 'fit' ? 'hidden' : 'auto';  // the buttons stand out from the frame
  const ratio = devicePixelRatio, turned = Number(canvas.dataset.turn ?? 0), body = view.bezels && BODIES[document.body.dataset.body];
  const { paddingLeft, paddingRight, paddingTop, paddingBottom } = getComputedStyle(around), px = (...lengths) => lengths.reduce((sum, length) => sum - parseFloat(length), 0);
  const room = [around.clientWidth + px(paddingLeft, paddingRight) - AROUND[0], around.clientHeight + px(paddingTop, paddingBottom) - AROUND[1]];
  const { scale, sharp, box, off } = arrange(room, body, turned, view.zoom, ratio), angle = -turned * Math.PI / 180;
  document.body.classList.toggle('with-body', Boolean(body));
  document.body.dataset.across = { 90: 'left', 270: 'right' }[turned] ?? '';
  for (const [name, n] of Object.entries(body || {})) glass.style.setProperty(`--${name}`, n);
  glass.style.setProperty('--pixel', `${scale}px`);
  glass.style.setProperty('--turn', `${turned > 180 ? 360 - turned : -turned}deg`);
  const [width, height] = [GLASS.width, GLASS.height].map((n) => n * scale), [x, y] = [off[0] * Math.cos(angle) - off[1] * Math.sin(angle), off[0] * Math.sin(angle) + off[1] * Math.cos(angle)];
  Object.assign(glass.style, { width: `${box[0]}px`, height: `${box[1]}px` });
  glass.style.setProperty('--x-middle', `${box[0] / 2 + x}px`);
  glass.style.setProperty('--y-middle', `${box[1] / 2 + y}px`);
  Object.assign(canvas.style, { width: `${width}px`, height: `${height}px`, imageRendering: sharp ? 'pixelated' : 'auto' });
  document.getElementById('hold').classList.toggle('narrow', around.clientWidth - document.getElementById('hold').offsetWidth <= 96);
  // It turns around the middle of the iPod, and its edges fall between two of the screen's pixels.
  canvas.style.transformOrigin = `${width / 2 - off[0]}px ${height / 2 - off[1]}px`;
  const at = glass.getBoundingClientRect(), seen = turned % 180 ? [height, width] : [width, height];
  const even = (start) => (Math.round(start * ratio) - start * ratio) / ratio;
  const [right, down] = [at.x + box[0] / 2 + x - seen[0] / 2, at.y + box[1] / 2 + y - seen[1] / 2].map(even);
  canvas.style.translate = `${box[0] / 2 + off[0] - width / 2 + right}px ${box[1] / 2 + off[1] - height / 2 + down}px`;
}

const icon = (paths) => `<svg viewBox="0 0 20 20" fill="none" stroke="currentColor" stroke-width="1.5" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true">${paths}</svg>`;
const ICONS = {
  add: icon('<path d="M10 4.5v11M4.5 10h11" stroke-width="1.8"/>'),
  side: icon('<rect x="3" y="3.5" width="14" height="13" rx="2.5"/><path d="M12.2 3.5v13"/>'),
  more: icon('<path d="M5 10h.01M10 10h.01M15 10h.01" stroke-width="2.8"/>'),
  keyboard: icon('<rect x="2.5" y="5" width="15" height="10" rx="2"/><path d="M5.5 8h.01M8.5 8h.01M11.5 8h.01M14.5 8h.01M7 12h6"/>'),
  turn: icon('<rect x="6.2" y="3.8" width="7.6" height="12.4" rx="1.7"/><path d="M15.8 6.8a6.2 6.2 0 0 0-2.6-2.6M15.8 4.4V7h-2.6" stroke-width="1.4"/>'),
};
const create = (tag, properties, ...children) => {
  const element = Object.assign(document.createElement(tag), properties);
  element.append(...children);
  return element;
};
const round = (id, ariaLabel, innerHTML) => create('button', { id, type: 'button', className: 'round', ariaLabel, innerHTML });

function zoomPicker() {
  const shown = create('span', { ariaHidden: true }), picker = create('select', { ariaLabel: 'Zoom' }, ...ZOOMS.map((zoom) => new Option(`${zoom}×`, zoom)), document.createElement('hr'), new Option('Zoom to Fit', 'fit'));
  if (!ZOOMS.includes(view.zoom)) view.zoom = 'fit';
  const show = () => { shown.textContent = view.zoom === 'fit' ? 'Fit' : `${view.zoom}×`; };
  picker.value = view.zoom;
  picker.onchange = () => {
    choose({ zoom: picker.value });
    show();
    const around = document.getElementById('view');
    around.scrollTo((around.scrollWidth - around.clientWidth) / 2, (around.scrollHeight - around.clientHeight) / 2);
  };
  show();
  return create('div', { id: 'zoom', className: 'pill' }, shown, picker);
}

// By hand: hooks.mjs turns the iPod. Once more in the same direction brings it upright.
const turnBy = (to) => {
  const canvas = document.getElementById('screen');
  canvas.dispatchEvent(new CustomEvent('turn', { detail: Number(canvas.dataset.turn ?? 0) === to ? 0 : to }));
};

// SIDE has the apps. A device that had no App Store has none, and gets null for the sheet.
export function layOut({ device, devices }, side) {
  const body = document.body, byId = (id) => document.getElementById(id), screen = byId('screen'), menu = byId('menu');
  const glass = create('div', { id: 'glass' }, ...['shell', 'screen', 'coming', 'failed'].map(byId)), turn = round('rotate', 'Rotate', ICONS.turn);
  Object.assign(screen, { role: 'img', ariaLabel: device.name });
  glass.style.setProperty('--spring', SPRING_EASING);
  glass.style.setProperty('--duration', `${SPRING_DURATION_MS}ms`);
  turn.onclick = () => turnBy(screen.dataset.turn % 180 ? Number(screen.dataset.turn) : 90);
  const around = create('div', { id: 'view' }, create('div', { id: 'hold' }, glass, byId('home'), turn));
  const keyboard = round('keyboard', 'Keyboard', ICONS.keyboard), library = round('library', 'App Library', ICONS.add + ICONS.side), more = byId('more');
  keyboard.hidden = true;
  library.hidden = !side;
  more.className = 'round';
  more.innerHTML = ICONS.more;
  const bar = create('header', { id: 'bar' }, devicePicker(device, devices), create('div', {}, keyboard, zoomPicker(), library, more));
  const main = create('main', { id: 'device' }, create('div', { id: 'stage' }, bar, around), menu);
  const sheet = create('div', { id: 'sheet' }, create('div', { id: 'dim' }), ...(side ? [side] : []));
  body.prepend(main, sheet);

  const bezels = create('button', { type: 'button' }), auto = create('button', { type: 'button' });
  const say = () => {
    bezels.textContent = view.bezels ? 'Hide Bezels' : 'Show Bezels';
    auto.textContent = view.auto ? 'Disable Auto-Rotate' : 'Enable Auto-Rotate';
  };
  bezels.onclick = () => { choose({ bezels: !view.bezels }); say(); };
  auto.onclick = () => {
    choose({ auto: !view.auto });
    say();
    screen.dispatchEvent(new CustomEvent('turn'));
  };
  say();
  menu.prepend(...(BODIES[body.dataset.body] ? [bezels] : []), auto, ...[['Rotate Left', 90], ['Rotate Right', 270]].map(([textContent, to]) => create('button', { type: 'button', textContent, onclick: () => turnBy(to) })), document.createElement('hr'));

  new ResizeObserver(() => requestAnimationFrame(fitScreen)).observe(around);
  // The iPod's keyboard is the phone's, which leaves the iPod the rest of the window. The one for a search covers it.
  const typed = () => document.activeElement?.id === 'typed';
  const fit = () => {
    if (visualViewport.scale !== 1) return;
    if (scrollY) scrollTo(0, 0);
    body.style.setProperty('--tall', typed() && innerHeight - visualViewport.height > 1 ? `${visualViewport.height}px` : '100dvh');
  };
  for (const type of ['resize', 'scroll']) visualViewport.addEventListener(type, fit);
  for (const type of ['focusin', 'focusout']) addEventListener(type, fit);

  if (!side) return null;
  side.hidden = true;
  const across = () => Number(screen.dataset.turn ?? 0) % 180 !== 0;
  const apps = makeSheet({ panel: side, content: side.querySelector('#list'), dim: sheet.firstChild, behind: main, across, onChange: (is) => { library.ariaExpanded = is; } });
  library.ariaExpanded = false;
  library.onclick = apps.toggle;
  addEventListener('focusin', () => { if (typed() && apps.covers()) apps.close(); });
  return apps;
}
