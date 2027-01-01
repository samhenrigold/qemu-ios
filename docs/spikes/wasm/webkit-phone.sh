#!/bin/bash
# WEBKIT for run-chrome.mjs, in Safari on an iPhone connected over USB, unlocked and in Developer Mode: opens URL there.
# webkit-host.swift, an app behind Safari, and usb-relay.mjs bring it the Mac's test server as 127.0.0.1, which Safari
# takes for secure. Starts Safari anew, and each run leaves an empty tab. The phone locks itself some minutes after the
# last touch, and that stops the page: touch it once, and the page keeps the screen on.
#   webkit-phone.sh build   signs the app with TEAM (Xcode may register the phone with it) and installs it
# env: PHONE, its UDID; TEAM.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd) ID=gold.samhenri.wasm-webkit-host
if [ "$1" = build ]; then
  P=$(mktemp -d); trap 'rm -rf "$P"' EXIT
  mkdir -p "$P/Host.xcodeproj"; cp "$HERE/webkit-host.swift" "$P/main.swift"
  plutil -create xml1 "$P/Info.plist"
  plutil -insert UILaunchScreen -dictionary "$P/Info.plist"
  plutil -insert UIApplicationSceneManifest -json '{"UIApplicationSupportsMultipleScenes":false}' "$P/Info.plist"
  plutil -insert UIBackgroundModes -json '["audio"]' "$P/Info.plist"
  plutil -insert NSAppTransportSecurity -json '{"NSAllowsLocalNetworking":true}' "$P/Info.plist"
  cat > "$P/Host.xcodeproj/project.pbxproj" <<PBX
{ archiveVersion = 1; objectVersion = 77; rootObject = R; classes = {}; objects = {
R = { isa = PBXProject; buildConfigurationList = RL; mainGroup = G; productRefGroup = G; targets = (T); compatibilityVersion = "Xcode 16.0"; };
G = { isa = PBXGroup; children = (F, A); sourceTree = "<group>"; };
F = { isa = PBXFileReference; lastKnownFileType = sourcecode.swift; path = main.swift; sourceTree = "<group>"; };
A = { isa = PBXFileReference; explicitFileType = wrapper.application; path = WebKitHost.app; sourceTree = BUILT_PRODUCTS_DIR; };
B = { isa = PBXBuildFile; fileRef = F; };
S = { isa = PBXSourcesBuildPhase; files = (B); };
T = { isa = PBXNativeTarget; name = WebKitHost; productName = WebKitHost; productReference = A; productType = "com.apple.product-type.application"; buildPhases = (S); buildRules = (); dependencies = (); buildConfigurationList = TL; };
RL = { isa = XCConfigurationList; buildConfigurations = (RC); defaultConfigurationName = Release; };
TL = { isa = XCConfigurationList; buildConfigurations = (TC); defaultConfigurationName = Release; };
RC = { isa = XCBuildConfiguration; name = Release; buildSettings = { SDKROOT = iphoneos; }; };
TC = { isa = XCBuildConfiguration; name = Release; buildSettings = { PRODUCT_NAME = WebKitHost; PRODUCT_BUNDLE_IDENTIFIER = $ID;
  INFOPLIST_FILE = Info.plist; GENERATE_INFOPLIST_FILE = YES; IPHONEOS_DEPLOYMENT_TARGET = 26.0; TARGETED_DEVICE_FAMILY = 1; SWIFT_VERSION = 5.0;
  SWIFT_OPTIMIZATION_LEVEL = "-O"; CODE_SIGN_STYLE = Automatic; DEVELOPMENT_TEAM = $TEAM; }; };
}; }
PBX
  xcodebuild -project "$P/Host.xcodeproj" -scheme WebKitHost -configuration Release -destination "id=$PHONE" \
    -derivedDataPath "$P/dd" -allowProvisioningUpdates -allowProvisioningDeviceRegistration build > "$P/log" 2>&1 ||
    { grep -E "error|warning: .*sign" "$P/log" | head -20; exit 1; }
  xcrun devicectl device install app --device "$PHONE" "$P/dd/Build/Products/Release-iphoneos/WebKitHost.app"
  exit
fi
# The app comes to the front once and stays behind Safari from then on, until iOS suspends it: it runs then, but answers nothing.
PAGE=http://127.0.0.1:8125/ PORT=${1##*:} SAID=$(mktemp)
node "$HERE/usb-relay.mjs" "$PHONE" "${PORT%/}" > "$SAID" & RELAY=$!
trap 'kill $RELAY 2>/dev/null; rm -f "$SAID"' EXIT
trap 'exit 143' TERM INT
answers() { for _ in 1 2 3 4 5 6; do [ -s "$SAID" ] && return; sleep 0.5; done; return 1; }
for _ in 1 2 3; do
  answers && break
  xcrun devicectl device process launch --terminate-existing --device "$PHONE" $ID $PAGE > /dev/null || true
done
answers || { echo "page: the relay app does not start: is the phone unlocked?" >&2; exit 1; }
xcrun devicectl device process launch --terminate-existing --device "$PHONE" --payload-url "$PAGE" com.apple.mobilesafari > /dev/null ||
  { echo "page: Safari does not open: is the phone unlocked?" >&2; exit 1; }
wait $RELAY
