/* TCP against another system's: init for tests/linux.sh, where tests/linux.py on a Linux machine at 192.0.2.2 is the
   other end. In turn: a stream out and back at once with every byte changed; a stream to a reader that waits, and one
   to us while we wait, so that each side's window closes; small questions and answers; and connections that the other
   side makes, many at a time. Each step says how long it took. */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) \
    do { \
        if (!(x)) { \
            printf("peer: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno); \
            exit(1); \
        } \
    } while (0)
enum { BIG = 8 << 20, SLOW = 4 << 20, CALLS = 20, EACH = 100000 };
static unsigned char buf[65536];
static unsigned char pattern(size_t i) { return (unsigned char)(i * 31 + (i >> 9) + 7); }
static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
static int dial(int port)
{
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    inet_pton(AF_INET, "192.0.2.2", &a.sin_addr);
    int s = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(s >= 0 && !connect(s, (struct sockaddr *)&a, sizeof a));
    return s;
}
static void write_all(int fd, const void *p, size_t n)
{
    for (size_t done = 0; done < n;) {
        ssize_t w = write(fd, (const char *)p + done, n - done);
        CHECK(w > 0);
        done += (size_t)w;
    }
}
static void send_pattern(int fd, size_t total)
{
    for (size_t done = 0, n; done < total; done += n) {
        n = total - done < sizeof buf ? total - done : sizeof buf;
        for (size_t i = 0; i < n; i++) buf[i] = pattern(done + i);
        write_all(fd, buf, n);
    }
    CHECK(!shutdown(fd, SHUT_WR));
}
static void expect_pattern(int fd, size_t total, unsigned char change)
{
    size_t done = 0;
    for (ssize_t r; (r = read(fd, buf, sizeof buf)) != 0; done += (size_t)r) {
        CHECK(r > 0);
        for (ssize_t i = 0; i < r; i++) CHECK(buf[i] == (pattern(done + (size_t)i) ^ change));
    }
    CHECK(done == total);
}
static void ended_well(int children)
{
    for (int status; children--;) CHECK(wait(&status) > 0 && WIFEXITED(status) && !WEXITSTATUS(status));
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stdout, NULL, _IOLBF, 0);
    int ls = socket(AF_INET, SOCK_STREAM, 0), one = 1, s; /* first, so that it is there when the other side calls */
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(5000)};
    CHECK(ls >= 0 && !setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) && !bind(ls, (struct sockaddr *)&a, sizeof a) && !listen(ls, 64));

    double t = now();
    s = dial(7001);
    if (!fork()) {
        send_pattern(s, BIG);
        _exit(0);
    }
    expect_pattern(s, BIG, 0x5a);
    ended_well(1);
    CHECK(!close(s));
    printf("peer: both ways at once: %d MiB each in %.2f s\n", BIG >> 20, now() - t);

    t = now();
    s = dial(7002); /* it reads nothing for three seconds, then says how much it got */
    send_pattern(s, SLOW);
    unsigned got = 0;
    CHECK(read(s, &got, sizeof got) == sizeof got && got == SLOW && read(s, &got, 1) == 0 && !close(s));
    printf("peer: to a slow reader: %.2f s\n", now() - t);

    t = now();
    s = dial(7003);
    sleep(3);
    expect_pattern(s, SLOW, 0);
    CHECK(!close(s));
    printf("peer: a slow reader here: %.2f s\n", now() - t);

    t = now();
    s = dial(7001);
    for (unsigned i = 0; i < 300; i++) {
        unsigned v = 0;
        write_all(s, &i, sizeof i);
        CHECK(recv(s, &v, sizeof v, MSG_WAITALL) == sizeof v && v == (i ^ 0x5a5a5a5a));
    }
    CHECK(!close(s));
    printf("peer: 300 questions and answers: %.2f s\n", now() - t);

    t = now();
    s = dial(7004); /* now it calls us */
    for (int i = 0; i < CALLS; i++) {
        int c = accept(ls, NULL, NULL);
        CHECK(c >= 0);
        if (!fork()) {
            ssize_t r;
            size_t n = 0;
            for (; (r = read(c, buf, sizeof buf)) > 0; n += (size_t)r) write_all(c, buf, (size_t)r);
            CHECK(!r && n == EACH);
            _exit(close(c) ? 1 : 0);
        }
        CHECK(!close(c));
    }
    ended_well(CALLS);
    got = 0;
    CHECK(read(s, &got, sizeof got) == sizeof got && got == CALLS && !close(s));
    printf("peer: %d calls answered: %.2f s\n", CALLS, now() - t);
    printf("peer: ok\n");
    return 0;
}
