/*
 * Feasibility-spike probe (wasm spike): with SPIKE_PROBE=<seconds> set, prints
 * once a wall second to stderr the elapsed time, the instruction count (with
 * -icount) and the screen's mean luma, and quits after <seconds> (0: never),
 * writing the screen to SPIKE_SHOT (a PPM) first if that is set (every second with
 * SPIKE_SHOT_EVERY=1, for the browser page's canvas); SPIKE_CONT=1 runs a
 * machine that loaded paused. SPIKE_EVERY_MS sets the tick (default 1000).
 * SPIKE_SCRIPT="MS:OP[:X:Y];..." injects input at guest-clock offsets from the
 * first tick that finds the machine running, so that with -icount every build
 * does the same guest work: d/m/u touch down/move/up at X,Y (320x480), hd/hu
 * Home down/up, p translate the IT_TB_PRELOAD set (accel/tcg/tb-trace.c), q quit.
 * Each prints a "spike-mark" line and a "spike-stat" line of translation
 * counters. Inert unset.
 */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "ui/console.h"
#include "ui/input.h"
#include "hw/core/cpu.h"
#include "exec/translation-block.h"
#include "accel/tcg/tb-trace.h"
#include "exec/icount.h"
#include "system/runstate.h"
#include "qapi/error.h"
#include "qapi/qapi-commands-misc.h"
#include "hw/arm/spike-probe.h"
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

static QEMUTimer *probe_timer;
static int64_t probe_start;
static double probe_quit_at;

static double probe_screen(const char *ppm)
{
    QemuConsole *con = qemu_console_lookup_by_index(0);
    DisplaySurface *s;
    double sum = 0;

    if (!con) {
        return -1;
    }
    graphic_hw_update(con);
    s = qemu_console_surface(con);
    if (!s || surface_bits_per_pixel(s) != 32) {
        return -1;
    }
    int w = surface_width(s), h = surface_height(s), stride = surface_stride(s);
    uint8_t *data = surface_data(s);
    FILE *f = ppm ? fopen(ppm, "wb") : NULL;
    if (f) {
        fprintf(f, "P6\n%d %d\n255\n", w, h);
    }
    for (int y = 0; y < h; y++) {
        uint32_t *row = (uint32_t *)(data + y * stride);
        for (int x = 0; x < w; x++) {
            uint8_t rgb[3] = { row[x] >> 16, row[x] >> 8, row[x] };
            sum += rgb[0] + rgb[1] + rgb[2];
            if (f) {
                fwrite(rgb, 1, 3, f);
            }
        }
    }
    if (f) {
        fclose(f);
    }
    return sum / (3.0 * 255 * w * h);
}

static QEMUTimer *script_timer;
static char *script_next;
static int64_t script_base;
static int probe_every_ms = 1000;

static void probe_quit(void)
{
    probe_screen(getenv("SPIKE_SHOT"));
#ifdef __EMSCRIPTEN__
    emscripten_force_exit(0); /* exit() from a pthread leaves Node waiting */
#endif
    exit(0); /* -no-shutdown would turn a shutdown request into a pause */
}

static void script_key(QKeyCode q, bool down)
{
    qemu_input_event_send_key_qcode(NULL, q, down);
}

static void script_step(void *opaque)
{
    while (script_next && *script_next) {
        int ms, x = 0, y = 0, n = 0;
        char op[4];
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

        if (sscanf(script_next, "%d:%3[a-z]%n:%d:%d%n", &ms, op, &n, &x, &y, &n) < 2) {
            fprintf(stderr, "spike: bad SPIKE_SCRIPT at '%s'\n", script_next);
            exit(2);
        }
        if (script_base + ms * 1000000LL > now) {
            timer_mod(script_timer, script_base + ms * 1000000LL);
            return;
        }
        fprintf(stderr, "spike-mark op=%s t=%.3f icount=%" PRId64 " vt=%.3f\n", op,
                (qemu_clock_get_us(QEMU_CLOCK_REALTIME) - probe_start * 1000) / 1e6,
                icount_enabled() ? icount_get_raw() : (int64_t)-1, now / 1e9);
        tb_trace_report(op);
        if (!strcmp(op, "q")) {
            tb_trace_save();
            probe_quit();
        } else if (op[0] == 'p') {
            tb_trace_preload(first_cpu);
        } else if (op[0] == 'h') {
            bool down = op[1] == 'd';
            /* Home is the board's Cmd+Shift+H chord. */
            script_key(Q_KEY_CODE_META_L, down);
            script_key(Q_KEY_CODE_SHIFT, down);
            script_key(Q_KEY_CODE_H, down);
        } else {
            qemu_input_queue_abs(NULL, INPUT_AXIS_X, x, 0, 320);
            qemu_input_queue_abs(NULL, INPUT_AXIS_Y, y, 0, 480);
            if (op[0] != 'm') {
                qemu_input_queue_btn(NULL, INPUT_BUTTON_LEFT, op[0] == 'd');
            }
            qemu_input_event_sync();
        }
        script_next += n;
        script_next += *script_next == ';';
    }
}

static void probe_tick(void *opaque)
{
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    double t = (now - probe_start) / 1000.0;
    bool quit = probe_quit_at > 0 && t >= probe_quit_at;
    double luma = probe_screen(quit || getenv("SPIKE_SHOT_EVERY") ? getenv("SPIKE_SHOT") : NULL);

    fprintf(stderr, "spike t=%.2f icount=%" PRId64 " vt=%.3f luma=%.3f\n", t,
            icount_enabled() ? icount_get_raw() : (int64_t)-1,
            qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9, luma);
    /* A state saved paused (as the helper's Stop saves) loads paused: SPIKE_CONT runs it. */
    if (getenv("SPIKE_CONT") && runstate_check(RUN_STATE_PAUSED)) {
        qmp_cont(&error_fatal); /* not vm_start(): an incoming machine's block devices need activating */
    }
    if (quit) {
        probe_quit();
    }
    if (script_next && !script_timer && runstate_is_running()) {
        script_base = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        script_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, script_step, NULL);
        script_step(NULL);
    }
    timer_mod(probe_timer, now + probe_every_ms);
}

void spike_probe_init(void)
{
    const char *env = getenv("SPIKE_PROBE");

    if (!env) {
        return;
    }
    probe_quit_at = atof(env);
    script_next = g_strdup(getenv("SPIKE_SCRIPT"));
    if (getenv("SPIKE_EVERY_MS")) {
        probe_every_ms = MAX(atoi(getenv("SPIKE_EVERY_MS")), 10);
    }
    probe_start = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    probe_timer = timer_new_ms(QEMU_CLOCK_REALTIME, probe_tick, NULL);
    timer_mod(probe_timer, probe_start + probe_every_ms);
}
