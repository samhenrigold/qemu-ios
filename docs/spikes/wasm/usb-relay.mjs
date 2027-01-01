// Gives the page on an iPhone the Mac's test server over USB: node usb-relay.mjs UDID SERVER-PORT
// Keeps connections open to webkit-host.swift's Relay on the phone, through usbmuxd, and ties each to the server when
// the page first uses it.
import net from 'node:net';

const PHONE_PORT = 8124, SPARE = 8;
const [udid, serverPort] = [process.argv[2], Number(process.argv[3])];

function request(message) {
  const body = `<?xml version="1.0" encoding="UTF-8"?><plist version="1.0"><dict>${Object.entries({
    ClientVersionString: 'usb-relay', ProgName: 'usb-relay', ...message,
  }).map(([k, v]) => `<key>${k}</key>${typeof v === 'number' ? `<integer>${v}</integer>` : `<string>${v}</string>`}`).join('')}</dict></plist>`;
  const head = Buffer.alloc(16);
  [16 + body.length, 1, 8, 1].forEach((n, i) => head.writeUInt32LE(n, 4 * i));
  const socket = net.connect('/var/run/usbmuxd');
  socket.write(Buffer.concat([head, Buffer.from(body)]));
  return new Promise((done, fail) => {
    let got = Buffer.alloc(0);
    socket.on('error', fail);
    socket.on('data', function more(chunk) {
      got = Buffer.concat([got, chunk]);
      if (got.length < 16 || got.length < got.readUInt32LE(0)) return;
      socket.off('data', more);
      socket.pause();
      done([socket, got.subarray(16, got.readUInt32LE(0)).toString()]);
    });
  });
}

async function phone() {
  const [socket, list] = await request({ MessageType: 'ListDevices' });
  socket.destroy();
  const entry = list.split('<key>Properties</key>').slice(1).find((d) => d.includes('>USB<') && d.includes(`<string>${udid}</string>`));
  if (!entry) throw new Error(`${udid} is not connected over USB`);
  return Number(/<key>DeviceID<\/key>\s*<integer>(\d+)/.exec(entry)[1]);
}

const device = await phone();
let told = false;
async function open() {
  const port = (PHONE_PORT & 0xff) << 8 | PHONE_PORT >> 8;
  for (;;) {
    const [tunnel, reply] = await request({ MessageType: 'Connect', DeviceID: device, PortNumber: port });
    if (!/<key>Number<\/key>\s*<integer>0</.test(reply)) {  // the app isn't listening yet
      tunnel.destroy();
      await new Promise((later) => setTimeout(later, 200));
      continue;
    }
    if (!told) console.log('relay: connected');
    told = true;
    let used = false;
    tunnel.on('error', () => {});
    tunnel.on('close', () => { if (!used) open(); });
    tunnel.once('readable', () => {
      if (!tunnel.readableLength) return;
      used = true;
      open();
      const server = net.connect(serverPort, '127.0.0.1');
      server.on('error', () => tunnel.destroy());
      server.on('close', () => tunnel.destroy());
      tunnel.on('close', () => server.destroy());
      tunnel.pipe(server).pipe(tunnel);
    });
    return;
  }
}
for (let i = 0; i < SPARE; i++) open();
