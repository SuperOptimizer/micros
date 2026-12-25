/* ptrace: a process that looks after others, as debuggers and strace do. Says "traced: ok" and exits with 0, or says what failed. The same on Linux. */
#define _GNU_SOURCE
#include "lacks.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failed;
#define CHECK(x) ((x) ? (void)0 : (void)(printf("traced: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno), failed++))
enum { N_nanosleep = 35, N_getpid = 39, N_execve = 59, N_umask = 95, N_getuid = 102, N_getppid = 110, N_prctl = 157, N_gettid = 186, N_clock_nanosleep = 230, N_process_vm_readv = 310, N_process_vm_writev = 311 }; /* Linux's numbers: mcc's C library has not got all of them */
static int fails(long r, int why) { return r == -1 && errno == why; }
enum { ME = 0, PEEK = 2, PEEKUSER, POKE = 5, POKEUSER, CONT, KILL, STEP, GETREGS = 12, SETREGS, GETFP, SETFP, ATTACH, DETACH, CALL = 24, EMU = 31,
       OPTIONS = 0x4200, MESSAGE, GETINFO, SETINFO, GETSET, SETSET, SEIZE, INTERRUPT, LISTEN, GETMASK = 0x420a, SETMASK, CALLINFO = 0x420e };
enum { GOOD = 1, FORK = 2, VFORK = 4, CLONE = 8, EXEC = 16, VFORKDONE = 32, EXIT = 64, SECCOMP = 128, EXITKILL = 1 << 20 };
enum { WALL = 0x40000000, DEBUGREG = 848 };
typedef struct {
    uint64_t r15, r14, r13, r12, rbp, rbx, r11, r10, r9, r8, rax, rcx, rdx, rsi, rdi, orig_rax, rip, cs, eflags, rsp, ss, fs_base, gs_base, ds, es, fs, gs;
} Regs;
static long pt(long req, long pid, uint64_t addr, uint64_t data) { return syscall(101, req, pid, addr, data); }
static int st; /* what the last wait said */
static long waits(long pid) { return st = 0, waitpid((pid_t)pid, &st, WALL); }
static int stopped(long pid, int sig) { return waits(pid) == pid && WIFSTOPPED(st) && st >> 8 == sig; } /* the signal, and an event << 8 */
static int ended(long pid, int code) { return waits(pid) == pid && WIFEXITED(st) && WEXITSTATUS(st) == code; }
static int killed(long pid, int sig) { return waits(pid) == pid && WIFSIGNALED(st) && WTERMSIG(st) == sig; }
static Regs regs(long pid)
{
    Regs r = {0};
    CHECK(!pt(GETREGS, pid, 0, (uint64_t)&r));
    return r;
}
static uint64_t peek(long pid, const volatile void *at)
{
    uint64_t v = 0;
    CHECK(!pt(PEEK, pid, (uint64_t)at, (uint64_t)&v));
    return v;
}
static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
static void rest(double s) { nanosleep(&(struct timespec){(time_t)s, (long)((s - (double)(time_t)s) * 1e9)}, NULL); }
static pid_t child(void (*f)(void), long opts) /* traced, standing at a SIGSTOP of its own */
{
    fflush(stdout);
    pid_t p = fork();
    if (!p) {
        if (pt(ME, 0, 0, 0)) _exit(99);
        raise(SIGSTOP);
        f(), _exit(0);
    }
    CHECK(stopped(p, SIGSTOP));
    if (opts) CHECK(!pt(OPTIONS, p, 0, (uint64_t)opts));
    return p;
}
static volatile long word = 0x1122334455667788, seen;
static void on(int s) { seen += s; }
static void handles(int s) { sigaction(s, &(struct sigaction){.sa_handler = on}, NULL); }

/* ---- calls ---- */

static void makes_calls(void)
{
    if (syscall(N_getppid) != 12345) _exit(1);          /* the tracer changes what it returns */
    if (syscall(N_getuid) != -1 || errno != EPERM) _exit(2); /* and that it is made at all */
    if (syscall(N_getpid, 7, 8, 9) != 0x77) _exit(3);   /* and which: an unlikely umask */
    _exit(4);
}
static void calls(void)
{
    umask(0x77);
    pid_t p = child(makes_calls, GOOD);
    CHECK(fails(pt(CONT, 0x7ffffff0, 0, 0), ESRCH));
    CHECK(fails(pt(CONT, p, 0, 1000), EIO));
    CHECK(fails(pt(0x4299, p, 0, 0), EIO));
    CHECK(fails(pt(OPTIONS, p, 0, 1 << 28), EINVAL));
    for (int in = 1, first = 1; pt(CALL, p, 0, 0) == 0; in = !in) {
        if (waits(p) != p || WIFEXITED(st)) break;
        if (!WIFSTOPPED(st) || WSTOPSIG(st) != (SIGTRAP | 0x80)) { CHECK(!"a stop at a call"); break; }
        Regs r = regs(p);
        if (first && r.orig_rax != N_getppid) { /* the end of raise */
            struct { uint8_t op, pad[3]; uint32_t arch; uint64_t ip, sp, rest[8]; } i;
            CHECK(pt(CALLINFO, p, sizeof i, (uint64_t)&i) > 24);
            in = i.op == 1;
            continue;
        }
        struct { uint8_t op, pad[3]; uint32_t arch; uint64_t ip, sp, rest[8]; } i = {0};
        long n = pt(CALLINFO, p, sizeof i, (uint64_t)&i);
        CHECK(i.op == (in ? 1 : 2) && i.arch == 0xc000003e && i.ip == r.rip && i.sp == r.rsp && n == (in ? 80 : 33));
        uint64_t msg = 0;
        CHECK(!pt(MESSAGE, p, 0, (uint64_t)&msg) && msg == (in ? 1 : 2));
        int32_t info[32] = {0};
        CHECK(!pt(GETINFO, p, 0, (uint64_t)info) && info[0] == SIGTRAP && info[2] == (SIGTRAP | 0x80));
        CHECK(r.cs == 0x33 && r.ss == 0x2b);
        if (in) CHECK((int64_t)r.rax == -ENOSYS && i.rest[0] == r.orig_rax && i.rest[1] == r.rdi);
        else CHECK(i.rest[0] == r.rax);
        if (r.orig_rax == N_getppid && !in) first = 0, r.rax = 12345, CHECK(!pt(SETREGS, p, 0, (uint64_t)&r));
        if (r.orig_rax == N_getuid && in) r.orig_rax = (uint64_t)-1, r.rax = (uint64_t)-EPERM, CHECK(!pt(SETREGS, p, 0, (uint64_t)&r));
        if (r.orig_rax == N_getpid && in) CHECK(r.rdi == 7 && r.rsi == 8 && r.rdx == 9), CHECK(!pt(POKEUSER, p, offsetof(Regs, orig_rax), N_umask));
        first = 0;
    }
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 4);
    umask(022);
    CHECK(fails(pt(CONT, p, 0, 0), ESRCH));
}

/* ---- signals ---- */

static void *volatile nowhere = (void *)8;
static void gets_signals(void)
{
    handles(SIGUSR1), handles(SIGUSR2);
    raise(SIGUSR1); /* kept from it */
    if (seen) _exit(1);
    raise(SIGUSR1); /* comes as SIGUSR2 */
    if (seen != SIGUSR2) _exit(2);
    raise(SIGWINCH); /* one that it ignores: he is told all the same */
    raise(SIGUSR1); /* comes, and says who it is from */
    if (seen != SIGUSR1 + SIGUSR2) _exit(3);
    *(volatile long *)nowhere = 1; /* no handler: he may take it from there */
    _exit(5);
}
static void signals(void)
{
    int32_t info[32] = {0};
    pid_t p = child(gets_signals, 0);
    CHECK(!pt(CONT, p, 0, 0) && stopped(p, SIGUSR1));
    CHECK(!pt(GETINFO, p, 0, (uint64_t)info) && info[0] == SIGUSR1 && (info[2] == -6 || !info[2]) && info[4] == p);
    CHECK(waitpid(p, &st, WALL | WNOHANG) == 0); /* told once */
    CHECK(!pt(CONT, p, 0, 0) && stopped(p, SIGUSR1));
    CHECK(!pt(CONT, p, 0, SIGUSR2) && stopped(p, SIGWINCH));
    CHECK(!pt(CONT, p, 0, SIGWINCH) && stopped(p, SIGUSR1));
    CHECK(!pt(CONT, p, 0, SIGUSR1) && stopped(p, SIGSEGV));
    memset(info, 0, sizeof info);
    CHECK(!pt(GETINFO, p, 0, (uint64_t)info) && info[2] == 1 && info[4] == 8 && !info[5]);
    Regs r = regs(p);
    CHECK(peek(p, &word) == 0x1122334455667788);
    CHECK(!pt(CONT, p, 0, SIGSEGV) && killed(p, SIGSEGV) && r.rip);
}

/* ---- memory, breakpoints, steps ---- */

__attribute__((noinline)) static long doubled(long x) { return seen = x, x * 2; }
static void computes(void) { _exit((int)doubled(21) != 42 ? 1 : word == 5 ? 0 : 2); }
static void breaks(void)
{
    pid_t p = child(computes, 0);
    const uint64_t at = (uint64_t)&doubled;
    uint64_t was = peek(p, (void *)at), v = 0;
    CHECK(!pt(POKE, p, at, (was & ~0xffull) | 0xcc)); /* into the program's text, which it may not write to itself */
    CHECK((peek(p, (void *)at) & 0xff) == 0xcc && *(volatile uint8_t *)at != 0xcc);
    CHECK(!pt(POKE, p, (uint64_t)&word, 5) && word != 5);
    CHECK(fails(pt(PEEK, p, 16, (uint64_t)&v), EIO) && fails(pt(POKE, p, 16, 1), EIO));
    CHECK(!pt(CONT, p, 0, 0) && stopped(p, SIGTRAP));
    Regs r = regs(p);
    CHECK(r.rip == at + 1 && r.rdi == 21);
    CHECK(!pt(PEEKUSER, p, offsetof(Regs, rip), (uint64_t)&v) && v == r.rip);
    CHECK(!pt(POKE, p, at, was));
    r.rip = at, CHECK(!pt(SETREGS, p, 0, (uint64_t)&r));
    int steps = 0;
    for (; steps < 64 && r.rsp <= regs(p).rsp + 64 && regs(p).rsp <= r.rsp; steps++) CHECK(!pt(STEP, p, 0, 0) && stopped(p, SIGTRAP)); /* until it has returned */
    CHECK(steps > 1 && steps < 64 && (int)regs(p).rax == 42 && !(regs(p).eflags & 0x100));
    int32_t info[32] = {0};
    CHECK(!pt(GETINFO, p, 0, (uint64_t)info) && info[2] == 2);
    CHECK(fails(pt(PEEKUSER, p, 4, (uint64_t)&v), EIO) && fails(pt(PEEKUSER, p, 4096, (uint64_t)&v), EIO));
    CHECK(!pt(CONT, p, 0, 0) && ended(p, 0));
}
static void sleeps(void)
{
    for (;;) pause();
}
static void memory(void)
{
    static char here[3 * 4096], there[3 * 4096];
    char path[64], b[64] = "";
    memset(there, 'x', sizeof there);
    pid_t p = child(sleeps, 0);
    CHECK(syscall(N_process_vm_readv, p, &(struct iovec[2]){{here, 5000}, {here + 5000, 5000}}, 2L, &(struct iovec){there + 100, 10000}, 1L, 0L) == 10000 && here[9999] == 'x' && !here[10000]);
    memset(here, 'y', sizeof here);
    CHECK(syscall(N_process_vm_writev, p, &(struct iovec){here, 5000}, 1L, &(struct iovec[2]){{there + 1, 2000}, {there + 4000, 4000}}, 2L, 0L) == 5000);
    CHECK((peek(p, there) & 0xffff) == ('y' << 8 | 'x') && there[1] == 'x');
    CHECK((char)peek(p, there + 6999) == 'y' && (char)peek(p, there + 7000) == 'x');
    CHECK(fails(syscall(N_process_vm_writev, p, &(struct iovec){here, 8}, 1L, &(struct iovec){(void *)(uintptr_t)&doubled, 8}, 1L, 0L), EFAULT)); /* it might not itself */
    CHECK(fails(syscall(N_process_vm_readv, p, &(struct iovec){here, 8}, 1L, &(struct iovec){(void *)16, 8}, 1L, 0L), EFAULT));
    snprintf(path, sizeof path, "/proc/%d/mem", p);
    int f = open(path, O_RDWR);
    CHECK(f >= 0 && pread(f, b, 8, (off_t)(uintptr_t)&word) == 8 && !memcmp(b, (void *)(uintptr_t)&word, 8));
    CHECK(pwrite(f, "\xcc", 1, (off_t)(uintptr_t)&doubled) == 1 && (uint8_t)peek(p, (void *)(uintptr_t)&doubled) == 0xcc);
    CHECK(fails(pread(f, b, 8, 16), EIO));
    close(f);
    snprintf(path, sizeof path, "/proc/%d/auxv", p);
    uint64_t v[2] = {0};
    f = open(path, O_RDONLY);
    CHECK(f >= 0 && read(f, v, 16) == 16 && v[0]);
    close(f);
    snprintf(path, sizeof path, "/proc/%d/status", p);
    static char text[4096];
    f = open(path, O_RDONLY);
    CHECK(f >= 0 && read(f, text, sizeof text - 1) > 0 && strstr(text, "t (tracing stop)"));
    snprintf(b, sizeof b, "TracerPid:\t%d\n", getpid());
    CHECK(strstr(text, b));
    close(f);
    CHECK(!pt(CONT, p, 0, SIGKILL) && killed(p, SIGKILL));
}
static void traps(void)
{
    raise(SIGUSR1);
    word = 1;
    for (int i = 0; i < 100; i++) seen = i;
    word = 2;
    doubled(3);
    _exit(read(-1, NULL, 0) != -1);
}
static void watches(void) /* the debug registers */
{
    pid_t p = child(traps, 0);
    uint64_t v = 0;
    int32_t info[32] = {0};
    CHECK(!pt(CONT, p, 0, 0) && stopped(p, SIGUSR1));
    CHECK(fails(pt(POKEUSER, p, DEBUGREG, ~0ull << 40), EINVAL));
    CHECK(!pt(POKEUSER, p, DEBUGREG, (uint64_t)&word) && !pt(POKEUSER, p, DEBUGREG + 8, (uint64_t)&doubled));
    CHECK(!pt(POKEUSER, p, DEBUGREG + 56, 1 | 4 | 9ull << 16)); /* 0: eight bytes, written to; 1: run */
    for (int i = 1; i < 3; i++) {
        CHECK(!pt(CONT, p, 0, 0) && stopped(p, SIGTRAP) && peek(p, &word) == (uint64_t)i);
        CHECK(!pt(PEEKUSER, p, DEBUGREG + 48, (uint64_t)&v) && (v & 15) == 1 && !pt(POKEUSER, p, DEBUGREG + 48, 0));
        CHECK(!pt(GETINFO, p, 0, (uint64_t)info) && info[2] == 4);
    }
    CHECK(!pt(CONT, p, 0, 0) && stopped(p, SIGTRAP) && regs(p).rip == (uint64_t)&doubled && regs(p).rdi == 3);
    CHECK(!pt(CONT, p, 0, 0) && ended(p, 0));
}
static uint8_t *code;
static void sly(void) /* loads ss from a word that is watched, and has the trap come where the kernel begins */
{
    word = 0x2b;
    ((void (*)(volatile long *))(uintptr_t)code)(&word);
    _exit(0);
}
static void entries(void)
{
    static const uint8_t how[4][16] = {{0x8e, 0x17, 0xb8, 39, 0, 0, 0, 0x0f, 0x05, 0xc3}, /* mov (%rdi), %ss; mov $39, %eax; syscall: not at once */
                                       {0xb8, 39, 0, 0, 0, 0x8e, 0x17, 0x0f, 0x05, 0xc3}, {0x8e, 0x17, 0xcc, 0xc3}, {0x8e, 0x17, 0xcd, 0x03, 0xc3}};
    code = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (int i = 0; i < 4; i++) {
        memcpy(code, how[i], 16);
        pid_t p = child(sly, 0);
        uint16_t ss;
        memcpy(&ss, "\x2b", 2);
        CHECK(!pt(POKEUSER, p, DEBUGREG, (uint64_t)&word) && !pt(POKEUSER, p, DEBUGREG + 56, 1 | 7ull << 16)); /* two bytes, read or written */
        for (int n = 0; n < 8 && !pt(CONT, p, 0, 0) && waits(p) == p && WIFSTOPPED(st); n++) {}
        CHECK((WIFEXITED(st) && !WEXITSTATUS(st)) || (WIFSTOPPED(st) && WSTOPSIG(st) == SIGSEGV)); /* (ss may have another number here) */
        if (WIFSTOPPED(st)) kill(p, SIGKILL), CHECK(killed(p, SIGKILL));
    }
    munmap(code, 4096);
}
static double half = 0.5;
static void floats(void)
{
    volatile double x = 1;
    raise(SIGUSR1);
    _exit((int)(x + half * 2)); /* (the compiler's registers are its own: what is checked is that they come and go whole) */
}
static void vectors(void)
{
    static uint8_t a[16384] __attribute__((aligned(64))), b[16384] __attribute__((aligned(64))), fx[512];
    pid_t p = child(floats, 0);
    CHECK(!pt(CONT, p, 0, 0) && stopped(p, SIGUSR1));
    struct iovec v = {a, sizeof a};
    CHECK(!pt(GETSET, p, 0x202, (uint64_t)&v) && v.iov_len >= 576 && v.iov_len < sizeof a);
    size_t n = v.iov_len;
    uint64_t has;
    memcpy(&has, a + 464, 8);
    CHECK((has & 3) == 3);
    CHECK(!pt(GETFP, p, 0, (uint64_t)fx) && !memcmp(fx, a, 416));
    memset(fx + 160 + 15 * 16, 0xab, 16); /* xmm15 */
    CHECK(!pt(SETFP, p, 0, (uint64_t)fx));
    v = (struct iovec){b, sizeof b};
    CHECK(!pt(GETSET, p, 0x202, (uint64_t)&v) && v.iov_len == n && b[160 + 15 * 16] == 0xab);
    a[160 + 14 * 16] = 0xcd, a[512] |= 2;
    v = (struct iovec){a, n};
    CHECK(!pt(SETSET, p, 0x202, (uint64_t)&v));
    CHECK(!pt(STEP, p, 0, 0) && stopped(p, SIGTRAP) && !pt(GETFP, p, 0, (uint64_t)fx) && fx[160 + 14 * 16] == 0xcd);
    Regs r, w = regs(p);
    v = (struct iovec){&r, sizeof r};
    CHECK(!pt(GETSET, p, 1, (uint64_t)&v) && v.iov_len == sizeof r && !memcmp(&r, &w, sizeof r));
    CHECK(fails(pt(GETSET, p, 0x999, (uint64_t)&v), EINVAL));
    CHECK(!pt(CONT, p, 0, 0) && ended(p, 2));
}

/* ---- children ---- */

static const char *self;
static void breeds(void)
{
    int s;
    pid_t c = fork();
    if (!c) _exit(11);
    waitpid(c, &s, 0);
    if (!WIFEXITED(s) || WEXITSTATUS(s) != 11) _exit(1);
    if (!(c = vfork())) _exit(12);
    waitpid(c, &s, 0);
    if (!WIFEXITED(s) || WEXITSTATUS(s) != 12) _exit(2);
    execl(self, "traced", "seven", NULL);
    _exit(3);
}
#ifdef __GLIBC__
enum { BORROWS = 1 };
#else
enum { BORROWS = 0 }; /* mcc's vfork is a fork */
#endif
static void children(void)
{
    pid_t p = child(breeds, FORK | VFORK | CLONE | EXEC | VFORKDONE | EXIT | GOOD);
    uint64_t c = 0, m = 0;
    for (int v = 0; v < 2; v++) {
        CHECK(!pt(CONT, p, 0, 0) && stopped(p, SIGTRAP | (v && BORROWS ? 2 : 1) << 8));
        CHECK(!pt(MESSAGE, p, 0, (uint64_t)&c) && c);
        CHECK(stopped((long)c, SIGSTOP));
        CHECK(regs((long)c).rax == 0);
        CHECK(!pt(CONT, (long)c, 0, 0) && stopped((long)c, SIGTRAP | 6 << 8));
        CHECK(!pt(MESSAGE, (long)c, 0, (uint64_t)&m) && m == (uint64_t)(11 + v) << 8);
        CHECK(peek((long)c, &word)); /* it has its memory still */
        CHECK(!pt(CONT, p, 0, 0));
        CHECK(!pt(CONT, (long)c, 0, 0) && ended((long)c, 11 + v)); /* first to us, then to its parent */
        if (v && BORROWS) CHECK(stopped(p, SIGTRAP | 5 << 8) && !pt(MESSAGE, p, 0, (uint64_t)&m) && m == c && !pt(CONT, p, 0, 0));
        CHECK(stopped(p, SIGCHLD));
    }
    CHECK(!pt(CONT, p, 0, 0) && stopped(p, SIGTRAP | 4 << 8)); /* another program */
    CHECK(!pt(MESSAGE, p, 0, (uint64_t)&m) && m == (uint64_t)p && regs(p).orig_rax == N_execve);
    CHECK(!pt(CONT, p, 0, 0) && stopped(p, SIGTRAP | 6 << 8) && !pt(CONT, p, 0, 0) && ended(p, 7));
    fflush(stdout);
    if (!(p = fork())) pt(ME, 0, 0, 0), execl(self, "traced", "seven", NULL), _exit(1); /* without having asked for that: a SIGTRAP */
    CHECK(stopped(p, SIGTRAP) && !pt(DETACH, p, 0, 0) && ended(p, 7));
}
static volatile int round_, tid;
static void *spins(void *a)
{
    tid = (int)syscall(N_gettid);
    while (!round_) usleep(1000);
    return a;
}
static void has_threads(void)
{
    pthread_t t;
    pthread_create(&t, NULL, spins, NULL);
    while (!tid) usleep(1000);
    round_ = 1;
    pthread_join(t, NULL);
    pthread_create(&t, NULL, spins, NULL), pthread_join(t, NULL);
    _exit(9);
}
static void threads(void)
{
    pid_t p = child(has_threads, CLONE);
    CHECK(!pt(CONT, p, 0, 0));
    int births = 0, ends = 0, stops = 0;
    for (long w; (w = waits(-1)) > 0;) {
        if (w == p && WIFEXITED(st)) { CHECK(WEXITSTATUS(st) == 9); break; }
        if (WIFSTOPPED(st) && st >> 8 == (SIGTRAP | 3 << 8)) births += w == p;
        else if (WIFSTOPPED(st) && WSTOPSIG(st) == SIGSTOP) stops += w != p;
        else if (WIFEXITED(st)) { ends += w != p; continue; }
        CHECK(!pt(CONT, w, 0, 0));
    }
    CHECK(births == 2 && stops == 2 && ends == 2);
}

/* ---- who comes along later ---- */

static void naps(void)
{
    double t = now();
    int r = nanosleep(&(struct timespec){0, 400000000}, NULL);
    t = now() - t;
    _exit(r ? 1 : t < 0.39 ? 2 : t > 0.75 ? 3 : 0);
}
static pid_t plain(void (*f)(void))
{
    fflush(stdout);
    pid_t p = fork();
    if (!p) f(), _exit(0);
    return p;
}
static void later(void)
{
    pid_t p = plain(naps);
    rest(0.1);
    CHECK(fails(pt(SEIZE, p, 1, 0), EIO) && fails(pt(ATTACH, getpid(), 0, 0), EPERM));
    CHECK(!pt(SEIZE, p, 0, GOOD) && waitpid(p, &st, WALL | WNOHANG) == 0); /* it does not notice */
    CHECK(fails(pt(SEIZE, p, 0, 0), EPERM) && fails(pt(CONT, p, 0, 0), ESRCH));
    CHECK(!pt(INTERRUPT, p, 0, 0) && stopped(p, SIGTRAP | 128 << 8));
    Regs r = regs(p);
    CHECK((r.orig_rax == N_nanosleep || r.orig_rax == N_clock_nanosleep) && (int64_t)r.rax == -516); /* cut short; and it goes on for the rest */
    rest(0.1);
    CHECK(!pt(CONT, p, 0, 0) && ended(p, 0));

    p = plain(sleeps), rest(0.05);
    CHECK(!pt(ATTACH, p, 0, 0) && stopped(p, SIGSTOP));
    CHECK(!pt(DETACH, p, 0, 0) && waitpid(p, &st, WNOHANG) == 0);
    CHECK(!pt(ATTACH, p, 0, 0) && stopped(p, SIGSTOP) && !pt(CONT, p, 0, 0)); /* and again */
    kill(p, SIGTERM);
    CHECK(stopped(p, SIGTERM) && !pt(CONT, p, 0, SIGTERM) && killed(p, SIGTERM));

    /* it is stopped, with all of its process, and goes on again */
    p = plain(sleeps), rest(0.05);
    CHECK(!pt(SEIZE, p, 0, 0));
    kill(p, SIGSTOP);
    CHECK(stopped(p, SIGSTOP) && !pt(CONT, p, 0, SIGSTOP) && stopped(p, SIGSTOP | 128 << 8));
    CHECK(!pt(LISTEN, p, 0, 0) && fails(pt(CONT, p, 0, 0), ESRCH));
    kill(p, SIGCONT);
    CHECK(waits(p) == p && st >> 8 == (SIGTRAP | 128 << 8) && !pt(CONT, p, 0, 0) && stopped(p, SIGCONT) && !pt(CONT, p, 0, 0));
    kill(p, SIGKILL);
    CHECK(killed(p, SIGKILL));
    /* the old way: such a stop has no siginfo */
    p = child(sleeps, 0);
    int32_t info[32];
    CHECK(!pt(GETINFO, p, 0, (uint64_t)info) && !pt(CONT, p, 0, SIGSTOP) && stopped(p, SIGSTOP) && fails(pt(GETINFO, p, 0, (uint64_t)info), EINVAL));
    uint64_t mask = 1ull << (SIGUSR1 - 1), m = 0;
    CHECK(!pt(SETMASK, p, 8, (uint64_t)&mask) && !pt(GETMASK, p, 8, (uint64_t)&m) && m == mask);
    kill(p, SIGKILL);
    CHECK(killed(p, SIGKILL));
}
static int pipes[2];
static void hands_over(int opts, void (*f)(void)) /* a process traces its child and ends itself */
{
    pid_t p = plain(f);
    if (write(pipes[1], &p, sizeof p) != sizeof p) _exit(1);
    if (opts >= 0 && pt(SEIZE, p, 0, (uint64_t)opts)) _exit(1);
    _exit(0);
}
static void waits_long(void)
{
    rest(0.3);
    _exit(write(pipes[1], "lives", 5) != 5);
}
static void ends(void)
{
    char b[8] = "";
    pid_t p, c;
    CHECK(!pipe(pipes));
    fflush(stdout);
    if (!(p = fork())) hands_over(0, waits_long);
    CHECK(read(pipes[0], &c, sizeof c) == sizeof c && ended(p, 0));
    CHECK(read(pipes[0], b, 5) == 5 && !memcmp(b, "lives", 5)); /* let go */
    if (!(p = fork())) hands_over(EXITKILL, waits_long);
    CHECK(read(pipes[0], &c, sizeof c) == sizeof c && ended(p, 0));
    close(pipes[1]);
    CHECK(read(pipes[0], b, 5) == 0); /* ended with it */
    close(pipes[0]);
}
static void asks(void)
{
    struct { uint16_t code; uint8_t jt, jf; uint32_t k; } f[4] = {{0x20, 0, 0, 0}, {0x15, 0, 1, N_getppid}, {6, 0, 0, 0x7ff00000 | 77}, {6, 0, 0, 0x7fff0000}};
    struct { uint16_t len; void *f; } prog = {4, f};
    if (syscall(N_prctl, 38, 1, 0, 0, 0) || syscall(N_prctl, 22, 2, &prog, 0, 0)) _exit(1);
    _exit(syscall(N_getppid) == 1234 ? 0 : 2);
}
static void rules(void) /* seccomp has the tracer decide */
{
    pid_t p = child(asks, SECCOMP);
    uint64_t m = 0;
    CHECK(!pt(CONT, p, 0, 0) && stopped(p, SIGTRAP | 7 << 8) && !pt(MESSAGE, p, 0, (uint64_t)&m) && m == 77);
    Regs r = regs(p);
    CHECK(r.orig_rax == N_getppid);
    r.orig_rax = (uint64_t)-1, r.rax = 1234;
    CHECK(!pt(SETREGS, p, 0, (uint64_t)&r) && !pt(CONT, p, 0, 0) && ended(p, 0));
}

int main(int argc, char **argv)
{
    static void (*const all[])(void) = {calls, signals, breaks, memory, watches, entries, vectors, children, threads, later, ends, rules};
    if (argc > 1 && !strcmp(argv[1], "seven")) return 7;
    setvbuf(stdout, NULL, _IOLBF, 0);
    self = "/proc/self/exe";
    alarm(60);
    for (size_t i = 0; i < sizeof all / sizeof *all; i++)
        if (argc < 3 || atoi(argv[2]) == (int)i) {
            if (argc > 2) printf("%zu\n", i), fflush(stdout);
            all[i]();
        }
    if (!failed) printf("traced: ok\n");
    return failed != 0;
}
