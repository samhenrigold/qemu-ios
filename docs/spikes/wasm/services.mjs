// What answers some of the guest's own apps, as the Mac app's web proxy does (LightTouchDevice/WebProxyAdapters.swift).

// Weather's provider. Open-Meteo (open-meteo.com/en/terms): free for noncommercial use, under 10,000 calls a day, data under CC BY 4.0,
// so it has to be named: the app links to it, but shows the mark of Yahoo, so the site has to name it too. Each visitor's browser asks for itself.
const PLACES = 'https://geocoding-api.open-meteo.com/v1/search', FORECAST = 'https://api.open-meteo.com/v1/forecast';
const WEATHER_CREDIT = 'http://open-meteo.com/';

const OVER = ['gdata.youtube.com', 'api.openfeint.com'];  // YouTube's old service ended in 2015, OpenFeint in 2012
const YAHOO = { 'USCA0273|12797509': [37.323, -122.032, 'Cupertino'], 'USNY0996|2459115': [40.7143, -74.006, 'New York'] };
// Yahoo's pictures by the codes of the World Meteorological Organization: by day, and by night where that differs.
const SKY = { 0: [32, 31], 1: [34, 33], 2: [30, 29], 3: [26], 45: [20], 48: [20], 51: [9], 53: [9], 55: [9], 56: [8], 57: [8], 61: [12], 63: [12], 65: [12], 66: [10], 67: [10],
  71: [16], 73: [16], 75: [16], 77: [16], 80: [11], 81: [11], 82: [11], 85: [14], 86: [14], 95: [4], 96: [3], 99: [3] };
const PROBE = 'http://www.apple.com/library/test/success.html';  // the system asks for it after it joins a network, which is a hotel's if the page differs
const DAYS = 6;  // as many as the app reads, no fewer

const fail = (status, text) => { throw Object.assign(new Error(text), { status }); };
const number = (value, least, most) => (Number.isFinite(value) && value >= least && value <= most ? value : fail(502, 'Not a forecast'));
const degrees = (value) => Math.round(number(value, -200, 200)) + 0;  // never -0
const word = (value, most = 200) => (typeof value === 'string' && value.length <= most && !/[\0-\x1f\x7f]/.test(value) ? value : null);
const xml = (value) => String(value).replace(/[&<>"]/g, (c) => `&#${c.charCodeAt(0)};`);
const unxml = (value) => value.replace(/&(?:#(\d{1,7})|#x([\da-f]{1,6})|(amp|lt|gt|quot|apos));/gi, (_, ten, hex, name) => (
  name ? { amp: '&', lt: '<', gt: '>', quot: '"', apos: "'" }[name.toLowerCase()] : String.fromCodePoint(Math.min(ten ? Number(ten) : parseInt(hex, 16), 0x10ffff))));
const element = (name, attributes) => `<${name}${Object.entries(attributes).map(([k, v]) => ` ${k}="${xml(v)}"`).join('')}/>`;

const idOf = (place) => `ltm:${btoa(String.fromCharCode(...new TextEncoder().encode(JSON.stringify(place))))}`;
function placeOf(id) {
  let place = Object.hasOwn(YAHOO, id) && YAHOO[id];
  try {
    place ||= id.startsWith('ltm:') && JSON.parse(new TextDecoder().decode(Uint8Array.from(atob(id.slice(4)), (c) => c.charCodeAt(0))));
    return [number(place[0], -90, 90), number(place[1], -180, 180), word(place[2]) || fail(422)];
  } catch {
    return fail(422, 'Not a city');
  }
}

async function ask(address, query, signal) {
  const reply = await fetch(`${address}?${new URLSearchParams(query)}`, { signal: AbortSignal.any([signal, AbortSignal.timeout(20000)]), redirect: 'error', credentials: 'omit', referrerPolicy: 'no-referrer' });
  return reply.ok ? reply.json() : fail(502, 'No weather');
}

async function search(phrase, signal) {
  if (phrase.length < 2) return '';
  const { results = [] } = await ask(PLACES, { name: phrase, count: 10, language: 'en', format: 'json' }, signal);
  return results.slice(0, 10).map((r) => {
    const name = word(r.name) || fail(502, 'No city'), fields = {
      id: idOf([number(r.latitude, -90, 90), number(r.longitude, -180, 180), name]), city: name, region: word(r.admin1) ?? '', regionname: word(r.admin1) ?? '',
      country: word(r.country_code, 8) ?? '', countryname: word(r.country) ?? '',
    };
    return `<item>${Object.entries(fields).map(([k, v]) => `<${k}>${xml(v)}</${k}>`).join('')}</item>`;
  }).join('');
}

// The moon from a new one on 6 January 2000, 18:15 UTC, and the mean month.
function moon(seconds) {
  const cycle = (((seconds - 947182500) / (29.53059 * 86400)) % 1 + 1) % 1;
  return { moonfacevisible: (50 * (1 - Math.cos(2 * Math.PI * cycle))).toFixed(3), moonphase: Math.floor(cycle * 8 + 0.5) % 8 };
}
const clock = (value) => /^\d{4}-\d\d-\d\dT(\d\d:\d\d)$/.exec(value)?.[1] ?? fail(502, 'Not a forecast');
const sky = (code, night = 0) => (SKY[code] ? SKY[code][night] ?? SKY[code][0] : fail(502, 'Not a forecast'));

function city(id, name, unit, { utc_offset_seconds: offset, current, daily }) {
  const days = Array.from({ length: DAYS }, (_, i) => ({
    high: degrees(daily.temperature_2m_max[i]), low: degrees(daily.temperature_2m_min[i]), code: sky(daily.weather_code[i]),
    dayofweek: number(new Date(daily.time[i]).getUTCDay(), 0, 6) + 1,
  }));
  const now = number(Date.parse(`${current.time}Z`), 0, Infinity) / 1000 - number(offset, -50400, 50400);
  return `<item>${element('location', { id, city: name })}${element('units', { temperature: unit.toUpperCase() })}${
    element('astronomy', { sunrise: clock(daily.sunrise[0]), sunset: clock(daily.sunset[0]), ...moon(now) })}${
    element('condition', { time: clock(current.time), temp: degrees(current.temperature_2m), code: sky(current.weather_code, current.is_day ? 0 : 1) })}${
    days.map((day) => element('forecast', day)).join('')}<link>${WEATHER_CREDIT}</link></item>`;
}

async function forecasts(ids, unit, signal) {
  const places = ids.map(placeOf), got = await ask(FORECAST, {
    latitude: places.map(([latitude]) => latitude).join(), longitude: places.map(([, longitude]) => longitude).join(), current: 'temperature_2m,weather_code,is_day',
    daily: 'weather_code,temperature_2m_max,temperature_2m_min,sunrise,sunset', temperature_unit: unit === 'c' ? 'celsius' : 'fahrenheit', timezone: 'auto', forecast_days: DAYS,
  }, signal);
  const all = [got].flat();
  return all.length === ids.length ? ids.map((id, i) => city(id, places[i][2], unit, all[i])).join('') : fail(502, 'No weather');
}

const listed = (list) => new Response(`<?xml version="1.0" encoding="UTF-8"?><response><result><list>${list}</list></result></response>`, { headers: { 'Content-Type': 'text/xml; charset=utf-8' } });

async function weather(body, signal) {
  const [, type] = /<query\b[^>]*\btype="(\w+)"/.exec(body) ?? [], all = (name) => [...body.matchAll(new RegExp(`<${name}>([^<]{0,2048})</${name}>`, 'g'))].map((m) => unxml(m[1]));
  const ids = all('id'), [phrase] = all('phrase'), [unit] = all('unit');
  let list;
  if (type === 'getlocationid' && word(phrase) !== null) list = await search(phrase, signal);
  else if (type === 'getforecastbylocationid' && ids.length && ids.length <= 20 && /^[cf]$/.test(unit)) list = await forecasts(ids, unit, signal);
  else fail(400, 'Not a question about the weather');
  return listed(list);
}

// Google answers no search of a browser this old any more (tried 2027-01-01): Safari's field and Google's front page lead to
// DuckDuckGo's plain page instead, and where the page is published to Wiby: DuckDuckGo has a puzzle for what comes from Cloudflare.
// To undo it, take this function out and the line that calls it.
const searchPage = () => (globalThis.published ? 'http://wiby.me/' : 'http://lite.duckduckgo.com/lite/');
function elsewhere({ hostname, pathname, searchParams }) {
  const words = /^((www|search)\.)?google(\.com?)?(\.\w\w)?$/.test(hostname) && /^(\/m)?\/search$/.test(pathname) && !searchParams.has('tbm') && searchParams.get('q');
  return words && new Response(null, { status: 302, headers: { Location: `${searchPage()}?${new URLSearchParams({ q: words })}` } });
}

// Network's answer(): these, and for all else what the site's relay brings.
export const answers = (pages) => async (request, signal) => {
  const url = new URL(request.url), { hostname, pathname, searchParams } = url, search = elsewhere(url);
  if (search) return search;
  if (request.url === PROBE) return new Response('<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>', { headers: { 'Content-Type': 'text/html' } });
  if (OVER.includes(hostname)) fail(410, 'Gone');
  if (request.method === 'POST' && hostname === 'iphone-wu.apple.com' && pathname === '/dgw') {
    const app = searchParams.get('apptype');
    if (app === 'weather') return weather(new TextDecoder().decode(request.body), signal);
    if (app === 'finance') return listed('');  // no quotes: refused, 1.0's Stocks would go on asking
  }
  if (hostname === 'iphone-wu.apple.com' && pathname === '/glm/mmap') {  // 1.0's Maps, which asked Google by way of Apple: later ones ask it themselves
    return pages({ ...request, url: 'http://www.google.com/glm/mmap', headers: request.headers.filter(([name]) => !/^host$/i.test(name)) }, signal);
  }
  return pages(request, signal);
};
