/* What moves without passing through a program (splice, tee, vmsplice), pipes of other sizes, files that are sealed, given room beforehand or kept to a length,
   and a signal when there is something to read. Says "flows: ok" and exits with 0, or says what failed. The same on Linux. */
#define _GNU_SOURCE
#include "lacks.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

static int failed;
#define CHECK(x) ((x) ? (void)0 : (void)(printf("flows: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno), failed++))
static int fails(long r, int why) { return r == -1 && errno == why; }
enum { SPLICE = 275, TEE, VMSPLICE = 278, FALLOCATE = 285, MEMFD = 319, SETSIZE = 1031, GETSIZE, ADDSEALS, GETSEALS, NOWAIT = 2, SETOWN = 8, GETOWN, SETSIG, GETSIG, ASYNC = 0x2000 };
static long splices(int in, long *iat, int out, long *oat, long n, long flags) { return syscall(SPLICE, (long)in, iat, (long)out, oat, n, flags); }
static int temp(void)
{
    char path[] = "/tmp/flowsXXXXXX";
    int f = mkstemp(path);
    unlink(path);
    return f;
}
static char b[300000], c[300000];

static void pipes(void)
{
    int p[2], q[2], n = 0;
    CHECK(!pipe(p) && !pipe(q));
    CHECK(fcntl(p[0], GETSIZE) == 65536 && fcntl(p[1], SETSIZE, 100000) == 131072 && fcntl(p[0], GETSIZE) == 131072);
    for (size_t i = 0; i < sizeof b; i++) b[i] = (char)(i * 7 + i / 256);
    CHECK(write(p[1], b, 100000) == 100000 && !ioctl(p[0], FIONREAD, &n) && n == 100000);
    CHECK(fails(fcntl(p[1], SETSIZE, 4096), EBUSY));
    CHECK(read(p[0], c, 90000) == 90000 && write(p[1], b + 100000, 60000) == 60000); /* round its end */
    CHECK(fcntl(p[1], SETSIZE, 262144) == 262144 && read(p[0], c + 90000, 100000) == 70000 && !memcmp(b, c, 160000));
    CHECK(fails(fcntl(0x7fff, GETSIZE), EBADF));
    /* a file into a pipe, that into another while it stays, and out into a file */
    int f = temp(), g = temp();
    long at = 10, to = 5;
    CHECK(write(f, b, 50000) == 50000 && splices(f, &at, p[1], NULL, 40000, 0) == 40000 && at == 40010 && lseek(f, 0, SEEK_CUR) == 50000);
    CHECK(syscall(TEE, (long)p[0], (long)q[1], 1000L, 0L) == 1000 && read(q[0], c, 2000) == 1000 && !memcmp(c, b + 10, 1000));
    CHECK(splices(p[0], NULL, g, &to, 100000, 0) == 40000 && to == 40005 && pread(g, c, 50000, 5) == 40000 && !memcmp(c, b + 10, 40000));
    CHECK(fails(splices(p[0], NULL, g, NULL, 10, NOWAIT), EAGAIN) && fails(splices(f, NULL, g, NULL, 10, 0), EINVAL) && fails(splices(p[0], &at, g, NULL, 10, 0), ESPIPE));
    CHECK(splices(f, NULL, p[1], NULL, 10, 0) == 0); /* at its end */
    /* through sockets */
    int s[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, s) && write(p[1], b, 5000) == 5000 && splices(p[0], NULL, s[0], NULL, 5000, 0) == 5000 && splices(s[1], NULL, q[1], NULL, 60000, 0) == 5000);
    CHECK(read(q[0], c, 6000) == 5000 && !memcmp(b, c, 5000));
    struct iovec v[2] = {{b, 100}, {b + 200, 100}}, w[2] = {{c, 50}, {c + 50, 250}};
    CHECK(syscall(VMSPLICE, (long)p[1], v, 2L, 0L) == 200 && syscall(VMSPLICE, (long)p[0], w, 2L, 0L) == 200 && !memcmp(c, b, 100) && !memcmp(c + 100, b + 200, 100));
    CHECK(fails(syscall(VMSPLICE, (long)f, v, 2L, 0L), EBADF));
    close(p[1]);
    CHECK(splices(p[0], NULL, g, NULL, 10, 0) == 0); /* nobody writes any more */
    close(p[0]), close(q[0]);
    signal(SIGPIPE, SIG_IGN);
    CHECK(fails(splices(f, &(long){0}, q[1], NULL, 10, 0), EPIPE));
    close(q[1]), close(f), close(g), close(s[0]), close(s[1]);
}
static void offsets(void)
{
    int f = temp();
    struct iovec v = {b, 10}, bad = {b, (size_t)-1};
    CHECK(fails(pread(f, b, 1, -1), EINVAL) && fails(pwrite(f, b, 1, -1), EINVAL) && fails(writev(f, &bad, 1), EINVAL) && fails(preadv(f, &v, 1, -1), EINVAL) && writev(f, &v, 0) == 0);
    CHECK(write(f, "hello", 5) == 5 && !fcntl(f, F_SETFL, O_APPEND) && pwrite(f, "x", 1, 0) == 1 && pread(f, c, 10, 0) == 6 && !memcmp(c, "hellox", 6));
    CHECK(fails(syscall(292, 0x7000L, 0x7000L, 0L), EINVAL) && fails(syscall(292, (long)f, 100L, -1L), EINVAL)); /* dup3 */
    int n = -1;
    CHECK(!lseek(f, 2, SEEK_SET) || 1), CHECK(!ioctl(f, FIONREAD, &n) && n == 4);
    close(f);
}
static void seals(void)
{
    int f = (int)syscall(MEMFD, "sealed", 3L), g = (int)syscall(MEMFD, "not", 1L);
    CHECK(f >= 0 && fcntl(f, GETSEALS) == 0 && fcntl(g, GETSEALS) == 1 && fails(fcntl(g, ADDSEALS, 2), EPERM));
    CHECK(write(f, b, 8192) == 8192 && !fcntl(f, ADDSEALS, 2 | 4) && fcntl(f, GETSEALS) == 6);
    CHECK(fails(ftruncate(f, 100), EPERM) && fails(ftruncate(f, 10000), EPERM) && !ftruncate(f, 8192) && fails(write(f, b, 1), EPERM) && pwrite(f, "y", 1, 0) == 1);
    char *m = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0);
    CHECK(m != MAP_FAILED && fails(fcntl(f, ADDSEALS, 8), EBUSY));
    munmap(m, 8192);
    CHECK(!fcntl(f, ADDSEALS, 8 | 1) && fails(pwrite(f, "z", 1, 0), EPERM) && mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0) == MAP_FAILED && errno == EPERM);
    CHECK((m = mmap(NULL, 8192, PROT_READ, MAP_PRIVATE, f, 0)) != MAP_FAILED && *m == 'y' && fails(fcntl(f, ADDSEALS, 16), EPERM));
    munmap(m, 8192), close(f), close(g);
}
static int zeroes(const char *p, size_t n)
{
    while (n && !*p) p++, n--;
    return !n;
}
static void room(int f)
{
    struct stat s;
    CHECK(!syscall(FALLOCATE, (long)f, 0L, 0L, 20000L) && !fstat(f, &s) && s.st_size == 20000 && pread(f, c, 30000, 0) == 20000 && zeroes(c, 20000));
    CHECK(s.st_blocks * 512 >= 20000);
    CHECK(pwrite(f, b, 20000, 0) == 20000 && !syscall(FALLOCATE, (long)f, 0L, 100L, 30000L) && !fstat(f, &s) && s.st_size == 30100);
    CHECK(pread(f, c, 40000, 0) == 30100 && !memcmp(b, c, 20000) && zeroes(c + 20000, 10100)); /* what was there has stayed */
    CHECK(!syscall(FALLOCATE, (long)f, 3L, 1000L, 10000L) && pread(f, c, 40000, 0) == 30100 && !memcmp(b, c, 1000) && zeroes(c + 1000, 10000) && !memcmp(b + 11000, c + 11000, 9000)); /* a hole */
    CHECK(fails(syscall(FALLOCATE, (long)f, 0L, -1L, 10L), EINVAL) && fails(syscall(FALLOCATE, (long)f, 0L, 0L, 0L), EINVAL) && fails(syscall(FALLOCATE, 99L, 0L, 0L, 10L), EBADF));
    close(f);
}
static void nameless(const char *dir) /* a file that has no name until it is whole; and where there is something in one */
{
    char path[80], link[32];
    struct stat s, t;
    snprintf(path, sizeof path, "%s/flows-named", dir), unlink(path);
    int f = open(dir, 020200000 | O_RDWR, 0640), g; /* O_TMPFILE */
    CHECK(f >= 0 && !fstat(f, &s) && s.st_nlink == 0 && S_ISREG(s.st_mode) && write(f, b, 5000) == 5000 && pwrite(f, b, 5000, 100000) == 5000);
    fsync(f);
    snprintf(link, sizeof link, "/proc/self/fd/%d", f);
    CHECK(!linkat(AT_FDCWD, link, AT_FDCWD, path, 0x400) && !stat(path, &s) && s.st_nlink == 1 && s.st_size == 105000); /* AT_SYMLINK_FOLLOW */
    CHECK(lseek(f, 0, 3) == 0 && lseek(f, 0, 4) == 8192 && lseek(f, 8192, 3) == 98304 && lseek(f, 100000, 4) == 105000 && fails(lseek(f, 105000, 3), ENXIO)); /* SEEK_DATA, SEEK_HOLE */
    CHECK(pread(f, c, 4096, 16384) == 4096 && !fsync(f) && pread(f, c, 8192, 32768) == 8192 && lseek(f, 16384, 4) == 16384 && lseek(f, 9000, 3) == 98304); /* having looked at a hole does not fill it */
    close(f);
    CHECK((f = open(path, O_RDONLY)) >= 0 && pread(f, c, 5000, 100000) == 5000 && !memcmp(b, c, 5000)), close(f), unlink(path);
    g = open(dir, 020200000 | O_RDWR | O_EXCL, 0640), snprintf(link, sizeof link, "/proc/self/fd/%d", g);
    CHECK(g >= 0 && fails(linkat(AT_FDCWD, link, AT_FDCWD, path, 0x400), ENOENT) && fails(open(dir, 020200000, 0600), EINVAL)), close(g);
    /* two files change places; the times of one */
    char other[80];
    snprintf(other, sizeof other, "%s/flows-other", dir);
    f = open(path, O_CREAT | O_RDWR, 0600), g = open(other, O_CREAT | O_RDWR, 0600);
    CHECK(write(f, "a", 1) == 1 && write(g, "bb", 2) == 2 && !syscall(316, (long)AT_FDCWD, path, (long)AT_FDCWD, other, 2L) && !stat(path, &s) && s.st_size == 2 && !stat(other, &s) && s.st_size == 1);
    CHECK(!futimens(f, (struct timespec[2]){{1000, 5}, {2000, 6}}) && !fstat(f, &s) && s.st_atime == 1000 && s.st_atim.tv_nsec == 5 && s.st_mtime == 2000 && s.st_ctime > 1000000);
    CHECK(pread(f, c, 1, 0) == 1 && !fstat(f, &t) && t.st_atime > 1000000 && t.st_mtime == 2000); /* it has been read */
    usleep(20000);
    CHECK(!fchmod(f, 0644) && !fstat(f, &s) && s.st_mtime == 2000 && (s.st_ctim.tv_sec > t.st_ctim.tv_sec || s.st_ctim.tv_nsec > t.st_ctim.tv_nsec));
    close(f), close(g), unlink(path), unlink(other);
}
static volatile int came, who, code;
static void on(int s, siginfo_t *i, void *u) { (void)u, came = s, who = *(int *)((char *)i + 24), code = i->si_code; }
static void signals(void)
{
    int s[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, s));
    sigaction(SIGIO, &(struct sigaction){.sa_sigaction = on, .sa_flags = SA_SIGINFO}, NULL), sigaction(SIGUSR1, &(struct sigaction){.sa_sigaction = on, .sa_flags = SA_SIGINFO}, NULL);
    CHECK(fcntl(s[0], GETOWN) == 0 && !fcntl(s[0], SETOWN, getpid()) && fcntl(s[0], GETOWN) == getpid() && !ioctl(s[0], 0x5452 /* FIOASYNC */, &(int){1}) && (fcntl(s[0], F_GETFL) & ASYNC));
    CHECK(write(s[1], "a", 1) == 1);
    for (int i = 0; i < 2000 && !came; i++) usleep(1000);
    CHECK(came == SIGIO);
    usleep(10000), came = 0;
    CHECK(!fcntl(s[0], SETSIG, SIGUSR1) && fcntl(s[0], GETSIG) == SIGUSR1 && write(s[1], "b", 1) == 1);
    for (int i = 0; i < 2000 && !came; i++) usleep(1000);
    CHECK(came == SIGUSR1 && who == s[0] && code == 1 /* POLL_IN */);
    CHECK(!fcntl(s[0], F_SETFL, 0)), usleep(10000), came = 0;
    CHECK(write(s[1], "c", 1) == 1), usleep(30000), CHECK(!came);
    int ex[2] = {0}; /* (F_GETOWN_EX, for a group's number below zero looks like an error) */
    CHECK(!fcntl(s[0], SETOWN, -getpgrp()) && !syscall(72, (long)s[0], 16L, ex) && ex[0] == 2 && ex[1] == getpgrp() && fails(fcntl(s[0], SETOWN, 0x3ffffff0), ESRCH));
    close(s[0]), close(s[1]);
}
static void lengths(void) /* RLIMIT_FSIZE */
{
    int st;
    fflush(stdout);
    pid_t p = fork();
    if (!p) {
        int f = temp();
        setrlimit(RLIMIT_FSIZE, &(struct rlimit){1000, 1000});
        sigaction(SIGXFSZ, &(struct sigaction){.sa_sigaction = on, .sa_flags = SA_SIGINFO}, NULL);
        failed = 0;
        CHECK(write(f, b, 800) == 800 && write(f, b, 800) == 200 && !came && fails(write(f, b, 1), EFBIG) && came == SIGXFSZ);
        came = 0, CHECK(fails(ftruncate(f, 2000), EFBIG) && came == SIGXFSZ && !ftruncate(f, 10));
        fflush(stdout), _exit(failed != 0);
    }
    CHECK(waitpid(p, &st, 0) == p && !st);
}

int main(int argc, char **argv)
{
    alarm(60);
    if (argc > 1 && *argv[1] == '/') { /* on a disk that is mounted there */
        char path[64];
        snprintf(path, sizeof path, "%s/flows", argv[1]);
        room(open(path, O_CREAT | O_RDWR | O_TRUNC, 0600)), unlink(path), nameless(argv[1]);
        return failed != 0;
    }
    pipes(), offsets(), seals(), room(temp()), room((int)syscall(MEMFD, "x", 0L)), signals(), lengths(), nameless("/tmp");
    if (!failed) printf("flows: ok\n");
    return failed != 0;
}
