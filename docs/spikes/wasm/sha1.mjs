// The SHA-1 of what comes in pieces: crypto.subtle wants all of it at once.
export class Sha1 {
  #state = Int32Array.of(0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0);
  #words = new Int32Array(80);
  #rest = new Uint8Array(64);
  #length = 0;

  update(bytes) {
    let at = 0;
    const held = this.#length % 64;
    this.#length += bytes.length;
    if (held) {
      this.#rest.set(bytes.subarray(0, 64 - held), held);
      if (held + bytes.length < 64) return this;
      this.#block(new DataView(this.#rest.buffer), 0);
      at = 64 - held;
    }
    const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.length);
    for (; at + 64 <= bytes.length; at += 64) this.#block(view, at);
    this.#rest.set(bytes.subarray(at));
    return this;
  }

  hex() {
    const bits = this.#length * 8, end = new Uint8Array((this.#length % 64 < 56 ? 64 : 128) - this.#length % 64);
    end[0] = 0x80;
    new DataView(end.buffer).setBigUint64(end.length - 8, BigInt(bits));
    this.update(end);
    return Array.from(new Uint32Array(this.#state.buffer), (word) => word.toString(16).padStart(8, '0')).join('');
  }

  #block(view, at) {
    const w = this.#words, state = this.#state;
    for (let i = 0; i < 16; i++) w[i] = view.getInt32(at + 4 * i);
    for (let i = 16; i < 80; i++) {
      const x = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
      w[i] = x << 1 | x >>> 31;
    }
    let a = state[0], b = state[1], c = state[2], d = state[3], e = state[4];
    for (let i = 0; i < 80; i++) {
      const f = i < 20 ? (b & c | ~b & d) + 0x5a827999 : i < 40 ? (b ^ c ^ d) + 0x6ed9eba1 : i < 60 ? (b & c | b & d | c & d) + 0x8f1bbcdc : (b ^ c ^ d) + 0xca62c1d6;
      const next = (a << 5 | a >>> 27) + f + e + w[i] | 0;
      e = d;
      d = c;
      c = b << 30 | b >>> 2;
      b = a;
      a = next;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
  }
}
