#!/bin/bash
# upload.sh --local|--remote: puts the packs that are not in the bucket yet into it, and never replaces one: a pack is named by what
# is in it. --local is the bucket of wrangler dev on this computer. made/uploaded-... says what has been put there,
# and made/emulators which emulators were online: make.mjs asks for each.
# WRANGLER: the command, if not npx's.
set -euo pipefail
cd "$(dirname "$0")"
case ${1:-} in --local) to=(--local --persist-to made/dev);; --remote) to=(--remote);; *) sed -n '2,5p' "$(basename "$0")"; exit 2;; esac
done=made/uploaded$1; touch "$done"
for pack in made/packs/*.pack; do
  name=$(basename "$pack")
  grep -qx "$name" "$done" && continue
  ${WRANGLER:-npx wrangler} r2 object put "legacystore-live/$name" --file "$pack" --content-type application/octet-stream "${to[@]}"
  echo "$name" >> "$done"
done
if [ "$1" = --remote ] && ! grep -qxf made/emulator made/emulators 2> /dev/null; then cat made/emulator >> made/emulators; fi
