// Installs apps in the running guest: contrib/it-agent answers, contrib/it-install takes the files.
import { appStream } from './ipa.mjs';

const PIECE = 256 << 10, AHEAD = 4 << 20;  // bytes of an app given at once, and given before the guest has read them
const TOOL = '/var/tmp/it_install';
const pause = () => new Promise((done) => setTimeout(done, 10));

export class Guest {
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

  async #send(op, bytes, length = bytes.length) {
    const buffer = bytes ? this.M._spike_buffer(length) : 0;
    if (bytes) this.M.HEAPU8.set(bytes, buffer);
    while (!this.M._spike_send(op.charCodeAt(0), buffer, length)) await pause();
  }

  async agent(op, body = new Uint8Array()) {
    const id = `page${++this.#requests}`, answer = this.#answer(id);
    await this.#send('r', new TextEncoder().encode(`${id} ${op}\n${body.toBase64()}\0`));
    const { status, text } = await answer;
    if (status) throw new Error(`${op}: ${status} ${text}`);
    return text;
  }

  async install(ipa, tool) {
    if (!this.#hasTool) await this.agent(`put ${TOOL} 755`, tool);
    this.#hasTool = true;
    const stream = ++this.#streams, answer = this.#answer('stream');
    let outcome;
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
    return text;
  }
}

// archive.org's downloads redirect and send no CORS header; its /cors/ does, and the archive's API.
async function lookUp(copy) {
  const reply = await fetch(`https://legacystore.app/api/v1/copies/${copy}`);
  if (!reply.ok) throw new Error(`copy ${copy}: ${reply.status}`);
  const { ia_item_id: item, filename, size, binary, bundle_id: bundle } = await reply.json();
  return { url: `https://archive.org/cors/${encodeURIComponent(item)}/${filename.split('/').map(encodeURIComponent).join('/')}`, size, sha1: binary.sha1, bundle, icon: binary.icon_url };
}

async function download({ url, size, sha1 }, onProgress) {
  const reply = await fetch(url);
  if (!reply.ok) throw new Error(`${url}: ${reply.status}`);
  const parts = [];
  let got = 0;
  for (const reader = reply.body.getReader(); ;) {
    const { done, value } = await reader.read();
    if (done) break;
    parts.push(value);
    if ((got += value.length) > size) {
      await reader.cancel();
      break;
    }
    onProgress(got / size);
  }
  const file = new Blob(parts);
  if (got !== size || new Uint8Array(await crypto.subtle.digest('SHA-1', await file.arrayBuffer())).toHex() !== sha1) throw new Error(`${url}: not the file the archive lists`);
  return file;
}

export function listApps(guest, { apps, env }, log) {
  const list = document.getElementById('apps');
  const tool = fetch(`/f${env.IT_INSTALL}`).then((r) => r.bytes());
  let last = Promise.resolve();
  list.hidden = false;
  for (const [i, app] of apps.entries()) {
    const row = document.createElement('li'), icon = new Image(), button = document.createElement('button');
    icon.alt = '';
    icon.crossOrigin = 'anonymous';
    if (app.icon) icon.src = `/f${encodeURI(app.icon)}`;
    row.append(icon, app.name, button);
    list.append(row);
    button.textContent = 'Install';
    const file = app.copy ? null : { ...app, url: `/f${encodeURI(app.file)}` };
    let bundle = app.bundle;
    const install = async () => {
      const times = [performance.now()], placeholder = `page-${i}`;
      const lap = () => times.push(performance.now());
      button.disabled = true;
      button.textContent = '0%';
      const shown = guest.agent(`dlicon add ${placeholder}`).then(lap, (e) => log(`page: ${e.message}`));
      try {
        const source = file ?? await lookUp(app.copy);
        bundle = source.bundle;
        if (!icon.src && source.icon) icon.src = source.icon;
        const ipa = await download(source, (part) => { button.textContent = `${Math.floor(part * 100)}%`; });
        lap();
        button.textContent = 'Waiting';
        const turn = last.then(async () => {
          button.textContent = 'Installing';
          return guest.install(ipa, await tool);
        });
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
      await guest.agent(`dlicon cancel ${placeholder}`).catch((e) => log(`page: ${e.message}`));
      button.disabled = false;
    };
    button.onclick = () => (button.textContent === 'Open' ? guest.agent(`launch ${bundle}`).catch((e) => log(`page: ${e.message}`)) : install());
  }
}
