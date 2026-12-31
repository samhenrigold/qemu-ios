// What the guest and the browser do for each other beside picture, sound, touch and tilt: typing, copy and paste, web
// links, the visitor's clock and region, which way up the screen is, and a rest while nobody looks.
// The guest runs apps nobody vouches for. What comes from it is text of bounded length, compared or shown as text.

const TYPEIN = '/usr/lib/it_typein.dylib', REGION = '/var/tmp/it_region';
const PASTE_MOST = 65535;   // bytes: it_agent's, for a text and for the pasteboard
const COPY_WAIT = 2000;     // ms from the visitor's tap to the guest's copy
const utf8 = new TextEncoder();

const STYLE = `
  #typed { position: fixed; top: 0; left: 0; width: 1px; height: 1px; padding: 0; border: 0; opacity: 0; pointer-events: none; font-size: 16px; resize: none; }
  #hooks { position: fixed; bottom: .5rem; left: .5rem; max-width: 18rem; font: 1rem system-ui; }
  #hooks button { display: none; }
  #hooks a { display: block; padding: .6rem 1rem; border-radius: .6rem; background: #fff; color: #06c; animation: settle .5s; }
  #hooks a[hidden], #hooks button[hidden] { display: none; }
  #hooks b { overflow-wrap: anywhere; }
  #hooks span { display: block; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  @keyframes settle { from, to { pointer-events: none; } }
  @media (pointer: coarse) {
    #hooks { position: static; max-width: 100vw; box-sizing: border-box; padding: 0 1rem; text-align: center; }
    #hooks button { display: inline-block; font: inherit; padding: .6rem 1rem; }
  }
`;

// How the text field's new value is typed on: characters to delete, then text to add.
export function edit(before, after) {
  let same = 0;
  while (same < before.length && before[same] === after[same]) same++;
  if (same && /[\uD800-\uDBFF]/.test(before[same - 1])) same--;
  return { remove: [...before.slice(same)].length, add: after.slice(same) };
}

// The one web address a link from the guest may lead to, and how it is shown: whose it is in full, the rest cut short.
export function webLink(text) {
  const url = URL.parse(text);
  if (!url || !/^https?:$/.test(url.protocol) || !url.hostname) return null;
  url.username = url.password = '';
  return { href: url.href, host: url.host, rest: url.pathname + url.search };
}

// Quarter turns of the picture that put the guest's interface the right way up for the visitor. `held` is how the phone
// is held by its own tilt and `page` how far the browser has turned the page: they differ while rotation is locked.
export function pictureTurn(interfaceDegrees, held, page) {
  return ((interfaceDegrees - (held === null ? 0 : held - page)) % 360 + 360) % 360;
}

// The quarter the phone is held at, from gravity along its screen; the last one while it lies flat or between two.
export function heldQuarter(x, y, last) {
  if (Math.hypot(x, y) < 5) return last;
  const degrees = Math.atan2(-x, -y) * 180 / Math.PI, quarter = Math.round(degrees / 90) * 90;
  return Math.abs(degrees - quarter) > 30 ? last : (quarter + 360) % 360;
}

export function region({ timeZone, locale } = Intl.DateTimeFormat().resolvedOptions(), now = new Date()) {
  const { language, region = '' } = new Intl.Locale(locale);
  const { hourCycle } = new Intl.DateTimeFormat(locale, { hour: 'numeric' }).resolvedOptions();
  return [timeZone, `${-now.getTimezoneOffset() * 60}`, region ? `${language}_${region}` : language, /^h2/.test(hourCycle) ? '1' : '0'];
}

function add(parent, tag, properties) {
  const element = Object.assign(document.createElement(tag), properties);
  parent.append(element);
  return element;
}

export function connect(guest, M, { env }, log) {
  const canvas = document.getElementById('screen'), coarse = matchMedia('(pointer: coarse)');
  const tell = (op, number) => M._spike_send(op.charCodeAt(0), 0, number);
  const failed = (what) => (e) => log(`page: ${what}: ${e.message}`);
  add(document.head, 'style', { textContent: STYLE });
  const box = document.createElement('div');
  box.id = 'hooks';
  document.getElementById('home').after(box);

  // Typing. The field is at the top, or a phone would scroll the iPod away to show it, and holds one character, for
  // a phone's keyboard to delete.
  const EMPTY = '.';
  const typed = add(document.body, 'textarea', { id: 'typed', value: EMPTY, autocomplete: 'off', autocapitalize: 'off', spellcheck: false, tabIndex: -1 });
  typed.setAttribute('autocorrect', 'off');
  typed.setAttribute('aria-label', 'Text for the iPod');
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
  const keyboard = add(box, 'button', { textContent: 'Keyboard', hidden: true, onclick: () => typed.focus() });
  const paste = add(box, 'button', { textContent: 'Paste', hidden: true });
  let wanted = false;
  const wantText = (wants) => {
    wanted = Boolean(wants);
    keyboard.hidden = paste.hidden = !wants;
    if (!wants) typed.blur();
    else if (!coarse.matches) typed.focus({ preventScroll: true });
  };

  canvas.addEventListener('mousedown', (e) => {
    e.preventDefault();
    if (wanted) wantText(true);
  });

  // Paste: only what the visitor pastes is read. Into the focused field, or else onto the guest's own pasteboard.
  const give = async (text) => {
    const bytes = utf8.encode(text.replaceAll('\r\n', '\n').replaceAll('\0', ''));
    if (!bytes.length || bytes.length > PASTE_MOST) return;
    await guest.agent('type', bytes).catch(() => guest.send('v', utf8.encode(`${text.replaceAll('\0', '')}\0`)));
  };
  addEventListener('paste', (e) => {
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
    const item = new ClipboardItem({ 'text/plain': text.promise.then((t) => new Blob([t], { type: 'text/plain' })) });
    navigator.clipboard.write([item]).then(() => log('page: copied'), () => {});
  };
  if (navigator.clipboard && window.ClipboardItem) canvas.addEventListener('click', awaitCopy);

  // A web address an app opens: a link, which the visitor may follow.
  const link = add(box, 'a', { hidden: true, target: '_blank', rel: 'noopener noreferrer' });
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

  // Which way up: page.html's fitScreen turns the picture by data-turn. Without a tilt of its own a computer holds the
  // iPod as its interface stands, as the Mac app does.
  let interfaceDegrees = 0, held = null, front, started;
  const turn = () => {
    const now = pictureTurn(interfaceDegrees, held, screen.orientation?.angle ?? 0);
    if (`${now}` === (canvas.dataset.turn ?? '0')) return;
    canvas.dataset.turn = now;
    dispatchEvent(new Event('resize'));
  };
  const hold = (degrees) => M._spike_live(97, 0, degrees > 180 ? degrees - 360 : degrees, 0);
  addEventListener('devicemotion', ({ accelerationIncludingGravity: { x, y } = {} }) => {
    if (x == null) return;
    held = heldQuarter(x, y, held ?? 0);
    turn();
  });
  screen.orientation?.addEventListener('change', turn);
  let asked = 0;
  addEventListener('keydown', (e) => {
    if (e.key === 'r' && held === null && !e.repeat && !e.metaKey && !e.ctrlKey) hold(asked = asked ? 0 : 90);
  });
  const report = (text) => {
    if (!text) return;
    started ??= start().catch(failed('start'));
    const state = Object.fromEntries(text.split('\n').map((line) => [line.slice(0, line.indexOf(' ')), line.slice(line.indexOf(' ') + 1)]));
    if (state.front !== front) link.hidden = true;
    front = state.front;
    const degrees = Number(state.uidegrees);
    if (![0, 90, 180, -90].includes(degrees) || degrees === interfaceDegrees) return;
    interfaceDegrees = degrees;
    if (held === null) hold(asked = (degrees + 360) % 360);
    turn();
  };

  const told = { report, link: showLink, text: wantText, copy: (text) => copied?.resolve(text) };
  M.onGuest = (kind, text) => told[kind](text);
  tell('g', 1);

  // The tab out of sight: the machine rests, and its sound with it. An install goes on after it.
  const rest = () => tell('z', document.hidden ? 1 : 0);
  document.addEventListener('visibilitychange', rest);
  if (document.hidden) rest();

  const file = async (path) => (await fetch(`/f${path}`)).bytes();
  // From the agent's first report on: what it is asked while the saved state loads is lost.
  const start = async () => {
    if (env.IT_TYPEIN) await guest.agent(`put ${TYPEIN} 755`, await file(env.IT_TYPEIN));
    const bundle = /^#open=([\w.-]{1,255})$/.exec(location.hash)?.[1];
    if (bundle) await guest.open(bundle);
    if (!env.IT_REGION) return;
    await guest.agent(`put ${REGION} 755`, await file(env.IT_REGION));
    log(`page: region ${(await guest.agent('spawn', utf8.encode([REGION, ...region(), ''].join('\0')))).trim()}`);
  };
}
