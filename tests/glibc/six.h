/* IPv6 where the C library has little of it: mcc's (see lacks.h) has the addresses and the calls that turn them into text. The numbers are Linux's. */
#include <netinet/in.h>
#if __has_include(<ifaddrs.h>) && __has_include(<netinet/icmp6.h>)
#include <ifaddrs.h>
#include <netinet/icmp6.h>
#else
#include <arpa/inet.h>
#include <net/if.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
enum { IPV6_UNICAST_HOPS = 16, IPV6_JOIN_GROUP = 20, IPV6_LEAVE_GROUP, IPV6_MTU = 24, IPV6_V6ONLY = 26, IPV6_RECVPKTINFO = 49, IPV6_PKTINFO, IPV6_RECVHOPLIMIT, IPV6_HOPLIMIT };
enum { ICMP6_FILTER = 1, ICMP6_ECHO_REQUEST = 128, ICMP6_ECHO_REPLY };
struct ipv6_mreq {
    struct in6_addr ipv6mr_multiaddr;
    unsigned ipv6mr_interface;
};
struct in6_pktinfo {
    struct in6_addr ipi6_addr;
    unsigned ipi6_ifindex;
};
struct icmp6_hdr {
    uint8_t icmp6_type, icmp6_code;
    uint16_t icmp6_cksum, icmp6_id, icmp6_seq;
};
struct icmp6_filter {
    uint32_t icmp6_filt[8];
};
#define ICMP6_FILTER_SETBLOCKALL(f)  memset(f, 0xff, sizeof(struct icmp6_filter))
#define ICMP6_FILTER_SETPASS(t, f)   ((f)->icmp6_filt[(t) >> 5] &= ~(1u << ((t) & 31)))
#define IN6_IS_ADDR_LINKLOCAL(a)     ((a)->s6_addr[0] == 0xfe && ((a)->s6_addr[1] & 0xc0) == 0x80)
#define IN6_IS_ADDR_LOOPBACK(a)      (!memcmp((a)->s6_addr, (uint8_t[16]){[15] = 1}, 16))
struct ifaddrs { /* as much of it as is asked for: IPv6's addresses, as /proc says them */
    struct ifaddrs *ifa_next;
    char *ifa_name, name[16];
    struct sockaddr *ifa_addr;
    struct sockaddr_in6 at;
};
static inline void freeifaddrs(struct ifaddrs *a)
{
    for (struct ifaddrs *next; a; a = next) next = a->ifa_next, free(a);
}
static inline int getifaddrs(struct ifaddrs **all)
{
    char line[128];
    FILE *f = fopen("/proc/net/if_inet6", "r");
    *all = 0;
    if (!f) return -1;
    while (fgets(line, sizeof line, f)) {
        struct ifaddrs *a = calloc(1, sizeof *a);
        unsigned b, card;
        if (!a) break;
        for (int i = 0; i < 16; i++) sscanf(line + 2 * i, "%2x", &b), a->at.sin6_addr.s6_addr[i] = (unsigned char)b;
        sscanf(line + 32, " %x %*x %*x %*x %15s", &card, a->name);
        a->at.sin6_family = AF_INET6;
        if (IN6_IS_ADDR_LINKLOCAL(&a->at.sin6_addr)) a->at.sin6_scope_id = card;
        a->ifa_name = a->name, a->ifa_addr = (struct sockaddr *)&a->at, a->ifa_next = *all, *all = a;
    }
    fclose(f);
    return 0;
}
#endif
