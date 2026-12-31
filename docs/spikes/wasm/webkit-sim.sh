#!/bin/bash
# WEBKIT for run-chrome.mjs, in an iPhone simulator: builds webkit-host.swift as an app and runs it with URL.
# env: SIM, the UDID of a booted simulator. It shares the Mac's processor and memory, so it says nothing of a phone's.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd) ID=local.wasm-webkit-host
APP=$(mktemp -d)/WebKitHost.app
trap 'xcrun simctl terminate "$SIM" $ID; rm -rf "$(dirname "$APP")"' EXIT
trap 'exit 143' TERM INT
mkdir "$APP"
plutil -create xml1 "$APP/Info.plist"
for kv in CFBundleIdentifier=$ID CFBundleExecutable=WebKitHost CFBundleName=WebKitHost CFBundlePackageType=APPL CFBundleVersion=1 MinimumOSVersion=27.0; do
  plutil -insert "${kv%%=*}" -string "${kv#*=}" "$APP/Info.plist"
done
plutil -insert UILaunchScreen -dictionary "$APP/Info.plist"
plutil -insert UIApplicationSceneManifest -json '{"UIApplicationSupportsMultipleScenes":false}' "$APP/Info.plist"
plutil -insert NSAppTransportSecurity -json '{"NSAllowsLocalNetworking":true,"NSAllowsArbitraryLoads":true}' "$APP/Info.plist"
xcrun -sdk iphonesimulator swiftc -O -target arm64-apple-ios27.0-simulator "$HERE/webkit-host.swift" -o "$APP/WebKitHost"
codesign -s - "$APP"
xcrun simctl install "$SIM" "$APP"
xcrun simctl launch --console "$SIM" $ID "$1" &
wait $!
