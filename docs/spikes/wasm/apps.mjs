// Installs apps in the running guest: contrib/it-agent answers, contrib/it-install takes the files.
import { appStream } from './ipa.mjs';

// Where an app's file comes from: {copy} is its number on legacystore.app, {item} and {file} are archive.org's. Its answers
// need a CORS header: archive.org's own downloads redirect and send none, only its /cors/ does.
const DOWNLOAD = 'https://archive.org/cors/{item}/{file}';
const PIECE = 256 << 10, AHEAD = 4 << 20;  // bytes of an app given at once, and given before the guest has read them
const COLLECT_ABOVE = 32 << 20;  // the .ipa and its checked copy
// The blocks recorded for an app (accel/tcg/tb-trace.c), by its executable's SHA-1: its first launch does not wait then.
const SETS = '/sets/{program}.tbs';
const SET_MAX = 2 << 20;  // as in tb-trace.c, which refuses larger ones
const TOOL = '/var/tmp/it_install';
const pause = () => new Promise((done) => setTimeout(done, 10));

const hex = (bytes) => Array.from(new Uint8Array(bytes), (b) => b.toString(16).padStart(2, '0')).join('');

export class Guest {
  stalled = 6000;  // pauses without a byte read or an outcome, after which the installer counts as gone
  #asked = new Map();
  #requests = 0;
  #streams = 0;
  #taken = 0;
  #hasTool = false;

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

  // SpringBoard puts new icons on its second page, which the first of them makes, and stays where it is.
  async showIcon() {
    if (!(await this.agent('frontmost')).endsWith('\nHome Screen\n')) return;
    const touch = (op, x) => this.M._spike_live(op.charCodeAt(0), 0, x, 240);
    touch('d', 280);
    for (let x = 260; x >= 40; x -= 20) {
      await new Promise((done) => setTimeout(done, 16));
      touch('m', x);
    }
    touch('u', 40);
  }

  // installd's list, which names every app by its bundle.
  installed() {
    return this.agent('get /private/var/mobile/Library/Caches/com.apple.mobile.installation.plist');
  }

  // Waits for done(), as long as the installer gets on. Counted in pauses, for a page asleep does not wait.
  async #until(done) {
    for (let taken = this.#taken, idle = 0; !done(); idle++) {
      await pause();
      if (this.#taken !== taken) [taken, idle] = [this.#taken, 0];
      if (idle > this.stalled) throw new Error('install: the installer is gone');
    }
  }

  // The set for the program, an executable's bytes, if there is one.
  async #blocksOf(program) {
    const url = SETS.replace('{program}', hex(await crypto.subtle.digest('SHA-1', program)));
    const reply = await fetch(url, { signal: AbortSignal.timeout(10000) });
    if (!reply.ok) return false;
    const set = new Uint8Array(SET_MAX);
    let got = 0;
    for (const reader = reply.body.getReader(); ;) {
      const { done, value } = await reader.read();
      if (done) return set.slice(0, got);
      if (got + value.length > SET_MAX) {
        await reader.cancel();
        return false;
      }
      set.set(value, got);
      got += value.length;
    }
  }

  // The number of the next install, which its icon carries too.
  newStream() {
    return ++this.#streams;
  }

  // getApp(onProgress) downloads the .ipa: the installer is started first, for it is what fills the icon's bar.
  async install(stream, getApp, tool) {
    if (!this.#hasTool) await this.agent(`put ${TOOL} 755`, tool);
    this.#hasTool = true;
    const answer = this.#answer('stream');
    let outcome, shown = -1, blocks;
    this.#taken = 0;
    answer.then((said) => { outcome = said; });
    await this.send('n', null, stream);
    await this.agent('spawn', new TextEncoder().encode(`${TOOL}\0${stream}\0`));
    const piece = new Uint8Array(PIECE);
    let filled = 0, sent = 0;
    const flush = async () => {
      await this.#until(() => outcome || sent + filled - this.#taken <= AHEAD);
      if (!outcome) await this.send('b', piece.subarray(0, filled));
      sent += filled;
      filled = 0;
    };
    try {
      const ipa = await getApp((part) => {
        const percent = Math.floor(part * 100), line = new TextEncoder().encode(`% ${percent}\n`);
        if (percent === shown) return;
        shown = percent;
        sent += line.length;
        this.send('b', line);
      });
      for await (const { bytes, program } of appStream(ipa)) {
        if (program) blocks = this.#blocksOf(bytes).catch(() => false);
        for (let at = 0; at < bytes.length && !outcome;) {
          const n = Math.min(PIECE - filled, bytes.length - at);
          piece.set(bytes.subarray(at, at + n), filled);
          at += n;
          if ((filled += n) === PIECE) await flush();
        }
      }
      await flush();
      await this.#until(() => outcome);
    } catch (e) {
      await this.send('n', null, 0);
      throw e;
    }
    const { status, text } = outcome;
    if (status) throw new Error(`install: ${status} ${text}`);
    const set = await blocks;
    if (set) await this.send('t', set);  // now: the guest's memory is searched once for the app's code
    return `${text} blocks=${set ? set.length : 0}`;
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
export async function download({ url, size, sha1 }, onProgress, tries = 5, rest = 3000) {
  let parts = [], got = 0, most = 0;
  while (got < size) {
    try {
      const reply = await fetch(url, got ? { headers: { Range: `bytes=${got}-` } } : {});
      if (!reply.ok) throw Object.assign(new Error(`${url}: ${reply.status}`), { final: true });
      if (reply.status !== 206) [parts, got] = [[], 0];
      for (const reader = reply.body.getReader(); got <= size;) {
        const { done, value } = await reader.read();
        if (done) break;
        parts.push(value);
        got += value.length;
        onProgress(most = Math.max(most, Math.min(got / size, 1)));
      }
      if (got < size) throw Object.assign(new Error(`${url}: ${got} bytes of ${size}`), { final: true });
    } catch (e) {
      if (e.final || !--tries) throw e;
      await new Promise((done) => setTimeout(done, rest));
    }
  }
  const file = new Blob(parts);
  if (got !== size || hex(await crypto.subtle.digest('SHA-1', await file.arrayBuffer())) !== sha1) throw new Error(`${url}: not the file the archive lists`);
  return file;
}

// The .ipa of each installed app stays in the browser's cache, and a new visit installs it again. What an app saved is
// lost: that takes the guest's memory and its NAND, saved together.
export function listApps(guest, { apps, env }, log, collectGarbage) {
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

  async function install(row) {
    const { app, button, key } = row, stream = guest.newStream(), start = performance.now(), times = [];
    const lap = () => times.push(((performance.now() - start) / 1000).toFixed(2));
    busy++;
    button.disabled = true;
    button.textContent = 'Waiting';
    const placed = guest.agent(`dlicon add ${stream}`).then(lap).then(() => {
      if (!rows.some((r) => r.button.textContent === 'Open')) return guest.showIcon();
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
    await guest.agent(`dlicon cancel ${stream}`).catch(complain);
    button.disabled = false;
    busy--;
    if (row.source?.size > COLLECT_ABOVE) collectGarbage();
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
    row.button.onclick = () => (row.button.textContent === 'Open' ? guest.agent(`launch ${row.source.bundle}`).catch(complain) : install(row));
    kept.then((cache) => cache.match(row.key)).then((app) => { if (app) install(row); });
  }
}
