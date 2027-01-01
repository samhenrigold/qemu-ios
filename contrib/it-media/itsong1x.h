/* The song library of iPhone OS 1.0, iTunes' binary iTunesDB: its tracks as they are and one more, with the playlist of all.
 * The layout is libgpod's (itdb_itunesdb.c), as in the Mac app's ITunesDB.swift. Included by itsong1x.c and by its test.
 * shortcut: no signature (hash58), which 1.1 asks for; add it when a 1.1 device gets songs in the page. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define MOST_LIBRARY (16u << 20)
#define MOST_TITLE 255

struct song { const char *title, *location, *kind, *type, *artist, *album;   /* the last two may be NULL */
              uint32_t bytes, ms, stamp; uint64_t id; };
struct out { uint8_t *p; size_t n, room; int failed; };

static void put(struct out *o, const void *from, size_t n)
{
    if (o->failed || n > MOST_LIBRARY || o->n + n > MOST_LIBRARY) { o->failed = 1; return; }
    if (o->n + n > o->room) {
        size_t room = (o->n + n) * 2;
        uint8_t *p = realloc(o->p, room);
        if (!p) { o->failed = 1; return; }
        o->p = p, o->room = room;
    }
    if (from) memcpy(o->p + o->n, from, n); else memset(o->p + o->n, 0, n);
    o->n += n;
}
static void put32(struct out *o, uint32_t v) { put(o, (uint8_t[]){ v, v >> 8, v >> 16, v >> 24 }, 4); }
static void put64(struct out *o, uint64_t v) { put32(o, v), put32(o, v >> 32); }
static void set32(uint8_t *at, uint32_t v) { at[0] = v, at[1] = v >> 8, at[2] = v >> 16, at[3] = v >> 24; }
static void set64(uint8_t *at, uint64_t v) { set32(at, v), set32(at + 4, v >> 32); }
static uint32_t get32(const uint8_t *at) { return at[0] | at[1] << 8 | at[2] << 16 | (uint32_t)at[3] << 24; }

/* A chunk: begin returns where it is, pad fills its header, end writes its length. */
static size_t begin(struct out *o, const char *tag, uint32_t header)
{
    size_t at = o->n;
    put(o, tag, 4), put32(o, header), put32(o, 0);
    return at;
}
static void pad(struct out *o, size_t at, uint32_t header) { put(o, NULL, at + header - o->n); }
static void end(struct out *o, size_t at) { if (!o->failed) set32(o->p + at + 8, o->n - at); }

/* A string, in UTF-16 from UTF-8; what isn't that becomes U+FFFD. */
static void string(struct out *o, uint32_t type, const char *text)
{
    size_t at = begin(o, "mhod", 24), start;
    put32(o, type), put64(o, 0), put32(o, 1), put32(o, 0), put32(o, 1), put32(o, 0);
    start = o->n;
    for (const uint8_t *s = (const uint8_t *)text; *s && o->n - start < 2 * MOST_TITLE;) {
        uint32_t c = *s++;
        int more = c < 0x80 ? 0 : c >= 0xc2 && c < 0xe0 ? 1 : c >= 0xe0 && c < 0xf0 ? 2 : c >= 0xf0 && c < 0xf5 ? 3 : -1;
        if (more > 0) c &= 0x3f >> more;
        for (; more > 0 && (*s & 0xc0) == 0x80; more--) c = c << 6 | (*s++ & 0x3f);
        if (more || (c >= 0xd800 && c < 0xe000) || c > 0x10ffff) c = 0xfffd;
        if (c > 0xffff) {
            c -= 0x10000;
            put(o, (uint8_t[]){ c >> 10, 0xd8 | c >> 18, c, 0xdc | (c >> 8 & 3) }, 4);
        } else {
            put(o, (uint8_t[]){ c, c >> 8 }, 2);
        }
    }
    if (!o->failed) set32(o->p + start - 12, o->n - start);
    end(o, at);
}

static void track(struct out *o, const struct song *s, uint32_t number)
{
    uint8_t h[0x184] = "mhit";
    size_t at = o->n;
    set32(h + 4, sizeof(h)), set32(h + 0x0c, 3 + !!s->artist + !!s->album), set32(h + 0x10, number), set32(h + 0x14, 1);
    for (int i = 0; i < 4; i++) h[0x1b - i] = s->type[i];
    h[0x1d] = !strcmp(s->type, "MP3 ");
    set32(h + 0x20, s->stamp), set32(h + 0x24, s->bytes), set32(h + 0x28, s->ms), set32(h + 0x3c, 44100u << 16);
    set32(h + 0x68, s->stamp), set64(h + 0x70, s->id), set64(h + 0xa8, s->id), set32(h + 0xd0, 1);
    put(o, h, sizeof(h));
    string(o, 1, s->title), string(o, 2, s->location);
    if (s->album) string(o, 3, s->album);
    if (s->artist) string(o, 4, s->artist);
    string(o, 6, s->kind);
    end(o, at);
}

/* Puts the tracks of OLD into O, each as it is, and says how many; -1 if it isn't a library that can be read. */
static int tracks_of(const uint8_t *old, size_t size, struct out *o)
{
    if (size < 24 || memcmp(old, "mhbd", 4) || get32(old + 8) != size) return -1;
    for (size_t at = get32(old + 4); at <= size && size - at >= 16;) {
        uint32_t header = get32(old + at + 4), total = get32(old + at + 8);
        if (memcmp(old + at, "mhsd", 4) || header < 16 || total < header || total > size - at) return -1;
        if (get32(old + at + 12) == 1) {
            size_t stop = at + total, t = at + header;
            uint32_t count;
            if (stop - t < 12 || memcmp(old + t, "mhlt", 4) || get32(old + t + 4) > stop - t) return -1;
            count = get32(old + t + 8), t += get32(old + t + 4);
            for (uint32_t i = 0; i < count; i++) {
                if (stop - t < 20 || memcmp(old + t, "mhit", 4) || (total = get32(old + t + 8)) < 20 || total > stop - t) return -1;
                put(o, old + t, total), t += total;
            }
            return count;
        }
        at += total;
    }
    return -1;
}

static void playlist(struct out *o, uint32_t type, const struct out *tracks, uint32_t count, const struct song *s)
{
    static const uint32_t COLUMNS[45] = {   /* of iTunes' main playlist: libgpod's mk_long_mhod_id_playlist */
        100, 0, 0, 0, 0, 0, 0, 0x010084, 5, 9, 3, 0x120001, 0, 0, 0, 0xc80002, 0, 0, 0, 0x3c000d, 0, 0, 0, 0x7d0004, 0, 0, 0,
        0x7d0003, 0, 0, 0, 0x640008, 0, 0, 0, 0x640017, 1, 0, 0, 0x500014, 1, 0, 0, 0x7d0015, 1 };
    size_t set = begin(o, "mhsd", 96), list, columns, t = 0;
    put32(o, type), pad(o, set, 96);
    put(o, "mhlp", 4), put32(o, 92), put32(o, 1), put(o, NULL, 80);
    list = begin(o, "mhyp", 108);
    put32(o, 2), put32(o, count), put32(o, 1), put32(o, s->stamp), put64(o, s->id ^ 1), put32(o, 0), put32(o, 1);
    pad(o, list, 108);
    string(o, 1, "iPhone");
    columns = begin(o, "mhod", 24);
    for (int i = 0; i < 45; i++) put32(o, COLUMNS[i]);
    put(o, NULL, 114 * 4), end(o, columns);
    for (uint32_t i = 0; i < count && !tracks->failed; i++, t += get32(tracks->p + t + 8)) {
        size_t item = begin(o, "mhip", 76), order;
        put32(o, 1), put64(o, 0), put32(o, get32(tracks->p + t + 16)), put32(o, s->stamp), pad(o, item, 76);
        order = begin(o, "mhod", 24);
        put32(o, 100), put64(o, 0), put32(o, i), put(o, NULL, 16), end(o, order), end(o, item);
    }
    end(o, list), end(o, set);
}

/* The library OLD (SIZE 0: none yet) with S as its last track, for the caller to free; NULL if OLD can't be read, for it is
 * never replaced then, or if there is no memory. */
static uint8_t *with_song(const uint8_t *old, size_t size, const struct song *s, size_t *length)
{
    struct out tracks = { 0 }, o = { 0 };
    int count = size ? tracks_of(old, size, &tracks) : 0;
    uint32_t last = 99;
    size_t all, set;
    if (count < 0) { free(tracks.p); return NULL; }
    for (size_t t = 0, i = 0; i < (size_t)count && !tracks.failed; i++, t += get32(tracks.p + t + 8)) {
        if (get32(tracks.p + t + 16) > last) last = get32(tracks.p + t + 16);
    }
    track(&tracks, s, last + 1), count++;
    all = begin(&o, "mhbd", 0xf4);
    put32(&o, 1), put32(&o, 0x19), put32(&o, 3), put64(&o, s->id ^ 2), put32(&o, 1), put64(&o, s->id ^ 2), put32(&o, 0);
    put(&o, NULL, 0x46 - 0x30), put(&o, "en", 2), put64(&o, s->id ^ 2), pad(&o, all, 0xf4);
    set = begin(&o, "mhsd", 96), put32(&o, 1), pad(&o, set, 96);
    put(&o, "mhlt", 4), put32(&o, 92), put32(&o, count), put(&o, NULL, 80);
    put(&o, tracks.p, tracks.n), end(&o, set);
    playlist(&o, 3, &tracks, count, s), playlist(&o, 2, &tracks, count, s);
    end(&o, all);
    if (o.failed || tracks.failed) free(o.p), o.p = NULL;
    free(tracks.p);
    *length = o.n;
    return o.p;
}
