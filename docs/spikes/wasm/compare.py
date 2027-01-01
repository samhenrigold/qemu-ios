#!/usr/bin/env python3
"""Draws the same scripted scenes twice, instruction for instruction, and compares the pictures.
usage: compare.py PREFIX CASE,CASE... -- QEMU-COMMAND... -- QEMU-COMMAND...
  resumes the runs int-gl-CASE (save-home.py with -icount; STATES=app-det for save-app.py's) under each command (the reference first), as runs PREFIX-CASE-a and -b,
  and writes the screen at every refresh of its movements. The two guests drift apart by some thousand instructions, so
  an animation can be a frame ahead in one: a picture is compared with the reference's nearest in time, then with its
  neighbors, and the closest counts. Also compares the page's canvas with the memory it should show."""
import os, subprocess, sys

prefix, cases = sys.argv[1], sys.argv[2].split(",")
rest = sys.argv[4:]
commands = [rest[:rest.index("--")], rest[rest.index("--") + 1:]]
here = os.path.dirname(os.path.abspath(__file__))
runs = os.path.expanduser("~/Developer/ltm-scratch.noindex/wasm/run")
states = os.environ.get("STATES", "int-gl")


def drag(t, x, y, dx, dy, steps=12, hold=300):
    out = [f"{t}:d:{x}:{y}"] + [f"{t + 17 * (i + 1)}:m:{x + dx * (i + 1)}:{y + dy * (i + 1)}" for i in range(steps)]
    return out + [f"{t + 17 * steps + hold}:u:{x + dx * steps}:{y + dy * steps}"]


# Archived apps: what the script does to them; the refreshes after the last event are compared, and show when it took effect.
APPS = {
    "cube": ["500:d:160:414", "600:u:160:414", "3000:a:15:0"],
    "doodle": ["2000:a:15:0"],
    "ibeer": ["500:a:20:0"],
    "taptap": ["1000:d:160:440"],
    "twitterfon": ["500:d:80:295"],
    "asphalt": ["500:a:95:0"],
    "realracing": ["500:a:92:0"],
    "pvz": ["500:d:305:26", "600:u:305:26"],
    "beatmaker": ["500:d:120:200"],
    "sketchbook": ["500:d:60:240", "600:m:200:330"],
    "gta": ["500:d:74:441"],
}


def script(case):
    """Its input and the moments to compare: still, moving, settled."""
    if case.startswith("gl"):
        return [], [3000, *range(14000, 14500, 17), 17000, 20000], 20500
    if case in APPS:
        events = APPS[case]
        at = int(events[-1].split(":")[0])
        return events, [400, *range(at + 17, at + 600, 17), at + 2000, at + 4000], at + 4500
    dx, dy, x, y = (16, 0, 60, 200) if case == "home" else (0, -16, 160, 400)
    ty = 300 if case == "home" else 380
    events = drag(500, x, y, dx, dy) + [f"3500:d:160:{ty}", f"3800:u:160:{ty}", "7000:hd", "7100:hu"]
    return events, [400, *range(540, 1500, 17), 3000, 3750, *range(3850, 4600, 17), 6500, *range(7150, 8200, 17), 10000], 10500


def ppm(path):
    header, size, depth, pixels = open(path, "rb").read().split(b"\n", 3)
    return int(size.split()[0]), pixels


def differ(a, b):
    """Pixels that differ, those by more than 8, and the largest difference of a channel."""
    if a == b:
        return 0, 0, 0
    off = [max(abs(p - q) for p, q in zip(a[i:i + 3], b[i:i + 3])) for i in range(0, len(a), 3) if a[i:i + 3] != b[i:i + 3]]
    return len(off), sum(d > 8 for d in off), max(off)


for case in cases:
    events, moments, end = script(case)
    ordered = sorted(events + [f"{t}:s" for t in moments], key=lambda e: int(e.split(":")[0]))
    pictures = []
    for side, command in zip("ab", commands):
        run = f"{prefix}-{case}-{side}"
        env = dict(os.environ, FROM=f"{states}-{case}", SPIKE_CONT="1", SPIKE_FRAMES="hash", SPIKE_CANVAS="1", SPIKE_SHIFT="0",
                   SPIKE_SCRIPT=";".join(ordered + [f"{end}:q"]))
        subprocess.run([f"{here}/run.sh", run, "0", "--", *command, "--", "-icount", "shift=0", "-incoming",
                        f"file:{runs}/{states}-{case}/state.bin"], env=env, stdout=subprocess.DEVNULL, check=True)
        pictures.append([ppm(f"{runs}/{run}/screen.ppm-{t}.ppm")[1] for t in moments])
    same = shifted = 0
    for i, t in enumerate(moments):
        a, b = pictures[0], pictures[1][i]
        near = sorted((k for k in range(len(moments)) if abs(k - i) <= 4), key=lambda k: abs(k - i))
        exact = next((k for k in near if a[k] == b), None)
        same += exact == i
        shifted += exact not in (None, i)
        if exact is None:
            best = min(((*differ(a[k], b), moments[k]) for k in near), key=lambda d: (d[1], d[0]))
            print(f"{case} {t}: closest to the reference's {best[3]}: {best[0]} pixels differ, {best[1]} by more than 8, at most {best[2]}")
    print(f"{case}: of {len(moments)} pictures {same} are identical, {shifted} are the reference's a few refreshes away")
    canvas = f"{runs}/{prefix}-{case}-b/canvas.ppm"
    if os.path.exists(canvas):
        print(f"{case}: canvas against memory at the end: {differ(ppm(f'{runs}/{prefix}-{case}-b/screen.ppm')[1], ppm(canvas)[1])[0]} pixels differ")
