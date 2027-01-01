#!/bin/bash
# make.sh BUILD [DEVICE...]: makes the site (make.mjs) from a build and the Home states that play.sh serves, into made/.
# BEFORE: the Home states that were online before these, as in play.sh. make.mjs asks for each.
# made/ may be a link to a larger disk. Keep it: see make.mjs.
set -euo pipefail
cd "$(dirname "$0")"
build=$(cd "$1" && pwd); shift
[ $# -gt 0 ] || set -- n72ap-7E18 m68ap-1A543a n72ap-8C148
read -r list older < <(RUNS=site DEVICES="$*" BEFORE="${BEFORE:-}" ../play.sh "$build" devices | tail -1)
IFS=,
OLDER=$older UV_THREADPOOL_SIZE=8 exec nice node make.mjs "${OUT:-made}" "$build" $list
