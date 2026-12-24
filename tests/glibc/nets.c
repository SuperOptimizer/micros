/* Networks of one's own: with nothing in them but the loopback address, and that not in use; a pair of cards that joins two of them; and what becomes of that when
   one of them is no more. As root, and as anybody who is root in a user namespace of his own. Says "nets: ok" and exits with 0, or says what failed. The same on Linux. */
#define _GNU_SOURCE
#include "lacks.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static int failed;
#define CHECK(x) \
    do { \
        if (!(x)) printf("nets: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno), failed++; \
    } while (0)
#define MUST(x) \
    do { \
        if (!(x)) printf("nets: FAILED, and goes no further: %s (line %d, errno %d)\n", #x, __LINE__, errno), fflush(stdout), _exit(1); \
    } while (0)
enum { NET = 0x40000000, USER = 0x10000000 };
static long un(long f) { return syscall(272, f); }
static int fails(long r, int why) { return r == -1 && errno == why; }
static ino_t ns(void)
{
    struct stat st;
    return stat("/proc/self/ns/net", &st) ? 0 : st.st_ino;
}

/* ---- netlink: one message and what is said to it ---- */

typedef struct {
    uint32_t len;
    uint16_t type, flags;
    uint32_t seq, port;
    uint8_t b[500];
} Msg;
static void add(Msg *m, const void *p, size_t n)
{
    memcpy((char *)m + m->len, p, n), m->len += (uint32_t)n;
    while (m->len & 3) ((char *)m)[m->len++] = 0;
}
static uint32_t open_attr(Msg *m, int type)
{
    uint32_t at = m->len;
    add(m, (uint16_t[2]){0, (uint16_t)type}, 4);
    return at;
}
static void end_attr(Msg *m, uint32_t at) { *(uint16_t *)((char *)m + at) = (uint16_t)(m->len - at); }
static void attr(Msg *m, int type, const void *p, size_t n)
{
    add(m, (uint16_t[2]){(uint16_t)(4 + n), (uint16_t)type}, 4), add(m, p, n);
}
static int say(Msg *m) /* 0, or -1 and errno */
{
    struct {
        uint16_t family, pad;
        uint32_t port, groups;
    } to = {16, 0, 0, 0};
    int s = socket(16 /* AF_NETLINK */, SOCK_RAW, 0);
    int32_t r[256];
    m->flags |= 1 | 4; /* REQUEST, ACK */
    MUST(s >= 0 && sendto(s, m, m->len, 0, (struct sockaddr *)&to, sizeof to) == (ssize_t)m->len && recv(s, r, sizeof r, 0) >= 20 && (r[1] & 0xffff) == 2);
    close(s);
    return errno = -r[4], r[4] ? -1 : 0;
}
static Msg link_msg(int type, int flags, int index, unsigned on, unsigned change)
{
    Msg m = {.len = 16, .type = (uint16_t)type, .flags = (uint16_t)flags};
    add(&m, (uint32_t[4]){0, (uint32_t)index, on, change}, 16);
    return m;
}
static int link_up(const char *name)
{
    Msg m = link_msg(19 /* SETLINK */, 0, (int)if_nametoindex(name), 1, 1);
    return say(&m);
}
static int link_gone(const char *name)
{
    Msg m = link_msg(17 /* DELLINK */, 0, (int)if_nametoindex(name), 0, 0);
    return say(&m);
}
static int pair(const char *a, const char *b, int pid) /* b goes to that process's network */
{
    Msg m = link_msg(16 /* NEWLINK */, 0x600 /* CREATE, EXCL */, 0, 0, 0);
    attr(&m, 3, a, strlen(a) + 1);
    uint32_t info = open_attr(&m, 18), data, peer;
    attr(&m, 1, "veth", 5), data = open_attr(&m, 2), peer = open_attr(&m, 1);
    add(&m, (uint32_t[4]){0}, 16), attr(&m, 3, b, strlen(b) + 1);
    if (pid) attr(&m, 19 /* NET_NS_PID */, &pid, 4);
    end_attr(&m, peer), end_attr(&m, data), end_attr(&m, info);
    return say(&m);
}
static int address(const char *name, const char *ip)
{
    Msg m = {.len = 16, .type = 20 /* NEWADDR */, .flags = 0x600};
    struct in_addr a;
    add(&m, (uint8_t[4]){AF_INET, 24, 0, 0}, 4), add(&m, (uint32_t[1]){if_nametoindex(name)}, 4);
    inet_pton(AF_INET, ip, &a);
    attr(&m, 2, &a, 4), attr(&m, 1, &a, 4);
    return say(&m);
}

/* ---- */

static struct sockaddr_in at(const char *ip, int port)
{
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    inet_pton(AF_INET, ip, &a.sin_addr);
    return a;
}
static int listens(int port)
{
    struct sockaddr_in a = at("0.0.0.0", port);
    int s = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    MUST(s >= 0);
    return bind(s, (struct sockaddr *)&a, sizeof a) || listen(s, 5) ? close(s), -1 : s;
}
static int calls(const char *ip, int port)
{
    struct sockaddr_in a = at(ip, port);
    int s = socket(AF_INET, SOCK_STREAM, 0);
    return connect(s, (struct sockaddr *)&a, sizeof a) ? close(s), -1 : s;
}
static int abstract(int want) /* a socket with a name that is in no tree; or somebody is called by it */
{
    struct sockaddr_un a = {.sun_family = AF_UNIX, .sun_path = "\0nets-test"};
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    socklen_t l = offsetof(struct sockaddr_un, sun_path) + 10;
    if (want ? connect(s, (struct sockaddr *)&a, l) : bind(s, (struct sockaddr *)&a, l) || listen(s, 5)) return close(s), -1;
    return s;
}
static void sent(int f, char c) { MUST(write(f, &c, 1) == 1); }
static int came(int f)
{
    char c;
    return read(f, &c, 1) == 1 ? c : -1;
}
static void whole(int anybody)
{
    int up[2], down[2], st;
    char b[100];
    ino_t was = ns();
    if (anybody) MUST(!un(USER | NET));
    else MUST(!un(NET));
    CHECK(was && ns() != was && if_nametoindex("lo") == 1 && !if_nametoindex("eth0"));
    /* nothing is in it that anybody could be reached by */
    int s = listens(80);
    CHECK(s >= 0 && fails(calls("127.0.0.1", 80), ENETUNREACH) && fails(calls("192.0.2.1", 80), ENETUNREACH));
    CHECK(!link_up("lo"));
    int c = calls("127.0.0.1", 80);
    CHECK(c >= 0 && write(c, "own", 3) == 3);
    int d = accept(s, NULL, NULL);
    CHECK(d >= 0 && read(d, b, sizeof b) == 3 && !close(d) && !close(c));
    int u = abstract(0);
    CHECK(u >= 0 && fails(abstract(0), EADDRINUSE));

    /* another, and a pair of cards from here to there */
    MUST(!pipe(up) && !pipe(down));
    fflush(stdout);
    pid_t p = fork();
    if (!p) {
        failed = 0;
        close(up[0]), close(down[1]), close(s);
        MUST(!un(NET));
        CHECK(fails(abstract(1), ECONNREFUSED) && abstract(0) >= 0); /* names of that sort are its network's, too */
        int t = listens(80); /* and ports */
        CHECK(t >= 0);
        sent(up[1], 'a'), came(down[0]);
        CHECK(if_nametoindex("nb") && !address("nb", "10.77.0.2") && !link_up("nb"));
        sent(up[1], 'b');
        struct pollfd pf = {t, POLLIN, 0};
        CHECK(poll(&pf, 1, 10000) == 1);
        int e = accept(t, NULL, NULL);
        long n = 0, k;
        static char big[65536];
        while ((k = read(e, big, sizeof big)) > 0) n += k;
        snprintf(b, sizeof b, "%ld", n);
        CHECK(write(e, b, strlen(b)) == (ssize_t)strlen(b) && !close(e));
        /* a datagram in pieces */
        struct sockaddr_in a = at("10.77.0.2", 99), from;
        socklen_t l = sizeof from;
        int g = socket(AF_INET, SOCK_DGRAM, 0);
        CHECK(!bind(g, (struct sockaddr *)&a, sizeof a));
        sent(up[1], 'c');
        CHECK((n = recvfrom(g, big, sizeof big, 0, (struct sockaddr *)&from, &l)) == 5000 && sendto(g, big, (size_t)n, 0, (struct sockaddr *)&from, l) == n);
        fflush(stdout);
        came(down[0]);
        _exit(failed != 0);
    }
    close(up[1]), close(down[0]);
    CHECK(came(up[0]) == 'a' && !pair("na", "nb", p) && fails(pair("na", "nc", 0), EEXIST) && if_nametoindex("na") && !if_nametoindex("nb"));
    CHECK(!address("na", "10.77.0.1") && !link_up("na"));
    sent(down[1], 'x');
    CHECK(came(up[0]) == 'b');
    for (int i = 0; i < 100 && (c = calls("10.77.0.2", 80)) < 0; i++) usleep(20000);
    CHECK(c >= 0);
    static char big[1 << 20];
    size_t done = 0;
    for (ssize_t k; done < sizeof big && (k = write(c, big + done, sizeof big - done)) > 0;) done += (size_t)k;
    CHECK(done == sizeof big && !shutdown(c, SHUT_WR) && read(c, b, sizeof b) == 7 && !memcmp(b, "1048576", 7) && !close(c));
    CHECK(came(up[0]) == 'c');
    struct sockaddr_in a = at("10.77.0.2", 99);
    int g = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(sendto(g, big, 5000, 0, (struct sockaddr *)&a, sizeof a) == 5000 && poll(&(struct pollfd){g, POLLIN, 0}, 1, 5000) == 1 && recv(g, big, sizeof big, 0) == 5000);
    int into = open("/proc/self/ns/net", O_RDONLY), n1;
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/ns/net", p);
    CHECK((n1 = open(path, O_RDONLY)) >= 0 && !syscall(308, n1, NET) && if_nametoindex("nb") && !if_nametoindex("na") && !syscall(308, into, NET) && if_nametoindex("na")); /* there and back */
    close(n1);
    /* with the other network its card goes, and with that the one here */
    sent(down[1], 'x');
    CHECK(waitpid(p, &st, 0) == p && st == 0);
    for (int i = 0; i < 250 && if_nametoindex("na"); i++) usleep(20000);
    CHECK(!if_nametoindex("na") && fails(calls("10.77.0.2", 80), ENETUNREACH));
    CHECK(!pair("na", "nb", 0) && if_nametoindex("nb") && !link_gone("nb") && !if_nametoindex("na") && fails(link_gone("lo"), EOPNOTSUPP));
    close(s), close(u), close(g), close(into);
}
static int child(int how)
{
    int st;
    fflush(stdout);
    pid_t p = fork();
    if (!p) {
        failed = 0;
        if (how == 2) { /* (a program begun anew: until then Linux keeps others from its /proc) */
            MUST(!setgroups(0, 0) && !setgid(1000) && !setuid(1000));
            execl("/proc/self/exe", "nets", "again", (char *)0);
            _exit(9);
        }
        whole(how);
        fflush(stdout), _exit(failed != 0);
    }
    return waitpid(p, &st, 0) == p && st == 0;
}
int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    if (argc > 1 && !strcmp(argv[1], "again")) return whole(1), failed != 0;
    if (getuid() == 0) CHECK(child(0));
    CHECK(child(getuid() == 0 ? 2 : 1));
    puts(failed ? "nets: FAILED" : "nets: ok");
    return failed != 0;
}
