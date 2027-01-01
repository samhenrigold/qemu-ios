// Installs apps in the running guest: contrib/it-agent answers, contrib/it-install takes the files.
import { collectGarbage } from './collect.mjs';
import { appStream, facing } from './ipa.mjs';
import { fetchAtMost, SET_MAX, setUrl } from './sets.mjs';
import { Sha1 } from './sha1.mjs';

// Where an app's file comes from: {copy} is its number on legacystore.app, {item} and {file} are archive.org's. Its answers
// need a CORS header: archive.org's own downloads redirect and send none, only its /cors/ does.
const DOWNLOAD = 'https://archive.org/cors/{item}/{file}';
const PIECE = 256 << 10, AHEAD = 4 << 20;  // bytes of an app given at once, and given before the guest has read them
const AHEAD_LATER = 512 << 10;  // the same for an app that can wait
const COLLECT_AFTER = 8 << 20;  // bytes given: what they were unpacked from is several times that
const TOOL = '/var/tmp/it_install';
const PLAYING_MS = 3000;  // after a touch or a key, the iPod is left to the visitor
const pause = () => new Promise((done) => setTimeout(done, 10));

const hex = (bytes) => Array.from(new Uint8Array(bytes), (b) => b.toString(16).padStart(2, '0')).join('');

export const GAVE_WAY = new Error('made way for another install');

export class Guest {
  stalled = 6000;  // pauses without a byte read or an outcome, after which the installer counts as gone
  #asked = new Map();
  #requests = 0;
  #taken = 0;
  #hasTool = false;
  touched = -PLAYING_MS;
  streams = { last: 0, open: new Set() };  // the installs' numbers, and those not over, whose icons wait
  downloads = 0;  // how many apps come over the line now
  onProgram = () => {};  // told the SHA-1 of an app's executable while it is installed
  facing;  // how the picture is turned, and by whom (hooks.mjs): a kept device comes back that way
  wakes = false;  // whether it is woken if it turns out to be asleep (hooks.mjs)
  arrival = Promise.withResolvers();  // of the emulator; until then the page has only its picture
  sideways = new Map();  // by an installed app's bundle, the degrees it is turned by if it starts on its side

  constructor() {
    const touched = (e) => {
      if (e.type === 'pointermove' && !e.buttons) return;
      if (e.target.id === 'screen' || e.target.id === 'typed') this.touched = performance.now();
    };
    for (const type of ['pointerdown', 'pointermove', 'pointerup', 'keydown', 'input']) addEventListener(type, touched, { capture: true, passive: true });
  }

  // The visitor is at the iPod: what can wait, waits.
  // shortcut: a game played by tilt alone does not count, use the app in front if that is ever felt
  playing = () => performance.now() - this.touched < PLAYING_MS;

  onAgent = (reply) => {
    const [, id, status, body] = /^(\S+) (-?\d+)\n(.*)$/s.exec(reply);
    this.#asked.get(id)?.({ status: Number(status), text: atob(body) });
    this.#asked.delete(id);
  };

  onTaken = (bytes) => { this.#taken = bytes; };

  #answer(id) {
    return new Promise((done) => this.#asked.set(id, done));
  }

  async send(op, bytes, length = bytes.length) {
    const buffer = bytes ? this.M._spike_buffer(length) : 0;
    if (bytes) this.M.HEAPU8.set(bytes, buffer);
    while (!this.M._spike_send(op.charCodeAt(0), buffer, length)) await pause();
  }

  async agent(op, body = new Uint8Array()) {
    const id = `page${++this.#requests}`, answer = this.#answer(id);
    await this.send('r', new TextEncoder().encode(`${id} ${op}\n${body.toBase64()}\0`));
    const { status, text } = await answer;
    if (status) throw new Error(`${op}: ${status} ${text}`);
    return text;
  }

  // SpringBoard puts new icons on its second page, which the first of them makes, and stays where it is. Only after the
  // visitor asked for the app, and only until they touch the iPod: it would otherwise move what they opened meanwhile, or
  // lift their finger.
  async showIcon() {
    if (!(await this.agent('frontmost')).endsWith('\nHome Screen\n')) return;
    const touch = (op, x) => this.M._spike_live(op.charCodeAt(0), 0, x, 240), visitor = new AbortController();
    addEventListener('pointerdown', () => {
      touch('u', 280);
      visitor.abort();
    }, { capture: true, once: true, signal: visitor.signal });
    touch('d', 280);
    for (let x = 260; x >= 40; x -= 20) {
      await new Promise((done) => setTimeout(done, 16));
      if (visitor.signal.aborted) return;
      touch('m', x);
    }
    touch('u', 40);
    visitor.abort();
  }

  async learnFacing(ipa) {
    const { bundle, turn } = await Promise.resolve(ipa).then(facing).catch(() => ({}));
    if (turn) this.sideways.set(bundle, turn);
  }

  // installd's list, which names every app by its bundle.
  installed() {
    return this.agent('get /private/var/mobile/Library/Caches/com.apple.mobile.installation.plist');
  }

  // Waits for done(), as long as the installer gets on. Counted in pauses, for a page asleep does not wait; one that can
  // wait for later() may be kept from running for long.
  async #until(done, later) {
    for (let taken = this.#taken, idle = 0; !done(); idle++) {
      await pause();
      if (this.#taken !== taken || later?.()) [taken, idle] = [this.#taken, 0];
      if (idle > this.stalled * (later ? 10 : 1)) throw new Error('install: the installer is gone');
    }
  }

  // What was recorded for the program, an executable's bytes: its WebGL programs are compiled from now on, and the blocks
  // of its code returned, if there are any.
  async #recorded(program) {
    const name = hex(await crypto.subtle.digest('SHA-1', program)), worker = new Worker('/warm-programs.mjs', { type: 'module' });
    worker.onmessage = worker.onerror = () => worker.terminate();
    worker.postMessage(setUrl(name, 'jsonl'));
    this.onProgram(name);
    return fetchAtMost(setUrl(name, 'tbs'), SET_MAX);
  }

  // The number of the next install, which its icon carries too.
  newStream() {
    this.streams.open.add(++this.streams.last);
    return this.streams.last;
  }

  async endStream(stream) {
    await this.agent(`dlicon cancel ${stream}`);
    this.streams.open.delete(stream);
  }

  // An iPod that was kept (keep.mjs) while it installed apps: their installers are told that no more comes, and end.
  async goOn({ last, open }) {
    this.streams = { last, open: new Set(open) };
    await this.send('n', null, 0);
    for (const stream of open) await this.endStream(stream);
  }

  // Runs the installer, which reads what feed(write) writes. While later() says so, the guest gets no more of it; once
  // givesWay() does, its installer ends, and this throws GAVE_WAY.
  async #pour(stream, args, tool, feed, later, givesWay) {
    if (!this.#hasTool) await this.agent(`put ${TOOL} 755`, tool);
    this.#hasTool = true;
    const answer = this.#answer('stream');
    let outcome;
    this.#taken = 0;
    answer.then((said) => { outcome = said; });
    await this.send('n', null, stream);
    await this.agent('spawn', new TextEncoder().encode([TOOL, stream, ...args, ''].join('\0')));
    const piece = new Uint8Array(PIECE);
    let filled = 0, sent = 0, collected = 0;
    const flush = async () => {
      while (!outcome && later?.()) await pause();
      await this.#until(() => outcome || givesWay?.() || sent + filled - this.#taken <= (later ? AHEAD_LATER : AHEAD), later);
      if (!outcome && givesWay?.()) throw GAVE_WAY;
      if (!outcome) await this.send('b', piece.subarray(0, filled));
      sent += filled;
      filled = 0;
      if (sent - collected < COLLECT_AFTER) return;
      collected = sent;
      collectGarbage();
    };
    const write = async (bytes) => {
      for (let at = 0; at < bytes.length && !outcome;) {
        const n = Math.min(PIECE - filled, bytes.length - at);
        piece.set(bytes.subarray(at, at + n), filled);
        at += n;
        if ((filled += n) === PIECE) await flush();
      }
    };
    const now = (bytes) => {
      sent += bytes.length;
      this.send('b', bytes);
    };
    try {
      await feed(write, now);
      await flush();
      await this.#until(() => outcome, later);
    } catch (e) {
      await this.send('n', null, 0);
      throw e;
    }
    const { status, text } = outcome;
    if (status) throw new Error(`install: ${status} ${text}`);
    return text;
  }

  // getApp(onProgress) downloads the .ipa: the installer is started first, for it is what fills the icon's bar.
  async install(stream, getApp, tool, later, givesWay) {
    let shown = -1, blocks;
    const text = await this.#pour(stream, [], tool, async (write, now) => {
      this.downloads++;
      const ipa = await getApp((part) => {
        const percent = Math.floor(part * 100);
        if (percent === shown) return;
        shown = percent;
        now(new TextEncoder().encode(`% ${percent}\n`));
      }).finally(() => { this.downloads--; });
      await this.learnFacing(ipa);
      for await (const { bytes, program } of appStream(ipa, this.cpu)) {
        if (program) blocks = this.#recorded(bytes).catch(() => {});
        await write(bytes);
      }
    }, later, givesWay);
    const set = await blocks;
    if (set) await this.send('t', set);  // now: the guest's memory is searched once for the app's code
    return `${text} blocks=${set ? set.length : 0}`;
  }

  // What an app had saved in an iPod of another build (rescue.mjs), by its bundle: a promise. And who has it back.
  stash = Promise.resolve(new Map());
  given = new Set();
  systemBack = Promise.resolve([]);  // what of the system's apps could not be given, in words

  // Right after its installation: not while it runs, for the files take the place of those it has open.
  async giveBack(bundle, tool, patience = 60) {
    const files = (await this.stash).get(bundle);
    if (!files) return;
    for (let i = 0; bundle !== 'com.apple.springboard' && (await this.agent('frontmost')).startsWith(`${bundle}\n`); i++) {
      if (i >= patience) throw new Error('it is open');
      await new Promise((done) => setTimeout(done, 1000));
    }
    const stream = this.newStream(), line = (text) => new TextEncoder().encode(`${text}\n`), size = files.reduce((sum, f) => sum + f.size, 0);
    try {
      await this.#pour(stream, [bundle], tool, async (write) => {
        await write(line(`${size} files.app`));
        for (const f of files) {
          const bytes = await f.read();
          await write(line(`${f.size} - files.app/${f.path}`));
          await write(bytes);
        }
        await write(line('.'));
      });
      (await this.stash).delete(bundle);
      this.given.add(bundle);
    } finally {
      this.streams.open.delete(stream);
    }
    return files.length;
  }
}

async function lookUp(copy) {
  const reply = await fetch(`https://legacystore.app/api/v1/copies/${copy}`);
  if (!reply.ok) throw new Error(`copy ${copy}: ${reply.status}`);
  const { ia_item_id: item, filename: file, size, binary, bundle_id: bundle } = await reply.json();
  const names = { copy, item, file };
  return { url: DOWNLOAD.replace(/{(\w+)}/g, (_, name) => encodeURIComponent(names[name])), size, sha1: binary.sha1, bundle, icon: binary.icon_url };
}

// A download that breaks off goes on where the server answers a Range with 206, else from the start: archive.org often
// ends a file early, and answers one with the whole file. onProgress never goes back.
// One of some ten connections to it brings 350 KB a second where the others bring 10 MB: one that has brought little in
// `slow` ms and would take 2.5 times that again is closed, and another goes on, if the server said that it can begin there.
// Twice at most, as the visitor's own line may be what is slow. A refusal (429, 503) is never asked again.
// What comes is written TO a file (receive.mjs), or stays in memory.
const inMemory = (parts = []) => ({ clear: () => { parts = []; }, write: (bytes) => parts.push(bytes), whole: () => new Blob(parts) });
export async function download({ url, size, sha1, to = inMemory() }, onProgress, tries = 5, rest = 3000, slow = 4000) {
  let got = 0, most = 0, others = 2, sum = new Sha1();
  while (got < size) {
    try {
      const reply = await fetch(url, got ? { headers: { Range: `bytes=${got}-` } } : {});
      if (!reply.ok) throw Object.assign(new Error(`${url}: ${reply.status}`), { final: true });
      if (reply.status !== 206) {
        [got, sum] = [0, new Sha1()];
        to.clear();
      }
      const began = performance.now(), from = got, canGoOn = reply.headers.get('Accept-Ranges') === 'bytes' || reply.status === 206;
      let crawls = false;
      for (const reader = reply.body.getReader(); got <= size;) {
        const { done, value } = await reader.read();
        if (done) break;
        to.write(value, got);
        sum.update(value);
        got += value.length;
        onProgress(most = Math.max(most, Math.min(got / size, 1)));
        const ms = performance.now() - began;
        crawls = others && canGoOn && ms > slow && (size - got) * ms > (got - from) * slow * 2.5;
        if (!crawls) continue;
        others--;
        await reader.cancel();
        break;
      }
      if (got < size && !crawls) throw Object.assign(new Error(`${url}: ${got} bytes of ${size}`), { final: true });
    } catch (e) {
      if (e.final || !--tries) throw e;
      await new Promise((done) => setTimeout(done, rest));
    }
  }
  if (got !== size || sum.hex() !== sha1) throw new Error(`${url}: not the file the archive lists`);
  return to.whole();
}

// The .ipa of each installed app stays in the browser's cache, and a new visit installs it again. What an app saved is
// lost: that takes the guest's memory and its NAND, saved together.
export function listApps(guest, { apps, env }, log) {
  const list = document.getElementById('apps'), kept = caches.open('installed');
  const tool = fetch(`/f${env.IT_INSTALL}`).then((r) => r.arrayBuffer()).then((b) => new Uint8Array(b));
  const rows = apps.map((app) => {
    const row = document.createElement('li'), icon = new Image(), button = document.createElement('button');
    icon.alt = '';
    icon.crossOrigin = 'anonymous';
    if (app.icon) icon.src = `/f${encodeURI(app.icon)}`;
    row.append(icon, app.name, button);
    list.append(row);
    button.textContent = 'Install';
    return { app, icon, button, key: `/installed/${app.copy ?? app.sha1}`, source: !app.copy && { ...app, url: `/f${encodeURI(app.file)}` } };
  });
  const complain = (e) => log(`page: ${e.stack}`);
  let last = Promise.resolve(), busy = 0;
  list.hidden = false;

  async function getApp(row, onProgress) {
    const { app, icon, button, key } = row;
    row.source ||= await lookUp(app.copy);
    if (!icon.src && row.source.icon) icon.src = row.source.icon;
    const before = await (await kept).match(key);
    const ipa = before ? await before.blob() : await download(row.source, (part) => {
      onProgress(part);
      button.textContent = `${Math.floor(part * 100)}%`;
    });
    if (!before) await (await kept).put(key, new Response(ipa)).catch(complain);
    button.textContent = 'Installing';
    return ipa;
  }

  async function install(row, asked) {
    const { app, button, key } = row, stream = guest.newStream(), start = performance.now(), times = [];
    const lap = () => times.push(((performance.now() - start) / 1000).toFixed(2));
    busy++;
    button.disabled = true;
    button.textContent = 'Waiting';
    const placed = guest.agent(`dlicon add ${stream}`).then(lap).then(() => {
      if (asked && !rows.some((r) => r.button.textContent === 'Open')) return guest.showIcon();
    }).catch(complain);
    try {
      const turn = last.then(async () => guest.install(stream, async (onProgress) => {
        const ipa = await getApp(row, onProgress);
        lap();
        return ipa;
      }, await tool));
      last = turn.catch(() => {});
      const said = await turn;
      lap();
      button.textContent = 'Open';
      log(`page: installed ${app.name}: placeholder, downloaded, installed at ${times.join(', ')} s; ${said}`);
    } catch (e) {
      complain(e);
      button.textContent = 'Try Again';
      await (await kept).delete(key);
    }
    await placed;
    await guest.endStream(stream).catch(complain);
    button.disabled = false;
    busy--;
    collectGarbage();
  }

  // An app deleted on the Home screen.
  setInterval(async () => {
    const open = rows.filter((r) => r.button.textContent === 'Open');
    if (busy || !open.length) return;
    const names = await guest.installed().catch(() => '');
    if (busy || !names) return;
    for (const { button, key } of open.filter((r) => !names.includes(r.source.bundle))) {
      button.textContent = 'Install';
      await (await kept).delete(key);
    }
  }, 3000);

  for (const row of rows) {
    row.button.onclick = () => (row.button.textContent === 'Open' ? guest.agent(`launch ${row.source.bundle}`).catch(complain) : install(row, true));
    kept.then((cache) => cache.match(row.key)).then((app) => { if (app) install(row); });
  }
}
