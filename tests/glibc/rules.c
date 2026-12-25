/* seccomp: a thread that gives up calls for good, for itself, for all of its process, and for what it starts. Says "rules: ok" and exits with 0, or says what failed. The same on Linux. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int failed;
#define CHECK(x) \
    do { \
        if (!(x)) printf("rules: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno), failed++; \
    } while (0)
static int fails(long r, int why) { return r == -1 && errno == why; }
typedef struct {
    uint16_t code;
    uint8_t yes, no;
    uint32_t k;
} Op;
typedef struct {
    uint16_t n;
    const Op *op;
} Prog;
enum { NR = 0, ARCH = 4, ARG0 = 16, ALLOW = 0x7fff0000, ERRNO = 0x50000, TRAP = 0x30000, TRACE = 0x7ff00000, NOTIF = 0x7fc00000 };
#define KILL 0x80000000u
#ifdef __aarch64__ /* the numbers as the filters see them; OTHER is one that never fails and has no arguments */
enum { OWN_PID = 172, OWN_PPID = 173, OWN_OTHER = 178, REGS = 184, R_NR = 8, R_RET = 0 };
#define MACHINE 0xc00000b7
#else
enum { OWN_PID = 39, OWN_PPID = 110, OWN_OTHER = 111, REGS = 40, R_NR = 13, R_RET = 13 };
#define MACHINE 0xc000003e
#endif
#define LOAD(at)       {0x20, 0, 0, at}
#define IS(v, y, n)    {0x15, y, n, v}
#define SAY(v)         {0x06, 0, 0, v}
#define FILTER(...)    &(Prog){sizeof((const Op[]){__VA_ARGS__}) / sizeof(Op), (const Op[]){__VA_ARGS__}}
static long rules(long flags, const Prog *p) { return syscall(317, 1l, flags, p); }
static long ctl(long a, long b, long c) { return syscall(157, a, b, c, 0l, 0l); }
#define NONEW 38l
static int child(void (*f)(void)) /* how it ended */
{
    int st;
    fflush(stdout);
    pid_t p = fork();
    if (!p) failed = 0, f(), fflush(stdout), _exit(failed);
    return waitpid(p, &st, 0) == p ? st : -1;
}
/* getppid fails as it is told, getpgrp only if its argument is 7; the rest goes on. */
static void some(void)
{
    CHECK(ctl(21, 0, 0) == 0 && !ctl(NONEW, 1, 0));
    CHECK(!rules(0, FILTER(LOAD(ARCH), IS(MACHINE, 1, 0), SAY(KILL), LOAD(NR), IS(OWN_PPID, 0, 1), SAY(ERRNO | 77), IS(OWN_OTHER, 0, 3), LOAD(ARG0), IS(7, 0, 1), SAY(ERRNO | 88), SAY(ALLOW))));
    CHECK(ctl(21, 0, 0) == 2 && fails(syscall(OWN_PPID), 77) && fails(syscall(OWN_OTHER, 7l), 88) && syscall(OWN_OTHER, 8l) > 0 && getpid() > 0);
    /* a second one: the stricter answer counts, and of two alike the later one's */
    CHECK(!rules(0, FILTER(LOAD(NR), IS(OWN_OTHER, 0, 1), SAY(ERRNO | 99), IS(OWN_PPID, 0, 1), SAY(ALLOW), IS(OWN_PID, 0, 1), SAY(ERRNO | 0), SAY(ALLOW))));
    CHECK(fails(syscall(OWN_PPID), 77) && fails(syscall(OWN_OTHER, 7l), 99) && fails(syscall(OWN_OTHER, 8l), 99) && syscall(OWN_PID) == 0);
    /* what it starts has them */
    int st;
    pid_t p = fork();
    if (!p) execl("/proc/self/exe", "rules", "inside", (char *)0), _exit(9);
    CHECK(waitpid(p, &st, 0) == p && st == 0);
}
static void die_at_once(void) { ctl(NONEW, 1, 0), rules(0, FILTER(LOAD(NR), IS(OWN_PPID, 0, 1), SAY(KILL), SAY(ALLOW))), syscall(OWN_PPID); }
static void die_alone(void) { ctl(NONEW, 1, 0), rules(0, FILTER(LOAD(NR), IS(OWN_PPID, 0, 1), SAY(0), SAY(ALLOW))), syscall(OWN_PPID); }
static void strict(void)
{
    ctl(22, 1, 0);
    syscall(1, 1l, "", 0l);
    syscall(OWN_PID);
}
static void strict_ok(void)
{
    ctl(22, 1, 0);
    syscall(60, 0l);
}
static volatile int seen_nr, seen_err, seen_code;
static void *volatile seen_at;
static void on_sys(int sig, siginfo_t *i, void *ctx)
{
    int32_t w[32];
    uint64_t *g = (uint64_t *)((char *)ctx + REGS); /* the registers */
    memcpy(w, i, sizeof w), memcpy((void *)&seen_at, &w[4], 8);
    seen_nr = w[6], seen_err = w[1], seen_code = w[2] == 1 && (uint32_t)w[7] == MACHINE && sig == SIGSYS && g[R_NR] == OWN_PPID;
    g[R_RET] = 4242; /* what the call shall have returned */
}
static void trapped(void)
{
    struct sigaction sa = {.sa_flags = SA_SIGINFO};
    sa.sa_sigaction = on_sys;
    CHECK(!sigaction(SIGSYS, &sa, 0) && !ctl(NONEW, 1, 0));
    CHECK(!rules(0, FILTER(LOAD(NR), IS(OWN_PPID, 0, 1), SAY(TRAP | 55), SAY(ALLOW))) && syscall(OWN_PPID) == 4242 && seen_nr == OWN_PPID && seen_err == 55 && seen_code && seen_at);
    CHECK(!rules(0, FILTER(LOAD(NR), IS(OWN_OTHER, 0, 1), SAY(TRACE | 1), SAY(ALLOW))) && fails(syscall(OWN_OTHER), ENOSYS));
    signal(SIGSYS, SIG_DFL);
    syscall(OWN_PPID);
}
static pthread_barrier_t both;
static void *other(void *arg)
{
    pthread_barrier_wait(&both); /* before */
    pthread_barrier_wait(&both); /* after */
    long r = syscall(OWN_PPID);
    *(int *)arg = r == -1 && errno == 77;
    return 0;
}
static void *own(void *arg)
{
    *(int *)arg = !rules(0, FILTER(LOAD(NR), IS(OWN_OTHER, 0, 1), SAY(ERRNO | 5), SAY(ALLOW))) && fails(syscall(OWN_OTHER), 5);
    pthread_barrier_wait(&both);
    pthread_barrier_wait(&both);
    return 0;
}
static void together(void) /* and for all threads at once; not if one has others already */
{
    pthread_t a, b;
    int ok = 0, ok2 = 0;
    ctl(NONEW, 1, 0), pthread_barrier_init(&both, 0, 2);
    CHECK(!pthread_create(&a, 0, other, &ok));
    pthread_barrier_wait(&both);
    CHECK(!rules(1, FILTER(LOAD(NR), IS(OWN_PPID, 0, 1), SAY(ERRNO | 77), SAY(ALLOW))));
    pthread_barrier_wait(&both);
    CHECK(!pthread_join(a, 0) && ok && fails(syscall(OWN_PPID), 77));
    CHECK(!pthread_create(&b, 0, own, &ok2));
    pthread_barrier_wait(&both);
    CHECK(syscall(OWN_OTHER) > 0 && rules(1, FILTER(SAY(ALLOW))) > 0 && fails(rules(17, FILTER(SAY(ALLOW))), ESRCH) && !rules(0, FILTER(SAY(ALLOW))));
    pthread_barrier_wait(&both);
    CHECK(!pthread_join(b, 0) && ok2);
}
static void wrong(void)
{
    uint32_t v = ERRNO, none = 0x12340000;
    if (!syscall(102)) CHECK(!syscall(117, 1000l, 1000l, 1000l) && fails(rules(0, FILTER(SAY(ALLOW))), EACCES));
    CHECK(!ctl(NONEW, 1, 0));
    CHECK(fails(rules(0, FILTER(LOAD(NR))), EINVAL) && fails(rules(0, FILTER(LOAD(3), SAY(ALLOW))), EINVAL) && fails(rules(0, FILTER(LOAD(64), SAY(ALLOW))), EINVAL) && fails(rules(0, FILTER(IS(1, 5, 0), SAY(ALLOW))), EINVAL));
    CHECK(fails(rules(0, FILTER({0x28, 0, 0, 0}, SAY(ALLOW))), EINVAL) && fails(rules(0, &(Prog){0, 0}), EINVAL) && fails(rules(0, 0), EFAULT) && fails(rules(1 << 20, FILTER(SAY(ALLOW))), EINVAL) && fails(syscall(317, 9l, 0l, 0l), EINVAL));
    CHECK(!syscall(317, 2l, 0l, &v) && fails(syscall(317, 2l, 0l, &none), EOPNOTSUPP));
    /* arithmetic and its own memory */
    CHECK(!rules(0, FILTER(LOAD(NR), {0x02, 0, 0, 3}, {0x04, 0, 0, 10}, {0x07, 0, 0, 0}, {0x60, 0, 0, 3}, {0x1c, 0, 0, 0}, {0x84, 0, 0, 0}, IS(10, 1, 0), SAY(ALLOW), LOAD(NR), IS(OWN_PPID, 0, 1), SAY(ERRNO | 3), SAY(ALLOW))) && fails(syscall(OWN_PPID), 3));
}
int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "inside")) return !(fails(syscall(OWN_PPID), 77) && fails(syscall(OWN_OTHER, 8l), 99) && ctl(21, 0, 0) == 2 && ctl(39, 0, 0) == 1);
    CHECK(child(some) == 0);
    CHECK(WTERMSIG(child(die_at_once)) == SIGSYS && WTERMSIG(child(die_alone)) == SIGSYS && WTERMSIG(child(strict)) == SIGKILL && child(strict_ok) == 0);
    int st = child(trapped);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGSYS);
    CHECK(child(together) == 0 && child(wrong) == 0);
    CHECK(syscall(OWN_PPID) >= 0 && ctl(21, 0, 0) >= 0);
    puts(failed ? "rules: FAILED" : "rules: ok");
    return failed != 0;
}
