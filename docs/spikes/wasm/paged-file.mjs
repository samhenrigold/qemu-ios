// The NAND, too big to load: a run of pages is fetched the first time one of them is read, and writes stay in memory.
// A site stores it in files, each packed on its own: runs of RUN pages (runFile), and what a recorded list names, LISTED
// pages a piece (listFile). Those fit one NAND only: a site has to keep them together.
export const RUN = 64, LISTED = 256;
const LISTS = 32;  // pieces of a list

// The guest's pages go round the chips, a page of each, first in one block and then in the next. The NAND is served in
// that order, so that what the guest reads in a row is one range: a page's place in it, and what is at a place.
export const placeOf = (chips, chip, page) =>
  ((page >> 8) * 128 + (page & 127)) * 2 * chips + ((page >> 7) & 1) * chips + chip;
export function pageAt(chips, place) {
  const row = Math.floor(place / (2 * chips)), n = place % (2 * chips);
  return [n % chips, (row >> 7) * 256 + (row & 127) + (n < chips ? 0 : 128)];
}

// A zero comes before the pages: text that starts with a byte order mark is read as its UTF, whatever the charset.
export function runFile(pages) {
  const file = new Uint8Array(1 + pages.length);
  file.set(pages, 1);
  return file;
}

// A run, of pages with SIZE bytes, while its reader waits. A window's synchronous XHR can't return an ArrayBuffer, so the bytes come as text.
export function fetchRun(url, size) {
  const xhr = new XMLHttpRequest();
  xhr.open('GET', url, false);
  xhr.overrideMimeType('text/plain; charset=x-user-defined');
  xhr.send();
  const text = xhr.responseText, bytes = new Uint8Array(RUN * size);
  if (xhr.status !== 200 || text.length !== 1 + bytes.length) throw new Error(`${url}: ${xhr.status}, ${text.length} bytes`);
  for (let i = 0; i < bytes.length; i++) bytes[i] = text.charCodeAt(i + 1);
  return bytes;
}

// Piece N of a list: how many pieces there are, the places of its pages, and the pages.
export function listFile(list, n, pageAtPlace) {
  const places = list.slice(n * LISTED, (n + 1) * LISTED), head = new Uint32Array([Math.ceil(list.length / LISTED), ...places]), pages = places.map(pageAtPlace);
  const file = new Uint8Array(head.byteLength + pages.length * pages[0].length);
  file.set(new Uint8Array(head.buffer));
  pages.forEach((page, i) => file.set(page, head.byteLength + i * page.length));
  return file;
}

// Fetches a recorded list before the guest reads its pages: fetchPiece(n) promises a piece. While waits() says so, nothing
// more is asked for. Returns how many pages came.
export async function fetchListed(nand, fetchPiece, waits) {
  let next = 1, got = 0;
  const fetchOne = async (n) => {
    while (waits()) await new Promise((done) => setTimeout(done, 200));
    const file = await fetchPiece(n), count = (file.length - 4) / (4 + nand.bytes);
    if (!Number.isInteger(count) || count < 1 || count > LISTED) throw new Error(`a piece of ${file.length} bytes`);
    const [pieces, ...places] = new Uint32Array(file.buffer, file.byteOffset, 1 + count);
    if (pieces > LISTS || places.some((p) => p >= nand.pages)) throw new Error('not a list for this NAND');
    places.forEach((place, i) => {
      const at = 4 + 4 * count + i * nand.bytes;
      if (nand.lacks(place)) nand.holdUnread(place, file.slice(at, at + nand.bytes));
    });
    got += count;
    return pieces;
  };
  const pieces = await fetchOne(0), another = async () => { while (next < pieces) await fetchOne(next++); };
  await Promise.all([another(), another()]);
  return got;
}

// What a kept iPod read LATE, for its next visit: after the places from BEFORE, and the newest MOST. Hints: BEFORE is what the
// browser stored, and may be anything.
export function readLate(before, late, pages, most = 1500) {
  const old = Array.isArray(before) ? before.filter((place) => Number.isInteger(place) && place >= 0 && place < pages) : [];
  return [...new Set([...old, ...late])].slice(-most);
}

// Fetches those PLACES, a run at a time and of each only what was read: the rest would push out what the lists brought.
export async function fetchRead(nand, places, fetchRun, waits) {
  let got = 0;
  for (const [n, those] of Map.groupBy(places.filter((place) => nand.lacks(place)), (place) => Math.floor(place / RUN))) {
    while (waits()) await new Promise((done) => setTimeout(done, 200));
    const run = await fetchRun(n);
    for (const place of those.filter((p) => nand.lacks(p))) {
      nand.holdUnread(place, run.slice((place - n * RUN) * nand.bytes, (place - n * RUN + 1) * nand.bytes));
      got++;
    }
  }
  return got;
}

export class Nand {
  written = new Map();
  held = new Map();  // what was read, or came along with that: the least recently used first
  unread = new Map();  // what was fetched ahead and not read yet: it stays longer, as the guest itself keeps what it has read
  unsaved = new Set();  // the places written since the last save (keep.mjs)
  read = new Set();  // every place the guest read that it had not written, in order
  late = new Set();  // those that nothing had fetched ahead
  coming = new Set();  // the runs that want() asked for
  onHere = () => {};  // (place, whether it is here), at each change; here() says it all

  // fetchRun(n) returns the pages of run N; LIMIT is how many pages that were not written are kept; BYTES is a page's size
  // with the spare after it, which is the device's.
  constructor(chips, size, limit, fetchRun, bytes) {
    Object.assign(this, { chips, size, limit, fetchRun, bytes, pages: chips * size / bytes, erased: new Uint8Array(bytes) });
  }

  lacks(place) {
    return !this.written.has(place) && !this.held.has(place) && !this.unread.has(place);
  }

  here() {
    return [this.written, this.held, this.unread].flatMap((pages) => [...pages.keys()]);
  }

  // For a guest that goes on meanwhile: PLACE's run comes with fetchLater(n), a promise, unless it is on its way.
  async want(place, fetchLater) {
    const n = Math.floor(place / RUN);
    if (this.coming.has(n) || !this.lacks(place)) return;
    this.coming.add(n);
    try {
      this.#holdRun(n, await fetchLater(n));
    } finally {
      this.coming.delete(n);
    }
  }

  #holdRun(n, run) {
    for (let i = 0; i < RUN; i++) {
      if (this.lacks(n * RUN + i)) this.hold(n * RUN + i, run.slice(i * this.bytes, (i + 1) * this.bytes));
    }
  }

  hold(place, page) {
    this.held.delete(place);
    this.held.set(place, page);
    this.onHere(place, true);
    this.#fit();
  }

  holdUnread(place, page) {
    this.unread.set(place, page);
    this.onHere(place, true);
    this.#fit();
  }

  #fit() {
    if (this.held.size + this.unread.size <= this.limit) return;
    const first = this.held.size > RUN ? this.held : this.unread;  // the run that was just fetched is about to be read
    const [place] = first.keys();
    first.delete(place);
    this.onHere(place, false);
  }

  page(place) {
    let page = this.written.get(place);
    if (page) return page;
    page = this.unread.get(place);
    if (page) this.unread.delete(place);
    else if (!this.held.has(place)) {
      const n = Math.floor(place / RUN);
      this.#holdRun(n, this.fetchRun(n));
    }
    page ??= this.held.get(place);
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
          if (!this.written.has(place)) {
            if (!this.read.has(place) && !this.unread.has(place)) this.late.add(place);
            this.read.add(place);
          }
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
          this.onHere(place, true);
          this.unsaved.add(place);
          this.held.delete(place);
          this.unread.delete(place);
        }),
    };
  }
}

export const PIECE = 4 << 20;
const AHEAD = 4;

// Read ops for a file that is read once from start to end, while it downloads: FETCHPIECE(start, end) gets a piece, and
// AHEAD of them are on their way or wait to be read: one by one, a server far away was waited for 21 times. What a fetch allocates is freed only by a collection, even transferred away, and the whole
// file came on top of the memory it was read into: so COLLECT() after every few pieces.
// A read of what has not come yet throws AGAIN(), and io/channel-file.c asks again. What goes wrong is for FAILED.
export function drainOps(size, fetchPiece, collect, again, failed) {
  const pieces = [];
  let start = 0, next = 0, came = 0, broken = false;
  const fetchMore = () => {
    for (; !broken && next < size && pieces.length < AHEAD; next += PIECE) {
      const piece = {};
      pieces.push(piece);
      fetchPiece(next, Math.min(next + PIECE, size)).then((bytes) => {
        piece.bytes = bytes;
        if (++came % AHEAD === 0) collect();
      }).catch((e) => {
        if (!broken) failed(e);
        broken = true;
      });
    }
  };
  fetchMore();
  return {
    read: (stream, buffer, offset, length, position) => {
      if (position < start) throw new Error(`read at ${position}, but what is before ${start} is gone`);
      let done = 0;
      while (pieces[0]?.bytes && done < length) {
        const { bytes } = pieces[0], at = position + done - start, part = bytes.subarray(at, at + length - done);
        buffer.set(part, offset + done);
        done += part.length;
        if (at + part.length >= bytes.length) {
          start += bytes.length;
          pieces.shift();
          fetchMore();
        }
      }
      if (!done && length && position < size) throw again();
      return done;
    },
  };
}
