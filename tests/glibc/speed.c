/* How fast a volume is: `speed DIR [MiB]` writes a file of that size there (256), reads it by one reader from start to end, by one
   that wants it straight in its memory (O_DIRECT), by eight that each have a part of it, and by as many that want 4 KiB here and
   there, writes one straight from its memory, over the first, and here and there in it by eight, and removes them. What is read has to come from the disk, so the file should be larger than the memory for the disks'
   contents: cache=16 on the command line, say. Then how fast what is in memory is read, 4 KiB here and there: by one, and by one for
   each processor, everybody in a small file of his own. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#ifndef O_DIRECT
#define O_DIRECT 040000
#endif

enum { READERS = 8, BUF = 1 << 20, PAGE = 4096, WANTED = 500 };
static int fd, dfd, scattered;
static uint64_t size;
static uint64_t word(uint64_t at) { return at * 0x9e3779b97f4a7c15u ^ at >> 7; }
static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
static uint64_t part(int fd, unsigned char *b, uint64_t from, uint64_t to) /* what was wrong */
{
    uint64_t bad = 0;
    for (uint64_t n; from < to; from += n) {
        n = to - from < BUF ? to - from : BUF;
        if (pread(fd, b, n, (off_t)from) != (ssize_t)n) return bad + 1;
        for (uint64_t i = 0; i < n; i += PAGE) bad += *(uint64_t *)(b + i) != word(from + i);
    }
    return bad;
}
static void *reader(void *arg)
{
    uint64_t me = (uint64_t)(uintptr_t)arg, bad = 0, x = me * 977 + 1;
    unsigned char *b = malloc(BUF);
    if (!b) return (void *)1;
    if (!scattered) bad = part(fd, b, size / READERS * me, size / READERS * (me + 1));
    for (int i = 0; scattered && i < WANTED; i++) {
        uint64_t at = (x = x * 6364136223846793005u + 1442695040888963407u) % (size / PAGE) * PAGE;
        bad += pread(fd, b, PAGE, (off_t)at) != PAGE || *(uint64_t *)b != word(at);
    }
    free(b);
    return (void *)(uintptr_t)bad;
}
static void *over(void *arg)
{
    uint64_t x = (uint64_t)(uintptr_t)arg * 977 + 1, bad = 0;
    unsigned char *b = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (b == MAP_FAILED) return (void *)1;
    memset(b, 9, PAGE);
    for (int i = 0; i < WANTED; i++) bad += pwrite(dfd, b, PAGE, (off_t)((x = x * 6364136223846793005u + 1442695040888963407u) % (size / PAGE) * PAGE)) != PAGE;
    return (void *)(uintptr_t)bad;
}
enum { SMALL = 1 << 20 };
static atomic_int go;
static atomic_ulong times;
static void *from_memory(void *arg)
{
    char name[32];
    unsigned char b[PAGE];
    uint64_t me = (uint64_t)(uintptr_t)arg, bad = 0, x = me * 977 + 1, n = 0;
    snprintf(name, sizeof name, "speed.%u", (unsigned)me);
    int f = open(name, O_RDWR | O_CREAT | O_TRUNC, 0600);
    memset(b, 0, PAGE);
    for (uint64_t at = 0; at < SMALL; at += PAGE) *(uint64_t *)b = word(at + me), bad += write(f, b, PAGE) != PAGE;
    bad += fsync(f) != 0;
    for (atomic_fetch_sub(&go, 1); atomic_load(&go) > 0;) sched_yield();
    for (double end = now() + 1; now() < end;)
        for (int i = 0; i < 64; i++, n++) {
            uint64_t at = (x = x * 6364136223846793005u + 1442695040888963407u) >> 32, o = at % (SMALL / PAGE) * PAGE;
            bad += pread(f, b, PAGE, (off_t)o) != PAGE || *(uint64_t *)b != word(o + me);
        }
    atomic_fetch_add(&times, n);
    close(f), unlink(name);
    return (void *)(uintptr_t)bad;
}
static uint64_t together(int n, void *(*what)(void *))
{
    pthread_t t[64];
    uint64_t bad = 0;
    for (uintptr_t i = 0; i < (uintptr_t)n; i++)
        if (pthread_create(&t[i], NULL, what, (void *)i)) exit(2);
    for (int i = 0; i < n; i++) {
        void *r;
        pthread_join(t[i], &r);
        bad += (uint64_t)(uintptr_t)r;
    }
    return bad;
}

int main(int argc, char **argv)
{
    unsigned char *b = mmap(NULL, BUF, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); /* (at the start of a page) */
    if (argc < 2 || b == MAP_FAILED || chdir(argv[1]) || (fd = open("speed.tmp", O_RDWR | O_CREAT | O_TRUNC, 0600)) < 0) {
        printf("speed: no directory to work in\n");
        return 2;
    }
    size = (uint64_t)(argc > 2 ? atoi(argv[2]) : 256) << 20;
    double mib = (double)(size >> 20), t[6];
    uint64_t bad = 0;
    memset(b, 7, BUF);
    t[0] = now();
    for (uint64_t at = 0; at < size; at += BUF) {
        for (uint64_t i = 0; i < BUF; i += PAGE) *(uint64_t *)(b + i) = word(at + i);
        bad += write(fd, b, BUF) != BUF;
    }
    bad += fsync(fd) != 0;
    t[1] = now();
    bad += part(fd, b, 0, size);
    t[2] = now();
    bad += (dfd = open("speed.tmp", O_RDONLY | O_DIRECT)) < 0 || part(dfd, b, 0, size);
    t[3] = now();
    bad += together(READERS, reader);
    t[4] = now();
    scattered = 1, bad += together(READERS, reader);
    t[5] = now();
    int wfd = open("speed.tmp", O_WRONLY | O_DIRECT), nfd = open("speed.new", O_WRONLY | O_CREAT | O_TRUNC | O_DIRECT, 0600);
    bad += wfd < 0 || nfd < 0;
    double s[4];
    s[0] = now();
    for (uint64_t at = 0; at < size; at += BUF) bad += write(nfd, b, BUF) != BUF;
    bad += fsync(nfd) != 0;
    s[1] = now();
    for (uint64_t at = 0; at < size; at += BUF) bad += write(wfd, b, BUF) != BUF;
    bad += fsync(wfd) != 0;
    s[2] = now();
    close(nfd), unlink("speed.new");
    dfd = wfd, bad += together(READERS, over);
    s[3] = now();
    unlink("speed.tmp");
    printf("speed: straight: MiB/s: %.0f written, %.0f written over; %.0f times 4 KiB a second by %d\n", mib / (s[1] - s[0]), mib / (s[2] - s[1]), READERS * WANTED / (s[3] - s[2]), READERS);
    printf("speed: MiB/s: %.0f written, %.0f read, %.0f straight, %.0f read by %d; %.0f times 4 KiB a second by %d\n", mib / (t[1] - t[0]), mib / (t[2] - t[1]), mib / (t[3] - t[2]), mib / (t[4] - t[3]),
           READERS, READERS * WANTED / (t[5] - t[4]), READERS);
    int cpus = (int)sysconf(_SC_NPROCESSORS_ONLN);
    if (cpus > 64) cpus = 64;
    atomic_store(&go, 1), bad += together(1, from_memory);
    unsigned long one = atomic_exchange(&times, 0);
    atomic_store(&go, cpus), bad += together(cpus, from_memory);
    printf("speed: from memory: %lu times 4 KiB a second by 1, %lu by %d\n", one, atomic_load(&times), cpus);
    if (bad) printf("speed: FAILED: %lu mistakes\n", (unsigned long)bad);
    return bad != 0;
}
