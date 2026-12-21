/* epoll and eventfd: level, edge and one-shot watches on pipes, sockets and counters; what goes when a file is closed; waiting with a
   time, across threads and with a signal; and a small echo server for many connections at once. Says "events: ok" and exits with 0. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failed;
#define CHECK(x) \
    do { \
        if (!(x)) printf("events: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno), failed++; \
    } while (0)
static struct epoll_event ev[64];
static int ctl(int ep, int op, int fd, uint32_t events) { return epoll_ctl(ep, op, fd, &(struct epoll_event){events, {.u64 = 0xabcd00000000ull + (uint64_t)fd}}); }
static uint32_t one(int ep, int fd, int ms) /* the events of the one file that is ready, which is fd; 0: none is */
{
    int n = epoll_wait(ep, ev, 64, ms);
    return n == 1 && ev[0].data.u64 == 0xabcd00000000ull + (uint64_t)fd ? ev[0].events : n ? 0xbad : 0;
}
static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
static void *later(void *fd) /* 30 ms from now, 5 more in a counter */
{
    usleep(30000);
    return (void *)(intptr_t)(write(*(int *)fd, &(uint64_t){5}, 8) == 8);
}
static volatile sig_atomic_t rang;
static void ring(int) { rang++; }

static void pipes(void)
{
    static char buf[65536];
    int ep = epoll_create1(EPOLL_CLOEXEC), p[2], q[2];
    CHECK(ep >= 0 && fcntl(ep, F_GETFD) == FD_CLOEXEC && !pipe2(p, O_NONBLOCK) && !pipe2(q, O_NONBLOCK));

    /* level: said as long as it is so */
    CHECK(!ctl(ep, EPOLL_CTL_ADD, p[0], EPOLLIN) && one(ep, p[0], 0) == 0);
    CHECK(write(p[1], "abc", 3) == 3 && one(ep, p[0], 0) == EPOLLIN && one(ep, p[0], -1) == EPOLLIN);
    CHECK(poll(&(struct pollfd){ep, POLLIN, 0}, 1, 0) == 1 && one(ep, p[0], 0) == EPOLLIN);
    CHECK(read(p[0], buf, 3) == 3 && one(ep, p[0], 0) == 0 && poll(&(struct pollfd){ep, POLLIN, 0}, 1, 0) == 0);

    /* edge: said once each time something comes, whether or not the last was read */
    CHECK(!ctl(ep, EPOLL_CTL_MOD, p[0], EPOLLIN | EPOLLET) && one(ep, p[0], 0) == 0);
    CHECK(write(p[1], "a", 1) == 1 && one(ep, p[0], 0) == EPOLLIN && one(ep, p[0], 0) == 0);
    CHECK(write(p[1], "b", 1) == 1 && poll(&(struct pollfd){ep, POLLIN, 0}, 1, 0) == 1 && one(ep, p[0], 0) == EPOLLIN && one(ep, p[0], 0) == 0);
    CHECK(read(p[0], buf, 1) == 1 && one(ep, p[0], 0) == 0); /* one is left: no news */
    CHECK(read(p[0], buf, 9) == 1 && write(p[1], "c", 1) == 1 && one(ep, p[0], 0) == EPOLLIN); /* emptied and filled between two looks */
    CHECK(!ctl(ep, EPOLL_CTL_MOD, p[0], EPOLLIN | EPOLLET) && one(ep, p[0], 0) == EPOLLIN && one(ep, p[0], 0) == 0); /* asked anew */

    /* the writing end, edge: room again after there was none */
    CHECK(!ctl(ep, EPOLL_CTL_ADD, q[1], EPOLLOUT | EPOLLET) && one(ep, q[1], 0) == EPOLLOUT && one(ep, q[1], 0) == 0);
    long total = 0, r;
    while ((r = write(q[1], buf, sizeof buf)) > 0) total += r;
    CHECK(errno == EAGAIN && total >= 65536 && one(ep, q[1], 0) == 0);
    while (total && (r = read(q[0], buf, sizeof buf)) > 0) total -= r;
    CHECK(!total && one(ep, q[1], 0) == EPOLLOUT && one(ep, q[1], 0) == 0);

    /* one-shot: once, until asked again */
    CHECK(!ctl(ep, EPOLL_CTL_MOD, p[0], EPOLLIN | EPOLLONESHOT) && one(ep, p[0], 0) == EPOLLIN && one(ep, p[0], 0) == 0);
    CHECK(write(p[1], "d", 1) == 1 && one(ep, p[0], 0) == 0 && !ctl(ep, EPOLL_CTL_MOD, p[0], EPOLLIN) && one(ep, p[0], 0) == EPOLLIN);

    /* taken off by name, by closing the last number for it, and not by closing one of two */
    CHECK(!ctl(ep, EPOLL_CTL_DEL, p[0], 0) && one(ep, p[0], 0) == 0 && !ctl(ep, EPOLL_CTL_ADD, p[0], EPOLLIN));
    int twin = dup(p[0]), was = p[0];
    CHECK(twin >= 0 && !close(p[0]) && one(ep, was, 0) == EPOLLIN && !close(twin) && one(ep, was, 0) == 0);
    CHECK(!close(p[1]));

    /* the other end goes: said whether asked for or not */
    CHECK(!ctl(ep, EPOLL_CTL_DEL, q[1], 0) && !ctl(ep, EPOLL_CTL_ADD, q[0], 0) && one(ep, q[0], 0) == 0 && !close(q[1]) && one(ep, q[0], -1) == EPOLLHUP);
    CHECK(!close(q[0]) && one(ep, 0, 0) == 0);

    /* refused */
    CHECK(!pipe(p));
    int file = open("/etc/hostname", O_RDONLY);
    CHECK(ctl(ep, EPOLL_CTL_ADD, file, EPOLLIN) == -1 && errno == EPERM && !close(file));
    CHECK(ctl(ep, EPOLL_CTL_ADD, 99, EPOLLIN) == -1 && errno == EBADF && ctl(ep, EPOLL_CTL_ADD, ep, EPOLLIN) == -1 && errno == EINVAL);
    CHECK(ctl(p[0], EPOLL_CTL_ADD, p[1], EPOLLIN) == -1 && errno == EINVAL && ctl(ep, EPOLL_CTL_MOD, p[0], EPOLLIN) == -1 && errno == ENOENT);
    CHECK(ctl(ep, EPOLL_CTL_DEL, p[0], 0) == -1 && errno == ENOENT && !ctl(ep, EPOLL_CTL_ADD, p[0], EPOLLIN));
    CHECK(ctl(ep, EPOLL_CTL_ADD, p[0], EPOLLIN) == -1 && errno == EEXIST && epoll_wait(ep, ev, 0, 0) == -1 && errno == EINVAL);
    CHECK(epoll_wait(p[0], ev, 1, 0) == -1 && errno == EINVAL && epoll_wait(99, ev, 1, 0) == -1 && errno == EBADF);
    CHECK(!close(ep) && !close(p[0]) && !close(p[1]));
}

static void counters(void)
{
    uint64_t v = 0;
    int ep = epoll_create1(0), c = eventfd(3, EFD_NONBLOCK), s = eventfd(0, EFD_SEMAPHORE | EFD_NONBLOCK | EFD_CLOEXEC);
    CHECK(ep >= 0 && read(c, &v, 8) == 8 && v == 3 && read(c, &v, 8) == -1 && errno == EAGAIN && read(c, &v, 7) == -1 && errno == EINVAL);
    CHECK(write(s, &(uint64_t){2}, 8) == 8 && read(s, &v, 8) == 8 && v == 1 && read(s, &v, 8) == 8 && v == 1 && read(s, &v, 8) == -1);
    CHECK(write(c, &(uint64_t){~0ull}, 8) == -1 && errno == EINVAL && write(c, &(uint64_t){~0ull - 1}, 8) == 8 && write(c, &(uint64_t){1}, 8) == -1 && errno == EAGAIN);
    CHECK(poll(&(struct pollfd){c, POLLIN | POLLOUT, 0}, 1, 0) == 1 && read(c, &v, 8) == 8 && v == ~0ull - 1);

    /* waiting: for a time, for another thread, and for a signal let in only meanwhile */
    CHECK(!ctl(ep, EPOLL_CTL_ADD, c, EPOLLIN | EPOLLET));
    double t = now();
    CHECK(one(ep, c, 20) == 0 && now() - t >= 0.0199 && now() - t < 5);
    pthread_t th;
    void *ok;
    t = now();
    CHECK(!pthread_create(&th, NULL, later, &c) && one(ep, c, -1) == EPOLLIN && now() - t >= 0.025 && !pthread_join(th, &ok) && ok && read(c, &v, 8) == 8 && v == 5);
    sigset_t usr1, before, none;
    sigemptyset(&usr1), sigaddset(&usr1, SIGUSR1), sigemptyset(&none);
    CHECK(!sigprocmask(SIG_BLOCK, &usr1, &before) && signal(SIGUSR1, ring) != SIG_ERR && !raise(SIGUSR1) && !rang);
    CHECK(epoll_pwait(ep, ev, 1, -1, &none) == -1 && errno == EINTR && rang == 1 && !sigprocmask(SIG_SETMASK, &before, NULL));

    /* everything gets its turn when more is ready than is asked for */
    int fd[10], seen[10] = {0};
    for (int i = 0; i < 10; i++) CHECK((fd[i] = eventfd(1, 0)) >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, fd[i], &(struct epoll_event){EPOLLIN, {.u32 = (uint32_t)i}}));
    for (int i = 0; i < 5; i++) {
        CHECK(epoll_wait(ep, ev, 2, 0) == 2);
        seen[ev[0].data.u32 % 10]++, seen[ev[1].data.u32 % 10]++;
    }
    for (int i = 0; i < 10; i++) CHECK(seen[i] == 1 && !close(fd[i]));
    CHECK(epoll_wait(ep, ev, 64, 0) == 0 && !close(c) && !close(s) && !close(ep));
}

/* One process serves NCONN connections with an epoll, edge-triggered, and echoes what they say; its child is all the clients. */
static void server(void)
{
    enum { NCONN = 24, EACH = 100000 };
    static char buf[NCONN][8192];
    static int len[NCONN], off[NCONN], fd[NCONN];
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t al = sizeof a;
    int l = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0), ep = epoll_create1(0), n = 0, open = 0, st;
    long echoed = 0;
    CHECK(l >= 0 && !bind(l, (struct sockaddr *)&a, sizeof a) && !listen(l, NCONN) && !getsockname(l, (struct sockaddr *)&a, &al));
    CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, l, &(struct epoll_event){EPOLLIN | EPOLLET, {.u32 = NCONN}}));
    pid_t pid = fork();
    if (!pid) { /* the clients: each sends its own bytes in uneven pieces and reads as many back */
        static char out[EACH], in[4096];
        static int sent[NCONN], got[NCONN];
        struct pollfd p[NCONN];
        int left = NCONN, bad = 0;
        for (int i = 0; i < EACH; i++) out[i] = (char)(i * 7 + i / 251);
        for (int i = 0; i < NCONN; i++) {
            p[i] = (struct pollfd){socket(AF_INET, SOCK_STREAM, 0), POLLIN | POLLOUT, 0};
            if (connect(p[i].fd, (struct sockaddr *)&a, sizeof a) || fcntl(p[i].fd, F_SETFL, O_NONBLOCK)) _exit(1);
        }
        while (left && poll(p, NCONN, 60000) > 0)
            for (int i = 0; i < NCONN; i++) {
                ssize_t r;
                if (p[i].revents & POLLOUT) {
                    if ((r = write(p[i].fd, out + sent[i], (size_t)(EACH - sent[i] < 1000 + i * 333 ? EACH - sent[i] : 1000 + i * 333))) > 0) sent[i] += (int)r;
                    if (sent[i] == EACH) p[i].events = POLLIN, shutdown(p[i].fd, SHUT_WR);
                }
                if (!(p[i].revents & (POLLIN | POLLHUP))) continue;
                while ((r = read(p[i].fd, in, sizeof in)) > 0) bad |= got[i] + r > EACH || memcmp(in, out + got[i], (size_t)r), got[i] += (int)r;
                if (!r) bad |= got[i] != EACH, close(p[i].fd), p[i].fd = -1, left--;
            }
        _exit(left || bad ? 2 : 0);
    }
    while (n < NCONN || open) {
        int k = epoll_wait(ep, ev, 5, 60000);
        CHECK(k > 0);
        if (k <= 0) break;
        for (int e = 0; e < k; e++) {
            uint32_t i = ev[e].data.u32;
            if (i == NCONN) {
                int c;
                while (n < NCONN && (c = accept4(l, NULL, NULL, SOCK_NONBLOCK)) >= 0) {
                    CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, c, &(struct epoll_event){EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET, {.u32 = (uint32_t)n}}));
                    fd[n++] = c, open++;
                }
                continue;
            }
            for (;;) { /* until there is nothing to read, or no room to write: then an edge is owed to us */
                ssize_t r;
                if (off[i] < len[i]) {
                    if ((r = write(fd[i], buf[i] + off[i], (size_t)(len[i] - off[i]))) <= 0) break;
                    off[i] += (int)r, echoed += r;
                    continue;
                }
                if ((r = read(fd[i], buf[i], sizeof buf[i])) < 0) break;
                if (!r) {
                    close(fd[i]), open--;
                    break;
                }
                off[i] = 0, len[i] = (int)r;
            }
        }
    }
    CHECK(echoed == (long)NCONN * EACH && waitpid(pid, &st, 0) == pid && st == 0 && epoll_wait(ep, ev, 5, 0) == 0 && !close(ep) && !close(l));
}

int main(void)
{
    alarm(100);
    pipes(), counters(), server();
    if (!failed) printf("events: ok\n");
    return failed ? 1 : 0;
}
