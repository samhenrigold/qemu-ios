import assert from 'node:assert/strict';
import test from 'node:test';
import { tagsOf } from './tags.mjs';

const join = (...parts) => Uint8Array.from(parts.flatMap((p) => (typeof p === 'string' ? [...p].map((c) => c.charCodeAt(0)) : [...p])));
const big = (n) => [n >>> 24, n >>> 16 & 255, n >>> 8 & 255, n & 255], synchsafe = (n) => [n >>> 21, n >>> 14 & 127, n >>> 7 & 127, n & 127];
const utf8 = (s) => [...new TextEncoder().encode(s)], utf16 = (s) => [0xff, 0xfe, ...[...s].flatMap((c) => [c.charCodeAt(0) & 255, c.charCodeAt(0) >> 8])];

test('an MP3 says its names in each version and encoding of ID3', () => {
  const tag = (version, flags, body) => join('ID3', [version, 0, flags], synchsafe(body.length), body, 'sound');
  const frame = (key, text, size = big) => join(key, size(text.length), [0, 0], text), old = (key, text) => join(key, big(text.length).slice(1), text);
  const long = [3, ...utf8('é'.repeat(100))];
  assert.deepEqual(tagsOf(tag(3, 0, join(frame('TIT2', [1, ...utf16('Ä b')]), frame('TXXX', [0, 1]), frame('TPE1', [0, 0xe9]), [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]))), { title: 'Ä b', artist: 'é' });
  assert.deepEqual(tagsOf(tag(4, 0, join(frame('TALB', long, synchsafe), frame('TPE1', [3, ...utf8('One\0Two')], synchsafe)))), { album: 'é'.repeat(100), artist: 'One' });
  assert.deepEqual(tagsOf(tag(2, 0, join(old('TT2', [0, ...utf8('Old')])))), { title: 'Old' });
  assert.equal(tagsOf(tag(3, 0, frame('TPE1', [0, ...utf8('a'.repeat(70000))]))).artist.length, 255);
  const whole = frame('TIT2', [1, ...utf16('ÿx')]), unsynchronised = join(...[...whole].map((b) => (b === 0xff ? [0xff, 0] : [b])));
  assert.deepEqual(tagsOf(tag(3, 0x80, unsynchronised)), { title: 'ÿx' });
  assert.deepEqual(tagsOf(tag(3, 0, join('TIT2', big(5000), [0, 0], [0, 65]))), { title: 'A' });
});
test('an M4A says its names', () => {
  const box = (kind, ...body) => { const all = join(...body); return join(big(all.length + 8), kind, all); }, data = (text) => box('data', big(1), big(0), utf8(text));
  const file = join(box('ftyp', 'M4A '), box('moov', box('mvhd', [0]), box('udta', box('meta', big(0), box('hdlr', [0]), box('ilst', box('\xa9nam', data('Tïtle')), box('covr', data('x')), box('\xa9ART', data('Who')))))));
  assert.deepEqual(tagsOf(file), { title: 'Tïtle', artist: 'Who' });
  for (let cut = 0; cut < file.length; cut++) tagsOf(file.subarray(0, cut));
  assert.deepEqual(tagsOf(join('RIFF....WAVE')), {});
});
