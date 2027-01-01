#!/bin/bash
# Configures and builds qemu-system-arm (arm-softmmu) for wasm64 with emsdk's emcc against deps.sh's libraries.
# usage: build-wasm.sh QEMU_SRC BUILD_DIR [extra configure args]
# env: TCI=1 builds the interpreter instead of the wasm TCG backend. Memory has 32-bit addresses (-sMEMORY64=2),
#      which Safari needs and engines bounds-check for free: with 64-bit ones, MEM64=1, checks were half of the machine
#      code V8 made of a block.
set -euo pipefail
SRC=$1 B=$2; shift 2
ROOT=${ROOT:-$HOME/Developer/wasm-deps.noindex}
DEPS=$ROOT/target FFMPEG=$ROOT/ffmpeg-wasm
source "$ROOT/emsdk/emsdk_env.sh" > /dev/null 2>&1
PY=/opt/homebrew/opt/python@3.12/libexec/bin/python3
export PKG_CONFIG="pkg-config --static" PKG_CONFIG_LIBDIR=$DEPS/lib/pkgconfig:$FFMPEG/lib/pkgconfig PKG_CONFIG_PATH=$DEPS/lib/pkgconfig EM_PKG_CONFIG_PATH=$DEPS/lib/pkgconfig:$FFMPEG/lib/pkgconfig CPATH=$DEPS/include
export CFLAGS="-O3 -pthread -DWASM_BIGINT" LDFLAGS="-sWASM_BIGINT -L$DEPS/lib"
mkdir -p "$B"; cd "$B"
# Meson reads emscripten.txt once. Compiled blocks need its -sGLOBAL_BASE, and without it write over the program's data.
[ ! -f config.status ] || [ config.status -nt "$SRC/configs/meson/emscripten.txt" ] ||
  { echo "configs/meson/emscripten.txt is newer than $B: build in an empty directory"; exit 1; }
[ -f build.ninja ] || emconfigure "$SRC/configure" --python=$PY \
  --cross-prefix=em --cc=emcc --cxx=em++ --static --cpu=wasm64 --target-list=arm-softmmu --disable-tools --disable-docs \
  --disable-slirp --disable-sdl --disable-cocoa --disable-coreaudio --disable-capstone --disable-fuse --disable-vnc \
  --disable-tpm --disable-replication --disable-colo-proxy --disable-qcow1 --disable-qed --disable-vdi --disable-vmdk \
  --disable-vpc --disable-vhdx --disable-vvfat --disable-parallels --disable-bochs --disable-cloop --disable-dmg \
  --without-default-devices --with-devices-arm=ipod-touch-2g \
  ${TCI:+--enable-tcg-interpreter} $([ -n "${MEM64:-}" ] || echo --enable-wasm64-32bit-address-limit) \
  --extra-cflags="-I$DEPS/include" "$@"
# The runner (run-node.mjs) mounts the Mac's /Users with NODEFS and passes environment variables through ENV.
# A changed meson.build regenerates build.ninja and drops the patch below: regenerate first.
ninja build.ninja > /dev/null
# --profiling-funcs keeps function names, for CPU profiles.
grep -q 'TTY,FS,ENV' build.ninja || sed -i '' 's|-sEXPORTED_RUNTIME_METHODS=addFunction,removeFunction,TTY,FS|&,ENV,HEAPU8 -lnodefs.js --profiling-funcs|' build.ninja
grep -q 'TTY,FS,ENV' build.ninja
nice ninja -j${J:-12} qemu-system-arm.js
ln -sf qemu-system-arm.js qemu-system-arm.mjs
ls -la qemu-system-arm*
