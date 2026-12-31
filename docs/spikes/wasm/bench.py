#!/usr/bin/env python3
"""Benchmarks on identical guest work (-icount shift=0,sleep=off, input scripted on the guest clock).
usage: [STATE=run] bench.py cold|session|launch NAME -- QEMU-COMMAND...
  cold:    boots the base; reports wall time and instructions to the lit lock screen.
  session: resumes run STATE (default "home": save-home.py home BINARY -icount shift=0,sleep=off) and
           launches Settings four times (the later ones are the warm-CPU figure), then scrolls it three times.
  launch:  resumes STATE, launches Settings once and quits. With IT_TB_RECORD=FILE the blocks translated are
           written to FILE; with IT_TB_PRELOAD=FILE that set is translated before the tap.
A window runs from its first input to the first tick where the screen has settled; its instruction count
should match between builds, or the work was not the same. The second line of a window covers it up to the
next input: blocks translated and invalidated, and (wasm) instructions run compiled and interpreted.
QEMU-COMMAND is a native binary, "node run-node.mjs BUILD/qemu-system-arm.mjs", or the same with run-chrome.mjs for
headless Chrome, which adds the page's own times and what it fetched."""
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


if mode == "launch":
    if os.environ.get("IT_TB_PRELOAD"):
        script.append("0:p")
    tap(500, "launch")
    script.append("5000:q")
for i, ms in enumerate((500, 8000, 15500) if mode == "session" else ()):
    tap(ms, f"launch {i + 1}")
    script.extend([f"{ms + 4500}:hd", f"{ms + 4650}:hu"])
if mode == "session":
    tap(23000, "launch 4")
    for i, ms in enumerate((27000, 29000, 31000)):
        scroll(ms, f"scroll {i + 1}")
    script.append("33000:q")
state = os.environ.get("STATE", "home")

env = dict(os.environ, SPIKE_EVERY_MS="100")
extra = ["-icount", "shift=0,sleep=off"]
if mode != "cold":
    env.update(FROM=state, SPIKE_CONT="1", SPIKE_SCRIPT=";".join(script))
    extra += ["-incoming", f"file:{runs}/{state}/state.bin"]
subprocess.run([f"{here}/run.sh", name, os.environ.get("SECS", "600" if mode == "cold" else "0"),
                "--", *cmd, "--", *extra], env=env, stdout=subprocess.DEVNULL, check=True)

ticks, marks, stats = [], [], []
for line in open(f"{runs}/{name}/stderr.log"):
    if line.startswith("spike-stat"):
        stats.append({k: float(v) for k, v in (kv.split("=") for kv in line.split()[2:])})
    elif line.startswith("page:"):
        print(f"{name}: {line}", end="")
    elif line.startswith("spike"):
        f = dict(kv.split("=") for kv in line.split()[1:])
        row = (float(f["t"]), int(f["icount"]), float(f["luma"]) if "luma" in f else None, f.get("op"))
        (marks if row[3] else ticks).append(row)

if mode == "cold":
    lit = next(((t, c) for t, c, l, _ in ticks if l > 0.1), None)
    print(f"{name}: cold boot lit at " + (f"{lit[0]:.1f} s, {lit[1] / 1e9:.3f}e9 insns, {lit[1] / lit[0] / 1e6:.0f} MIPS"
                                           if lit else f"never (last {ticks[-1][:2]})"))
    sys.exit(0)

for m, st in zip(marks, stats):  # each mark is followed by its counters
    st["icount"] = m[1]
starts = [i for i, m in enumerate(marks) if m[3] == "d"]
assert len(starts) == len(windows), f"{len(starts)} of {len(windows)} windows ran"
for label, i in zip(windows, starts):
    t0, c0 = marks[i][:2]
    j = next(k for k in range(i + 1, len(marks)) if marks[k][3] in ("hd", "d", "q"))
    t_end = marks[j][0]
    inside = [r for r in ticks if t0 < r[0] <= t_end]
    final = inside[-1][2]
    # Settled: the first tick from which the screen stays at its final brightness.
    k = next(i for i in range(len(inside)) if all(abs(r[2] - final) < 0.004 for r in inside[i:]))
    t1, c1 = inside[k][0], inside[k][1]
    print(f"{name}: {label}: {t1 - t0:6.2f} s  {(c1 - c0) / 1e6:7.1f}M insns  {(c1 - c0) / max(t1 - t0, 0.01) / 1e6:5.0f} MIPS")
    d = {k: stats[j][k] - stats[i][k] for k in stats[i]}
    line = f"    translated {d['tb_gen']:.0f} blocks in {d['tb_gen_ms']:.0f} ms, invalidated {d['tb_invalidated']:.0f}"
    if "insns_wasm" in d:
        other = d["icount"] - d["insns_wasm"] - d["insns_tci_cold"] - d["insns_tci_cap"]
        line += (f"; compiled {100 * d['insns_wasm'] / d['icount']:.1f}% of {d['icount'] / 1e6:.0f}M insns,"
                 f" interpreted cold {100 * d['insns_tci_cold'] / d['icount']:.1f}%"
                 f" at-cap {100 * d['insns_tci_cap'] / d['icount']:.1f}% uncounted {100 * other / d['icount']:.1f}%;"
                 f" instantiated {d['instantiated']:.0f} in {d['instantiate_ms']:.0f} ms, evicted {d['evicted']:.0f}")
    if "nand_requests" in d:
        line += f"; NAND {d['nand_requests']:.0f} requests, {d['nand_bytes'] / 1e6:.1f} MB, {d['nand_ms']:.0f} ms"
    print(line)
if stats and stats[0]["preloaded"] + stats[-1]["preloaded"] + stats[-1]["stale"]:
    print(f"{name}: preloaded {stats[-1]['preloaded']:.0f} blocks in {stats[-1]['preload_ms']:.0f} ms,"
          f" {stats[-1]['stale']:.0f} skipped (guest bytes differ)")
