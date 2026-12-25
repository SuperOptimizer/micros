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

/* ---- signals and time ---- */

static volatile int came, last[8];
static void queued(int s, siginfo_t *i, void *u) { (void)s, (void)u, last[came++ & 7] = *(int *)((char *)i + 24) /* si_value */; }
static void counts(int s) { (void)s, came++; }
static void signals(void)
{
    sigset_t set, was;
    const int rt = 40;
    sigaction(rt, &(struct sigaction){.sa_sigaction = queued, .sa_flags = SA_SIGINFO}, NULL);
    sigemptyset(&set), sigaddset(&set, rt), sigprocmask(SIG_BLOCK, &set, &was);
    int32_t info[32] = {rt, 0, -1, 0, getpid(), (int32_t)getuid()};
    for (int i = 1; i < 6; i++) info[6] = i, CHECK(!syscall(129, getpid(), (long)rt, info)); /* rt_sigqueueinfo: each of them comes, in order */
    info[6] = 6, CHECK(!syscall(297, getpid(), syscall(N_gettid), (long)rt, info)); /* and to the thread alone: before those */
    sigprocmask(SIG_SETMASK, &was, NULL);
    CHECK(came == 6 && last[0] == 6 && last[1] == 1 && last[5] == 5);
    CHECK(fails(syscall(129, -1L, (long)rt, info), ESRCH) && fails(syscall(129, getpid(), 99L, info), EINVAL));
    /* a child whose end is said by another signal, or by none, is waited for by itself */
    int st;
    came = 0, signal(SIGUSR2, counts);
    pid_t p = (pid_t)syscall(56, (long)SIGUSR2, 0L, NULL, NULL, 0L);
    if (!p) _exit(3);
    CHECK(fails(waitpid(p, &st, 0), ECHILD) && waitpid(p, &st, (int)0x80000000) == p && WEXITSTATUS(st) == 3 && came == 1);
    p = fork();
    if (!p) _exit(4);
    CHECK(syscall(61, (long)p, &st, -0x40000000L, 0L) == p && WEXITSTATUS(st) == 4); /* an int, however the rest of the register looks */
    CHECK(fails(waitpid(-1, &st, 0x100), EINVAL));
}
static long cpu(int clock)
{
    struct timespec t;
    syscall(228, (long)clock, &t);
    return t.tv_sec * 1000000 + t.tv_nsec / 1000;
}
static void work(int until) /* or for two seconds */
{
    for (long from = cpu(2); came < until && cpu(2) - from < 2000000;) {}
}
static void busy_time(void) /* timers that count only the time in which a process works */
{
    signal(SIGPROF, counts), signal(SIGVTALRM, counts), signal(SIGUSR1, counts);
    long every[4] = {0, 20000, 0, 20000}, from = cpu(2);
    came = 0;
    CHECK(!syscall(38, 2L, every, NULL)); /* setitimer, ITIMER_PROF */
    work(5);
    long did = cpu(2) - from;
    CHECK(came >= 5 && did >= 100000);
    usleep(30000), came = 0, usleep(100000);
    CHECK(came <= 1); /* it does not work now */
    long left[4] = {0};
    CHECK(!syscall(36, 2L, left) && left[1] == 20000 && left[0] == 0 && left[3] <= 20000);
    CHECK(!syscall(38, 2L, (long[4]){0}, NULL));
    came = 0, CHECK(!syscall(38, 1L, every, NULL)), work(2), CHECK(came >= 2), CHECK(!syscall(38, 1L, (long[4]){0}, NULL));
    CHECK(fails(syscall(38, 3L, every, NULL), EINVAL) && fails(syscall(38, 0L, (long[4]){0, 0, 0, 1000000}, NULL), EINVAL));
    for (long clock = 2; clock < 4; clock++) { /* timer_create for the process's time and the thread's */
        int id = -1;
        struct { long val; int sig, how, pad[12]; } ev = {0, SIGUSR1, 0, {0}};
        CHECK(!syscall(222, clock, &ev, &id));
        came = 0, from = cpu((int)clock);
        CHECK(!syscall(223, (long)id, 0L, (long[4]){0, 0, 0, 30000000}, NULL));
        work(1);
        CHECK(came == 1 && cpu((int)clock) - from >= 30000 && !syscall(226, (long)id));
    }
}
static void locked(void)
{
    char *m = mmap(NULL, 8 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), line[128];
    long kb = -1;
    CHECK(!syscall(149, m, 4 * 4096L) && !syscall(150, m + 4096, 4096L));
    FILE *f = fopen("/proc/self/status", "r");
    while (f && fgets(line, sizeof line, f)) sscanf(line, "VmLck: %ld", &kb);
    if (f) fclose(f);
    CHECK(kb == 12);
    munmap(m, 8 * 4096);
    CHECK(fails(syscall(149, m, 4096L), ENOMEM));
    CHECK(syscall(324, 0L, 0L, 0L) > 0 && !syscall(324, 16L, 0L, 0L) && !syscall(324, 8L, 0L, 0L) && fails(syscall(324, 3L, 0L, 0L), EINVAL)); /* membarrier */
}

static int fork_reads(int (*tell)(long, long *)) /* a child has it, too */
{
    int st;
    long t[2];
    pid_t p = fork();
    if (!p) _exit(tell(1, t));
    return waitpid(p, &st, 0) != p || st;
}
/* the clock without a system call: a little library that the kernel puts beside the program */
static void *beside(const char *name)
{
    unsigned long aux[2];
    const char *at = NULL;
    int f = open("/proc/self/auxv", O_RDONLY);
    while (!at && read(f, aux, 16) == 16) at = aux[0] == 33 ? (const char *)aux[1] : NULL; /* AT_SYSINFO_EHDR */
    close(f);
    CHECK(at && !memcmp(at, "\177ELF", 4));
    if (!at) return NULL;
    const char *ph = at + *(const long *)(at + 32), *text = NULL, *sym = NULL;
    const unsigned *hash = NULL;
    while (*(const int *)ph != 2) ph += 56;
    for (const long *d = (const long *)(at + *(const long *)(ph + 16)); *d; d += 2)
        if (*d == 4) hash = (const unsigned *)(at + d[1]);
        else if (*d == 5) text = at + d[1];
        else if (*d == 6) sym = at + d[1];
    for (unsigned i = 1; i < hash[1]; i++)
        if (!strcmp(text + *(const unsigned *)(sym + 24 * i), name)) return (void *)(at + *(const long *)(sym + 24 * i + 8));
    return NULL;
}
static void clocks(void)
{
    struct timespec one, own;
    const long mine = -8 * ((long)getpid() + 1) + 2; /* clock_getcpuclockid's number */
    CHECK(!syscall(228, mine, &one) && !syscall(228, 2L, &own) && own.tv_sec - one.tv_sec <= 1 && !syscall(228, mine | 4, &one) && fails(syscall(228, -8L * 4000000 + 2, &one), EINVAL));
    CHECK(!syscall(148, 0L, &one) && fails(syscall(148, -1L, &one), EINVAL));
    CHECK(fails(open("/tmp/none/", O_CREAT | O_WRONLY, 0600), EISDIR));
    FILE *f = fopen("/proc/version", "r");
    char line[128] = "";
    if (f) (void)!fgets(line, sizeof line, f), fclose(f);
    if (!strstr(line, "micros")) return; /* (how Linux's looks is its own business) */
#ifdef __aarch64__ /* the names there; and it has no time() */
#define VDSO(name) beside("__kernel_" name)
#else
#define VDSO(name) beside("__vdso_" name)
#endif
    int (*tell)(long, long *) = (int (*)(long, long *))VDSO("clock_gettime"), (*day)(long *, int *) = (int (*)(long *, int *))VDSO("gettimeofday");
    long (*secs)(long *) = (long (*)(long *))VDSO("time");
#ifdef __aarch64__
    if (!secs) secs = (long (*)(long *))time;
#endif
    CHECK(tell && day && secs);
    if (!tell || !day || !secs) return;
    static const long which[] = {0, 1, 4, 5, 6, 7, 11, 2, 3};
    for (unsigned k = 0; k < sizeof which / sizeof *which; k++)
        for (int i = 0; i < 200; i++) {
            long a[2], b[2], c[2];
            CHECK(!syscall(228, which[k], a) && !tell(which[k], b) && !syscall(228, which[k], c));
            CHECK((a[0] < b[0] || (a[0] == b[0] && a[1] <= b[1])) && (b[0] < c[0] || (b[0] == c[0] && b[1] <= c[1])) && b[1] >= 0 && b[1] < 1000000000);
        }
    long a[2], b[2], s;
    int zone[2] = {7, 7};
    CHECK(!syscall(228, 0L, a) && !day(b, zone) && b[0] - a[0] <= 1 && b[0] >= a[0] && b[1] < 1000000 && !zone[0] && !zone[1] && secs(&s) == s && s >= b[0] && s <= b[0] + 1);
    CHECK(tell(12, a) == -EINVAL);
    CHECK(!fork_reads(tell));
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "count")) return argc;
    alarm(60);
    programs(), locks(), times(), others(), turns(), signals(), busy_time(), locked(), clocks();
    if (!failed) printf("odds: ok\n");
    return failed != 0;
}
