#!/bin/bash
# With egress restricted, a guest's DNS query to the virtual nameserver gets an immediate NXDOMAIN with a zero-TTL root
# SOA, over IPv4 and IPv6, and anything else stays dropped; ipv4only.arpa gets it always (udp_refuse_dns, from
# subprojects/packagefiles/libslirp-restricted-dns.patch, so no libslirp checkout is needed).
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
PATCH="$HERE/../../subprojects/packagefiles/libslirp-restricted-dns.patch"
WRAP="$HERE/../../subprojects/slirp.wrap"
grep -q 'libslirp-restricted-dns.patch' "$WRAP" || { echo "FAIL: the wrap doesn't apply the patch"; exit 1; }
[ "$(grep -c '^+            udp_refuse_dns(slirp, ' "$PATCH")" = 2 ] || { echo "FAIL: udp.c and udp6.c don't both call it"; exit 1; }
T="$(mktemp -d)"
trap 'rm -rf "$T"' EXIT
awk '/^\+struct mbuf \*udp_refuse_dns/ { on = 1 } on { print } on && /^\+}/ { exit }' "$PATCH" | sed 's/^+//' > "$T/refuse.h"
cat > "$T/test.c" <<'TEST'
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef struct { bool restricted; } Slirp;
struct mbuf { char *m_data; int m_len; char room[2048]; };
#define IF_MAXLINKHDR 64
#define M_FREEROOM(m) ((int)((m)->room + sizeof((m)->room) - (m)->m_data))
static struct mbuf out;
static struct mbuf *m_get(Slirp *s) { memset(&out, 0, sizeof(out)); out.m_data = out.room; return &out; }
static void m_free(struct mbuf *m) { }
#include "refuse.h"

static const uint8_t query[] = { 0x12, 0x34, 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 0,
                                 5, 'a', 'p', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0, 0, 1, 0, 1 };

static const uint8_t nat64[] = { 0x12, 0x34, 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 0,
                                 8, 'i', 'p', 'v', '4', 'o', 'n', 'l', 'y', 4, 'a', 'r', 'p', 'a', 0, 0, 28, 0, 1 };

static Slirp slirp = { .restricted = true };

static bool run(const uint8_t *q, int n)
{
    uint8_t *exact = malloc(n);     /* so that a read past the query is caught */
    memcpy(exact, q, n);
    bool answered = udp_refuse_dns(&slirp, exact, n, 48) != NULL;
    free(exact);
    return answered;
}

int main(void)
{
    uint8_t bad[sizeof(query)];

    assert(run(query, sizeof(query)));
    assert(out.m_data - out.room == IF_MAXLINKHDR + 48);
    const uint8_t *r = (const uint8_t *)out.m_data;
    assert(r[0] == 0x12 && r[1] == 0x34);             /* its ID */
    assert(r[2] == 0x81 && r[3] == 0x83);             /* a response, RD as asked, RA, NXDOMAIN */
    assert(r[4] == 0 && r[5] == 1 && r[6] == 0 && r[7] == 0 && r[8] == 0 && r[9] == 1 && r[10] == 0 && r[11] == 0);
    assert(!memcmp(r + 12, query + 12, sizeof(query) - 12));   /* the question */
    assert(out.m_len == (int)sizeof(query) + 33);
    const uint8_t *soa = r + sizeof(query);
    assert(soa[0] == 0 && soa[1] == 0 && soa[2] == 6 && soa[4] == 1);    /* root, SOA, IN */
    assert(!soa[5] && !soa[6] && !soa[7] && !soa[8]);                    /* TTL 0: nothing caches it */
    assert(soa[10] == 22);

    /* Dropped: a response, another opcode, two questions, a compressed name, and any truncation. */
    memcpy(bad, query, sizeof(bad)); bad[2] = 0x81; assert(!run(bad, sizeof(bad)));
    memcpy(bad, query, sizeof(bad)); bad[2] = 0x09; assert(!run(bad, sizeof(bad)));
    memcpy(bad, query, sizeof(bad)); bad[5] = 2; assert(!run(bad, sizeof(bad)));
    memcpy(bad, query, sizeof(bad)); bad[12] = 0xc0; assert(!run(bad, sizeof(bad)));
    for (unsigned n = 0; n < sizeof(query); n++) {
        assert(!run(query, n));
    }
    /* A label running past the datagram. */
    memcpy(bad, query, sizeof(bad)); bad[12] = 63; assert(!run(bad, sizeof(bad)));

    /* With egress open only NAT64's name, and no longer one. */
    slirp.restricted = false;
    assert(!run(query, sizeof(query)));
    assert(run(nat64, sizeof(nat64)));
    for (unsigned n = 0; n < sizeof(nat64); n++) {
        assert(!run(nat64, n));
    }
    uint8_t longer[sizeof(nat64) + 2] = { 0 };
    memcpy(longer, nat64, sizeof(nat64) - 5);
    longer[sizeof(nat64) - 5] = 1; longer[sizeof(nat64) - 4] = 'x'; longer[sizeof(nat64) - 1] = 28; longer[sizeof(nat64) + 1] = 1;
    assert(!run(longer, sizeof(longer)));
    puts("PASS: restricted DNS answers a query at once with a zero-TTL NXDOMAIN, and drops anything else; ipv4only.arpa always gets one");
    return 0;
}
TEST
cc -std=gnu11 -Wall -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I"$T" "$T/test.c" -o "$T/test"
"$T/test"
