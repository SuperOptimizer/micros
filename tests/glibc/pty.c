/* Pseudo-terminals, sessions and job control, as a terminal window and a shell in it use them: lines, keys and echo, sizes, the foreground group,
   ^C, ^Z and SIGCONT, reads from the background, and the end of either side. Says "pty: ok" and exits with 0, or says what failed. The same on
   Linux, as root. */
#define _GNU_SOURCE
#include "lacks.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>

static int failed;
#define CHECK(x) \
    do { \
        if (!(x)) printf("pty: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno), failed++; \
    } while (0)
enum { GPTN = (int)0x80045430, SPTLCK = 0x40045431, GPTPEER = 0x5441, SCTTY = 0x540e, NOTTY = 0x5422, GPGRP = 0x540f, SPGRP = 0x5410, GWINSZ = 0x5413, SWINSZ = 0x5414, NREAD = 0x541b, GSID = 0x5429 };
static int fails(long r, int why) { return r == -1 && errno == why; }
static void ms(int n) { nanosleep(&(struct timespec){n / 1000, n % 1000 * 1000000}, 0); }
static char slave[32];
static int new_pty(void)
{
    int m = open("/dev/ptmx", O_RDWR | O_NOCTTY), n = -1, off = 0;
    CHECK(m >= 0 && !ioctl(m, GPTN, &n) && n >= 0);
    snprintf(slave, sizeof slave, "/dev/pts/%d", n);
    CHECK(fails(open(slave, O_RDWR | O_NOCTTY), EIO) && !ioctl(m, SPTLCK, &off));
    return m;
}
static int comes(int fd, const char *want, int only) /* that, in as many pieces as it likes; only: and nothing more */
{
    char b[256];
    size_t n = 0, l = strlen(want);
    struct pollfd p = {fd, POLLIN, 0};
    while (n < l && n < sizeof b - 1 && poll(&p, 1, 2000) == 1) {
        ssize_t r = read(fd, b + n, l - n);
        if (r <= 0) break;
        n += (size_t)r;
    }
    b[n] = 0;
    int ok = n == l && !memcmp(b, want, l) && (!only || poll(&p, 1, 0) == 0);
    if (!ok) printf("pty: not \"%s\" but \"%s\"\n", want, b);
    return ok;
}
#define gives(fd, s) comes(fd, s, 1)
static int put(int fd, const char *s) { return write(fd, s, strlen(s)) == (ssize_t)strlen(s); }
static int said(int fd, const char *want) /* one read */
{
    char b[256];
    ssize_t n = read(fd, b, sizeof b);
    return n == (ssize_t)strlen(want) && !memcmp(b, want, (size_t)n);
}

static void lines_and_keys(void)
{
    int m = new_pty(), s = open(slave, O_RDWR | O_NOCTTY), n;
    struct termios t, was;
    struct stat a, b;
    char name[64], to[64];
    CHECK(s >= 0 && isatty(s) && isatty(m) && !fstat(s, &a) && !stat(slave, &b) && S_ISCHR(a.st_mode) && a.st_rdev == b.st_rdev && a.st_rdev >> 8 == 136);
    snprintf(name, sizeof name, "/proc/self/fd/%d", s);
    CHECK((n = (int)readlink(name, to, sizeof to)) == (int)strlen(slave) && !memcmp(to, slave, (size_t)n));
    CHECK(put(s, "one\ntwo") && gives(m, "one\r\ntwo"));
    CHECK(put(m, "ab\n") && gives(m, "ab\r\n") && !ioctl(s, NREAD, &n) && n == 3 && said(s, "ab\n"));
    CHECK(put(m, "abc\177d e\x17x\r") && gives(m, "abc\b \bd e\b \bx\r\n") && said(s, "abd x\n"));
    CHECK(put(m, "gone\025yes\n") && gives(m, "gone\b \b\b \b\b \b\b \byes\r\n") && said(s, "yes\n"));
    CHECK(put(m, "l1\nl2\n") && gives(m, "l1\r\nl2\r\n") && said(s, "l1\n") && said(s, "l2\n"));
    CHECK(put(m, "part\004") && gives(m, "part") && said(s, "part") && put(m, "\004") && read(s, to, 9) == 0);
    CHECK(put(m, "q\026\003\001\n") && gives(m, "q^\b^C^A\r\n") && said(s, "q\003\001\n"));
    CHECK(!fcntl(s, F_SETFL, O_NONBLOCK) && fails(read(s, to, 9), EAGAIN) && !fcntl(m, F_SETFL, O_NONBLOCK) && fails(read(m, to, 9), EAGAIN) && !fcntl(s, F_SETFL, 0));

    /* key by key; a least number of them, and a time */
    CHECK(!tcgetattr(s, &was));
    t = was, t.c_lflag &= ~(tcflag_t)(ICANON | ECHO), t.c_oflag &= ~(tcflag_t)OPOST, t.c_cc[VMIN] = 3, t.c_cc[VTIME] = 0;
    CHECK(put(m, "ha") && gives(m, "ha") && (ms(20), 1) && !tcsetattr(s, TCSANOW, &t) && !ioctl(s, NREAD, &n) && n == 2);
    CHECK(put(m, "l\004f") && said(s, "hal\004f") && put(s, "a\nb") && gives(m, "a\nb"));
    struct pollfd p = {s, POLLIN | POLLOUT, 0};
    CHECK(poll(&p, 1, 0) == 1 && p.revents == POLLOUT);
    t.c_cc[VMIN] = 0, t.c_cc[VTIME] = 1;
    CHECK(!tcsetattr(s, TCSANOW, &t) && read(s, to, 9) == 0 && put(m, "k") && said(s, "k"));
    t.c_cc[VTIME] = 0;
    CHECK(!tcsetattr(s, TCSANOW, &t) && read(s, to, 9) == 0 && !tcsetattr(s, TCSAFLUSH, &was));

    /* ^S and ^Q */
    CHECK(put(m, "\023") && (ms(20), 1) && !fcntl(s, F_SETFL, O_NONBLOCK) && fails(write(s, "x", 1), EAGAIN) && put(m, "\021") && (ms(20), 1) && put(s, "x") && gives(m, "x") && !fcntl(s, F_SETFL, 0));

    struct winsize w = {40, 100, 7, 8}, w2;
    CHECK(!ioctl(m, SWINSZ, &w) && !ioctl(s, GWINSZ, &w2) && !memcmp(&w, &w2, sizeof w));
    CHECK(fails(ioctl(s, GPGRP, &n), ENOTTY) && fails(ioctl(s, GPTN, &n), ENOTTY));

    /* a great deal goes through, more than there is room for */
    static char big[200000], got[200000];
    for (size_t i = 0; i < sizeof big; i++) big[i] = (char)('a' + i % 23);
    pid_t pid = fork();
    if (!pid) _exit(write(s, big, sizeof big) != sizeof big);
    size_t in = 0;
    fcntl(m, F_SETFL, 0);
    for (ssize_t r; in < sizeof got && (r = read(m, got + in, sizeof got - in)) > 0;) in += (size_t)r;
    CHECK(in == sizeof got && !memcmp(big, got, in) && waitpid(pid, &n, 0) == pid && n == 0);

    /* the last to have it open goes: what it wrote is still there, then the end; and it can be opened again */
    int s2 = ioctl(m, GPTPEER, O_RDWR | O_NOCTTY);
    CHECK(s2 >= 0 && !close(s) && put(s2, "bye") && !close(s2) && read(m, to, 9) == 3 && fails(read(m, to, 9), EIO));
    p = (struct pollfd){m, POLLIN, 0};
    CHECK(poll(&p, 1, 0) == 1 && (p.revents & POLLHUP));
    CHECK((s = open(slave, O_RDWR | O_NOCTTY)) >= 0 && put(m, "z\n") && said(s, "z\n"));
    /* and the other way round */
    CHECK(!close(m) && read(s, to, 9) == 0 && fails(write(s, "x", 1), EIO) && fails(open(slave, O_RDWR), ENOENT) && !close(s));
}

static int wait_state(pid_t pid, char want) /* what /proc says of it */
{
    char name[32], b[256];
    snprintf(name, sizeof name, "/proc/%d/stat", (int)pid);
    for (int i = 0; i < 400; i++, ms(5)) {
        int fd = open(name, O_RDONLY);
        ssize_t n = fd < 0 ? 0 : read(fd, b, sizeof b - 1);
        if (fd >= 0) close(fd);
        b[n > 0 ? n : 0] = 0;
        char *s = strrchr(b, ')');
        if (s && s[2] == want) return 1;
    }
    return 0;
}
static volatile sig_atomic_t code;
static void on_child(int sig, siginfo_t *i, void *ctx) { (void)sig, (void)ctx, code = i->si_code; }
static void stop_and_go(void)
{
    int st;
    siginfo_t info;
    struct sigaction act = {.sa_sigaction = on_child, .sa_flags = SA_SIGINFO | SA_RESTART};
    CHECK(!sigaction(SIGCHLD, &act, 0));
    pid_t pid = fork();
    if (!pid) {
        ms(50);
        for (volatile unsigned i = 0;; i++) {} /* stopped in its program, not in a call */
    }
    CHECK(wait_state(pid, 'R') && !kill(pid, SIGSTOP) && waitpid(pid, &st, WUNTRACED) == pid && WIFSTOPPED(st) && WSTOPSIG(st) == SIGSTOP && code == 5 && wait_state(pid, 'T'));
    CHECK(waitpid(pid, &st, WUNTRACED | WNOHANG) == 0); /* told once */
    CHECK(!kill(pid, SIGCONT) && !syscall(247 /* waitid */, 1, pid, &info, 8, 0) && info.si_pid == pid && info.si_code == 6 && info.si_status == SIGCONT && wait_state(pid, 'R'));
    CHECK(!kill(pid, SIGSTOP) && !syscall(247 /* waitid */, 1, pid, &info, 2 | 0x1000000, 0) && info.si_code == 5 && info.si_status == SIGSTOP && !syscall(247 /* waitid */, 1, pid, &info, 2, 0));
    CHECK(!kill(pid, SIGTERM) && (ms(30), waitpid(pid, &st, WNOHANG)) == 0 && wait_state(pid, 'T')); /* that waits */
    CHECK(!kill(pid, SIGCONT) && waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM);
    if (!(pid = fork())) for (;;) pause();
    CHECK(!kill(pid, SIGSTOP) && waitpid(pid, &st, WUNTRACED) == pid && !kill(pid, SIGKILL) && waitpid(pid, &st, 0) == pid && WTERMSIG(st) == SIGKILL);
    signal(SIGCHLD, SIG_DFL);
}

static int foreground(int tty, pid_t pid)
{
    int g = pid;
    return !ioctl(tty, SPGRP, &g);
}
/* a shell's part: a session of its own on the terminal, with jobs. Its exit status is the line of what went wrong. */
static void shell(int m)
{
    int st, g = 0, p[2];
    char b[16];
#define MUST(x) \
    if (!(x)) _exit((printf("pty: shell: %s (line %d, errno %d)\n", #x, __LINE__, errno), fflush(stdout), 1))
    close(m);
    MUST(fails(open("/dev/tty", O_RDWR), ENXIO) || setsid() > 0);
    if (getsid(0) != getpid()) MUST(setsid() == getpid());
    MUST(fails(open("/dev/tty", O_RDWR), ENXIO) && fails(setsid(), EPERM) && fails(setpgid(0, 0), EPERM));
    int t = open(slave, O_RDWR);
    MUST(t >= 0 && !ioctl(t, GPGRP, &g) && g == getpid() && !ioctl(t, GSID, &g) && g == getpid());
    int own = open("/dev/tty", O_RDWR);
    MUST(own >= 0 && put(own, "sh\n") && !close(own));
    MUST(!kill(getpid(), SIGTSTP)); /* nobody could continue a group like this one: it is not stopped */
    signal(SIGTTOU, SIG_IGN), signal(SIGINT, SIG_IGN), signal(SIGTSTP, SIG_IGN);

    /* a job in the foreground, that ^Z stops and ^C ends */
    MUST(!pipe(p));
    pid_t job = fork();
    if (!job) {
        signal(SIGTTOU, SIG_DFL), signal(SIGINT, SIG_DFL), signal(SIGTSTP, SIG_DFL);
        setpgid(0, 0);
        if (read(p[0], b, 1) != 1) _exit(1); /* until the shell has put it in the foreground */
        put(t, "job\n");
        for (;;) pause();
    }
    setpgid(job, job);
    MUST(foreground(t, job) && write(p[1], "x", 1) == 1);
    MUST(waitpid(job, &st, WUNTRACED) == job && WIFSTOPPED(st) && WSTOPSIG(st) == SIGTSTP);
    MUST(foreground(t, getpid()) && put(t, "stopped\n"));
    MUST(foreground(t, job) && !kill(-job, SIGCONT) && put(t, "on\n"));
    MUST(waitpid(job, &st, WUNTRACED) == job && WIFSIGNALED(st) && WTERMSIG(st) == SIGINT && foreground(t, getpid()));

    /* one in the background that reads is stopped, and reads once it is in front */
    if (!(job = fork())) {
        signal(SIGTTOU, SIG_DFL), setpgid(0, 0);
        ssize_t n = read(t, b, sizeof b);
        _exit(n == 6 && !memcmp(b, "input\n", 6) ? 5 : 6);
    }
    setpgid(job, job);
    MUST(waitpid(job, &st, WUNTRACED) == job && WIFSTOPPED(st) && WSTOPSIG(st) == SIGTTIN);
    MUST(foreground(t, job) && !kill(-job, SIGCONT) && put(t, "read\n"));
    MUST(waitpid(job, &st, 0) == job && WEXITSTATUS(st) == 5 && foreground(t, getpid()));
    if (!(job = fork())) { /* or changes the terminal */
        signal(SIGTTOU, SIG_DFL), setpgid(0, 0);
        _exit(foreground(t, getpid()) ? 7 : 8);
    }
    setpgid(job, job);
    MUST(waitpid(job, &st, WUNTRACED) == job && WIFSTOPPED(st) && WSTOPSIG(st) == SIGTTOU && !kill(job, SIGKILL) && waitpid(job, &st, 0) == job);
    MUST(fails(ioctl(t, SPGRP, &(int){999999999}), ESRCH));

    /* a new size is told; and that the line is dead */
    struct sigaction act = {.sa_sigaction = on_child, .sa_flags = SA_SIGINFO};
    sigaction(SIGWINCH, &act, 0), code = -99;
    put(t, "size\n");
    for (int i = 0; i < 400 && code == -99; i++) ms(5);
    MUST(code != -99);
    signal(SIGHUP, SIG_DFL);
    put(t, "end\n");
    for (;;) pause();
}
static void sessions(void)
{
    int m = new_pty(), st;
    fflush(stdout);
    pid_t pid = fork();
    if (!pid) shell(m);
    CHECK(comes(m, "sh\r\n", 0) && comes(m, "job\r\n", 0) && put(m, "\032") && comes(m, "^Zstopped\r\n", 0));
    CHECK(comes(m, "on\r\n", 0) && put(m, "\003") && comes(m, "^C", 0) && comes(m, "read\r\n", 0) && put(m, "input\n") && comes(m, "input\r\nsize\r\n", 0));
    CHECK(!ioctl(m, SWINSZ, &(struct winsize){10, 20, 0, 0}) && comes(m, "end\r\n", 0) && waitpid(pid, &st, WNOHANG) == 0);
    CHECK(!close(m) && waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGHUP);
    if (WIFEXITED(st)) CHECK(WEXITSTATUS(st) == 0);
}

int main(void)
{
    setvbuf(stdout, 0, _IONBF, 0), alarm(20);
    lines_and_keys();
    stop_and_go();
    sessions();
    if (!failed) printf("pty: ok\n");
    return failed != 0;
}
