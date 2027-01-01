// node --test services.test.mjs: Weather's questions (qemu-ios docs/stock-service-protocol.md) and what the provider is asked.
import assert from 'node:assert';
import test from 'node:test';
import { answers } from './services.mjs';

const ask = (query) => answers(() => assert.fail())({
  method: 'POST', url: 'http://iphone-wu.apple.com/dgw?imei=0&apptype=weather', headers: [],
  body: new TextEncoder().encode(`<?xml version="1.0" encoding="utf-8"?><request devtype="Apple" api="weather">${query}</request>`),
}, new AbortController().signal).then((reply) => reply.text());
const cities = (ids, unit = 'f') => `<query id="30" timestamp="0" type="getforecastbylocationid"><list>${ids.map((id) => `<id>${id}</id>`).join('')}</list><language>en_US</language><unit>${unit}</unit></query>`;
const forecast = () => ({
  utc_offset_seconds: -28800, current: { time: '2026-12-31T21:30', temperature_2m: 52.4, weather_code: 2, is_day: 0 },
  daily: { time: ['2026-12-31', '2027-01-01', '2027-01-02', '2027-01-03', '2027-01-04', '2027-01-05'], weather_code: [3, 61, 0, 1, 2, 95], temperature_2m_max: [60.2, 58, 59, 61, 62, 63], temperature_2m_min: [-0.2, 41, 40, 42, 43, 44],
    sunrise: Array(6).fill('2026-12-31T07:21'), sunset: Array(6).fill('2026-12-31T17:00') },
});
const provider = (t, reply) => t.mock.method(globalThis, 'fetch', async (href, options) => {
  assert.deepEqual([new URL(href).host.endsWith('.open-meteo.com'), options.redirect, options.credentials], [true, 'error', 'omit']);
  return Response.json(reply);
}).mock;

test('a forecast is the six days the app insists on, for each city asked', async (t) => {
  const asked = provider(t, [forecast(), forecast()]), said = await ask(cities(['USCA0273|12797509', 'USNY0996|2459115']));
  const query = new URL(asked.calls[0].arguments[0]).searchParams;
  assert.deepEqual([query.get('latitude'), query.get('temperature_unit')], ['37.323,40.7143', 'fahrenheit']);
  assert.equal(said.match(/<item>/g).length, 2);
  assert.equal(said.match(/<forecast /g).length, 12);
  assert.match(said, /<location id="USCA0273\|12797509" city="Cupertino"\/>/);
  assert.match(said, /<condition time="21:30" temp="52" code="29"\/><forecast high="60" low="0" code="26" dayofweek="5"\/><forecast high="58" low="41" code="12" dayofweek="6"\/>/);
  assert.match(said, /sunrise="07:21" sunset="17:00"/);
});

test('a city found by name is asked for again by its id', async (t) => {
  const asked = provider(t, { results: [{ name: 'Zürich <b>', latitude: 47.37, longitude: 8.55, admin1: 'Zurich', country_code: 'CH', country: 'Switzerland' }] });
  const said = await ask('<query type="getlocationid"><phrase>Z&#252;rich &amp; co</phrase></query>');
  assert.equal(new URL(asked.calls[0].arguments[0]).searchParams.get('name'), 'Zürich & co');
  assert.match(said, /<city>Zürich &#60;b&#62;<\/city><region>Zurich<\/region>/);
  const [, id] = /<id>([^<]+)<\/id>/.exec(said), again = provider(t, forecast());
  assert.match(await ask(cities([id], 'c')), /city="Zürich &#60;b&#62;"\/><units temperature="C"\/>/);
  assert.equal(new URL(again.calls[0].arguments[0]).searchParams.get('latitude'), '47.37');
});

test('nothing is made up: a city nobody knows, a hole in the forecast, a question out of order', async (t) => {
  const asked = provider(t, { ...forecast(), current: { ...forecast().current, temperature_2m: null } });
  await assert.rejects(ask(cities(['USXX0001|1'])), { status: 422 });
  await assert.rejects(ask(cities([`ltm:${btoa('[91,0,"Nowhere"]')}`])), { status: 422 });
  await assert.rejects(ask(cities(Array(21).fill('USCA0273|12797509'))), { status: 400 });
  await assert.rejects(ask('<query type="getnews"/>'), { status: 400 });
  const stocks = await answers(() => assert.fail())({ method: 'POST', url: 'http://iphone-wu.apple.com/dgw?apptype=finance', headers: [], body: new Uint8Array() });
  assert.match(await stocks.text(), /<list><\/list>/);
  assert.equal(asked.calls.length, 0);
  await assert.rejects(ask(cities(['USCA0273|12797509'])), { status: 502 });
});

test('a search goes where it is answered, and nothing else of Google does', async (t) => {
  const get = (url) => answers(async () => new Response('there'))({ method: 'GET', url, headers: [], body: new Uint8Array() });
  for (const url of ['http://www.google.com/search?q=caf%C3%A9+%26+co&client=safari', 'http://www.google.co.uk/search?hl=en&q=caf%C3%A9+%26+co', 'http://search.google.com/search?q=caf%C3%A9+%26+co&ie=UTF-8', 'http://google.de/m/search?q=caf%C3%A9+%26+co']) {
    assert.equal((await get(url)).headers.get('location'), 'http://lite.duckduckgo.com/lite/?q=caf%C3%A9+%26+co');
  }
  globalThis.published = true;
  t.after(() => { delete globalThis.published; });
  assert.equal((await get('http://search.google.com/search?q=caf%C3%A9+%26+co')).headers.get('location'), 'http://wiby.me/?q=caf%C3%A9+%26+co');
  for (const url of ['http://www.google.com/', 'http://www.google.com/search?tbm=isch&q=a', 'http://www.google.com/searchbyimage?q=a', 'http://scholar.google.com/search?q=a', 'http://www.google.com.evil.test/search?q=a']) assert.equal(await (await get(url)).text(), 'there');
});

test('the first iPhone\'s Maps asks Google where it is now, with what it asked', async () => {
  let asked;
  await answers(async (request) => { asked = request; return new Response('tiles'); })({ method: 'POST', url: 'http://iphone-wu.apple.com/glm/mmap', headers: [['Host', 'iphone-wu.apple.com'], ['Content-Type', 'application/binary']], body: new Uint8Array([1, 2]) });
  assert.deepEqual(asked, { method: 'POST', url: 'http://www.google.com/glm/mmap', headers: [['Content-Type', 'application/binary']], body: new Uint8Array([1, 2]) });
});
