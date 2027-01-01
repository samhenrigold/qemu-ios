// The Mac app's Carrier panel (CarrierPanel.swift), for an iPhone: the network its modem is on, calls and SMS. The modem
// (hw/misc/ios_baseband.c) has the settings and saves them with the iPhone; they are read from it once a second.
const ASK_MS = 1000;
const DBM = [-113, -103, -97, -89, -81, -63];  // what the modem is given for so many bars
export const barsOf = (dbm) => Math.max(0, DBM.findLastIndex((least) => least <= dbm));
// The modem's own rules.
export const carrierOK = (name) => new TextEncoder().encode(name).length <= 32 && /^[^\0-\x1f\x7f"]+$/.test(name);
export const numberOK = (number) => /^\+?\d{1,20}$/.test(number);
export const textOK = (text) => /^[^\0]{1,160}$/su.test(text);

// The texts the iPhone sent, newest first: the modem counts them and has only the last one.
export class Sent {
  #count;
  texts = [];

  read({ 'mo-sms-count': count, 'last-mo-sms': last }) {
    const isNew = this.#count !== undefined && count > this.#count, bar = last.indexOf('|');
    this.#count = count;
    if (isNew) this.texts = [{ number: last.slice(0, bar), text: last.slice(bar + 1) }, ...this.texts].slice(0, 20);
    return isNew;
  }
}

const PANEL = `
<header><h2>Carrier</h2><button type="button" name="close" aria-label="Close"></button></header>
<form name="network"><h3>Network</h3>
  <label>Carrier <input name="carrier" maxlength="32" autocomplete="off"></label><button>Apply</button>
  <label>Signal <input name="signal" type="range" min="0" max="5"></label><output name="bars"></output>
  <p>Signal indicator may take a moment to update.</p>
</form>
<form name="call"><h3>Calls</h3>
  <label>Caller <input name="caller" type="tel" value="+15555550100" autocomplete="off"></label><button>Ring</button>
  <div><button type="button" name="answer" title="The other end picks up the call the phone is making">Answer</button>
  <button type="button" name="hangup" title="The other end ends the call, ringing or connected">Hang Up</button></div>
</form>
<form name="sms"><h3>SMS</h3>
  <label>From <input name="from" type="tel" value="+15555550100" autocomplete="off"></label>
  <textarea name="text" aria-label="Message" placeholder="Type your SMS…" rows="3" maxlength="160"></textarea><button>Send</button>
  <ul></ul>
</form>
<p role="alert"></p>`;

export function connectCarrier(guest) {
  const ask = (set = '') => guest.send('c', new TextEncoder().encode(`${set}\0`));
  let panel, is, refused = '';
  const tell = (set) => { refused = ''; ask(set); };
  const sent = new Sent();

  function make() {
    panel = Object.assign(document.createElement('div'), { id: 'carrier', popover: 'manual', innerHTML: PANEL });
    const item = Object.assign(document.createElement('button'), { type: 'button', textContent: 'Carrier', onclick: () => panel.togglePopover(true) });
    document.getElementById('menu').insertBefore(item, document.getElementById('erase'));
    document.getElementById('menu').after(panel);
    const field = Object.fromEntries([...panel.querySelectorAll('[name]')].map((e) => [e.name, e])), list = panel.querySelector('ul'), said = panel.querySelector('[role=alert]');
    const applied = () => field.carrier.value === is.carrier;
    // On a phone the panel is over the iPhone, which has something to show now.
    const look = () => { if (matchMedia('(max-width: 40rem)').matches) panel.togglePopover(false); };
    const does = (form, button, act) => {
      form.onsubmit = (e) => { e.preventDefault(); if (!button.disabled) act(); };
      return button;
    };
    const apply = does(field.network, field.network.querySelector('button'), () => tell(`carrier=${field.carrier.value}`));
    const ring = does(field.call, field.call.querySelector('button'), () => { tell(`incoming-call=${field.caller.value}`); look(); });
    const send = does(field.sms, field.sms.querySelector('button'), () => {
      tell(`incoming-sms=${field.from.value}|${field.text.value}`);
      field.text.value = '';
      look();
    });
    field.close.onclick = () => panel.togglePopover(false);
    field.answer.onclick = () => tell('remote-answer=1');
    field.hangup.onclick = () => tell('remote-hangup=1');
    field.signal.onchange = () => tell(`signal-dbm=${DBM[field.signal.value]}`);
    const draw = () => {
      const state = is['call-state'], onAir = is.registered && is['sim-present'];
      apply.disabled = applied() || !carrierOK(field.carrier.value);
      field.bars.value = `${field.signal.value} bars`;
      ring.disabled = !(onAir && state === 'idle' && numberOK(field.caller.value));
      field.answer.disabled = !['dialing', 'alerting'].includes(state);
      field.hangup.disabled = state === 'idle';
      send.disabled = !(onAir && numberOK(field.from.value) && textOK(field.text.value));
    };
    panel.oninput = draw;
    field.text.onkeydown = (e) => {
      if (e.key !== 'Enter' || e.shiftKey || e.isComposing) return;
      e.preventDefault();
      field.sms.requestSubmit();
    };
    const draft = { carrier: undefined, signal: undefined };
    const showSent = () => list.replaceChildren(...(sent.texts.length ? sent.texts.map(({ number, text }) => {
      const line = document.createElement('li');
      line.append(Object.assign(document.createElement('small'), { textContent: `To ${number}` }), text);
      return line;
    }) : [Object.assign(document.createElement('li'), { textContent: 'Messages the phone sends appear here.' })]));
    showSent();
    return () => {
      if (draft.carrier !== is.carrier) draft.carrier = field.carrier.value = is.carrier;
      if (draft.signal !== is['signal-dbm']) field.signal.value = barsOf(draft.signal = is['signal-dbm']);
      if (sent.read(is)) showSent();
      if (is.error) {
        refused = is.error;
        panel.togglePopover(true);
      }
      said.textContent = refused;
      draw();
    };
  }

  let show;
  guest.onModem = (now) => {
    is = now;
    show ??= make();
    show();
  };
  ask();
  setInterval(() => { if (show && !document.hidden) ask(); }, ASK_MS);
}
