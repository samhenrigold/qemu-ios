#!/bin/bash
# tests/gate.sh on a made-up tree: a check that exits 77 is SKIP, a passing one's SKIP lines are counted on its PASS
# line, and its own log directory, made in TMPDIR, goes when nothing failed and stays when something did or OUT= was
# given.
set -u
T="$(mktemp -d "${TMPDIR:-/tmp}/gate-test.XXXXXX")"
trap 'rm -rf "$T"' EXIT
mkdir -p "$T/tree/tests/slice" "$T/tree/tests/shell" "$T/tree/contrib/gles-public" "$T/tmp"
cp "$(dirname "$0")/../gate.sh" "$T/tree/tests/"
# the slice runner stand-in: each check's file is the shell it runs
printf '#!/bin/bash\nsource "$1"\n' > "$T/tree/tests/slice/run.sh"
echo 'exit 0' > "$T/tree/contrib/gles-public/gligen.sh"
echo 'exit 0' > "$T/tree/tests/shell/noop-test.sh"
echo 'exit 0' > "$T/tree/tests/slice/pass.c"
printf 'echo "SKIP 7B367: no image"; echo "SKIP 8C148: no image"; exit 0\n' > "$T/tree/tests/slice/some.c"
printf 'echo "SKIP 7B367: no image"; echo "SKIP: no images"; exit 77\n' > "$T/tree/tests/slice/none.c"
chmod +x "$T/tree/tests/slice/run.sh"
failed=0
check() { if eval "$2"; then echo "ok   $1"; else echo "FAIL $1"; failed=1; fi; }

out="$(env -u OUT TMPDIR="$T/tmp" bash "$T/tree/tests/gate.sh" --quick)"; status=$?
check "nothing failed: exit 0" '[ $status = 0 ]'
check "a check that exits 77 is SKIP, with its last SKIP line" 'grep -qE "^SKIP +[0-9]+s  tests/slice/none.c \(SKIP: no images\)$" <<<"$out"'
check "a passing check's skipped cases are counted" 'grep -qE "^PASS +[0-9]+s  tests/slice/some.c \(2 skipped: no local image\)$" <<<"$out"'
check "a check with none is a plain PASS" 'grep -qE "^PASS +[0-9]+s  tests/slice/pass.c$" <<<"$out"'
check "the summary counts SKIP apart" 'grep -q "^4 passed, 1 skipped, 0 failed; logs removed" <<<"$out"'
check "its own log directory, in TMPDIR, is gone" '[ -z "$(ls "$T/tmp")" ]'

mkdir "$T/given"
OUT="$T/given" TMPDIR="$T/tmp" bash "$T/tree/tests/gate.sh" --quick > /dev/null
check "OUT= keeps the logs" '[ -f "$T/given/results" ]'

echo 'exit 1' > "$T/tree/tests/slice/fail.c"
out="$(env -u OUT TMPDIR="$T/tmp" bash "$T/tree/tests/gate.sh" --quick)"; status=$?
check "a failure: exit 1, the logs kept in TMPDIR" '[ $status = 1 ] && grep -q "1 failed; logs in $T/tmp/gate\." <<<"$out" && [ -n "$(ls "$T/tmp")" ]'
exit $failed
