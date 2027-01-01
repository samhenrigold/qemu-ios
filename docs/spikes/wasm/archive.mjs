// legacystore.app's whole archive, in the sheet or sidebar of stage.mjs. Its answers hold only
// what this iPod runs: most of the archive is made for later ones. A search ends with what only another device here runs.
import { GAVE_WAY } from './apps.mjs';
import { appsPlace, ipaFiles } from './keep.mjs';
import { receive } from './receive.mjs';
import { SYSTEM } from './rescue.mjs';
import { address, goTo, nameOf, newest, othersWithApps, whyNot } from './devices.mjs';
import { layOut } from './stage.mjs';

const BUILT_FOR = { armv6: 6, armv7: 9 };  // by the cpusubtype that runs it, as device.cpu
const TYPING_MS = 300, FLYING_MS = 100;  // typing has stopped, and the list has slowed down enough to look at
const PAGES_KEPT = 6;
const MOST = 512 << 20;  // bytes of an .ipa
const NEWER_IOS = 'Needs a newer iOS', DAMAGED = 'Damaged';  // ipa.mjs's
const MOST_DOWNLOADS = 3;  // of one app, when its copies are damaged
const COPIES_ASKED = 20;  // for one that runs here: only the site knows what each needs (14 of WhatsApp want a telephone)
const LEFT_MS = 3600_000;
const trim = ({ name, developer, bundle_id, ipa_id, icon_url, size, sha1, version, min_os, app_url }) => ({ name, developer, bundle_id, ipa_id, icon_url, size, sha1, version, min_os, app_url });

const MARKUP = `
  <header>
    <button id="grabber" type="button" aria-label="Full Height"></button>
    <form role="search">
      <label class="field"><svg viewBox="0 0 18 18" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" aria-hidden="true"><circle cx="8" cy="8" r="5.5"/><path d="M12.2 12.2l3.6 3.6"/></svg>
        <input type="search" name="q" placeholder="Search" aria-label="Search" autocomplete="off" autocapitalize="off" enterkeyhint="search">
        <button type="button" name="clear" aria-label="Clear"></button></label>
      <div class="pill"><select name="genre" aria-label="Genre"><option value="">All Genres</option></select></div>
    </form>
  </header>
  <div id="list"><ul role="list"></ul><p id="message"></p></div>`;

// The copies to try after APP's turned out to be what REASON says, the best first. VERSIONS is the site's list, and TRIED has
// the SHA-1 of each file that was. Where one needs a newer iOS than it says, so do the ones made with the same tools: the
// next is the newest that asks for less. Where it is damaged: another of that version, then the newest before it.
export function copiesAfter(versions, app, reason, tried, cpu) {
  const order = (a, b) => `${a ?? ''}`.localeCompare(`${b ?? ''}`, 'en', { numeric: true });
  const next = reason === DAMAGED ? versions.filter((v) => order(v.version, app.version) <= 0).sort((a, b) => order(b.version, a.version))
    : versions.filter((v) => v.minimum_os_version && order(v.minimum_os_version, app.min_os) < 0);
  const files = new Set(tried);
  return next.flatMap((v) => v.copies).filter(({ sha1, install_status, architectures }) => install_status === 'installable' && architectures?.some((name) => BUILT_FOR[name] <= cpu)
    && !files.has(sha1) && files.add(sha1));
}

export function showArchive(guest, man, log, collectGarbage) {
  const { archive, symbols, env, device, devices } = man;
  const asks = ({ install: { device, os } }) => new URLSearchParams({ device, os, limit: 50 });
  const forDevice = asks(device), others = othersWithApps(device, devices);
  const complain = (e) => log(`page: ${e.stack ?? e}`);
  const side = document.createElement('aside'), said = Object.assign(document.createElement('p'), { id: 'said', role: 'status' });
  side.id = 'archive';
  side.setAttribute('aria-label', 'Apps');
  side.innerHTML = MARKUP;
  const library = layOut(man, side);
  document.body.append(said);
  const form = side.querySelector('form'), list = side.querySelector('#list'), rows = list.querySelector('ul'), message = side.querySelector('#message');

  // What an app's button says, by its bundle: Install where there is nothing here.
  const states = new Map(), stateOf = (app) => (app.needs ? { text: 'Switch', about: whyNot(app, device, app.needs), needs: app.needs } : states.get(app.bundle_id) ?? { text: 'Install' });
  function say(app, state) {
    states.set(app.bundle_id, state);
    for (const row of shown.values()) if (row.app?.bundle_id === app.bundle_id) label(row);
    if (!state.waiting && (state.about || state.text === 'Open')) said.textContent = `${app.name}: ${state.about ?? state.text}`;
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
    const height = parseFloat(getComputedStyle(list).getPropertyValue('--row'));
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
    button.className = text === 'Open' ? 'open' : '';
    button.disabled = Boolean(disabled);
    button.ariaDisabled = Boolean(busy);  // disabled would take the keyboard's focus away for as long as it installs
    button.setAttribute('aria-label', needs ? `Switch to ${nameOf(needs)} for ${row.app.name}` : `${text} ${row.app.name}`);
    row.querySelector('.about').textContent = about ?? row.app.developer ?? '';
  }

  let last = Promise.resolve(), tool;
  const read = async (url) => {
    const reply = await fetch(url);
    if (!reply.ok) throw new Error(`${url}: ${reply.status}`);
    return new Uint8Array(await reply.arrayBuffer());
  };
  // Each installed app stays in the browser, and the next visit installs it again: its .ipa among the private files, and in
  // the cache what it is. Those of before the .ipas had files have them in the cache too.
  const kept = caches.open('installed'), keyOf = (app) => appsPlace() + encodeURIComponent(app.bundle_id), fileOf = (app) => encodeURIComponent(app.bundle_id);
  const ipaOf = async (app, reply) => (reply.headers.has('X-File') ? (await (await ipaFiles()).getFileHandle(fileOf(app))).getFile() : reply.blob());
  async function forget(app) {
    await (await kept).delete(keyOf(app));
    await ipaFiles().then((folder) => folder.removeEntry(fileOf(app))).catch(() => {});
  }
  // What a page left that ended before its app was installed. Another tab may be receiving one.
  async function tidy() {
    const cache = await kept, folder = await ipaFiles();
    for await (const [name, handle] of folder.entries()) {
      if (await cache.match(appsPlace() + name) || Date.now() - (await handle.getFile()).lastModified < LEFT_MS) continue;
      await folder.removeEntry(name);
    }
  }
  let busy = 0, hurry = 0;  // installs under way, and those the visitor waits for
  async function install(asked, before) {
    if (asked.size > MOST) return say(asked, { text: 'Install', about: 'Too large', disabled: true });
    let app = asked, reason, got, received;
    const tried = new Set();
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
        const url = `${archive}/api/emulator/ipa/${app.ipa_id}`;
        received = await receive({ app, url, device: device.id, symbols, cpu: guest.cpu }, (part) => {
          onProgress(part);
          say(asked, { text: part < 1 ? `${Math.floor(part * 100)}%` : 'Installing', busy: true });
        });
        got = seconds();
        ({ reason } = received);
        if (received.why) complain(received.why);
        if (!reason) return received.ipa;
        log(`page: ${app.name} (${app.ipa_id}): ${reason}`);
        tried.add(app.sha1);
        const other = (reason === NEWER_IOS || reason === DAMAGED && tried.size < MOST_DOWNLOADS) && await otherCopy(app, reason, tried);
        if (!other) throw new Error(reason);
        app = { ...other, about: `Version ${other.version}` };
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
      // Only now: a page that iOS ends while it installs would else do so again at each visit.
      if (received?.ipa instanceof File) await (await kept).put(keyOf(app), new Response(null, { headers: { 'X-App': encodeURIComponent(JSON.stringify(app)), 'X-File': '1' } })).catch(complain);
      say(app, { text: 'Open', about: app.about });
      log(`page: installed ${app.name} (${app.ipa_id}, ${app.size} bytes): downloaded, installed at ${before ? 'an earlier visit' : got}, ${seconds()} s; ${said}`);
    } catch (e) {
      if (e === GAVE_WAY) {
        say(app, { text: 'Open', about: app.about, waiting: true });
        waiting.splice(opening ? 1 : 0, 0, { app, ipa: async () => before });
      } else {
        log(`page: ${app.name} (${app.ipa_id}): ${e.stack}`);
        const needs = reason?.startsWith('Needs') && newest(device, devices);
        say(asked, needs ? { text: 'Switch', about: reason, needs } : reason ? { text: 'Install', about: reason, disabled: true } : { text: 'Try Again', about: got ? 'Could not be installed' : 'Could not be downloaded' });
        await forget(asked);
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
    await tidy().catch(complain);
    const cache = await kept;
    for (const request of await cache.keys()) {
      if (!new URL(request.url).pathname.startsWith(appsPlace())) continue;
      const reply = await cache.match(request), app = JSON.parse(decodeURIComponent(reply.headers.get('X-App')));
      waiting.push({ app, ipa: () => ipaOf(app, reply) });
      say(app, { text: 'Open', about: app.about, waiting: true });
    }
    // The iPod itself may have been kept (keep.mjs), and have them.
    const names = await guest.installed().catch(() => '');
    for (const { app, ipa } of waiting.filter(({ app }) => names.includes(app.bundle_id))) {
      waiting.splice(waiting.findIndex((w) => w.app === app), 1);
      // The page may have been closed between its installation and its files.
      await guest.giveBack(app.bundle_id, tool ??= await read(`/f${env.IT_INSTALL}`)).catch((e) => log(`page: ${app.name}'s files: ${e.message}`));
      say(app, { text: 'Open', about: app.about });
      await guest.learnFacing(ipa());
      await openIfAsked(app);
    }
    while (waiting.length) {
      while (hurry ? !opening : guest.playing()) await new Promise((done) => setTimeout(done, 500));
      const { app, ipa } = waiting.shift();
      await install(app, await ipa().catch(() => new Blob()));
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

  // The site picks the newest build that says it runs on this iOS, and some say so wrongly or are damaged.
  async function otherCopy(app, reason, tried) {
    const ask = async (path) => {
      const reply = await fetch(`${archive}${path}`);
      return reply.ok ? reply.json() : {};
    };
    const { data = [] } = await ask(`/api/v1/apps/${app.app_url.split('/').at(-1)}/versions`);
    for (const { ipa_id } of copiesAfter(data, app, reason, tried, device.cpu).slice(0, COPIES_ASKED)) {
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
      await forget({ bundle_id });
    }
  }, 3000);

  const open = (app) => {
    library.close();
    return guest.agent(`launch ${app.bundle_id}`);
  };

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
  form.q.onfocus = () => library.open('large');
  form.clear.onclick = () => {
    form.q.value = '';
    form.q.focus();
    now();
  };
  side.querySelector('#grabber').onclick = library.grow;
  form.genre.onchange = now;
  form.q.value = address().get('q') ?? '';
  if (form.q.value) library.open();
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
