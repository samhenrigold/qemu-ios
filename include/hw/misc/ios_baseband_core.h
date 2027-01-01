/*
 * Fake cellular baseband for the emulated iPhones: transport-independent core.
 *
 * Bytes in from the AP's UART (or HSIC later), bytes out through a callback. The core stacks what
 * iPhone OS 1.0's CommCenter speaks (docs/baseband/commcenter-1.0.md and
 * commcenter-1.0-calls-sms.md): an H5 (3-wire UART) link, a 27.010 basic-mode multiplexer, and an AT
 * engine per DLCI over a small network/SIM/call/SMS model. No QEMU objects in here, so the unit test
 * drives it directly; ios_baseband.c is the QEMU side.
 *
 * Channel map (CommCenter 1.0): 1 = call, 2 = reg (also battery), 3 = sms/SIM, 4 = low/settings,
 * 5 = pdp_ctl. Channel 0 is the pre-mux "default" dispatcher. The model sends unsolicited codes on
 * the channel that owns them; the exact line formats are the ones the 1.0 parsers accept.
 */
#ifndef HW_MISC_IOS_BASEBAND_CORE_H
#define HW_MISC_IOS_BASEBAND_CORE_H

#include "hw/misc/ios_baseband_gps.h"

#define IOS_BB_MAX_CH    16    /* AT channels: 0 = pre-mux line, 1..15 = DLCIs (4.x opens 1..13) */
#define IOS_BB_MAX_CALLS 4
#define IOS_BB_H5_WINDOW 7
#define IOS_BB_SMS_STORE 4     /* +CMGR backfill slots */

typedef void (*IosBbOutFn)(void *opaque, const uint8_t *buf, size_t len);

/* +XCALLSTAT states (Infineon; 7 is never sent - 1.0 crashes on it). */
enum {
    IOS_BB_CALL_ACTIVE = 0,
    IOS_BB_CALL_HELD = 1,
    IOS_BB_CALL_DIALING = 2,
    IOS_BB_CALL_ALERTING = 3,
    IOS_BB_CALL_INCOMING = 4,
    IOS_BB_CALL_WAITING = 5,
    IOS_BB_CALL_RELEASED = 6,
    IOS_BB_CALL_CONNECTED = 7,
};

typedef struct IosBbCall {
    bool used;
    bool mt;                  /* mobile-terminated (network side originated it) */
    int id;
    int stat;
    int next_stat;            /* scripted step to emit at due_ms, -1 = none */
    int64_t due_ms;           /* next scripted step (MO progress, MT ring repeat) */
    int rings;                /* MT: RING URCs emitted so far (s0 auto-answer) */
    bool emergency;           /* MO to an emergency number (+XEMC: 1 while it lasts) */
    char number[32];
} IosBbCall;

/* Optional binary-transport call events. The snapshot is valid during callback. */
typedef void (*IosBbCallFn)(void *opaque, const IosBbCall *call);

typedef struct IosBbAtChan {
    char line[600];
    unsigned len;
    bool echo;
    bool open;                /* DLCI established (channel 0: always) */
    bool sms_prompt;          /* "> " sent, collecting a +CMGS PDU until ^Z/ESC */
    int data_cid;             /* >0: +CGDATA switched this DLCI to raw IP for that context */
} IosBbAtChan;

typedef struct IosBbH5Pkt {
    uint8_t seq;
    uint16_t len;
    uint8_t data[1024];
} IosBbH5Pkt;

/* 27.010 basic-mode receive state machine. */
enum {
    IOS_BB_MX_SEARCH = 0,     /* outside a frame */
    IOS_BB_MX_ADDR,
    IOS_BB_MX_CTRL,
    IOS_BB_MX_LEN0,
    IOS_BB_MX_LEN1,
    IOS_BB_MX_DATA,
    IOS_BB_MX_FCS,
};

typedef struct IosBbMuxRx {
    int state;
    unsigned flags_run;       /* consecutive 0xF9 outside frames (wake-up answer) */
    uint8_t addr, ctrl;
    unsigned len, cnt;
    uint8_t buf[1600];
    uint8_t fcs;
} IosBbMuxRx;

typedef struct IosBbSms {
    bool used;
    char num[32];
    char pdu[400];            /* full 23.040 hex PDU as sent in +CMT */
} IosBbSms;

/* Binary transports observe the same inbox used by the AT transport. The
 * zero-based slot is valid when this callback runs; no AT DLCI is required. */
typedef void (*IosBbSmsFn)(void *opaque, unsigned slot);

typedef struct IosBbCore {
    IosBbCallFn call_event;
    void *call_opaque;
    IosBbSmsFn sms_event;
    void *sms_opaque;
    IosBbOutFn out;
    void *opaque;
    int64_t now_ms;
    int64_t wall_offset_ms;    /* now_ms + this = Unix ms (SMS timestamps); set by the device */

    /* Network and SIM, set by the device's properties. */
    char operator_long[33];
    char operator_short[17];
    char plmn[7];              /* MCC+MNC digits */
    char sca[24];              /* service center number, "" = none */
    char voicemail[24];
    int signal_dbm;
    int battery;               /* percent, from the board's charger/PMU model */
    bool registered;           /* attached to the home network when the radio is on */
    uint32_t search_ms;        /* a search without stored information (0: IOS_BB_SEARCH_MS) */
    bool nitz;                 /* the network sends its time zone (+CTZV) once the host asks (+CTZR) */
    bool ctzr_on;              /* +CTZR=1: time zone reports wanted, on ctzr_ch */
    int ctzr_ch;
    bool sim_present;
    /*
     * The SIM's PIN (CHV1) and its unblocking key (PUK), as the card keeps them (GSM 11.11,
     * TS 102 221): kept across a modem reset and, with sim_file set, across power-offs, in
     * that file as one line "sim-pin <on 0|1> <pin> <puk> <pin tries left> <puk tries left>".
     * A new SIM has PIN 1111 (off), PUK 12345678, 3 PIN and 10 PUK tries.
     */
    bool pin_on;
    char pin[9], puk[9];
    int pin_left, puk_left;
    char sim_file[1024];
    bool pin_ok;               /* the PIN has been entered since the modem last reset */
    unsigned lac, ci;
    char imei[16], imsi[16], iccid[21];
    int answer_delay_ms;       /* MO calls: remote picks up after this (<0: never) */

    /* Link: raw bytes until the host starts H5. */
    bool h5;
    /* Fixed transport configuration; retained by modem reset. */
    bool h5_userspace;         /* Apple userspace length and X25 CRC format */
    uint8_t h5_data_type;      /* reliable stream type; zero selects kernel 14 */
    IosBbOutFn h5_wire_out, h5_payload_out;
    void *h5_opaque;
    bool h5_active;            /* CONFIG RESP sent */
    bool h5_crc;               /* negotiated data integrity check */
    bool h5_in_frame, h5_esc;
    uint8_t h5_rx[2048];
    unsigned h5_rxlen;
    uint8_t h5_tx_seq, h5_rx_next;
    bool h5_need_ack;
    IosBbH5Pkt h5_unacked[IOS_BB_H5_WINDOW];
    unsigned h5_nunacked;
    int64_t h5_last_tx_ms;
    uint8_t h5_txq[8192];
    unsigned h5_txq_len;

    /* 27.010 basic mode. */
    bool mux;
    bool mux_leave;            /* CLD acknowledged: back to AT after this frame */
    IosBbMuxRx muxrx;

    IosBbAtChan ch[IOS_BB_MAX_CH];

    /* AT/network state. */
    bool hex_cs;               /* +CSCS="HEX" */
    bool colp_off;             /* +COLP=0; on by default (1.0 never sends +COLP=1) */
    bool xemc_on;              /* +XEMC=1: emergency call start/end URCs */
    int cfun;
    bool off;                  /* +CPWROFF: powered down, silent until bb_rst/radio_on reset it */
    unsigned power_offs;       /* +CPWROFFs since the machine started (kept across baseband resets) */
    int cops_format;
    bool cops_detached;        /* +COPS=2 */
    int creg_n, creg_ch;
    int xreg_n;                /* +XREG (4.x data bearer) URCs enabled; they ride creg_ch */
    bool xsigstr_on;           /* +xsigstr=1 (iOS 6): +XSIGSTR signal reports instead of +xcgedpage polls */
    int xsigstr_ch;
    int cgreg_n, cgreg_ch;
    int xciev_ch, xsim_ch, call_ch, sms_ch;   /* learned from where each is enabled */
    int s0;                    /* auto-answer register (at s0=n) */
    int last_rssi, last_batt;  /* what the host was last told, to send +XCIEV on change only */
    bool sim_last;            /* last SIM presence pushed, to send +XSIM on change only */
    int last_creg;             /* last +CREG stat emitted */
    int reg_step;              /* 0 idle, 1 search scheduled, 2 registered scheduled */
    int64_t reg_due_ms;
    int64_t camp_due_ms;       /* when the search for a cell ends (registered from then), 0 = not searching */
    bool camp_noted;           /* this search's end was handled (EF_LOCI written, traced) */
    char loci_plmn[7];         /* the SIM's EF_LOCI: the last registered PLMN, "" = none (sim_file keeps it) */
    int64_t xsim_due_ms;       /* +XSIM: n to push (SIM re-detection), 0 = none */
    int temp_period_ms;        /* +xdrv=5,16,<s>: periodic +XDRVI: 5,17 temperature reports */
    int temp_ch;
    int64_t temp_due_ms;
    /* +xdrv=4,0,<mode>,<level>,<period ms>,<on ms>: the vibration motor, which the M68 hangs off this
     * modem. mode 0 stops it, 1 runs it once for <on>, 2 repeats <on> every <period> until stopped. */
    int vib_mode, vib_period_ms, vib_on_ms;
    int64_t vib_start_ms;
    bool xsim_pushed;          /* the host has been told about the current SIM */
    int next_call_id;
    IosBbCall calls[IOS_BB_MAX_CALLS];
    int ceer_cause;               /* what +CEER reports after a release (16 = normal) */

    /* SMS. */
    int sms_mr;                /* last reference given out by +CMGS */
    char last_mo_num[32];      /* destination of the last guest send */
    char last_mo_text[512];    /* decoded text of it */
    unsigned mo_count;         /* guest sends so far (mo-sms-count: a new one even with the same text) */
    IosBbSms store[IOS_BB_SMS_STORE];
    unsigned store_next;

    /* Most recent outgoing call, for the device's read-only property. */
    char last_dialed[32];

    /* Packet data: raw IPv4 on a DLCI after +CGDATA="M-RAW_IP". NULL = no network. */
    IosBbOutFn data_out;
    void *data_opaque;
    bool pdp_active;
    uint8_t ip_rx[2048];       /* guest -> network packet being reassembled */
    unsigned ip_rxlen;

    IosBbGps gps;              /* the 3GS's GPS receiver (ios_baseband_gps.c) */
} IosBbCore;

void ios_bb_init(IosBbCore *bb, IosBbOutFn out, void *opaque);
/* Baseband power cycle (reset GPIO): back to raw AT, no mux, no calls. Keeps the controls. */
void ios_bb_reset(IosBbCore *bb);
void ios_bb_input(IosBbCore *bb, const uint8_t *buf, size_t len);
/* Advance time: H5 retransmit, ring repeat, scripted call progress. */
void ios_bb_tick(IosBbCore *bb, int64_t now_ms);
/* Earliest due_ms the tick needs to run at again, 0 if none. */
int64_t ios_bb_next_due(const IosBbCore *bb);
/* A control (signal, registration, operator, SIM) changed: tell the host what it would see. */
void ios_bb_changed(IosBbCore *bb);
/* The network's name or PLMN changed: a searching/registered cycle makes the host re-read it. */
void ios_bb_operator_changed(IosBbCore *bb);
/* The network tells the time (NITZ) outside a registration; false when the host would not hear it. */
bool ios_bb_network_time(IosBbCore *bb, int64_t wall_ms);

int ios_bb_rssi(const IosBbCore *bb);
/* Network-side call events. Return false if refused (no service, line busy). */
bool ios_bb_incoming_call(IosBbCore *bb, const char *number);
/* Transport-neutral outgoing calls; returns call ID, or -1 on refusal. */
int ios_bb_dial(IosBbCore *bb, const char *number);
/* Answer an incoming/waiting call by ID, holding any other active call. */
bool ios_bb_answer(IosBbCore *bb, int id);
bool ios_bb_hangup(IosBbCore *bb, int id);
bool ios_bb_release_active(IosBbCore *bb);
/* Advance calls only, without AT registration/SMS/GPS traffic. */
void ios_bb_calls_tick(IosBbCore *bb, int64_t now_ms);
void ios_bb_remote_hangup(IosBbCore *bb);
void ios_bb_remote_answer(IosBbCore *bb);
/* "idle", "dialing", "alerting", "incoming", "active", "held" of the first live call. */
const char *ios_bb_call_state(const IosBbCore *bb);
/* True while the first live call (the one call-state describes) is an emergency call. */
bool ios_bb_emergency_call(const IosBbCore *bb);
/* The host's link is up (not switched off) and the last +CREG it was sent says registered. */
bool ios_bb_attached(const IosBbCore *bb);
/* Advance/query network selection without producing AT transport output.
 * Registration values follow +CREG (0 detached, 1 home, 2 searching). */
int ios_bb_network_registration(IosBbCore *bb, int64_t now_ms);
/* Shared CFUN0/1/4 radio transition, excluding the AT command response. */
bool ios_bb_set_radio_mode(IosBbCore *bb, int mode);
/* Whether the motor +xdrv=4 drives runs at bb->now_ms. */
bool ios_bb_vibrating(const IosBbCore *bb);
/* The SIM's lock: "off" (no PIN), "pin" (waiting for it), "ready" (PIN entered), "puk", "blocked". */
const char *ios_bb_sim_lock(const IosBbCore *bb);
/* Complete transparent SIM EF; zero for absent/unknown file or short buffer. */
size_t ios_bb_sim_read_file(const IosBbCore *bb, uint16_t fid,
                            uint8_t *data, size_t capacity);
/* The numbers the modem treats as emergency numbers (TS 22.101 10.1.1). */
bool ios_bb_is_emergency_number(const char *number);

/* A sender incoming-sms takes: 1-20 digits, optionally after a "+" (always sent as international). */
bool ios_bb_sms_sender_ok(const char *number);
/* mcc-mnc: 5 or 6 digits (MCC + 2- or 3-digit MNC). carrier: 1-32 printable bytes, no '"'. */
bool ios_bb_plmn_ok(const char *plmn);
bool ios_bb_carrier_ok(const char *name);

/* Network-side SMS: store one 23.040 SMS-DELIVER, then notify the binary
 * transport or emit +CMT on the configured AT SMS channel. */
bool ios_bb_incoming_sms(IosBbCore *bb, const char *number, const char *text);
const char *ios_bb_last_mo_sms_number(const IosBbCore *bb);
const char *ios_bb_last_mo_sms_text(const IosBbCore *bb);
/* Accept a GSM SMS-SUBMIT PDU (including SMSC length) on the local network. */
bool ios_bb_submit_sms_pdu(IosBbCore *bb, const uint8_t *pdu, size_t len,
                            uint8_t *reference);

/*
 * Network -> guest IPv4 packet on the data DLCI. The guest's address and DNS are
 * slirp's defaults (IOS_BB_PDP_IP / IOS_BB_PDP_DNS). False if no data DLCI is up.
 */
#define IOS_BB_PDP_IP  "10.0.2.15"
#define IOS_BB_PDP_DNS "10.0.2.3"
bool ios_bb_data_input(IosBbCore *bb, const uint8_t *pkt, size_t len);
/* Whether it can take one more: else the network keeps it, and the answers to commands still get through. */
bool ios_bb_data_room(const IosBbCore *bb);

/* H5 packet CRC as the Apple kext computes it (golden vector "123456789" -> 0xf689). */
uint16_t ios_bb_h5_crc(const uint8_t *p, size_t n);

/* H5-only transport: bypass raw AT detection and 27.010 payload handling.
 * Configure callbacks before reset/input; default zero configuration preserves
 * the kernel transport. send is atomic (false means queue capacity exhausted). */
void ios_bb_h5_input(IosBbCore *bb, const uint8_t *buf, size_t len);
bool ios_bb_h5_send(IosBbCore *bb, const uint8_t *buf, size_t len);
void ios_bb_h5_tick(IosBbCore *bb, int64_t now_ms);
/* UART baud transition: acknowledge any pending receipt before restarting
 * stream sequence space, retaining the negotiated link. */
void ios_bb_h5_restart(IosBbCore *bb);

/*
 * Infineon SPI framing (3GS and iPhone 4: BasebandSPI's IFX protocol, see
 * docs/baseband/commcenter-4.2.1-3gs.md). Every SPI transfer is full duplex:
 * each side sends a 4-byte header then its payload. Header byte 0 + low nibble
 * of byte 1 = this frame's payload length, byte 1 bit 4 = more to follow.
 * v1: byte 3 bit 6 = CTS. v2: bytes 2-3 (12 bits) grant the peer that many more
 * transmit credits, byte 1 bit 5 = rx error, byte 1 bit 6 = "I need credits"
 * (the N90 kernel sets it until granted). The modem side here sits behind the
 * core's out callback: what the core says queues up, SRDY asks the AP to clock it.
 */
#define IOS_BB_IFX_HDR 4

typedef struct IosBbIfx {
    int version;               /* 1 (3GS) or 2 (iPhone 4) */
    unsigned max_data;         /* DT max-data-size: payload bytes per frame */
    int credits_out;           /* v2: credits the AP still holds (our model of it) */
    int credits_in;            /* v2: credits the AP granted us: data frames we may send */
    uint8_t txq[16384];        /* modem -> AP bytes not yet clocked out */
    unsigned txq_len;
} IosBbIfx;

void ios_bb_ifx_modem_reset(IosBbIfx *x);
void ios_bb_ifx_init(IosBbIfx *x, int version, unsigned max_data);
/* The core's out callback (opaque = the IosBbIfx). */
void ios_bb_ifx_queue(void *opaque, const uint8_t *buf, size_t len);
/* Data waiting: the modem wants SRDY asserted. */
bool ios_bb_ifx_pending(const IosBbIfx *x);
/*
 * One transfer of n bytes: fills miso, and points *rx and *rxlen at the AP's payload
 * inside mosi (0 bytes on an empty or malformed frame) for the caller to hand to
 * ios_bb_input. Either side may be NULL: a controller that produces MISO before the
 * AP's MOSI has arrived calls it twice (the modem's reply never depends on it).
 */
void ios_bb_ifx_xfer(IosBbIfx *x, const uint8_t *mosi, uint8_t *miso, size_t n,
                     const uint8_t **rx, size_t *rxlen);
/* A MISO frame the AP set up but never clocked out: its payload goes back to the head of the queue. */
void ios_bb_ifx_unsent(IosBbIfx *x, const uint8_t *miso);

/* The radio nvram image iBoot reads (+xdrv=9,1,<block>): 0x600 bytes into nv. */
void ios_bb_radio_nvram(uint8_t *nv);

#endif
