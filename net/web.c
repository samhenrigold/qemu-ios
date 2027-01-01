/*
 * -netdev user in a web page: the page is the network. It gets each frame the
 * guest sends (Module.onPacket) and sends its own with net_web_send().
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include <emscripten.h>
#include "net/net.h"
#include "net/web.h"
#include "clients.h"

#define MOST_AWAY 512   /* frames the page has not looked at yet; a guest that floods it loses the rest */

static NetClientState *web;
static uint32_t away;

EMSCRIPTEN_KEEPALIVE void net_web_taken(double frame);
EMSCRIPTEN_KEEPALIVE void net_web_taken(double frame)
{
    g_free((void *)(uintptr_t)frame);
    qatomic_dec(&away);
}

static ssize_t net_web_receive(NetClientState *nc, const uint8_t *buf, size_t size)
{
    if (qatomic_read(&away) < MOST_AWAY) {
        qatomic_inc(&away);
        MAIN_THREAD_ASYNC_EM_ASM({
            const frame = HEAPU8.slice($0, $0 + $1);
            Module._net_web_taken($0);
            Module.onPacket?.(frame);
        }, (double)(uintptr_t)g_memdup2(buf, size), (int)size);
    }
    return size;
}

void net_web_send(const uint8_t *frame, size_t size)
{
    if (web) {
        qemu_send_packet(web, frame, size);
    }
}

static void net_web_cleanup(NetClientState *nc)
{
    web = NULL;
}

static NetClientInfo net_web_info = {
    .type = NET_CLIENT_DRIVER_USER,
    .size = sizeof(NetClientState),
    .receive = net_web_receive,
    .cleanup = net_web_cleanup,
};

int net_init_web(const Netdev *netdev, const char *name, NetClientState *peer, Error **errp)
{
    web = qemu_new_net_client(&net_web_info, peer, "user", name);
    return 0;
}
