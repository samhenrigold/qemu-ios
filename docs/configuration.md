# Machine configuration

A machine's options are QEMU properties; `-M iPod-Touch,help` (or another machine's name) lists most, with their
types. The hardware a board has is always there.

| Property | Values | Default |
| --- | --- | --- |
| `boot-args` | kernel command line iBoot hands over, at most 255 bytes with each `%` counted twice | empty: iBoot's own |
| `osk` | `on`, `off`: type host keys by tapping iOS's on-screen keyboard | `off` |
| `usb-tcp-addr` | `host:port` of the USB host bridge (a Unix socket path on the A5 and A6 boards) | none: no cable on the iPod touch 1G and 2G, the built-in host elsewhere |

`boot-args` and `osk` are fixed when the machine starts.

Read from the environment:

| Variable | Effect |
| --- | --- |
| `IT_TVOUT_READY` | the iPod touch 2G's TV-out block reports its ready bits, which 3.1.3's AppleM2TVOut waits for on SpringBoard's thread |
| `FMSS_PHYSICAL` | the 2G's NAND is physical page files (contrib/ipod-restore), not a generated image |
| `FMSS_ERASE` | infer block erases on a generated image (`tests/qtest/ipod-fmss-test.c`) |
| `IOS_BB_TRACE` | the modem's AT lines and SPI frames on stderr |
| `IT_WIFI_SSID` | the emulated access point's name |
| `IT_GLES_VERBOSE` | the GL bridge's log |

## Boot arguments

`boot-args` is fixed before machine startup. Release iBoots ignore the boot-args NVRAM
variable and format the kernel command line with
`snprintf(gBootArgs.commandLine, 0x100, "%s ", "")`. The literal-pool slot holding
that format's address is found by pattern in the staged iBoot
(`it_iboot_find_boot_args_format`, every iPod touch 2G build from 2.1.1 to 4.2.1) and
pointed at `commandLine`, which is filled with the arguments, `%` doubled, before each
NAND read iBoot makes (its BSS is cleared when it starts). iBoot then hands the kernel
exactly those arguments, on direct-iBoot and SecureROM boots alike. The arguments
become the format, so they are limited to 255 bytes with each `%` counted twice;
longer strings are rejected. An empty value leaves iBoot's own command line.
