// How relay.mjs reaches a server from Node.
import http from 'node:http';
import https from 'node:https';
import { pipeline, Readable } from 'node:stream';
import zlib from 'node:zlib';

// A server gets what the guest sent, without the fields that fetch() would add.
const PACKED = { gzip: zlib.createGunzip, 'x-gzip': zlib.createGunzip, deflate: zlib.createInflate, br: zlib.createBrotliDecompress };
const CONNECT_MS = 10000, ways = { 'http:': [http, new http.Agent({ keepAlive: true })], 'https:': [https, new https.Agent({ keepAlive: true })] };
export const ask = (href, asked) => new Promise((done, fail) => {
  const { method, headers, body, signal } = asked, url = new URL(href), [by, agent] = ways[url.protocol];
  const request = by.request(url, { method, agent, signal, maxHeaderSize: 64 << 10, headers: [...headers, ['Accept-Encoding', 'gzip, deflate'], ...(body ? [['Content-Length', body.length]] : [])].reduce((all, [name, value]) => ({ ...all, [name]: value }), {}) });
  request.on('socket', (socket) => {
    if (!socket.connecting) return;
    const late = setTimeout(() => request.destroy(Object.assign(new Error('no connection'), { code: 'ETIMEDOUT' })), CONNECT_MS);
    for (const event of ['connect', 'close']) socket.once(event, () => clearTimeout(late));
  });
  request.on('error', (e) => (request.reusedSocket && e.code === 'ECONNRESET' ? done(ask(href, asked)) : fail(e)));  // the server had ended that one
  request.on('response', (reply) => {
    const pairs = reply.rawHeaders.reduce((all, value, i) => (i % 2 ? [...all.slice(0, -1), [all.at(-1), value]] : [...all, value.toLowerCase()]), []);
    const open = method !== 'HEAD' && ![204, 304].includes(reply.statusCode) && PACKED[reply.headers['content-encoding']?.toLowerCase()];
    const unpacked = open ? pipeline(reply, open(), () => {}) : reply;
    done({ status: reply.statusCode, headers: open ? pairs.filter(([name]) => !/^content-(encoding|length)$/.test(name)) : pairs, body: Readable.toWeb(unpacked) });
  });
  request.end(body);
});
