// What the engine has dropped goes when a collection comes, and each thread's heap has to have one: WebKit keeps the first
// version of a compiled function until then (include/qemu/collect.h). Memories that nobody touches bring it on, as they count
// by their size. It takes some milliseconds.
export const COLLECT_EVERY_MS = 30000;

export function collectGarbage() {
  try {
    for (let i = 0; i < 16; i++) new WebAssembly.Memory({ initial: 16384, maximum: 16384 });
  } catch {}
}
