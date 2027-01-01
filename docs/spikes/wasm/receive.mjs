// Receives an .ipa in a worker, whose memory goes with it: in WebKit one of 50 MB took 340 MB of the page's and the network
// process's memory, until the next collection. It goes to the browser's private files as it comes, and is read from there.
import { download } from './apps.mjs';
import { refusal } from './ipa.mjs';
import { ipaFiles, keepIn } from './keep.mjs';

// Where there are no private files (WebKit's private windows), or no room, the .ipa stays in memory.
async function fileFor({ bundle_id, size }) {
  const { quota, usage } = await navigator.storage.estimate();
  if (quota - usage < 2 * size) return;
  const folder = await ipaFiles(), name = encodeURIComponent(bundle_id), file = await folder.getFileHandle(name, { create: true }), handle = await file.createSyncAccessHandle();
  return {
    clear: () => handle.truncate(0),
    write: (bytes, at) => {
      let wrote;
      try {
        wrote = handle.write(bytes, { at });
      } catch {}
      if (wrote !== bytes.length) throw Object.assign(new Error('no room'), { final: true });
    },
    whole: () => {
      handle.close();
      return file.getFile();
    },
    remove: () => {
      handle.close();
      return folder.removeEntry(name);
    },
  };
}

async function take({ app, url, device, symbols, cpu }) {
  keepIn({ id: device });
  const to = await fileFor(app).catch(() => undefined);
  let ipa, reason, why;
  try {
    ipa = await download({ ...app, url, to }, (part) => postMessage({ part }));
    const system = symbols && new Set((await (await fetch(symbols)).text()).split('\n'));
    reason = await refusal(ipa, system, cpu).catch((e) => {
      why = `${e}`;
      return 'Damaged';
    });
    return { ipa, reason, why };
  } finally {
    if (to && (!ipa || reason)) await to.remove().catch(() => {});
  }
}

if (globalThis.WorkerGlobalScope && globalThis.name === 'receive') {
  onmessage = async ({ data }) => postMessage(await take(data).catch((e) => ({ error: `${e}` })));
}

// { ipa, reason, why }: the file, and why it is not worth installing (ipa.mjs).
export async function receive(what, onProgress) {
  const worker = new Worker('/receive.mjs', { type: 'module', name: 'receive' });
  try {
    return await new Promise((done, failed) => {
      worker.onerror = (e) => failed(new Error(`the worker: ${e.message}`));
      worker.onmessage = ({ data }) => {
        if (data.error) failed(new Error(data.error));
        else if ('part' in data) onProgress(data.part);
        else done(data);
      };
      worker.postMessage(what);
    });
  } finally {
    worker.terminate();
  }
}
