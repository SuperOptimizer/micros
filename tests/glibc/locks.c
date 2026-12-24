/* Locks on files: flock's and fcntl's, between processes, threads and open files: what they hold back and what not, waiting, who has one, and all the
   ways to lose one. All of it holds on Linux too. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) ((x) ? (void)0 : (printf("locks: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno), exit(1)))
#define FAILS(x, e) CHECK((errno = 0, (long)(x) == -1 && errno == (e)))
#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS 0x20
#endif
enum { OFD = 31, SH = 1, EX = 2, NB = 4, UN = 8 };
struct lock { short type, whence; long start, len; int pid; };
static char path[64];
static volatile int *word;

static int fl(int fd, int how) { return (int)syscall(73, fd, how); }
static int lock(int fd, int cmd, int type, long from, long n)
{
    struct lock l = {(short)type, 0, from, n, 0};
    return (int)syscall(72, fd, cmd, &l);
}
static struct lock who(int fd, int cmd, int type, long from, long n)
{
    struct lock l = {(short)type, 0, from, n, 0};
    CHECK(!syscall(72, fd, cmd, &l));
    return l;
}
static int is(struct lock l, int type, long from, long n, int pid) { return l.type == type && (type == F_UNLCK || (!l.whence && l.start == from && l.len == n && l.pid == pid)); }
static int another(void) { int f = open(path, O_RDWR); CHECK(f >= 0); return f; }
static int waited(int pid)
{
    int st;
    CHECK(waitpid(pid, &st, 0) == pid);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}
static void until(int v)
{
    for (int i = 0; *word != v; i++) CHECK(i < 20000), usleep(500);
}
static void nothing(int s) { (void)s; }

static void flocks(void)
{
    int a = another(), b = another(), c = dup(a), pid;
    CHECK(!fl(a, SH) && !fl(b, SH | NB));
    FAILS(fl(b, EX | NB), EAGAIN); /* and what it had is lost by that */
    CHECK(!fl(a, EX | NB) && !fl(a, EX));
    FAILS(fl(b, SH | NB), EAGAIN);
    CHECK(!fl(c, EX | NB)); /* the same open file */
    CHECK(!close(c));
    FAILS(fl(b, SH | NB), EAGAIN);
    CHECK(!lock(b, F_SETLK, F_WRLCK, 0, 0) && !lock(b, F_SETLK, F_UNLCK, 0, 0)); /* the other kind */
    if (!(pid = fork())) { /* a child has the same open file: it can end the lock */
        CHECK(!fl(a, EX | NB));
        FAILS(fl(b, EX | NB), EAGAIN);
        close(a);
        FAILS(fl(b, EX | NB), EAGAIN); /* the parent still has it */
        exit(0);
    }
    CHECK(waited(pid) == 0);
    FAILS(fl(b, SH | NB), EAGAIN);
    *word = 0;
    if (!(pid = fork())) {
        close(a);
        *word = 1;
        CHECK(!fl(b, EX));
        CHECK(*word == 2);
        exit(0);
    }
    until(1), usleep(20000);
    *word = 2;
    CHECK(!close(a)); /* the last number for it */
    CHECK(waited(pid) == 0);
    FAILS(fl(a = another(), EX | NB), EAGAIN); /* b is ours too, and the lock that the child took with it */
    CHECK(!fl(b, UN) && !fl(a, EX | NB) && !fl(a, UN) && !fl(a, UN));
    FAILS(fl(a, 3), EINVAL);
    FAILS(fl(99, EX), EBADF);
    /* a signal ends the wait */
    CHECK(!fl(a, EX));
    if (!(pid = fork())) {
        struct sigaction s = {.sa_handler = nothing};
        sigaction(SIGALRM, &s, 0);
        close(a), a = another();
        long in[4] = {0, 0, 0, 30000};
        CHECK(!syscall(38 /* setitimer */, 0, in, 0));
        FAILS(fl(a, SH), EINTR);
        exit(0);
    }
    CHECK(waited(pid) == 0);
    /* a program that is killed has none */
    CHECK(!fl(a, UN));
    *word = 0;
    if (!(pid = fork())) {
        int f = another();
        CHECK(!fl(f, EX) && !lock(f, F_SETLK, F_WRLCK, 10, 10));
        *word = 1;
        for (;;) pause();
    }
    until(1);
    FAILS(fl(a, SH | NB), EAGAIN);
    FAILS(lock(a, F_SETLK, F_RDLCK, 19, 1), EAGAIN);
    kill(pid, SIGKILL);
    CHECK(!fl(a, SH) && !lock(a, F_SETLKW, F_RDLCK, 19, 1) && waited(pid) == 128 + SIGKILL);
    close(a), close(b);
}
static void ranges(void)
{
    int a = another(), b = another(), me = getpid(), pid;
    CHECK(!lock(a, F_SETLK, F_WRLCK, 100, 100) && !lock(b, F_SETLK, F_WRLCK, 100, 100)); /* one process: no matter by which number */
    CHECK(is(who(a, F_GETLK, F_WRLCK, 0, 0), F_UNLCK, 0, 0, 0));
    CHECK(!lock(a, F_SETLK, F_RDLCK, 140, 20)); /* now 100-139 to write, 140-159 to read, 160-199 to write */
    if (!(pid = fork())) {
        CHECK(is(who(a, F_GETLK, F_RDLCK, 0, 0), F_WRLCK, 100, 40, me) && is(who(a, F_GETLK, F_WRLCK, 140, 1), F_RDLCK, 140, 20, me) && is(who(a, F_GETLK, F_RDLCK, 140, 60), F_WRLCK, 160, 40, me));
        CHECK(!lock(a, F_SETLK, F_RDLCK, 140, 20) && !lock(a, F_SETLK, F_WRLCK, 200, 0) && !lock(a, F_SETLK, F_WRLCK, 0, 100));
        FAILS(lock(a, F_SETLK, F_RDLCK, 139, 2), EAGAIN);
        FAILS(lock(a, F_SETLK, F_WRLCK, 199, 1), EAGAIN);
        exit(0);
    }
    CHECK(waited(pid) == 0);
    CHECK(!lock(a, F_SETLK, F_WRLCK, 140, 20)); /* one piece again */
    if (!(pid = fork())) {
        CHECK(is(who(a, F_GETLK, F_RDLCK, 0, 0), F_WRLCK, 100, 100, me));
        exit(0);
    }
    CHECK(waited(pid) == 0);
    CHECK(!lock(a, F_SETLK, F_WRLCK, 200, 50) && !lock(a, F_SETLK, F_UNLCK, 150, 10));
    if (!(pid = fork())) {
        CHECK(is(who(a, F_GETLK, F_RDLCK, 0, 0), F_WRLCK, 100, 50, me) && is(who(a, F_GETLK, F_RDLCK, 150, 0), F_WRLCK, 160, 90, me) && !lock(a, F_SETLK, F_WRLCK, 150, 10));
        exit(0);
    }
    CHECK(waited(pid) == 0);
    /* from the end, from where it is, backwards; and nonsense */
    CHECK(!ftruncate(a, 1000) && lseek(a, 500, SEEK_SET) == 500 && !lock(a, F_SETLK, F_UNLCK, 0, 0));
    struct lock l = {F_WRLCK, SEEK_END, -10, 0, 0}, m = {F_RDLCK, SEEK_CUR, 0, -100, 0};
    CHECK(!syscall(72, a, F_SETLK, &l) && !syscall(72, a, F_SETLK, &m));
    if (!(pid = fork())) {
        CHECK(is(who(a, F_GETLK, F_WRLCK, 0, 0), F_RDLCK, 400, 100, me) && is(who(a, F_GETLK, F_WRLCK, 500, 0), F_WRLCK, 990, 0, me));
        exit(0);
    }
    CHECK(waited(pid) == 0);
    FAILS(lock(a, F_SETLK, F_RDLCK, -1, 1), EINVAL);
    FAILS(lock(a, F_SETLK, F_RDLCK, 5, -6), EINVAL);
    FAILS(lock(a, F_SETLK, F_RDLCK, 5, 0x7fffffffffffffff), EOVERFLOW);
    FAILS(lock(a, F_SETLK, 7, 0, 1), EINVAL);
    int r = open(path, O_RDONLY), w = open(path, O_WRONLY);
    CHECK(r >= 0 && w >= 0);
    FAILS(lock(r, F_SETLK, F_WRLCK, 0, 1), EBADF);
    FAILS(lock(w, F_SETLK, F_RDLCK, 0, 1), EBADF);
    /* any number that is closed takes all of them along, but for those of an open file itself */
    CHECK(!lock(a, F_SETLK, F_UNLCK, 0, 0) && !lock(a, OFD + F_SETLK, F_WRLCK, 2000, 10));
    FAILS(lock(b, F_SETLK, F_RDLCK, 2009, 1), EAGAIN);
    FAILS(lock(b, OFD + F_SETLK, F_RDLCK, 2009, 1), EAGAIN);
    CHECK(is(who(b, OFD + F_GETLK, F_RDLCK, 2000, 100), F_WRLCK, 2000, 10, -1));
    l = (struct lock){F_WRLCK, 0, 0, 0, 5};
    FAILS(syscall(72, a, OFD + F_SETLK, &l), EINVAL);
    close(r);
    if (!(pid = fork())) {
        CHECK(is(who(b, F_GETLK, F_WRLCK, 0, 0), F_WRLCK, 2000, 10, -1));
        exit(0);
    }
    CHECK(waited(pid) == 0);
    CHECK(!lock(b, F_SETLK, F_WRLCK, 0, 1) && dup2(w, b) == b); /* nor when another file takes the number */
    if (!(pid = fork())) {
        CHECK(is(who(a, F_GETLK, F_WRLCK, 0, 1), F_UNLCK, 0, 0, 0));
        exit(0);
    }
    CHECK(waited(pid) == 0);
    close(a), a = another();
    CHECK(is(who(a, OFD + F_GETLK, F_WRLCK, 0, 0), F_UNLCK, 0, 0, 0));
    close(a), close(b), close(w);
}
static void waits(void) /* two that wait for each other: the second is told */
{
    int a = another(), pid;
    *word = 0;
    CHECK(!lock(a, F_SETLK, F_WRLCK, 0, 1));
    if (!(pid = fork())) {
        CHECK(!lock(a, F_SETLK, F_WRLCK, 1, 1));
        *word = 1;
        CHECK(!lock(a, F_SETLKW, F_WRLCK, 0, 1)); /* comes when the parent has given up */
        exit(0);
    }
    until(1), usleep(50000);
    FAILS(lock(a, F_SETLKW, F_WRLCK, 1, 1), EDEADLK);
    CHECK(!lock(a, F_SETLK, F_UNLCK, 0, 1) && waited(pid) == 0);
    close(a);
}
enum { PROCS = 6, ROUNDS = 200 };
static void *counts(void *arg)
{
    int f = another(), ofd = *(int *)arg;
    long v[2];
    for (int i = 0; i < ROUNDS; i++) {
        CHECK(ofd ? !lock(f, OFD + F_SETLKW, F_WRLCK, 8, 8) : !fl(f, EX));
        CHECK(pread(f, v, 8, ofd ? 8 : 0) == 8);
        v[0]++;
        CHECK(pwrite(f, v, 8, ofd ? 8 : 0) == 8);
        CHECK(ofd ? !lock(f, OFD + F_SETLK, F_UNLCK, 8, 8) : !fl(f, UN));
    }
    return 0; /* f stays open: to close it would take fcntl's locks from the process, in the middle of what the first thread does */
}
static void many(void) /* what they are for: a number that all of them count up */
{
    int f = another(), pid[PROCS], kind[2] = {0, 1};
    long v[3] = {0};
    CHECK(pwrite(f, v, sizeof v, 0) == sizeof v);
    for (int i = 0; i < PROCS; i++)
        if (!(pid[i] = fork())) {
            pthread_t t[2];
            for (int k = 0; k < 2; k++) CHECK(!pthread_create(&t[k], 0, counts, &kind[k]));
            for (int r = 0; r < ROUNDS; r++) {
                CHECK(!lock(f, F_SETLKW, F_WRLCK, 16, 8) && pread(f, v, 8, 16) == 8);
                v[0]++;
                CHECK(pwrite(f, v, 8, 16) == 8 && !lock(f, F_SETLK, F_UNLCK, 16, 8));
            }
            for (int k = 0; k < 2; k++) CHECK(!pthread_join(t[k], 0));
            exit(0);
        }
    for (int i = 0; i < PROCS; i++) CHECK(waited(pid[i]) == 0);
    CHECK(pread(f, v, sizeof v, 0) == sizeof v);
    if (v[0] + v[1] + v[2] != 3l * PROCS * ROUNDS) printf("locks: %ld %ld %ld\n", v[0], v[1], v[2]);
    CHECK(v[0] == PROCS * ROUNDS && v[1] == PROCS * ROUNDS && v[2] == PROCS * ROUNDS);
    close(f);
}
int main(void)
{
    alarm(60);
    setvbuf(stdout, 0, _IONBF, 0);
    word = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    strcpy(path, "/tmp/locksXXXXXX");
    int f = mkstemp(path);
    CHECK(word != MAP_FAILED && f >= 0);
    close(f);
    flocks(), ranges(), waits(), many();
    int s = socket(1 /* AF_UNIX */, 2, 0), t = dup(s); /* what has no name can be locked, too */
    struct flock l = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    CHECK(s >= 0 && !flock(s, 2) && !flock(t, 2) && !fcntl(s, F_SETLK, &l) && !fcntl(t, F_SETLKW, &l) && !close(s) && !close(t));
    CHECK(!unlink(path));
    printf("locks: ok\n");
    return 0;
}
