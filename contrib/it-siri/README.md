# Siri on the emulated iPhone 4S

`ace_server.py` answers the guest's own Siri (iOS 5.1.1 checked) from the Mac.
Apple's server for these versions is gone for our purposes: it wants
authentication data a real iPhone makes with Apple, which nothing here has,
makes or looks for. The stock client doesn't need it for another server. Its
`com.apple.assistant` preferences name the server and turn its authentication
off, so no guest binary, certificate or host name is changed.

    python3 ace_server.py --recognizer ./recognize      # or --transcript "What time is it"

    -netdev 'user,id=wifi0,guestfwd=tcp:10.0.2.102:80-cmd:/usr/bin/nc 127.0.0.1 4430'

The guest reaches the server at 10.0.2.102 on its user network, and nobody else
can: it listens on loopback.

`/var/mobile/Library/Preferences/` (mobile, 0600), before a boot or before
`launchctl stop com.apple.assistantd`:

| file | keys |
|---|---|
| `com.apple.assistant.plist` | `Authentication Disabled` true, `Active Account` `it-siri`, `Accounts` `{it-siri: {Hostname: http://10.0.2.102}}`, `Session Language` `en-US` |
| `com.apple.assistant.support.plist` | `Assistant Enabled` true (what Settings > General > Siri writes) |

Then hold Home. The first hold after a boot may only open Siri; tap its
microphone. Voice Feedback speaks the answer with the guest's own voice.

## What it hears

The guest records from the emulator's input voice (`-audio`; CoreAudio's input
is off unless asked for). `mic-file` plays a 16-bit PCM WAV file to it instead,
once, from the moment it is set:

    say -o q.aiff "What time is it?" && afconvert -f WAVE -d LEI16 q.aiff q.wav
    {"execute": "qom-set", "arguments": {"path": "/machine/i2s[0]", "property": "mic-file", "value": "/path/q.wav"}}

Set it after Siri's chime. `assistantd` sends Speex, 200 ms a packet;
`recognize.swift` turns it to text with macOS 26's on-device recognizer (it needs
`ffmpeg` for the Speex and the installed US English model, and no permission).
Without `--recognizer` every question is `--transcript`.

## Answers

`answer()` knows the time, the date, its name and hello, and otherwise says back
what it heard. `tests/it-siri/ace-server-test.sh` checks the protocol without a guest.
