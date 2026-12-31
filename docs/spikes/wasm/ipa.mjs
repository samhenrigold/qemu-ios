// An .ipa as contrib/it-install/it_install.c reads it: unpacked here, for the guest is slow at it and would need the room
// twice. node ipa.mjs IPA > OUT writes the same stream to a file (save-app.py).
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

// The armv6 code alone: 3.1.3 does not start an app whose armv6 slice is off a page boundary.
function thin(bytes) {
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.length);
  if (view.getUint32(0) !== 0xcafebabe) return bytes;
  for (let i = 0; i < view.getUint32(4); i++) {
    const [type, subtype, at, size] = [0, 4, 8, 12].map((o) => view.getUint32(8 + 20 * i + o));
    if (type === 12 && subtype === 6 && at + size <= bytes.length) return bytes.subarray(at, at + size);
  }
  return bytes;
}

// Yields { bytes }, and { total } first: at most that many bytes of files follow. The app's executable has { program: true }.
export async function* appStream(ipa) {
  const files = [];
  let app;
  for (const e of await entries(ipa)) {
    const [, bundle, path] = /^Payload\/([^/]+\.app)\/(.+)$/s.exec(e.name) ?? [];
    // Only signatures come as links, and nothing checks those on the prepared device.
    if (!path || path.endsWith('/') || e.link) continue;
    if (bundle !== (app ??= bundle)) throw new Error('more than one app');
    if (e.encrypted) throw new Error('an encrypted zip file');
    if (/[\0-\x1f\x7f]/.test(e.name) || path.split('/').some((part) => ['', '.', '..'].includes(part))) throw new Error(`bad path: ${e.name}`);
    files.push({ ...e, path: `${bundle}/${path}` });
  }
  if (!app) throw new Error('no app in it');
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
    const whole = [first];
    for await (const bytes of chunks) whole.push(bytes);
    const code = thin(new Uint8Array(await new Blob(whole).arrayBuffer()));
    yield { bytes: encode(`${code.length} x ${f.path}\n`) };
    const program = code.length > 16 && f.path.indexOf('/', app.length + 1) < 0 && new DataView(code.buffer, code.byteOffset).getUint32(12, true) === 2;
    yield { bytes: code, program };
  }
  yield { bytes: encode('.\n') };
}

if (globalThis.process && process.argv[1] === import.meta.filename) {
  const { openAsBlob, writeSync } = await import('node:fs');
  for await (const { bytes } of appStream(await openAsBlob(process.argv[2]))) for (let at = 0; at < bytes.length;) at += writeSync(1, bytes, at);
}
