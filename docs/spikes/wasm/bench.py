#!/usr/bin/env python3
"""Benchmarks on identical guest work (-icount shift=0,sleep=off, input scripted on the guest clock).
usage: bench.py cold|session NAME -- QEMU-COMMAND...
  cold:    boots the base; reports wall time and instructions to the lit lock screen.
  session: resumes run "home" (save-home.py home BINARY -icount shift=0,sleep=off) and launches Settings
           three times (the third is the warm-CPU figure), then scrolls it three times.
A window runs from its first input to the first tick where the screen has settled; its instruction count
should match between builds, or the work was not the same."""
import os, subprocess, sys

mode, name, cmd = sys.argv[1], sys.argv[2], sys.argv[4:]
here = os.path.dirname(os.path.abspath(__file__))
runs = os.path.expanduser("~/Developer/ltm-scratch.noindex/wasm/run")
SETTINGS = (45, 325)
script, windows = [], []


def tap(ms, label):
    windows.append(label)
    script.extend([f"{ms}:d:{SETTINGS[0]}:{SETTINGS[1]}", f"{ms + 100}:u:{SETTINGS[0]}:{SETTINGS[1]}"])


def scroll(ms, label):
    windows.append(label)
    script.append(f"{ms}:d:160:400")
    script.extend(f"{ms + 20 * i}:m:160:{400 - 23 * i}" for i in range(1, 13))
    script.append(f"{ms + 260}:u:160:124")


for i, ms in enumerate((500, 8000, 15500)):
    tap(ms, f"launch {i + 1}")
    script.extend([f"{ms + 4500}:hd", f"{ms + 4650}:hu"])
tap(23000, "launch 4")
for i, ms in enumerate((27000, 29000, 31000)):
    scroll(ms, f"scroll {i + 1}")
script.append("33000:q")

env = dict(os.environ, SPIKE_EVERY_MS="100")
extra = ["-icount", "shift=0,sleep=off"]
if mode == "session":
    env.update(FROM="home", SPIKE_CONT="1", SPIKE_SCRIPT=";".join(script))
    extra += ["-incoming", f"file:{runs}/home/state.bin"]
subprocess.run([f"{here}/run.sh", name, os.environ.get("SECS", "0" if mode == "session" else "600"),
                "--", *cmd, "--", *extra], env=env, stdout=subprocess.DEVNULL, check=True)

ticks, marks = [], []
for line in open(f"{runs}/{name}/stderr.log"):
    if line.startswith("spike"):
        f = dict(kv.split("=") for kv in line.split()[1:])
        row = (float(f["t"]), int(f["icount"]), float(f["luma"]) if "luma" in f else None, f.get("op"))
        (marks if row[3] else ticks).append(row)

if mode == "cold":
    lit = next(((t, c) for t, c, l, _ in ticks if l > 0.1), None)
    print(f"{name}: cold boot lit at " + (f"{lit[0]:.1f} s, {lit[1] / 1e9:.3f}e9 insns, {lit[1] / lit[0] / 1e6:.0f} MIPS"
                                           if lit else f"never (last {ticks[-1][:2]})"))
    sys.exit(0)

starts = [m for m in marks if m[3] == "d"]
ends = [m for m in marks if m[3] in ("hd", "d", "q")]
assert len(starts) == len(windows), f"{len(starts)} of {len(windows)} windows ran"
for label, (t0, c0, _, _) in zip(windows, starts):
    t_end = next(t for t, _, _, _ in ends if t > t0)
    inside = [r for r in ticks if t0 < r[0] <= t_end]
    final = inside[-1][2]
    # Settled: the first tick from which the screen stays at its final brightness.
    k = next(i for i in range(len(inside)) if all(abs(r[2] - final) < 0.004 for r in inside[i:]))
    t1, c1 = inside[k][0], inside[k][1]
    print(f"{name}: {label}: {t1 - t0:6.2f} s  {(c1 - c0) / 1e6:7.1f}M insns  {(c1 - c0) / max(t1 - t0, 0.01) / 1e6:5.0f} MIPS")
