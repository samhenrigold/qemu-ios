# The tcp_usb transport

How the emulated iPod touch 2G's USB device controller talks to a host bridge.

This is the **canonical specification**. Two implementations exist, in separate
repositories, and both are expected to track this document:

| Side | Implementation |
| --- | --- |
| Device | `hw/arm/ipod_touch_tcp_usb.c`, `hw/arm/ipod_touch_usb_otg.c` (this repo) |
| Host | `src/usb-qemu.c` in [samhenrigold/usbmuxd](https://github.com/samhenrigold/usbmuxd), branch `qemu-zlp` |

The transport carries USB device-mode traffic over a TCP socket so that
`libimobiledevice` tooling can reach the emulated device. It originated on the
`dfu_s5l8720` branch of the upstream project and was restored and corrected.

## Roles and connection

**QEMU is the client and dials out; the host bridge listens.** The emulator
connects at device realize and retries on each core soft reset, so the bridge
may be started before or after the guest.

A guest that takes its enumerated device off the bus (iOS 7 does for 50 ms,
some 10 s after "Trust This Computer?" is answered) shows up as a core soft
reset with an address assigned. The emulator then closes the link and dials
again half a second later: to the host, a replug.

Configure the emulator with the `usb-tcp-addr=host:port` machine option. An
empty value disables the link entirely.

Note the guest needs roughly 100 seconds of boot before it has programmed the
USB core. Until then every transaction is answered with `NAK`, which is normal
and must be retried rather than treated as failure.

## Framing

Every exchange is a 5-byte packed header, optionally followed by a payload:

```c
struct tcp_usb_header {
    uint8_t  addr;    /* device address; see below */
    uint8_t  ep;      /* endpoint, USB_DIR_IN (0x80) set for IN */
    uint8_t  flags;
    int16_t  length;
} __attribute__((packed));
```

Flags:

| Bit | Name | Meaning |
| --- | --- | --- |
| `1 << 0` | `setup` | payload is an 8-byte SETUP packet |
| `1 << 1` | `reset` | signal USB reset to the guest |
| `1 << 2` | `enumdone` | signal enumeration complete |
| `1 << 3` | `hello` | version handshake (see below) |

The exchange is **strictly host-driven request/response**. The device never
initiates, so IN data only flows when the host polls for it.

- The host sends a header. For an OUT with `length > 0` the payload follows.
- The device replies with a header. For an IN with `length > 0` the payload
  follows.

`addr` in the reply is overwritten by the device with its own `DCFG` address.
That is how the host learns a `SET_ADDRESS` has taken effect.

## Negative lengths are status codes

A negative `length` in a reply is a QEMU `USB_RET_*` code, not a size:

| Value | Meaning | Host behavior |
| --- | --- | --- |
| `-1` | `NODEV` | fatal |
| `-2` | `NAK` | **retry** |
| `-3` | `STALL` | endpoint refused the request |

**`NAK` is the entire flow-control mechanism.** Every endpoint NAKs until the
guest arms it. A host that treats a NAK as an error will not get past boot.

## Version handshake

The host's first exchange must be an **IN request on endpoint `0x7f`** with the
`hello` flag and `length >= 12`. The device replies with:

```c
struct tcp_usb_hello {
    uint32_t magic;            /* 0x42535554, "TUSB" */
    uint16_t version;          /* currently 1 */
    uint16_t reserved;
    uint32_t max_transaction;  /* largest payload accepted in one transaction */
} __attribute__((packed));
```

The host must refuse to proceed if the magic is wrong, the version differs, or
its own maximum packet size exceeds `max_transaction`.

A device that predates the handshake sees an endpoint outside its range and
answers `STALL`, so an old device fails loudly against a new host. A new device
is unaffected by a host that never asks.

### Why this exists

The two halves live in separate repositories and previously agreed on the
transport's constraints only by convention. They disagreed, and the failure was
silent rather than loud — see the size rules below. The handshake converts that
class of mistake into a startup error.

## Transaction size rules

These are the constraints that actually matter, and getting them wrong corrupts
data without any error being reported.

**A transaction cannot exceed `INT16_MAX` (32767) bytes**, because `length` is
an `int16_t`.

**The host must never split one logical OUT packet across transactions.** In the
host->device direction this transport is *transfer-oriented*, not
packet-oriented. One OUT transaction means one complete transfer, and the device
retires the endpoint after each one. A continuation lands in a transfer the guest
already considers finished.

**A zero-length OUT transaction is a ZLP.** It completes the guest's armed
transfer with 0 bytes (and is NAKed like any OUT until one is armed). The device
never invents one: the host sends it exactly when a real host would, i.e. when
its software asks (libusb's `LIBUSB_TRANSFER_ADD_ZERO_PACKET`, or usbmuxd's
explicit ZLP after a write whose length is a multiple of the bulk endpoint's
`wMaxPacketSize`). iOS 4's mux needs that ZLP to find the end of a message;
libirecovery's recovery uploads do not send one, and iBoot does not expect it.

**The device accepts at most the guest's currently armed transfer size.** If an
OUT transaction exceeds it the excess is truncated; the device logs this via
`LOG_GUEST_ERROR` (visible with `-d guest_errors`), but the host will see a
short accept and, if it resends the remainder, corrupt the stream.

**The IN direction is the other way round: the device may answer one request
with less than the transfer contains, and the transfer continues.** The guest
routinely arms an IN transfer larger than the host's request — a mux packet of
32764 bytes against a 16384-byte poll is ordinary — so an IN request returns
`min(armed, requested)` and the endpoint stays armed with the rest. The host gets
the remainder from its next poll. This is what real USB does: a bulk IN transfer
ends on a short packet, not at an arbitrary host buffer boundary, and it is what
makes usbmuxd's reassembly (accumulate while chunks are exactly `USB_MRU`, stop
on a short one) work unmodified. The device must therefore *not* raise
`XferCompl` or clear `EPENA` until `DIEPTSIZ.XferSize` drains.

Concretely: usbmuxd's default `USB_MTU` of 49152 is larger than both limits.
Left unchanged it split every large AFC write, and the guest's mux driver
reassembled unrelated fragments — uploads arrived at the correct size with the
wrong contents, and `installation_proxy` then failed to extract them. The fix is
host-side: keep the MTU at or below `max_transaction`.

## Required event order

```
hello  ->  reset  ->  (guest programs DCFG and EP0)  ->  enumdone  ->  SETUP on EP0
```

The guest parks with `GINTMSK = RESET | ENUMDONE` once its driver has brought
the core up, which is the state the host is expected to drive from.

## Data path

The device model is **DMA-only**, which is correct for iOS: `AppleSynopsysOTG2`
programs `GAHBCFG` with `DMAEN` set and never touches `GRXSTSP`. Payloads are
read from and written to guest memory at the address the guest programmed in
`DIEPDMA`/`DOEPDMA`.

The controller's FIFO registers (`GRXFSIZ`, `DIEPTXF`) are **word counts, not
byte limits**, and are not part of the data path in DMA mode. Do not clamp
transfer sizes against them.

## Threading

Callbacks run from main-loop fd handlers with the BQL held, so
`cpu_physical_memory_read`/`write` are legal there. Do not add threads.

## Implementation notes

`TCP_NODELAY` is required on both ends: every control transfer is a round trip,
and Nagle adds 40 ms to each.

The device is transfer-oriented and has **no concept of a control transfer** —
SETUP, data and status are three independent endpoint transactions, and the
guest's own USB stack supplies the descriptors. A host bridge therefore performs
standard enumeration by hand rather than issuing control requests.

Because the device never speaks unprompted, no file descriptor ever becomes
readable to announce incoming data; IN transfers only happen when the host
polls.

## Device→host bulk reads

Both directions are verified content-correct: `afcclient put` and `afcclient get`
of 64 KB and 1 MB round-trip byte-identically by SHA-256, and reads of files
placed into the NAND image offline come back exactly.

This was broken until 2026-07-31, and the failure is worth recording because the
symptom pointed away from the cause. Large `afcclient get`s returned the right
size but unrelated guest memory, `ideviceinstaller` could not extract a staged
`.ipa`, and the host logged `Incoming split packet is too large … dropping!`.
Two earlier investigations concluded the USB model was correct and blamed the
guest's mux for arming a buffer whose payload had not been filled yet. It had
been filled; the model was throwing it away.

`AppleSynopsysOTG2` arms one IN transfer per physically contiguous segment of the
mux buffer, which is regularly larger than the host's 16384-byte poll — 32764
bytes was typical. The model answered with the requested 16384 and then disabled
the endpoint and raised `XferCompl` anyway, so the guest was told the whole
transfer had gone out while the residue was dropped on the floor. The host then
had a mux header promising 32764 bytes followed by 16384, and consumed the next
packet as the continuation; from there the stream was misframed and everything
after it was garbage. Small reads (lockdownd plists, TLS records) were unaffected
because they fit in one poll, which is why the corruption looked content-specific.

The fix is the IN rule in *Transaction size rules* above: deliver
`min(armed, requested)`, keep the endpoint armed, and complete only when
`DIEPTSIZ.XferSize` reaches zero. No host-side change was needed — usbmuxd's
stock reassembly works once the device frames transfers the way hardware does.

Fixing this exposed a second bug that had been hidden behind it, in the NAND
model rather than here: `hw/arm/ipod_touch_fmss.c` stores a written page at the
logical home derived from its spare, but read it back at the physical address the
guest addressed, so anything written was unreadable until the next boot. A
put/get round trip failed for that reason even once this transport was correct.
Fixed the same day; both directions now round-trip byte-identically at every size
from 1 KB to 8 MB, and `ideviceinstaller install` completes.

Note for anyone testing this: a `put` followed by a `get` therefore exercises the
NAND model as well as this transport, and a failure is as likely to be there. To
test the USB read path on its own, inject files into the image offline (formerly with
`imgtools/editimg.py`, retired; see git history at 5508b504b8) and read those. Validate with SHA-256 rather than size —
every bug in this area so far has produced the right size with the wrong bytes.
## Testing without an emulator

`fake_device.py` in the host repository replays this protocol, which lets the
backend be exercised without a five-minute boot.
`contrib/ipod-touch-usbhost.py` (retired; see git history at 5508b504b8) was the reverse: a minimal
host bridge that drove `reset -> enumdone -> GET_DESCRIPTOR(DEVICE)`.
