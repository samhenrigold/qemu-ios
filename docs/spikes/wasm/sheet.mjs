// The apps beside the iPod: a sheet over it, closed at first, a sidebar where there is room for both, and a drawer where an
// iPod on its side takes the whole width of a short screen. It moves like UIKit's sheets: sheet-physics.mjs has the numbers.
import { computeDimRatio, MIN_SHEET_SWIPE_INTERVAL_MS, pickTargetDetent, resolveDetents, rubberBand, SPRING_DURATION_MS, SPRING_EASING,
  SPRING_EASING_HIGH_SPEED } from './sheet-physics.mjs';

const DETENTS = [{ id: 'medium', height: '52%', minViewportHeight: 620 }, { id: 'large', height: '90%' }];
const UNDIMMED = 'medium';  // up to there the iPod can be played
const GONE_MS = 360, FAST = 0.9;  // px/ms
const KEYBOARD_LEAST = 120;  // px that a phone's keyboard takes at least, and its bars do not

// BEHIND takes nothing while the sheet is over it, and DIM is what darkens it. ACROSS() tells whether the iPod is on its side.
export function makeSheet({ panel, content, dim, behind, across, onChange }) {
  const wide = matchMedia('(min-width: 760px)'), short = matchMedia('(max-height: 520px)');
  let isOpen = false, detent = UNDIMMED, height = 0, drag = null, mode, closing, before;
  const modeNow = () => (!wide.matches ? 'sheet' : short.matches && across() ? 'drawer' : 'docked');
  const detents = () => resolveDetents(DETENTS, innerHeight);
  const settled = (all) => all.find(({ id }) => id === detent) ?? all[0];

  function place(spring = SPRING_EASING) {
    const all = detents(), at = settled(all), most = all.at(-1).px, undimmed = all.find(({ id }) => id === UNDIMMED);
    mode = modeNow();
    if (!drag) height = at.px;
    const sheet = mode === 'sheet', dims = sheet ? computeDimRatio(height, all, UNDIMMED) : 1;
    const modal = isOpen && mode !== 'docked' && (!sheet || !undimmed || at.px > undimmed.px);
    document.body.dataset.library = isOpen ? mode : 'closed';
    panel.dataset.mode = mode;
    panel.classList.toggle('dragging', Boolean(drag));
    panel.style.transform = sheet && isOpen ? `translate3d(0, ${most - height}px, 0)` : '';
    for (const [name, value] of Object.entries({ most: `${most}px`, below: `${sheet ? most - at.px : 0}px`, spring, duration: `${SPRING_DURATION_MS}ms` })) panel.style.setProperty(`--${name}`, value);
    dim.style.opacity = isOpen && mode !== 'docked' ? dims : 0;
    dim.classList.toggle('takes', modal);
    behind.inert = modal;
    panel.role = modal ? 'dialog' : null;
    panel.ariaModal = modal || null;
  }

  function open(at = detent) {
    detent = at;
    if (isOpen) return place();
    clearTimeout(closing);
    before = document.activeElement;
    panel.hidden = false;
    place();
    void panel.offsetWidth;  // it comes from below
    isOpen = true;
    place();
    onChange(true);
  }
  function close() {
    if (!isOpen) return;
    isOpen = false;
    const held = panel.contains(document.activeElement);
    place();
    onChange(false);
    closing = setTimeout(() => {
      panel.hidden = true;
      if (held) before?.focus({ preventScroll: true });
    }, mode === 'docked' ? 0 : GONE_MS);
  }

  function pull(y) {
    const most = detents().at(-1).px, now = performance.now(), to = drag.from + drag.y - y;
    drag.speed = (y - drag.last) / Math.max(now - drag.at, 1);
    drag.last = y;
    drag.at = now;
    height = to > most ? most + rubberBand(to - most) : Math.max(0, to);
    place();
  }
  const begin = (y, speed = 0) => ({ from: height, y, last: y, at: performance.now(), speed });
  function letGo() {
    const { speed } = drag, target = pickTargetDetent({ currentHeight: height, velocityY: speed, resolvedDetents: detents(), dismissible: true });
    drag = null;
    if (!target) return close();
    detent = target.id;
    place(Math.abs(speed) >= FAST ? SPRING_EASING_HIGH_SPEED : SPRING_EASING);
  }

  // A touch that starts on the list scrolls it, and moves the sheet when the list is at its top and is pulled further down.
  // Only a touchmove that is not passive can take a scroll from Safari, so these are not pointer events.
  let touch = null, scrolled = { at: -Infinity, top: 0 };
  const canScroll = () => content.scrollHeight > content.clientHeight + 1, atTop = () => content.scrollTop <= 0.5;
  content.addEventListener('scroll', () => {
    if (content.scrollTop > 1 || scrolled.top > 1) scrolled.at = performance.now();
    scrolled.top = content.scrollTop;
  }, { passive: true });
  panel.addEventListener('touchstart', (e) => {
    if (mode !== 'sheet' || e.touches.length !== 1) return;
    const [{ identifier, clientY }] = e.touches, inside = content.contains(e.target);
    touch = { identifier, from: clientY, last: clientY, does: inside ? null : 'pull' };
    if (!inside) drag = begin(clientY);
  }, { passive: true });
  panel.addEventListener('touchmove', (e) => {
    const now = touch && [...e.touches].find((t) => t.identifier === touch.identifier);
    if (!now) return;
    const y = now.clientY, down = y > touch.last;
    touch.last = y;
    if (!touch.does) {
      if (Math.abs(y - touch.from) < 3) return;
      const flown = performance.now() - scrolled.at < MIN_SHEET_SWIPE_INTERVAL_MS && scrolled.top > 4;
      touch.does = !canScroll() || (y > touch.from && atTop() && !flown) ? 'pull' : 'scroll';
    } else if (touch.does === 'scroll' && down && atTop()) touch.does = 'pull';
    if (touch.does !== 'pull') return;
    drag ??= begin(y);
    if (e.cancelable) e.preventDefault();
    pull(y);
  }, { passive: false });
  for (const up of ['touchend', 'touchcancel']) {
    panel.addEventListener(up, (e) => {
      if (!touch || [...e.touches].some((t) => t.identifier === touch.identifier)) return;
      touch = null;
      if (drag) letGo();
    }, { passive: true });
  }
  // A mouse or a pen moves it by what is above the list.
  let pointer = null, pulled = false;
  panel.addEventListener('pointerdown', (e) => {
    if (mode !== 'sheet' || e.pointerType === 'touch' || e.button || content.contains(e.target) || e.target.closest('input, select')) return;
    pointer = e.pointerId;
    pulled = false;
    drag = begin(e.clientY);
  });
  panel.addEventListener('pointermove', (e) => {
    if (e.pointerId !== pointer || (!pulled && Math.abs(e.clientY - drag.y) < 5)) return;
    if (!pulled) panel.setPointerCapture(pointer);
    pulled = true;
    pull(e.clientY);
  });
  panel.addEventListener('click', (e) => { if (pulled) e.stopPropagation(); pulled = false; }, true);  // it was a pull
  for (const up of ['pointerup', 'pointercancel']) {
    panel.addEventListener(up, (e) => {
      if (e.pointerId !== pointer) return;
      pointer = null;
      letGo();
    });
  }

  // The height of the window stays when a phone's keyboard comes. The list ends above that, and Safari's scroll to the field
  // is taken back.
  const fit = () => {
    const covered = innerHeight - visualViewport.height;
    if (visualViewport.scale !== 1) return;
    if (scrollY) scrollTo(0, 0);
    panel.style.setProperty('--keyboard', `${covered > KEYBOARD_LEAST ? Math.round(covered) : 0}px`);
    place();
  };
  for (const type of ['resize', 'scroll']) visualViewport.addEventListener(type, fit);
  addEventListener('resize', fit);
  for (const query of [wide, short]) query.addEventListener('change', fit);
  addEventListener('keydown', (e) => {
    if (e.key !== 'Escape' || !isOpen || mode === 'docked') return;
    e.preventDefault();
    close();
  });
  dim.addEventListener('click', close);
  place();
  return { open, close, toggle: () => (isOpen ? close() : open(UNDIMMED)), grow: () => open(detent === 'large' ? UNDIMMED : 'large'), covers: () => isOpen && mode !== 'docked' };
}
