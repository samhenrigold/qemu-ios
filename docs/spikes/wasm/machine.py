#!/usr/bin/env python3
"""The emulator's arguments for a prepared device, one a line, as LightTouchMac's BootRecipe has them; and what a page has
to know of the device, as RUN/device.json, which run-chrome.mjs hands it as the manifest's `device`:
  screen: points, `scale` pixels a point, `turn` degrees to turn the picture by to see it upright
  nandPage: bytes of a NAND page with its spare    cpu: the newest cpusubtype it runs, 6 armv6, 9 armv7    agent: contrib/it-agent answers    typing: the page's characters
  reach its apps, through the ring of the iPod touch 2G's board alone (QC_POLL_INPUT)    name: as Apple calls it
  buttons: volume and ringer where it has them, besides home and lock    body: what controls.mjs draws around the screen, or null
  tilt: the line of the agent's report with the interface's angle, or null    files: it-media and it-region were seen to work
  wifi, package: for the first iPhone, whether the machine has the card, and whether the agent is in its system (agent-1x.sh). A saved
  state keeps what it was made with, which RUN/made.json has, its own device.json    install: what legacystore.app is asked for, or null; symbols: symbols.py's list of this firmware, without which nothing can be checked
usage: machine.py BASE RUN  (BASE: firmwarekit's output; RUN: the directory with the NAND and NOR the guest writes)"""
import json, os, sys

base, run = sys.argv[1:3]
roms = os.path.expanduser("~/Developer/qemu-ios-files")
lock = json.load(open(f"{base}/device.lock.json"))
identity = json.load(open(f"{base}/identity.json"))
board, options = lock["board"], dict(lock.get("machine") or {})
blobs = f"{base}/gid-blobs.bin" if os.path.exists(f"{base}/gid-blobs.bin") else None
nand, nor = f"{run}/nand", f"{run}/nor-rw.bin"
made = json.load(open(f"{run}/made.json")) if os.path.exists(f"{run}/made.json") else None
package = os.environ.get("PACKAGE") if made is None else None
packaged = bool(package) if made is None else made.get("package", False)
wifi = board == "m68ap" and (made is None or made.get("wifi", False))
MACHINES = {"n45ap": "iPod-Touch-1G", "m68ap": "iPhone-2G", "n72ap": "iPod-Touch", "n18ap": "n18", "n88ap": "n88",
            "k48ap": "ipad1", "n81ap": "iPod-Touch-4G", "n90ap": "iPhone-4"}
more = []
if board == "n72ap":
    args = {"boot-args": "amfi_allow_any_signature=1 cs_enforcement_disable=1",
            "direct-iboot": "" if lock.get("boot_strategy") == "bootrom" else f"{base}/iBoot.bin", "direct-llb": "",
            "bootrom": f"{roms}/bootrom_240_4", "nand": nand, "nor": f"{base}/nor.bin", "nor-rw": nor, "gid-blobs": blobs}
    more = ["-m", "128M"]
elif board in ("n45ap", "m68ap"):
    args = {"bootrom": f"{roms}/ipod1g/bootrom_s5l8900", "iboot": f"{base}/iBoot.bin", "nand": nand, "wifi": "on" if wifi else "off",
            "gid-blobs": blobs, "guest-package": package}
    more = ["-drive", f"if=pflash,format=raw,file={nor}"]
else:
    kboot = lock.get("boot_strategy") in (None, "kboot")
    args = {"kboot" if kboot else "iboot": f"{base}/{'kboot' if kboot else 'iBoot'}.bin", "nor-rw": nor, "nand": nand,
            "gid-blobs": None if kboot else blobs, "die-id": ":".join(identity["die-id"]), "wifi": "off"}
    if board in ("n88ap", "n90ap"):
        args["baseband"] = "on"
NAMES = {"m68ap": "iPhone", "n45ap": "iPod touch", "n72ap": "iPod touch (2nd generation)", "n18ap": "iPod touch (3rd generation)",
         "n88ap": "iPhone 3GS", "n90ap": "iPhone 4", "n81ap": "iPod touch (4th generation)", "k48ap": "iPad"}
BODIES = {"m68ap": "iphone", "n45ap": "ipod-touch-1", "n72ap": "ipod-touch", "n18ap": "ipod-touch"}
SHAPES = {"k48ap": (1024, 768, 1), "n81ap": (320, 480, 2), "n90ap": (320, 480, 2)}
# shortcut: the iPad's turn is a guess until its Home has been seen in a page
width, height, scale = SHAPES.get(board, (320, 480, 1))
version = tuple(map(int, lock["product_version"].split(".")))
armv6, agent = board in ("n45ap", "m68ap", "n72ap"), version >= (2, 0)
geometry = json.load(open(f"{base}/nand/geometry.json"))
symbols = os.path.expanduser(f"~/Developer/ltm-scratch.noindex/wasm/boards/devices/symbols-{lock['build']}.txt")
json.dump({
    "id": f"{board}-{lock['build']}", "name": NAMES[board], "model": lock["product_type"], "os": lock["product_version"],
    "screen": {"width": width, "height": height, "scale": scale, "turn": 90 if board == "k48ap" else 0},
    "nandPage": geometry["page_bytes"] + geometry["spare_bytes"], "body": BODIES.get(board),
    "buttons": ["home", "lock"] + ["volume"] * (board != "n45ap") + ["ringer"] * (board in ("m68ap", "n88ap", "n90ap")),
    "cpu": 6 if armv6 else 9, "wifi": wifi, "package": packaged, "agent": agent, "typing": agent and board == "n72ap",
    "tilt": "uidegrees" if version == (3, 1, 3) else "interface" if (3, 2) <= version < (8, 0) else None,
    "files": f"{board}-{lock['build']}" in ("n72ap-7E18", "n72ap-8C148") or packaged,
    "install": {"device": lock["product_type"], "os": lock["product_version"], "families": [1, 2] if board == "k48ap" else [1],
                "symbols": symbols if os.path.exists(symbols) else None} if agent else None,
}, open(f"{run}/device.json", "w"), indent=1)
args = {k: v for k, v in args.items() if v is not None} | options
print("-M", ",".join([MACHINES[board], *(f"{k}={str(v).replace(',', ',,')}" for k, v in args.items())]), *more, sep="\n")
