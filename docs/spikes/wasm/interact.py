#!/usr/bin/env python3
"""Interaction metrics of an app that is already open, from the spike probe's record of display refreshes.
usage: [SHIFT=N | RT=1] [FRAMES=flip] [SAMPLES=20] [COLD=1] interact.py NAME STATE-PREFIX APP[-long] -- QEMU-COMMAND...
  resumes run STATE-PREFIX-APP (save-home.py with APPS=1) and replays APP's scripted input.
  default: idle time skipped, an instruction a guest nanosecond, the same work on every build: use it for instructions per frame.
  SHIFT=N: the guest's clock then runs as a CPU of 1000/2^N MIPS would drive it, whatever the host's speed.
  RT=1:    no icount, the guest's clock is wall time: what a user sees. Needs a state saved without -icount.
A picture that comes back after one or two refreshes of another is reported as a flicker and not counted.
Prints one line per segment and appends them as JSON to run/int-results.jsonl.
Latency counts from the input's due time to the refresh showing the first picture that differs, in the lower half
of the screen only (the clock is in the upper one). An input less than 150 ms after another change there (a fading
scroll bar, a blinking caret) is counted as busy and left out."""
import json, math, os, re, subprocess, sys

name, prefix, case, cmd = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[5:]
here = os.path.dirname(os.path.abspath(__file__))
runs = os.path.expanduser("~/Developer/ltm-scratch.noindex/wasm/run")
app, _, long = case.partition("-")
rt, shift, frames = os.environ.get("RT"), int(os.environ.get("SHIFT", 0)), os.environ.get("FRAMES", "hash")

script, segments, probes = [], [], []  # probes: (due ms, label), the inputs whose response is timed
now = 500.0


def ev(op, x=0, y=0, probe=None):
    ms = round(now)
    script.append(f"{ms}:{op}:{x}:{y}")
    if probe:
        probes.append((ms, probe))


def wait(ms):
    global now
    now += ms


def segment(label, build):
    start = now
    build()
    segments.append((label, start, now))
    wait(1500)


def presses(points, hold=250, gap=450):
    """Presses whose highlight and release are timed; the odd periods sweep the phase against the 60 Hz refresh."""
    for i, (x, y) in enumerate(points):
        ev("d", x, y, "down")
        wait(hold)
        ev("u", x, y, "up")
        wait(gap + 7 * (i % 5))


def held(n, x, y):
    """A finger held on a row (its highlight is timed), then moved up and back, which cancels the tap."""
    for i in range(n):
        ev("d", x, y, "down")
        wait(600 + 7 * (i % 5))
        for step in (1, 2, 3, 4, 5, 6, 5, 4, 3, 2, 1, 0):
            ev("m", x, y - 8 * step)
            wait(1000 / 60)
        wait(300)
        ev("u", x, y)
        wait(1500)


def drags(n, x, y, dx, dy):
    """A finger that moves at once; its first movement is timed. Alternates direction."""
    for i in range(n):
        sign = 1 if i % 2 == 0 else -1
        x0, y0 = (x, y) if sign > 0 else (x + 12 * dx, y + 12 * dy)
        ev("d", x0, y0)
        for step in range(1, 13):
            wait(1000 / 60)
            ev("m", x0 + sign * dx * step, y0 + sign * dy * step, "drag" if step == 1 else None)
        wait(300)
        ev("u", x0 + sign * dx * 12, y0 + sign * dy * 12)
        wait(1500 + 7 * (i % 5))


def zigzag(seconds, x, y, dx, dy, steps=40):
    """One finger that never stops, sampled at 60 Hz: every refresh should show a new picture."""
    ev("d", x, y)
    pos, sign = 0, 1
    for i in range(int(seconds * 60)):
        wait(1000 / 60)
        pos += sign
        if pos in (0, steps):
            sign = -sign
        ev("m", x + dx * pos, y + dy * pos, None if i else "drag")
    wait(300)
    ev("u", x + dx * pos, y + dy * pos)


def flicks(n, x, y, dx, dy):
    """Flicks and their coasting, alternating direction."""
    for i in range(n):
        sign = 1 if i % 2 == 0 else -1
        x0, y0 = (x, y) if sign > 0 else (x + 6 * dx, y + 6 * dy)
        ev("d", x0, y0)
        for step in range(1, 7):
            wait(1000 / 60)
            ev("m", x0 + sign * dx * step, y0 + sign * dy * step)
        wait(8)
        ev("u", x0 + sign * dx * 6, y0 + sign * dy * 6)
        wait(1000)


def tilts(seconds, degrees, period=1.6, pitch=0, level=0):
    """The device rocked from side to side about upright (or `pitch` degrees back; level=90 for a landscape game, its Home
    button to the right), sampled at 60 Hz; it ends level."""
    for i in range(int(seconds * 60)):
        ev("a", level + round(degrees * math.sin(2 * math.pi * i / 60 / period)), pitch)
        wait(1000 / 60)
    ev("a", level, pitch)


def steered():
    """The steering recorded beside the saved state, from the moment it was saved."""
    for line in open(f"{runs}/{prefix}-{app}/tilts.txt"):
        ms, roll = line.split()
        script.append(f"{max(1, int(ms))}:a:{roll}:0")
    wait(float(ms) - now)


def cube_game():
    """One game: a second tap would pause it if it is still going."""
    ev("d", 160, 414)
    wait(100)
    ev("u", 160, 414)
    wait(400)
    tilts(12, 12)


def strokes(n, seconds):
    """Long brush strokes back and forth over the canvas, sampled at 60 Hz; each stroke's first movement is timed."""
    for i in range(n):
        ev("d", 40, 310 + 10 * i)
        for k in range(1, int(seconds * 60) + 1):
            wait(1000 / 60)
            ev("m", 160 - round(120 * math.cos(2 * math.pi * k / 90)), 310 + 10 * i + round(60 * math.sin(2 * math.pi * k / 70)),
               "drag" if k == 1 else None)
        ev("u", 40, 310 + 10 * i)
        wait(500)


def planting(seconds):
    """Plants vs. Zombies' level 3-10: takes seeds from the belt and plants them on grass and water, about one every 0.7 s."""
    for i in range(int(seconds / 0.7)):
        for x, y in ((26, 15 + 35 * (i % 2)), (138 + 42 * (i // 4 % 7), (65, 110, 255, 300)[i % 4]), (138 + 42 * (i // 2 % 7), (165, 205)[i % 2])):
            ev("d", 320 - y, x)
            wait(80)
            ev("u", 320 - y, x)
            wait(150)


def drive(seconds):
    """GTA: Chinatown Wars at the wheel, one finger: the accelerator, let go to steer, and out of a wall backwards."""
    for i in range(int(seconds / 5)):
        for x, y, ms in ((441, 246, 1500), (113, 246, 450), (441, 246, 1500), (35, 246, 300), (441, 177, 900)):
            ev("d", 320 - y, x)
            wait(ms)
            ev("u", 320 - y, x)
            wait(50)


def still(seconds):
    ev("a", 0, 0)
    wait(1000 * seconds)


KEYS = [(16, 295), (48, 295), (80, 295), (112, 295), (144, 295), (176, 295), (208, 295), (240, 295), (272, 295), (304, 295)]
DIGITS = [(x, y) for y in (264, 325, 385) for x in (43, 119, 199)] + [(43, 264)]
scroll = (160, 420, 0, -6)
N = int(os.environ.get("SAMPLES", "20"))
PLAY = float(os.environ.get("PLAY", "20"))  # seconds of a heavy game: some of its programs come after 50
FLICKS = max(4, N * 3 // 5)
CASES = {
    "home": lambda: (segment("page drag", lambda: drags(N, 60, 200, 16, 0)),
                     segment("page swipes", lambda: flicks(FLICKS, 60, 200, 36, 0)),
                     segment("steady drag", lambda: zigzag(10, 60, 200, 5, 0))),
    "settings": lambda: (segment("row press", lambda: held(N, 160, 402)),
                         segment("list drag", lambda: drags(N, 160, 420, 0, -16)),
                         segment("flicks", lambda: flicks(FLICKS, 160, 420, 0, -36)),
                         segment("steady drag", lambda: zigzag(10, *scroll))),
    "calculator": lambda: segment("key taps", lambda: presses((DIGITS * 2)[:N])),
    "notes": lambda: segment("typing", lambda: presses((KEYS * 2)[:N], hold=120, gap=280)),
    "maps": lambda: (segment("map drag", lambda: drags(N, 160, 380, 0, -16)),
                     segment("steady drag", lambda: zigzag(10, *scroll))),
    "safari": lambda: (segment("page drag", lambda: drags(N, 160, 400, 0, -16)),
                       segment("flicks", lambda: flicks(FLICKS, 160, 400, 0, -36)),
                       segment("steady drag", lambda: zigzag(10, 160, 400, 0, -6))),
}
# Archived apps, saved by save-app.py. A game draws by itself: its rate is the figure, and tilt or taps only play it.
CASES |= {
    "cube": lambda: (segment("menu", lambda: still(5)), segment("game", cube_game)),
    "doodle": lambda: (segment("jumping", lambda: still(8)), segment("steered", lambda: tilts(12, 6))),
    "ibeer": lambda: (segment("at rest", lambda: still(5)), segment("rocked", lambda: tilts(20, 25))),
    "twitterfon": CASES["notes"],
    "tabs": lambda: (segment("open New Tweet", lambda: (ev("d", 297, 42), wait(100), ev("u", 297, 42), wait(1500))),
                     segment("typing", lambda: presses((KEYS * 2)[:N], hold=120, gap=280))),
    "videos": lambda: segment("movie", lambda: (ev("d", 160, 397), wait(100), ev("u", 160, 397), wait(30000))),
    "sketchbook": lambda: segment("strokes", lambda: strokes(6, 3)),
    "beatmaker": lambda: segment("pads", lambda: presses([(320 - y, x) for y in (280, 200, 120, 40) for x in (200, 280, 360, 440)] * 4, hold=60, gap=140)),
    "pvz": lambda: segment("lawn", lambda: planting(PLAY)),
    "gta": lambda: segment("driving", lambda: drive(PLAY)),
    "asphalt": lambda: segment("race", lambda: tilts(PLAY, 10, period=3, level=90)),
    "realracing": lambda: segment("race", lambda: tilts(PLAY, float(os.environ.get("TILT", "4")), period=3, level=90)),
    "rrhard": lambda: segment("race", steered),
    "taptap": lambda: segment("song", lambda: presses([(x, 440) for x in (60, 160, 260)] * 14, hold=100, gap=300)),
}
CASES_COLD = {"calculator": lambda: presses(DIGITS + DIGITS[:4]),
              "notes": lambda: presses((KEYS * 3)[:24], hold=120, gap=280)}
# contrib/it-gltest's scene, saved while the job sleeps before it draws; gl200 has 200 more draws a frame.
CASES["gl0"] = CASES["gl200"] = lambda: (segment("job start", lambda: (ev("m", 1, 1), wait(18000))),
                                         segment("animation", lambda: (ev("m", 1, 1), wait(10000))))
ARCHIVED = {"cube", "doodle", "ibeer", "taptap", "asphalt", "realracing", "gta", "pvz"}
if long and app in ARCHIVED:
    for _ in range(int(os.environ.get("ROUNDS", "6"))):
        CASES[app]()
        script.append(f"{round(now)}:s")
elif long:
    x, y, dx, dy = (60, 200, 5, 0) if app == "home" else (160, 400, 0, -6)
    for i in range(int(os.environ.get("ROUNDS", "9"))):
        segment(f"round {i + 1}", lambda: (zigzag(3, x, y, dx, dy), wait(300), flicks(4, x, y, 6 * dx, 6 * dy)))
else:
    if os.environ.get("COLD"):  # the first ten seconds after the restore, apart from what follows
        moves = {"home": (60, 200, 5, 0)}.get(app, scroll)
        segment("first 10 s", CASES_COLD.get(app, lambda: zigzag(10, *moves)))
    CASES[app]()
script.append(f"{round(now)}:q")

env = dict(os.environ, FROM=f"{prefix}-{app}", SPIKE_CONT="1", SPIKE_FRAMES=frames, SPIKE_SCRIPT=";".join(script))
extra = ["-incoming", f"file:{runs}/{prefix}-{app}/state.bin"]
if not rt:
    extra = ["-icount", "shift=0"] + extra
    env["SPIKE_SHIFT"] = str(shift)
load = os.getloadavg()[0]
subprocess.run([f"{here}/run.sh", name, "0", "--", *cmd, "--", *extra], env=env, stdout=subprocess.DEVNULL, check=True)

inputs, pictures, gl, tail = [], [], [], ""
for line in open(f"{runs}/{name}/stderr.log"):
    kind, _, rest = line.partition(" ")
    if kind in ("input", "frame"):
        f = dict(kv.split("=") for kv in rest.split())
        row = {k: float(f[k]) for k in ("t", "vt", "icount")} | {"at": float(f.get("at", 0)), "op": f.get("op")}
        row["key"] = f.get("hash") if frames == "hash" else f.get("swaps")
        (inputs if kind == "input" else pictures).append(row)
    elif line.startswith("[gles]") and " in " in line:
        slot, calls, _, into, _, out = line.replace("[gles]   slot", "").replace(":", "").split()
        gl.append((int(slot), int(calls), int(into), int(out)))
    elif line.startswith("refreshes"):
        tail = line.strip()
if not inputs:
    sys.exit(f"{name}: no input ran; see {runs}/{name}/stderr.log")
base = inputs[0]["at"] - 0.5
unique = [p for q, p in zip([{"key": None}] + pictures, pictures) if p["key"] != q["key"]]
# The picture before last, back after less than three refreshes of another: a flicker, and no new picture.
flickers = [c for a, b, c in zip(unique, unique[1:], unique[2:]) if a["key"] == c["key"] and c["vt"] - b["vt"] < 0.045]
unique = [p for p in unique if p not in flickers]


def quantiles(values):
    v = sorted(values)
    return [v[len(v) // 2], v[min(len(v) - 1, int(len(v) * 0.95))], v[-1]] if v else [0, 0, 0]


def at(vt, key):
    """`key` (t or icount) at guest time vt, interpolated between the recorded events."""
    a = [r for r in timeline if r["vt"] <= vt][-1:] or timeline[:1]
    b = [r for r in timeline if r["vt"] > vt][:1] or timeline[-1:]
    a, b = a[0], b[0]
    return a[key] + (b[key] - a[key]) * (vt - a["vt"]) / (b["vt"] - a["vt"]) if b["vt"] > a["vt"] else a[key]


timeline = sorted(inputs + pictures, key=lambda r: r["vt"])
due = {round((i["at"] - base) * 1000): i for i in inputs}
mode = "rt" if rt else f"shift{shift}"
out = open(f"{runs}/int-results.jsonl", "a")
for label, start, end in segments:
    v0, v1 = base + start / 1000, base + end / 1000
    inside = [p for p in unique if v0 <= p["vt"] <= v1]
    gaps = quantiles([1000 * (b["vt"] - a["vt"]) for a, b in zip(inside, inside[1:])])
    insns, wall = at(v1, "icount") - at(v0, "icount"), at(v1, "t") - at(v0, "t")
    row = {"name": name, "prefix": prefix, "case": case, "mode": mode, "frames": frames, "load": round(load, 1), "segment": label,
           "guest_s": round(v1 - v0, 2), "wall_s": round(wall, 2), "Minsn": None if rt else round(insns / 1e6, 1),
           "flickers": sum(v0 <= p["vt"] <= v1 for p in flickers), "unique": len(inside), "fps": round(len(inside) / (v1 - v0), 1), "gap_ms": [round(g, 1) for g in gaps]}
    if not rt:
        marks = [at(v0 + i, "icount") for i in range(int(v1 - v0) + 1)]
        row["worst_Minsn"] = round(max((b - a for a, b in zip(marks, marks[1:])), default=0) / 1e6, 1)
    print(f"{name} [{mode}] {label}: {row['guest_s']} guest s in {row['wall_s']} s; {row['unique']} unique frames, {row['fps']} fps,"
          f" gaps p50 {gaps[0]:.0f} p95 {gaps[1]:.0f} max {gaps[2]:.0f} ms" + (f"; FLICKERS {row['flickers']} times" if row["flickers"] else ""), end="")
    if not rt:
        print(f"; {insns / 1e6 / (v1 - v0):.0f} M insns per guest s, {row['worst_Minsn']:.0f} in the worst, {insns / 1e6 / max(1, len(inside)):.2f} M per frame", end="")
    print()
    for kind in ("down", "up", "drag"):
        times = [ms for ms, k in probes if k == kind and start <= ms < end]
        guest, host, missed, busy = [], [], 0, 0
        for n, ms in enumerate(times):
            i = due[ms]
            limit = i["at"] + 1.5
            before = [p for p in pictures if p["vt"] <= i["vt"]]
            lower = lambda p: p["key"].split(":")[-1]
            last = lower(before[-1]) if before else None
            hit = next((p for p in pictures if i["vt"] < p["vt"] <= limit and lower(p) != last), None) if frames == "hash" else \
                next((p for p in pictures if i["vt"] < p["vt"] <= limit), None)
            changes = [b["vt"] for a, b in zip(before, before[1:]) if frames != "hash" or lower(a) != lower(b)]
            if changes and i["at"] - changes[-1] < 0.15:
                busy += 1
            elif hit:
                guest.append(1000 * (hit["vt"] - i["at"]))
                host.append(1000 * (hit["t"] - i["t"] + (i["vt"] - i["at"] if rt else 0)))
            else:
                missed += 1
        if times:
            row[kind] = {"n": len(guest), "missed": missed, "busy": busy, "guest_ms": [round(q, 1) for q in quantiles(guest)],
                         "host_ms": [round(q, 1) for q in quantiles(host)]}
            print(f"    {kind}: n={len(guest)} missed={missed} busy={busy} guest p50/p95/max {row[kind]['guest_ms']} ms, host {row[kind]['host_ms']} ms")
    out.write(json.dumps(row) + "\n")
print(f"    {tail} load={load:.1f}")
memory, stat = [], ""
for line in open(f"{runs}/{name}/stderr.log"):
    if "refresh to canvas" in line:
        print("    " + line.strip())
    elif line.startswith("page: memory"):
        memory.append(line.split()[4])
    elif line.startswith("spike-stat"):
        stat = line
if memory:
    print(f"    page process MB every {os.environ.get('MEM_EVERY')} s: {' '.join(memory)}")
print("    " + stat.strip())
if gl:
    header = open(f"{here}/../../../include/hw/arm/guest-services/gles-names.h").read()
    names = {int(n): fn for fn, n in re.findall(r"^GLES_FN\((\w+),\s*\w+,\s*(\d+),", header, re.M)}
    names |= {4096: "PRESENT", 4097: "PRESENT_SURFACE", 4099: "BIND_SURFACE", 4104: "DRAWABLE_STORAGE", 4105: "BATCH"}
    presents = max(1, len(pictures))
    print(f"    GL over {len(pictures)} swaps: {sum(c for s, c, *_ in gl if s != 4105) / presents:.1f} calls a frame, "
          f"{sum(g[2] for g in gl) / presents / 1024:.0f} KB read from the guest, {sum(g[3] for g in gl) / presents / 1024:.0f} KB written back")
    for s, c, i, o in sorted(gl, key=lambda g: -(g[1] + g[2] / 100 + g[3] / 100))[:int(os.environ.get("GL_ROWS", "14"))]:
        print(f"      {names.get(s, s)}: {c / presents:.2f} calls, {i / presents / 1024:.1f} KB in, {o / presents / 1024:.1f} KB out a frame")
