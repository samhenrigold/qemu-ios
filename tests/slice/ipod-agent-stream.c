/* The app the host streams to contrib/it-install: read once, in order, only with the agent's token, and its outcome.
 *
 * SLICE include/hw/arm/ipod-agent.h file
 * SLICE hw/arm/ipod-agent.c range typedef struct AgentItem { | int64_t ipod_agent_call(
 * SLICE hw/arm/ipod-agent.c fn ipod_agent_call
 * PKG glib-2.0
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <pthread.h>
#include <glib.h>
typedef pthread_mutex_t QemuMutex;
#define qemu_mutex_init(m) pthread_mutex_init(m,NULL)
#define qemu_mutex_destroy pthread_mutex_destroy
#define qemu_mutex_lock pthread_mutex_lock
#define qemu_mutex_unlock pthread_mutex_unlock
static void qemu_get_timedate(struct tm *tm, int offset) { time_t t = offset; gmtime_r(&t, tm); }
#define mktimegm timegm
#include "slice.h"
static void agent_vmstate(IPodAgent *a, bool on) {}
static char memory[64];
static bool faults;
static int copy(void *unused, uint32_t addr, uint8_t *data, size_t len, bool write)
{
    if (faults || addr > sizeof(memory) || len > sizeof(memory) - addr) return -1;
    if (write) memcpy(memory + addr, data, len); else memcpy(data, memory + addr, len);
    return 0;
}
static int64_t call(IPodAgent *a, unsigned op, uint64_t token, unsigned off, unsigned len)
{
    return ipod_agent_call(a, op, token, 0, off, len, 0, 0x5eed, 0x3000, copy, NULL);
}
static void give(IPodAgent *a, const char *text)
{
    GBytes *bytes = g_bytes_new(text, strlen(text));
    ipod_agent_stream(a, bytes);
    g_bytes_unref(bytes);
}

int main(void)
{
    IPodAgent *a = ipod_agent_new();
    int64_t token = call(a, 0x160, 0, IT_AGENT_HELLO_KEEP, 0);

    assert(ipod_agent_at_rest(a));
    call(a, 0x161, token, 42, 0);                       /* the poll: the app in front */
    assert(!ipod_agent_at_rest(a));
    call(a, 0x161, token, 0, 0);
    assert(ipod_agent_at_rest(a));
    assert(call(a, 0x16b, token, 7, 64) == -1);         /* nothing is being installed */
    give(a, "early");
    assert(call(a, 0x16b, token, 7, 64) == -1);
    ipod_agent_stream_open(a, 7);
    assert(call(a, 0x16b, token, 7, 64) == 0);
    assert(!ipod_agent_at_rest(a));                     /* an app is being installed */
    give(a, "hello ");
    give(a, "world");
    assert(call(a, 0x16b, token + 1, 7, 64) == -1);     /* another process */
    assert(call(a, 0x16c, token + 1, 0, 0) == -1);
    faults = true;
    assert(call(a, 0x16b, token, 7, 4) == -1);
    faults = false;
    assert(call(a, 0x16b, token, 7, 4) == 4 && !memcmp(memory, "hell", 4) && ipod_agent_stream_taken(a) == 4);
    assert(call(a, 0x16b, token, 7, 64) == 2 && !memcmp(memory, "o ", 2));
    assert(call(a, 0x16b, token, 7, 64) == 5 && !memcmp(memory, "world", 5) && ipod_agent_stream_taken(a) == 11);
    assert(call(a, 0x16b, token, 7, 64) == 0);

    give(a, "left over");
    ipod_agent_stream_open(a, 8);                       /* the next app: nothing of the last one, and nothing for its reader */
    assert(call(a, 0x16b, token, 7, 64) == -1);
    assert(call(a, 0x16b, token, 8, 64) == 0 && ipod_agent_stream_taken(a) == 0);
    assert(call(a, 0x16c, token, 0, 2000) == -1);
    memcpy(memory, "ms=1", 4);
    assert(call(a, 0x16c, token, (uint32_t)-28, 4) == 0);
    char *result = ipod_agent_take_result(a);
    assert(!strcmp(result, "stream -28\nbXM9MQ=="));
    g_free(result);
    assert(ipod_agent_at_rest(a));
    assert(call(a, 0x16b, token, 8, 64) == -1 && call(a, 0x16c, token, 0, 4) == -1);
    ipod_agent_free(a);
    return 0;
}
