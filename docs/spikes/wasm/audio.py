#!/usr/bin/env python3
"""Sound of the browser build against the native one. Nothing is played aloud: natively the wav backend, headless Chrome muted.
usage: audio.py save NAME FROM FILE LOOPS SECONDS RUN-SECONDS -- NATIVE-QEMU...
         resumes run FROM (saved with the guest package, as GL=1's are) natively, gives its guest FILE and it_play
         (IT_PLAY, built from it_play.c), starts `it_play FILE LOOPS SECONDS`, and saves the machine RUN-SECONDS later as run NAME.
       audio.py run NAME FROM SCRIPT -- QEMU-COMMAND...
         resumes run FROM as run NAME through SCRIPT: SPIKE_SCRIPT's input, or drag:SECONDS, a finger that never stops, or
         tap:X:Y:COUNT. In a page it records what the worklet played; either way fifo.pcm and fifo.trace are what the guest wrote
         and when. TRACE= leaves those out, AUDIO=none the sound. Prints the page's CPU time.
       audio.py compare WHAT REFERENCE [CHANNELS]
         finds REFERENCE's sound (.wav or raw .pcm, 44.1 kHz 16-bit) in WHAT and lists what differs, was dropped or repeated.
       audio.py latency NAME [SKIP-SECONDS]
         a page run's delay from the guest's write to the worklet's read and its dropouts, then what other leads (audio-worklet.mjs)
         would have made of the same writes.
       audio.py touches NAME      from each touch to the first loud sample the guest wrote and, in a page, the worklet played."""
import array, base64, json, os, socket, struct, subprocess, sys, time

here = os.path.dirname(os.path.abspath(__file__))
runs = os.path.expanduser("~/Developer/ltm-scratch.noindex/wasm/run")
RATE = 44100


class Qmp:
    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX)
        for _ in range(200):
            try:
                self.sock.connect(path)
                break
            except OSError:
                time.sleep(0.1)
        self.file = self.sock.makefile("rw")
        self.file.readline()
        self("qmp_capabilities")
        self.id = 0

    def __call__(self, command, **args):
        self.file.write(json.dumps({"execute": command, "arguments": args}) + "\n")
        self.file.flush()
        while True:
            reply = json.loads(self.file.readline())
            if "error" in reply:
                sys.exit(f"{command}: {reply['error']['desc']}")
            if "return" in reply:
                return reply["return"]

    def agent(self, op, body=b""):
        self.id += 1
        self("qom-set", path="/machine", property="agent-request", value=f"{self.id} {op}\n" + base64.b64encode(body).decode())
        for _ in range(300):
            reply = self("qom-get", path="/machine", property="agent-result")
            if reply:
                head, _, body = reply.partition("\n")
                if head.split()[1] != "0":
                    sys.exit(f"guest agent: {op}: {head} {base64.b64decode(body)}")
                return base64.b64decode(body)
            time.sleep(0.1)
        sys.exit(f"guest agent: no answer to {op}")


def save(name, source, sound, loops, delay, seconds, *command):
    path = f"/tmp/au-{os.getpid()}.qmp"
    proc = subprocess.Popen([f"{here}/run.sh", name, "0", "--", *command, "--", "-incoming", f"file:{runs}/{source}/state.bin",
                             "-qmp", f"unix:{path},server=on,wait=off"], env=dict(os.environ, FROM=source, SPIKE_CONT="1"))
    qmp = Qmp(path)
    while qmp("query-status")["status"] != "running":
        time.sleep(0.1)
    guest = "/var/tmp/" + os.path.basename(sound)
    for local, remote, mode in (os.environ["IT_PLAY"], "/var/tmp/it_play", "755"), (sound, guest, "644"):
        data = open(local, "rb").read()
        for at in range(0, len(data), 32768):
            part = data[at:at + 32768]
            qmp.agent(f"putpart {at} {int(at + len(part) == len(data))} {mode} {remote}", part)
    qmp.agent("spawn", b"\0".join(a.encode() for a in ("/var/tmp/it_play", guest, loops, delay)) + b"\0")
    time.sleep(float(seconds))
    print(qmp.agent("get /var/log/it_play.log").decode(), end="")
    qmp("stop")
    qmp("migrate", uri=f"file:{runs}/{name}/state.bin")
    while (state := qmp("query-migrate").get("status")) not in ("completed", "failed"):
        time.sleep(0.1)
    print(f"save {state}")
    qmp("quit")
    proc.wait()


def expand(script):
    op, *n = script.split(":")
    if op == "drag":
        moves = [f"{1000 + round(i * 1000 / 60)}:m:160:{420 - 6 * abs((i + 40) % 80 - 40)}" for i in range(1, int(n[0]) * 60)]
        return ";".join(["1000:d:160:420", *moves, f"{int(n[0]) * 1000 + 1100}:u:160:420", f"{int(n[0]) * 1000 + 2000}:q"])
    if op == "tap":
        x, y, count = n
        at = [3000 + i * 1507 for i in range(int(count))]
        return ";".join([f"{t}:d:{x}:{y};{t + 90}:u:{x}:{y}" for t in at] + [f"{at[-1] + 3000}:q"])
    return script


def cpu_seconds(root):
    """CPU time so far of the page's processes under `root`, by kind."""
    rows = [line.split(None, 3) for line in subprocess.run(["ps", "-axo", "pid=,ppid=,time=,command="], capture_output=True, text=True).stdout.splitlines()]
    family, total = {str(root)}, {}
    for pid, parent, spent, command in sorted(rows, key=lambda r: int(r[0])):
        if parent in family:
            family.add(pid)
            kind = command.partition("--type=")[2].split()[0:1]
            if kind:
                total[kind[0]] = total.get(kind[0], 0) + sum(float(p) * 60 ** i for i, p in enumerate(reversed(spent.split(":"))))
    return total


def run(name, source, script, *command):
    out = f"{runs}/{name}"
    env = dict(os.environ, FROM=source, SPIKE_CONT="1", SPIKE_FRAMES=os.environ.get("SPIKE_FRAMES", "flip"), SPIKE_SCRIPT=expand(script))
    if os.environ.get("TRACE", "1"):
        env |= {"IT_I2S_DUMP": f"{out}/fifo.pcm", "IT_I2S_TRACE": f"{out}/fifo.trace"}
    if "node" in os.path.basename(command[0]):
        env |= {"AUDIO": os.environ.get("AUDIO", "webaudio,timer-period=5000"), "SPIKE_AUDIO": "1"}
    else:
        env["AUDIO"] = f"wav,path={out}/audio.wav"
    print(f"load {os.getloadavg()[0]:.1f}")
    proc = subprocess.Popen([f"{here}/run.sh", name, "0", "--", *command, "--", "-incoming", f"file:{runs}/{source}/state.bin"], env=env)
    spent = {}
    while proc.poll() is None:
        spent = {k: max(v, spent.get(k, 0)) for k, v in (spent | cpu_seconds(proc.pid)).items()}
        time.sleep(1)
    print("page's CPU seconds: " + ", ".join(f"{k} {v:.1f}" for k, v in spent.items()))


def samples(path):
    data = open(path, "rb").read()
    if path.endswith(".wav"):
        data = data[data.index(b"data") + 8:]  # a wav backend that was not closed leaves its length 0
    return array.array("h", data[:len(data) // 4 * 4])


def compare(what, reference):
    got, want = samples(what), samples(reference)
    print(f"{what}: {len(got) / 2 / RATE:.2f} s, peak {max(map(abs, got), default=0)}; "
          f"{reference}: {len(want) / 2 / RATE:.2f} s, peak {max(map(abs, want), default=0)}")
    sound = [i for i, v in enumerate(want) if v]
    if not sound or not any(got):
        sys.exit("one of them is silent")
    first, last = sound[0] // 2 * 4, (sound[-1] // 2 + 1) * 4  # bytes
    g, w = got.tobytes(), want.tobytes()
    WINDOW = 256
    at, pos, exact, end, breaks = first, 0, 0, None, []
    while at < last:
        i = g.find(w[at:at + WINDOW], pos)
        while i % 2 and i > 0:
            i = g.find(w[at:at + WINDOW], i + 1)
        if i < 0 or not any(w[at:at + WINDOW]):
            at += WINDOW // 2
            continue
        start = end or (first, 0)
        while at - 2 >= start[0] and i - 2 >= start[1] and w[at - 2:at] == g[i - 2:i]:
            at, i = at - 2, i - 2
        n = 0
        while at + n < last and i + n < len(g) and g[i + n:i + n + 2] == w[at + n:at + n + 2]:
            n += 2
        if end:
            off = [abs(p - q) for p, q in zip(want[end[0] // 2:at // 2], got[end[1] // 2:i // 2])]
            breaks.append((end[1] / 4 / RATE, (at - end[0]) / 4, (i - end[1]) / 4, max(off, default=0)))
        else:
            print(f"the sound's {(at - first) / 4:.1f}th frame is the first identical one, at {i / 4:.1f}")
        exact += n
        end = at + n, i + n
        at, pos = end
    same_length = [b for b in breaks if b[1] == b[2]]
    print(f"{exact / 4:.0f} of {(last - first) / 4:.0f} frames identical and in order, {len(breaks) - len(same_length)} places dropped or repeated, "
          f"{len(same_length)} with other samples, by at most {max((b[3] for b in same_length), default=0)}")
    for where, lost, extra, _ in [b for b in breaks if b[1] != b[2]][:20]:
        print(f"  at {where:.3f} s: {lost:g} frames missing, {extra:g} others in their place")
    if exact < (last - first) / 2:
        near(got, want)


def near(got, want):
    """The same sound decoded by other arithmetic: its samples differ by a little."""
    loud = [next(i for i in range(0, len(s), 2) if abs(s[i]) + abs(s[i + 1]) > 1000) for s in (got, want)]
    start = loud[1] + RATE
    probe = want[start:start + 4096]
    shift = min(range(-4096, 4096, 2), key=lambda d: sum(abs(a - b) for a, b in zip(probe[::7], got[start + loud[0] - loud[1] + d:][:4096][::7]))) \
        + loud[0] - loud[1]
    a, b = want[max(0, -shift):], got[max(0, shift):]
    off = [abs(p - q) for p, q in zip(a, b)]
    print(f"at a shift of {shift / 2:.0f} frames: {sum(d > 0 for d in off)} of {len(off)} samples differ, at most by {max(off)}, "
          f"{sum(d > 2 for d in off)} by more than 2")


def trace(name):
    """The guest's writes: (frame number, virtual ns, host ms)."""
    rows, n = [], 0
    for virt, ms, _, size, _ in struct.iter_unpack("<qIIII", open(f"{runs}/{name}/fifo.trace", "rb").read()):
        rows.append((n, virt, ms))
        n += size / 4
    return rows, n


def quantiles(values):
    v = sorted(values)
    return "p50 {:.0f} p95 {:.0f} p99 {:.0f} max {:.0f}".format(*(v[min(len(v) - 1, int(len(v) * q))] for q in (0.5, 0.95, 0.99, 1))) if v else "none"


def replay(blocks, lead, most):
    """The worklet's Ring (audio-worklet.mjs) over the writes a run recorded."""
    lead, most, read, on = lead * RATE / 1000, most * RATE / 1000, blocks[0][1], False
    dropouts, skipped, waits = 0, 0, []
    for _, after, n, level, _, _, ending in blocks:
        written = after + level - n
        level = written - read
        if level > most:
            skipped, read, level = skipped + level - lead, written - lead, lead
        on = on or level >= lead or (ending and level > 0)
        n = min(level, 128) if on else 0
        if n:
            waits.append(level * 1000 / RATE)
        if on and n < 128:
            on, dropouts = False, dropouts + (not ending)
        read += n
    return dropouts, skipped * 1000 / RATE, waits


def latency(name, skip=0):
    blocks = json.load(open(f"{runs}/{name}/audio.json"))[round(float(skip) * RATE / 128):]
    written = [b[1] + b[3] - b[2] for b in blocks]
    blocks = blocks[:written.index(written[-1])]  # the rest is the emulator's end
    print(f"{len(blocks) * 128 / RATE:.1f} s recorded, {blocks[-1][4] - blocks[0][4]} dropouts, {(blocks[-1][5] - blocks[0][5]) / RATE * 1000:.0f} ms skipped, "
          f"wait in the ring {quantiles([b[3] * 1000 / RATE for b in blocks if b[2]])} ms")
    if os.path.exists(f"{runs}/{name}/fifo.trace"):
        rows, _ = trace(name)
        delays, i = [], 0
        for at, read, n, *_ in blocks:
            frame = read - n
            while i + 1 < len(rows) and rows[i + 1][0] <= frame:
                i += 1
            if n and rows[i][0] <= frame:
                delays.append((at - rows[max(i, 1)][2]) % 2**32)
        print(f"guest's write to the worklet's read {quantiles(delays)} ms, of {len(delays)} blocks")
    for lead in (10, 15, 20, 25, 30, 40, 50, 60, 80):
        dropouts, skipped, waits = replay(blocks, lead, lead + 45)
        print(f"  lead {lead}: {dropouts} dropouts, {skipped:.0f} ms skipped, wait {quantiles(waits)} ms")


def touches(name):
    touched = [dict(f.split("=") for f in line.split()[1:]) for line in open(f"{runs}/{name}/stderr.log") if line.startswith("input op=")]
    touched = [float(t["vt"]) * 1e9 for t in touched if t["op"] in ("d", "u", "hd", "ld")]
    wrote, (rows, _) = samples(f"{runs}/{name}/fifo.pcm"), trace(name)
    base, LOUD = rows[1][0], 100
    loud = [i // 2 for i, v in enumerate(wrote) if abs(v) > LOUD]
    starts = [b for a, b in zip([-RATE] + loud, loud) if b - a > RATE // 10]
    written, i = [], 0
    for frame in starts:
        while i + 1 < len(rows) and rows[i + 1][0] <= frame + base:
            i += 1
        written.append((frame + base, rows[i][1], rows[i][2]))
    blocks = json.load(open(f"{runs}/{name}/audio.json")) if os.path.exists(f"{runs}/{name}/audio.json") else []
    guest, heard = [], []
    for frame, virt, ms in written:
        before = [t for t in touched if t < virt]
        if not before:
            continue
        guest.append((virt - before[-1]) / 1e6)
        block = next((b for b in blocks if b[2] and b[1] - b[2] <= frame < b[1]), None)
        if block:
            heard.append(guest[-1] + (block[0] - ms) % 2**32)
    print(f"{len(touched)} touches and releases, {len(written)} sounds; to the guest's write {quantiles(guest)} ms"
          + (f", to the worklet's read {quantiles(heard)} ms" if blocks else ""))


if __name__ == "__main__":
    {"save": save, "run": run, "compare": compare, "latency": latency, "touches": touches}[sys.argv[1]](*(a for a in sys.argv[2:] if a != "--"))
