/* What a service manager needs of the kernel: control groups, news of files, datagrams within the machine with who sent them, and netlink. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include "lacks.h"

static int bad;
#define CHECK(x) \
    do { \
        errno = 0; \
        int ok = !!(x), e = errno; \
        if (!ok) bad++, printf("service.c:%d: %s (errno %d)\n", __LINE__, #x, e); \
    } while (0)

/* ---- control groups ---- */

#define CG "/tmp/cg"
static const char *text(const char *path)
{
    static char t[4096];
    int fd = open(path, O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, t, sizeof t - 1);
    if (fd >= 0) close(fd);
    t[n < 0 ? 0 : n] = 0;
    return n < 0 ? "?" : t;
}
static int put(const char *path, const char *t)
{
    int fd = open(path, O_WRONLY);
    ssize_t n = fd < 0 ? -1 : write(fd, t, strlen(t));
    int e = errno;
    if (fd >= 0) close(fd);
    errno = e;
    return n < 0 ? -1 : 0;
}
static void groups(void)
{
    char t[64];
    int st;
    mkdir(CG, 0755);
    CHECK(!mount("cgroup2", CG, "cgroup2", 0, 0));
    CHECK(!mkdir(CG "/one", 0755) && !mkdir(CG "/one/two", 0755) && mkdir(CG "/one", 0755) == -1 && errno == EEXIST);
    CHECK(!strcmp(text(CG "/one/cgroup.procs"), "") && strstr(text(CG "/one/cgroup.events"), "populated 0\n"));
    int go[2];
    CHECK(!pipe(go));
    pid_t pid = fork();
    if (!pid) {
        char c;
        close(go[1]);
        if (put(CG "/one/two/cgroup.procs", "0")) _exit(1);
        if (read(go[0], &c, 1) != 1) _exit(2);
        if (!strstr(text("/proc/self/cgroup"), "0::/one/two\n")) _exit(3);
        if (!fork()) pause(); /* it is in the same group, */
        pause();
    }
    CHECK(write(go[1], "x", 1) == 1);
    sprintf(t, "%d\n", pid);
    for (int i = 0; i < 200 && !strchr(strchr(text(CG "/one/two/cgroup.procs"), '\n') ? strchr(text(CG "/one/two/cgroup.procs"), '\n') + 1 : "", '\n'); i++) usleep(10000);
    CHECK(strstr(text(CG "/one/two/cgroup.procs"), t));
    CHECK(strstr(text(CG "/one/cgroup.events"), "populated 1\n") && strstr(text(CG "/one/two/cgroup.events"), "populated 1\n"));
    CHECK(rmdir(CG "/one/two") == -1 && errno == EBUSY);
    int ev = open(CG "/one/cgroup.events", O_RDONLY), in = syscall(294, O_NONBLOCK);
    CHECK(ev >= 0 && in >= 0 && syscall(254, in, CG "/one/cgroup.events", 2 /* IN_MODIFY */) > 0);
    CHECK(!put(CG "/one/cgroup.kill", "1"));
    CHECK(waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL); /* and killed with it */
    CHECK(poll(&(struct pollfd){in, POLLIN, 0}, 1, 5000) == 1);
    for (int i = 0; i < 200 && strstr(text(CG "/one/cgroup.events"), "populated 1"); i++) usleep(10000);
    CHECK(strstr(text(CG "/one/cgroup.events"), "populated 0\n"));
    CHECK(!rmdir(CG "/one/two") && !rmdir(CG "/one") && access(CG "/one", F_OK) == -1);
    close(ev), close(in), close(go[0]), close(go[1]);
    CHECK(!umount2(CG, MNT_DETACH) && !rmdir(CG));
}

/* ---- inotify ---- */

struct news {
    int wd;
    uint32_t mask, cookie, len;
    char name[];
};
static char got[4096];
static uint32_t cookie;
static int heard(int in, int wd, uint32_t mask, const char *name) /* is that the next? */
{
    static ssize_t n, at;
    if (at >= n) at = 0, n = read(in, got, sizeof got);
    if (n <= 0) return n = at = 0;
    struct news *e = (void *)(got + at);
    at += (ssize_t)(sizeof *e + e->len);
    int r = e->wd == wd && e->mask == mask && !strcmp(e->len ? e->name : "", name);
    if (!r) printf("(it is %d %x \"%s\")\n", e->wd, e->mask, e->len ? e->name : "");
    cookie = e->cookie;
    return r;
}
static void files(void)
{
    enum { MODIFY = 2, ATTRIB = 4, CLOSE_WRITE = 8, OPEN = 32, FROM = 64, TO = 128, CREATE = 256, DELETE = 512, DELETE_SELF = 1024, IGNORED = 0x8000, DIR_ = 0x40000000 };
    mkdir("/tmp/news", 0755);
    int in = syscall(294, O_NONBLOCK | O_CLOEXEC), dir = 0, file = 0, fd;
    CHECK(in >= 0 && (dir = syscall(254, in, "/tmp/news", 0xfff)) == 1);
    CHECK(syscall(254, in, "/tmp/nothing", 2) == -1 && errno == ENOENT);
    CHECK(read(in, got, sizeof got) == -1 && errno == EAGAIN);
    CHECK((fd = open("/tmp/news/a", O_CREAT | O_WRONLY, 0644)) >= 0 && write(fd, "x", 1) == 1 && !fchmod(fd, 0600) && !close(fd));
    CHECK(poll(&(struct pollfd){in, POLLIN, 0}, 1, 1000) == 1);
    CHECK(heard(in, dir, CREATE, "a"));
    CHECK(heard(in, dir, OPEN, "a"));
    CHECK(heard(in, dir, MODIFY, "a"));
    CHECK(heard(in, dir, ATTRIB, "a"));
    CHECK(heard(in, dir, CLOSE_WRITE, "a"));
    CHECK((file = syscall(254, in, "/tmp/news/a", DELETE_SELF)) == 2);
    CHECK(!mkdir("/tmp/news/d", 0755) && !rename("/tmp/news/a", "/tmp/news/b"));
    CHECK(heard(in, dir, CREATE | DIR_, "d"));
    CHECK(heard(in, dir, FROM, "a"));
    uint32_t was = cookie;
    CHECK(was && heard(in, dir, TO, "b") && cookie == was);
    CHECK(!unlink("/tmp/news/b"));
    CHECK(heard(in, file, DELETE_SELF, ""));
    CHECK(heard(in, file, IGNORED, ""));
    CHECK(heard(in, dir, DELETE, "b"));
    CHECK(!syscall(255, in, dir) && heard(in, dir, IGNORED, ""));
    CHECK(syscall(255, in, dir) == -1 && errno == EINVAL);
    int ep = epoll_create1(0), out = epoll_create1(0); /* one inside another */
    CHECK((dir = syscall(254, in, "/tmp/news", CREATE)) == 3);
    CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, in, &(struct epoll_event){.events = EPOLLIN}) && !epoll_ctl(out, EPOLL_CTL_ADD, ep, &(struct epoll_event){.events = EPOLLIN}));
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, out, &(struct epoll_event){.events = EPOLLIN}) == -1 && errno == ELOOP);
    struct epoll_event e;
    CHECK(epoll_wait(out, &e, 1, 0) == 0 && !mkdir("/tmp/news/e", 0755) && epoll_wait(out, &e, 1, 1000) == 1 && epoll_wait(ep, &e, 1, 0) == 1);
    close(in), close(ep), close(out);
    CHECK(!rmdir("/tmp/news/d") && !rmdir("/tmp/news/e") && !rmdir("/tmp/news"));
}

/* ---- datagrams ---- */

struct who {
    int pid;
    uint32_t uid, gid;
};
static ssize_t take(int fd, char *t, size_t n, struct who *who, int *file, struct sockaddr_storage *from)
{
    union {
        struct cmsghdr h;
        char t[256];
    } c;
    struct msghdr m = {.msg_name = from, .msg_namelen = from ? sizeof *from : 0, .msg_iov = &(struct iovec){t, n}, .msg_iovlen = 1, .msg_control = &c, .msg_controllen = sizeof c};
    ssize_t r = recvmsg(fd, &m, MSG_DONTWAIT);
    if (r < 0) return r;
    for (struct cmsghdr *h = CMSG_FIRSTHDR(&m); h; h = CMSG_NXTHDR(&m, h)) {
        if (h->cmsg_type == 2 && who) memcpy(who, CMSG_DATA(h), sizeof *who);
        if (h->cmsg_type == SCM_RIGHTS && file) memcpy(file, CMSG_DATA(h), sizeof *file);
    }
    return m.msg_flags & MSG_TRUNC ? -2 : r;
}
static void datagrams(void)
{
    struct sockaddr_un a = {.sun_family = AF_UNIX, .sun_path = "/tmp/box"}, b = {.sun_family = AF_UNIX, .sun_path = "\0service"}, c;
    struct sockaddr_storage from;
    socklen_t blen = 2 + 8, len;
    int s = socket(AF_UNIX, SOCK_DGRAM, 0), t = socket(AF_UNIX, SOCK_DGRAM, 0), on = 1, file = -1;
    char x[64];
    unlink("/tmp/box");
    CHECK(s >= 0 && t >= 0 && !bind(s, (void *)&a, sizeof a) && !bind(t, (void *)&b, blen));
    CHECK(!setsockopt(s, SOL_SOCKET, SO_PASSCRED, &on, 4));
    CHECK(send(t, "x", 1, 0) == -1 && errno == ENOTCONN);
    CHECK(sendto(t, "one", 3, 0, (void *)&a, sizeof a) == 3 && !connect(t, (void *)&a, sizeof a) && send(t, "longer", 6, 0) == 6 && send(t, "", 0, 0) == 0);
    struct who who = {0};
    memset(&from, 0, sizeof from);
    CHECK(poll(&(struct pollfd){s, POLLIN, 0}, 1, 1000) == 1 && take(s, x, 64, &who, 0, &from) == 3 && !memcmp(x, "one", 3));
    CHECK(who.pid == getpid() && who.uid == getuid() && who.gid == getgid() && !memcmp(&from, &b, blen));
    CHECK(take(s, x, 2, 0, 0, 0) == -2 && take(s, x, 64, 0, 0, 0) == 0 && take(s, x, 64, 0, 0, 0) == -1 && errno == EAGAIN);
    int other = socket(AF_UNIX, SOCK_DGRAM, 0);
    CHECK(bind(other, (void *)&b, blen) == -1 && errno == EADDRINUSE && access("service", F_OK));
    CHECK(sendto(other, "abs", 3, 0, (void *)&b, blen) == -1 && errno == EPERM);
    CHECK(!connect(t, &(struct sockaddr){0}, sizeof(struct sockaddr)) && sendto(other, "abs", 3, 0, (void *)&b, blen) == 3 && take(t, x, 64, 0, 0, 0) == 3 && !memcmp(x, "abs", 3));
    CHECK(!bind(other, (void *)&b, 2) && (len = sizeof c, !getsockname(other, (void *)&c, &len)) && len == 8 && !c.sun_path[0]);
    CHECK(!connect(t, (void *)&a, sizeof a));
    union { /* an open file, one of these sockets even, by datagram */
        struct cmsghdr h;
        char t[CMSG_SPACE(4)];
    } m = {.h = {.cmsg_len = CMSG_LEN(4), .cmsg_level = SOL_SOCKET, .cmsg_type = SCM_RIGHTS}};
    memcpy(CMSG_DATA(&m.h), &t, 4);
    CHECK(sendmsg(other, &(struct msghdr){.msg_name = &a, .msg_namelen = sizeof a, .msg_iov = &(struct iovec){"f", 1}, .msg_iovlen = 1, .msg_control = &m, .msg_controllen = sizeof m}, 0) == 1);
    CHECK(take(s, x, 64, &who, &file, 0) == 1 && file >= 0 && write(file, "through", 7) == 7 && take(s, x, 64, 0, 0, 0) == 7);
    close(file), close(s);
    CHECK(send(t, "x", 1, 0) == -1 && errno == ECONNREFUSED);
    close(t), close(other), unlink("/tmp/box");
    int l = socket(AF_UNIX, SOCK_STREAM, 0), k = socket(AF_UNIX, SOCK_STREAM, 0), pair[2]; /* a stream with a name in no tree */
    CHECK(!bind(l, (void *)&b, blen) && !listen(l, 1) && !connect(k, (void *)&b, blen) && (s = accept(l, 0, 0)) >= 0 && write(k, "hi", 2) == 2 && read(s, x, 64) == 2);
    close(l), close(k), close(s);
    CHECK(!socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) && write(pair[0], "ab", 2) == 2 && write(pair[0], "c", 1) == 1 && read(pair[1], x, 64) == 2 && read(pair[1], x, 64) == 1);
    close(pair[0]), close(pair[1]);
}

/* ---- netlink ---- */

struct nl {
    uint16_t family, pad;
    uint32_t port, groups;
};
struct head {
    uint32_t len;
    uint16_t type, flags;
    uint32_t seq, port;
};
static void netlink(void)
{
    int s = socket(16, SOCK_RAW | SOCK_CLOEXEC, 0), n = 0, done = 0;
    struct nl me = {.family = 16}, from = {0};
    socklen_t len = sizeof me;
    CHECK(s >= 0 && !bind(s, (void *)&me, sizeof me) && !getsockname(s, (void *)&me, &len) && len == 12 && me.port);
    struct {
        struct head h;
        char body[16];
    } ask = {{sizeof ask, 18 /* GETLINK */, 0x301 /* REQUEST, DUMP */, 7, 0}, {0}};
    static char t[32768];
    CHECK(send(s, &ask, sizeof ask, 0) == sizeof ask);
    while (!done) {
        ssize_t r = recvfrom(s, t, sizeof t, 0, (void *)&from, &len);
        CHECK(r > 0 && !from.port);
        if (r <= 0) break;
        for (ssize_t at = 0; at < r;) {
            struct head h;
            memcpy(&h, t + at, sizeof h);
            CHECK(h.seq == 7 && h.port == me.port);
            int32_t index;
            memcpy(&index, t + at + sizeof h + 4, 4);
            if (h.type == 16 && index == 1) n += !strcmp(t + at + sizeof h + 16 + 4, "lo");
            if (h.type == 3) done = 1;
            at += (h.len + 3) & ~3u;
        }
    }
    CHECK(n == 1);
    ask.h.flags = 5, ask.h.type = 18, memcpy(ask.body + 4, &(int32_t){9999}, 4);
    int32_t err = 0;
    CHECK(send(s, &ask, sizeof ask, 0) == sizeof ask && recv(s, t, sizeof t, 0) >= 36 && (memcpy(&err, t + 16, 4), err == -ENODEV));
    close(s);
    int a = socket(16, SOCK_RAW, 15), b = socket(16, SOCK_RAW | SOCK_NONBLOCK, 15), on = 1; /* among programs, as udev */
    struct nl two = {.family = 16, .groups = 2}, none = {.family = 16};
    struct who who = {-1, 9, 9};
    CHECK(!bind(a, (void *)&none, 12) && !bind(b, (void *)&two, 12) && !setsockopt(b, SOL_SOCKET, SO_PASSCRED, &on, 4));
    CHECK(sendto(a, "news", 4, 0, (void *)&two, 12) == 4);
    struct sockaddr_storage f;
    CHECK(take(b, t, 64, &who, 0, &f) == 4 && who.pid == getpid() && !who.uid && ((struct nl *)&f)->groups == 2);
    close(a), close(b);
}

enum { ENDED = 4 /* WEXITED */, LEAVE = 0x1000000 /* WNOWAIT */ };
static long wait_on(int fd, siginfo_t *si, int how) { return syscall(247 /* waitid */, 3l /* P_PIDFD */, (long)fd, si, (long)how, 0l); }
static void processes(void) /* by an open file, and the calls about the machine's name */
{
    pid_t pid = fork();
    if (!pid) pause(), _exit(0);
    int fd = syscall(434, pid, 0);
    siginfo_t si = {0};
    char t[128], u[32];
    CHECK(fd >= 0 && !wait_on(fd, &si, ENDED | WNOHANG | LEAVE) && !si.si_pid);
    sprintf(t, "/proc/self/fdinfo/%d", fd), sprintf(u, "Pid:\t%d\n", pid);
    CHECK(strstr(text(t), u) && strstr(text(t), "pos:\t0\n") && access("/proc/self/fdinfo/99", F_OK) == -1);
    CHECK(!kill(pid, 9) && !wait_on(fd, &si, ENDED) && si.si_pid == pid && si.si_status == 9);
    CHECK(wait_on(99, &si, ENDED) == -1 && errno == EBADF);
    close(fd);
    static char big[1 << 20]; /* what the kernel has said */
    int k = open("/dev/kmsg", O_RDWR | O_NONBLOCK), n = 0;
    CHECK(k >= 0 && lseek(k, 0, SEEK_END) == 0 && read(k, big, 8192) == -1 && errno == EAGAIN);
    CHECK(write(k, "<30>a line of the test's\n", 25) == 25 && poll(&(struct pollfd){k, POLLIN, 0}, 1, 1000) == 1 && (n = (int)read(k, big, 8192)) > 0 && !strncmp(big, "30,", 3));
    CHECK(n > 0 && (big[n] = 0, strstr(big, ";a line of the test's\n")));
    CHECK(lseek(k, 0, SEEK_SET) == 0 && read(k, big, 8192) > 0 && read(k, big, 4) == -1 && errno == EINVAL);
    close(k);
    CHECK((n = (int)syscall(103, 3, big, sizeof big - 1)) > 0 && (big[n] = 0, strstr(big, "<30>[")) && strstr(big, "] a line of the test's\n"));
    strcpy(t, text("/proc/sys/kernel/domainname"));
    CHECK(strlen(t) > 1 && !put("/proc/sys/kernel/domainname", "there\n") && !strcmp(text("/proc/sys/kernel/domainname"), "there\n") && !put("/proc/sys/kernel/domainname", t));
}

/* ---- UDP, as a name server and who asks it need it ---- */

static void udp(void)
{
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(5353), .sin_addr.s_addr = htonl(0x7f000035)}, b = a, from;
    b.sin_addr.s_addr = htonl(0x7f000036);
    socklen_t len = sizeof from;
    int s = socket(AF_INET, SOCK_DGRAM, 0), t = socket(AF_INET, SOCK_DGRAM, 0), c = socket(AF_INET, SOCK_DGRAM, 0), on = 1;
    char x[64];
    CHECK(!connect(c, (void *)&a, sizeof a) && send(c, "x", 1, 0) == 1 && poll(&(struct pollfd){c, POLLIN, 0}, 1, 1000) == 1 && recv(c, x, 64, 0) == -1 && errno == ECONNREFUSED); /* nobody there */
    CHECK(!bind(s, (void *)&a, sizeof a) && !bind(t, (void *)&b, sizeof b) && !setsockopt(s, 0, 8 /* IP_PKTINFO */, &on, 4)); /* two at the same port */
    CHECK(send(c, "ask", 3, 0) == 3);
    union {
        struct cmsghdr h;
        char t[64];
    } m;
    struct msghdr h = {.msg_name = &from, .msg_namelen = sizeof from, .msg_iov = &(struct iovec){x, 64}, .msg_iovlen = 1, .msg_control = &m, .msg_controllen = sizeof m};
    CHECK(recvmsg(s, &h, 0) == 3 && m.h.cmsg_level == 0 && m.h.cmsg_type == 8 && !memcmp(CMSG_DATA(&m.h) + 8, &a.sin_addr, 4));
    CHECK(sendto(s, "answer", 6, 0, (void *)&from, sizeof from) == 6 && recvfrom(c, x, 64, 0, (void *)&from, &len) == 6 && from.sin_addr.s_addr == a.sin_addr.s_addr);
    close(s), close(t), close(c);
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    groups(), files(), datagrams(), netlink(), processes(), udp();
    printf(bad ? "service: %d failed\n" : "service: passed\n", bad);
    return !!bad;
}
