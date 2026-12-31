// What the guest and the browser do for each other beside picture, sound, touch and tilt: typing, copy and paste.
// The guest runs apps nobody vouches for. What comes from it is text of bounded length, compared or shown as text.

const TYPEIN = '/usr/lib/it_typein.dylib';
const PASTE_MOST = 65535;   // bytes: it_agent's, for a text and for the pasteboard
const COPY_WAIT = 2000;     // ms from the visitor's tap to the guest's copy
const utf8 = new TextEncoder();

const STYLE = `
  #typed { position: fixed; top: 0; left: 0; width: 1px; height: 1px; padding: 0; border: 0; opacity: 0; pointer-events: none; font-size: 16px; resize: none; }
  #hooks { position: fixed; bottom: .5rem; left: .5rem; max-width: 18rem; font: 1rem system-ui; }
  #hooks button { display: none; }
  #hooks button[hidden] { display: none; }
  @media (pointer: coarse) {
    #hooks { position: static; max-width: 100vw; box-sizing: border-box; padding: 0 1rem; text-align: center; }
    #hooks button { display: inline-block; font: inherit; padding: .6rem 1rem; margin: 0 .25rem; }
  }
`;

// How the text field's new value is typed on: characters to delete, then text to add.
export function edit(before, after) {
  let same = 0;
  while (same < before.length && before[same] === after[same]) same++;
  if (same && /[\uD800-\uDBFF]/.test(before[same - 1])) same--;
  return { remove: [...before.slice(same)].length, add: after.slice(same) };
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
  const elsewhere = (element) => element !== typed && element?.matches?.('input, textarea, select');  // the page's own fields
  let wanted = false;
  const wantText = (wants) => {
    wanted = Boolean(wants);
    keyboard.hidden = paste.hidden = !wants;
    if (!wants) typed.blur();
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
    if (elsewhere(e.target)) return;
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

  // The agent's first report starts this: what it is asked while the saved state loads is lost.
  let started;
  const report = () => {
    started ??= env.IT_TYPEIN && fetch(`/f${env.IT_TYPEIN}`).then((r) => r.bytes()).then((dylib) => guest.agent(`put ${TYPEIN} 755`, dylib)).catch(failed('start'));
  };
  const told = { report, text: wantText, copy: (text) => copied?.resolve(text) };
  M.onGuest = (kind, text) => told[kind](text);
  tell('g', 1);
}
