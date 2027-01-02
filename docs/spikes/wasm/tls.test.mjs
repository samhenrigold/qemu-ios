import assert from 'node:assert/strict';
import net from 'node:net';
import tls from 'node:tls';
import { test } from 'node:test';
import { createCA, TlsServer } from './tls.mjs';

test('TLS 1.0 server completes handshake and transfers data with Node TLS client', async () => {
  const ca = await createCA();
  const caPem = `-----BEGIN CERTIFICATE-----\n${Buffer.from(ca.caDer).toString('base64').match(/.{1,64}/g).join('\n')}\n-----END CERTIFICATE-----\n`;

  const server = net.createServer((sock) => {
    let received = '';
    const srv = new TlsServer(
      ca,
      'example.com',
      (bytes) => sock.write(bytes),
      (plain) => {
        received += Buffer.from(plain).toString('latin1');
        if (received.includes('\r\n\r\n')) {
          srv.write(Buffer.from('HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\n\r\nhello over tls1'));
          srv.close();
          sock.end();
        }
      },
      () => sock.destroy(),
    );
    sock.on('data', (d) => srv.feed(new Uint8Array(d)));
  });

  await new Promise((r) => server.listen(0, '127.0.0.1', r));
  const { port } = server.address();

  try {
    const reply = await new Promise((resolve, reject) => {
      const client = tls.connect({
        host: '127.0.0.1',
        port,
        servername: 'example.com',
        ca: caPem,
        minVersion: 'TLSv1',
        maxVersion: 'TLSv1',
        ciphers: 'AES128-SHA:@SECLEVEL=0',
      }, () => {
        client.write('GET / HTTP/1.1\r\nHost: example.com\r\n\r\n');
      });
      let data = '';
      client.on('data', (d) => { data += d.toString('utf8'); });
      client.on('end', () => resolve(data));
      client.on('error', reject);
    });
    assert.match(reply, /200 OK/);
    assert.match(reply, /hello over tls1/);
  } finally {
    server.close();
  }
});
