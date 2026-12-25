/* Disks made of files (/dev/loop*) and of pieces of other disks (/dev/mapper/control): that what is written there arrives where it should, and nowhere else.
   DIR: where the files go. The same on Linux, for root. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static int failed;
#define CHECK(x) ((x) ? (void)0 : (void)(printf("disks: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno), failed++))
#define FAILS(x, e) CHECK((errno = 0, (x) == -1 && errno == (e)))
typedef unsigned long long u64;
enum { MB = 1 << 20, SIZE = 4 * MB, OFF = 3 * 512 /* in the middle of a page */ };
static unsigned seed = 1;
static unsigned rnd(void) { return seed = seed * 1103515245 + 12345, seed >> 8; }

/* ---- files as disks ---- */

struct info { u64 dev, ino, rdev, off, limit; unsigned number, crypt, keylen, flags; char name[64], cryptname[64], key[32]; u64 init[2]; };
struct config { unsigned fd, bs; struct info i; u64 rest[8]; };
enum { SET_FD = 0x4c00, CLR_FD = 0x4c01, SET_STATUS = 0x4c04, GET_STATUS = 0x4c05, CAPACITY = 0x4c07, CONFIGURE = 0x4c0a, GET_FREE = 0x4c82, GETSIZE = 0x1272, GETRO = 0x125e };
#define GETSIZE64 0x80081272ul
static int loop(const char *file, u64 off, u64 limit, unsigned flags, char name[32]) /* a free one, for it: open; -1: why not */
{
    int c = open("/dev/loop-control", O_RDWR | O_CLOEXEC), f = open(file, O_RDWR | O_CLOEXEC), d = -1;
    for (int tries = 0; c >= 0 && f >= 0 && tries < 50; tries++) {
        const int n = ioctl(c, GET_FREE);
        struct config k = {.fd = (unsigned)f, .i = {.off = off, .limit = limit, .flags = flags}};
        sprintf(name, "/dev/loop%d", n);
        if (n < 0 || (d = open(name, O_RDWR | O_CLOEXEC)) < 0) break;
        if (!ioctl(d, CONFIGURE, &k)) break;
        close(d), d = -1;
        if (errno != EBUSY) break; /* (somebody was faster) */
    }
    const int e = errno;
    if (c >= 0) close(c);
    if (f >= 0) close(f);
    return errno = e, d;
}
static u64 size_of(int d) { u64 n = 0; return ioctl(d, GETSIZE64, &n) ? 0 : n; }
/* Anything written and read anywhere, against what it should be. */
static void rubs(int d, unsigned char *is, size_t n, int rounds)
{
    static unsigned char b[70000];
    for (int i = 0; i < rounds; i++) {
        size_t at = rnd() % n, k = 1 + rnd() % (i % 3 ? 5000 : sizeof b);
        if (i % 4 == 0) at &= ~4095ul, k = (k + 4095) & ~4095ul;
        if (k > sizeof b) k = sizeof b;
        if (k > n - at) k = n - at;
        if (rnd() % 2) {
            for (size_t j = 0; j < k; j++) b[j] = (unsigned char)rnd();
            if (pwrite(d, b, k, (off_t)at) != (ssize_t)k) { CHECK(!"written"); return; }
            memcpy(is + at, b, k);
        } else if (pread(d, b, k, (off_t)at) != (ssize_t)k || memcmp(b, is + at, k)) { CHECK(!"the same"); return; }
    }
}
static unsigned char *whole(const char *file, size_t n)
{
    unsigned char *b = calloc(1, n + 1);
    int f = open(file, O_RDONLY);
    CHECK(f >= 0 && read(f, b, n + 1) == (ssize_t)n);
    close(f);
    return b;
}
static void loops(const char *file)
{
    char name[32], other[32];
    struct info i;
    int ro = 9, f = open(file, O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(f >= 0 && !ftruncate(f, SIZE + 1000)); /* a hole, for the most part, and not a whole number of anything */
    for (int k = 0; k < 40; k++) CHECK(pwrite(f, "written before", 14, rnd() % SIZE) == 14);
    unsigned char *was = whole(file, SIZE + 1000);
    int d = loop(file, OFF, 0, 0, name);
    CHECK(d >= 0);
    if (d < 0) return;
    const size_t n = (size_t)size_of(d);
    CHECK(n == ((SIZE + 1000 - OFF) & ~511ul) && !ioctl(d, GETRO, &ro) && !ro);
    CHECK(!ioctl(d, GET_STATUS, &i) && i.off == OFF && !i.limit && !i.flags);
    FAILS(ioctl(d, SET_FD, f), EBUSY);
    rubs(d, was + OFF, n, 600);
    CHECK(pwrite(d, "end", 3, (off_t)n - 3) == 3 && lseek(d, 0, SEEK_END) == (off_t)n), memcpy(was + OFF + n - 3, "end", 3);
    FAILS(pwrite(d, "x", 1, (off_t)n), ENOSPC);
    CHECK(!fsync(d));
    unsigned char *is = whole(file, SIZE + 1000);
    CHECK(!memcmp(is, was, SIZE + 1000)), free(is);
    /* Only a part of it, and the file longer than it was. */
    i.off = MB, i.limit = MB, CHECK(!ioctl(d, SET_STATUS, &i) && size_of(d) == MB);
    CHECK(pwrite(d, "here", 4, 0) == 4), memcpy(was + MB, "here", 4);
    i.off = SIZE, i.limit = 0, CHECK(!ioctl(d, SET_STATUS, &i) && size_of(d) == 512);
    CHECK(!ftruncate(f, 2 * SIZE) && !ioctl(d, CAPACITY) && size_of(d) == SIZE);
    CHECK(!ftruncate(f, SIZE + 1000));
    CHECK(!ioctl(d, CLR_FD));
    FAILS(ioctl(d, GET_STATUS, &i), ENXIO);
    CHECK(!close(d));
    is = whole(file, SIZE + 1000), CHECK(!memcmp(is, was, SIZE + 1000)), free(is);
    /* Not to be written to; and one that lets go of the file by itself. */
    CHECK((d = loop(file, 0, 0, 1 | 4, other)) >= 0 && !ioctl(d, GETRO, &ro) && ro);
    CHECK(pread(d, was, 512, MB) == 512 && !memcmp(was, "here", 4));
    CHECK(pwrite(d, "x", 1, 0) == -1 && !close(d));
    for (int k = 0; k < 100 && (d = open(other, O_RDONLY)) >= 0 && !ioctl(d, GET_STATUS, &i) && i.off == 0; k++) close(d), usleep(10000);
    CHECK(!close(d) && !close(f) && !unlink(file));
    free(was);
}

/* ---- pieces of disks ---- */

struct dm { unsigned version[3], size, start, count; int open; unsigned flags, event, pad; u64 dev; char name[128], uuid[129], rest[7]; char data[4096]; };
struct spec { u64 start, len; int status; unsigned next; char kind[16]; };
enum { DM_CREATE = 3, DM_REMOVE, DM_RENAME, DM_SUSPEND, DM_STATUS, DM_LOAD = 9, DM_CLEAR, DM_DEPS, DM_TABLE };
static int control = -1;
static struct dm q;
static int dm(int nr, const char *name, unsigned flags)
{
    const unsigned count = q.count;
    memset(&q, 0, offsetof(struct dm, data));
    q.version[0] = 4, q.size = sizeof q, q.start = offsetof(struct dm, data), q.flags = flags, q.count = count;
    strcpy(q.name, name);
    return ioctl(control, 0xc138fd00ul | (unsigned)nr, &q);
}
static size_t row(size_t at, u64 start, u64 len, const char *kind, const char *how) /* one more line of a table, in q.data */
{
    struct spec s = {.start = start, .len = len};
    const size_t n = (sizeof s + strlen(how) + 8) & ~7ul;
    s.next = (unsigned)n, strcpy(s.kind, kind);
    if (!at) q.count = 0;
    memset(q.data + at, 0, n + 1), memcpy(q.data + at, &s, sizeof s), strcpy(q.data + at + sizeof s, how), q.count++;
    return at + n;
}
static void pieces(const char *one, const char *two)
{
    char name[2][32], me[64], how[256], node[64];
    struct stat st[2];
    int d[2], fd;
    control = open("/dev/mapper/control", O_RDWR);
    if (control < 0) return (void)printf("disks: there is no device mapper here\n");
    for (int i = 0; i < 2; i++) {
        const char *file = i ? two : one;
        fd = open(file, O_RDWR | O_CREAT | O_TRUNC, 0600);
        CHECK(fd >= 0 && !ftruncate(fd, SIZE) && !close(fd));
        CHECK((d[i] = loop(file, 0, 0, 0, name[i])) >= 0 && !fstat(d[i], &st[i]));
    }
    sprintf(me, "disks-%d", (int)getpid());
    FAILS(dm(DM_STATUS, me, 0), ENXIO);
    CHECK(!dm(DM_CREATE, me, 0) && !(q.flags & 0x60) && q.open == 0);
    FAILS(dm(DM_CREATE, me, 0), EBUSY);
    FAILS(dm(DM_SUSPEND, me, 0), EINVAL); /* it has no table */
#define DEVNO(i) major(st[i].st_rdev), minor(st[i].st_rdev)
    /* 1 MiB of the second, 2 MiB in stripes of 16 KiB of both, zeroes, and the last 512 KiB of the first. */
    size_t at = 0;
    q.count = 0;
    sprintf(how, "%u:%u %d", DEVNO(1), 5 * 2048 / 2), at = row(at, 0, 2048, "linear", how);
    sprintf(how, "2 32 %u:%u 1024 %u:%u 0", DEVNO(0), DEVNO(1)), at = row(at, 2048, 4096, "striped", how);
    at = row(at, 6144, 2048, "zero", "");
    sprintf(how, "%u:%u %d", DEVNO(0), 7 * 1024), row(at, 8192, 1024, "linear", how);
    CHECK(!dm(DM_LOAD, me, 0) && (q.flags & 0x60) == 0x40);
    CHECK(!dm(DM_SUSPEND, me, 0) && (q.flags & 0x60) == 0x20 && q.count == 4);
    sprintf(node, "/dev/dm-%u", minor(q.dev));
    for (int i = 0; i < 200 && access(node, F_OK); i++) usleep(10000);
    CHECK((fd = open(node, O_RDWR)) >= 0 && size_of(fd) == 9216 * 512);
    CHECK(!dm(DM_TABLE, me, 0x10) && q.count == 4 && !strcmp(((struct spec *)q.data)->kind, "linear"));
    sprintf(how, "%u:%u %d", DEVNO(1), 5 * 2048 / 2), CHECK(!strcmp(q.data + sizeof(struct spec), how));
    CHECK(!dm(DM_DEPS, me, 0) && *(unsigned *)q.data == 2);
    CHECK(!dm(DM_STATUS, me, 0) && q.open == 1);
    FAILS(dm(DM_REMOVE, me, 0), EBUSY);
    unsigned char *is = calloc(1, 9216 * 512), *b = malloc(9216 * 512);
    rubs(fd, is, 6144 * 512, 600);
    CHECK(pwrite(fd, "nowhere", 7, 7000 * 512) == 7 && pread(fd, b, 7, 7000 * 512) == 7 && !b[0]);
    CHECK(pwrite(fd, "last", 4, 8192 * 512) == 4 && !fsync(fd));
    /* Where it all went. */
    CHECK(pread(d[1], b, MB, 5 * MB / 2) == MB && !memcmp(b, is, MB));
    int bad = 0;
    for (int k = 0; k < 128; k++) bad += pread(d[k % 2], b, 16384, (k % 2 ? 0 : 1024 * 512) + k / 2 * 16384) != 16384 || memcmp(b, is + MB + k * 16384, 16384);
    CHECK(!bad && pread(d[0], b, 4, 7 * 1024 * 512) == 4 && !memcmp(b, "last", 4));
    CHECK(pread(d[1], b, 4096, 2 * MB) == 4096);
    for (int k = 0; k < 4096; k++) bad += b[k];
    CHECK(!bad); /* (nothing was to go there) */
    FAILS(open(name[0], O_RDONLY | O_EXCL), EBUSY);
    /* Another table while it is open, a larger one; what is wrong; another name. */
    q.count = 0;
    sprintf(how, "%u:%u %d", DEVNO(1), 5 * 2048 / 2), at = row(0, 0, 2048, "linear", how), row(at, 2048, 20480, "error", "");
    CHECK(!dm(DM_LOAD, me, 0) && !dm(DM_SUSPEND, me, 2) && (q.flags & 2) && !dm(DM_SUSPEND, me, 0) && !(q.flags & 2));
    CHECK(size_of(fd) == 22528 * 512 && pread(fd, b, MB, 0) == MB && !memcmp(b, is, MB));
    FAILS(pread(fd, b, 4096, 2 * MB), EIO);
    /* Enciphered: what IEEE 1619 has as its vectors 1 and 10, and there and back again. */
    static const unsigned char one128[32] = {0x91, 0x7c, 0xf6, 0x9e, 0xbd, 0x68, 0xb2, 0xec, 0x9b, 0x9f, 0xe9, 0xa3, 0xea, 0xdd, 0xa6, 0x92, 0xcd, 0x43, 0xd2, 0xf5, 0x95, 0x98, 0xed, 0x85, 0x8c, 0x02, 0xc2, 0x65, 0x2f, 0xbf, 0x92, 0x2e};
    static const unsigned char ten256[32] = {0x1c, 0x3b, 0x3a, 0x10, 0x2f, 0x77, 0x03, 0x86, 0xe4, 0x83, 0x6c, 0x99, 0xe3, 0x70, 0xcf, 0x9b, 0xea, 0x00, 0x80, 0x3f, 0x5e, 0x48, 0x23, 0x57, 0xa4, 0xae, 0x12, 0xd4, 0x14, 0xa3, 0xe6, 0x3b};
#define ZERO16 "00000000000000000000000000000000"
    sprintf(how, "aes-xts-plain64 " ZERO16 ZERO16 " 0 %u:%u 0", DEVNO(0)), row(0, 0, 2048, "crypt", how);
    if (dm(DM_LOAD, me, 0)) CHECK(errno == ENOENT); /* (a processor or a kernel without it) */
    else {
        CHECK(!dm(DM_SUSPEND, me, 0) && size_of(fd) == MB && pwrite(fd, memset(b, 0, 512), 512, 0) == 512 && !fsync(fd));
        CHECK(pread(d[0], b, 512, 0) == 512 && !memcmp(b, one128, 32));
        sprintf(how, "aes-xts-plain64 2718281828459045235360287471352662497757247093699959574966967627"
                "3141592653589793238462643383279502884197169399375105820974944592 255 %u:%u 8 1 allow_discards", DEVNO(0)), row(0, 0, 4096, "crypt", how);
        CHECK(!dm(DM_LOAD, me, 0) && !dm(DM_SUSPEND, me, 0));
        for (int k = 0; k < 512; k++) b[k] = (unsigned char)k;
        CHECK(pwrite(fd, b, 512, 0) == 512 && !fsync(fd) && pread(d[0], b, 512, 4096) == 512 && !memcmp(b, ten256, 32));
        CHECK(!dm(DM_TABLE, me, 0x10) && !strcmp(q.data + sizeof(struct spec), how));
        CHECK(pread(fd, is, 2 * MB, 0) == 2 * MB), rubs(fd, is, 2 * MB, 400);
        CHECK(pread(fd, b, 2 * MB, 0) == 2 * MB && !memcmp(b, is, 2 * MB) && !fsync(fd));
        CHECK(pread(d[0], b, 2 * MB, 4096) == 2 * MB);
        for (int k = 0, same = 0; k < 2 * MB; k += 16) same += !memcmp(b + k, is + k, 16), bad += same > 1;
        CHECK(!bad); /* (and nothing of that is to be seen there) */
        sprintf(how, "aes-xts-plain64 " ZERO16 ZERO16 " 0 %u:%u 0 2 sector_size:4096 iv_large_sectors", DEVNO(1)), row(0, 0, 4096, "crypt", how);
        CHECK(!dm(DM_LOAD, me, 0) && !dm(DM_SUSPEND, me, 0) && pwrite(fd, memset(is, 0, 4096), 4096, 0) == 4096 && pread(d[1], b, 32, 0) == 32 && !memcmp(b, one128, 32));
        CHECK(pread(fd, is, 2 * MB, 0) == 2 * MB), rubs(fd, is, 2 * MB, 200);
        row(0, 0, 2048, "crypt", "aes-xts-plain64 0011 0 7:0 0"), FAILS(dm(DM_LOAD, me, 0), EINVAL);
    }
    row(0, 0, 2048, "linear", "7:200 0"), CHECK(dm(DM_LOAD, me, 0) == -1);
    sprintf(how, "%u:%u %d", DEVNO(1), SIZE / 512 - 8), row(0, 0, 2048, "linear", how), CHECK(dm(DM_LOAD, me, 0) == -1);
    row(0, 0, 2048, "of-no-kind", ""), FAILS(dm(DM_LOAD, me, 0), EINVAL);
    strcpy(q.data, me), strcat(q.data, "b"), CHECK(!dm(DM_RENAME, me, 0));
    FAILS(dm(DM_STATUS, me, 0), ENXIO);
    CHECK(!close(fd)), strcat(me, "b");
    for (int i = 0; i < 200 && dm(DM_REMOVE, me, 0); i++) usleep(10000); /* (udev may be looking at it) */
    FAILS(dm(DM_STATUS, me, 0), ENXIO);
    for (int i = 0; i < 2; i++) CHECK(!ioctl(d[i], CLR_FD) && !close(d[i]) && !unlink(i ? two : one));
    free(is), free(b), close(control);
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 && argv[1][0] == '/' ? argv[1] : "/tmp";
    char one[256], two[256];
    snprintf(one, sizeof one, "%s/disks%d-1", dir, (int)getpid()), snprintf(two, sizeof two, "%s/disks%d-2", dir, (int)getpid());
    seed = (unsigned)getpid(), alarm(100);
    if (getuid() || access("/dev/loop-control", F_OK)) return printf("disks: not here\n"), 0;
    loops(one), pieces(one, two);
    if (!failed) printf("disks: ok\n");
    return failed != 0;
}
