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
    assert(add_photo(".", "a", "b") == -ENOENT || !access("DCIM/100APPLE/IMG_0001.JPG", F_OK));   /* made where there was no folder */
    assert(!access("DCIM/100APPLE/IMG_0001.THM", F_OK) && access("a", F_OK) && access("b", F_OK));
    file("DCIM/100APPLE/IMG_0041.PNG"); file("DCIM/100APPLE/IMG_00991.JPG"); file("DCIM/100APPLE/IMG_x.JPG");
    file("a"); file("b");
    assert(add_photo(".", "a", "b") == 42 && !access("DCIM/100APPLE/IMG_0042.JPG", F_OK));
    file("DCIM/100APPLE/IMG_9999.JPG"); file("a"); file("b");
    assert(add_photo(".", "a", "b") == -ENOSPC && !access("a", F_OK) && !access("b", F_OK));
    snprintf(clean, sizeof(clean), "rm -rf '%s'", dir);
    return system(clean);
}
