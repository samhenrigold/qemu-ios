#!/bin/bash
# Records what the page compiles ahead, in Chrome, unseen and silent: the code a guest runs (NAME.tbs,
# accel/tcg/tb-trace.c), the WebGL programs it draws with (NAME.jsonl beside it, if it draws with any), and the pages of
# the NAND it reads (NAME.nand.json, paged-file.mjs), which are good for that NAND alone. Those are added to the ones of an
# earlier recording, for no two runs read the same: record twice, and delete the lists when the saved state is another.
# usage: record.sh BUILD home              OUT/$HOME_STATE.tbs (page-home2): Home, and installing and opening apps (HOME_APPS)
#                                          of which only what runs often is kept: the rest takes 140 MB at rest
#        record.sh BUILD app IPA [SECONDS] OUT/apps/SHA1-OF-ITS-EXECUTABLE.tbs, from its first launch and SECONDS (20) of
#                                          tapping about in it: what Home's set does not have
#        record.sh BUILD state NAME...     OUT/NAME.tbs for a saved state NAME, played by interact.py
#        record.sh BUILD shared            adds to Home's pages those that three or more of OUT/apps read,
#                                          leaves Home's out of theirs, and makes common.nand.json of what is left, for an
#                                          app without a list: the last step
# env: OUT (~/Developer/ltm-scratch.noindex/wasm/sets); INTERACT, an interact.py with the cases of other states.
# Before 2027 the format was another, and those files do not load: record them again. A set is good for every device
# state, but what is in Home's set is only left out of an app's if that was recorded first.
set -euo pipefail
cd "$(dirname "$0")"
W=$HOME/Developer/ltm-scratch.noindex/wasm OUT=${OUT:-$W/sets} BUILD=$1/qemu-system-arm.mjs WHAT=$2; shift 2
mkdir -p "$OUT/apps"
HOME_STATE=${HOME_STATE:-page-home2}
export IT_INSTALL=${IT_INSTALL:-$W/install/it_install}

# page NAME FILE SECONDS IPA...: installs and uses the apps in HOME_STATE
page() {
  local name=$1 file=$2 seconds=$3; shift 3
  python3 -I - "$@" > "$W/run/$name.json" <<'PY'
import json, plistlib, re, sys, zipfile
def app(path):
    z = zipfile.ZipFile(path)
    info = next(n for n in z.namelist() if re.fullmatch(r"Payload/[^/]+\.app/Info\.plist", n))
    bundle = plistlib.loads(z.read(info))["CFBundleIdentifier"]
    return dict(name=bundle, bundle=bundle, file=path)
print(json.dumps([app(p) for p in sys.argv[1:]]))
PY
  APPS=$W/run/$name.json SPIKE_RECORD=$seconds IT_TB_RECORD=$W/run/$name/$(basename "$file") \
    IT_WEBGL_RECORD=$W/run/$name/$(basename "$file" .tbs).jsonl CHROME_SECS=300 \
    FROM=$HOME_STATE SPIKE_CONT=1 SPIKE_LIVE=1 ./run.sh "$name" 0 -- node run-chrome.mjs "$BUILD" -- \
    -incoming "file:$W/run/$HOME_STATE/state.bin"
  grep "page: recorded\|tb-trace\|page: error" "$W/run/$name/stderr.log" || true
  keep "$name" "$file"
}
keep() {
  mv "$W/run/$1/$(basename "$2")" "$2"
  rm -f "${2%.tbs}.jsonl"
  mv "$W/run/$1/$(basename "$2" .tbs).jsonl" "${2%.tbs}.jsonl" 2>/dev/null || true
  python3 -I - "$W/run/$1/nand.json" "${2%.tbs}.nand.json" <<'PY'
import json, os, sys
new, kept = sys.argv[1:]
pages = [page for file in (kept, new) if os.path.exists(file) for page in json.load(open(file))]
json.dump(list(dict.fromkeys(pages)), open(kept, "w"))
PY
  rm -rf "$W/run/$1" "$W/run/$1.json"
  echo "$2: $(stat -f %z "$2") bytes, $(gzip -9 -c "$2" | wc -c | tr -d ' ') compressed; $(wc -l < "${2%.tbs}.jsonl" 2>/dev/null | tr -d " " || echo 0) WebGL programs"
}

case $WHAT in
  home)
    IT_TB_HOT=1 page rec-home "$OUT/$HOME_STATE.tbs" 4 ${HOME_APPS:-$W/apps/twitterfon/186732.ipa $W/apps/ibeer/27375.ipa} ;;
  app)
    sha=$(node --input-type=module -e '
      import { appStream } from "./ipa.mjs"; import { openAsBlob } from "node:fs"; import { createHash } from "node:crypto";
      for await (const { bytes, program } of appStream(await openAsBlob(process.argv[1])))
        if (program) { console.log(createHash("sha1").update(bytes).digest("hex")); break; }' "$1")
    IT_TB_PRELOAD=$OUT/$HOME_STATE.tbs page "rec-$sha" "$OUT/apps/$sha.tbs" "${2:-20}" "$1" ;;
  state)
    for state; do
      prefix=${state%-*} app=${state##*-}
      RT=1 IT_TB_RECORD=$W/run/rec-$state/$state.tbs IT_WEBGL_RECORD=$W/run/rec-$state/$state.jsonl python3 "${INTERACT:-./interact.py}" "rec-$state" "$prefix" "$app" -- \
        node run-chrome.mjs "$BUILD"
      keep "rec-$state" "$OUT/$state.tbs"
    done ;;
  shared)
    python3 -I - "$OUT/$HOME_STATE.nand.json" "$OUT/apps/common.nand.json" $(ls "$OUT"/apps/*.nand.json | grep -v /common) <<'PY'
import collections, json, sys
home_file, common_file, *files = sys.argv[1:]
home, *apps = [json.load(open(p)) for p in [home_file, *files]]
read = collections.Counter(page for app in apps for page in app)
more = [page for page, n in read.items() if n > 2 and page not in set(home)]
json.dump(home + more, open(home_file, "w"))
have = set(home + more)
json.dump([page for page, _ in read.most_common() if page not in have], open(common_file, "w"))
for file, app in zip(files, apps):
    json.dump([page for page in app if page not in have], open(file, "w"))
print(f"{len(home)} pages and {len(more)} that apps share")
PY
    ;;
  *) sed -n '2,18p' "$(basename "$0")"; exit 2 ;;
esac
