#!/usr/bin/env python3
"""A local stand-in for Siri's server, for a guest whose own Siri points at it.

It speaks ACE, the protocol of iOS 5 to 10's assistantd: an HTTP-like header,
then one zlib stream each way, whose packets are a property list (type 2), a
ping (3, answered by 4) or, from iOS 8, speech (7). It binds to loopback only, never talks to Apple, and never
asks for, reads or keeps a token: the guest's Siri runs with its own
"Authentication Disabled" preference (README.md).

  ace_server.py [--port 4430] [--transcript TEXT] [--recognizer COMMAND]
                [--save DIR]
"""
import argparse
import datetime
import os
import plistlib
import re
import shlex
import socketserver
import struct
import subprocess
import sys
import tempfile
import uuid
import zlib
import zoneinfo

SYSTEM, SPEECH = "com.apple.ace.system", "com.apple.ace.speech"
ASSISTANT = "com.apple.ace.assistant"
MAGIC = b"\xaa\xcc\xee\x02"
MAX_PACKET = 8 << 20


def log(*words):
    print(*words, file=sys.stderr, flush=True)


def ace(group, name, **properties):
    return {"class": name, "group": group, "properties": properties}


def flat(obj):
    """An object as iOS 7 and later write it: $class and $group, with the properties beside them."""
    if isinstance(obj, list):
        return [flat(o) for o in obj]
    if not isinstance(obj, dict) or "properties" not in obj:
        return obj
    rest = {k: v for k, v in obj.items() if k not in ("class", "group", "properties")}
    return {"$class": obj["class"], "$group": obj["group"], **rest} | {k: flat(v) for k, v in obj["properties"].items()}


def binary_speech(body):
    """iOS 8's speech packet: the question's id, a sequence number, and the frames, each with its length."""
    at = 1 + body[0]
    to, packets = body[1:at].decode(), []
    count, at = struct.unpack(">H", body[at + 2:at + 4])[0], at + 4
    for _ in range(count):
        size = struct.unpack(">H", body[at:at + 2])[0]
        packets.append(body[at + 2:at + 2 + size])
        at += 2 + size
    return to, packets


def ogg_crc(page):
    crc = 0
    for byte in page:
        crc ^= byte << 24
        for _ in range(8):
            crc = (crc << 1 ^ (0x04C11DB7 if crc & 0x80000000 else 0)) & 0xFFFFFFFF
    return crc


def ogg_file(codec, packets):
    """The guest's bare Speex or Opus packets as an Ogg file, one a page, and its seconds."""
    vendor = struct.pack("<I", 7) + b"it-siri" + bytes(4)
    if "OPUS" in codec:
        seconds, clock = 0.02, 48000    # iOS 8 to 10: a 20 ms frame in each
        pages = [struct.pack("<8sBBHIhB", b"OpusHead", 1, 1, 0, 16000, 0, 0), b"OpusTags" + vendor, *packets]
    else:
        seconds, clock = 0.2, 8000 if "_NB_" in codec else 16000    # 10 frames of 20 ms in each
        pages = [struct.pack("<8s20s13i", b"Speex   ", b"1.2", 1, 80, clock, clock // 16000, 4,
                             1, -1, clock // 50, 1, 10, 0, 0, 0), vendor, *packets]
    out = b""
    for i, body in enumerate(pages):
        flags = 2 if i == 0 else 4 if i == len(pages) - 1 else 0
        lacing = b"\xff" * (len(body) // 255) + bytes([len(body) % 255])
        page = struct.pack("<4sBBqIIIB", b"OggS", 0, flags, round(max(0, i - 1) * seconds * clock),
                           1, i, 0, len(lacing)) + lacing + body
        out += page[:22] + struct.pack("<I", ogg_crc(page)) + page[26:]
    return out, len(packets) * seconds


def answer(text, zone):
    """shortcut: a few canned answers, enough to show the round trip; add a real source of answers when one is wanted."""
    now = datetime.datetime.now(zone)
    said = text.lower()
    if re.search(r"\btime\b", said):
        return f"It\u2019s {now:%-I:%M %p}."
    if re.search(r"\b(date|day|today)\b", said):
        return f"It\u2019s {now:%A}, {now:%B} {now.day}, {now.year}."
    if re.search(r"\byour name\b|\bwho are you\b", said):
        return "I\u2019m Siri, running on a server right here on your Mac."
    if re.search(r"\b(hello|hi|hey)\b", said):
        return "Hello!"
    return f"You said \u201c{text}\u201d. I don\u2019t know how to help with that yet."


class Speech:
    def __init__(self, codec, dictation):
        self.codec, self.dictation, self.packets = codec, dictation, []
        self.server_ends, self.checked, self.said = False, 0, ""

    def keep(self, options):
        ogg, seconds = ogg_file(self.codec, self.packets)
        log(f"speech: {self.codec}, {seconds:.1f} s")
        if options.save:
            with open(os.path.join(options.save, f"{datetime.datetime.now():%H%M%S}.ogg"), "wb") as f:
                f.write(ogg)

    def text(self, options):
        if not options.recognizer or not self.packets:
            return options.transcript
        with tempfile.NamedTemporaryFile(suffix=".ogg") as f:
            f.write(ogg_file(self.codec, self.packets)[0])
            f.flush()
            done = subprocess.run([*shlex.split(options.recognizer), f.name],
                                  capture_output=True, text=True, timeout=30)
        if done.returncode:
            log("recognizer failed:", done.stderr.strip()[-500:])
        return done.stdout.strip()

    def over(self, options):
        """Whether the question has ended, where the guest leaves that to the server: a second brought no new words."""
        seconds = ogg_file(self.codec, self.packets)[1]
        if not self.server_ends or seconds - self.checked < 1:
            return False
        before, self.checked, self.said = self.said, seconds, self.text(options)
        return self.said != "" and self.said == before


class Session(socketserver.StreamRequestHandler):
    def send_packet(self, kind, body):
        self.wfile.write(self.deflate.compress(kind + body) + self.deflate.flush(zlib.Z_SYNC_FLUSH))
        self.wfile.flush()

    def send(self, obj, to=None):
        obj["aceId"] = str(uuid.uuid4()).upper()
        if to:
            obj["refId"] = to
        log("->", obj["class"])
        body = plistlib.dumps(flat(obj) if self.flat else obj, fmt=plistlib.FMT_BINARY)
        self.send_packet(b"\x02" + struct.pack(">I", len(body)), body)

    def say(self, text, to):
        self.send(ace(ASSISTANT, "AddViews", dialogPhase="Completion", scrollToTop=False, temporary=False, views=[
            ace(ASSISTANT, "AssistantUtteranceView", dialogIdentifier="Misc#ident", text=text, speakableText=text)]), to)
        self.send(ace(SYSTEM, "RequestCompleted", callbacks=[]), to)

    def recognized(self, text, to):
        words = text.split()
        tokens = [ace(SPEECH, "Token", text=w, startTime=300 * i, endTime=300 * (i + 1), confidenceScore=1000,
                      removeSpaceBefore=False, removeSpaceAfter=False) for i, w in enumerate(words)]
        interpretation = ace(SPEECH, "Interpretation", tokens=tokens)
        phrase = ace(SPEECH, "Phrase", lowConfidence=False, interpretations=[interpretation])
        recognition = ace(SPEECH, "Recognition", phrases=[phrase])
        self.send(ace(SPEECH, "SpeechRecognized", sessionId=str(uuid.uuid4()), recognition=recognition), to)

    def heard(self, to):
        speech = self.speech.pop(to)
        speech.keep(self.server.options)
        text = speech.text(self.server.options)
        log("heard:", text)
        if text:
            self.recognized(text, to)
        if speech.dictation:
            return      # the keyboard's: its words are all it wants
        if text:
            self.say(answer(text, self.zone), to)
        else:
            self.say("Sorry, I didn\u2019t catch that.", to)

    def listen(self, to, packets):
        self.speech[to].packets += packets
        if self.speech[to].over(self.server.options):
            self.heard(to)

    def command(self, name, me, to, p):
        log("<-", name)
        if name == "CreateAssistant":
            self.send(ace(SYSTEM, "AssistantCreated", assistantId=str(uuid.uuid4()), speechId=str(uuid.uuid4())), me)
        if name in ("CreateAssistant", "LoadAssistant"):
            self.send(ace(SYSTEM, "AssistantLoaded", version="it-siri", requestSync=False, dataAnchor="removed"), me)
        elif name == "SetAssistantData":
            try:
                self.zone = zoneinfo.ZoneInfo(p.get("timeZoneId", ""))
            except (ValueError, OSError, zoneinfo.ZoneInfoNotFoundError):
                pass    # the Mac's
        elif name in ("StartSpeechRequest", "StartSpeechDictation"):
            self.speech[me] = Speech(p.get("codec", ""), name == "StartSpeechDictation")
        elif name == "SpeechPacket" and to in self.speech:
            self.listen(to, p.get("packets", []))
        elif name == "EnableServerEndpointer" and to in self.speech:
            self.speech[to].server_ends = True
        elif name == "FinishSpeech" and to in self.speech:
            self.heard(to)
        elif name == "StartRequest":
            self.say(answer(p.get("utterance", ""), self.zone), me)
        elif name in ("CancelRequest", "CancelSpeech"):
            if to in self.speech:
                self.speech.pop(to).keep(self.server.options)
            self.send(ace(SYSTEM, "CancelSucceeded"), me)
        elif name in ("GetSessionCertificate", "CreateSessionInfoRequest"):
            # Apple's own authentication: nothing here can or should answer it, and the guest goes on without.
            self.send(ace(SYSTEM, "CommandFailed", reason="not supported", errorCode=0, callbacks=[]), me)

    def handle(self):
        request = self.rfile.readline(4096)
        while self.rfile.readline(4096).strip():
            pass
        log("session:", request.decode("latin1").strip())
        if not request.startswith(b"ACE "):     # assistantd's plain GET, which it makes after a connection was lost
            self.wfile.write(b"HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")
            return
        self.wfile.write(b"HTTP/1.1 200 OK\r\nServer: it-siri\r\nConnection: close\r\n\r\n" + MAGIC)
        self.wfile.flush()
        self.deflate, inflate, buffer = zlib.compressobj(), zlib.decompressobj(), b""
        self.speech, self.zone, self.flat = {}, None, False
        if self.rfile.read(4) != MAGIC:
            log("not an ACE stream")
            return
        while data := self.rfile.read1(65536):
            while data:
                buffer += inflate.decompress(data, MAX_PACKET)
                data = inflate.unconsumed_tail
                while len(buffer) >= 5:
                    kind, size = struct.unpack(">BI", buffer[:5])
                    if kind not in (2, 7):
                        if kind == 3:
                            self.send_packet(b"\x04", buffer[1:5])
                        elif kind != 4:
                            log("packet of unknown kind", buffer[:16].hex())
                        buffer = buffer[5:]
                        continue
                    if size > MAX_PACKET:
                        log("packet too long")
                        return
                    if len(buffer) < 5 + size:
                        break
                    body, buffer = buffer[5:5 + size], buffer[5 + size:]
                    if kind == 7:
                        to, packets = binary_speech(body)
                        if to in self.speech:
                            self.listen(to, packets)
                        continue
                    obj = plistlib.loads(body)
                    self.flat = "$class" in obj
                    self.command(obj["$class"] if self.flat else obj.get("class", ""), obj.get("aceId"), obj.get("refId"),
                                 obj if self.flat else obj.get("properties", {}))
        log("session closed")


class Server(socketserver.ThreadingTCPServer):
    allow_reuse_address = daemon_threads = True


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--port", type=int, default=4430)
    p.add_argument("--transcript", default="What time is it", help="what was said, without a recognizer")
    p.add_argument("--recognizer", help="a command that takes an Ogg Speex or Opus file and prints what it says")
    p.add_argument("--save", help="a folder to keep each request's audio in")
    options = p.parse_args()
    with Server(("127.0.0.1", options.port), Session) as server:
        server.options = options
        log("listening on 127.0.0.1:%d" % server.server_address[1])
        server.serve_forever()


if __name__ == "__main__":
    main()
