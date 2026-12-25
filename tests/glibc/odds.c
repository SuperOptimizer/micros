/* Calls that few programs make: a program started from an open file (execveat), a lock whose owner has ended, a file's times the old ways, another process's
   open file, how a thread takes its turns. Says "odds: ok" and exits with 0, or says what failed. The same on Linux. */
#define _GNU_SOURCE
#include "lacks.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int failed;
#define CHECK(x) ((x) ? (void)0 : (void)(printf("odds: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno), failed++))
enum { N_exit = 60, N_gettid = 186, N_futex = 202 }; /* Linux's numbers: mcc's C library has not got all of them */
static int fails(long r, int why) { return r == -1 && errno == why; }
enum { EXECVEAT = 322, SET_ROBUST = 273, GET_ROBUST, UTIME = 132, UTIMES = 235, FUTIMESAT = 261, UTIMENSAT = 280, GETFD = 438, PIDFD_OPEN = 434, SETATTR = 314, GETATTR, EMPTY = 0x1000, HERE = -100 };

static int starts(int dir, const char *path, long flags) /* what the program that says how many arguments it has got exits with */
{
    char *argv[] = {"odds", "count", "x", NULL};
    int st;
    fflush(stdout);
    pid_t p = fork();
    if (!p) syscall(EXECVEAT, dir, path, argv, NULL, flags), _exit(100 + errno);
    return waitpid(p, &st, 0) == p && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
static void programs(void)
{
    char me[256], *slash;
    ssize_t n = readlink("/proc/self/exe", me, sizeof me - 1);
    CHECK(n > 0);
    me[n > 0 ? n : 0] = 0;
    int f = open(me, O_RDONLY), d;
    CHECK(f >= 0 && starts(HERE, me, 0) == 3 && starts(f, "", EMPTY) == 3 && starts(f, me, 0) == 3);
    slash = strrchr(me, '/'), *slash = 0;
    d = open(*me ? me : "/", O_RDONLY | O_DIRECTORY);
    CHECK(d >= 0 && starts(d, slash + 1, 0) == 3);
    CHECK(starts(d, "", 0) == 100 + ENOENT && starts(d, "x", 1) == 100 + EINVAL && starts(999, "x", 0) == 100 + EBADF && starts(d, "not there", 0) == 100 + ENOENT);
    CHECK(starts(d, "", EMPTY) == 100 + EACCES);
    close(d), close(f);
}
struct lock { struct lock *next; uint32_t word; };
static void *ends(void *a) /* with the lock held, and one that it was just about to say it holds */
{
    static struct { void *next; long offset; void *pending; } head;
    struct lock *l = a;
    head.next = &l[0], l[0].next = (void *)&head, head.offset = (long)offsetof(struct lock, word), head.pending = &l[1];
    CHECK(syscall(SET_ROBUST, &head, sizeof head) == 0 && fails(syscall(SET_ROBUST, &head, 8L), EINVAL));
    void *h = NULL;
    size_t n = 0;
    CHECK(syscall(GET_ROBUST, 0L, &h, &n) == 0 && h == &head && n == sizeof head);
    uint32_t me = (uint32_t)syscall(N_gettid);
    l[1].word = me, l[2].word = me; /* (nobody was told of the third) */
    __atomic_store_n(&l[0].word, me, __ATOMIC_SEQ_CST);
    usleep(50000); /* until somebody waits */
    syscall(N_exit, 0);
    return NULL;
}
static void locks(void)
{
    static struct lock l[3];
    pid_t p;
    int st;
    fflush(stdout);
    if (!(p = fork())) { /* (a thread that ends without telling its C library is not one to go on with) */
        failed = 0;
        pthread_t t;
        pthread_create(&t, NULL, ends, l);
        uint32_t v;
        while (!(v = __atomic_load_n(&l[0].word, __ATOMIC_SEQ_CST))) usleep(1000);
        __atomic_or_fetch(&l[0].word, 0x80000000, __ATOMIC_SEQ_CST);
        syscall(N_futex, &l[0].word, 0L, v | 0x80000000, NULL, NULL, 0L); /* woken by its end */
        CHECK(l[0].word == 0xc0000000);
        for (int i = 0; i < 100 && l[1].word != 0x40000000; i++) usleep(1000);
        CHECK(l[1].word == 0x40000000 && l[2].word == v);
        fflush(stdout), _exit(failed != 0);
    }
    CHECK(waitpid(p, &st, 0) == p && st == 0);
}
static void times(void)
{
    char dir[] = "/tmp/oddsXXXXXX", path[64];
    struct stat s;
    CHECK(mkdtemp(dir));
    snprintf(path, sizeof path, "%s/f", dir);
    int f = open(path, O_CREAT | O_RDWR, 0600), d = open(dir, O_RDONLY | O_DIRECTORY);
    CHECK(syscall(UTIME, path, (long[2]){5, 1000}) == 0 && !stat(path, &s) && s.st_mtime == 1000);
    CHECK(syscall(UTIMES, path, (long[4]){5, 0, 2000, 7}) == 0 && !stat(path, &s) && s.st_mtime == 2000 && s.st_mtim.tv_nsec == 7000);
    CHECK(fails(syscall(UTIMES, path, (long[4]){5, 0, 2000, 1000000}), EINVAL));
    CHECK(syscall(FUTIMESAT, d, "f", (long[4]){5, 0, 3000, 0}) == 0 && !stat(path, &s) && s.st_mtime == 3000);
    CHECK(syscall(UTIMENSAT, f, NULL, (long[4]){5, 0, 4000, 9}, 0L) == 0 && !stat(path, &s) && s.st_mtime == 4000 && s.st_mtim.tv_nsec == 9);
    CHECK(syscall(UTIMENSAT, f, NULL, (long[4]){6, 0, 0, 0x3ffffffe}, 0L) == 0 && !stat(path, &s) && s.st_mtime == 4000); /* that one is left */
    CHECK(fails(syscall(UTIMENSAT, f, NULL, (long[4]){6, 1000000000, 0, 0}, 0L), EINVAL) && fails(syscall(UTIMENSAT, HERE, NULL, NULL, 0L), EFAULT));
    CHECK(syscall(UTIME, path, NULL) == 0 && !stat(path, &s) && s.st_mtime > 1000000);
    close(f), close(d), unlink(path), rmdir(dir);
}
static void others(void)
{
    int go[2], st, f;
    char b[8] = "";
    CHECK(!pipe(go));
    fflush(stdout);
    pid_t p = fork();
    if (!p) {
        int q[2];
        if (pipe(q) || dup2(q[0], 50) != 50 || write(q[1], "theirs", 6) != 6 || write(go[1], "x", 1) != 1) _exit(1);
        for (;;) pause();
    }
    CHECK(read(go[0], b, 1) == 1);
    int h = (int)syscall(PIDFD_OPEN, p, 0L);
    CHECK((f = (int)syscall(GETFD, h, 50L, 0L)) >= 0 && read(f, b, 6) == 6 && !memcmp(b, "theirs", 6) && fcntl(f, F_GETFD) == FD_CLOEXEC);
    CHECK(fails(syscall(GETFD, h, 51L, 0L), EBADF) && fails(syscall(GETFD, h, 50L, 1L), EINVAL) && fails(syscall(GETFD, go[0], 50L, 0L), EBADF));
    kill(p, SIGKILL), waitpid(p, &st, 0);
    CHECK(fails(syscall(GETFD, h, 50L, 0L), ESRCH));
    close(h), close(f), close(go[0]), close(go[1]);
}
static void turns(void)
{
    struct { uint32_t size, policy; uint64_t flags; int32_t nice; uint32_t prio; uint64_t t[3]; } a = {.size = 48, .nice = 3};
    CHECK(syscall(SETATTR, 0L, &a, 0L) == 0);
    memset(&a, 0xff, sizeof a);
    CHECK(syscall(GETATTR, 0L, &a, sizeof a, 0L) == 0 && a.size == 48 && a.policy == 0 && a.nice == 3 && a.prio == 0);
    CHECK(fails(syscall(GETATTR, 0L, &a, 8L, 0L), EINVAL) && fails(syscall(GETATTR, 0x7ffffff0L, &a, sizeof a, 0L), ESRCH));
    a.policy = 99;
    CHECK(fails(syscall(SETATTR, 0L, &a, 0L), EINVAL));
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "count")) return argc;
    alarm(60);
    programs(), locks(), times(), others(), turns();
    if (!failed) printf("odds: ok\n");
    return failed != 0;
}
