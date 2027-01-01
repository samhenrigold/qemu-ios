#ifndef HW_ARM_IPOD_AGENT_H
#define HW_ARM_IPOD_AGENT_H

/* Local host/guest RPC over the cp15 trap, which every guest process can issue (contrib/it-agent/README.md, "Who may
 * call"). A v7 agent's token is its boot's credential: it claims with IT_AGENT_HELLO_KEEP, keeps the token in a
 * root-only file across its own restarts, and from then on the session, the pasteboard and the host's keys need it
 * or the address space it names. An older agent's session is as before: a token that a lease's silence frees. */
#define IT_AGENT_REQUEST_MAX (256 * 1024)
#define IT_AGENT_RESPONSE_MAX (1024 * 1024)
#define IT_AGENT_CHUNK_MAX 1024
#define IT_AGENT_QUEUE_MAX 16
#define IT_AGENT_LEASE_MS 10000
/* A request is routed to an app's it_typein only where one has polled this recently (each polls 20 times a second). */
#define IT_AGENT_UI_ALIVE_MS 2000
/* QC_AG_HELLO's offset from a v7 agent: this token is kept for the boot (the hello's token resumes it). */
#define IT_AGENT_HELLO_KEEP 1
/* it_typein pollers remembered, by the process ID each names (one per running app, and SpringBoard's 0). */
#define IT_AGENT_UI_SPACES 32
/* The agent's state report: one guest-memory window, sent with every poll. */
#define IT_AGENT_REPORT_MAX IT_AGENT_CHUNK_MAX

typedef struct IPodAgent IPodAgent;
typedef int (*IPodAgentCopy)(void *, uint32_t, uint8_t *, size_t, bool);
/* acquire returns a reference released with free, or NULL after teardown. */
void ipod_agent_publish(IPodAgent *a);
IPodAgent *ipod_agent_acquire(void);
IPodAgent *ipod_agent_new(void);
void ipod_agent_free(IPodAgent *a);
void ipod_agent_reset(IPodAgent *a);
/* QEMU's RTC (-rtc base=, clock=), in Unix seconds: the host's UTC by default. */
int64_t ipod_agent_rtc_now(void);
/* The wall clock the agent keeps the guest on (op 0x165): QEMU's RTC plus offset seconds (a pinned machine clock). */
void ipod_agent_set_clock_offset(IPodAgent *a, int64_t offset);
/* Request is an ASCII id/op header, newline, and base64 body. 0, or -EINVAL
 * (malformed), -EFBIG (over IT_AGENT_REQUEST_MAX: v3 agents take large files
 * as `putpart` chunks), -EBUSY (duplicate id or full queue). */
int ipod_agent_submit(IPodAgent *a, const char *request);
const char *ipod_agent_submit_error(int error);
bool ipod_agent_cancel(IPodAgent *a, const char *id);
/* Owned result string; empty when none. */
char *ipod_agent_take_result(IPodAgent *a);
/* What contrib/it-install, started with ID, reads in the guest. Opening another, or 0, drops an unfinished one. taken
 * counts what the guest has read. The outcome is the result "stream STATUS", which ends it. */
void ipod_agent_stream_open(IPodAgent *a, uint32_t id);
void ipod_agent_stream(IPodAgent *a, GBytes *bytes);
uint64_t ipod_agent_stream_taken(IPodAgent *a);
void ipod_agent_set_stream(Object *machine, const char *path, Error **errp);
/* Whether no app is in front, as the agent's last poll had it, only Home or the lock screen, and none is being installed.
 * An agent before v7 never says what is in front. */
bool ipod_agent_at_rest(IPodAgent *a);
const char *ipod_agent_status(IPodAgent *a, int64_t now_ms);
/* The agent's state report (contrib/it-agent/README.md, "State report") when it changed since *serial (0 at first),
 * which this updates: a malloc'd string, empty once the session that sent it ended (a reset, a new or cancelled
 * session, a lease's silence). NULL when nothing changed. The guest wrote it. */
char *ipod_agent_report(IPodAgent *a, int64_t now_ms, uint64_t *serial);
/* space: the caller's address space (qemu_call_space), which a guest process cannot choose. */
int64_t ipod_agent_call(IPodAgent *a, unsigned op, uint64_t token,
                       uint32_t address, uint32_t offset, uint32_t length,
                       int64_t now_ms, uint64_t candidate_token, uint64_t space,
                       IPodAgentCopy copy, void *opaque);
/* Whether this caller may make a call outside ipod_agent_call: the pasteboard (QC_PB_*: the token, in qc_ag_args_t's
 * token) and the host's keys (QC_POLL_INPUT, QC_PEEK_INPUT: the address space of the app the agent says is in front).
 * Everything, until a v7 agent claims. */
bool ipod_agent_allows(IPodAgent *a, unsigned op, uint64_t token, uint64_t space, int64_t now_ms);
/* The app in front has a focused text field, as its it_typein says (a poll's length; an older one's is 0). */
bool ipod_agent_wants_text(IPodAgent *a, int64_t now_ms);
/* The http or https address the app in front last opened (at most IT_AGENT_CHUNK_MAX printable ASCII characters), or
 * NULL. Once a host has called this, the guest leaves those addresses to it and no longer opens them in Safari. */
char *ipod_agent_take_link(IPodAgent *a);
#endif
