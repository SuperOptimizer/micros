/* What sockets there are, and what else there is to say of the network: as text, in /proc/net, and as those ask who list sockets by netlink
   ("sock_diag"). */
#include "fs.h"

enum { INET = 2, INET6 = 10, UNIX = 1, MOST = 1 << 20 };
static uint32_t swap(uint32_t v) { return v << 24 | (v & 0xff00) << 8 | (v >> 8 & 0xff00) | v >> 24; }
static uint16_t swap16(uint16_t v) { return (uint16_t)(v << 8 | v >> 8); }
SockInfo *socks_list(int kind, size_t *n) /* all of a kind, as they are now; to be freed. Null: no memory */
{
    size_t (*const list)(SockInfo *, size_t) = kind == UNIX ? local_list : kind == 6 ? tcp_list : udp_list;
    for (size_t room = list(nullptr, 0) + 16;; room *= 2) {
        SockInfo *t = room < MOST ? kmalloc(room * sizeof *t) : nullptr;
        if (!t) return nullptr;
        if ((*n = list(t, room)) <= room) return t;
        kfree(t);
    }
}
static const char *hex(char to[40], Ip a) /* as Linux writes one there: four numbers, each the wrong way round */
{
    a = ip_bare(a);
    if (is4(a)) return ksnprintf(to, 40, "%08X", swap((uint32_t)a)), to;
    return ksnprintf(to, 40, "%08X%08X%08X%08X", swap((uint32_t)(a >> 96)), swap((uint32_t)(a >> 64)), swap((uint32_t)(a >> 32)), swap((uint32_t)a)), to;
}
static const char *hex6(char to[40], Ip a, bool six) /* one of a socket of IPv6's is written so whatever it is */
{
    a = ip_bare(a);
    if (!six || !is4(a)) return hex(to, !six && !a ? ip4(0) : a);
    return ksnprintf(to, 40, "0000000000000000FFFF0000%08X", swap((uint32_t)a)), to;
}
static const char *plain(char to[40], Ip a)
{
    a = ip_bare(a);
    return ksnprintf(to, 40, "%016lx%016lx", (uint64_t)(a >> 64), (uint64_t)a), to;
}
static unsigned bits(Ip mask)
{
    unsigned n = 0;
    for (; mask >> 127; mask <<= 1) n++;
    return n;
}
static void sockets(Text *x, int kind, bool six)
{
    char l[40], m[40];
    size_t n = 0;
    SockInfo *all = socks_list(kind, &n);
    x->bad |= !all;
    if (kind == UNIX) say(x, "Num       RefCount Protocol Flags    Type St Inode Path\n");
    else if (six) say(x, "  sl  local_address                         remote_address                        st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode%s\n", kind == 6 ? "" : " ref pointer drops");
    else say(x, "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode%s\n", kind == 6 ? "                                                     " : " ref pointer drops");
    for (size_t i = 0, k = 0; i < n && all; i++) {
        const SockInfo *s = &all[i];
        if (kind != UNIX && s->six != six) continue;
        if (kind == UNIX) {
            say(x, "%016lx: %08X %08X %08X %04X %02X %5lu%s", 0ul, 2, 0, s->state == 10 ? 0x10000 : 0, s->type, s->state == 1 ? 3 : 1, s->ino, *s->path ? " " : "");
            say(x, "%s\n", s->path);
        } else
            say(x, "%4lu: %s:%04X %s:%04X %02X %08X:%08X 00:00000000 00000000 %5u        0 %lu %d %016lx %s\n", k++, hex6(l, s->lip, six), s->lport, hex6(m, s->rip, six), s->rport, s->state, s->out, s->in, s->uid, s->ino,
                kind == 6 ? 1 : 2, 0ul, kind == 6 ? "20 4 0 10 -1" : "0");
    }
    kfree(all);
}
void net_text(Text *x, int what)
{
    NetIf i;
    NetRoute r;
    NetAddr a;
    Ip ip;
    char l[40], g[40], z[40];
    uint8_t m[6];
    int card;
    switch (what) {
    case NET_TCP: sockets(x, 6, false); break;
    case NET_UDP: sockets(x, 17, false); break;
    case NET_TCP6: sockets(x, 6, true); break;
    case NET_UDP6: sockets(x, 17, true); break;
    case NET_UNIX: sockets(x, UNIX, false); break;
    case NET_ADDR6:
        for (int k = 0; net_addr(k, &a); k++)
            if (!is4(a.ip) && net_if(a.card, &i)) say(x, "%s %02x %02x %02x %02x %8s\n", plain(l, a.ip), (unsigned)a.card, bits(a.mask), a.ip == 1 ? 0x10u : ip_local(a.ip) ? 0x20u : a.ip >> 118 == 0x3fb ? 0x40u : 0, a.flags & 255, i.name);
        break;
    case NET_ROUTE6:
        for (int k = 0; net_route(k, &r); k++)
            if (!is4(r.dst) && net_if(r.card, &i))
                say(x, "%s %02x %s 00 %s %08x %08x %08x %08x %8s\n", plain(l, r.dst), bits(r.mask), plain(z, 0), plain(g, r.gw), r.metric, 1u, 0u, 1u | (r.gw ? 2u : 0) | (r.type != 1 ? 0x200u : 0) | (r.until ? 0x400000u : 0), i.name);
        for (int k = 0; net_addr(k, &a); k++)
            if (!is4(a.ip) && net_if(a.card, &i)) say(x, "%s 80 %s 00 %s %08x %08x %08x %08x %8s\n", plain(l, a.ip), plain(z, 0), plain(g, 0), 0u, 2u, 0u, 0x80200001u, i.name);
        break;
    case NET_DEV:
        say(x, "Inter-|   Receive                                                |  Transmit\n face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed\n");
        for (int c = 1; net_from(&c, &i); c++)
            say(x, "%6s: %7lu %7lu    0    0    0     0          0         0 %8lu %7lu    0    0    0     0       0          0\n", i.name, i.count[NET_IN], i.count[NET_INS], i.count[NET_OUT], i.count[NET_OUTS]);
        break;
    case NET_ROUTE:
        say(x, "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT                                                       \n");
        for (int k = 0; net_route(k, &r); k++)
            if (is4(r.dst) && r.table == 254 && r.type == 1 && net_if(r.card, &i))
                say(x, "%s\t%08X\t%08X\t%04X\t0\t0\t%u\t%08X\t0\t0\t0                                                                    \n", i.name, swap((uint32_t)r.dst), swap((uint32_t)r.gw), 1 | (r.gw ? 2 : 0) | (r.mask == ~(Ip)0 ? 4 : 0), r.metric, swap((uint32_t)r.mask));
        break;
    case NET_SOCKSTAT: {
        size_t n = 0, gone = 0, waits = 0, in = local_list(nullptr, 0), udp = udp_list(nullptr, 0);
        SockInfo *all = socks_list(6, &n);
        for (size_t k = 0; k < n && all; k++) waits += all[k].state == 6, gone += !all[k].ino && all[k].state != 6;
        x->bad |= !all, kfree(all);
        say(x, "sockets: used %lu\nTCP: inuse %lu orphan %lu tw %lu alloc %lu mem 0\nUDP: inuse %lu mem 0\nUDPLITE: inuse 0\nRAW: inuse 0\nFRAG: inuse 0 memory 0\n", in + udp + n - waits, n - waits, gone, waits, n - waits, udp);
        break;
    }
    case NET_IGMP: case NET_IGMP6: { /* the groups that each card is in: those of all machines (224.0.0.1, ff01::1, ff02::1), and what somebody has joined */
        const bool four = what == NET_IGMP;
        const Ip every[2] = {four ? ip_bare(ip4(0xe0000001)) : (Ip)0xff02 << 112 | 1, four ? 0 : (Ip)0xff01 << 112 | 1};
        if (four) say(x, "Idx\tDevice    : Count Querier\tGroup    Users Timer\tReporter\n");
        for (card = 1; net_from(&card, &i); card++) {
            int n = 1, at;
            for (int k = 0; net_group(k, &ip, &at); k++) n += at == card && is4(ip) && ip_bare(ip) != every[0];
            if (four) say(x, "%d\t%-10s: %5d      V3\n", card, i.name, n);
            for (int k = four ? -1 : -2; k < 0 || net_group(k, &ip, &at); k++) {
                if (k < 0) ip = every[k + (four ? 1 : 2)], at = card;
                else if (at != card || is4(ip) != four || ip_bare(ip) == every[0] || ip_bare(ip) == every[1]) continue;
                if (four) say(x, "\t\t\t\t%08X %5d 0:%08X\t\t%d\n", swap((uint32_t)ip), 1, 0, 0);
                else say(x, "%-4d %-15s %s %5d %08X %d\n", card, i.name, plain(l, ip), 1, 0xc, 0);
            }
        }
        break;
    }
    case NET_ARP:
        say(x, "IP address       HW type     Flags       HW address            Mask     Device\n");
        for (int k = 0; arp_list(k, &ip, m, &card); k++) {
            char t[IP_TEXT];
            ip_text(t, ip);
            if (is4(ip) && net_if(card, &i)) say(x, "%-16s 0x1         0x2         %02x:%02x:%02x:%02x:%02x:%02x     *        %s\n", t, m[0], m[1], m[2], m[3], m[4], m[5], i.name);
        }
        break;
    }
}

/* ---- by netlink: `body` is the question, `put` takes the answers one by one ---- */

typedef struct {
    uint16_t sport, dport; /* as on the wire, like the addresses */
    uint32_t src[4], dst[4], card, cookie[2];
} Id;
long net_diag(const uint8_t *body, size_t n, bool all, void (*put)(void *arg, const void *t, size_t n, const char *path, const SockInfo *s), void *arg)
{
    struct {
        uint8_t family, protocol, more, pad;
        uint32_t states;
        Id id;
    } q = {0};
    static_assert(sizeof q == 56);
    if (n < 8) return -EINVAL;
    memcpy(&q, body, MIN(n, sizeof q));
    if (q.family != UNIX && q.family != INET && q.family != INET6) return -ENOENT;
    bool six = q.family == INET6;
    int kind = q.family == UNIX ? UNIX : q.protocol;
    if (kind != UNIX && kind != 6 && kind != 17) return -ENOENT;
    if (!all && n < sizeof q) return -EINVAL;
    size_t k = 0;
    long r = all ? 0 : -ENOENT;
    SockInfo *list = socks_list(kind, &k);
    if (!list) return -ENOMEM;
    for (size_t i = 0; i < k; i++) {
        const SockInfo *s = &list[i];
        if (all && !(q.states >> s->state & 1)) continue;
        if (kind == UNIX) {
            struct {
                uint8_t family, type, state, pad;
                uint32_t ino, cookie[2];
            } a = {.family = UNIX, .type = (uint8_t)s->type, .state = (uint8_t)s->state, .ino = (uint32_t)s->ino, .cookie = {(uint32_t)s->ino, (uint32_t)(s->ino >> 32)}};
            put(arg, &a, sizeof a, s->path, s);
            continue;
        }
        if (s->six != six && (all || !six)) continue;
        struct {
            uint8_t family, state, timer, again;
            Id id;
            uint32_t expires, in, out, uid, ino;
        } a = {.family = s->six ? INET6 : INET, .state = (uint8_t)s->state, .id = {swap16(s->lport), swap16(s->rport), {swap((uint32_t)s->lip)}, {swap((uint32_t)s->rip)}, (uint32_t)(ip_card(s->lip) ? ip_card(s->lip) : ip_card(s->rip)), {(uint32_t)s->ino, (uint32_t)(s->ino >> 32)}}, .in = s->in, .out = s->out, .uid = s->uid, .ino = (uint32_t)s->ino};
        static_assert(sizeof a == 72);
        if (s->six) {
            uint8_t t[16];
            ip_store(t, ip_bare(s->lip)), memcpy(a.id.src, t, 16), ip_store(t, ip_bare(s->rip)), memcpy(a.id.dst, t, 16);
        }
        if (!all && (a.id.sport != q.id.sport || a.id.dport != q.id.dport || memcmp(a.id.src, q.id.src, s->six ? 16 : 4) || memcmp(a.id.dst, q.id.dst, s->six ? 16 : 4))) continue;
        put(arg, &a, sizeof a, "", s), r = 0;
        if (!all) break;
    }
    kfree(list);
    return r;
}
