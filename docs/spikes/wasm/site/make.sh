#!/bin/bash
# make.sh BUILD [DEVICE...]: makes the site (make.mjs) from a build and the Home states that play.sh serves, into made/.
# made/ may be a link to a larger disk. Keep it: see make.mjs.
set -euo pipefail
cd "$(dirname "$0")"
build=$(cd "$1" && pwd); shift
[ $# -gt 0 ] || set -- n72ap-7E18 m68ap-1A543a n72ap-8C148
list=$(RUNS=site DEVICES="$*" BEFORE= ../play.sh "$build" devices | tail -1)
IFS=,
UV_THREADPOOL_SIZE=8 exec nice node make.mjs made "$build" $list
