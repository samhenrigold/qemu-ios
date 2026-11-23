/* Typing and uidump routes reach only the app they name: any guest process can issue the cp15 trap and name any pid,
 * so the host binds a route to the address space (TTBR0) whose it_typein polls for that pid alone.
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
static uint8_t memory[4096];
static int copy(void *unused, uint32_t addr, uint8_t *data, size_t len, bool write) {
    if (addr > sizeof(memory) || len > sizeof(memory)-addr) return -1;
    if (write) memcpy(memory+addr,data,len); else memcpy(data,memory+addr,len);
    return 0;
}
enum { AGENT = 0x1000, APP = 0x2000, SPY = 0x3000, SB = 0x4000 };   /* address spaces: the daemon, an app, another */
static int64_t call(IPodAgent *a,uint64_t space,unsigned op,uint64_t token,unsigned off,unsigned len,int64_t now) {
    return ipod_agent_call(a,op,token,0,off,len,now,0x5eed+now,space,copy,NULL);
}

/* The agent claimed at 0 with the app (pid 42) in front, a type request routed to the app's it_typein. */
static IPodAgent *routed(int64_t *token, int64_t *cookie) {
    IPodAgent *a=ipod_agent_new();
    *token=call(a,AGENT,0x160,0,0,0,0);
    assert(*token>0);
    assert(!ipod_agent_submit(a,"t type\naGVsbG8="));
    assert(call(a,AGENT,0x161,*token,42,0,0)>0);
    assert(call(a,APP,0x166,0,42,0,0)==0);
    assert(call(a,AGENT,0x16a,*token,42,0,0)==0);
    *cookie=call(a,APP,0x166,0,42,0,1);
    assert(*cookie>0);
    return a;
}

int main(void) {
    int64_t token, cookie;
    IPodAgent *a;
    char *result;

    /* Another app's typing: a process that names the app's pid sees nothing of the route and can't read, answer or
     * finish it; the app's own it_typein can. */
    a=routed(&token,&cookie);
    assert(call(a,SPY,0x166,0,42,0,2)==0);
    assert(call(a,SPY,0x167,cookie,0,1024,2)==-1);
    assert(call(a,SPY,0x168,cookie,0,3,2)==-1);
    assert(call(a,SPY,0x169,cookie,0,0,2)==-1);
    assert(call(a,APP,0x167,cookie,0,1024,2)==12 && !memcmp(memory,"t type\nhello",12));
    assert(call(a,APP,0x169,cookie,0,0,2)==0);
    result=ipod_agent_take_result(a);assert(!strcmp(result,"t 0\n"));g_free(result);
    /* ...and while two processes name one pid, the agent can route to neither */
    assert(!ipod_agent_submit(a,"u type\neA=="));
    assert(call(a,AGENT,0x161,token,42,0,3)>0);
    assert(call(a,APP,0x166,0,42,0,3)==0);
    assert(call(a,AGENT,0x16a,token,42,0,3)==-1);
    /* until the impostor has been quiet for IT_AGENT_UI_ALIVE_MS */
    assert(call(a,APP,0x166,0,42,0,2003)==0);
    assert(call(a,AGENT,0x16a,token,42,0,2003)==0);
    assert(call(a,APP,0x166,0,42,0,2004)>0);
    ipod_agent_free(a);

    /* An app launched a moment ago, its it_typein not up yet: the route goes to the first address space to poll for
     * it, and to nobody else after */
    a=routed(&token,&cookie);
    assert(call(a,APP,0x169,cookie,0,0,1)==0);
    assert(!ipod_agent_submit(a,"v uidump\n"));
    assert(call(a,AGENT,0x161,token,43,0,2)>0);
    assert(call(a,AGENT,0x16a,token,43,0,2)==0);
    int64_t late=call(a,SPY,0x166,0,43,0,3);
    assert(late>0);
    assert(call(a,APP,0x166,0,43,0,4)==0 && call(a,APP,0x167,late,0,1024,4)==-1);
    ipod_agent_free(a);
    puts("PASS: another app's pid refused its typing and uidump routes, and a contested pid routable to neither");
}
