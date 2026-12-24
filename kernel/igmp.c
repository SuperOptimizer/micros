/* IPv4's way to tell routers and switches which groups a machine listens to (IGMP): the third version's reports (RFC 3376), or the second's (2236) for as
   long as somebody asks in that way. When a group is joined or left it is said, and when a router asks. IPv6's is in ndp.c; who is in which: ifaces.c. */
#include "k.h"

enum { QUERY = 0x11, FIRST = 0x12, SECOND = 0x16, LEAVE = 0x17, THIRD = 0x22, IS = 2, OUT = 3, IN = 4, MOST = 32 };
#define NODES   ip4(0xe0000001)
#define ROUTERS ip4(0xe0000002)
#define REPORTS ip4(0xe0000016)
static atomic_ulong older[NET_MOST + 1]; /* until then a card's network is one of the second version's; the last bit: of the first's */

static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8), p[1] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v) { put16(p, v >> 16), put16(p + 2, v); }
static void say(const NetIf *i, Ip dst, uint8_t *m, size_t len)
{
    const uint32_t to = (uint32_t)dst;
    uint8_t f[14 + 24 + 8 + 8 * MOST] = {1, 0, 0x5e, (uint8_t)(to >> 16) & 127, (uint8_t)(to >> 8), (uint8_t)to}, *ip = f + 14;
    memcpy(f + 6, i->nic->mac, 6), put16(f + 12, 0x0800);
    ip[0] = 0x46, ip[1] = 0xc0, put16(ip + 2, (uint32_t)(24 + len)), put16(ip + 6, 0x4000), ip[8] = 1, ip[9] = 2;
    put32(ip + 12, net_card_ip4(i->index)), put32(ip + 16, to);
    put32(ip + 20, 0x94040000); /* every router is to look at this, although it is not sent to it */
    put16(ip + 10, net_fold(net_sum(ip, 24, 0)));
    put16(m + 2, 0), put16(m + 2, net_fold(net_sum(m, len, 0)));
    memcpy(ip + 24, m, len);
    net_frame(i->nic, f, 14 + 24 + len);
}
static void tell(const NetIf *i, const Ip *g, int n, uint8_t how)
{
    uint8_t m[8 + 8 * MOST] = {THIRD};
    const uint64_t old = atomic_load(&older[i->index]);
    if (now_ns() < old) {
        for (int k = 0; k < n; k++) {
            uint8_t s[8] = {how == OUT ? LEAVE : old & 1 ? FIRST : SECOND};
            put32(s + 4, (uint32_t)g[k]);
            if (how != OUT || !(old & 1)) say(i, how == OUT ? ROUTERS : g[k], s, 8);
        }
        return;
    }
    put16(m + 6, (uint32_t)n);
    for (int k = 0; k < n; k++) m[8 + 8 * k] = how, put32(m + 12 + 8 * k, (uint32_t)g[k]);
    say(i, REPORTS, m, 8 + 8u * (unsigned)n);
}
void igmp_member(int card, Ip group, bool in)
{
    NetIf i;
    if (!is4(group) || group == NODES || card < 2 || !net_if(card, &i) || !i.on || !i.link) return;
    tell(&i, &group, 1, in ? IN : OUT);
}
void igmp_in(Nic *n, const uint8_t *m, size_t len) /* in an interrupt */
{
    NetIf i;
    if (len < 8 || m[0] != QUERY || net_fold(net_sum(m, len, 0)) || !net_if(n->index, &i)) return;
    if (len < 12) atomic_store(&older[n->index], ((now_ns() + 400000000000) & ~1ull) | !m[1]);
    const Ip about = ip4((uint32_t)m[4] << 24 | (uint32_t)m[5] << 16 | (uint32_t)m[6] << 8 | m[7]);
    Ip g[MOST], one;
    int count = 0, at;
    for (int k = 0; count < MOST && net_group(k, &one, &at); k++)
        if (at == n->index && is4(one) && one != NODES && (ip_any(about) || about == one)) g[count++] = one;
    if (count) tell(&i, g, count, IS);
}
