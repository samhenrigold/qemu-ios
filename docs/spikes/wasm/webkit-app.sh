#!/bin/bash
# Builds webkit-host.swift as an iOS app.
# usage: webkit-app.sh OUT.app iphonesimulator|iphoneos [SITE]
#   SITE: a folder run-chrome.mjs wrote with SITE=DIR, which the app then serves itself; without it the app needs a URL.
#         SITE=DIR RT=1 SPIKE_CANVAS=1 interact.py NAME int-glrt settings -- node run-chrome.mjs BUILD/qemu-system-arm.mjs
#         writes it for that script (interact.py then complains that no input ran).
# env: for a device, SIGN (a codesigning identity) and PROFILE (a .mobileprovision for it, the device and BUNDLE_ID).
# The page's log is Documents/page.log in the app's container, its last picture Documents/screen.png.
set -euo pipefail
APP=$1 SDK=$2 SITE=${3:-}
HERE=$(cd "$(dirname "$0")" && pwd)
rm -rf "$APP"; mkdir -p "$APP"
plutil -create xml1 "$APP/Info.plist"
for kv in CFBundleIdentifier=${BUNDLE_ID:-local.wasm-webkit-host} CFBundleExecutable=WebKitHost CFBundleName=WebKitHost \
  CFBundlePackageType=APPL CFBundleVersion=1 CFBundleShortVersionString=1 MinimumOSVersion=18.2; do
  plutil -insert "${kv%%=*}" -string "${kv#*=}" "$APP/Info.plist"
done
plutil -insert UILaunchScreen -dictionary "$APP/Info.plist"
plutil -insert UIFileSharingEnabled -bool YES "$APP/Info.plist"
plutil -insert UIApplicationSceneManifest -json '{"UIApplicationSupportsMultipleScenes":false}' "$APP/Info.plist"
plutil -insert NSAppTransportSecurity -json '{"NSAllowsLocalNetworking":true}' "$APP/Info.plist"
SUFFIX=; [ "$SDK" = iphonesimulator ] && SUFFIX=-simulator
xcrun -sdk "$SDK" swiftc -O -target "arm64-apple-ios18.2$SUFFIX" "$HERE/webkit-host.swift" -o "$APP/WebKitHost"
[ -z "$SITE" ] || cp -cR "$SITE" "$APP/site"
if [ -n "${PROFILE:-}" ]; then
  cp "$PROFILE" "$APP/embedded.mobileprovision"
  RIGHTS=$(mktemp)
  security cms -D -i "$PROFILE" | plutil -extract Entitlements xml1 -o "$RIGHTS" -
  codesign -s "$SIGN" --entitlements "$RIGHTS" --generate-entitlement-der "$APP"
  rm "$RIGHTS"
else
  codesign -s - "$APP"
fi
