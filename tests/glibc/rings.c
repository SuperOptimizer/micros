/* io_uring, without its library: files, sockets and pipes, times, requests that hang together, and giving up. The same on Linux, where it is allowed. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

static int failed;
#define CHECK(x) ((x) ? (void)0 : (void)(printf("rings: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno), failed++))
typedef struct { unsigned char op, flags; unsigned short prio; int fd; unsigned long off, addr; unsigned len, how; unsigned long user; unsigned long rest[3]; } Entry;
typedef struct { unsigned long user; int res; unsigned flags; } Answer;
static struct { unsigned nsq, ncq, flags, cpu, idle, features, wq, none[3]; struct { unsigned head, tail, mask, n, flags, dropped, array, none; unsigned long none2; } sq; struct { unsigned head, tail, mask, n, lost, cqes, flags, none; unsigned long none2; } cq; } s;
static int fd;
static unsigned char *ring;
static Entry *entry;
#define AT(o) ((_Atomic unsigned *)(void *)(ring + (o)))
static Entry *next(int op, int f, const void *addr, unsigned len, unsigned long off, unsigned long user)
{
    unsigned t = *AT(s.sq.tail), i = t & (s.nsq - 1);
    memset(&entry[i], 0, 64), entry[i].op = (unsigned char)op, entry[i].fd = f, entry[i].addr = (unsigned long)addr, entry[i].len = len, entry[i].off = off, entry[i].user = user;
    AT(s.sq.array)[i] = i;
    *AT(s.sq.tail) = t + 1;
    return &entry[i];
}
static long enter(unsigned n, unsigned wait) { return syscall(426, (long)fd, (long)n, (long)wait, wait ? 1L : 0L, NULL, 0L); }
static int answers(void) { return (int)(*AT(s.cq.tail) - *AT(s.cq.head)); }
static Answer get(void)
{
    Answer a = {0, -9999, 0};
    if (!answers()) enter(0, 1);
    if (!answers()) return a;
    unsigned h = *AT(s.cq.head);
    a = ((Answer *)(void *)(ring + s.cq.cqes))[h & (s.ncq - 1)], *AT(s.cq.head) = h + 1;
    return a;
}
static int find(unsigned long user, int n) /* of the next n answers that one's */
{
    int r = -9999;
    for (Answer a; n--;)
        if ((a = get()).user == user) r = a.res;
    return r;
}
static void files(void)
{
    char name[] = "/tmp/rings-XXXXXX", a[4096], b[4096] = "";
    int f = mkstemp(name);
    CHECK(f >= 0 && !unlink(name));
    memset(a, 'r', sizeof a);
    next(0, 0, NULL, 0, 0, 1);
    CHECK(enter(1, 1) == 1 && get().user == 1);
    for (int i = 0; i < 8; i++) next(23, f, a, 4096, 4096ul * (unsigned)i, 10 + (unsigned)i); /* WRITE */
    CHECK(enter(8, 8) == 8);
    for (int i = 0; i < 8; i++) CHECK(get().res == 4096);
    struct iovec v[2] = {{b, 100}, {b + 100, 3996}};
    next(1, f, v, 2, 4096 * 7, 20), next(3, f, NULL, 0, 0, 21), next(22, f, b, 4096, 4096 * 8, 22); /* READV, FSYNC, READ past the end */
    CHECK(enter(3, 3) == 3);
    int sum = 0;
    for (int i = 0; i < 3; i++) sum += get().res;
    CHECK(sum == 4096 && !memcmp(a, b, 4096));
    next(22, 9999, b, 1, 0, 30);
    CHECK(enter(1, 1) == 1 && get().res == -EBADF);
    next(99, 0, NULL, 0, 0, 31);
    CHECK(enter(1, 1) == 1 && get().res == -EINVAL);
    Entry *e = next(18, AT_FDCWD, "/proc/version", 0, 0, 32); /* OPENAT, and CLOSE of what that gave */
    e->how = O_RDONLY;
    enter(1, 1);
    int g = get().res;
    CHECK(g >= 0 && fcntl(g, F_GETFD) >= 0);
    next(19, g, NULL, 0, 0, 33), enter(1, 1);
    CHECK(get().res == 0 && fcntl(g, F_GETFD) < 0);
    int set[2] = {f, -1};
    CHECK(!syscall(427, (long)fd, 2L, set, 2L)); /* files that need no number */
    next(22, 0, b, 10, 0, 34)->flags = 1;
    CHECK(enter(1, 1) == 1 && get().res == 10 && !syscall(427, (long)fd, 3L, NULL, 0L));
    close(f);
}
static void waits(void)
{
    int p[2], q[2];
    char b[16] = "", c[16] = "";
    CHECK(!pipe(p) && !pipe(q));
    next(22, p[0], b, 16, ~0ul, 1), next(22, q[0], c, 16, ~0ul, 2);
    CHECK(enter(2, 0) == 2 && (usleep(20000), !answers()));
    CHECK(write(q[1], "second", 6) == 6 && find(2, 1) == 6 && !strcmp(c, "second") && write(p[1], "first", 5) == 5 && find(1, 1) == 5 && !strcmp(b, "first"));
    next(6, p[0], NULL, 0, 0, 3)->how = POLLIN; /* POLL_ADD */
    CHECK(enter(1, 0) == 1 && !answers() && write(p[1], "x", 1) == 1 && find(3, 1) == POLLIN && read(p[0], b, 9) == 1);
    next(22, p[0], b, 16, ~0ul, 4), enter(1, 0), next(14, -1, (void *)4, 0, 0, 5); /* ASYNC_CANCEL */
    CHECK(enter(1, 2) == 1);
    int r[2] = {0, 0};
    for (int i = 0; i < 2; i++) { Answer a = get(); r[a.user == 5] = a.res; }
    CHECK(r[0] == -ECANCELED && !r[1]);
    next(14, -1, (void *)77, 0, 0, 6);
    CHECK(enter(1, 1) == 1 && get().res == -ENOENT);
    long t[2] = {0, 30000000};
    next(11, -1, t, 1, 0, 7);
    CHECK(enter(1, 1) == 1 && get().res == -62); /* TIMEOUT: ETIME */
    next(22, p[0], b, 16, ~0ul, 8)->flags = 4, next(15, -1, t, 1, 0, 9); /* a read that may take so long: LINK_TIMEOUT */
    CHECK(enter(2, 2) == 2);
    for (int i = 0; i < 2; i++) { Answer a = get(); r[a.user == 9] = a.res; }
    CHECK(r[0] == -ECANCELED && r[1] == -62);
    /* one after the other; and if one goes wrong, not the rest */
    CHECK(write(p[1], "through", 7) == 7);
    next(22, p[0], b, 7, ~0ul, 10)->flags = 4, next(23, q[1], b, 7, ~0ul, 11);
    CHECK(enter(2, 2) == 2 && find(11, 2) == 7 && read(q[0], c, 16) == 7 && !memcmp(c, "through", 7));
    next(22, 9999, b, 7, 0, 12)->flags = 4, next(0, 0, NULL, 0, 0, 13);
    CHECK(enter(2, 1) >= 1);
    for (int i = 0; i < 2; i++) { Answer a = get(); if (a.user == 13) r[0] = a.res; else r[1] = a.res; }
    CHECK(r[0] == -ECANCELED && r[1] == -EBADF);
    next(22, p[0], b, 1, ~0ul, 14), next(0, 0, NULL, 0, 0, 15)->flags = 2; /* DRAIN: after all before it */
    CHECK(enter(2, 0) == 2 && (usleep(20000), !answers()) && write(p[1], "y", 1) == 1 && get().user == 14 && get().user == 15);
    close(p[0]), close(p[1]), close(q[0]), close(q[1]);
}
enum { MANY = 40, EACH = 50 };
static void *speaks(void *arg)
{
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = (unsigned short)(long)arg, .sin_addr = {htonl(0x7f000001)}};
    int c[MANY / 4];
    for (int i = 0; i < MANY / 4; i++) CHECK((c[i] = socket(AF_INET, SOCK_STREAM, 0)) >= 0 && !connect(c[i], (struct sockaddr *)&a, sizeof a));
    for (int k = 0; k < EACH; k++)
        for (int i = 0; i < MANY / 4; i++) {
            int v = k * i, w = -1;
            CHECK(write(c[i], &v, 4) == 4 && read(c[i], &w, 4) == 4 && w == v + 1);
        }
    for (int i = 0; i < MANY / 4; i++) close(c[i]);
    return NULL;
}
static void server(void) /* many connections, and one thread that waits for all of them */
{
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr = {htonl(0x7f000001)}};
    socklen_t l = sizeof a;
    int ls = socket(AF_INET, SOCK_STREAM, 0), word[MANY], conn[MANY], n = 0, over = 0;
    pthread_t t[4];
    CHECK(!bind(ls, (struct sockaddr *)&a, l) && !listen(ls, 64) && !getsockname(ls, (struct sockaddr *)&a, &l));
    for (int i = 0; i < 4; i++) pthread_create(&t[i], NULL, speaks, (void *)(long)a.sin_port);
    next(13, ls, NULL, 0, 0, 1000), enter(1, 0); /* ACCEPT */
    while (over < MANY) {
        Answer g = get();
        unsigned long i = g.user % 1000;
        if (g.res == -9999) { CHECK(!"an answer"); break; }
        if (g.user == 1000) {
            CHECK(g.res >= 0 && n < MANY), conn[n] = g.res;
            next(27, conn[n], &word[n], 4, 0, (unsigned)n), n++; /* RECV */
            if (n < MANY) next(13, ls, NULL, 0, 0, 1000);
        } else if (g.user >= 2000) next(27, conn[i], &word[i], 4, 0, i);
        else if (g.res == 4) word[i]++, next(26, conn[i], &word[i], 4, 0, 2000 + i); /* SEND */
        else CHECK(!g.res), over++, close(conn[i]);
        enter(*AT(s.sq.tail) - *AT(s.sq.head), 0);
    }
    for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
    close(ls);
}
int main(int argc, char **argv)
{
    (void)argc, (void)argv;
    alarm(60);
    fd = (int)syscall(425, 64L, &s);
    if (fd < 0) return printf("rings: %s here: ok\n", errno == ENOSYS || errno == EPERM ? "not allowed" : "FAILED,"), errno != ENOSYS && errno != EPERM;
    size_t len = s.cq.cqes + s.ncq * 16, len2 = s.sq.array + s.nsq * 4;
    if (len2 > len) len = len2;
    ring = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0), entry = mmap(NULL, s.nsq * 64, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0x10000000);
    CHECK(ring != MAP_FAILED && entry != MAP_FAILED && s.features & 1);
    files(), waits(), server();
    /* the end of the process with things under way */
    int p[2], st;
    char b[8];
    CHECK(!pipe(p));
    next(22, p[0], b, 8, ~0ul, 1), enter(1, 0);
    CHECK(waitpid(-1, &st, WNOHANG) < 0);
    if (!failed) printf("rings: ok\n");
    return failed != 0;
}
