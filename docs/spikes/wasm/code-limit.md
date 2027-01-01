# Compiled code is thrown out and made again all the time

State of 2027-01-01, not started. What the first run of an app suffered from was mostly the disk (README.md, Installing
apps). This is the rest, and it hits the third run as well as the first.

## What happens

tcg/wasm64.c keeps at most 512 modules (`MODULES`) and 48K blocks (`BLOCKS`). When either is full, make_room() drops modules
that were not used since it last came by, a sixteenth at a time, and their blocks start again from 0 of 200 runs in the interpreter.

- Home's recorded set has 54,841 blocks that count as hot. They fill all 49,152 places before the visitor has opened anything.
- From the second opening on the 512 modules are the limit, with only some 24,000 blocks in them: new modules come with 1 to 64
  blocks, those of the sets with 256.
- Measured with Katy Perry Revenge (no recorded set) on 3.1.3, WebKit, this Mac, one run: 45,762 blocks thrown out in 31 s
  of a song in the second opening, 18,727 of them in one second. While an app opens, 1,000 to 6,000 a second are made.
- At half this Mac's speed one third run crawled at 12 pictures a second for about 10 s: 1,000 to 3,000 blocks out a second, the
  processor's thread 90% busy, no sleep, some 100,000 entries a second into the interpreter. The same song had 25 a second in
  calm runs. It is not in every run, and a busy Mac makes it likelier.

## The stop of 8 s

Once in five runs, right after that crawl (run sp-e0, third opening, 142 s after the start). For 8 s the processor's thread was 100% in
DOING_RUN (include/qemu/doing.h) without entering a single block, compiled or interpreted, and without the lock, a module or a
collection. The page's own thread and the main loop ran, the sound and the picture stood still. Then it went on by itself.

The cause is not known. It may be another thing than the limit. Two suspects, neither tested:
- The visit to the event loop after 64 dropped modules (tcg_wasm_leave_thread()). It sets DOING_RUN again before the thread is back, so
  a WebKit that holds the worker there looks just like this. It is known to do so for 1 s.
- JavaScriptCore at its limit for machine code (README.md, In WebKit).

It was seen with the build of 6686406f0c, the first in which the guest goes on while it reads from its disk. Seven runs of older builds
did not show it, which is too few to say that they can't.

## How to see it again

`~/Developer/ltm-scratch.noindex/wasm/speed/cold` has the tools: run.py installs an app and opens it three times, driver.mjs
(as the page's record.mjs) samples the threads' states each millisecond and reads the sound's ring without playing it, tab.py makes the
table, throttle lets the page run only part of the time.

    curl -L -o 43549.ipa https://legacystore.app/ipa/43549
    ./mkpage.sh WORKTREE                                # that worktree's page, with the driver
    BUILD=BUILD_DIR THROTTLE=50 ./c.sh sp-NAME 80:50    # three openings, half speed, 80 ms and 50 Mbit: 3 minutes

`evict` is the blocks thrown out. run.py takes a `sample` of the page (out/NAME.stuck.sample) once the processor's thread has been busy
for two seconds without anything else; it has not caught a stop yet. Load on the Mac changes everything here: note it, and repeat.

## What to try, in this order

1. `IT_WASM_MODULES=1024` and `IT_WASM_BLOCKS=98304` in the page's environment, no build needed: whether a bigger limit ends it at
   all, and what it costs. The page was at 789 to 798 MB in a first opening, and phones are the limit.
2. Home's set only up to half of the places. What is left out is compiled when its page of code first runs (look_up_page() in
   accel/tcg/tb-trace.c), as for an app's set. Watch the first touches at Home, which that set is for.
3. Put the blocks that survive in small modules together in full ones, so that 512 modules hold 48K blocks again.
4. A block that is thrown out keeps part of its count, so that it doesn't need 200 runs in the interpreter again.
5. For the stop: a state of its own in doing.h from the visit's start until enter_vcpu_loop(). That alone tells the first suspect.

The mark to reach is a calm third run at half speed: the song stands still 24 to 88 ms of every second, with 98 to 100% of its sound.

## Looked at, and not worth it now

- Finding an app's code without running it. A walk from its entry, symbols and pointers found 99% of the often-run blocks of Cube's own
  code, but 40% of Tap Tap Revenge's, and 1.2 and 3.4 times as many blocks as it ever ran. And only 5 and 19% of a recorded set's
  blocks are the app's own: the rest is the system's.
- One set of what apps share. Of the system's blocks that an app needs, 78% are in at least two other recorded sets, and 62% of
  the often-run ones. But it would be 115,000 blocks, with the places full already: only after the points above.
- The processor's work in the song did not fall from the first to the third opening (500, 517 and 525 ms a second in one run), so
  code made ready earlier would have gained little there.
