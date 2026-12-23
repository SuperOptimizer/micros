/* Files mapped shared: `shared DIR`, a directory on a disk. What is written through a mapping is what everybody reads, by whatever way and in
   whichever process, and is on the disk after msync. DIR/shared-kept is left by one run for the next, which may be after a restart, to check.
   Says "shared: ok, ..." and exits with 0, or says what failed. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "lacks.h"
enum { FUTEX_WAIT, FUTEX_WAKE }; /* linux/futex.h's, for any process that has the word */
#ifndef O_DIRECT
#define O_DIRECT 040000
#endif

static int failed;
#define CHECK(x) ((x) ? (void)0 : bad(#x, __LINE__))
static void bad(const char *what, int line)
{
    if (failed++ < 8) printf("shared: FAILED %s (line %d, errno %d)\n", what, line, errno);
}
enum { P = 4096, RW = PROT_READ | PROT_WRITE };
static sigjmp_buf back;
static volatile int came;
static void on_bus(int sig, siginfo_t *i, void *u)
{
    (void)i, (void)u;
    came = sig;
    siglongjmp(back, 1);
}
static int hit(volatile char *p, int write) /* the signal that touching it brings, or 0 */
{
    came = 0;
    if (!sigsetjmp(back, 1)) {
        if (write) *p = 1;
        else (void)*p;
    }
    return came;
}
static int all(const char *p, char c, size_t n)
{
    while (n && *p == c) p++, n--;
    return !n;
}
static int file(const char *name, off_t size)
{
    int fd = open(name, O_RDWR | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0 && !ftruncate(fd, size));
    return fd;
}
static int child(int pid)
{
    int st;
    return waitpid(pid, &st, 0) == pid && WIFEXITED(st) && !WEXITSTATUS(st);
}
static char big[64 * P] __attribute__((aligned(4096)));

static void same(void) /* mapping, read and write see one another */
{
    char b[P];
    struct stat st, su;
    int fd = file("sh-a", 5 * P + 100);
    char *m = mmap(0, 6 * P, RW, MAP_SHARED, fd, 0), *r = mmap(0, 2 * P, PROT_READ, MAP_SHARED, fd, P);
    CHECK(m != MAP_FAILED && r != MAP_FAILED);
    CHECK(all(m, 0, 6 * P) && !fstat(fd, &st));
    nanosleep(&(struct timespec){0, 20000000}, 0);
    memset(m + P, 'x', P), strcpy(m + 2 * P - 3, "hello");
    CHECK(pread(fd, b, P, P) == P && all(b, 'x', P - 3) && !memcmp(b + P - 3, "hel", 3));
    CHECK(!memcmp(r + P - 3, "hello", 6));
    CHECK(pwrite(fd, "world", 5, 2 * P + 10) == 5 && !memcmp(m + 2 * P + 10, "world", 5) && !memcmp(r + P + 10, "world", 5));
    CHECK(!msync(m, 6 * P, MS_SYNC) && !fstat(fd, &su) && su.st_size == 5 * P + 100);
    CHECK(su.st_mtim.tv_sec > st.st_mtim.tv_sec || su.st_mtim.tv_nsec > st.st_mtim.tv_nsec);
    m[P] = 'y'; /* and again, once it has been written there */
    CHECK(r[0] == 'y' && pread(fd, b, 1, P) == 1 && *b == 'y' && !fsync(fd));
    m[P] = 'z';
    CHECK(!fdatasync(fd) && r[0] == 'z');
    CHECK(!close(fd) && !munmap(m + P, P) && hit(m + P, 0) == SIGSEGV); /* the file closed, a hole in the middle */
    m[0] = '0', m[2 * P] = '2';
    CHECK((fd = open("sh-a", O_RDONLY)) >= 0 && pread(fd, b, 1, 0) == 1 && *b == '0' && pread(fd, b, 1, 2 * P) == 1 && *b == '2');
    CHECK(mmap(0, P, RW, MAP_SHARED, fd, 0) == MAP_FAILED && errno == EACCES);
    char *l = mmap(0, P, PROT_READ, MAP_SHARED, fd, 0);
    CHECK(l != MAP_FAILED && mprotect(l, P, RW) == -1 && errno == EACCES && *l == '0' && !munmap(l, P));
    CHECK(!mprotect(m, P, PROT_READ) && hit(m, 1) == SIGSEGV && !mprotect(m, P, PROT_NONE) && hit(m, 0) == SIGSEGV && !mprotect(m, P, RW) && *m == '0' && !hit(m, 1));
    CHECK(pread(fd, b, 1, 0) == 1 && *b == 1);
    CHECK(!madvise(m + 2 * P, P, MADV_DONTNEED) && m[2 * P] == '2'); /* not zeroes: it is the file's */
    char *v = mmap(0, P, RW, MAP_PRIVATE, fd, 2 * P);
    CHECK(v != MAP_FAILED && *v == '2' && (*v = '3') && m[2 * P] == '2' && !munmap(v, P));
    CHECK(!munmap(m, P) && !munmap(m + 2 * P, 4 * P) && !munmap(r, 2 * P) && !close(fd) && !unlink("sh-a"));
}
static void ends(void) /* the end of the file moves */
{
    char b[P];
    int fd = file("sh-b", 3 * P + 10);
    char *m = mmap(0, 8 * P, RW, MAP_SHARED, fd, 0);
    memset(m, 'a', 3 * P + 10);
    CHECK(m[3 * P + 10] == 0 && hit(m + 4 * P, 0) == SIGBUS && hit(m + 4 * P, 1) == SIGBUS);
    CHECK(!ftruncate(fd, P + 5) && hit(m + 2 * P, 0) == SIGBUS && hit(m + 3 * P, 1) == SIGBUS && m[P + 4] == 'a' && all(m + P + 5, 0, P - 5));
    CHECK(!ftruncate(fd, 6 * P) && all(m + P + 5, 0, 5 * P - 5) && hit(m + 6 * P, 0) == SIGBUS);
    m[5 * P] = 'b';
    CHECK(pread(fd, b, P, 5 * P) == P && *b == 'b' && all(b + 1, 0, P - 1));
    CHECK(!ftruncate(fd, 5 * P + 7) && (memset(m + 5 * P, 'c', P), !fsync(fd))); /* what is after the end is nobody's, and not there when the file grows */
    CHECK(!ftruncate(fd, 6 * P) && all(m + 5 * P, 'c', 7) && all(m + 5 * P + 7, 0, P - 7));
    CHECK(!ftruncate(fd, 5 * P + 7) && (memset(m + 5 * P + 7, 'd', P - 7), pwrite(fd, "e", 1, 5 * P + 20) == 1));
    CHECK(pread(fd, b, P, 5 * P) == 21 && all(b, 'c', 7) && all(b + 7, 0, 13) && b[20] == 'e');
    CHECK(hit(m + 6 * P, 0) == SIGBUS && pread(fd, m + 6 * P, P, 0) == -1 && errno == EFAULT); /* and for the kernel */
    CHECK(pwrite(fd, m + 7 * P, P, 0) == -1 && errno == EFAULT);
    CHECK(!munmap(m, 8 * P) && !close(fd) && !unlink("sh-b"));
}
static void holes(void)
{
    enum { N = 400 };
    char b[P];
    struct stat st;
    int fd = file("sh-c", (off_t)N * 16 * P);
    char *m = mmap(0, (size_t)N * 16 * P, RW, MAP_SHARED, fd, 0);
    for (int i = 0; i < N; i++) CHECK(!m[(size_t)i * 16 * P]);
    for (int i = 0; i < N; i += 2) memset(m + (size_t)i * 16 * P, i % 127 + 1, P);
    CHECK(!msync(m, (size_t)N * 16 * P, MS_SYNC) && !fstat(fd, &st) && st.st_blocks >= N / 2 * 8 && st.st_blocks < N * 8 * 8);
    for (int i = 0; i < N; i++) CHECK(pread(fd, b, P, (off_t)i * 16 * P) == P && all(b, (char)(i % 2 ? 0 : i % 127 + 1), P));
    CHECK(!munmap(m, (size_t)N * 16 * P) && !close(fd) && !unlink("sh-c"));
}
typedef struct {
    atomic_int who, fast;
    int count;
} Common;
static void apart(void) /* several processes, that have it from fork and by themselves */
{
    enum { ROUNDS = 300 };
    int fd = file("sh-d", 3 * P);
    Common *c = mmap(0, 3 * P, RW, MAP_SHARED, fd, 0);
    int kids[2];
    for (int k = 0; k < 2; k++)
        if (!(kids[k] = fork())) {
            Common *d = c;
            if (k) { /* somewhere else, by its name */
                int f = open("sh-d", O_RDWR);
                d = mmap(0, P, RW, MAP_SHARED, f, 0);
                if (d == MAP_FAILED || munmap(c, 3 * P)) _exit(1);
            }
            for (int i = 0; i < ROUNDS; i++) {
                while (atomic_load(&d->who) != k) syscall(SYS_futex, &d->who, FUTEX_WAIT, !k, 0, 0, 0);
                d->count++, atomic_store(&d->who, !k);
                syscall(SYS_futex, &d->who, FUTEX_WAKE, 1, 0, 0, 0);
                for (int j = 0; j < 50; j++) atomic_fetch_add(&d->fast, 1);
            }
            _exit(0);
        }
    for (int i = 0; i < 20; i++) CHECK(!msync(c, 3 * P, MS_SYNC)); /* what is changed while it is written is not lost */
    CHECK(child(kids[0]) && child(kids[1]) && c->count == 2 * ROUNDS && atomic_load(&c->fast) == 2 * ROUNDS * 50);
    char *m = (char *)c;
    CHECK(!madvise(m + P, P, MADV_DONTFORK));
    m[P] = 1, m[2 * P] = 2;
    int pid = fork();
    if (!pid) {
        signal(SIGSEGV, SIG_DFL);
        if (m[2 * P] != 2) _exit(1);
        m[2 * P] = 3;
        _exit(hit(m + P, 0) == SIGSEGV ? 0 : 2);
    }
    int st;
    CHECK(waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV && m[2 * P] == 3 && m[P] == 1);
    CHECK(!munmap(c, 3 * P) && !close(fd) && !unlink("sh-d"));
}
static void moves(void)
{
    int fd = file("sh-e", 8 * P);
    char *m = mmap(0, 4 * P, RW, MAP_SHARED, fd, 0), b[2];
    m[0] = 'a', m[3 * P] = 'd';
    char *n = mremap(m, 4 * P, 8 * P, MREMAP_MAYMOVE);
    CHECK(n != MAP_FAILED && n[0] == 'a' && n[3 * P] == 'd' && !n[7 * P]);
    n[7 * P] = 'h';
    CHECK(pread(fd, b, 1, 7 * P) == 1 && *b == 'h');
    char *room = mmap(0, 20 * P, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK((m = mremap(n, 8 * P, 10 * P, MREMAP_MAYMOVE | MREMAP_FIXED, room + 4 * P)) == room + 4 * P && m[0] == 'a' && m[7 * P] == 'h' && hit(n, 0) == SIGSEGV);
    CHECK(hit(m + 8 * P, 0) == SIGBUS && !ftruncate(fd, 9 * P) && !hit(m + 8 * P, 1) && pread(fd, b, 1, 8 * P) == 1 && *b == 1);
    CHECK(mremap(m, 10 * P, 2 * P, 0) == m && hit(m + 2 * P, 0) == SIGSEGV && *m == 'a');
    CHECK(mmap(m + P, P, RW, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == m + P && !m[P] && (m[P] = 5));
    CHECK(pread(fd, b, 1, P) == 1 && !*b);
    CHECK(!munmap(room, 20 * P) && !close(fd) && !unlink("sh-e"));
}
static void selves(void) /* read and write whose memory is a file's too */
{
    int fd = file("sh-f", 40 * P), fe = file("sh-g", 40 * P), sv[2], p[2];
    char *m = mmap(0, 40 * P, RW, MAP_SHARED, fd, 0), *n = mmap(0, 40 * P, RW, MAP_SHARED, fe, 0);
    for (int i = 0; i < 20; i++) memset(big + i * P, 'a' + i, P);
    CHECK(pwrite(fd, big, 20 * P, 0) == 20 * P && !madvise(m, 40 * P, MADV_DONTNEED));
    CHECK(pwrite(fd, m, 20 * P, 20 * P) == 20 * P && !memcmp(m + 20 * P, big, 20 * P)); /* itself */
    CHECK(pwrite(fe, m + 100, 20 * P, 50) == 20 * P && !memcmp(n + 50, big + 100, 20 * P - 100));
    CHECK(!madvise(n, 40 * P, MADV_DONTNEED) && pread(fd, n + 7, 20 * P, 0) == 20 * P && !memcmp(n + 7, big, 20 * P));
    CHECK(pread(fd, m + 30 * P, 5 * P, 0) == 5 * P && !memcmp(m + 30 * P, big, 5 * P));
    CHECK(!pipe(p) && !socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    for (int i = 0; i < 2; i++) {
        int in = i ? sv[0] : p[0], out = i ? sv[1] : p[1];
        CHECK(!madvise(m, 40 * P, MADV_DONTNEED) && !madvise(n, 40 * P, MADV_DONTNEED));
        CHECK(write(out, m + 3, 3 * P) == 3 * P && read(in, n + 35 * P + i, 3 * P) == 3 * P && !memcmp(n + 35 * P + i, big + 3, 3 * P));
        CHECK(!close(in) && !close(out));
    }
    CHECK(!fsync(fd) && !fsync(fe) && !close(fd) && !close(fe));
    CHECK((fd = open("sh-f", O_RDWR | O_DIRECT)) >= 0 || errno == EINVAL);
    if (fd >= 0) { /* past the cache */
        memset(m, 'A', P);
        CHECK(pread(fd, big, P, 0) == P && all(big, 'A', P));
        memset(big, 'B', P);
        CHECK(pwrite(fd, big, P, P) == P && all(m + P, 'B', P));
        CHECK(pread(fd, n, 2 * P, 0) == 2 * P && all(n, 'A', P) && all(n + P, 'B', P));
        CHECK(pwrite(fd, n, 2 * P, 2 * P) == 2 * P && all(m + 2 * P, 'A', P) && all(m + 3 * P, 'B', P));
        close(fd);
    }
    CHECK(!munmap(m, 40 * P) && !munmap(n, 40 * P) && !unlink("sh-f") && !unlink("sh-g"));
}
static atomic_int stop;
static char *race;
static int race_fd;
static void *racer(void *arg)
{
    int me = (int)(intptr_t)arg;
    for (unsigned i = 0; !atomic_load(&stop); i++) {
        ((_Atomic unsigned *)(race + (size_t)(i % 32) * P))[me]++;
        if (!(i % 64) && me == 0) fsync(race_fd);
        if (!(i % 64) && me == 1) madvise(race, 32 * P, MADV_DONTNEED);
        if (!(i % 256) && me == 2) {
            char *q = mmap(0, 32 * P, RW, MAP_SHARED, race_fd, 0);
            ((_Atomic unsigned *)q)[9]++;
            munmap(q, 32 * P);
        }
        ((unsigned *)big)[me * 1024] = i + 1;
    }
    return 0;
}
static void races(void) /* every write counts */
{
    race_fd = file("sh-h", 32 * P);
    race = mmap(0, 32 * P, RW, MAP_SHARED, race_fd, 0);
    pthread_t t[4];
    memset(big, 0, sizeof big);
    for (int i = 0; i < 4; i++) CHECK(!pthread_create(&t[i], 0, racer, (void *)(intptr_t)i));
    for (int i = 0; i < 60; i++) {
        nanosleep(&(struct timespec){0, 5000000}, 0);
        CHECK(!ftruncate(race_fd, (off_t)(40 + i % 3) * P));
    }
    atomic_store(&stop, 1);
    for (int i = 0; i < 4; i++) CHECK(!pthread_join(t[i], 0));
    for (int me = 0; me < 4; me++) {
        unsigned sum = 0, v;
        for (int k = 0; k < 32; k++) CHECK(pread(race_fd, &v, 4, k * P + me * 4) == 4), sum += v;
        CHECK(sum == ((unsigned *)big)[me * 1024]);
    }
    CHECK(!munmap(race, 32 * P) && !close(race_fd) && !unlink("sh-h"));
}
static void large(size_t size) /* more than may be mapped at a time */
{
    int fd = file("sh-i", (off_t)size);
    uint64_t *m = mmap(0, size, RW, MAP_SHARED, fd, 0), v, wrong = 0;
    CHECK(m != MAP_FAILED);
    for (size_t i = 0; i < size / 8; i += 512) m[i] = i * 0x9e3779b97f4a7c15 + 1;
    for (size_t i = 0; i < size / 8; i += 512) wrong += m[i] != i * 0x9e3779b97f4a7c15 + 1;
    CHECK(!wrong);
    CHECK(!munmap(m, size));
    for (size_t i = 0; i < size / 8; i += 512 * 37) CHECK(pread(fd, &v, 8, (off_t)(i * 8)) == 8 && v == i * 0x9e3779b97f4a7c15 + 1);
    CHECK(!close(fd) && !unlink("sh-i"));
}
static void kept(void)
{
    enum { N = 100 };
    int fd = open("shared-kept", O_RDWR);
    if (fd >= 0) {
        char *m = mmap(0, N * P, PROT_READ, MAP_SHARED, fd, 0);
        CHECK(m != MAP_FAILED);
        for (int i = 0; i < N; i++) CHECK(all(m + i * P, (char)(i + 1), P));
        CHECK(!munmap(m, N * P) && !close(fd) && !unlink("shared-kept"));
        return;
    }
    fd = file("shared-kept", N * P);
    char *m = mmap(0, N * P, RW, MAP_SHARED, fd, 0);
    for (int i = 0; i < N; i++) memset(m + i * P, i + 1, P);
    CHECK(!msync(m, N * P, MS_SYNC) && !munmap(m, N * P) && !close(fd));
}
int main(int argc, char **argv)
{
    struct timespec t0, t1;
    if (argc < 2 || chdir(argv[1])) return printf("shared: no directory to work in\n"), 2;
    umask(0), clock_gettime(CLOCK_MONOTONIC, &t0);
    struct sigaction sa = {.sa_sigaction = on_bus, .sa_flags = SA_SIGINFO};
    sigaction(SIGBUS, &sa, 0), sigaction(SIGSEGV, &sa, 0);
    same(), ends(), holes(), apart(), moves(), selves(), races();
    large((size_t)(argc > 2 ? atoi(argv[2]) : 64) << 20);
    kept();
    clock_gettime(CLOCK_MONOTONIC, &t1);
    if (!failed) printf("shared: ok, in %.2f s\n", (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9);
    return failed ? 1 : 0;
}
