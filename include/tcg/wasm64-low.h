/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * What compiled blocks (tcg/wasm64) touch most lives below the program's data
 * (-sGLOBAL_BASE), at addresses the offset field of one arm64 load or store
 * can hold: an access is then a single instruction, with no pointer to load.
 */
#ifndef TCG_WASM64_LOW_H
#define TCG_WASM64_LOW_H

#define WASM_LOW_CTX    1024
#define WASM_LOW_CPU    1408        /* the first CPU object, see qom/object.c */
#define WASM_LOW_STACK  97280       /* call arguments and spills: seldom used */
#define WASM_LOW_END    98432       /* configs/meson/emscripten.txt has 98560 */

#endif
