// What a page is given for an app beside its .ipa, by the SHA-1 of its executable: the code it runs (SHA1.tbs,
// accel/tcg/tb-trace.c), the WebGL programs it draws with (SHA1.jsonl, warm-programs.mjs) and the pages of the NAND it reads
// beside its own (SHA1.nand.json, one for each device, paged-file.mjs). Hints, from a network.
const SETS = '/sets/{name}';
export const SET_MAX = 2 << 20;  // as in tb-trace.c, which refuses larger ones
const PROGRAMS_MAX = 1 << 20, PROGRAMS = 500;
export const setUrl = (program, kind) => SETS.replace('{name}', `${program}.${kind}`);

// The file, or undefined if there is none or it is larger.
export async function fetchAtMost(url, most, signal = AbortSignal.timeout(10000)) {
  const reply = await fetch(url, { signal });
  if (!reply.ok) return;
  const parts = [];
  let got = 0;
  for (const reader = reply.body.getReader(); ;) {
    const { done, value } = await reader.read();
    if (done) break;
    if ((got += value.length) > most) return void await reader.cancel();
    parts.push(value);
  }
  return new Uint8Array(await new Blob(parts).arrayBuffer());
}

const SHAPES = new Set([0, 1, 4]), all = (values, type, n) => Array.isArray(values) && values.length === n && values.every((v) => typeof v === type);
const whole = (p) => p && all([p.vertex, p.fragment], 'string', 2) && all([p.blend, p.depthTest, p.depthWrite, p.depth], 'boolean', 4) &&
  all([p.mask, p.shape], 'number', 2) && SHAPES.has(p.shape) && all(p.blendFunc, 'number', 4) && all(p.equation, 'number', 2);

// The lines that say what IT_WEBGL_RECORD writes; any other is left out.
export function programsIn(text) {
  return text.split('\n').filter(Boolean).slice(0, PROGRAMS).flatMap((line) => {
    try {
      const p = JSON.parse(line);
      return whole(p) ? [p] : [];
    } catch {
      return [];
    }
  });
}

export async function fetchPrograms(url) {
  const list = await fetchAtMost(url, PROGRAMS_MAX);
  return list && programsIn(new TextDecoder().decode(list));
}
