/*
 * Feasibility-spike probe (wasm spike): with SPIKE_PROBE=<seconds> set, prints
 * once a wall second to stderr the elapsed time, the instruction count (with
 * -icount) and the screen's mean luma, and quits after <seconds> (0: never),
 * writing the screen to SPIKE_SHOT (a PPM) first if that is set (every second with
 * SPIKE_SHOT_EVERY=1, for the browser page's canvas); SPIKE_CONT=1 runs a
 * machine that loaded paused. SPIKE_EVERY_MS sets the tick (default 1000).
 * SPIKE_SCRIPT="MS:OP[:X:Y];..." injects input at guest-clock offsets from the
 * first tick that finds the machine running, so that with -icount every build
 * does the same guest work: d/m/u touch down/move/up at X,Y (in points: 320x480, an iPad 1024x768), and with
 * a digit after it that finger's (d1: the second), hd/hu Home down/up, ld/lu the
 * sleep button, +d/+u and -d/-u the volume buttons, id/iu an iPhone's ring switch (d: silent), a tilt to X degrees of roll
 * and Y of pitch, s write the screen to SPIKE_SHOT-MS.ppm, q quit, p translate the IT_TB_PRELOAD set
 * (accel/tcg/tb-trace.c; without a p it is done before the machine runs).
 * Each prints a "spike-mark" line and a "spike-stat" line of translation
 * counters. SPIKE_SHIFT=N makes the scripted part run at 1000/2^N MIPS on the guest's clock
 * and skip idle time (with -icount shift=0). SPIKE_FRAMES=hash samples the scanned-out picture at every display refresh,
 * SPIKE_FRAMES=flip only the guest's swaps (no blit); at the quit they print a "frame" line for each
 * refresh with a swap or a new picture, an "input" line for each scripted event (at: its due time,
 * vt/t: when it was injected) and the GL bridge's calls since the script's start. In a page,
 * SPIKE_CANVAS=1 also hands each new picture to Module.onFrame, to be drawn. Inert unset.
 */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "qemu/doing.h"
#include "ui/console.h"
#include "ui/input.h"
#include "hw/core/cpu.h"
#include "hw/core/qdev.h"
#include "exec/translation-block.h"
#include "accel/tcg/tb-trace.h"
#include "exec/icount.h"
#include "system/runstate.h"
#include "system/system.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qapi/qapi-commands-misc.h"
#include "qobject/qdict.h"
#include "qobject/qjson.h"
#include "hw/arm/spike-probe.h"
#include "hw/arm/ipod_touch_buttons.h"
#include "hw/arm/ipod_touch_lis302dl.h"
#include "hw/arm/ipod-agent.h"
#include "hw/arm/ipod_touch_multitouch.h"
#include "hw/arm/guest-services/gles.h"
#include "qemu/bitops.h"
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include "hw/core/sysbus.h"
#include "hw/arm/ipod_touch_2g.h"
#include "net/web.h"
#endif

static QEMUTimer *probe_timer;
static int64_t probe_start;
static double probe_quit_at;
static bool live_held;            /* the page is out of sight: only it lets the machine go on */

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

char spike_probe_frames;
uint32_t spike_probe_swaps;

typedef struct ProbeEvent {
    int64_t t, vt, icount, at;  /* host us; guest ns; instructions; an input's due time, guest ns */
    uint32_t swaps, hash[2];    /* the picture's upper and lower half */
    int32_t picture;            /* its number among those the page was given, or -1: its hash is known at the end */
    char op[4];
} ProbeEvent;

static GArray *events;
static uint64_t refreshes, sample_ns;
static bool preload_due;         /* at the first picture */

static void probe_event(ProbeEvent e)
{
    if (preload_due && !e.op[0]) {
        preload_due = false;
        tb_trace_preload_soon(first_cpu);
    }
    e.t = qemu_clock_get_us(QEMU_CLOCK_REALTIME) - probe_start * 1000;
    e.vt = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    e.icount = icount_enabled() ? icount_get_raw() : -1;
    g_array_append_val(events, e);
}

void spike_probe_frame(QemuConsole *con, int64_t t0)
{
    static ProbeEvent last = { .swaps = UINT32_MAX };   /* the first refresh is a new picture: what a restored state shows */
    ProbeEvent e = { .swaps = spike_probe_swaps, .picture = -1 };

    refreshes++;
#ifdef __EMSCRIPTEN__
    static uint32_t given;

    if (webgl_presents() != given) {        /* this refresh went from the GPU to the page */
        given = webgl_presents();
        e.picture = given - 1;
        probe_event(e);
        last = (ProbeEvent){ .swaps = e.swaps, .hash = { ~0u, ~0u } };  /* the console's next picture is a new one; black is 0 */
        return;
    }
    if (lcd_console_behind) {               /* the panel turned to a page that is the picture the page has */
        if (e.swaps != last.swaps) {
            e.picture = given - 1;
            probe_event(e);
            last.swaps = e.swaps;
        }
        return;
    }
#endif
    if (spike_probe_frames == 'h') {
        DisplaySurface *s = qemu_console_surface(con);
        uint64_t *p = surface_data(s);
        size_t half = (size_t)surface_stride(s) * surface_height(s) / 16;

        for (int part = 0; part < 2; part++) {
            uint64_t h = 0;

            for (size_t i = 0; i < half; i++) {
                h = (rol64(h, 5) ^ *p++) * 0x9e3779b97f4a7c15ULL;
            }
            e.hash[part] = h >> 32;
        }
    }
    sample_ns += qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - t0;
    if (memcmp(e.hash, last.hash, sizeof(e.hash)) || e.swaps != last.swaps) {
        last = e;
#ifdef __EMSCRIPTEN__
        DisplaySurface *s = qemu_console_surface(con);

        if (getenv("SPIKE_CANVAS") && webgl_present_pixels(surface_data(s), surface_width(s), surface_height(s))) {
            given = webgl_presents();
            e.picture = given - 1;
        }
        probe_event(e);
        if (getenv("SPIKE_CANVAS") && e.picture < 0) {
            MAIN_THREAD_ASYNC_EM_ASM({
                Module.onFrame(HEAPU8.slice($0, $0 + $1 * $2 * 4), $1, $2, $3);
            }, (double)(uintptr_t)surface_data(s), surface_width(s), surface_height(s), emscripten_get_now());
        }
#else
        probe_event(e);
#endif
    }
}

static void probe_dump(void)
{
#ifdef __EMSCRIPTEN__
    webgl_report();
#endif
    for (guint i = 0; i < events->len; i++) {
        ProbeEvent *e = &g_array_index(events, ProbeEvent, i);

#ifdef __EMSCRIPTEN__
        if (!e->op[0] && e->picture >= 0) {
            webgl_picture_hash(e->picture, e->hash);
        }
#endif
        if (e->op[0]) {
            fprintf(stderr, "input op=%s t=%.6f vt=%.6f at=%.6f icount=%" PRId64 "\n", e->op,
                    e->t / 1e6, e->vt / 1e9, e->at / 1e9, e->icount);
        } else {
            fprintf(stderr, "frame t=%.6f vt=%.6f icount=%" PRId64 " swaps=%u hash=%08x:%08x\n",
                    e->t / 1e6, e->vt / 1e9, e->icount, e->swaps, e->hash[0], e->hash[1]);
        }
    }
    fprintf(stderr, "refreshes=%" PRIu64 " sample_ms=%.1f\n", refreshes, sample_ns / 1e6);
    qc_gles_dump_stats();
}

static QEMUTimer *script_timer;
static char *script_next;
static int64_t script_base;
static int probe_every_ms = 1000;
static QEMUTimer *cont_timer;

static void probe_quit(void)
{
    if (events) {
        probe_dump();
    }
    probe_screen(getenv("SPIKE_SHOT"));
#ifdef __EMSCRIPTEN__
    emscripten_force_exit(0); /* exit() from a pthread leaves Node waiting */
#endif
    exit(0); /* -no-shutdown would turn a shutdown request into a pause */
}

static LIS302DLState *accelerometer(void)
{
    return LIS302DL(object_resolve_path_type("", TYPE_LIS302DL, NULL));
}
static void press(IPodTouchButton button, bool down)
{
    /* each does nothing on a machine that is not its own */
    ipod_touch_press_button(button, down);
    ipod_touch_1g_press_button(button, down);
    s5l8920_press_button(button, down);
    ipad1_press_button(button, down);
}

static void probe_input(const char *op, int x, int y)
{
    DisplaySurface *s = qemu_console_surface(qemu_console_lookup_by_index(0));
    int scale = surface_width(s) == 640 ? 2 : 1, width = surface_width(s) / scale, height = surface_height(s) / scale;

    if (op[0] == 'h' || op[0] == 'l') {
        press(op[0] == 'h' ? IPOD_TOUCH_BUTTON_HOME : IPOD_TOUCH_BUTTON_POWER, op[1] == 'd');
    } else if (op[0] == 'a') {
        LIS302DLState *accel = accelerometer();
        lis302dl_apply_attitude(accel, y, x, accel->flat_pose);
    } else if (op[0] == '+' || op[0] == '-') {
        press(op[0] == '+' ? IPOD_TOUCH_BUTTON_VOLUP : IPOD_TOUCH_BUTTON_VOLDOWN, op[1] == 'd');
    } else if (op[0] == 'i') {
        object_property_set_bool(qdev_get_machine(), "ring-switch", op[1] == 'd', NULL);    /* only an iPhone has it */
    } else if (op[1] > '0' && op[1] < '0' + MT_MAX_FINGERS) {
        int finger = op[1] - '0';

        /* its place before what happened to it, or the digitizer drops the press */
        qemu_input_queue_mtt_abs(NULL, INPUT_AXIS_X, x, 0, width, finger, finger);
        qemu_input_queue_mtt_abs(NULL, INPUT_AXIS_Y, y, 0, height, finger, finger);
        qemu_input_queue_mtt(NULL, op[0] == 'd' ? INPUT_MULTI_TOUCH_TYPE_BEGIN : op[0] == 'm' ?
                             INPUT_MULTI_TOUCH_TYPE_UPDATE : INPUT_MULTI_TOUCH_TYPE_END, finger, finger);
        qemu_input_event_sync();
    } else {
        qemu_input_queue_abs(NULL, INPUT_AXIS_X, x, 0, width);
        qemu_input_queue_abs(NULL, INPUT_AXIS_Y, y, 0, height);
        if (op[0] != 'm') {
            qemu_input_queue_btn(NULL, INPUT_BUTTON_LEFT, op[0] == 'd');
        }
        qemu_input_event_sync();
    }
}

#ifdef __EMSCRIPTEN__
/* SPIKE_LIVE: input from the page's own thread, which must not wait for this one. */
typedef struct LiveInput { char op[4]; int x, y; uint8_t *data; } LiveInput;
static LiveInput live[256];
static uint32_t live_put, live_got;
static QEMUTimer *live_timer;
static QEMUBH *live_bh;

static bool live_push(LiveInput e)
{
    uint32_t put = live_put;

    if (put - qatomic_load_acquire(&live_got) == ARRAY_SIZE(live)) {
        return false;
    }
    live[put % ARRAY_SIZE(live)] = e;
    qatomic_store_release(&live_put, put + 1);
    if (qatomic_read(&live_bh)) {        /* else this is before the machine is there, which looks itself */
        qemu_bh_schedule(live_bh);
    }
    return true;
}

/* As a script's input; also 'w', what a phone's accelerometer reads, in 1/64 g: x, y, and z as the op's second byte. */
EMSCRIPTEN_KEEPALIVE void spike_live(int op, int op2, int x, int y);
EMSCRIPTEN_KEEPALIVE void spike_live(int op, int op2, int x, int y)
{
    live_push((LiveInput){ .op = { op, op2 }, .x = MIN(MAX(x, -320), 319), .y = MIN(MAX(y, -480), 479) });
}

/* For watch.mjs: where doing_words is. */
EMSCRIPTEN_KEEPALIVE double spike_doing(void);
EMSCRIPTEN_KEEPALIVE double spike_doing(void)
{
    return (uintptr_t)doing_words;
}

static void spike_running(void *opaque, bool running, RunState state)
{
    doing_set(DOING_RUNNING, running);
}

/* The page's way to the guest agent and to contrib/it-install (ipod-agent.h). A buffer from spike_buffer is given up to
 * spike_send: 'r', an agent request (a string); 'b', the next LENGTH bytes of the app being installed; 'n', without
 * a buffer, that LENGTH is the next one's stream (0: none); 't', the blocks
 * recorded for it; 'q', whether the page is hidden. For hooks.mjs: 'g', tell the page what the guest does
 * (Module.onGuest), with 2 also taking the web links it opens; 'k', type the character LENGTH; 'v', a string for the
 * guest's pasteboard; 'c', a string for an iPhone's modem (live_modem); 'z', hold the machine (1) or let it go on (0); 's',
 * give the page what it keeps (Module.onKept), all of the NAND's if LENGTH is 2. For network.mjs: 'y', an Ethernet frame of
 * LENGTH bytes. False when there is no room now. Pointers are doubles, which JavaScript's numbers are. */
EMSCRIPTEN_KEEPALIVE double spike_buffer(int size);
EMSCRIPTEN_KEEPALIVE double spike_buffer(int size)
{
    return (uintptr_t)g_malloc(size);
}

EMSCRIPTEN_KEEPALIVE void spike_free(double buffer);
EMSCRIPTEN_KEEPALIVE void spike_free(double buffer)
{
    g_free((void *)(uintptr_t)buffer);
}

EMSCRIPTEN_KEEPALIVE bool spike_send(int op, double buffer, int length);
EMSCRIPTEN_KEEPALIVE bool spike_send(int op, double buffer, int length)
{
    return live_push((LiveInput){ .op = { op }, .x = length, .data = (uint8_t *)(uintptr_t)buffer });
}

static int live_tells;
static int64_t live_tells_from;

static void live_hold(bool hold)
{
    if (hold && runstate_is_running()) {
        vm_stop(RUN_STATE_PAUSED);
        live_held = true;
    } else if (!hold && live_held) {
        vm_start();
        live_held = false;
        /* the guest's first answers after a rest: until then its last ones look stale */
        live_tells_from = qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 500;
    }
}

/* Gives text (malloc'd) up to the page. */
static void live_tell(const char *kind, char *text)
{
    MAIN_THREAD_ASYNC_EM_ASM({ Module.onGuest(UTF8ToString($0), UTF8ToString($1)); Module._spike_free($1); },
                             (double)(uintptr_t)kind, (double)(uintptr_t)text);
}

static void live_tell_guest(IPodAgent *agent)
{
    static uint64_t reported, copied;
    static int wanted = -1, dark = -1;
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    char *text;

    if (!live_tells || live_held || now < live_tells_from) {
        return;
    }
    if (agent && (text = ipod_agent_report(agent, now, &reported))) {
        live_tell("report", text);
    }
    if ((text = guest_pb_guest_text(&copied))) {
        live_tell("copy", text);
    }
    if (agent && live_tells > 1 && (text = ipod_agent_take_link(agent))) {
        live_tell("link", text);
    }
    if (lcd_backlight_is_off() != dark) {     /* the last picture stays with the page */
        dark = lcd_backlight_is_off();
        live_tell("dark", g_strdup(dark ? "1" : ""));
    }
    bool wants = agent && ipod_agent_wants_text(agent, now);
    if (wants != wanted) {
        wanted = wants;
        live_tell("text", g_strdup(wants ? "1" : ""));
    }
}

/* An iPhone's modem, as contrib/macos-app's qemu_ios_ui_modem_* drive it: sets PROPERTY=VALUE if there is one, and tells
 * the page how things stand then (Module.onModem), with why it was refused. Without a modem nothing answers. */
static void live_modem(const char *set)
{
    static const char *const strs[] = { "carrier", "call-state", "last-mo-sms" };
    static const char *const ints[] = { "signal-dbm", "mo-sms-count" };
    static const char *const bools[] = { "registered", "sim-present" };
    Object *modem = object_resolve_path_component(OBJECT(qdev_get_machine()), "baseband-modem");
    g_auto(GStrv) pair = g_strsplit(set, "=", 2);
    g_autoptr(QDict) is = qdict_new();
    Error *err = NULL;

    if (!modem) {
        return;
    }
    if (*pair && pair[1] && !object_property_parse(modem, pair[0], pair[1], &err)) {
        qdict_put_str(is, "error", error_get_pretty(err));
        error_free(err);
    }
    for (int i = 0; i < ARRAY_SIZE(strs); i++) {
        g_autofree char *value = object_property_get_str(modem, strs[i], &error_abort);
        qdict_put_str(is, strs[i], value);
    }
    for (int i = 0; i < ARRAY_SIZE(ints); i++) {
        qdict_put_int(is, ints[i], object_property_get_int(modem, ints[i], &error_abort));
    }
    for (int i = 0; i < ARRAY_SIZE(bools); i++) {
        qdict_put_bool(is, bools[i], object_property_get_bool(modem, bools[i], &error_abort));
    }
    MAIN_THREAD_ASYNC_EM_ASM({ Module.onModem(UTF8ToString($0)); Module._spike_free($0); },
                             (double)(uintptr_t)g_string_free(qobject_to_json(QOBJECT(is)), false));
}

static bool live_hidden;

#define KEEP_FRAME_MS 50
#define KEEP_PAGE_MS 1000

/* A state has no depth buffers: what an app still draws into half a frame would lie in the wrong order. So an iPod is
 * kept at the end of its app's frame, if that comes soon. And once what it reads from its disk has come, which the stop
 * would otherwise wait for with everything standing still. */
static bool live_awaits_frame(int64_t now)
{
    static int64_t since;
    bool waits = runstate_is_running() && ((fmss_awaits_page() && (!since || now < since + KEEP_PAGE_MS)) ||
                                           (gles_stop_when_drawn(true) && (!since || now < since + KEEP_FRAME_MS)));

    if (!waits) {
        gles_stop_when_drawn(false);
        since = 0;
    } else if (!since) {
        since = now;
    }
    return waits;
}

/* To the page's Module.onKept, which copies them before this returns: the memory, what the NAND and NOR hold, and the
 * devices in /keep.dev, all of one moment. */
static void live_keep(bool all)
{
    bool runs = runstate_is_running();
    int64_t start = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
    Error *err = NULL;
    uint32_t pages = 0;

    if (runs) {
        vm_stop(RUN_STATE_PAUSED);
    }
    SpikeKept *changed = spike_keep_save("/keep.dev", all, &pages, &err);
    int64_t collected = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
    if (err) {
        warn_report_err(err);
    }
    MAIN_THREAD_EM_ASM({ Module.onKept($0, $1); }, (double)(uintptr_t)changed, pages);
    g_free(changed);
    if (runs) {
        vm_start();
    }
    fprintf(stderr, "spike: kept: collected in %.1f ms, stood still for %.1f ms, %u pages of memory\n", (collected - start) / 1e3,
            (qemu_clock_get_us(QEMU_CLOCK_REALTIME) - start) / 1e3, pages);
}

static void live_agent(LiveInput *e, IPodAgent *agent)
{
    Object *machine = qdev_get_machine(), *ipod2 = object_dynamic_cast(machine, TYPE_IPOD_TOUCH_MACHINE);

    if (e->op[0] == 'r') {
        int error = ipod_agent_submit(agent, (char *)e->data);

        if (error) {
            fprintf(stderr, "spike: agent request refused: %s\n", ipod_agent_submit_error(error));
        }
        g_free(e->data);
    } else if (e->op[0] == 't') {
        tb_trace_add(first_cpu, e->data, e->x);
        g_free(e->data);
    } else if (e->op[0] == 'q') {
        live_hidden = e->x;
    } else if (e->op[0] == 'b') {
        g_autoptr(GBytes) bytes = g_bytes_new_take(e->data, e->x);

        ipod_agent_stream(agent, bytes);
    } else if (e->op[0] == 'g') {
        live_tells = e->x;
    } else if (e->op[0] == 'k') {
        if (ipod2) {            /* shortcut: no other machine has its ring of typed characters, see QC_POLL_INPUT */
            ipod_touch_kbd_enqueue(IPOD_TOUCH_MACHINE(ipod2), e->x);
        }
    } else if (e->op[0] == 'v') {
        object_property_set_str(machine, "pasteboard", (char *)e->data, NULL);
        g_free(e->data);
    } else if (e->op[0] == 'c') {
        live_modem((char *)e->data);
        g_free(e->data);
    } else if (e->op[0] == 'z') {
        live_hold(e->x);
    } else if (e->op[0] == 'y') {
        net_web_send(e->data, e->x);
        g_free(e->data);
    } else if (e->op[0] == 's') {
        live_keep(e->x == 2);
    } else if (e->op[0] == 'w') {
        lis302dl_apply_motion(accelerometer(), (double[3]){ e->x / 64.0, e->y / 64.0, (int8_t)e->op[1] / 64.0 });
    } else {
        ipod_agent_stream_open(agent, e->x);
    }
}

#define LIVE_BUSY_MS 500

static void live_poll(void *opaque)
{
    static uint64_t told;
    static int64_t busy_until;      /* an app's file and its answers come in quick succession */
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    IPodAgent *agent;

    /* not for 'w', which a phone in a hand sends all the time and nothing answers */
    if (live_got != qatomic_load_acquire(&live_put) && live[live_got % ARRAY_SIZE(live)].op[0] != 'w') {
        busy_until = now + LIVE_BUSY_MS;
    }
    timer_mod(live_timer, now + (now < busy_until ? 4 : 50));
    if (!runstate_is_running() && !live_held) {     /* restoring a state drops what the agent was asked before */
        return;
    }
    agent = ipod_agent_acquire();
    while (live_got != qatomic_load_acquire(&live_put)) {
        LiveInput *e = &live[live_got % ARRAY_SIZE(live)];

        /* Out of sight the machine is held, and then kept. What comes after either waits too. */
        if ((e->op[0] == 's' || (e->op[0] == 'z' && e->x)) && live_awaits_frame(now)) {
            timer_mod(live_timer, now + 1);
            break;
        } else if (e->op[0] == 'f') {     /* for record.mjs: the recording starts, and ends */
            tb_trace_forget(first_cpu);
        } else if (e->op[0] == 'e') {
            tb_trace_save();
            probe_quit();
        } else if (!agent && strchr("rbn", e->op[0])) {
            g_free(e->data);
        } else if (strchr("rbngkvwzstqcy", e->op[0])) {
            live_agent(e, agent);
        } else {
            probe_input(e->op, e->x, e->y);
        }
        qatomic_store_release(&live_got, live_got + 1);
    }
    tb_trace_rest(live_hidden || (agent && !ipod_agent_at_rest(agent)));
    if (!agent) {               /* 1.x has none */
        live_tell_guest(NULL);
        return;
    }
    uint64_t taken = ipod_agent_stream_taken(agent);
    if (taken != told) {
        told = taken;
        busy_until = now + LIVE_BUSY_MS;
        MAIN_THREAD_ASYNC_EM_ASM({ Module.onTaken($0); }, (double)taken);
    }
    char *result = ipod_agent_take_result(agent);
    if (*result) {
        MAIN_THREAD_ASYNC_EM_ASM({ Module.onAgent(UTF8ToString($0)); Module._spike_free($0); }, (double)(uintptr_t)result);
    } else {
        g_free(result);
    }
    live_tell_guest(agent);
    ipod_agent_free(agent);
}
#endif

static void script_step(void *opaque)
{
    while (script_next && *script_next) {
        int ms, x = 0, y = 0, n = 0;
        char op[4];
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

        if (sscanf(script_next, "%d:%3[a-z0-9+-]%n:%d:%d%n", &ms, op, &n, &x, &y, &n) < 2) {
            fprintf(stderr, "spike: bad SPIKE_SCRIPT at '%s'\n", script_next);
            exit(2);
        }
        if (script_base + ms * 1000000LL > now) {
            timer_mod(script_timer, script_base + ms * 1000000LL);
            return;
        }
        if (events) {
            ProbeEvent e = { .at = script_base + ms * 1000000LL };
            g_strlcpy(e.op, op, sizeof(e.op));
            probe_event(e);
        }
        if (!events || op[0] != 'm') {
            fprintf(stderr, "spike-mark op=%s t=%.3f icount=%" PRId64 " vt=%.3f\n", op,
                    (qemu_clock_get_us(QEMU_CLOCK_REALTIME) - probe_start * 1000) / 1e6,
                    icount_enabled() ? icount_get_raw() : (int64_t)-1, now / 1e9);
            tb_trace_report(op);
        }
        if (!strcmp(op, "q")) {
            tb_trace_save();
            probe_quit();
        } else if (op[0] == 's') {
            g_autofree char *shot = g_strdup_printf("%s-%d.ppm", getenv("SPIKE_SHOT"), ms);
            probe_screen(shot);
        } else if (op[0] == 'p') {
            tb_trace_preload(first_cpu);
        } else {
            probe_input(op, x, y);
        }
        script_next += n;
        script_next += *script_next == ';';
    }
}

/* A state saved paused (as the helper's Stop saves) loads paused: SPIKE_CONT runs it as soon as it is there. */
static void probe_cont(void *opaque)
{
    if (!runstate_check(RUN_STATE_PAUSED)) {
        timer_mod(cont_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 10);
        return;
    }
#ifdef __EMSCRIPTEN__
    if (getenv("SPIKE_KEEP")) {
        spike_keep_base();
        if (!access("/keep.mem", R_OK)) {
            int64_t start = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
            spike_keep_load("/keep.mem", "/keep.dev", &error_fatal);
            unlink("/keep.mem");
            unlink("/keep.dev");
            unlink("/keep.gl");
            unlink("/keep.phys");
            fprintf(stderr, "spike: the kept iPod loaded in %.1f ms\n", (qemu_clock_get_us(QEMU_CLOCK_REALTIME) - start) / 1e3);
        }
    }
#endif
    if (getenv("SPIKE_LIVE") && events) {
        preload_due = true;             /* it takes a second or more: the visitor sees the picture first */
    } else if (!strstr(script_next ?: "", ":p")) {
        tb_trace_preload(first_cpu); /* before the guest runs, not at a time in the script */
    }
    qmp_cont(&error_fatal); /* not vm_start(): an incoming machine's block devices need activating */
}

static void probe_tick(void *opaque)
{
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    double t = (now - probe_start) / 1000.0;
    bool quit = probe_quit_at > 0 && t >= probe_quit_at;
    /* A look reads the frame back from the GPU: not while a script's frames are timed. bench.py needs the luma. */
    bool look = !script_timer || quit || getenv("SPIKE_SHOT_EVERY") || !getenv("SPIKE_FRAMES");
    look &= !getenv("SPIKE_LIVE");
    double luma = look ? probe_screen(quit || getenv("SPIKE_SHOT_EVERY") ? getenv("SPIKE_SHOT") : NULL) : -1;

    fprintf(stderr, "spike t=%.2f icount=%" PRId64 " vt=%.3f luma=%.3f\n", t,
            icount_enabled() ? icount_get_raw() : (int64_t)-1,
            qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9, luma);
    if (quit) {
        probe_quit();
    }
    if (script_next && !script_timer && runstate_is_running()) {
        if (getenv("SPIKE_SHIFT")) {
            icount_set_speed(atoi(getenv("SPIKE_SHIFT")));
        }
        qc_gles_reset_stats();
#ifdef __EMSCRIPTEN__
        webgl_reset_report();
#endif
        script_base = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        script_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, script_step, NULL);
        script_step(NULL);
    }
    timer_mod(probe_timer, now + probe_every_ms);
}

static void probe_start_timer(Notifier *n, void *unused)
{
    const char *env = getenv("SPIKE_PROBE");

    probe_quit_at = atof(env);
    script_next = g_strdup(getenv("SPIKE_SCRIPT"));
    if (getenv("SPIKE_FRAMES")) {
        spike_probe_frames = getenv("SPIKE_FRAMES")[0];
        events = g_array_new(false, false, sizeof(ProbeEvent));
#ifdef __EMSCRIPTEN__
        if (spike_probe_frames == 'h') {
            webgl_hash_pictures();
        }
#endif
    }
#ifdef __EMSCRIPTEN__
    qemu_add_vm_change_state_handler(spike_running, NULL);
    doing_set(DOING_RUNNING, runstate_is_running());
    if (getenv("SPIKE_LIVE")) {
        live_timer = timer_new_ms(QEMU_CLOCK_REALTIME, live_poll, NULL);
        qatomic_store_release(&live_bh, qemu_bh_new(live_poll, NULL));
        live_poll(NULL);
    }
#endif
    if (getenv("SPIKE_EVERY_MS")) {
        probe_every_ms = MAX(atoi(getenv("SPIKE_EVERY_MS")), 10);
    }
    probe_start = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    probe_timer = timer_new_ms(QEMU_CLOCK_REALTIME, probe_tick, NULL);
    timer_mod(probe_timer, probe_start + probe_every_ms);
    if (getenv("SPIKE_CONT")) {
        cont_timer = timer_new_ms(QEMU_CLOCK_REALTIME, probe_cont, NULL);
        timer_mod(cont_timer, probe_start);
    }
}

static void probe_register(void)
{
    static Notifier start = { .notify = probe_start_timer };

    if (getenv("SPIKE_PROBE")) {
        qemu_add_machine_init_done_notifier(&start);
    }
}
type_init(probe_register)
