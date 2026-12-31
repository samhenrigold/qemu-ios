#!/usr/bin/env python3 -I
"""Would an app start on iPhone OS 3.1.3 (iPod2,1) as its .ipa is? Reads the IPAs and runs nothing.
usage: preflight.py DYLD-SHARED-CACHE IPA...  (the cache: /System/Library/Caches/com.apple.dyld/dyld_shared_cache_armv6 of 7E18)
Lists what stops it: encryption, no armv6 slice or one off a page boundary, no execute bit, and non-weak imports that
none of the system's libraries export. An import bound lazily only stops the app when it is called; the bridge's OpenGLES
exports more than the cache's (glDiscardFramebufferEXT). Then the sound APIs it imports and its sound files."""
import plistlib, re, struct, sys, zipfile
u32 = lambda b, o: struct.unpack_from("<I", b, o)[0]
def symbols(b, base, linkedit=0):
    """(name, type, desc) of a Mach-O at base; linkedit: where its file offsets count from"""
    n, o, syms, libs, info = u32(b, base + 16), base + 28, None, [], {}
    for _ in range(n):
        cmd, size = u32(b, o), u32(b, o + 4)
        if cmd == 2: syms = struct.unpack_from("<4I", b, o + 8)
        elif cmd in (0xc, 0x80000018, 0x8000001f):
            p = o + u32(b, o + 8); libs.append((b[p:b.index(b"\0", p)].decode(), cmd == 0x80000018))
        elif cmd == 0x21: info["crypt"] = u32(b, o + 16)
        o += size
    out = []
    if syms:
        so, ns, st, _ = syms
        for i in range(ns):
            x, t, s, d, v = struct.unpack_from("<IBBHI", b, linkedit + so + 12 * i)
            if t & 1 and not t & 0xe0:
                p = linkedit + st + x; out.append((b[p:b.index(b"\0", p)].decode("latin1"), t & 0xe, d))
    return out, libs, info

if len(sys.argv) < 3:
    sys.exit(__doc__)
cache = open(sys.argv[1], "rb").read()
mo, mc, io, ic = struct.unpack_from("<4I", cache, 16)
maps = [struct.unpack_from("<QQQ", cache, mo + 32 * i) for i in range(mc)]
have, images = set(), set()
for i in range(ic):
    addr, _, _, path = struct.unpack_from("<QQQI", cache, io + 32 * i)
    off = next(addr - a + f for a, s, f in maps if a <= addr < a + s)
    images.add(cache[path:cache.index(b"\0", path)].decode())
    have |= {n for n, t, d in symbols(cache, off)[0] if t}
print(len(images), "libraries,", len(have), "symbols in the cache")
for ipa in sys.argv[2:]:
    z = zipfile.ZipFile(ipa); names = z.namelist()
    info = next(n for n in names if re.fullmatch(r"Payload/[^/]+\.app/Info\.plist", n)); pl = plistlib.loads(z.read(info))
    exe = info[:-10] + pl["CFBundleExecutable"]; data = z.read(exe); mode = z.getinfo(exe).external_attr >> 16; bad = []
    if not mode & 0o111: bad.append(f"no execute bit (mode {mode:o})")
    if data[:4] == b"\xca\xfe\xba\xbe":
        v6 = [struct.unpack_from(">5I", data, 8 + 20 * i) for i in range(struct.unpack_from(">I", data, 4)[0])]
        v6 = [s for s in v6 if s[:2] == (12, 6)]
        if not v6: print(ipa, "NO armv6 slice"); continue
        if v6[0][2] % 4096: bad.append("armv6 slice not page aligned")
        data = data[v6[0][2]:v6[0][2] + v6[0][3]]
    syms, libs, extra = symbols(data, 0)
    if extra.get("crypt"): bad.append("ENCRYPTED")
    names3 = {n for n, t, d in syms if t in (0, 0xc)}
    strong = sorted(n for n, t, d in syms if t in (0, 0xc) and not d & 0x40 and n not in have and not n.startswith("dyld_stub"))
    weaklibs = [l for l, w in libs if not w and l not in images and not l.startswith("@")]
    ord_weak = {i + 1 for i, (l, w) in enumerate(libs) if w}
    strong = [n for n in strong if not any(m == n and (d >> 8) in ord_weak for m, t, d in syms)]
    if weaklibs: bad.append(f"needs {weaklibs}")
    if strong: bad.append(f"missing: {strong[:12]}{' +' + str(len(strong) - 12) if len(strong) > 12 else ''}")
    api = [k for k, p in (("OpenAL", "_al[GSB]"), ("AudioQueue", "_AudioQueue"), ("AVAudioPlayer", r"_OBJC_CLASS_\$_AVAudioPlayer"), ("SystemSound", "_AudioServicesPlay"), ("AudioUnit", "_AudioUnit|_AudioOutputUnit"), ("MPMoviePlayer", r"_OBJC_CLASS_\$_MPMovie"), ("ES2", "_glCreateShader"), ("accelerometer", r"_OBJC_CLASS_\$_UIAccel")) if any(re.match(p, n) for n in names3)]
    snd = {}
    for n in names:
        e = n.rsplit(".", 1)[-1].lower()
        if e in ("mp3", "m4a", "caf", "wav", "aif", "aiff", "ogg", "m4v", "mp4", "mov", "pvr"): snd[e] = snd.get(e, 0) + 1
    print(f"{ipa.rsplit('/', 2)[-2]}: {pl['CFBundleIdentifier']} min {pl.get('MinimumOSVersion')} | {'; '.join(bad) or 'should start as it is'} | {', '.join(api)} | {snd}")
