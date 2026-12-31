#!/usr/bin/env python3
"""Which guest functions an interaction runs in: counts every block with contrib/plugins/hotblocks and names it from
the firmware's shared cache, which 3.1.3 maps at fixed addresses.
usage: hot-code.py NAME STATE BUILD launch|scroll|swipe DYLD_SHARED_CACHE
  STATE: a run save-home.py made with APPS (a -home one for launch and swipe, -settings for scroll)
  BUILD: a native build directory, with `ninja contrib/plugins/libhotblocks.dylib` done
  DYLD_SHARED_CACHE: /System/Library/Caches/com.apple.dyld/dyld_shared_cache_armv6 from the decrypted root image"""
import bisect, collections, os, struct, subprocess, sys

name, state, build, case, cache = sys.argv[1:]
here = os.path.dirname(os.path.abspath(__file__))
runs = os.path.expanduser("~/Developer/ltm-scratch.noindex/wasm/run")
data = open(cache, "rb").read()


def text(at):
    return data[at:data.index(b"\0", at)].decode("latin1")


map_at, n_maps, image_at, n_images = struct.unpack_from("<4I", data, 16)
maps = [struct.unpack_from("<QQQ", data, map_at + 32 * i) for i in range(n_maps)]
images = []  # (start, end, name, symbol table)
for i in range(n_images):
    address, _, _, path, _ = struct.unpack_from("<QQQII", data, image_at + 32 * i)
    at = next(f + address - a for a, size, f in maps if a <= address < a + size)
    command, symtab, bounds = at + 28, None, None
    for _ in range(struct.unpack_from("<I", data, at + 16)[0]):
        kind, size = struct.unpack_from("<2I", data, command)
        if kind == 1 and data[command + 8:command + 24].rstrip(b"\0") == b"__TEXT":
            bounds = struct.unpack_from("<2I", data, command + 24)
        elif kind == 2:
            symtab = struct.unpack_from("<3I", data, command + 8)
        command += size
    images.append((bounds[0], sum(bounds), os.path.basename(text(path)), symtab))
tables = {}


def function(pc):
    if pc >= 0xc0000000:
        return "kernel", ""
    image = next((i for i in images if i[0] <= pc < i[1]), None)
    if not image:
        return "not in the cache", ""
    if image not in tables:
        symbols, count, strings = image[3]
        rows = [struct.unpack_from("<IBBhI", data, symbols + 12 * i) for i in range(count)]
        tables[image] = sorted((v & ~1, text(strings + n)) for n, kind, _, _, v in rows if kind & 0xee == 0x0e)
    at = bisect.bisect_right(tables[image], (pc, "\xff")) - 1
    return image[2], tables[image][at][1] if at >= 0 else ""


if case == "launch":
    script = ["500:d:45:325", "600:u:45:325", "4000:q"]
else:
    script = []
    x, y, dx, dy = (160, 400, 0, -23) if case == "scroll" else (40, 200, 20, 0)
    for i in range(6):
        ms, back = 500 + 1500 * i, i % 2
        points = [(x + dx * s, y + dy * s) for s in range(13)][::-1 if back else 1]
        script += [f"{ms + 17 * s}:{'m' if s else 'd'}:{px}:{py}" for s, (px, py) in enumerate(points)]
        script.append(f"{ms + 212}:u:{points[-1][0]}:{points[-1][1]}")
    script.append("9500:q")
subprocess.run([f"{here}/run.sh", name, "0", "--", f"{build}/qemu-system-arm", "--", "-icount", "shift=0",
                "-plugin", f"{build}/contrib/plugins/libhotblocks.dylib,inline=true,limit=0", "-d", "plugin",
                "-D", f"{runs}/{name}/hot.log", "-incoming", f"file:{runs}/{state}/state.bin"], check=True,
               env=dict(os.environ, FROM=state, SPIKE_CONT="1", SPIKE_SCRIPT=";".join(script), SPIKE_SHIFT="0"),
               stdout=subprocess.DEVNULL)
functions, total = collections.Counter(), 0
for line in open(f"{runs}/{name}/hot.log"):
    if line.startswith("0x"):
        pc, _, insns, runs_of_it = line.split(",")
        functions[function(int(pc, 16))] += int(insns) * int(runs_of_it)
total = functions.total()
libraries = collections.Counter()
for (library, _), n in functions.items():
    libraries[library] += n
renderer = sum(n for (library, f), n in functions.items() if library == "QuartzCore" and any(
    part in f for part in ("sw_", "SWContext", "SWTexture", "ogl_poly")))
print(f"{name}: {case} from {state}: {total / 1e6:.0f}M instructions, {100 * renderer / total:.1f}% in CoreAnimation's software renderer")
print("  " + ", ".join(f"{library} {100 * n / total:.1f}%" for library, n in libraries.most_common(8)))
for (library, f), n in functions.most_common(12):
    print(f"  {100 * n / total:5.1f}%  {library}  {f}")
