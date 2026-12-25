/* Processes as a C program makes them, through the build machine's C library: fork with memory of its own, exit
   statuses and fatal signals, pipes between processes, exec with arguments and environment, a script, vfork,
   posix_spawn, waiting for many children at once, a child that outlives its parent, programs whose file changes. Says "procs: ok" and exits with 0,
   or says what failed. Run as `procs child ...` it is the program the tests exec. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/times.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failed;
#define CHECK(x) \
    do { \
        if (!(x)) printf("procs: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno), failed++; \
    } while (0)
static unsigned char pat(uint64_t off) { return (unsigned char)(off * 2654435761u >> 13); }
static int exited(pid_t pid, int code) /* waits for pid: did it exit with that code? */
{
    int st = -1;
    return waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == code;
}
static int killed(pid_t pid, int sig)
{
    int st = -1;
    return waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == sig;
}

static double cpu(clockid_t c)
{
    struct timespec t;
    clock_gettime(c, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
static double used(const struct rusage *r) { return (double)(r->ru_utime.tv_sec + r->ru_stime.tv_sec) + (double)(r->ru_utime.tv_usec + r->ru_stime.tv_usec) / 1e6; }

/* A program's read-only pages are the same memory in every process that runs it. That must not show. `mark` is such a constant,
   which the tests change in a copy of this program's file and, after mprotect, in memory. */
static const volatile char mark[] = "the mark of procs: 1";
#define MARK (mark[sizeof mark - 2] - '0')
static long copy_self(const char *to) /* where in the file the mark's digit is */
{
    static char whole[4 << 20];
    int in = open("/proc/self/exe", O_RDONLY), out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    long n = read(in, whole, sizeof whole), at = -1;
    for (long i = 0; i + (long)sizeof mark <= n && at < 0; i++) {
        size_t j = 0;
        while (j < sizeof mark && whole[i + (long)j] == mark[j]) j++;
        if (j == sizeof mark) at = i + (long)sizeof mark - 2;
    }
    return write(out, whole, (size_t)n) == n && !close(in) && !close(out) && n > 0 && n < (long)sizeof whole ? at : -1;
}
static int marked(const char *path) /* the mark that a new process finds */
{
    int st;
    pid_t pid = fork();
    if (!pid) execl(path, "procs", "child", "mark", (char *)NULL), _exit(99);
    return waitpid(pid, &st, 0) == pid && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
static volatile char *writable(int prot)
{
    char *page = (char *)((uintptr_t)mark & ~4095ul);
    return mprotect(page, 8192, prot) ? NULL : (volatile char *)(uintptr_t)mark + sizeof mark - 2;
}
static void test_images(void)
{
    int fd, up[2], down[2];
    char c;
    pid_t pid;
    long at = copy_self("/tmp/p");
    CHECK(at > 0 && marked("/tmp/p") == 1 && marked("/tmp/p") == 1);
    CHECK((fd = open("/tmp/p", O_RDWR)) >= 0 && pwrite(fd, "2", 1, at) == 1 && !close(fd));
    CHECK(marked("/tmp/p") == 2 && marked("/bin/procs") == 1);

    /* one that runs keeps what it was started from, whatever becomes of the file */
    CHECK(!pipe(up) && !pipe(down));
    if (!(pid = fork())) dup2(down[0], 0), dup2(up[1], 1), close(down[1]), execl("/tmp/p", "procs", "child", "wait", (char *)NULL), _exit(99);
    CHECK(read(up[0], &c, 1) == 1 && c == 2);
    fd = open("/tmp/p", O_RDWR); /* Linux refuses this; here it is done, and shows in the next program only */
    CHECK(fd >= 0 ? pwrite(fd, "3", 1, at) == 1 && !close(fd) && marked("/tmp/p") == 3 : errno == ETXTBSY);
    CHECK(!unlink("/tmp/p") && copy_self("/tmp/p") == at && marked("/tmp/p") == 1);
    CHECK(write(down[1], "x", 1) == 1 && exited(pid, 2));
    CHECK(!truncate("/tmp/p", 100) && marked("/tmp/p") == 99 && !unlink("/tmp/p"));
    close(up[0]), close(up[1]), close(down[0]), close(down[1]);

    /* written to after all: by this process alone, and by its children for themselves */
    volatile char *m = writable(PROT_READ | PROT_WRITE);
    CHECK(m && MARK == 1);
    if (m) *m = '5';
    if (!(pid = fork())) c = (char)MARK, *m = '6', _exit(c * 10 + MARK);
    CHECK(exited(pid, 56) && MARK == 5 && marked("/bin/procs") == 1 && writable(PROT_READ) && MARK == 5);
    if (!(pid = fork())) *m = '7', _exit(0);
    CHECK(killed(pid, SIGSEGV) && MARK == 5);
    CHECK((m = writable(PROT_READ | PROT_WRITE)));
    if (m) *m = '1';
    CHECK(writable(PROT_READ) && marked("/bin/procs") == 1);

    /* the same in a program with 6 MiB of them, large pages: a small part made writable, then all */
    extern const char tiny[], tiny_end[];
#ifdef __aarch64__
    enum { MACHINE = 183 };
#else
    enum { MACHINE = 62 };
#endif
    struct {
        unsigned char ident[16];
        uint16_t type, machine;
        uint32_t version;
        uint64_t entry, phoff, shoff;
        uint32_t flags;
        uint16_t ehsize, phentsize, phnum, rest[3];
        uint32_t ptype, pflags;
        uint64_t offset, vaddr, paddr, filesz, memsz, align;
        char code[4096 - 120];
    } e = {"\177ELF\2\1\1", 2, MACHINE, 1, 0x400078, 64, 0, 0, 64, 56, 1, {0}, 1, 5, 0, 0x400000, 0x400000, 6 << 20, 6 << 20, 4096, ""};
    memcpy(e.code, tiny, (size_t)(tiny_end - tiny));
    CHECK((fd = open("/tmp/tiny", O_WRONLY | O_CREAT | O_TRUNC, 0755)) >= 0 && write(fd, &e, sizeof e) == sizeof e && !ftruncate(fd, 6 << 20) && !close(fd));
    for (int i = 0; i < 3; i++) {
        if (!(pid = fork())) execl("/tmp/tiny", "tiny", (char *)NULL), _exit(99);
        CHECK(exited(pid, 78)); /* 77 and 1 added to zeroes: whatever the last one wrote is not there */
    }
    CHECK(!unlink("/tmp/tiny"));
}
#ifdef __aarch64__
__asm__(".pushsection .rodata\n.balign 4\n.globl tiny, tiny_end\n" /* (local ones share an entry of the GOT with GNU's linker) */
        "tiny:   mov x8, #226\n mov x0, #0x1000\n movk x0, #0x60, lsl #16\n mov x1, #0x1000\n mov x2, #3\n svc #0\n" /* the same */
        "        cbnz w0, 1f\n mov x9, #0x1000\n movk x9, #0x60, lsl #16\n ldr w10, [x9]\n add w10, w10, #77\n str w10, [x9]\n"
        "        mov x8, #226\n mov x0, #0x400000\n mov x1, #0x600000\n mov x2, #7\n svc #0\n"
        "        cbnz w0, 1f\n mov x11, #0x800000\n ldr w10, [x11]\n add w10, w10, #1\n str w10, [x11]\n"
        "        ldr w0, [x9]\n add w0, w0, w10\n ldr w10, [x9, #0x1000]\n add w0, w0, w10\n ldur w10, [x9, #-4]\n add w0, w0, w10\n"
        "        mov x8, #94\n svc #0\n"
        "1:      udf #0\n"
        "tiny_end: .popsection");
#else
__asm__(".pushsection .rodata\n"
        "tiny:   mov $10, %eax\n mov $0x601000, %edi\n mov $0x1000, %esi\n mov $3, %edx\n syscall\n" /* mprotect(a page, READ | WRITE) */
        "        test %eax, %eax\n jnz 1f\n addl $77, (%rdi)\n"
        "        mov $10, %eax\n mov $0x400000, %edi\n mov $0x600000, %esi\n mov $7, %edx\n syscall\n" /* and all of it, with EXEC */
        "        test %eax, %eax\n jnz 1f\n addl $1, 0x800000\n"
        "        mov 0x601000, %edi\n add 0x800000, %edi\n add 0x602000, %edi\n add 0x600ffc, %edi\n"
        "        mov $231, %eax\n syscall\n" /* exit_group(the sum) */
        "1:      ud2\n"
        "tiny_end: .popsection");
#endif

/* What the tests exec: checks what it was given and says so with its exit status. */
static int child(int argc, char **argv)
{
    if (!strcmp(argv[2], "args")) /* procs child args "two words" "" last, with A=b and EMPTY= in the environment, 9 open and 8 not */
        return argc == 6 && !strcmp(argv[3], "two words") && !argv[4][0] && !strcmp(argv[5], "last") && !argv[6] && getenv("A") &&
                       !strcmp(getenv("A"), "b") && getenv("EMPTY") && !getenv("EMPTY")[0] && !getenv("PATH") && fcntl(9, F_GETFD) == 0 &&
                       fcntl(8, F_GETFD) == -1 && errno == EBADF
                   ? 44
                   : 1;
    if (!strcmp(argv[2], "exit")) return atoi(argv[3]);
    if (!strcmp(argv[2], "mark")) return MARK;
    if (!strcmp(argv[2], "wait")) { /* the mark now, and again when told */
        char c = (char)MARK;
        return write(1, &c, 1) == 1 && read(0, &c, 1) == 1 ? MARK : 98;
    }
    return 2;
}

int main(int argc, char **argv)
{
    enum { BIG = 8 << 20, NKIDS = 32, PIPED = 1 << 20 };
    static int shared = 1;
    static unsigned char buf[65536];
    int st, p[2], q[2];
    pid_t pid, me = getpid();
    if (argc > 2 && !strcmp(argv[1], "child")) return child(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "as a script")) /* "#!/bin/procs as a script", run as /tmp/s.sh x: the line's rest is one argument */
        return argc == 4 && !strcmp(argv[0], "/bin/procs") && !strcmp(argv[2], "/tmp/s.sh") && !strcmp(argv[3], "x") ? 45 : 1;

    /* fork: the child has everything the parent had, and its own copy of it */
    unsigned char *big = malloc(BIG);
    CHECK(big);
    for (size_t i = 0; i < BIG; i += 997) big[i] = pat(i);
    double x = 1.5;
    if (!(pid = fork())) {
        int ok = shared == 1 && getppid() == me && getpid() != me && x * 2 == 3.0;
        for (size_t i = 0; i < BIG; i += 997) ok &= big[i] == pat(i);
        shared = 2, memset(big, 0xee, BIG);
        _exit(ok ? 33 : 1);
    }
    CHECK(pid > 0 && exited(pid, 33) && shared == 1);
    for (size_t i = 0; i < BIG; i += 997) CHECK(big[i] == pat(i));
    free(big);

    /* children that end badly */
    volatile int *volatile nowhere = (int *)8;
    if (!(pid = fork())) *nowhere = 1, _exit(0);
    CHECK(killed(pid, SIGSEGV));
    if (!(pid = fork())) abort();
    CHECK(killed(pid, SIGABRT));

    /* a megabyte from child to parent through a pipe, then the end of it */
    CHECK(!pipe(p));
    if (!(pid = fork())) {
        close(p[0]);
        for (uint64_t off = 0; off < PIPED; off += sizeof buf) {
            for (size_t i = 0; i < sizeof buf; i++) buf[i] = pat(off + i);
            if (write(p[1], buf, sizeof buf) != sizeof buf) _exit(1);
        }
        _exit(0);
    }
    close(p[1]);
    uint64_t got = 0;
    for (ssize_t r; (r = read(p[0], buf, 5000)) > 0; got += (uint64_t)r)
        for (ssize_t i = 0; i < r; i++) failed += buf[i] != pat(got + (uint64_t)i);
    CHECK(got == PIPED && exited(pid, 0) && !close(p[0]));

    /* there and back: the child upper-cases what it is sent until there is no more */
    CHECK(!pipe(p) && !pipe(q));
    if (!(pid = fork())) {
        char c;
        close(p[1]), close(q[0]);
        while (read(p[0], &c, 1) == 1 && (c = (char)(c - 32)) && write(q[1], &c, 1) == 1) {}
        _exit(7);
    }
    close(p[0]), close(q[1]);
    CHECK(write(p[1], "micros", 6) == 6 && !close(p[1]));
    size_t back = 0;
    for (ssize_t r; back < sizeof buf && (r = read(q[0], buf + back, sizeof buf - back)) > 0;) back += (size_t)r;
    CHECK(back == 6 && !memcmp(buf, "MICROS", 6) && exited(pid, 7) && !close(q[0]));

    /* nobody reading: the writer is killed, or told so if it asked not to be */
    CHECK(!pipe(p) && !close(p[0]));
    if (!(pid = fork())) _exit(write(p[1], "x", 1) == 1 ? 0 : 1);
    CHECK(killed(pid, SIGPIPE));
    if (!(pid = fork())) signal(SIGPIPE, SIG_IGN), _exit(write(p[1], "x", 1) == -1 && errno == EPIPE ? 5 : 1);
    CHECK(exited(pid, 5) && !close(p[1]));

    /* exec: arguments, environment, and which descriptors come along */
    char *args[] = {"procs", "child", "args", "two words", "", "last", NULL}, *env[] = {"A=b", "EMPTY=", NULL};
    if (!(pid = fork())) {
        dup2(1, 9), fcntl(dup2(1, 8), F_SETFD, FD_CLOEXEC);
        execve("/bin/procs", args, env);
        _exit(1);
    }
    CHECK(exited(pid, 44));
    CHECK(execve("/no/such", args, env) == -1 && errno == ENOENT);
    CHECK(execve("/etc/hostname", args, env) == -1 && errno == EACCES);
    CHECK(execve("/etc", args, env) == -1 && (errno == EACCES || errno == EISDIR));

    /* a script names its interpreter */
    int fd = open("/tmp/s.sh", O_WRONLY | O_CREAT | O_TRUNC, 0755);
    CHECK(fd >= 0 && write(fd, "#!/bin/procs as a script\nnothing reads this\n", 44) == 44 && !close(fd));
    if (!(pid = fork())) execl("/tmp/s.sh", "s.sh", "x", (char *)NULL), _exit(1);
    CHECK(exited(pid, 45));
    CHECK(!chmod("/tmp/s.sh", 0644) && execl("/tmp/s.sh", "s.sh", (char *)NULL) == -1 && errno == EACCES && !unlink("/tmp/s.sh"));

    /* vfork: the child runs in our memory while we wait, until it execs */
    volatile int touched = 0;
    if (!(pid = vfork())) {
        touched = 1;
        execl("/bin/procs", "procs", "child", "exit", "46", (char *)NULL);
        _exit(1);
    }
#ifndef __GLIBC__
    touched = 1; /* a C library may have fork for it */
#endif
    CHECK(touched == 1 && exited(pid, 46));
    if (!(pid = vfork())) _exit(47); /* or just exits */
    CHECK(exited(pid, 47));

    /* posix_spawn, the way to start a program without copying this one */
    char *sargs[] = {"procs", "child", "exit", "48", NULL};
    CHECK(!posix_spawn(&pid, "/bin/procs", NULL, NULL, sargs, env) && exited(pid, 48));
    CHECK(posix_spawn(&pid, "/no/such", NULL, NULL, sargs, env) == ENOENT);
    CHECK(!posix_spawnp(&pid, "procs", NULL, NULL, sargs, environ) && exited(pid, 48)); /* found through PATH */

    /* many at once, each waited for exactly once */
    static char seen[NKIDS];
    pid_t kid[NKIDS];
    for (int i = 0; i < NKIDS; i++)
        if (!(kid[i] = fork())) {
            volatile uint64_t spin = 0;
            for (int j = 0; j < 200000 * (i % 4); j++) spin += (uint64_t)j;
            _exit(i);
        }
    for (int i = 0; i < NKIDS; i++) {
        pid = wait(&st);
        for (int j = 0; j < NKIDS; j++)
            if (kid[j] == pid && WIFEXITED(st) && WEXITSTATUS(st) == j) seen[j]++;
    }
    for (int i = 0; i < NKIDS; i++) CHECK(seen[i] == 1);
    CHECK(wait(&st) == -1 && errno == ECHILD);

    /* a child still running: waiting without blocking says so; and waiting for someone else's child is refused */
    CHECK(!pipe(p));
    if (!(pid = fork())) close(p[1]), _exit(read(p[0], buf, 1) == 0 ? 9 : 1);
    CHECK(waitpid(pid, &st, WNOHANG) == 0 && waitpid(1, &st, 0) == -1 && errno == ECHILD);
    CHECK(!close(p[1]) && exited(pid, 9) && !close(p[0]));

    /* a grandchild whose parent has gone: it runs on, and nobody has to wait for it */
    CHECK(!pipe(p));
    if (!(pid = fork())) {
        pid_t parent = getpid();
        if (!fork()) {
            struct timespec ts = {0, 20000000};
            close(p[0]), nanosleep(&ts, NULL);
            _exit(write(p[1], getppid() != parent ? "orphan" : "child?", 6) != 6);
        }
        _exit(11);
    }
    CHECK(exited(pid, 11) && !close(p[1]) && read(p[0], buf, 10) == 6 && !memcmp(buf, "orphan", 6) && read(p[0], buf, 10) == 0 && !close(p[0]));

    /* groups */
    if (!(pid = fork())) _exit(!setpgid(0, 0) && getpgrp() == getpid() ? 12 : 1);
    CHECK(exited(pid, 12) && getpgid(0) == getpgrp());

    /* whose time it was: the child's that worked, once it has been waited for; not its parent's, who slept. An emulator that its own
       machine stops for a while takes that for somebody's work here, so it may be measured again */
    for (int tries = 3, good = 0; tries-- && !good;) {
        struct rusage ru, before, after;
        struct tms t0, t1;
        CHECK(!getrusage(RUSAGE_CHILDREN, &before) && times(&t0) != (clock_t)-1);
        double mine = cpu(CLOCK_PROCESS_CPUTIME_ID);
        if (!(pid = fork())) {
            double end = cpu(CLOCK_PROCESS_CPUTIME_ID) + 0.1;
            while (cpu(CLOCK_THREAD_CPUTIME_ID) < end)
                for (volatile int i = 0; i < 20000; i++) {}
            _exit(13);
        }
        CHECK(wait4(pid, &st, 0, &ru) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 13);
        CHECK(!getrusage(RUSAGE_CHILDREN, &after) && times(&t1) != (clock_t)-1);
        double all = used(&ru), user = (double)ru.ru_utime.tv_sec + (double)ru.ru_utime.tv_usec / 1e6, more = used(&after) - used(&before);
        mine = cpu(CLOCK_PROCESS_CPUTIME_ID) - mine;
        CHECK(all >= 0.1 && more > all - 0.001 && t1.tms_cutime + t1.tms_cstime - t0.tms_cutime - t0.tms_cstime >= 9);
        good = all < 10 && user >= 0.04 && mine < 0.08 && t1.tms_cutime > t0.tms_cutime;
        if (!good) printf("procs: a child that worked for 0.1 s: %.3f s, %.3f of them its own; %.3f its parent's\n", all, user, mine);
        CHECK(good || tries);
    }

    test_images();

    if (!failed) printf("procs: ok\n");
    return failed ? 1 : 0;
}
