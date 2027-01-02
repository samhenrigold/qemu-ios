/*
 * OpenGL ES high-level emulation -- guest/host request format.
 *
 * The guest's OpenGLES framework is replaced whole (contrib/gles-public for 2.x on, contrib/it-gles/gles1x.c for
 * 1.x): its gl* calls trap to QEMU, and the host renders them with real OpenGL. One request shape covers every call:
 * which one it is, by wire id, and its arguments.
 *
 * The request is exactly 32 bytes. It sits in qemu_call_t's args union, whose size decides where retval lands, and
 * guest binaries with that layout are in device images that already exist (general.h static-asserts the total). So
 * four arguments ride inline and a longer list is spilled to a guest buffer.
 *
 * Copyright (c) 2026 the qemu-ios contributors.
 */

#ifndef HW_ARM_GUEST_SERVICES_GLES_H
#define HW_ARM_GUEST_SERVICES_GLES_H

#include <stdint.h>

#define QC_GLES_INLINE_ARGS 4

typedef struct __attribute__((packed)) {
    /* The wire id (gles-names.h), or a GLES_OP_* operation. */
    uint32_t slot;
    /* The context: a handle GLES_OP_NEW_CONTEXT returned, or an older front end's own pointer, which keys nothing
     * (all of those share one host context). */
    uint32_t ctx;
    /* How many 32-bit arguments this call carries, GC excluded. */
    uint32_t argc;
    /* Guest VA of the full argument array, used when argc > QC_GLES_INLINE_ARGS.
     * Zero when the inline array below carries everything. */
    uint32_t spill;
    /* Arguments widened to 32 bits. Floats travel as their bit patterns;
     * pointers are guest virtual addresses the host reads with
     * cpu_memory_rw_debug. */
    uint32_t args[QC_GLES_INLINE_ARGS];
} qc_gles_args_t;

/*
 * Wire ids.
 *
 * Each call names its function with an id from gles-names.h, the table the guest front ends are built from too
 * (GLES_ID_glClear and friends). An id below 822 is the 3.1.3 dispatch slot (the entry point's byte offset in that
 * firmware's OpenGLES table, divided by four). Later firmwares moved the slots; the guest maps them to ids, so the
 * wire never carries a firmware's own numbering.
 */
#define GLES_FN(n, f, id, argc, fl) GLES_ID_##n = id,
enum {
#include "hw/arm/guest-services/gles-names.h"
};
#undef GLES_FN
/* The id's function name, for the log; "?" for an id no row has. */
static inline const char *gles_id_name(uint32_t id)
{
#define GLES_FN(n, f, id_, argc, fl) case id_: return #n;
    switch (id) {
#include "hw/arm/guest-services/gles-names.h"
    default: return "?";
    }
#undef GLES_FN
}

/* OES_mapbuffer: the guest shim owns the mapping's memory and passes it as a third argument. */

/* OES framebuffer objects: the OES and plain spellings share an id. */

/* Ids stop at GLES_ID_MAX (< 0x1000). Engine-level operations that are not
 * GL functions at all live above them. */
#define GLES_OP_BASE                    0x1000
/* A context with no CoreAnimation layer: blit straight to where the LCD scans out. CA draws over it. */
#define GLES_OP_PRESENT                 (GLES_OP_BASE + 0)
/* Present: write the frame into a CPU-addressable guest buffer, CoreAnimation's surface. args: base (guest VA),
 * stride in bytes, width, height, format */
#define GLES_OP_PRESENT_SURFACE         (GLES_OP_BASE + 1)

/* The front end's own log, forwarded to the host: its fd 2 goes nowhere readable, and only the guest side knows
 * whether CoreAnimation took a surface or a frame. args: guest pointer to bytes, length */
#define GLES_OP_LOG                     (GLES_OP_BASE + 2)
/* target, base, stride, width, height, FourCC, UV base, UV stride[, IOSurface ID].
 * A zero base detaches the currently bound texture from guest memory.
 * GLES_SURFACE_WINDOW_ORDER in the target: the memory's first row is the texture's LAST (an
 * EGL pixmap's order, 1.x/2.x's render targets: row 0 is the top of the screen, GL's y=0 the
 * bottom), so the upload and the write-back each reverse the rows. An older host refuses it
 * as a target it does not know. The ID (when sent, and not 0) keys the host's record of the
 * surface's pages. */
#define GLES_OP_BIND_SURFACE            (GLES_OP_BASE + 3)
#define GLES_SURFACE_WINDOW_ORDER       0x80000000u
/* Native context lifecycle. New operations return opaque positive handles;
 * a zero sharegroup handle means the backend only supports legacy contexts. */
#define GLES_OP_NEW_SHAREGROUP          (GLES_OP_BASE + 4)
#define GLES_OP_DELETE_SHAREGROUP       (GLES_OP_BASE + 5)
/* NEW_CONTEXT accepts [sharegroup] from older shims or [sharegroup, API]
 * with explicit API 1/2. The older form remains unknown (0), never guessed
 * from the current program or firmware. CGL accepts both; EGL requires API.
 * -1 permits an older-host retry; -2 means explicitly unsupported API, no retry. */
#define GLES_OP_NEW_CONTEXT             (GLES_OP_BASE + 6)
#define GLES_OP_DELETE_CONTEXT          (GLES_OP_BASE + 7)
/* Accepted CA drawable width and height, before GL size queries/draws.
 * Old shims retain the panel-sized default. The request ABI is unchanged. */
#define GLES_OP_DRAWABLE_STORAGE        (GLES_OP_BASE + 8)

/* A command buffer of calls the guest queued: args[0] = its guest VA, args[1] = its length in 32-bit words. Each
 * record is [slot | argc << 16, argc args], run in order as if it had trapped alone. Only calls that return nothing
 * and pass no guest pointer are queued. */
#define GLES_OP_BATCH                   (GLES_OP_BASE + 9)
/* Optional implemented renderer features. Unknown on older cores => no bits. */
#define GLES_OP_CAPABILITIES            (GLES_OP_BASE + 10)
#define GLES_CAP_FRAMEBUFFER_FETCH      1u
/* The A6's shim behavior (contrib/gles-public/opengles.c): OES_mapbuffer and EXT_map_buffer_range advertised, the
 * stock engine's thread slot published so cached callers (VectorKit, CoreImage) dispatch, and a glFinish before each
 * APPLE_sync fence. A host without them (every other board's: gles_host_set_a6) keeps the shim as those boards were
 * qualified with. */
#define GLES_CAP_MAP_BUFFER             2u
#define GLES_CAP_NATIVE_DISPATCH        4u
#define GLES_CAP_FENCE_FINISH           8u
/* args: an ES error. A call the guest shim refuses itself (gles_stub: an entry point with no host implementation)
 * sets the context's error the way a refusal on the host does, so the app's glGetError sees it. */
#define GLES_OP_SET_ERROR               (GLES_OP_BASE + 11)
#define GLES_BATCH_MAX_WORDS            4096

/* Surface pixel formats, as IOSurfaceGetPixelFormat reports them (FourCC). */
#define GLES_SURFACE_BGRA32             0x42475241  /* 'BGRA' */
#define GLES_SURFACE_RGBA32             0x52474241  /* 'RGBA' */
/* 16 bits per pixel, not 32. A CAEAGLLayer that asked for
 * kEAGLColorFormatRGB565 gets this, and every size in the present path has to
 * follow the format rather than assume four bytes. */
#define GLES_SURFACE_RGB555 0x4c353535 /* L555: opaque little-endian RGB555 */
#define GLES_SURFACE_RGB555_BE         0x00000010  /* CoreVideo 16BE555 */
#define GLES_SURFACE_RGB565             0x4c353635  /* 'L565' */
/* 8 bits of alpha per pixel: CoreAnimation's shadow masks (a popover's, a layer's shadowPath). */
#define GLES_SURFACE_A8                 0x41303038  /* 'A008' */
/* The rest of what QuartzCore and IOSurface name (immediates in every firmware from 5F138
 * to 8C148): 8-bit luminance, the two packed 16-bit RGBA orders and the 32-bit orders. */
#define GLES_SURFACE_L8                 0x4c303038  /* 'L008' */
#define GLES_SURFACE_Y420               0x79343230  /* 'y420': Y, Cb and Cr apart, video range (1.x's movies) */
#define GLES_SURFACE_2VUY               0x32767579  /* '2vuy': Cb, Y, Cr, Y, video range (2.x's movies) */
#define GLES_SURFACE_RGBA4444           0x34343434  /* '4444' */
#define GLES_SURFACE_RGBA5551           0x31353535  /* '1555' */
#define GLES_SURFACE_ARGB32             0x41524742  /* 'ARGB' */
#define GLES_SURFACE_ABGR32             0x41424752  /* 'ABGR' */
/* Two 8-bit channels, luminance then alpha (CoreVideo's '2C08'): 5.x CoreAnimation's text
 * layers (the home screen's icon labels), on IOSurfaces it gives no pixel format; glishim
 * names them from the attach's GL_LUMINANCE_ALPHA / GL_UNSIGNED_BYTE. */
#define GLES_SURFACE_LA88               0x32433038  /* '2C08' */
/* The same two channels as 7.x QuartzCore names them on its IOSurfaces (text and glyph layers). */
#define GLES_SURFACE_LA88_IOS7          0x4c413838  /* 'LA88' */
#define GLES_SURFACE_LA8_IOS10          0x4c413038  /* 'LA08': CoreImage kCIFormatLA8 */
/* CoreVideo's high precision formats. The two integer formats have big-endian
 * samples; RGhA has little-endian IEEE half-float samples. */
#define GLES_SURFACE_ARGB64            0x62363461  /* 'b64a' */
#define GLES_SURFACE_AG32              0x62333261  /* 'b32a' */
#define GLES_SURFACE_RGBA16F           0x52476841  /* 'RGhA' */
/* 16 bits, A1R5G5B5 little-endian (premultiplied: a clear pixel is 0), in rows: 3.1.3's album
 * covers (ArtworkCache's 320x320, 16-bit skip-first data) as CoreAnimation hands them over. */
#define GLES_SURFACE_ARGB1555           0x35353531  /* '5551' */
/* The same 16 bits in the GPU's twiddled
 * order instead of rows: a square power-of-two surface whose pixel (x, y) is at the index
 * that interleaves their bits, y's in the even ones. Cover Flow's album covers and their
 * placeholder (4.2.1: 512x512, stride 1024); IOSurface and QuartzCore name it from 7E18. */
#define GLES_SURFACE_ARGB1555_TWIDDLED  0x73353531  /* 's551' */

#ifndef OUT_OF_TREE_BUILD
int64_t qc_handle_gles(CPUState *cpu, qc_gles_args_t *a);
/* Guest-pointer access for the GL host: faults untouched pages in (guest-gles.c). */
int gles_guest_rw(CPUState *cpu, vaddr va, void *buf, size_t len, bool write);
/* Guest memory through the host pointers in the vCPU's TLB, as its own loads and stores reach it. False, having
 * possibly copied part, when a page needs the full path (not plain RAM in the TLB, unmapped, not permitted). */
bool guest_rw_ram(CPUState *cpu, vaddr va, uint8_t *buf, size_t len, bool write);
bool gles_guest_fault_pending(void);
/* Host-only native draw sections: no guest memory accesses, GL reentry, or
 * migration/reset callbacks. The guest executor remains serialized while the
 * BQL is released. Pair begin/end on the same vCPU thread. */
bool gles_native_begin(void);
void gles_native_end(bool unlocked);
int64_t gles_host_call(CPUState *cpu, uint32_t slot, uint32_t ctx,
                       uint32_t argc, const uint32_t *args);
bool gles_host_claim(void);
void gles_host_leave(void);
void gles_host_reset(void);
int gles_host_context_count(void);
/* Every refusal the bridge makes, by name ("surface:A008", "teximage:0x1906/0x8033",
 * "slot:807"), counted per call and logged once; a guest shim reports its own through
 * GLES_OP_LOG as "[gles-reject] NAME COUNT". True the first time a name is seen, so the
 * caller can add detail to the log. */
bool gles_host_refuse(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
/* "NAME\tCOUNT\n" per name, sorted: the machine's gles-rejects property. Caller frees. */
char *gles_host_rejects(void);
/* The names whose count moved since *serial (0 at first), which this updates, as "NAME\tCOUNT\tCALL\n"
 * per name, sorted: CALL is the GL function the refusal is about (gles_id_name of the wire id in
 * slot:ID or glerror:ID:ERROR, a shim's shim:unimpl:NAME), or empty. NULL when none moved. Any
 * thread; caller frees. */
char *gles_host_refusals(uint64_t *serial);
/* gles-debug=on: a refused texture or surface samples magenta and a refused draw paints
 * the viewport magenta, so a screenshot shows the gap; off, the least-bad fallback stays. */
void gles_host_set_debug(bool on);
bool gles_host_debug(void);
/* The newest write generation the bridge recorded on RAM [addr, addr + len): it clears QEMU's
 * VGA dirty bits of every surface page it checks (its own write-backs included), so a display
 * model that scans such pages out through the dirty log compares this too, or misses frames. */
uint64_t gles_host_ram_gen(uint64_t addr, uint64_t len);
/* The machine's gl-renderer property: "cgl", or "angle" for the experimental ANGLE renderer, which a
 * boot takes where the build has it and ANGLE opens (else it says so and stays on CGL). Set before the
 * machine's first reset; every board's class adds it. */
void gles_host_class_init(struct ObjectClass *oc);
/* The A6's renderer features, on the machine that calls it (s5l8950.c) */
void gles_host_set_a6(bool on);
#endif

#endif /* HW_ARM_GUEST_SERVICES_GLES_H */
