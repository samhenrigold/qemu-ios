/*
 * Fake cellular baseband for the emulated iPhones: the QEMU device.
 *
 * The M68's baseband lives on UART1 (the DeviceTree's /arm-io/baseband node); the
 * kernel wraps it in AppleReliableSerialLayer, so the guest only ever sees the
 * byte stream this model answers (see docs/baseband/commcenter-1.0.md). The device
 * owns the transport-independent core (ios_baseband_core.c) and rides it on a
 * chardev that the board hands to the UART as its backend:
 *
 *      dev = qdev_new("ios-baseband");
 *      ... set carrier / mcc-mnc / signal-dbm / registered / sim-present ...
 *      qdev_realize(dev, NULL, &error_fatal);
 *      qdev_prop_set_chr(uart, "chardev", ios_baseband_chardev(dev));
 *
 * The Mac app drives it over QMP (qom-set on the device's properties): carrier,
 * mcc-mnc, signal-dbm, registered, sim-present, battery-percent (wired by the
 * board from the PMU), voicemail, imei/imsi/iccid, answer-delay-ms, sim-file (where the SIM keeps
 * its PIN); the actions
 * incoming-call, remote-answer, remote-hangup and incoming-sms ("<num>|<text>");
 * the observables attached, power-offs, call-state, emergency-call, last-dialed, last-mo-sms,
 * mo-sms-count and sim-lock; and with gps=on (the 3GS) the GPS receiver's gps-fix.
 *
 * The 3GS and iPhone 4 put the same modem behind SPI2 instead (BasebandSPI's IFX
 * framing, docs/baseband/commcenter-4.2.1-3gs.md): with ifx-version 1/2 and
 * ifx-max-data set from the DT spi2 node there is no chardev; the board's
 * baseband SPI controller calls ios_baseband_spi_xfer() per frame and wires the
 * "mrdy" GPIO in and "srdy" GPIO out.
 *
 * Replies leave from a timer, never inside chr_write, for the same two reasons the
 * Bluetooth HCI chardev has: re-entering the UART model mid-write, and beating the
 * guest to its own receive setup. It also gives the model a millisecond to be a
 * baseband.
 */
#include "qemu/osdep.h"
#include "chardev/char.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/core/qdev.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "system/reset.h"
#include "migration/vmstate.h"
#include "system/runstate.h"
#include "hw/misc/ios_baseband.h"
#include "trace.h"
#include "hw/misc/ios_baseband_core.h"

#define TYPE_CHARDEV_IOS_BB "chardev-ios-baseband"

/* Latency between the core producing bytes and the UART seeing them. */
#define IOS_BB_LATENCY_MS 2

struct IosBbChardev {
    Chardev parent;

    IosBasebandState *dev;
};
typedef struct IosBbChardev IosBbChardev;

DECLARE_INSTANCE_CHECKER(IosBbChardev, IOS_BB_CHARDEV, TYPE_CHARDEV_IOS_BB)

static void iosbb_arm(IosBasebandState *s, int64_t at_ms);

/* The core calls this synchronously; bytes go out from the timer. */
static void iosbb_out(void *opaque, const uint8_t *buf, size_t len)
{
    IosBasebandState *s = opaque;

    if (s->out_len + len > sizeof(s->out)) {
        fprintf(stderr, "ios-bb: output backlog overflow, dropping %zu bytes\n", len);
        return;
    }
    memcpy(s->out + s->out_len, buf, len);
    s->out_len += len;
    iosbb_arm(s, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + IOS_BB_LATENCY_MS);
}

static void iosbb_flush(IosBasebandState *s)
{
    while (s->out_len) {
        int can = qemu_chr_be_can_write(s->chr);
        int have = s->out_len;

        if (can <= 0) {
            return;                             /* the UART is full; come back later */
        }
        if (can > have) {
            can = have;
        }
        qemu_chr_be_write(s->chr, s->out, can);
        memmove(s->out, s->out + can, have - can);
        s->out_len = have - can;
    }
}

/*
 * SPI handshake (IFX, as BasebandSPI v2 checks it: an SRDY timeout with SRDY already
 * high is an error, so every transfer needs a fresh rising edge). The AP sets the
 * frame up, raises MRDY and waits for SRDY; the frame moves while SRDY is high
 * (the controller's FIFOs only open then); the end of the frame (go cleared, or MRDY
 * falling) drops SRDY again, so the next transfer gets its own edge.
 * With nothing asked of it, SRDY rises on its own when the modem has something
 * to say (or credits to grant), which makes the AP start a transfer.
 */
static void iosbb_set_srdy(IosBasebandState *s, bool level)
{
    if (level != s->srdy_level) {
        if (getenv("IOS_BB_TRACE")) {
            fprintf(stderr, "%.3f ios-bb: SRDY %d\n", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e6, level);
        }
        s->srdy_level = level;
        qemu_set_irq(s->srdy, level);
        if (level && s->spi_ready) {
            s->spi_ready(s->spi_ready_opaque);
        }
    }
}

static void iosbb_srdy_update(IosBasebandState *s)
{
    /* Switched off (+CPWROFF): SRDY stays low once the OK has gone, whatever the AP asks. */
    if (s->bb.off && !ios_bb_ifx_pending(&s->ifx)) {
        return;
    }
    if (s->mrdy_level ||
        (!s->srdy_level && (s->frame_wanted || ios_bb_ifx_pending(&s->ifx)))) {
        iosbb_set_srdy(s, true);
    }
}

static void iosbb_mrdy(void *opaque, int n, int level)
{
    IosBasebandState *s = opaque;

    if (getenv("IOS_BB_TRACE")) {
        fprintf(stderr, "%.3f ios-bb: MRDY %d\n", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e6, level);
    }
    s->mrdy_level = level;
    /* MRDY up while SRDY is still high from our own request: the AP waits for an
     * edge it will not get otherwise, so give it a fresh one. */
    iosbb_set_srdy(s, false);
    iosbb_arm(s, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + IOS_BB_LATENCY_MS);
}

/*
 * The controller finished a frame (go cleared): SRDY drops, rising again if more is
 * due. unread_miso: the frame's MISO when the AP gave up before clocking it.
 */
/* The AP started a frame with RUN and no MRDY: it waits for SRDY to clock it. */
void ios_baseband_spi_request(DeviceState *dev)
{
    IosBasebandState *s = IOS_BASEBAND(dev);

    s->frame_wanted = true;
    iosbb_arm(s, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + IOS_BB_LATENCY_MS);
}

void ios_baseband_spi_done(DeviceState *dev, const uint8_t *unread_miso)
{
    IosBasebandState *s = IOS_BASEBAND(dev);

    s->frame_wanted = false;
    if (unread_miso) {
        ios_bb_ifx_unsent(&s->ifx, unread_miso);
    }

    iosbb_set_srdy(s, false);
    iosbb_arm(s, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + IOS_BB_LATENCY_MS);
}

/*
 * The AP's baseband control lines (DT radio_on, bb_rst; both active high on N90:
 * the kernel drives 1 at boot, CommCenter pulses bb_rst to 0 and radio_on to 0
 * when it resets the baseband). Either one low holds the modem in reset: it
 * comes back in raw-AT mode, as CommCenter's recovery expects.
 */
static void iosbb_machine_reset(void *opaque);
static void iosbb_vibrator_update(IosBasebandState *s);

static void iosbb_ctl(void *opaque, int n, int level)
{
    IosBasebandState *s = opaque;

    trace_ios_baseband_control(n, level, s->bb.now_ms, s->bb.camp_due_ms);

    if (getenv("IOS_BB_TRACE")) {
        fprintf(stderr, "%.3f ios-bb: %s %d\n", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e6,
                n ? "BB_RST" : "RADIO_ON", level);
    }
    if (!level) {
        /* The modem resets; the AP's link state (v2 credits) does not. */
        ios_bb_reset(&s->bb);
        s->out_len = 0;
        timer_del(s->timer);
        iosbb_vibrator_update(s);
        if (s->ifx_version) {
            ios_bb_ifx_modem_reset(&s->ifx);
            s->srdy_level = false;
            s->frame_wanted = false;
            qemu_set_irq(s->srdy, 0);
        }
    }
}

bool ios_baseband_spi_srdy(DeviceState *dev)
{
    return IOS_BASEBAND(dev)->srdy_level;
}

void ios_baseband_spi_set_ready(DeviceState *dev, void (*cb)(void *), void *opaque)
{
    IOS_BASEBAND(dev)->spi_ready = cb;
    IOS_BASEBAND(dev)->spi_ready_opaque = opaque;
}

void ios_baseband_spi_xfer(DeviceState *dev, const uint8_t *mosi, uint8_t *miso, size_t n)
{
    IosBasebandState *s = IOS_BASEBAND(dev);
    const uint8_t *rx;
    size_t rxlen;


    s->bb.now_ms = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
    ios_bb_ifx_xfer(&s->ifx, mosi, miso, n, &rx, &rxlen);
    if (rxlen) {
        ios_bb_input(&s->bb, rx, rxlen);
    }
    iosbb_arm(s, s->bb.now_ms + IOS_BB_LATENCY_MS);
}

static void iosbb_vibrator_update(IosBasebandState *s)
{
    qemu_set_irq(s->vibrator, ios_bb_vibrating(&s->bb));
}

static bool iosbb_net_can_receive(NetClientState *nc);

static void iosbb_tick_timer(void *opaque)
{
    IosBasebandState *s = opaque;
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
    int64_t due;

    if (s->out_len) {
        s->bb.h5_last_tx_ms = now;              /* still on its way: no acknowledgement is late yet */
    }
    ios_bb_tick(&s->bb, now);
    iosbb_vibrator_update(s);
    if (s->ifx_version) {
        iosbb_srdy_update(s);
    } else {
        iosbb_flush(s);
    }
    if (s->nic && iosbb_net_can_receive(qemu_get_queue(s->nic))) {
        qemu_flush_queued_packets(qemu_get_queue(s->nic));
    }

    due = ios_bb_next_due(&s->bb);
    if (s->out_len) {
        if (!due || now + IOS_BB_LATENCY_MS < due) {
            due = now + IOS_BB_LATENCY_MS;
        }
    }
    if (due) {
        iosbb_arm(s, due);
    }
}

static void iosbb_arm(IosBasebandState *s, int64_t at_ms)
{
    if (s->timer) {
        timer_mod(s->timer, at_ms);            /* timer_new_ms: ms units */
    }
}

/* ------------------------------------------------------------- chardev (UART peer) */

static int iosbb_chr_write(Chardev *chr, const uint8_t *buf, int len)
{
    IosBasebandState *s = IOS_BB_CHARDEV(chr)->dev;

    s->bb.now_ms = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
    ios_bb_input(&s->bb, buf, len);
    /* Replies come from the timer (see the file comment). */
    iosbb_arm(s, s->bb.now_ms + IOS_BB_LATENCY_MS);
    return len;
}

static void iosbb_chr_accept_input(Chardev *chr)
{
    IosBasebandState *s = IOS_BB_CHARDEV(chr)->dev;

    /* The rest of what the FIFO couldn't hold follows at once: 2 ms for each of its fills made 8 KB/s of 750 kbaud. */
    iosbb_arm(s, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + (s->out_len ? 0 : IOS_BB_LATENCY_MS));
}

static bool iosbb_chr_open(Chardev *chr, ChardevBackend *backend,
                           Error **errp)
{
    qemu_chr_be_event(chr, CHR_EVENT_OPENED);
    return true;
}

static void iosbb_chr_class_init(ObjectClass *oc, const void *data)
{
    ChardevClass *cc = CHARDEV_CLASS(oc);

    cc->chr_open = iosbb_chr_open;
    cc->chr_write = iosbb_chr_write;
    cc->chr_accept_input = iosbb_chr_accept_input;
}

static const TypeInfo iosbb_chr_type_info = {
    .name = TYPE_CHARDEV_IOS_BB,
    .parent = TYPE_CHARDEV,
    .instance_size = sizeof(IosBbChardev),
    .class_init = iosbb_chr_class_init,
};

/* -------------------------------------------------------------- cellular data */

/*
 * The PDP context is raw IPv4; slirp speaks Ethernet. Wrap each packet in a frame
 * from our MAC to slirp's gateway MAC, and answer slirp's ARP for the guest's
 * address so it can address frames back. Only "cell0" is looked up: the board
 * creates this device, so there is no netdev property on the command line.
 */
static const uint8_t iosbb_gw_mac[6] = { 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02 };

static void iosbb_data_out(void *opaque, const uint8_t *buf, size_t len)
{
    IosBasebandState *s = opaque;
    uint8_t f[14 + 2048];

    if (!s->nic || len > sizeof(f) - 14) {
        return;
    }
    memcpy(f, iosbb_gw_mac, 6);
    memcpy(f + 6, s->conf.macaddr.a, 6);
    f[12] = 0x08;
    f[13] = 0x00;
    memcpy(f + 14, buf, len);
    qemu_send_packet(qemu_get_queue(s->nic), f, 14 + len);
}

static bool iosbb_net_can_receive(NetClientState *nc)
{
    IosBasebandState *s = qemu_get_nic_opaque(nc);
    size_t room = s->ifx_version ? sizeof(s->ifx.txq) - s->ifx.txq_len : sizeof(s->out) - s->out_len;

    return ios_bb_data_room(&s->bb) && room > 4096;
}

static ssize_t iosbb_net_receive(NetClientState *nc, const uint8_t *buf, size_t len)
{
    IosBasebandState *s = qemu_get_nic_opaque(nc);
    static const uint8_t guest_ip[4] = { 10, 0, 2, 15 };

    if (len < 14) {
        return len;
    }
    if (buf[12] == 0x08 && buf[13] == 0x00) {
        ios_bb_data_input(&s->bb, buf + 14, len - 14);
        iosbb_arm(s, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + IOS_BB_LATENCY_MS);
    } else if (buf[12] == 0x08 && buf[13] == 0x06 && len >= 42 && buf[21] == 1 &&
               memcmp(buf + 38, guest_ip, 4) == 0) {
        uint8_t r[42];

        memcpy(r, buf + 6, 6);                  /* to the asker */
        memcpy(r + 6, s->conf.macaddr.a, 6);
        memcpy(r + 12, buf + 12, 8);            /* ethertype, htype..plen */
        r[20] = 0;
        r[21] = 2;                              /* reply */
        memcpy(r + 22, s->conf.macaddr.a, 6);
        memcpy(r + 28, guest_ip, 4);
        memcpy(r + 32, buf + 22, 10);           /* asker's MAC + IP */
        qemu_send_packet(qemu_get_queue(s->nic), r, sizeof(r));
    }
    return len;
}

static NetClientInfo iosbb_net_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .can_receive = iosbb_net_can_receive,
    .receive = iosbb_net_receive,
};

/* ------------------------------------------------------------------ QOM properties */

#define STR_PROP(name, field)                                               \
    static char *iosbb_get_##name(Object *obj, Error **errp)                \
    {                                                                       \
        return g_strdup(IOS_BASEBAND(obj)->bb.field);                       \
    }                                                                       \
    static void iosbb_set_##name(Object *obj, const char *value, Error **errp)\
    {                                                                       \
        snprintf(IOS_BASEBAND(obj)->bb.field,                               \
                 sizeof(IOS_BASEBAND(obj)->bb.field), "%s", value ? : "");  \
        ios_bb_changed(&IOS_BASEBAND(obj)->bb);                             \
    }

STR_PROP(carrier, operator_long)
STR_PROP(mcc_mnc, plmn)

static void iosbb_set_carrier_reg(Object *obj, const char *value, Error **errp)
{
    if (!value || !ios_bb_carrier_ok(value)) {
        error_setg(errp, "carrier: \"%s\" must be 1-32 printable characters without '\"'", value ? : "");
        return;
    }
    iosbb_set_carrier(obj, value, errp);
    ios_bb_operator_changed(&IOS_BASEBAND(obj)->bb);
    iosbb_arm(IOS_BASEBAND(obj), qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + IOS_BB_LATENCY_MS);
}

static void iosbb_set_mcc_mnc_reg(Object *obj, const char *value, Error **errp)
{
    if (!value || !ios_bb_plmn_ok(value)) {
        error_setg(errp, "mcc-mnc: \"%s\" must be 5 or 6 digits (MCC + MNC)", value ? : "");
        return;
    }
    iosbb_set_mcc_mnc(obj, value, errp);
    ios_bb_operator_changed(&IOS_BASEBAND(obj)->bb);
    iosbb_arm(IOS_BASEBAND(obj), qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + IOS_BB_LATENCY_MS);
}
STR_PROP(smsc, sca)
STR_PROP(voicemail, voicemail)
STR_PROP(imei, imei)
STR_PROP(imsi, imsi)
STR_PROP(iccid, iccid)
STR_PROP(sim_file, sim_file)

static char *iosbb_get_sim_lock(Object *obj, Error **errp)
{
    return g_strdup(ios_bb_sim_lock(&IOS_BASEBAND(obj)->bb));
}

/*
 * Integer properties with a "the model state changed" hook. QOM here only
 * offers pointer-based uint adders; the model wants signed values (dBm) and
 * a push of what the guest would see, so this is a plain Visitor property.
 */
static void iosbb_prop_get_int(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    int64_t val = *(int *)opaque;

    visit_type_int(v, name, &val, errp);
}

static void iosbb_prop_set_int(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    int64_t val = 0;

    if (!visit_type_int(v, name, &val, errp)) {
        return;
    }
    *(int *)opaque = val;
    ios_bb_changed(&IOS_BASEBAND(obj)->bb);
}

static void iosbb_add_int_prop(Object *obj, const char *name, int *field)
{
    object_property_add(obj, name, "int", iosbb_prop_get_int, iosbb_prop_set_int,
                        NULL, field);
}

#define INT_PROP(fn, name, field)                                            \
    static void iosbb_add_##fn(Object *obj)                                 \
    {                                                                       \
        iosbb_add_int_prop(obj, name, &IOS_BASEBAND(obj)->bb.field);        \
    }

INT_PROP(signal_dbm, "signal-dbm", signal_dbm)
INT_PROP(battery_percent, "battery-percent", battery)
INT_PROP(answer_delay_ms, "answer-delay-ms", answer_delay_ms)

#define BOOL_PROP(name, field)                                              \
    static bool iosbb_get_##name(Object *obj, Error **errp)                \
    {                                                                       \
        return IOS_BASEBAND(obj)->bb.field;                                 \
    }                                                                       \
    static void iosbb_set_##name(Object *obj, bool value, Error **errp)     \
    {                                                                       \
        IOS_BASEBAND(obj)->bb.field = value;                                \
        ios_bb_changed(&IOS_BASEBAND(obj)->bb);                             \
    }

BOOL_PROP(registered, registered)
BOOL_PROP(sim_present, sim_present)

/* Actions: writing the property performs the network-side event. */
static void iosbb_set_incoming_call(Object *obj, const char *value, Error **errp)
{
    IosBasebandState *s = IOS_BASEBAND(obj);

    if (!value || !*value) {
        error_setg(errp, "incoming-call wants a phone number");
        return;
    }
    if (!ios_bb_incoming_call(&s->bb, value)) {
        error_setg(errp, "the modem is not in a state to ring "
                         "(registered, radio on, channel open?)");
        return;
    }
    iosbb_arm(s, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + IOS_BB_LATENCY_MS);
}

static void iosbb_set_remote_answer(Object *obj, const char *value, Error **errp)
{
    IosBasebandState *s = IOS_BASEBAND(obj);

    ios_bb_remote_answer(&s->bb);
    iosbb_arm(s, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + IOS_BB_LATENCY_MS);
}

static void iosbb_set_remote_hangup(Object *obj, const char *value, Error **errp)
{
    IosBasebandState *s = IOS_BASEBAND(obj);

    ios_bb_remote_hangup(&s->bb);
    iosbb_arm(s, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + IOS_BB_LATENCY_MS);
}

/* gps-fix: the GPS receiver's position, "lat,lon[,alt[,speed[,course[,accuracy]]]]", "" = no fix. */
static char *iosbb_get_gps_fix(Object *obj, Error **errp)
{
    char buf[160];

    ios_bb_gps_get(&IOS_BASEBAND(obj)->bb.gps, buf, sizeof(buf));
    return g_strdup(buf);
}

static void iosbb_set_gps_fix(Object *obj, const char *value, Error **errp)
{
    IosBasebandState *s = IOS_BASEBAND(obj);

    /* Taken on every modem (the app sets it with the carrier at boot); only a receiver (gps=on) reports it. */
    if (!ios_bb_gps_set(&s->bb.gps, value ? : "")) {
        error_setg(errp, "gps-fix: \"%s\" is not lat,lon[,alt[,speed[,course[,accuracy]]]] "
                   "(degrees, meters, m/s, degrees or -1, meters)", value ? : "");
    }
}

static void iosbb_set_incoming_sms(Object *obj, const char *value, Error **errp)
{
    IosBasebandState *s = IOS_BASEBAND(obj);
    const char *bar = value ? strchr(value, '|') : NULL;
    char num[32];
    int n;

    if (!bar || bar == value || !bar[1]) {
        error_setg(errp, "incoming-sms wants \"<number>|<text>\"");
        return;
    }
    n = MIN(bar - value, (int)sizeof(num) - 1);
    memcpy(num, value, n);
    num[n] = 0;
    if (!ios_bb_sms_sender_ok(num)) {
        error_setg(errp, "incoming-sms: the sender \"%s\" must be 1-20 digits, optionally after a '+'", num);
        return;
    }
    if (!ios_bb_incoming_sms(&s->bb, num, bar + 1)) {
        error_setg(errp, "the modem is not in a state to receive SMS");
        return;
    }
    iosbb_arm(s, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + IOS_BB_LATENCY_MS);
}

/* Observables. */
static char *iosbb_get_call_state(Object *obj, Error **errp)
{
    return g_strdup(ios_bb_call_state(&IOS_BASEBAND(obj)->bb));
}

static bool iosbb_get_attached(Object *obj, Error **errp)
{
    return ios_bb_attached(&IOS_BASEBAND(obj)->bb);
}

static void iosbb_get_power_offs(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    int64_t n = IOS_BASEBAND(obj)->bb.power_offs;

    visit_type_int(v, name, &n, errp);
}

static bool iosbb_get_emergency_call(Object *obj, Error **errp)
{
    return ios_bb_emergency_call(&IOS_BASEBAND(obj)->bb);
}

static char *iosbb_get_last_dialed(Object *obj, Error **errp)
{
    return g_strdup(IOS_BASEBAND(obj)->bb.last_dialed);
}

static void iosbb_get_mo_sms_count(Object *obj, Visitor *v, const char *name,
                                   void *opaque, Error **errp)
{
    int64_t val = IOS_BASEBAND(obj)->bb.mo_count;

    visit_type_int(v, name, &val, errp);
}

static char *iosbb_get_last_mo_sms(Object *obj, Error **errp)
{
    IosBbCore *bb = &IOS_BASEBAND(obj)->bb;

    return g_strdup_printf("%s|%s", ios_bb_last_mo_sms_number(bb),
                           ios_bb_last_mo_sms_text(bb));
}

/* ------------------------------------------------------------------------ vmstate */

/*
 * The core keeps its strings as char[]; the VMSTATE_*_ARRAY macros type-check
 * against uint8_t, so byte-array fields on char[] go through this one.
 */
#define VMSTATE_CHAR_ARRAY(_f, _s, _n) {                                    \
    .name = (stringify(_f)),                                                \
    .version_id = 0,                                                        \
    .num = (_n),                                                            \
    .info = &vmstate_info_uint8,                                            \
    .size = 1,                                                              \
    .flags = VMS_ARRAY,                                                     \
    .offset = offsetof(_s, _f),                                             \
}

static bool iosbb_call_emergency_needed(void *opaque)
{
    return ((IosBbCall *)opaque)->emergency;
}

static const VMStateDescription vmstate_ios_bb_call_emergency = {
    .name = "ios-baseband/call/emergency",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = iosbb_call_emergency_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(emergency, IosBbCall),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_ios_bb_call = {
    .name = "ios-baseband/call",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(used, IosBbCall),
        VMSTATE_BOOL(mt, IosBbCall),
        VMSTATE_INT32(id, IosBbCall),
        VMSTATE_INT32(stat, IosBbCall),
        VMSTATE_INT32(next_stat, IosBbCall),
        VMSTATE_INT64(due_ms, IosBbCall),
        VMSTATE_INT32(rings, IosBbCall),
        VMSTATE_CHAR_ARRAY(number, IosBbCall, 32),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_ios_bb_call_emergency,
        NULL
    }
};

static const VMStateDescription vmstate_ios_bb_chan = {
    .name = "ios-baseband/chan",
    .version_id = 2,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_CHAR_ARRAY(line, IosBbAtChan, 600),
        VMSTATE_UINT32(len, IosBbAtChan),
        VMSTATE_BOOL(echo, IosBbAtChan),
        VMSTATE_BOOL(open, IosBbAtChan),
        VMSTATE_BOOL(sms_prompt, IosBbAtChan),
        VMSTATE_INT32_V(data_cid, IosBbAtChan, 2),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_ios_bb_h5_pkt = {
    .name = "ios-baseband/h5pkt",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(seq, IosBbH5Pkt),
        VMSTATE_UINT16(len, IosBbH5Pkt),
        VMSTATE_UINT8_ARRAY(data, IosBbH5Pkt, 1024),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_ios_bb_muxrx = {
    .name = "ios-baseband/muxrx",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_INT32(state, IosBbMuxRx),
        VMSTATE_UINT32(flags_run, IosBbMuxRx),
        VMSTATE_UINT8(addr, IosBbMuxRx),
        VMSTATE_UINT8(ctrl, IosBbMuxRx),
        VMSTATE_UINT32(len, IosBbMuxRx),
        VMSTATE_UINT32(cnt, IosBbMuxRx),
        VMSTATE_UINT8_ARRAY(buf, IosBbMuxRx, 1600),
        VMSTATE_UINT8(fcs, IosBbMuxRx),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_ios_bb_sms = {
    .name = "ios-baseband/sms",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(used, IosBbSms),
        VMSTATE_CHAR_ARRAY(num, IosBbSms, 32),
        VMSTATE_CHAR_ARRAY(pdu, IosBbSms, 400),
        VMSTATE_END_OF_LIST()
    }
};

static bool iosbb_spi_needed(void *opaque)
{
    return IOS_BASEBAND(opaque)->ifx_version != 0;
}

static const VMStateDescription vmstate_ios_baseband_spi = {
    .name = "ios-baseband/spi",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = iosbb_spi_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_INT32(ifx.credits_out, IosBasebandState),
        VMSTATE_UINT8_ARRAY(ifx.txq, IosBasebandState, 16384),
        VMSTATE_UINT32(ifx.txq_len, IosBasebandState),
        VMSTATE_BOOL(srdy_level, IosBasebandState),
        VMSTATE_BOOL(mrdy_level, IosBasebandState),
        VMSTATE_BOOL(frame_wanted, IosBasebandState),
        VMSTATE_END_OF_LIST()
    }
};

static bool iosbb_xemc_needed(void *opaque)
{
    return IOS_BASEBAND(opaque)->bb.xemc_on;
}

static const VMStateDescription vmstate_ios_baseband_xemc = {
    .name = "ios-baseband/xemc",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = iosbb_xemc_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(bb.xemc_on, IosBasebandState),
        VMSTATE_END_OF_LIST()
    }
};

static bool iosbb_vib_needed(void *opaque)
{
    return IOS_BASEBAND(opaque)->bb.vib_mode != 0;
}

/* The network search's state; a snapshot from before it was modeled says camped where it said registered. */
static const VMStateDescription vmstate_ios_baseband_camp = {
    .name = "ios-baseband/camp",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_INT64(bb.camp_due_ms, IosBasebandState),
        VMSTATE_BOOL(bb.camp_noted, IosBasebandState),
        VMSTATE_CHAR_ARRAY(bb.loci_plmn, IosBasebandState, 7),
        VMSTATE_END_OF_LIST()
    }
};

static int iosbb_pre_load(void *opaque)
{
    IOS_BASEBAND(opaque)->bb.camp_due_ms = -1;   /* stays -1 without the camp subsection */
    return 0;
}

/* A restored string must end inside its array: the core reads them with strlen and %s. */
#define IOSBB_STR_OK(a) (memchr((a), 0, sizeof(a)) != NULL)
/* A channel the core sends on through bb.ch[]. */
#define IOSBB_CH_OK(c)  ((c) >= 0 && (c) < IOS_BB_MAX_CH)

/* The motor line follows the restored state (off unless the vibrator subsection came). */
static int iosbb_post_load(void *opaque, int version_id)
{
    IosBasebandState *s = opaque;
    IosBbCore *bb = &s->bb;

    /* Every length and position against its buffer, every channel against bb.ch[]. */
    if (s->out_len > sizeof(s->out) || s->ifx.txq_len > sizeof(s->ifx.txq) ||
        bb->h5_rxlen > sizeof(bb->h5_rx) || bb->h5_txq_len > sizeof(bb->h5_txq) ||
        bb->h5_nunacked > IOS_BB_H5_WINDOW || bb->ip_rxlen > sizeof(bb->ip_rx) ||
        bb->muxrx.cnt > sizeof(bb->muxrx.buf) ||
        !IOSBB_CH_OK(bb->creg_ch) || !IOSBB_CH_OK(bb->cgreg_ch) || !IOSBB_CH_OK(bb->xciev_ch) ||
        !IOSBB_CH_OK(bb->xsim_ch) || !IOSBB_CH_OK(bb->call_ch) || !IOSBB_CH_OK(bb->sms_ch) ||
        !IOSBB_CH_OK(bb->temp_ch) || (bb->gps.ch != -1 && !IOSBB_CH_OK(bb->gps.ch)) ||
        !IOSBB_STR_OK(bb->operator_long) || !IOSBB_STR_OK(bb->operator_short) ||
        !IOSBB_STR_OK(bb->plmn) || !IOSBB_STR_OK(bb->sca) || !IOSBB_STR_OK(bb->voicemail) ||
        !IOSBB_STR_OK(bb->imei) || !IOSBB_STR_OK(bb->imsi) || !IOSBB_STR_OK(bb->iccid) ||
        !IOSBB_STR_OK(bb->pin) || !IOSBB_STR_OK(bb->puk) || !IOSBB_STR_OK(bb->loci_plmn) ||
        !IOSBB_STR_OK(bb->last_mo_num) || !IOSBB_STR_OK(bb->last_mo_text) ||
        !IOSBB_STR_OK(bb->last_dialed)) {
        return -EINVAL;
    }
    for (int i = 0; i < IOS_BB_H5_WINDOW; i++) {
        if (bb->h5_unacked[i].len > sizeof(bb->h5_unacked[i].data)) {
            return -EINVAL;
        }
    }
    /* An AT line is terminated at len and parsed up to its NUL; the last byte is never written. */
    for (int i = 0; i < IOS_BB_MAX_CH; i++) {
        if (bb->ch[i].len >= sizeof(bb->ch[i].line) || bb->ch[i].line[sizeof(bb->ch[i].line) - 1]) {
            return -EINVAL;
        }
    }
    for (int i = 0; i < IOS_BB_MAX_CALLS; i++) {
        if (!IOSBB_STR_OK(bb->calls[i].number)) {
            return -EINVAL;
        }
    }
    for (int i = 0; i < IOS_BB_SMS_STORE; i++) {
        if (!IOSBB_STR_OK(bb->store[i].num) || !IOSBB_STR_OK(bb->store[i].pdu)) {
            return -EINVAL;
        }
    }

    if (s->bb.camp_due_ms == -1) {
        bool reg = s->bb.last_creg == 1 || s->bb.last_creg == 5;

        s->bb.camp_due_ms = reg ? 1 : 0;
        s->bb.camp_noted = reg;
    }
    s->bb.now_ms = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
    /* Not in the saved state: CommCenter asks for the time (+CTZR) right after the registration, on its channel. */
    s->bb.ctzr_on = bb->creg_n > 0;
    s->bb.ctzr_ch = bb->creg_ch;
    iosbb_vibrator_update(s);
    return 0;
}

static const VMStateDescription vmstate_ios_baseband_vib = {
    .name = "ios-baseband/vibrator",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = iosbb_vib_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_INT32(bb.vib_mode, IosBasebandState),
        VMSTATE_INT32(bb.vib_period_ms, IosBasebandState),
        VMSTATE_INT32(bb.vib_on_ms, IosBasebandState),
        VMSTATE_INT64(bb.vib_start_ms, IosBasebandState),
        VMSTATE_END_OF_LIST()
    }
};

static bool iosbb_gps_needed(void *opaque)
{
    return IOS_BASEBAND(opaque)->bb.gps.present;
}

/* The doubles go as their bytes (VMState has no float type); both host architectures are little-endian. */
static const VMStateDescription vmstate_ios_baseband_gps = {
    .name = "ios-baseband/gps",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = iosbb_gps_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(bb.gps.fix, IosBasebandState),
        VMSTATE_BUFFER_UNSAFE(bb.gps.lat, IosBasebandState, 0, sizeof(double)),
        VMSTATE_BUFFER_UNSAFE(bb.gps.lon, IosBasebandState, 0, sizeof(double)),
        VMSTATE_BUFFER_UNSAFE(bb.gps.alt, IosBasebandState, 0, sizeof(double)),
        VMSTATE_BUFFER_UNSAFE(bb.gps.speed, IosBasebandState, 0, sizeof(double)),
        VMSTATE_BUFFER_UNSAFE(bb.gps.course, IosBasebandState, 0, sizeof(double)),
        VMSTATE_BUFFER_UNSAFE(bb.gps.accuracy, IosBasebandState, 0, sizeof(double)),
        VMSTATE_INT32(bb.gps.ch, IosBasebandState),
        VMSTATE_INT32(bb.gps.interval_ms, IosBasebandState),
        VMSTATE_INT64(bb.gps.due_ms, IosBasebandState),
        VMSTATE_END_OF_LIST()
    }
};

static bool iosbb_off_needed(void *opaque)
{
    return IOS_BASEBAND(opaque)->bb.off;
}

static const VMStateDescription vmstate_ios_baseband_off = {
    .name = "ios-baseband/off",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = iosbb_off_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(bb.off, IosBasebandState),
        VMSTATE_END_OF_LIST()
    }
};

/* The SIM's PIN state (sim_file has the card's part too; this keeps a snapshot's own). */
static const VMStateDescription vmstate_ios_baseband_sim_pin = {
    .name = "ios-baseband/sim-pin",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(bb.pin_on, IosBasebandState),
        VMSTATE_CHAR_ARRAY(bb.pin, IosBasebandState, 9),
        VMSTATE_CHAR_ARRAY(bb.puk, IosBasebandState, 9),
        VMSTATE_INT32(bb.pin_left, IosBasebandState),
        VMSTATE_INT32(bb.puk_left, IosBasebandState),
        VMSTATE_BOOL(bb.pin_ok, IosBasebandState),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_ios_baseband = {
    .name = "ios-baseband",
    .version_id = 2,
    .minimum_version_id = 1,
    .pre_load = iosbb_pre_load,
    .post_load = iosbb_post_load,
    .fields = (const VMStateField[]) {
        /* Controls: re-set by the board at realize, but kept so a restored
         * device agrees with what QMP last set. */
        VMSTATE_CHAR_ARRAY(bb.operator_long, IosBasebandState, 33),
        VMSTATE_CHAR_ARRAY(bb.operator_short, IosBasebandState, 17),
        VMSTATE_CHAR_ARRAY(bb.plmn, IosBasebandState, 7),
        VMSTATE_CHAR_ARRAY(bb.sca, IosBasebandState, 24),
        VMSTATE_CHAR_ARRAY(bb.voicemail, IosBasebandState, 24),
        VMSTATE_INT32(bb.signal_dbm, IosBasebandState),
        VMSTATE_INT32(bb.battery, IosBasebandState),
        VMSTATE_BOOL(bb.registered, IosBasebandState),
        VMSTATE_BOOL(bb.sim_present, IosBasebandState),
        VMSTATE_UINT32(bb.lac, IosBasebandState),
        VMSTATE_UINT32(bb.ci, IosBasebandState),
        VMSTATE_CHAR_ARRAY(bb.imei, IosBasebandState, 16),
        VMSTATE_CHAR_ARRAY(bb.imsi, IosBasebandState, 16),
        VMSTATE_CHAR_ARRAY(bb.iccid, IosBasebandState, 21),
        VMSTATE_INT32(bb.answer_delay_ms, IosBasebandState),
        /* H5 link. */
        VMSTATE_BOOL(bb.h5, IosBasebandState),
        VMSTATE_BOOL(bb.h5_active, IosBasebandState),
        VMSTATE_BOOL(bb.h5_crc, IosBasebandState),
        VMSTATE_BOOL(bb.h5_in_frame, IosBasebandState),
        VMSTATE_BOOL(bb.h5_esc, IosBasebandState),
        VMSTATE_UINT8_ARRAY(bb.h5_rx, IosBasebandState, 2048),
        VMSTATE_UINT32(bb.h5_rxlen, IosBasebandState),
        VMSTATE_UINT8(bb.h5_tx_seq, IosBasebandState),
        VMSTATE_UINT8(bb.h5_rx_next, IosBasebandState),
        VMSTATE_BOOL(bb.h5_need_ack, IosBasebandState),
        VMSTATE_STRUCT_ARRAY(bb.h5_unacked, IosBasebandState, IOS_BB_H5_WINDOW, 1,
                             vmstate_ios_bb_h5_pkt, IosBbH5Pkt),
        VMSTATE_UINT32(bb.h5_nunacked, IosBasebandState),
        VMSTATE_INT64(bb.h5_last_tx_ms, IosBasebandState),
        VMSTATE_UINT8_ARRAY(bb.h5_txq, IosBasebandState, 8192),
        VMSTATE_UINT32(bb.h5_txq_len, IosBasebandState),
        /* Mux. */
        VMSTATE_BOOL(bb.mux, IosBasebandState),
        VMSTATE_BOOL(bb.mux_leave, IosBasebandState),
        VMSTATE_STRUCT(bb.muxrx, IosBasebandState, 1, vmstate_ios_bb_muxrx, IosBbMuxRx),
        VMSTATE_STRUCT_ARRAY(bb.ch, IosBasebandState, IOS_BB_MAX_CH, 1,
                             vmstate_ios_bb_chan, IosBbAtChan),
        /* AT/network state. */
        VMSTATE_BOOL(bb.hex_cs, IosBasebandState),
        VMSTATE_INT32(bb.cfun, IosBasebandState),
        VMSTATE_INT32(bb.cops_format, IosBasebandState),
        VMSTATE_BOOL(bb.cops_detached, IosBasebandState),
        VMSTATE_INT32(bb.creg_n, IosBasebandState),
        VMSTATE_INT32(bb.creg_ch, IosBasebandState),
        VMSTATE_INT32(bb.cgreg_n, IosBasebandState),
        VMSTATE_INT32(bb.cgreg_ch, IosBasebandState),
        VMSTATE_INT32(bb.xciev_ch, IosBasebandState),
        VMSTATE_INT32(bb.xsim_ch, IosBasebandState),
        VMSTATE_INT32(bb.call_ch, IosBasebandState),
        VMSTATE_INT32_V(bb.sms_ch, IosBasebandState, 2),
        VMSTATE_INT32_V(bb.xreg_n, IosBasebandState, 2),
        VMSTATE_INT32_V(bb.temp_period_ms, IosBasebandState, 2),
        VMSTATE_INT32_V(bb.temp_ch, IosBasebandState, 2),
        VMSTATE_INT64_V(bb.temp_due_ms, IosBasebandState, 2),
        VMSTATE_BOOL_V(bb.pdp_active, IosBasebandState, 2),
        VMSTATE_UINT8_ARRAY_V(bb.ip_rx, IosBasebandState, 2048, 2),
        VMSTATE_UINT32_V(bb.ip_rxlen, IosBasebandState, 2),
        VMSTATE_INT32(bb.s0, IosBasebandState),
        VMSTATE_INT32(bb.last_rssi, IosBasebandState),
        VMSTATE_INT32(bb.last_batt, IosBasebandState),
        VMSTATE_BOOL(bb.sim_last, IosBasebandState),
        VMSTATE_INT32(bb.last_creg, IosBasebandState),
        VMSTATE_INT32(bb.reg_step, IosBasebandState),
        VMSTATE_INT64(bb.reg_due_ms, IosBasebandState),
        VMSTATE_INT64(bb.xsim_due_ms, IosBasebandState),
        VMSTATE_INT32(bb.next_call_id, IosBasebandState),
        VMSTATE_STRUCT_ARRAY(bb.calls, IosBasebandState, IOS_BB_MAX_CALLS, 1,
                             vmstate_ios_bb_call, IosBbCall),
        VMSTATE_INT32(bb.ceer_cause, IosBasebandState),
        /* SMS. */
        VMSTATE_INT32(bb.sms_mr, IosBasebandState),
        VMSTATE_CHAR_ARRAY(bb.last_mo_num, IosBasebandState, 32),
        VMSTATE_CHAR_ARRAY(bb.last_mo_text, IosBasebandState, 512),
        VMSTATE_STRUCT_ARRAY(bb.store, IosBasebandState, IOS_BB_SMS_STORE, 1,
                             vmstate_ios_bb_sms, IosBbSms),
        VMSTATE_UINT32(bb.store_next, IosBasebandState),
        VMSTATE_CHAR_ARRAY(bb.last_dialed, IosBasebandState, 32),
        /* Pending bytes to the UART, and the timer that delivers them. */
        VMSTATE_UINT8_ARRAY(out, IosBasebandState, 8192),
        VMSTATE_UINT32(out_len, IosBasebandState),
        VMSTATE_TIMER_PTR(timer, IosBasebandState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_ios_baseband_spi,
        &vmstate_ios_baseband_off,
        &vmstate_ios_baseband_xemc,
        &vmstate_ios_baseband_vib,
        &vmstate_ios_baseband_gps,
        &vmstate_ios_baseband_sim_pin,
        &vmstate_ios_baseband_camp,
        NULL
    }
};

/* ------------------------------------------------------------------ realize/reset */

/*
 * A guest reboot must not carry stale baseband state into the next boot:
 * half-parsed lines, queued replies, an H5 link the new kernel never
 * established. Reset with the machine, like the transport itself.
 */
static void iosbb_machine_reset(void *opaque)
{
    IosBasebandState *s = opaque;

    ios_bb_reset(&s->bb);
    s->out_len = 0;
    timer_del(s->timer);
    iosbb_vibrator_update(s);
    if (s->ifx_version) {
        ios_bb_ifx_init(&s->ifx, s->ifx_version, s->ifx_max_data);
        s->srdy_level = false;
        s->frame_wanted = false;
        qemu_set_irq(s->srdy, 0);
    }
}

/*
 * A machine that stood still, in a saved state or paused, has the time of when it stopped, and 1.x sets its clock by
 * the network's. Not for a pinned date, which the machine's own clock follows.
 */
static void iosbb_vm_state(void *opaque, bool running, RunState state)
{
    IosBasebandState *s = opaque;
    int64_t wall_ms = g_get_real_time() / 1000, now_ms = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);

    if (!running || llabs(wall_ms - now_ms - s->bb.wall_offset_ms) < 2000) {
        return;
    }
    s->bb.now_ms = now_ms;
    if (ios_bb_network_time(&s->bb, wall_ms)) {
        iosbb_arm(s, now_ms + IOS_BB_LATENCY_MS);
    }
}

static void iosbb_realize(DeviceState *dev, Error **errp)
{
    IosBasebandState *s = IOS_BASEBAND(dev);

    if (s->ifx_version) {
        if (s->ifx_version > 2 || s->ifx_max_data <= 0) {
            error_setg(errp, "ifx-version must be 1 or 2 with a max-data-size");
            return;
        }
        ios_bb_ifx_init(&s->ifx, s->ifx_version, s->ifx_max_data);
        ios_bb_init(&s->bb, ios_bb_ifx_queue, &s->ifx);
    } else {
        if (!s->chr) {
            s->chr = qemu_chardev_new(NULL, TYPE_CHARDEV_IOS_BB, NULL, NULL,
                                      &error_abort);
            IOS_BB_CHARDEV(s->chr)->dev = s;
        }
        ios_bb_init(&s->bb, iosbb_out, s);
    }
    s->bb.nitz = s->nitz;
    s->timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, iosbb_tick_timer, s);
    if (getenv("IOS_BB_TRACE")) {
        /* Unbuffered stderr makes the trace slow enough to change the handshake's timing. */
        setvbuf(stderr, NULL, _IOFBF, 1 << 20);
    }
    /* SMS-DELIVER timestamps and NITZ in the guest's time: the host's, or the machine's pinned rtc-epoch. */
    s->bb.wall_offset_ms = (s->rtc_epoch ? (int64_t)s->rtc_epoch * 1000 : g_get_real_time() / 1000)
                           - qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
    qemu_register_reset(iosbb_machine_reset, s);
    if (s->nitz && !s->rtc_epoch) {
        s->vm_state = qemu_add_vm_change_state_handler(iosbb_vm_state, s);
    }

    {
        NetClientState *peer = qemu_find_netdev("cell0");

        if (peer) {
            qemu_macaddr_default_if_unset(&s->conf.macaddr);
            s->conf.peers.ncs[0] = peer;
            s->conf.peers.queues = 1;
            s->nic = qemu_new_nic(&iosbb_net_info, &s->conf, TYPE_IOS_BASEBAND,
                                  "cell", &dev->mem_reentrancy_guard, s);
            s->bb.data_out = iosbb_data_out;
            s->bb.data_opaque = s;
        }
    }
}

static void iosbb_unrealize(DeviceState *dev)
{
    IosBasebandState *s = IOS_BASEBAND(dev);

    qemu_unregister_reset(iosbb_machine_reset, s);
    g_clear_pointer(&s->vm_state, qemu_del_vm_change_state_handler);
    if (s->timer) {
        timer_del(s->timer);
        timer_free(s->timer);
        s->timer = NULL;
    }
}

/*
 * Identity defaults: the 3GPP test network (MCC 001 / MNC 01, carrier "Light Touch", which the
 * Mac app can change), a test IMEI with TAC 00000000, and an IMSI/ICCID in the
 * 001-01 range. Full bars at -59 dBm, battery 100 until the board's PMU says
 * otherwise.
 */
static void iosbb_instance_init(Object *obj)
{
    IosBasebandState *s = IOS_BASEBAND(obj);

    snprintf(s->bb.operator_long, sizeof(s->bb.operator_long), "Light Touch");
    snprintf(s->bb.plmn, sizeof(s->bb.plmn), "00101");
    snprintf(s->bb.imei, sizeof(s->bb.imei), "000000001234569");
    snprintf(s->bb.imsi, sizeof(s->bb.imsi), "001010000000001");
    snprintf(s->bb.iccid, sizeof(s->bb.iccid), "89001010000000000001");
    s->bb.signal_dbm = -59;
    s->bb.battery = 100;
    s->bb.registered = true;
    s->bb.sim_present = true;
    s->bb.lac = 0x1abf;
    s->bb.ci = 0x53f1;
    s->bb.answer_delay_ms = -1;

    object_property_add_str(obj, "carrier", iosbb_get_carrier, iosbb_set_carrier_reg);
    object_property_set_description(obj, "carrier",
        "Operator name shown to the guest (+XCOPS, +COPS long format)");
    object_property_add_str(obj, "mcc-mnc", iosbb_get_mcc_mnc, iosbb_set_mcc_mnc_reg);
    object_property_set_description(obj, "mcc-mnc",
        "PLMN digits (MCC+MNC) of the fake home network");
    object_property_add_str(obj, "smsc", iosbb_get_smsc, iosbb_set_smsc);
    object_property_add_str(obj, "voicemail", iosbb_get_voicemail,
                            iosbb_set_voicemail);
    object_property_add_str(obj, "imei", iosbb_get_imei, iosbb_set_imei);
    object_property_add_str(obj, "imsi", iosbb_get_imsi, iosbb_set_imsi);
    object_property_add_str(obj, "iccid", iosbb_get_iccid, iosbb_set_iccid);
    iosbb_add_signal_dbm(obj);
    object_property_set_description(obj, "signal-dbm",
        "Reported signal strength in dBm (rssi = (dbm+113)/2, clamped 0..31)");
    iosbb_add_battery_percent(obj);
    object_property_set_description(obj, "battery-percent",
        "Battery capacity reported via +XCIEV (the board wires it from the PMU)");
    iosbb_add_answer_delay_ms(obj);
    object_property_set_description(obj, "answer-delay-ms",
        "Outgoing calls: after alerting, the remote picks up after this many ms "
        "(-1: never, QMP answers instead)");
    object_property_add_bool(obj, "registered", iosbb_get_registered,
                             iosbb_set_registered);
    object_property_set_description(obj, "registered",
        "Whether the fake network registers the phone when the radio is on");
    object_property_add_bool(obj, "sim-present", iosbb_get_sim_present,
                             iosbb_set_sim_present);
    object_property_add_str(obj, "sim-file", iosbb_get_sim_file, iosbb_set_sim_file);
    object_property_set_description(obj, "sim-file",
        "Where the SIM keeps its PIN, PUK and tries left across power-offs (read at realize, "
        "written on every change); unset, each start has a new SIM (PIN 1111, off)");
    object_property_add_str(obj, "sim-lock", iosbb_get_sim_lock, NULL);
    object_property_set_description(obj, "sim-lock",
        "off (no PIN), pin (waiting for it), ready (PIN entered), puk or blocked");

    object_property_add_str(obj, "incoming-call", NULL, iosbb_set_incoming_call);
    object_property_set_description(obj, "incoming-call",
        "Write a phone number to ring the phone (+XCALLSTAT 4, +CLIP, RING)");
    object_property_add_str(obj, "remote-answer", NULL,
                            iosbb_set_remote_answer);
    object_property_set_description(obj, "remote-answer",
        "Write anything: the outgoing call's remote party picks up");
    object_property_add_str(obj, "remote-hangup", NULL,
                            iosbb_set_remote_hangup);
    object_property_set_description(obj, "remote-hangup",
        "Write anything: the remote party hangs up (+XCALLSTAT 6, +CEER 16)");
    object_property_add_str(obj, "incoming-sms", NULL, iosbb_set_incoming_sms);
    object_property_set_description(obj, "incoming-sms",
        "Write \"<number>|<text>\": deliver a 23.040 SMS-DELIVER as +CMT");

    qdev_init_gpio_in_named(DEVICE(obj), iosbb_mrdy, "mrdy", 1);
    qdev_init_gpio_in_named(DEVICE(obj), iosbb_ctl, "ctl", 2);
    qdev_init_gpio_out_named(DEVICE(obj), &s->srdy, "srdy", 1);
    qdev_init_gpio_out_named(DEVICE(obj), &s->vibrator, "vibrator", 1);

    object_property_add_str(obj, "gps-fix", iosbb_get_gps_fix, iosbb_set_gps_fix);
    object_property_set_description(obj, "gps-fix",
        "The GPS receiver's position, reported where the modem has one (gps=on): "
        "\"lat,lon[,alt[,speed[,course[,accuracy]]]]\" "
        "in degrees, meters above the ellipsoid, m/s, degrees (-1 unknown) and meters; \"\" = no fix");

    object_property_add_str(obj, "call-state", iosbb_get_call_state, NULL);
    object_property_set_description(obj, "call-state",
        "idle, dialing, alerting, incoming, active or held (first live call)");
    object_property_add_bool(obj, "attached", iosbb_get_attached, NULL);
    object_property_set_description(obj, "attached",
        "The host's link is up and was last told +CREG registered (false while +CPWROFF holds the modem off)");
    object_property_add(obj, "power-offs", "int", iosbb_get_power_offs, NULL, NULL, NULL);
    object_property_set_description(obj, "power-offs",
        "+CPWROFFs since the machine started: CommCenter switches the modem off whenever it restarts");
    object_property_add_bool(obj, "emergency-call", iosbb_get_emergency_call, NULL);
    object_property_set_description(obj, "emergency-call",
        "True while the call call-state describes is to an emergency number");
    object_property_add_str(obj, "last-dialed", iosbb_get_last_dialed, NULL);
    object_property_add_str(obj, "last-mo-sms", iosbb_get_last_mo_sms, NULL);
    object_property_add(obj, "mo-sms-count", "int", iosbb_get_mo_sms_count, NULL, NULL, NULL);
    object_property_set_description(obj, "mo-sms-count",
        "SMS the guest has sent this boot: a change means a new last-mo-sms");
}

/* Board data: the DT spi2 node's protocol-version and max-data-size. */
static const Property iosbb_props[] = {
    DEFINE_PROP_INT32("ifx-version", IosBasebandState, ifx_version, 0),
    DEFINE_PROP_INT32("ifx-max-data", IosBasebandState, ifx_max_data, 0),
    /* NITZ (+CTZV with the host's offset) once the host enables +CTZR; the M68 turns it on. */
    DEFINE_PROP_BOOL("nitz", IosBasebandState, nitz, false),
    DEFINE_PROP_UINT32("search-ms", IosBasebandState, bb.search_ms, 0),
    DEFINE_PROP_UINT64("rtc-epoch", IosBasebandState, rtc_epoch, 0),
    /* The baseband's own GPS receiver (the 3GS's), reporting gps-fix through +XLSR. */
    DEFINE_PROP_BOOL("gps", IosBasebandState, bb.gps.present, false),
};

static void iosbb_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    device_class_set_props(dc, iosbb_props);
    dc->realize = iosbb_realize;
    dc->unrealize = iosbb_unrealize;
    dc->vmsd = &vmstate_ios_baseband;
    dc->desc = "Fake cellular baseband (H5 + 27.010 mux + AT) for the iPhones";
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo iosbb_type_info = {
    .name = TYPE_IOS_BASEBAND,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(IosBasebandState),
    .instance_init = iosbb_instance_init,
    .class_init = iosbb_class_init,
};

static void iosbb_register_types(void)
{
    type_register_static(&iosbb_type_info);
    type_register_static(&iosbb_chr_type_info);
}

type_init(iosbb_register_types)

Chardev *ios_baseband_chardev(DeviceState *dev)
{
    return IOS_BASEBAND(dev)->chr;
}
