/* Files on a disk, across a restart: `disk DIR`, a directory on a volume. The first run makes a tree there and checks it, tries
   what only a disk can do (run full, for one) and leaves the tree. The next run finds DIR/kept, checks that all of it is
   as it was left, and removes it. Says "disk: ok, ..." and exits with 0, or says what failed. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define FITRIM 0xc0185879ul /* linux/fs.h's */
#ifndef O_DIRECT
#define O_DIRECT 040000
#endif

static int failed;
#define CHECK(x) ((x) ? (void)0 : bad(#x, __LINE__))
static void bad(const char *what, int line)
{
    if (failed++ < 6) printf("disk: FAILED %s (line %d, errno %d)\n", what, line, errno);
}
enum { BIG = 40 << 20, SHADOW = 6 << 20, SMALL = 2000, BUF = 1 << 20, WRITERS = 4, ROUNDS = 40 };
static _Alignas(4096) unsigned char buf[BUF], *shadow;
static uint64_t seed;
static uint32_t rnd(uint32_t n) { return (uint32_t)((seed = seed * 6364136223846793005ull + 1442695040888963407ull) >> 33) % n; }
static unsigned char pat(uint64_t off, uint32_t salt) { return (unsigned char)((off + salt) * 2654435761u >> 13 ^ off >> 12); }
static void fill(unsigned char *p, uint64_t off, size_t n, uint32_t salt)
{
    for (size_t i = 0; i < n; i++) p[i] = pat(off + i, salt);
}
static int same(const unsigned char *p, uint64_t off, size_t n, uint32_t salt)
{
    for (size_t i = 0; i < n; i++)
        if (p[i] != pat(off + i, salt)) return 0;
    return 1;
}
static int zeroes(const unsigned char *p, size_t n)
{
    while (n && !*p) p++, n--;
    return !n;
}
static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/* 40 MiB in pieces of no particular size, in order */
static void big_write(void)
{
    int fd = open("big", O_WRONLY | O_CREAT | O_EXCL, 0640);
    CHECK(fd >= 0);
    seed = 1;
    for (uint64_t off = 0, n; off < BIG; off += n) {
        n = 1 + rnd(300000);
        if (n > BIG - off) n = BIG - off;
        fill(buf, off, n, 7);
        CHECK(write(fd, buf, n) == (ssize_t)n);
    }
    CHECK(!fsync(fd) && !close(fd));
}
static void big_check(void)
{
    struct stat st;
    int fd = open("big", O_RDONLY);
    CHECK(fd >= 0 && !fstat(fd, &st) && st.st_size == BIG && st.st_mode == (S_IFREG | 0640) && st.st_blocks == BIG / 512);
    for (uint64_t off = 0; off < BIG && failed < 20; off += BUF) CHECK(read(fd, buf, BUF) == BUF && same(buf, off, BUF, 7));
    CHECK(read(fd, buf, BUF) == 0);
    seed = 2;
    for (int i = 0; i < 300; i++) { /* and here and there */
        uint64_t off = rnd(BIG - 20000), n = 1 + rnd(20000);
        CHECK(pread(fd, buf, n, (off_t)off) == (ssize_t)n && same(buf, off, n, 7));
    }
    CHECK(!close(fd));
}

/* a file written, cut and grown at random; what it should be is worked out beside it. With fd -1 only that */
static uint64_t mess(int fd)
{
    uint64_t size = 0;
    seed = 3;
    memset(shadow, 0, SHADOW);
    for (int i = 0; i < 1500; i++) {
        uint32_t what = rnd(20), off = rnd(SHADOW - 100000), n = 1 + (rnd(4) ? rnd(9000) : rnd(100000));
        if (what == 0) { /* cut, or grown, to a size of its own */
            if (off < size) memset(shadow + off, 0, size - off);
            size = off;
            if (fd >= 0) CHECK(!ftruncate(fd, off));
        } else if (what == 1) {
            if (fd >= 0) CHECK(!fsync(fd));
        } else {
            if (what > 12 && size < SHADOW - 100000) off = (uint32_t)size; /* at its end */
            if (what == 2) off &= ~4095u, n = 8192;
            fill(shadow + off, off, n, (uint32_t)i);
            if (fd >= 0) CHECK(pwrite(fd, shadow + off, n, off) == (ssize_t)n);
            if (off + n > size) size = off + n;
        }
        if (fd >= 0 && size && rnd(8) == 0) {
            uint32_t at = rnd((uint32_t)size), k = rnd(50000);
            if (k > size - at) k = (uint32_t)size - at;
            CHECK(pread(fd, buf, k, at) == (ssize_t)k && !memcmp(buf, shadow + at, k));
        } else if (fd < 0 && size && rnd(8) == 0)
            rnd((uint32_t)size), rnd(50000);
    }
    return size;
}
static void mess_check(uint64_t size)
{
    struct stat st;
    int fd = open("mess", O_RDONLY);
    CHECK(fd >= 0 && !fstat(fd, &st) && (uint64_t)st.st_size == size);
    for (uint64_t off = 0, n; off < size; off += n) {
        n = size - off < BUF ? size - off : BUF;
        CHECK(pread(fd, buf, n, (off_t)off) == (ssize_t)n && !memcmp(buf, shadow + off, n));
    }
    CHECK(!close(fd));
}

/* a gigabyte with three words in it */
static void sparse(int make)
{
    const uint64_t at[] = {5, 300u << 20, (1u << 30) - 4};
    struct stat st;
    int fd = open("sparse", make ? O_RDWR | O_CREAT | O_EXCL : O_RDONLY, 0600);
    CHECK(fd >= 0);
    for (int i = 0; i < 3 && make; i++) CHECK(pwrite(fd, "word", 4, (off_t)at[i]) == 4);
    if (make) CHECK(!fsync(fd));
    CHECK(!fstat(fd, &st) && st.st_size == 1 << 30 && st.st_blocks == 3 * 8);
    for (int i = 0; i < 3; i++) {
        uint64_t from = at[i] > 100000 ? at[i] - 100000 : 0;
        ssize_t n = pread(fd, buf, 200000, (off_t)from), o = (ssize_t)(at[i] - from);
        CHECK(n >= o + 4 && zeroes(buf, (size_t)o) && !memcmp(buf + o, "word", 4) && zeroes(buf + o + 4, (size_t)(n - o - 4)));
    }
    CHECK(!close(fd));
}

/* many small files in directories; then a third of them goes and a fifth gets another name */
static void small_name(char *s, int i, int renamed)
{
    char pad[230];
    memset(pad, 'a' + i % 26, sizeof pad);
    sprintf(s, "small/%d/%s%.*s\xc3\xa9%d", i % 7, renamed ? "new-" : "", i % 50 ? i % 13 : (int)sizeof pad, pad, i);
}
static void small_make(void)
{
    char a[300], b[300];
    CHECK(!mkdir("small", 0755));
    for (int i = 0; i < 7; i++) sprintf(a, "small/%d", i), CHECK(!mkdir(a, 0700 + i));
    for (int i = 0; i < SMALL; i++) {
        small_name(a, i, 0);
        int fd = open(a, O_WRONLY | O_CREAT | O_EXCL, 0600 + i % 64), n = i * 37 % 9000;
        fill(buf, 0, (size_t)n, (uint32_t)i);
        CHECK(fd >= 0 && write(fd, buf, (size_t)n) == n && !close(fd));
    }
    for (int i = 0; i < SMALL; i++) {
        small_name(a, i, 0), small_name(b, i, 1);
        if (i % 3 == 0) CHECK(!unlink(a));
        else if (i % 5 == 0) CHECK(!rename(a, b));
    }
    CHECK(!symlink("7/nowhere/at all", "small/sym") && !link("big", "small/again") && !mkdir("small/6/in", 0755) && !rename("small/6/in", "small/0/out"));
    struct timespec t[2] = {{1000000000, 0}, {1234567890, 987654321}};
    CHECK(!mkfifo("small/pipe", 0640) && !mknod("small/dev", S_IFCHR | 0600, 0x763) && !lchown("small/sym", 1234, 70000) && !chown("small/3", 0, 99));
    CHECK(!utimensat(AT_FDCWD, "small/1", t, 0) && !chmod("small/2", 0711));
}
static void small_check(int clear)
{
    char a[300];
    struct stat st;
    int left = 0, found = 0;
    for (int i = 0; i < SMALL; i++) {
        int n = i * 37 % 9000;
        if (i % 3 == 0) {
            small_name(a, i, 0);
            CHECK(stat(a, &st) == -1 && errno == ENOENT);
            continue;
        }
        left++, small_name(a, i, i % 5 == 0);
        int fd = open(a, O_RDONLY);
        CHECK(fd >= 0 && !fstat(fd, &st) && st.st_size == n && st.st_mode == (mode_t)(S_IFREG | (0600 + i % 64)) && st.st_nlink == 1);
        CHECK(read(fd, buf, BUF) == n && same(buf, 0, (size_t)n, (uint32_t)i) && !close(fd));
    }
    for (int i = 0; i < 7; i++) {
        sprintf(a, "small/%d", i);
        DIR *d = opendir(a);
        CHECK(d && !stat(a, &st) && st.st_mode == (mode_t)(S_IFDIR | (i == 2 ? 0711 : 0700 + i)));
        for (struct dirent *e; d && (e = readdir(d));) found += e->d_name[0] != '.' && e->d_type == DT_REG;
        if (d) closedir(d);
    }
    CHECK(found == left);
    CHECK(readlink("small/sym", (char *)buf, 100) == 16 && !memcmp(buf, "7/nowhere/at all", 16));
    CHECK(!stat("big", &st) && st.st_nlink == 2);
    ino_t ino = st.st_ino;
    CHECK(!stat("small/again", &st) && st.st_ino == ino && !stat("small/1", &st) && st.st_mtim.tv_sec == 1234567890 && st.st_mtim.tv_nsec == 987654321);
    CHECK(!stat("small/0/out", &st) && S_ISDIR(st.st_mode));
    CHECK(!stat("small/pipe", &st) && st.st_mode == (S_IFIFO | 0640) && !st.st_size && !st.st_uid && !st.st_gid);
    CHECK(!stat("small/dev", &st) && st.st_mode == (S_IFCHR | 0600) && st.st_rdev == 0x763);
    CHECK(!lstat("small/sym", &st) && st.st_uid == 1234 && st.st_gid == 70000 && !stat("small/3", &st) && !st.st_uid && st.st_gid == 99);
    if (!clear) return;
    for (int i = 0; i < SMALL; i++)
        if (i % 3) small_name(a, i, i % 5 == 0), CHECK(!unlink(a));
    CHECK(!rmdir("small/0/out") && !unlink("small/sym") && !unlink("small/pipe") && !unlink("small/dev") && !unlink("small/again"));
    for (int i = 0; i < 7; i++) sprintf(a, "small/%d", i), CHECK(!rmdir(a));
    CHECK(!rmdir("small"));
}

/* several threads that each replace a file again and again, the way a program that cares does; a reader sees one whole version or another */
static void *writer(void *arg)
{
    int me = (int)(intptr_t)arg;
    static _Thread_local unsigned char b[70000], c[70000];
    char tmp[32], name[32];
    sprintf(tmp, "w%d.tmp", me), sprintf(name, "w%d", me);
    for (int i = 0; i < ROUNDS; i++) {
        size_t n = (size_t)(1000 + i * 1500 + me);
        int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        fill(b, 0, n, (uint32_t)i);
        CHECK(fd >= 0 && write(fd, b, n) == (ssize_t)n && !fsync(fd) && !close(fd) && !rename(tmp, name));
        sprintf(tmp, "w%d", (me + 1) % WRITERS); /* the neighbour's */
        if ((fd = open(tmp, O_RDONLY)) >= 0) {
            ssize_t r = read(fd, c, sizeof c);
            int round = (int)((r - 1000) / 1500);
            CHECK(r == 1000 + round * 1500 + (me + 1) % WRITERS && same(c, 0, (size_t)r, (uint32_t)round) && !close(fd));
        }
        sprintf(tmp, "w%d.tmp", me);
    }
    return NULL;
}

/* Readers that go through a file, each at a place and with a stride of its own, while it is cut in half and written again. What is there is always
   right: a read may be short, never wrong. (It says something only where the memory for the disks is smaller than FLOW: tests/run.sh's second start.) */
enum { FLOW = 24 << 20, STREAMS = 5, STRIDE = 200000 };
static atomic_int flowing;
static void *stream(void *arg)
{
    int me = (int)(intptr_t)arg, fd = open("flow", O_RDONLY);
    unsigned char *b = malloc(STRIDE);
    uint64_t off = (uint64_t)me * (FLOW / STREAMS), got = 0;
    size_t n = (size_t[]){4096, 1000, 65536, STRIDE, 30000}[me];
    CHECK(fd >= 0 && b);
    while (b && (flowing || got < FLOW / 2) && failed < 20) {
        ssize_t r = pread(fd, b, n, (off_t)off);
        CHECK(r >= 0 && same(b, off, (size_t)r, 5));
        off += (uint64_t)r, got += (uint64_t)r;
        if (r <= 0) off = 0, got++;
    }
    CHECK(!close(fd));
    free(b);
    return NULL;
}
static void flow(void)
{
    pthread_t t[STREAMS];
    int fd = open("flow", O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    flowing = 1;
    for (int round = 0; round < 3; round++) {
        for (uint64_t off = round ? FLOW / 2 : 0; off < FLOW; off += BUF) fill(buf, off, BUF, 5), CHECK(pwrite(fd, buf, BUF, (off_t)off) == BUF);
        CHECK(!fsync(fd));
        for (int i = 0; i < STREAMS && !round; i++) CHECK(!pthread_create(&t[i], NULL, stream, (void *)(intptr_t)i));
        if (round < 2) CHECK(!ftruncate(fd, FLOW / 2));
    }
    flowing = 0;
    for (int i = 0; i < STREAMS; i++) CHECK(!pthread_join(t[i], NULL));
    for (uint64_t off = 0; off < FLOW; off += BUF) CHECK(pread(fd, buf, BUF, (off_t)off) == BUF && same(buf, off, BUF, 5));
    CHECK(!close(fd) && !unlink("flow"));
}

/* Files begun to be read and removed at once, with what was read ahead of them still on its way: what is written next, which gets their
   memory and their room, must not be touched by it. */
static void gone(void)
{
    enum { FILES = 24 };
    static unsigned char new[BUF];
    char name[16];
    for (int i = 0; i < FILES; i++) {
        sprintf(name, "gone%d", i), fill(buf, 0, BUF, (uint32_t)(100 + i));
        int fd = open(name, O_WRONLY | O_CREAT | O_EXCL, 0600);
        CHECK(fd >= 0 && write(fd, buf, BUF) == BUF && !fsync(fd) && !close(fd));
    }
    int next = open("next", O_RDWR | O_CREAT | O_EXCL, 0600);
    CHECK(next >= 0);
    for (int i = 0; i < FILES; i++) {
        sprintf(name, "gone%d", i);
        int fd = open(name, O_RDONLY);
        fill(new, 0, BUF, (uint32_t)i);
        CHECK(fd >= 0 && read(fd, buf, 200000) == 200000 && !unlink(name) && !close(fd) && pwrite(next, new, BUF, i % 4 * BUF) == BUF);
        CHECK(same(buf, 0, 200000, (uint32_t)(100 + i)));
        for (int k = 0; k < 4 && i % 4 == 3; k++) CHECK(pread(next, buf, BUF, k * BUF) == BUF && same(buf, 0, BUF, (uint32_t)(i - 3 + k)));
    }
    CHECK(!close(next) && !unlink("next"));
}

/* Many want the same blocks, which are not in memory, at the same moment; then one of them writes to these, and all look again, at once
   and much later. Meanwhile others go through a large file, so that everything has to leave its place in memory all the time, and make and
   remove small ones. A block that is there twice, or a place that two have been given, shows as something old or somebody else's. */
enum { CROWD = 4, PLACES = 4096, SOME = 40 };
static atomic_int waiting, turn;
static atomic_uint version[PLACES], first; /* of each block; the first of those that are wanted now (atomic, or gcc reads them before it calls meet) */
static void meet(void)
{
    int now = turn;
    if (atomic_fetch_add(&waiting, 1) == CROWD - 1) {
        waiting = 0;
        turn = now + 1;
    }
    while (turn == now) sched_yield();
}
static int right(const uint64_t *p, uint32_t at, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
        for (int k = 0; k < 512; k += 73)
            if (p[i * 512 + (uint32_t)k] != ((uint64_t)version[at + i] << 32 | (at + i))) return 0;
    return 1;
}
static void put_right(uint64_t *p, uint32_t at, uint32_t n)
{
    for (uint32_t i = 0; i < n * 512; i++) p[i] = (uint64_t)version[at + i / 512] << 32 | (at + i / 512);
}
static void *wanting(void *arg)
{
    int me = (int)(intptr_t)arg, fd = open("crowd", O_RDWR);
    uint64_t *p = malloc(SOME * 4096), x = (uint64_t)me + 1;
    CHECK(fd >= 0 && p);
    for (int i = 0; fd >= 0 && p; i++) {
        meet();
        if (!me) first = flowing ? rnd(PLACES - SOME) : PLACES;
        meet();
        if (first == PLACES) break;
        CHECK(pread(fd, p, SOME * 4096, first * 4096ll) == SOME * 4096 && right(p, first, SOME));
        meet();
        if (!me) {
            for (uint32_t k = 0; k < SOME; k++) version[first + k]++;
            put_right(p, first, SOME);
            CHECK(pwrite(fd, p, SOME * 4096, first * 4096ll) == SOME * 4096 && (i % 8 || !fdatasync(fd)));
        }
        meet();
        CHECK(pread(fd, p, SOME * 4096, first * 4096ll) == SOME * 4096 && right(p, first, SOME));
        for (int k = 0; k < 6; k++) { /* and what was written long ago */
            uint32_t at = (uint32_t)((x = x * 6364136223846793005ull + 1442695040888963407ull) >> 33) % PLACES;
            CHECK(pread(fd, p, 4096, at * 4096ll) == 4096 && right(p, at, 1));
        }
    }
    free(p), close(fd);
    return NULL;
}
static void *pushing(void *arg)
{
    int me = (int)(intptr_t)arg, fd = open("big", O_RDONLY);
    unsigned char *p = malloc(BUF);
    char name[16];
    CHECK(fd >= 0 && p);
    sprintf(name, "push%d", me);
    for (int i = me * 13; p && flowing; i++) {
        off_t at = (off_t)(i % (BIG / BUF)) * BUF;
        CHECK(pread(fd, p, BUF, at) == BUF && same(p + 70000, (uint64_t)at + 70000, 100, 7));
        memset(p, i, 200000);
        int f = open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
        CHECK(f >= 0 && write(f, p, 200000) == 200000 && (i % 2 || !fsync(f)) && !unlink(name));
        CHECK(pread(f, p, 200000, 0) == 200000 && p[0] == (i & 255) && p[199999] == (i & 255) && !memcmp(p, p + 1, 199999) && !close(f));
    }
    free(p), close(fd);
    return NULL;
}
static void crowd(void)
{
    pthread_t t[CROWD + 2];
    int fd = open("crowd", O_RDWR | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0);
    for (int i = 0; i < PLACES; i++) version[i] = 0;
    for (uint32_t at = 0; at < PLACES; at += 256) put_right((uint64_t *)(void *)buf, at, 256), CHECK(write(fd, buf, BUF) == BUF);
    CHECK(!fsync(fd));
    flowing = 1;
    for (int i = 0; i < CROWD + 2; i++) CHECK(!pthread_create(&t[i], NULL, i < CROWD ? wanting : pushing, (void *)(intptr_t)i));
    struct timespec ts = {2, 0};
    nanosleep(&ts, NULL);
    flowing = 0;
    for (int i = 0; i < CROWD + 2; i++) CHECK(!pthread_join(t[i], NULL));
    for (uint32_t at = 0; at < PLACES; at += 256) CHECK(pread(fd, buf, BUF, at * 4096ll) == BUF && right((uint64_t *)(void *)buf, at, 256));
    CHECK(!close(fd) && !unlink("crowd"));
}

/* O_DIRECT: from the disk to where the program wants it, and still never anything but what the file holds. (Elsewhere a read that is not
   aligned may be refused.) */
enum { AREA = 6 << 20, MEG = 1 << 20 };
static unsigned char *area_new(void)
{
    unsigned char *p = mmap(NULL, AREA, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(p != MAP_FAILED);
    return p == MAP_FAILED ? NULL : p;
}
static void direct(void)
{
    unsigned char *a = area_new();
    int fd = open("big", O_RDONLY | O_DIRECT), plain = open("big", O_RDONLY);
    if (!a || (fd < 0 && errno == EINVAL)) return; /* a file system that has no such thing */
    CHECK(fd >= 0 && plain >= 0);
#ifdef SYS_statx
    uint32_t sx[64] = {0}; /* statx(2) says what the alignment has to be */
    CHECK(!syscall(SYS_statx, fd, "", AT_EMPTY_PATH, 0x2000, sx) && (!(sx[0] & 0x2000) || (sx[38] && sx[38] <= 4096 && sx[39] && sx[39] <= 4096)));
#endif
    for (uint64_t off = 0; off < BIG; off += 5 << 20) { /* large ones; the program's memory past the end of each is left alone */
        memset(a, 0xee, AREA);
        CHECK(pread(fd, a + 4096, 5 << 20, (off_t)off) == 5 << 20 && same(a + 4096, off, 5 << 20, 7) && a[4095] == 0xee && a[4096 + (5 << 20)] == 0xee);
    }
    seed = 5;
    for (int i = 0; i < 400; i++) { /* anywhere, and some of it in memory already */
        uint64_t off = rnd(BIG / 4096) * 4096ull, n = (1 + rnd(rnd(4) ? 8 : 400)) * 4096ull, at = rnd(8) * 4096;
        int odd = i % 5 == 0;
        if (odd) off += rnd(4096), n -= rnd(4096), at += rnd(4096);
        if (n > BIG - off) n = BIG - off;
        if (i % 3 == 0) CHECK(pread(plain, buf, 9000, (off_t)(off + n / 2 < BIG - 9000 ? off + n / 2 : 0)) == 9000);
        ssize_t r = pread(fd, a + at, n, (off_t)off);
        CHECK((r == (ssize_t)n && same(a + at, off, n, 7)) || (odd && r == -1 && errno == EINVAL));
    }
    CHECK(pread(fd, a, 8192, BIG - 4096) == 4096 && same(a, BIG - 4096, 4096, 7) && pread(fd, a, 4096, BIG) == 0);
    CHECK(!close(fd) && !close(plain));

    CHECK((fd = open("sparse", O_RDONLY | O_DIRECT)) >= 0); /* a hole, a word, and a hole */
    memset(a, 0xee, 1 << 20);
    CHECK(pread(fd, a, 1 << 20, (300 << 20) - 65536) == 1 << 20 && zeroes(a, 65536) && !memcmp(a + 65536, "word", 4) && zeroes(a + 65540, (1 << 20) - 65540));
    CHECK(!close(fd));

    /* what has been written and is not on the disk yet; a last block that is not whole; memory that may not be written to, or is not there */
    CHECK((fd = open("fresh", O_RDWR | O_CREAT | O_TRUNC, 0600)) >= 0);
    fill(buf, 0, 300001, 3);
    CHECK(write(fd, buf, 300001) == 300001 && !fsync(fd));
    fill(buf, 50000, 10000, 4);
    CHECK(pwrite(fd, buf, 10000, 50000) == 10000);
    int d = open("fresh", O_RDONLY | O_DIRECT);
    memset(a, 0xee, 1 << 20);
    CHECK(d >= 0 && read(d, a, 1 << 20) == 300001 && same(a, 0, 50000, 3) && same(a + 50000, 50000, 10000, 4) && same(a + 60000, 60000, 240001, 3) && a[1 << 19] == 0xee);
    CHECK(read(d, a, 1 << 20) == 0);
    CHECK(!mprotect(a + 32768, 4096, PROT_READ) && pread(d, a, 65536, 0) == 32768 && same(a, 0, 32768, 3));
    CHECK(pread(d, a + 32768, 4096, 0) == -1 && errno == EFAULT && !munmap(a + 32768, 4096));
    CHECK(pread(d, a + 32768, 4096, 0) == -1 && errno == EFAULT);
    CHECK(!close(d) && !close(fd) && !unlink("fresh") && !munmap(a, 32768) && !munmap(a + 36864, AREA - 36864));
}
/* The memory that a disk is writing to is given back by another thread, which takes some again at once: nothing may appear in that. */
static unsigned char *volatile lent;
static void *lender(void *arg)
{
    int fd = open("big", O_RDONLY | O_DIRECT);
    (void)arg;
    for (int i = 0; fd >= 0 && flowing; i++) {
        unsigned char *p = lent;
        if (p && pread(fd, p, 4 << 20, (off_t)(i % 9) << 22) == 0) break; /* (it may well fail) */
    }
    if (fd >= 0) close(fd);
    return NULL;
}
/* Forks while a disk writes to the process's memory or reads from it: what comes is all there, whatever the children have and write; and theirs is theirs. */
static atomic_int forking;
static void *forker(void *arg)
{
    unsigned char *a = arg;
    for (int i = 0, st; atomic_load(&forking); i++) {
        pid_t pid = fork();
        if (!pid) {
            uint64_t sum[2] = {0};
            for (size_t at = (size_t)(i % 4) * 4096; at < MEG; at += 4 * 4096) a[at] = 0xee;
            for (int k = 0; k < 2; k++, usleep(i % 2 ? 2000 : 0)) /* it still has them while the parent goes on: they stay what they are */
                for (size_t at = 0; at < MEG; at += 512) sum[k] = sum[k] * 31 + *(volatile uint64_t *)(a + at);
            if (sum[0] != sum[1]) _exit(1);
            for (size_t at = (size_t)(i % 4) * 4096; at < MEG; at += 4 * 4096)
                if (a[at] != 0xee) _exit(1);
            _exit(0);
        }
        CHECK(pid > 0 && waitpid(pid, &st, 0) == pid && !st);
    }
    return NULL;
}
static void split(void)
{
    unsigned char *a = area_new();
    int fd = open("big", O_RDONLY | O_DIRECT), out = open("split", O_RDWR | O_CREAT | O_TRUNC | O_DIRECT, 0600);
    pthread_t t;
    atomic_store(&forking, 1);
    CHECK(fd >= 0 && out >= 0 && !pthread_create(&t, NULL, forker, a));
    double end = now() + 0.7;
    for (int i = 0; now() < end; i++) {
        off_t at = (off_t)(i * 7 % (BIG >> 20)) * MEG;
        for (int k = 0; k < 40; k++) CHECK(pread(fd, a, MEG, (off_t)((i + k) % (BIG >> 20)) * MEG) == MEG); /* one after another: so that a fork comes in the middle of one */
        CHECK(pread(fd, a, MEG, at) == MEG && same(a, (uint64_t)at, MEG, 7));
        CHECK(pwrite(out, a, MEG, 0) == MEG);
        fill(a, 0, MEG, (uint32_t)i); /* (not what is written) */
        CHECK(pread(out, a, MEG, 0) == MEG && same(a, (uint64_t)at, MEG, 7));
    }
    atomic_store(&forking, 0);
    CHECK(!pthread_join(t, NULL) && !close(fd) && !close(out) && !unlink("split"));
}
#include "library.h"
/* O_DIRECT, writing: from the program's memory to the disk, among writes and reads that go by way of the cache, over what is there, into holes, past
   the end; `shadow` is what the file should be. */
static void direct_write(void)
{
    enum { MOST = 5 << 20 };
    unsigned char *a = area_new();
    int fd = open("straight", O_RDWR | O_CREAT | O_EXCL | O_DIRECT, 0600), plain = open("straight", O_RDWR);
    if (!a || (fd < 0 && errno == EINVAL)) return;
    CHECK(fd >= 0 && plain >= 0);
    uint64_t size = 0;
    memset(shadow, 0, MOST + BUF);
    seed = 77;
    for (int i = 0; i < 900; i++) {
        uint64_t off = rnd(MOST / 4096) * 4096ull, n = (1 + rnd(rnd(4) ? 8 : 250)) * 4096ull, at = rnd(8) * 4096;
        int how = (int)rnd(10);
        if (how == 0) off += rnd(4096), n -= rnd(4095), at += rnd(4096); /* as it comes */
        if (how == 1) n -= rnd(4095);                                    /* the end is not whole */
        if (off > size && rnd(3)) off = size / 4096 * 4096;              /* mostly at the end, so that there are not only holes */
        if (how < 7) {
            fill(a + at, off, n, (uint32_t)i);
            ssize_t r = pwrite(how == 2 ? plain : fd, a + at, n, (off_t)off);
            if (r == -1 && errno == EINVAL && how < 2) continue; /* (Linux takes only what is whole) */
            CHECK(r == (ssize_t)n);
            fill(shadow + off, off, n, (uint32_t)i);
            if (off + n > size) size = off + n;
        } else if (how == 7) {
            uint64_t to = rnd(3) ? size : rnd((uint32_t)size + 1);
            CHECK(!ftruncate(fd, (off_t)to));
            if (to < size) memset(shadow + to, 0, size - to);
            size = to;
        } else {
            uint64_t want = off >= size ? 0 : n < size - off ? n : size - off;
            ssize_t r = pread(how == 8 ? plain : fd, a + at, n, (off_t)off);
            CHECK(r == (ssize_t)want && !memcmp(a + at, shadow + off, want));
        }
        if (i % 50 == 0) CHECK(!fsync(plain));
    }
    struct stat st;
    CHECK(!fstat(fd, &st) && (uint64_t)st.st_size == size);
    for (uint64_t off = 0; off < size; off += BUF) {
        uint64_t n = size - off < BUF ? size - off : BUF;
        CHECK(pread(plain, a, BUF, (off_t)off) == (ssize_t)n && !memcmp(a, shadow + off, n));
    }
    /* cut inside a block, and longer again by a write further on: what was cut off is not there any more */
    fill(a, 0, 65536, 6);
    CHECK(!ftruncate(fd, 0) && pwrite(fd, a, 65536, 0) == 65536 && !ftruncate(fd, 5000) && pwrite(fd, a, 4096, 16384) == 4096);
    CHECK(pread(plain, buf, 65536, 0) == 20480 && same(buf, 0, 5000, 6) && zeroes(buf + 5000, 11384) && same(buf + 16384, 0, 4096, 6));
    /* from memory that may only be read, from the program itself, and from none */
    fill(a, 0, 65536, 8);
    CHECK(!ftruncate(fd, 0) && !mprotect(a, 32768, PROT_READ) && pwrite(fd, a, 65536, 0) == 65536);
    const unsigned char *self = (const unsigned char *)((uintptr_t)direct_write & ~4095ul);
    CHECK(pwrite(fd, self, 4096, 65536) == 4096 && pread(plain, buf, 69632, 0) == 69632 && same(buf, 0, 65536, 8) && !memcmp(buf + 65536, self, 4096));
    CHECK(!munmap(a + 32768, 4096) && pwrite(fd, a, 65536, 4096) == 32768 && pwrite(fd, a + 32768, 4096, 0) == -1 && errno == EFAULT);
    CHECK(pread(plain, buf, 69632, 0) == 69632 && same(buf, 0, 4096, 8) && same(buf + 4096, 0, 32768, 8) && same(buf + 36864, 36864, 28672, 8));
    CHECK(!munmap(a, 32768) && !munmap(a + 36864, AREA - 36864) && !close(plain) && !close(fd));
    CHECK((fd = open("straight", O_WRONLY | O_SYNC)) >= 0 && write(fd, buf, 5000) == 5000 && !close(fd) && !unlink("straight"));
}
/* Several write to one file at once like that, each to parts of his own, and then read them through the cache, while others go through all of it from
   end to end and fill the cache with it: what has been written is what is read, always. */
enum { OVERS = 4, TILE = 32768, TILES = 128 };
static void *over(void *arg)
{
    unsigned me = (unsigned)(uintptr_t)arg, x = me * 7919 + 1;
    int fd = open("over", O_RDWR | O_DIRECT), plain = open("over", O_RDONLY);
    unsigned char *a = area_new();
    for (int i = 0; a && i < 600; i++) {
        x = x * 1103515245 + 12345;
        off_t off = (off_t)((x >> 8) % (TILES / OVERS) * OVERS + me) * TILE;
        fill(a, (uint64_t)off, TILE, (uint32_t)i); /* twice, as only what the cache does not have is written along with others */
        if (pwrite(fd, a + 2 * TILE, TILE, off) != TILE || pwrite(fd, a, TILE, off) != TILE || pread(plain, a + TILE, TILE, off) != TILE || memcmp(a, a + TILE, TILE)) {
            CHECK(!"what was written over is what is read");
            break;
        }
    }
    if (a) munmap(a, AREA);
    close(fd), close(plain);
    return NULL;
}
static void *through(void *arg)
{
    int fd = open("over", O_RDONLY);
    static _Thread_local unsigned char b[65536];
    (void)arg;
    while (flowing)
        for (off_t off = 0; pread(fd, b, sizeof b, off) > 0;) off += sizeof b;
    close(fd);
    return NULL;
}
static void overs(void)
{
    pthread_t t[OVERS], u[2];
    int fd = open("over", O_RDWR | O_CREAT | O_EXCL, 0600), d = open("over", O_RDONLY | O_DIRECT);
    if (d < 0 && errno == EINVAL) return;
    for (int i = 0; i < TILES * TILE / BUF; i++) CHECK(write(fd, buf, BUF) == BUF);
    CHECK(!fsync(fd));
    flowing = 1;
    for (int i = 0; i < 2; i++) CHECK(!pthread_create(&u[i], NULL, through, NULL));
    for (int i = 0; i < OVERS; i++) CHECK(!pthread_create(&t[i], NULL, over, (void *)(uintptr_t)i));
    for (int i = 0; i < OVERS; i++) CHECK(!pthread_join(t[i], NULL));
    flowing = 0;
    for (int i = 0; i < 2; i++) CHECK(!pthread_join(u[i], NULL));
    unsigned char *a = area_new(); /* the cache and the disk have the same */
    for (int i = 0; a && i < TILES * TILE / BUF; i++) CHECK(pread(fd, buf, BUF, i * BUF) == BUF && !fsync(fd) && pread(d, a, BUF, i * BUF) == BUF && !memcmp(a, buf, BUF));
    if (a) munmap(a, AREA);
    CHECK(!close(fd) && !close(d) && !unlink("over"));
}
/* The memory that a disk is reading from is given back meanwhile: only what the program had there gets into the file. */
static void *giver(void *arg)
{
    int fd = open("given", O_WRONLY | O_DIRECT);
    (void)arg;
    for (int i = 0; fd >= 0 && flowing; i++) {
        unsigned char *p = lent;
        if (p && pwrite(fd, p, 4 << 20, (off_t)(i % 2) << 22) == 0) break;
    }
    if (fd >= 0) close(fd);
    return NULL;
}
static void given(void)
{
    pthread_t t;
    int fd = open("given", O_RDWR | O_CREAT | O_EXCL, 0600);
    memset(buf, 0x5a, BUF);
    for (int i = 0; i < 8; i++) CHECK(write(fd, buf, BUF) == BUF);
    flowing = 1;
    CHECK(!fsync(fd) && !pthread_create(&t, NULL, giver, NULL));
    for (int i = 0; i < 40 && !failed; i++) {
        unsigned char *p = area_new(), *q;
        if (!p) break;
        memset(p, 0x5a, AREA);
        lent = p;
        struct timespec ts = {0, 300000 + i % 7 * 400000};
        nanosleep(&ts, NULL);
        lent = NULL;
        CHECK(mmap(p, AREA, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == p);
        if ((q = area_new())) memset(q, 0xa5, AREA), munmap(q, AREA);
        CHECK(!munmap(p, AREA));
    }
    flowing = 0;
    CHECK(!pthread_join(t, NULL));
    for (int i = 0; i < 8; i++) {
        CHECK(pread(fd, buf, BUF, i * BUF) == BUF);
        for (size_t k = 0; k < BUF; k++)
            if (buf[k] != 0x5a) {
                CHECK(!"only what the program had there is in the file");
                break;
            }
    }
    CHECK(!close(fd) && !unlink("given"));
}
static void taken(void)
{
    pthread_t t[2];
    flowing = 1;
    for (int i = 0; i < 2; i++) CHECK(!pthread_create(&t[i], NULL, lender, NULL));
    for (int i = 0; i < 60 && failed < 20; i++) {
        unsigned char *p = area_new(), *q;
        if (!p) break;
        lent = p;
        struct timespec ts = {0, 300000 + i % 7 * 400000};
        nanosleep(&ts, NULL);
        lent = NULL;
        CHECK(mmap(p, AREA, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == p); /* gone, and the address is nobody else's */
        if ((q = area_new())) {
            nanosleep(&ts, NULL);
            CHECK(zeroes(q, AREA) && !munmap(q, AREA));
        }
        CHECK(!munmap(p, AREA));
    }
    flowing = 0;
    for (int i = 0; i < 2; i++) CHECK(!pthread_join(t[i], NULL));
}

static uint64_t space(void) /* free, in KiB */
{
    struct statvfs s;
    CHECK(!statvfs(".", &s));
    return s.f_bavail * (s.f_frsize / 1024);
}
static void full(void) /* until there is no more; what is there stays right, and room given up can be used again */
{
    uint64_t before = space(), sizes[2] = {0, 0};
    for (int round = 0; round < 2; round++) {
        int fd = open("full", O_RDWR | O_CREAT | O_EXCL, 0600);
        ssize_t r;
        CHECK(fd >= 0);
        fill(buf, 0, BUF, 99);
        while ((r = write(fd, buf, BUF)) > 0) sizes[round] += (uint64_t)r;
        CHECK(r == -1 && errno == ENOSPC && !fsync(fd));
        CHECK(sizes[round] / 1024 + 20480 > before && space() < 8192);
        int fd2 = open("more", O_WRONLY | O_CREAT, 0600);
        CHECK(fd2 >= 0 && write(fd2, buf, BUF) < BUF && !close(fd2) && !unlink("more")); /* (there may be some room yet, but not that much) */
        for (uint64_t off = 0; off < sizes[round]; off += (uint64_t)r) {
            r = pread(fd, buf, BUF, (off_t)off);
            CHECK(r > 0 && same(buf, 0, (size_t)r, 99));
            if (r <= 0) break;
        }
        CHECK(!close(fd) && !unlink("full"));
    }
    sync();
    CHECK(space() + 20480 > before);
}

/* What fstrim does: the disk is told of all that is free. Bytes, or -1 */
static int64_t trim(int fd, uint64_t from, uint64_t len, uint64_t least)
{
    uint64_t a[3] = {from, len, least};
    return ioctl(fd, FITRIM, a) ? -1 : (int64_t)a[1];
}
static void trims(void)
{
    struct statvfs s;
    int fd = open(".", O_RDONLY);
    CHECK(fd >= 0);
    sync();
    int64_t all = trim(fd, 0, ~0ull, 0);
    if (all < 0 && errno == EOPNOTSUPP) printf("disk: it has no use for trims\n"); /* (a disk need not) */
    else {
        CHECK(!statvfs(".", &s));
        int64_t size = (int64_t)(s.f_blocks * s.f_frsize), left = (int64_t)(s.f_bfree * s.f_frsize);
        CHECK(all > left - (4 << 20) && all <= left + (1 << 20)); /* (what is free in pieces smaller than the disk's unit is not told) */
        CHECK(trim(fd, (uint64_t)size, 1 << 20, 0) == -1 && errno == EINVAL && trim(fd, 0, 100, 0) == -1 && errno == EINVAL);
        CHECK(trim(fd, 0, ~0ull, (uint64_t)size) == 0); /* no run is that long */
        int64_t a = trim(fd, 0, (uint64_t)size / 3 + 1000, 0), b = trim(fd, (uint64_t)size / 3 + 1000, ~0ull, 0); /* (the block that this cuts is in neither) */
        CHECK(a >= 0 && a <= size / 3 + 1000 && b >= 0 && a + b <= all + (1 << 20) && a + b >= all - (2 << 20));
        printf("disk: trimmed, %lld of %lld MiB\n", (long long)all >> 20, (long long)size >> 20);
    }
    CHECK(!close(fd));
}

/* The disk is nearly full, and a file that needs most of what is left is made and removed again and again: there is always room for the next
   one, also when what the last one had is just being given back, or the disk is being told that it is free, by threads that do nothing but that. */
static void *syncing(void *arg)
{
    (void)arg;
    while (flowing) sync();
    return NULL;
}
static void *trimming(void *arg)
{
    (void)arg;
    int fd = open(".", O_RDONLY);
    while (flowing && trim(fd, 0, ~0ull, 0) >= 0) {}
    close(fd);
    return NULL;
}
static void room(void)
{
    enum { ROOM = 12 << 20, ONE = 8 << 20 };
    int most = open("most", O_RDWR | O_CREAT | O_EXCL, 0600);
    uint64_t size = 0;
    ssize_t r;
    pthread_t t, u;
    CHECK(most >= 0);
    while ((r = write(most, buf, BUF)) > 0) size += (uint64_t)r;
    CHECK(r == -1 && errno == ENOSPC && size > ROOM && !ftruncate(most, (off_t)size - ROOM));
    sync();
    flowing = 1;
    CHECK(!pthread_create(&t, NULL, syncing, NULL) && !pthread_create(&u, NULL, trimming, NULL));
    for (int i = 0; i < 40 && !failed; i++) {
        int fd = open("one", O_WRONLY | O_CREAT | O_EXCL, 0600);
        for (uint64_t at = 0; at < ONE; at += BUF) CHECK(write(fd, buf, BUF) == BUF);
        CHECK(fd >= 0 && !close(fd) && !unlink("one"));
    }
    flowing = 0;
    CHECK(!pthread_join(t, NULL) && !pthread_join(u, NULL) && !close(most) && !unlink("most"));
    sync();
}

int main(int argc, char **argv)
{
    struct stat st;
    int fd;
    if (argc < 2 || chdir(argv[1]) || !(shadow = malloc(SHADOW))) {
        printf("disk: no directory to work in\n");
        return 2;
    }
    umask(0);
    double t0 = now();
    if (!stat("kept", &st)) {
        double t1 = now();
        big_check();
        double t2 = now();
        direct(), split(), library("library"), taken(), direct_write(), overs(), given(), crowd();
        sparse(0), mess_check(mess(-1)), small_check(1);
        for (int i = 0; i < WRITERS; i++) {
            char name[32];
            size_t n = (size_t)(1000 + (ROUNDS - 1) * 1500 + i);
            sprintf(name, "w%d", i);
            CHECK((fd = open(name, O_RDONLY)) >= 0 && read(fd, buf, BUF) == (ssize_t)n && same(buf, 0, n, ROUNDS - 1) && !close(fd) && !unlink(name));
        }
        CHECK(!unlink("big") && !unlink("sparse") && !unlink("mess") && !unlink("kept"));
        flow(), gone(), trims();
        if (!failed) printf("disk: ok, all as it was left (%d MiB read in %.0f ms)\n", BIG >> 20, (t2 - t1) * 1000);
        return failed ? 1 : 0;
    }
    big_write();
    double t1 = now();
    big_check(), sparse(1), direct(), direct_write(), overs(), crowd();
    CHECK((fd = open("mess", O_RDWR | O_CREAT | O_EXCL, 0600)) >= 0);
    uint64_t size = mess(fd);
    CHECK(!close(fd));
    mess_check(size);
    small_make(), small_check(0);
    pthread_t t[WRITERS];
    for (int i = 0; i < WRITERS; i++) CHECK(!pthread_create(&t[i], NULL, writer, (void *)(intptr_t)i));
    for (int i = 0; i < WRITERS; i++) CHECK(!pthread_join(t[i], NULL));
    flow(), gone(), full(), room(), trims();
    big_check(), mess_check(size), small_check(0);
    CHECK(rename("big", "/tmp/big") == -1 && errno == EXDEV && link("big", "/tmp/big") == -1 && errno == EXDEV);
    CHECK((fd = open("kept", O_WRONLY | O_CREAT, 0600)) >= 0 && !fsync(fd) && !close(fd));
    if (!failed) printf("disk: ok, left for the next start (%d MiB written in %.0f ms, all in %.1f s)\n", BIG >> 20, (t1 - t0) * 1000, now() - t0);
    return failed ? 1 : 0;
}
