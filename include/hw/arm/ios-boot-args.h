/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_ARM_IOS_BOOT_ARGS_H
#define HW_ARM_IOS_BOOT_ARGS_H

#include "qemu/bswap.h"

/* ARM32 iBoot boot_args: video.v_display at +0x18; command line at +0x38,
 * 256 bytes. The line and its end in the staged RAM handoff; NULL if invalid. */
static inline char *ios_boot_args_line(uint8_t *image, size_t length,
                                       uint32_t load, uint32_t arguments, char **end)
{
    uint64_t offset = (uint64_t)arguments - load;
    char *line = (char *)image + offset + 0x38;

    if (arguments < load || offset + 0x38 + 256 > length) {
        return NULL;
    }
    *end = memchr(line, 0, 256);
    return *end ? line : NULL;
}

/* Add an argument to the staged RAM handoff; false if it doesn't fit. */
static inline bool ios_boot_args_add(uint8_t *image, size_t length,
                                     uint32_t load, uint32_t arguments, const char *argument)
{
    char *end, *line = ios_boot_args_line(image, length, load, arguments, &end);

    if (!line || end - line + strlen(argument) + 2 > 256) {
        return false;
    }
    *end++ = ' ';
    memcpy(end, argument, strlen(argument) + 1);
    return true;
}

/* Quiet the staged RAM handoff, never the source image. */
static inline bool ios_boot_args_quiet(uint8_t *image, size_t length,
                                       uint32_t load, uint32_t arguments)
{
    char *end, *line = ios_boot_args_line(image, length, load, arguments, &end);
    bool single_user = false;

    if (!line) {
        return false;
    }
    for (char *p = line; p < end;) {
        char *start;
        while (p < end && g_ascii_isspace(*p)) {
            p++;
        }
        start = p;
        while (p < end && !g_ascii_isspace(*p)) {
            p++;
        }
        if (p - start == 2 && !memcmp(start, "-v", 2)) {
            memset(start, ' ', 2);
        } else if (p - start == 2 && !memcmp(start, "-s", 2)) {
            single_user = true;
        }
    }
    if (!single_user) {
        /* A bundle built with -v also carries TEXT_MODE here. Removing only
         * the token leaves XNU's framebuffer console/caret active. Supply
         * GRAPHICS_MODE as iBoot does for a normal graphical boot. */
        stl_le_p(line - 0x38 + 0x18, 1);
    }
    return true;
}
#endif
