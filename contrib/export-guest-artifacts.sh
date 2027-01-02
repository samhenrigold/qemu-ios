#!/bin/bash
# Build and stage everything LightTouchMac takes from this checkout, with a manifest.
#
#   contrib/export-guest-artifacts.sh OUT [QEMU-BUILD-DIR]
#
# OUT (a new directory) gets:
#   guest-tools/        the iPod set the app uploads through the guest agent (11 payloads)
#   ipad-guest-tools/   the flat directory firmwarekit reads (--guest-tools): the iPad helpers, AppSync, the GL
#                       front end (OpenGLES, fat armv6 + armv7, contrib/gles-public: every k48 and n72 build) with
#                       gles-names.h, the name table it and the host speak, the n72 recipe's inputs, the n45 recipe's
#                       (OpenGLES-1x, 1.x's own front end, and opengles-1x.exports, the export set it must match),
#                       the legacy-linked armv7 helpers and AppSync for 3.0 (<name>-legacy),
#                       the armv6 it_keybag, the iPhone 5's it_initialize, it_mobilegestalt,
#                       launchd-cache-template (contrib/it-restore, contrib/launchd-cache) and httpget-armv7
#                       (contrib/it-proxy, which its preparation bakes into the image), and armv6.itpack /
#                       armv7.itpack (contrib/guest-package, VERSION's serial)
#   macos-app/entitlements.plist   the app helper's entitlements
#   include/ios-app/, include/macos-app/   the headers the helper compiles against
#   dylib/libqemu-arm.dylib        only with QEMU-BUILD-DIR: make-dylib-macos.sh on that configured build
#   manifest.json       source commit/branch/dirty, the guest-package serial and version, sha256 of every input
#                       (the contrib sources and the name table the build read) and of every staged file
#   build/              the guest-package build tree (its own copy of the sources; logs under build/logs)
# Environment, as the contrib recipes take it: ARMV6_SDK (iPhoneOS3.1.3.sdk), IPAD_SDK (iPhoneOS3.2.sdk), LDID.
# Every payload is built by its component's own build.sh from the copy under build/src (guest-package/build.sh),
# so the checkout is never written and a stale tracked binary is never shipped: a payload that did not build
# is an error. A recipe that fails after its shipped payloads (a probe) is a warning, as for the packages.
set -euo pipefail
fail() { echo "export-guest-artifacts: $*" >&2; exit 1; }
[ "$#" -ge 1 ] && [ "$#" -le 2 ] || fail "usage: $0 OUT [QEMU-BUILD-DIR]"
SRC="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$1"
QEMU_BUILD="${2:-}"
[ ! -e "$OUT" ] && [ ! -L "$OUT" ] || fail "use a new output directory: $OUT"
export ARMV6_SDK="${ARMV6_SDK:-$HOME/Developer/ipod2g-re/OldSDK/iPhoneOS3.1.3.sdk}"
export IPAD_SDK="${IPAD_SDK:-$HOME/Developer/qemu-ios-files/ipad1/sdk/x-iPhoneSDK3_2_2/Payload/Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS3.2.sdk}"
export IPOD_SDK="$ARMV6_SDK"
for sdk in ARMV6_SDK IPAD_SDK; do
    [ -f "${!sdk}/usr/lib/libSystem.dylib" ] || fail "no SDK at $sdk=${!sdk}"
done
for tool in jq xcrun file lipo; do
    command -v "$tool" >/dev/null || fail "required tool not found: $tool"
done
LDID="$(command -v "${LDID:-ldid}")" || fail "guest signer not found: ${LDID:-ldid}"
export LDID
if [ -n "$QEMU_BUILD" ]; then
    [ -f "$QEMU_BUILD/build.ninja" ] || fail "not a configured QEMU build: $QEMU_BUILD"
    QEMU_BUILD="$(cd "$QEMU_BUILD" && pwd)"
fi

mkdir -p "$(dirname "$OUT")"
mkdir "$OUT"
OUT="$(cd "$OUT" && pwd)"
B="$OUT/build"
# Snapshot before copying/compiling, then compare before publication. Never
# attribute output to sources or SDKs that changed while the build was running.
bash "$SRC/contrib/guest-package/build-inputs.sh" > "$OUT/build-inputs.json"

echo "building the guest components and packages (contrib/guest-package/build.sh)"
if ! bash "$SRC/contrib/guest-package/build.sh" "$B" >"$OUT/build.log" 2>&1; then
    tail -40 "$OUT/build.log" >&2
    fail "guest-package build failed; see $OUT/build.log"
fi
grep 'guest-package: warning' "$OUT/build.log" >&2 || true
# The iPod's armv6 it_keybag: a recipe that writes build/ipod-guest next to its (copied) sources. (The iPod's
# it_prefs is a package payload, built by guest-package/build.sh.)
for recipe in it-keybag; do
    if ! LEGACY_LINK=1 bash "$B/src/contrib/$recipe/build-ipod.sh" >"$B/logs/$recipe-ipod.log" 2>&1; then
        cat "$B/logs/$recipe-ipod.log" >&2
        fail "$recipe/build-ipod.sh failed"
    fi
done
# The iPhone 5's preparation tools (FirmwareKit's N42 recipe): the restore initializer and its MobileGestalt
# worker, and the launchd cache template its iOS 8+ job edits fill.
for recipe in it-restore launchd-cache; do
    out="$B/src/build/$recipe"
    [ "$recipe" = launchd-cache ] && out="$out/launchd-cache-template"
    mkdir -p "$B/src/build/$recipe"
    if ! bash "$B/src/contrib/$recipe/build.sh" "$out" >"$B/logs/$recipe.log" 2>&1; then
        cat "$B/logs/$recipe.log" >&2
        fail "$recipe/build.sh failed"
    fi
done

# Stage only after every build has succeeded. Each Mach-O keeps its ldid signature (it runs in the guest); the
# app's signature seals them as resources.
C="$B/src/contrib"; G="$B/src/build"; NAMES="$B/src/include/hw/arm/guest-services/gles-names.h"
stage() {   # DIR SOURCE [NAME]
    [ -s "$2" ] || fail "build did not produce required payload: $2"
    cp -p "$2" "$OUT/$1.incomplete/${3:-$(basename "$2")}"
}
mkdir "$OUT/guest-tools.incomplete" "$OUT/ipad-guest-tools.incomplete"
for p in it-instprogress/sbdlicon it-halt/ithalt it-agent/it_agent it-agent/it_typein.dylib \
         it-agent/com.qemu.it-agent.plist it-status/itstatus it-media/itmedia it-media/itphoto it-proxy/itproxy \
         it-proxy/ittrust it-orientation/itorient it-location/itlocation; do
    stage guest-tools "$C/$p"
done
# The iPad set, by the file names firmwarekit reads (SystemEdits.Helpers, Preparer's it_keybag).
for t in it_pbd it_prefs it_msmquiet.dylib it_seal it_keybag it_gltest; do
    stage ipad-guest-tools "$G/ipad1-guest/$t"
done
# armv7 on 3.0 (dyld without LC_DYLD_INFO_ONLY): the same, legacy-linked, as <name>-legacy (SystemEdits picks them)
for t in it_pbd it_prefs it_seal; do
    stage ipad-guest-tools "$G/ipad1-guest-legacy/$t" "$t-legacy"
done
stage ipad-guest-tools "$G/ipad1-guest-legacy/it_msmquiet.dylib" it_msmquiet-legacy.dylib
stage ipad-guest-tools "$G/ipad1-guest/it_typein.dylib" it_typein-armv7.dylib
stage ipad-guest-tools "$G/ipad1-guest-legacy/it_typein.dylib" it_typein-armv7-legacy.dylib
stage ipad-guest-tools "$G/appsync/libappsync.dylib"
stage ipad-guest-tools "$G/appsync/libappsync-legacy.dylib"
stage ipad-guest-tools "$G/appsync/appsync-launch"
for j in it-pasteboard/com.qemu.it-pbd.plist it-prefs/com.qemu.it-prefs.plist \
         it-seal/com.qemu.it-seal.plist it-gltest/com.qemu.it-gltest.plist; do
    stage ipad-guest-tools "$C/$j"
done
# The GL front end (one fat OpenGLES.framework/OpenGLES for every iPad build), plus the name table (the wire ids)
# it and the host were built from.
stage ipad-guest-tools "$C/gles-public/OpenGLES"
stage ipad-guest-tools "$NAMES"
stage ipad-guest-tools "$B/armv6.itpack"
stage ipad-guest-tools "$B/armv7.itpack"
# The n72 recipe's inputs (new iPods from a stock IPSW); libappsync.dylib is the fat one above.
for p in it-gles/sblaunch it-instprogress/sbdlicon it-agent/it_agent it-agent/it_typein.dylib \
         it-agent/com.qemu.it-agent.plist; do
    stage ipad-guest-tools "$C/$p"
done
# 1.x: its own GL front end that replaces OpenGLES.framework/OpenGLES (gles1x.c, without EAGL), and
# the export set the preparer checks the stock binary against before the package's hook may replace it.
stage ipad-guest-tools "$C/it-gles/OpenGLES-1x"
stage ipad-guest-tools "$C/it-gles/opengles-1x.exports"
stage ipad-guest-tools "$G/ipod-guest/it_keybag" it_keybag-armv6
for t in it-restore/it_initialize it-restore/it_mobilegestalt launchd-cache/launchd-cache-template; do
    stage ipad-guest-tools "$G/$t"
done
# The iPhone 5's root is read-only and its sandbox lets it_agent exec only from the system volume, so its
# preparation bakes the armv7 proxy/trust/httpget tools into the image rather than putting them at run time.
stage ipad-guest-tools "$C/it-proxy/httpget-armv7"
stage ipad-guest-tools "$C/it-proxy/itproxy-armv7"
stage ipad-guest-tools "$C/it-proxy/ittrust-armv7"
chmod 0644 "$OUT"/ipad-guest-tools.incomplete/*.plist "$OUT"/ipad-guest-tools.incomplete/*.h \
    "$OUT"/ipad-guest-tools.incomplete/*.exports

mkdir -p "$OUT/macos-app" "$OUT/include/ios-app" "$OUT/include/macos-app"
cp -p "$SRC/contrib/macos-app/entitlements.plist" "$OUT/macos-app/"
cp -p "$SRC"/contrib/ios-app/*.h "$OUT/include/ios-app/"
cp -p "$SRC"/contrib/macos-app/*.h "$OUT/include/macos-app/"
if [ -n "$QEMU_BUILD" ]; then
    echo "linking libqemu-arm.dylib (contrib/macos-app/make-dylib-macos.sh $QEMU_BUILD)"
    bash "$SRC/contrib/macos-app/make-dylib-macos.sh" "$QEMU_BUILD" >"$OUT/dylib.log" 2>&1 || { tail -20 "$OUT/dylib.log" >&2; fail "dylib failed; see $OUT/dylib.log"; }
    mkdir "$OUT/dylib"
    cp -p "$QEMU_BUILD/libqemu-arm.dylib" "$OUT/dylib/"
fi

bash "$SRC/contrib/guest-package/build-inputs.sh" > "$OUT/build-inputs.after.json"
cmp -s "$OUT/build-inputs.json" "$OUT/build-inputs.after.json" ||
    fail "guest build inputs changed during compilation; discard this output and rebuild"
rm "$OUT/build-inputs.after.json"
commit="$(git -C "$SRC" rev-parse HEAD 2>/dev/null)" || commit=""
branch="$(git -C "$SRC" rev-parse --abbrev-ref HEAD 2>/dev/null)" || branch=""
dirty=true
if [ -n "$commit" ] && [ -z "$(git -C "$SRC" status --porcelain 2>/dev/null)" ]; then dirty=false; fi
serial="$(awk '$1 == "serial" { print $2 }' "$SRC/contrib/guest-package/VERSION")"
version="$(awk '$1 == "version" { sub(/^[ \t]*version[ \t]+/, ""); sub(/[ \t\r]+$/, ""); print }' "$SRC/contrib/guest-package/VERSION")"
# sha256 of every staged file, keyed by its path under OUT as published (without .incomplete)
files="$(cd "$OUT" && for d in guest-tools.incomplete ipad-guest-tools.incomplete macos-app include dylib; do
             if [ -d "$d" ]; then find "$d" -type f | LC_ALL=C sort; fi
         done | while IFS= read -r f; do
             printf '%s\t%s\n' "$f" "$(shasum -a 256 "$f" | cut -c1-64)"
         done | sed 's|\.incomplete/|/|' | jq -R -s 'split("\n") | map(select(length > 0) | split("\t") | {(.[0]): .[1]}) | add // {}')"
jq -n --arg path "$SRC" --arg commit "$commit" --arg branch "$branch" --argjson dirty "$dirty" \
    --argjson serial "$serial" --arg version "$version" --arg armv6 "$ARMV6_SDK" --arg ipad "$IPAD_SDK" \
    --arg signer "$LDID" --arg qemu "$QEMU_BUILD" \
    --argjson warnings "$(grep 'guest-package: warning' "$OUT/build.log" | sed 's/^[[:space:]]*//; s/[[:space:]]*$//' | jq -R . | jq -s .)" \
    --slurpfile before "$OUT/build-inputs.json" --argjson files "$files" '
    def orNull: if . == "" then null else . end;
    {schema: 1,
     source: {path: $path, commit: ($commit | orNull), branch: ($branch | orNull), dirty: $dirty},
     guest_package: {serial: $serial, version: $version},
     sdk: {armv6: $armv6, ipad: $ipad},
     signer: $signer,
     qemu_build: ($qemu | orNull),
     warnings: $warnings,
     inputs: $before[0].inputs,
     build_context: $before[0].build_context,
     files: $files}' > "$OUT/manifest.json"
mv "$OUT/ipad-guest-tools.incomplete" "$OUT/ipad-guest-tools"
mv "$OUT/guest-tools.incomplete" "$OUT/guest-tools"
echo "exported to $OUT ($(jq -r '"\(.files | length) files, source \((.source.commit // "no git")[:10]) \(if .source.dirty then "dirty" else "clean" end)"' "$OUT/manifest.json"))"
