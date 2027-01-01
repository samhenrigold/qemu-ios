// An .ipa as contrib/it-install/it_install.c reads it: unpacked here, for the guest is slow at it and would need the room
// twice. node ipa.mjs IPA [CPU] > OUT writes the same stream to a file (save-app.py).
const text = new TextDecoder();
const encode = (s) => new TextEncoder().encode(s);

async function entries(ipa) {
  const tail = new DataView(await ipa.slice(-65557).arrayBuffer());
  let end = tail.byteLength - 22;
  while (end >= 0 && tail.getUint32(end, true) !== 0x06054b50) end--;
  if (end < 0) throw new Error('not a zip file');
  const count = tail.getUint16(end + 10, true), size = tail.getUint32(end + 12, true), at = tail.getUint32(end + 16, true);
  const dir = new DataView(await ipa.slice(at, at + size).arrayBuffer());
  const found = [];
  for (let i = 0, p = 0; i < count; i++) {
    if (dir.getUint32(p, true) !== 0x02014b50) throw new Error('damaged zip directory');
    const nameLength = dir.getUint16(p + 28, true), unix = dir.getUint8(p + 5) === 3;
    found.push({
      name: text.decode(new Uint8Array(dir.buffer, p + 46, nameLength)),
      encrypted: dir.getUint16(p + 8, true) & 1,
      method: dir.getUint16(p + 10, true),
      packed: dir.getUint32(p + 20, true),
      size: dir.getUint32(p + 24, true),
      link: unix && (dir.getUint32(p + 38, true) >>> 28) === 10,
      at: dir.getUint32(p + 42, true),
    });
    p += 46 + nameLength + dir.getUint16(p + 30, true) + dir.getUint16(p + 32, true);
  }
  return found;
}

async function* content(ipa, e) {
  const head = new DataView(await ipa.slice(e.at, e.at + 30).arrayBuffer());
  if (head.getUint32(0, true) !== 0x04034b50) throw new Error(`damaged zip entry: ${e.name}`);
  const start = e.at + 30 + head.getUint16(26, true) + head.getUint16(28, true);
  let stream = ipa.slice(start, start + e.packed).stream();
  if (e.method === 8) stream = stream.pipeThrough(new DecompressionStream('deflate-raw'));
  else if (e.method) throw new Error(`unknown compression: ${e.name}`);
  let left = e.size;
  for (const reader = stream.getReader(); ;) {
    const { done, value } = await reader.read();
    if (done) break;
    if ((left -= value.length) < 0) break;
    yield value;
  }
  if (left) throw new Error(`wrong size: ${e.name}`);
}

async function whole({ size }, first, chunks) {
  const all = new Uint8Array(size);
  all.set(first);
  let at = first.length;
  for await (const bytes of chunks) {
    all.set(bytes, at);
    at += bytes.length;
  }
  return all;
}

// The best code for a processor that runs up to subtype CPU (6: armv6, 9: armv7), alone: 3.1.3 does not start an app whose
// armv6 slice is off a page boundary.
function thin(bytes, cpu) {
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.length);
  if (view.getUint32(0) !== 0xcafebabe) return bytes;
  let best = { subtype: 0, code: bytes };
  for (let i = 0; i < view.getUint32(4); i++) {
    const [type, subtype, at, size] = [0, 4, 8, 12].map((o) => view.getUint32(8 + 20 * i + o));
    if (type !== 12 || ![6, 9].includes(subtype) || subtype > cpu || at + size > bytes.length) continue;
    if (subtype > best.subtype) best = { subtype, code: bytes.subarray(at, at + size) };
  }
  return best.code;
}

// With one of these at its top iOS 4 takes an app for a bundle of another kind, and finds no Info.plist (MissingBundleIdentifier).
// As a file it is what was a link to the app's own folder, before a tool copied it.
const OTHER_BUNDLES = ['Resources', 'Contents', 'Support Files'];

async function appFiles(ipa) {
  const files = [];
  let app;
  for (const e of await entries(ipa)) {
    const [, bundle, path] = /^Payload\/([^/]+\.app)\/(.+)$/s.exec(e.name) ?? [];
    // Only signatures come as links, and nothing checks those on the prepared device.
    if (!path || path.endsWith('/') || e.link || OTHER_BUNDLES.includes(path)) continue;
    if (bundle !== (app ??= bundle)) throw new Error('more than one app');
    if (e.encrypted) throw new Error('an encrypted zip file');
    if (/[\0-\x1f\x7f]/.test(e.name) || path.split('/').some((part) => ['', '.', '..'].includes(part))) throw new Error(`bad path: ${e.name}`);
    files.push({ ...e, path: `${bundle}/${path}` });
  }
  if (!app) throw new Error('no app in it');
  return { app, files };
}

// What stops an executable from starting, or undefined. A function it lacks only stops it when it is called, and
// linkers don't always mark those.
// shortcut: a missing constant goes unnoticed, read the relocations if an app that does not open is ever due to one
const NEEDED_AT_START = /^_OBJC_|^__NSConcrete/;
function flaw(code, system, cpu) {
  const view = new DataView(code.buffer, code.byteOffset, code.length), u32 = (at) => view.getUint32(at, true);
  if (u32(0) !== 0xfeedface || (u32(8) & 0xffffff) > cpu) return 'Needs a newer device';
  const string = (at) => text.decode(code.subarray(at, code.indexOf(0, at)));
  const libraries = [];
  let symbols;
  for (let i = 0, at = 28; i < u32(16); i++, at += u32(at + 4)) {
    const command = u32(at);
    if (command === 0x21 && u32(at + 16)) return 'Encrypted';
    if (command === 1 && u32(at + 32) + u32(at + 36) > code.length) return 'Damaged';  // a part is missing, and the kernel does not start it
    if (command === 2) symbols = at;
    if ([0xc, 0x80000018, 0x8000001f].includes(command)) libraries.push({ path: string(at + u32(at + 8)), weak: command === 0x80000018 });
    if (u32(at + 4) < 8) throw new Error('damaged executable');
  }
  if (!system) return;
  const elsewhere = ({ path, weak }) => weak || path.startsWith('@');
  if (libraries.some((l) => !elsewhere(l) && !system.has(l.path))) return 'Needs a newer iOS';
  for (let i = 0; symbols && i < u32(symbols + 12); i++) {
    const at = u32(symbols + 8) + 12 * i, kind = code[at + 4], use = view.getUint16(at + 6, true);
    const imported = (kind & 0xef) === 1, weak = use & 0x40, library = libraries[(use >> 8) - 1];
    if (!imported || weak || (library && elsewhere(library))) continue;
    const name = string(u32(symbols + 16) + u32(at));
    if (NEEDED_AT_START.test(name) && !system.has(name)) return 'Needs a newer iOS';
  }
}

const MOST = 1 << 30;  // bytes unpacked: what the guest writes stays in the page's memory

// Why an app is not worth installing, or undefined: appStream() repairs a missing execute bit and a misaligned armv6 slice.
// system: a Set of the lines of symbols.py.
export async function refusal(ipa, system, cpu = 6) {
  const { app, files } = await appFiles(ipa), flaws = [];
  if (files.reduce((sum, f) => sum + f.size, 0) > MOST) return 'Too large';
  for (const f of files) {
    if (f.size < 4096 || f.path.indexOf('/', app.length + 1) > 0) continue;
    const chunks = content(ipa, f), first = (await chunks.next()).value, magic = new DataView(first.buffer, first.byteOffset).getUint32(0);
    if (magic !== 0xcafebabe && magic !== 0xcefaedfe) {
      await chunks.return();
      continue;
    }
    const code = thin(await whole(f, first, chunks), cpu);
    if (new DataView(code.buffer, code.byteOffset).getUint32(12, true) !== 2 && code[0] === 0xce) continue;  // a library
    flaws.push(flaw(code, system, cpu));
  }
  if (!flaws.length) throw new Error('no executable in it');
  return flaws.every(Boolean) ? flaws[0] : undefined;
}

// The values of a property list's top level that are a string or a list of strings.
export function plist(bytes) {
  const words = {}, view = new DataView(bytes.buffer, bytes.byteOffset, bytes.length);
  if (text.decode(bytes.subarray(0, 6)) !== 'bplist') {
    const strings = (s) => [...s.matchAll(/<string>([^<]*)<\/string>/g)].map((m) => m[1]);
    for (const [, key, one, list] of text.decode(bytes).matchAll(/<key>([^<]*)<\/key>\s*(?:(<string>[^<]*<\/string>)|<array>(.*?)<\/array>)/gs)) words[key] ??= one ? strings(one)[0] : strings(list);
    return words;
  }
  const number = (at, size) => bytes.subarray(at, at + size).reduce((n, b) => n * 256 + b, 0), end = bytes.length - 32;
  const offsetSize = bytes[end + 6], size = bytes[end + 7], top = number(end + 16, 8), offsets = number(end + 24, 8);
  function read(index, deep = 0) {
    let at = number(offsets + index * offsetSize, offsetSize), count = bytes[at] & 15;
    const kind = bytes[at++] >> 4;
    if (count === 15 && kind > 3) {
      const wide = 1 << (bytes[at++] & 15);
      count = number(at, wide);
      at += wide;
    }
    if (at + count > bytes.length) throw new Error('damaged property list');
    const inside = (from) => Array.from({ length: count }, (_, i) => read(number(at + (from + i) * size, size), deep + 1));
    if (kind === 5) return text.decode(bytes.subarray(at, at + count));
    if (kind === 6) return String.fromCharCode(...Array.from({ length: count }, (_, i) => view.getUint16(at + 2 * i)));
    if (kind > 9 && count > (deep ? 16 : 1000)) return;  // not one an app needs, and each entry may be as large
    if (kind === 10 && deep === 1) return inside(0).filter((v) => typeof v === 'string');
    if (kind === 13 && !deep) {
      const values = inside(count);
      return Object.fromEntries(inside(0).map((key, i) => [key, values[i]]));
    }
  }
  return read(top) ?? {};
}

// The app's bundle, and the degrees its picture is turned by from its loading picture on, where it says it runs on its side:
// 90 with Home on the right, 270 with Home on the left.
export function sideways({ CFBundleIdentifier: bundle, UIInterfaceOrientation: first, UISupportedInterfaceOrientations: all }) {
  const turns = { UIInterfaceOrientationLandscapeRight: 90, UIInterfaceOrientationLandscapeLeft: 270 };
  return { bundle, turn: turns[first] ?? (Array.isArray(all) && all.every((o) => turns[o]) ? turns[all[0]] : undefined) };
}
export async function facing(ipa) {
  const { app, files } = await appFiles(ipa), info = files.find((f) => f.path === `${app}/Info.plist` && f.size < 1 << 20), parts = [];
  for await (const bytes of content(ipa, info)) parts.push(bytes);
  return sideways(plist(new Uint8Array(await new Blob(parts).arrayBuffer())));
}

// Yields { bytes }, and { total } first: at most that many bytes of files follow. The app's executable has { program: true }.
export async function* appStream(ipa, cpu = 6) {
  const { app, files } = await appFiles(ipa);
  const total = files.reduce((sum, f) => sum + f.size, 0);
  yield { total, bytes: encode(`${total} ${app}\n`) };
  for (const f of files) {
    const chunks = content(ipa, f), first = (await chunks.next()).value ?? new Uint8Array();
    const magic = first.length > 3 ? new DataView(first.buffer, first.byteOffset).getUint32(0) : 0;
    if (magic !== 0xcafebabe && magic !== 0xcefaedfe) {
      yield { bytes: encode(`${f.size} - ${f.path}\n`) };
      yield { bytes: first };
      for await (const bytes of chunks) yield { bytes };
      continue;
    }
    const code = thin(await whole(f, first, chunks), cpu);
    yield { bytes: encode(`${code.length} x ${f.path}\n`) };
    const program = code.length > 16 && f.path.indexOf('/', app.length + 1) < 0 && new DataView(code.buffer, code.byteOffset).getUint32(12, true) === 2;
    yield { bytes: code, program };
  }
  yield { bytes: encode('.\n') };
}

if (globalThis.process && process.argv[1] === import.meta.filename) {
  const { openAsBlob, writeSync } = await import('node:fs');
  for await (const { bytes } of appStream(await openAsBlob(process.argv[2]), Number(process.argv[3] ?? 6))) for (let at = 0; at < bytes.length;) at += writeSync(1, bytes, at);
}
