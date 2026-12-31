// legacystore.app's whole archive beside the iPod: a sidebar, or on a narrow screen a sheet to drag up. Its answers hold only
// what this iPod runs, so nothing else is listed: it could not be installed, and most of the archive is made for later ones.
import { download } from './apps.mjs';
import { refusal } from './ipa.mjs';

const IPOD = 'device=iPod2,1&os=3.1.3&limit=50';
const TYPING_MS = 300, FLYING_MS = 100;  // typing has stopped, and the list has slowed down enough to look at
const PAGES_KEPT = 6;
const MOST = 512 << 20;  // bytes of an .ipa, which the page holds in memory
const NOT_INSTALLED = 7;  // SBSLaunchApplicationWithIdentifier's

const MARKUP = `
  <header>
    <button id="grabber" type="button" aria-label="Apps" aria-controls="list"></button>
    <form role="search">
      <input type="search" name="q" placeholder="Search" aria-label="Search" autocomplete="off" autocapitalize="off" enterkeyhint="search">
      <select name="genre" aria-label="Genre"><option value="">All Genres</option></select>
    </form>
  </header>
  <div id="list"><ul role="list"></ul><p id="message"></p></div>
  <p id="said" role="status"></p>`;

export function showArchive(guest, { archive, symbols, env }, log, collectGarbage) {
  const complain = (e) => log(`page: ${e.stack ?? e}`);
  const body = document.body, side = document.createElement('aside');
  side.id = 'archive';
  side.setAttribute('aria-label', 'Apps');
  side.innerHTML = MARKUP;
  layOut(side);
  const form = side.querySelector('form'), list = side.querySelector('#list'), rows = list.querySelector('ul'), message = side.querySelector('#message');

  // What an app's button says, by its bundle: Install where there is nothing here.
  const states = new Map(), stateOf = (app) => states.get(app.bundle_id) ?? { text: 'Install' };
  function say(app, state) {
    states.set(app.bundle_id, state);
    for (const row of shown.values()) if (row.app?.bundle_id === app.bundle_id) label(row);
    if (state.about || state.text === 'Open') side.querySelector('#said').textContent = `${app.name}: ${state.about ?? state.text}`;
  }

  // The pages of the present search. Only the last few used keep their apps: the browser's cache has the others.
  let pages, next, search, loading;
  const count = () => { const last = pages.at(-1); return last.start + last.size; };
  async function load(page, how) {
    const reply = await fetch(page.url, { signal: search.signal, cache: how });
    if (!reply.ok) throw new Error(`${page.url}: ${reply.status}`);
    const { apps, next_url } = await reply.json();
    page.used = performance.now();
    page.apps = apps.map(({ name, developer, bundle_id, ipa_id, icon_url, size, sha1 }) => ({ name, developer, bundle_id, ipa_id, icon_url, size, sha1 }));
    return next_url;
  }
  function start() {
    search?.abort();
    search = new AbortController();
    const url = new URL(`${archive}/api/emulator/apps?${IPOD}`, location);
    for (const [name, value] of new FormData(form)) if (value.trim()) url.searchParams.set(name, value.trim());
    url.searchParams.set('cursor', '');
    pages = [{ start: 0, size: 0 }];
    next = url.href;
    for (const row of shown.values()) row.remove();
    shown.clear();
    list.scrollTop = 0;
    loading = false;
    message.textContent = '';
    show();
  }
  async function more() {
    const { signal } = search, page = { url: next, start: count() };
    loading = true;
    try {
      const following = await load(page);
      if (signal.aborted) return;
      page.size = page.apps.length;
      pages.push(page);
      next = following;
      if (!next && !count()) message.textContent = 'No Results';
      loading = false;
      show();
    } catch (e) {
      if (signal.aborted) return;
      complain(e);
      const again = document.createElement('button');
      again.textContent = 'Try Again';
      again.onclick = () => {
        message.textContent = '';
        more();
      };
      message.replaceChildren(again);
    }
  }
  function appAt(index) {
    const page = pages.findLast((p) => p.start <= index);
    page.used = performance.now();
    if (!page.apps && !page.asked) page.asked = load(page, 'force-cache').then(show, (e) => { if (e.name !== 'AbortError') complain(e); }).finally(() => { page.asked = null; });
    return page.apps?.[index - page.start];
  }

  const shown = new Map();
  let slowing;
  function show() {
    const height = parseFloat(getComputedStyle(document.documentElement).fontSize) * 4;
    const first = Math.floor(list.scrollTop / height), end = list.clientHeight >= height ? Math.ceil((list.scrollTop + list.clientHeight) / height) : first;
    rows.style.height = `${count() * height}px`;
    for (const [index, row] of shown) {
      if ((index >= first && index < end) || row.contains(document.activeElement)) continue;
      row.remove();
      shown.delete(index);
    }
    for (let index = first; index < Math.min(end, count()); index++) {
      const row = shown.get(index) ?? newRow(index), app = appAt(index);
      row.style.top = `${index * height}px`;
      if (app && !row.app) fill(row, app);
    }
    const kept = pages.filter((p) => p.apps).sort((a, b) => b.used - a.used);
    for (const page of kept.slice(PAGES_KEPT)) page.apps = null;
    if (end > first && end >= count() && next && !loading) more();
    slowing ??= setTimeout(showIcons, FLYING_MS, list.scrollTop);
  }
  function showIcons(from) {
    slowing = null;
    if (Math.abs(list.scrollTop - from) > list.clientHeight / 4) return show();
    for (const { app, firstChild: icon } of shown.values()) if (app?.icon_url && !icon.src) icon.src = app.icon_url;
  }
  function newRow(index) {
    const row = document.createElement('li');
    row.innerHTML = '<img alt="" width="48" height="48"><div><div class="name"></div><div class="about"></div></div><button type="button" hidden></button>';
    row.ariaPosInSet = index + 1;
    row.ariaSetSize = -1;
    shown.set(index, row);
    // In the order of the list, for the keyboard and VoiceOver.
    rows.insertBefore(row, [...rows.children].find((r) => r.ariaPosInSet > index + 1) ?? null);
    return row;
  }
  function fill(row, app) {
    row.app = app;
    row.querySelector('.name').textContent = app.name;
    const button = row.querySelector('button'), icon = row.querySelector('img');
    button.hidden = false;
    button.onclick = () => {
      const { text, busy } = stateOf(app);
      if (!busy) (text === 'Open' ? open(app) : install(app)).catch(complain);
    };
    icon.onerror = () => { icon.hidden = true; };
    label(row);
  }
  function label(row) {
    const { text, about, busy, disabled } = stateOf(row.app), button = row.querySelector('button');
    button.textContent = text;
    button.disabled = Boolean(disabled);
    button.ariaDisabled = Boolean(busy);  // disabled would take the keyboard's focus away for as long as it installs
    button.setAttribute('aria-label', `${text} ${row.app.name}`);
    row.querySelector('.about').textContent = about ?? row.app.developer ?? '';
  }

  let last = Promise.resolve(), tool, system;
  const read = async (url) => {
    const reply = await fetch(url);
    if (!reply.ok) throw new Error(`${url}: ${reply.status}`);
    return new Uint8Array(await reply.arrayBuffer());
  };
  async function install(app) {
    if (app.size > MOST) return say(app, { text: 'Install', about: 'Too large', disabled: true });
    const stream = guest.newStream(), begun = performance.now(), seconds = () => ((performance.now() - begun) / 1000).toFixed(1);
    const first = ![...states.values()].some(({ text }) => text === 'Open');
    say(app, { text: 'Waiting', busy: true });
    const placed = guest.agent(`dlicon add ${stream}`).then(() => first && guest.showIcon()).catch(complain);
    let reason, got;
    const getApp = async (onProgress) => {
      const ipa = await download({ ...app, url: `${archive}/api/emulator/ipa/${app.ipa_id}` }, (part) => {
        onProgress(part);
        say(app, { text: `${Math.floor(part * 100)}%`, busy: true });
      });
      got = seconds();
      say(app, { text: 'Installing', busy: true });
      system ??= symbols && new Set(new TextDecoder().decode(await read(symbols)).split('\n'));
      reason = await refusal(ipa, system).catch((e) => {
        complain(e);
        return 'Damaged';
      });
      if (reason) throw new Error(reason);
      return ipa;
    };
    try {
      tool ??= await read(`/f${env.IT_INSTALL}`);
      const turn = last.then(() => guest.install(stream, getApp, tool));
      last = turn.catch(() => {});
      const said = await turn;
      say(app, { text: 'Open' });
      log(`page: installed ${app.name} (${app.ipa_id}, ${app.size} bytes): downloaded, installed at ${got}, ${seconds()} s; ${said}`);
    } catch (e) {
      log(`page: ${app.name} (${app.ipa_id}): ${e.stack}`);
      say(app, reason ? { text: 'Install', about: reason, disabled: true } : { text: 'Try Again', about: got ? 'Could not be installed' : 'Could not be downloaded' });
    }
    await placed;
    await guest.agent(`dlicon cancel ${stream}`).catch(complain);
    if (app.size > 32 << 20) collectGarbage();
  }
  async function open(app) {
    const op = `launch ${app.bundle_id}`;
    await guest.agent(op).catch((e) => {
      if (!e.message.startsWith(`${op}: ${NOT_INSTALLED} `)) throw e;
      states.delete(app.bundle_id);  // deleted on the Home screen
      say(app, stateOf(app));
    });
  }

  async function listGenres() {
    const reply = await fetch(`${archive}/api/v1/genres`), { data } = await reply.json();
    const options = (genres) => genres.toSorted((a, b) => a.name.localeCompare(b.name)).map((g) => new Option(g.name, g.genre_id));
    const isGame = (g) => g.apple_genre_id?.startsWith('70'), games = document.createElement('optgroup');
    games.label = 'Games';
    games.append(...options(data.filter(isGame)));
    form.genre.append(...options(data.filter((g) => !isGame(g))), games);
  }

  let typing;
  const now = () => {
    clearTimeout(typing);
    start();
  };
  form.q.oninput = () => {
    clearTimeout(typing);
    typing = setTimeout(start, TYPING_MS);
  };
  form.genre.onchange = now;
  form.onsubmit = (e) => {
    e.preventDefault();
    form.q.blur();
    now();
  };
  list.addEventListener('scroll', show, { passive: true });
  new ResizeObserver(show).observe(list);
  start();
  listGenres().catch(complain);
}

// The iPod in a box of its own, and the sheet's two heights: its header alone, or all that a playable iPod leaves.
function layOut(side) {
  const body = document.body, device = document.createElement('main'), inner = document.createElement('div'), glass = document.createElement('div');
  const header = side.querySelector('header'), grabber = side.querySelector('#grabber'), input = side.querySelector('input');
  device.id = 'device';
  glass.id = 'glass';
  device.append(inner);
  inner.append(glass, document.getElementById('home'));
  const screen = document.getElementById('screen');
  screen.role = 'img';
  screen.ariaLabel = 'iPod';
  glass.append(screen);
  body.prepend(device, side);
  body.classList.add('with-archive');
  new ResizeObserver(() => requestAnimationFrame(() => dispatchEvent(new Event('resize')))).observe(glass);

  let up = false, sheet = 0, drag;
  const tall = () => visualViewport.height;
  const lowest = () => header.offsetHeight + parseFloat(getComputedStyle(side.querySelector('#list')).paddingBottom);
  const highest = () => {
    const playable = 480 * Math.ceil(devicePixelRatio / 2) / devicePixelRatio;
    return Math.max(tall() - playable - 16, tall() / 2);
  };
  const set = (height) => body.style.setProperty('--sheet', `${sheet = height}px`);
  function settle(to = up) {
    up = to;
    grabber.ariaExpanded = up;
    set(up ? highest() : lowest());
  }
  // What the phone's keyboard leaves, which Safari also scrolls the page to. Not what a pinch shows.
  function fit() {
    if (visualViewport.scale !== 1) return;
    body.style.top = `${visualViewport.offsetTop}px`;
    body.style.setProperty('--tall', `${tall()}px`);
    settle();
  }
  for (const type of ['resize', 'scroll']) visualViewport.addEventListener(type, fit);
  new ResizeObserver(() => settle()).observe(header);
  fit();

  grabber.onclick = () => settle(!up);
  input.onfocus = () => settle(true);
  header.addEventListener('pointerdown', (e) => {
    if (e.isPrimary && getComputedStyle(grabber).display !== 'none') drag = { from: sheet, y: e.clientY, last: e.clientY, down: false };
  });
  header.addEventListener('pointermove', (e) => {
    if (!drag || !e.isPrimary) return;
    if (!drag.moving && Math.abs(e.clientY - drag.y) < 8) return;
    if (!drag.moving) {
      drag.moving = true;
      header.setPointerCapture(e.pointerId);
      body.classList.add('dragging');
    }
    if (e.clientY !== drag.last) drag.down = e.clientY > drag.last;
    drag.last = e.clientY;
    set(Math.min(highest(), Math.max(lowest(), drag.from + drag.y - e.clientY)));
  });
  for (const type of ['pointerup', 'pointercancel']) {
    header.addEventListener(type, () => {
      if (drag?.moving) {
        body.classList.remove('dragging');
        settle(!drag.down);
      }
      drag = null;
    });
  }
}
