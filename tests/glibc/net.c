/* Sockets, as a C program uses them. With an argument: over the loopback address, both ends here, which needs no
   network card: datagrams there and back, a stream of three megabytes checked byte by byte, many small exchanges, a
   connection made without waiting, a reader that takes its time, and the refusals (nobody listening, a port taken, a
   datagram too long), and many threads that make, share and drop connections at once; "bad" says that the line loses things,
   and asks for fewer of the exchanges that wait for it; "six": all of it over IPv6; "throng N": only the threads, for N rounds each. With none
   (as init, under microemu's tests/net.sh): the same kinds of thing with the machine at the other end of the cable. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "six.h"
#ifndef POLLRDHUP
#define POLLRDHUP 0x2000 /* (not in every libc) */
#endif

#define CHECK(x) \
    do { \
        if (!(x)) { \
            printf("net: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno); \
            exit(1); \
        } \
    } while (0)
#define BIG (3 << 20)
static unsigned char pattern(size_t i) { return (unsigned char)(i * 31 + (i >> 9) + 7); }
static int family = AF_INET;
typedef union { /* (the port is at the same place in both) */
    struct sockaddr_in four;
    struct sockaddr_in6 six;
} Addr;
#define SIZE  (socklen_t)(family == AF_INET ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6))
#define LOCAL (family == AF_INET ? "127.0.0.1" : "::1")
static Addr at(const char *ip, int port)
{
    Addr a = {.six = {.sin6_port = htons((uint16_t)port)}};
    if (family == AF_INET) a.four.sin_family = AF_INET, inet_pton(AF_INET, ip, &a.four.sin_addr);
    else a.six.sin6_family = AF_INET6, inet_pton(AF_INET6, ip, &a.six.sin6_addr);
    return a;
}
static bool local(const Addr *a)
{
    return family == AF_INET ? a->four.sin_family == AF_INET && a->four.sin_addr.s_addr == htonl(INADDR_LOOPBACK) : a->six.sin6_family == AF_INET6 && IN6_IS_ADDR_LOOPBACK(&a->six.sin6_addr) && !a->six.sin6_scope_id;
}
static int port_of(int fd)
{
    Addr a;
    socklen_t l = sizeof a;
    CHECK(!getsockname(fd, (struct sockaddr *)&a, &l) && l == SIZE);
    return ntohs(a.six.sin6_port);
}
static void write_all(int fd, const void *p, size_t n)
{
    for (size_t done = 0; done < n;) {
        ssize_t w = write(fd, (const char *)p + done, n - done);
        CHECK(w > 0);
        done += (size_t)w;
    }
}
static size_t read_all(int fd, void *p, size_t n) /* until that much or the end */
{
    size_t done = 0;
    for (ssize_t r; done < n && (r = read(fd, (char *)p + done, n - done)) != 0; done += (size_t)r) CHECK(r > 0);
    return done;
}
static void send_pattern(int fd, size_t total)
{
    static unsigned char buf[65536];
    for (size_t done = 0; done < total;) {
        size_t n = total - done < sizeof buf ? total - done : sizeof buf - (done % 7919 % 4096); /* in pieces of uneven sizes */
        for (size_t i = 0; i < n; i++) buf[i] = pattern(done + i);
        write_all(fd, buf, n);
        done += n;
    }
}

static void datagrams(void)
{
    Addr a = at(LOCAL, 0), from;
    socklen_t l = sizeof from;
    static char buf[70000]; /* more than any datagram holds */
    int s1 = socket(family, SOCK_DGRAM, 0), s2 = socket(family, SOCK_DGRAM, 0);
    CHECK(s1 >= 0 && s2 >= 0 && !bind(s1, (struct sockaddr *)&a, SIZE));
    a.six.sin6_port = htons((uint16_t)port_of(s1));
    CHECK(recv(s1, buf, sizeof buf, MSG_DONTWAIT) < 0 && errno == EAGAIN);
    CHECK(poll(&(struct pollfd){s1, POLLIN, 0}, 1, 0) == 0);
    CHECK(sendto(s2, "marco", 5, 0, (struct sockaddr *)&a, SIZE) == 5);
    CHECK(poll(&(struct pollfd){s1, POLLIN, 0}, 1, 2000) == 1);
    CHECK(recvfrom(s1, buf, sizeof buf, 0, (struct sockaddr *)&from, &l) == 5 && !memcmp(buf, "marco", 5));
    CHECK(l == SIZE && local(&from) && ntohs(from.six.sin6_port) == port_of(s2));
    CHECK(!connect(s2, (struct sockaddr *)&a, SIZE));
    CHECK(sendto(s1, "polo!", 5, 0, (struct sockaddr *)&from, l) == 5);
    CHECK(read(s2, buf, sizeof buf) == 5 && !memcmp(buf, "polo!", 5));
    for (int i = 0; i < 100; i++) CHECK(write(s2, &i, sizeof i) == sizeof i); /* a hundred, read in the order sent */
    for (int i = 0, v; i < 100; i++) CHECK(read(s1, &v, sizeof v) == sizeof v && v == i);
    CHECK(sendto(s2, buf, sizeof buf, 0, (struct sockaddr *)&a, SIZE) < 0 && errno == EMSGSIZE);
    CHECK(!close(s1) && !close(s2));
}
/* what a datagram brings besides: when it came, to where, and what its head says; and what one of ours is to say there */
static void words(void)
{
    const int six = family == AF_INET6, level = six ? 41 : 0, on = 1;
    Addr a = at(LOCAL, 0);
    char data[8], box[256];
    int s = socket(family, SOCK_DGRAM, 0), c = socket(family, SOCK_DGRAM, 0), v, hops = 0, kind = 0, when = 0;
    CHECK(!bind(s, (struct sockaddr *)&a, SIZE));
    a.six.sin6_port = htons((uint16_t)port_of(s));
    CHECK(!setsockopt(s, level, six ? 51 : 12, &on, 4) && !setsockopt(s, level, six ? 66 : 13, &on, 4) && !setsockopt(s, SOL_SOCKET, 35, &on, 4));
    struct iovec io = {data, 3};
    struct msghdr m = {.msg_name = &a, .msg_namelen = SIZE, .msg_iov = &io, .msg_iovlen = 1, .msg_control = box};
    struct { size_t len; int level, type, v, pad; } say[2] = {{20, level, six ? 52 : 2, 33, 0}, {20, level, six ? 67 : 1, 0x28, 0}};
    memcpy(box, say, sizeof say), m.msg_controllen = sizeof say;
    CHECK(sendmsg(c, &m, 0) == 3);
    m.msg_controllen = sizeof box, m.msg_name = NULL, m.msg_namelen = 0;
    CHECK(recvmsg(s, &m, 0) == 3 && !(m.msg_flags & 8));
    for (size_t p = 0; p + 16 <= m.msg_controllen;) {
        size_t len;
        int is[2];
        memcpy(&len, box + p, 8), memcpy(is, box + p + 8, 8), v = 0, memcpy(&v, box + p + 16, len - 16 < 4 ? len - 16 : 4);
        if (is[0] == level && is[1] == (six ? 52 : 2)) hops = v;
        if (is[0] == level && is[1] == (six ? 67 : 1)) kind = v;
        if (is[0] == SOL_SOCKET && is[1] == 35) when = len == 32 && v;
        p += (len + 7) & ~7ul;
    }
    CHECK(hops == 33 && kind == 0x28 && when);
    v = 0x14;
    CHECK(!setsockopt(c, level, six ? 67 : 1, &v, 4) && sendto(c, "x", 1, 0, (struct sockaddr *)&a, SIZE) == 1);
    m.msg_controllen = 40; /* room for the time and not for more */
    CHECK(recvmsg(s, &m, 0) == 1 && m.msg_flags & 8 && m.msg_controllen >= 32 && m.msg_controllen <= 40);
    CHECK(!close(s) && !close(c));
}
/* options that change how a connection goes, and that are said again as they were set */
static long since(const struct timespec *from)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (t.tv_sec - from->tv_sec) * 1000 + (t.tv_nsec - from->tv_nsec) / 1000000;
}
static void options(void)
{
    Addr a = at(LOCAL, 0), peer;
    socklen_t l = sizeof(int), ll = SIZE;
    int ls = socket(family, SOCK_STREAM, 0), c = socket(family, SOCK_STREAM, 0), d = socket(family, SOCK_DGRAM, 0), s, on = 1, v = 0, small = 5000, len[2] = {1, 0};
    static char big[400000];
    struct timeval wait = {0, 100000}, was = {0};
    struct timespec from;
    CHECK(!setsockopt(ls, SOL_SOCKET, SO_RCVBUF, &small, 4) && !setsockopt(ls, SOL_SOCKET, SO_KEEPALIVE, &on, 4));
    CHECK(!bind(ls, (struct sockaddr *)&a, SIZE) && !listen(ls, 8) && !bind(d, (struct sockaddr *)&a, SIZE));
    a.six.sin6_port = htons((uint16_t)port_of(ls));
    CHECK(!getsockopt(c, 6, 1, &v, &l) && !v && !setsockopt(c, 6, 1, &on, 4) && !getsockopt(c, 6, 1, &v, &l) && v); /* NODELAY */
    CHECK(!setsockopt(c, SOL_SOCKET, SO_SNDBUF, &small, 4) && !getsockopt(c, SOL_SOCKET, SO_SNDBUF, &v, &l) && v == 10000);
    CHECK(!connect(c, (struct sockaddr *)&a, SIZE) && (s = accept(ls, NULL, NULL)) >= 0);
    CHECK(!getsockopt(s, SOL_SOCKET, SO_KEEPALIVE, &v, &l) && v && !getsockopt(ls, SOL_SOCKET, SO_ACCEPTCONN, &v, &l) && v);
    int idle = 1, many = 2;
    CHECK(!setsockopt(s, 6, 4, &idle, 4) && !setsockopt(s, 6, 5, &idle, 4) && !setsockopt(s, 6, 6, &many, 4)); /* asked for every second: it is there, so nothing comes of that */
    /* neither side waits for longer than it was told to */
    CHECK(!setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof wait) && !setsockopt(d, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof wait) && !setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &wait, sizeof wait));
    l = sizeof was;
    CHECK(!getsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &was, &l) && l == sizeof was && !was.tv_sec && was.tv_usec >= 90000 && was.tv_usec <= 110000);
    clock_gettime(CLOCK_MONOTONIC, &from), v = 0;
    CHECK(read(s, big, 9) < 0 && errno == EAGAIN && since(&from) >= 90 && since(&from) < 3000);
    clock_gettime(CLOCK_MONOTONIC, &from);
    CHECK(recv(d, big, 9, 0) < 0 && errno == EAGAIN && since(&from) >= 90 && since(&from) < 3000);
    long put = write(c, big, sizeof big), more = put; /* the buffers are small: it does not all go */
    CHECK(put > 0 && put < (long)sizeof big);
    for (int tries = 0; tries < 50 && (put = write(c, big, sizeof big)) > 0; tries++) more += put; /* (what the line lost may arrive only now, and then there is room for more) */
    CHECK(put < 0 && errno == EAGAIN);
    wait.tv_usec = 0;
    CHECK(!setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof wait)); /* for as long as it takes: the line may lose some */
    for (long n; more > 0 && (n = read(s, big, sizeof big)) > 0;) more -= n;
    CHECK(!more);
    usleep(2200000);
    CHECK(write(c, "still", 5) == 5 && read(s, big, 9) == 5);
    /* an end without a farewell */
    CHECK(!setsockopt(c, SOL_SOCKET, SO_LINGER, len, 8) && !close(c));
    CHECK(poll(&(struct pollfd){s, POLLIN, 0}, 1, 10000) == 1 && read(s, big, 9) < 0 && errno == ECONNRESET);
    CHECK(getpeername(s, (struct sockaddr *)&peer, &ll) < 0 && errno == ENOTCONN);
    CHECK(!close(s) && !close(ls) && !close(d));
}
static void *waits(void *arg) /* for what never comes, until its socket is shut */
{
    char c;
    int fd = *(int *)arg;
    long r = recv(fd, &c, 1, 0);
    if (r < 0 && errno == ENOTCONN) r = accept(fd, NULL, NULL) < 0 && errno == EINVAL ? 77 : -2;
    return (void *)r;
}
static void shutting(void)
{
    Addr a = at(LOCAL, 0);
    char b[8];
    void *r[3];
    pthread_t t[3];
    int ls = socket(family, SOCK_STREAM, 0), c = socket(family, SOCK_STREAM, 0), d = socket(family, SOCK_DGRAM, 0), s;
    CHECK(!bind(ls, (struct sockaddr *)&a, SIZE) && !listen(ls, 8) && !bind(d, (struct sockaddr *)&a, SIZE));
    a.six.sin6_port = htons((uint16_t)port_of(ls));
    CHECK(!connect(c, (struct sockaddr *)&a, SIZE) && (s = accept(ls, NULL, NULL)) >= 0);
    int fds[3] = {c, ls, d}, left = 9;
    CHECK(write(s, "seven..", 7) == 7 && poll(&(struct pollfd){c, POLLIN, 0}, 1, 20000) == 1 && !ioctl(c, 0x541b, &left) && left == 7 && read(c, b, 8) == 7); /* FIONREAD (on a bad line it may have to go twice) */
    CHECK(!ioctl(c, 0x541b, &left) && !left && !ioctl(c, 0x5411, &left) && !left);                                                                          /* TIOCOUTQ */
    for (int i = 0; i < 3; i++) CHECK(!pthread_create(&t[i], NULL, waits, &fds[i]));
    usleep(50000);
    CHECK(!poll(&(struct pollfd){c, POLLIN | POLLRDHUP, 0}, 1, 0));
    CHECK(!shutdown(c, SHUT_RD) && !shutdown(ls, SHUT_WR) && !shutdown(ls, SHUT_RDWR) && shutdown(d, SHUT_RD) < 0 && errno == ENOTCONN);
    for (int i = 0; i < 3; i++) CHECK(!pthread_join(t[i], &r[i]));
    CHECK(!r[0] && r[1] == (void *)77 && !r[2]);
    struct pollfd p = {c, POLLIN | POLLRDHUP, 0};
    CHECK(poll(&p, 1, 0) == 1 && p.revents == (POLLIN | POLLRDHUP) && write(c, "abc", 3) == 3 && read(s, b, 8) == 3);
    int again = socket(family, SOCK_STREAM, 0); /* nobody is there, until it listens again */
    CHECK(connect(again, (struct sockaddr *)&a, SIZE) < 0 && errno == ECONNREFUSED && !close(again));
    CHECK(!listen(ls, 8) && (a.six.sin6_port = htons((uint16_t)port_of(ls))) && (again = socket(family, SOCK_STREAM, 0)) >= 0 && !connect(again, (struct sockaddr *)&a, SIZE));
    CHECK(!close(ls) && !close(c) && !close(s) && !close(d) && !close(again));
}
static void stream(unsigned exchanges)
{
    Addr a = at(LOCAL, 0), peer;
    socklen_t l = sizeof peer;
    int ls = socket(family, SOCK_STREAM, 0), one = 1, status;
    CHECK(ls >= 0 && !setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one));
    CHECK(!bind(ls, (struct sockaddr *)&a, SIZE) && !listen(ls, 8));
    a.six.sin6_port = htons((uint16_t)port_of(ls));
    int again = socket(family, SOCK_STREAM, 0); /* the port is taken */
    CHECK(bind(again, (struct sockaddr *)&a, SIZE) < 0 && errno == EADDRINUSE && !close(again));
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) { /* the client: everything out, then the sum the server made of it back */
        unsigned long sum = 0, theirs = 0;
        int c = socket(family, SOCK_STREAM, 0);
        CHECK(c >= 0 && !connect(c, (struct sockaddr *)&a, SIZE));
        send_pattern(c, BIG);
        CHECK(!shutdown(c, SHUT_WR));
        for (size_t i = 0; i < BIG; i++) sum += pattern(i) * (i % 251 + 1);
        CHECK(read_all(c, &theirs, sizeof theirs + 1) == sizeof theirs && theirs == sum);
        _exit(close(c) ? 1 : 0);
    }
    int c = accept(ls, (struct sockaddr *)&peer, &l);
    CHECK(c >= 0 && l == SIZE && local(&peer) && peer.six.sin6_port);
    CHECK(!getpeername(c, (struct sockaddr *)&peer, &l) && port_of(c) == ntohs(a.six.sin6_port));
    static unsigned char buf[100000];
    unsigned long sum = 0;
    size_t total = 0;
    for (size_t n; (n = read_all(c, buf, sizeof buf - total % 977)) != 0; total += n)
        for (size_t i = 0; i < n; i++) {
            CHECK(buf[i] == pattern(total + i));
            sum += buf[i] * ((total + i) % 251 + 1);
        }
    CHECK(total == BIG);
    write_all(c, &sum, sizeof sum);
    CHECK(!close(c));
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));

    /* a connection made without waiting, then many questions and answers of a few bytes */
    int n = socket(family, SOCK_STREAM | SOCK_NONBLOCK, 0), err = -1;
    socklen_t el = sizeof err;
    CHECK(n >= 0 && connect(n, (struct sockaddr *)&a, SIZE) < 0 && errno == EINPROGRESS);
    /* (on a bad line all of a handshake's first tries can be lost: the next are after 1, 3, 7 and 15 seconds) */
    CHECK(poll(&(struct pollfd){n, POLLOUT, 0}, 1, 20000) == 1);
    CHECK(!getsockopt(n, SOL_SOCKET, SO_ERROR, &err, &el) && !err);
    CHECK(poll(&(struct pollfd){ls, POLLIN, 0}, 1, 20000) == 1 && (c = accept(ls, NULL, NULL)) >= 0);
    CHECK(read(n, buf, 1) < 0 && errno == EAGAIN);
    CHECK(!fcntl(n, F_SETFL, fcntl(n, F_GETFL) & ~O_NONBLOCK));
    for (unsigned i = 0, v; i < exchanges; i++) {
        CHECK(send(n, &i, sizeof i, 0) == sizeof i && recv(c, &v, sizeof v, MSG_WAITALL) == sizeof v && v == i);
        v = ~i;
        CHECK(send(c, &v, sizeof v, MSG_NOSIGNAL) == sizeof v && recv(n, &v, sizeof v, MSG_WAITALL) == sizeof v && v == ~i);
    }
    /* a reader that takes its time: all there is room for is written, the window closes, and after a while it all comes */
    size_t put = 0;
    CHECK(!fcntl(n, F_SETFL, O_RDWR | O_NONBLOCK));
    for (int quiet = 0; quiet < 3;) {
        size_t k = sizeof buf - put % 1009;
        for (size_t i = 0; i < k; i++) buf[i] = pattern(put + i);
        ssize_t w = write(n, buf, k);
        CHECK(w > 0 || errno == EAGAIN);
        if (w > 0) put += (size_t)w, quiet = 0;
        else quiet++, usleep(300000);
    }
    CHECK(put > 100000 && !fcntl(n, F_SETFL, O_RDWR) && !shutdown(n, SHUT_WR));
    total = 0;
    for (size_t k; (k = read_all(c, buf, sizeof buf)) != 0; total += k)
        for (size_t i = 0; i < k; i++) CHECK(buf[i] == pattern(total + i));
    CHECK(total == put);
    CHECK(!close(c));
    CHECK(read(n, buf, sizeof buf) == 0); /* the other end is gone: the end, and no error */
    CHECK(!close(n) && !close(ls));

    int r = socket(family, SOCK_STREAM, 0); /* nobody listens there any more */
    CHECK(r >= 0 && connect(r, (struct sockaddr *)&a, SIZE) < 0 && errno == ECONNREFUSED && !close(r));
}
static void nothing(int sig) { (void)sig; }
/* Looking at what has come, which leaves it there: a stream's, in one piece and in several, all of what was asked for; and a datagram's. */
static void look(void)
{
    int ls = socket(family, SOCK_STREAM, 0), s = socket(family, SOCK_STREAM, 0), c, d = socket(family, SOCK_DGRAM, 0);
    char b[64] = "", b2[8] = "";
    CHECK(ls >= 0 && s >= 0 && d >= 0 && !listen(ls, 1));
    Addr a = at(LOCAL, port_of(ls)), from = {0};
    CHECK(!connect(s, (struct sockaddr *)&a, SIZE) && (c = accept(ls, NULL, NULL)) >= 0 && !close(ls));
    CHECK(recv(c, b, 9, MSG_PEEK | MSG_DONTWAIT) < 0 && errno == EAGAIN);
    write_all(s, "abcdef", 6);
    CHECK(recv(c, b, 3, MSG_PEEK) == 3 && !memcmp(b, "abc", 3)); /* (it waits for something to come) */
    while (recv(c, b, 9, MSG_PEEK) < 6) usleep(1000);
    struct iovec v[3] = {{b, 2}, {b2, 3}, {b + 2, 50}};
    struct msghdr m = {.msg_iov = v, .msg_iovlen = 3};
    CHECK(recvmsg(c, &m, MSG_PEEK) == 6 && !memcmp(b, "abf", 3) && !memcmp(b2, "cde", 3));
    CHECK(recv(c, b, 9, MSG_PEEK | MSG_WAITALL | MSG_DONTWAIT) == 6);
    struct sigaction sa = {.sa_handler = nothing, .sa_flags = SA_RESTART}; /* a signal ends the wait for the rest: what is there is shown */
    CHECK(!sigaction(SIGUSR1, &sa, NULL));
    pid_t pid = fork();
    if (!pid) {
        for (;;) usleep(50000), kill(getppid(), SIGUSR1); /* (again and again: the first may come before the wait) */
    }
    CHECK(recv(c, b, 9, MSG_PEEK | MSG_WAITALL) == 6 && !kill(pid, SIGKILL) && waitpid(pid, NULL, 0) == pid);
    pid = fork();
    if (!pid) {
        usleep(50000), write_all(s, "gh", 2), usleep(50000), write_all(s, "ij", 2);
        _exit(0);
    }
    CHECK(recv(c, b, 10, MSG_PEEK | MSG_WAITALL) == 10 && !memcmp(b, "abcdefghij", 10));
    CHECK(read(c, b, 4) == 4 && !memcmp(b, "abcd", 4) && recv(c, b, 20, MSG_PEEK) == 6 && !memcmp(b, "efghij", 6));
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && !status && !close(s));
    CHECK(recv(c, b, 20, MSG_PEEK | MSG_WAITALL) == 6 && recv(c, b, 20, 0) == 6 && !memcmp(b, "efghij", 6)); /* (the end has come, there will be no more) */
    CHECK(recv(c, b, 20, MSG_PEEK) == 0 && recv(c, b, 20, 0) == 0 && !close(c));

    a = at(LOCAL, 0);
    CHECK(!bind(d, (struct sockaddr *)&a, SIZE));
    a.six.sin6_port = htons((uint16_t)port_of(d));
    CHECK(sendto(d, "marco", 5, 0, (struct sockaddr *)&a, SIZE) == 5 && sendto(d, "polo", 4, 0, (struct sockaddr *)&a, SIZE) == 4);
    socklen_t l = sizeof from;
    CHECK(recvfrom(d, b, 3, MSG_PEEK, (struct sockaddr *)&from, &l) == 3 && !memcmp(b, "mar", 3) && from.six.sin6_port == a.six.sin6_port);
    CHECK(recv(d, NULL, 0, MSG_PEEK | MSG_TRUNC) == 5);
    m.msg_iovlen = 1;
    CHECK(recvmsg(d, &m, MSG_PEEK) == 2 && (m.msg_flags & MSG_TRUNC) && recvmsg(d, &m, MSG_PEEK | MSG_TRUNC) == 5);
    v[0].iov_len = 5;
    CHECK(recvmsg(d, &m, MSG_PEEK) == 5 && !m.msg_flags && !memcmp(b, "marco", 5));
    CHECK(recv(d, b, 64, 0) == 5 && !memcmp(b, "marco", 5) && recv(d, b, 2, MSG_TRUNC) == 4);
    CHECK(recv(d, b, 64, MSG_PEEK | MSG_DONTWAIT) < 0 && errno == EAGAIN && !close(d));
}
/* recv and recvmsg that wait for all they asked for, which comes in pieces: until it is there, the end has come, or they were not to wait. */
static void whole(void)
{
    int ls = socket(family, SOCK_STREAM, 0), s = socket(family, SOCK_STREAM, 0), c;
    unsigned char buf[3000];
    CHECK(ls >= 0 && s >= 0 && !listen(ls, 1));
    Addr a = at(LOCAL, port_of(ls));
    CHECK(!connect(s, (struct sockaddr *)&a, SIZE) && (c = accept(ls, NULL, NULL)) >= 0 && !close(ls));
    write_all(s, "abc", 3);
    while (recv(c, buf, 3, MSG_PEEK) < 3) usleep(1000);
    CHECK(recv(c, buf, 9, MSG_WAITALL | MSG_DONTWAIT) == 3 && recv(c, buf, 9, MSG_WAITALL | MSG_DONTWAIT) < 0 && errno == EAGAIN);
    pid_t pid = fork();
    if (!pid) {
        unsigned char out[1000];
        for (int i = 0; i < 8; i++) {
            for (int k = 0; k < 1000; k++) out[k] = pattern((size_t)(i * 1000 + k));
            usleep(30000);
            write_all(s, out, 500), usleep(10000), write_all(s, out + 500, 500);
        }
        exit(0);
    }
    CHECK(!close(s));
    CHECK(recv(c, buf, 100, 0) == 100 && recv(c, buf, 1900, MSG_WAITALL) == 1900 && buf[0] == pattern(100) && buf[1899] == pattern(1999));
    struct iovec v[3] = {{buf, 700}, {buf + 700, 1200}, {buf + 1900, 1100}};
    struct msghdr m = {.msg_iov = v, .msg_iovlen = 3};
    CHECK(recvmsg(c, &m, MSG_WAITALL) == 3000);
    for (size_t i = 0; i < 3000; i++) CHECK(buf[i] == pattern(2000 + i));
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && !status);
    size_t got = 0;
    for (ssize_t n; (n = recv(c, buf, sizeof buf, MSG_WAITALL)) != 0; got += (size_t)n) CHECK(n > 0); /* the last is short: the end */
    CHECK(got == 3000 && !close(c));
}
/* Many threads at once. Callers call servers in every way there is: 's' sends a stream, which the server counts and checks; 'r' sends one
   that the server drops unread; or they hang up at once, or before the call has got anywhere. Meanwhile listeners go away with calls
   waiting, and one connection has two threads that write to it and two that read. */
enum { SERVERS = 3, CALLERS = 6 };
static int doors[SERVERS];
static int throng_rounds;
static void *server(void *arg)
{
    int ls = doors[(long)arg];
    static _Thread_local unsigned char buf[30000];
    for (;;) {
        int c = accept(ls, NULL, NULL);
        CHECK(c >= 0);
        char what = 0;
        if (read(c, &what, 1) == 1 && what == 's') {
            unsigned long got = 0;
            for (ssize_t n; (n = read(c, buf, sizeof buf)) != 0; got += (unsigned long)n) {
                CHECK(n > 0);
                for (ssize_t i = 0; i < n; i++) CHECK(buf[i] == pattern(got + (size_t)i));
            }
            write_all(c, &got, sizeof got);
        }
        CHECK(!close(c));
        if (what == 'q') return NULL;
    }
}
static void *caller(void *arg)
{
    unsigned luck = (unsigned)(long)arg * 7919 + 1;
    static _Thread_local unsigned char buf[150000];
    for (int i = 0; i < throng_rounds; i++) {
        Addr a = at(LOCAL, port_of(doors[rand_r(&luck) % SERVERS]));
        int how = rand_r(&luck) % 6, s = socket(family, SOCK_STREAM | (how == 5 ? SOCK_NONBLOCK : 0), 0);
        CHECK(s >= 0);
        CHECK(!connect(s, (struct sockaddr *)&a, SIZE) || (how == 5 && errno == EINPROGRESS));
        if (how < 3) {
            unsigned long n = (unsigned long)rand_r(&luck) % sizeof buf, got = 0;
            for (size_t k = 0; k < n; k++) buf[k] = pattern(k);
            write_all(s, "s", 1), write_all(s, buf, n);
            CHECK(!shutdown(s, SHUT_WR) && recv(s, &got, sizeof got, MSG_WAITALL) == sizeof got && got == n && read(s, buf, 1) == 0);
        } else if (how == 3) {
            CHECK(write(s, "r", 1) == 1);
            for (int k = 0; k < 5 && write(s, buf, 20000) > 0; k++) {}
            while (poll(&(struct pollfd){s, POLLIN, 0}, 1, 1000) == 1 && read(s, buf, 1000) > 0) {} /* (the reset that ends it can get lost) */
        }
        CHECK(!close(s));
    }
    return NULL;
}
static void *closer(void *arg)
{
    for (int i = 0; i < throng_rounds / 2; i++) {
        int ls = socket(family, SOCK_STREAM, 0), c[4];
        CHECK(ls >= 0 && !listen(ls, 3));
        Addr a = at(LOCAL, port_of(ls));
        for (int k = 0; k < 4; k++) {
            CHECK((c[k] = socket(family, SOCK_STREAM | SOCK_NONBLOCK, 0)) >= 0);
            CHECK(!connect(c[k], (struct sockaddr *)&a, SIZE) || errno == EINPROGRESS || errno == ECONNREFUSED);
        }
        usleep((useconds_t)(i % 3) * 300);
        CHECK(!close(ls));
        for (int k = 0; k < 4; k++) CHECK(!close(c[k]));
    }
    return arg;
}
static int shared[2];
static void *share_write(void *arg)
{
    unsigned char buf[5000];
    memset(buf, (int)(long)arg, sizeof buf);
    for (int i = 0; i < 100; i++) write_all(shared[0], buf, sizeof buf - (size_t)i);
    return NULL;
}
static void *share_read(void *arg)
{
    unsigned char buf[7000];
    unsigned long *sum = arg;
    for (ssize_t n; (n = read(shared[1], buf, sizeof buf)) != 0;) {
        CHECK(n > 0);
        for (ssize_t i = 0; i < n; i++) *sum += buf[i];
    }
    return NULL;
}
static void throng(int rounds)
{
    pthread_t s[SERVERS], c[CALLERS], w[2], r[2], z;
    unsigned long sums[2] = {0}, want = 0;
    throng_rounds = rounds;
    for (long i = 0; i < SERVERS; i++) {
        CHECK((doors[i] = socket(family, SOCK_STREAM, 0)) >= 0 && !listen(doors[i], 32));
        CHECK(!pthread_create(&s[i], NULL, server, (void *)i));
    }
    int ls = socket(family, SOCK_STREAM, 0);
    CHECK(ls >= 0 && !listen(ls, 1) && (shared[0] = socket(family, SOCK_STREAM, 0)) >= 0);
    Addr a = at(LOCAL, port_of(ls));
    CHECK(!connect(shared[0], (struct sockaddr *)&a, SIZE) && (shared[1] = accept(ls, NULL, NULL)) >= 0 && !close(ls));
    for (long i = 0; i < CALLERS; i++) CHECK(!pthread_create(&c[i], NULL, caller, (void *)i));
    CHECK(!pthread_create(&z, NULL, closer, NULL));
    for (long i = 0; i < 2; i++) CHECK(!pthread_create(&w[i], NULL, share_write, (void *)(i + 1)) && !pthread_create(&r[i], NULL, share_read, &sums[i]));
    for (int i = 0; i < 2; i++) pthread_join(w[i], NULL);
    CHECK(!shutdown(shared[0], SHUT_WR));
    for (int i = 0; i < 2; i++) pthread_join(r[i], NULL);
    for (unsigned long i = 0; i < 100; i++) want += 3 * (5000 - i);
    CHECK(sums[0] + sums[1] == want && !close(shared[0]) && !close(shared[1]));
    for (int i = 0; i < CALLERS; i++) pthread_join(c[i], NULL);
    pthread_join(z, NULL);
    for (int i = 0; i < SERVERS; i++) {
        Addr d = at(LOCAL, port_of(doors[i]));
        int q = socket(family, SOCK_STREAM, 0);
        CHECK(q >= 0 && !connect(q, (struct sockaddr *)&d, SIZE) && write(q, "q", 1) == 1);
        pthread_join(s[i], NULL);
        CHECK(!close(q) && !close(doors[i]));
    }
}
/* The machine at the other end (tests/net.py's): it sends a stream back with every byte changed, having lost some
   segments on the way in on purpose and sent some of its own out of turn; and it answers a datagram. */
static void wire(void)
{
    enum { LEN = 300000 };
    Addr t = at("192.0.2.2", 7777), u = at("192.0.2.2", 7778);
    static unsigned char buf[LEN + 1];
    char word[8] = "";
    int c = socket(family, SOCK_STREAM, 0), d = socket(family, SOCK_DGRAM, 0);
    CHECK(c >= 0 && d >= 0 && !connect(c, (struct sockaddr *)&t, SIZE));
    send_pattern(c, LEN);
    CHECK(!shutdown(c, SHUT_WR));
    CHECK(read_all(c, buf, sizeof buf) == LEN);
    for (size_t i = 0; i < LEN; i++) CHECK(buf[i] == (pattern(i) ^ 0x5a));
    CHECK(!close(c));
    CHECK(sendto(d, "marco", 5, 0, (struct sockaddr *)&u, SIZE) == 5);
    CHECK(poll(&(struct pollfd){d, POLLIN, 0}, 1, 5000) == 1 && recv(d, word, sizeof word, 0) == 4 && !memcmp(word, "polo", 4));
    int r = socket(family, SOCK_STREAM, 0); /* a port the other machine refuses */
    t.six.sin6_port = htons(7779);
    CHECK(r >= 0 && connect(r, (struct sockaddr *)&t, SIZE) < 0 && errno == ECONNREFUSED);
    printf("net: wire ok\n");
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    if (argc < 2) {
        wire();
        return 0;
    }
    if (argc > 2) {
        throng(atoi(argv[2]));
        printf("net: throng ok\n");
        return 0;
    }
    if (!strcmp(argv[1], "six")) family = AF_INET6;
    throng(strcmp(argv[1], "bad") ? 8 : 4);
    whole();
    look();
    datagrams();
    words(), options(), shutting();
    stream(strcmp(argv[1], "bad") ? 1000 : 100);
    printf("net: ok\n");
    return 0;
}
