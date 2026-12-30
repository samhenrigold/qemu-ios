#!/bin/bash
# Relink the emulator as a shared library (qemu-arm.dll on Windows, libqemu-arm.so on Linux):
# extract the object list and link flags for qemu-system-arm from build.ninja, swap
# system/main.c for qemu-ios-entry.c, qemu-ios-ui.c, and qemu-macos-extras.c, and export
# only the app ABI.
#
#     make-shared-lib.sh <build-dir>
set -eu

SRC="$(cd "$(dirname "$0")/../.." && pwd)"
BUILD="${1:?usage: make-shared-lib.sh <build-dir>}"
cd "$BUILD"

UNAME="$(uname -s)"
case "$UNAME" in
    MINGW*|MSYS*|CYGWIN*)
        IS_WIN=1
        LIBNAME="qemu-arm.dll"
        TARGET="qemu-system-arm.exe"
        ;;
    Linux)
        IS_WIN=0
        LIBNAME="libqemu-arm.so"
        TARGET="qemu-system-arm"
        ;;
    *)
        echo "unsupported host OS: $UNAME (use make-dylib-macos.sh on macOS)" >&2
        exit 1
        ;;
esac
OUT="$BUILD/$LIBNAME"

DEP_CFLAGS="$(pkg-config --cflags glib-2.0 pixman-1)"
HOST_CPU="$(python3 -c 'import json; print(json.load(open("meson-info/intro-machines.json"))["host"]["cpu_family"])')"
CC_BIN="$(python3 -c 'import json, shlex; print(" ".join(shlex.quote(x) for x in json.load(open("meson-info/intro-compilers.json"))["host"]["c"]["exelist"]))')"
CXX_BIN="$(python3 -c 'import json, shlex; print(" ".join(shlex.quote(x) for x in json.load(open("meson-info/intro-compilers.json"))["host"]["cpp"]["exelist"]))')"
eval "CC_ARGV=($CC_BIN)"
eval "CXX_ARGV=($CXX_BIN)"
case "$HOST_CPU" in
    aarch64) TCG_HOST=aarch64 ;;
    x86_64)  TCG_HOST=i386 ;;
    *) echo "unsupported host CPU: $HOST_CPU" >&2; exit 1 ;;
esac

EXTRA_CFLAGS=()
if [ "$IS_WIN" = 0 ]; then
    EXTRA_CFLAGS+=(-fPIC)
fi

for f in "$SRC/contrib/ios-app/qemu-ios-entry.c" \
         "$SRC/contrib/ios-app/qemu-ios-ui.c" \
         "$SRC/contrib/macos-app/qemu-macos-extras.c"; do
    o="$(basename "${f%.c}").o"
    "${CC_ARGV[@]}" -c "$f" -o "$o" \
        -I. -I.. -Iqapi -Itrace -Iui \
        -I"$SRC/contrib/ios-app" -I"$SRC/contrib/macos-app" \
        $DEP_CFLAGS \
        -iquote . -iquote "$SRC" -iquote "$SRC/include" \
        -iquote "$SRC/host/include/$HOST_CPU" -iquote "$SRC/host/include/generic" \
        -iquote "$SRC/tcg/$TCG_HOST" \
        -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -D_LARGEFILE_SOURCE -std=gnu11 -O2 \
        "${EXTRA_CFLAGS[@]}"
done

SYMS=(
    qemu_ios_main
    qemu_ios_device_info
    qemu_ios_device_info_at
    qemu_ios_ui_attach
    qemu_ios_ui_frame
    qemu_ios_ui_touch
    qemu_ios_ui_modem_set
    qemu_ios_ui_modem_status
    qemu_ios_ui_modem_free
    qemu_ios_ui_touch2
    qemu_ios_ui_button
    qemu_ios_ui_input_sequence
    qemu_ios_ui_input_sequence_status
    qemu_ios_ui_input_sequence_cancel
    qemu_ios_ui_key_mac
    qemu_ios_ui_rotate
    qemu_ios_ui_shake
    qemu_ios_ui_attitude
    qemu_ios_ui_battery
    qemu_ios_ui_usb_connection
    qemu_ios_ui_compass
    qemu_ios_ui_usb_charger
    qemu_ios_ui_orientation
    qemu_ios_audio_capture_start
    qemu_ios_audio_capture_read
    qemu_ios_audio_capture_stop
    qemu_ios_ui_microphone
    qemu_ios_ui_camera
    qemu_ios_speex_decode
    qemu_ios_ui_paste
    qemu_ios_ui_guest_pasteboard
    qemu_ios_agent_request
    qemu_ios_agent_cancel
    qemu_ios_agent_result
    qemu_ios_agent_free_result
    qemu_ios_agent_status
    qemu_ios_agent_report
    qemu_ios_gles_contexts
    qemu_ios_gles_refusals
    qemu_ios_guest_package_report
    qemu_ios_gles_protocol
    qemu_ios_build_id
    qemu_ios_api_version
    qemu_ios_ui_pause
    qemu_ios_ui_resume
    qemu_ios_ui_reset
    qemu_ios_ui_powerdown
    qemu_ios_ui_quit
    qemu_ios_ui_shutdown
    qemu_ios_ui_hardware_keyboard
    qemu_ios_ui_net_restrict
    qemu_ios_ui_net_lan
    qemu_ios_ui_ready
    qemu_ios_ui_storage_failed
    qemu_ios_ui_guest_shutdown_confirmed
    qemu_ios_ui_display_sleeping
    qemu_ios_ui_backlight_level
    qemu_ios_ui_vibrator
    qemu_ios_ui_touch_waiting
    qemu_ios_snapshot_save2
    qemu_ios_snapshot_status
    qemu_ios_snapshot_resume
)

if [ "$IS_WIN" = 1 ]; then
    {
        echo "LIBRARY qemu-arm"
        echo "EXPORTS"
        for s in "${SYMS[@]}"; do echo "    $s"; done
    } > qemu-arm.def
else
    {
        echo "{"
        echo "  global:"
        for s in "${SYMS[@]}"; do echo "    $s;"; done
        echo "  local: *;"
        echo "};"
    } > qemu-arm.ver
fi

# Parse build.ninja for the target's object inputs and LINK_ARGS, swapping system_main.c.o*
# for our entry/ui/extras objects and writing a response file (avoids Windows argv limits).
python3 - "$TARGET" "$IS_WIN" <<'PY'
import shlex, sys

target, is_win = sys.argv[1], sys.argv[2] == "1"
lines = open("build.ninja", "r", encoding="utf-8").read().splitlines()
prefix = f"build {target}:"
objs, link_args = [], []
i = 0
while i < len(lines):
    if lines[i].startswith(prefix):
        # Collect inputs between rule name and first '|'
        rest = lines[i][len(prefix):].strip()
        while rest.endswith("$") and i + 1 < len(lines):
            i += 1
            rest = rest[:-1] + lines[i].strip()
        parts = rest.split()
        # parts[0] is rule name (e.g. cpp_LINKER_RSP or cpp_LINKER)
        for tok in parts[1:]:
            if tok == "|" or tok == "||":
                break
            tok = tok.replace("$:", ":").replace("$ ", " ")
            if "system_main.c.o" in tok:
                objs.extend(["qemu-ios-entry.o", "qemu-ios-ui.o", "qemu-macos-extras.o"])
            else:
                objs.append(tok)
        j = i + 1
        while j < len(lines) and lines[j].startswith(" "):
            ln = lines[j].strip()
            if ln.startswith("LINK_ARGS ="):
                val = ln[len("LINK_ARGS ="):].strip()
                while val.endswith("$") and j + 1 < len(lines):
                    j += 1
                    val = val[:-1] + lines[j].strip()
                for a in shlex.split(val.replace("$:", ":")):
                    if a in ("-mwindows", "-mconsole", "-pie", "-Wl,--export-dynamic") or a.startswith("@"):
                        continue
                    link_args.append(a)
            j += 1
        break
    i += 1

if not objs:
    sys.exit(f"could not find build rule for {target} in build.ninja")

def q(s):
    return '"' + s.replace('\\', '\\\\').replace('"', '\\"') + '"' if (' ' in s or '\\' in s) else s

with open("qemu-arm.rsp", "w", encoding="utf-8") as f:
    for tok in objs + link_args:
        f.write(q(tok) + "\n")
PY

if [ "$IS_WIN" = 1 ]; then
    "${CXX_ARGV[@]}" -shared -o "$OUT" @qemu-arm.rsp qemu-arm.def "-Wl,--out-implib,$BUILD/libqemu-arm.dll.a"
else
    "${CXX_ARGV[@]}" -shared -o "$OUT" @qemu-arm.rsp "-Wl,-soname,$LIBNAME" "-Wl,--version-script,$BUILD/qemu-arm.ver"
fi
echo "built $OUT"
