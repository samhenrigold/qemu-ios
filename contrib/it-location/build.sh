#!/bin/bash
# itlocation, which sets locationd's simulated location for the app (itlocation.c), and it_location, the CoreLocation
# probe (it_location.c): armv6, so every guest runs them. Output beside the source (untracked), where LightTouchMac's
# sessions check takes the probe from the pinned checkout.
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/../armv6-toolchain/armv6.sh"
for t in itlocation it_location; do
    cc6 "$HERE/$t.c" "$HERE/$t.o"
    link6 -execute "$HERE/$t" "$HERE/$t.o" -e __start
    rm -f "$HERE/$t.o"
    "${LDID:-ldid}" -S"$HERE/$t.entitlements" "$HERE/$t"
done
