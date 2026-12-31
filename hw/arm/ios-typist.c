/*
 * The Mac's keys on a guest that takes no USB keyboard: taps on iOS's own on-screen keyboard.
 *
 * The focused text field lives in the app in front, so an agent in SpringBoard can't insert into it; taps go to
 * whoever is in front, with no guest code. Which keyboard is up is read off the screen, so that nothing is tapped
 * where there is none, and so is whether the letters show. We know its shift only while the guest doesn't capitalize by itself
 * (Settings > General > Keyboard).
 * shortcut: the upright 320x480 light keyboards alone; a phone number's, a sideways one and an alert's dark one get
 * nothing. Read their keys the same way if someone asks.
 */
#include "qemu/osdep.h"
#include "hw/arm/ios-typist.h"
#include "qapi/qapi-types-ui.h"
#include "ui/console.h"
#include "ui/surface.h"
#include "trace.h"

#define TAP_DOWN_MS 90      /* long enough for a busy guest to see, short enough not to read as a long press */
#define TAP_GAP_MS 140      /* UIKit finishes each keystroke */
#define PATIENCE 5          /* gaps to wait for the screen to show what was tapped, or a keyboard */
#define REST_MS 600         /* with nothing more to type, back to the letters: the next field starts on them */

enum { IDLE, DOWN, GAP, REST };
enum { LETTERS = 1, NUMBERS = 2, SYMBOLS = 4 };
enum { PLAIN = 1, ADDRESS = 2, MAIL = 4 };      /* a web address's keyboard, and a mail address's */

/* Key centers, 1.0 to 4.2 alike. */
#define ROW1_Y 296
#define ROW2_Y 350
#define ROW3_Y 404
#define ROW4_Y 458
#define SHIFT_X 24          /* on the other pages, the key that swaps those two */
#define PAGE_X 30           /* ".?123", or "ABC" */

static const struct {
    const char *keys;
    int boards, pages, x, pitch, y;
} rows[] = {
    { " ", PLAIN, LETTERS, 160, 0, ROW4_Y },
    { " @.", MAIL, LETTERS | NUMBERS | SYMBOLS, 107, 54, ROW4_Y },
    { "./", ADDRESS, LETTERS | NUMBERS | SYMBOLS, 107, 53, ROW4_Y },
    { "\n", PLAIN, LETTERS, 285, 0, ROW4_Y },
    { "\n", MAIL | ADDRESS, LETTERS | NUMBERS | SYMBOLS, 285, 0, ROW4_Y },
    { "\b", PLAIN | MAIL | ADDRESS, LETTERS | NUMBERS | SYMBOLS, 298, 0, ROW3_Y },
    { "qwertyuiop", PLAIN | MAIL | ADDRESS, LETTERS, 15, 32, ROW1_Y },
    { "asdfghjkl", PLAIN | MAIL | ADDRESS, LETTERS, 31, 32, ROW2_Y },
    { "zxcvbnm", PLAIN | MAIL | ADDRESS, LETTERS, 63, 32, ROW3_Y },
    { "1234567890", PLAIN | MAIL, NUMBERS, 15, 32, ROW1_Y },
    { "1234567890", ADDRESS, NUMBERS | SYMBOLS, 15, 32, ROW1_Y },
    { "-/:;()$&@\"", PLAIN, NUMBERS, 15, 32, ROW2_Y },
    { ".,?!'", PLAIN, NUMBERS | SYMBOLS, 70, 45, ROW3_Y },
    { "[]{}#%^*+=", PLAIN, SYMBOLS, 15, 32, ROW1_Y },
    { "_\\|~<>", PLAIN, SYMBOLS, 15, 32, ROW2_Y },
    { "$!~&=#", MAIL, NUMBERS | SYMBOLS, 40, 48, ROW2_Y },
    { "._-+", MAIL, NUMBERS | SYMBOLS, 78, 54, ROW3_Y },
    { "`|{}?%^*/'", MAIL, SYMBOLS, 15, 32, ROW1_Y },
    { "@&%?,=", ADDRESS, NUMBERS, 40, 48, ROW2_Y },
    { "_:-+", ADDRESS, NUMBERS, 78, 54, ROW3_Y },
    { "*$#!'^", ADDRESS, SYMBOLS, 40, 48, ROW2_Y },
    { "~;()", ADDRESS, SYMBOLS, 78, 54, ROW3_Y },
};

uint16_t ios_typist_char(int q, bool shift)
{
    switch (q) {
    case Q_KEY_CODE_A: return shift ? 'A' : 'a';
    case Q_KEY_CODE_B: return shift ? 'B' : 'b';
    case Q_KEY_CODE_C: return shift ? 'C' : 'c';
    case Q_KEY_CODE_D: return shift ? 'D' : 'd';
    case Q_KEY_CODE_E: return shift ? 'E' : 'e';
    case Q_KEY_CODE_F: return shift ? 'F' : 'f';
    case Q_KEY_CODE_G: return shift ? 'G' : 'g';
    case Q_KEY_CODE_H: return shift ? 'H' : 'h';
    case Q_KEY_CODE_I: return shift ? 'I' : 'i';
    case Q_KEY_CODE_J: return shift ? 'J' : 'j';
    case Q_KEY_CODE_K: return shift ? 'K' : 'k';
    case Q_KEY_CODE_L: return shift ? 'L' : 'l';
    case Q_KEY_CODE_M: return shift ? 'M' : 'm';
    case Q_KEY_CODE_N: return shift ? 'N' : 'n';
    case Q_KEY_CODE_O: return shift ? 'O' : 'o';
    case Q_KEY_CODE_P: return shift ? 'P' : 'p';
    case Q_KEY_CODE_Q: return shift ? 'Q' : 'q';
    case Q_KEY_CODE_R: return shift ? 'R' : 'r';
    case Q_KEY_CODE_S: return shift ? 'S' : 's';
    case Q_KEY_CODE_T: return shift ? 'T' : 't';
    case Q_KEY_CODE_U: return shift ? 'U' : 'u';
    case Q_KEY_CODE_V: return shift ? 'V' : 'v';
    case Q_KEY_CODE_W: return shift ? 'W' : 'w';
    case Q_KEY_CODE_X: return shift ? 'X' : 'x';
    case Q_KEY_CODE_Y: return shift ? 'Y' : 'y';
    case Q_KEY_CODE_Z: return shift ? 'Z' : 'z';
    case Q_KEY_CODE_1: return shift ? '!' : '1';
    case Q_KEY_CODE_2: return shift ? '@' : '2';
    case Q_KEY_CODE_3: return shift ? '#' : '3';
    case Q_KEY_CODE_4: return shift ? '$' : '4';
    case Q_KEY_CODE_5: return shift ? '%' : '5';
    case Q_KEY_CODE_6: return shift ? '^' : '6';
    case Q_KEY_CODE_7: return shift ? '&' : '7';
    case Q_KEY_CODE_8: return shift ? '*' : '8';
    case Q_KEY_CODE_9: return shift ? '(' : '9';
    case Q_KEY_CODE_0: return shift ? ')' : '0';
    case Q_KEY_CODE_MINUS: return shift ? '_' : '-';
    case Q_KEY_CODE_EQUAL: return shift ? '+' : '=';
    case Q_KEY_CODE_BRACKET_LEFT:  return shift ? '{' : '[';
    case Q_KEY_CODE_BRACKET_RIGHT: return shift ? '}' : ']';
    case Q_KEY_CODE_BACKSLASH: return shift ? '|' : '\\';
    case Q_KEY_CODE_SEMICOLON: return shift ? ':' : ';';
    case Q_KEY_CODE_APOSTROPHE: return shift ? '"' : '\'';
    case Q_KEY_CODE_GRAVE_ACCENT: return shift ? '~' : '`';
    case Q_KEY_CODE_COMMA: return shift ? '<' : ',';
    case Q_KEY_CODE_DOT: return shift ? '>' : '.';
    case Q_KEY_CODE_SLASH: return shift ? '?' : '/';
    case Q_KEY_CODE_SPC: return ' ';
    case Q_KEY_CODE_RET: return '\n';
    case Q_KEY_CODE_BACKSPACE: return 0x08;
    case Q_KEY_CODE_TAB: return '\t';
    default: return 0;
    }
}

/* The darkest of a few of the screen's pixels: 0 to 255. */
static int typist_darkest(DisplaySurface *screen, int x, int y, int w, int h)
{
    int darkest = 255;

    for (int j = y; j < y + h; j++) {
        const uint32_t *line = (void *)((uint8_t *)surface_data(screen) + j * surface_stride(screen));

        for (int i = x; i < x + w; i++) {
            darkest = MIN(darkest, ((line[i] >> 16 & 255) + 2 * (line[i] >> 8 & 255) + (line[i] & 255)) / 4);
        }
    }
    return darkest;
}

/* Which keyboard is up, by the gaps between the keys of its first and last rows; 0 for none. */
static int typist_look(bool *letters)
{
    QemuConsole *con = qemu_console_lookup_by_index(0);
    DisplaySurface *screen;
    int key, gap;
    bool first, second;

    graphic_hw_update(con);
    screen = qemu_console_surface(con);
    if (!screen || surface_width(screen) != 320 || surface_height(screen) != 480 ||
        surface_bits_per_pixel(screen) != 32) {
        return 0;
    }
    key = typist_darkest(screen, 90, 442, 30, 6);           /* the space bar, or a key in its place */
    gap = key * 3 / 4;                                      /* whatever the backlight makes of them */
    if (key < 60 || typist_darkest(screen, 77, 442, 7, 6) > gap || typist_darkest(screen, 236, 442, 8, 6) > gap) {
        return 0;
    }
    for (int x = 15; x < 320; x += 4 * 32) {
        if (typist_darkest(screen, x - 5, 279, 10, 4) <= gap || typist_darkest(screen, x + 13, 279, 6, 4) > gap) {
            return 0;
        }
    }
    *letters = typist_darkest(screen, 76, 388, 7, 5) <= gap;    /* between Z and X; another page has a key there */
    first = typist_darkest(screen, 130, 442, 8, 6) <= gap;
    second = typist_darkest(screen, 183, 442, 8, 6) <= gap;
    if (first != second) {
        return 0;
    }
    /* "space" in gray, or a black dot */
    return !first ? PLAIN : typist_darkest(screen, 90, 448, 34, 20) < key / 4 ? ADDRESS : MAIL;
}

static void typist_push(IosTypist *t, int x, int y)
{
    t->tap[t->taps++] = (IosTap){ x, y };
}

static void typist_turn_to(IosTypist *t, int page)
{
    if (page != t->page && (page == LETTERS || t->page == LETTERS)) {
        typist_push(t, PAGE_X, ROW4_Y);
        t->page = page == LETTERS ? LETTERS : NUMBERS;
    }
    if (page != t->page) {
        typist_push(t, SHIFT_X, ROW3_Y);
        t->page = page;
    }
}

/* The taps that type `ch`: none for a character the keyboard doesn't have. */
static void typist_expand(IosTypist *t, uint16_t ch)
{
    bool shift = ch >= 'A' && ch <= 'Z';
    int found = -1;
    const char *key = NULL;

    for (int i = 0; i < ARRAY_SIZE(rows); i++) {
        const char *k = rows[i].boards & t->board ? strchr(rows[i].keys, shift ? ch - 'A' + 'a' : ch) : NULL;

        /* the page that shows, before another */
        if (k && (found < 0 || (!(rows[found].pages & t->page) && rows[i].pages & t->page))) {
            found = i;
            key = k;
        }
    }
    if (found < 0) {
        return;
    }
    if (!(rows[found].pages & t->page)) {
        typist_turn_to(t, rows[found].pages & -rows[found].pages);
    }
    if (shift) {        /* one-shot: it lets itself go after the letter */
        typist_push(t, SHIFT_X, ROW3_Y);
    }
    typist_push(t, rows[found].x + rows[found].pitch * (key - rows[found].keys), rows[found].y);
    if (ch == '\'') {   /* most versions turn back to the letters by themselves, some a moment later */
        t->page = LETTERS;
    }
}

static void typist_arm(IosTypist *t, int phase, int ms)
{
    t->phase = phase;
    timer_mod(t->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + (int64_t)ms * SCALE_MS);
}

static void typist_tick(void *opaque)
{
    IosTypist *t = opaque;

    if (t->phase == DOWN) {
        t->touch(t->opaque, t->tap[t->next].x, t->tap[t->next].y, false);
        t->next++;
        typist_arm(t, GAP, TAP_GAP_MS);
        return;
    }
    if (t->next == t->taps) {
        bool letters = true;

        t->next = t->taps = 0;
        t->board = typist_look(&letters);
        if ((!t->board || letters != (t->page == LETTERS)) && t->doubts++ < PATIENCE) {
            typist_arm(t, GAP, TAP_GAP_MS);
            return;
        }
        t->doubts = 0;
        if (letters != (t->page == LETTERS)) {      /* iOS turned the page by itself, or another field came up */
            t->page = letters ? LETTERS : NUMBERS;
        }
        if (!t->board) {
            t->head = t->tail;
        }
        while (!t->taps && t->head != t->tail) {
            typist_expand(t, t->pending[t->head]);
            t->head = (t->head + 1) % ARRAY_SIZE(t->pending);
        }
        if (!t->taps && t->page != LETTERS) {
            if (t->phase != REST) {
                typist_arm(t, REST, REST_MS);
                return;
            }
            typist_turn_to(t, LETTERS);
        }
        if (!t->taps) {
            t->phase = IDLE;
            return;
        }
    }
    if (t->next) {      /* a page being turned takes no taps */
        bool letters = true;

        if (typist_look(&letters) && letters != (t->page == LETTERS) && t->doubts++ < PATIENCE) {
            typist_arm(t, GAP, TAP_GAP_MS);
            return;
        }
        t->doubts = 0;
    }
    trace_ios_typist_tap(t->tap[t->next].x, t->tap[t->next].y);
    t->touch(t->opaque, t->tap[t->next].x, t->tap[t->next].y, true);
    typist_arm(t, DOWN, TAP_DOWN_MS);
}

void ios_typist_type(IosTypist *t, uint16_t ch)
{
    unsigned next = (t->tail + 1) % ARRAY_SIZE(t->pending);

    if (next == t->head) {
        return;     /* faster than the keyboard can be tapped */
    }
    t->pending[t->tail] = ch;
    t->tail = next;
    if (t->phase == IDLE || t->phase == REST) {
        typist_arm(t, GAP, 0);
    }
}

static IosTypist *typist;       /* the machine's */

/* Home or Lock is pressed: what is left would be tapped on whatever comes up, while the keyboard still shows. */
void ios_typist_stop(void)
{
    IosTypist *t = typist;

    if (!t || t->phase == IDLE) {
        return;
    }
    if (t->phase == DOWN) {
        t->touch(t->opaque, t->tap[t->next].x, t->tap[t->next].y, false);
    }
    timer_del(t->timer);
    t->head = t->tail;
    t->next = t->taps = t->doubts = 0;
    t->page = LETTERS;          /* what the next keyboard starts on */
    t->phase = IDLE;
}

void ios_typist_init(IosTypist *t, void (*touch)(void *opaque, int x, int y, bool down), void *opaque)
{
    t->touch = touch;
    t->opaque = opaque;
    t->page = LETTERS;
    t->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, typist_tick, t);
    typist = t;
}
