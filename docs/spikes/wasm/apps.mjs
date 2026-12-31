// Installs apps in the running guest: contrib/it-agent answers, contrib/it-install takes the files.
import { appStream } from './ipa.mjs';

// Where an app's file comes from: {copy} is its number on legacystore.app, {item} and {file} are archive.org's. Its answers
// need a CORS header: archive.org's own downloads redirect and send none, only its /cors/ does.
const DOWNLOAD = 'https://archive.org/cors/{item}/{file}';
const PIECE = 256 << 10, AHEAD = 4 << 20;  // bytes of an app given at once, and given before the guest has read them
const COLLECT_ABOVE = 32 << 20;  // the .ipa and its checked copy
const TOOL = '/var/tmp/it_install';
const NOT_INSTALLED = 7;  // SBSLaunchApplicationWithIdentifier's
const pause = () => new Promise((done) => setTimeout(done, 10));

export class Guest {
  #asked = new Map();
  #requests = 0;
  #streams = 0;
  #taken = 0;
  #hasTool = false;
  #installed = false;

  onAgent = (reply) => {
    const [, id, status, body] = /^(\S+) (-?\d+)\n(.*)$/s.exec(reply);
    this.#asked.get(id)?.({ status: Number(status), text: atob(body) });
    this.#asked.delete(id);
  };

  onTaken = (bytes) => { this.#taken = bytes; };

  #answer(id) {
    return new Promise((done) => this.#asked.set(id, done));
  }

  async #send(op, bytes, length = bytes.length) {
    const buffer = bytes ? this.M._spike_buffer(length) : 0;
    if (bytes) this.M.HEAPU8.set(bytes, buffer);
    while (!this.M._spike_send(op.charCodeAt(0), buffer, length)) await pause();
  }

  async agent(op, body = new Uint8Array()) {
    const id = `page${++this.#requests}`, answer = this.#answer(id);
    await this.#send('r', new TextEncoder().encode(`${id} ${op}\n${body.toBase64()}\0`));
    const { status, text } = await answer;
    if (status) throw Object.assign(new Error(`${op}: ${status} ${text}`), { status });
    return text;
  }

  // SpringBoard puts new icons on its second page, which the first of them makes, and stays where it is. The page goes
  // again with an install that fails.
  async showIcon() {
    if (this.#installed || !(await this.agent('frontmost')).endsWith('\nHome Screen\n')) return;
    const touch = (op, x) => this.M._spike_live(op.charCodeAt(0), 0, x, 240);
    touch('d', 280);
    for (let x = 260; x >= 40; x -= 20) {
      await new Promise((done) => setTimeout(done, 16));
      touch('m', x);
    }
    touch('u', 40);
  }

  // False if the app is gone: deleted on the Home screen.
  async open(bundle) {
    try {
      await this.agent(`launch ${bundle}`);
      return true;
    } catch (e) {
      if (e.status !== NOT_INSTALLED) throw e;
      return this.#installed = false;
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
    let outcome, shown = -1;
    this.#taken = 0;
    answer.then((said) => { outcome = said; });
    await this.#send('n', null, stream);
    await this.agent('spawn', new TextEncoder().encode(`${TOOL}\0${stream}\0`));
    const piece = new Uint8Array(PIECE);
    let filled = 0, sent = 0;
    const flush = async () => {
      while (!outcome && sent + filled - this.#taken > AHEAD) await pause();
      if (!outcome) await this.#send('b', piece.subarray(0, filled));
      sent += filled;
      filled = 0;
    };
    try {
      const ipa = await getApp((part) => {
        const percent = Math.floor(part * 100), line = new TextEncoder().encode(`% ${percent}\n`);
        if (percent === shown) return;
        shown = percent;
        sent += line.length;
        this.#send('b', line);
      });
      for await (const { bytes } of appStream(ipa)) {
        for (let at = 0; at < bytes.length && !outcome;) {
          const n = Math.min(PIECE - filled, bytes.length - at);
          piece.set(bytes.subarray(at, at + n), filled);
          at += n;
          if ((filled += n) === PIECE) await flush();
        }
      }
      await flush();
    } catch (e) {
      await this.#send('n', null, 0);
      throw e;
    }
    // shortcut: waits for good if the guest kills the installer, give up once the agent's report says so if that is ever seen
    const { status, text } = await answer;
    if (status) throw new Error(`install: ${status} ${text}`);
    this.#installed = true;
    return text;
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
  const file = new Blob(parts), digest = new Uint8Array(await crypto.subtle.digest('SHA-1', await file.arrayBuffer()));
  if (got !== size || Array.from(digest, (b) => b.toString(16).padStart(2, '0')).join('') !== sha1) throw new Error(`${url}: not the file the archive lists`);
  return file;
}

export function listApps(guest, { apps, env }, log, collectGarbage) {
  const list = document.getElementById('apps');
  const tool = fetch(`/f${env.IT_INSTALL}`).then((r) => r.bytes());
  let last = Promise.resolve();
  list.hidden = false;
  for (const app of apps) {
    const row = document.createElement('li'), icon = new Image(), button = document.createElement('button');
    icon.alt = '';
    icon.crossOrigin = 'anonymous';
    if (app.icon) icon.src = `/f${encodeURI(app.icon)}`;
    row.append(icon, app.name, button);
    list.append(row);
    button.textContent = 'Install';
    const file = app.copy ? null : { ...app, url: `/f${encodeURI(app.file)}` };
    let bundle = app.bundle, size;
    const install = async () => {
      const times = [performance.now()], stream = guest.newStream();
      const lap = () => times.push(performance.now());
      button.disabled = true;
      button.textContent = 'Waiting';
      const shown = guest.agent(`dlicon add ${stream}`).then(lap).then(() => guest.showIcon()).catch((e) => log(`page: ${e.message}`));
      const getApp = async (onProgress) => {
        const source = file ?? await lookUp(app.copy);
        ({ bundle, size } = source);
        if (!icon.src && source.icon) icon.src = source.icon;
        const ipa = await download(source, (part) => {
          onProgress(part);
          button.textContent = `${Math.floor(part * 100)}%`;
        });
        lap();
        button.textContent = 'Installing';
        return ipa;
      };
      try {
        const turn = last.then(async () => guest.install(stream, getApp, await tool));
        last = turn.catch(() => {});
        const said = await turn;
        lap();
        button.textContent = 'Open';
        log(`page: installed ${app.name}: placeholder, downloaded, installed at ${times.slice(1).map((t) => ((t - times[0]) / 1000).toFixed(2)).join(', ')} s; ${said}`);
      } catch (e) {
        button.textContent = 'Try Again';
        log(`page: ${app.name}: ${e.stack}`);
      }
      await shown;
      await guest.agent(`dlicon cancel ${stream}`).catch((e) => log(`page: ${e.message}`));
      button.disabled = false;
      if (size > COLLECT_ABOVE) collectGarbage();
    };
    const open = async () => {
      if (!await guest.open(bundle)) button.textContent = 'Install';
    };
    button.onclick = () => (button.textContent === 'Open' ? open() : install()).catch((e) => log(`page: ${e.message}`));
  }
}
