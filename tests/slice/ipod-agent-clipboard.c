/* it_agent's clipboard, guest to host: each copy is told once, also one of the same text again, and never the host's own.
 *
 * SLICE contrib/it-agent/it_agent.c range #define PB_BUF | static int objc_setup(void)
 * SLICE contrib/it-agent/it_agent.c range /* Host -> guest. Returns 1 | /*\n * Seconds to wait before the first clipboard tick.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define QC_PB_POLL   0x150
#define QC_PB_READ   0x151
#define QC_PB_ACK    0x152
#define QC_PB_WRITE  0x153
#define QC_PB_COMMIT 0x154
typedef void *id_;
typedef const char *SEL_;
static SEL_ sel_general, sel_changeCount = "changeCount", sel_setValue, sel_dataForType, sel_bytes = "bytes", sel_length = "length";
static SEL_ sel_alloc, sel_init, sel_release, sel_stringWithUTF8;
static id_ cls_pool, cls_string, cls_pasteboard, s_uti;
static unsigned long long agent_token;
static unsigned long long agent_saved_token(void) { return 0; }

static char board[64], host[64], told[64];   /* the guest's pasteboard, the host's text, what the host was told */
static long count;
static int commits;
static void copy(const char *text) { strcpy(board, text); count++; }

static id_ m0(id_ o, SEL_ s) { return s == sel_bytes ? (id_)board : (id_)1; }
static id_ m1(id_ o, SEL_ s, id_ a) { return *board ? (id_)1 : 0; }
static id_ m1s(id_ o, SEL_ s, const char *text) { return (id_)text; }
static id_ m2(id_ o, SEL_ s, id_ text, id_ type) { copy(text); return 0; }
static long mlong(id_ o, SEL_ s) { return s == sel_changeCount ? count : (long)strlen(board); }
static int64_t qc(uint32_t call, void *buf, uint32_t off, uint32_t len)
{
    switch (call) {
    case QC_PB_POLL: return strlen(host);
    case QC_PB_READ: memcpy(buf, host + off, len); return len;
    case QC_PB_ACK: *host = 0; return 0;
    case QC_PB_WRITE: memcpy(told + off, buf, len); told[off + len] = 0; return len;
    default: commits++; return 0;
    }
}
#include "slice.h"

static int tick(void)
{
    int before = commits;
    if (!pump_host_to_guest()) pump_guest_to_host();
    return commits - before;
}

int main(void)
{
    copy("kept since the last boot");
    assert(!tick() && !tick());
    copy("one");
    assert(tick() == 1 && !strcmp(told, "one") && !tick());
    copy("one");
    assert(tick() == 1 && !strcmp(told, "one") && !tick());
    strcpy(host, "from the host");
    assert(!tick() && !strcmp(board, "from the host"));
    assert(!tick() && !tick());
    copy("from the host");
    assert(tick() == 1 && !strcmp(told, "from the host"));
    copy("");
    assert(!tick());
    puts("PASS: each copy told once, the same text again too, and the host's own never");
}
