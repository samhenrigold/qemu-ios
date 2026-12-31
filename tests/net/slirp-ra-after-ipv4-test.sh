#!/bin/bash
# The virtual router answers a guest's solicitation once the guest announces its IPv4 address, not before, and one that
# never does at its third (subprojects/packagefiles/libslirp-ra-after-ipv4.patch). Needs a libslirp built with the
# patches on PKG_CONFIG_LIBDIR, as the emulator's build has.
set -eu
WRAP="$(cd "$(dirname "$0")" && pwd)/../../subprojects/slirp.wrap"
grep -q 'libslirp-ra-after-ipv4.patch' "$WRAP" || { echo "FAIL: the wrap doesn't apply the patch"; exit 1; }
T="$(mktemp -d)"
trap 'rm -rf "$T"' EXIT
cat > "$T/test.c" <<'TEST'
#include <arpa/inet.h>
#include <assert.h>
#include <libslirp.h>
#include <stdio.h>
#include <string.h>

static int advertised;
static ssize_t sent(const void *p, size_t n, void *o)
{
    const uint8_t *b = p;
    advertised += n > 54 && b[12] == 0x86 && b[13] == 0xdd && b[20] == 58 && b[54] == 134;
    return n;
}
static void error(const char *m, void *o) { }
static int64_t now(void *o) { return 0; }
static void *timer(SlirpTimerCb cb, void *a, void *o) { return cb; }
static void timer_free(void *t, void *o) { }
static void timer_mod(void *t, int64_t at, void *o) { }
static void fd(int f, void *o) { }
static void notify(void *o) { }

static void put_sum(uint8_t *ip6, int n)
{
    uint32_t s = 58 + n;
    for (int i = 8; i < 40 + n; i += 2) { s += ip6[i] << 8 | ip6[i + 1]; }
    while (s >> 16) { s = (s & 0xffff) + (s >> 16); }
    ip6[42] = ~s >> 8; ip6[43] = ~s;
}
static void solicit(Slirp *s)
{
    uint8_t f[62] = { 0x33, 0x33, 0, 0, 0, 2, 2, 0, 0, 0, 0, 9, 0x86, 0xdd, 0x60, 0, 0, 0, 0, 8, 58, 255 };
    inet_pton(AF_INET6, "fe80::9", f + 22);
    inet_pton(AF_INET6, "ff02::2", f + 38);
    f[54] = 133;
    put_sum(f + 14, 8);
    slirp_input(s, f, sizeof(f));
}
static void announce(Slirp *s)
{
    uint8_t f[42] = { 255, 255, 255, 255, 255, 255, 2, 0, 0, 0, 0, 9, 8, 6, 0, 1, 8, 0, 6, 4, 0, 1,
                      2, 0, 0, 0, 0, 9, 10, 0, 2, 15, 0, 0, 0, 0, 0, 0, 10, 0, 2, 15 };
    slirp_input(s, f, sizeof(f));
}

int main(void)
{
    static const SlirpCb cb = { .send_packet = sent, .guest_error = error, .clock_get_ns = now, .timer_new = timer,
                                .timer_free = timer_free, .timer_mod = timer_mod, .register_poll_fd = fd,
                                .unregister_poll_fd = fd, .notify = notify };
    SlirpConfig c = { .version = 1, .in_enabled = true, .in6_enabled = true, .vprefix_len = 64 };
    inet_pton(AF_INET, "10.0.2.0", &c.vnetwork); inet_pton(AF_INET, "255.255.255.0", &c.vnetmask);
    inet_pton(AF_INET, "10.0.2.2", &c.vhost); inet_pton(AF_INET, "10.0.2.3", &c.vnameserver);
    inet_pton(AF_INET, "10.0.2.15", &c.vdhcp_start); inet_pton(AF_INET6, "fec0::", &c.vprefix_addr6);
    inet_pton(AF_INET6, "fec0::2", &c.vhost6); inet_pton(AF_INET6, "fec0::3", &c.vnameserver6);

    Slirp *s = slirp_new(&c, &cb, NULL);
    announce(s); assert(advertised == 0);   /* nobody asked */
    solicit(s);  assert(advertised == 0);
    announce(s); assert(advertised == 1);
    announce(s); assert(advertised == 1);   /* once */
    solicit(s); solicit(s); assert(advertised == 1);
    solicit(s);  assert(advertised == 2);   /* no IPv4 to wait for */
    slirp_cleanup(s);

    c.in_enabled = false;
    s = slirp_new(&c, &cb, NULL);
    solicit(s);  assert(advertised == 3);
    slirp_cleanup(s);
    puts("PASS: a router advertisement waits for the guest's IPv4 address");
    return 0;
}
TEST
${CC:-cc} -UNDEBUG -o "$T/test" "$T/test.c" $(pkg-config --static --cflags --libs slirp) -lresolv
"$T/test"
