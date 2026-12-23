/* For memory.c, of a file in memory, and disk.c, of one on a volume. */
/* A file that many map for themselves, as they do a library: all see what is in it and nobody what another writes, and it is in memory once. */
#define LIB (8u << 20)
static uint64_t word(uint64_t at, uint64_t salt) { return (at + salt) * 0x9e3779b97f4a7c15 + 1; }
static int holds(const char *p, uint64_t off, uint64_t n, uint64_t salt)
{
    for (uint64_t i = 0; i < n; i += 4096)
        if (*(const uint64_t *)(p + i) != word(off + i, salt)) return 0;
    return 1;
}
static void put_words(int fd, uint64_t salt)
{
    static char b[1 << 20];
    for (uint64_t off = 0; off < LIB; off += sizeof b) {
        for (uint64_t i = 0; i < sizeof b; i += 4096) *(uint64_t *)(b + i) = word(off + i, salt);
        CHECK(pwrite(fd, b, sizeof b, (off_t)off) == sizeof b);
    }
    CHECK(pwrite(fd, "the end", 7, LIB) == 7);
}
static long left(void) /* KiB of memory */
{
    long all, k = 0;
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f || fscanf(f, "MemTotal: %ld kB MemFree: %ld kB", &all, &k) != 2) k = 0;
    if (f) fclose(f);
    return k;
}
static void library(const char *name)
{
    enum { R = PROT_READ, RW = PROT_READ | PROT_WRITE, KIDS = 24, MB = 1 << 20 };
    int fd = open(name, O_RDWR | O_CREAT | O_TRUNC, 0700), ro, st, go[2], up[2];
    char *a, *b, *c, x;
    pid_t kid[KIDS];
    CHECK(fd >= 0 && (ro = open(name, O_RDONLY)) >= 0);
    put_words(fd, 1);
    CHECK((a = mmap(NULL, LIB + 8192, R, MAP_PRIVATE, ro, 0)) != MAP_FAILED && holds(a, 0, LIB, 1) && !memcmp(a + LIB, "the end", 8) && !a[LIB + 4095]);
    CHECK((b = mmap(NULL, LIB, RW, MAP_PRIVATE, ro, 0)) != MAP_FAILED && holds(b, 0, LIB, 1)); /* (to write to one's own copy needs no right to the file) */
    CHECK((c = mmap(NULL, MB + 5 * 4096, R | PROT_EXEC, MAP_PRIVATE, ro, 3 * 4096)) != MAP_FAILED && holds(c, 3 * 4096, MB, 1));
    /* what is written is one's own, whichever way it comes to be allowed */
    *(uint64_t *)(b + 3 * 4096) = 7, *(uint64_t *)(b + 5 * MB) = 8;
    CHECK(!mprotect(c, 4096, RW) && (*(uint64_t *)c = 9) && holds(a, 0, LIB, 1) && *(uint64_t *)(b + 3 * 4096) == 7 && holds(c + 4096, 4 * 4096, MB, 1));
    uint64_t w;
    CHECK(pread(ro, &w, 8, 3 * 4096) == 8 && w == word(3 * 4096, 1) && pread(ro, b + 4 * 4096 + 1, 100, 0) == 100 && holds(a, 0, LIB, 1));
    /* the kernel reads from it, too */
    CHECK(!pipe(go) && write(go[1], a + LIB, 7) == 7 && read(go[0], b + 9000, 7) == 7 && !memcmp(b + 9000, "the end", 7) && !close(go[0]) && !close(go[1]));
    /* many processes: hardly more memory than one */
    long before = left();
    CHECK(!pipe(go) && !pipe(up));
    for (int i = 0; i < KIDS; i++)
        if (!(kid[i] = fork())) {
            char *m = mmap(NULL, LIB, i % 2 ? R : RW, MAP_PRIVATE, ro, 0);
            int ok = m != MAP_FAILED && holds(m, 0, LIB, 1);
            if (ok && !(i % 2)) *(uint64_t *)(m + (size_t)i * 4096) = 3;
            close(go[1]);
            if (write(up[1], ok ? "y" : "n", 1) != 1 || read(go[0], &x, 1)) _exit(1);
            _exit(!(ok && (i % 2 || *(uint64_t *)(m + (size_t)i * 4096) == 3) && holds(m + MB, MB, LIB - MB, 1)));
        }
    for (int i = 0; i < KIDS; i++) CHECK(read(up[0], &x, 1) == 1 && x == 'y');
    CHECK(!before || before - left() < 48 * 1024); /* of 192 MiB */
    CHECK(!close(go[1]));
    for (int i = 0; i < KIDS; i++) CHECK(kid[i] > 0 && waitpid(kid[i], &st, 0) == kid[i] && !st);
    CHECK(!close(go[0]) && !close(up[0]) && !close(up[1]) && !munmap(c, MB + 5 * 4096));
    /* it changes, by a write, by being cut off and by another in its place: who maps it from then on has what is in it then */
    CHECK(pwrite(fd, "new", 4, 2 * MB) == 4 && (c = mmap(NULL, LIB, R, MAP_PRIVATE, ro, 0)) != MAP_FAILED && !strcmp(c + 2 * MB, "new") && holds(c, 0, 2 * MB, 1) && !munmap(c, LIB));
    CHECK(*(uint64_t *)(b + 5 * MB) == 8 && !munmap(a, LIB + 8192));
    CHECK(!ftruncate(fd, MB + 8) && !ftruncate(fd, LIB) && (c = mmap(NULL, LIB, R, MAP_PRIVATE, ro, 0)) != MAP_FAILED && holds(c, 0, MB + 1, 1) && !c[MB + 4096] && !c[LIB - 1] && !munmap(c, LIB));
    put_words(fd, 2);
    CHECK((c = mmap(NULL, LIB, R, MAP_PRIVATE, ro, 0)) != MAP_FAILED && holds(c, 0, LIB, 2) && !unlink(name) && !close(fd) && !close(ro) && holds(c, 0, LIB, 2));
    CHECK(!munmap(b, LIB) && !munmap(c, LIB));
}
