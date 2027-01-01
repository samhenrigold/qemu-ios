// The NAND, too big to load: a run of pages is fetched the first time one of them is read, and writes stay in memory.
export const RUN = 16;  // pages that come at a time

// The guest's pages go round the chips, a page of each, first in one block and then in the next. The NAND is served in
// that order, so that what the guest reads in a row is one range: a page's place in it, and what is at a place.
export const placeOf = (chips, chip, page) =>
  ((page >> 8) * 128 + (page & 127)) * 2 * chips + ((page >> 7) & 1) * chips + chip;
export function pageAt(chips, place) {
  const row = Math.floor(place / (2 * chips)), n = place % (2 * chips);
  return [n % chips, (row >> 7) * 256 + (row & 127) + (n < chips ? 0 : 128)];
}

// A range of a file while its reader waits. A window's synchronous XHR can't return an ArrayBuffer, so the bytes come as
// text; and text that starts with a byte order mark is read as its UTF, whatever the charset, and comes out too short.
export function fetchBytes(url, start, end) {
  const xhr = new XMLHttpRequest();
  xhr.open('GET', url, false);
  xhr.setRequestHeader('Range', `bytes=${start}-${end - 1}`);
  xhr.overrideMimeType('text/plain; charset=x-user-defined');
  xhr.send();
  const text = xhr.responseText, bytes = new Uint8Array(end - start);
  if (xhr.status !== 206) throw new Error(`${url} ${start}-${end}: ${xhr.status}`);
  if (text.length === bytes.length) {
    for (let i = 0; i < bytes.length; i++) bytes[i] = text.charCodeAt(i);
  } else {
    if (bytes.length === 1) throw new Error(`${url} ${start}: ${text.length} bytes`);
    bytes.set(fetchBytes(url, start, start + 1));
    bytes.set(fetchBytes(url, start + 1, end), 1);
  }
  return bytes;
}

export class Nand {
  written = new Map();
  held = new Map();  // the least recently used first
  unsaved = new Set();  // the places written since the last save (keep.mjs)
  read = new Set();  // every place the guest read, in order

  // fetchRun(place) returns the RUN pages from there; LIMIT is how many pages that were not written are kept; BYTES is a
  // page's size with the spare after it, which is the device's.
  constructor(chips, size, limit, fetchRun, bytes) {
    Object.assign(this, { chips, size, limit, fetchRun, bytes, erased: new Uint8Array(bytes) });
  }

  hold(place, page) {
    this.held.delete(place);
    this.held.set(place, page);
    if (this.held.size > this.limit) this.held.delete(this.held.keys().next().value);
  }

  page(place) {
    let page = this.written.get(place);
    if (page) return page;
    if (!this.held.has(place)) {
      const first = place - place % RUN, run = this.fetchRun(first);
      for (let i = 0; i < RUN; i++) {
        if (!this.held.has(first + i)) this.hold(first + i, run.slice(i * this.bytes, (i + 1) * this.bytes));
      }
    }
    page = this.held.get(place);
    this.hold(place, page);
    return page;
  }

  // Emscripten stream ops for one chip's file.
  ops(chip) {
    const transfer = (position, length, each) => {
      const end = Math.min(position + length, this.size);
      for (let p = position; p < end;) {
        const at = p % this.bytes, n = Math.min(end - p, this.bytes - at);
        each(placeOf(this.chips, chip, Math.floor(p / this.bytes)), at, n, p - position);
        p += n;
      }
      return Math.max(end - position, 0);
    };
    return {
      read: (stream, buffer, offset, length, position) =>
        transfer(position, length, (place, at, n, done) => {
          this.read.add(place);
          buffer.set(this.page(place).subarray(at, at + n), offset + done);
        }),
      write: (stream, buffer, offset, length, position) =>
        transfer(position, length, (place, at, n, done) => {
          const bytes = buffer.subarray(offset + done, offset + done + n);
          if (n === this.bytes) {
            this.written.set(place, bytes.some((b) => b) ? bytes.slice() : this.erased);
          } else {
            const page = this.page(place).slice();  // keep.mjs may still be writing the one before
            page.set(bytes, at);
            this.written.set(place, page);
          }
          this.held.delete(place);
          this.unsaved.add(place);
        }),
    };
  }
}

const PIECE = 4 << 20, AHEAD = 4;

// Read ops for a file that is read once from start to end, while it downloads: FETCHPIECE(start, end) gets a piece, and
// AHEAD of them wait to be read. What a fetch allocates is freed only by a collection, even transferred away, and the whole
// file came on top of the memory it was read into: so COLLECT() after every few pieces.
// A read of what has not come yet throws AGAIN(), and io/channel-file.c asks again. What goes wrong is for FAILED.
export function drainOps(size, fetchPiece, collect, again, failed) {
  const pieces = [];
  let start = 0, room;
  const download = async () => {
    for (let at = 0; at < size; at += PIECE) {
      pieces.push(await fetchPiece(at, Math.min(at + PIECE, size)));
      if (at / PIECE % AHEAD === AHEAD - 1) collect();
      if (pieces.length >= AHEAD) await new Promise((done) => { room = done; });
    }
  };
  download().catch(failed);
  return {
    read: (stream, buffer, offset, length, position) => {
      if (position < start) throw new Error(`read at ${position}, but what is before ${start} is gone`);
      let done = 0;
      while (pieces.length && done < length) {
        const at = position + done - start, part = pieces[0].subarray(at, at + length - done);
        buffer.set(part, offset + done);
        done += part.length;
        if (at + part.length >= pieces[0].length) {
          start += pieces.shift().length;
          room?.();
        }
      }
      if (!done && length && position < size) throw again();
      return done;
    },
  };
}
