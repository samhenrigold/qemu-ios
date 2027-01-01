#!/usr/bin/env python3
"""Gives apps two minutes to start instead of SpringBoard's 20 s, which a heavy one misses in the browser: a copy of an
iPod's SpringBoard with that one number changed, signed again with its own entitlements (ldid).
usage: long-start.py SPRINGBOARD OUT   (README.md, State)"""
import hashlib, subprocess, sys, tempfile

AT = {  # by SHA-1: the upper half of the double in -[SBApplication _startWatchdogTimerType:] that type 0, a start, takes
    "8ca4562c38d08a2ad7c9730cadee9ee3c4601dfd": 0x3f5fc,  # 5.1.1 9B206, iPod touch 3
    "0dca5a153b32931d8a5c5a9cbaa34aaa2d02d479": 0x27d48,  # 4.2.1 8C148, iPod touch 2
}
TWENTY, TWO_MINUTES = 0x40340000, 0x405E0000

source, out = sys.argv[1:]
data = bytearray(open(source, "rb").read())
at = AT[hashlib.sha1(data).hexdigest()]
assert int.from_bytes(data[at:at + 4], "little") == TWENTY
data[at:at + 4] = TWO_MINUTES.to_bytes(4, "little")
open(out, "wb").write(data)
with tempfile.NamedTemporaryFile(suffix=".xml") as entitlements:
    entitlements.write(subprocess.run(["ldid", "-e", source], check=True, capture_output=True).stdout)
    entitlements.flush()
    subprocess.run(["ldid", f"-S{entitlements.name}", "-Icom.apple.springboard", out], check=True)
