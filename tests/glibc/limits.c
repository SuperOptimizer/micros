/* What a control group may have: threads, memory, a processor's time. As root, with cgroup2's controllers (micros; a Linux that has them there), or it is left out.
   Says "limits: ok" and exits with 0, or says what failed. */
#define _GNU_SOURCE
#include "lacks.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CG "/tmp/limits"
#define G  CG "/limits-test"
enum { M = 1 << 20 };
static int failed;
#define CHECK(x) \
    do { \
        if (!(x)) printf("limits: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno), failed++; \
    } while (0)
static int put(const char *path, const char *t)
{
    int f = open(path, O_WRONLY), e;
    ssize_t r = f < 0 ? -1 : write(f, t, strlen(t));
    e = errno;
    if (f >= 0) close(f);
    errno = e;
    return r == (ssize_t)strlen(t) ? 0 : -1;
}
static char *text(const char *path)
{
    static char b[4][2048];
    static int k;
    char *t = b[k++ % 4];
    int f = open(path, O_RDONLY);
    ssize_t n = f < 0 ? -1 : read(f, t, 2047);
    if (f >= 0) close(f);
    t[n < 0 ? 0 : n] = 0;
    return t;
}
static long field(const char *path, const char *name) /* "name NUMBER" of it, or the number that is all of it */
{
    char *t = text(path), *at = name ? strstr(t, name) : t;
    return at ? atol(at + (name ? strlen(name) : 0)) : -1;
}
static double now(int clock)
{
    struct timespec t;
    clock_gettime(clock, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
static pid_t in(const char *procs, int (*f)(void)) /* a process in that group */
{
    fflush(stdout);
    pid_t p = fork();
    if (p) return p;
    if (put(procs, "0")) _exit(99);
    _exit(f());
}
static int ended(pid_t p) /* what it exits with, 1000 and more: the signal that ended it */
{
    int st;
    return waitpid(p, &st, 0) != p ? -1 : WIFSIGNALED(st) ? 1000 + WTERMSIG(st) : WEXITSTATUS(st);
}

/* ---- threads ---- */

static void *rest(void *p)
{
    pause();
    return p;
}
static int forks(void) /* five may be there, and it is one */
{
    pid_t p[8];
    int n = 0;
    while (n < 8 && (p[n] = fork()) >= 0)
        if (!p[n++]) pause();
    if (n != 4 || errno != EAGAIN || field(G "/a/pids.current", NULL) != 5) return 1;
    kill(p[0], SIGKILL), waitpid(p[0], NULL, 0);
    pthread_t t;
    if (pthread_create(&t, NULL, rest, NULL) || pthread_create(&t, NULL, rest, NULL) != EAGAIN) return 2; /* threads count as well */
    for (int i = 1; i < 4; i++) kill(p[i], SIGKILL), waitpid(p[i], NULL, 0);
    return field(G "/a/pids.current", NULL) == 2 ? 0 : 3;
}
static void threads(void)
{
    CHECK(!put(G "/a/pids.max", "5") && !strcmp(text(G "/a/pids.max"), "5\n") && !strcmp(text(G "/pids.max"), "max\n"));
    CHECK(ended(in(G "/a/cgroup.procs", forks)) == 0);
    CHECK(field(G "/a/pids.events", "max ") >= 2 && field(G "/a/pids.current", NULL) == 0 && field(G "/a/pids.peak", NULL) == 5);
    CHECK(put(G "/a/pids.max", "-3") < 0 && errno == EINVAL && !put(G "/a/pids.max", "max"));
    /* the group above counts too */
    CHECK(!put(G "/pids.max", "0"));
    int st;
    pid_t p = fork();
    if (!p) _exit(put(G "/a/cgroup.procs", "0") ? 1 : fork() == -1 && errno == EAGAIN ? 0 : 2); /* (one that is brought in may be more) */
    CHECK(waitpid(p, &st, 0) == p && st == 0 && !put(G "/pids.max", "max"));
}

/* ---- memory ---- */

static int little(void) /* it stays within, and gives back */
{
    for (int i = 0; i < 20; i++) {
        char *a = mmap(NULL, 6 * M, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (a == MAP_FAILED) return 1;
        memset(a, 1, 6 * M);
        if (field(G "/a/memory.current", NULL) < 6 * M) return 2;
        munmap(a, 6 * M);
    }
    return field(G "/a/memory.current", NULL) < 3 * M ? 0 : 3;
}
static int much(void)
{
    char *a = mmap(NULL, 64 * M, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (int i = 0; i < 64 * M; i += 4096) a[i] = 1;
    return 0;
}
static int some(void) /* most of it, and then it only waits */
{
    char *a = mmap(NULL, 7 * M, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memset(a, 1, 7 * M);
    for (;;) pause();
}
static int bit(void) /* less, and it goes on when the other has ended */
{
    for (int i = 0; i < 1000 && field(G "/a/memory.current", NULL) < 7 * M; i++) usleep(1000);
    char *a = mmap(NULL, 4 * M, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memset(a, 1, 4 * M);
    return 5;
}
static int file(void) /* what is in a file in memory stays when its writer is gone */
{
    char b[4096] = {1};
    int f = open("/tmp/limits-file", O_CREAT | O_WRONLY | O_TRUNC, 0600);
    for (int i = 0; i < 2 * M / 4096; i++)
        if (write(f, b, sizeof b) != sizeof b) return 1;
    return 0;
}
static void memory(void)
{
    CHECK(!put(G "/a/memory.max", "10M") && field(G "/a/memory.max", NULL) == 10 * M && !strcmp(text(G "/a/memory.high"), "max\n") && field(G "/a/memory.min", NULL) == 0);
    int note = (int)syscall(294, O_NONBLOCK); /* inotify_init1 */
    CHECK(note >= 0 && syscall(254, note, G "/a/memory.events", 2 /* IN_MODIFY */) > 0);
    CHECK(ended(in(G "/a/cgroup.procs", little)) == 0 && poll(&(struct pollfd){note, POLLIN, 0}, 1, 0) == 0);
    CHECK(ended(in(G "/a/cgroup.procs", much)) == 1000 + SIGKILL);
    CHECK(field(G "/a/memory.events", "oom_kill ") == 1 && field(G "/a/memory.events", "oom ") >= 1 && field(G "/a/memory.events", "\nmax ") >= 1 && field(G "/memory.events", "oom_kill ") == 1 &&
          field(G "/memory.events.local", "oom_kill ") == 0 && poll(&(struct pollfd){note, POLLIN, 0}, 1, 2000) == 1);
    close(note);
    for (int i = 0; i < 1000 && field(G "/a/memory.current", NULL) > M / 2; i++) usleep(1000);
    CHECK(field(G "/a/memory.current", NULL) <= M / 2 && field(G "/a/memory.peak", NULL) <= 10 * M && field(G "/a/memory.peak", NULL) > 9 * M);
    pid_t p = in(G "/a/cgroup.procs", some), q = in(G "/a/cgroup.procs", bit); /* who has most is the one */
    CHECK(ended(q) == 5 && ended(p) == 1000 + SIGKILL && field(G "/a/memory.events", "oom_kill ") == 2);
    CHECK(!put(G "/a/memory.oom.group", "1"));
    p = in(G "/a/cgroup.procs", some), q = in(G "/a/cgroup.procs", bit); /* or all of them */
    CHECK(ended(q) == 1000 + SIGKILL && ended(p) == 1000 + SIGKILL && field(G "/a/memory.events", "oom_group_kill ") == 1 && !put(G "/a/memory.oom.group", "0"));
    /* the group above, and less than there is already */
    CHECK(!put(G "/a/memory.max", "max") && !put(G "/memory.max", "10M") && ended(in(G "/a/cgroup.procs", much)) == 1000 + SIGKILL && !put(G "/memory.max", "max"));
    p = in(G "/a/cgroup.procs", some);
    for (int i = 0; i < 1000 && field(G "/a/memory.current", NULL) < 7 * M; i++) usleep(1000);
    CHECK(!put(G "/a/memory.max", "1M") && ended(p) == 1000 + SIGKILL && !put(G "/a/memory.max", "10M"));
    CHECK(ended(in(G "/a/cgroup.procs", file)) == 0 && field(G "/a/memory.current", NULL) >= 2 * M && field(G "/a/memory.stat", "shmem ") >= 2 * M && !unlink("/tmp/limits-file"));
    for (int i = 0; i < 1000 && field(G "/a/memory.current", NULL) > M / 2; i++) usleep(1000);
    CHECK(field(G "/a/memory.current", NULL) <= M / 2 && put(G "/a/memory.max", "lots") < 0 && errno == EINVAL);
}

/* ---- time ---- */

static int busy(void)
{
    double t = now(CLOCK_MONOTONIC), own = now(CLOCK_PROCESS_CPUTIME_ID);
    while (now(CLOCK_MONOTONIC) < t + 1) {}
    own = now(CLOCK_PROCESS_CPUTIME_ID) - own;
    return (int)(own * 100);
}
static void *spin(void *p)
{
    double t = now(CLOCK_MONOTONIC);
    while (now(CLOCK_MONOTONIC) < t + 1) {}
    return p;
}
static int busy4(void)
{
    pthread_t t[4];
    double own = now(CLOCK_PROCESS_CPUTIME_ID);
    for (int i = 0; i < 4; i++) pthread_create(&t[i], NULL, spin, NULL);
    for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
    return (int)((now(CLOCK_PROCESS_CPUTIME_ID) - own) * 100);
}
static void part_of_it(void)
{
    CHECK(!strcmp(text(G "/a/cpu.max"), "max 100000\n") && !put(G "/a/cpu.max", "20000") && !strcmp(text(G "/a/cpu.max"), "20000 100000\n"));
    long was = field(G "/a/cpu.stat", "usage_usec ");
    double t = now(CLOCK_MONOTONIC);
    int one = ended(in(G "/a/cgroup.procs", busy)); /* a fifth of a processor */
    long used = field(G "/a/cpu.stat", "usage_usec ") - was;
    t = now(CLOCK_MONOTONIC) - t;
    if (one < 12 || one > 30) printf("limits: %d%% of a processor, for 20\n", one);
    CHECK(one >= 12 && one <= 30 && used > 100000 && used < 350000 && t < 3);
    CHECK(field(G "/a/cpu.stat", "nr_throttled ") >= 5 && field(G "/a/cpu.stat", "throttled_usec ") > 300000);
    CHECK(!put(G "/a/cpu.max", "10000 20000")); /* a half, for all four together */
    int four = ended(in(G "/a/cgroup.procs", busy4));
    if (four < 30 || four > 75) printf("limits: %d%% of a processor, for 50\n", four);
    CHECK(four >= 30 && four <= 75);
    CHECK(put(G "/a/cpu.max", "10") < 0 && errno == EINVAL && put(G "/a/cpu.max", "1000 1 1") < 0 && errno == EINVAL && !put(G "/a/cpu.max", "max") && !strcmp(text(G "/a/cpu.max"), "max 20000\n"));
    CHECK(!strcmp(text(G "/a/cpu.weight"), "100\n") && !strcmp(text(G "/a/cpu.weight.nice"), "0\n") && !put(G "/a/cpu.weight", "250") && put(G "/a/cpu.weight", "0") < 0 && errno == ERANGE);
}
static void end(void)
{
    rmdir(G "/a/b"), rmdir(G "/a"), rmdir(G);
    umount2(CG, 2), rmdir(CG);
}
int main(void)
{
    if (getuid() || syscall(272, 0x20000 /* unshare: mounts */) || mount("none", "/", 0, MS_REC | MS_PRIVATE, 0)) return puts("limits: left out (not root)"), 0;
    mkdir(CG, 0755);
    CHECK(!mount("cgroup2", CG, "cgroup2", 0, 0));
    char *has = text(CG "/cgroup.controllers");
    if (failed || !strstr(has, "memory") || !strstr(has, "cpu") || !strstr(has, "pids")) return end(), puts("limits: left out (no controllers)"), failed;
    CHECK(!put(CG "/cgroup.subtree_control", "+cpu +memory +pids") && !mkdir(G, 0755) && !access(G "/memory.max", F_OK) && access(CG "/memory.max", F_OK));
    CHECK(!mkdir(G "/a", 0755) && access(G "/a/memory.max", F_OK) && !access(G "/a/cpu.stat", F_OK) && !strcmp(text(G "/a/cgroup.controllers"), "\n"));
    CHECK(put(G "/a/cgroup.subtree_control", "+memory") < 0 && errno == ENOENT && put(G "/cgroup.subtree_control", "+nothing") < 0 && errno == EINVAL);
    CHECK(!put(G "/cgroup.subtree_control", "+memory +cpu") && !put(G "/cgroup.subtree_control", "+pids") && !strcmp(text(G "/cgroup.subtree_control"), "cpu memory pids\n") && !access(G "/a/memory.max", F_OK) && !access(G "/a/pids.max", F_OK));
    CHECK(put(G "/cgroup.procs", "0") < 0 && errno == EBUSY); /* it shares out: it has no processes itself */
    CHECK(!mkdir(G "/a/b", 0755) && !put(G "/a/cgroup.subtree_control", "+cpu") && put(G "/cgroup.subtree_control", "-cpu") < 0 && errno == EBUSY);
    CHECK(!put(G "/a/cgroup.subtree_control", "-cpu") && !put(G "/cgroup.subtree_control", "-cpu") && access(G "/a/cpu.max", F_OK) && !put(G "/cgroup.subtree_control", "+cpu"));
    threads();
    memory();
    part_of_it();
    CHECK(!rmdir(G "/a/b") && !rmdir(G "/a") && !rmdir(G));
    end();
    puts(failed ? "limits: FAILED" : "limits: ok");
    return failed != 0;
}
