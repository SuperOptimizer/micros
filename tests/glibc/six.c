/* IPv6 within the machine: what its sockets have that IPv4's have not. One socket for both (and one only for IPv6 beside one for IPv4), addresses that
   mean something only with a card, groups, echo requests, what comes beside a message, and what /proc and netlink say. The streams and
   datagrams themselves are net.c's ("net six"). As the first program there is: also that a router gave an address, and what the machine there answers (six.py). */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include "six.h"

#define CHECK(x) \
    do { \
        if (!(x)) { \
            printf("six: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno); \
            exit(1); \
        } \
    } while (0)
#define SA(a) (struct sockaddr *)&(a), sizeof(a)
static struct sockaddr_in6 at(const char *ip, int port, unsigned card)
{
    struct sockaddr_in6 a = {.sin6_family = AF_INET6, .sin6_port = htons((uint16_t)port), .sin6_scope_id = card};
    CHECK(inet_pton(AF_INET6, ip, &a.sin6_addr) == 1);
    return a;
}
static struct sockaddr_in at4(const char *ip, int port)
{
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    CHECK(inet_pton(AF_INET, ip, &a.sin_addr) == 1);
    return a;
}
static int port_of(int fd)
{
    struct sockaddr_in6 a;
    socklen_t l = sizeof a;
    CHECK(!getsockname(fd, (struct sockaddr *)&a, &l));
    return ntohs(a.sin6_port);
}
static int sock(int family, int type)
{
    int s = socket(family, type, 0);
    CHECK(s >= 0);
    return s;
}
static void set(int s, int opt, int v) { CHECK(!setsockopt(s, IPPROTO_IPV6, opt, &v, sizeof v)); }
static bool is(const struct in6_addr *a, const char *text)
{
    struct in6_addr b;
    CHECK(inet_pton(AF_INET6, text, &b) == 1);
    return !memcmp(a, &b, sizeof b);
}

static void both(void) /* one socket for IPv4 and IPv6, and two that share a port because one is only for the one */
{
    int ls = sock(AF_INET6, SOCK_STREAM), c = sock(AF_INET, SOCK_STREAM), v = -1, four, six;
    struct sockaddr_in6 any = at("::", 0, 0), who, me;
    socklen_t l = sizeof v;
    CHECK(!getsockopt(ls, IPPROTO_IPV6, IPV6_V6ONLY, &v, &l) && !v);
    CHECK(!bind(ls, SA(any)) && !listen(ls, 5));
    int port = port_of(ls), s;
    struct sockaddr_in a = at4("127.0.0.1", port);
    CHECK((four = sock(AF_INET, SOCK_STREAM)) >= 0 && bind(four, SA(a)) < 0 && errno == EADDRINUSE);
    CHECK(!connect(c, SA(a)));
    l = sizeof who;
    CHECK((s = accept(ls, (struct sockaddr *)&who, &l)) >= 0 && l == sizeof who && who.sin6_family == AF_INET6 && is(&who.sin6_addr, "::ffff:127.0.0.1"));
    CHECK(!getsockname(s, (struct sockaddr *)&me, &l) && is(&me.sin6_addr, "::ffff:127.0.0.1") && ntohs(me.sin6_port) == port);
    CHECK(write(c, "four", 4) == 4 && read(s, &v, 4) == 4 && !memcmp(&v, "four", 4) && !close(s) && !close(c));
    who = at("::ffff:127.0.0.1", port, 0); /* the other way round: IPv4 through a socket of IPv6's */
    c = sock(AF_INET6, SOCK_STREAM);
    CHECK(!connect(c, SA(who)) && (s = accept(ls, NULL, NULL)) >= 0 && !close(s) && !close(c));
    who = at("::", port, 0); /* nowhere: here */
    c = sock(AF_INET6, SOCK_STREAM);
    CHECK(!connect(c, SA(who)) && (s = accept(ls, NULL, NULL)) >= 0 && !getpeername(s, (struct sockaddr *)&me, &l) && is(&me.sin6_addr, "::1") && !close(s) && !close(c) && !close(ls) && !close(four));

    six = sock(AF_INET6, SOCK_STREAM), four = sock(AF_INET, SOCK_STREAM);
    set(six, IPV6_V6ONLY, 1);
    CHECK(!bind(six, SA(any)) && !listen(six, 5));
    port = port_of(six), a = at4("0.0.0.0", port);
    CHECK(!bind(four, SA(a)) && !listen(four, 5));
    v = 0;
    CHECK(setsockopt(six, IPPROTO_IPV6, IPV6_V6ONLY, &v, sizeof v) < 0 && errno == EINVAL);
    a = at4("127.0.0.1", port), who = at("::1", port, 0);
    int c4 = sock(AF_INET, SOCK_STREAM), c6 = sock(AF_INET6, SOCK_STREAM);
    CHECK(!connect(c4, SA(a)) && !connect(c6, SA(who)));
    l = sizeof who;
    CHECK((s = accept(four, (struct sockaddr *)&who, &l)) >= 0 && l == sizeof(struct sockaddr_in) && who.sin6_family == AF_INET && !close(s));
    CHECK((s = accept(six, NULL, NULL)) >= 0 && !close(s) && !close(four) && !close(six) && !close(c4) && !close(c6));

    int u = sock(AF_INET6, SOCK_DGRAM), w = sock(AF_INET, SOCK_DGRAM); /* datagrams, too */
    CHECK(!bind(u, SA(any)));
    a = at4("127.0.0.1", port_of(u));
    CHECK(sendto(w, "x", 1, 0, SA(a)) == 1);
    l = sizeof who;
    CHECK(recvfrom(u, &v, 4, 0, (struct sockaddr *)&who, &l) == 1 && is(&who.sin6_addr, "::ffff:127.0.0.1") && sendto(u, "yz", 2, 0, (struct sockaddr *)&who, l) == 2 && recv(w, &v, 4, 0) == 2);
    CHECK(connect(u, SA((struct sockaddr_in6){0})) == 0 && !close(u) && !close(w));
    s = sock(AF_INET6, SOCK_STREAM);
    CHECK(connect(s, SA(a)) < 0 && errno == EAFNOSUPPORT && bind(s, (struct sockaddr *)&any, 16) < 0 && errno == EINVAL && !close(s));
    s = sock(AF_INET, SOCK_STREAM);
    CHECK(setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, &v, sizeof v) < 0 && errno == ENOPROTOOPT && !close(s));
}
static void beside(void) /* what is said beside a datagram: where it was sent; and from where it is to go */
{
    int s = sock(AF_INET6, SOCK_DGRAM), c = sock(AF_INET6, SOCK_DGRAM), v;
    struct sockaddr_in6 any = at("::", 0, 0), to, from;
    CHECK(!bind(s, SA(any)));
    set(s, IPV6_RECVPKTINFO, 1);
    to = at("::1", port_of(s), 0);
    char b[8], ctl[CMSG_SPACE(sizeof(struct in6_pktinfo))] = {0};
    struct iovec io = {"abc", 3};
    struct msghdr m = {.msg_name = &to, .msg_namelen = sizeof to, .msg_iov = &io, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = sizeof ctl};
    struct cmsghdr *h = CMSG_FIRSTHDR(&m);
    struct in6_pktinfo p = {.ipi6_addr = to.sin6_addr};
    h->cmsg_level = IPPROTO_IPV6, h->cmsg_type = IPV6_PKTINFO, h->cmsg_len = CMSG_LEN(sizeof p), memcpy(CMSG_DATA(h), &p, sizeof p);
    CHECK(sendmsg(c, &m, 0) == 3);
    memset(ctl, 0, sizeof ctl);
    io = (struct iovec){b, sizeof b}, m.msg_name = &from, m.msg_namelen = sizeof from, m.msg_controllen = sizeof ctl;
    CHECK(recvmsg(s, &m, 0) == 3 && m.msg_namelen == sizeof from && (h = CMSG_FIRSTHDR(&m)) && h->cmsg_level == IPPROTO_IPV6 && h->cmsg_type == IPV6_PKTINFO);
    memcpy(&p, CMSG_DATA(h), sizeof p);
    CHECK(is(&p.ipi6_addr, "::1") && p.ipi6_ifindex == 1 && is(&from.sin6_addr, "::1"));
    p.ipi6_addr = at("2001:db8:77::7", 0, 0).sin6_addr, p.ipi6_ifindex = 0, memcpy(CMSG_DATA(h), &p, sizeof p); /* not ours */
    io = (struct iovec){"abc", 3}, m.msg_name = &to, m.msg_namelen = sizeof to;
    CHECK(sendmsg(c, &m, 0) < 0 && errno == EINVAL);
    to = at("::1", 9, 0); /* nobody there */
    CHECK(!connect(c, SA(to)) && send(c, "x", 1, 0) == 1 && poll(&(struct pollfd){c, POLLIN, 0}, 1, 2000) == 1 && recv(c, b, 1, 0) < 0 && errno == ECONNREFUSED);
    to = at("2001:db8:77::7", 9, 0); /* no way there */
    v = connect(c, SA(to));
    CHECK((v < 0 && errno == ENETUNREACH) || !v);
    to = at("fe80::1", 9, 0); /* at which card? */
    CHECK(connect(c, SA(to)) < 0 && errno == EINVAL && !close(s) && !close(c));
}
static int echo(int s, const struct sockaddr_in6 *to, unsigned short seq, struct sockaddr_in6 *from) /* the answer's sequence number, or -1 */
{
    struct icmp6_hdr q = {.icmp6_type = ICMP6_ECHO_REQUEST, .icmp6_seq = htons(seq)}, a;
    socklen_t l = sizeof *from;
    if (sendto(s, &q, sizeof q, 0, (const struct sockaddr *)to, sizeof *to) != sizeof q) return -1;
    if (poll(&(struct pollfd){s, POLLIN, 0}, 1, 3000) != 1 || recvfrom(s, &a, sizeof a, 0, (struct sockaddr *)from, &l) != sizeof a) return -1;
    return a.icmp6_type == ICMP6_ECHO_REPLY ? ntohs(a.icmp6_seq) : -1;
}
static void echoes(void)
{
    struct sockaddr_in6 to = at("::1", 0, 0), from;
    int s = socket(AF_INET6, SOCK_DGRAM, IPPROTO_ICMPV6), r = socket(AF_INET6, SOCK_RAW, IPPROTO_ICMPV6);
    CHECK(s >= 0 && r >= 0);
    struct icmp6_filter f;
    ICMP6_FILTER_SETBLOCKALL(&f);
    ICMP6_FILTER_SETPASS(ICMP6_ECHO_REQUEST, &f);
    CHECK(!setsockopt(r, IPPROTO_ICMPV6, ICMP6_FILTER, &f, sizeof f));
    set(r, IPV6_RECVHOPLIMIT, 1), set(s, IPV6_UNICAST_HOPS, 77);
    CHECK(echo(s, &to, 5, &from) == 5 && is(&from.sin6_addr, "::1"));
    struct icmp6_hdr h;
    char ctl[CMSG_SPACE(4)];
    struct iovec io = {&h, sizeof h};
    struct msghdr m = {.msg_iov = &io, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = sizeof ctl};
    CHECK(recvmsg(r, &m, 0) == sizeof h && h.icmp6_type == ICMP6_ECHO_REQUEST && ntohs(h.icmp6_seq) == 5); /* what was asked, without a head before it, and not the answer */
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    int v = 0;
    CHECK(c && c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_HOPLIMIT && (memcpy(&v, CMSG_DATA(c), 4), v == 77));
    CHECK(recv(r, &h, sizeof h, MSG_DONTWAIT) < 0 && errno == EAGAIN && !close(s) && !close(r));
}
static bool in_file(const char *file, const char *what)
{
    static char t[65536];
    FILE *f = fopen(file, "r");
    CHECK(f);
    t[fread(t, 1, sizeof t - 1, f)] = 0;
    fclose(f);
    return strstr(t, what);
}
static void told(void)
{
    int s = sock(AF_INET6, SOCK_STREAM), u = sock(AF_INET6, SOCK_DGRAM);
    struct sockaddr_in6 a = at("::1", 0, 0), any = at("::", 0, 0);
    char w[80];
    CHECK(!bind(s, SA(a)) && !listen(s, 1) && !bind(u, SA(any)));
    snprintf(w, sizeof w, "00000000000000000000000001000000:%04X 00000000000000000000000000000000:0000 0A", port_of(s));
    CHECK(in_file("/proc/net/tcp6", w) && !in_file("/proc/net/tcp", w + 24));
    snprintf(w, sizeof w, "00000000000000000000000000000000:%04X 00000000000000000000000000000000:0000 07", port_of(u));
    CHECK(in_file("/proc/net/udp6", w));
    CHECK(in_file("/proc/net/if_inet6", "00000000000000000000000000000001 01 80 10 80       lo\n"));
    CHECK(in_file("/proc/sys/net/ipv6/conf/lo/disable_ipv6", "0") && in_file("/proc/sys/net/ipv6/bindv6only", "0"));
    struct ifaddrs *all, *i;
    CHECK(!getifaddrs(&all));
    for (i = all; i && !(i->ifa_addr && i->ifa_addr->sa_family == AF_INET6 && IN6_IS_ADDR_LOOPBACK(&((struct sockaddr_in6 *)i->ifa_addr)->sin6_addr)); i = i->ifa_next) {}
    CHECK(i && !strcmp(i->ifa_name, "lo"));
    freeifaddrs(all);
    CHECK(!close(s) && !close(u));
}
static void wire(void)
{
    char t[INET6_ADDRSTRLEN], b[16];
    struct sockaddr_in6 me = {0}, link = {0}, from, to = at("2001:db8:6::2", 7778, 0);
    unsigned card = 0;
    for (int tries = 0; tries < 100 && (!me.sin6_family || !link.sin6_family); tries++) { /* a router says what the network is called, and an address is tried for a second */
        struct ifaddrs *all;
        CHECK(!getifaddrs(&all));
        for (struct ifaddrs *i = all; i; i = i->ifa_next) {
            if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET6) continue;
            struct sockaddr_in6 *a = (struct sockaddr_in6 *)i->ifa_addr;
            int probe = sock(AF_INET6, SOCK_DGRAM); /* (not before it is ours) */
            bool ours = !bind(probe, (struct sockaddr *)a, sizeof *a);
            close(probe);
            if (ours && IN6_IS_ADDR_LINKLOCAL(&a->sin6_addr)) link = *a, card = if_nametoindex(i->ifa_name);
            if (ours && a->sin6_addr.s6_addr[0] == 0x20) me = *a;
        }
        freeifaddrs(all);
        usleep(100000);
    }
    CHECK(me.sin6_family && link.sin6_family && link.sin6_scope_id == card);
    printf("six: we are %s\n", inet_ntop(AF_INET6, &me.sin6_addr, t, sizeof t));
    CHECK(in_file("/proc/net/ipv6_route", "00000000000000000000000000000000 00 00000000000000000000000000000000 00 fe80000000000000"));

    int s = socket(AF_INET6, SOCK_DGRAM, IPPROTO_ICMPV6), u = sock(AF_INET6, SOCK_DGRAM), one = 1;
    struct sockaddr_in6 away = at("2001:db8:ffff::1", 0, 0), near = at("2001:db8:6::2", 0, 0), router = at("fe80::1", 0, card);
    CHECK(echo(s, &near, 1, &from) == 1 && echo(s, &away, 2, &from) == 2 && is(&from.sin6_addr, "2001:db8:ffff::1") && echo(s, &router, 3, &from) == 3 && from.sin6_scope_id == card);
    CHECK(echo(s, &link, 4, &from) == 4 && from.sin6_scope_id == card); /* ourselves */
    CHECK(sendto(u, "marco", 5, 0, SA(to)) == 5 && poll(&(struct pollfd){u, POLLIN, 0}, 1, 3000) == 1 && recv(u, b, sizeof b, 0) == 4 && !memcmp(b, "polo", 4));
    to.sin6_port = htons(7779); /* nobody there, says ICMP */
    CHECK(!connect(u, SA(to)) && send(u, "x", 1, 0) == 1 && poll(&(struct pollfd){u, POLLIN, 0}, 1, 3000) == 1 && recv(u, b, 1, 0) < 0 && errno == ECONNREFUSED);

    /* datagrams that go in pieces, there and back; on the way beyond the router in smaller ones, once it has said so */
    static unsigned char big[20000], back[sizeof big + 1];
    for (size_t i = 0; i < sizeof big; i++) big[i] = (unsigned char)(i * 7 + (i >> 8));
    for (int far = 0; far < 2; far++) {
        struct sockaddr_in6 peer = at(far ? "2001:db8:ffff::2" : "2001:db8:6::2", 7781, 0);
        static const int sizes[] = {1453, 3000, 20000};
        for (int k = 0; k < 3; k++) {
            int p = sock(AF_INET6, SOCK_DGRAM), n = sizes[k], tries = 0;
            do CHECK(sendto(p, big, (size_t)n, 0, SA(peer)) == n);
            while (poll(&(struct pollfd){p, POLLIN, 0}, 1, 1000) != 1 && ++tries < 5);
            CHECK(recv(p, back, sizeof back, 0) == n);
            for (int i = 0; i < n; i++) CHECK(back[i] == (big[i] ^ 0x5a));
            CHECK(poll(&(struct pollfd){p, POLLIN, 0}, 1, 50) == 0 && !close(p));
        }
    }

    /* a group: nothing before it is joined; the peer sends to it what it is asked to */
    int g = sock(AF_INET6, SOCK_DGRAM), g2 = sock(AF_INET6, SOCK_DGRAM);
    struct sockaddr_in6 any = at("::", 5007, 0), group = at("ff02::1:7", 5007, card), ask = at("2001:db8:6::2", 7780, 0);
    struct ipv6_mreq q = {.ipv6mr_multiaddr = group.sin6_addr, .ipv6mr_interface = card};
    CHECK(!setsockopt(g, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) && !bind(g, SA(any)));
    CHECK(sendto(g2, "?", 1, 0, SA(ask)) == 1 && poll(&(struct pollfd){g, POLLIN, 0}, 1, 500) == 0);
    CHECK(!setsockopt(g, IPPROTO_IPV6, IPV6_JOIN_GROUP, &q, sizeof q) && setsockopt(g, IPPROTO_IPV6, IPV6_JOIN_GROUP, &q, sizeof q) < 0 && errno == EADDRINUSE);
    CHECK(sendto(g2, "?", 1, 0, SA(ask)) == 1 && poll(&(struct pollfd){g, POLLIN, 0}, 1, 3000) == 1 && recv(g, b, sizeof b, 0) == 5 && !memcmp(b, "group", 5));
    CHECK(sendto(g2, "own", 3, 0, SA(group)) == 3 && poll(&(struct pollfd){g, POLLIN, 0}, 1, 3000) == 1 && recv(g, b, sizeof b, 0) == 3); /* and what we send there ourselves */
    CHECK(!setsockopt(g, IPPROTO_IPV6, IPV6_LEAVE_GROUP, &q, sizeof q) && setsockopt(g, IPPROTO_IPV6, IPV6_LEAVE_GROUP, &q, sizeof q) < 0 && errno == EADDRNOTAVAIL);
    CHECK(sendto(g2, "?", 1, 0, SA(ask)) == 1 && poll(&(struct pollfd){g, POLLIN, 0}, 1, 500) == 0);

    /* a stream there and back, of which the peer turns every byte round; on the way beyond the router frames may be only 1300 bytes long, as it says when one is longer */
    static unsigned char out[400000], in[sizeof out + 1];
    for (int far = 0; far < 2; far++) {
        struct sockaddr_in6 peer = at(far ? "2001:db8:ffff::1" : "2001:db8:6::2", 7777, 0);
        int c = sock(AF_INET6, SOCK_STREAM), mtu = 0;
        socklen_t l = sizeof mtu;
        struct timeval patience = {20, 0};
        CHECK(!setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &patience, sizeof patience) && !connect(c, SA(peer)));
        for (size_t i = 0; i < sizeof out; i++) out[i] = (unsigned char)(i * 31 + (i >> 9) + (size_t)far);
        size_t sent = 0, got = 0;
        while (got < sizeof out) {
            struct pollfd p = {c, POLLIN | (sent < sizeof out ? POLLOUT : 0), 0};
            CHECK(poll(&p, 1, 30000) == 1);
            ssize_t n;
            if (p.revents & POLLOUT) {
                CHECK((n = send(c, out + sent, sizeof out - sent, MSG_DONTWAIT)) > 0 || errno == EAGAIN);
                if (n > 0 && (sent += (size_t)n) == sizeof out) CHECK(!shutdown(c, SHUT_WR));
            }
            if (!(p.revents & POLLIN)) continue;
            CHECK((n = read(c, in + got, sizeof in - got)) > 0);
            got += (size_t)n;
        }
        CHECK(read(c, in + got, 1) == 0);
        for (size_t i = 0; i < sizeof out; i++) CHECK(in[i] == (out[i] ^ 0x5a));
        CHECK(!getsockopt(c, IPPROTO_IPV6, IPV6_MTU, &mtu, &l) && mtu == (far ? 1300 : 1500) && !close(c));
    }
    int c = sock(AF_INET6, SOCK_STREAM);
    to.sin6_port = htons(7);
    CHECK(connect(c, SA(to)) < 0 && errno == ECONNREFUSED && !close(c));
    CHECK(in_file("/proc/net/pnp", "nameserver 2001:db8:6::53\n"));
    printf("six: wire ok\n");
}

int main(void)
{
    both();
    beside();
    echoes();
    told();
    if (getpid() == 1) wire();
    printf("six: ok\n");
    return 0;
}
