/* A photo for iPhone OS 1.x gets the next free number, with its thumbnail, and never another's place. */
#include "../../contrib/it-media/itphoto1x.h"
#include <assert.h>
#include <fcntl.h>

static void file(const char *name) { close(open(name, O_CREAT | O_WRONLY, 0644)); }

int main(void)
{
    char dir[] = "/tmp/photo1x.XXXXXX", clean[64];
    assert(mkdtemp(dir) && !chdir(dir));
    file("a"); file("b");
    assert(add_photo("Media", "a", "b") == 1 && access("a", F_OK) && access("b", F_OK));
    assert(!access("Media/DCIM/100APPLE/IMG_0001.JPG", F_OK) && !access("Media/DCIM/100APPLE/IMG_0001.THM", F_OK));
    file("Media/DCIM/100APPLE/IMG_0041.PNG"); file("Media/DCIM/100APPLE/IMG_00991.JPG"); file("Media/DCIM/100APPLE/IMG_x.JPG");
    file("a"); file("b");
    assert(add_photo("Media", "a", "b") == 42 && !access("Media/DCIM/100APPLE/IMG_0042.JPG", F_OK));
    file("Media/DCIM/100APPLE/IMG_9999.JPG"); file("a"); file("b");
    assert(add_photo("Media", "a", "b") == -ENOSPC && !access("a", F_OK) && !access("b", F_OK));
    snprintf(clean, sizeof(clean), "rm -rf '%s'", dir);
    return system(clean);
}
