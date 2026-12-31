#!/bin/bash
# WEBKIT for run-chrome.mjs, in an iPhone simulator: builds the app (webkit-app.sh) and runs it with URL.
# env: SIM, the UDID of a booted simulator; APP, a built app to run instead, which may bring its own page.
# A simulator shares the Mac's processor and memory, so it says nothing of a phone's.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd) ID=${BUNDLE_ID:-local.wasm-webkit-host} TMP=$(mktemp -d)
trap 'xcrun simctl terminate "$SIM" $ID; rm -rf "$TMP"' EXIT
trap 'exit 143' TERM INT
[ -n "${APP:-}" ] || { APP=$TMP/WebKitHost.app; "$HERE/webkit-app.sh" "$APP" iphonesimulator; }
xcrun simctl install "$SIM" "$APP"
xcrun simctl launch --console "$SIM" $ID "$@" &
wait $!
