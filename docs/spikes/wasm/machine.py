#!/usr/bin/env python3
"""The emulator's arguments for a prepared device, one a line, as LightTouchMac's BootRecipe has them.
usage: machine.py BASE RUN  (BASE: firmwarekit's output; RUN: the directory with the NAND and NOR the guest writes)"""
import json, os, sys

base, run = sys.argv[1:3]
roms = os.path.expanduser("~/Developer/qemu-ios-files")
lock = json.load(open(f"{base}/device.lock.json"))
identity = json.load(open(f"{base}/identity.json"))
board, options = lock["board"], dict(lock.get("machine") or {})
blobs = f"{base}/gid-blobs.bin" if os.path.exists(f"{base}/gid-blobs.bin") else None
nand, nor = f"{run}/nand", f"{run}/nor-rw.bin"
MACHINES = {"n45ap": "iPod-Touch-1G", "m68ap": "iPhone-2G", "n72ap": "iPod-Touch", "n18ap": "n18", "n88ap": "n88",
            "k48ap": "ipad1", "n81ap": "iPod-Touch-4G", "n90ap": "iPhone-4"}
more = []
if board == "n72ap":
    args = {"boot-args": "amfi_allow_any_signature=1 cs_enforcement_disable=1",
            "direct-iboot": "" if lock.get("boot_strategy") == "bootrom" else f"{base}/iBoot.bin", "direct-llb": "",
            "bootrom": f"{roms}/bootrom_240_4", "nand": nand, "nor": f"{base}/nor.bin", "nor-rw": nor, "gid-blobs": blobs}
    more = ["-m", "128M"]
elif board in ("n45ap", "m68ap"):
    args = {"bootrom": f"{roms}/ipod1g/bootrom_s5l8900", "iboot": f"{base}/iBoot.bin", "nand": nand, "wifi": "off",
            "gid-blobs": blobs}
    more = ["-drive", f"if=pflash,format=raw,file={nor}"]
else:
    kboot = lock.get("boot_strategy") in (None, "kboot")
    args = {"kboot" if kboot else "iboot": f"{base}/{'kboot' if kboot else 'iBoot'}.bin", "nor-rw": nor, "nand": nand,
            "gid-blobs": None if kboot else blobs, "die-id": ":".join(identity["die-id"]), "wifi": "off"}
    if board in ("n88ap", "n90ap"):
        args["baseband"] = "on"
args = {k: v for k, v in args.items() if v is not None} | options
print("-M", ",".join([MACHINES[board], *(f"{k}={str(v).replace(',', ',,')}" for k, v in args.items())]), *more, sep="\n")
