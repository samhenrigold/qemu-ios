#!/usr/bin/env python3 -I
"""What an app can link to on a firmware: the libraries of the dyld shared cache and the symbols they export, a line each.
usage: symbols.py dyld_shared_cache_armv6 > symbols.txt  (SYMBOLS for run-chrome.mjs, or where machine.py looks for it; archive.mjs
  checks an app against it). A running device gives its own: save-app.py's fetch, /System/Library/Caches/com.apple.dyld/"""
import struct, sys

cache = open(sys.argv[1], "rb").read()
u32 = lambda at: struct.unpack_from("<I", cache, at)[0]
string = lambda at: cache[at:cache.index(b"\0", at)].decode("latin1")
maps_at, maps, images_at, images = struct.unpack_from("<4I", cache, 16)
ranges = [struct.unpack_from("<3Q", cache, maps_at + 32 * i) for i in range(maps)]
found = set()
for i in range(images):
    address, _, _, path = struct.unpack_from("<QQQI", cache, images_at + 32 * i)
    found.add(string(path))
    at = next(address - start + file for start, size, file in ranges if start <= address < start + size)
    command = at + 28
    for _ in range(u32(at + 16)):
        if u32(command) == 2:  # LC_SYMTAB
            symbols, count, strings, _ = struct.unpack_from("<4I", cache, command + 8)
            for s in range(symbols, symbols + 12 * count, 12):
                name, kind = struct.unpack_from("<IB", cache, s)
                if kind & 1 and kind & 0xe and not kind & 0xe0:
                    found.add(string(strings + name))
        command += u32(command + 4)
print("\n".join(sorted(found)))
