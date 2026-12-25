/* A volume at /test that gets larger while files are written to it (tests/grow.py cuts the power meanwhile). It says after each step how far it is, on the volume. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

int main(void)
{
    static char b[300000];
    static const unsigned mib[] = {140, 200, 256, 300, 700, 880};
    char name[64];
    const int dir = open("/test", O_RDONLY);
    for (unsigned i = 0, n = 0; i < sizeof mib / sizeof *mib; i++) {
        for (int k = 0; k < 3; k++, n++) {
            sprintf(name, "/test/f%u", n), memset(b, 'a' + (int)(n % 26), sizeof b);
            const int f = open(name, O_WRONLY | O_CREAT, 0644);
            if (f < 0 || write(f, b, sizeof b) != sizeof b || (k && fsync(f)) || close(f)) return printf("larger: %s: errno %d\n", name, errno), 1;
        }
        unsigned long long to = mib[i] * 256ull;
        if (ioctl(dir, 0x40086610, &to)) return printf("larger: %u MiB: errno %d\n", mib[i], errno), 1;
        sprintf(name, "/test/size-%u", mib[i]);
        const int f = open(name, O_WRONLY | O_CREAT, 0644);
        if (f < 0 || fsync(f) || close(f) || fsync(dir)) return 1;
    }
    puts("larger: done");
    return 0;
}
