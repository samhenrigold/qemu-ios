# iPod touch 1G (n45ap, S5L8900): `-M iPod-Touch-1G`, and the original iPhone (m68ap): `-M iPhone-2G`

Milestone 0: devos50's `ipod_touch_1g` machine brought onto this QEMU 10 tree, sharing the iPod 2G's
models wherever the two SoCs agree and carrying the S5L8900-only blocks under `hw/arm/s5l8900_*.c`.
iPhone OS 1.1 (3A101a) boots through the real bootrom and iBoot-204 to the SpringBoard home screen
with working touch; lockdownd reports the device activated.

## What runs

- Bootrom jump table (verify/decrypt stubs at LLB_BASE) -> iBoot-204 (NOR, IMG2/8900 signatures via the
  hardware SHA1 and AES blocks) -> device tree -> 3A101a kernel -> every IOKit driver starts -> HFS root
  on the FMC NAND -> launchd, lockdownd (`[Activated]`), SpringBoard.
- Screen: iBoot's logo through CLCD window 2, the kernel's UI through window 1; screenshots via QMP
  `screendump` as the tests take them.
- Touch: the Zephyr2 digitizer over SPI2 with the 1G's ATN line (SYSIC GPIO group 4 bit 27); a QMP tap
  opens Settings.
- NAND: programs, multi-bank programs and block erases land in `nand-overlay=` with NAND semantics
  (erased pages read all ones, a program only clears bits, an erased page reads back as clean). On a
  store with real FTL spares a Settings change survives a clean power-off (the PMU shutdown path) and
  the next boot; after a hard quit the FTL's own restore rebuilds its tables (see debts).
- USB: the wrangler takes its PHY and publishes its host and device nubs. Untethered the device idles
  into sleep (`pmu go hib`) without a panic. Waking is not modeled: the kernel parks in `ml_arm_sleep`
  with interrupts masked for the PMU to cut the AP, and the resume path (bootrom/LLB back into the kernel)
  is skipped by the direct iBoot boot (debt 9). With `usb-tcp-addr` the OTG core talks to usbmuxd-qemu as
  on the 2G: the PMU reports the host on the cable (MBCS1 USBPRES|USBOK, power source "kind 16384", 500 mA,
  no idle sleep), IOIpodUSBDevice starts its stack once ptpd has registered PTP (a FirmwareKit n45 bake
  keeps usbptpd), the host enumerates 05ac:1291 with the UDID as its serial, and the mux answers v1.0.
  Lockdown answers unpaired and pairs; a session needs SSLv3 on the host (1.x lockdownd speaks nothing
  newer): with an SSLv3 client ProductType iPod1,1 / Activated, AFC lists and round-trips 70000 bytes.
  iBoot's recovery mode enumerates too (05ac:1280).
- Wi-Fi: the Marvell 88W8686 on SDIO (`hw/arm/mrvl8686.c`, IRQ 0x2A). AppleMRVL868x-69 loads the helper and the
  firmware it carries (block CRCs checked), reads the card's EEPROM, scans, and joins the model's open "qemu-ios";
  frames go to `-netdev ...,id=wifi0` (user networking when none is given). A FirmwareKit n45 device has Wi-Fi on
  and qemu-ios known: 1.1.5 (4B1) joins at boot, 1.1 (3A101a) after one tap on the network in Settings
  (LightTouchMac smoke #61). Safari loads pages from the host at 10.0.2.2. `-trace mrvl8686_log` logs commands.
- Buttons: `qemu_ios_ui_button` Home and Hold drive the same pads as the Cmd chords
  (`ipod_touch_1g_press_button`); the 1G has no volume buttons. `system_powerdown` is the user's gesture,
  as on the 2G and the iPad: Home, Hold 6 s (1.1 raises the sheet 3-4 s into a hold, later on the first), drag the "slide to power off" knob (65,68 -> 295);
  1.1 ends in `pmu go stdby` and QEMU exits about 15 s after the request.
- Epoch: POWER_ID[31:24] is the epoch iBoot-204's miu_init compares inline (2 for 1.1-1.1.2, 3 for
  1.1.3-1.1.5), read off the staged iBoot by it_iboot.c's finder, as the 2G's direct-iboot does.
- GL: on a device from `firmwarekit create --id n45ap-3A101a` LayerKit composites through the host GL bridge
  (`LK_ENABLE_OGL=1`, the guest package's `OpenGLES-1x` hook, the QEMU_CALL register): the home screen, app
  zooms, scrolls (docs/ipod/from-ipsw.md, "1.x (the 1G)"). The set's own image stays software LayerKit.

Verified 2026-09-29 (commits on `ipod-1g`): home screen, Settings after a tap, no `unexpected CLCD
interrupt`, no panic, on devos50's public `n45ap_v1` assets.

## iPhone OS 2.x and 3.x

FirmwareKit's n45 and m68 recipes prepare 2.0 to 3.1.3 (iBoot-320 to -636, kernels xnu-1228 to -1357) with the iPod
touch 2G's bake, and both boards reach the Home screen with touch, Wi-Fi, GL, the guest agent, AppSync, lockdown and a
clean power-off. What they take that 1.x did not:

- The decrypted img3 iBoot at 0x18000000 as before; its NOR in the S5L8720's img3 layout (2GMI superblock, img3s from
  0x8000, each SHSH wrapped under the UID-derived key), `gid-blobs=` for every img3 KBAG (the S5L8900 engine answers
  GID requests from the table), and `boot-args=` (iBoot-320 and later read no nvram boot-args: the `"%s "` command-line
  slot is pointed at the arguments, in the LLB window).
- The epoch floor (4 on 2.x, 5 on 3.x: the chip-ID revision accessor at 0x3E500008), the NAND signature that carries it
  (C004, C005) and the BBT good-block bitmap (iBoot scans for the VFL context as iBoot-159 does).
- The AES engine with plain physical addresses (1.x passes the 0x8xxxxxxx alias), driven as the S5L8720's is
  (`s5l8900_img3`, set from the staged iBoot): AppleS5L8900XAES is the same driver, with segments, key sizes and the
  completion interrupt, but byte-swaps each key and IV word (the DT has no aes-version). 3.0's iBoot-596 starts a request by writing
  2 at +0x70 where every other iBoot writes +4, then waits for a status and for INSIZE to read 0.
- The PKE at 0x3D000000 for the img3 RSA checks, and fuses (an img3 iBoot's only: 1.x's words are as they were, which
  its saved states hold): secure, SDOM 1, production clear. The certificates need the domain; production clear, as on
  the 2G, is what makes iBoot set `debug-enabled`, without which AMFI ignores its boot-args and Seatbelt kills every
  binary outside a container that is not in the kernel's trust cache (the activated lockdownd, the guest package).
- The SHA1 engine's completion interrupt (the DT's 0x28) and AES's (0x27): AppleS5L8900XSHA1 and the AES driver sleep
  until them, and every page-in is hashed. With them unwired, userland stopped seconds after launchd started.
- The PCF5063x's battery ADC (iBoot refuses to boot without a voltage; the kernel driver waits for INT3 ADCRDY).
- The 88W8686's packet length at +0x80FD, one byte in units of 1 << (+0x80FC): AppleMRVL868x reads it there from 2.0
  on (1.x: +0x34/+0x35); without it the first command (SLEEP_PARAMS) timed out. A scan is answered after the time it
  asks for on each channel (50 or 110 ms): answered at once, it was over before 3.0 beta 1's Apple80211ScanAsync had
  noted that it was asked for, and M68 never joined.
- M68: the Zephyr1's frame length at +4 of 0x64's and 0x65's answer (2.0's AppleMultitouchSPI asks with the two in
  turn; 1.0's 0x46 answers at +1), and the Bluetooth UART's receive DMA (request 0xD on dmac0) waits for bytes: 3.0
  beta 1 posts a read there, and completed at once it filled the kernel's mbufs with nothing received.
- 3.0 took the accelerometer's x the other way round and turned bit 0 of its DT orientation with it (N45 3 -> 2, M68
  none -> 1), so one mount serves every version (`ios_dt_mount`).

The fields are found in the firmware (the iBoot's literals and strings), not by build number.

## How to boot

Assets (never committed, never in this tree): devos50's `n45ap_v1` set under
`~/Developer/qemu-ios-files/ipod1g/`: `bootrom_s5l8900`, `iboot_204_n45ap.bin`, `nor_n45ap.bin`,
`nand/bank<0-7>/<page>.page`.

```
F=~/Developer/qemu-ios-files/ipod1g; cp $F/nor_n45ap.bin /tmp/nor.bin; mkdir -p /tmp/ovl
build/qemu-system-arm -M iPod-Touch-1G,bootrom=$F/bootrom_s5l8900,iboot=$F/iboot_204_n45ap.bin,nand=$F/nand,nand-overlay=/tmp/ovl \
  -drive if=pflash,format=raw,file=/tmp/nor.bin \
  -serial file:/tmp/serial.log -display none -audio driver=none \
  -qmp unix:/tmp/qmp.sock,server,nowait
```

The CPU is the default arm1176 (`-cpu max` faults in iBoot). NOR is written by iBoot/the kernel, so
copy it. SpringBoard configures at about 60 s of guest time; `screendump` then. Keys: Cmd+Shift+H home,
Cmd+L power (headless: QMP `input-send-event` for taps).

Machine properties: `bootrom`, `iboot`, `nand`, `nand-overlay`, `usb-tcp-addr` (host:port of
usbmuxd-qemu's QEMU backend; empty = no cable), `usb-attached` (bool, default on while there
is a host bridge; settable at run time: the PMU's cable level and USBINS/USBREM event, the OTG core's session-valid
bits, and the bridge link dropped on a pull and redialled on a plug), `guest-package`,
`gles-debug`, `wifi` (bool, default on: the 88W8686; off = an empty SDIO slot), `wifi-mac` (the card's EEPROM
MAC, the unit identity's; FirmwareKit's device.lock.json `machine` carries it; unset = 00:1b:63:45:1e:01 on every
unit), and the read-only
`gles-rejects`.

A GL device: `firmwarekit create --catalog CATALOG --id n45ap-3A101a --ipsw
~/Developer/qemu-ios-files/ipod1g/iPod1,1_1.1_3A101a_Restore.ipsw --out OUT` (CATALOG: LightTouchMac's `LightTouchMac/Resources/firmware-catalog.json`;
`--guest-tools DIR` unless it is the app bundle's `firmwarekit`) writes OUT/{nand,iBoot.bin,nor.bin,device.lock.json}; boot it
with those in place of the set's files, or LightTouchMac's `swift run --package-path tests/sessions sessions single OUT`. Keep the
guest awake in a test (a tap on an empty spot every 15-20 s): it does not wake from sleep yet.

Traces (`-trace NAME`): `ipod_touch_lcd_log`, `ipod_touch_multitouch_log`, `s5l8900_fmc_log`, `s5l8900_adm_log`, `ipod_touch_timer_log`, `ipod_touch_clock_log`.

## Models: reused, varied, ported, new

Classes as in LightTouchMac `docs/fidelity-ledger.md`: R register-level, H high-level emulation of what
the block does, P a documented quirk/patch, S stub.

| Component | Model | How | Class |
|---|---|---|---|
| CPU, VICs, RAM, SRAM | arm1176, two `pl192`, 128 MiB at 0x08000000 | shared, as-is | R |
| Bootrom + LLB stubs | vrom + jump-table stubs at LLB_BASE (+0x80 verify, +0x100 decrypt) | ported from devos50 | H |
| 8900 image engine | `8900` v1.0 format-3 payload decrypt (AES-128-CBC key 0x837) behind the decrypt stub | ported | H |
| NOR | `pflash_cfi02` on `-drive if=pflash` | shared QEMU model | R |
| Timer | `ipodtouch.timer`, `irqlatch=0xF8`, `freq-hz=12000000`; timers 0-3 unmodeled (logged) | variant by property | R (timer 4) / S (0-3) |
| Clock | `ipodtouch.clock`, `s5l8900=on` reset presets | variant | H |
| SYSIC / power controller | `ipodtouch.sysic`, `direct-boot`, epoch from the staged iBoot (`it_iboot_epoch`), `s5l8900` mask semantics (+0xC down, +0x10 up), 7 GPIO groups | variant | R |
| GPIO | `ipodtouch.gpio`, 0x20 pads | variant | R |
| Chip ID | `ipodtouch.chipid`, `word1/word2` | variant | R |
| UART x5 | `exynos4210.uart`, `s5l8720-irq`; optional `tx-char-ns` pacing (off) | shared | R |
| SPI0-2 | `ipodtouch.spi`, `s5l8900=on` (no TXCNT, write-to-clear TXEMPTY/RXREADY, 4-bit FIFO counts), `peripheral=` | variant (`set_spi_base` gone on all boards) | R |
| LCD panel (SPI1) | `s5l8900.lcdpanel`: ID bytes only | new | S |
| Multitouch (SPI2) | shared Zephyr2 model, ATN group/bit from the board; the iPod frame calibration (`mt_profile_ipod`, fitted on 3.1.3 and 1.1 from GraphicsServices' tap points: every tap on target) | variant | H |
| CLCD | `ipodtouch.lcd`, `s5l8900=on`: window 1 at 0x58, window 2 at 0x70, +0x14 enable, +0x18 status/ack | variant | R (windows, irq) / H (blend, palette, VIDCON stored only) |
| AES | `ipodtouch.aes`, `addr-offset=0x80000000`, `s5l8900-compat` (devos50's UID/key-schedule convention) | variant | H |
| SHA1 | `ipodtouch.sha1`, hardware buffer readable | shared | R |
| FMC NAND + ECC + ADM | `s5l8900.fmc` (base + overlay page store, erase markers, program = AND), `s5l8900.nand-ecc` (stub), `s5l8900.adm` (the ADM firmware's command interface: 0x200/0x300 read, 0x400 multi-bank program, 0x500 program, 0x600 erase; FTL metadata in data3; result mailbox +0x30 with clean-page status) | ported, command set completed | R (store) / S (ECC) / H (ADM firmware) |
| USB OTG + PHY | `synopsys` OTG with the 8900 hwcfg and `usb-tcp-addr`, `ipodtouch.usbphys` | shared | R (device mode to usbmuxd; the core's reset ConIDStsChng, GOTGCTL ID/session status, the interrupt line on GAHBCFG, EP0 PktCnt) |
| DMA | two `pl080` | shared QEMU model | R |
| I2C0 lis302dl, I2C1 pcf50633 | shared; PMU `shutdown-reg=0x0c` (1.x: 0x0a is the fourth IRQ mask), cable level on MBCS1 (`usb-status-reg=0x4b`, `-bits=0x03`), the PCF50633's BCD calendar at 0x59 (`rtc-bcd`, host UTC), the backlight on LEDENA (`backlight-enable-reg=0x29`, `-bit=0x01`, `backlight-level-reg=0`: on/off only) | variant | H (R: RTC, backlight enable) |
| SDIO host | `ipodtouch.sdio`, the `mrvl` card link and its `card-irq` | shared | R |
| Wi-Fi card | `mrvl8686` (Marvell 88W8686): registers, download, EEPROM (the machine's `wifi-mac`), interrupt register; firmware answered in C | new | R (SDIO) / H (firmware) |
| TVOut (mixer1/2, sdo) | `ipodtouch.tvout` | shared | S |
| MBX (GPU) | the 2G's `ipodtouch.mbx` (ids, MMU handshake, interrupt mask/status/clear, the software interrupt), interrupt 0xC; no engine (GL goes to the host bridge) | shared | R (interrupt block) / H (idle, no engine) |
| Guest services | QEMU_CALL cp15 register: GL bridge, guest package | shared (`guest-gles.c`, `guest-package.c`) | H |
| Spare I2S port, MPVD | RAM-backed windows | new | S |
| H.264 decoder | `s5l8900.h264` (ipod_touch_h264.c): one job a picture, decoded by libavcodec from the guest's own reference planes | new | R (registers) / H (decoding) |
| Camera interface | `s5l8900.camif`: a picture from memory scaled, turned and changed in format on its way back (2.x's movies); no camera, so capturing never ends | new | R (memory to memory) / S (camera) |
| JPEG codec | `s5l8920.jpeg`: answers, and refuses every decode, so Photos decodes in software | shared | S |
| Audio codec engine (AMC 1.0) | `s5l8900.amc`: MP3, AAC, HE-AAC and ALAC decoded by libavcodec behind the DSP program's contract | new | R (registers) / H (DSP) |
| Edge IC | shared | shared | H |

## Debts (each also a row in LightTouchMac `docs/smoke.md`)

1. **USB wrangler ordering (P)**. AppleS5L8900XUSBWrangler::start calls
   `addNotification` for the PHY and stores the notifier at `this+0x6c` afterwards; `addNotification`
   calls phyRegistered synchronously for a PHY already published, and phyRegistered calls `remove()`
   through the NULL field. Nothing in hardware decides the order: between the two starts neither driver
   waits on an OTG or PHY register (the PHY's start is `IODelay(200 us)` plus clock/power-gate calls;
   the wrangler's only wait is its interrupt source, i.e. the VIC, which waits for AppleARMCPU's
   initCPU, which waits for the power controller's `function-cpu_idle`, which waits for the clock
   controller's matched state). The PHY needs one of those links, the wrangler four, and the IOKit
   config-thread pool runs the PHY's job first; the order is identical at `-icount shift=1/3/7` and with
   `io=0`. So there is no latency to model. The old quirk hid the PHY, which left the wrangler without
   one: its `setPowerState(0)` (sleep and shutdown) dereferenced it. The quirk is now a guard in
   phyRegistered (`cmp r0,#0; ldrne r3,[r0]; blne <ldr pc,[r3,#0x54]>`), found by its instruction
   words once the kernelcache is in RAM, so the wrangler takes its PHY as the asynchronous path would.
   P-class guest patch; the real fix is whatever makes real IOKit order these, which is not hardware.
   **Audio driver messages (P)**. AppleWolfsonAudio's interest handler on the root domain (1.1 to 1.1.5) clears
   the word after any message's argument, and the argument of the one kIOPMMessageFeatureChange a boot sends
   late ("DisplayDims") is the root domain: its retain count goes to 0 and its next release panics, with an empty
   message. The driver registers after that message when the CPU runs at 125 MIPS or more, before it at 31 or less
   (`-icount shift`), and a slow host is that slow while it translates cold code: the x86_64 slice under Rosetta
   panicked in every boot (LightTouchMac issue 149). The store is made conditional on the message it is for.
   Neither has a hardware latency behind it; to see the panic on an Apple silicon build, take the patch out and
   run with `-accel tcg,one-insn-per-tb=on`.
2. **NAND store (R) and the stores it runs on**. The FMC/ADM now implement the FTL's whole command set:
   the multi-bank program 0x400 (the FTL's context flush; each page streams 2048 bytes then a 16-byte
   pad descriptor, per the driver's DMA list), block erase 0x600 (overlay pages dropped, a
   `blk<N>.erased` marker hides the base block), erased pages read all ones and report clean (0xFE in
   the ADM result mailbox, which the driver turns into the FTL's "found clean page"), and a program
   ANDs into the page, logging any program of a page that is not erased. devos50's public image cannot
   be consistent with that: its FTL context says the next context page is page 0 of the context block,
   which holds the map tables, and its filesystem sits in the FTL's free pool, so the first flush
   programs 440 non-erased pages and lockdownd gets EIO. On a store with real spares and the FTL's own
   blocks kept free (FirmwareKit N45NAND's layout, plus a VFL context the VFL accepts) a Settings change
   survives a clean power-off and the next boot, and after a hard quit the FTL's restore succeeds; the
   3A101a root volume is unjournaled HFS+ with no fsck at boot, so what a hard quit leaves is a
   filesystem-level question (see LightTouchMac smoke #12).
3. **AES compatibility convention (H)**. `s5l8900-compat` reproduces devos50's UID key convention
   (decrypt schedule, direction from the second KEYLEN write) because the public image set was built
   against it; the real UID is unknown. Real-device keys would replace this.
4. **CLCD VIDCON/blend registers (H)**: stored and echoed, not interpreted; the palette and window-2
   alpha are ignored. Window 2 shows only until window 1 has a base.
5. **RAM-backed windows (S)**: the spare I2S port and MPVD (MPEG-4 movies) accept and return whatever is written;
   nothing plays through them. H.264 is `s5l8900.h264` (ipod_touch_h264.c), the audio codec engine `s5l8900.amc`.
7. **Timers 0-3 (S)**: touched by the kernel, logged, never fire.
9. **Deep sleep and resume (S)**. `pmu go hib` ends in `ml_arm_sleep` (a `b .` with IRQ/FIQ masked,
   0xc005a6d0 in 3A101a): on silicon the PMU removes AP power and a button brings it back through the
   bootrom and LLB into the kernel's resume path. None of that exists here (no LLB, no power-cut
   model), and the buttons drive only their GPIO pads, not the PMU wake source the DT names
   (`button-wake`: PMU interrupt 0x0a, `'STAT'` 0x100).
8. **Panel/backlight (H)**: `s5l8900.lcdpanel` answers ID reads only. The PMU's backlight is the PCF50633's
   LEDENA (0x29 bit 0): iBoot-204 sets it before the logo (LEDCTL 7, LEDOUT 0x22, LEDENA 1) and 1.x clears it
   when the display sleeps (4B1's lock: LEDOUT 1, LEDDIM 1, LEDENA 0), so `qemu_ios_ui_display_sleeping`
   reports the 1G asleep. LEDOUT (the 6-bit LED current, 0x01-0x2c across 4B1's slider, 0x05 at auto-brightness)
   is not rendered: pixels scale by the level/255 and a current that low would make every screendump black.
10. **Wi-Fi MAC and the UDID (R)**. iBoot-204 fills `arm-io/sdio`'s `local-mac-address` from nvram `wifiaddr`
   only (its SysCfg fallback, 0x18000660, is `movs r0, #0; bx lr`), and FirmwareKit's N45NOR now writes it;
   the card's EEPROM carries the same MAC (`wifi-mac`, from device.lock.json). The 1G has no Bluetooth (no
   `arm-io/uart3/bluetooth` node), so lockdownd's UDID is SHA1(serial + Wi-Fi MAC + ""), which is FirmwareKit's
   n45 identity UDID; Settings > About shows the identity's Wi-Fi address.
11. **iBoot-204.3.16's NAND (P, FirmwareKit)**. 4B1 (and by version 4A93/4A102) pass miu_init with the
   read-off epoch 3, then iBoot's WMR (FIL `C003`) refuses the store N45NAND writes for 3A101a's (`C002`):
   `[WMR:ERR] read only version (1, 0)`, `no signature or no production format`, `NAND failed
   initialisation`, `root filesystem mount failed`, recovery mode (the iTunes screen; USB 05ac:1280).
   Seen with `debug-uarts=3` in the NOR nvram (4B1's iBoot prints nothing without it).

## Files

`hw/arm/ipod_touch_1g.c`, `include/hw/arm/ipod_touch_1g.h`, `hw/arm/s5l8900_{fmc,nand_ecc,adm,lcd_panel}.c`
and headers, `hw/arm/Kconfig` (`IPOD_TOUCH_1G` selects `IPOD_TOUCH_2G`), `hw/arm/meson.build`,
`configs/devices/arm-softmmu/default.mak`. Shared-model property additions are in the models named above. The GL device bake is
FirmwareKit's N45 recipe (`N45Recipe.swift`); the front end is `contrib/it-gles/gles1x.c` (`build-gles1x.sh`).
