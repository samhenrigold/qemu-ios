/* Who may use the guest-services channel (contrib/it-agent/README.md, "Who may call"): any guest process can issue the
 * cp15 trap, so the host decides by what a caller holds (the agent's token) or is (its address space, TTBR0).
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

/* A v7 agent claimed at 0 with the app (pid 42) in front, a type request routed to the app's it_typein. */
static IPodAgent *routed(int64_t *token, int64_t *cookie) {
    IPodAgent *a=ipod_agent_new();
    *token=call(a,AGENT,0x160,0,IT_AGENT_HELLO_KEEP,0,0);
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

    /* The agent's session: once a v7 agent claims, a lease's silence no longer frees it for another process; the
     * agent's own token resumes it (a restart), failing the request the lost daemon had taken, never replaying it. */
    IPodAgent *a=ipod_agent_new();
    token=call(a,AGENT,0x160,0,IT_AGENT_HELLO_KEEP,0,0);
    assert(token>0);
    assert(!ipod_agent_submit(a,"run spawn /bin/true\n"));
    assert(call(a,AGENT,0x161,token,0,0,0)>0);
    assert(call(a,SPY,0x160,0,0,0,20000)==0);                       /* the lease lapsed: still the agent's */
    assert(call(a,SPY,0x160,0,IT_AGENT_HELLO_KEEP,0,20000)==0);
    assert(call(a,SPY,0x160,token+1,IT_AGENT_HELLO_KEEP,0,20000)==0);
    assert(call(a,SPY,0x161,0,0,0,20000)==-1);
    assert(call(a,AGENT,0x160,token,IT_AGENT_HELLO_KEEP,0,20000)==token);   /* the restarted agent, from its file */
    char *result=ipod_agent_take_result(a), *expected=g_strdup_printf("run %d\n",-ECONNRESET);
    assert(!strcmp(result,expected));g_free(result);g_free(expected);
    assert(call(a,AGENT,0x161,token,0,0,20000)==0);
    /* a cancel revokes the session; the agent resumes it with the same token, nobody else can */
    assert(!ipod_agent_submit(a,"gone spawn /bin/sleep 9\n") && call(a,AGENT,0x161,token,0,0,20000)>0);
    assert(ipod_agent_cancel(a,"gone"));
    assert(call(a,AGENT,0x161,token,0,0,20000)==-1);
    assert(call(a,SPY,0x160,0,0,0,40000)==0);
    assert(call(a,AGENT,0x160,token,IT_AGENT_HELLO_KEEP,0,40000)==token);
    /* a reset (the guest rebooted) ends the boot's session: the next boot's agent claims afresh */
    ipod_agent_reset(a);
    int64_t next=call(a,AGENT,0x160,token,IT_AGENT_HELLO_KEEP,0,40000);
    assert(next>0 && next!=token);
    ipod_agent_free(a);

    /* An older agent (no IT_AGENT_HELLO_KEEP) keeps its lease semantics, and nothing else is refused. */
    a=ipod_agent_new();
    token=call(a,AGENT,0x160,0,0,0,0);
    assert(token>0 && call(a,SPY,0x160,0,0,0,5000)==0);
    assert(call(a,SPY,0x160,0,0,0,20000)>0);
    assert(ipod_agent_allows(a,0x150,0,SPY,20000) && ipod_agent_allows(a,0x130,0,SPY,20000));
    ipod_agent_free(a);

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

    /* The host's keys: only the address space whose it_typein polls for the app the agent says is in front. */
    a=routed(&token,&cookie);
    assert(ipod_agent_allows(a,0x130,0,APP,2) && ipod_agent_allows(a,0x131,0,APP,2));
    assert(!ipod_agent_allows(a,0x130,0,SPY,2) && !ipod_agent_allows(a,0x131,0,SPY,2));
    assert(call(a,SB,0x166,0,0,0,2)==0);                     /* SpringBoard's it_typein: not in front */
    assert(!ipod_agent_allows(a,0x130,0,SB,2));
    assert(call(a,AGENT,0x161,token,0,0,2)==0);              /* Home: SpringBoard in front */
    assert(ipod_agent_allows(a,0x130,0,SB,2) && !ipod_agent_allows(a,0x130,0,APP,2));
    assert(!ipod_agent_allows(a,0x130,0,SB,3000));           /* its poller silent */

    /* A focused field: told for the app in front alone, while its it_typein polls and no other process names it. */
    ipod_agent_free(a);
    a=routed(&token,&cookie);
    assert(!ipod_agent_wants_text(a,2));
    assert(call(a,SPY,0x166,0,43,1,2)==0 && !ipod_agent_wants_text(a,2));   /* another app's keyboard */
    call(a,APP,0x166,0,42,1,2);
    assert(ipod_agent_wants_text(a,2) && !ipod_agent_wants_text(a,3000));
    assert(call(a,SPY,0x166,0,42,1,3)==0 && !ipod_agent_wants_text(a,3));

    /* Web links: from the app in front, to a host that asks for them, and nothing but http and https. */
    ipod_agent_free(a);
    a=routed(&token,&cookie);
    strcpy((char *)memory,"https://example.com/");
    assert(call(a,APP,0x16d,0,0,20,2)==-1);                   /* the host leaves them to Safari */
    assert(!ipod_agent_take_link(a));
    assert(call(a,SPY,0x16d,0,0,20,2)==-1 && call(a,APP,0x16d,0,0,20,3000)==-1);
    assert(call(a,APP,0x16d,0,0,IT_AGENT_CHUNK_MAX+1,2)==-1 && call(a,APP,0x16d,0,0,0,2)==-1);
    assert(call(a,APP,0x16d,0,0,20,2)==1);
    char *link=ipod_agent_take_link(a);assert(!strcmp(link,"https://example.com/"));g_free(link);
    assert(!ipod_agent_take_link(a));
    static const char *const refused[]={"javascript:alert(1)","file:///etc/passwd","http:/x","https://a b","https://a\nb","https://\xc3\xa9"};
    for (unsigned i=0;i<G_N_ELEMENTS(refused);i++) {
        strcpy((char *)memory,refused[i]);
        assert(call(a,APP,0x16d,0,0,strlen(refused[i]),2)==-1);
    }
    assert(!ipod_agent_take_link(a));

    /* The pasteboard: the boot's token (the clipboard worker reads the agent's file), nothing else. */
    assert(ipod_agent_allows(a,0x150,token,SPY,2) && ipod_agent_allows(a,0x154,token,SPY,2));
    for (unsigned op=0x150;op<=0x154;op++) assert(!ipod_agent_allows(a,op,0,SPY,2) && !ipod_agent_allows(a,op,token^1,SPY,2));
    /* the GL path and everything else stay open to every process */
    assert(ipod_agent_allows(a,0x140,0,SPY,2) && ipod_agent_allows(a,0x142,0,SPY,2) && ipod_agent_allows(a,0x171,0,SPY,2));
    ipod_agent_reset(a);
    assert(ipod_agent_allows(a,0x150,0,SPY,2) && ipod_agent_allows(a,0x130,0,SPY,2));   /* a new boot: open until a claim */
    ipod_agent_free(a);
    puts("PASS: the session, another app's typing, the host's keys and the pasteboard refused without the token or the address space");
}
