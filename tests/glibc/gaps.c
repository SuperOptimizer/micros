/* Calls that few programs make, each in the way that those few do: core files, leases, F_NOTIFY, libaio's calls, files by handle, mounting by open files,
   datagrams put together, a socket used twice, a program's file that is busy, a stack that grows. The same on Linux, but for what needs rights there. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int failed;
#define CHECK(x) ((x) ? (void)0 : (void)(printf("gaps: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno), failed++))
#define FAILS(x, e) CHECK((errno = 0, (x) == -1 && errno == (e)))
static const char *dir = "/tmp";
static char at[256];
static int me; /* several may be at it at once */
static const char *in(const char *name) { return snprintf(at, sizeof at, "%s/gaps%d-%s", dir, me, name), at; }
static volatile sig_atomic_t came, fd_of;
static void counts(int, siginfo_t *i, void *) { came++, fd_of = *(int *)((char *)i + 24); }
static void on(int sig)
{
    struct sigaction a;
    memset(&a, 0, sizeof a), a.sa_sigaction = counts, a.sa_flags = SA_SIGINFO, sigaction(sig, &a, NULL);
}

static void cores(int micros)
{
    struct rlimit all = {RLIM_INFINITY, RLIM_INFINITY}, none = {0, 0};
    int st;
    pid_t p = fork();
    if (!p) setrlimit(RLIMIT_CORE, &none), abort();
    CHECK(waitpid(p, &st, 0) == p && WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT && !(st & 0x80));
    if (!micros) return; /* (who knows what is to become of them there) */
    char here[256], word[64] = "";
    CHECK(getcwd(here, sizeof here) && !mkdir(in("cores"), 0700) && !chdir(at));
    if (!(p = fork())) {
        char *mine = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        strcpy(mine + 4096, "what it was"), strcpy(mine + 5000, (setrlimit(RLIMIT_CORE, &all), "about"));
        static int *volatile nowhere = (int *)8;
        *nowhere = 1;
    }
    CHECK(waitpid(p, &st, 0) == p && WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV && st & 0x80);
    int f = open("core", O_RDONLY), found = 0, notes = 0;
    unsigned char h[64], ph[56];
    CHECK(f >= 0 && read(f, h, 64) == 64 && !memcmp(h, "\177ELF", 4) && h[16] == 4);
    for (int i = 0; f >= 0 && i < h[56] + h[57] * 256 && pread(f, ph, 56, 64 + 56 * i) == 56; i++) {
        long off, len, type = *(int *)ph;
        memcpy(&off, ph + 8, 8), memcpy(&len, ph + 32, 8), notes += type == 4;
        if (type == 1 && len == 3 * 4096 && pread(f, word, 12, off + 4096) == 12 && !strcmp(word, "what it was") && pread(f, word, 6, off + 5000) == 6 && !strcmp(word, "about")) found++;
    }
    CHECK(found == 1 && notes == 1 && !close(f) && !unlink("core") && !chdir(here) && !rmdir(in("cores")));
}
static void leases(void)
{
    int f = open(in("lease"), O_RDWR | O_CREAT | O_TRUNC, 0600), g, st;
    CHECK(close(f) == 0 && (f = open(at, O_RDONLY)) >= 0);
    on(SIGIO), came = 0;
    CHECK(fcntl(f, 1025) == F_UNLCK && !fcntl(f, 1024, F_RDLCK) && fcntl(f, 1025) == F_RDLCK);
    CHECK((g = open(at, O_RDONLY)) >= 0 && !came && !close(g)); /* another reader is no matter */
    pid_t p = fork();
    if (!p) { /* a writer has to wait until it is given up */
        int w = open(at, O_WRONLY | O_NONBLOCK);
        if (w >= 0 || errno != EAGAIN) _exit(1);
        w = open(at, O_WRONLY);
        _exit(w < 0 ? 2 : 0);
    }
    for (int i = 0; !came && i < 500; i++) usleep(10000);
    CHECK(came == 1 && fcntl(f, 1025) == F_UNLCK && !waitpid(p, &st, WNOHANG));
    CHECK(!fcntl(f, 1024, F_UNLCK) && waitpid(p, &st, 0) == p && !st);
    CHECK((g = open(at, O_WRONLY)) >= 0);
    FAILS(fcntl(f, 1024, F_RDLCK), EAGAIN);
    CHECK(!close(g) && !close(f) && !unlink(at));
}
static void told(void) /* F_NOTIFY */
{
    char name[300];
    CHECK(!mkdir(in("dir"), 0700));
    int d = open(at, O_RDONLY), f;
    on(SIGRTMIN + 3), came = 0;
    CHECK(!fcntl(d, 10 /* F_SETSIG */, SIGRTMIN + 3) && !fcntl(d, 1026, 4 | 0x80000000l)); /* DN_CREATE, again and again */
    snprintf(name, sizeof name, "%s/a", at);
    CHECK((f = open(name, O_CREAT | O_WRONLY, 0600)) >= 0 && !close(f) && came == 1 && fd_of == d);
    CHECK(!unlink(name) && came == 1 && (f = open(name, O_CREAT | O_WRONLY, 0600)) >= 0 && !close(f) && came == 2);
    CHECK(!fcntl(d, 1026, 0) && !unlink(name) && !close(d) && !rmdir(in("dir")));
}
static void aio(void)
{
    struct { unsigned long data; unsigned key, how; unsigned short op; short prio; unsigned fd; unsigned long buf, len, off, none; unsigned flags, res; } c[2], *list[2] = {&c[0], &c[1]};
    struct { unsigned long data, obj; long res, res2; } e[4];
    unsigned long ctx = 0;
    char a[8] = "written", b[8] = "";
    int f = open(in("aio"), O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(!syscall(206, 8, &ctx) && ctx);
    memset(c, 0, sizeof c);
    c[0].data = 1, c[0].op = 1, c[0].fd = (unsigned)f, c[0].buf = (unsigned long)a, c[0].len = 8, c[0].off = 100;
    c[1].data = 2, c[1].op = 0, c[1].fd = (unsigned)f, c[1].buf = (unsigned long)b, c[1].len = 8, c[1].off = 100;
    CHECK(syscall(209, ctx, 1L, list) == 1 && syscall(208, ctx, 1L, 4L, e, NULL) == 1 && e[0].data == 1 && e[0].res == 8 && e[0].obj == (unsigned long)&c[0]);
    CHECK(syscall(209, ctx, 1L, list + 1) == 1 && syscall(208, ctx, 1L, 4L, e, NULL) == 1 && e[0].data == 2 && e[0].res == 8 && !strcmp(b, "written"));
    c[0].fd = 9999;
    FAILS(syscall(209, ctx, 1L, list), EBADF);
    CHECK(syscall(208, ctx, 0L, 4L, e, NULL) == 0 && !syscall(207, ctx));
    FAILS(syscall(207, ctx), EINVAL);
    CHECK(!close(f) && !unlink(in("aio")));
}
static void socks(void)
{
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr = {htonl(0x7f000001)}}, none = {.sin_family = AF_UNSPEC};
    socklen_t l = sizeof a;
    char b[64] = "";
    int s = socket(AF_INET, SOCK_DGRAM, 0), c = socket(AF_INET, SOCK_DGRAM, 0), one = 1, ls = socket(AF_INET, SOCK_STREAM, 0), t = socket(AF_INET, SOCK_STREAM, 0), x = -1;
    CHECK(!bind(s, (struct sockaddr *)&a, l) && !getsockname(s, (struct sockaddr *)&a, &l) && !connect(c, (struct sockaddr *)&a, l));
    CHECK(send(c, "one ", 4, 0x8000) == 4 && recv(s, b, 64, MSG_DONTWAIT) < 0 && send(c, "piece", 5, 0) == 5 && recv(s, b, 64, 0) == 9 && !memcmp(b, "one piece", 9)); /* MSG_MORE */
    CHECK(!setsockopt(c, 17, 1, &one, 4) && send(c, "a", 1, 0) == 1 && send(c, "b", 1, 0) == 1 && recv(s, b, 64, MSG_DONTWAIT) < 0);
    one = 0;
    CHECK(!setsockopt(c, 17, 1, &one, 4) && recv(s, b, 64, 0) == 2); /* UDP_CORK */
    int lite = socket(AF_INET, SOCK_DGRAM, 136), lite2 = socket(AF_INET, SOCK_DGRAM, 136), part = 12, all = 100; /* UDP-Lite, with ports of its own */
    if (lite >= 0) {
        CHECK(!bind(lite, (struct sockaddr *)&a, sizeof a) && !setsockopt(lite2, 136, 10, &part, 4) && sendto(lite2, "checked in part", 15, 0, (struct sockaddr *)&a, sizeof a) == 15 && recv(lite, b, 64, 0) == 15);
        CHECK(!setsockopt(lite, 136, 11, &all, 4) && sendto(lite2, "too little", 10, 0, (struct sockaddr *)&a, sizeof a) == 10 && (usleep(20000), recv(lite, b, 64, MSG_DONTWAIT)) < 0 && recv(s, b, 64, MSG_DONTWAIT) < 0);
        CHECK(!close(lite) && !close(lite2));
    }
    a.sin_port = 0;
    CHECK(!bind(ls, (struct sockaddr *)&a, sizeof a) && !listen(ls, 4) && (l = sizeof a, !getsockname(ls, (struct sockaddr *)&a, &l)));
    for (int i = 0; i < 2; i++) { /* the same socket, twice */
        CHECK(!connect(t, (struct sockaddr *)&a, sizeof a) && (x = accept(ls, NULL, NULL)) >= 0 && write(t, "hi", 2) == 2 && read(x, b, 9) == 2 && write(x, "ho", 2) == 2 && read(t, b, 9) == 2);
        CHECK(!connect(t, (struct sockaddr *)&none, sizeof none) && write(x, "gone?", 5) >= -1 && !close(x));
        FAILS(getpeername(t, (struct sockaddr *)&none, &l), ENOTCONN);
        none.sin_family = AF_UNSPEC;
    }
    close(s), close(c), close(ls), close(t);
}
static void copy(const char *from, const char *to)
{
    static char b[1 << 16];
    int f = open(from, O_RDONLY), g = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    for (long n; (n = read(f, b, sizeof b)) > 0;) CHECK(write(g, b, (size_t)n) == n);
    close(f), close(g);
}
static void busy(void)
{
    int f, st, go[2];
    char *argv[] = {at, "sit", NULL}, c;
    in("prog"), unlink(at), copy("/proc/self/exe", at);
    CHECK((f = open(at, O_WRONLY)) >= 0);
    FAILS(execv(at, argv), ETXTBSY);
    CHECK(!close(f) && !pipe(go));
    pid_t p = fork();
    if (!p) dup2(go[1], 1), execv(at, argv), _exit(9);
    close(go[1]);
    CHECK(read(go[0], &c, 1) == 1); /* it runs */
    FAILS(open(at, O_WRONLY), ETXTBSY);
    CHECK(!kill(p, SIGKILL) && waitpid(p, &st, 0) == p && (f = open(at, O_WRONLY)) >= 0 && !close(f) && !close(go[0]) && !unlink(at));
}
static void grows(void)
{
    char *room = mmap(NULL, 1 << 22, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(!munmap(room, 1 << 22));
    char *top = mmap(room + (1 << 21), 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | 0x100, -1, 0); /* GROWSDOWN */
    CHECK(top == room + (1 << 21));
    for (int i = 0; i < 20; i++) top[-4096 * i] = (char)i;
    CHECK(top[-4096 * 7] == 7 && !munmap(top - 4096 * 19, 4096 * 20));
}
static void peak(void)
{
    struct rusage u;
    int st;
    pid_t p = fork();
    volatile char *m = p ? NULL : mmap(NULL, 50 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (int i = 0; !p && i < 50 << 20; i += 4096) m[i] = 1;
    if (!p) _exit(0);
    CHECK(waitpid(p, &st, 0) == p && !getrusage(RUSAGE_CHILDREN, &u) && u.ru_maxrss > 40000 && u.ru_maxrss < 1000000);
}
static void ring(void) /* frames written to memory that the program shares: how tcpdump listens */
{
    int s = socket(17, SOCK_RAW, htons(0x800)), v = 2, u = socket(AF_INET, SOCK_DGRAM, 0), hit = 0;
    if (s < 0) return;
    unsigned q[7] = {1 << 16, 4, 2048, 128, 50, 0, 0}, none[7] = {0};
    CHECK(!setsockopt(s, 263, 10, &v, 4) && !setsockopt(s, 263, 5, q, sizeof q)); /* PACKET_VERSION, PACKET_RX_RING */
    unsigned char *m = mmap(NULL, 4 << 16, PROT_READ | PROT_WRITE, MAP_SHARED, s, 0);
    CHECK(m != MAP_FAILED);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(9), .sin_addr = {htonl(0x7f000001)}};
    if (m == MAP_FAILED) return;
    for (int k = 0; k < 10; k++) CHECK(sendto(u, "into the ring", 13, 0, (struct sockaddr *)&a, sizeof a) == 13);
    for (int b = 0, wait = 0; hit < 10 && wait < 300; wait++) {
        unsigned *head = (unsigned *)(m + ((unsigned)b << 16));
        if (!(*(volatile unsigned *)(head + 2) & 1)) {
            poll(&(struct pollfd){s, POLLIN, 0}, 1, 10);
            continue;
        }
        unsigned char *p = (unsigned char *)head + head[4];
        for (unsigned i = 0; i < head[3]; i++, p += *(unsigned *)p) {
            unsigned short mac = *(unsigned short *)(p + 24), net = *(unsigned short *)(p + 26);
            if (net == mac + 14 && p[net + 9] == 17 && !memcmp(p + net + 28, "into the ring", 13)) hit++;
        }
        *(volatile unsigned *)(head + 2) = 0, b = (b + 1) % 4;
    }
    CHECK(hit >= 10 && !munmap(m, 4 << 16) && !setsockopt(s, 263, 5, none, sizeof none) && !close(s) && !close(u));
}
static void rights(void) /* what root may */
{
    struct { unsigned n; int type; unsigned char b[128]; } h = {.n = 0};
    int id, f = open(in("handle"), O_RDWR | O_CREAT | O_TRUNC, 0600), g = -1, m = -1;
    long r = syscall(303, (long)AT_FDCWD, at, &h, &id, 0L);
    if (r < 0 && errno == EOVERFLOW) { /* (not every file system has them) */
        CHECK(h.n >= 8 && write(f, "by number", 9) == 9 && !syscall(303, (long)AT_FDCWD, at, &h, &id, 0L) && (g = (int)syscall(304, (long)f, &h, (long)O_RDONLY)) >= 0);
        char b[16] = "";
        CHECK(read(g, b, 16) == 9 && !strcmp(b, "by number") && !close(g));
    }
    CHECK(!close(f) && !unlink(in("handle")));
    if ((f = (int)syscall(430, "tmpfs", 1L)) < 0) return;
    CHECK(!syscall(431, (long)f, 1L, "size", "1m", 0L) && !syscall(431, (long)f, 6L, NULL, NULL, 0L) && (m = (int)syscall(432, (long)f, 1L, 2L)) >= 0);
    CHECK((g = openat(m, "inside", O_CREAT | O_WRONLY, 0600)) >= 0 && !close(g)); /* it can be used before it is anywhere */
    CHECK(!mkdir(in("mnt"), 0700) && !syscall(429, (long)m, "", (long)AT_FDCWD, at, 4L));
    char name[300];
    struct stat s;
    snprintf(name, sizeof name, "%s/inside", at);
    unsigned long attr[4] = {1, 0, 0, 0};
    CHECK(!stat(name, &s) && !syscall(442, (long)AT_FDCWD, at, 0L, attr, sizeof attr));
    FAILS(open(name, O_WRONLY), EROFS);
    CHECK(!close(m) && !close(f) && !syscall(166, at, 0L) && stat(name, &s) < 0 && !rmdir(at));
}
int main(int argc, char **argv)
{
    char line[128] = "";
    FILE *f = fopen("/proc/version", "r");
    if (argc > 1 && !strcmp(argv[1], "sit")) return (void)!write(1, "!", 1), pause(), 0;
    if (argc > 1 && argv[1][0] == '/') dir = argv[1];
    if (f) (void)!fgets(line, sizeof line, f), fclose(f);
    me = (int)getpid(), alarm(60), signal(SIGPIPE, SIG_IGN);
    cores(strstr(line, "micros") != NULL), leases(), told(), aio(), socks(), busy(), grows(), peak();
    if (!getuid()) rights(), ring();
    if (!failed) printf("gaps: ok\n");
    return failed != 0;
}
