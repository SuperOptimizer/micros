/* What tests/crash.py has done to a volume while it writes down every write that reaches the disk: the steps in
   /test/steps, one a line, each finished (fsync or sync) before the number of the next goes into the block /test/mark. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef O_DIRECT
#define O_DIRECT 040000
#endif
static _Alignas(4096) unsigned char buf[1 << 20];
static void die(int step, const char *what)
{
    printf("crash: step %d: %s (errno %d)\n", step, what, errno);
    exit(1);
}
static void fill(uint32_t off, uint32_t n, uint32_t salt) /* tests/crash.py has the same */
{
    for (uint32_t i = 0; i < n; i++) buf[i] = (unsigned char)((off + i + salt) * 2654435761u >> 13);
}
static int all(int fd, uint32_t n) { return fd >= 0 && write(fd, buf, n) == (ssize_t)n && !fsync(fd) && !close(fd); }

int main(void)
{
    char line[400], a[200], b[200];
    unsigned x, y, z;
    int fat = 0;
    const char *const disk = access("/dev/nvme0n1p1", F_OK) ? "/dev/nvme0n1" : "/dev/nvme0n1p1";
    if (access("/test/steps", R_OK)) (void)!mkdir("/test", 0755), (void)!(mount(disk, "/test", "vfat", 0, "") && mount(disk, "/test", "exfat", 0, "")), fat = 1; /* (which nobody mounts unasked) */
    int step = 0, fd, mark = open("/test/mark", O_RDWR);
    FILE *f = fopen("/test/steps", "r");
    if (!f || mark < 0 || chdir("/test")) die(0, "nothing to do");
    int here = open(".", O_RDONLY);
    while (fgets(line, sizeof line, f)) {
        step++;
        char *name = strchr(line, ' '), *in = name ? strchr(name, '/') : NULL;
        /* every other one past the cache, as far as it is in whole blocks; and all that is written to files called b..., which the cache never sees */
        int ok = 0, past = step % 2 || (name && (in ? in : name)[1] == 'b') ? O_DIRECT : 0;
        if (sscanf(line, "replace %199s %u %u", a, &x, &y) == 3) /* the way to do it: whole or not at all */
            fill(0, x, y), ok = all(open("tmp", O_WRONLY | O_CREAT | O_TRUNC | past, 0644), x) && !rename("tmp", a) && !fsync(here);
        else if (sscanf(line, "rewrite %199s %u %u", a, &x, &y) == 3) /* the careless way: the blocks it had are free, but not before that is on the disk */
            fill(0, x, y), ok = all(open(a, O_WRONLY | O_TRUNC | past), x);
        else if (sscanf(line, "append %199s %u %u", a, &x, &y) == 3) {
            struct stat st;
            if ((fd = open(a, O_WRONLY | O_CREAT | O_APPEND | past, 0644)) >= 0 && !fstat(fd, &st)) fill((uint32_t)st.st_size, x, y), ok = all(fd, x);
        } else if (sscanf(line, "behind %199s %u %u %u", a, &x, &y, &z) == 4) { /* some by way of the cache, what follows past it: never the second without the first */
            struct stat st;
            fd = open(a, O_WRONLY | O_CREAT | O_APPEND, 0644);
            int direct = open(a, O_WRONLY | O_APPEND | O_DIRECT);
            if (fd >= 0 && direct >= 0 && !fstat(fd, &st)) {
                fill((uint32_t)st.st_size, x, z), ok = write(fd, buf, x) == x;
                fill((uint32_t)st.st_size + x, y, z), ok &= write(direct, buf, y) == y && !fsync(here) && !fsync(fd) && !close(fd) && !close(direct);
            }
        } else if (sscanf(line, "over %199s %u %u %u", a, &x, &y, &z) == 4)
            fill(x, y, z), ok = (fd = open(a, O_WRONLY | past | (step % 4 > 1 ? O_SYNC : 0))) >= 0 && lseek(fd, x, SEEK_SET) == x && (step % 4 > 1 ? write(fd, buf, y) == y && !close(fd) : all(fd, y));
        else if (sscanf(line, "punch %199s %u %u", a, &x, &y) == 3) /* FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE */
            ok = (fd = open(a, O_WRONLY)) >= 0 && !syscall(285, (long)fd, 3l, (long)x, (long)y) && !fsync(fd) && !close(fd);
        else if (sscanf(line, "cut %199s %u", a, &x) == 2)
            ok = (fd = open(a, O_WRONLY)) >= 0 && !ftruncate(fd, x) && !fsync(fd) && !close(fd);
        else if (sscanf(line, "unlink %199s", a) == 1)
            ok = !unlink(a) && !fsync(here);
        else if (sscanf(line, "mkdir %199s", a) == 1)
            ok = !mkdir(a, 0755) && !fsync(here);
        else if (sscanf(line, "rmdir %199s", a) == 1)
            ok = !rmdir(a) && !fsync(here);
        else if (sscanf(line, "rename %199s %199s", a, b) == 2)
            ok = !rename(a, b) && !fsync(here);
        else if (sscanf(line, "link %199s %199s", a, b) == 2)
            ok = !link(a, b) && !fsync(here);
        else if (sscanf(line, "mark %199s %u %u", a, &x, &y) == 3) /* an attribute with a name, or it is gone */
            fill(0, x, y), ok = (fd = open(a, O_RDONLY)) >= 0 && (x ? !syscall(190, (long)fd, "user.mark", buf, (long)x, 0l) : !syscall(199, (long)fd, "user.mark") || errno == ENODATA) && !fsync(fd) && !close(fd);
        else if (sscanf(line, "many %199s %u %u %u", a, &x, &y, &z) == 4) { /* files that nobody waits for one by one */
            ok = 1;
            for (unsigned i = 0; i < x; i++) {
                sprintf(b, "%s%u", a, i), fill(0, y, z + i);
                ok &= (fd = open(b, O_WRONLY | O_CREAT | O_EXCL, 0644)) >= 0 && write(fd, buf, y) == y && !close(fd);
            }
            sync();
        } else if (sscanf(line, "few %199s %u", a, &x) == 2) { /* and gone again */
            ok = 1;
            for (unsigned i = 0; i < x; i++) sprintf(b, "%s%u", a, i), ok &= !unlink(b);
            sync();
        }
        if (!ok) die(step, line);
        memset(buf, 0, 4096), memcpy(buf, "MARK OF A STEP: ", 16), memcpy(buf + 16, &step, 4);
        if (pwrite(mark, buf, 4096, 0) != 4096 || fsync(mark)) die(step, "the mark");
    }
    if (fat && (close(mark), close(here), fclose(f), chdir("/") || umount("/test"))) die(step, "umount");
    printf("crash: %d steps done\n", step);
    return 0;
}
