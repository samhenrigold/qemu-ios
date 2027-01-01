/* iPhone OS 1.0's song library: each song added is last, the others stay as they were, every length in it is right, and a
 * damaged one is refused and not replaced. */
#include "../../contrib/it-media/itsong1x.h"
#include <assert.h>

/* The chunks from AT to STOP fill it exactly; how many mhit and mhip there are. */
static void walk(const uint8_t *p, size_t at, size_t stop, int *songs, int *items)
{   /* and a track says how many strings it has */
    while (at < stop) {
        uint32_t header = get32(p + at + 4), total = get32(p + at + 8);
        int list = !memcmp(p + at, "mhlt", 4) || !memcmp(p + at, "mhlp", 4);
        assert(!memcmp(p + at, "mh", 2) && header >= 12 && at + header <= stop);
        *songs += !memcmp(p + at, "mhit", 4), *items += !memcmp(p + at, "mhip", 4);
        if (list) { at += header; continue; }
        assert(total >= header && at + total <= stop);
        if (!memcmp(p + at, "mhit", 4)) {
            uint32_t strings = 0;
            for (size_t m = at + header; m < at + total; m += get32(p + m + 8)) strings++;
            assert(strings == get32(p + at + 0x0c));
        }
        if (memcmp(p + at, "mhod", 4)) walk(p, at + header, at + total, songs, items);
        at += total;
    }
    assert(at == stop);
}
static int has(const uint8_t *p, size_t n, const void *what, size_t size)
{
    int found = 0;
    for (size_t i = 0; i + size <= n; i++) found += !memcmp(p + i, what, size);
    return found;
}

int main(void)
{
    struct song s = { "A\xc3\xa9\xf0\x9f\x8e\xb5\xff", ":iTunes_Control:Music:F00:LT1.mp3", "MPEG audio file", "MP3 ", "Artist", NULL, 1000, 2000, 3, 0x1122334455667788 };
    size_t one, two, n;
    uint8_t *first = with_song(NULL, 0, &s, &one), *second, *none;
    int songs = 0, items = 0;
    assert(first);
    walk(first, 0, one, &songs, &items);
    assert(songs == 1 && items == 2);   /* in the list, and in both playlists */
    assert(has(first, one, "A\0\xe9\0\x3c\xd8\xb5\xdf\xfd\xff", 10) == 1);

    s.album = "Album", s.title = "B", s.location = ":iTunes_Control:Music:F00:LT2.mp3", s.id = 9;
    second = with_song(first, one, &s, &two), songs = items = 0;
    assert(second);
    walk(second, 0, two, &songs, &items);
    assert(songs == 2 && items == 4);
    size_t old = 0xf4 + 96 + 92, total = get32(first + old + 8);
    assert(!memcmp(first + old, second + old, total));
    assert(get32(first + old + 16) == 100 && get32(second + old + total + 16) == 101);

    for (size_t cut = 1; cut < one; cut++) {
        uint8_t *part = malloc(cut);
        memcpy(part, first, cut);
        assert(!with_song(part, cut, &s, &n));
        if (cut > 24) {
            set32(part + 8, cut), none = with_song(part, cut, &s, &n);   /* a right length on a library that ends early */
            assert(!none || cut >= old + total), free(none);
        }
        free(part);
    }
    free(first), free(second);
    return 0;
}
