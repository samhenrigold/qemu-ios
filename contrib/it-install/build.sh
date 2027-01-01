#!/bin/bash
# usage: ARMV6_SDK=/path/to/iPhoneOS3.1.3.sdk build.sh [OUT]
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)" OUT=${1:-$(cd "$(dirname "$0")" && pwd)/it_install}
. "$HERE/../armv6-toolchain/armv6.sh"
cc6 "$HERE/it_install.c" "$OUT.o" -isystem "$(xcrun clang -print-resource-dir)/include"
link6 -execute "$OUT" "$OUT.o" -e __start
rm -f "$OUT.o"
"${LDID:-ldid}" -S "$OUT"
