/* What a process can find out about itself and the others, and the calls around that which programs of a whole system make: /proc by
   process, /dev/fd, links that are not paths, a process's own "/", timers, waitid, children whose parent has gone, limits, copies from file
   to file. Says "world: ok" and exits with 0, or says what failed. The same on Linux, as root. */
#define _GNU_SOURCE
#include "lacks.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>

enum { ALL = 0, ONE = 1, ENDED = 4, LEAVE = 0x1000000 }; /* waitid's */
#ifndef O_PATH
#define O_PATH 010000000
#endif
#ifndef AT_EMPTY_PATH
#define AT_EMPTY_PATH 0x1000
#endif
static int failed;
#define CHECK(x) \
    do { \
        if (!(x)) printf("world: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno), failed++; \
    } while (0)
static int fails(long r, int why) { return r == -1 && errno == why; }
static char text[65536];
static long slurp(const char *path) /* into text, with a NUL after it */
{
    long n = 0, r;
    int fd = open(path, O_RDONLY);
    text[0] = 0;
    if (fd < 0) return -1;
    while ((r = read(fd, text + n, sizeof text - 1 - (size_t)n)) > 0) n += r;
    close(fd), text[n] = 0;
    return r < 0 ? -1 : n;
}
static char *of(int pid, const char *what)
{
    static char path[64];
    snprintf(path, sizeof path, "/proc/%d/%s", pid, what);
    return path;
}
static long field(const char *name) /* a number out of text: "Name:\t123" */
{
    char *s = strstr(text, name);
    return s ? strtol(s + strlen(name), 0, 10) : -1;
}
static int says(const char *path, const char *what) /* a link: exactly that */
{
    char to[4096];
    ssize_t n = readlink(path, to, sizeof to - 1);
    if (n < 0) return 0;
    to[n] = 0;
    return !strcmp(to, what);
}
static int has(const char *dir, const char *name)
{
    DIR *d = opendir(dir);
    int found = 0;
    for (struct dirent *e; d && (e = readdir(d));) found |= !strcmp(e->d_name, name);
    if (d) closedir(d);
    return found;
}
static void ms(int n) { nanosleep(&(struct timespec){n / 1000, n % 1000 * 1000000}, 0); }

static void about_processes(void)
{
    int me = getpid(), p[2], q[2], st, fd;
    char num[16], b[64];
    struct stat a, c;
    snprintf(num, sizeof num, "%d", me);
    CHECK(says("/proc/self", num) && has("/proc", num) && !has("/proc", "0"));
    CHECK(slurp("/proc/self/stat") > 0 && atoi(text) == me && strstr(text, " (world) R "));
    CHECK(slurp("/proc/self/status") > 0 && !strncmp(text, "Name:\tworld\n", 12) && field("\nPid:") == me && field("\nPPid:") == getppid() && field("\nThreads:") == 1 && field("\nVmRSS:") > 0);
    CHECK(slurp("/proc/self/statm") > 0 && atoi(text) > 0);
    CHECK(slurp("/proc/self/maps") > 0 && strstr(text, "[stack]") && strstr(text, " r-xp "));
    CHECK(slurp("/proc/self/limits") > 0 && strstr(text, "Max open files"));
    CHECK(slurp("/proc/self/mounts") > 0 && strstr(text, " / ") && slurp("/proc/mounts") > 0 && slurp("/proc/self/mountinfo") > 0 && strstr(text, " - "));
    CHECK(slurp("/proc/no") == -1 && errno == ENOENT && slurp("/proc/999999999/stat") == -1 && errno == ENOENT);
    CHECK(slurp("/proc/self/task/self/stat") == -1 && errno == ENOENT);

    /* another one: its words, its surroundings, its files, and that it is there and gone */
    CHECK(!pipe(p) && !pipe(q));
    pid_t pid = fork();
    if (!pid) {
        close(p[0]), close(q[1]);
        if (chdir("/dev") || dup2(q[0], 50) != 50 || dup2(p[1], 51) != 51) _exit(1);
        close(p[1]), close(q[0]);
        execle("/proc/self/exe", "world", "wait", "two words", "", (char *)0, (char *[]){"COLOUR=green", "SIZE=9", 0});
        _exit(2);
    }
    close(p[1]), close(q[0]);
    CHECK(read(p[0], b, 1) == 1); /* it runs */
    CHECK(slurp(of(pid, "cmdline")) == 22 && !memcmp(text, "world\0wait\0two words\0\0", 22));
    CHECK(slurp(of(pid, "environ")) == 20 && !memcmp(text, "COLOUR=green\0SIZE=9\0", 20));
    CHECK(slurp(of(pid, "stat")) > 0 && atoi(text) == pid && has("/proc", (snprintf(num, sizeof num, "%d", (int)pid), num)));
    CHECK(says(of(pid, "cwd"), "/dev") && says(of(pid, "root"), "/") && !stat(of(pid, "cwd/null"), &a) && !stat("/dev/null", &c) && a.st_ino == c.st_ino);
    CHECK(has(of(pid, "fd"), "50") && has(of(pid, "fd"), "51") && !has(of(pid, "fd"), "49") && has(of(pid, "task"), num));
    CHECK(!stat(of(pid, "fd/51"), &a) && !fstat(p[0], &c) && S_ISFIFO(a.st_mode) && a.st_ino == c.st_ino);
    snprintf(b, sizeof b, "pipe:[%lu]", (unsigned long)c.st_ino);
    CHECK(says(of(pid, "fd/51"), b));
    CHECK(slurp(of(pid, "status")) > 0 && field("\nPPid:") == me);
    CHECK((fd = open(of(pid, "oom_score_adj"), O_RDWR)) >= 0 && write(fd, "300\n", 4) == 4 && !close(fd) && slurp(of(pid, "oom_score_adj")) == 4 && atoi(text) == 300);
    CHECK((fd = open(of(pid, "stat"), O_RDONLY)) >= 0);
    CHECK(write(q[1], "x", 1) == 1);
    siginfo_t info = {0};
    CHECK(!syscall(247 /* waitid */, ONE, pid, &info, ENDED | LEAVE, 0) && info.si_pid == pid && info.si_code == CLD_EXITED && info.si_status == 7);
    CHECK(slurp(of(pid, "stat")) > 0 && strstr(text, ") Z ") && slurp(of(pid, "cmdline")) == 0 && !has(of(pid, "fd"), "50"));
    CHECK(!syscall(247 /* waitid */, ALL, 0, &info, ENDED, 0) && info.si_pid == pid && fails(waitpid(pid, &st, 0), ECHILD) && fails(syscall(247 /* waitid */, ALL, 0, &info, ENDED, 0), ECHILD));
    CHECK(fails(read(fd, b, sizeof b), ESRCH) && !close(fd) && slurp(of(pid, "stat")) == -1 && !has("/proc", num));
    close(p[0]), close(q[1]);
}

static void about_the_machine(void)
{
    CHECK(slurp("/proc/uptime") > 0 && atof(text) > 0);
    CHECK(slurp("/proc/loadavg") > 0 && strchr(text, '/'));
    CHECK(slurp("/proc/stat") > 0 && !strncmp(text, "cpu  ", 5) && strstr(text, "\ncpu0 ") && field("\nbtime ") > 1000000000 && field("\nprocesses ") > 0);
    CHECK(slurp("/proc/version") > 0 && !strncmp(text, "Linux version ", 14));
    CHECK(slurp("/proc/filesystems") > 0 && slurp("/proc/sys/kernel/osrelease") > 0 && slurp("/proc/sys/kernel/pid_max") > 0 && atoi(text) > 1000);
    char id[64];
    CHECK(slurp("/proc/sys/kernel/random/boot_id") == 37 && (memcpy(id, text, 38), slurp("/proc/sys/kernel/random/boot_id") == 37) && !strcmp(id, text));
    CHECK(slurp("/proc/sys/kernel/random/uuid") == 37 && text[14] == '4' && (memcpy(id, text, 38), slurp("/proc/sys/kernel/random/uuid") == 37) && strcmp(id, text));
}

static void links_that_are_files(void)
{
    char b[64], name[64];
    struct stat a, c;
    int fd, fd2, p[2];
    /* a file under its number, open anew from the start; one that has lost its name; a pipe, whose other end may have gone */
    CHECK((fd = open("/tmp/w", O_RDWR | O_CREAT | O_TRUNC, 0600)) >= 0 && write(fd, "hello", 5) == 5);
    snprintf(name, sizeof name, "/dev/fd/%d", fd);
    CHECK(says(name, "/tmp/w") && (fd2 = open(name, O_RDONLY)) >= 0 && read(fd2, b, 9) == 5 && !close(fd2));
    CHECK(!unlink("/tmp/w") && !stat(name, &a) && !fstat(fd, &c) && a.st_ino == c.st_ino && (fd2 = open(name, O_RDWR)) >= 0 && read(fd2, b, 9) == 5 && !close(fd2) && !close(fd));
    CHECK(fails(open(name, O_RDONLY), ENOENT));
    CHECK(!pipe(p) && write(p[1], "ab", 2) == 2 && !close(p[1]));
    snprintf(name, sizeof name, "/dev/fd/%d", p[0]);
    CHECK((fd = open(name, O_RDONLY)) >= 0 && read(p[0], b, 1) == 1 && read(fd, b, 9) == 1 && b[0] == 'b' && read(fd, b, 9) == 0 && !close(fd) && !close(p[0]));
    CHECK(says("/dev/stdout", "/proc/self/fd/1") && (fd = open("/dev/full", O_WRONLY)) >= 0 && fails(write(fd, b, 1), ENOSPC) && !close(fd));
    CHECK((fd = (int)syscall(319 /* memfd_create */, "mine", 0)) >= 0);
    snprintf(name, sizeof name, "/proc/self/fd/%d", fd);
    CHECK(says(name, "/memfd:mine (deleted)") && !close(fd));
    /* a link to what is not there yet: opening it makes that */
    unlink("/tmp/w1"), unlink("/tmp/w2");
    CHECK(!symlink("w2", "/tmp/w1") && fails(open("/tmp/w1", O_WRONLY | O_CREAT | O_EXCL, 0600), EEXIST) && (fd = open("/tmp/w1", O_WRONLY | O_CREAT, 0600)) >= 0 && !close(fd) && !lstat("/tmp/w2", &a) && S_ISREG(a.st_mode));
    CHECK(!unlink("/tmp/w1") && !unlink("/tmp/w2"));
    /* only a place */
    CHECK((fd = open("/tmp", O_PATH | O_DIRECTORY)) >= 0 && fails(read(fd, b, 1), EBADF) && (fd2 = openat(fd, "../proc/version", O_RDONLY)) >= 0 && !close(fd2) && !close(fd));
}

static void a_way_with_rules(void) /* openat2 */
{
    struct {
        uint64_t flags, mode, resolve;
    } how = {O_RDONLY, 0, 0};
    enum { NO_MAGIC = 2, NO_LINKS = 4, BENEATH = 8, IN_ROOT = 16 };
    mkdir("/tmp/wd", 0755), mkdir("/tmp/wd/in", 0755);
    int fd = open("/tmp/wd/in/f", O_WRONLY | O_CREAT, 0600), at = open("/tmp/wd", O_RDONLY), r;
    CHECK(fd >= 0 && !close(fd) && at >= 0 && !symlink("in/f", "/tmp/wd/l") && !symlink("/in/f", "/tmp/wd/abs"));
#define GO(path, rule) (how.resolve = (rule), r = (int)syscall(437, at, path, &how, sizeof how))
    CHECK(GO("in/../l", BENEATH) >= 0 && !close(r) && fails(GO("../wd/l", BENEATH), EXDEV) && fails(GO("abs", BENEATH), EXDEV) && fails(GO("l", NO_LINKS), ELOOP));
    CHECK(GO("abs", IN_ROOT) >= 0 && !close(r) && GO("../../in/f", IN_ROOT) >= 0 && !close(r) && fails(GO("abs", 0), ENOENT) && fails(GO("/proc/self/cwd", NO_MAGIC), ELOOP));
    CHECK(fails(GO("l", 1 << 20), EINVAL));
    CHECK(!unlink("/tmp/wd/l") && !unlink("/tmp/wd/abs") && !unlink("/tmp/wd/in/f") && !rmdir("/tmp/wd/in"));
    /* a "/" of one's own */
    CHECK(!mkdir("/tmp/wd/sub", 0755));
    pid_t pid = fork();
    if (!pid) {
        char b[64];
        struct stat s, t;
        int ok = !stat("/tmp/wd/sub", &s) && !chroot("/tmp/wd") && !stat("/sub", &t) && s.st_ino == t.st_ino && !chdir("/sub") && getcwd(b, sizeof b) && !strcmp(b, "/sub");
        ok = ok && !chdir("../../..") && getcwd(b, sizeof b) && !strcmp(b, "/") && !access("sub", F_OK) && fails(access("/proc", F_OK), ENOENT);
        _exit(ok ? 0 : 1);
    }
    int st;
    CHECK(waitpid(pid, &st, 0) == pid && st == 0 && !rmdir("/tmp/wd/sub") && !rmdir("/tmp/wd") && !close(at));
}

static volatile sig_atomic_t hits, value;
static void hit(int sig, siginfo_t *i, void *ctx)
{
    (void)sig, (void)ctx;
    hits++, value = i->si_code == -2 ? ((int *)(void *)i)[6] /* si_value */ : -1;
}
static void timers(void)
{
    struct sigaction act = {.sa_sigaction = hit, .sa_flags = SA_SIGINFO | SA_RESTART};
    struct {
        union sigval v;
        int32_t sig, how, tid, pad[11];
    } ev = {.v.sival_int = 42, .sig = SIGUSR2};
    int id[2];
    struct {
        struct timespec every, first;
    } t = {{0, 0}, {0, 20000000}}, left;
    CHECK(!sigaction(SIGUSR2, &act, 0) && !syscall(222 /* timer_create */, CLOCK_MONOTONIC, &ev, &id[0]) && !syscall(223 /* timer_settime */, id[0], 0, &t, 0));
    for (int i = 0; i < 200 && !hits; i++) ms(5);
    CHECK(hits == 1 && value == 42 && !syscall(224 /* timer_gettime */, id[0], &left) && !left.first.tv_sec && !left.first.tv_nsec);
    t.every.tv_nsec = 5000000, ev.how = 1 /* tells nobody */;
    CHECK(!syscall(222 /* timer_create */, CLOCK_REALTIME, &ev, &id[1]) && !syscall(223 /* timer_settime */, id[1], 0, &t, 0) && !syscall(223 /* timer_settime */, id[0], 0, &t, 0));
    for (int i = 0; i < 200 && hits < 4; i++) ms(5);
    CHECK(hits >= 4 && !syscall(224 /* timer_gettime */, id[1], &left) && left.every.tv_nsec == 5000000 && left.first.tv_nsec > 0 && left.first.tv_nsec <= 5000000);
    CHECK(!syscall(226 /* timer_delete */, id[0]) && !syscall(226 /* timer_delete */, id[1]) && fails(syscall(226 /* timer_delete */, id[1]), EINVAL));
    int was = hits;
    ms(20);
    CHECK(hits == was || hits == was + 1);
}

static void families(void)
{
    /* what a child leaves behind is ours, if we say that we want it */
    int p[2], st;
    char b[16];
    CHECK(!syscall(157 /* prctl */, 36, 1, 0, 0, 0) && !pipe(p));
    pid_t pid = fork();
    if (!pid) {
        pid_t kid = fork();
        if (!kid) {
            ms(20000);
            _exit(13);
        }
        _exit(write(p[1], &kid, sizeof kid) != sizeof kid);
    }
    pid_t kid = 0;
    CHECK(read(p[0], &kid, sizeof kid) == sizeof kid && waitpid(pid, &st, 0) == pid && st == 0 && kid > 0);
    for (int i = 0; i < 400 && (slurp(of(kid, "status")) < 0 || field("\nPPid:") != getpid()); i++) ms(5);
    CHECK(field("\nPPid:") == getpid() && !kill(kid, SIGKILL) && waitpid(-1, &st, 0) == kid && !syscall(157 /* prctl */, 36, 0, 0, 0, 0));
    close(p[0]), close(p[1]);
    /* a signal when the parent goes */
    CHECK(!pipe(p));
    if (!(pid = fork())) {
        if (!fork()) {
            struct sigaction act = {.sa_sigaction = hit, .sa_flags = SA_SIGINFO};
            hits = 0, sigaction(SIGUSR2, &act, 0), syscall(157 /* prctl */, 1, SIGUSR2, 0, 0, 0);
            if (write(p[1], "r", 1) != 1) _exit(1);
            for (int i = 0; i < 400 && !hits; i++) ms(5);
            _exit(write(p[1], hits ? "y" : "n", 1) != 1);
        }
        _exit(read(p[0], b, 1) != 1);
    }
    CHECK(waitpid(pid, &st, 0) == pid && st == 0 && !close(p[1]) && read(p[0], b, 1) == 1 && b[0] == 'y' && !close(p[0]));
}

static void numbers(void) /* of open files */
{
    struct {
        uint64_t soft, hard;
    } l, was;
    int st, fd;
    CHECK(!syscall(302 /* prlimit64 */, 0, 7, 0, &was) && was.soft >= 256 && was.hard >= was.soft);
    pid_t pid = fork();
    if (!pid) {
        int ok = 1;
        l = was, l.soft = 700;
        ok &= !syscall(302 /* prlimit64 */, 0, 7, &l, 0) && dup2(1, 699) == 699 && fails(dup2(1, 700), EBADF) && fails(fcntl(1, F_DUPFD, 700), EINVAL) && fcntl(1, F_DUPFD, 650) == 650;
        while ((fd = dup(1)) >= 0) {}
        ok &= errno == EMFILE && !syscall(436, 3, ~0u, 4 /* close-on-exec */) && fcntl(699, F_GETFD) == FD_CLOEXEC;
        ok &= !syscall(436, 3, 698, 0) && fails(fcntl(650, F_GETFD), EBADF) && fcntl(699, F_GETFD) == FD_CLOEXEC && (fd = dup(1)) == 3 && fails(syscall(436, 5, 4, 0), EINVAL);
        if (!fork()) _exit(fcntl(699, F_GETFD) == FD_CLOEXEC ? 0 : 1); /* it has them all */
        ok &= wait(&st) > 0 && st == 0;
        l.soft = l.hard + 1;
        ok &= fails(syscall(302 /* prlimit64 */, 0, 7, &l, 0), EINVAL);
        _exit(ok ? 0 : 1);
    }
    CHECK(waitpid(pid, &st, 0) == pid && st == 0);
}

static void from_file_to_file(void)
{
    int a = open("/tmp/wa", O_RDWR | O_CREAT | O_TRUNC, 0600), b = open("/tmp/wb", O_RDWR | O_CREAT | O_TRUNC, 0600), p[2];
    static char in[200000], out[200000];
    for (size_t i = 0; i < sizeof in; i++) in[i] = (char)(i * 2654435761u >> 11);
    CHECK(a >= 0 && b >= 0 && write(a, in, sizeof in) == sizeof in && !lseek(a, 0, SEEK_SET));
    long n = 0, r;
    while ((r = syscall(326, a, 0, b, 0, sizeof in, 0)) > 0) n += r;
    CHECK(r == 0 && n == sizeof in && lseek(a, 0, SEEK_CUR) == sizeof in && lseek(b, 0, SEEK_CUR) == sizeof in && pread(b, out, sizeof out, 0) == sizeof out && !memcmp(in, out, sizeof in));
    int64_t from = 1000, to = 5;
    CHECK(syscall(326, a, &from, b, &to, 300, 0) == 300 && from == 1300 && to == 305 && pread(b, out, 300, 5) == 300 && !memcmp(in + 1000, out, 300) && lseek(b, 0, SEEK_CUR) == sizeof in);
    CHECK(!pipe(p) && (from = 70000, syscall(40 /* sendfile */, p[1], a, &from, 50000)) == 50000 && from == 120000);
    for (n = 0; n < 50000 && (r = read(p[0], out + n, sizeof out - (size_t)n)) > 0;) n += r;
    CHECK(n == 50000 && !memcmp(in + 70000, out, 50000) && fails(syscall(40 /* sendfile */, 1, p[0], 0, 5), EINVAL));
    CHECK(fails(syscall(221 /* fadvise64 */, p[0], 0, 0, 0), ESPIPE) && !syscall(221 /* fadvise64 */, a, 0, 0, 3));
    CHECK(fails(syscall(191 /* getxattr */, "/tmp/wa", "user.x", out, 10), ENODATA) && syscall(194 /* listxattr */, "/tmp/wa", out, 100) == 0 && fails(syscall(194 /* listxattr */, "/tmp/none", out, 100), ENOENT));
    struct {
        void *p;
        size_t n;
    } v = {out, 10};
    CHECK(lseek(a, 40, SEEK_SET) == 40 && syscall(327, a, &v, 1, -1l, -1l, 0) == 10 && !memcmp(out, in + 40, 10) && lseek(a, 0, SEEK_CUR) == 50 && syscall(327, a, &v, 1, 7l, 0l, 0) == 10 && !memcmp(out, in + 7, 10) && lseek(a, 0, SEEK_CUR) == 50);
    /* chmod by way of a file's number alone; not of a link */
    struct stat st;
    CHECK(!syscall(452, b, "", 0640, AT_EMPTY_PATH) && !fstat(b, &st) && (st.st_mode & 07777) == 0640 && !symlink("wa", "/tmp/wl") && fails(syscall(452, AT_FDCWD, "/tmp/wl", 0600, AT_SYMLINK_NOFOLLOW), EOPNOTSUPP));
    CHECK(!unlink("/tmp/wl") && !unlink("/tmp/wa") && !unlink("/tmp/wb") && !close(a) && !close(b) && !close(p[0]) && !close(p[1]));
}

/* Signals and timers as files: signalfd, timerfd. */
static void signal_files(void)
{
    enum { SFD = 289, TCREATE = 283, TSET = 286, TGET = 287 };
    unsigned long set = 1ul << (SIGUSR1 - 1) | 1ul << (SIGCHLD - 1), n;
    unsigned info[32];
    long ts[4] = {0, 0, 0, 30000000}, was[4];
    int fd, st;
    CHECK(!syscall(14 /* rt_sigprocmask */, 0, &set, 0l, 8l));
    CHECK((fd = (int)syscall(SFD, -1, &set, 8l, O_NONBLOCK | O_CLOEXEC)) >= 0 && fails(read(fd, info, sizeof info), EAGAIN) && fails(read(fd, info, 100), EINVAL));
    struct pollfd p = {fd, POLLIN, 0};
    CHECK(poll(&p, 1, 0) == 0 && !kill(getpid(), SIGUSR1) && poll(&p, 1, 0) == 1 && p.revents == POLLIN);
    CHECK(read(fd, info, sizeof info) == 128 && info[0] == SIGUSR1 && (int)info[2] == 0 && info[3] == (unsigned)getpid() && poll(&p, 1, 0) == 0);
    pid_t pid = fork();
    if (!pid) usleep(20000), _exit(7);
    CHECK(poll(&p, 1, 3000) == 1 && read(fd, info, sizeof info) == 128 && info[0] == SIGCHLD && info[2] == 1 && info[3] == (unsigned)pid && info[10] == 7 && waitpid(pid, &st, 0) == pid);
    CHECK(syscall(SFD, fd, &(unsigned long){1ul << (SIGUSR2 - 1)}, 8l, 0l) == fd && !kill(getpid(), SIGUSR1) && poll(&p, 1, 0) == 0 && syscall(SFD, fd, &set, 8l, 0l) == fd && poll(&p, 1, 0) == 1);
    CHECK(!fcntl(fd, F_SETFL, 0) && read(fd, info, sizeof info) == 128 && fails(syscall(SFD, 0, &set, 8l, 0l), EINVAL));
    if (!(pid = fork())) usleep(20000), _exit(kill(getppid(), SIGUSR1));
    CHECK(read(fd, info, sizeof info) == 128 && info[0] == SIGUSR1 && info[3] == (unsigned)pid && waitpid(pid, &st, 0) == pid && read(fd, info, sizeof info) == 128 && info[0] == SIGCHLD);
    CHECK(!close(fd) && !syscall(14, 1, &set, 0l, 8l));

    CHECK((fd = (int)syscall(TCREATE, 1, O_NONBLOCK)) >= 0 && fails(read(fd, &n, 8), EAGAIN) && !syscall(TGET, fd, was) && !was[2] && !was[3]);
    p = (struct pollfd){fd, POLLIN, 0};
    CHECK(poll(&p, 1, 0) == 0 && !syscall(TSET, fd, 0l, ts, 0l) && !syscall(TGET, fd, was) && was[3] > 0 && was[3] <= 30000000 && poll(&p, 1, 3000) == 1 && read(fd, &n, 8) == 8 && n == 1 && poll(&p, 1, 0) == 0);
    ts[1] = 10000000, ts[3] = 1;
    CHECK(!syscall(TSET, fd, 0l, ts, 0l) && !usleep(55000) && read(fd, &n, 8) == 8 && n >= 5 && !fcntl(fd, F_SETFL, 0) && read(fd, &n, 8) == 8 && n >= 1);
    ts[1] = ts[3] = 0;
    CHECK(!syscall(TSET, fd, 0l, ts, was) && was[1] == 10000000 && !usleep(20000) && !fcntl(fd, F_SETFL, O_NONBLOCK) && fails(read(fd, &n, 8), EAGAIN));
    ts[2] = 1; /* a time long gone */
    CHECK(!syscall(TSET, fd, 1l, ts, 0l) && poll(&p, 1, 3000) == 1 && read(fd, &n, 8) == 8 && n == 1 && fails(write(fd, &n, 8), EINVAL) && fails(syscall(TSET, 0, 0l, ts, 0l), EINVAL) && !close(fd));
}

int main(int argc, char **argv)
{
    char c;
    if (argc > 1 && !strcmp(argv[1], "wait")) return write(51, "r", 1) == 1 && read(50, &c, 1) == 1 ? 7 : 1;
    about_processes();
    about_the_machine();
    links_that_are_files();
    a_way_with_rules();
    timers();
    families();
    numbers();
    from_file_to_file();
    signal_files();
    if (!failed) printf("world: ok\n");
    return failed != 0;
}
