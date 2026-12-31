// Stream ops for an Emscripten MEMFS file of SIZE bytes that is too big to load: a chunk is fetched the first
// time a page of it is read or partly written, and writes stay in memory.
const PAGE = 4096 + 64;  // a NAND page with its spare: what the guest writes at once, and never needs fetched then
export const CHUNK = 16 * PAGE;  // a page read is at most one fetch
const ERASED = new Uint8Array(PAGE);

export function pagedOps(size, fetchRange) {
  const pages = new Map();
  const load = (page) => {
    const first = page - page % (CHUNK / PAGE), start = first * PAGE;
    const chunk = fetchRange(start, Math.min(start + CHUNK, size));
    for (let at = 0; at < chunk.length; at += PAGE) {
      const i = first + at / PAGE;
      if (!pages.has(i)) pages.set(i, chunk.subarray(at, at + PAGE));
    }
  };
  const transfer = (position, length, each) => {
    const end = Math.min(position + length, size);
    for (let p = position; p < end;) {
      const i = Math.floor(p / PAGE), at = p % PAGE, n = Math.min(end - p, PAGE - at);
      each(i, at, n, p - position);
      p += n;
    }
    return Math.max(end - position, 0);
  };
  return {
    read: (stream, buffer, offset, length, position) => transfer(position, length, (i, at, n, done) => {
      if (!pages.has(i)) load(i);
      buffer.set(pages.get(i).subarray(at, at + n), offset + done);
    }),
    write: (stream, buffer, offset, length, position) => transfer(position, length, (i, at, n, done) => {
      const bytes = new Uint8Array(buffer.buffer, buffer.byteOffset + offset + done, n);
      if (n === PAGE) {
        pages.set(i, bytes.some((b) => b) ? bytes.slice() : ERASED);
        return;
      }
      if (!pages.has(i)) load(i);
      if (pages.get(i) === ERASED) pages.set(i, new Uint8Array(PAGE));
      pages.get(i).set(bytes, at);
    }),
  };
}

// Read ops for a file that is read once from start to end: each of CHUNKS goes when its last byte has been read, and
// its memory at once, for WebKit seldom collects a heap it counts the wasm memory in.
export function drainOps(chunks) {
  let start = 0;
  return {
    read: (stream, buffer, offset, length, position) => {
      if (position < start) throw new Error(`read at ${position}, but what is before ${start} is gone`);
      let done = 0;
      while (chunks.length && done < length) {
        const at = position + done - start, part = chunks[0].subarray(at, at + length - done);
        buffer.set(part, offset + done);
        done += part.length;
        if (at + part.length >= chunks[0].length) {
          start += chunks[0].length;
          chunks.shift().buffer.transfer(0);
        }
      }
      return done;
    },
  };
}
