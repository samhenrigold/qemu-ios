#!/bin/bash
# contrib/it-siri/ace_server.py by a client of its own, as iOS 5 and 6 write their objects and speech and as 7 and 8
# on do: a session is made, a spoken question gets its words, an answer and an end, in the client's own shape, a ping
# its pong, and a plain GET an answer that isn't ACE.
exec python3 - "$(dirname "$0")/../../contrib/it-siri/ace_server.py" <<'PY'
import glob, os, plistlib, socket, struct, subprocess, sys, tempfile, zlib

shapes = set()

def nested(obj):
    """An object in iOS 5's shape whichever it came in; a session must keep to one."""
    if isinstance(obj, list):
        return [nested(o) for o in obj]
    if isinstance(obj, dict):
        shapes.update(k for k in ("class", "$class") if k in obj)
        if "$class" in obj:
            own = ("$class", "$group", "aceId", "refId")
            return {k.strip("$"): obj[k] for k in own if k in obj} | {
                "properties": {k: nested(v) for k, v in obj.items() if k not in own}}
        return {k: nested(v) for k, v in obj.items()}
    return obj


def session(flat):
    s = socket.create_connection(("127.0.0.1", port), timeout=10)
    f = s.makefile("rb")
    s.sendall(b"ACE /ace HTTP/1.0\r\nHost: x\r\n\r\n\xaa\xcc\xee\x02")
    out, inflate, buffer = zlib.compressobj(), zlib.decompressobj(), b""
    assert b" 200 " in f.readline()
    while f.readline().strip():
        pass
    assert f.read(4) == b"\xaa\xcc\xee\x02"

    def send(raw):
        s.sendall(out.compress(raw) + out.flush(zlib.Z_SYNC_FLUSH))

    def command(name, me, to=None, **properties):
        obj = {"aceId": me} | ({"refId": to} if to else {})
        obj |= {"$class": name, "$group": "", **properties} if flat else {"class": name, "group": "", "properties": properties}
        body = plistlib.dumps(obj, fmt=plistlib.FMT_BINARY)
        send(struct.pack(">BI", 2, len(body)) + body)

    def speech(to, n, some):
        body = bytes([len(to)]) + to + struct.pack(">HH", n, len(some)) + b"".join(struct.pack(">H", len(x)) + x for x in some)
        send(struct.pack(">BI", 7, len(body)) + body)

    def packet():
        nonlocal buffer
        while len(buffer) < 5 or buffer[0] == 2 and len(buffer) < 5 + struct.unpack(">I", buffer[1:5])[0]:
            buffer += inflate.decompress(f.read1())
        kind, n = struct.unpack(">BI", buffer[:5])
        body, buffer = (buffer[5:5 + n], buffer[5 + n:]) if kind == 2 else (n, buffer[5:])
        return kind, nested(plistlib.loads(body)) if kind == 2 else body

    command("CreateAssistant", "A")
    created, loaded = packet()[1], packet()[1]
    assert created["class"] == "AssistantCreated" and created["properties"]["assistantId"]
    assert loaded["class"] == "AssistantLoaded" and loaded["refId"] == "A"
    send(struct.pack(">BI", 3, 7))
    assert packet() == (4, 7)
    command("StartSpeechRequest", "B", codec="OPUS_Mono_16000Hz" if flat else "Speex_WB_Quality8")
    frames = [b"first", b"second frame", b"third"]
    if flat:    # as iOS 8 sends it: two packets, of one frame and of two
        speech(b"B", 0, frames[:1])
        speech(b"B", 1, frames[1:])
    else:
        command("SpeechPacket", "C", "B", packets=frames)
    command("FinishSpeech", "D", "B")
    heard, view, done = (packet()[1] for _ in range(3))
    assert {heard["refId"], view["refId"], done["refId"]} == {"B"}
    phrase = heard["properties"]["recognition"]["properties"]["phrases"][0]["properties"]
    assert [t["properties"]["text"] for t in phrase["interpretations"][0]["properties"]["tokens"]] == "Who are you".split()
    assert "Siri" in view["properties"]["views"][0]["properties"]["speakableText"]
    assert done["class"] == "RequestCompleted"
    kept = max(glob.glob(folder + "/*.ogg"))
    ogg = open(kept, "rb").read()
    os.unlink(kept)
    assert ogg.count(b"OggS") == 5 and (b"OpusHead" if flat else b"Speex   ") in ogg
    assert [x in ogg for x in frames] == [True] * 3

    command("StartSpeechDictation", "H", codec="Speex_WB_Quality8")     # the keyboard's: words and no answer
    command("SpeechPacket", "I", "H", packets=frames)
    command("FinishSpeech", "J", "H")
    assert packet()[1]["class"] == "SpeechRecognized"
    send(struct.pack(">BI", 3, 8))
    assert packet() == (4, 8)
    os.unlink(glob.glob(folder + "/*.ogg")[0])

    if flat:    # and as iOS 9 ends it: the server hears that no more words came and answers; the client's end is late
        command("StartSpeechRequest", "E", codec="OPUS_Mono_16000Hz")
        command("EnableServerEndpointer", "F", "E")
        for n in range(2):
            send(struct.pack(">BI", 3, n))
            assert packet() == (4, n)       # not yet
            speech(b"E", n, frames[:1] * 50)
        assert [packet()[1]["class"] for _ in range(3)] == ["SpeechRecognized", "AddViews", "RequestCompleted"]
        os.unlink(glob.glob(folder + "/*.ogg")[0])
        command("FinishSpeech", "G", "E")
        send(struct.pack(">BI", 3, 9))
        assert packet() == (4, 9)

folder = tempfile.mkdtemp()
server = subprocess.Popen([sys.executable, sys.argv[1], "--port", "0", "--transcript", "Who are you", "--save", folder],
                          stderr=subprocess.PIPE, text=True)
try:
    port = int(server.stderr.readline().rsplit(":", 1)[1])
    s = socket.create_connection(("127.0.0.1", port), timeout=10)
    s.sendall(b"GET /ace HTTP/1.1\r\n\r\n")
    assert b"Content-Length: 0" in s.recv(999)

    for flat in False, True:
        shapes.clear()
        session(flat)
        assert shapes == {"$class" if flat else "class"}, shapes
finally:
    server.kill()
    os.rmdir(folder)
PY
