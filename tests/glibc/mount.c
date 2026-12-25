/* Volumes that come and go: mount DEVICE, a disk with a volume that is at /again and that nobody will miss. It is unmounted (not
   while anybody uses it), read and written as a file, made anew by /bin/vol, cut into partitions, mounted at other places, and taken away in the
   middle of much writing, with others looking on. At the end it is at /again once more, with four files. Says "mount: ok". */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <unistd.h>

static int failed;
#define CHECK(x) \
    do { \
        errno = 0; \
        if (!(x)) printf("mount: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno), failed++; \
    } while (0)
#define FAILS(x, e) CHECK((x) == -1 && errno == (e))
static const char *dev;

static const char *program = "/bin/vol";
static int vol(const char *a, const char *b, const char *c, const char *d, int quiet) /* its status */
{
    int st;
    fflush(stdout);
    pid_t p = fork();
    if (!p) {
        int null = open("/dev/null", O_WRONLY);
        dup2(null, 1);
        if (quiet) dup2(null, 2);
        execl(program, "vol", a, b, c, d, (char *)0);
        _exit(99);
    }
    return waitpid(p, &st, 0) == p && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
static int says(const char *file, const char *what) /* is this in it? */
{
    static char b[16384];
    int fd = open(file, O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, b, sizeof b - 1);
    if (fd >= 0) close(fd);
    if (n < 0) return 0;
    b[n] = 0;
    return strstr(b, what) != 0;
}
static int put(const char *path, const void *p, size_t n)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    int ok = fd >= 0 && write(fd, p, n) == (ssize_t)n;
    if (fd >= 0) close(fd);
    return ok;
}
static int is(const char *path, const void *p, size_t n)
{
    char *b = malloc(n + 1);
    int fd = open(path, O_RDONLY);
    int ok = b && fd >= 0 && read(fd, b, n + 1) == (ssize_t)n && !memcmp(b, p, n);
    if (fd >= 0) close(fd);
    free(b);
    return ok;
}
static uint32_t seed = 1;
static uint32_t rnd(void) { return seed = seed * 1664525u + 1013904223u, seed >> 8; }

static void in_use(void)
{
    char here[256];
    int fd;
    struct stat st;
    CHECK(put("/again/f", "one", 3) && !mkdir("/again/d", 0755) && !link("/again/f", "/again/d/g"));
    CHECK((fd = open("/again/f", O_RDONLY)) >= 0);
    FAILS(umount("/again"), EBUSY);
    CHECK(!unlink("/again/f") && !unlink("/again/d/g")); /* open, and without a name */
    FAILS(umount("/again"), EBUSY);
    CHECK(read(fd, here, 9) == 3 && !close(fd));
    CHECK((fd = open("/again/d", O_RDONLY | O_DIRECTORY)) >= 0);
    FAILS(umount("/again"), EBUSY);
    CHECK(!close(fd) && !chdir("/again/d"));
    FAILS(umount("/again"), EBUSY);
    CHECK(!chdir(".."));
    FAILS(umount("."), EBUSY);
    CHECK(!chdir(".."));
    CHECK(getcwd(here, sizeof here) && !strcmp(here, "/"));
    FAILS(rmdir("/again"), EBUSY);
    FAILS(umount("/again/d"), EINVAL);
    FAILS(umount("/tmp"), EINVAL);
    FAILS(umount("/"), EINVAL);
    FAILS(umount("/nowhere"), ENOENT);
    CHECK(put("/again/f2", "two", 3));
    const int busy = open(dev, O_RDWR);
    CHECK(busy >= 0);
    FAILS(write(busy, "mfsvol1", 8), EBUSY); /* nobody writes to what is mounted */
    CHECK(!close(busy));
    FAILS(open(dev, O_RDONLY | O_EXCL), EBUSY);
    CHECK((fd = open(dev, O_RDONLY)) >= 0 && !close(fd));
    snprintf(here, sizeof here, "%s /again mfs rw", dev);
    CHECK(says("/proc/mounts", here) && says("/proc/self/mounts", here) && says("/proc/partitions", dev + 5));
    CHECK(!mount(dev, "/tmp", "mfs", 0, 0) && is("/tmp/f2", "two", 3) && !umount("/tmp") && is("/again/f2", "two", 3)); /* one volume at two places */
    CHECK(vol("make", dev, "again", "--force", 1) == 1);
    static char self[4 << 20];
    ssize_t n = -1;
    CHECK((fd = open(program, O_RDONLY)) >= 0 && (n = read(fd, self, sizeof self)) > 0 && !close(fd));
    CHECK(put("/again/vol", self, (size_t)n) && !chmod("/again/vol", 0755));
    program = "/again/vol"; /* a program is in memory once it runs: it can do this to the volume that it is from */
    CHECK(vol("unmount", "/again", 0, 0, 0) == 0);
    program = "/bin/vol";
    CHECK(!says("/proc/mounts", here));
    FAILS(stat("/again", &st), ENOENT);
    FAILS(umount("/again"), ENOENT);
}
static void raw(void)
{
    enum { SPAN = 300000 };
    static unsigned char a[SPAN], b[SPAN];
    uint64_t size = 0;
    int fd, ss = 0;
    struct stat st;
    CHECK(!stat(dev, &st) && S_ISBLK(st.st_mode) && st.st_rdev >> 8 == 259 && !st.st_size);
    CHECK((fd = open(dev, O_RDWR)) >= 0 && !ioctl(fd, 0x80081272, &size) && size == 96 << 20 && !ioctl(fd, 0x1268, &ss) && ss == 512);
    unsigned long seq = 0;
    CHECK(!ioctl(fd, 0x80081280, &seq) && seq); /* BLKGETDISKSEQ */
    CHECK(lseek(fd, 0, SEEK_END) == (off_t)size && read(fd, a, 1) == 0 && !lseek(fd, 0, SEEK_SET) && read(fd, a, 8) == 8 && !memcmp(a, "mfsvol1", 8));
    int only = open(dev, O_RDONLY | O_EXCL);
    CHECK(only >= 0);
    FAILS(open(dev, O_RDONLY | O_EXCL), EBUSY);
    FAILS(mount(dev, "/tmp", "mfs", 0, 0), EBUSY); /* somebody wants it for himself */
    CHECK(!close(only));
    off_t base = (off_t)size - SPAN;
    CHECK(pread(fd, a, SPAN, base) == SPAN);
    for (int i = 0; i < 200; i++) {
        size_t at = rnd() % SPAN, n = 1 + rnd() % (i % 4 ? 3000 : SPAN), k = n < SPAN - at ? n : SPAN - at;
        for (size_t j = 0; j < k; j++) a[at + j] = (unsigned char)rnd();
        if (pwrite(fd, a + at, k, base + (off_t)at) != (ssize_t)k) CHECK(!"written");
        at = rnd() % SPAN, n = 1 + rnd() % 5000;
        k = n < SPAN - at ? n : SPAN - at;
        if (pread(fd, b, n, base + (off_t)at) != (ssize_t)k || memcmp(a + at, b, k)) CHECK(!"read back");
    }
    CHECK(pread(fd, b, SPAN, base) == SPAN && !memcmp(a, b, SPAN) && !fsync(fd));
    FAILS(pwrite(fd, a, 1, (off_t)size), ENOSPC);
    CHECK(pwrite(fd, a, 100, (off_t)size - 10) == 10);
    void *volatile bad = (void *)8;
    FAILS(pread(fd, bad, 4096, 0), EFAULT);
    FAILS(ftruncate(fd, 0), EINVAL);
    CHECK(!close(fd));
}
static long blocks_of(const char *part) /* of 512 bytes; -1: there is no such file */
{
    int fd = open(part, O_RDONLY);
    long n = fd < 0 ? -1 : (long)(lseek(fd, 0, SEEK_END) / 512);
    if (fd >= 0) close(fd);
    return n;
}
static void others(void) /* what is refused, and mounting over a directory */
{
    struct stat st, was;
    struct statfs fs;
    int fd;
    char zero[8192] = {0}, keep[8192];
    CHECK(vol("make", dev, "again", 0, 1) == 1); /* there is a volume on it */
    CHECK(vol("make", dev, "a/b", "--force", 1) == 1 && vol("make", "/dev/null", "again", "--force", 1) == 1 && vol("mount", "/dev/null", 0, 0, 1) == 1);
    CHECK(vol("make", dev + 5, "it", "--force", 0) == 0);
    CHECK(!mkdir("/tmp/m", 0700) && put("/tmp/m/under", "x", 1) && !stat("/tmp/m", &was));
    FAILS(mount(dev, "/tmp/m", "ext4", 0, 0), EINVAL); /* it is not one */
    FAILS(mount(dev, "/tmp/m", "xfs", 0, 0), ENODEV);
    CHECK(!mount(dev, "/tmp/m", "mfs", MS_RDONLY, 0)); /* nobody writes there, until it is said otherwise */
    FAILS(open("/tmp/m/f", O_WRONLY | O_CREAT, 0644), EROFS);
    CHECK(!mount(0, "/tmp/m", 0, MS_REMOUNT, 0) && put("/tmp/m/f", "x", 1) && !unlink("/tmp/m/f") && !umount("/tmp/m"));
    FAILS(mount("/dev/null", "/tmp/m", "mfs", 0, 0), ENOTBLK);
    FAILS(mount("/dev/none", "/tmp/m", "mfs", 0, 0), ENOENT);
    FAILS(mount(dev, "/tmp/m/under", "mfs", 0, 0), ENOTDIR);
    FAILS(mount(dev, "/tmp/none", "mfs", 0, 0), ENOENT);
    CHECK(!mount(dev, "/", "mfs", 0, 0) && !access("/bin/vol", R_OK) && !umount("/")); /* over the root: who has it for that sees no difference */
    struct stat it;
    CHECK(!stat(dev, &it) && !mknod("/tmp/b", S_IFBLK | 0600, it.st_rdev) && blocks_of("/tmp/b") == blocks_of(dev) && !unlink("/tmp/b")); /* the same disk by another name; */
    CHECK(!mknod("/tmp/b", S_IFBLK | 0600, 0x763) && !unlink("/tmp/b")); /* and one that there is not */
    CHECK(!mount(dev, "/tmp/m", "mfs", 0, 0) && !stat("/tmp/m", &st) && st.st_dev != was.st_dev && !statfs("/tmp/m", &fs) && fs.f_blocks == 96 * 256);
    FAILS(stat("/tmp/m/under", &st), ENOENT);
    CHECK(!stat("/tmp/m/..", &st) && !stat("/tmp", &was) && st.st_ino == was.st_ino && st.st_dev == was.st_dev);
    FAILS(rename("/tmp/m", "/tmp/n"), EBUSY);
    FAILS(mount(dev, "/tmp/m", "mfs", 0, 0), EBUSY);
    CHECK(put("/tmp/m/f", "on it", 5) && !mkdir("/tmp/m/d", 0755) && !rename("/tmp", "/tmp2") && is("/tmp2/m/f", "on it", 5) && !rename("/tmp2", "/tmp"));
    CHECK(vol("unmount", dev, 0, 0, 0) == 0 && is("/tmp/m/under", "x", 1));
    CHECK(vol("mount", dev, 0, 0, 0) == 0 && is("/it/f", "on it", 5)); /* by its label, in a directory made for it, that goes with it */
    CHECK(vol(0, 0, 0, 0, 0) == 0 && vol("unmount", "/it", 0, 0, 0) == 0);
    FAILS(stat("/it", &st), ENOENT);
    /* one super block will do; without either there is nothing; and one that names a log that is not there is let alone */
    CHECK((fd = open(dev, O_RDWR)) >= 0 && pread(fd, keep, 8192, 0) == 8192 && pwrite(fd, zero, 4096, 0) == 4096 && !close(fd));
    CHECK(!mount(dev, "/tmp/m", "mfs", 0, 0) && is("/tmp/m/f", "on it", 5) && !umount("/tmp/m"));
    CHECK((fd = open(dev, O_RDWR)) >= 0 && pwrite(fd, zero, 8192, 0) == 8192 && !close(fd));
    FAILS(mount(dev, "/tmp/m", "mfs", 0, 0), EINVAL);
    uint64_t log = *(uint64_t *)(keep + 40), blocks = *(uint64_t *)(keep + 48);
    char old[8192];
    CHECK(log >= 2 && blocks && (fd = open(dev, O_RDWR)) >= 0 && pwrite(fd, keep, 8192, 0) == 8192 && pread(fd, old, 4096, (off_t)log * 4096) == 4096);
    CHECK(pwrite(fd, zero, 4096, (off_t)log * 4096) == 4096 && !close(fd));
    FAILS(mount(dev, "/tmp/m", "mfs", 0, 0), EIO);
    CHECK((fd = open(dev, O_RDWR)) >= 0 && pwrite(fd, old, 4096, (off_t)log * 4096) == 4096 && !close(fd)); /* (nothing holds on to it) */
    CHECK(!mount(dev, "/tmp/m", "mfs", 0, 0) && is("/tmp/m/f", "on it", 5) && !umount("/tmp/m"));
    CHECK(!unlink("/tmp/m/under") && !rmdir("/tmp/m"));
}

enum { REREAD = 0x125f, HEADS = 34 * 512, TAILS = 33 * 512, DISK = 96 << 20 };
static char first[HEADS], final[TAILS]; /* a table as vol left it, for tests/run.sh to have looked at from Linux */
static int spoil(off_t at, size_t n) /* noise there */
{
    char b[512];
    for (size_t i = 0; i < n; i++) b[i] = (char)(rnd() | 1);
    int fd = open(dev, O_RDWR), ok = fd >= 0 && pwrite(fd, b, n, at) == (ssize_t)n && !ioctl(fd, REREAD);
    if (fd >= 0) close(fd);
    return ok;
}
static void tables(void) /* partitions */
{
    enum { MIB = 2048 };
    char p[6][32];
    struct stat st, now;
    int fd, whole;
    for (int i = 0; i < 6; i++) snprintf(p[i], sizeof p[i], "%sp%d", dev, i);
    CHECK(vol("add", dev, "all", 0, 1) == 1); /* no table */
    CHECK(vol("table", dev, 0, 0, 1) == 1 && vol("table", dev, "--force", 0, 0) == 0);
    FAILS(mount(dev, "/tmp", "mfs", 0, 0), EINVAL); /* the volume it was is gone */
    CHECK(blocks_of(p[1]) == -1 && vol("add", dev, "20M", 0, 0) == 0 && blocks_of(p[1]) == 20 * MIB && vol("table", dev, 0, 0, 1) == 1);
    CHECK(vol("add", dev, "30M", "second", 0) == 0 && vol("add", dev, "10M", "third", 0) == 0);
    CHECK(blocks_of(p[2]) == 30 * MIB && blocks_of(p[3]) == 10 * MIB && says("/proc/partitions", p[3] + 5));
    CHECK(vol("add", dev, "36M", 0, 1) == 1 && vol("add", dev, "0M", 0, 1) == 1 && vol("add", dev, "5", 0, 1) == 1 && vol("add", dev, "-5M", 0, 1) == 1);
    CHECK(vol("add", p[1], "1M", 0, 1) == 1 && vol("table", p[1], "--force", 0, 1) == 1 && blocks_of(p[1]) == 20 * MIB); /* one in another: no */
    /* three volumes side by side; what one has is not another's */
    static char big[8 << 20];
    CHECK(!mkdir("/tmp/a", 0755) && !mkdir("/tmp/b", 0755));
    CHECK(vol("make", p[1], "one", "--force", 0) == 0 && vol("make", p[2], "two", "--force", 0) == 0 && vol("make", p[3], "three", "--force", 0) == 0);
    CHECK(!mount(p[1], "/tmp/a", "mfs", 0, 0) && !mount(p[2], "/tmp/b", "mfs", 0, 0) && vol("mount", p[3], 0, 0, 0) == 0);
    memset(big, 1, sizeof big);
    CHECK(put("/tmp/a/f", big, sizeof big));
    memset(big, 2, sizeof big);
    CHECK(put("/tmp/b/f", big, sizeof big));
    memset(big, 3, sizeof big);
    CHECK(put("/three/f", big, 4 << 20));
    /* nothing of the disk's table while one is mounted, or open */
    CHECK(vol("add", dev, "1M", 0, 1) == 1 && vol("remove", p[3], "--force", 0, 1) == 1 && vol("make", dev, "x", "--force", 1) == 1);
    CHECK((whole = open(dev, O_RDONLY)) >= 0);
    FAILS(ioctl(whole, REREAD), EBUSY);
    CHECK(!umount("/tmp/a") && !umount("/tmp/b") && vol("unmount", "/three", 0, 0, 0) == 0);
    CHECK((fd = open(p[2], O_RDONLY)) >= 0);
    FAILS(ioctl(fd, REREAD), EINVAL);
    FAILS(ioctl(whole, REREAD), EBUSY);
    CHECK(vol("remove", p[2], "--force", 0, 1) == 1 && !close(fd) && !stat(p[2], &st));
    CHECK(!ioctl(whole, REREAD) && !stat(p[2], &now) && now.st_rdev != st.st_rdev && !close(whole)); /* another file; the old one's number is nobody's */
    /* the second goes, and its place is given again: to what fits best, under the first number that is free */
    CHECK(vol("remove", p[2], 0, 0, 1) == 1 && vol("remove", p[2], "--force", 0, 0) == 0 && blocks_of(p[2]) == -1 && vol("remove", p[2], "--force", 0, 1) == 1);
    CHECK(vol("remove", p[5], "--force", 0, 1) == 1);
    CHECK(vol("add", dev, "29M", 0, 0) == 0 && blocks_of(p[2]) == 29 * MIB && vol("make", p[2], "new", 0, 1) == 1); /* the old volume begins there */
    CHECK(vol("make", p[2], "new", "--force", 0) == 0 && vol("add", dev, "all", "rest", 0) == 0 && blocks_of(p[4]) == 34 * MIB);
    CHECK(vol("add", dev, "2M", 0, 1) == 1 && vol("add", dev, "1M", 0, 0) == 0 && blocks_of(p[5]) == MIB && vol("add", dev, "all", 0, 1) == 1);
    /* either copy of the table is enough, and the next change makes both whole */
    CHECK(spoil(512 + 24, 8) && blocks_of(p[4]) == 34 * MIB);
    CHECK(vol("remove", p[5], "--force", 0, 0) == 0 && spoil(DISK - 512 + 24, 8) && blocks_of(p[4]) == 34 * MIB && blocks_of(p[5]) == -1);
    CHECK(vol("add", dev, "1M", 0, 0) == 0 && spoil(1024 + 200, 100) && blocks_of(p[5]) == MIB && blocks_of(p[2]) == 29 * MIB);
    CHECK(vol("remove", p[5], "--force", 0, 0) == 0);
    memset(big, 1, sizeof big);
    CHECK(!mount(p[1], "/tmp/a", "mfs", 0, 0) && is("/tmp/a/f", big, sizeof big) && !umount("/tmp/a"));
    memset(big, 3, sizeof big);
    CHECK(!mount(p[3], "/tmp/a", "mfs", 0, 0) && is("/tmp/a/f", big, 4 << 20) && !umount("/tmp/a"));
    CHECK(!rmdir("/tmp/a") && !rmdir("/tmp/b"));
    CHECK((fd = open(dev, O_RDONLY)) >= 0 && pread(fd, first, HEADS, 0) == HEADS && pread(fd, final, TAILS, DISK - TAILS) == TAILS && !close(fd));
    /* both gone: no partitions. And a volume on all of the disk ends them as well */
    CHECK(spoil(512 + 24, 8) && spoil(DISK - 512 + 24, 8) && blocks_of(p[1]) == -1 && vol("add", dev, "1M", 0, 1) == 1);
    CHECK(vol("table", dev, "--force", 0, 0) == 0 && vol("add", dev, "all", 0, 0) == 0 && blocks_of(p[1]) == 94 * MIB);
    CHECK(vol("make", dev, "again", "--force", 0) == 0 && blocks_of(p[1]) == -1);
}

static atomic_int stop;
static void *onlooker(void *x) /* goes in and out of it, so that at any moment there may be somebody */
{
    char b[4096];
    for (uint32_t i = 0; !stop; i++) {
        char name[32];
        struct stat st;
        snprintf(name, sizeof name, "/again/%u", i % 12);
        if (x) sync();
        int fd = open(name, O_RDONLY);
        if (fd >= 0 && i % 2 && read(fd, b, sizeof b) < 0) printf("mount: FAILED to read\n");
        if (fd >= 0) close(fd);
        stat("/again/dir", &st), says("/proc/mounts", "x");
        usleep(x ? 3000 : 700);
    }
    return 0;
}
static atomic_uint last; /* what `counter` has written, and been told it has */
static void *counter(void *)
{
    for (uint32_t i = 1; !stop; i++) {
        int fd = open("/again/count", O_WRONLY); /* (only there while the volume is) */
        if (fd < 0) {
            usleep(100);
            continue;
        }
        int ok = pwrite(fd, &i, 4, 0) == 4;
        close(fd);
        if (ok) last = i;
        if (i % 4 == 0) usleep(300); /* (or nobody else would ever find it closed) */
    }
    return 0;
}
static void *syncer(void *)
{
    while (!stop) sync();
    return 0;
}
/* Whoever only has things written, as sync(2) does and the kernel by itself, is nobody who uses the volume. */
static void synced(void)
{
    pthread_t t[2];
    char name[32], c;
    stop = 0;
    CHECK(!mkdir("/again", 0755) && vol("make", dev, "again", "--force", 0) == 0);
    CHECK(!pthread_create(&t[0], 0, syncer, 0) && !pthread_create(&t[1], 0, syncer, 0));
    for (int r = 0; r < 60 && !failed; r++) {
        CHECK(!mount(dev, "/again", "mfs", 0, 0));
        for (int i = 0; i < 20; i++) {
            snprintf(name, sizeof name, "/again/%d", i);
            int fd = open(name, O_RDWR | O_CREAT, 0644);
            CHECK(fd >= 0 && (!r || (pread(fd, &c, 1, 5000 * i) == 1 && c == (char)(r - 1 + i))));
            c = (char)(r + i);
            CHECK(pwrite(fd, &c, 1, 5000 * i) == 1 && !close(fd));
        }
        CHECK(!umount("/again"));
    }
    stop = 1;
    pthread_join(t[0], 0), pthread_join(t[1], 0);
    CHECK(!rmdir("/again"));
}
static void storm(void)
{
    enum { FILES = 12, MOST = 400000, ROUNDS = 40 };
    static unsigned char *has[FILES];
    static size_t size[FILES];
    pthread_t t[3];
    int busy = 0;
    uint32_t told = 0;
    char name[32];
    CHECK(!mkdir("/again", 0755) && vol("make", dev, "again", "--force", 0) == 0);
    for (int i = 0; i < FILES; i++) has[i] = calloc(1, MOST);
    CHECK(!pthread_create(&t[0], 0, onlooker, 0) && !pthread_create(&t[1], 0, onlooker, t) && !pthread_create(&t[2], 0, counter, 0));
    for (int r = 0; r < ROUNDS && !failed; r++) {
        CHECK(!mount(dev, "/again", "mfs", 0, 0));
        int fd = open("/again/count", O_RDWR | O_CREAT, 0644);
        uint32_t n = 0;
        CHECK(fd >= 0);
        if (told && (pread(fd, &n, 4, 0) != 4 || n < told)) printf("mount: FAILED: %u was written, and %u is there\n", told, n), failed++;
        close(fd);
        for (int i = 0; i < FILES; i++) { /* all as it was when it went */
            snprintf(name, sizeof name, "/again/%d", i);
            if (size[i] ? !is(name, has[i], size[i]) : !access(name, F_OK)) printf("mount: FAILED: round %d, file %d is not as it was\n", r, i), failed++;
        }
        for (int k = 0; k < 10; k++) {
            int i = (int)(rnd() % FILES);
            snprintf(name, sizeof name, "/again/%d", i);
            if (rnd() % 4 == 0) {
                if (size[i]) CHECK(!unlink(name));
                memset(has[i], 0, MOST), size[i] = 0;
                continue;
            }
            size_t at = rnd() % (MOST - 1), n = 1 + rnd() % (MOST - at);
            for (size_t j = 0; j < n; j += 97) has[i][at + j] = (unsigned char)rnd();
            fd = open(name, O_RDWR | O_CREAT, 0644);
            CHECK(fd >= 0 && pwrite(fd, has[i] + at, n, (off_t)at) == (ssize_t)n && !close(fd));
            if (at + n > size[i]) size[i] = at + n;
        }
        if (r % 3 == 0) mkdir("/again/dir", 0755);
        else if (r % 3 == 1) rmdir("/again/dir");
        while (umount("/again")) {
            if (errno != EBUSY || busy++ > 100000) {
                CHECK(!"unmounted");
                break;
            }
        }
        usleep(1000); /* (what went just before has been counted) */
        told = last;
    }
    stop = 1;
    pthread_join(t[0], 0), pthread_join(t[1], 0), pthread_join(t[2], 0);
    for (int i = 0; i < FILES; i++) free(has[i]);
    CHECK(!rmdir("/again"));
    printf("mount: %d times written to and unmounted, refused %d times meanwhile\n", ROUNDS, busy);
}
int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    dev = argv[1];
    in_use();
    raw();
    others();
    tables();
    storm();
    synced();
    static char big[3000001];
    for (size_t i = 0; i < sizeof big; i++) big[i] = (char)(i * 2654435761u >> 11);
    CHECK(vol("make", dev, "again", "--force", 0) == 0 && vol("mount", dev, 0, 0, 0) == 0);
    CHECK(!mkdir("/again/a dir", 0755) && put("/again/a dir/big", big, sizeof big) && put("/again/left", "left on it", 10) && put("/again/first", first, HEADS) && put("/again/final", final, TAILS));
    CHECK(vol("unmount", dev, 0, 0, 0) == 0 && vol("mount", dev, 0, 0, 0) == 0 && is("/again/a dir/big", big, sizeof big));
    if (failed) printf("mount: %d FAILED\n", failed);
    else printf("mount: ok\n");
    return failed != 0;
}
