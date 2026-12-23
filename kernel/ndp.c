/* What IPv6 has besides what IPv4 has: neighbours are asked for by ICMP and not by ARP, a new address is tried before it is used, and routers say
   what the network's numbers are, from which a machine makes its own address (RFC 4861, 4862, 8106); and its ICMP (4443), and that switches are
   told which groups we listen to (3810). The addresses themselves, and who may use them when, are in ifaces.c.

   Nothing on the command line: a card that is in use has an address of its own, and what a router says is done unless /proc/sys/net/ipv6 has it that
   programs do so themselves (systemd-networkd does). Addresses are made of the card's own number (EUI-64); there are no temporary ones.
   Where a router says that somebody else is nearer (a redirect), that is not listened to. */
#include "k.h"

enum { UNREACHABLE = 1, TOO_BIG = 2, ECHO = 128, ECHOED = 129, QUERY = 130, FIND_ROUTER = 133, ROUTER = 134, WHO = 135, ME = 136, GROUPS = 143, ICMP = 58,
       FROM = 1, TO = 2, PREFIX = 3, MTU = 5, NAMES = 25, /* options */
       REPLACE = 0x100, CREATE = 0x400, BY_KERNEL = 2, BY_ROUTER = 9 /* a route; an address: 2 */, ONLINK = 4, MAIN = 254 };
#define SEC 1000000000ull
#define ALL_ROUTERS ((Ip)0xff02 << 112 | 2)
#define ALL_NODES   ((Ip)0xff02 << 112 | 1)
#define TELL_GROUPS ((Ip)0xff02 << 112 | 0x16)

static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t get32(const uint8_t *p) { return (uint32_t)get16(p) << 16 | get16(p + 2); }
static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8), p[1] = (uint8_t)v; }
static Ip about(Ip whose, int card) { return ip_on((Ip)0xff02 << 112 | (Ip)0x1ff << 24 | ((uint32_t)whose & 0xffffff), card); } /* the group of those who have an address like that */
Ip ndp_own(const Nic *n, Ip net)
{
    const uint8_t *m = n->mac;
    uint64_t v = (uint64_t)(m[0] ^ 2) << 56 | (uint64_t)m[1] << 48 | (uint64_t)m[2] << 40 | 0xfffeull << 24 | (uint64_t)m[3] << 16 | (uint64_t)m[4] << 8 | m[5];
    return (net >> 64 << 64) | v;
}
static void say(Nic *n, const uint8_t *mac, Ip src, Ip dst, uint8_t *m, size_t len) /* its checksum is put in */
{
    put16(m + 2, 0), put16(m + 2, net_fold(net_sum(m, len, net_pseudo(src, dst, ICMP, len))));
    net_via(mac ? n : nullptr, mac, src, dst, ICMP, 255, m, len);
}
void ndp_ask(Nic *n, Ip src, Ip whose, const uint8_t *mac)
{
    uint8_t m[32] = {WHO}, to[6] = {0x33, 0x33, 0xff, (uint8_t)(whose >> 16), (uint8_t)(whose >> 8), (uint8_t)whose};
    ip_store(m + 8, ip_bare(whose));
    m[24] = FROM, m[25] = 1, memcpy(m + 26, n->mac, 6);
    say(n, mac ? mac : to, src, mac ? whose : about(whose, n->index), m, src ? 32 : 24);
}

/* ---- groups: said when one is joined or left, and when a router asks ---- */

static void groups_say(int card, Ip src, const Ip *g, int n, uint8_t how)
{
    uint8_t m[8 + 8 + 20 * 16] = {ICMP, 0, 5, 2, 0, 0, 1, 0, GROUPS}, *r = m + 8; /* first: every router is to look at this, although it is not sent to it */
    size_t len = 8 + 20u * (unsigned)n;
    put16(r + 6, (uint32_t)n);
    for (int i = 0; i < n; i++) r[8 + 20 * i] = how, ip_store(r + 12 + 20 * i, ip_bare(g[i]));
    Ip to = ip_on(TELL_GROUPS, card);
    put16(r + 2, net_fold(net_sum(r, len, net_pseudo(src, to, ICMP, len))));
    net_via(nullptr, nullptr, src, to, 0, 1, m, 8 + len);
}
static Ip link_src(int card) { return net_src(ip_on(ALL_NODES, card)); } /* (0 if there is none yet: so it may be) */
void ndp_member(int card, Ip group, bool in)
{
    NetIf i;
    if (is4(group) || card < 2 || !net_if(card, &i) || !i.on || !i.link) return;
    groups_say(card, link_src(card), &group, 1, in ? 4 : 3); /* CHANGE_TO_EXCLUDE (nobody), CHANGE_TO_INCLUDE (nobody) */
}
static void groups_all(int card)
{
    enum { MOST = 16 };
    Ip g[MOST], one;
    NetAddr a;
    int n = 0, at;
    for (int i = 0; n < MOST && net_addr(i, &a); i++)
        if (a.card == card && !is4(a.ip)) g[n++] = about(a.ip, card);
    for (int i = 0; n < MOST && net_group(i, &one, &at); i++)
        if (at == card && !is4(one)) g[n++] = one;
    if (n) groups_say(card, link_src(card), g, n, 2 /* MODE_IS_EXCLUDE */);
}

/* ---- routers: what one says comes in an interrupt and waits here for a thread ---- */

static struct {
    Spin lock;
    struct {
        int card; /* 0: free */
        Ip from;
        uint8_t mac[6];
        size_t len;
        uint8_t m[1500];
    } heard[4];
    struct {
        int left; /* how often a router is still to be asked for */
        uint64_t at;
    } ask[NET_MOST + 2];
} routers;
static void router_heard(Nic *n, Ip src, const uint8_t *mac, const uint8_t *m, size_t len)
{
    if ((src >> 118) != 0x3fa || len < 16 || len > sizeof routers.heard[0].m) return;
    spin_acquire(&routers.lock);
    for (unsigned i = 0; i < countof(routers.heard); i++)
        if (!routers.heard[i].card) {
            routers.heard[i].from = src, routers.heard[i].len = len;
            memcpy(routers.heard[i].mac, mac, 6), memcpy(routers.heard[i].m, m, len);
            routers.heard[i].card = n->index;
            break;
        }
    spin_release(&routers.lock);
    net_stir();
}
void ndp_ready(int card)
{
    if (card < 2 || card >= NET_MOST + 2) return;
    uint64_t f = spin_lock(&routers.lock);
    routers.ask[card].left = 3, routers.ask[card].at = now_ns();
    spin_unlock(&routers.lock, f);
}
static uint64_t until(uint32_t secs, uint64_t now) { return secs == ~0u ? 0 : now + secs * SEC; }
static void address_from(Nic *n, Ip net, uint32_t valid, uint32_t preferred, uint64_t now) /* RFC 4862, 5.5.3 */
{
    NetAddr a = {.ip = ndp_own(n, net), .mask = ~(Ip)0 << 64, .card = n->index, .proto = 2, .flags = ADDR_NOROUTE}, o;
    for (int i = 0; net_addr(i, &o); i++) {
        if (o.ip != a.ip || o.card != a.card) continue;
        if (o.proto != 2) return; /* somebody set it by hand */
        uint64_t past = (now - o.since) / SEC;
        uint32_t left = o.valid == ~0u ? ~0u : o.valid > past ? (uint32_t)(o.valid - past) : 0;
        if (valid <= 7200 && valid <= left) valid = MIN(left, 7200); /* nobody takes an address away from us in less than two hours by saying so */
    }
    if (!valid) return;
    a.valid = valid, a.preferred = MIN(preferred, valid), a.flags |= valid == ~0u ? ADDR_FOREVER : 0;
    net_addr_set(&a, CREATE | REPLACE);
}
static void router_says(Nic *n, Ip from, const uint8_t *mac, const uint8_t *m, size_t len)
{
    uint64_t now = now_ns();
    uint32_t life = get16(m + 6);
    int c = n->index;
    Ip names[3];
    NetRoute way = {.gw = from, .card = c, .proto = BY_ROUTER, .type = 1, .flags = ONLINK, .metric = 1024, .pref = m[5] >> 3 & 3, .until = now + life * SEC};
    if (net_knob6(c, K6_DISABLE) || net_knob6(c, K6_ACCEPT_RA) <= 0 || (net_knob6(c, K6_FORWARD) && net_knob6(c, K6_ACCEPT_RA) != 2)) return;
    if (way.pref == 2) way.pref = 0;
    uint64_t f = spin_lock(&routers.lock);
    if (life) routers.ask[c].left = 0;
    spin_unlock(&routers.lock, f);
    for (size_t at = 16, l; at + 8 <= len && (l = m[at + 1] * 8u) && at + l <= len; at += l)
        if (m[at] == FROM) net_learn(n, from, m + at + 2, true), mac = nullptr;
    if (mac) net_learn(n, from, mac, true);
    if (!net_knob6(c, K6_DEFRTR)) {}
    else if (life) net_route_set(way, CREATE | REPLACE | ROUTE_SAME);
    else way.flags = 0, net_route_drop(&way);
    for (size_t at = 16, l; at + 8 <= len && (l = m[at + 1] * 8u) && at + l <= len; at += l) {
        const uint8_t *o = m + at;
        if (o[0] == MTU && l == 8 && net_knob6(c, K6_RA_MTU) && get32(o + 4) >= 1280 && get32(o + 4) <= n->mtu) n->mtu6 = get32(o + 4);
        if (o[0] == NAMES && l >= 24) {
            int k = 0;
            for (; k < 3 && 24 + 16u * (unsigned)k <= l; k++) names[k] = ip_on(ip_load(o + 8 + 16 * k), c);
            net_dns6(names, get32(o + 4) ? k : 0, now + MIN(get32(o + 4), 0x7fffffffu) * SEC);
        }
        if (o[0] != PREFIX || l != 32 || !net_knob6(c, K6_PINFO)) continue;
        Ip net = ip_load(o + 16);
        uint32_t valid = get32(o + 4), preferred = get32(o + 8);
        if (o[2] > 128 || ip_local(net) || ip_wide(net) || preferred > valid) continue;
        NetRoute r = {.mask = o[2] ? ~(Ip)0 << (128 - o[2]) : 0, .card = c, .proto = BY_KERNEL, .type = 1, .metric = 256, .until = until(valid, now)};
        r.dst = net & r.mask;
        if ((o[3] & 0x80) && r.mask && !is4(r.dst)) valid ? net_route_set(r, CREATE | REPLACE | ROUTE_SAME) : net_route_drop(&r); /* whoever has such an address is here beside us */
        if ((o[3] & 0x40) && o[2] == 64 && net_knob6(c, K6_AUTOCONF) > 0) address_from(n, r.dst, valid, preferred, now);
    }
}
uint64_t ndp_work(uint64_t now)
{
    static typeof(routers.heard[0]) one; /* (only one thread does this) */
    uint64_t next = 0, f;
    NetIf i;
    for (unsigned k = 0; k < countof(routers.heard); k++) {
        f = spin_lock(&routers.lock);
        one.card = routers.heard[k].card;
        if (one.card) memcpy(&one, &routers.heard[k], sizeof one), routers.heard[k].card = 0;
        spin_unlock(&routers.lock, f);
        if (one.card && net_if(one.card, &i)) router_says(i.nic, one.from, one.mac, one.m, one.len);
    }
    for (int c = 2; net_if(c, &i); c++) {
        bool ask = false;
        f = spin_lock(&routers.lock);
        if (routers.ask[c].left && now >= routers.ask[c].at) ask = true, routers.ask[c].left--, routers.ask[c].at = now + 4 * SEC;
        uint64_t at = routers.ask[c].left ? routers.ask[c].at : 0;
        spin_unlock(&routers.lock, f);
        if (at && (!next || at < next)) next = at;
        Ip src = ask ? link_src(c) : 0;
        if (!ask || !src || net_knob6(c, K6_ACCEPT_RA) <= 0 || net_knob6(c, K6_FORWARD)) continue;
        uint8_t m[16] = {FIND_ROUTER, [8] = FROM, [9] = 1};
        memcpy(m + 10, i.mac, 6);
        say(i.nic, nullptr, src, ip_on(ALL_ROUTERS, c), m, sizeof m);
    }
    return next;
}

/* ---- what comes ---- */

static void neighbour(Ip src, Ip dst, Nic *n, const uint8_t *mac, const uint8_t *m, size_t len)
{
    const uint8_t *theirs = nullptr;
    if (len < 24) return;
    Ip whose = ip_on(ip_load(m + 8), n->index);
    for (size_t at = 24, l; at < len; at += l) {
        if (at + 8 > len || !(l = m[at + 1] * 8u) || at + l > len) return;
        if (m[at] == (m[0] == WHO ? FROM : TO)) theirs = m + at + 2;
    }
    if (ip_wide(whose) || !memcmp(mac, n->mac, 6)) return;
    if (m[0] == ME) {
        if (net_addr_taken(whose) || (!theirs && ip_wide(dst))) return;
        net_learn(n, whose, theirs ? theirs : mac, (m[4] & 0x40) && !ip_wide(dst));
        return;
    }
    if (!src) { /* somebody wants to have it */
        if (theirs || net_addr_taken(whose)) return;
    } else if (theirs) net_learn(n, src, theirs, net_to(whose) == 2);
    if (net_to(whose) != 2) return;
    uint8_t a[32] = {ME, [4] = src ? 0x60 : 0x20 /* asked for; instead of what was known */, [24] = TO, [25] = 1};
    static const uint8_t all[6] = {0x33, 0x33, 0, 0, 0, 1};
    ip_store(a + 8, ip_bare(whose)), memcpy(a + 26, n->mac, 6);
    say(n, src ? theirs ? theirs : mac : all, whose, src ? src : ip_on(ALL_NODES, n->index), a, sizeof a);
}
void icmp6_in(Ip src, Ip dst, uint8_t ttl, Nic *n, const uint8_t *mac, const uint8_t *m, size_t len, bool one)
{
    if (m[0] == ECHO) { /* the same back, to the very card it came from */
        uint8_t *a = !src || ip_wide(src) ? nullptr : kmalloc(len);
        if (!a) return;
        Ip from = one ? dst : net_src(src);
        memcpy(a, m, len), a[0] = ECHOED, put16(a + 2, 0), put16(a + 2, net_fold(net_sum(a, len, net_pseudo(from, src, ICMP, len))));
        if (from) net_via(n, mac, from, src, ICMP, 64, a, len);
        kfree(a);
        return;
    }
    if ((m[0] == UNREACHABLE || m[0] == TOO_BIG) && len >= 8 + 40 + 8) { /* it brings the head of what was sent */
        const uint8_t *was = m + 8;
        int c = ip_card(src) ? ip_card(src) : n ? n->index : 0;
        Ip us = ip_on(ip_load(was + 8), c), to = ip_on(ip_load(was + 24), c);
        if (net_to(us) != 2 || ip_wide(to)) return;
        if (m[0] == UNREACHABLE && m[1] == 4 && was[6] == 17) net_refused(us, get16(was + 40), to, get16(was + 42));
        if (m[0] == TOO_BIG && !ip_self(to)) {
            net_too_big(to, get32(m + 4));
            if (was[6] == 6) tcp_too_big(us, to, was + 40, net_mtu(to));
        }
        return;
    }
    if (n && m[0] == QUERY && len >= 24 && ttl == 1) groups_all(n->index);
    if (!n || ttl != 255 || m[1]) return; /* what follows is said only among neighbours: nobody further away can have sent it */
    if (m[0] == ROUTER) router_heard(n, src, mac, m, len);
    if (m[0] == WHO || m[0] == ME) neighbour(src, dst, n, mac, m, len);
}
