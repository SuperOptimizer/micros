/* What the kernel's everyday work costs: `bench [MS] [NAME]` does each thing for so many milliseconds (100), three times over, and
   says how many nanoseconds one took, the best of the three. The same file runs on Linux, which is what to hold it against. */
#define _GNU_SOURCE
#include "lacks.h"
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { PAGE = 4096, BIG = 4 << 20 };
#define MUST(x) ((x) ? (void)0 : (printf("bench: FAILED %s (line %d)\n", #x, __LINE__), exit(1)))
static const char *self;
static int fds[4], file;
static char *buf;
static uint64_t now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static void call(void) { syscall(110 /* getppid */); }
static void clock_(void) { now(); }
static void read1(void) { MUST(pread(file, buf, 1, 0) == 1); }
static void read4k(void) { MUST(pread(file, buf, PAGE, 0) == PAGE); }
static void read1m(void) { MUST(pread(file, buf, 1 << 20, 0) == 1 << 20); }
static void write4k(void) { MUST(pwrite(file, buf, PAGE, 0) == PAGE); }
static void open_(void)
{
    int fd = open("/tmp/bench/a/b/file", O_RDONLY);
    MUST(fd >= 0 && !close(fd));
}
static void stat_(void)
{
    struct stat st;
    MUST(!stat("/tmp/bench/a/b/file", &st));
}
static void create(void)
{
    int fd = open("/tmp/bench/new", O_CREAT | O_RDWR, 0600);
    MUST(fd >= 0 && !close(fd) && !unlink("/tmp/bench/new"));
}
static void map(void)
{
    void *p = mmap(NULL, 16 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    MUST(p != MAP_FAILED && !munmap(p, 16 * PAGE));
}
static void touch(size_t n)
{
    char *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    MUST(p != MAP_FAILED);
    for (size_t i = 0; i < n; i += PAGE) p[i] = 1;
    MUST(!munmap(p, n));
}
static void touch64k(void) { touch(16 * PAGE); }
static void touch4m(void) { touch(BIG); }
static void lazy(void) /* much asked for, little used */
{
    char *p = mmap(NULL, 64 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    MUST(p != MAP_FAILED);
    p[0] = 1;
    MUST(!munmap(p, 64 << 20));
}
static void protect(void) { MUST(!mprotect(buf, PAGE, PROT_READ) && !mprotect(buf, PAGE, PROT_READ | PROT_WRITE)); }
static void done(pid_t pid)
{
    int st;
    MUST(pid > 0 && waitpid(pid, &st, 0) == pid && !st);
}
static void fork_(void)
{
    pid_t pid = fork();
    if (!pid) _exit(0);
    done(pid);
}
static void exec(void)
{
    pid_t pid = fork();
    if (!pid) execl(self, self, "nothing", (char *)NULL), _exit(1);
    done(pid);
}
static void vexec(void)
{
    pid_t pid = vfork();
    if (!pid) execl(self, self, "nothing", (char *)NULL), _exit(1);
    done(pid);
}
static void *nothing(void *a) { return a; }
static void thread(void)
{
    pthread_t t;
    MUST(!pthread_create(&t, NULL, nothing, NULL) && !pthread_join(t, NULL));
}
static void yield(void) { sched_yield(); }
static void pipe1(void) /* through a pipe and back, alone */
{
    MUST(write(fds[1], buf, 1) == 1 && read(fds[0], buf, 1) == 1);
}
/* one byte to somebody else and one back */
static void pong(void) { MUST(write(fds[1], buf, 1) == 1 && read(fds[2], buf, 1) == 1); }
static void pump(void) /* 64 KiB to somebody who only takes them */
{
    for (size_t n = 0; n < 65536;) {
        ssize_t k = write(fds[1], buf, 65536 - n);
        MUST(k > 0);
        n += (size_t)k;
    }
}
static int word;
static void *waker(void *)
{
    for (int v;;) {
        while ((v = __atomic_load_n(&word, __ATOMIC_ACQUIRE)) == 0 || v == 2) syscall(SYS_futex, &word, 128, v, NULL);
        if (v == 3) return NULL;
        __atomic_store_n(&word, 2, __ATOMIC_RELEASE);
        syscall(SYS_futex, &word, 129, 1);
    }
}
static void futex(void) /* another thread woken, which wakes us */
{
    __atomic_store_n(&word, 1, __ATOMIC_RELEASE);
    syscall(SYS_futex, &word, 129, 1);
    while (__atomic_load_n(&word, __ATOMIC_ACQUIRE) == 1) syscall(SYS_futex, &word, 128, 1, NULL);
}
static void nap(void)
{
    struct timespec t = {0, 1};
    nanosleep(&t, NULL);
}

static int only_ms = 100;
static const char *only;
static void run(const char *name, void (*f)(void))
{
    double best = 0;
    for (int r = 0; r < 3; r++) {
        uint64_t n = 0, some = 1, t0 = now(), t = t0, end = t0 + (uint64_t)only_ms * 1000000;
        while (t < end) { /* the clock is asked seldom */
            uint64_t was = t;
            for (uint64_t i = 0; i < some; i++) f();
            n += some, t = now();
            if (t - was < 1000000 && some < 1 << 20) some *= 2;
        }
        double each = (double)(t - t0) / (double)n;
        if (!r || each < best) best = each;
    }
    printf("bench: %-10s %12.0f ns\n", name, best);
}
static int wanted(const char *name) { return !only || !strcmp(only, name); }
static void bench(const char *name, void (*f)(void))
{
    if (wanted(name)) run(name, f);
}
/* with a partner in a process of its own: it answers byte by byte (back), or only takes */
static void partner(const char *name, void (*f)(void), int in, int out, int peer_in, int peer_out, int back)
{
    pid_t pid = fork();
    if (!pid) {
        close(in), close(out);
        for (ssize_t n; (n = read(peer_in, buf, back ? 1 : 65536)) > 0;)
            if (back && write(peer_out, buf, 1) != 1) break;
        _exit(0);
    }
    MUST(pid > 0);
    close(peer_in);
    if (peer_out != peer_in) close(peer_out);
    fds[1] = out, fds[2] = in;
    run(name, f);
    close(out);
    if (in != out) close(in);
    done(pid);
}
static void pipes(const char *name, void (*f)(void), int back)
{
    int a[2], b[2];
    if (!wanted(name)) return;
    MUST(!pipe(a) && !pipe(b));
    partner(name, f, b[0], a[1], a[0], b[1], back);
}
static void unix_(const char *name, void (*f)(void), int back)
{
    int s[2];
    if (!wanted(name)) return;
    MUST(!socketpair(AF_UNIX, SOCK_STREAM, 0, s));
    partner(name, f, s[0], s[0], s[1], s[1], back);
}
static void tcp(const char *name, void (*f)(void), int back)
{
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t n = sizeof a;
    int l = socket(AF_INET, SOCK_STREAM, 0), c = socket(AF_INET, SOCK_STREAM, 0), s, one = 1;
    if (!wanted(name)) return;
    if (bind(l, (struct sockaddr *)&a, n) || listen(l, 1) || getsockname(l, (struct sockaddr *)&a, &n) || connect(c, (struct sockaddr *)&a, n) || (s = accept(l, NULL, NULL)) < 0) {
        printf("bench: %-10s no loopback\n", name);
        return;
    }
    setsockopt(c, IPPROTO_TCP, 1, &one, sizeof one), setsockopt(s, IPPROTO_TCP, 1, &one, sizeof one); /* TCP_NODELAY */
    close(l);
    partner(name, f, c, c, s, s, back);
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "nothing")) return 0;
    setvbuf(stdout, NULL, _IOLBF, 0);
    self = argv[0];
    if (argc > 1) only_ms = atoi(argv[1]);
    if (argc > 2) only = argv[2];
    buf = mmap(NULL, BIG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    MUST(buf != MAP_FAILED);
    memset(buf, 1, BIG);
    mkdir("/tmp", 0777), mkdir("/tmp/bench", 0777), mkdir("/tmp/bench/a", 0777), mkdir("/tmp/bench/a/b", 0777);
    file = open("/tmp/bench/a/b/file", O_CREAT | O_RDWR | O_TRUNC, 0600);
    MUST(file >= 0 && write(file, buf, 1 << 20) == 1 << 20);

    bench("syscall", call), bench("clock", clock_), bench("yield", yield), bench("nap", nap);
    bench("read1", read1), bench("read4k", read4k), bench("read1m", read1m), bench("write4k", write4k);
    bench("open", open_), bench("stat", stat_), bench("create", create);
    bench("mmap", map), bench("touch64k", touch64k), bench("touch4m", touch4m), bench("lazy64m", lazy), bench("mprotect", protect);
    bench("fork", fork_), bench("forkexec", exec), bench("vforkexec", vexec), bench("thread", thread);
    if (wanted("pipe1")) {
        MUST(!pipe(fds));
        run("pipe1", pipe1);
        close(fds[0]), close(fds[1]);
    }
    if (wanted("futex")) {
        pthread_t t;
        MUST(!pthread_create(&t, NULL, waker, NULL));
        run("futex", futex);
        __atomic_store_n(&word, 3, __ATOMIC_RELEASE);
        syscall(SYS_futex, &word, 129, 1);
        pthread_join(t, NULL);
    }
    pipes("pipe", pong, 1), unix_("unix", pong, 1), tcp("tcp", pong, 1);
    pipes("pipe64k", pump, 0), unix_("unix64k", pump, 0), tcp("tcp64k", pump, 0);
    printf("bench: done\n");
    return 0;
}
