/* What sets up a machine's network asks of the kernel: cards, addresses and routes by netlink and by ioctl, news of them, sockets below UDP and TCP with
   a filter, and what /sys says of devices, with news of those too. It needs root; on Linux run it in a network of its own ("unshare -n"). */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

static int bad;
#define CHECK(x) \
    do { \
        errno = 0; \
        int ok_ = !!(x), e_ = errno; \
        if (!ok_) bad++, printf("links.c:%d: %s (errno %d)\n", __LINE__, #x, e_); \
    } while (0)
#define NEED(x) \
    do { \
        if (!(x)) printf("links.c:%d: %s (errno %d)\n", __LINE__, #x, errno), exit(1); \
    } while (0)

/* ---- netlink ---- */

enum { NEWLINK = 16, GETLINK = 18, NEWADDR = 20, DELADDR, GETADDR, NEWROUTE = 24, DELROUTE, GETROUTE, REQUEST = 1, ACK = 4, DUMP = 0x300, REPLACE = 0x100, EXCL = 0x200, CREATE = 0x400 };
typedef struct {
    uint32_t len;
    uint16_t type, flags;
    uint32_t seq, port;
} Head;
typedef struct {
    uint16_t family, pad;
    uint32_t port, groups;
} Name;
typedef struct {
    Head h;
    unsigned char t[240];
} Msg;
static int hears(int protocol, uint32_t groups)
{
    int s = socket(16, SOCK_RAW, protocol);
    Name n = {.family = 16, .groups = groups};
    NEED(s >= 0 && !bind(s, (struct sockaddr *)&n, sizeof n));
    return s;
}
static void start(Msg *m, int type, int flags, const void *head, size_t n)
{
    memset(m, 0, sizeof *m);
    m->h.len = (uint32_t)(sizeof m->h + n), m->h.type = (uint16_t)type, m->h.flags = (uint16_t)(REQUEST | flags), m->h.seq = 7;
    memcpy(m->t, head, n);
}
static void attr(Msg *m, int type, uint32_t v)
{
    uint16_t h[2] = {8, (uint16_t)type};
    memcpy((char *)m + m->h.len, h, 4), memcpy((char *)m + m->h.len + 4, &v, 4), m->h.len += 8;
}
static int ask(Msg *m) /* 0, or the error it is answered with */
{
    int s = socket(16, SOCK_RAW, 0), e = -1;
    char b[1024];
    m->h.flags |= ACK;
    NEED(s >= 0 && send(s, m, m->h.len, 0) == (ssize_t)m->h.len && recv(s, b, sizeof b, 0) >= 20 && ((Head *)b)->type == 2);
    memcpy(&e, b + 16, 4);
    close(s);
    return -e;
}
static uint32_t find(const char *m, size_t head, int type) /* its attribute, if of four bytes */
{
    uint32_t len, v = 0;
    memcpy(&len, m, 4);
    for (size_t at = 16 + head; at + 4 <= len;) {
        uint16_t h[2];
        memcpy(h, m + at, 4);
        if (h[0] < 4) break;
        if (h[1] == type && h[0] >= 8) memcpy(&v, m + at + 4, 4);
        at += (h[0] + 3u) & ~3u;
    }
    return v;
}
static int news(int s, int type, size_t head, int at, uint32_t v) /* it is told of within a second */
{
    char b[8192];
    struct pollfd p = {.fd = s, .events = POLLIN};
    while (poll(&p, 1, 1000) == 1) {
        ssize_t n = recv(s, b, sizeof b, 0);
        for (ssize_t i = 0; i + 16 <= n;) {
            Head h;
            memcpy(&h, b + i, 16);
            if (h.type == type && find(b + i, head, at) == v) return 1;
            i += (h.len + 3) & ~3u;
        }
    }
    return 0;
}
static int listed(int type, int family, size_t head, int at, uint32_t v) /* it is in the list of all */
{
    unsigned char h[16] = {(unsigned char)family};
    char b[16384];
    Msg m;
    int s = socket(16, SOCK_RAW, 0), found = 0;
    start(&m, type, DUMP, h, head);
    NEED(send(s, &m, m.h.len, 0) == (ssize_t)m.h.len);
    for (int end = 0; !end;) {
        ssize_t n = recv(s, b, sizeof b, 0);
        NEED(n >= 16);
        for (ssize_t i = 0; i + 16 <= n && !end;) {
            Head x;
            memcpy(&x, b + i, 16);
            end = x.type == 3 || x.type == 2;
            if (!end && find(b + i, head, at) == v) found++;
            i += (x.len + 3) & ~3u;
        }
    }
    close(s);
    return found;
}
static int address(int type, int flags, uint32_t ip, int bits, uint32_t valid)
{
    unsigned char h[8] = {AF_INET, (unsigned char)bits, 0, 0, 1 /* lo */};
    uint32_t life[5] = {20 | 6 << 16, valid, valid, 0, 0};
    Msg m;
    start(&m, type, flags, h, 8), attr(&m, 2, ip), attr(&m, 1, ip);
    if (valid) memcpy((char *)&m + m.h.len, life, 20), m.h.len += 20;
    return ask(&m);
}
static int route(int type, int flags, uint32_t to, int bits)
{
    unsigned char h[12] = {AF_INET, (unsigned char)bits, 0, 0, 254, 4, 253, 1};
    Msg m;
    start(&m, type, flags, h, 12), attr(&m, 1, to), attr(&m, 4, 1);
    return ask(&m);
}
static int binds(uint32_t ip, int early)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = ip};
    if (early) setsockopt(s, 0, 15, &early, sizeof early); /* IP_FREEBIND */
    int r = bind(s, (struct sockaddr *)&a, sizeof a) ? errno : 0;
    close(s);
    return r;
}
static void addresses(void)
{
    uint32_t ip = htonl(0x0a090001), short_one = htonl(0x0a090101), net = htonl(0x0a080000);
    int s = hears(0, 1 | 1 << 4 | 1 << 6);
    CHECK(binds(ip, 0) == EADDRNOTAVAIL && binds(ip, 1) == 0);
    CHECK(address(NEWADDR, CREATE | EXCL, ip, 24, 0) == 0);
    CHECK(news(s, NEWADDR, 8, 2, ip));
    CHECK(address(NEWADDR, CREATE | EXCL, ip, 24, 0) == EEXIST && address(NEWADDR, CREATE | REPLACE, ip, 24, 0) == 0);
    CHECK(listed(GETADDR, AF_INET, 8, 2, ip) == 1 && binds(ip, 0) == 0);
    CHECK(route(NEWROUTE, CREATE | EXCL, net, 16) == 0);
    CHECK(news(s, NEWROUTE, 12, 1, net));
    CHECK(listed(GETROUTE, AF_INET, 12, 1, net) == 1);
    CHECK(route(NEWROUTE, CREATE | EXCL, net, 16) == EEXIST);
    CHECK(route(DELROUTE, 0, net, 16) == 0 && news(s, DELROUTE, 12, 1, net) && !listed(GETROUTE, AF_INET, 12, 1, net));
    CHECK(route(DELROUTE, 0, net, 16) == ESRCH);
    CHECK(address(DELADDR, 0, ip, 24, 0) == 0 && news(s, DELADDR, 8, 2, ip));
    CHECK(!listed(GETADDR, AF_INET, 8, 2, ip) && binds(ip, 0) == EADDRNOTAVAIL && address(DELADDR, 0, ip, 24, 0) == EADDRNOTAVAIL);
    CHECK(address(NEWADDR, CREATE, short_one, 24, 1) == 0 && binds(short_one, 0) == 0);
    usleep(2500000); /* that one was for a second */
    CHECK(news(s, DELADDR, 8, 2, short_one) && binds(short_one, 0) == EADDRNOTAVAIL);
    close(s);
    CHECK(listed(GETLINK, 0, 16, 4, 65536) >= 1); /* lo's MTU */

    s = socket(AF_INET, SOCK_DGRAM, 0);
    struct ifreq q[8];
    struct ifconf c = {.ifc_len = sizeof q, .ifc_req = q};
    CHECK(!ioctl(s, SIOCGIFCONF, &c) && c.ifc_len >= (int)sizeof *q && !strcmp(q[0].ifr_name, "lo") && ((struct sockaddr_in *)&q[0].ifr_addr)->sin_addr.s_addr == htonl(INADDR_LOOPBACK));
    memset(q, 0, sizeof q), strcpy(q[0].ifr_name, "lo"), strcpy(q[1].ifr_name, "nothere");
    CHECK(!ioctl(s, SIOCGIFFLAGS, q) && (q[0].ifr_flags & (IFF_UP | IFF_LOOPBACK)) == (IFF_UP | IFF_LOOPBACK));
    CHECK(!ioctl(s, SIOCGIFMTU, q) && q[0].ifr_mtu == 65536);
    CHECK(ioctl(s, SIOCGIFFLAGS, &q[1]) == -1 && errno == ENODEV);
    close(s);
}

/* ---- below UDP ---- */

static uint16_t sum(const void *at, size_t n)
{
    uint32_t s = 0;
    for (size_t i = 0; i < n; i += 2) s += (uint32_t)(((const uint8_t *)at)[i] | ((const uint8_t *)at)[i + 1] << 8);
    s = (s & 0xffff) + (s >> 16);
    return (uint16_t)~(s + (s >> 16));
}
static void below(void)
{
    struct {
        uint16_t code;
        uint8_t yes, no;
        uint32_t k;
    } takes[] = {{0x30, 0, 0, 9}, {0x15, 0, 3, 17}, {0x28, 0, 0, 22}, {0x15, 0, 1, 9999}, {0x06, 0, 0, 40}, {0x06, 0, 0, 0}}, /* UDP to port 9999: its first 40 bytes */
        wrong[] = {{0x05, 0, 0, 100}};
    struct {
        uint16_t n;
        void *at;
    } filter = {6, takes}, none = {1, wrong};
    struct {
        uint16_t family, protocol;
        int32_t card;
        uint16_t kind;
        uint8_t type, len, mac[8];
    } from, on = {.family = 17, .protocol = htons(0x800), .card = 1};
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(9998), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    unsigned char b[256];
    socklen_t l = sizeof from;
    struct pollfd p = {.events = POLLIN};
    int s = socket(17, SOCK_DGRAM, 0), u = socket(AF_INET, SOCK_DGRAM, 0);
    NEED(s >= 0 && u >= 0);
    CHECK(setsockopt(s, SOL_SOCKET, 26, &none, sizeof none) == -1 && errno == EINVAL); /* a jump out of it */
    CHECK(!setsockopt(s, SOL_SOCKET, 26, &filter, sizeof filter) && !bind(s, (struct sockaddr *)&on, 20));
    CHECK(sendto(u, "one", 3, 0, (struct sockaddr *)&a, sizeof a) == 3);
    a.sin_port = htons(9999);
    CHECK(sendto(u, "two and this is longer", 22, 0, (struct sockaddr *)&a, sizeof a) == 22);
    p.fd = s;
    CHECK(poll(&p, 1, 1000) == 1 && recvfrom(s, b, sizeof b, 0, (struct sockaddr *)&from, &l) == 40);
    CHECK(!memcmp(b + 28, "two and this", 12) && b[9] == 17 && from.family == 17 && from.card == 1 && from.protocol == htons(0x800) && from.kind == 772);
    close(s), close(u);

    /* an echo, with its own header here */
    unsigned char echo[16] = {8, 0, 0, 0, 0x12, 0x34, 0, 1, 'm', 'i', 'c', 'r', 'o', 's'};
    uint16_t c = sum(echo, sizeof echo);
    memcpy(echo + 2, &c, 2), a.sin_port = 0;
    s = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    NEED(s >= 0);
    CHECK(sendto(s, echo, sizeof echo, 0, (struct sockaddr *)&a, sizeof a) == sizeof echo);
    p.fd = s;
    int answered = 0;
    while (!answered && poll(&p, 1, 1000) == 1) answered = recv(s, b, sizeof b, 0) == 36 && b[0] == 0x45 && b[20] == 0 && !memcmp(b + 24, echo + 4, 12);
    CHECK(answered);
    close(s);
}

/* ---- devices ---- */

static int says(const char *path, const char *what)
{
    char t[256];
    int f = open(path, O_RDONLY);
    ssize_t n = f < 0 ? -1 : read(f, t, sizeof t - 1);
    if (f >= 0) close(f);
    if (n < 0) return 0;
    t[n] = 0;
    return strstr(t, what) != NULL;
}
static int event(int s, const char *first, const char *line) /* one that starts so and has such a line comes within a second */
{
    char b[4096];
    struct pollfd p = {.fd = s, .events = POLLIN};
    while (poll(&p, 1, 1000) == 1) {
        ssize_t n = recv(s, b, sizeof b - 1, 0);
        if (n <= 0 || (b[n] = 0, strcmp(b, first))) continue;
        for (ssize_t i = 0; i < n; i += (ssize_t)strlen(b + i) + 1)
            if (!strcmp(b + i, line)) return 1;
    }
    return 0;
}
static void devices(void)
{
    char t[256];
    struct stat st;
    int s = hears(15, 1), f;
    ssize_t n = readlink("/sys/class/net/lo", t, sizeof t - 1);
    CHECK(n > 0 && (t[n] = 0, !strcmp(t, "../../devices/virtual/net/lo")));
    CHECK(says("/sys/class/net/lo/ifindex", "1\n") && says("/sys/class/net/lo/uevent", "INTERFACE=lo\nIFINDEX=1\n") && says("/sys/class/net/lo/type", "772\n"));
    CHECK(says("/sys/class/mem/null/dev", "1:3\n") && says("/sys/dev/char/1:3/uevent", "DEVNAME=null\n") && !stat("/sys/class/mem/null/subsystem/zero", &st));
    f = open("/sys/class/mem/null/uevent", O_WRONLY);
    CHECK(write(f, "change", 6) == 6 && event(s, "change@/devices/virtual/mem/null", "SYNTH_UUID=0"));
    CHECK(write(f, "change 01234567-89ab-cdef-0123-456789abcdef A=b", 47) == 47 && event(s, "change@/devices/virtual/mem/null", "SYNTH_ARG_A=b"));
    CHECK(write(f, "nonsense", 8) == -1 && errno == EINVAL);
    close(f);

    /* a card, if there is one, by another name */
    struct ifreq q = {0};
    int u = socket(AF_INET, SOCK_DGRAM, 0);
    q.ifr_ifindex = 2;
    if (!ioctl(u, SIOCGIFNAME, &q)) {
        char was[IFNAMSIZ];
        short flags = (ioctl(u, SIOCGIFFLAGS, &q), q.ifr_flags);
        strcpy(was, q.ifr_name);
        if (!(flags & IFF_UP)) { /* (one that is in use keeps its name) */
            strcpy(q.ifr_newname, "links0");
            CHECK(!ioctl(u, SIOCSIFNAME, &q) && !stat("/sys/class/net/links0/address", &st));
            snprintf(t, sizeof t, "/sys/class/net/%s", was);
            CHECK(lstat(t, &st) == -1 && errno == ENOENT);
            strcpy(q.ifr_name, "links0"), strcpy(q.ifr_newname, was);
            CHECK(!ioctl(u, SIOCSIFNAME, &q) && !stat(t, &st));
        }
    }
    close(u), close(s);
}

/* ---- a message in pieces is one, and the clock's state can be asked for ---- */

static void pieces(void)
{
    int p[2];
    char b[16], c[16];
    struct iovec v[2] = {{"one ", 4}, {"piece", 5}}, w[2] = {{b, 2}, {c, 16}};
    CHECK(!socketpair(AF_UNIX, SOCK_DGRAM, 0, p) && writev(p[0], v, 2) == 9 && writev(p[0], v, 1) == 4);
    CHECK(readv(p[1], w, 2) == 9 && !memcmp(b, "on", 2) && !memcmp(c, "e piece", 7) && recv(p[1], b, sizeof b, 0) == 4);
    close(p[0]), close(p[1]);
    unsigned char x[208] = {0};
    long at[2];
    long state = syscall(305, 0L, x);
    memcpy(at, x + 72, 16);
    CHECK(state >= 0 && at[0] > 1000000000 && at[1] >= 0 && syscall(305, 1L, x) == -1);
}

/* ---- which sockets there are ---- */

static int proc_has(const char *path, const char *a, const char *b) /* a line with both */
{
    static char t[1 << 18];
    FILE *f = fopen(path, "r");
    int found = 0;
    if (!f) return 0;
    while (fgets(t, sizeof t, f)) found |= strstr(t, a) && strstr(t, b);
    fclose(f);
    return found;
}
static int diag(int family, int protocol, uint32_t states, uint32_t ino) /* the socket with that inode is told of by sock_diag: its state, or 0 */
{
    unsigned char h[56] = {(unsigned char)family, (unsigned char)protocol}, *p;
    static char b[32768];
    Msg m;
    int s = socket(16, SOCK_RAW, 4), state = 0;
    memcpy(h + 4, &states, 4);
    if (family == AF_UNIX) h[12] = 1; /* show names */
    start(&m, 20, DUMP, h, family == AF_UNIX ? 24 : 56);
    NEED(s >= 0 && send(s, &m, m.h.len, 0) == (ssize_t)m.h.len);
    for (int end = 0; !end;) {
        ssize_t n = recv(s, b, sizeof b, 0);
        NEED(n >= 16);
        for (ssize_t i = 0; i + 16 <= n && !end;) {
            Head x;
            uint32_t is;
            memcpy(&x, b + i, 16), p = (unsigned char *)b + i + 16;
            end = x.type == 3 || x.type == 2;
            memcpy(&is, p + (family == AF_UNIX ? 4 : 68), 4);
            if (!end && is == ino) state = p[family == AF_UNIX ? 2 : 1];
            i += (x.len + 3) & ~3u;
        }
    }
    close(s);
    return state;
}
static void lists(void)
{
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t l = sizeof a;
    int t = socket(AF_INET, SOCK_STREAM, 0), u = socket(AF_INET, SOCK_DGRAM, 0), c = socket(AF_INET, SOCK_STREAM, 0), x = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un {
        uint16_t family;
        char path[108];
    } n = {AF_UNIX, "\0links"};
    char port[32], ino[32], to[64], fd[32];
    struct stat st;
    CHECK(!bind(t, (struct sockaddr *)&a, l) && !listen(t, 5) && !getsockname(t, (struct sockaddr *)&a, &l) && !connect(c, (struct sockaddr *)&a, l));
    CHECK(!fstat(t, &st));
    snprintf(port, sizeof port, " 0100007F:%04X 00000000:0000 0A", ntohs(a.sin_port)), snprintf(ino, sizeof ino, " %lu ", (unsigned long)st.st_ino);
    CHECK(proc_has("/proc/self/net/tcp", port, ino) && diag(AF_INET, IPPROTO_TCP, ~0u, (uint32_t)st.st_ino) == 10 && !diag(AF_INET, IPPROTO_TCP, 1 << 1, (uint32_t)st.st_ino));
    snprintf(fd, sizeof fd, "/proc/self/fd/%d", t), snprintf(ino, sizeof ino, "socket:[%lu]", (unsigned long)st.st_ino);
    CHECK((l = (socklen_t)readlink(fd, to, sizeof to - 1)) < sizeof to && (to[l] = 0, !strcmp(to, ino)));
    CHECK(!fstat(c, &st) && diag(AF_INET, IPPROTO_TCP, 1 << 1, (uint32_t)st.st_ino) == 1);
    a.sin_port = 0;
    CHECK(!bind(u, (struct sockaddr *)&a, sizeof a) && !fstat(u, &st));
    snprintf(ino, sizeof ino, " %lu ", (unsigned long)st.st_ino);
    CHECK(proc_has("/proc/self/net/udp", " 0100007F:", ino) && diag(AF_INET, IPPROTO_UDP, ~0u, (uint32_t)st.st_ino) == 7);
    CHECK(!bind(x, (struct sockaddr *)&n, 8) && !listen(x, 5) && !fstat(x, &st));
    snprintf(ino, sizeof ino, " %lu @links", (unsigned long)st.st_ino);
    CHECK(proc_has("/proc/self/net/unix", " 0001 01 ", ino) && diag(AF_UNIX, 0, ~0u, (uint32_t)st.st_ino) == 10);
    CHECK(proc_has("/proc/self/net/dev", "lo:", " ") && proc_has("/proc/self/net/route", "Iface", "Mask") && proc_has("/proc/self/net/sockstat", "UDP: inuse", "mem"));
    close(t), close(u), close(c), close(x);
    CHECK(!proc_has("/proc/self/net/unix", ino, " "));
}

int main(void)
{
    struct ifreq lo = {.ifr_name = "lo", .ifr_flags = IFF_UP};
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    ioctl(s, SIOCSIFFLAGS, &lo), close(s);
    pieces();
    addresses();
    below();
    devices();
    lists();
    if (bad) printf("links: %d failed\n", bad);
    else printf("links: passed\n");
    return bad != 0;
}
