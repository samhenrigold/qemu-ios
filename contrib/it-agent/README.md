# Local guest agent

`it_agent` replaces `it_pbd`, retaining its explicit-UTI clipboard implementation.
It serves bounded host RPCs through the existing cp15 tunnel. It has no socket
listener. Build with `ARMV6_SDK=/path/to/iPhoneOS3.1.3.sdk bash build.sh`.

Install `/usr/local/bin/it_agent` (root:wheel 0755) and the launch job in
`/System/Library/LaunchDaemons` (root:wheel 0644). Remove/unload the old
`com.qemu.it-pbd` job so two clipboard daemons never compete. The bake script
performs the file changes; its documented ownership step is required.

iOS 8 and later also need `ProcessType = Interactive` on this command-service
job. The default background policy throttles the daemon and its children to
priority 4, delaying RPCs and helper execution. Native qualification of the
Interactive job shows priority 31 and subsecond polling. FirmwareKit's
`SideloadTools.install` applies this setting for iOS 8+, including the cached
launchd definition; older guest job definitions retain their existing policy.

Requests are `id operation arguments\n<binary body>` on the guest wire, with a
base64 body in QOM's `agent-request` string. `agent-result` returns
`id status\n<base64 body>`. `agent-cancel` accepts an id. `agent-status` is
absent/alive/stale.

`ping` answers `it_agent v7\nops <space-separated op list>\n` (v6 the same ops, its token not kept (Who may call); v5 also without the state report below,
v4 also without `statusbarget`, v3 also without `cadebug` and `statusbar`, v2 also without `putpart`); a v1 agent answers only `it_agent v1\n` and returns -ENOSYS (-78) for
every op it lacks, so a host detects capabilities from the ping reply. Statuses are 0, a child's exit status,
or a negative errno.

### State report

From v6 the agent tells the host what the guest is doing instead of waiting to be asked: every poll
(QC_AG_POLL, four times a second) carries its report in the call's window, at most 1 KiB of `key value`
lines. The host keeps the latest (`ipod_agent_report`, the app's `qemu_ios_agent_report`), hands it to a
reader once per change, and drops it when the session that sent it ends (the guest resets, another agent
claims the channel, a dispatched request is cancelled, or the agent is silent for its lease), so an old
report is never read as the guest's state now. Sending it whole each time needs no acknowledgement and
refills a host that lost it (a snapshot restored). A host from before v6 ignores the window.

| line | meaning |
|---|---|
| `agent 6` | always first |
| `springboard PID` | the SpringBoard that answered, by its process ID, so a respring's is another (`1` if it answered and the process list didn't name it); `0` when none is up. Absent until the first sample |
| `stalled 1` | SpringBoard has held the sampler's question for 2 s or more (it is starting, restarting or hung): the lines after it are what it last answered |
| `locked 0\|1`, `passcode 0\|1` | `SBGetScreenLockStatus` |
| `front BUNDLE-ID`, `name LOCALIZED NAME` | `SBSCopyFrontmostApplicationDisplayIdentifier` and its name, asked once per app; absent on the Home or lock screen |
| `uidegrees D` | the interface's orientation in SpringBoard's degrees (0, 90, 180, -90), as the `orientation` op answers it: `SBGetUIOrientation`, 3.1.3 |
| `interface N` | the same as a UIInterfaceOrientation (1 to 4): `SBGetInterfaceOrientation`, which 3.2 to 7.1.2 export in its place and the stock lockdown relay's getInterfaceOrientation answers from. A firmware has one of the two lines or neither |

The lines after `springboard` are there only while it is not 0. A reader skips keys it doesn't know and
checks every value: the guest wrote them.

A thread of its own (agent-report.h) asks SpringBoard, each call picked by its exported name: the stock
SpringBoardServices stubs wait without a timeout, and a SpringBoard that is slow to answer must not hold
up the poll that keeps the lease. `frontmost`, `lockstatus` and `orientation` stay as ops for hosts that
ask; a host that reads the report need not send them.

Which SpringBoard answered is looked up in the process list (`sysctl`, by command name), and only when it
may be another: none was up before, or the answer took half a second or more. The Mach port is no guide.
Where launchd keeps SpringBoard's service port across its death, a question asked during a respring waits
for the next SpringBoard and is answered as though nothing happened.

| op | args | body | reply | notes |
|---|---|---|---|---|
| ping | | | version + op list | |
| spawn | | argv as NUL-terminated strings, argv[0] absolute | child's stdout+stderr, status = exit status (128+signal) | no shell; stdin is empty. v2 |
| sync | | | | sync(2). v2 |
| put | `path mode` (octal, last word) | file bytes | | mkstemp beside path, fchmod, fsync, rename (atomic); root-owned |
| putpart | `offset final mode path` | file bytes from offset | | a put over one request: chunks append to `path.it-agent-part` in order (offset 0 starts it, else it must equal the part's size, or -EINVAL); `final` 1 fchmods, fsyncs and renames it over path (atomic). Any failure discards the part. v3 |
| get | `path` | | file bytes | regular files up to 1 MiB, no symlinks; -ENOENT if absent |
| getrange | `offset length path` | | bytes | |
| chown | `uid gid path` | | | lchown(2); run after put for mobile-owned files. v2 |
| unlink | `path` | | | unlink(2); -ENOENT if absent. v2 |
| settime | `epoch` | | | |
| launch | `bundle-id` | | | stock SBSLaunchApplicationWithIdentifier, or 2.x SBLaunchApplication |
| frontmost | | | `bundle-id\nlocalized name\n` | `com.apple.springboard\nLock Screen\n` when locked |
| lockstatus | | | `locked=0/1 passcode=0/1\n` | |
| orientation | | | `0/90/180/-90\n` | 7E18 ABI only, else -ENOSYS |
| dlicon | `add <unique-id> [<bundle-id>]` or `cancel <unique-id>` | | | install placeholder (sbdlicon's SBS calls); -EAGAIN when SpringBoard declines. v2 |
| halt | | | | reboot2(halt); await the PMU shutdown on the host |
| cadebug | `mask value` | | flags now, `0x…\n` | Core Animation's debug colors: QuartzCore's `CARenderServerSetDebugFlags(0, mask, value)` (the render server's flags become `flags & ~mask \| value & mask`; 0x4 blended layers, 0x2 copied images, 0x4000 misaligned, 0x20000 offscreen, 0x1 flash updates, 3.1.3 to 7.1.2). v4 |
| statusbar | | UIKit's status bar override data, laid out by the host for the firmware | | `+[UIStatusBarServer postStatusBarOverrideData:]` (4.2 to 7.1.2); SpringBoard takes it only from a process with `com.apple.UIKit.status-bar-override-allow` (`it_agent-entitlements.xml`). Each post replaces the last; zeros clear it. v4 |
| statusbarget | `override SIZE` or `data SIZE` | | SIZE bytes (at most 4096) | what SpringBoard's status bar server holds: `+[UIStatusBarServer getStatusBarOverrideData]`, the overrides last posted (zeros once SpringBoard restarts), or `getStatusBarData`, the data it publishes with them merged in (4.2 to 7.1.2). v5 |
| type, backspace, uidump | | UTF-8 text (type) | | routed to it_typein in the foreground app; -EIO at once where no it_typein has polled the host in the last 2 s, another process names the app's pid, or the board's packages carry none (armv7), not the routed request's 5 s deadline (Who may call) |
| exec | shell command | stdin | stdout+stderr | **deprecated**: needs `/bin/sh`, which a no-shell image lacks; kept only for old hosts |

`kill` (v1) is gone: it shelled out to `killall`. Restart a daemon or SpringBoard
with `spawn /bin/launchctl stop <label>` (KeepAlive relaunches it). Upgrade the
agent itself with `put /usr/local/bin/it_agent 755` then `spawn /bin/launchctl
stop com.qemu.it-agent`: the reply is -ECONNRESET and the new binary claims the
channel about 11 s later.
Commands use a fixed guest PATH and C locale. Output is capped at 1 MiB,
requests at 256 KiB, chunks at 1024 bytes, and outstanding requests at 16.
Files of any size still move: `itqmp.agent` sends a put over one request as
`putpart` chunks (raising a clear error on a v2 agent, whose limit it would exceed)
and reads a get the agent refuses with -EFBIG back by `getrange`. The QOM setter
reports an over-limit request as such, not as a queue error.
Execution runs in a child process group with a roughly 60-second tick budget.
The daemon keeps polling during child execution. Clipboard IPC runs in a separate
`--clipboard-worker` instance of the same executable, supervised by the daemon.
A blocked pasteboard server cannot block RPC polling or command-child reaping.
The worker inherits the launchd process group; no second launch job is needed.

Keep QMP local and never expose this root command channel over the guest
network. An interrupted dispatched request returns `-ECONNRESET`, never automatic
replay. Host cancellation revokes the old session; its next poll kills the child
group. Cancellation cannot undo an already executed command. Reset clears
transient requests/results.

### Who may call

The cp15 trap is open to every guest process (PL0), so the host decides by what a
caller holds or is (`hw/arm/ipod-agent.c`, `ipod_agent_allows`;
`tests/slice/ipod-agent-auth.c`):

- **The session.** v7 claims with `QC_AG_HELLO` offset 1 and keeps the token it
  is given for the boot in `/var/run/com.qemu.it-agent.token` (root's, 0600,
  read back only if it still is). Once it has, a lease's silence no longer frees
  the channel: only that token claims again, so a restarted or upgraded daemon
  resumes at once, and no other process can take the session, its requests or
  its state report. The token is saved with snapshots. A guest reset ends it; the
  next boot's agent claims afresh. Before v7 claims (each boot, until it_boot has
  loaded it) and with an older agent, a ten-second missed heartbeat lets any
  process claim, as before.
- **The pasteboard** (`QC_PB_*`): after a v7 claim, only a caller presenting the
  token in the args' token field (the clipboard worker reads the file).
- **An app being installed** (`QC_AG_STREAM_*`, the iPod 2G): only a caller presenting the token, and only for the
  stream it was started for (`../it-install`, which the agent spawns as root and which reads the file).
- **The host's keys** (`QC_POLL_INPUT`, `QC_PEEK_INPUT`, the iPod 2G): after a v7
  claim, only the address space whose it_typein polls for the app the agent's
  poll names as in front (`QC_AG_POLL`'s offset; 0, SpringBoard, at Home and
  behind the lock screen).
- **Typing and uidump routes** (`QC_UI_*`): a route goes only to the address space
  (TTBR0, which XNU switches per process) whose it_typein polls for the process
  ID the agent named, and only while it alone does: a second address space naming
  that ID makes it unroutable to both for two seconds, and nobody else sees,
  answers or finishes the route. An app launched a moment ago (it_typein starts
  polling 2 s in) gets its route bound to the first address space that polls for
  its pid: the one window an impostor still has, and on the iPod 2G no
  third-party app runs alongside it. This holds for older packages too. Boards with
  no it_typein in their packages (every armv7 board) refuse the `QC_UI_*` ops.
- **A focused field and web links** (`QC_UI_POLL`'s length, `QC_UI_LINK`): taken only from the app in front, as
  above. it_typein says with each poll whether a keyboard has a field, and offers the host an `openURL:` of http or
  https. Only a host that asks for links (`ipod_agent_take_link`, the browser page) gets them; elsewhere the call is
  refused and Safari opens as always. The host checks scheme, length and characters.
- **Everyone**: the GL path (`QC_GLES*`) and guest-package delivery (`QC_PKG_*`;
  it_boot is baked and never upgraded), so any process can still forge it_boot's
  report.

Command service starts immediately; the clipboard worker waits 40 seconds for
UIKit readiness. The launch job uses an absolute executable path so the daemon
can re-exec that worker. A worker that exits is retried after five seconds. The agent corrects the guest wall clock when drift exceeds two seconds. It touches receive-buffer pages before host
copies, because debug memory writes cannot fault in iOS demand-zero pages.

Tests: `tests/slice/ipod-agent-proto.c` and `ipod-agent-ops.c` exercise production C under
ASan/UBSan. `test_agent_guest.py` (retired; see git history at 5508b504b8) booted a fresh native overlay and verified binary
transfers, shell-free spawn/sync/chown/unlink/dlicon, clock correction and SpringBoard operations.
`it_typein.dylib` is inherited by SpringBoard-spawned UIKit apps. It receives
`type` (UTF-8 body), `backspace`, and `uidump` requests routed by the daemon to the
actual foreground PID. A separate per-request cookie and five-second deadline
reject stale UI replies. UI clients use the same bounded transfer code and run
all UIKit operations on the main run loop. There is no signal-handler override
or cross-process UIKit access. Bulk text uses the focused delegate's insertText:
method; physical keys use UIKeyboardImpl's one-key path. A non-consuming key
check avoids polling SpringBoardServices while idle.

Native acceptance covered Notes and an installed Harness UITextField
(the retired `test_agent_guest.py --typing`). Snapshot-load rekeying and
existing-device rollout are covered by native acceptance and the app’s idempotent
media upgrade. SBS focus queries run on a worker thread: synchronous queries on
SpringBoard’s own main thread deadlock its service. UIKit mutations stay on the
main run loop. SpringBoard uses route target zero for Spotlight and lock-screen
inspection; locked input is rejected and unfocused physical keys are discarded.

### Orientation polling

Light Touch uses the native `orientation` request after media preparation, so
current images do not need a persistent SSH/iproxy/itorient session. It reports
SpringBoard's frontmost-app orientation, not accelerometer posture. The original
7E18 `SBGetUIOrientation` stub has no timeout; this operation checks its first
8 bytes, uses its verified request ID `0x1e8496` and 40-byte reply, and bounds
send/receive waits to 250 ms each. A private reply port is destroyed on every
path, including timeout. Other firmware stubs fail with ENOSYS rather than
assuming this ABI. The host retries without changing orientation on failure.

`tests/slice/ipod-agent-orientation.c` is the bounded ABI check; the retired
`test_agent_guest.py --orientation` exercised a
landscape Harness, Home, a stopped SpringBoard and respring on disposable media.

The exported armv6 helpers use the existing legacy linker mode: classic dyld
metadata, the reserved r9 thread pointer and old-libSystem startup. The iPad's
armv7 build remains separate. `it_typein.dylib` is ad-hoc signed in the build
recipe: 2.x and 3.0 kill SpringBoard when its injected executable page is
unsigned, even though later kernels accept the configured enforcement flags.
See [legacy helper qualification](../../docs/research/legacy-helper-abi.md) for
actual firmware tests and the unqualified operations.
