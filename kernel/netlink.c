/* Netlink: messages between the kernel and programs about devices and the network, and among programs (udev tells the others what it has done).
   A socket has a number, and hears what is sent to the groups that it joined. Two kinds: what happens to devices (KOBJECT_UEVENT), and the
   network's cards, addresses and routes (ROUTE), which can be asked for, but are not set here: only what is so already may be asked to become so. */
#include "fs.h"

enum { AF_NETLINK = 16, ROUTE = 0, UEVENT = 15, O_NONBLOCK = 0x800, O_CLOEXEC = 0x80000, MSG_PEEK = 2, MSG_DONTWAIT = 0x40, SOL_SOCKET = 1, SOL_NETLINK = 270, MOST = 200 * KiB };
typedef struct {
    uint16_t family, pad;
    uint32_t port, groups;
} Addr;
typedef struct Sock {
    struct Sock *next; /* (socks) */
    int protocol;
    uint32_t port, groups; /* (socks) */
    Addr to;
    bool says_who;
    uint64_t patience;
    Tray tray;
} Sock;
static Spin socks;
static Sock *all;

/* ---- the network ---- */

typedef struct {
    uint32_t len;
    uint16_t type, flags;
    uint32_t seq, port;
} Head;
enum { ERROR = 2, DONE = 3, NEWLINK = 16, GETLINK = 18, SETLINK = 19, NEWADDR = 20, GETADDR = 22, NEWROUTE = 24, GETROUTE = 26, F_MULTI = 2, F_ACK = 4, F_DUMP = 0x300 };
typedef struct {
    uint8_t *t;
    size_t n, cap, msg; /* msg: where the message begins that is being written */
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
    memcpy(o->t + o->msg, &len, 4);
}
static void say_link(Out *o, const Head *re, uint16_t flags, const NetInfo *n)
{
    struct {
        uint8_t family, pad;
        uint16_t type;
        int32_t index;
        uint32_t flags, change;
    } b = {.type = n->loop ? 772 : 1, .index = n->index, .flags = n->loop ? 0x10049 : 0x1003 | (n->up ? 0x10040 : 0)}; /* UP, LOOPBACK or BROADCAST and MULTICAST, RUNNING, LOWER_UP */
    begin(o, NEWLINK, flags, re, &b, sizeof b);
    attr(o, 3, n->name, strlen(n->name) + 1);                    /* IFLA_IFNAME */
    attr32(o, 13, 1000);                                         /* TXQLEN */
    attr(o, 16, &(uint8_t){n->loop ? 0 : n->up ? 6 : 2}, 1);     /* OPERSTATE: unknown, up, down */
    attr(o, 17, &(uint8_t){0}, 1);                               /* LINKMODE */
    attr32(o, 4, n->loop ? 65536 : 1500);                        /* MTU */
    attr32(o, 27, 0), attr32(o, 30, 0), attr32(o, 31, 1), attr32(o, 32, 1); /* GROUP, PROMISCUITY, NUM_TX_QUEUES, NUM_RX_QUEUES */
    attr(o, 33, &(uint8_t){n->up}, 1);                           /* CARRIER */
    attr(o, 6, n->loop ? "noqueue" : "mq", n->loop ? 8 : 3);     /* QDISC */
    attr(o, 1, n->mac, 6), attr(o, 2, n->loop ? (const uint8_t[6]){0} : (const uint8_t[6]){255, 255, 255, 255, 255, 255}, 6);
    end(o);
}
static uint32_t swap(uint32_t v) { return v << 24 | (v & 0xff00) << 8 | (v >> 8 & 0xff00) | v >> 24; }
static uint8_t bits(uint32_t mask)
{
    uint8_t n = 0;
    for (; mask; mask <<= 1) n++;
    return n;
}
static void say_addr(Out *o, const Head *re, uint16_t flags, const NetInfo *n)
{
    if (!n->ip) return;
    struct {
        uint8_t family, bits, flags, scope;
        uint32_t index;
    } b = {2, bits(n->mask), 0x80 /* PERMANENT */, n->loop ? 254 : 0, (uint32_t)n->index};
    begin(o, NEWADDR, flags, re, &b, sizeof b);
    attr32(o, 1, swap(n->ip)), attr32(o, 2, swap(n->ip));
    if (!n->loop) attr32(o, 4, swap(n->ip | ~n->mask));
    attr(o, 3, n->name, strlen(n->name) + 1), attr32(o, 8, 0x80);
    attr(o, 6, (uint32_t[4]){~0u, ~0u}, 16); /* CACHEINFO: for ever */
    end(o);
}
static void say_route(Out *o, const Head *re, uint16_t flags, const NetInfo *n, bool gate)
{
    if (!n->ip || n->loop || (gate && !n->gw)) return;
    struct {
        uint8_t family, dst, src, tos, table, protocol, scope, type;
        uint32_t flags;
    } b = {.family = 2, .dst = gate ? 0 : bits(n->mask), .table = 254 /* main */, .protocol = gate ? 3 : 2 /* boot, kernel */, .scope = gate ? 0 : 253 /* link */, .type = 1 /* unicast */};
    begin(o, NEWROUTE, flags, re, &b, sizeof b);
    attr32(o, 15, 254);
    if (gate) attr32(o, 5, swap(n->gw));
    else attr32(o, 1, swap(n->ip & n->mask)), attr32(o, 7, swap(n->ip));
    attr32(o, 4, (uint32_t)n->index);
    end(o);
}
static const uint8_t *attr_of(const uint8_t *m, size_t len, size_t at, uint16_t type, size_t *n)
{
    for (uint16_t h[2]; at + 4 <= len && (memcpy(h, m + at, 4), h[0] >= 4 && at + h[0] <= len); at += UP(h[0], 4))
        if ((h[1] & 0x3fff) == type) return *n = h[0] - 4u, m + at + 4;
    return nullptr;
}
static int about(const uint8_t *m, const Head *h, const NetInfo *net, int n) /* which card a message about a link means; -1: none there is */
{
    int32_t index = 0;
    size_t len;
    if (h->len >= sizeof *h + 16) memcpy(&index, m + sizeof *h + 4, 4);
    const uint8_t *name = attr_of(m, h->len, sizeof *h + 16, 3, &len);
    for (int i = 0; i < n; i++)
        if (index > 0 ? net[i].index == index : name && len > strlen(net[i].name) && !memcmp(name, net[i].name, strlen(net[i].name) + 1)) return i;
    return -1;
}
static void answer(Out *o, const uint8_t *m, const Head *h)
{
    NetInfo net[2];
    int n = net_info(net), err = 0;
    bool dump = (h->flags & F_DUMP) == F_DUMP, said = false;
    uint16_t multi = dump ? F_MULTI : 0;
    if (h->type < NEWLINK) err = 0; /* nothing is asked */
    else if (!dump && (h->type == GETLINK || h->type == NEWLINK || h->type == SETLINK)) {
        int i = about(m, h, net, n);
        uint32_t want[2] = {0};
        if (h->len >= sizeof *h + 16) memcpy(want, m + sizeof *h + 8, 8);
        if (i < 0) err = -ENODEV;
        else if (h->type == GETLINK) say_link(o, h, 0, &net[i]), said = true;
        else if (!can(CAP_NET_ADMIN)) err = -EPERM;
        else if ((want[1] & 1) && !(want[0] & 1)) err = -EOPNOTSUPP; /* they are all up, and stay so */
    } else if (!dump && h->type == NEWADDR) {
        size_t len;
        const uint8_t *ip = attr_of(m, h->len, sizeof *h + 8, 2, &len);
        uint32_t v = 0;
        if (ip && len == 4) memcpy(&v, ip, 4);
        err = !can(CAP_NET_ADMIN) ? -EPERM : -EOPNOTSUPP;
        for (int i = 0; i < n; i++)
            if (v && swap(v) == net[i].ip) err = -EEXIST;
    } else if (!dump && h->type == GETROUTE) {
        size_t len;
        const uint8_t *ip = attr_of(m, h->len, sizeof *h + 12, 1, &len);
        uint32_t v = 0;
        if (ip && len == 4) memcpy(&v, ip, 4);
        v = swap(v);
        int i = v >> 24 == 127 ? 0 : n - 1;
        if (!net[i].ip || (i && ((v ^ net[i].ip) & net[i].mask) && !net[i].gw)) err = -ENETUNREACH;
        else {
            begin(o, NEWROUTE, 0, h, &(uint8_t[12]){2, 32, 0, 0, 254, 0, 0, (uint8_t)(i ? 1 : 2)}, 12);
            attr32(o, 1, swap(v)), attr32(o, 4, (uint32_t)net[i].index), attr32(o, 7, swap(net[i].ip));
            if (i && ((v ^ net[i].ip) & net[i].mask)) attr32(o, 5, swap(net[i].gw));
            end(o), said = true;
        }
    } else if (!dump) err = can(CAP_NET_ADMIN) ? -EOPNOTSUPP : -EPERM;
    if (dump) {
        for (int i = 0; i < n; i++) {
            if (h->type == GETLINK) say_link(o, h, multi, &net[i]);
            uint8_t family = h->len > sizeof *h ? m[sizeof *h] : 0;
            if (h->type == GETADDR && (!family || family == 2)) say_addr(o, h, multi, &net[i]);
            if (h->type == GETROUTE && (!family || family == 2)) say_route(o, h, multi, &net[i], true), say_route(o, h, multi, &net[i], false);
        }
        begin(o, DONE, F_MULTI, h, &(int32_t){0}, 4), end(o);
    } else if (err || ((h->flags & F_ACK) && !said) || (h->flags & F_ACK)) {
        struct {
            int32_t err;
            Head h;
        } e = {err, *h};
        begin(o, ERROR, 0x100 /* only the head of what it is about */, h, &e, sizeof e), end(o);
    }
}
static long route(Sock *s, Lot *q)
{
    for (size_t at = 0; at + sizeof(Head) <= q->len;) {
        Head h;
        memcpy(&h, q->data + at, sizeof h);
        if (h.len < sizeof h || h.len > q->len - at) break;
        if (h.flags & 1) { /* REQUEST */
            Addr kernel = {.family = AF_NETLINK};
            Lot *re = lot_new(2048, &kernel, sizeof kernel);
            if (!re) return -ENOBUFS;
            Out o = {.t = re->data, .cap = re->len};
            if (!h.port) h.port = s->port;
            answer(&o, q->data + at, &h);
            memmove(re->data + o.n, re->data + re->len, re->fromlen), re->len = (uint32_t)o.n;
            if (!o.n || tray_put(&s->tray, re, false, 0)) lot_put(re);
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
        if (s->protocol == protocol && s != not && (s->groups & groups) && k < countof(got)) got[k++] = s;
    for (size_t i = 0; i < k; i++) { /* (with `socks` held none of them goes away) */
        if (!(q = lot_new((uint32_t)n, from, sizeof *from))) continue;
        memcpy(q->data, t, n), memcpy(q->who, who, sizeof q->who);
        if (tray_put(&got[i]->tray, q, false, 0)) lot_put(q);
    }
    spin_unlock(&socks, fl);
    mutex_unlock(&one);
}
void netlink_uevent(const char *t, size_t n) { spread(UEVENT, 1, nullptr, t, n, &(Addr){.family = AF_NETLINK, .groups = 1}, (uint32_t[3]){0}); }

static bool taken(int protocol, uint32_t port) /* socks held */
{
    for (const Sock *s = all; s; s = s->next)
        if (s->protocol == protocol && s->port == port) return true;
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
        for (port = (uint32_t)this_thread()->proc->pid; taken(s->protocol, port);) port = next--;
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
        if (!can(CAP_NET_ADMIN)) r = -EPERM;
        if (!r && to->groups) spread(s->protocol, to->groups, s, q->data, total, &me, q->who);
        if (!r && to->port) {
            uint64_t fl = spin_lock(&socks);
            Sock *o = all;
            while (o && !(o->protocol == s->protocol && o->port == to->port)) o = o->next;
            r = !o ? -ECONNREFUSED : tray_put(&o->tray, q, false, 0);
            spin_unlock(&socks, fl);
            if (!r) return (long)total;
        }
    } else if (s->protocol == ROUTE) r = route(s, q);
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
    kfree(s);
}
static long nl_ioctl(File *f, uint64_t cmd, uint64_t arg)
{
    int v = 0;
    Lot *q;
    if (cmd == 0x541b) { /* FIONREAD */
        if (!tray_get(&((Sock *)f->priv)->tray, false, 0, true, &q) && q) v = (int)q->len, lot_put(q);
        return copy_out(arg, &v, 4);
    }
    if (cmd != 0x5421) return -ENOTTY; /* FIONBIO */
    if (copy_in(&v, arg, 4)) return -EFAULT;
    f->flags = (f->flags & ~(uint32_t)O_NONBLOCK) | (v ? O_NONBLOCK : 0);
    return 0;
}
static const FileOps nl_ops = {.read = nl_read, .write = nl_write, .poll = nl_poll, .close = nl_close, .ioctl = nl_ioctl};
bool netlink_is(File *f) { return f->ops == &nl_ops; }
long netlink_open(Proc *p, uint64_t type, uint64_t protocol)
{
    if ((type & 0xf) != 2 && (type & 0xf) != 3) return -ESOCKTNOSUPPORT;
    if (protocol != ROUTE && protocol != UEVENT) return -EPROTONOSUPPORT;
    Sock *s = kzalloc(sizeof *s);
    File *f = s ? file_new(&nl_ops, 2 | (type & O_NONBLOCK), nullptr) : nullptr;
    if (!f) return kfree(s), -ENOMEM;
    s->protocol = (int)protocol, s->to.family = AF_NETLINK, f->priv = s;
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
long netlink_call(Proc *, File *f, uint64_t nr, const uint64_t a[6])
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
        return msg_done(a[1], used, said) ? -EFAULT : r;
    case 48: return -EOPNOTSUPP;
    case 54: return option(s, true, a[1], a[2], a[3], a[4]);
    case 55: return option(s, false, a[1], a[2], a[3], a[4]);
    }
    return -EOPNOTSUPP;
}
