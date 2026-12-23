/* What sockets there are, and what else there is to say of the network: as text, in /proc/net, and as those ask who list sockets by netlink
   ("sock_diag"). */
#include "fs.h"

enum { INET = 2, UNIX = 1, MOST = 1 << 20 };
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
static void sockets(Text *x, int kind)
{
    size_t n = 0;
    SockInfo *all = socks_list(kind, &n);
    x->bad |= !all;
    if (kind == UNIX) say(x, "Num       RefCount Protocol Flags    Type St Inode Path\n");
    else say(x, "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode%s\n", kind == 6 ? "                                                     " : " ref pointer drops");
    for (size_t i = 0; i < n && all; i++) {
        const SockInfo *s = &all[i];
        if (kind == UNIX) {
            say(x, "%016lx: %08X %08X %08X %04X %02X %5lu%s", 0ul, 2, 0, s->state == 10 ? 0x10000 : 0, s->type, s->state == 1 ? 3 : 1, s->ino, *s->path ? " " : "");
            say(x, "%s\n", s->path);
        } else
            say(x, "%4lu: %08X:%04X %08X:%04X %02X %08X:%08X 00:00000000 00000000 %5u        0 %lu %d %016lx %s\n", i, swap(s->lip), s->lport, swap(s->rip), s->rport, s->state, s->out, s->in, s->uid, s->ino,
                kind == 6 ? 1 : 2, 0ul, kind == 6 ? "20 4 0 10 -1" : "0");
    }
    kfree(all);
}
void net_text(Text *x, int what)
{
    NetIf i;
    NetRoute r;
    uint32_t ip;
    uint8_t m[6];
    int card;
    switch (what) {
    case NET_TCP: sockets(x, 6); break;
    case NET_UDP: sockets(x, 17); break;
    case NET_UNIX: sockets(x, UNIX); break;
    case NET_DEV:
        say(x, "Inter-|   Receive                                                |  Transmit\n face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed\n");
        for (int c = 1; net_if(c, &i); c++)
            say(x, "%6s: %7lu %7lu    0    0    0     0          0         0 %8lu %7lu    0    0    0     0       0          0\n", i.name, i.count[NET_IN], i.count[NET_INS], i.count[NET_OUT], i.count[NET_OUTS]);
        break;
    case NET_ROUTE:
        say(x, "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT                                                       \n");
        for (int k = 0; net_route(k, &r); k++)
            if (r.table == 254 && r.type == 1 && net_if(r.card, &i))
                say(x, "%s\t%08X\t%08X\t%04X\t0\t0\t%u\t%08X\t0\t0\t0                                                                    \n", i.name, swap(r.dst), swap(r.gw), 1 | (r.gw ? 2 : 0) | (r.mask == ~0u ? 4 : 0), r.metric, swap(r.mask));
        break;
    case NET_SOCKSTAT: {
        size_t n = 0, gone = 0, waits = 0, in = local_list(nullptr, 0), udp = udp_list(nullptr, 0);
        SockInfo *all = socks_list(6, &n);
        for (size_t k = 0; k < n && all; k++) waits += all[k].state == 6, gone += !all[k].ino && all[k].state != 6;
        x->bad |= !all, kfree(all);
        say(x, "sockets: used %lu\nTCP: inuse %lu orphan %lu tw %lu alloc %lu mem 0\nUDP: inuse %lu mem 0\nUDPLITE: inuse 0\nRAW: inuse 0\nFRAG: inuse 0 memory 0\n", in + udp + n - waits, n - waits, gone, waits, n - waits, udp);
        break;
    }
    case NET_ARP:
        say(x, "IP address       HW type     Flags       HW address            Mask     Device\n");
        for (int k = 0; arp_list(k, &ip, m, &card); k++) {
            char t[16];
            ksnprintf(t, sizeof t, "%u.%u.%u.%u", ip >> 24, ip >> 16 & 255, ip >> 8 & 255, ip & 255);
            if (net_if(card, &i)) say(x, "%-16s 0x1         0x2         %02x:%02x:%02x:%02x:%02x:%02x     *        %s\n", t, m[0], m[1], m[2], m[3], m[4], m[5], i.name);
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
    if (q.family != UNIX && q.family != INET) return q.family == 10 /* there is no IPv6 */ ? 0 : -ENOENT;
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
        struct {
            uint8_t family, state, timer, again;
            Id id;
            uint32_t expires, in, out, uid, ino;
        } a = {.family = INET, .state = (uint8_t)s->state, .id = {swap16(s->lport), swap16(s->rport), {swap(s->lip)}, {swap(s->rip)}, 0, {(uint32_t)s->ino, (uint32_t)(s->ino >> 32)}}, .in = s->in, .out = s->out, .uid = s->uid, .ino = (uint32_t)s->ino};
        static_assert(sizeof a == 72);
        if (!all && (a.id.sport != q.id.sport || a.id.dport != q.id.dport || a.id.src[0] != q.id.src[0] || a.id.dst[0] != q.id.dst[0])) continue;
        put(arg, &a, sizeof a, "", s), r = 0;
        if (!all) break;
    }
    kfree(list);
    return r;
}
