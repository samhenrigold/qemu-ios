import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import test from 'node:test';
import { appStream, facing, refusal } from './ipa.mjs';

const zip = (code) => new Blob([execFileSync('python3', ['-c', `
import io, struct, sys, zipfile
out = io.BytesIO(); z = zipfile.ZipFile(out, 'w', zipfile.ZIP_DEFLATED)
${code}
z.close(); sys.stdout.buffer.write(out.getvalue())`])]);
async function stream(ipa, cpu) {
  const out = [];
  for await (const { bytes } of appStream(ipa, cpu)) out.push(Buffer.from(bytes));
  return Buffer.concat(out).toString('latin1');
}

test('files are unpacked, code is made executable and thinned to armv6, the rest is left out', async () => {
  const ipa = zip(`
slices = struct.pack('>10I', 12, 9, 48, 4, 0, 12, 6, 52, 5, 0)
z.writestr('Payload/A.app/', ''); z.writestr('iTunesArtwork', 'art')
z.writestr('Payload/A.app/A', b'\\xca\\xfe\\xba\\xbe' + struct.pack('>I', 2) + slices + b'armvARMV6')
z.writestr('Payload/A.app/thin', b'\\xce\\xfa\\xed\\xfe')
z.writestr(zipfile.ZipInfo('Payload/A.app/dir/stored'), 'x' * 5); z.writestr('Payload/A.app/none', '')
link = zipfile.ZipInfo('Payload/A.app/CodeResources'); link.create_system = 3; link.external_attr = 0o120777 << 16; z.writestr(link, '/etc/passwd')
z.writestr('Payload/A.app/Resources', b'\\0' * 7)`);
  assert.match(await stream(ipa, 9), /^66 A\.app\n4 x A\.app\/A\narmv4 x/);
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

const executable = `
def macho(crypt=0, subtype=6, library='/usr/lib/libSystem.B.dylib', symbol='_OBJC_CLASS_$_NSObject', desc=0x100, missing=0):
    path = library.encode() + b'\\0' * (32 - len(library)); name = b'\\0' + symbol.encode() + b'\\0'
    commands = struct.pack('<6I', 12, 56, 24, 0, 0, 0) + path + struct.pack('<5I', 0x21, 20, 0, 0, crypt)
    at = 28 + len(commands) + 56 + 24
    commands += struct.pack('<2I16s8I', 1, 56, b'__TEXT', 0, 1 << 20, 0, at + 12 + len(name) + 4096 + missing, 5, 5, 0, 0) + struct.pack('<6I', 2, 24, at, 1, at + 12, len(name))
    return struct.pack('<7I', 0xfeedface, 12, subtype, 2, 4, len(commands), 0) + commands + struct.pack('<IBBHI', 1, 1, 0, desc, 0) + name + b'\\0' * 4096`;
const system = new Set(['/usr/lib/libSystem.B.dylib', '_OBJC_CLASS_$_NSObject']);
for (const [options, reason, cpu] of [
  ['', undefined],
  ['crypt=1', 'Encrypted'],
  ['missing=1', 'Damaged'],
  ['subtype=9', 'Needs a newer device'],
  ['subtype=9', undefined, 9],
  ['subtype=11', 'Needs a newer device', 9],
  [`library='/usr/lib/new.dylib'`, 'Needs a newer iOS'],
  [`symbol='_OBJC_CLASS_$_New'`, 'Needs a newer iOS'],
  [`symbol='_OBJC_CLASS_$_New', desc=0x140`, undefined],
  [`symbol='_new_function'`, undefined],
]) {
  test(`an executable with ${options || 'nothing unusual'}${cpu ? ' on armv7' : ''}: ${reason ?? 'starts'}`, async () => {
    assert.equal(await refusal(zip(`${executable}\nz.writestr('Payload/A.app/A', macho(${options})); z.writestr('Payload/A.app/a.png', 'x' * 5000)`), system, cpu), reason);
  });
}

test('which way up an app starts, from either kind of property list', async () => {
  for (const format of ['XML', 'BINARY']) for (const [keys, turn] of [
    [`UIInterfaceOrientation='UIInterfaceOrientationLandscapeRight'`, 90],
    [`UIInterfaceOrientation='UIInterfaceOrientationLandscapeLeft', UISupportedInterfaceOrientations=['UIInterfaceOrientationPortrait']`, 270],
    [`UISupportedInterfaceOrientations=['UIInterfaceOrientationLandscapeLeft', 'UIInterfaceOrientationLandscapeRight']`, 270],
    [`UISupportedInterfaceOrientations=['UIInterfaceOrientationPortrait', 'UIInterfaceOrientationLandscapeRight']`, undefined],
    [`UIInterfaceOrientation='UIInterfaceOrientationPortrait'`, undefined],
    [`CFBundleName='\u00e9', CFBundleIconFiles=['a'] * 300`, undefined],
  ]) {
    const ipa = zip(`import plistlib
z.writestr('Payload/A.app/Info.plist', plistlib.dumps(dict(CFBundleIdentifier='a.b', ${keys}), fmt=plistlib.FMT_${format}))`);
    assert.deepEqual(await facing(ipa), { bundle: 'a.b', turn }, `${format} ${keys}`);
  }
});
