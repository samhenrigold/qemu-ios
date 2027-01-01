#!/bin/bash
# Serves saved apps for playing by hand in a browser on this Mac: play.sh BUILD [APP...], then open the addresses it
# prints. README.md, Controls, has its keys; sound starts at the first click. Ctrl-C stops it.
# The app "install" is an iPod at Home beside a list of apps to install in it: APPS, and IT_INSTALL (run-chrome.mjs).
# "archive" is the same with all of legacystore.app beside it, from ARCHIVE (run-chrome.mjs); it needs symbols.py's output.
# "devices" is that for every device there is (DEVICES), one server for all: the page has the choice. These have a network; WEB= takes it away.
# What the guest writes stays in the tab: a reload starts again from the saved state. Only archive and devices keep it, in
# the browser (keep.mjs).
set -euo pipefail
cd "$(dirname "$0")"
BUILD=$1; shift
W=$HOME/Developer/ltm-scratch.noindex/wasm PORT=${PORT:-8201}
[ $# -gt 0 ] || set -- doodle cube ibeer taptap twitterfon
trap 'kill $(jobs -p) 2>/dev/null' EXIT
DEVICES=${DEVICES:-n72ap-7E18 m68ap-1A543a n45ap-4A102 n72ap-8C148 n18ap-9B206} T=${TOOLS:-$W/tools}
# Home states that were served before, for who kept a device that came from them (OLDER, run-chrome.mjs).
BEFORE=${BEFORE-n72ap-7E18=../keep-forever/page-home-279d7e48fb m68ap-1A543a=m68ap-1A543a-home n72ap-8C148=n72ap-8C148-home n18ap-9B206=n18ap-9B206-home}
if [ "$1" = devices ]; then
  LIST= OLDER=
  for home in $DEVICES $BEFORE; do
    id=${home%%=*} NAME=${RUNS:-devices}-${home%%=*}
    [[ " $DEVICES " == *" $id "* ]] || continue
    STATE=$id-home; [ -d "$W/run/$STATE"2 ] && STATE+=2  # the newer one
    BLOCKS=$W/boards/sets/$STATE.tbs SYMBOLS= FILES= SETS=$W/boards/sets/$id
    [ "$id" = n72ap-7E18 ] && STATE=page-home2 BLOCKS=$W/sets/page-home2.tbs SYMBOLS=$W/archive/symbols.txt FILES=1 SETS=$W/sets/apps
    [ "$id" = n72ap-8C148 ] && FILES=1 TYPEIN=$T/it_typein.dylib || TYPEIN=  # the state has one that says nothing of text fields
    if [ "$home" != "$id" ]; then  # its blocks are the same, but not where its apps lie
      STATE=${home#*=} BLOCKS=${BLOCKS/home2/home} SETS= NAME+=-before
    fi
    (
      [ -f "$BLOCKS" ] && export IT_TB_PRELOAD=$BLOCKS
      [ "$id" = n18ap-9B206 ] && export IT_TB_PRELOAD_NOW=1  # README.md, Installing apps: it has few idle moments at first
      [ -f "${BLOCKS%.tbs}.jsonl" ] && export IT_WEBGL_PROGRAMS=${BLOCKS%.tbs}.jsonl
      [ -f "${BLOCKS%.tbs}.nand.json" ] && export SPIKE_NAND=${BLOCKS%.tbs}.nand.json
      [ -n "$SYMBOLS" ] && export SYMBOLS || unset SYMBOLS
      if [ -f "$W/run/$STATE/places.bin" ]; then  # the first iPhone's, in a state with the agent (agent-1x.sh)
        export IT_PHOTO=$T/itphoto1x IT_SONG=$T/itsong1x IT_PLACES=$W/run/$STATE/places.bin
      fi
      [ -n "$TYPEIN" ] && export IT_TYPEIN=$TYPEIN
      [ -n "$FILES" ] && export IT_PHOTO=$T/itphoto IT_MEDIA=$T/itmedia
      SETS=$SETS IT_INSTALL=$T/it_install IT_REGION=$T/it_region DESCRIBE=$W/run/$NAME.json FROM=$STATE SPIKE_CONT=1 SPIKE_LIVE=1 SPIKE_CANVAS=1 SPIKE_FRAMES=flip \
        AUDIO=webaudio,timer-period=5000 ./run.sh "$NAME" 0 -- node run-chrome.mjs "$BUILD/qemu-system-arm.mjs" -- -incoming "file:$W/run/$STATE/state.bin" > /dev/null
    )
    [ "$home" = "$id" ] && LIST+=${LIST:+,}$W/run/$NAME.json || OLDER+=${OLDER:+,}$W/run/$NAME.json
  done
  [ -n "${RUNS:-}" ] && { echo "$LIST $OLDER"; trap - EXIT; exit; }  # only described, for site/make.mjs
  echo "http://127.0.0.1:$PORT/"
  WEB=${WEB-any} SPIKE_KEEP=1 DISKS=${DISKS-$W/keep-forever} DEVICES=$LIST OLDER=$OLDER ARCHIVE=${ARCHIVE:-https://legacystore.app} SETS=$W/sets/apps SERVE=$PORT exec node run-chrome.mjs "$BUILD/qemu-system-arm.mjs"
fi
for app; do
  # A state saved with the music decoders, at a better place to start, where there is one.
  STATE=app-rt-$app
  for better in play-rt-$app play-rt-$app-menu; do
    [ -f "$W/run/$better/state.bin" ] && STATE=$better
  done
  LIST= SITE= BLOCKS=$W/sets/${STATE%-menu}.tbs
  if [ "$app" = install ] || [ "$app" = archive ]; then
    STATE=page-home2 BLOCKS=$W/sets/page-home2.tbs
    [ "$app" = install ] && LIST=${APPS:-$W/install/apps.json} || SITE=${ARCHIVE:-https://legacystore.app}
    T=${TOOLS:-$W/tools}  # built from contrib/it-install, it-region and it-media
    export IT_INSTALL=$T/it_install IT_REGION=$T/it_region IT_PHOTO=$T/itphoto IT_MEDIA=$T/itmedia SETS=$W/sets/apps
    [ "$app" = archive ] && export SPIKE_KEEP=1 DISKS=${DISKS-$W/keep-forever}   # the iPod is kept between visits (keep.mjs)
  fi
  [ -f "$BLOCKS" ] && export IT_TB_PRELOAD=$BLOCKS || unset IT_TB_PRELOAD
  [ -f "${BLOCKS%.tbs}.jsonl" ] && export IT_WEBGL_PROGRAMS=${BLOCKS%.tbs}.jsonl || unset IT_WEBGL_PROGRAMS
  [ -f "${BLOCKS%.tbs}.nand.json" ] && export SPIKE_NAND=${BLOCKS%.tbs}.nand.json || unset SPIKE_NAND
  APPS=$LIST ARCHIVE=$SITE SYMBOLS=$W/archive/symbols.txt SERVE=$PORT FROM=$STATE SPIKE_CONT=1 SPIKE_LIVE=1 SPIKE_CANVAS=1 SPIKE_FRAMES=flip AUDIO=webaudio,timer-period=5000 \
    ./run.sh "play-$app" 0 -- node run-chrome.mjs "$BUILD/qemu-system-arm.mjs" -- -incoming "file:$W/run/$STATE/state.bin" > /dev/null &
  echo "$app  http://127.0.0.1:$PORT/"
  PORT=$((PORT + 1))
done
wait
