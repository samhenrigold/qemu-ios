// What the guest and the browser do for each other beside picture, sound, touch and tilt: typing, copy and paste, web
// links, the visitor's clock and region, which way up the screen is, and a rest while nobody looks.
// The guest runs apps nobody vouches for. What comes from it is text of bounded length, compared or shown as text.

import { NO_ARTIST, tagsOf } from './tags.mjs';
import { address } from './devices.mjs';
import { PHOTOS, tell as say } from './rescue.mjs';
import { view } from './stage.mjs';

const TYPEIN = '/usr/lib/it_typein.dylib', REGION = '/var/tmp/it_region';
const PASTE_MOST = 65535;   // bytes: it_agent's, for a text and for the pasteboard
const PART = 128 << 10;     // bytes of a file given to it_agent at once
const PHOTO_MOST = 1024;    // pixels on a photo's longer side: the iPod shows 480
const THUMBNAIL = 75;       // pixels on each side of the one that 1.x's Camera Roll shows
const SONG_MOST = 32 << 20;
const TURNING = 3000;      // ms
const HOME_MS = 1500, ASKED_MS = 100;  // after a press of Home, the iPod turns by then, and is asked this often
const HOST_MOST = 60;       // characters: two lines on a phone
const FIELD_GONE = 1500;    // ms: an app that is busy is late to say that it still wants text
const COPY_WAIT = 2000;     // ms from the visitor's tap to the guest's copy
const utf8 = new TextEncoder();

// How the text field's new value is typed on: characters to delete, then text to add.
export function edit(before, after) {
  let same = 0;
  while (same < before.length && before[same] === after[same]) same++;
  if (same && /[\uD800-\uDBFF]/.test(before[same - 1])) same--;
  return { remove: [...before.slice(same)].length, add: after.slice(same) };
}

// The one web address a link from the guest may lead to, and how it is shown: whose it is, which the end of the host
// tells, and the rest as far as there is room.
export function webLink(text) {
  const url = URL.parse(text);
  if (!url || !/^https?:$/.test(url.protocol) || !url.hostname) return null;
  url.username = url.password = '';
  const host = url.host.length > HOST_MOST ? `…${url.host.slice(-HOST_MOST)}` : url.host;
  return { href: url.href, host, rest: url.pathname + url.search };
}

// Which way the picture is turned after a report. An app that says it runs on its side is turned by that at once, for some
// never tell the guest, and the others only when they have loaded (or have already, in an iPod that was kept). What the guest then changes counts more. A turn by hand
// lasts as long as the app it was made in; `turning` is the time the guest takes to follow one, when it still tells what
// came before.
export function facingNext(was, { front, degrees }, sideways, turning) {
  const now = { ...was, front, degrees };
  const told = degrees !== was.degrees;
  if (front === was.front) return told && !turning ? { ...now, turn: degrees, by: 'guest' } : now;
  if (sideways.has(front)) return { ...now, turn: degrees % 180 ? degrees : sideways.get(front), by: 'app' };
  return told || was.by !== 'guest' ? { ...now, turn: degrees, by: 'guest' } : now;
}

export function region({ timeZone, locale } = Intl.DateTimeFormat().resolvedOptions(), now = new Date()) {
  const { language, region = '' } = new Intl.Locale(locale);
  const { hourCycle } = new Intl.DateTimeFormat(locale, { hour: 'numeric' }).resolvedOptions();
  return [timeZone, `${-now.getTimezoneOffset() * 60}`, region ? `${language}_${region}` : language, /^h2/.test(hourCycle) ? '1' : '0'];
}

// contrib/it-media's description of a song, by its TAGS (tags.mjs) or else the file's name.
export function songPlist(name, seconds, tags = {}) {
  const [, called, extension] = /^(.*)\.(mp3|m4a|wav)$/is.exec(name) ?? [];
  if (!called || !(seconds > 0)) return null;
  const words = Object.entries({ title: called, ...tags }).map(([key, text]) => [key, text.replace(/[\0-\x1f]/g, ' ')]);
  const entries = words.map(([key, text]) => `<key>${key}</key><string>${text.replace(/[&<>]/g, (c) => `&#${c.charCodeAt(0)};`)}</string>`).join('');
  const filename = `audio.${extension.toLowerCase()}`, ms = Math.round(seconds * 1000);
  return { filename, ...Object.fromEntries(words), extension: extension.toLowerCase(), ms, plist: `<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0"><dict><key>filename</key><string>${filename}</string>${entries}
<key>duration_ms</key><integer>${ms}</integer></dict></plist>` };
}

function add(parent, tag, properties) {
  const element = Object.assign(document.createElement(tag), properties);
  parent.append(element);
  return element;
}

// What a turn of the interface is called: in SpringBoard's degrees, or as a UIInterfaceOrientation (it_agent's report).
const TURNED = { uidegrees: { 0: 0, 90: 90, 180: 180, '-90': 270 }, interface: { 1: 0, 2: 180, 3: 90, 4: 270 } };

export function connect(guest, M, { env, device }, log) {
  const canvas = document.getElementById('screen'), coarse = matchMedia('(pointer: coarse)');
  const tell = (op, number) => M._spike_send(op.charCodeAt(0), 0, number);
  const failed = (what) => (e) => log(`page: ${what}: ${e.message}`);

  // Typing. The field is at the top, or a phone would scroll the iPod away to show it, and holds one character, for
  // a phone's keyboard to delete.
  const EMPTY = '.';
  const typed = add(document.body, 'textarea', { id: 'typed', value: EMPTY, autocomplete: 'off', autocapitalize: 'off', spellcheck: false, tabIndex: -1 });
  typed.setAttribute('autocorrect', 'off');
  typed.setAttribute('aria-label', `Text for the ${device.name}`);
  let before = EMPTY;
  const keep = () => {
    typed.value = before = EMPTY;
    typed.setSelectionRange(1, 1);
  };
  const type = (text) => {
    if (/[\uD800-\uDFFF]/.test(text)) return guest.agent('type', utf8.encode(text)).catch(failed('type'));
    for (const unit of text) tell('k', unit.charCodeAt(0));
  };
  typed.addEventListener('focus', keep);
  typed.addEventListener('input', (e) => {
    const { remove, add } = edit(before, typed.value);
    type('\b'.repeat(remove) + add);
    before = typed.value;
    if (!e.isComposing) keep();
  });
  typed.addEventListener('compositionend', keep);
  typed.addEventListener('keydown', (e) => e.stopPropagation());
  // A computer has keys for both.
  const keyboard = document.getElementById('keyboard'), button = (properties) => {
    const element = Object.assign(document.createElement('button'), properties);
    document.getElementById('picture').after(element);
    return element;
  };
  keyboard.onclick = () => typed.focus();
  const paste = button({ id: 'paste', textContent: 'Paste', hidden: true });
  const elsewhere = (element) => element !== typed && element?.matches?.('input, textarea, select');  // the page's own fields
  let wanted = false;
  const wantText = (wants) => {
    wanted = Boolean(wants) && device.typing;
    keyboard.hidden = paste.hidden = !wanted || !coarse.matches;
    media.hidden = !takesFiles;
    if (!wanted) typed.blur();
    else if (!coarse.matches && !elsewhere(document.activeElement)) typed.focus({ preventScroll: true });
  };

  canvas.addEventListener('mousedown', (e) => {
    e.preventDefault();
    if (elsewhere(document.activeElement)) document.activeElement.blur();
    if (wanted) wantText(true);
  });

  // Paste: only what the visitor pastes is read. Into the focused field, or else onto the guest's own pasteboard.
  const give = async (text) => {
    const bytes = utf8.encode(text.replaceAll('\r\n', '\n').replaceAll('\0', ''));
    if (!bytes.length || bytes.length > PASTE_MOST) return;
    await guest.agent('type', bytes).catch(() => guest.send('v', utf8.encode(`${text.replaceAll('\0', '')}\0`)));
  };
  addEventListener('paste', (e) => {
    if (elsewhere(e.target) || !device.typing) return;
    e.preventDefault();
    give(e.clipboardData.getData('text/plain')).catch(failed('paste'));
  });
  paste.onclick = () => navigator.clipboard.readText().then(give).catch(failed('paste'));

  // Copy: Safari lets a page write only from inside a tap, so each tap on the iPod starts a write that the guest's copy
  // fills in, or that comes to nothing.
  let copied;
  const awaitCopy = () => {
    copied?.reject();
    const text = Promise.withResolvers();
    copied = text;
    setTimeout(text.reject, COPY_WAIT);
    const blob = text.promise.then((t) => new Blob([t], { type: 'text/plain' }));
    blob.catch(() => {});  // a browser that refuses the write doesn't wait for it
    const item = new ClipboardItem({ 'text/plain': blob });
    navigator.clipboard.write([item]).then(() => log('page: copied'), () => {});
  };
  if (device.agent && navigator.clipboard && window.ClipboardItem) canvas.addEventListener('click', awaitCopy);

  // A web address an app opens: a link, which the visitor may follow.
  const link = Object.assign(document.createElement('a'), { id: 'link', hidden: true, target: '_blank', rel: 'noopener noreferrer' });
  document.getElementById('devices').after(link);  // never over the iPod, and nothing moves for it
  link.onclick = () => { link.hidden = true; };
  const showLink = (text) => {
    const to = webLink(text);
    link.hidden = true;
    if (!to) return;
    link.href = to.href;
    link.replaceChildren(Object.assign(document.createElement('b'), { textContent: to.host }),
      Object.assign(document.createElement('span'), { textContent: to.rest }));
    void link.offsetWidth;
    link.hidden = false;
  };

  // Which way up: fitScreen (stage.mjs) turns the iPod by data-turn. A phone that tells its tilt is the iPod: the
  // picture stays put on it, also when the browser turns the page. Otherwise the picture turns as facingNext() says, and
  // the iPod is held that way too, as in the Mac app. Turned by hand, it stays so until the phone turns.
  let facing = guest.facing ?? { turn: 0, degrees: 0, by: 'guest' }, tilts = false, byHand = null, started, turnedAt = -TURNING;
  const turn = () => {
    const asPhone = tilts && view.auto, now = asPhone ? byHand ?? screen.orientation?.angle ?? 0 : facing.turn;
    if (`${now}` === (canvas.dataset.turn ?? '0')) return;
    canvas.parentElement.classList.toggle('turns', !asPhone || byHand !== null);
    canvas.dataset.turn = now;
    dispatchEvent(new Event('resize'));
  };
  const face = (next) => {
    const turned = next.turn !== facing.turn;
    if (turned || next.by !== facing.by) log(`page: ${next.front ?? 'Home'} turned ${next.turn} by ${next.by}`);
    guest.facing = facing = next;
    if (turned && !tilts) M._spike_live(97, 0, next.turn > 180 ? next.turn - 360 : next.turn, 0);
    turn();
  };
  const turnsItself = (next) => face(view.auto ? next : { ...next, turn: facing.turn });
  turn();  // a kept device comes back as it was
  addEventListener('devicemotion', function told({ accelerationIncludingGravity: gravity }) {
    if (gravity?.x == null) return;
    removeEventListener('devicemotion', told);
    tilts = true;
    turn();
  });
  screen.orientation?.addEventListener('change', () => {
    byHand = null;
    turn();
  });
  // From stage.mjs: by hand, or Auto-Rotate went on or off.
  canvas.addEventListener('turn', ({ detail }) => {
    if (detail === null) {
      byHand = null;
      if (!view.auto) guest.facing = facing = { ...facing, turn: Number(canvas.dataset.turn ?? 0) };
      turn();
    } else if (tilts && view.auto) {
      byHand = detail;
      turn();
    } else {
      turnedAt = performance.now();
      face({ ...facing, turn: detail, by: facing.front ? 'hand' : 'guest' });
    }
  });
  addEventListener('keydown', (e) => {
    if (e.key !== 'r' || tilts || e.repeat || e.metaKey || e.ctrlKey || elsewhere(e.target) || e.target.closest?.('#archive, #carrier')) return;
    canvas.dispatchEvent(new CustomEvent('turn', { detail: { 0: 90, 90: 270 }[facing.turn] ?? 0 }));
  });
  // Home is upright, and the iPod turns when it has taken the app's place: turned on the press, it would show the app lying
  // down. The guest is asked, for its own report comes a quarter of a second later.
  let presses = 0;
  const atHome = async () => {
    const press = ++presses, { front } = facing, end = performance.now() + HOME_MS, pause = (ms) => new Promise((done) => setTimeout(done, ms, ''));
    while (device.agent && facing.turn && facing.front === front && press === presses && performance.now() < end) {
      const answer = await Promise.race([guest.agent('frontmost').catch(() => ''), pause(end - performance.now())]);
      if (answer.endsWith('\nHome Screen\n')) break;
      await pause(ASKED_MS);
    }
    if (facing.turn && press === presses && [front, undefined].includes(facing.front)) turnsItself({ ...facing, turn: 0, by: 'guest' });
    byHand = null;
    turn();
  };
  for (const home of document.querySelectorAll('#home, #shell .home')) home.addEventListener('click', atHome);
  addEventListener('keyup', (e) => { if (e.key === 'h' && !elsewhere(e.target)) atHome(); });
  const report = (text) => {
    if (!text) return;
    started ??= start().catch(failed('start'));
    const state = Object.fromEntries(text.split('\n').map((line) => [line.slice(0, line.indexOf(' ')), line.slice(line.indexOf(' ') + 1)]));
    if (state.front !== facing.front) link.hidden = true;
    turnsItself(facingNext(facing, { front: state.front, degrees: TURNED[device.tilt]?.[state[device.tilt]] ?? facing.degrees }, guest.sideways, performance.now() - turnedAt < TURNING));
  };

  // One that was kept asleep shows its lock screen, once. The first it tells is how it came back; out of sight it tells nothing.
  const wake = () => (canvas.inert ? setTimeout(wake, 50) : document.getElementById('home').click());
  const dark = (is) => {
    canvas.classList.toggle('dark', Boolean(is));
    if (is && guest.wakes) wake();
    guest.wakes = false;
  };
  let gone;
  const field = (wants) => {
    clearTimeout(gone);
    if (wants) wantText(wants);
    else gone = setTimeout(wantText, FIELD_GONE, wants);
  };
  const told = { report, dark, link: showLink, text: field, copy: (text) => copied?.resolve(text) };
  M.onGuest = (kind, text) => told[kind](text);
  tell('g', 2);

  // The tab out of sight: the machine rests, and its sound with it. An install goes on after it.
  const minute = () => Math.floor(Date.now() / 60000);
  let hasClock = false, hasRegion = false, left = minute();
  const rest = () => {
    tell('z', document.hidden ? 1 : 0);
    if (document.hidden) left = minute();
    else if (hasClock && left !== minute()) follow().catch(failed('region'));
  };
  document.addEventListener('visibilitychange', rest);
  if (document.hidden) rest();

  const file = async (path) => (await fetch(`/f${path}`)).bytes();

  // The visitor's photos and songs into the guest's libraries, by its own importers. shortcut: a second or more for each
  // MB, as the agent takes four parts a second; use it-install's stream when songs are common
  const run = (...argv) => guest.agent('spawn', utf8.encode([...argv, ''].join('\0')));
  const tools = new Set();
  const send = async (tool, path) => {
    if (!tools.has(tool)) await guest.agent(`put /var/tmp/${tool} 755`, await file(path));
    tools.add(tool);
  };
  const putFile = async (to, bytes) => {
    for (let from = 0; from < bytes.length; from += PART) {
      await guest.agent(`putpart ${from} ${Number(from + PART >= bytes.length)} 644 ${to}`, bytes.subarray(from, from + PART));
    }
  };
  const bring = async (tool, path, bytes, { plist, id = crypto.randomUUID() } = {}) => {
    const at = `/var/tmp/${tool}`;
    await send(tool, path);
    await putFile(`${at}.file`, bytes);
    await guest.agent(`chown 501 501 ${at}.file`);
    if (plist) await guest.agent(`put ${at}.plist 644`, utf8.encode(plist));
    log(`page: ${tool}: ${(await run(at, ...(plist ? [`${at}.plist`] : []), id, `${at}.file`)).trim().split('\n').at(-1)}`);
  };
  const jpeg = async (width, height, draw) => {
    const canvas = new OffscreenCanvas(width, height);
    draw(canvas.getContext('2d'));
    return (await canvas.convertToBlob({ type: 'image/jpeg', quality: 0.85 })).bytes();
  };
  // 1.x has no service that takes a photo: contrib/it-media's itphoto1x puts it where the Camera Roll looks, with a thumbnail.
  const old = device.os.startsWith('1.');
  const photo1x = async (bitmap, bytes) => {
    const side = Math.min(bitmap.width, bitmap.height), small = await jpeg(THUMBNAIL, THUMBNAIL, (c) => {
      c.imageSmoothingQuality = 'high';
      c.drawImage(bitmap, (bitmap.width - side) / 2, (bitmap.height - side) / 2, side, side, 0, 0, THUMBNAIL, THUMBNAIL);
    });
    await send('itphoto', env.IT_PHOTO);
    await guest.agent('put /var/tmp/itphoto.thm 644', small);
    await putFile('/var/tmp/itphoto.file', bytes);
    log(`page: itphoto: ${(await run('/var/tmp/itphoto', '/var/tmp/itphoto.file', '/var/tmp/itphoto.thm')).trim()}`);
  };
  const photo = async (picture, id) => {
    const bitmap = await createImageBitmap(picture), scale = Math.min(1, PHOTO_MOST / Math.max(bitmap.width, bitmap.height));
    const width = Math.max(1, Math.round(bitmap.width * scale)), height = Math.max(1, Math.round(bitmap.height * scale));
    const bytes = await jpeg(width, height, (c) => c.drawImage(bitmap, 0, 0, width, height));
    await (old ? photo1x(bitmap, bytes) : bring('itphoto', env.IT_PHOTO, bytes, { id }));
  };
  const song = async (sound) => {
    const element = new Audio(URL.createObjectURL(sound));
    const seconds = await new Promise((done) => {
      element.onloadedmetadata = () => done(element.duration);
      element.onerror = () => done(0);
    });
    URL.revokeObjectURL(element.src);
    const bytes = sound.size > SONG_MOST ? null : await sound.bytes(), described = bytes && songPlist(sound.name, seconds, tagsOf(bytes));
    if (!described) throw new Error(`cannot take ${sound.type}, ${sound.size} bytes`);
    if (!old) return bring('itmedia', env.IT_MEDIA, bytes, { plist: described.plist });
    await send('itsong', env.IT_SONG);
    await putFile('/var/tmp/itsong.file', bytes);
    const { extension, ms, title, artist = NO_ARTIST, album = '' } = described;
    log(`page: itsong: ${(await run('/var/tmp/itsong', '/var/tmp/itsong.file', extension, ms, title, artist, album)).trim()}`);
  };
  // Photos of an iPod of another build (rescue.mjs). The importer takes one with the same id once, however often a visit ends
  // in the middle; one it does not take as it is, like a screenshot, goes the visitor's way.
  const bringPhotos = async () => {
    const photos = (await guest.stash).get(PHOTOS) ?? [];
    let failures = 0;
    for (const { path, sha256: id, read } of photos.sort((a, b) => (a.path < b.path ? -1 : 1))) {
      const bytes = await read();
      await bring('itphoto', env.IT_PHOTO, bytes, { id }).catch(() => photo(new Blob([bytes]), id)).catch((e) => {
        failures++;
        log(`page: ${path}: ${e.message}`);
      });
    }
    if (failures) await say(`${failures === 1 ? 'One photo' : `${failures} photos`} could not be brought over.`);
    if (!photos.length) return;
    guest.given.add(PHOTOS);
    (await guest.stash).delete(PHOTOS);
  };
  const take = async (files) => {
    media.disabled = true;
    for (const f of files) await (f.type.startsWith('image/') ? photo(f) : song(f)).catch(failed('import'));
    media.disabled = false;
  };
  const picker = document.createElement('input');
  Object.assign(picker, { type: 'file', multiple: true, accept: 'image/*,audio/*' });
  picker.onchange = () => take([...picker.files]).then(() => { picker.value = ''; });
  let takesFiles = false;  // once the guest answers
  const media = button({ id: 'files', textContent: 'Add Files', hidden: true, onclick: () => picker.click() });
  canvas.addEventListener('dragover', (e) => e.preventDefault());
  canvas.addEventListener('drop', (e) => {
    e.preventDefault();
    if (takesFiles) take([...e.dataTransfer.files]);
  });

  // Every app in the guest takes a new region in, and for up to a second a touch has to wait for that. Later than in ten
  // seconds the wrong clock is worse.
  let touched = performance.now();
  for (const type of ['pointerdown', 'pointermove', 'pointerup']) canvas.addEventListener(type, () => { touched = performance.now(); });
  const nobodyTouches = async () => {
    for (const until = performance.now() + 10000; performance.now() < until && performance.now() - touched < 2000;) await new Promise((done) => setTimeout(done, 200));
  };

  // The clock in the status bar is otherwise as it was until the guest's next full minute.
  const follow = async () => {
    await guest.agent(`settime ${Math.round(Date.now() / 1000)}`);
    if (!hasRegion) return;
    log(`page: region ${(await run(REGION, ...region())).trim()}`);
  };

  // From the agent's first report on: what it is asked while the saved state loads is lost.
  const start = async () => {
    takesFiles = device.files && Boolean(env.IT_PHOTO);
    wantText(wanted);
    if (device.typing && env.IT_TYPEIN) await guest.agent(`put ${TYPEIN} 755`, await file(env.IT_TYPEIN));
    const bundle = address().get('open');
    if (bundle && /^[\w.-]{1,255}$/.test(bundle)) await guest.agent(`launch ${bundle}`).catch(failed('open'));
    if (env.IT_REGION && device.agent) await guest.agent(`put ${REGION} 755`, await file(env.IT_REGION)).then(() => { hasRegion = true; });
    await nobodyTouches();
    hasClock = true;
    await follow();
    if (takesFiles) await bringPhotos();
  };
}
