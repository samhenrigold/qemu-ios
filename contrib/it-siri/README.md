# Siri on the emulated iPhones and iPads

`ace_server.py` answers the guest's own Siri from the Mac: the iPhone 4S (iOS
5.0 to 9.3.6), the iPhone 5 (6.0 to 10.3.4), the iPad 3 (dictation on 5.1, Siri
from 6.0 to 9.3.6) and the iPad 4 (6.0 to 10.3.3). Devices before the iPhone 4S
never had Siri.
Apple's server is never contacted: the client's session with it starts with
authentication data a real iPhone makes, which nothing here has, makes or looks
for. The stock client doesn't need any for another server. Its own preferences
name the server and turn its authentication off, so no guest binary,
certificate or host name is changed.

    python3 ace_server.py --recognizer ./recognize      # or --transcript "What time is it"

    -netdev 'user,id=wifi0,guestfwd=tcp:10.0.2.102:80-cmd:/usr/bin/nc 127.0.0.1 4430'

The guest reaches the server at 10.0.2.102 on its user network, and nobody else
can: it listens on loopback. **Put `restrict=on` on that netdev while trying
preferences**: a guest whose server preference is missing or refused falls back
to Apple's. Names get "no such name" there at once, `ipv4only.arpa` on every
netdev (libslirp-restricted-dns.patch): iOS 9 on looks that one up, for NAT64,
before it connects to 10.0.2.102, and while it had no answer iOS 9.1 said it was
"having trouble with the connection".

`/var/mobile/Library/Preferences/` (mobile, 0600), the same two files for every
version:

| file | key | value | for |
|---|---|---|---|
| `com.apple.assistant.plist` | `Authentication Disabled` | true | all |
| | `Session Language` | `en-US` | all |
| | `Server Override` | `http://apple.com:@10.0.2.102` | 6.0 on |
| | `Active Account` | `it-siri` | 5.x |
| | `Accounts` | `{it-siri: {Hostname: http://10.0.2.102}}` | 5.x |
| `com.apple.assistant.support.plist` | `Assistant Enabled` | true (Settings > General > Siri) | all |
| | `Dictation Enabled` | true | the keyboard's microphone key |

`Hostname` counts on 5.x only: from 6 on it is for Apple's internal builds, and
other builds take `Server Override`, if it ends in `apple.com` or contains
`apple.com:` (`-[ADAccount _hostnameQAOverride]`, the same from 10A403 to
14G60). In the URL above that is the user name before the `@`, which nothing
looks up; the host is 10.0.2.102 and no name is resolved.

Write them before a boot. On a running device iOS 5 and 6 take them after
`launchctl stop com.apple.assistantd`; 7 on should be started again.

Then hold Home. The first hold after a boot may only open Siri, or say it isn't
connected until Wi-Fi has joined; tap its microphone. Voice Feedback speaks the
answer with the guest's own voice.

## What the versions send

The server goes by what comes, not by a version:

| | objects | speech | the end of a question |
|---|---|---|---|
| 5, 6 | `class`, `group`, `properties` | Speex, in property lists | the guest's |
| 7 | `$class`, `$group` and the properties beside them | Speex, in property lists | the guest's or the server's |
| 8 to 10 | as 7 | Opus, 20 ms a frame, in packets of type 7 | the server's: `EnableServerEndpointer` |

The server ends a question when a second of it brought the recognizer no new
words.

## What it hears

The guest records from the emulator's input voice (`-audio`; CoreAudio's input
is off unless asked for). `mic-file` plays a 16-bit PCM WAV file to it instead,
once, from the moment it is set:

    say -o q.aiff "What time is it?" && afconvert -f WAVE -d LEI16 q.aiff q.wav
    {"execute": "qom-set", "arguments": {"path": "/machine", "property": "mic-file", "value": "/path/q.wav"}}

Set it after Siri's chime. `recognize.swift` turns the guest's Speex or Opus to
text with macOS 26's on-device recognizer (it needs `ffmpeg` for them and the
installed US English model, and no permission). Without `--recognizer` every
question is `--transcript`. `--save` keeps each question's sound.

## Answers

`answer()` knows the time, the date, its name and hello, and otherwise says back
what it heard. Dictation gets its words only. `tests/it-siri/ace-server-test.sh` checks the protocol without a guest.
