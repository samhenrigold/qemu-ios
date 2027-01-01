// Reads files from an iPod's disk, a HFS+ volume, without the iPod: only what a guest's disk says, which may be damaged or
// made to harm. So every number in it is held against the volume before it is used, and a read has an end: at most MOST_NODES
// nodes of its trees, MOST_ENTRIES names, and no folder deeper than DEEPEST.
const MOST_NODES = 20000, MOST_ENTRIES = 50000, DEEPEST = 16, DEEPEST_TREE = 12;
const CATALOG = 4, ROOT = 2, FOLDER = 1, FILE = 2, REGULAR = 0o100000, KIND = 0o170000;
const AT_ONCE = 256;  // blocks
const check = (ok, what) => {
  if (!ok) throw new Error(`disk: ${what}`);
};

// readBlocks(first, count) promises that many blocks of the volume.
export async function openDisk(readBlocks, blockBytes = 4096) {
  let nodes = 0, entries = 0;
  const head = new DataView((await readBlocks(0, 1)).slice(1024).buffer), total = head.getUint32(44);
  check(['H+4', 'HX5'].includes(String.fromCharCode(head.getUint8(0), head.getUint8(1)) + head.getUint16(2)), 'no HFS+ volume');
  check(head.getUint32(40) === blockBytes && total > 0, 'blocks of another size');

  const extentsIn = (view, at) => Array.from({ length: 8 }, (_, i) => [view.getUint32(at + 8 * i), view.getUint32(at + 8 * i + 4)]).filter(([, count]) => count);
  const forkIn = (view, at, id) => ({ id, size: Number(view.getBigUint64(at)), blocks: view.getUint32(at + 12), extents: extentsIn(view, at + 16) });

  // All extents of a fork: its first eight are with it, and the others in the overflow tree.
  async function whole(fork) {
    const extents = [...fork.extents], have = () => extents.reduce((sum, [, count]) => sum + count, 0);
    check(fork.blocks <= total && fork.size <= fork.blocks * blockBytes, 'a file larger than its blocks');
    while (have() < fork.blocks) {
      const found = overflow && await overflow.at((view, at) => [view.getUint32(at + 4), view.getUint8(at + 2), view.getUint32(at + 8)], [fork.id, 0, have()]);
      const more = found && found.same ? extentsIn(found.view, found.data) : [];
      check(more.length, 'a file with blocks missing');
      extents.push(...more);
    }
    check(extents.every(([first, count]) => first + count <= total), 'a file outside the volume');
    return extents;
  }
  async function* content(fork) {
    let left = fork.size;
    for (const [first, count] of await whole(fork)) {
      for (let at = 0; at < count && left; at += AT_ONCE) {
        const n = Math.min(AT_ONCE, count - at, Math.ceil(left / blockBytes)), bytes = await readBlocks(first + at, n);
        check(bytes.length === n * blockBytes, 'blocks that do not read');
        yield bytes.subarray(0, Math.min(left, bytes.length));
        left -= Math.min(left, bytes.length);
      }
    }
    check(!left, 'a file that ends early');
  }

  class Tree {
    #nodes = new Map();

    static async open(fork) {
      const tree = new Tree(), extents = tree.extents = await whole(fork);
      check(extents.length, 'an empty tree');
      const view = new DataView((await readBlocks(extents[0][0], 1)).slice().buffer);
      tree.size = view.getUint16(32);
      tree.count = Math.min(view.getUint32(36), Math.floor(fork.size / tree.size));
      tree.root = view.getUint32(16);
      check(tree.size >= 512 && tree.size <= 32768 && !(tree.size & (tree.size - 1)), 'a tree with odd nodes');
      return tree;
    }

    async bytes(at, length) {
      const out = new Uint8Array(length);
      for (let done = 0; done < length;) {
        let block = Math.floor((at + done) / blockBytes);
        const inside = (at + done) % blockBytes, n = Math.min(length - done, blockBytes - inside);
        const extent = this.extents.find(([, count]) => block < count || (block -= count, false));
        check(extent, 'a tree that ends early');
        out.set((await readBlocks(extent[0] + block, 1)).subarray(inside, inside + n), done);
        done += n;
      }
      return out;
    }

    async node(index) {
      check(index > 0 && index < this.count, 'a node outside its tree');
      const held = this.#nodes.get(index);
      if (held) return held;
      check(++nodes <= MOST_NODES, 'too many nodes');
      const view = new DataView((await this.bytes(index * this.size, this.size)).buffer), records = view.getUint16(10);
      check(14 + 2 * records <= this.size, 'a node with too many records');
      const starts = Array.from({ length: records }, (_, i) => view.getUint16(this.size - 2 * (i + 1)));
      const ends = this.size - 2 * (records + 1);
      starts.forEach((at, i) => check(at >= (i ? starts[i - 1] + 2 : 14) && at + 2 <= ends, 'a record outside its node'));
      const node = { view, kind: view.getInt8(8), next: view.getUint32(0), records: starts.map((at, i) => {
        const data = at + 2 + view.getUint16(at), end = i + 1 < records ? starts[i + 1] : ends;
        check(data <= end, 'a key outside its record');
        return { at, data, end };
      }) };
      this.#nodes.set(index, node);
      return node;
    }

    // The last record whose key is not past WANTED, in the leaf where it would be: { node, view, index, data, same }.
    async at(keyOf, wanted) {
      const past = (key) => {
        for (let i = 0; i < key.length; i++) if (key[i] !== wanted[i]) return key[i] - wanted[i];
        return 0;
      };
      let index = this.root;
      for (let deep = 0; deep < DEEPEST_TREE; deep++) {
        const node = await this.node(index), { view, records } = node;
        check(records.length, 'an empty node');
        let i = records.findLastIndex(({ at, data }) => {
          check(data - at >= 12 || keyOf.length < 2 || data - at >= 8, 'a short key');
          return past(keyOf(view, at)) <= 0;
        });
        if (node.kind === -1) return { node, view, index: i, data: records[Math.max(i, 0)].data, same: i >= 0 && !past(keyOf(view, records[i].at)) };
        check(node.kind === 0, 'a node of the wrong kind');
        i = Math.max(i, 0);
        check(records[i].data + 4 <= records[i].end, 'a record without its node');
        index = view.getUint32(records[i].data);
      }
      throw new Error('disk: a tree without an end');
    }
  }

  let overflow;
  if (head.getUint32(192 + 12)) overflow = await Tree.open(forkIn(head, 192, 3));
  const catalog = await Tree.open(forkIn(head, 272, CATALOG));

  // What is in a folder, by the names the iPod uses (the volume has / for :): [{ name, id, folder } or { name, size, mode, changed, read() }].
  async function list(folder) {
    const found = [], from = await catalog.at((view, at) => [view.getUint32(at + 2), view.getUint16(at + 6) ? 1 : 0], [folder, 0]), seen = new Set();
    for (let { node, index } = from; ; index = -1) {
      const { view, records } = node;
      for (const { at, data, end } of records.slice(Math.max(index, 0))) {
        const parent = view.getUint32(at + 2);
        if (parent > folder) return found;
        if (parent < folder || data - at < 8) continue;
        const letters = view.getUint16(at + 6);
        check(at + 8 + 2 * letters <= data, 'a name outside its key');
        if (!letters) continue;
        check(++entries <= MOST_ENTRIES, 'too many names');
        const name = String.fromCharCode(...Array.from({ length: letters }, (_, i) => view.getUint16(at + 8 + 2 * i))).replaceAll('/', ':'), type = view.getUint16(data);
        if (type === FOLDER && data + 12 <= end) found.push({ name, id: view.getUint32(data + 8), folder: true });
        if (type !== FILE || data + 168 > end) continue;
        const mode = view.getUint16(data + 42), fork = forkIn(view, data + 88, view.getUint32(data + 8));
        if ((mode & KIND) === REGULAR) found.push({ name, size: fork.size, mode: mode & 0o777, changed: view.getUint32(data + 16), read: () => content(fork) });
      }
      if (!node.next) return found;
      check(!seen.has(node.next), 'a tree that goes round');
      seen.add(node.next);
      node = await catalog.node(node.next);
      check(node.kind === -1, 'a node of the wrong kind');
    }
  }

  async function at(path) {
    let it = { id: ROOT, folder: true };
    for (const name of path.split('/').filter(Boolean)) {
      it = it.folder && (await list(it.id)).find((e) => e.name === name);
      if (!it) return null;
    }
    return it;
  }
  // Every file below a folder, as [its path from there, the file].
  async function* below(folder, path = '', deep = 0) {
    check(deep < DEEPEST, 'folders too deep');
    for (const entry of await list(folder.id)) {
      if (entry.folder) yield* below(entry, `${path}${entry.name}/`, deep + 1);
      else yield [path + entry.name, entry];
    }
  }
  return { at, list, below };
}
