// Reads a table of an SQLite database, the guest's: each page at most once, and nothing outside the file.

// The rows of table NAME as [its rowid, ...its columns], or null if there is no such table. An INTEGER PRIMARY KEY is null in
// its column, for the rowid is its value. shortcut: a write that only its -journal could undo counts
export function rowsOf(db, name) {
  const view = new DataView(db.buffer, db.byteOffset, db.length), text = new TextDecoder(), size = view.getUint16(16) === 1 ? 65536 : view.getUint16(16), usable = size - view.getUint8(20);
  if (text.decode(db.subarray(0, 15)) !== 'SQLite format 3' || size < 512 || size & (size - 1) || view.getUint32(56) !== 1) throw new Error('database: not one in UTF-8');
  const seen = new Set();
  const visit = (page) => {
    if (seen.has(page) || page < 1 || page * size > db.length) throw new Error('database: a page outside its table');
    seen.add(page);
    return (page - 1) * size;
  };
  const varint = (at) => {
    let value = 0n;
    for (let i = 0; i < 9; i++) {
      const byte = view.getUint8(at++);
      value = i < 8 ? value << 7n | BigInt(byte & 127) : value << 8n | BigInt(byte);
      if (byte < 128) break;
    }
    return [Number(BigInt.asIntN(64, value)), at];
  };
  // What does not fit beside the other cells is in a chain of pages.
  function content(at, length) {
    if (length > db.length) throw new Error('database: a row longer than the file');
    const most = usable - 35, least = Math.floor((usable - 12) * 32 / 255) - 23, rest = least + (length - least) % (usable - 4);
    const here = length <= most ? length : rest <= most ? rest : least;
    if (here === length) return db.subarray(at, at + length);
    const all = new Uint8Array(length);
    all.set(db.subarray(at, at + here));
    for (let done = here, next = view.getUint32(at + here); done < length; done += usable - 4) {
      const from = visit(next);
      all.set(db.subarray(from + 4, from + 4 + Math.min(usable - 4, length - done)), done);
      next = view.getUint32(from);
    }
    return all;
  }
  const WIDTHS = [0, 1, 2, 3, 4, 6, 8, 8, 0, 0, 0, 0];
  function columns(bytes) {
    const inside = new DataView(bytes.buffer, bytes.byteOffset, bytes.length), all = [];
    const number = (at, width) => (width === 8 ? Number(inside.getBigInt64(at)) : width ? inside.getInt8(at) * 256 ** (width - 1) + bytes.subarray(at + 1, at + width).reduce((n, b) => n * 256 + b, 0) : 0);
    const part = (at) => {
      let value = 0, byte = 128;
      for (let i = 0; i < 9 && byte > 127; i++) value = value * 128 + ((byte = inside.getUint8(at++)) & 127);
      return [value, at];
    };
    let [head, at] = part(0), value = head;
    while (at < head) {
      let type;
      [type, at] = part(at);
      const width = WIDTHS[type] ?? Math.floor((type - 12) / 2);
      if (value + width > bytes.length) throw new Error('database: a column outside its row');
      all.push(type > 11 ? (type % 2 ? text.decode(bytes.subarray(value, value + width)) : bytes.subarray(value, value + width))
        : type === 7 ? inside.getFloat64(value) : type === 9 ? 1 : type ? number(value, width) : null);
      value += width;
    }
    return all;
  }
  function* walk(page) {
    const from = visit(page), head = from + (page === 1 ? 100 : 0), kind = view.getUint8(head), cells = view.getUint16(head + 3);
    if (kind !== 5 && kind !== 13) throw new Error('database: not a table');
    for (let i = 0; i < cells; i++) {
      const cell = from + view.getUint16(head + (kind === 5 ? 12 : 8) + 2 * i);
      if (kind === 5) {
        yield* walk(view.getUint32(cell));
        continue;
      }
      const [length, next] = varint(cell), [rowid, at] = varint(next);
      yield [rowid, ...columns(content(at, length))];
    }
    if (kind === 5) yield* walk(view.getUint32(head + 8));
  }
  for (const [, type, called, , root] of walk(1)) if (type === 'table' && called === name) return walk(root);
  return null;
}
