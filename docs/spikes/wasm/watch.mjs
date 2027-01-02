import { COLLECT_EVERY_MS, collectGarbage } from './collect.mjs';

// Says once where the machine stands when the guest has not run for 5 s though it should: what the vCPU, the main loop and
// the graphics thread were doing (include/qemu/doing.h, whose numbers these are), or that the page's own thread stopped.
// A worker, as the page's thread may be what hangs. WebKit sends a worker's requests through that thread too, so what it
// says also goes to a file, which the next visit's watcher reads back.
const DOING = ['runs', 'sleeps', 'waits for the BQL', 'collects garbage', 'compiles a module', 'waits for graphics', 'compiles a shader', 'visits the event loop'];
const SLEEP = 1, CHANGES = 3, RUNS = 6, RUNNING = 7, MAIN_UNTIL = 8, INTERRUPTS = 9, BQL = 10, BQL_LINE = 11, PAGE = 12, POWER = 13;
const SECONDS = 5;

// Call once a second with the shared array and the words' index in it; returns the report, once, or nothing.
export function watcher(i32, at, text, now = Date.now) {
  const word = (i) => Atomics.load(i32, at + i);
  let runs, main, page, still = 0, pageStill = 0, told = false;
  return () => {
    const went = runs !== (runs = word(RUNS)), mainWent = main !== (main = word(CHANGES + 1));
    pageStill = page === (page = word(PAGE)) ? pageStill + 1 : 0;
    if (page < 0) {  // the page is hidden
      still = pageStill = 0;
      return;
    }
    const until = word(MAIN_UNTIL), late = until < 0 ? -Infinity : (now() & 0x7fffffff) - until;
    const wanted = Atomics.load(i32, word(INTERRUPTS) >> 2);
    const off = Atomics.load(i32, word(POWER) >> 2) === 1;  // PSCI_OFF: no interrupt wakes it then
    const asleep = word(0) === SLEEP && (off || !wanted) && (mainWent || (word(1) === SLEEP && late < 0));
    still = went || asleep || !word(RUNNING) ? 0 : still + 1;
    if (told || (still < SECONDS && pageStill < SECONDS)) return;
    told = true;
    return `${still >= SECONDS ? 'the guest' : 'the page’s thread'} stopped: vCPU ${DOING[word(0)]}${wanted ? ` with interrupt 0x${wanted.toString(16)} pending` : ''}, `
      + `main loop ${DOING[word(1)]}${late > 0 ? ` and is ${late} ms late` : ''}, graphics ${DOING[word(2)]}, `
      + `BQL ${word(BQL) ? `last taken at ${text(word(BQL))}:${word(BQL_LINE)}` : 'free'}, page’s thread still for ${pageStill} s`;
  };
}

async function keptFile() {
  const root = await navigator.storage.getDirectory();
  return (await root.getFileHandle('stopped.txt', { create: true })).createSyncAccessHandle();
}

globalThis.onmessage = async ({ data: { memory, at } }) => {
  const i32 = new Int32Array(memory), u8 = new Uint8Array(memory);
  const text = (p) => String.fromCharCode(...u8.slice(p, u8.indexOf(0, p))).replace(/.*\//, '');
  const file = await keptFile().catch(() => null);  // another tab has it, or a private window has none
  if (file?.getSize()) {
    const old = new Uint8Array(file.getSize());
    file.read(old, { at: 0 });
    file.truncate(0);
    postMessage(`the last visit ended with: ${new TextDecoder().decode(old)}`);
  }
  const look = watcher(i32, at, text);
  setInterval(collectGarbage, COLLECT_EVERY_MS);
  setInterval(() => {
    const report = look();
    if (!report) return;
    file?.write(new TextEncoder().encode(`${new Date().toISOString()} ${report}`), { at: 0 });
    file?.flush();
    postMessage(report);
  }, 1000);
};
