// Pure-JS TLS 1.0 server (TLS_RSA_WITH_AES_128_CBC_SHA) for the guest's old SecureTransport.
// Generates a fresh per-session RSA-2048 CA and per-host leaf certs via WebCrypto, and terminates
// TLS 1.0 in the page so typed https:// addresses work over any relay without hardcoded keys.
import { Sha1 } from './sha1.mjs';

const concat = (...parts) => {
  const out = new Uint8Array(parts.reduce((n, p) => n + p.length, 0));
  let at = 0;
  for (const p of parts) { out.set(p, at); at += p.length; }
  return out;
};
const u16 = (n) => new Uint8Array([n >> 8 & 0xff, n & 0xff]);
const u24 = (n) => new Uint8Array([n >> 16 & 0xff, n >> 8 & 0xff, n & 0xff]);
const ascii = (s) => Uint8Array.from(s, (c) => c.charCodeAt(0));

function sha1(bytes) {
  const hex = new Sha1().update(bytes).hex(), out = new Uint8Array(20);
  for (let i = 0; i < 20; i++) out[i] = parseInt(hex.slice(i * 2, i * 2 + 2), 16);
  return out;
}

const MD5_S = [7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21];
const MD5_K = Uint32Array.from({ length: 64 }, (_, i) => Math.floor(Math.abs(Math.sin(i + 1)) * 0x100000000));
function md5(bytes) {
  const len = bytes.length, padded = new Uint8Array(((len + 8 >> 6) + 1) << 6), view = new DataView(padded.buffer);
  padded.set(bytes);
  padded[len] = 0x80;
  view.setUint32(padded.length - 8, (len * 8) >>> 0, true);
  view.setUint32(padded.length - 4, Math.floor(len / 0x20000000), true);
  let a0 = 0x67452301, b0 = 0xefcdab89, c0 = 0x98badcfe, d0 = 0x10325476;
  const m = new Uint32Array(16);
  for (let at = 0; at < padded.length; at += 64) {
    for (let i = 0; i < 16; i++) m[i] = view.getUint32(at + i * 4, true);
    let a = a0, b = b0, c = c0, d = d0;
    for (let i = 0; i < 64; i++) {
      let f, g;
      if (i < 16) { f = (b & c) | (~b & d); g = i; }
      else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) & 15; }
      else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) & 15; }
      else { f = c ^ (b | ~d); g = (7 * i) & 15; }
      const s = MD5_S[(i >> 4) * 4 + (i & 3)], x = (a + f + MD5_K[i] + m[g]) >>> 0;
      a = d; d = c; c = b; b = (b + ((x << s) | (x >>> (32 - s)))) >>> 0;
    }
    a0 = (a0 + a) >>> 0; b0 = (b0 + b) >>> 0; c0 = (c0 + c) >>> 0; d0 = (d0 + d) >>> 0;
  }
  const out = new Uint8Array(16), ov = new DataView(out.buffer);
  ov.setUint32(0, a0, true); ov.setUint32(4, b0, true); ov.setUint32(8, c0, true); ov.setUint32(12, d0, true);
  return out;
}

function hmac(hash, key, msg) {
  const k = new Uint8Array(64);
  k.set(key.length > 64 ? hash(key) : key);
  const i = new Uint8Array(64), o = new Uint8Array(64);
  for (let n = 0; n < 64; n++) { i[n] = k[n] ^ 0x36; o[n] = k[n] ^ 0x5c; }
  return hash(concat(o, hash(concat(i, msg))));
}

function pHash(hash, secret, seed, len) {
  const out = new Uint8Array(len);
  let a = seed, at = 0;
  while (at < len) {
    a = hmac(hash, secret, a);
    const p = hmac(hash, secret, concat(a, seed));
    out.set(p.subarray(0, Math.min(p.length, len - at)), at);
    at += p.length;
  }
  return out;
}

function prf10(secret, label, seed, len) {
  const half = Math.ceil(secret.length / 2), full = concat(ascii(label), seed);
  const a = pHash(md5, secret.subarray(0, half), full, len);
  const b = pHash(sha1, secret.subarray(secret.length - half), full, len);
  for (let i = 0; i < len; i++) a[i] ^= b[i];
  return a;
}

// AES-128-CBC
const SBOX = new Uint8Array(256), INV_SBOX = new Uint8Array(256);
(() => {
  const mul = (a, b) => { let r = 0; for (let i = 0; i < 8; i++) { if (b & 1) r ^= a; a = (a << 1) ^ (a & 0x80 ? 0x11b : 0); b >>= 1; } return r; };
  for (let x = 0; x < 256; x++) {
    let inv = 0;
    if (x) { inv = x; for (let i = 0; i < 6; i++) inv = mul(mul(inv, inv), x); inv = mul(inv, inv); }
    const s = inv ^ (inv << 1 | inv >> 7) ^ (inv << 2 | inv >> 6) ^ (inv << 3 | inv >> 5) ^ (inv << 4 | inv >> 4) ^ 0x63;
    SBOX[x] = s & 0xff;
    INV_SBOX[s & 0xff] = x;
  }
})();
const xtime = (x) => ((x << 1) ^ (x & 0x80 ? 0x1b : 0)) & 0xff;
const gmul = (a, b) => { let r = 0; for (let i = 0; i < 8; i++) { if (b & 1) r ^= a; a = xtime(a); b >>= 1; } return r; };

function aesExpand(key) {
  const rk = new Uint8Array(176);
  rk.set(key);
  let rcon = 1;
  for (let i = 16; i < 176; i += 4) {
    let t0 = rk[i - 4], t1 = rk[i - 3], t2 = rk[i - 2], t3 = rk[i - 1];
    if (i % 16 === 0) {
      [t0, t1, t2, t3] = [SBOX[t1] ^ rcon, SBOX[t2], SBOX[t3], SBOX[t0]];
      rcon = xtime(rcon);
    }
    rk[i] = rk[i - 16] ^ t0; rk[i + 1] = rk[i - 15] ^ t1; rk[i + 2] = rk[i - 14] ^ t2; rk[i + 3] = rk[i - 13] ^ t3;
  }
  return rk;
}

function aesEncBlock(rk, s) {
  for (let i = 0; i < 16; i++) s[i] ^= rk[i];
  for (let r = 1; r <= 10; r++) {
    for (let i = 0; i < 16; i++) s[i] = SBOX[s[i]];
    let t = s[1]; s[1] = s[5]; s[5] = s[9]; s[9] = s[13]; s[13] = t;
    t = s[2]; s[2] = s[10]; s[10] = t; t = s[6]; s[6] = s[14]; s[14] = t;
    t = s[15]; s[15] = s[11]; s[11] = s[7]; s[7] = s[3]; s[3] = t;
    if (r < 10) {
      for (let c = 0; c < 16; c += 4) {
        const a0 = s[c], a1 = s[c + 1], a2 = s[c + 2], a3 = s[c + 3], all = a0 ^ a1 ^ a2 ^ a3;
        s[c] ^= all ^ xtime(a0 ^ a1); s[c + 1] ^= all ^ xtime(a1 ^ a2);
        s[c + 2] ^= all ^ xtime(a2 ^ a3); s[c + 3] ^= all ^ xtime(a3 ^ a0);
      }
    }
    const off = r * 16;
    for (let i = 0; i < 16; i++) s[i] ^= rk[off + i];
  }
}

function aesDecBlock(rk, s) {
  for (let i = 0; i < 16; i++) s[i] ^= rk[160 + i];
  for (let r = 9; r >= 0; r--) {
    let t = s[13]; s[13] = s[9]; s[9] = s[5]; s[5] = s[1]; s[1] = t;
    t = s[2]; s[2] = s[10]; s[10] = t; t = s[6]; s[6] = s[14]; s[14] = t;
    t = s[3]; s[3] = s[7]; s[7] = s[11]; s[11] = s[15]; s[15] = t;
    for (let i = 0; i < 16; i++) s[i] = INV_SBOX[s[i]];
    const off = r * 16;
    for (let i = 0; i < 16; i++) s[i] ^= rk[off + i];
    if (r > 0) {
      for (let c = 0; c < 16; c += 4) {
        const a0 = s[c], a1 = s[c + 1], a2 = s[c + 2], a3 = s[c + 3];
        s[c] = gmul(a0, 14) ^ gmul(a1, 11) ^ gmul(a2, 13) ^ gmul(a3, 9);
        s[c + 1] = gmul(a0, 9) ^ gmul(a1, 14) ^ gmul(a2, 11) ^ gmul(a3, 13);
        s[c + 2] = gmul(a0, 13) ^ gmul(a1, 9) ^ gmul(a2, 14) ^ gmul(a3, 11);
        s[c + 3] = gmul(a0, 11) ^ gmul(a1, 13) ^ gmul(a2, 9) ^ gmul(a3, 14);
      }
    }
  }
}

function aesCbcEncrypt(rk, iv, data) {
  const out = new Uint8Array(data.length), blk = new Uint8Array(16);
  for (let at = 0; at < data.length; at += 16) {
    for (let i = 0; i < 16; i++) blk[i] = data[at + i] ^ iv[i];
    aesEncBlock(rk, blk);
    out.set(blk, at);
    iv.set(blk);
  }
  return out;
}

function aesCbcDecrypt(rk, iv, data) {
  const out = new Uint8Array(data.length), blk = new Uint8Array(16);
  for (let at = 0; at < data.length; at += 16) {
    blk.set(data.subarray(at, at + 16));
    aesDecBlock(rk, blk);
    for (let i = 0; i < 16; i++) out[at + i] = blk[i] ^ iv[i];
    iv.set(data.subarray(at, at + 16));
  }
  return out;
}

// BigInt RSA-CRT decryption for TLS 1.0 ClientKeyExchange
const b64u = (s) => Uint8Array.from(atob(s.replace(/-/g, '+').replace(/_/g, '/').padEnd(Math.ceil(s.length / 4) * 4, '=')), (c) => c.charCodeAt(0));
const toBig = (bytes) => bytes.reduce((n, b) => (n << 8n) | BigInt(b), 0n);
function fromBig(n, len) {
  const out = new Uint8Array(len);
  for (let i = len - 1; i >= 0; i--, n >>= 8n) out[i] = Number(n & 0xffn);
  return out;
}
function modPow(base, exp, mod) {
  let r = 1n, b = base % mod;
  for (let e = exp; e > 0n; e >>= 1n) {
    if (e & 1n) r = (r * b) % mod;
    b = (b * b) % mod;
  }
  return r;
}

function rsaDecryptPkcs1(jwk, ct) {
  const p = toBig(b64u(jwk.p)), q = toBig(b64u(jwk.q)), dp = toBig(b64u(jwk.dp)), dq = toBig(b64u(jwk.dq)), qi = toBig(b64u(jwk.qi));
  const c = toBig(ct), m1 = modPow(c, dp, p), m2 = modPow(c, dq, q);
  let h = ((m1 - m2) % p + p) % p;
  h = (h * qi) % p;
  const em = fromBig(m2 + h * q, b64u(jwk.n).length);
  if (em[0] !== 0 || em[1] !== 2) throw new Error('bad pkcs1');
  let sep = 2;
  while (sep < em.length && em[sep] !== 0) sep++;
  if (sep < 10 || sep >= em.length) throw new Error('bad pkcs1 pad');
  return em.subarray(sep + 1);
}

// Minimal ASN.1 DER encoder for X.509v3 certs
function derLen(n) {
  if (n < 0x80) return new Uint8Array([n]);
  const b = [];
  for (let x = n; x > 0; x >>= 8) b.unshift(x & 0xff);
  return new Uint8Array([0x80 | b.length, ...b]);
}
const derTag = (tag, ...parts) => { const body = concat(...parts); return concat(new Uint8Array([tag]), derLen(body.length), body); };
const derSeq = (...parts) => derTag(0x30, ...parts);
const derSet = (...parts) => derTag(0x31, ...parts);
const derInt = (bytes) => derTag(0x02, bytes[0] & 0x80 ? concat(new Uint8Array([0]), bytes) : bytes);
const derBits = (bytes) => derTag(0x03, new Uint8Array([0]), bytes);
const derOctet = (bytes) => derTag(0x04, bytes);
const derNull = new Uint8Array([0x05, 0x00]);
const derOid = (nums) => {
  const out = [nums[0] * 40 + nums[1]];
  for (let i = 2; i < nums.length; i++) {
    let v = nums[i], b = [v & 0x7f];
    while ((v >>= 7) > 0) b.unshift(0x80 | (v & 0x7f));
    out.push(...b);
  }
  return derTag(0x06, new Uint8Array(out));
};
const OID_SHA1_RSA = derSeq(derOid([1, 2, 840, 113549, 1, 1, 5]), derNull);
const OID_RSA_ENC = derSeq(derOid([1, 2, 840, 113549, 1, 1, 1]), derNull);
const derCn = (cn) => derSeq(derSet(derSeq(derOid([2, 5, 4, 3]), derTag(0x0c, ascii(cn)))));
const derTime = (s) => derTag(0x17, ascii(s));

function spkiFromJwk(jwk) {
  const pub = derSeq(derInt(b64u(jwk.n)), derInt(b64u(jwk.e)));
  return { spki: derSeq(OID_RSA_ENC, derBits(pub)), ski: sha1(pub) };
}

async function signCert(tbs, caPriv) {
  const sig = new Uint8Array(await crypto.subtle.sign('RSASSA-PKCS1-v1_5', caPriv, tbs));
  return derSeq(tbs, OID_SHA1_RSA, derBits(sig));
}

function sanExt(host) {
  const ip = /^(\d+)\.(\d+)\.(\d+)\.(\d+)$/.exec(host);
  const name = ip ? derTag(0x87, new Uint8Array(ip.slice(1).map(Number))) : derTag(0x82, ascii(host));
  return derSeq(derOid([2, 5, 29, 17]), derOctet(derSeq(name)));
}

export async function createCA() {
  const gen = () => crypto.subtle.generateKey(
    { name: 'RSASSA-PKCS1-v1_5', modulusLength: 2048, publicExponent: new Uint8Array([1, 0, 1]), hash: 'SHA-1' },
    true, ['sign', 'verify'],
  );
  const [caPair, leafPair] = await Promise.all([gen(), gen()]);
  const [caJwk, leafJwk] = await Promise.all([crypto.subtle.exportKey('jwk', caPair.privateKey), crypto.subtle.exportKey('jwk', leafPair.privateKey)]);
  const caPub = spkiFromJwk(caJwk), leafPub = spkiFromJwk(leafJwk);
  const caName = derCn('Legacy Store Proxy'), validity = derSeq(derTime('050101000000Z'), derTime('350101000000Z'));
  const serial = () => { const s = crypto.getRandomValues(new Uint8Array(8)); s[0] &= 0x7f; s[0] |= 1; return derInt(s); };
  const caExts = derTag(0xa3, derSeq(
    derSeq(derOid([2, 5, 29, 19]), new Uint8Array([0x01, 0x01, 0xff]), derOctet(derSeq(new Uint8Array([0x01, 0x01, 0xff])))),
    derSeq(derOid([2, 5, 29, 15]), new Uint8Array([0x01, 0x01, 0xff]), derOctet(derTag(0x03, new Uint8Array([0x01, 0x06])))),
    derSeq(derOid([2, 5, 29, 14]), derOctet(derOctet(caPub.ski))),
  ));
  const caTbs = derSeq(derTag(0xa0, derInt(new Uint8Array([2]))), serial(), OID_SHA1_RSA, caName, validity, caName, caPub.spki, caExts);
  const caDer = await signCert(caTbs, caPair.privateKey);
  const cache = new Map();

  async function certFor(host) {
    const clean = host.replace(/^\[|\]$/g, '').toLowerCase();
    if (cache.has(clean)) return cache.get(clean);
    const leafExts = derTag(0xa3, derSeq(
      derSeq(derOid([2, 5, 29, 19]), derOctet(derSeq())),
      sanExt(clean),
      derSeq(derOid([2, 5, 29, 35]), derOctet(derSeq(derTag(0x80, caPub.ski)))),
    ));
    const tbs = derSeq(derTag(0xa0, derInt(new Uint8Array([2]))), serial(), OID_SHA1_RSA, caName, validity, derCn(clean), leafPub.spki, leafExts);
    const leafDer = await signCert(tbs, caPair.privateKey);
    if (cache.size > 256) cache.clear();
    cache.set(clean, leafDer);
    return leafDer;
  }

  return { caDer, certFor, decrypt: (ct) => rsaDecryptPkcs1(leafJwk, ct) };
}

function parseSni(ext) {
  for (let at = 0; at + 4 <= ext.length;) {
    const type = ext[at] << 8 | ext[at + 1], len = ext[at + 2] << 8 | ext[at + 3];
    at += 4;
    if (type === 0 && at + 5 <= ext.length && ext[at + 2] === 0) {
      const nlen = ext[at + 3] << 8 | ext[at + 4];
      if (at + 5 + nlen <= ext.length) return String.fromCharCode(...ext.subarray(at + 5, at + 5 + nlen));
    }
    at += len;
  }
  return null;
}

const rec = (type, body) => concat(new Uint8Array([type, 3, 1]), u16(body.length), body);
const hsMsg = (type, body) => concat(new Uint8Array([type]), u24(body.length), body);
const seqBytes = (n) => { const b = new Uint8Array(8); new DataView(b.buffer).setBigUint64(0, BigInt(n)); return b; };

export class TlsServer {
  #ca; #host; #send; #onPlain; #onClose;
  #buf = new Uint8Array();
  #hs = [];
  #state = 'hello';
  #clientRandom; #serverRandom; #master;
  #cMac; #sMac; #cRk; #sRk; #cIv; #sIv;
  #cSeq = 0; #sSeq = 0;
  #cEnc = false; #sEnc = false;
  #busy = Promise.resolve();
  host;

  constructor(ca, host, send, onPlain, onClose) {
    this.#ca = ca; this.#host = host; this.host = host;
    this.#send = send; this.#onPlain = onPlain; this.#onClose = onClose;
  }

  feed(bytes) {
    this.#buf = concat(this.#buf, bytes);
    this.#busy = this.#busy.then(() => this.#drain()).catch(() => this.#fail());
  }

  #fail() {
    if (this.#state === 'closed') return;
    this.#state = 'closed';
    this.#onClose();
  }

  #mac(key, seq, type, plain) {
    return hmac(sha1, key, concat(seqBytes(seq), new Uint8Array([type, 3, 1]), u16(plain.length), plain));
  }

  #writeRec(type, body) {
    if (!this.#sEnc) return this.#send(rec(type, body));
    const mac = this.#mac(this.#sMac, this.#sSeq++, type, body);
    const padLen = 16 - ((body.length + mac.length) % 16);
    const pad = new Uint8Array(padLen).fill(padLen - 1);
    const enc = aesCbcEncrypt(this.#sRk, this.#sIv, concat(body, mac, pad));
    this.#send(rec(type, enc));
  }

  write(plain) {
    if (this.#state !== 'open') return;
    for (let at = 0; at < plain.length; at += 16384) {
      this.#writeRec(23, plain.subarray(at, at + 16384));
    }
  }

  close() {
    if (this.#state === 'open') this.#writeRec(21, new Uint8Array([1, 0]));
    this.#state = 'closed';
  }

  async #drain() {
    while (this.#buf.length >= 5 && this.#state !== 'closed') {
      const type = this.#buf[0], len = this.#buf[3] << 8 | this.#buf[4];
      if (len > 18432) throw new Error('record too large');
      if (this.#buf.length < 5 + len) return;
      let body = this.#buf.subarray(5, 5 + len);
      this.#buf = this.#buf.subarray(5 + len);
      if (this.#cEnc) {
        if (body.length < 32 || body.length % 16) throw new Error('bad block');
        const dec = aesCbcDecrypt(this.#cRk, this.#cIv, body);
        const pad = dec[dec.length - 1];
        if (pad + 1 + 20 > dec.length) throw new Error('bad pad');
        for (let i = dec.length - 1 - pad; i < dec.length; i++) if (dec[i] !== pad) throw new Error('bad pad byte');
        const plain = dec.subarray(0, dec.length - 1 - pad - 20);
        const gotMac = dec.subarray(plain.length, plain.length + 20);
        const wantMac = this.#mac(this.#cMac, this.#cSeq++, type, plain);
        let diff = 0;
        for (let i = 0; i < 20; i++) diff |= gotMac[i] ^ wantMac[i];
        if (diff) throw new Error('bad mac');
        body = plain;
      }
      if (type === 21) { this.#fail(); return; }
      if (type === 20) {
        if (this.#state !== 'ccs' || body.length !== 1 || body[0] !== 1) throw new Error('bad ccs');
        this.#cEnc = true;
        this.#state = 'finished';
      } else if (type === 22) {
        await this.#handshake(body);
      } else if (type === 23) {
        if (this.#state !== 'open') throw new Error('early data');
        if (body.length) this.#onPlain(body);
      } else {
        throw new Error('bad record');
      }
    }
  }

  async #handshake(body) {
    if (body.length < 4) throw new Error('short hs');
    const htype = body[0], hlen = body[1] << 16 | body[2] << 8 | body[3];
    if (4 + hlen !== body.length) throw new Error('hs len');
    const msg = body.subarray(4);
    if (this.#state === 'hello' && htype === 1) {
      this.#hs.push(body);
      this.#clientRandom = msg.subarray(2, 34);
      let at = 34;
      at += 1 + msg[at];
      const csLen = msg[at] << 8 | msg[at + 1]; at += 2;
      let hasAes128 = false, hasReneg = false;
      for (let i = 0; i < csLen; i += 2) {
        if (msg[at + i] === 0 && msg[at + i + 1] === 0x2f) hasAes128 = true;
        if (msg[at + i] === 0 && msg[at + i + 1] === 0xff) hasReneg = true;
      }
      if (!hasAes128) throw new Error('no AES128-SHA');
      at += csLen;
      at += 1 + msg[at];
      if (at + 2 <= msg.length) {
        const extLen = msg[at] << 8 | msg[at + 1], ext = msg.subarray(at + 2, at + 2 + extLen);
        const sni = parseSni(ext);
        if (sni && !this.host) this.host = sni;
        for (let p = 0; p + 4 <= ext.length;) {
          if (ext[p] === 0xff && ext[p + 1] === 0x01) hasReneg = true;
          p += 4 + (ext[p + 2] << 8 | ext[p + 3]);
        }
      }
      this.#serverRandom = crypto.getRandomValues(new Uint8Array(32));
      const leafDer = await this.#ca.certFor(this.host || 'localhost');
      const shExt = hasReneg ? new Uint8Array([0, 5, 0xff, 1, 0, 1, 0]) : new Uint8Array();
      const sh = hsMsg(2, concat(new Uint8Array([3, 1]), this.#serverRandom, new Uint8Array([0, 0, 0x2f, 0]), shExt));
      const chain = concat(u24(leafDer.length), leafDer, u24(this.#ca.caDer.length), this.#ca.caDer);
      const cert = hsMsg(11, concat(u24(chain.length), chain));
      const done = hsMsg(14, new Uint8Array());
      this.#hs.push(sh, cert, done);
      this.#writeRec(22, sh);
      this.#writeRec(22, cert);
      this.#writeRec(22, done);
      this.#state = 'cke';
    } else if (this.#state === 'cke' && htype === 16) {
      this.#hs.push(body);
      const clen = msg[0] << 8 | msg[1];
      const pms = this.#ca.decrypt(msg.subarray(2, 2 + clen));
      if (pms.length !== 48) throw new Error('bad pms');
      this.#master = prf10(pms, 'master secret', concat(this.#clientRandom, this.#serverRandom), 48);
      const kb = prf10(this.#master, 'key expansion', concat(this.#serverRandom, this.#clientRandom), 104);
      this.#cMac = kb.slice(0, 20); this.#sMac = kb.slice(20, 40);
      this.#cRk = aesExpand(kb.subarray(40, 56)); this.#sRk = aesExpand(kb.subarray(56, 72));
      this.#cIv = kb.slice(72, 88); this.#sIv = kb.slice(88, 104);
      this.#state = 'ccs';
    } else if (this.#state === 'finished' && htype === 20) {
      const all = concat(...this.#hs), seed = concat(md5(all), sha1(all));
      const want = prf10(this.#master, 'client finished', seed, 12);
      if (msg.length !== 12 || !want.every((b, i) => b === msg[i])) throw new Error('bad finished');
      this.#hs.push(body);
      const all2 = concat(...this.#hs), seed2 = concat(md5(all2), sha1(all2));
      const sfin = hsMsg(20, prf10(this.#master, 'server finished', seed2, 12));
      this.#writeRec(20, new Uint8Array([1]));
      this.#sEnc = true;
      this.#writeRec(22, sfin);
      this.#hs = [];
      this.#state = 'open';
    } else {
      throw new Error('unexpected hs');
    }
  }
}
