/* Namespaces: processes that number themselves anew, are root over nothing but what is theirs, have the machine's names, mounts and control groups for themselves.
   Says "apart: ok" and exits with 0, or says what failed. As anybody ("apart self", what "all" starts as user 1000) and as root. The same on Linux.
   As root it could do harm to the machine it runs on: so main takes mounts and names of its own before anything else, or does nothing; and what
   a check relies on to be harmless is asked for with MUST, which ends the process. */
#define _GNU_SOURCE
#include "lacks.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failed;
#define CHECK(x) \
    do { \
        if (!(x)) printf("apart: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno), failed++; \
    } while (0)
#define MUST(x) \
    do { \
        if (!(x)) printf("apart: FAILED, and goes no further: %s (line %d, errno %d)\n", #x, __LINE__, errno), fflush(stdout), _exit(1); \
    } while (0)
static int fails(long r, int why) { return r == -1 && errno == why; }
enum { MNT = 0x20000, CGROUP = 0x2000000, UTS = 0x4000000, USER = 0x10000000, PIDS = 0x20000000 };
static long un(long f) { return syscall(272, f); }
static long into(int fd, long f) { return syscall(308, fd, f); }
static pid_t forked(void) /* never -1, which to kill() is everybody */
{
    pid_t p = fork();
    MUST(p >= 0);
    return p;
}
static int child(void (*f)(void)) /* what it exits with, 1000 and more: the signal that ended it */
{
    int st;
    fflush(stdout);
    pid_t p = forked();
    if (!p) failed = 0, f(), fflush(stdout), _exit(failed != 0);
    return waitpid(p, &st, 0) != p ? -1 : WIFSIGNALED(st) ? 1000 + WTERMSIG(st) : WEXITSTATUS(st);
}
static char *slurp(const char *path, char *b, size_t n)
{
    int f = open(path, O_RDONLY);
    ssize_t k = f < 0 ? -1 : read(f, b, n - 1);
    if (f >= 0) close(f);
    b[k < 0 ? 0 : k] = 0;
    return b;
}
static int spill(const char *path, const char *t)
{
    int f = open(path, O_WRONLY), e;
    ssize_t k = f < 0 ? -1 : write(f, t, strlen(t));
    e = errno;
    if (f >= 0) close(f);
    errno = e;
    return k == (ssize_t)strlen(t) ? 0 : -1;
}
static ino_t ns(const char *kind)
{
    char p[64];
    struct stat st;
    snprintf(p, sizeof p, "/proc/self/ns/%s", kind);
    return stat(p, &st) ? 0 : st.st_ino;
}
static int field(const char *path, const char *name, char *to, size_t n)
{
    char b[4096], *at = strstr(slurp(path, b, sizeof b), name);
    if (!at) return -1;
    at += strlen(name);
    at[strcspn(at, "\n")] = 0;
    snprintf(to, n, "%s", at + strspn(at, "\t"));
    return 0;
}

/* ---- numbers ---- */

static volatile sig_atomic_t heard;
static void on_sig(int s) { heard = s; }
static void *tids(void *p)
{
    *(int *)p = (int)syscall(186);
    return 0;
}
static void first(void) /* number 1 of a new one */
{
    char b[256];
    int st, tid = 0;
    MUST(getpid() == 1); /* it is about to send signals to 1 */
    CHECK(getppid() == 0 && getsid(0) == 0 && getpgrp() == 0 && syscall(186) == 1);
    pthread_t t;
    CHECK(!pthread_create(&t, 0, tids, &tid) && !pthread_join(t, 0) && tid == 2);
    pid_t p = forked();
    if (!p) _exit(getpid() == 3 && getppid() == 1 ? 0 : 1);
    CHECK(p == 3 && waitpid(-1, &st, 0) == 3 && st == 0);
    CHECK(fails(kill(4000, 0), ESRCH) && fails(kill(getppid() ? 1 : 77, 0), ESRCH) && fails(waitpid(77, &st, 0), ECHILD));
    /* what it has no handler for does not end it, if it comes from inside */
    CHECK(!kill(1, SIGTERM) && !kill(1, SIGKILL) && !kill(1, 0));
    signal(SIGUSR1, on_sig);
    CHECK(!raise(SIGUSR1) && heard == SIGUSR1);
    /* a session and a group */
    p = forked();
    if (!p) {
        int me = getpid();
        _exit(setsid() == me && getsid(0) == me && getpgrp() == me && getsid(1) == 0 ? 0 : 1);
    }
    CHECK(waitpid(p, &st, 0) == p && st == 0);
    p = forked();
    if (!p) pause();
    CHECK(!setpgid(p, p) && getpgid(p) == p && !kill(-p, SIGKILL) && waitpid(-p, &st, 0) == p && WTERMSIG(st) == SIGKILL);
    /* whose parent ends is its child */
    p = forked();
    if (!p) {
        if (!fork()) usleep(30000), _exit(getppid() == 1 ? 7 : 8);
        _exit(0);
    }
    CHECK(waitpid(p, &st, 0) == p && st == 0 && waitpid(-1, &st, 0) > p && WEXITSTATUS(st) == 7);
    /* who sent it, as a message says it */
    int s[2], on = 1;
    CHECK(!socketpair(AF_UNIX, SOCK_DGRAM, 0, s) && !setsockopt(s[0], SOL_SOCKET, SO_PASSCRED, &on, sizeof on));
    p = forked();
    if (!p) _exit(write(s[1], "x", 1) != 1);
    char c, ctl[64];
    struct iovec v = {&c, 1};
    struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = sizeof ctl};
    int who[3] = {-1, -1, -1};
    CHECK(recvmsg(s[0], &m, 0) == 1 && m.msg_controllen >= 28);
    memcpy(who, ctl + 16, 12);
    CHECK(who[0] == p && who[1] == 0 && who[2] == 0);
    CHECK(waitpid(p, &st, 0) == p && st == 0);
    /* a /proc of its own */
    MUST(!un(MNT) && !mount("none", "/", 0, MS_REC | MS_PRIVATE, 0));
    CHECK(!mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, 0));
    ssize_t n = readlink("/proc/self", b, sizeof b);
    CHECK(n == 1 && b[0] == '1' && access("/proc/1/stat", F_OK) == 0 && access("/proc/77", F_OK) == -1);
    int seen = 0;
    DIR *d = opendir("/proc");
    for (struct dirent *e; d && (e = readdir(d));) seen += e->d_name[0] >= '0' && e->d_name[0] <= '9';
    if (d) closedir(d);
    CHECK(seen == 1 && !field("/proc/self/status", "\nPid:", b, sizeof b) && !strcmp(b, "1") && !field("/proc/self/status", "\nPPid:", b, sizeof b) && !strcmp(b, "0"));
    /* and one below that */
    CHECK(!un(PIDS));
    p = forked();
    if (!p) {
        if (getpid() != 1) _exit(1);
        if (field("/proc/self/status", "\nNSpid:", b, sizeof b)) _exit(2); /* (this /proc is the outer one's) */
        char want[32];
        ssize_t k = readlink("/proc/self", want, 15);
        strcpy(want + (k < 0 ? 0 : k), "\t1");
        _exit(strcmp(b, want) != 0 ? 3 : fork() == 2 ? 0 : 4);
    }
    CHECK(waitpid(p, &st, 0) == p && st == 0);
    p = fork(); /* its first has ended, and with that all of it */
    if (!p) _exit(0);
    CHECK(fails(p, ENOMEM));
}
static void numbers(void)
{
    ino_t was = ns("pid");
    MUST(!un(PIDS));
    CHECK(ns("pid") == was);
    int st;
    fflush(stdout);
    pid_t p = forked();
    if (!p) failed = 0, first(), fflush(stdout), _exit(failed != 0);
    CHECK(p > 1 && waitpid(p, &st, 0) == p && st == 0);
}
static void ends(void)
{
    int up[2], st;
    MUST(!pipe(up) && !un(PIDS));
    pid_t p = forked();
    if (!p) {
        for (int i = 0; i < 3; i++)
            if (!fork()) signal(SIGTERM, SIG_IGN), setsid(), (void)!write(up[1], "x", 1), pause();
        char c;
        for (int i = 0; i < 3; i++) (void)!read(up[0], &c, 1);
        pause();
    }
    close(up[1]);
    usleep(100000);
    CHECK(!kill(p, SIGTERM)); /* nothing, from outside too: it has not asked for that */
    usleep(20000);
    CHECK(waitpid(p, &st, WNOHANG) == 0 && !kill(p, SIGKILL) && waitpid(p, &st, 0) == p && WTERMSIG(st) == SIGKILL);
    char c[8];
    CHECK(read(up[0], c, 8) == 0); /* nobody is left who could write */
}
static void entered(void) /* setns, by file and by process */
{
    int up[2], down[2], st, fd;
    char path[64], c;
    CHECK(!pipe(up) && !pipe(down));
    pid_t p = forked();
    if (!p) {
        if (un(PIDS | UTS | MNT)) _exit(1);
        if (!fork()) {
            if (!sethostname("inner", 5)) (void)!write(up[1], "x", 1);
            (void)!read(down[0], &c, 1);
            _exit(0);
        }
        wait(&st);
        _exit(0);
    }
    close(up[1]);
    CHECK(read(up[0], &c, 1) == 1);
    snprintf(path, sizeof path, "/proc/%d/ns/pid_for_children", p);
    CHECK((fd = open(path, O_RDONLY)) >= 0 && ioctl(fd, 0xb703) == PIDS && fails(into(fd, UTS), EINVAL) && !into(fd, PIDS));
    pid_t k = forked();
    if (!k) _exit(getpid() == 2 && getppid() == 0 ? 0 : 1);
    CHECK(k > 2 && waitpid(k, &st, 0) == k && st == 0);
    int pf = (int)syscall(434, p, 0);
    struct utsname u;
    CHECK(pf >= 0 && !into(pf, UTS) && !uname(&u) && !strcmp(u.nodename, "inner"));
    CHECK(write(down[1], "x", 1) == 1 && waitpid(p, &st, 0) == p && st == 0);
}

/* ---- users ---- */

static int uid, gid;
static void moved(void) /* to a root of his own, and the old one away, which he may as a whole */
{
    struct stat st;
    MUST(!un(MNT));
    CHECK(!mount("none", "/tmp", "tmpfs", 0, 0) && !mkdir("/tmp/old", 0755) && !chdir("/tmp"));
    if (syscall(155, ".", "old")) { /* (whose "/" is the very first there is cannot) */
        CHECK(errno == EINVAL && !chdir("/") && !umount("/tmp"));
        return;
    }
    CHECK(!chdir("/") && !stat("/old/proc", &st) && !umount2("/old", 2) && fails(stat("/old/proc", &st), ENOENT));
}
static void nobody_yet(void)
{
    struct stat st;
    char b[128], t[64];
    MUST(!un(USER));
    CHECK(getuid() == 65534 && geteuid() == 65534 && getgid() == 65534);
    CHECK(!field("/proc/self/status", "\nCapEff:", b, sizeof b) && strtoull(b, 0, 16) >> 21 & 1);
    CHECK(fails(setuid(0), EINVAL) && slurp("/proc/self/uid_map", b, sizeof b)[0] == 0);
    /* he may name himself, and nobody else, and that once */
    snprintf(t, sizeof t, "0 %d 1", uid + 1);
    CHECK(fails(spill("/proc/self/uid_map", t), EPERM));
    snprintf(t, sizeof t, "0 %d 2", uid);
    CHECK(fails(spill("/proc/self/uid_map", t), EPERM) && fails(spill("/proc/self/uid_map", "0 0"), EINVAL) && fails(spill("/proc/self/uid_map", "0 0 0"), EINVAL));
    snprintf(t, sizeof t, "0 %d 1\n", uid);
    CHECK(!spill("/proc/self/uid_map", t) && fails(spill("/proc/self/uid_map", t), EPERM) && getuid() == 0 && geteuid() == 0);
    snprintf(t, sizeof t, "0 %d 1\n", gid);
    CHECK(fails(spill("/proc/self/gid_map", t), EPERM) && !strcmp(slurp("/proc/self/setgroups", b, sizeof b), "allow\n") && !spill("/proc/self/setgroups", "deny"));
    CHECK(!spill("/proc/self/gid_map", t) && getgid() == 0 && fails(syscall(116, 0l, 0l), EPERM) && fails(spill("/proc/self/setgroups", "allow"), EPERM));
    CHECK(!stat("/", &st) && st.st_uid == (uid ? 65534u : 0u) && !stat("/proc/self/stat", &st) && st.st_uid == 0);
    /* over what is his he may all, over the rest nothing */
    if (uid) CHECK(fails(chown("/", 0, 0), EPERM) && fails(chmod("/", 0755), EPERM)); /* (what is the machine's root's is his, if that is who he was) */
    CHECK(fails(sethostname("x", 1), EPERM) && fails(mount("none", "/tmp", "tmpfs", 0, 0), EPERM) && fails(setuid(5), EINVAL));
    int f = open("/tmp/apart-file", O_CREAT | O_RDWR, 0600);
    CHECK(f >= 0 && !fstat(f, &st) && st.st_uid == 0 && st.st_gid == 0 && fails(fchown(f, 5, 5), EINVAL) && fails(mknod("/tmp/apart-dev", S_IFCHR | 0600, 0x103), EPERM));
    close(f), unlink("/tmp/apart-file");
    MUST(!un(UTS) && !un(MNT));
    CHECK(!sethostname("mine", 4));
    CHECK(!mount("none", "/tmp", "tmpfs", 0, "size=1m,mode=700") && !stat("/tmp", &st) && st.st_uid == 0 && (st.st_mode & 0777) == 0700 && !mkdir("/tmp/a", 0755) && !umount("/tmp"));
    CHECK(fails(umount2("/proc", 2), EINVAL)); /* that was here before he came */
    CHECK(child(moved) == 0);
    CHECK(child(numbers) == 0);
}
static void also_nobody(void) /* with a user of his own, all at once */
{
    MUST(!un(USER | PIDS | UTS | MNT | CGROUP));
    char t[64];
    snprintf(t, sizeof t, "1000 %d 1\n", uid);
    CHECK(!spill("/proc/self/uid_map", t) && getuid() == 1000);
    ino_t u = ns("user");
    int fd = open("/proc/self/ns/uts", O_RDONLY), of = ioctl(fd, 0xb701);
    struct stat st;
    CHECK(fd >= 0 && of >= 0 && !fstat(of, &st) && st.st_ino == u && ioctl(of, 0xb703) == USER && fails(ioctl(of, 0xb702), EPERM));
    unsigned owner = 1;
    CHECK(!ioctl(of, 0xb704, &owner) && owner == 1000);
}
static void map_of_many(void) /* by root, for another: the numbers of a range */
{
    int up[2], down[2], st;
    char c, p1[64], b[256];
    CHECK(!pipe(up) && !pipe(down));
    pid_t p = forked();
    if (!p) {
        failed = 0;
        MUST(!un(USER));
        (void)!write(up[1], "x", 1);
        (void)!read(down[0], &c, 1);
        gid_t g[2] = {3, 4};
        CHECK(getuid() == 0 && getgid() == 0 && !setgroups(2, g) && !setgid(7) && !setuid(9) && getuid() == 9 && fails(setuid(0), EPERM));
        (void)!write(up[1], "x", 1);
        (void)!read(down[0], &c, 1);
        fflush(stdout), _exit(failed != 0);
    }
    CHECK(read(up[0], &c, 1) == 1);
    snprintf(p1, sizeof p1, "/proc/%d/uid_map", p);
    CHECK(fails(spill(p1, "0 100000 10\n5 200000 1\n"), EINVAL) && !spill(p1, "0 0 1\n1 100000 65536\n"));
    snprintf(p1, sizeof p1, "/proc/%d/gid_map", p);
    CHECK(!spill(p1, "0 0 1\n1 100000 65536\n") && write(down[1], "x", 1) == 1 && read(up[0], &c, 1) == 1);
    snprintf(p1, sizeof p1, "/proc/%d/status", p);
    CHECK(!field(p1, "\nUid:", b, sizeof b) && atoi(b) == 100008 && !field(p1, "\nGroups:", b, sizeof b) && !strncmp(b, "100002 100003", 13));
    CHECK(write(down[1], "x", 1) == 1 && waitpid(p, &st, 0) == p && st == 0);
}

/* ---- names, control groups ---- */

static void names(void)
{
    struct utsname a, b;
    ino_t was = ns("uts");
    MUST(!uname(&a) && !un(UTS));
    CHECK(ns("uts") != was && !uname(&b) && !strcmp(a.nodename, b.nodename));
    CHECK(!sethostname("other", 5) && !uname(&b) && !strcmp(b.nodename, "other"));
}
static void groups(void)
{
    char b[256];
    CHECK(!un(CGROUP) && !strcmp(strstr(slurp("/proc/self/cgroup", b, sizeof b), "0::") ? strstr(b, "0::") : "", "0::/\n"));
}
static void *alone(void *arg) /* a thread: names it may have for itself */
{
    struct utsname u;
    ino_t *w = arg;
    char p[64];
    struct stat st;
    int ok = !un(UTS) && !sethostname("thread", 6) && !uname(&u) && !strcmp(u.nodename, "thread") && fails(un(USER), EINVAL);
    snprintf(p, sizeof p, "/proc/self/task/%ld/ns/uts", syscall(186));
    ok = ok && !stat(p, &st) && st.st_ino != *w;
    return (void *)(long)ok;
}
static void threads(void)
{
    pthread_t t;
    void *ok = 0;
    struct utsname a, b;
    ino_t was = ns("uts");
    CHECK(!uname(&a) && !pthread_create(&t, 0, alone, &was) && !pthread_join(t, &ok) && ok && !uname(&b) && !strcmp(a.nodename, b.nodename) && ns("uts") == was);
}

/* ---- clone3 ---- */

static void third(void)
{
    uint64_t a[11] = {PIDS | UTS | 0x1000 /* PIDFD */ | 0x100000 /* PARENT_SETTID */ | 0x1000000 /* CHILD_SETTID */};
    int pf = -1, up = 0, its = 0, st;
    a[1] = (uint64_t)(uintptr_t)&pf, a[2] = (uint64_t)(uintptr_t)&its, a[3] = (uint64_t)(uintptr_t)&up, a[4] = SIGCHLD;
    signal(SIGUSR2, on_sig);
    a[0] |= 1ull << 32; /* CLEAR_SIGHAND */
    long p = syscall(435, a, sizeof a);
    if (!p) {
        struct sigaction sa;
        _exit(its == 1 && syscall(39) == 1 && !sigaction(SIGUSR2, 0, &sa) && sa.sa_handler == SIG_DFL ? 5 : 6);
    }
    siginfo_t si;
    memset(&si, 0, sizeof si);
    CHECK(p > 1 && up == p && pf >= 0 && !syscall(247 /* waitid */, 3 /* P_PIDFD */, pf, &si, 4 /* WEXITED */, 0) && si.si_pid == p && si.si_status == 5);
    a[0] = 1;
    CHECK(fails(syscall(435, a, sizeof a), EINVAL) && fails(syscall(435, a, 8), EINVAL));
    (void)st;
}
static void whole(void)
{
    uid = (int)getuid(), gid = (int)getgid();
    CHECK(child(nobody_yet) == 0);
    CHECK(child(also_nobody) == 0);
}
static void refused(void) { CHECK(fails(un(UTS), EPERM) && fails(un(PIDS), EPERM) && fails(un(MNT), EPERM)); }
static void as_other(void)
{
    if (setgroups(0, 0) || setgid(1000) || setuid(1000)) _exit(9);
    execl("/proc/self/exe", "apart", "self", (char *)0); /* (until then Linux keeps its own /proc/self from it) */
    _exit(8);
}
/* The clocks that count from boot, ahead or behind. */
static double at(int clock, int raw)
{
    struct timespec t = {0};
    if (raw ? (int)syscall(228 /* clock_gettime */, clock, &t) : clock_gettime(clock, &t)) return -1;
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
static int put_in(const char *file, const char *s)
{
    const int f = open(file, O_WRONLY), n = f < 0 ? -1 : (int)write(f, s, strlen(s)), e = errno;
    if (f >= 0) close(f);
    return errno = e, n == (int)strlen(s) ? 0 : -1;
}
static int clocks(void)
{
    enum { NEWTIME = 0x80 };
    char was[64], now[64], later[64], text[256] = "";
    const double m = at(1, 0), b = at(7, 0), real = at(0, 0);
    ssize_t n = readlink("/proc/self/ns/time", was, sizeof was);
    if (n < 0) return 0; /* (a kernel without them) */
    MUST(!un(getuid() ? 0x10000000 | NEWTIME : NEWTIME));
    CHECK(readlink("/proc/self/ns/time", now, sizeof now) == n && !memcmp(was, now, (size_t)n));
    CHECK(readlink("/proc/self/ns/time_for_children", later, sizeof later) == n && memcmp(was, later, (size_t)n));
    CHECK(put_in("/proc/self/timens_offsets", "nonsense 1 1") == -1 && errno == EINVAL);
    CHECK(put_in("/proc/self/timens_offsets", "monotonic -99999999 0") == -1 && errno == ERANGE);
    CHECK(!put_in("/proc/self/timens_offsets", "monotonic 100000 500000000\nboottime 7000000 0\n"));
    const int f = open("/proc/self/timens_offsets", O_RDONLY);
    long s[2] = {0}, ns[2] = {1, 1};
    CHECK(f >= 0 && read(f, text, 255) > 0 && sscanf(text, "monotonic %ld %ld boottime %ld %ld", s, ns, s + 1, ns + 1) == 4 && s[0] == 100000 && ns[0] == 500000000 && s[1] == 7000000 && !ns[1]);
    close(f);
    CHECK(at(1, 0) - m < 1000); /* not for him who asked */
    int st, p = fork();
    if (!p) {
        failed = 0;
        for (int raw = 0; raw < 2; raw++) {
            CHECK(at(1, raw) - m >= 100000 && at(1, raw) - m < 101000 && at(4, raw) - m > 99000 && at(7, raw) - b >= 7000000 && at(7, raw) - b < 7001000);
            CHECK(at(0, raw) - real < 1000);
        }
        struct timespec t, z = {0};
        const double before = at(1, 1);
        clock_gettime(1, &t), t.tv_sec += t.tv_nsec >= 950000000, t.tv_nsec = (t.tv_nsec + 50000000) % 1000000000;
        CHECK(!syscall(230 /* clock_nanosleep */, 1, 1 /* until then */, &t, NULL) && at(1, 1) - before >= 0.049 && at(1, 1) - before < 30);
        CHECK(!syscall(230, 1, 1, &z, NULL));
        double up = 0;
        FILE *u = fopen("/proc/uptime", "r");
        CHECK(u && fscanf(u, "%lf", &up) == 1 && up - b >= 6999999 && up - b < 7001000);
        CHECK(put_in("/proc/self/timens_offsets", "monotonic 5 0") == -1 && errno == EACCES); /* somebody lives by it */
        const int c = fork();
        if (!c) _exit(at(1, 0) - m < 100000);
        CHECK(waitpid(c, &st, 0) == c && !st);
        _exit(failed);
    }
    CHECK(waitpid(p, &st, 0) == p && !st);
    return failed;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "self") && getuid())
        return whole(), child(refused) ? failed++ : 0, puts(failed ? "apart: FAILED (as another)" : "apart: ok, as another"), failed != 0;
    if (getuid() == 0) MUST(!un(MNT | UTS) && !mount("none", "/", 0, MS_REC | MS_PRIVATE, 0));
    CHECK(child(numbers) == 0);
    CHECK(child(ends) == 0);
    CHECK(child(entered) == 0);
    CHECK(child(names) == 0);
    CHECK(child(groups) == 0);
    CHECK(child(threads) == 0);
    CHECK(child(clocks) == 0);
    CHECK(child(third) == 0);
    whole();
    CHECK(child(map_of_many) == 0);
    CHECK(child(as_other) == 0);
    puts(failed ? "apart: FAILED" : "apart: ok");
    return failed != 0;
}
