#!/bin/bash
# contrib/it-siri/ace_server.py by a client of its own: a session is made, a spoken question gets its words, an
# answer and an end, a ping its pong, and a plain GET an answer that isn't ACE.
exec python3 - "$(dirname "$0")/../../contrib/it-siri/ace_server.py" <<'PY'
import plistlib, socket, struct, subprocess, sys, zlib

server = subprocess.Popen([sys.executable, sys.argv[1], "--port", "0", "--transcript", "Who are you"],
                          stderr=subprocess.PIPE, text=True)
try:
    port = int(server.stderr.readline().rsplit(":", 1)[1])
    s = socket.create_connection(("127.0.0.1", port), timeout=10)
    s.sendall(b"GET /ace HTTP/1.1\r\n\r\n")
    assert b"Content-Length: 0" in s.recv(999)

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
        obj = {"class": name, "group": "", "aceId": me, "properties": properties} | ({"refId": to} if to else {})
        body = plistlib.dumps(obj, fmt=plistlib.FMT_BINARY)
        send(struct.pack(">BI", 2, len(body)) + body)

    def packet():
        global buffer
        while len(buffer) < 5 or buffer[0] == 2 and len(buffer) < 5 + struct.unpack(">I", buffer[1:5])[0]:
            buffer += inflate.decompress(f.read1())
        kind, n = struct.unpack(">BI", buffer[:5])
        body, buffer = (buffer[5:5 + n], buffer[5 + n:]) if kind == 2 else (n, buffer[5:])
        return kind, plistlib.loads(body) if kind == 2 else body

    command("CreateAssistant", "A")
    created, loaded = packet()[1], packet()[1]
    assert created["class"] == "AssistantCreated" and created["properties"]["assistantId"]
    assert loaded["class"] == "AssistantLoaded" and loaded["refId"] == "A"
    send(struct.pack(">BI", 3, 7))
    assert packet() == (4, 7)
    command("StartSpeechRequest", "B", codec="Speex_WB_Quality8")
    command("SpeechPacket", "C", "B", packets=[bytes(99)] * 3)
    command("FinishSpeech", "D", "B")
    heard, view, done = (packet()[1] for _ in range(3))
    assert {heard["refId"], view["refId"], done["refId"]} == {"B"}
    phrase = heard["properties"]["recognition"]["properties"]["phrases"][0]["properties"]
    assert [t["properties"]["text"] for t in phrase["interpretations"][0]["properties"]["tokens"]] == "Who are you".split()
    assert "Siri" in view["properties"]["views"][0]["properties"]["speakableText"]
    assert done["class"] == "RequestCompleted"
finally:
    server.kill()
PY
