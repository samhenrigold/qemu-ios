#!/usr/bin/env python3
"""Boots n72ap-7E18 natively (run.sh), unlocks to Home once the lock screen lights, screendumps,
then pauses and saves the machine with QMP migrate to file: (as the helper's Stop does).
usage: [WARM=1] save-home.py NAME QEMU-BINARY [QEMU ARGS, e.g. -icount shift=0,sleep=off]   ->  ~/Developer/ltm-scratch.noindex/wasm/run/NAME/{state.bin,home.ppm}
APPS=all (or some of the names below, home,safari) saves each app, open, as runs NAME-home, NAME-settings and so on
(state.bin, screen.ppm, NAND and NOR), and removes NAME. Pass -icount shift=0 for those: with sleep=off idle
guest time runs away and the screen locks."""
import json, os, shutil, socket, subprocess, sys, time

name, binary = sys.argv[1], sys.argv[2]
here = os.path.dirname(os.path.abspath(__file__))
run = os.path.expanduser(f"~/Developer/ltm-scratch.noindex/wasm/run/{name}")
sock = f"/tmp/wasmspike-{name}.qmp"
shutil.rmtree(run, ignore_errors=True)  # a previous run's stderr.log would read as lit
proc = subprocess.Popen([f"{here}/run.sh", name, "0", "--", binary, "--", "-qmp", f"unix:{sock},server=on,wait=off", *sys.argv[3:]])


def luma():
    try:
        lines = [l for l in open(f"{run}/stderr.log") if l.startswith("spike ")]
    except FileNotFoundError:
        return -1, 0
    return (float(lines[-1].split("luma=")[1]), len(lines)) if lines else (-1, 0)


while luma()[0] < 0.1:
    assert proc.poll() is None and luma()[1] < 120, "never lit"
    time.sleep(0.5)
time.sleep(2)

s = socket.socket(socket.AF_UNIX)
s.connect(sock)
f = s.makefile("rw")
f.readline()


def qmp(cmd, **args):
    f.write(json.dumps({"execute": cmd, "arguments": args}) + "\n")
    f.flush()
    while True:
        r = json.loads(f.readline())
        if "return" in r or "error" in r:
            return r


qmp("qmp_capabilities")


def touch(x, y, down=None):
    ev = [{"type": "abs", "data": {"axis": "x", "value": int(x * 32767 / 320)}},
          {"type": "abs", "data": {"axis": "y", "value": int(y * 32767 / 480)}}]
    if down is not None:
        ev.append({"type": "btn", "data": {"button": "left", "down": down}})
    qmp("input-send-event", events=ev)


# Slide to unlock: the 3.1.3 slider runs along the bottom bar, knob at the left.
touch(45, 430, True)
for i in range(1, 21):
    time.sleep(0.03)
    touch(45 + i * 12, 430)
touch(285, 430, False)
time.sleep(4)
if os.environ.get("WARM"):  # launch Settings once and return Home, so its files are in the guest's page cache
    touch(45, 325, True)
    time.sleep(0.1)
    touch(45, 325, False)
    time.sleep(6)
    for down in (True, False):
        qmp("input-send-event", events=[{"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": k}}}
                                        for k in ("meta_l", "shift", "h")])
        time.sleep(0.15)
    time.sleep(5)


def key(*codes, down):
    qmp("input-send-event", events=[{"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": k}}} for k in codes])


def tap(x, y, wait):
    touch(x, y, True)
    time.sleep(0.1)
    touch(x, y, False)
    time.sleep(wait)


def type_text(text):
    plain = {c: c for c in "abcdefghijklmnopqrstuvwxyz0123456789"} | {
        ",": "comma", "/": "slash", ";": "semicolon", "=": "equal", " ": "spc", "\n": "ret", ".": "dot", "'": "apostrophe"}
    shifted = {"<": "comma", ">": "dot", ":": "semicolon", "+": "equal", "(": "9", ")": "0"}
    for c in text:
        shift = ("shift",) if c in shifted else ()
        for down in (True, False):
            key(*shift, shifted.get(c) or plain[c], down=down)
            time.sleep(0.03)
        time.sleep(0.05)


def save(directory):
    print(directory, "luma", luma()[0], qmp("screendump", filename=f"{directory}/{'screen' if directory != run else 'home'}.ppm"))
    qmp("stop")
    if directory != run:
        for name in ("nor-rw.bin", "base"):
            shutil.copy(f"{run}/{name}", directory)
        subprocess.run(["cp", "-cR", f"{run}/nand", directory], check=True)
    t = time.time()
    print(qmp("migrate", uri=f"file:{directory}/state.bin"))
    while (st := qmp("query-migrate")["return"].get("status")) not in ("completed", "failed"):
        time.sleep(0.1)
    print(f"save {st} in {time.time() - t:.2f} s, {os.path.getsize(directory + '/state.bin') / 1e6:.0f} MB")


# Any other address waits for a network ("Connecting...").
PAGE = "javascript:for(i=1;i<400;i++)document.write('<p>line '+i+' of a long page of text to scroll through')\n"
APPS = {
    "home": lambda: None,
    "settings": lambda: tap(45, 325, 6),
    "calculator": lambda: tap(273, 240, 5),
    "maps": lambda: tap(197, 152, 8),
    "notes": lambda: (tap(121, 240, 5), tap(297, 42, 3)),
    "safari": lambda: (tap(197, 430, 6), tap(285, 42, 3), tap(100, 58, 3), type_text(PAGE), time.sleep(8)),
}
if os.environ.get("APPS"):
    assert luma()[0] > 0.2, "not at Home"
    for app, open_app in APPS.items():
        if os.environ["APPS"] != "all" and app not in os.environ["APPS"].split(","):
            continue
        directory = f"{run}-{app}"
        shutil.rmtree(directory, ignore_errors=True)
        os.makedirs(directory)
        open_app()
        save(directory)
        qmp("cont")
        if app != "home":  # at Home the button opens Spotlight
            for down in (True, False):
                key("meta_l", "shift", "h", down=down)
                time.sleep(0.15)
            time.sleep(4)
else:
    save(run)
qmp("quit")
proc.wait()
if os.environ.get("APPS"):
    shutil.rmtree(run)
