# iPhone 4 GSM (n90ap, S5L8930 "A4"): `-M iPhone-4`

The third board on the A4 machine (`hw/arm/ipad1.c`, `a4_n90`). It shares almost everything with N81
(`../n81/README.md`): the portrait 640x960 Retina panel, the N1 digitizer, kboot only, and K48's NOR grafted
into the DT. It adds 512 MiB of DRAM, the iPad's CS42L61 codec and Mikey, the HDQ gas gauge (bq27540,
1420 mAh), Bluetooth on uart3, and a baseband. iOS 4.2.1 (8C148) boots to an activated lock screen
("No Service") and the home screen. Touch, Wi-Fi, usbmux/AFC (DeviceClass iPhone), and clean power-off
with persistence all work.

The shared graphics bridge renders the native Maps grid on 10A403 using
vertex-array objects, direct program uniforms and the GL 2.1 vertex-emission
adapter. The focused renderer regressions cover these operations.

## What runs

- 512 MiB: the machine's DRAM and its iBoot mirror come from the board. CDMA's memory-vs-FIFO test reads
  the `dram-size` property (default 256 MiB), and the IOP core's DRAM window follows its `dram` link.
  firmwarekit's KBoot puts memSize, vram and pram at the top of 512 MiB (`BOARDS["n90"]["dram"]`).
- Baseband: the DT keeps its `baseband` node (`compatible baseband,n90`). The machine's `baseband`
  property (default off) rewrites that node's `compatible` to `none` in the staged kboot DT at every
  reset, so nothing matches it and nothing waits on a silent radio. The cell stream's modem turns it back on
  with `baseband=on`. spi2 (BasebandSPI, IFX protocol v2, MRDY/SRDY GPIOs) is the stock controller with
  nothing on the bus; its model belongs to the cell stream. With the node unmatched, CommCenter runs and
  the status bar shows "No Service".
- Wi-Fi: the BCM4329 CIS reads `s=B1` / `P=N90 V=u`, so AppleBCMWLAN takes its "N90 USI - 4329 B1"
  personality (n90.bin 4.221.38.1, bcm94329OLYMPICN90U.txt). With an empty P= it fell back to the default
  personality and never downloaded firmware. It joins `qemu-ios` and DHCPs.
- Touch: `multi-touch,n90`, the N1 driver and Common.mtprops' N1F55 firmware, exactly as on N81
  (`mt_profile_n81`, `mt_tx_fifo` 64 KiB).
- Activation: the 8C148 offline-activation hook from the iPad and N81. The iPhone's lockdownd is the same
  binary (SHA-256 60597aa3...).
- Power-off: N81's knob (SpringBoard is portrait-only). The halt comes 18-40 s after the request, so the
  board's watch is 60 s (`pwroff_watch_ms`).
- Sound: the ring/silent switch rests at ring. GPIO inputs idle high, and on this board high is silent, so until
  2026-10-06 every system sound was muted (no PCM ever reached i2s0, on 4.2.1 and 6.0b1 alike).
  `regress.py --machine iPhone-4 --checks audio` hears the boot beep, unlock, lock and unlock (8C148 and 10A5316k).
- I2C: PMU (0x74, IRQ 0x0d), CS42L61 (CS42L58 register file, 0x4a), AK8975B (0x0c, the DT's `compass1`
  node), Mikey (0x39) on i2c0; LIS331DLH (0x19) on i2c2.

Verified 2026-10-04: `tests/ipad1/regress.py --machine iPhone-4 --device DEV --checks
boot,persist,usbmux,afc,wifi`, all PASS.

App install, 2026-10-04 (FirmwareKit kboot `n90ap-8C148` device, guest package with gles-public 81c8124a35 as an
offer): `regress.py --machine iPhone-4 --checks app --guest-package OFFER` PASS. AppSync installs the harness through
installation_proxy, installd lists it, the agent launches it frontmost, and its GL triangle draws through the bridge
with no refusals.

## iOS 5.1.1 (9B206)

Verified 2026-10-05 on the kboot pipeline (`~/Developer/qemu-ios-files/n90/fw/prepare.sh 9B206`, the N81 by-hand
pipeline with n90 paths; activation through fw-a4's `lt_activate` hook; guest package serial 15):
- `regress.py --machine iPhone-4 --checks boot`: PASS. Activated, Setup Assistant's first page.
- `usbmux`, `afc`, `persist`: PASS.
- `wifi`: PASS run alone. In the four-boot run it timed out waiting for a lease once.
- `tests/ipad1/app-install.py --machine iPhone-4`: all PASS. AppSync install; walks iOS 5's Setup Assistant
  ("Set Up as New iPhone" ... "Start Using iPhone"); launch; the Harness GL fixture on the panel (50% fixture
  colors, no bridge refusals, Harness "PASS GLES pixel readback" and "PASS GLES framebuffer/draw/present API");
  guest power-off.
- The fixes it took were in the harness, not the models. The panel can sleep during the install, so the walk
  wakes it before sliding. The syslog relay closes mid-run on 5.x, so the Harness report is also read from its
  own Documents/results.log over house_arrest.
- Without a camera node, CLTM logs "could not find camera service" every 5 s (`camera=off`).

## iOS 6.1.3 (10B329) and 7.1.2 (11D257): what breaks (2026-10-05)

1. Fixed: boot_args.Version. 6.x reaches pe_identify_machine's "Epoch Mismatch" string with movw/movt,
   so firmwarekit's KBoot read Version 0 and the kernel panicked before the console came up. Now 3 (08a698c2f1).
   FirmwareKit's KBoot.swift has the same scan (LightTouchMac a4-n81 6233871).
2. Fixed: PA 0. In early init both kernels ml_io_map PA 0 (ml_vtophys of gPhysBase, no longer V=P) and copy
   the reset and exception vectors there. The machine had nothing at PA 0, so the copy took an external abort
   ("sleh_abort at interrupt context"). Past the boot ROM, PA 0 is now an alias of DRAM's first page, which
   these kernels leave out of the image (they link at 0x80001000).
3. Fixed: NVRAM. iBoot-1537/1940 hand NVRAM to the kernel as `/chosen/nvram-proxy-data` (8 KiB, which N90
   has no NOR for). The IPSW DT reserves it zeroed, and IODTNVRAM::initNVRAMImage loops forever on a
   zero-length partition. That was the busy CPU after AppleKeyStore. firmwarekit's KBoot now fills it with an empty
   CHRP image (2 KiB "common", the rest "free"). 7.1.2 then runs IOKit through Wi-Fi, USB and the N1
   multitouch.
4. 6.1.3 now prepares end to end, keybag one-shot included, and boots to launchd and SpringBoard, but the panel
   stays dark. backboardd, 6.x's render server, crash-loops in the GL front end:
   - First, QuartzCore sends `-[EAGLContext getMacroContextPrivate]` (5.x's selector was GetMacroContextPrivate).
     It is answered now.
   - Then gles-public finds no dispatch layout on 6.x ("dispatch layout from none: 0 slots"). There is no
     `__GLIFunctionDispatchRec` @encode in the 6.x shared cache, and the trampoline decoder doesn't know 6.x's
     OpenGLES. So the macro context's table is empty and QuartzCore jumps through NULL during the IOMFB swap.
     This is the 6.x GL dispatch work.
   - There is no guest-package family for 10*, so no it_boot or agent.
5. 7.1.2 needs a 1664 MiB system partition (`SYSMIB=1664`; its rootfs is about 1.5 GB). fw-a4's lt_activate
   fails on 7.1.2's lockdownd, so the device is baked without activation (`prepare.sh 11D257 none`).
   - The reboot loop right after /private/var mounted was the bake's rw root fstab. 7.x's launchd cannot
     `mount -uw /` (mount_hfs: Operation not permitted), so it reboots. `ipad1_rootfs.py build --ro-root`
     (`RO_ROOT=1 prepare.sh`) keeps the stock ro root; launchd then runs, Unactivated.
   - Found by baking /.launchd_log_shutdown and /.launchd_log_debug and reading /var back off the NAND.
   - Then backboardd crash-loops on the same GL dispatch gap as 6.1.3 ("dispatch layout from none: 0 slots";
     SIGSEGV at 0 in QuartzCore).
6. Fixed: the 6.x GL dispatch layout. The 6.x and 7.x shared caches carry `{__GLIFunctionDispatchRec=^?^?...}`
   with no field names: 914 slots on 6.1.3. gles-public now takes the count from that @encode and names the
   slots by decoding the stock OpenGLES's exported trampolines, found through its symbol table in the cache's
   shared __LINKEDIT. The front end replaces OpenGLES, so dlsym would only find its own exports.
   - The decoder needed two 6.x shapes. The TLS context load (`ldr r0, [r0, #0x78]`) is not the GC, and the
     float trampolines keep the context in sb (r9).
   - 301 of 914 slots are named, and CoreAnimation's calls land on them.
   - 6.1.3 `regress.py --checks boot` now PASSES: Activated, Setup Assistant's first page on the panel, GL
     bridge refused nothing. backboardd's console is not SpringBoard's, so the GL-path line is also taken from
     the host's log.
7. 7.1.2 with `RO_ROOT=1` and the shim boots to iOS 7's Setup "Hello" screen and its language list, drawn
   through the GL bridge: 1035 slots, 316 named.
   - CoreAnimation fences every frame with glFenceSyncAPPLE (slot 779, 1024 calls before Setup).
   - APPLE_sync is now in the name table as ids 912-918, exported by 6.x and 7.x OpenGLES. The front end answers
     it locally: the host finishes every call before the next, so a fence is signaled as it is made.
   - The bridge refuses nothing on 7.1.2.
   - Since resolved (see the 7.1.2 results below): regress's Setup walk for iOS 7, activation
     (lt_activate fails on 7.1.2's lockdownd), a guest package for 10*/11*, and the 6.x Wi-Fi lease.
8. 6.1.3 Wi-Fi: the driver comes up ("setupDriver(): Succeeded") and joins, with the split CDC length and
   "cap" handled. With wlan.log.level=7, the DHCP offers are seen arriving ("Rx ... UDP sport 67 dport 68").
   - A boot with usbmuxd attached got its lease (10.0.2.15 at 26 s).
   - regress's wifi check boots without USB. There, two of two runs never took an offer, and the NetManager's
     10 s IP window ran out.
   - Resolved: the guest did lease. 6.x logs the lease with two spaces ("receivedIPv4Address():  Received"),
     and under host load the NetManager window expired after the lease. The check now matches either spacing
     and also accepts a DHCP ACK in the slirp pcap. 7.x also needed the full 52-byte WL event header
     (`WL_EVENT_MSG_LEN`).

## iOS 6.0-6.1.3: results (2026-10-05)

FirmwareKit `n90ap-10A403`, `-10A523`, `-10B144`, `-10B146` and `-10B329` (catalog entries on LightTouchMac a4-n81
51f27b1). Each was created fresh, then `tests/ipad1/app-install.py --machine iPhone-4` ran on it:
mux, AppSync install, lock, the Setup walk, icon, launch, GL (about 50% fixture colors, Harness "PASS GLES pixel
readback", no bridge refusals) and guest power-off all PASS on every build.
- Two fixes from fw-a4 were needed: AppSync answering 6.x's MIS signing-identity and entitlement keys, and the
  content-protection bit on the data volume.
- The harness retaps the GL fixture once. The first tap is sometimes dropped while the app is still settling.
- 6.1.3 by hand (`prepare.sh 10B329`) passes the same run.

## iOS 7.1.2 (11D257): results (2026-10-05)

FirmwareKit `n90ap-11D257` (LightTouchMac a4-n81-6x 6479bd5: system_mib 1664, ro root, data-ark activation
FactoryActivated, cell's k48-ios7 seed baked in). `tests/ipad1/app-install.py --machine iPhone-4`: mux, install,
lock, setup, icon, launch, gl (31-51% fixture colors, Harness "PASS GLES pixel readback", no refusals) and
shutdown all PASS. What it took:
- it_seal: the ro root keeps its job, so it halted every boot. It now seals once, keyed on /private/var/.it_sealed.
- /chosen mac-address-wifi0 / -bluetooth0: 7.x's MobileGestalt reads the MACs there. Zero MACs gave a UDID
  (SHA1 of serial + MACs) that didn't match the lock's, so mux looked for a device that never came.
- Scaler block version 0x20007: 7.x's AppleM2ScalerCSC reads tiled-buffer support from a (SoC, version) table,
  and its 0x20002 row has none. Every scaled EAGL layer is tiled, so the 1x app's layer stayed black.
- GL front end: 7.x never sends the notification that releases a conditional scaler transfer. Once tokens drop
  with no release seen, transfers are issued as they are recorded.
- gles-host samples 7.x's 'LA88' text surfaces.
- app-install walks iOS 7's Setup: rows advance on the language and country pages, "Don't Add Passcode",
  "Get Started".
- An afc_file_open failure right after a slow mux was regress's wait_mux pairing again on every 5 s poll while
  7.x's escrow pairing took longer than that (fw-a4's 0a4883c65a raises the poll timeout to 30 s).

5.x note: with no baseband, 5.x reports its USB serial (UDID) as all f's. A lock UDID then never matches, which
looks like a silent lockdown. Strip identity.udid, or boot with `baseband=on,imei=` (the cell stream's modem).

## How to boot

As N81 (`../n81/README.md`, "How to boot"): `firmwarekit create --id n90ap-8C148`, with `n90` paths. Assets are in `~/Developer/qemu-ios-files/n90/`. Apple's IPSW
iPhone3,1_4.2.1_8C148 has md5 93957e7b...; its real SHA-1 is 366b28e9..., not the b8b485c1... api.ipsw.me lists.

```
build/qemu-system-arm -M iPhone-4,kboot=$N/dev1/kboot.bin,nand=$N/dev1/nand,nand-overlay=OV,nor-rw=OV/nor.bin \
  -display none -serial file:serial.log -qmp unix:/tmp/n90.sock,server,nowait
```

Gates: LightTouchMac's `swift run --package-path tests/sessions sessions single $N/dev1` on a `firmwarekit create
--id n90ap-BUILD` device (`tests/ipad1/regress.py` and `tests/fresh-device.sh`, which these were, are retired;
see git history at 5508b504b8).

## Models

As N81, plus:

| Component | Model | How | Class |
|---|---|---|---|
| DRAM 512 MiB | board `dram_size`; CDMA `dram-size`; IOP core window from its `dram` link | variant (board data) | R |
| HDQ gas gauge (uart5) | the iPad's bq27545 model, 1420 mAh | variant | H |
| CS42L61 + Mikey | the iPad's | shared | H |
| Ring/silent switch (buttons/ringerab, GPIO 0x004) | an active-high pad (its DT function flags 0x100; K48's are active low) held at ring; `ring-switch=on` is silent, settable at run time | board data | R |
| Baseband (spi2, GPIOs) | DT node unmatched by `baseband=off`; the controller with nothing on it | P (until the cell stream's modem) | S |
| Compass | AK8975B at 0x0c (`compass1`, identity orientation); the DT's akm8973s (0x1e) and second AK8975B (0x0d) find nothing | shared | H |
| PWM (0x83500000) | `s5l8920.pwm` (`hw/arm/s5l8920_pwm.c`, the 3GS's block): channel 1 (4.x/5.x DT pwm/vibrator) runs the vibration motor (`qemu_ios_ui_vibrator`); channel 2, the camera strobe, unwired | shared | H |
| Vibration motor, 6.x/7.x | their DT moves it to the D1815 (pmu/vib-pwm): AppleD1815PMUPWM sets the PMU's PWM (0x6e enable, 0x6f duty, stored only) and raises the motor driver's enable, GPIO 0x0e07, for each buzz; that pin is the motor's second drive | board data | H |

## iOS 6.0 beta 1 (10A5316k)

Prepared by FirmwareKit as N81's beta (docs/n81 "iOS 6.0 beta 1"; LightTouchMac guestdev-n81-6b1 row n90ap-10A5316k,
recipe 1, the modem on as every n90 boot): IPSW SHA-1 adc3ec213dd10dad9e6cf5f89029a4e6aa115a35 (890,697,287 bytes)
inside archive.org's Apple_iPhone_Firmware "Apple iPhone 3.1 Firmware 6.0 (6.0.10A5316k) (beta)/media_ipsw.rar";
theapplewiki's SundanceVail 10A5316k (iPhone3,1) keys verify 18 of 18; BuildManifest and Restore.plist name 10A5316k
and iPhone3,1. With the clock pinned (`rtc-epoch`, 2012-06-16): regress usbmux, afc, persist PASS; app-install
(Setup walked, install, launch, power-off) PASS; ca_ogl off and no GL app, as N81's beta.

## iOS 7.0 beta 1 (11A4372q)

FirmwareKit `n90ap-11A4372q` (LightTouchMac n90-7b1; 11D257's recipe plus `rtc_epoch` 1371297600, 2013-06-15 12:00
UTC; status user_ipsw). IPSW: archive.org iOS_Firmware_Exhibit_Collection `iPhone3,1_7.0_11A4372q_Restore.ipsw`,
SHA-1 86d8140538bc715a81f6eb1b84d1fc647f115f67 (1,147,045,272 bytes; BetaArchive's copy in Apple_iPhone_Firmware has
the same SHA-1); theapplewiki keys verify 17 of 17; BuildManifest names 11A4372q, 7.0, iPhone3,1, n90ap.
app-install (`--boot-timeout 1400 --gl-tap 0.5,0.165`): mux, install, lock, Setup walk, icon, launch, GL, power-off
PASS; also from a saved post-Setup overlay. The guest clock stays at 2013-06-15 throughout. regress persist, usbmux,
afc PASS; boot fails here only on the 7.x it_boot line (`it_boot: package 16 (read-only root)`, minutes into the
boot), which fw-a4-n90-7's d1531148e6/35714b76d2 handle: with that regress, boot PASS (Setup's first page, lockdown
7.0 FactoryActivated).

What differs from 7.1.2:
- **It expires.** lockdownd's `check_build_expired` compares `time()` with 0x51ef1901 (2013-07-23 23:55 UTC) on a
  Beta ReleaseType. Past it the state is Expired, the brick goes on, and `expiration_callback` ("This milk smells
  bad") makes installation_proxy answer ServiceProhibited. `rtc-epoch` pins the D1815 clock and the agent's clock
  offset (op 0x165), as on 6.0 beta 1.
- **timed.** timed took NTP over Wi-Fi to 2026. On a machine with `rtc-epoch` the user netdev answers every NTP
  client request itself (net/slirp.c `slirp_ntp_reply`, any server, IPv4 or IPv6) with the pinned clock running
  from power-on, as the PMU's RTC and the baseband's NITZ tell it, so timed keeps automatic time on and the date
  holds. FirmwareKit used to seed com.apple.timed instead (`TMAutomaticTimeEnabled` and `TMAutomaticTimeOnlyEnabled`
  false, `DisableAutomaticTime` true; the switch alone was not enough, since timed (6.0b1 CoreTime-77) honors it
  only once its cache says the clock was set). That kept the date but made timed drop every time-zone change,
  lockdown's included: 6.0b1 applies a zone only when `TMAutomaticTimeEnabled && !DisableAutomaticTime`, 7.x when
  `TMAutomaticTimeZoneEnabled && !DisableAutomaticTime`. With the agent running, its clock sync (op 0x165, about
  once a second) puts the pinned date back as well, which had hidden the 2026 jump.
- **Activation.** lockdownd turns the brick state on for a data ark without `-BrickState` and lifts it only for a
  valid activation record ("not a valid product for Factory Action"); Setup's `isBricked` then sends it online to
  activate. FirmwareKit seeds `-BrickState` false for a dated recipe ("factoryactivation unbricks by default").
- **GL.** OpenGLES exports glDrawArraysInstancedAPPLE, glDrawElementsInstancedAPPLE and glVertexAttribDivisorAPPLE
  (export entries only; they map to the EXT rows).
- **Setup.** With live internet the Apple ID page sometimes ignored "Skip This Step" while its spinner ran (one run
  in three). app-install walks a dated device's Setup offline (restrict=on): Setup says once there is no connection
  (Continue) and shows no Apple ID page. The harness's Wi-Fi has no web proxy at 10.0.2.100:3128 (the PAC's first
  choice), so the guest ARPs for it before every direct connection; the app serves that proxy.
- **First boot.** A data-migration bar for 3-4 min before Hello; app-install uses regress's 7.x color floor.
- "Sandbox: ... application requires container but none set" lines for system apps (Mail) appear on every 7.0b1
  boot, passing runs included; they do not stop the Harness.

## Guest debugging

7.1.2 11D257: gdbstub + lldb with kernel and userland symbols PASS (`tests/ipad1/debug-check.py`; the cache's local symbols are `<redacted>` on 7.x). No debugserver: iOS ships none, and the 7.1 DeveloperDiskImage is not on this host. See [../guest-debug.md](../guest-debug.md).

## Debts

0. ~~**GL apps draw black (4.2.1).**~~ Fixed by gles-public 81c8124a35 (fw-a4 e9d82647fb). On these Retina
   boards a legacy 1x app's QuartzCore scales its EAGL surface with the M2 scaler: it queues
   `IOSurfaceAcceleratorConditionalTransferSurfaceWithSwap` and releases it by accelerator ID through
   `-[EAGLContext sendNotification:forTransaction:onLayer:]`, which the stock SGX engine turns into a kernel
   signal. The front end now rebinds that call, records CA's transfer and issues it unconditionally
   (`TransferSurfaceWithSwap`) after `glFinish`. `regress.py --checks app` (with the package as an offer) installs
   the harness, launches it and taps "GL: rotating triangle": the triangle draws (4 colors, 35 bridge lines) and the
   bridge refuses nothing.

1. **Baseband** waits on the cell stream (spi2 IFX protocol, modem core). Today the node is unmatched and
   the device shows "No Service".
2. **Absent parts**:
   - ~~The gyro~~: the L3G4200D model, as on N81 (its debt 5).
   - The ALS/prox ct700 (i2c0 0x29): AppleCT700 logs "Probing hardware failed" and stays out, so there is
     no auto-brightness and no proximity blanking on calls. A model is a TAOS-style register file (command
     byte 0x80|reg) plus `als-calibration`/`prox-calibration`, which iBoot fills from syscfg and the driver
     checks for a signature and limits. Deferred (2026-10-05) until calls want proximity.
   - The Highland Park voice processor (AUD10: i2c0 0x3e, uart6, i2s2) passes probe and start with nothing
     behind it. Its message protocol (firmware download, routing, algorithm parameters) is only exercised
     on a call's audio route. Deferred, since calls carry no audio.
   - The GPS (bcm4750 on uart4): a measurement engine whose binary protocol Broadcom's GLL, linked into
     locationd, drives down to correlator data; out of reach for now (docs/baseband/gps.md). The 3GS's
     receiver, inside its modem, is modeled.
   - The cameras: `camera=on` has the ISP model, back and front (photos on 5.1.1), off by default; N81's debt 4.
3. ~~Compass~~ (2026-10-10): the unit's AK8975B (0x0c) is modeled in place of the AK8973 that stood in for it,
   and the accelerometer's z no longer reads -z (debt 4). CoreLocation reads 90 and 200 within 2 degrees face up
   and upright on 4.2.1 (the compass scenario of LightTouchMac `sessions phone`). The stand-in had also put 4.2.1
   locationd on its AK8973-only offset-DAC path. 7.x is unchecked: its read-only root takes no probe.
4. ~~Accelerometer mounting~~ (2026-10-04, z 2026-10-10; from the DT, 2026-10-20): the board carries its DT
   accelerometer orientation (`accel_dt`), and the part reads as `ios_dt_mount` derives from it: x reads -y,
   y reads x, z reads z. With -z the guest took face up for face down, which showed only as CoreLocation's
   heading mirrored face up. Safari turns with `accel-orientation` 1/3/4 as on hardware.
5. All of N81's debts apply: no iBoot or NAND boot, K48's 16 GB NAND geometry, K48's panel ID. Touch is
   calibrated (N81's debt 7, the shared `mt_profile_n81`).
6. **7.x boots saturate the emulated A4 CPU for about 2 minutes** (measured 2026-10-06 on 7.1.2 with
   `imgtools/lldb/xnu.py` plus a scratch thread walker; task->threads at task+0x28, thread link at +0x258,
   sched_pri/base/max as int16s at +0x6c). Every 7.x boot starts about 100 daemons. Most run in launchd's throttled
   band (base and max priority 4), and 90-130 of their threads sit runnable around 100-125 s. CPU time goes first
   to datamigrator (first boot only), mobileassetd (boosted), itunesstored and backupd at 28-46. That pushes back:
   - an AFC request: stock afcd is POSIXSpawnType Adaptive, so it starts in the throttled band and the first
     request goes unanswered for about 60 s;
   - any throttled job.
   On real hardware the same scheduling finishes sooner on a faster CPU. The mitigation in place is the host
   waiting for it_boot's report before AFC (regress, app-install, the app's install path). That wait is a proxy
   for "afcd unthrottled", not a direct readiness signal. It holds only because it_boot is throttled like afcd and
   reports once the backlog has drained.
   - POSIXSpawnType Interactive on our jobs broke the proxy, and it was reverted. it_boot reported at lockdown;
     an AFC request ~45 s later went unanswered while 100-127 threads sat runnable and afcd had not run. 7.x
     persist failed 4 of 5 in sessions.
   - Interactive on it_seal alone was no better. The seal halted at 71 s instead of 129-180 s, before the
     first-boot work finished, and persist failed 3 of 6 on the first boot.
   afcd stays stock. Debts:
   - TCG throughput on the A4 (instructions per second against a 1 GHz A4), which is what makes this window long.
     Not started.
   - A direct AFC readiness probe on the host, to replace the proxy.
