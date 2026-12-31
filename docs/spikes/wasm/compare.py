#!/usr/bin/env python3
"""Draws the same scripted scenes twice, instruction for instruction, and compares the pictures.
usage: compare.py PREFIX CASE,CASE... -- QEMU-COMMAND... -- QEMU-COMMAND...
  resumes the runs int-gl-CASE (save-home.py with -icount) under each command (the reference first), as runs PREFIX-CASE-a and -b,
  writes the screen at the moments below, and reports per moment the pixels that differ and the largest difference of a channel."""
import os, subprocess, sys

prefix, cases = sys.argv[1], sys.argv[2].split(",")
rest = sys.argv[4:]
commands = [rest[:rest.index("--")], rest[rest.index("--") + 1:]]
here = os.path.dirname(os.path.abspath(__file__))
runs = os.path.expanduser("~/Developer/ltm-scratch.noindex/wasm/run")


def drag(t, x, y, dx, dy, steps=12, hold=300):
    out = [f"{t}:d:{x}:{y}"] + [f"{t + 17 * (i + 1)}:m:{x + dx * (i + 1)}:{y + dy * (i + 1)}" for i in range(steps)]
    return out + [f"{t + 17 * steps + hold}:u:{x + dx * steps}:{y + dy * steps}"]


def script(case):
    """Its events, with an s wherever the picture is worth comparing: still, moving, settled."""
    if case.startswith("gl"):
        return [f"{t}:s" for t in (3000, 14000, 17000, 20000)], 20500
    dx, dy, x, y = (16, 0, 60, 200) if case == "home" else (0, -16, 160, 400)
    events = ["400:s"] + drag(500, x, y, dx, dy) + [f"{t}:s" for t in (560, 640, 700, 850, 1100, 1400, 3000)]
    events += [f"3500:d:160:{300 if case == 'home' else 380}", "3750:s", f"3800:u:160:{300 if case == 'home' else 380}"]
    events += [f"{t}:s" for t in (3900, 4000, 4100, 4300, 6500)] + ["7000:hd", "7100:hu"]
    return events + [f"{t}:s" for t in (7200, 7300, 7400, 7600, 9000)], 9500


def ppm(path):
    data = open(path, "rb").read()
    header, size, depth, pixels = data.split(b"\n", 3)
    return tuple(map(int, size.split())), pixels


def report(what, a, b, width):
    off = [max(abs(p - q) for p, q in zip(a[i:i + 3], b[i:i + 3])) if a[i:i + 3] != b[i:i + 3] else 0 for i in range(0, len(a), 3)]
    wrong = [i for i, d in enumerate(off) if d]
    box = (min(i % width for i in wrong), wrong[0] // width, max(i % width for i in wrong), wrong[-1] // width) if wrong else ""
    print(f"{what}: {len(wrong)} of {len(off)} pixels differ, by at most {max(off)}; {sum(d > 8 for d in off)} by more than 8 {box}")


for case in cases:
    events, end = script(case)
    events = sorted(events, key=lambda e: int(e.split(":")[0]))
    for side, command in zip("ab", commands):
        env = dict(os.environ, FROM=f"int-gl-{case}", SPIKE_CONT="1", SPIKE_FRAMES="hash", SPIKE_CANVAS="1", SPIKE_SHIFT="0",
                   SPIKE_SCRIPT=";".join(events + [f"{end}:q"]))
        subprocess.run([f"{here}/run.sh", f"{prefix}-{case}-{side}", "0", "--", *command, "--", "-icount", "shift=0", "-incoming",
                        f"file:{runs}/int-gl-{case}/state.bin"], env=env, stdout=subprocess.DEVNULL, check=True)
    for e in events + [":s"]:
        ms, op, *_ = e.split(":")
        if op != "s":
            continue
        name = f"screen.ppm-{ms}.ppm" if ms else "screen.ppm"
        try:
            (size, a), (_, b) = (ppm(f"{runs}/{prefix}-{case}-{side}/{name}") for side in "ab")
        except FileNotFoundError as missing:
            print(f"{case} {ms or 'end'}: no picture {missing.filename}")
            continue
        report(f"{case} {ms or 'end'}", a, b, size[0])
    if os.path.exists(f"{runs}/{prefix}-{case}-b/canvas.ppm"):
        size, b = ppm(f"{runs}/{prefix}-{case}-b/canvas.ppm")
        report(f"{case} canvas against its own memory", ppm(f"{runs}/{prefix}-{case}-b/screen.ppm")[1], b, size[0])
