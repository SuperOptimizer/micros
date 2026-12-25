/* A card whose other end is a program (/dev/net/tun): this one answers for a whole network that is not there. The same on Linux, for root. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static int failed;
#define CHECK(x) ((x) ? (void)0 : (void)(printf("tunnel: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno), failed++))
#define FAILS(x, e) CHECK((errno = 0, (x) == -1 && errno == (e)))
enum { TUN = 1, TAP = 2, BARE = 0x1000, REST = 0x4000, EXCL = 0x8000 };
#define TUNSETIFF 0x400454caul
#define TUNGETIFF 0x800454d2ul
#define TUNSETPERSIST 0x400454cbul
static char name[16];
static int card(const char *as, int flags)
{
    struct ifreq q;
    int f = open("/dev/net/tun", O_RDWR | O_CLOEXEC);
    memset(&q, 0, sizeof q), strcpy(q.ifr_name, as), q.ifr_flags = (short)flags;
    if (f >= 0 && ioctl(f, TUNSETIFF, &q)) { const int e = errno; close(f), errno = e; return -1; }
    strcpy(name, q.ifr_name);
    return f;
}
static int ask(unsigned long what, struct ifreq *q) { int s = socket(AF_INET, SOCK_DGRAM, 0), r = ioctl(s, what, q), e = errno; close(s), errno = e; return r; }
static void address(const char *ip, const char *mask)
{
    struct ifreq q;
    struct sockaddr_in a = {.sin_family = AF_INET};
    memset(&q, 0, sizeof q), strcpy(q.ifr_name, name);
    inet_pton(AF_INET, ip, &a.sin_addr), memcpy(&q.ifr_addr, &a, sizeof a), CHECK(!ask(SIOCSIFADDR, &q));
    inet_pton(AF_INET, mask, &a.sin_addr), memcpy(&q.ifr_addr, &a, sizeof a), CHECK(!ask(SIOCSIFNETMASK, &q));
    CHECK(!ask(SIOCGIFFLAGS, &q)), q.ifr_flags |= IFF_UP, CHECK(!ask(SIOCSIFFLAGS, &q));
}
static int runs(int yes) /* the link is there, or gone: Linux finds out a little later */
{
    struct ifreq q;
    for (int i = 0; i < 300; i++, usleep(10000)) {
        memset(&q, 0, sizeof q), strcpy(q.ifr_name, name);
        if (!ask(SIOCGIFFLAGS, &q) && !(q.ifr_flags & IFF_RUNNING) == !yes) return 1;
    }
    return 0;
}
static unsigned sum(const unsigned char *p, int n, unsigned s) { for (int i = 0; i < n; i++) s += i & 1 ? p[i] : (unsigned)p[i] << 8; return s; }
static void seal(unsigned char *at, unsigned s) { while (s >> 16) s = (s & 0xffff) + (s >> 16); at[0] = (unsigned char)(~s >> 8), at[1] = (unsigned char)~s; }
/* A datagram for UDP goes back to where it came from, its letters in capitals. */
static int answer(unsigned char *ip, int n)
{
    if (n < 28 || ip[0] != 0x45 || ip[9] != 17) return 0;
    unsigned char was[4], port[2];
    memcpy(was, ip + 12, 4), memcpy(ip + 12, ip + 16, 4), memcpy(ip + 16, was, 4), memcpy(port, ip + 20, 2), memcpy(ip + 20, ip + 22, 2), memcpy(ip + 22, port, 2);
    for (int i = 28; i < n; i++) if (ip[i] >= 'a' && ip[i] <= 'z') ip[i] -= 32;
    ip[10] = ip[11] = 0, seal(ip + 10, sum(ip, 20, 0));
    ip[26] = ip[27] = 0, seal(ip + 26, sum(ip + 20, n - 20, sum(ip + 12, 8, 17 + (unsigned)n - 20)));
    return 1;
}
static int hears(int s, const char *what) /* somebody is asked, over the card */
{
    char b[2000];
    struct pollfd p = {s, POLLIN, 0};
    const ssize_t n = poll(&p, 1, 5000) == 1 ? recv(s, b, sizeof b, 0) : -1;
    return n == (ssize_t)strlen(what) && !memcmp(b, what, (size_t)n);
}
static int next(int f, unsigned char *b, int head) /* the next datagram that is for us; other things are said there, too */
{
    for (int tries = 0; tries < 50; tries++) {
        struct pollfd p = {f, POLLIN, 0};
        if (poll(&p, 1, 5000) != 1) return -1;
        const int n = (int)read(f, b, 4000);
        if (n < 0 || (n > head + 28 && b[head] == 0x45 && b[head + 9] == 17 && b[head + 16] == 10)) return n;
    }
    return -1;
}

int main(void)
{
    static unsigned char b[4000];
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(7777)};
    struct ifreq q;
    int f, s;
    alarm(60);
    if (getuid() || (access("/dev/net/tun", F_OK))) return printf("tunnel: not here\n"), 0;
    if (syscall(272, 0x40000000) /* unshare, CLONE_NEWNET */) return printf("tunnel: no network of my own\n"), 0;
    /* Datagrams, with nothing before them. */
    CHECK((f = card("", TUN | BARE)) >= 0 && !strcmp(name, "tun0"));
    if (f < 0) return 1;
    FAILS(card("tun0", TUN | BARE), EBUSY);
    FAILS(card("lo", TUN), EINVAL);
    address("10.9.8.1", "255.255.255.0");
    memset(&q, 0, sizeof q), CHECK(!ioctl(f, TUNGETIFF, &q) && !strcmp(q.ifr_name, "tun0") && (q.ifr_flags & 0x1fff) == (TUN | BARE));
    CHECK(!ask(SIOCGIFFLAGS, &q) && (q.ifr_flags & (IFF_UP | IFF_POINTOPOINT | IFF_NOARP | IFF_RUNNING)) == (IFF_UP | IFF_POINTOPOINT | IFF_NOARP | IFF_RUNNING) && !(q.ifr_flags & IFF_BROADCAST));
    CHECK(!ask(SIOCGIFHWADDR, &q) && q.ifr_hwaddr.sa_family == 65534);
    s = socket(AF_INET, SOCK_DGRAM, 0), inet_pton(AF_INET, "10.9.8.77", &to.sin_addr);
    CHECK(!connect(s, (struct sockaddr *)&to, sizeof to) && send(s, "is anybody there", 16, 0) == 16);
    int n = next(f, b, 0);
    CHECK(n == 44 && answer(b, n) && write(f, b, (size_t)n) == n && hears(s, "IS ANYBODY THERE"));
    const char *big = memset(calloc(1, 1473), 'x', 1472); /* as much as there is room for */
    CHECK(send(s, big, 1472, 0) == 1472 && (n = next(f, b, 0)) == 1500 && answer(b, n) && b[1499] == 'X');
    fcntl(f, F_SETFL, O_NONBLOCK);
    while (read(f, b, sizeof b) > 0) {}
    CHECK(errno == EAGAIN);
    FAILS(write(f, "\x11nothing that one knows", 20), EINVAL);
    /* It stays for the next one, if that is wanted; and else it goes with the last who has it. */
    CHECK(!ioctl(f, TUNSETPERSIST, 1) && !close(f));
    CHECK(runs(0));
    FAILS(card("tun0", TAP), EINVAL);
    CHECK((f = card("tun0", TUN)) >= 0 && runs(1)); /* now with four bytes that say what it is */
    CHECK(send(s, "once more", 9, 0) == 9 && (n = next(f, b, 4)) == 41 && !b[0] && !b[1] && b[2] == 8 && !b[3] && answer(b + 4, n - 4) && write(f, b, (size_t)n) == n && hears(s, "ONCE MORE"));
    CHECK(!ioctl(f, TUNSETPERSIST, 0) && !close(f)), close(s);
    FAILS(ask(SIOCGIFFLAGS, &q), ENODEV);
    /* Whole frames: who has that address is asked first. With virtio's words, and a checksum that is left to the other end. */
    CHECK((f = card("wire%d", TAP | BARE | REST)) >= 0 && !strcmp(name, "wire0"));
    address("10.9.7.1", "255.255.255.0");
    s = socket(AF_INET, SOCK_DGRAM, 0), inet_pton(AF_INET, "10.9.7.5", &to.sin_addr);
    if (!fork()) {
        for (;;) {
            n = (int)read(f, b, sizeof b);
            unsigned char *e = b + 10, *a = e + 14, mac[6] = {2, 1, 2, 3, 4, 5};
            if (n < 24) _exit(1);
            if (e[12] == 8 && e[13] == 6 && a[7] == 1 && !memcmp(a + 24, &to.sin_addr, 4)) {
                memcpy(a + 18, a + 8, 10), memcpy(a + 8, mac, 6), memcpy(a + 14, &to.sin_addr, 4), a[7] = 2, memcpy(e, e + 6, 6), memcpy(e + 6, mac, 6);
                if (write(f, b, (size_t)n) != n) _exit(2);
            } else if (e[12] == 8 && !e[13] && !memcmp(e, mac, 6) && answer(a, n - 24)) {
                const unsigned part = sum(a + 12, 8, 17 + (unsigned)(n - 24) - 20);
                memcpy(e, e + 6, 6), memcpy(e + 6, mac, 6), memset(b, 0, 10);
                b[0] = 1, b[6] = 34, b[8] = 6; /* from there on, and into that place */
                seal(a + 26, part), a[26] = (unsigned char)~a[26], a[27] = (unsigned char)~a[27];
                if (write(f, b, (size_t)n) != n) _exit(3);
                _exit(0);
            }
        }
    }
    CHECK(!connect(s, (struct sockaddr *)&to, sizeof to) && send(s, "over the wire", 13, 0) == 13 && hears(s, "OVER THE WIRE"));
    int st;
    CHECK(wait(&st) > 0 && !st);
    CHECK(!close(f) && !close(s));
    strcpy(q.ifr_name, "wire0"), FAILS(ask(SIOCGIFFLAGS, &q), ENODEV);
    if (!failed) printf("tunnel: ok\n");
    return failed != 0;
}
