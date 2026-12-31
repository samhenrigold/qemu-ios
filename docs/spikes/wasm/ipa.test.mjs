import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import test from 'node:test';
import { appStream } from './ipa.mjs';

const zip = (code) => new Blob([execFileSync('python3', ['-c', `
import io, struct, sys, zipfile
out = io.BytesIO(); z = zipfile.ZipFile(out, 'w', zipfile.ZIP_DEFLATED)
${code}
z.close(); sys.stdout.buffer.write(out.getvalue())`])]);
async function stream(ipa) {
  const out = [];
  for await (const { bytes } of appStream(ipa)) out.push(Buffer.from(bytes));
  return Buffer.concat(out).toString('latin1');
}

test('files are unpacked, code is made executable and thinned to armv6, the rest is left out', async () => {
  const ipa = zip(`
slices = struct.pack('>10I', 12, 9, 48, 4, 0, 12, 6, 52, 5, 0)
z.writestr('Payload/A.app/', ''); z.writestr('iTunesArtwork', 'art')
z.writestr('Payload/A.app/A', b'\\xca\\xfe\\xba\\xbe' + struct.pack('>I', 2) + slices + b'armvARMV6')
z.writestr('Payload/A.app/thin', b'\\xce\\xfa\\xed\\xfe')
z.writestr(zipfile.ZipInfo('Payload/A.app/dir/stored'), 'x' * 5); z.writestr('Payload/A.app/none', '')
link = zipfile.ZipInfo('Payload/A.app/CodeResources'); link.create_system = 3; link.external_attr = 0o120777 << 16; z.writestr(link, '/etc/passwd')`);
  assert.equal(await stream(ipa), '66 A.app\n5 x A.app/A\nARMV64 x A.app/thin\n\xce\xfa\xed\xfe5 - A.app/dir/stored\nxxxxx0 - A.app/none\n.\n');
});

test('the executable is pointed out, a library beside it is not', async () => {
  const macho = (type) => `b'\\xce\\xfa\\xed\\xfe' + struct.pack('<4I', 12, 6, ${type}, 0)`, programs = [];
  for await (const { program } of appStream(zip(`
z.writestr('Payload/A.app/lib.dylib', ${macho(6)}); z.writestr('Payload/A.app/A', ${macho(2)}); z.writestr('Payload/A.app/B/B', ${macho(2)})`))) programs.push(program);
  assert.deepEqual(programs.filter((p) => p !== undefined), [false, true, false]);
});

test('what does not belong in an app is refused', async () => {
  for (const [code, why] of [
    [`z.writestr('Payload/A.app/../../x', 'x')`, /bad path/], [`z.writestr('Payload/A.app/a\\nb', 'x')`, /bad path/],
    [`z.writestr('Payload/A.app/x', 'x'); z.writestr('Payload/B.app/x', 'x')`, /more than one/], [`z.writestr('x', 'x')`, /no app/],
  ]) await assert.rejects(stream(zip(code)), why);
  await assert.rejects(stream(new Blob(['nothing like it'])), /not a zip/);
});

test('an entry longer or shorter than the directory says ends the stream', async () => {
  const bytes = Buffer.from(await zip(`z.writestr('Payload/A.app/x', 'x' * 100000)`).arrayBuffer());
  for (const size of [99999, 100001]) {
    bytes.writeUInt32LE(size, bytes.lastIndexOf('PK\x01\x02') + 24);
    await assert.rejects(stream(new Blob([bytes])), /wrong size/);
  }
});
