import assert from 'node:assert/strict';
import test from 'node:test';
import { edit, heldQuarter, pictureTurn, region, webLink } from './hooks.mjs';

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
});

test('which way up: the page turned by the browser, and with rotation locked', () => {
  assert.equal(pictureTurn(-90, null, 0), 270);
  for (const quarter of [0, 90, 180, 270]) {
    const degrees = quarter === 270 ? -90 : quarter;
    assert.equal(pictureTurn(degrees, quarter, quarter), quarter);
    assert.equal(pictureTurn(degrees, quarter, 0), 0);
  }
  assert.equal(pictureTurn(90, 0, 0), 90);
});

test('how the phone is held: by its own gravity, unless flat or between two', () => {
  assert.deepEqual([[0, -9.8], [-9.8, 0], [0, 9.8], [9.8, 0]].map(([x, y]) => heldQuarter(x, y, 45)), [0, 90, 180, 270]);
  assert.equal(heldQuarter(1, -1, 90), 90);
  assert.equal(heldQuarter(-6.9, -6.9, 0), 0);
});

test('region: the visitor\'s zone, offset, formats and clock', () => {
  const now = new Date();
  assert.deepEqual(region({ timeZone: 'Europe/London', locale: 'en-GB' }, now), ['Europe/London', `${-now.getTimezoneOffset() * 60}`, 'en_GB', '1']);
  assert.deepEqual(region({ timeZone: 'America/New_York', locale: 'en-US' }, now).slice(2), ['en_US', '0']);
  assert.equal(region({ timeZone: 'UTC', locale: 'zh-Hant-TW' }, now)[2], 'zh_TW');
});
