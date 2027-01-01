#include "qemu/osdep.h"
#include "qemu/thread.h"
#include "qemu/cutils.h"
#include "system/rtc.h"
#include "migration/vmstate.h"
#include "hw/arm/ipod-agent.h"

typedef struct AgentItem {
    char *id;
    GByteArray *request;
    GByteArray *response;
    int32_t status;
    bool dispatched;
    uint32_t ui_pid;
    uint64_t ui_cookie;
    uint64_t ui_space;      /* the address space the route is bound to: only its calls see the request */
    bool ui_bound;
    int64_t ui_deadline;
} AgentItem;

/* An it_typein poller: the process ID it names and the address space that named it last. Two address spaces naming
 * one ID within IT_AGENT_UI_ALIVE_MS of each other leave it routable to neither for as long again. */
typedef struct AgentUiSpace {
    bool used;
    uint32_t pid;
    uint64_t space;
    int64_t last, contested_until;
    bool wants_text;        /* its keyboard is up: a focused field */
} AgentUiSpace;

struct IPodAgent {
    int references;
    QemuMutex lock;
    GQueue pending, done;
    GQueue stream;          /* of GBytes: what it_install has not read yet */
    uint64_t stream_taken;
    uint32_t stream_id;     /* 0: nothing is being installed */
    uint64_t token;
    uint64_t ui_sequence;
    int64_t last_poll;
    int64_t last_ui_poll;   /* any it_typein's */
    int64_t clock_offset;
    bool claimed;
    bool keep;              /* a v7 agent claimed this boot: the token is the boot's, and a lease's silence keeps it */
    uint32_t front_pid;     /* the app in front, as a v7 agent's poll names it (0: SpringBoard) */
    AgentUiSpace ui[IT_AGENT_UI_SPACES];
    uint8_t report[IT_AGENT_REPORT_MAX];
    uint32_t report_len;
    uint64_t report_serial;
    bool takes_links;       /* the host has asked for the guest's web links */
    char *link;
};

/* A report is its session's: whatever ends the session drops it, so no reader takes it for the guest's state now. */
static void agent_set_report(IPodAgent *a, const uint8_t *state, uint32_t len)
{
    if (len == a->report_len && (!len || !memcmp(a->report, state, len))) {
        return;
    }
    if (len) {
        memcpy(a->report, state, len);
    }
    a->report_len = len;
    a->report_serial++;
}

static void item_free(void *p)
{
    AgentItem *item = p;
    g_free(item->id);
    g_byte_array_unref(item->request);
    g_byte_array_unref(item->response);
    g_free(item);
}

static void agent_vmstate(IPodAgent *a, bool on);

/* g_queue_clear_full calls release with an argument too many, which traps in wasm. */
static void queue_clear(GQueue *queue, GDestroyNotify release)
{
    void *item;

    while ((item = g_queue_pop_head(queue))) {
        release(item);
    }
}

static void stream_end(IPodAgent *a)
{
    queue_clear(&a->stream, (GDestroyNotify)g_bytes_unref);
    a->stream_id = 0;
}

IPodAgent *ipod_agent_new(void)
{
    IPodAgent *a = g_new0(IPodAgent, 1);
    a->references = 1;
    qemu_mutex_init(&a->lock);
    agent_vmstate(a, true);
    return a;
}

int64_t ipod_agent_rtc_now(void)
{
    struct tm tm;

    qemu_get_timedate(&tm, 0);
    return mktimegm(&tm);
}

void ipod_agent_set_clock_offset(IPodAgent *a, int64_t offset)
{
    a->clock_offset = offset;
}

void ipod_agent_reset(IPodAgent *a)
{
    qemu_mutex_lock(&a->lock);
    queue_clear(&a->pending, item_free);
    queue_clear(&a->done, item_free);
    stream_end(a);
    a->token = 0;
    a->claimed = false;
    a->keep = false;
    a->front_pid = 0;
    memset(a->ui, 0, sizeof(a->ui));
    agent_set_report(a, NULL, 0);
    g_clear_pointer(&a->link, g_free);
    qemu_mutex_unlock(&a->lock);
}

void ipod_agent_free(IPodAgent *a)
{
    if (!a || !g_atomic_int_dec_and_test(&a->references)) {
        return;
    }
    agent_vmstate(a, false);
    ipod_agent_reset(a);
    qemu_mutex_destroy(&a->lock);
    g_free(a);
}

/* Frontend calls may overlap machine cleanup. A published reference and a
 * per-call reference keep the mutex alive across that boundary. */
static GMutex published_lock;
static IPodAgent *published_agent;

void ipod_agent_publish(IPodAgent *a)
{
    g_mutex_lock(&published_lock);
    IPodAgent *old = published_agent;
    if (a) {
        g_atomic_int_inc(&a->references);
    }
    published_agent = a;
    g_mutex_unlock(&published_lock);
    ipod_agent_free(old);
}

IPodAgent *ipod_agent_acquire(void)
{
    g_mutex_lock(&published_lock);
    IPodAgent *a = published_agent;
    if (a) {
        g_atomic_int_inc(&a->references);
    }
    g_mutex_unlock(&published_lock);
    return a;
}

int ipod_agent_submit(IPodAgent *a, const char *request)
{
    const char *nl, *space;
    size_t len = strnlen(request, 2 * IT_AGENT_REQUEST_MAX + 1);
    gsize body_len;
    g_autofree uint8_t *body = NULL;
    AgentItem *item;
    int ret = -EBUSY;

    if (len > 2 * IT_AGENT_REQUEST_MAX) {
        return -EFBIG;
    }
    if (!(nl = strchr(request, '\n')) ||
        !(space = memchr(request, ' ', nl - request)) ||
        space == request || space - request > 64 || nl - space < 2 ||
        nl - request > 4096) {
        return -EINVAL;
    }
    for (const char *p = request; p < nl; p++) {
        if ((unsigned char)*p < 32 || (unsigned char)*p > 126) {
            return -EINVAL;
        }
    }
    body = g_base64_decode(nl + 1, &body_len);
    /* GLib's decoder ignores invalid characters; require canonical encoding. */
    g_autofree char *encoded = g_base64_encode(body, body_len);
    if (strcmp(encoded, nl + 1)) {
        return -EINVAL;
    }
    if (nl - request + 1 + body_len > IT_AGENT_REQUEST_MAX) {
        return -EFBIG;
    }
    item = g_new0(AgentItem, 1);
    item->id = g_strndup(request, space - request);
    item->request = g_byte_array_new();
    item->response = g_byte_array_new();
    g_byte_array_append(item->request, (const uint8_t *)request, nl - request + 1);
    g_byte_array_append(item->request, body, body_len);
    qemu_mutex_lock(&a->lock);
    if (a->pending.length + a->done.length < IT_AGENT_QUEUE_MAX) {
        bool duplicate = false;
        GQueue *queues[] = { &a->pending, &a->done };
        for (unsigned i = 0; i < G_N_ELEMENTS(queues); i++) {
            for (GList *p = queues[i]->head; p; p = p->next) {
                duplicate |= !strcmp(((AgentItem *)p->data)->id, item->id);
            }
        }
        if (!duplicate) {
            g_queue_push_tail(&a->pending, item);
            ret = 0;
        }
    }
    qemu_mutex_unlock(&a->lock);
    if (ret) {
        item_free(item);
    }
    return ret;
}

const char *ipod_agent_submit_error(int error)
{
    return error == -EFBIG ? "Agent request over 256 KiB: send large files as putpart chunks (it_agent v3)" :
           error == -EBUSY ? "Duplicate agent request id or full agent request queue" :
                             "Invalid agent request";
}

bool ipod_agent_cancel(IPodAgent *a, const char *id)
{
    bool found = false;
    qemu_mutex_lock(&a->lock);
    for (GList *p = a->pending.head; p; p = p->next) {
        AgentItem *item = p->data;
        if (!strcmp(item->id, id)) {
            if (item->dispatched) {
                /* The old daemon sees a failed POLL and kills its child group.
                 * Late WRITE/DONE calls cannot complete another request. */
                a->claimed = false;    /* a v7 agent resumes with its token; an older one claims anew */
                agent_set_report(a, NULL, 0);
            }
            g_queue_delete_link(&a->pending, p);
            item_free(item);
            found = true;
            break;
        }
    }
    if (!found) {
        for (GList *p = a->done.head; p; p = p->next) {
            AgentItem *item = p->data;
            if (!strcmp(item->id, id)) {
                g_queue_delete_link(&a->done, p);
                item_free(item);
                found = true;
                break;
            }
        }
    }
    qemu_mutex_unlock(&a->lock);
    return found;
}

char *ipod_agent_take_result(IPodAgent *a)
{
    char *result;
    qemu_mutex_lock(&a->lock);
    AgentItem *item = g_queue_pop_head(&a->done);
    qemu_mutex_unlock(&a->lock);
    if (!item) {
        return g_strdup("");
    }
    g_autofree char *body = g_base64_encode(item->response->data, item->response->len);
    result = g_strdup_printf("%s %d\n%s", item->id, item->status, body);
    item_free(item);
    return result;
}

void ipod_agent_stream_open(IPodAgent *a, uint32_t id)
{
    qemu_mutex_lock(&a->lock);
    stream_end(a);
    a->stream_taken = 0;
    a->stream_id = id;
    qemu_mutex_unlock(&a->lock);
}

void ipod_agent_stream(IPodAgent *a, GBytes *bytes)
{
    qemu_mutex_lock(&a->lock);
    if (a->stream_id) {
        g_queue_push_tail(&a->stream, g_bytes_ref(bytes));
    }
    qemu_mutex_unlock(&a->lock);
}

uint64_t ipod_agent_stream_taken(IPodAgent *a)
{
    qemu_mutex_lock(&a->lock);
    uint64_t taken = a->stream_taken;
    qemu_mutex_unlock(&a->lock);
    return taken;
}

/* it_install's calls: the next bytes of the stream it was started for (0: none yet, -1: it is over), and its outcome. */
static int64_t stream_call(IPodAgent *a, unsigned op, uint32_t address, uint32_t offset, uint32_t length,
                           IPodAgentCopy copy, void *opaque)
{
    if (op == 0x16b) {
        if (offset != a->stream_id) {
            return -1;
        }
        GBytes *bytes = g_queue_pop_head(&a->stream);
        gsize have;
        const uint8_t *data = bytes ? g_bytes_get_data(bytes, &have) : NULL;

        if (!data) {
            g_clear_pointer(&bytes, g_bytes_unref);
            return 0;
        }
        length = MIN(length, have);
        if (copy(opaque, address, (uint8_t *)data, length, true)) {
            g_queue_push_head(&a->stream, bytes);
            return -1;
        }
        if (length < have) {
            g_queue_push_head(&a->stream, g_bytes_new_from_bytes(bytes, length, have - length));
        }
        g_bytes_unref(bytes);
        a->stream_taken += length;
        return length;
    }
    uint8_t said[IT_AGENT_CHUNK_MAX];
    if (length > sizeof(said) || copy(opaque, address, said, length, false)) {
        return -1;
    }
    AgentItem *item = g_new0(AgentItem, 1);
    item->id = g_strdup("stream");
    item->request = g_byte_array_new();
    item->response = g_byte_array_append(g_byte_array_new(), said, length);
    item->status = (int32_t)offset;
    g_queue_push_tail(&a->done, item);
    stream_end(a);
    return 0;
}

bool ipod_agent_at_rest(IPodAgent *a)
{
    qemu_mutex_lock(&a->lock);
    bool rest = !a->front_pid && !a->stream_id;
    qemu_mutex_unlock(&a->lock);
    return rest;
}

const char *ipod_agent_status(IPodAgent *a, int64_t now_ms)
{
    const char *status;
    qemu_mutex_lock(&a->lock);
    status = !a->claimed ? "absent" :
             now_ms - a->last_poll > IT_AGENT_LEASE_MS ? "stale" : "alive";
    qemu_mutex_unlock(&a->lock);
    return status;
}

char *ipod_agent_report(IPodAgent *a, int64_t now_ms, uint64_t *serial)
{
    char *state = NULL;
    qemu_mutex_lock(&a->lock);
    if (now_ms - a->last_poll > IT_AGENT_LEASE_MS) {
        agent_set_report(a, NULL, 0);
    }
    if (a->report_serial != *serial) {
        *serial = a->report_serial;
        state = strndup((const char *)a->report, a->report_len);   /* the app frees it with free() */
    }
    qemu_mutex_unlock(&a->lock);
    return state;
}

/* An it_typein's poll for pid from space. A table full of live pollers leaves a new one unroutable. */
static void agent_ui_seen(IPodAgent *a, uint32_t pid, uint64_t space, bool wants_text, int64_t now_ms)
{
    AgentUiSpace *r = NULL, *spare = NULL;
    for (unsigned i = 0; i < IT_AGENT_UI_SPACES; i++) {
        AgentUiSpace *e = &a->ui[i];
        if (e->used && e->pid == pid) {
            r = e;
        } else if (!e->used || now_ms - e->last > IT_AGENT_UI_ALIVE_MS) {
            spare = e;
        }
    }
    if (!r) {
        if (!spare) {
            return;
        }
        r = spare;
        *r = (AgentUiSpace){ .used = true, .pid = pid, .space = space };
    } else if (r->space != space) {
        /* Another process naming this ID while its poller is alive: one of them is not that process. */
        if (now_ms - r->last <= IT_AGENT_UI_ALIVE_MS) {
            r->contested_until = now_ms + IT_AGENT_UI_ALIVE_MS;
        }
        r->space = space;
    }
    r->last = now_ms;
    r->wants_text = wants_text;
}

/* Whether any it_typein polls for pid now (agent_ui_owner false: two do). */
static bool agent_ui_named(IPodAgent *a, uint32_t pid, int64_t now_ms)
{
    for (unsigned i = 0; i < IT_AGENT_UI_SPACES; i++) {
        AgentUiSpace *e = &a->ui[i];
        if (e->used && e->pid == pid && now_ms - e->last <= IT_AGENT_UI_ALIVE_MS) {
            return true;
        }
    }
    return false;
}

/* The address space whose it_typein polls for pid, alive and alone; false if none is. */
static bool agent_ui_owner(IPodAgent *a, uint32_t pid, int64_t now_ms, uint64_t *space)
{
    for (unsigned i = 0; i < IT_AGENT_UI_SPACES; i++) {
        AgentUiSpace *e = &a->ui[i];
        if (e->used && e->pid == pid && now_ms - e->last <= IT_AGENT_UI_ALIVE_MS && now_ms >= e->contested_until) {
            *space = e->space;
            return true;
        }
    }
    return false;
}

bool ipod_agent_wants_text(IPodAgent *a, int64_t now_ms)
{
    bool wants = false;
    qemu_mutex_lock(&a->lock);
    for (unsigned i = 0; i < IT_AGENT_UI_SPACES; i++) {
        AgentUiSpace *e = &a->ui[i];
        if (e->used && e->pid == a->front_pid && now_ms - e->last <= IT_AGENT_UI_ALIVE_MS && now_ms >= e->contested_until) {
            wants |= e->wants_text;
        }
    }
    qemu_mutex_unlock(&a->lock);
    return wants;
}

char *ipod_agent_take_link(IPodAgent *a)
{
    qemu_mutex_lock(&a->lock);
    a->takes_links = true;
    char *link = g_steal_pointer(&a->link);
    qemu_mutex_unlock(&a->lock);
    return link;
}

static bool agent_is_web_link(const char *link, uint32_t length)
{
    for (uint32_t i = 0; i < length; i++) {
        if (link[i] <= ' ' || link[i] > '~') {
            return false;
        }
    }
    return !g_ascii_strncasecmp(link, "http://", 7) || !g_ascii_strncasecmp(link, "https://", 8);
}

bool ipod_agent_allows(IPodAgent *a, unsigned op, uint64_t token, uint64_t space, int64_t now_ms)
{
    uint64_t front;
    bool allowed = true;
    qemu_mutex_lock(&a->lock);
    if (a->keep && op >= 0x150 && op <= 0x154) {
        allowed = token == a->token;
    } else if (a->keep && (op == 0x130 || op == 0x131)) {
        allowed = agent_ui_owner(a, a->front_pid, now_ms, &front) && front == space;
    }
    qemu_mutex_unlock(&a->lock);
    return allowed;
}

int64_t ipod_agent_call(IPodAgent *a, unsigned op, uint64_t token,
                       uint32_t address, uint32_t offset, uint32_t length,
                       int64_t now_ms, uint64_t candidate_token, uint64_t space,
                       IPodAgentCopy copy, void *opaque)
{
    int64_t result = -1;
    uint8_t chunk[IT_AGENT_CHUNK_MAX];
    qemu_mutex_lock(&a->lock);
    AgentItem *item = g_queue_peek_head(&a->pending);
    if (op == 0x160) {
        result = 0;
        /* Once a v7 agent has claimed, only its token claims again: its own restart, never another process. */
        if (a->keep ? token == a->token : !a->claimed || now_ms - a->last_poll > IT_AGENT_LEASE_MS) {
            /* A lost daemon may have executed a command. Never replay it. */
            if (a->claimed && item && item->dispatched) {
                item->status = -ECONNRESET;
                g_byte_array_set_size(item->response, 0);
                g_queue_push_tail(&a->done, g_queue_pop_head(&a->pending));
            }
            if (!a->keep) {
                a->token = candidate_token & INT64_MAX;
                if (!a->token) {
                    a->token = 1;
                }
                a->keep = offset == IT_AGENT_HELLO_KEEP;
            }
            a->claimed = true;
            a->last_poll = now_ms;
            agent_set_report(a, NULL, 0);
            result = a->token;
        }
        goto out;
    }
    if (op == 0x16b || op == 0x16c) {
        if (a->claimed && token == a->token && a->stream_id) {
            result = stream_call(a, op, address, offset, length, copy, opaque);
        }
        goto out;
    }
    if (op == 0x16d) {
        uint64_t front;
        char link[IT_AGENT_CHUNK_MAX + 1] = "";
        if (a->takes_links && length <= IT_AGENT_CHUNK_MAX && agent_ui_owner(a, a->front_pid, now_ms, &front) &&
            front == space && !copy(opaque, address, (uint8_t *)link, length, false) && agent_is_web_link(link, length)) {
            g_free(a->link);
            a->link = g_strdup(link);
            result = 1;
        }
        goto out;
    }
    /* UI clients run in the target process, independently of the root daemon. A route is bound to the address
     * space whose it_typein polls for the process it names, so another process never sees or answers it; cookies
     * reject late replies. */
    if (op >= 0x166 && op <= 0x169) {
        if (op == 0x166) {
            agent_ui_seen(a, offset, space, length, now_ms);
            a->last_ui_poll = now_ms;
            /* A route to an app whose it_typein was not up yet goes to the first address space to poll for it. */
            if (item && item->ui_cookie && !item->ui_bound && offset == item->ui_pid && now_ms < item->ui_deadline) {
                item->ui_bound = agent_ui_owner(a, offset, now_ms, &item->ui_space);
            }
        }
        if (!item || !item->ui_cookie || now_ms >= item->ui_deadline || !item->ui_bound || space != item->ui_space) {
            result = op == 0x166 ? 0 : -1;
            goto out;
        }
        if (op == 0x166) {
            result = offset == item->ui_pid ? item->ui_cookie : 0;
            goto out;
        }
        if (token != item->ui_cookie) {
            goto out;
        }
        /* Reuse the bounded window operations for this exclusively routed item. */
        op -= 5;
    } else {
        if (!a->claimed || token != a->token) {
            goto out;
        }
        if (item && item->ui_cookie && op != 0x161 && op != 0x165) {
            goto out;
        }
        if (op == 0x16a && item && offset != 1) {
            /* Bound now to the app's it_typein where it polls, alone; where none polls for it yet (an app launched
             * a moment ago: it_typein starts 2 s in), to the first that does. Refused where no it_typein has polled
             * at all lately (this guest's apps carry none, or SpringBoard is not up) or another process names the
             * pid: the agent answers its host at once (-EIO), where the request would otherwise wait out its
             * deadline for a poller that isn't coming. */
            item->ui_bound = agent_ui_owner(a, offset, now_ms, &item->ui_space);
            if (!item->ui_bound && (now_ms - a->last_ui_poll > IT_AGENT_UI_ALIVE_MS || agent_ui_named(a, offset, now_ms))) {
                goto out;
            }
            item->ui_pid = offset;
            item->ui_cookie = (candidate_token ^ ++a->ui_sequence) & INT64_MAX;
            if (!item->ui_cookie) {
                item->ui_cookie = ++a->ui_sequence;
            }
            item->ui_deadline = now_ms + 5000;
            result = 0;
            goto out;
        }
    }
    if (op == 0x161) {
        a->last_poll = now_ms;
        a->front_pid = offset;   /* a v7 agent's: the app in front; an older one's is 0 and unused */
        /* The poll's window is the agent's state report (it_agent v6); an older agent's is empty. */
        if (length && length <= sizeof(chunk) && !copy(opaque, address, chunk, length, false)) {
            agent_set_report(a, chunk, length);
        }
        if (item && item->ui_cookie && now_ms >= item->ui_deadline) {
            item->status = -ETIMEDOUT;
            g_byte_array_set_size(item->response, 0);
            g_queue_push_tail(&a->done, g_queue_pop_head(&a->pending));
            item = g_queue_peek_head(&a->pending);
        }
        if (item) {
            item->dispatched = true;
        }
        result = item && !item->ui_cookie ? item->request->len : 0;
    } else if (op == 0x165) {
        result = ipod_agent_rtc_now() + a->clock_offset;
    } else if (item && op == 0x162 && length <= sizeof(chunk) &&
               offset <= item->request->len) {
        length = MIN(length, item->request->len - offset);
        if (!copy(opaque, address, item->request->data + offset, length, true)) {
            result = length;
        }
    } else if (item && op == 0x163 && length <= sizeof(chunk) &&
               offset <= IT_AGENT_RESPONSE_MAX - length &&
               (offset == 0 || offset == item->response->len)) {
        /* Failed guest reads leave the previous staging buffer intact. */
        if (!copy(opaque, address, chunk, length, false)) {
            if (!offset) {
                g_byte_array_set_size(item->response, 0);
            }
            g_byte_array_append(item->response, chunk, length);
            result = length;
        }
    } else if (item && op == 0x164) {
        item->status = (int32_t)offset;
        g_queue_push_tail(&a->done, g_queue_pop_head(&a->pending));
        result = 0;
    }
out:
    qemu_mutex_unlock(&a->lock);
    return result;
}

/* A v7 agent's session survives a snapshot: the restored guest's agent goes on with its token, and no process in it can
 * claim in the meantime. Saved only once one has claimed, so an older agent's snapshot is as it was. */
static bool agent_session_needed(void *opaque)
{
    return ((IPodAgent *)opaque)->keep;
}

static const VMStateDescription vmstate_ipod_agent = {
    .name = "ipod-agent",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = agent_session_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(token, IPodAgent),
        VMSTATE_BOOL(claimed, IPodAgent),
        VMSTATE_BOOL(keep, IPodAgent),
        VMSTATE_END_OF_LIST()
    },
};

static void agent_vmstate(IPodAgent *a, bool on)
{
    if (on) {
        vmstate_register(NULL, VMSTATE_INSTANCE_ID_ANY, &vmstate_ipod_agent, a);   /* a QOM introspection copy too */
    } else {
        vmstate_unregister(NULL, &vmstate_ipod_agent, a);
    }
}
