// legacystore.app's whole archive beside the iPod: a sidebar, or on a narrow screen a sheet to drag up. Its answers hold only
// what this iPod runs: most of the archive is made for later ones. A search ends with what only another device here runs.
import { download, GAVE_WAY } from './apps.mjs';
import { appsPlace } from './keep.mjs';
import { SYSTEM } from './rescue.mjs';
import { GLASS } from './controls.mjs';
import { address, goTo, nameOf, newest, othersWithApps, whyNot } from './devices.mjs';
import { refusal } from './ipa.mjs';

const BUILT_FOR = { armv6: 6, armv7: 9 };  // by the cpusubtype that runs it, as device.cpu
const TYPING_MS = 300, FLYING_MS = 100;  // typing has stopped, and the list has slowed down enough to look at
const PAGES_KEPT = 6;
const MOST = 512 << 20;  // bytes of an .ipa, which the page holds in memory
const NEWER_IOS = 'Needs a newer iOS';  // ipa.mjs's
const COPIES_TRIED = 5;
const trim = ({ name, developer, bundle_id, ipa_id, icon_url, size, sha1, version, min_os, app_url }) => ({ name, developer, bundle_id, ipa_id, icon_url, size, sha1, version, min_os, app_url });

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

export function showArchive(guest, { archive, symbols, env, device, devices }, log, collectGarbage) {
  const asks = ({ install: { device, os } }) => new URLSearchParams({ device, os, limit: 50 });
  const forDevice = asks(device), others = othersWithApps(device, devices);
  const complain = (e) => log(`page: ${e.stack ?? e}`);
  const body = document.body, side = document.createElement('aside');
  side.id = 'archive';
  side.setAttribute('aria-label', 'Apps');
  side.innerHTML = MARKUP;
  layOut(device, side);
  const form = side.querySelector('form'), list = side.querySelector('#list'), rows = list.querySelector('ul'), message = side.querySelector('#message');

  // What an app's button says, by its bundle: Install where there is nothing here.
  const states = new Map(), stateOf = (app) => (app.needs ? { text: 'Switch', about: whyNot(app, device, app.needs), needs: app.needs } : states.get(app.bundle_id) ?? { text: 'Install' });
  function say(app, state) {
    states.set(app.bundle_id, state);
    for (const row of shown.values()) if (row.app?.bundle_id === app.bundle_id) label(row);
    if (!state.waiting && (state.about || state.text === 'Open')) side.querySelector('#said').textContent = `${app.name}: ${state.about ?? state.text}`;
  }

  // The pages of the present search. Only the last few used keep their apps: the browser's cache has the others.
  let pages, next, search, loading, found, unasked;
  const count = () => { const last = pages.at(-1); return last.start + last.size; };
  async function load(page, how) {
    const reply = await fetch(page.url, { signal: search.signal, cache: how });
    if (!reply.ok) throw new Error(`${page.url}: ${reply.status}`);
    const { apps, next_url } = await reply.json();
    page.used = performance.now();
    page.apps = apps.map(trim).filter((app) => !page.needs || !found.has(app.bundle_id)).map((app) => ({ ...app, needs: page.needs }));
    for (const { bundle_id } of page.apps) found.add(bundle_id);
    return next_url;
  }
  function listOf(d) {
    const url = new URL(`${archive}/api/emulator/apps?${asks(d)}`, location);
    for (const [name, value] of new FormData(form)) if (value.trim()) url.searchParams.set(name, value.trim());
    url.searchParams.set('cursor', '');
    return url.href;
  }
  function start() {
    search?.abort();
    search = new AbortController();
    pages = [{ start: 0, size: 0 }];
    next = { url: listOf(device) };
    found = new Set();
    unasked = form.q.value.trim() ? [...others] : [];
    for (const row of shown.values()) row.remove();
    shown.clear();
    list.scrollTop = 0;
    loading = false;
    message.textContent = '';
    show();
  }
  async function more() {
    const { signal } = search, page = { ...next, start: count() };
    loading = true;
    try {
      const following = await load(page);
      if (signal.aborted) return;
      page.size = page.apps.length;
      pages.push(page);
      if (following) next = { url: following, needs: page.needs };
      else next = unasked.length ? { needs: unasked[0], url: listOf(unasked.shift()) } : null;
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
    const kept = pages.filter((p) => p.apps && !p.needs).sort((a, b) => b.used - a.used);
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
      const { text, busy, waiting, needs } = stateOf(app);
      if (needs) goTo(needs, { q: app.name });
      else if (!busy) (waiting ? openNext(app) : text === 'Open' ? open(app) : install(app)).catch(complain);
    };
    icon.onerror = () => { icon.hidden = true; };
    label(row);
  }
  function label(row) {
    const { text, about, busy, disabled, needs } = stateOf(row.app), button = row.querySelector('button');
    button.textContent = text;
    button.disabled = Boolean(disabled);
    button.ariaDisabled = Boolean(busy);  // disabled would take the keyboard's focus away for as long as it installs
    button.setAttribute('aria-label', needs ? `Switch to ${nameOf(needs)} for ${row.app.name}` : `${text} ${row.app.name}`);
    row.querySelector('.about').textContent = about ?? row.app.developer ?? '';
  }

  let last = Promise.resolve(), tool, system;
  const read = async (url) => {
    const reply = await fetch(url);
    if (!reply.ok) throw new Error(`${url}: ${reply.status}`);
    return new Uint8Array(await reply.arrayBuffer());
  };
  // The .ipa of each installed app stays in the browser's cache, and the next visit installs it again (as in apps.mjs).
  const kept = caches.open('installed'), keyOf = (app) => appsPlace() + encodeURIComponent(app.bundle_id);
  let busy = 0, hurry = 0;  // installs under way, and those the visitor waits for
  async function install(asked, before) {
    if (asked.size > MOST) return say(asked, { text: 'Install', about: 'Too large', disabled: true });
    let app = asked, reason, got;
    const begun = performance.now(), seconds = () => ((performance.now() - begun) / 1000).toFixed(1);
    const first = ![...states.values()].some(({ text, waiting }) => text === 'Open' && !waiting);
    busy++;
    if (!before) hurry++;
    say(app, { text: 'Waiting', busy: true });
    await guest.arrival.promise;
    const stream = guest.newStream();
    const placed = guest.agent(`dlicon add ${stream}`).then(() => first && !before && guest.showIcon()).catch(complain);
    const getApp = async (onProgress) => {
      if (before) return before;
      for (;;) {
        const ipa = await download({ ...app, url: `${archive}/api/emulator/ipa/${app.ipa_id}` }, (part) => {
          onProgress(part);
          say(asked, { text: `${Math.floor(part * 100)}%`, busy: true });
        });
        got = seconds();
        say(asked, { text: 'Installing', busy: true });
        system ??= symbols && new Set(new TextDecoder().decode(await read(symbols)).split('\n'));
        reason = await refusal(ipa, system, guest.cpu).catch((e) => {
          complain(e);
          return 'Damaged';
        });
        if (!reason) {
          const headers = { 'X-App': encodeURIComponent(JSON.stringify(app)) };
          await (await kept).put(keyOf(app), new Response(ipa, { headers })).catch(complain);
          return ipa;
        }
        log(`page: ${app.name} (${app.ipa_id}): ${reason}`);
        const older = reason === NEWER_IOS && await olderBuild(app);
        if (!older) throw new Error(reason);
        app = { ...older, about: `Version ${older.version}` };
      }
    };
    try {
      tool ??= await read(`/f${env.IT_INSTALL}`);
      // One that comes back makes way for what the visitor asks for, and starts again after it.
      const later = () => guest.playing() && !hurry, givesWay = () => hurry && opening !== app.bundle_id;
      const turn = last.then(async () => {
        const said = await guest.install(stream, getApp, tool, before && later, before && givesWay);
        const files = await guest.giveBack(app.bundle_id, tool).catch((e) => log(`page: ${app.name}'s files: ${e.message}`));
        return files ? `${said}; ${files} files of its own given back` : said;
      });
      last = turn.catch(() => {});
      const said = await turn;
      say(app, { text: 'Open', about: app.about });
      log(`page: installed ${app.name} (${app.ipa_id}, ${app.size} bytes): downloaded, installed at ${before ? 'an earlier visit' : got}, ${seconds()} s; ${said}`);
    } catch (e) {
      if (e === GAVE_WAY) {
        say(app, { text: 'Open', about: app.about, waiting: true });
        waiting.splice(opening ? 1 : 0, 0, { app, reply: new Response(before) });
      } else {
        log(`page: ${app.name} (${app.ipa_id}): ${e.stack}`);
        const needs = reason?.startsWith('Needs') && newest(device, devices);
        say(asked, needs ? { text: 'Switch', about: reason, needs } : reason ? { text: 'Install', about: reason, disabled: true } : { text: 'Try Again', about: got ? 'Could not be installed' : 'Could not be downloaded' });
        await (await kept).delete(keyOf(asked));
      }
    }
    await placed;
    await guest.endStream(stream).catch(complain);
    busy--;
    if (!before) hurry--;
    collectGarbage();  // 280 MB in WebKit after one of 24
  }
  // The apps of the last visit: one at a time, and only while the visitor leaves the iPod alone, for it is slow meanwhile.
  // One they open is the next, and goes on.
  const waiting = [];
  let opening;
  async function installKept() {
    const cache = await kept;
    for (const request of await cache.keys()) {
      if (!new URL(request.url).pathname.startsWith(appsPlace())) continue;
      const reply = await cache.match(request), app = JSON.parse(decodeURIComponent(reply.headers.get('X-App')));
      waiting.push({ app, reply });
      say(app, { text: 'Open', about: app.about, waiting: true });
    }
    // The iPod itself may have been kept (keep.mjs), and have them.
    const names = await guest.installed().catch(() => '');
    for (const { app, reply } of waiting.filter(({ app }) => names.includes(app.bundle_id))) {
      waiting.splice(waiting.findIndex((w) => w.app === app), 1);
      // The page may have been closed between its installation and its files.
      await guest.giveBack(app.bundle_id, tool ??= await read(`/f${env.IT_INSTALL}`)).catch((e) => log(`page: ${app.name}'s files: ${e.message}`));
      say(app, { text: 'Open', about: app.about });
      await guest.learnFacing(await reply.blob());
      await openIfAsked(app);
    }
    while (waiting.length) {
      while (hurry ? !opening : guest.playing()) await new Promise((done) => setTimeout(done, 500));
      const { app, reply } = waiting.shift();
      await install(app, await reply.blob());
      await openIfAsked(app);
    }
  }
  async function openIfAsked(app) {
    if (opening !== app.bundle_id) return;
    opening = null;
    hurry--;
    if (stateOf(app).text === 'Open') await open(app);
  }
  async function openNext({ bundle_id }) {
    if (!opening) hurry++;
    opening = bundle_id;
    const at = waiting.findIndex(({ app }) => app.bundle_id === bundle_id);
    waiting.unshift(...waiting.splice(at, 1));
    say(waiting[0].app, { text: 'Waiting', busy: true });
  }

  // The site picks the newest build that says it runs on this iOS, and some say so wrongly. The next to try is the newest
  // that asks for less: the ones between were made with the same tools.
  async function olderBuild({ app_url, min_os }) {
    const ask = async (path) => {
      const reply = await fetch(`${archive}${path}`);
      return reply.ok ? reply.json() : {};
    };
    const { data = [] } = await ask(`/api/v1/apps/${app_url.split('/').at(-1)}/versions`);
    const asksLess = (v) => v.minimum_os_version && v.minimum_os_version.localeCompare(min_os ?? '', 'en', { numeric: true }) < 0;
    const copies = data.filter(asksLess).flatMap((v) => v.copies).filter((c) => c.install_status === 'installable' && c.architectures?.some((name) => BUILT_FOR[name] <= device.cpu));
    for (const { ipa_id } of copies.slice(0, COPIES_TRIED)) {
      const { apps } = await ask(`/api/emulator/apps?${forDevice}&ipa_id=${ipa_id}`);
      if (apps) return trim(apps[0]);
    }
  }

  // An app deleted on the Home screen goes from here too.
  setInterval(async () => {
    const open = [...states].filter(([, { text, waiting }]) => text === 'Open' && !waiting);
    if (busy || !open.length) return;
    const names = await guest.installed().catch(() => '');
    if (busy || !names) return;
    for (const [bundle_id] of open.filter(([id]) => !names.includes(id))) {
      say({ bundle_id }, { text: 'Install' });
      await (await kept).delete(keyOf({ bundle_id }));
    }
  }, 3000);

  const open = (app) => guest.agent(`launch ${app.bundle_id}`);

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
  form.q.value = address().get('q') ?? '';
  form.onsubmit = (e) => {
    e.preventDefault();
    form.q.blur();
    now();
  };
  list.addEventListener('scroll', show, { passive: true });
  new ResizeObserver(show).observe(list);
  start();
  listGenres().catch(complain);
  guest.systemBack = guest.arrival.promise.then(() => guest.stash).then(async (files) => {
    const failed = [];
    for (const [bundle, [what]] of SYSTEM) {
      if (!files.has(bundle)) continue;
      try {
        log(`page: ${what}: ${await guest.giveBack(bundle, tool ??= await read(`/f${env.IT_INSTALL}`), 0)} files given back`);
      } catch (e) {
        log(`page: ${what}: ${e.message}`);
        failed.push(what);
      }
    }
    return failed;
  });
  last = guest.systemBack;
  last.then(installKept).catch(complain);
}

// The iPod in a box of its own, and the sheet's two heights: its header alone, or all that a playable iPod leaves. Without a
// side, for a device that had no App Store, the iPod has the page.
export function layOut({ name }, side) {
  const body = document.body, device = document.createElement('main'), inner = document.createElement('div'), glass = document.createElement('div');
  device.id = 'device';
  glass.id = 'glass';
  device.append(inner);
  inner.append(glass, ...['home', 'hooks', 'more', 'devices', 'menu'].map((id) => document.getElementById(id)).filter(Boolean));
  const screen = document.getElementById('screen');
  screen.role = 'img';
  screen.ariaLabel = name;
  glass.append(...['shell', 'screen', 'coming', 'failed'].map((id) => document.getElementById(id)));
  body.prepend(device, ...(side ? [side] : []));
  body.classList.add('with-archive');
  body.classList.toggle('alone', !side);
  new ResizeObserver(() => requestAnimationFrame(() => dispatchEvent(new Event('resize')))).observe(glass);

  if (!side) return;

  const header = side.querySelector('header'), grabber = side.querySelector('#grabber'), input = side.querySelector('input');
  let up = address().has('q'), sheet = 0, drag;
  const tall = () => visualViewport.height;
  const lowest = () => header.offsetHeight + parseFloat(getComputedStyle(side.querySelector('#list')).paddingBottom);
  const highest = () => {
    const playable = GLASS.height * Math.ceil(devicePixelRatio / 2) / devicePixelRatio;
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
  body.classList.add('dragging');  // in its place from the start: the sheet does not slide in
  fit();
  requestAnimationFrame(() => body.classList.remove('dragging'));

  grabber.onclick = () => settle(!up);
  input.onfocus = () => settle(true);
  addEventListener('focusin', ({ target }) => { if (target.id === 'typed') settle(false); });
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
