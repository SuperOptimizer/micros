/* Netlink: messages between the kernel and programs about devices and the network, and among programs (udev tells the others what it has done).
   A socket has a number, and hears what is sent to the groups that it joined. Two kinds: what happens to devices (KOBJECT_UEVENT), and the
   network's cards, addresses and routes (ROUTE), to ask for and to set; who listens hears of every change. (A third, GENERIC, only says that nothing else is to be had.) */
#include "fs.h"

enum { AF_NETLINK = 16, ROUTE = 0, UEVENT = 15, GENERIC = 16, DIAG = 4, O_NONBLOCK = 0x800, O_CLOEXEC = 0x80000, MSG_PEEK = 2, MSG_DONTWAIT = 0x40, SOL_SOCKET = 1, SOL_NETLINK = 270, MOST = 200 * KiB };
typedef struct {
    uint16_t family, pad;
    uint32_t port, groups;
} Addr;
typedef struct Sock {
    struct Sock *next; /* (socks) */
    NetNs *net; /* with a reference */
    int protocol;
    uint32_t port, groups; /* (socks) */
    Addr to;
    bool says_who, says_group;
    uint64_t patience;
    Tray tray;
} Sock;
static Spin socks;
static Sock *all;

/* ---- the network (what there is and how it is set: ifaces.c) ---- */

typedef struct {
    uint32_t len;
    uint16_t type, flags;
    uint32_t seq, port;
} Head;
enum { ERROR = 2, DONE = 3, NEWLINK = 16, DELLINK, GETLINK, SETLINK, NEWADDR, DELADDR, GETADDR, NEWROUTE = 24, DELROUTE, GETROUTE, NEWNEIGH = 28, GETNEIGH = 30, NEWRULE = 32, GETRULE = 34, F_MULTI = 2, F_ACK = 4, F_DUMP = 0x300,
       G_LINK = 1, G_ADDR = 1 << 4, G_ROUTE = 1 << 6, G_ADDR6 = 1 << 8, G_ROUTE6 = 1 << 10, INET = 2, INET6 = 10, PART = 4000 /* of a long list, at a time: what a small buffer holds */ };
typedef struct {
    uint8_t *t;
    size_t n, cap, msg; /* msg: where the message begins that is being written */
    Lot *lot;
    Sock *to;
} Out;
static void add(Out *o, const void *p, size_t n) /* and up to a multiple of 4 */
{
    if (o->n + UP(n, 4) > o->cap) return;
    memset(o->t + o->n, 0, UP(n, 4)), memcpy(o->t + o->n, p, n), o->n += UP(n, 4);
}
static void begin(Out *o, uint16_t type, uint16_t flags, const Head *re, const void *body, size_t n)
{
    o->msg = o->n;
    add(o, &(Head){.type = type, .flags = flags, .seq = re->seq, .port = re->port}, sizeof(Head)), add(o, body, n);
}
static void attr(Out *o, uint16_t type, const void *p, size_t n) { add(o, (uint16_t[2]){(uint16_t)(4 + n), type}, 4), add(o, p, n); }
static void attr32(Out *o, uint16_t type, uint32_t v) { attr(o, type, &v, 4); }
static void end(Out *o)
{
    uint32_t len = (uint32_t)(o->n - o->msg);
    if (len) memcpy(o->t + o->msg, &len, 4);
}
static void hand(Out *o, size_t room) /* what is written goes to who asked, if there is less room than that for more; 0: there is no more */
{
    Addr kernel = {.family = AF_NETLINK};
    if (room && o->lot && o->cap - o->n >= room) return;
    if (o->lot && o->n) {
        memcpy(o->t + o->n, o->t + o->cap, o->lot->fromlen), o->lot->len = (uint32_t)o->n;
        if (tray_put(&o->to->tray, o->lot, false, 0)) lot_put(o->lot);
    } else if (o->lot) lot_put(o->lot);
    o->n = 0, o->cap = PART, o->lot = room ? lot_new(PART, &kernel, sizeof kernel) : nullptr;
    if (o->lot) o->t = o->lot->data;
    else o->cap = 0;
}
static uint32_t swap(uint32_t v) { return v << 24 | (v & 0xff00) << 8 | (v >> 8 & 0xff00) | v >> 24; }
static uint8_t bits(Ip mask, bool four) /* of those that an address of that kind has */
{
    uint8_t n = 0;
    for (; mask >> 127; mask <<= 1) n++;
    return four ? n - 96 : n;
}
static Ip mask_of(unsigned bits, bool four)
{
    bits += four ? 96 : 0;
    return bits ? ~(Ip)0 << (128 - MIN(bits, 128)) : 0;
}
static void attr_ip(Out *o, uint16_t type, Ip a)
{
    uint8_t six[16];
    if (is4(a)) attr32(o, type, swap((uint32_t)a));
    else ip_store(six, ip_bare(a)), attr(o, type, six, 16);
}
static void say_link(Out *o, const Head *re, uint16_t flags, const NetIf *n)
{
    struct {
        uint8_t family, pad;
        uint16_t type;
        int32_t index;
        uint32_t flags, change;
    } b = {.type = net_if_type(n), .index = n->index, .flags = net_if_flags(n)};
    bool goes = n->on && n->link;
    begin(o, NEWLINK, flags, re, &b, sizeof b);
    attr(o, 3, n->name, strlen(n->name) + 1);                /* IFLA_IFNAME */
    attr32(o, 13, 1000);                                     /* TXQLEN */
    attr(o, 16, &(uint8_t){n->loop ? 0 : goes ? 6 : 2}, 1);  /* OPERSTATE: unknown, up, down */
    attr(o, 17, &(uint8_t){0}, 1);                           /* LINKMODE */
    attr32(o, 4, n->mtu), attr32(o, 50, n->loop ? 0 : 576), attr32(o, 51, n->loop ? 0 : 1500); /* MTU, and what it can be */
    attr32(o, 27, 0), attr32(o, 30, 0), attr32(o, 31, 1), attr32(o, 32, 1); /* GROUP, PROMISCUITY, NUM_TX_QUEUES, NUM_RX_QUEUES */
    attr(o, 33, &(uint8_t){goes}, 1);                        /* CARRIER */
    attr(o, 6, n->loop ? "noqueue" : "mq", n->loop ? 8 : 3); /* QDISC */
    if (!n->nic || !n->nic->bare) attr(o, 1, n->mac, 6), attr(o, 2, n->loop ? (const uint8_t[6]){0} : (const uint8_t[6]){255, 255, 255, 255, 255, 255}, 6);
    if (!n->loop && !n->nic->bare) attr(o, 54, n->mac, 6);                    /* PERM_ADDRESS */
    uint64_t count[24] = {n->count[NET_INS], n->count[NET_OUTS], n->count[NET_IN], n->count[NET_OUT]};
    attr(o, 23, count, sizeof count);                        /* STATS64 */
    struct {
        uint16_t len, family, len1, flags, value[2], len2, mode;
        uint8_t is, pad[3];
    } six = {20, INET6, 8, 1, {0}, 5, 8, (uint8_t)net_knob6(n->index, K6_GEN), {0}}; /* AF_SPEC: IFLA_INET6_FLAGS, how it makes its own address */
    attr(o, 26, &six, sizeof six);
    if (n->nic && n->nic->made) { /* LINKINFO: INFO_KIND; and LINK, of a pair: the other */
        uint8_t kind[4 + 16] = {0};
        const size_t l = strlen(n->nic->made) + 1;
        memcpy(kind, (uint16_t[2]){(uint16_t)(4 + l), 1}, 4), memcpy(kind + 4, n->nic->made, l);
        attr(o, 18, kind, UP(4 + l, 4));
        if (n->nic->peer && n->nic->peer->net) attr32(o, 5, (uint32_t)n->nic->peer->index);
        if (n->nic->peer && n->nic->peer->net && n->nic->peer->net != net_now()) attr32(o, 37, 0); /* LINK_NETNSID: it is in another */
    }
    end(o);
}
static void say_addr(Out *o, const Head *re, uint16_t type, uint16_t flags, const NetAddr *a)
{
    bool four = is4(a->ip);
    uint32_t was = (uint32_t)((now_ns() - a->since) / 1000000000), at = (uint32_t)(a->since / 10000000), is = a->flags | (a->preferred != ~0u && was >= a->preferred ? 0x20 /* DEPRECATED */ : 0);
    struct {
        uint8_t family, bits, flags, scope;
        uint32_t index;
    } b = {four ? INET : INET6, bits(a->mask, four), (uint8_t)is, a->scope, (uint32_t)a->card};
    begin(o, type, flags, re, &b, sizeof b);
    attr_ip(o, 1, a->ip);
    if (four) attr_ip(o, 2, a->ip);
    if (a->bcast) attr_ip(o, 4, a->bcast);
    if (*a->label && four) attr(o, 3, a->label, strlen(a->label) + 1);
    attr32(o, 8, is);
    if (a->proto) attr(o, 11, &a->proto, 1);
    if (a->metric) attr32(o, 9, a->metric);
    attr(o, 6, (uint32_t[4]){a->preferred == ~0u ? ~0u : a->preferred - MIN(was, a->preferred), a->valid == ~0u ? ~0u : a->valid - MIN(was, a->valid), at, at}, 16); /* CACHEINFO */
    end(o);
}
static void say_route(Out *o, const Head *re, uint16_t type, uint16_t flags, const NetRoute *r)
{
    bool four = is4(r->dst);
    struct {
        uint8_t family, dst, src, tos, table, protocol, scope, type;
        uint32_t flags;
    } b = {.family = four ? INET : INET6, .dst = bits(r->mask, four), .table = (uint8_t)(r->table < 256 ? r->table : 252), .protocol = r->proto, .scope = r->scope, .type = r->type, .flags = r->flags};
    begin(o, type, flags, re, &b, sizeof b);
    attr32(o, 15, r->table);
    if (b.dst) attr_ip(o, 1, r->dst);
    if (r->metric) attr32(o, 6, r->metric);
    if (r->gw) attr_ip(o, 5, r->gw);
    if (r->src) attr_ip(o, 7, r->src);
    if (r->type == 1) attr32(o, 4, (uint32_t)r->card);
    if (!four) {
        uint64_t t = now_ns();
        attr(o, 12, (uint32_t[8]){0, 0, r->until > t ? (uint32_t)MIN((r->until - t) / 10000000, 0x7fffffff) : 0}, 32); /* CACHEINFO: how long yet, in hundredths */
        attr(o, 20, &r->pref, 1);
    }
    end(o);
}
static const uint8_t *attr_of(const uint8_t *m, size_t len, size_t at, uint16_t type, size_t *n)
{
    for (uint16_t h[2]; at + 4 <= len && (memcpy(h, m + at, 4), h[0] >= 4 && at + h[0] <= len); at += UP(h[0], 4))
        if ((h[1] & 0x3fff) == type) return *n = h[0] - 4u, m + at + 4;
    return nullptr;
}
static uint32_t word_of(const uint8_t *m, size_t len, size_t at, uint16_t type, uint32_t without)
{
    size_t n;
    const uint8_t *p = attr_of(m, len, at, type, &n);
    if (p && n >= 4) memcpy(&without, p, 4);
    return without;
}
static Ip ip_of(const uint8_t *m, size_t len, size_t at, uint16_t type, bool four, int card) /* 0: it is not said, or not one of that kind */
{
    size_t n;
    const uint8_t *p = attr_of(m, len, at, type, &n);
    return !p || n != (four ? 4 : 16) ? 0 : four ? ip4((uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]) : ip_on(ip_load(p), card);
}
static bool name_of(const uint8_t *m, size_t len, size_t at, uint16_t type, char to[16])
{
    size_t n;
    const uint8_t *p = attr_of(m, len, at, type, &n);
    memset(to, 0, 16);
    if (p) memcpy(to, p, MIN(n, 15));
    return p;
}
static NetNs *other_net(const uint8_t *m, size_t len, size_t at, long *err) /* the network that is named there (NET_NS_FD, NET_NS_PID), with a reference; null: none, or *err */
{
    size_t n;
    Proc *p = this_thread()->proc;
    Ns *s = nullptr;
    *err = 0;
    if (attr_of(m, len, at, 28, &n)) {
        File *f = fd_get(p, word_of(m, len, at, 28, 0));
        if (f && f->node && f->node->made == NS_FILE && f->node->ns->kind == NS_NET) s = ns_ref(f->node->ns);
        if (f) file_put(f);
        if (!s) *err = f ? -EINVAL : -EBADF;
    } else if (attr_of(m, len, at, 19, &n)) {
        int pid = pid_real((int)word_of(m, len, at, 19, 0));
        if (!(s = pid > 0 ? proc_ns(pid, 0, NS_NET) : nullptr)) *err = -ESRCH;
    }
    if (s && !can_in(s->user, CAP_NET_ADMIN)) ns_put(s), s = nullptr, *err = -EPERM;
    return s ? &((NetSpace *)s)->net : nullptr;
}
static long new_link(const uint8_t *m, size_t len, size_t at, const char *name, bool on) /* a card made of nothing */
{
    size_t l, ld, lp;
    char kind[16], other[16] = "";
    const uint8_t *info = attr_of(m, len, at, 18, &l), *data = info ? attr_of(info, l, 0, 2, &ld) : nullptr, *peer = data ? attr_of(data, ld, 0, 1, &lp) : nullptr;
    if (!info || !name_of(info, l, 0, 1, kind)) return -EOPNOTSUPP;
    if (!strcmp(kind, "veth")) memcpy(kind, "veth", 5);
    else if (strcmp(kind, "dummy")) return -EOPNOTSUPP;
    long r;
    NetNs *here = other_net(m, len, at, &r), *there = nullptr;
    if (!r && peer && lp >= 16) name_of(peer, lp, 16, 3, other), there = other_net(peer, lp, 16, &r);
    NetNs *was = net_enter(here ? here : net_now());
    if (!r) r = veth_new(!strcmp(kind, "veth") ? "veth" : "dummy", name, there ? there : was ? was : &nses()->net->net, other, word_of(m, len, at, 4, 0));
    if (r > 0) r = on ? net_if_set((int)r, nullptr, 1, 0) : 0;
    net_enter(was), net_put(here), net_put(there);
    return r;
}
static long ask_link(Out *o, const uint8_t *m, const Head *h) /* about one card, or to set it */
{
    struct {
        uint8_t family, pad;
        uint16_t type;
        int32_t index;
        uint32_t flags, change;
    } b;
    enum { AT = sizeof *h + sizeof b };
    char name[16];
    NetIf i;
    size_t n;
    if (h->len < AT) return -EINVAL;
    memcpy(&b, m + sizeof *h, sizeof b);
    bool named = name_of(m, h->len, AT, 3, name);
    if (!named) named = name_of(m, h->len, AT, 53, name); /* (ALT_IFNAME: there are none, but it may be its only one) */
    int index = b.index > 0 ? b.index : named ? net_named(name) : 0;
    if (!index || !net_if(index, &i)) return h->type == NEWLINK && (h->flags & 0x400) ? !net_can(CAP_NET_ADMIN) ? -EPERM : new_link(m, h->len, AT, name, b.flags & b.change & 1) : -ENODEV;
    if (h->type == GETLINK) return say_link(o, h, 0, &i), 0;
    if (!net_can(CAP_NET_ADMIN)) return -EPERM;
    if (h->type == DELLINK) return i.nic ? net_if_away(i.nic) : -EOPNOTSUPP;
    if (h->type == NEWLINK && (h->flags & 0x200)) return -EEXIST;
    const uint8_t *mac = attr_of(m, h->len, AT, 1, &n);
    if (mac && (n != 6 || memcmp(mac, i.mac, 6))) return -EOPNOTSUPP;
    if (word_of(m, h->len, AT, 10, 0)) return -EOPNOTSUPP; /* MASTER */
    size_t l, l6;
    const uint8_t *spec = attr_of(m, h->len, AT, 26, &l), *six = spec ? attr_of(spec, l, 0, INET6, &l6) : nullptr, *mode = six ? attr_of(six, l6, 0, 8, &n) : nullptr; /* AF_SPEC, ADDR_GEN_MODE */
    if (mode && n && (*mode > 1 || net_knob6_set(index, K6_GEN, *mode))) return -EOPNOTSUPP;
    uint32_t change = b.change ? b.change : b.flags ? ~0u : 0;
    long r;
    NetNs *to = other_net(m, h->len, AT, &r);
    if (r) return r;
    if (to) { /* into another */
        r = i.nic ? net_if_put(i.nic, to, b.index > 0 && named ? name : nullptr) : -EINVAL;
        if (!r && (change & b.flags & 1)) r = IN_NET(to, net_if_set(i.nic->index, nullptr, 1, 0));
        return net_put(to), r;
    }
    return net_if_set(index, b.index > 0 && named ? name : nullptr, change & 1 ? (int)(b.flags & 1) : -1, word_of(m, h->len, AT, 4, 0));
}
static long set_addr(const uint8_t *m, const Head *h)
{
    struct {
        uint8_t family, bits, flags, scope;
        int32_t index;
    } b;
    enum { AT = sizeof *h + sizeof b };
    NetIf i;
    size_t n;
    if (!net_can(CAP_NET_ADMIN)) return -EPERM;
    if (h->len < AT) return -EINVAL;
    memcpy(&b, m + sizeof *h, sizeof b);
    bool four = b.family == INET;
    if ((!four && b.family != INET6) || b.bits > (four ? 32 : 128)) return -EINVAL;
    if (!net_if(b.index, &i)) return -ENODEV;
    NetAddr a = {.ip = ip_of(m, h->len, AT, 2, four, b.index), .mask = mask_of(b.bits, four), .bcast = four ? ip_of(m, h->len, AT, 4, true, 0) : 0, .metric = word_of(m, h->len, AT, 9, 0), .flags = word_of(m, h->len, AT, 8, b.flags),
                 .valid = ~0u, .preferred = ~0u, .card = b.index, .scope = b.scope};
    Ip peer = ip_of(m, h->len, AT, 1, four, b.index);
    if (!four) a.scope = ip_local(peer ? peer : a.ip) ? 253 : 0;
    if (!a.ip) a.ip = peer;
    if (h->type == DELADDR) return net_addr_drop(a.card, a.ip, a.mask);
    if (peer && peer != a.ip) return -EOPNOTSUPP; /* the two ends of a line */
    if (!name_of(m, h->len, AT, 3, a.label)) memcpy(a.label, i.name, sizeof a.label);
    const uint8_t *time = attr_of(m, h->len, AT, 6, &n), *proto = attr_of(m, h->len, AT, 11, &n);
    if (time) memcpy(&a.preferred, time, 4), memcpy(&a.valid, time + 4, 4);
    if (proto) a.proto = *proto;
    a.flags = a.valid == ~0u ? a.flags | 0x80 : a.flags & ~0x80u; /* PERMANENT */
    if (!a.ip || (!four && is4(a.ip))) return -EINVAL;
    return net_addr_set(&a, h->flags & 0xf00);
}
static bool route_in(const uint8_t *m, const Head *h, NetRoute *r)
{
    struct {
        uint8_t family, dst, src, tos, table, protocol, scope, type;
        uint32_t flags;
    } b;
    enum { AT = sizeof *h + sizeof b };
    size_t n;
    if (h->len < AT) return false;
    memcpy(&b, m + sizeof *h, sizeof b);
    bool four = b.family == INET;
    if ((!four && b.family != INET6) || b.dst > (four ? 32 : 128)) return false;
    int card = (int)word_of(m, h->len, AT, 4, 0);
    *r = (NetRoute){.dst = ip_of(m, h->len, AT, 1, four, card), .mask = mask_of(b.dst, four), .gw = ip_of(m, h->len, AT, 5, four, card), .src = ip_of(m, h->len, AT, 7, four, card), .metric = word_of(m, h->len, AT, 6, 0),
                    .table = word_of(m, h->len, AT, 15, b.table), .card = card, .proto = b.protocol, .scope = b.scope, .type = b.type, .flags = (uint8_t)(b.flags & 4)};
    if (four && !r->dst) r->dst = ip4(0); /* all of its kind */
    if (ip_any(r->gw)) r->gw = 0;
    if (ip_any(r->src)) r->src = 0;
    const uint8_t *pref = attr_of(m, h->len, AT, 20, &n);
    if (pref && n) r->pref = *pref & 3;
    uint32_t secs = word_of(m, h->len, AT, 23, 0); /* EXPIRES */
    if (secs && secs != ~0u && !four) r->until = now_ns() + secs * 1000000000ull;
    const uint8_t *hop = attr_of(m, h->len, AT, 9, &n); /* MULTIPATH: a list of ways, of which one can be had */
    if (hop && n >= 8) {
        uint16_t l;
        memcpy(&l, hop, 2);
        if (l < 8 || l != n) return false;
        memcpy(&r->card, hop + 4, 4), r->gw = ip_of(hop, l, 8, 5, four, r->card), r->flags |= hop[2] & 4;
    }
    return true;
}
static long ask_route(Out *o, const uint8_t *m, const Head *h)
{
    NetRoute r;
    NetWay w;
    if (h->type != GETROUTE && !net_can(CAP_NET_ADMIN)) return -EPERM;
    if (!route_in(m, h, &r)) return h->len > sizeof *h && (m[sizeof *h] == INET || m[sizeof *h] == INET6) ? -EINVAL : -EOPNOTSUPP;
    if (h->type == NEWROUTE) return net_route_set(r, h->flags);
    if (h->type == DELROUTE) return net_route_drop(&r);
    if (!net_way(r.dst, &w) || !w.src) return -ENETUNREACH; /* how one gets there */
    bool four = is4(r.dst);
    r = (NetRoute){.dst = r.dst, .mask = ~(Ip)0, .gw = w.hop == r.dst ? 0 : w.hop, .src = w.src, .table = w.nic ? 254 : 255, .card = w.card, .type = 1};
    begin(o, NEWROUTE, 0, h, &(uint8_t[12]){four ? INET : INET6, four ? 32 : 128, 0, 0, (uint8_t)r.table, 0, 0, w.all ? 3 : ip_wide(r.dst) ? 5 : w.nic ? 1 : 2}, 12);
    attr32(o, 15, r.table), attr_ip(o, 1, r.dst);
    if (r.gw) attr_ip(o, 5, r.gw);
    attr32(o, 4, (uint32_t)w.card), attr_ip(o, 7, w.src);
    end(o);
    return 0;
}
static void dump(Out *o, const uint8_t *m, const Head *h)
{
    uint8_t family = h->len > sizeof *h ? m[sizeof *h] : 0;
    bool four = !family || family == INET, six = !family || family == INET6;
    NetIf n;
    NetAddr a;
    NetRoute r;
    enum { ROOM = 600 };
    if (h->type == GETLINK)
        for (int i = 1; net_from(&i, &n); i++) hand(o, ROOM), say_link(o, h, F_MULTI, &n);
    if (h->type == GETADDR)
        for (int i = 0; net_addr(i, &a); i++)
            if (is4(a.ip) ? four : six) hand(o, ROOM), say_addr(o, h, NEWADDR, F_MULTI, &a);
    if (h->type == GETROUTE)
        for (int i = 0; net_route(i, &r); i++)
            if (is4(r.dst) ? four : six) hand(o, ROOM), say_route(o, h, NEWROUTE, F_MULTI, &r);
    if (h->type == GETRULE)
        for (uint8_t k = 0, i; k < 5; k++) { /* the tables that are asked, in their order: three for IPv4, two for IPv6 */
            if (k < 3 ? !four : !six) continue;
            i = k % 3;
            hand(o, ROOM), begin(o, NEWRULE, F_MULTI, h, &(uint8_t[12]){k < 3 ? INET : INET6, 0, 0, 0, (uint8_t)(255 - i), 0, 0, 1}, 12);
            attr32(o, 15, 255u - i);
            if (i) attr32(o, 6, i == 1 ? 32766 : 32767);
            attr32(o, 14, ~0u), attr(o, 21, &(uint8_t){2}, 1);
            end(o);
        }
    if (h->type == GETNEIGH) {
        Ip ip;
        uint8_t mac[6];
        int card;
        for (int i = 0; arp_list(i, &ip, mac, &card); i++) {
            if (is4(ip) ? !four : !six) continue;
            struct {
                uint8_t family, pad[3];
                int32_t index;
                uint16_t state;
                uint8_t flags, type;
            } b = {.family = is4(ip) ? INET : INET6, .index = card, .state = 2 /* reachable */, .type = 1};
            hand(o, ROOM), begin(o, NEWNEIGH, F_MULTI, h, &b, sizeof b), attr_ip(o, 1, ip), attr(o, 2, mac, 6), end(o);
        }
    }
    hand(o, ROOM);
    begin(o, DONE, F_MULTI, h, &(int32_t){0}, 4), end(o);
}
static void generic(Out *o, const uint8_t *m, const Head *h, long *err) /* the other netlink, of families with names; the one there is says which there are */
{
    char name[16];
    enum { CTRL = 16 };
    bool all = (h->flags & F_DUMP) == F_DUMP;
    if (h->type != CTRL || h->len < sizeof *h + 4 || m[sizeof *h] != 3 /* GETFAMILY */) {
        *err = h->type == CTRL ? -EOPNOTSUPP : -ENOENT;
        return;
    }
    uint32_t id = word_of(m, h->len, sizeof *h + 4, 1, 0) & 0xffff;
    bool named = name_of(m, h->len, sizeof *h + 4, 2, name);
    if (!all && (named ? strcmp(name, "nlctrl") : id != CTRL)) {
        *err = -ENOENT;
        return;
    }
    begin(o, CTRL, all ? F_MULTI : 0, h, &(uint8_t[4]){1, 2}, 4);
    attr(o, 2, "nlctrl", 7), attr(o, 1, &(uint16_t){CTRL}, 2), attr32(o, 3, 2), attr32(o, 4, 0), attr32(o, 5, 7);
    end(o);
    if (all) begin(o, DONE, F_MULTI, h, &(int32_t){0}, 4), end(o);
}
typedef struct {
    Out *o;
    const Head *h;
    bool all;
} Diag;
static void diag_one(void *arg, const void *t, size_t n, const char *path, const SockInfo *s)
{
    Diag *d = arg;
    hand(d->o, 300), begin(d->o, 20, d->all ? F_MULTI : 0, d->h, t, n);
    if (*path) {
        char at[110];
        size_t l = strlen(path);
        memcpy(at, path, l);
        if (*at == '@') *at = 0;
        attr(d->o, 0, at, l + (*at != 0));
    }
    if (n != 16 && s->six) attr(d->o, 11, &(uint8_t){s->only}, 1); /* INET_DIAG_SKV6ONLY */
    if (n == 16) attr(d->o, 4, (uint32_t[2]){s->in, s->out}, 8); /* (one within the machine: UNIX_DIAG_RQLEN) */
    end(d->o);
}
static void diag(Out *o, const uint8_t *m, const Head *h, long *err) /* which sockets there are (netstat.c) */
{
    Diag d = {o, h, (h->flags & F_DUMP) == F_DUMP};
    *err = h->type != 20 ? -EINVAL : net_diag(m + sizeof *h, h->len - sizeof *h, d.all, diag_one, &d);
    if (d.all && !*err) hand(o, 100), begin(o, DONE, F_MULTI, h, &(int32_t){0}, 4), end(o);
}
static void answer(Out *o, const uint8_t *m, const Head *h)
{
    long err = 0;
    bool all = (h->flags & F_DUMP) == F_DUMP;
    hand(o, 1200);
    if (h->type < NEWLINK) err = 0; /* nothing is asked */
    else if (o->to->protocol == GENERIC) generic(o, m, h, &err);
    else if (o->to->protocol == DIAG) diag(o, m, h, &err);
    else if (h->type % 4 == 2 && all) dump(o, m, h);
    else if (h->type == 90) begin(o, 88, 0, h, &(uint8_t[4]){0}, 4), attr32(o, 1, ~0u), end(o); /* GETNSID: a number for a network that is not one's own: none has any */
    else if (h->type <= SETLINK) err = ask_link(o, m, h);
    else if (h->type == NEWADDR || h->type == DELADDR) err = set_addr(m, h);
    else if (h->type >= NEWROUTE && h->type <= GETROUTE) err = ask_route(o, m, h);
    else err = h->type % 4 == 2 || net_can(CAP_NET_ADMIN) ? -EOPNOTSUPP : -EPERM;
    if (err || ((h->flags & F_ACK) && !all)) {
        struct {
            int32_t err;
            Head h;
        } e = {(int32_t)err, *h};
        hand(o, 100), begin(o, ERROR, 0x100 /* only the head of what it is about */, h, &e, sizeof e), end(o);
    }
}
static long ask(Sock *s, Lot *q)
{
    for (size_t at = 0; at + sizeof(Head) <= q->len;) {
        Head h;
        memcpy(&h, q->data + at, sizeof h);
        if (h.len < sizeof h || h.len > q->len - at) break;
        if (h.flags & 1) { /* REQUEST */
            Out o = {.to = s};
            if (!h.port) h.port = s->port;
            answer(&o, q->data + at, &h);
            hand(&o, 0);
        }
        at += UP(h.len, 4);
    }
    return 0;
}

/* ---- sockets ---- */

static void spread(int protocol, uint32_t groups, const Sock *not, const void *t, size_t n, const Addr *from, const uint32_t who[3])
{
    static Mutex one; /* so that all hear it in the same order */
    Sock *got[64];
    size_t k = 0;
    mutex_lock(&one);
    uint64_t fl = spin_lock(&socks);
    Lot *q;
    for (Sock *s = all; s; s = s->next)
        if (s->protocol == protocol && s != not && (s->groups & groups) && (s->net == net_now() || (protocol == UEVENT && !not && s->net->ns->user == &user0)) && k < countof(got)) got[k++] = s;
    for (size_t i = 0; i < k; i++) { /* (with `socks` held none of them goes away) */
        if (!(q = lot_new((uint32_t)n, from, sizeof *from))) continue;
        memcpy(q->data, t, n), memcpy(q->who, who, sizeof q->who);
        if (tray_put(&got[i]->tray, q, false, 0)) lot_put(q);
    }
    spin_unlock(&socks, fl);
    mutex_unlock(&one);
}
void netlink_say(File *f, const void *t, size_t n) /* the kernel's bytes, to that socket */
{
    Addr kernel = {.family = AF_NETLINK};
    Lot *q = netlink_is(f) ? lot_new((uint32_t)n, &kernel, sizeof kernel) : nullptr;
    if (!q) return;
    memcpy(q->data, t, n);
    if (tray_put(&((Sock *)f->priv)->tray, q, false, 0)) lot_put(q);
    poll_notify();
}
void netlink_uevent(const char *t, size_t n) { spread(UEVENT, 1, nullptr, t, n, &(Addr){.family = AF_NETLINK, .groups = 1}, (uint32_t[3]){0}); }

static void tell(uint32_t group, Out *o) { spread(ROUTE, group, nullptr, o->t, o->n, &(Addr){.family = AF_NETLINK, .groups = group}, (uint32_t[3]){0}); }
void netlink_link(int index)
{
    NetIf i;
    uint8_t *t = kmalloc(1024);
    Out o = {.t = t, .cap = 1024};
    if (t && net_if(index, &i)) say_link(&o, &(Head){0}, 0, &i), tell(G_LINK, &o);
    kfree(t);
}
void netlink_unlink(const NetIf *i)
{
    uint8_t *t = kmalloc(1024);
    Out o = {.t = t, .cap = 1024};
    if (t) say_link(&o, &(Head){0}, 0, i), memcpy(o.t + 4, &(uint16_t){DELLINK}, 2), tell(G_LINK, &o);
    kfree(t);
}
void netlink_addr(bool gone, const NetAddr *a)
{
    uint8_t t[256];
    Out o = {.t = t, .cap = sizeof t};
    say_addr(&o, &(Head){0}, gone ? DELADDR : NEWADDR, 0, a), tell(is4(a->ip) ? G_ADDR : G_ADDR6, &o);
}
void netlink_route(bool gone, const NetRoute *r)
{
    uint8_t t[256];
    Out o = {.t = t, .cap = sizeof t};
    say_route(&o, &(Head){0}, gone ? DELROUTE : NEWROUTE, 0, r), tell(is4(r->dst) ? G_ROUTE : G_ROUTE6, &o);
}

static bool taken(int protocol, uint32_t port) /* socks held */
{
    for (const Sock *s = all; s; s = s->next)
        if (s->protocol == protocol && s->port == port && s->net == net_now()) return true;
    return false;
}
static long name(Sock *s, uint32_t port)
{
    long r = 0;
    uint64_t fl = spin_lock(&socks);
    if (s->port) r = port && port != s->port ? -EINVAL : 0;
    else if (port) r = taken(s->protocol, port) ? -EADDRINUSE : (s->port = port, 0);
    else {
        static uint32_t next = 0xffffefff;
        for (port = (uint32_t)this_thread()->proc->nr[this_thread()->proc->pids->level]; taken(s->protocol, port);) port = next--;
        s->port = port;
    }
    spin_unlock(&socks, fl);
    return r;
}
static long nl_send(File *f, Where *w, uint64_t total, const Addr *to)
{
    Sock *s = f->priv;
    Proc *p = this_thread()->proc;
    long r = total > MOST ? -EMSGSIZE : name(s, 0);
    if (r) return r;
    if (!to) to = &s->to;
    Addr me = {.family = AF_NETLINK, .port = s->port, .groups = to->groups};
    Lot *q = lot_new((uint32_t)total, &me, sizeof me);
    if (!q) return -ENOBUFS;
    q->who[0] = (uint32_t)p->pid, q->who[1] = p->cred.uid, q->who[2] = p->cred.gid;
    if (where_move(w, q->data, total, false)) return lot_put(q), -EFAULT;
    if (to->groups || to->port) {
        if (!net_can(CAP_NET_ADMIN)) r = -EPERM;
        if (!r && to->groups) spread(s->protocol, to->groups, s, q->data, total, &me, q->who);
        if (!r && to->port) {
            uint64_t fl = spin_lock(&socks);
            Sock *o = all;
            while (o && !(o->protocol == s->protocol && o->port == to->port && o->net == s->net)) o = o->next;
            r = !o ? -ECONNREFUSED : tray_put(&o->tray, q, false, 0);
            spin_unlock(&socks, fl);
            if (!r) return (long)total;
        }
    } else if (s->protocol != UEVENT) r = ask(s, q);
    else r = -ECONNREFUSED;
    lot_put(q);
    return r ? r : (long)total;
}
static long nl_get(File *f, uint64_t flags, Lot **q)
{
    Sock *s = f->priv;
    return tray_get(&s->tray, !(f->flags & O_NONBLOCK) && !(flags & MSG_DONTWAIT), s->patience ? poll_deadline(s->patience) : 0, flags & MSG_PEEK, q);
}
static long nl_read(File *f, uint64_t buf, uint64_t n, uint64_t)
{
    Lot *q;
    uint32_t said = 0;
    long r = nl_get(f, 0, &q);
    return r || !q ? r : lot_out(q, &(Where){.at = buf, .left = n}, n, 0, &said);
}
static long nl_write(File *f, uint64_t buf, uint64_t n, uint64_t) { return nl_send(f, &(Where){.at = buf, .left = n}, n, nullptr); }
static long nl_many(File *f, void *w, uint64_t total, bool write)
{
    Lot *q;
    uint32_t said = 0;
    if (write) return nl_send(f, w, total, nullptr);
    long r = nl_get(f, 0, &q);
    return r || !q ? r : lot_out(q, w, total, 0, &said);
}
static uint32_t nl_poll(File *f, uint32_t *stamp) { return tray_poll(&((Sock *)f->priv)->tray, stamp, nullptr) | POLLOUT; }
static void nl_close(File *f)
{
    Sock *s = f->priv;
    uint64_t fl = spin_lock(&socks);
    for (Sock **at = &all; *at; at = &(*at)->next)
        if (*at == s) {
            *at = s->next;
            break;
        }
    spin_unlock(&socks, fl);
    tray_close(&s->tray);
    net_put(s->net), kfree(s);
}
static long nl_ioctl(File *f, uint64_t cmd, uint64_t arg)
{
    int v = 0;
    Lot *q;
    if (cmd == 0x541b) { /* FIONREAD */
        if (!tray_get(&((Sock *)f->priv)->tray, false, 0, true, &q) && q) v = (int)q->len, lot_put(q);
        return copy_out(arg, &v, 4);
    }
    if (cmd >> 8 == 0x89) return net_ioctl(cmd, arg);
    if (cmd != 0x5421) return -ENOTTY; /* FIONBIO */
    if (copy_in(&v, arg, 4)) return -EFAULT;
    f->flags = (f->flags & ~(uint32_t)O_NONBLOCK) | (v ? O_NONBLOCK : 0);
    return 0;
}
#define ITS(f, call) IN_NET(((Sock *)(f)->priv)->net, call)
static long in_write(File *f, uint64_t buf, uint64_t n, uint64_t at) { return ITS(f, nl_write(f, buf, n, at)); }
static long in_many(File *f, void *w, uint64_t total, bool write) { return ITS(f, nl_many(f, w, total, write)); }
static long in_ioctl(File *f, uint64_t cmd, uint64_t arg) { return ITS(f, nl_ioctl(f, cmd, arg)); }
static const FileOps nl_ops = {.read = nl_read, .write = in_write, .poll = nl_poll, .close = nl_close, .ioctl = in_ioctl, .many = in_many};
bool netlink_is(File *f) { return f->ops == &nl_ops; }
long netlink_open(Proc *p, uint64_t type, uint64_t protocol)
{
    if ((type & 0xf) != 2 && (type & 0xf) != 3) return -ESOCKTNOSUPPORT;
    if (protocol != ROUTE && protocol != UEVENT && protocol != GENERIC && protocol != DIAG) return -EPROTONOSUPPORT;
    Sock *s = kzalloc(sizeof *s);
    File *f = s ? file_new(&nl_ops, 2 | (type & O_NONBLOCK), nullptr) : nullptr;
    if (!f) return kfree(s), -ENOMEM;
    s->protocol = (int)protocol, s->to.family = AF_NETLINK, f->priv = s, s->net = net_ref(net_now());
    tray_init(&s->tray, 4096);
    uint64_t fl = spin_lock(&socks);
    s->next = all, all = s;
    spin_unlock(&socks, fl);
    long r = fd_install(p, f, type & O_CLOEXEC);
    if (r < 0) file_put(f);
    return r;
}
static long addr_in(Addr *a, uint64_t at, uint64_t len)
{
    if (len < sizeof *a) return -EINVAL;
    if (copy_in(a, at, sizeof *a)) return -EFAULT;
    return a->family == AF_NETLINK ? 0 : -EINVAL;
}
static long addr_out(uint64_t at, uint64_t ulen, const Addr *a)
{
    uint32_t len, is = sizeof *a;
    if (!at) return 0;
    if (copy_in(&len, ulen, 4) || copy_out(at, a, MIN(len, is)) || copy_out(ulen, &is, 4)) return -EFAULT;
    return 0;
}
static long option(Sock *s, bool set, uint64_t level, uint64_t opt, uint64_t uval, uint64_t ulen)
{
    uint64_t v[2] = {0};
    uint32_t len, n = 4;
    if (set) {
        if (ulen >= 4 && ulen <= 16 && copy_in(v, uval, ulen)) return -EFAULT;
        if (level == SOL_SOCKET && opt == 16) s->says_who = (uint32_t)v[0];
        if (level == SOL_SOCKET && opt == 20 && ulen == 16) s->patience = v[0] * 1000000000 + v[1] * 1000;
        if (level == SOL_NETLINK && (opt == 1 || opt == 2)) { /* a group more or less */
            uint32_t bit = (uint32_t)v[0] && (uint32_t)v[0] <= 32 ? 1u << ((uint32_t)v[0] - 1) : 0;
            uint64_t fl = spin_lock(&socks);
            s->groups = opt == 1 ? s->groups | bit : s->groups & ~bit;
            spin_unlock(&socks, fl);
        }
        if (level == SOL_NETLINK && opt == 3) s->says_group = (uint32_t)v[0];
        return 0; /* the rest is of no consequence here: a filter only spares a program what it looks at itself again */
    }
    if (copy_in(&len, ulen, 4)) return -EFAULT;
    if (level != SOL_SOCKET) return -ENOPROTOOPT;
    if (opt == 3) v[0] = 3;
    if (opt == 7 || opt == 8) v[0] = 1 * MiB;
    if (opt == 16) v[0] = s->says_who;
    if (opt == 38) v[0] = (uint32_t)s->protocol;
    if (opt == 39) v[0] = AF_NETLINK;
    n = MIN(n, len);
    return copy_out(uval, v, n) || copy_out(ulen, &n, 4) ? -EFAULT : 0;
}
static long call(File *f, uint64_t nr, const uint64_t a[6])
{
    Sock *s = f->priv;
    Addr to, from = {.family = AF_NETLINK};
    Msg m;
    Where w = {.at = a[1], .left = a[2]};
    uint64_t total, used = 0, fl;
    uint32_t said = 0, who[3];
    Lot *q;
    long r;
    switch (nr) {
    case 42: /* connect */
        if ((r = addr_in(&to, a[1], a[2])) || (r = name(s, 0))) return r;
        return s->to = to, 0;
    case 49: /* bind */
        if ((r = addr_in(&to, a[1], a[2])) || (r = name(s, to.port))) return r;
        fl = spin_lock(&socks);
        s->groups = to.groups;
        spin_unlock(&socks, fl);
        return 0;
    case 51: from.port = s->port, from.groups = s->groups; return addr_out(a[1], a[2], &from);
    case 52: return addr_out(a[1], a[2], &s->to);
    case 44: /* sendto */
        if (a[4] && (r = addr_in(&to, a[4], a[5]))) return r;
        return nl_send(f, &w, a[2], a[4] ? &to : nullptr);
    case 46:
        if ((r = msg_in(a[1], &m, &w, &total)) || (m.name && (r = addr_in(&to, m.name, m.namelen)))) return r;
        return nl_send(f, &w, total, m.name ? &to : nullptr);
    case 45: /* recvfrom */
        if ((r = nl_get(f, a[3], &q)) || !q) return r;
        memcpy(&from, q->data + q->len, sizeof from);
        r = lot_out(q, &w, a[2], a[3], &said);
        return r >= 0 && a[4] && addr_out(a[4], a[5], &from) ? -EFAULT : r;
    case 47:
        if ((r = msg_in(a[1], &m, &w, &total)) || (r = nl_get(f, a[2], &q))) return r;
        if (!q) return msg_done(a[1], 0, 0);
        memcpy(&from, q->data + q->len, sizeof from), memcpy(who, q->who, sizeof who);
        if ((r = lot_out(q, &w, total, a[2], &said)) < 0) return r;
        if (m.name && addr_out(m.name, a[1] + 8, &from)) return -EFAULT;
        if (s->says_who) used = who_out(m.control, m.controllen, who, &said);
        if (s->says_group) { /* PKTINFO: the group it was for, by number, or 0 */
            struct {
                uint64_t len;
                uint32_t level, type, group, pad;
            } c = {.len = 20, .level = SOL_NETLINK, .type = 3, .group = from.groups ? (uint32_t)__builtin_ctz(from.groups) + 1 : 0};
            if (m.controllen < used + 20) said |= 8; /* CTRUNC */
            else if (copy_out(m.control + used, &c, MIN(m.controllen - used, sizeof c))) return -EFAULT;
            else used = MIN(used + sizeof c, m.controllen);
        }
        return msg_done(a[1], used, said) ? -EFAULT : r;
    case 48: return -EOPNOTSUPP;
    case 54: return option(s, true, a[1], a[2], a[3], a[4]);
    case 55: return option(s, false, a[1], a[2], a[3], a[4]);
    }
    return -EOPNOTSUPP;
}
long netlink_call(Proc *, File *f, uint64_t nr, const uint64_t a[6]) { return ITS(f, call(f, nr, a)); }
