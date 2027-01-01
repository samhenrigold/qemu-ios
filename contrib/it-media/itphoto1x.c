/* itphoto1x JPG THM: adds a photo to the Camera Roll of iPhone OS 1.x (itphoto1x.h). The page sends it there, and both files. */
#include "itphoto1x.h"

int main(int argc, char **argv)
{
    /* the user is root until 1.1.2, mobile after */
    int mobile = !access("/var/mobile/Media", F_OK), n;
    if (argc != 3) return 2;
    if (mobile && (chown(argv[1], 501, 501) || chown(argv[2], 501, 501))) return 1;
    n = add_photo(mobile ? "/var/mobile/Media" : "/var/root/Media", argv[1], argv[2]);
    if (n < 0) {
        printf("itphoto1x: %s\n", strerror(-n));
        return 1;
    }
    printf("IMG_%04d.JPG\n", n);
    return 0;
}
