# Spike: n72ap-7E18 (iPod touch 2G, iPhone OS 3.1.3) in a browser through WebAssembly

Date: 2026-10-13. Host: this Mac (M4 Max, 16 cores, macOS 27). qemu-ios 6d16ef4f3f (QEMU 11.0.3 plus upstream
merges through 2026-08-04). Spike branch `wasm-spike` in the worktree ~/Developer/qemu-ios-wasm-spike, commit
e67073595d (not pushed). Patch: [wasm-spike.diff](wasm-spike.diff). Scripts: [wasm-spike/](wasm-spike/).

## Answer

**It runs, but too slowly to use: no-go on the TCI path.** The wasm build boots 3.1.3 to the lock screen under Node
and in Chrome. It also resumes a state saved by the native build and shows Home in a Chrome canvas
(wasm-spike/browser-home.png) about 1 s after the page loads. But it runs about 21-23 guest MIPS. Native TCG runs
about 570, so wasm is about 25x slower, and that is about 4% of the real device's speed. A cold boot takes 5 minutes
instead of 13 s. Native scrolling at about 22 fps would drop below 1 fps.

## Numbers

Guest MIPS was measured as instructions per wall second, with `-icount shift=0,sleep=off` on all four builds. The
stretch measured is the boot's 1e9 to 5e9 instructions, which is CPU-bound because sleep=off skips idle time. "Lit"
means the screen's mean luma first passed 0.1, which happens at the lock screen. All runs started from the same
fresh overlay of the gate base ~/Developer/qemu-ios-files/m68/ltm-1x/n72-7E18. They were headless and silent
(`-audio none`). Load average was 3-25 during the runs.

| build | guest MIPS | boot to lit (icount run) | boot to lit (plain run) |
|---|---|---|---|
| native TCG (same device set as wasm) | 571 | 13 s | 13-14 s |
| native TCI | 87 | 78 s | - |
| wasm TCI, Node 26 | 18 / 21 (two runs) | 356 s / 327 s | - |
| wasm TCI, headless Chrome 155 | 23 | 278 s | - |

Interpreting TCI in wasm costs about 4x more than interpreting it natively. TCI itself costs 6.5x against TCG.

Resume used a state saved natively at Home and loaded with `-incoming file:`:

| | native | wasm, Node | wasm, Chrome |
|---|---|---|---|
| save (QMP `stop` + `migrate file:`) | 0.4-0.7 s, 104 MB (44 MB gzip -1) | - | - |
| process start to resumed Home on screen | under 1 s | under 1.5 s | page load to module ready 0.87 s, Home drawn at the first 1 s probe tick |

Sizes:
- qemu-system-arm.wasm: 58.1 MB (16.0 MB gzip -9, 11.6 MB brotli -9). The JS glue is 0.44 MB.
- The native binary for comparison is 33 MB.
- The NAND base is 869 MB in 111,294 page files.
- A cold boot to the lock screen reads 16,251 existing pages, 70 MB with the boot files. A resumed Home session
  read 113 pages in 40 s.
- The resumed browser session's manifest was 459 files, 108 MB, most of it the state.

## What it took (steps; each disable is a configure flag or a few lines)

1. Install the toolchain: `brew install emscripten` (6.0.12). Docker has no daemon here, so the upstream
   dockerfile (tests/docker/dockerfiles/emsdk-wasm64-cross.docker) was followed by hand.
2. `wasm-spike/deps.sh` builds zlib, libffi, pixman, glib 2.84 (with its pcre2 fallback) and OpenSSL 3.5's
   libcrypto (no-asm, linux-generic64) for wasm64 into ~/Developer/wasm-spike-deps/target. One trap: zlib's
   configure picks Apple's libtool on macOS, so it needs `AR=emar ARFLAGS=rcs`.
3. `wasm-spike/build-wasm.sh SRC`: `--cpu=wasm64 --static --enable-tcg-interpreter --target-list=arm-softmmu`
   with `--disable-tools/docs/slirp/sdl/cocoa/coreaudio/capstone/fuse`. These flags are also needed:
   - `--cross-prefix=em --cc=emcc --cxx=em++`
   - `PKG_CONFIG_LIBDIR` set to the deps' pkgconfig, otherwise Homebrew's curl and zstd leak in
   - `EMSDK_PYTHON`, because ninja runs emar by path with Xcode's Python 3.9
   - after configure, a build.ninja edit adding `ENV` to EXPORTED_RUNTIME_METHODS and `-lnodefs.js`, so the
     Node runner can pass environment variables and mount /Users

   Upstream's emscripten section adds `-sPROXY_TO_PTHREAD -sASYNCIFY -sTOTAL_MEMORY=2GB`, so the page must be
   cross-origin isolated (COOP/COEP).
4. Source patches (the diff, +26/-17 lines plus the probe):
   - **EMSCRIPTEN macro**: Emscripten 6 defines only `__EMSCRIPTEN__`, but QEMU 11.0 tests `EMSCRIPTEN`. Fixed in
     configure (host detection) and in a three-line alias in osdep.h.
   - **GLES bridge**: `--disable-opengl` now drops gles-host.c on macOS too, as on a host without GL. This was
     needed for state compatibility, because gles-host registers a vmstate section that the wasm build (which uses
     the stub) doesn't have.
   - **libcrypto link order**: libcrypto comes from pkg-config in hw/arm/meson.build. wasm-ld needs it after the
     objects; native builds keep `-lcrypto`.
   - **OpenSSL**: no change to the AES and PKE models. At runtime the boot needs both: iBoot really verifies every
     img3 (RSA through PKE, with forge-sigcheck off) and decrypts with AES. So libcrypto was built for wasm rather
     than stubbed. It is a 6.6 MB archive, and the static link keeps only what the two models call. Swapping AES to QEMU's crypto/aes.h
     would also need a CBC loop, and PKE would need a bignum library: not worth it.
   - **FFmpeg (IT_HAVE_AVCODEC)**: without it, ipod_touch_amc.c didn't compile (`amc_local` sat inside the avcodec
     block), its realize failed ("AMC decoding requires a build with libavcodec support"), and its post_load
     refused a decode-mode state. Now it warns, and decoded audio is silent. FFmpeg also adds h264 vmstate fields,
     so the native comparison build is configured without it (`build-native.sh` filters libav*.pc out of
     pkg-config). VideoToolbox code is already `__APPLE__`-only.
   - **slirp**: disabled (`--disable-slirp`). The machine runs without Wi-Fi's netdev.
   - **spike-probe.c**: env-gated and inert unless SPIKE_PROBE is set. It prints elapsed time, icount and screen
     luma each second, writes the screen as a PPM, quits on time, and `SPIKE_CONT` runs a state that loaded
     paused. QEMU now keeps the source's paused runstate across migration, so a Stop-style save loads paused and
     the helper would have to `cont` after it.
5. Node: `run.sh NAME SECS -- node run-node.mjs build-wasm/qemu-system-arm.mjs [-- qemu args]`. The argv is the
   same as BootRecipe.iPod's: `-M iPod-Touch,boot-args=…,direct-iboot=…,direct-llb=,bootrom=…,nand=…,nor=…,
   nor-rw=…,nandrw=…,gid-blobs=… -m 128M -display none -no-shutdown`, plus `IT_TVOUT_READY=1`. There is no
   guest-package, so the GLES bridge is never offered.
6. State: `save-home.py NAME build-native/qemu-system-arm` boots natively, waits for the lock screen, slides to
   unlock over QMP `input-send-event`, then runs `stop` and `migrate file:`. The resulting state loads in the wasm
   build under Node and in Chrome. The device set must match: no FFmpeg and no GLES bridge on both sides.
   A state that a page downloads is a third smaller with its free memory zeroed: save-app.py with `put:it_empty:755:/var/tmp/it_empty
   run:/var/tmp/it_empty:48:2` last (it_empty.c, built as contrib/it-install is). Keep the old state: what visitors saved
   is on its NAND.
   Make every device's Home state from one in which Notes, Safari, Clock and Weather were never opened, nothing was searched
   for and no photo added: rescue.mjs gives a visitor's own files only to a system that has none yet.
   The first iPhone's has the agent and its Wi-Fi card: PACKAGE=DIR (agent-1x.sh DIR) for run.sh, and "WiFi: Joined" in
   serial.log before it is saved. Save with a build without slirp, for the page can't load the state of one with it. Then
   `first-places.mjs RUN/nand RUN/places.bin`: play.sh goes by that file, and Download needs it.
   Every Home state needs its own `.nand.json` beside its blocks, recorded while the system's apps and a keyboard are opened: over
   a line of 50 ms and 20 Mbit/s the first keyboard in Safari took 4.2.1 more than 6 s without it and 1 s with it, and 1.0 2.5 and 0.7 s.
   The Home states of 4.2.1 and 5.1.1 have a SpringBoard of their own (long-start.py). iOS ends an app that is not up 20 s
   after its tap. In the page Minecraft PE takes 11 s on an idle M4 Max and 32 to 42 s on a busy one; there it has 120 s. Home gets out
   of a hung app meanwhile, and iOS's limits for leaving and closing are as they were: a hung app that is left still ends.
   Apple's own switch, `SBNoWatchdogs`, takes those away too, and such an app then stays hung until the iPod restarts.
   To make one: save-app.py with `fetch:/System/Library/CoreServices/SpringBoard.app/SpringBoard:FILE`, long-start.py, `put` with
   755 to the same place, `run:/bin/launchctl:stop:com.apple.SpringBoard`, and after that the apps opened once, and it_empty.
7. Browser: `bench.py launch NAME -- node run-chrome.mjs build-wasm/qemu-system-arm.mjs` runs `page.html` in
   headless Chrome with the Node runner's command line. A server on 127.0.0.1 sends COOP and COEP and serves only
   the files the command line names. The page loads the state and boot files into MEMFS first. It fetches the NAND
   as the guest reads it, with synchronous requests of 64 pages, and keeps writes in the tab.
8. The NAND over a slow line: every run leaves the pages its guest read in `nand.json`. `SPIKE_NAND=FILE` fetches those
   in the background once the saved state is there; give it the pages of two or three runs of a scene, for no two read the
   same. `NET=50:20` serves the NAND with a 50 ms round trip at 20 Mbit/s, and `NET=50:20:all`
   everything. `PACK=DIR` packs what a site would: the saved state comes in pieces of 4 MB, each a file of its own
   (`/state/N`), for a range of a packed file can't be unpacked.

## The wasm TCG backend (qemu-wasm)

- Not upstream, and not in 11.1 either. This tree carries upstream through 2026-08-04 (the 11.1 cycle) and has no
  tcg/wasm. Upstream took only the TCI port: Emscripten in 2025, wasm64 guests in the 11.0 cycle (January 2026).
- Kohei Tokunaga's April 2025 series had a backend that emits Wasm modules at runtime. Reviewers asked him to split
  it and land TCI first, and the backend has not been merged since.
- Rebasing to 11.1 therefore buys nothing for speed. The backend would have to be ported out of tree from the
  qemu-wasm fork onto 11.0.x, a fork based on an older QEMU. Its speedup on a 32-bit ARM guest wasn't measured
  here.
- For scale: even a 10x gain over TCI would give about 200 MIPS. That is about 35% of native TCG, roughly the
  native TCI-to-TCG gap.
- 2007.mobile reaches usable speed with its own interpreter plus precompiled guest code, which is not QEMU's
  architecture.

## Graphics (question 4)

3.1.3 draws without the GLES host bridge. With no guest package the bridge is never offered, and this native build
has no gles-host at all (`--disable-opengl`). Even so, SpringBoard drew the lock screen (luma 0.24) and, after the
unlock slide, Home (luma 0.28). Home is visible in browser-home.png from the Chrome canvas: Home was drawn natively
before the save and kept running in wasm. The lock screen was drawn entirely by the wasm build, cold, under both
Node and Chrome. The spike doesn't depend on the MBX model another agent is adapting: what 3.1.3 needed is already
in tree.

## The GL bridge in the page

The wasm build draws the guest's GL with WebGL 2: gles-host.c as its ANGLE build sees it, on hw/arm/gles-host-webgl.c
(`--disable-opengl` leaves it out; Node has no WebGL, and there the guest falls back to its software renderer).
- WebGL runs on a thread of its own that returns to its event loop. Drawn from a thread that never does, as the vCPU's,
  every picture presented stayed allocated: 36 MB a second in Chrome 152.
- A finished display frame goes to the page from the GPU; gles-host.c's "What the panel scans out" says when it is read
  back to guest memory. `webgl reads:` in stderr.log counts that by cause, `bridge call_ms` the vCPU's time in GL calls.
  `IT_GLES_READBACK=1` sends every presented frame through guest memory instead, to compare.
- States saved natively with the bridge (`GL=1 build-native.sh`) restore with their textures and contexts.
- PVRTC goes to the page's GPU as it is where there is `WEBGL_compressed_texture_pvrtc`, which takes square powers of two
  only; anything else is decoded, and everything with `IT_GLES_DECODE_PVRTC=1`. Saved states keep the compressed blocks, so
  they load either way. Save an app's state again to shrink it: an older state holds its textures decoded, and they stay so.
- A browser takes 75 to 200 ms for a shader it has not seen, and keeps it for later visits. `IT_WEBGL_RECORD=FILE` writes
  down the shaders an app uses; `IT_WEBGL_PROGRAMS=FILE` has the page compile such a list, all at once, before the emulator
  starts. Record again after a change to the shaders' text in gles-host-webgl.c. `IT_WEBGL_SALT=N` makes every shader
  unseen, to measure a first visit.
- `compare.py` draws a scene natively and in Chrome and compares every refresh. `IT_WEBGL_CHECK=1` asks WebGL for an
  error after each command. What WebGL cannot do is logged once and counted as `webgl:...` among the bridge's refusals.

## In WebKit

What is known about compiled code that is thrown out and made again, and what to try: code-limit.md.

`WEBKIT=webkit-host node run-chrome.mjs ...` runs the same page in the Mac's own WebKit, unseen; `WEBKIT=webkit-sim.sh`
in an iPhone simulator, which tests the engine and not a phone's speed or memory limit; `WEBKIT=webkit-phone.sh` in
Safari on an iPhone. Safari's page process may use 2 GB on an iPhone 15 Pro and is killed above it.
- WebKit works `performance.timeOrigin` out of the wall clock on each read, so Emscripten's clock went back now and then
  and the guest lost its timer: `get_clock()` has its own (util/qemu-timer-common.c).
- JavaScriptCore keeps up to 336 MB of machine code (512 MB less islands and a quarter in reserve), on iOS 27.2.1 too.
  Beyond that new code stays interpreted, without a word. `footprint` shows it as "JS JIT Generated Code".
- It counts the whole wasm memory in each thread's JavaScript heap, so it hardly ever collects by itself: free what is big
  by hand, and see collect_garbage() (tcg/wasm64.c).
- A profile with names: `__XPC_JSC_useJITDump=1 __XPC_JSC_jitDumpDirectory=$TMPDIR` in the environment writes a jitdump
  with the address of each function, for the addresses `sample` leaves unnamed.
- `xcrun xctrace record --template 'CPU Counters' --attach PID` says what the vCPU waits for. In a Real Racing 2 race that
  was code (about 40%) and data (a quarter); a fifth of its cycles or less did work. So fewer instructions bring little,
  and what counts is how much code and how many cache lines a run through a few thousand blocks touches.
- A tail call costs 5 to 8 ns, most of it a chain of signing, storing, loading and checking the return address. Returning
  to a loop that calls the next function costs 3 to 4 (out_run() in tcg/wasm64.c).
- It ignores branch hints, and lays both ways of an `if` in front of what follows it, whichever is the rare one.
- A memory access at a constant address takes an instruction more in the optimized tier than in the one before.
- It optimizes a function after 50,000 / 15 calls (Options::thresholdForOMGOptimizeAfterWarmUp); the source of January 2027
  counts up to 240 a call instead of 15, by the function's size. Compiled code and that count belong to a module, not to
  its instances: calls in one worker optimize a function for another that was sent the same module.
- Tried without gain on a quiet Mac: that many calls ahead of time (one run of Real Racing 2); and, in Cube Runner too,
  the slow paths of accesses in a module of their own, as WebKit copies a function into a caller that calls it in 0.3% of its runs, but not
  from another module; one exit for all blocks of a function.
- Time builds with nothing else running, or next to a load that is always the same: a busy Mac, which takes cache away from
  the page, made the vCPU's time 1.6 times as long, and the calls ahead of time looked like a gain of 7 to 14% there.

## Coroutines

There is no Asyncify: a coroutine runs on its caller's stack and has to end before that goes on (util/coroutine-wasm.c).
One that yields aborts, and the stack in the page's log names it. So the page has no QMP monitor and no block jobs, and
a thread that needs its event loop returns to it, as the vCPU's does (tcg_wasm_leave_thread).

## Archived apps

LightTouchMac's `sessions single BASE --no-install` with `LTM_APPS_LIST=FILE` installs a list of IPAs and leaves the
device in its work directory; its NAND and NOR, as a run directory, are what `FROM=` starts from. Then `save-home.py`,
`save-app.py` for each app (with and without `-icount shift=0`), `interact.py NAME PREFIX APP` and
`STATES=PREFIX compare.py`. Record an app's blocks in the page with `IT_TB_RECORD` and give them back with
`IT_TB_PRELOAD`: without them the first touch waits seconds for code the page has not compiled. An app whose music goes
through the AMC must be saved by a build with FFmpeg, or it stays silent after the restore.

## Installing apps while it runs

`play.sh BUILD install` is an iPod beside a list of apps: `APPS` and `IT_INSTALL`, see run-chrome.mjs. apps.mjs downloads an
.ipa and checks it, ipa.mjs unpacks it in the page, and contrib/it-install in the guest writes the files where installd
only has to move them. `save-app.py ... install:IPA` does the same natively. apps.mjs's `DOWNLOAD` is where the files come
from.
- The requests go from the page to contrib/it-agent through `spike_send` (hw/arm/spike-probe.c); nothing waits for them.
- What the guest writes stays in the tab's memory, a NAND page at a time (paged-file.mjs).
- Home's set is compiled in the guest's idle moments. 5.1.1 has too few of them in its first three seconds, and a touch then
  waited a second instead of 0.2: `IT_TB_PRELOAD_NOW=1` has it all compiled before the guest goes on, for a first touch that
  is slower in the first half second. 3.1.3 and 4.2.1 are better off without.
- Recorded blocks (accel/tcg/tb-trace.c) are compiled before they are needed. `record.sh` makes them all: Home's set
  (`IT_TB_PRELOAD`), a set for each app beside it, and those of saved states. A page of code is found by its address and
  content, so a set is good for any device state. The page asks for `/sets/SHA1.tbs`, by the SHA-1 of the app's executable
  (`SETS=DIR`), and for `SHA1.jsonl`, its WebGL programs, and hands the blocks over once the app is installed: what is in memory is then compiled while the iPod has nothing
  to do and the page is seen, before the app is opened. `SHA1.nand.json` names the pages of the system that the app reads:
  they are fetched while it is installed, those of Home's list (`SPIKE_NAND`, which play.sh passes) before that, and neither
  while an app downloads. For an app without a list `common.nand.json` comes instead, once, which is what all the recorded ones read. A list fits only the NAND it was recorded with.
  What no list has the page fetches when the guest reads it, and the guest goes on meanwhile (ipod_touch_fmss.c, fmss_lacks()): only
  the thread that reads waits, as for a real chip. Before that everything stood still for each piece, and sound and picture broke
  off some 60 times while an app opened for the first time. The boards with another disk controller still do that.
  What a site stores is files: the NAND in runs of 64 pages (`/nand/N`), and the pages a list names, 256 in a piece
  (`SHA1.nand.json.N`), each packed by itself (paged-file.mjs, runFile and listFile). Home's 17.6 MB are 5.4 that way. Files from before 2027 do not load, and the log says so.

## Sound

`-audio webaudio,timer-period=5000` (run.sh: `AUDIO=`) plays through the page. audio/webaudio.c overwrites a ring in shared
memory and never waits; audio-worklet.mjs stays 25 ms behind the newest frame, starts a stream again after it ran dry,
and jumps ahead when more than 70 ms has gathered. The browser starts the page's audio at the first tap or key; what the
guest played before that is not caught up on. After 5 s without a sound the context is suspended, and the
guest's next sound resumes it. The audio context runs at the guest's 44.1 kHz, so nothing resamples it here.
- Compressed sound: deps.sh builds FFmpeg 9.0.1's AAC, MP3 and ALAC decoders alone, LGPL 2.1 or later as configured. A
  release has to carry COPYING.LGPLv2.1 and contrib/ffmpeg/alac-several-frames.patch. No encoder (voice memos), no H.264.
- States: this build loads states saved without FFmpeg, and its own load in a build without FFmpeg until a compressed
  sound has played. States of a build with a whole FFmpeg (the Mac app's) still don't load: they carry H.264 fields.
  `AVCODEC=1 build-native.sh` has the same decoders and fields as this one.
- `audio.py` measures it, silently: samples against the native wav backend, delay, dropouts, touch to sound. it_play.c
  plays a file in the guest. `node --test audio-worklet.test.mjs` checks the ring's reader.

## The archive

`symbols.py dyld_shared_cache_armv6 > ~/Developer/ltm-scratch.noindex/wasm/archive/symbols.txt`, once, then `play.sh BUILD
archive`: all of legacystore.app beside the iPod (archive.mjs, archive.css), and its apps install into it.
- `ARCHIVE` is where the site is. It has to page the catalogue (`cursor=` on /api/emulator/apps), send
  Cross-Origin-Resource-Policy with its icons, and pass downloads through (/api/emulator/ipa/ID, `IPA_PASSTHROUGH=1`).
  A copy of it at http: is asked through run-chrome.mjs, so that a phone on the network needs only the page's address.
- An app has to have the size and sha1 the archive lists. Then ipa.mjs refuses one that is encrypted, has no armv6 code,
  or needs a library, class or block runtime that 3.1.3 lacks.
- Some builds say that they run on 3.1 and need iOS 4 (Doodle Jump 3.6.1). In place of one, the newest build that asks for
  an older iOS is installed, and its row says which version that is.
- Installed apps come back on the next visit, with what they saved (the next section).
- An .ipa is received by a worker (receive.mjs), into the browser's private files (`ipas/BUNDLE`) where there are any, and unpacked
  from there. With Talking Tom Cat, 52.5 MB, WebKit's process for the page went from 716 to 769 MB at most while it installed, and
  before, with the .ipa in the page's memory, to 1206.

## Keeping the iPod between visits

keep.mjs (SPIKE_KEEP=1, as play.sh's archive and devices have it) keeps a device in the browser's private files when the page
is hidden and when the visitor rests. It loads again in the build and the saved state it was made with, and in no other,
unless the next section allows it.
- **A new build:** the apps come back by themselves, and rescue.mjs gives them what they had saved. It reads that from the
  old device's disk: what the visitor's browser has of it, over the disk of the saved state the device came from.
- **So a site has to keep every saved state's disk that it ever served, for good, and serve it at /ID/nand,** where ID is the
  SHA-256 of its state.bin, which each save names as `home`. Without it nothing can be read, and what visitors' apps had
  saved is lost. `DISKS=DIR` is that directory here (run-chrome.mjs): page-home-NAME with state.bin and nand. Before
  `home` was in a save, there was `identity` alone, build and state together: for those DIR needs the build too, build-NAME.
- Only the iPod touch 2G's storage can be read this way. Settings and the order of icons are not brought over:
  the system has read them by then, and writes them itself.

## Loading the page again

WebKit keeps the emulator's memory when its page is loaded again in the same tab: on a Mac 655, 960, 1343 and 1744 MB over
three reloads, and as much a minute later. iOS ends a page at 2 GB. So that load goes through /again, which has no
Cross-Origin-Opener-Policy: each way is then another browsing context group, for which WebKit takes a new process, and the
old one ends. A site has to serve such a page too, without that header. It keeps the address's fragment.

Where iOS ends the page's process, Safari loads the page again and says so. If that one ends too before it has been there for
30 s, Safari gives up: "Webpage Crashed" (SafariServices of iOS 27.2.1, read, not tried). So nothing that may have ended the
page begins again by itself: an app is among those that come back only once it is installed.

## Devices

`play.sh BUILD devices` serves every prepared device from one port, with machine.py's description of each. devices.mjs has the
choice: `#device=n18ap-9B206` in the address shows that one, without it the first is shown (the iPod touch 2G with 3.1.3).
Another device is a new page, through /again. `#open=BUNDLE` and `#q=SEARCH` go with it.
- A device without an App Store (1.0, 1.1.4) has no list. A search goes on with what only another device here runs, and its
  button switches there.
- What a device lacks is not offered: typing, files, volume, shake.
- The choice is at the left of the bar, with the kind and version of the one shown.
- Until the iPod is there, its place has a dimmed picture that takes no touches: `/ID/home.png`, which a site makes from the
  screen.ppm beside the saved state, or for a kept device the last one it showed, from its save. The bar over it follows
  the bytes of all that is needed to start (the manifest's `bytes`).
- To add one: a saved state NAME-home as save-home.py makes it, its board in machine.py, and a body in stage.mjs (BODIES)
  and archive.css, or none.

## Controls

controls.mjs is the iPod in the visitor's hands.
- Up to five fingers touch. On a computer the trackpad's pinch is two fingers around the pointer (also the mouse's wheel
  with Ctrl), and its scroll is one finger that drags: the browser doesn't tell when the fingers leave, so ever smaller
  steps at speed count as that, and the guest's own inertia takes over.
- H is Home, L sleep, + and - the volume, S a shake, the arrow keys tilt, R turns. The first iPhone has its ring switch. An iPhone with a
  modem has the Mac app's Carrier panel in the menu (carrier.mjs): name, signal, calls and SMS. A phone is
  tilted and shaken itself: the iPod reads what the phone's accelerometer does, and a shake as one that 3.1.3 takes.
- stage.mjs is the page around it: the bar with the device, the zoom, the apps and the button with three dots, and the
  iPod in its frame, whose buttons work. Hide Bezels leaves its picture and a Home button. Fit makes it as large as the
  room, up to a tenth less where each of its pixels then gets a whole number of the screen's. Only so it is sharp.
- What the visitor chose (zoom, bezels, Auto-Rotate) is in localStorage.view. Turned by hand on a phone that tells its tilt,
  the iPod feels what it would, turned so (controls.mjs).
- sheet.mjs has the apps: a sheet, from 760 px on a sidebar, and a drawer where the iPod lies on a short screen. The page is
  higher than the window (--bleed), for Safari paints only that behind its bar, and ends what is fixed above it.
- A sleeping iPod keeps its last picture. The machine tells the page that the backlight is off, and the page shows it black.

## Hooks

hooks.mjs connects what is neither picture, sound, touch nor tilt. It needs IT_TYPEIN (contrib/it-agent's it_typein.dylib,
put in the guest at the start: apps opened after that have it, SpringBoard keeps the state's), IT_REGION
(contrib/it-region), IT_PHOTO and IT_MEDIA (contrib/it-media).
- Typing goes to the guest while one of its fields has the focus. A computer needs nothing for it; a phone shows its
  keyboard only for a tap, so it gets a button.
- A copy in the guest reaches the page after the clipboard worker is up, 40 s after the guest booted.
- `#open=com.apple.mobilesafari` in the address opens an app.
- Download in the menu lists the photos, songs, notes and crash reports, and each app with something in Documents (downloads.mjs). They are read from
  the iPod's disk, as the page has it, after the guest's `sync`; it works for the iPod touch 2G, whose disk disk.mjs can find,
  and for the first iPhone (first-disk.mjs, with the table IT_PLACES).
- Photos go into 1.0 by contrib/it-media's itphoto1x, with a thumbnail that the page makes, and songs by its itsong1x.
- 4.2.1's Home state has a typing library that does not tell of a focused field. IT_TYPEIN gives it the current one, but an app
  that was open in an iPod kept before that has the old one until it ends.
- On a phone that tells its tilt the picture stays put. Elsewhere it turns with the app in front: first as the app's
  Info.plist says (ipa.mjs, facing()), then as the guest reports (SBGetUIOrientation). Many games never tell the guest,
  and some name the wrong side, so neither is enough alone. The iPod is held the same way. R turns it by hand.
- Out of sight, the page holds the machine. A test can define document.hidden and dispatch visibilitychange.

## Network

`WEB=any` for the server gives the guest a network, as `play.sh devices` does: Safari opens any address, and apps reach what they ask for.
Without it the emulator has no network card, the page makes no network, and `/net` is not there. A device whose machine has wifi=off has none either way:
the iPod touch 1G and the 3G. An iPhone of a Home state from before its card has EDGE.
- The first iPhone also has EDGE, by its modem (cell0): one kept from before its Wi-Fi card has a network that way, and one with the card where Wi-Fi is off.
- The emulator hands the guest's Ethernet frames to the page (net/web.c) and the page is the network (network.mjs): an address by DHCP,
  names, and the end of each connection to the proxy of the guest's PAC or to a port where a web server can be. The guest asks for
  an address by itself. The Home states of 3.1.3 and 4.2.1 need no change, nor do iPods that were kept while the network was off. 1.0 needs a
  state that was booted with its card (machine.py), for its kernel looks for it only then.
- relay.mjs is the server's end, `POST /net`, for Node. It asks for what the page wants asked, with the guest's own headers and no others, and has no list and no blocks: the guest reaches whatever the computer with the relay does. On a public server that
  is the server's own network too, so whoever publishes it decides about that then.
- The relay keeps nothing and logs nothing, and what it is asked is in the request's body, for a server in front may log addresses. What is typed on a page,
  passwords too, goes through it in the clear. The page's log has no addresses either, unless `SPIKE_NET=1`.
- The guest's TLS is too old for anybody, and ends nowhere here. So all is http: to the guest: links and addresses in pages, scripts and headers
  become that, and the relay finds out by https: first, then http:, how a server is reached. An address typed with https: fails, as does a script that
  insists on it. The Mac app ends the guest's TLS (GuestTLS.c).
- To have typed https: too, end the guest's TLS 1.0 in the page, so that it works with any relay: with a small TLS library, for browsers give scripts
  none of its ciphers. The guest must trust a certificate of the page's: through ittrust on 3.1.3 and 4.2.1, in Security.framework's TrustStore.sqlite3 on
  1.0 (the Mac app's TrustStore1x.swift), so probably new Home states. Then pages can keep their https:, which scripts that check the address need.
- Cookies are the guest's own, in its storage: a secure one is handed to it as a plain one. The relay has none.
- What keeps the page alive: 48 connections at once and 100 new ones a second, 15 s to ask, 6 replies at once, 128 KB waiting for the guest on each,
  20 s without an answer from it, 10 minutes, 32 MB a reply. Frames beyond what the emulator or the page takes are lost.
- services.mjs answers what the Mac app's WebProxyAdapters answers. Weather asks Open-Meteo from the visitor's browser. Its terms
  (open-meteo.com/en/terms, read 2026-12-31): noncommercial use only, which a site with advertising or subscriptions is not and one that takes
  donations is; 600 calls a minute and 10,000 a day for an address; CC BY 4.0, so it has to be named; coordinates and addresses in its logs for 90 days.
- At Home with nobody using it, off and on, medians of three runs of each in Chrome, on a busy Mac: 3.1.3 13.3 and 11.6 % of a core, 580 and 597 MB;
  4.2.1 18.8 and 18.5 %, 610 and 617 MB; 1.0 12.3 and 12.3 %, 325 and 389 MB. The runs of one kind differ by up to 2.4 points and 30 MB.
- 5 MB come in 2.3 s (Chrome on this Mac, five in a row). It was 35 s: the guest's driver waited to be told of frames that it had not
  taken (ipod_touch_sdio.c, update_irq()), and of a burst of 45 segments the guest keeps the first few, so no more than 10 are on their way.
- Google tells browsers this old to update, and answers no search (2027-01-01). So a search from Safari's field or Google's front page is led to
  DuckDuckGo's plain page, elsewhere() in services.mjs: a few lines to take out. The Mac app has nothing for it. The rest of google.com is untouched.
  On the published page it is Wiby, a small index of plain sites: DuckDuckGo asks for a picture puzzle when the relay is at Cloudflare.
- YouTube, the App Store and iTunes can't connect, and Stocks has no chart. For YouTube and Stocks the Mac app has nothing either.
  4.2.1's Weather says "Network unavailable" over the cities it found, as it also asks for the place it is in by https:.
- Maps' own requests go on to Google, as in the Mac app, 1.0's to the address that later ones use; Google still answers all three (2027-01-01).
  Nothing of it is stored. Whoever publishes this decides whether that may be: the service is undocumented and meant for Google's own apps, it can end any
  day, and Google's terms for its maps forbid to rehost or cache them (cloud.google.com/maps-platform/terms, 3.2.3). Another source needs a translator for
  Google's private format. tile.openstreetmap.org's tiles may be used from the visitor's browser, with its Referer, the credit always in view
  and only for what is on screen (operations.osmfoundation.org/policies/tiles).
- WebP and AVIF pictures become PNG or JPEG in the visitor's browser (network.mjs, older()). Moving ones stand still.
- relay.mjs has nothing of Node in it: ask.mjs is how Node reaches a server, and site/worker.mjs how a Cloudflare Worker does.

## A site on Cloudflare

`site/` is the page as a Worker beside legacystore.app, at live.legacystore.app. `site/make.sh BUILD` makes its files into `site/made`, a link to where
there is room. `site/upload.sh --remote` puts the large ones into the bucket legacystore-live, and `npx wrangler deploy` in `site/` publishes the rest.
- What is small and asked for by everybody is a static file, which costs nothing: the page in a folder named for its version, manifests, pictures, recorded
  blocks, and the indexes. All else is packed piece by piece and lies one after the other in a few packs of up to 200 MB in the
  bucket, each named by what is in it: a pack is never changed. The Worker finds a piece by the index and passes it on as it is.
- **Keep `site/made`, and never delete a pack of a Home state.** A kept iPod is what it wrote over its Home state's storage. So each
  version of the site has the indexes of all Home states there ever were (`made/homes`).
- **To replace a Home state,** name the one it replaces: `BEFORE="ID=FOLDER" site/make.sh BUILD`, FOLDER being the old one's under run/, as in
  play.sh. Without it make.mjs stops. Its manifest is then at `/AT/manifest.json`, AT being the beginning of its state's sha256, and the
  page of who kept an iPod of it goes there. With a new emulator, the wasm of each
  that was online (`made/emulators`, which upload.sh --remote writes) has to be beside the build as `takes-NAME.wasm`, or make.mjs stops too.
- `licenses.html` has the licenses of all that is in the emulator. A new library of deps.sh, or another version, goes in there.
- The manifests name no path of the computer they were made on, and make.mjs stops if its user's name is in anything it gives out.
- A page that is published (`globalThis.published`) sends no log; it goes to the browser's console.
- Apps come by legacystore.app/ipa/ID, which refuses what the site refuses, from archive.org, and pass through the Worker without being kept.
- `/net` has one limit, 1,200 questions a minute for each address, counted in each of Cloudflare's places by itself.
- Against Node's relay a Worker's has less: fetch() names the site to every server it asks (`CF-Worker`, `CF-Ray`, `CDN-Loop`), the order of the
  guest's fields is lost, servers at Cloudflare see a request of a program of Cloudflare's, and why a server could not be reached is
  known only by the numbers of Cloudflare's own pages. In wrangler dev not even that: everything that fails is "not answering".
- To try it here: `site/upload.sh --local`, then `npx wrangler dev --persist-to made/dev` in `site/`.

## A kept iPod and a new build

keep.mjs keeps a visitor's iPod for the build and the Home state it came from, so another of either starts afresh. A build
with `saves-as.wasm` beside it, a copy of an older build's qemu-system-arm.wasm, takes that one's iPods, and the older one
takes its. That is allowed only if since then
- no device's vmstate changed, nor what the GL bridge, the NAND's controller and spike-keep.c write, and
- the board's devices and memory are the same.

The Home state needs no care: another one still makes another iPod. A third build gets the first one's wasm again, not the
second's. Try it both ways before it goes out.

When the Home state is a new one as well, `takes-NAME.wasm` beside the build, a copy of each older wasm whose saves it reads by
the same rule, lets those iPods go on over the state they came from: nothing is lost, and nothing has to be brought over. They
are saved under their old identity from then on, and the next visit finds the same state again.
- **A public server needs both Home states:** the new one for everyone, and each old one whole, state.bin, nand and NOR, for
  who still has an iPod of it. `OLDER=` has their descriptions (run-chrome.mjs), BEFORE in play.sh.
- The page asks for the old one only when the newest save names it. If it doesn't come, the page says so and leaves the save
  alone. A save that is damaged goes, and the next iPod starts from the new state, as after Erase.
- Lists of an old state's NAND pages are only Home's: what was recorded for apps in the new one lies elsewhere.

## Open points: files, songs and apps (2027-01-01)

- Talking Tom Cat 2.0 (com.outfit7.talkingtom, 136782) installs on 4.2.1 and drops back to Home when it is opened. Nobody has
  looked into it: read its crash report first (Download in the menu). It is built for 4.1 and listens to the microphone, which
  the page doesn't have. On 3.1.3 version 1.7 opens.
- Tap Tap Revenge 3 on 4.2.1, kept and loaded again in the first seconds of a song, had a black background in 2 of 10 runs,
  both in WebKit with the page hidden while the song loaded. The song went on. Eight tries did not bring it back, but
  six were kept before the song began and two well into it. Whether it is older than engine 0 on AMC 2.0 (ipod_touch_amc.c) is not known.
- Not begun: a browser for the iPod's files, videos into it, contacts as .vcf, and recordings (the last needs an encoder).
- Songs: covers are not passed on, and an MP3 with only an ID3v1 tag goes by its file's name.
- This part has no run on a real iPhone: photos, songs, notes and crash reports in and out (there through the share sheet), a
  song in an app on 4.2.1, the next copy after a damaged one, and the memory that the lists of NAND pages take.

## Recommendation

**No-go for building on TCI.** About 22 guest MIPS (4% of the device, 25x slower than native) is a demo, not an
emulator. If a browser version is still wanted, the path is:

1. Port the qemu-wasm TCG backend onto 11.0.x out of tree, as a measured spike first: does an ARM guest reach
   200+ MIPS? Don't rebase to 11.1 first, because it doesn't have the backend.
2. Ship resume-from-state instead of a cold boot: about 44 MB of gzip'd state plus lazy NAND pages, instead of
   870 MB.
3. Use a wasm32-addressed build (`--wasm64-32bit-address-limit`) for Safari.

Without step 1 none of the rest matters.

Artifacts (scratch, not in any repo):
- ~/Developer/wasm-spike-deps: the wasm deps and logs (0.5 GB)
- ~/Developer/wasm-spike-run: run directories, probe logs, states and screenshots (0.4 GB)
- ~/Developer/qemu-ios-wasm-spike: the build-wasm, build-native and build-native-tci build directories
