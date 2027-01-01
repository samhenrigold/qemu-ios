#!/usr/bin/env python3
"""Resumes a saved run natively, drives it by touch and tilt, and saves where that leads as another run.
usage: save-app.py FROM NAME QEMU-BINARY STEP... [-- QEMU ARGS, e.g. -icount shift=0]
  FROM: a run with a state; or one without, or a base firmwarekit prepared (a path), which is booted: its first step is `lit`
  -> ~/Developer/ltm-scratch.noindex/wasm/run/NAME/{state.bin,screen.ppm,nand,nor-rw.bin}
A state saved with -icount needs it again; waits then go by the guest's clock, which a busy guest runs behind. Steps: tap:X:Y  hold:X:Y:SECONDS  drag:X:Y:X2:Y2[:SECONDS-HELD]  tilt:ROLL:PITCH
land (from here on X and Y are those of a landscape screen, 480x320, its Home button to the right)
pose:flat|upright  wait:SECONDS  lit (until the screen first lights after the boot logo: LUMA)  home  shot:LABEL (LABEL.ppm beside the state)  put:FILE:MODE:GUEST-PATH  fetch:GUEST-PATH:FILE
agent:OP (contrib/it-agent, its answer printed)  install:IPA
run:GUEST-PATH[:ARGUMENT...] (as root, its output printed)  mark:LABEL (the probe's last line: the instructions and guest time so far)
nosave (only look, keep no state)."""
import atexit, base64, json, os, shutil, signal, socket, subprocess, sys, time

start, name, binary = sys.argv[1:4]
base = start if start.startswith("/") else None
rest = sys.argv[4:]
split = rest.index("--") if "--" in rest else len(rest)
steps, extra = rest[:split], rest[split + 1:]
here = os.path.dirname(os.path.abspath(__file__))
runs = os.path.expanduser("~/Developer/ltm-scratch.noindex/wasm/run")
run, sock = f"{runs}/{name}", f"/tmp/wasmspike-{name}.qmp"
shutil.rmtree(run, ignore_errors=True)  # a previous run's stderr.log would read as resumed
source = {"BASE": base} if base else {"FROM": start}
cold = base or not os.path.exists(f"{runs}/{start}/state.bin")
proc = subprocess.Popen(
    [f"{here}/run.sh", name, "0", "--", binary, "--", *extra, *([] if cold else ["-incoming", f"file:{runs}/{start}/state.bin"]),
     "-qmp", f"unix:{sock},server=on,wait=off"], env=({"SPIKE_EVERY_MS": "100"} if "-icount" in extra else {}) | os.environ | source, start_new_session=True)
atexit.register(lambda: proc.poll() is None and os.killpg(proc.pid, signal.SIGTERM))  # a failed step leaves nothing running
signal.signal(signal.SIGTERM, lambda *_: sys.exit(1))  # nor does a time limit


def read(path):
    try:
        return open(path).read()
    except FileNotFoundError:
        return ""


deadline = time.time() + 30
while "luma=" not in read(f"{run}/stderr.log"):
    assert proc.poll() is None and time.time() < deadline, f"did not resume: see {run}/stderr.log"
    time.sleep(0.1)
s = socket.socket(socket.AF_UNIX)
s.connect(sock)
f = s.makefile("rw")
f.readline()


def qmp(cmd, **args):
    f.write(json.dumps({"execute": cmd, "arguments": args}) + "\n")
    f.flush()
    while True:
        r = json.loads(f.readline())
        assert "error" not in r, r
        if "return" in r:
            return r["return"]


qmp("qmp_capabilities")
if not cold:
    qmp("cont")  # not SPIKE_CONT, which would run it again after the stop below


landscape = False
board = json.load(open(open(f"{run}/base").read().strip() + "/device.lock.json"))["board"]
width, height = (1024, 768) if board == "k48ap" else (320, 480)


def lit(level="0.1", limit="240"):
    end = time.time() + float(limit)
    while not (seen := read(f"{run}/stderr.log").split("luma=")[1:]) or float(seen[-1].split()[0]) < float(level):
        assert proc.poll() is None and time.time() < end, f"never lit: see {run}"
        time.sleep(0.5)


def touch(x, y, down=None):
    if landscape:
        x, y = 320 - y, x
    events = [{"type": "abs", "data": {"axis": a, "value": int(v * 32767 / size)}} for a, v, size in (("x", x, width), ("y", y, height))]
    if down is not None:
        events.append({"type": "btn", "data": {"button": "left", "down": down}})
    qmp("input-send-event", events=events)


def hold(x, y, seconds):
    touch(x, y, True)
    wait(seconds)
    touch(x, y, False)


def drag(x, y, x2, y2, held=0):
    touch(x, y, True)
    for i in range(1, 21):
        time.sleep(0.03)
        touch(x + (x2 - x) * i / 20, y + (y2 - y) * i / 20)
    time.sleep(held)
    touch(x2, y2, False)


def tilt(roll, pitch):
    for axis, value in (("roll", roll), ("pitch", pitch)):
        qmp("qom-set", path="/machine", property=f"accel-{axis}", value=value)


def home():
    for down in (True, False):
        if board in ("n18ap", "n88ap"):     # their machine has no key for it
            qmp("qom-set", path="/machine", property="button-home", value=down)
            time.sleep(0.15)
            continue
        qmp("input-send-event", events=[{"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": k}}}
                                        for k in ("meta_l", "shift", "h")])
        time.sleep(0.15)


def shot(label):
    qmp("screendump", filename=f"{run}/{label}.ppm")


asked, replies = 0, {}


def answer(id, seconds):
    deadline = time.time() + seconds
    while id not in replies:
        assert time.time() < deadline, f"no answer to {id}: the agent is {qmp('qom-get', path='/machine', property='agent-status')}"
        if reply := qmp("qom-get", path="/machine", property="agent-result"):
            head, _, body = reply.partition("\n")
            replies[head.split()[0]] = (head, base64.b64decode(body))
        else:
            time.sleep(0.02)
    return replies.pop(id)


def agent(op, body=b""):
    global asked
    asked += 1
    qmp("qom-set", path="/machine", property="agent-request", value=f"{asked} {op}\n{base64.b64encode(body).decode()}")
    head, body = answer(f"{asked}", 70)
    assert head.split()[1] == "0", (op, head, body)
    return body


def put(path, mode, remote):
    data, part = open(path, "rb").read(), 32768
    for at in range(0, len(data) or 1, part):
        agent(f"putpart {at} {int(at + part >= len(data))} {mode} {remote}", data[at:at + part])


def install(ipa):
    """Through contrib/it-install, whose build IT_INSTALL names, as the page does it."""
    stream = f"{run}/app.stream"
    with open(stream, "wb") as out:
        subprocess.run(["node", f"{here}/ipa.mjs", ipa, str(json.load(open(f"{run}/device.json"))["cpu"])], stdout=out, check=True)
    put(os.environ["IT_INSTALL"], "755", "/var/tmp/it_install")
    agent("dlicon add 1")
    qmp("qom-set", path="/machine", property="agent-stream", value=stream)
    agent("spawn", b"/var/tmp/it_install\0001\0")
    begun = time.time()
    head, body = answer("stream", float(os.environ.get("INSTALL_SECS", 90)))
    print(f"{os.path.basename(ipa)}: {head}, {time.time() - begun:.2f} s, {body.decode()}")
    agent("dlicon cancel 1")
    os.remove(stream)


def show(answer):
    print(answer.decode(errors="replace"))


numbers = lambda a: [float(v) for v in a]
def fetch(remote, path):
    data, part = b"", 1 << 19
    while (got := agent(f"getrange {len(data)} {part} {remote}")):
        data += got
    open(path, "wb").write(data)


def turn():
    global landscape
    landscape = True


def wait(seconds):
    if "-icount" not in extra:
        return time.sleep(float(seconds))
    guest = lambda: float(read(f"{run}/stderr.log").split(" vt=")[-1].split()[0])
    end = guest() + float(seconds)
    while guest() < end:
        assert proc.poll() is None, f"stopped: see {run}/stderr.log"
        time.sleep(0.05)


OPS = {
    "tap": lambda x, y: hold(float(x), float(y), 0.1),
    "hold": lambda *a: hold(*numbers(a)),
    "drag": lambda *a: drag(*numbers(a)),
    "tilt": lambda *a: tilt(*numbers(a)),
    "pose": lambda pose: qmp("qom-set", path="/machine", property="accel-pose", value=pose),
    "wait": wait,
    "lit": lit,
    "home": home,
    "land": turn,
    "shot": shot,
    "put": put,
    "fetch": fetch,
    "install": install,
    "agent": lambda *op: show(agent(":".join(op))),
    "run": lambda *argv: show(agent("spawn", "".join(f"{a}\0" for a in argv).encode())),
    "mark": lambda label: print(label, [line for line in read(f"{run}/stderr.log").splitlines() if line.startswith(("spike t", "fpmix"))][-2:]),
    "nosave": lambda: None,
}
for step in steps:
    op, *args = step.split(":")
    OPS[op](*args)
if "nosave" not in steps:
    qmp("screendump", filename=f"{run}/screen.ppm")
    qmp("stop")
    qmp("migrate", uri=f"file:{run}/state.bin")
    while (status := qmp("query-migrate").get("status")) not in ("completed", "failed"):
        time.sleep(0.1)
    print(f"{name}: save {status}, {os.path.getsize(run + '/state.bin') / 1e6:.0f} MB")
qmp("quit")
proc.wait()
