/* iPhone OS 3.x's bsd_init starts the memory status thread before domaininit has made the lock its first event takes,
 * so a busy host panics the kernel ("kernel abort type 4"). The sixteen calls are 7B500's (c023ce84): the first must
 * come last, and every one must still reach its own function from where it now is.
 *
 * SLICE include/hw/arm/ios-kernel.h define IOS_JETSAM_CALLS
 * SLICE include/hw/arm/ios-kernel.h fn ios_thumb_bl ios_put_thumb_bl ios_jetsam_after_domains
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
static uint16_t lduw_le_p(const void *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static void stw_le_p(void *p, uint16_t v) { memcpy(p, &v, 2); }
static int32_t sextract32(uint32_t v, int start, int length)
{
    return (int32_t)(v << (32 - length - start)) >> (32 - length);
}
#include "slice.h"

static const uint16_t calls[32] = {
    0xf000, 0xfd0e, 0xf000, 0xf9bc, 0xf71d, 0xf9d0, 0xf737, 0xfeba, 0xf737, 0xf89c, 0xf73a, 0xffee, 0xf000, 0xfff0,
    0xf000, 0xffda, 0xf000, 0xfde0, 0xf000, 0xf98c, 0xf715, 0xffac, 0xf000, 0xfd22, 0xf668, 0xf9b4, 0xf7ff, 0xfa3e,
    0xf000, 0xff14, 0xf000, 0xfe90};
/* As capstone reads them at c023ce84: the same functions, d8a4 last. */
static const uint16_t ordered[32] = {
    0xf000, 0xf9be, 0xf71d, 0xf9d2, 0xf737, 0xfebc, 0xf737, 0xf89e, 0xf73a, 0xfff0, 0xf000, 0xfff2, 0xf000, 0xffdc,
    0xf000, 0xfde2, 0xf000, 0xf98e, 0xf715, 0xffae, 0xf000, 0xfd24, 0xf668, 0xf9b6, 0xf7ff, 0xfa40, 0xf000, 0xff16,
    0xf000, 0xfe92, 0xf000, 0xfcf0};
static const uint16_t jetsam[26] = {
    0xb590, 0xaf01, 0xf5db, 0xfec4, 0x4c0b, 0x6020, 0xf5db, 0xfedc, 0x4b0a, 0x4601, 0x6018, 0x480a, 0xf5db,
    0xfec6, 0x4b09, 0x6821, 0x6018, 0xf620, 0xfbb3, 0x4b08, 0x4908, 0x6018, 0x4808, 0x6800, 0xf5e4, 0xfb8a};

int main(void)
{
    static uint8_t image[0x1000];
    const size_t at = 0x102, function = at + 0xa20;

    memcpy(image + at, calls, sizeof(calls));
    assert(ios_jetsam_after_domains(image, sizeof(image)) == -1);   /* sixteen calls, none of them this one */
    memcpy(image + function, jetsam, sizeof(jetsam));
    assert(ios_jetsam_after_domains(image, sizeof(image)) == (ssize_t)at);
    assert(!memcmp(image + at, ordered, sizeof(ordered)));
    assert(ios_jetsam_after_domains(image, sizeof(image)) == -1);   /* a restart in the same RAM */
    puts("ok");
}
