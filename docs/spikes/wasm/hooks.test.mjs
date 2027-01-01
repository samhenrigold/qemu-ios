import assert from 'node:assert/strict';
import test from 'node:test';
import { edit, region, songPlist, webLink } from './hooks.mjs';

test('typing: what a key, a deletion, an accent and an emoji change', () => {
  assert.deepEqual(edit('.', '.a'), { remove: 0, add: 'a' });
  assert.deepEqual(edit('.', ''), { remove: 1, add: '' });
  assert.deepEqual(edit('.n', '.ñ'), { remove: 1, add: 'ñ' });
  assert.deepEqual(edit('.😀', '.😁'), { remove: 1, add: '😁' });
});

test('links: only web addresses, with the owner in plain sight', () => {
  for (const bad of ['javascript:alert(1)', 'data:text/html,x', 'file:///etc/passwd', 'tel:1', 'http://', '//example.com', '']) assert.equal(webLink(bad), null);
  const link = webLink('http://www.apple.com@evil.example/a?b');
  assert.deepEqual(link, { href: 'http://evil.example/a?b', host: 'evil.example', rest: '/a?b' });
  assert.match(webLink('https://аpple.com/').host, /^xn--/);
  assert.match(webLink(`https://www.apple.com.${'a.'.repeat(60)}evil.example/`).host, /^….*evil\.example$/);
});

test('region: the visitor\'s zone, offset, formats and clock', () => {
  const now = new Date();
  assert.deepEqual(region({ timeZone: 'Europe/London', locale: 'en-GB' }, now), ['Europe/London', `${-now.getTimezoneOffset() * 60}`, 'en_GB', '1']);
  assert.deepEqual(region({ timeZone: 'America/New_York', locale: 'en-US' }, now).slice(2), ['en_US', '0']);
  assert.equal(region({ timeZone: 'UTC', locale: 'zh-Hant-TW' }, now)[2], 'zh_TW');
});

test('a song: its name cannot add to the description', () => {
  assert.equal(songPlist('x.ogg', 3), null);
  assert.equal(songPlist('x.mp3', NaN), null);
  const { filename, plist } = songPlist('A</string><key>&\n.b.MP3', 1.5);
  assert.equal(filename, 'audio.mp3');
  assert.match(plist, /<string>A&#60;\/string&#62;&#60;key&#62;&#38; \.b<\/string>/);
  assert.match(plist, /<integer>1500</);
});
