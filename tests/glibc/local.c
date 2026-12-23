/* Sockets within the machine (AF_UNIX), both ends in this program or in its children: streams and packets, names in the tree, open files that go along,
   timeouts, ends that go away in every way, and many connections at once. All of it holds on Linux too. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include "lacks.h"

#define CHECK(x) ((x) ? (void)0 : (printf("local: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno), exit(1)))
#define FAILS(x, e) CHECK((errno = 0, (long)(x) == -1 && errno == (e)))
#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 02000000
#endif
struct cred { int pid, uid, gid; };

static unsigned char pattern(size_t i) { return (unsigned char)(i * 31 + (i >> 9) + 7); }
static long ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static void two(int kind, int s[2]) { CHECK(!socketpair(AF_UNIX, kind, 0, s)); }
static struct sockaddr_un name(const char *path)
{
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
    return a;
}
static int server(const char *path, int kind, int backlog)
{
    struct sockaddr_un a = name(path);
    int s = socket(AF_UNIX, kind | SOCK_CLOEXEC, 0);
    unlink(path);
    CHECK(s >= 0 && !bind(s, (struct sockaddr *)&a, sizeof a) && !listen(s, backlog));
    return s;
}
static int client(const char *path, int kind)
{
    struct sockaddr_un a = name(path);
    int s = socket(AF_UNIX, kind, 0);
    CHECK(s >= 0);
    if (!connect(s, (struct sockaddr *)&a, sizeof a)) return s;
    int e = errno;
    close(s), errno = e;
    return -1;
}
static short ready(int fd, int wait)
{
    struct pollfd p = {fd, POLLIN | POLLOUT | POLLRDHUP, 0};
    CHECK(poll(&p, 1, wait) >= 0);
    return p.revents;
}
static ssize_t give(int s, const void *p, size_t n, const int *fd, int nfd, int flags)
{
    union { struct cmsghdr h; char room[CMSG_SPACE(300 * sizeof(int))]; } c;
    struct iovec v[3] = {{(void *)p, n / 3}, {0, 0}, {(char *)p + n / 3, n - n / 3}};
    struct msghdr m = {.msg_iov = v, .msg_iovlen = 3};
    memset(&c, 0, sizeof c);
    if (nfd) {
        m.msg_control = &c, m.msg_controllen = CMSG_SPACE((size_t)nfd * sizeof(int));
        c.h.cmsg_level = SOL_SOCKET, c.h.cmsg_type = SCM_RIGHTS, c.h.cmsg_len = CMSG_LEN((size_t)nfd * sizeof(int));
        memcpy(CMSG_DATA(&c.h), fd, (size_t)nfd * sizeof(int));
    }
    return sendmsg(s, &m, flags | MSG_NOSIGNAL);
}
static ssize_t take(int s, void *p, size_t n, int *fd, int most, int *nfd, int flags, int *said)
{
    union { struct cmsghdr h; char room[CMSG_SPACE(300 * sizeof(int))]; } c;
    struct iovec v[2] = {{p, n / 2}, {(char *)p + n / 2, n - n / 2}};
    struct msghdr m = {.msg_iov = v, .msg_iovlen = 2, .msg_control = most ? &c : 0, .msg_controllen = most ? CMSG_LEN((size_t)most * sizeof(int)) : 0};
    ssize_t r = recvmsg(s, &m, flags);
    *nfd = 0, *said = r < 0 ? 0 : m.msg_flags;
    if (r >= 0 && m.msg_controllen) {
        CHECK(c.h.cmsg_level == SOL_SOCKET && c.h.cmsg_type == SCM_RIGHTS);
        *nfd = (int)((c.h.cmsg_len - CMSG_LEN(0)) / sizeof(int));
        memcpy(fd, CMSG_DATA(&c.h), (size_t)*nfd * sizeof(int));
    }
    return r;
}
static int waited(int pid)
{
    int st;
    CHECK(waitpid(pid, &st, 0) == pid);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}

static void streams(void)
{
    static unsigned char out[1 << 20], in[1 << 20];
    int s[2], n;
    char b[64];
    struct stat st;
    two(SOCK_STREAM, s);
    CHECK(!fstat(s[0], &st) && S_ISSOCK(st.st_mode));
    CHECK(ready(s[0], 0) == POLLOUT);
    CHECK(write(s[0], "hello ", 6) == 6 && write(s[0], "there", 5) == 5);
    CHECK(ready(s[1], 0) == (POLLIN | POLLOUT));
    CHECK(recv(s[1], b, sizeof b, MSG_PEEK) == 11 && !memcmp(b, "hello there", 11));
    CHECK(read(s[1], b, 3) == 3 && read(s[1], b + 3, 60) == 8 && !memcmp(b, "hello there", 11)); /* what was written in two is read in any pieces */
    CHECK(send(s[1], "back", 4, 0) == 4 && recv(s[0], b, sizeof b, 0) == 4);
    FAILS(recv(s[0], b, 1, MSG_DONTWAIT), EAGAIN);
    CHECK(read(s[0], b, 0) == 0);

    /* more than there is room for: in turns with a child */
    for (size_t i = 0; i < sizeof out; i++) out[i] = pattern(i);
    int pid = fork();
    if (!pid) {
        close(s[0]);
        CHECK(recv(s[1], in, sizeof in, MSG_WAITALL) == sizeof in && !memcmp(in, out, sizeof in));
        for (size_t at = 0; at < sizeof in;) {
            ssize_t r = write(s[1], in + at, sizeof in - at < 1000 ? sizeof in - at : 1000);
            CHECK(r > 0), at += (size_t)r;
        }
        exit(7);
    }
    close(s[1]);
    CHECK(write(s[0], out, sizeof out) == sizeof out);
    memset(in, 0, sizeof in);
    CHECK(recv(s[0], in, sizeof in, MSG_WAITALL) == sizeof in && !memcmp(in, out, sizeof in));
    CHECK(waited(pid) == 7);
    CHECK((ready(s[0], 0) & (POLLIN | POLLHUP | POLLRDHUP)) == (POLLIN | POLLHUP | POLLRDHUP) && read(s[0], b, 1) == 0);
    FAILS(send(s[0], b, 1, MSG_NOSIGNAL), EPIPE);
    close(s[0]);

    /* full, without waiting; and room again */
    two(SOCK_STREAM, s);
    CHECK(!fcntl(s[0], F_SETFL, O_NONBLOCK));
    size_t all = 0;
    for (ssize_t r; (r = write(s[0], out, 5000)) > 0;) all += (size_t)r;
    CHECK(errno == EAGAIN && all >= 100000 && !(ready(s[0], 0) & POLLOUT));
    for (size_t left = all; left;) {
        ssize_t r = read(s[1], in, sizeof in);
        CHECK(r > 0), left -= (size_t)r;
    }
    CHECK(ready(s[0], 0) & POLLOUT);

    /* half an end, and then all of it */
    CHECK(write(s[1], "last", 4) == 4 && !shutdown(s[1], SHUT_WR));
    FAILS(send(s[1], b, 1, MSG_NOSIGNAL), EPIPE);
    CHECK((ready(s[0], 0) & (POLLRDHUP | POLLHUP)) == POLLRDHUP && read(s[0], b, 64) == 4 && read(s[0], b, 64) == 0);
    CHECK(write(s[0], "still", 5) == 5 && read(s[1], b, 64) == 5);
    CHECK(!shutdown(s[0], SHUT_RDWR) && ready(s[0], 0) & POLLHUP && ready(s[1], 0) & POLLHUP && read(s[1], b, 64) == 0);
    close(s[0]), close(s[1]);

    /* SIGPIPE, if nobody said not to */
    two(SOCK_STREAM, s);
    if (!(pid = fork())) {
        close(s[1]);
        CHECK(read(s[0], b, 1) == 1); /* (the other's copy is closed now) */
        exit(write(s[0], b, 1) == 1 ? 1 : 2);
    }
    close(s[0]), CHECK(write(s[1], "x", 1) == 1), close(s[1]);
    n = waited(pid);
    CHECK(n == 128 + SIGPIPE || n == 1); /* (1: it wrote before we closed) */
}
static void packets(void)
{
    int s[2], n, said;
    char b[64];
    two(SOCK_SEQPACKET, s);
    CHECK(write(s[0], "one", 3) == 3 && write(s[0], "three", 5) == 5 && send(s[0], b, 0, 0) == 0 && write(s[0], "end", 3) == 3);
    CHECK(read(s[1], b, sizeof b) == 3);
    CHECK(take(s[1], b, 3, 0, 0, &n, MSG_PEEK, &said) == 3 && said & MSG_TRUNC);
    CHECK(take(s[1], b, 3, 0, 0, &n, MSG_TRUNC, &said) == 5 && said & MSG_TRUNC && !memcmp(b, "thr", 3)); /* the rest is lost */
    CHECK(read(s[1], b, sizeof b) == 0 && read(s[1], b, sizeof b) == 3);
    static char big[1 << 20];
    FAILS(send(s[0], big, sizeof big, 0), EMSGSIZE);
    close(s[0]);
    CHECK(read(s[1], b, 1) == 0);
    close(s[1]);
}
static void names(const char *dir)
{
    char path[80], other[80], b[64];
    struct stat st;
    snprintf(path, sizeof path, "%s/a", dir), snprintf(other, sizeof other, "%s/b", dir);
    FAILS(client(path, SOCK_STREAM), ENOENT);
    int f = open(path, O_CREAT | O_RDWR, 0600);
    CHECK(f >= 0);
    close(f);
    FAILS(client(path, SOCK_STREAM), ECONNREFUSED); /* a file, but no socket */
    struct sockaddr_un a = name(path), got;
    socklen_t len = sizeof got;
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(ready(s, 0) & POLLHUP);
    FAILS(bind(s, (struct sockaddr *)&a, sizeof a), EADDRINUSE);
    unlink(path);
    mode_t was = umask(0177);
    CHECK(!bind(s, (struct sockaddr *)&a, sizeof a));
    umask(was);
    CHECK(!stat(path, &st) && st.st_mode == (S_IFSOCK | 0600));
    a = name(other);
    FAILS(bind(s, (struct sockaddr *)&a, sizeof a), EINVAL); /* it has a name */
    unlink(other), a = name(path);
    FAILS(open(path, O_RDWR), ENXIO);
    FAILS(client(path, SOCK_STREAM), ECONNREFUSED); /* nobody listens yet */
    FAILS(accept(s, 0, 0), EINVAL);
    CHECK(!listen(s, 1));
    FAILS(client(path, SOCK_SEQPACKET), EPROTOTYPE);
    CHECK(!rename(path, other)); /* who has it is found by the new name */
    FAILS(client(path, SOCK_STREAM), ENOENT);
    CHECK(ready(s, 0) == 0);
    int c = client(other, SOCK_STREAM);
    CHECK(c >= 0 && ready(s, 0) == POLLIN);
    CHECK(write(c, "early", 5) == 5); /* before anybody has accepted it */
    memset(&got, 0, sizeof got);
    int d = accept(s, (struct sockaddr *)&got, &len);
    CHECK(d >= 0 && len == 2 && got.sun_family == AF_UNIX); /* the other end has no name */
    CHECK(read(d, b, sizeof b) == 5);
    len = sizeof got;
    CHECK(!getpeername(c, (struct sockaddr *)&got, &len) && len == 2 + strlen(path) + 1 && !strcmp(got.sun_path, path));
    len = sizeof got;
    CHECK(!getsockname(d, (struct sockaddr *)&got, &len) && !strcmp(got.sun_path, path));
    struct cred who;
    len = sizeof who;
    CHECK(!getsockopt(d, SOL_SOCKET, 17 /* SO_PEERCRED */, &who, &len) && len == 12 && who.pid == getpid() && who.uid == (int)getuid());
    a = name(other);
    FAILS(connect(c, (struct sockaddr *)&a, sizeof a), EISCONN);
    close(d);
    CHECK(ready(c, 0) & POLLHUP && read(c, b, 1) == 0);
    close(c);

    /* as many as may wait to be accepted, and one that cannot */
    int w[2] = {client(other, SOCK_STREAM), client(other, SOCK_STREAM)}, x = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(w[0] >= 0 && w[1] >= 0 && x >= 0 && !fcntl(x, F_SETFL, O_NONBLOCK));
    FAILS(connect(x, (struct sockaddr *)&a, sizeof a), EAGAIN);
    int pid = fork();
    if (!pid) { /* one that waits for its turn */
        int k = (close(s), client(other, SOCK_STREAM));
        CHECK(k >= 0 && read(k, b, 1) == 1);
        exit(9);
    }
    usleep(20000);
    for (int i = 0; i < 3; i++) CHECK((d = accept(s, 0, 0)) >= 0 && (i == 2 ? write(d, "!", 1) == 1 : 1)), close(d);
    CHECK(waited(pid) == 9);
    close(w[0]), close(w[1]), close(x);
    CHECK((c = client(other, SOCK_STREAM)) >= 0);
    close(s); /* those that wait are told */
    CHECK(ready(c, 1000) & POLLHUP);
    close(c);
    FAILS(client(other, SOCK_STREAM), ECONNREFUSED);
    CHECK(!unlink(other));
}
static void files(void)
{
    int s[2], fd[300], got[300], n, said, p[2];
    char b[64];
    struct stat x, y;
    two(SOCK_STREAM, s);
    int m = (int)syscall(319 /* memfd_create */, "shared", 0);
    CHECK(m >= 0 && !ftruncate(m, 8192) && !pipe(p));
    char *mine = mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, m, 0);
    strcpy(mine, "seen from both");
    int pid = fork();
    if (!pid) { /* memory and the end of a pipe that this process was not born with */
        close(m), close(p[0]), close(p[1]), close(s[0]);
        CHECK(take(s[1], b, 4, got, 8, &n, MSG_CMSG_CLOEXEC, &said) == 4 && n == 2 && !(said & MSG_CTRUNC));
        CHECK(fcntl(got[0], F_GETFD) == FD_CLOEXEC);
        char *q = mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, got[0], 0);
        CHECK(q != MAP_FAILED && !strcmp(q, "seen from both"));
        strcpy(q + 4096, "and back");
        CHECK(write(got[1], "done", 4) == 4);
        exit(0);
    }
    fd[0] = m, fd[1] = p[1];
    CHECK(give(s[0], "take", 4, fd, 2, 0) == 4);
    close(p[1]);
    CHECK(read(p[0], b, 4) == 4 && !strcmp(mine + 4096, "and back") && waited(pid) == 0);
    CHECK(read(p[0], b, 4) == 0); /* the last who could write is gone */
    close(p[0]);

    /* bytes before, with and after: a read goes no further than the bytes that files came with */
    CHECK(write(s[0], "ab", 2) == 2 && give(s[0], "cd", 2, &m, 1, 0) == 2 && write(s[0], "ef", 2) == 2);
    CHECK(take(s[1], b, sizeof b, got, 8, &n, 0, &said) == 4 && n == 1 && !fstat(m, &x) && !fstat(got[0], &y) && x.st_ino == y.st_ino);
    CHECK(fcntl(got[0], F_GETFD) == 0);
    close(got[0]);
    CHECK(take(s[1], b, sizeof b, got, 8, &n, 0, &said) == 2 && n == 0);
    /* room for fewer than came, for none; and a plain read */
    for (int i = 0; i < 4; i++) fd[i] = m;
    CHECK(give(s[0], "abcd", 4, fd, 4, 0) == 4 && take(s[1], b, sizeof b, got, 1, &n, 0, &said) == 4 && n == 1 && said & MSG_CTRUNC);
    close(got[0]);
    CHECK(give(s[0], "abcd", 4, fd, 4, 0) == 4 && take(s[1], b, sizeof b, got, 0, &n, 0, &said) == 4 && n == 0 && said & MSG_CTRUNC);
    CHECK(give(s[0], "abcd", 4, fd, 4, 0) == 4 && read(s[1], b, sizeof b) == 4);
    /* what is refused */
    fd[1] = 9999;
    FAILS(give(s[0], "x", 1, fd, 2, 0), EBADF);
    for (int i = 0; i < 300; i++) fd[i] = m;
    FAILS(give(s[0], "x", 1, fd, 254, 0), EINVAL);
    CHECK(give(s[0], "x", 1, fd, 253, 0) == 1);
    FAILS(recv(s[0], b, 1, MSG_DONTWAIT), EAGAIN);
    /* files on their way when the ends go: nobody has them any more */
    CHECK(!pipe(p) && give(s[0], "x", 1, &p[1], 1, 0) == 1);
    close(p[1]), close(s[0]), close(s[1]);
    CHECK(read(p[0], b, 1) == 0);
    close(p[0]);
    munmap(mine, 8192), close(m);
}
static void nothing(int s) { (void)s; }
static void times(void)
{
    int s[2], one;
    char b[4];
    struct timeval t = {0, 50000}, u;
    socklen_t len = sizeof u;
    two(SOCK_STREAM, s);
    CHECK(!setsockopt(s[0], SOL_SOCKET, SO_RCVTIMEO, &t, sizeof t) && !getsockopt(s[0], SOL_SOCKET, SO_RCVTIMEO, &u, &len) && len == sizeof u && u.tv_usec >= 50000 && u.tv_usec < 60000);
    long at = ms();
    FAILS(read(s[0], b, 1), EAGAIN);
    CHECK(ms() - at >= 49);
    CHECK(!setsockopt(s[0], SOL_SOCKET, SO_SNDTIMEO, &t, sizeof t));
    static char big[1 << 20];
    ssize_t r = write(s[0], big, sizeof big); /* as much as fits */
    CHECK(r > 0 && r < (ssize_t)sizeof big);
    FAILS(write(s[0], big, 100000), EAGAIN);
    len = sizeof one;
    CHECK(!getsockopt(s[0], SOL_SOCKET, SO_TYPE, &one, &len) && one == SOCK_STREAM && !getsockopt(s[0], SOL_SOCKET, SO_ERROR, &one, &len) && !one);
    one = 1;
    CHECK(!ioctl(s[1], 0x5421 /* FIONBIO */, &one));
    while ((r = read(s[1], big, sizeof big)) > 0);
    CHECK(r < 0 && errno == EAGAIN);
    /* a signal ends the wait */
    int pid = fork();
    if (!pid) {
        struct sigaction a = {.sa_handler = nothing};
        t = (struct timeval){0, 0};
        sigaction(SIGUSR1, &a, 0);
        CHECK(!setsockopt(s[0], SOL_SOCKET, SO_RCVTIMEO, &t, sizeof t) && write(s[0], "r", 1) == 1);
        FAILS(read(s[0], b, 1), EINTR);
        exit(3);
    }
    CHECK(poll(&(struct pollfd){s[1], POLLIN, 0}, 1, 5000) == 1);
    usleep(20000);
    kill(pid, SIGUSR1);
    CHECK(waited(pid) == 3);
    close(s[0]), close(s[1]);
}
static void ended(void) /* a process as a file, and the other end of one that is killed */
{
    int s[2];
    two(SOCK_STREAM, s);
    int pid = fork();
    if (!pid) {
        close(s[0]);
        CHECK(write(s[1], "x", 1) == 1);
        for (;;) pause();
    }
    close(s[1]);
    char b;
    int f = (int)syscall(434 /* pidfd_open */, pid, 0);
    CHECK(f >= 0 && read(s[0], &b, 1) == 1 && !(ready(f, 0) & POLLIN) && !(ready(s[0], 0) & POLLHUP));
    kill(pid, SIGKILL);
    CHECK(ready(f, 5000) & POLLIN);
    CHECK(ready(s[0], 5000) & POLLHUP); /* and all that it had open has gone by then */
    CHECK(waited(pid) == 128 + SIGKILL && ready(f, 0) & POLLIN);
    FAILS(syscall(434, pid, 0), ESRCH);
    FAILS(syscall(434, 0, 0), EINVAL);
    close(f), close(s[0]);
}

static char where[80];
static void *caller(void *arg)
{
    unsigned k = (unsigned)(size_t)arg;
    char b[256];
    for (unsigned i = 0; i < 60; i++) {
        int s = client(where, SOCK_STREAM), fd, n, said;
        CHECK(s >= 0);
        for (unsigned j = 0; j < 3; j++) {
            memset(b, (int)(k + i + j), 200);
            CHECK(send(s, b, 200, MSG_NOSIGNAL) == 200);
            memset(b, 0, sizeof b);
            CHECK(take(s, b, 1, &fd, 1, &n, 0, &said) == 1 && n == 1 && b[0] == (char)(k + i + j + 1));
            CHECK(write(fd, "ok", 2) == 2);
            close(fd);
        }
        close(s);
    }
    return 0;
}
static void *answers(void *arg)
{
    int s = (int)(size_t)arg, p[2];
    char b[200];
    while (recv(s, b, 200, MSG_WAITALL) == 200) {
        CHECK(b[0] == b[199] && !pipe(p));
        b[0]++;
        CHECK(give(s, b, 1, &p[1], 1, 0) == 1);
        close(p[1]);
        CHECK(read(p[0], b, 9) == 2);
        close(p[0]);
    }
    close(s);
    return 0;
}
static void throng(const char *dir)
{
    enum { MANY = 8 };
    pthread_t t[MANY], a[MANY * 60];
    snprintf(where, sizeof where, "%s/many", dir);
    int s = server(where, SOCK_STREAM, 3);
    for (size_t i = 0; i < MANY; i++) CHECK(!pthread_create(&t[i], 0, caller, (void *)(i * 40)));
    for (int i = 0; i < MANY * 60; i++) {
        int c = accept(s, 0, 0);
        CHECK(c >= 0 && !pthread_create(&a[i], 0, answers, (void *)(size_t)c));
        if (i >= 16) CHECK(!pthread_join(a[i - 16], 0));
    }
    for (int i = MANY * 60 - 16; i < MANY * 60; i++) CHECK(!pthread_join(a[i], 0));
    for (int i = 0; i < MANY; i++) CHECK(!pthread_join(t[i], 0));
    close(s), unlink(where);
}
int main(void)
{
    char dir[] = "/tmp/localXXXXXX";
    alarm(60);
    CHECK(mkdtemp(dir));
    setvbuf(stdout, 0, _IONBF, 0);
    streams(), packets(), names(dir), files(), times(), ended(), throng(dir);
    CHECK(!rmdir(dir));
    printf("local: ok\n");
    return 0;
}
