/* A photo for iPhone OS 1.x, whose Camera Roll shows the DCF groups in DCIM: IMG_NNNN.JPG and its thumbnail IMG_NNNN.THM, a
 * JPEG of 75 by 75. Both are moved there under the next free number. Included by itphoto1x.c and by its test. */
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* The highest NNNN of an IMG_NNNN.* in FOLDER, 0 if there is none, or -errno. */
static int last_photo(const char *folder)
{
    int last = 0;
    DIR *dir = opendir(folder);
    if (!dir) return -errno;
    for (struct dirent *e; (e = readdir(dir));) {
        unsigned n, end = 0;
        if (sscanf(e->d_name, "IMG_%4u%n", &n, &end) == 1 && end == 8 && e->d_name[8] == '.' && (int)n > last) last = n;
    }
    closedir(dir);
    return last;
}

/* The thumbnail first: Photos reads the group when the JPG appears, and keeps a blank for one without its THM. The number, or
 * -errno. */
static int add_photo(const char *media, const char *jpeg, const char *thumbnail)
{
    char folder[PATH_MAX], to[PATH_MAX];
    int n;
    /* a new 1.0 has no Media yet */
    if (mkdir(media, 0755) && errno != EEXIST) return -errno;
    snprintf(folder, sizeof(folder), "%s/DCIM", media);
    if (mkdir(folder, 0755) && errno != EEXIST) return -errno;
    snprintf(folder, sizeof(folder), "%s/DCIM/100APPLE", media);
    if (mkdir(folder, 0755) && errno != EEXIST) return -errno;
    if ((n = last_photo(folder)) < 0) return n;
    if (++n > 9999) return -ENOSPC;
    snprintf(to, sizeof(to), "%s/IMG_%04d.THM", folder, n);
    if (rename(thumbnail, to)) return -errno;
    snprintf(to, sizeof(to), "%s/IMG_%04d.JPG", folder, n);
    return rename(jpeg, to) ? -errno : n;
}
