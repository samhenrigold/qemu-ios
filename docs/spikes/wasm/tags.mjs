// The title, artist and album that a song's file says: an MP3's ID3v2 tag or an M4A's list. {} for what isn't there or isn't
// as it should be. shortcut: no ID3v1, whose names end after 30 letters; read it when old MP3s come without names
const ID3 = { TIT2: 'title', TPE1: 'artist', TALB: 'album', TT2: 'title', TP1: 'artist', TAL: 'album' };
const LIST = { '\xa9nam': 'title', '\xa9ART': 'artist', '\xa9alb': 'album' };
export const NO_ARTIST = 'Unknown Artist';  // 1.0's iPod opens on its artists, and says No Music when no song has one
const MOST = 255;  // letters of a name, as in contrib/it-media: itmedia refuses a description over 64 KB
const ENCODINGS = ['windows-1252', 'utf-16', 'utf-16be', 'utf-8'];
const latin = (bytes) => String.fromCharCode(...bytes);

export function tagsOf(bytes) {
  const found = {}, say = (key, text) => {
    const first = text.split('\0')[0].trim().slice(0, MOST);
    if (key && first) found[key] ??= first;
  };
  try {
    if (latin(bytes.subarray(0, 3)) === 'ID3') id3(bytes, say);
    else if (latin(bytes.subarray(4, 8)) === 'ftyp') list(bytes, say);
  } catch (e) {
    if (!(e instanceof RangeError)) throw e;  // a file that ends early: what came before counts
  }
  return found;
}

const plain = (bytes) => bytes.filter((b, i) => b || bytes[i - 1] !== 0xff);  // without unsynchronisation
function id3(bytes, say) {
  const version = bytes[3], small = (b, at) => b[at] << 21 | b[at + 1] << 14 | b[at + 2] << 7 | b[at + 3], end = 10 + small(bytes, 6);
  if (version < 2 || version > 4) return;
  const tag = bytes[5] & 0x80 && version < 4 ? plain(bytes.subarray(10, end)) : bytes.subarray(10, end), view = new DataView(tag.buffer, tag.byteOffset, tag.length);
  const name = version === 2 ? 3 : 4, head = version === 2 ? 6 : 10;
  let at = bytes[5] & 0x40 && version > 2 ? (version === 4 ? small(tag, 0) : 4 + view.getUint32(0)) : 0;
  while (at + head < tag.length && tag[at]) {
    const key = ID3[latin(tag.subarray(at, at + name))], size = version === 2 ? view.getUint32(at + 2) & 0xffffff : version === 4 ? small(tag, at + 4) : view.getUint32(at + 4);
    const text = tag.subarray(at + head, at + head + size), undone = version === 4 && tag[at + 9] & 2 ? plain(text) : text;
    if (key && undone.length > 1) say(key, new TextDecoder(ENCODINGS[undone[0]] ?? 'utf-8').decode(undone.subarray(1)).replace(/^\ufeff/, ''));
    at += head + size;
  }
}

function list(bytes, say) {
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.length);
  const walk = (at, end, each) => {
    while (at + 8 <= end) {
      const size = view.getUint32(at) || end - at;
      if (size < 8 || at + size > end) return;  // also one with 64 bits, which is the sound itself
      each(latin(bytes.subarray(at + 4, at + 8)), at + 8, at + size);
      at += size;
    }
  };
  const inside = (path, at, end, each) => walk(at, end, (kind, from, to) => {
    if (kind !== path[0]) return;
    if (path.length === 1) each(from, to);
    else inside(path.slice(1), from + (kind === 'meta' ? 4 : 0), to, each);
  });
  inside(['moov', 'udta', 'meta', 'ilst'], 0, bytes.length, (at, end) => walk(at, end, (kind, from, to) =>
    LIST[kind] && inside(['data'], from, to, (a, b) => say(LIST[kind], new TextDecoder().decode(bytes.subarray(a + 8, b))))));
}
