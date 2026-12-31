// Stream ops for an Emscripten MEMFS file of SIZE bytes that is too big to load: a chunk is fetched the first
// time it is read or partly written, and writes stay in memory.
export const CHUNK = 16 * (4096 + 64);  // 16 NAND pages with their spares: a page read is at most one fetch

export function pagedOps(size, fetchRange) {
  const chunks = new Map();
  const transfer = (position, length, whole, copy) => {
    const end = Math.min(position + length, size);
    for (let p = position; p < end;) {
      const i = Math.floor(p / CHUNK), at = p % CHUNK, bytes = Math.min(CHUNK, size - i * CHUNK);
      const n = Math.min(end - p, bytes - at);
      if (!chunks.has(i)) {
        chunks.set(i, whole && n === bytes ? new Uint8Array(bytes) : fetchRange(i * CHUNK, i * CHUNK + bytes));
      }
      copy(chunks.get(i).subarray(at, at + n), p - position);
      p += n;
    }
    return Math.max(end - position, 0);
  };
  return {
    read: (stream, buffer, offset, length, position) =>
      transfer(position, length, false, (chunk, done) => buffer.set(chunk, offset + done)),
    write: (stream, buffer, offset, length, position) =>
      transfer(position, length, true, (chunk, done) =>
        chunk.set(buffer.subarray(offset + done, offset + done + chunk.length))),
  };
}
