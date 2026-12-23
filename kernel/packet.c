/* Sockets that see more than a connection's data. Of three kinds: whole frames, as they come from a card and go to it (AF_PACKET), which is how a
   program asks for an address when there is none yet, and how one watches; whole datagrams of one protocol (SOCK_RAW; of IPv6's without their head, as
   Linux has it); and echo requests with their answers, for whom nothing else is allowed (SOCK_DGRAM with ICMP).

   What a socket is given it can choose by a small program (BPF, the first kind of it), which is looked through before it runs: it only goes forward, and ends. */
#include "fs.h"

enum { AF_INET = 2, AF_INET6 = 10, AF_PACKET = 17, O_NONBLOCK = 0x800, O_CLOEXEC = 0x80000, MSG_PEEK = 2, MSG_CTRUNC = 8, MSG_DONTWAIT = 0x40, MSG_ERRQUEUE = 0x2000, FRAMES = 1, RAW, ECHO, ICMP = 1, ICMP6 = 58, EVERY = 3 /* any protocol */, OPS = 4096, HEAD = 14 };
typedef struct {
    uint16_t code;
    uint8_t yes, no;
    uint32_t k;
} Op;
typedef struct {
    int n;
    Op op[];
} Filter;
typedef struct {
    uint16_t family, proto; /* (as on the wire) */
    int32_t card;
    uint16_t kind;
    uint8_t whose, halen, mac[8];
} Link;
typedef struct { /* whom a datagram is from */
    Ip ip;
} From;
typedef struct Sock {
    struct Sock *next; /* (socks) */
    int kind, card;    /* card 0: any */
    bool bare;         /* of a frame the part after its head (SOCK_DGRAM) */
    bool six;          /* IPv6 */
    uint16_t proto;    /* 0: nothing comes */
    uint16_t id;       /* ECHO: what its requests are marked with */
    Ip ip, to;         /* its own address, and where it is connected; any, nowhere */
    uint8_t ttl, ttl_wide; /* to one, to a group */
    int wide;          /* the card by which what goes to a group leaves */
    int sum;           /* where in what it sends the checksum goes that is made for it; -1: none */
    uint32_t deaf[8];  /* of ICMPv6's kinds those that it does not want */
    Joined joined;
    bool whole, aux, says_ttl, says_where; /* whole: it writes the datagram's head, too */
    uint64_t patience;
    Filter *filter; /* (socks) */
    uint32_t lost;
    Tray tray;
} Sock;
static Spin socks;
static Sock *all;
atomic_int packet_taps, packet_raws;

static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t get32(const uint8_t *p) { return (uint32_t)get16(p) << 16 | get16(p + 2); }
static uint16_t swap16(uint16_t v) { return (uint16_t)(v << 8 | v >> 8); }

/* ---- filters ---- */

enum { LD, LDX, ST, STX, ALU, JMP, RET, MISC };
static bool sound(const Filter *f)
{
    for (int i = 0; i < f->n; i++) {
        const Op *o = &f->op[i];
        int left = f->n - i - 1, how = o->code & 0xe0, what = o->code & 0xf0, size = o->code & 0x18;
        if (o->code > 0xff) return false;
        switch (o->code & 7) {
        case LD: case LDX:
            if (how > 0xa0 || size == 0x18 || (how == 0x60 && o->k > 15)) return false;
            if ((o->code & 7) == LDX && (how == 0x20 || how == 0x40)) return false;
            if (how == 0xa0 && o->code != 0xb1) return false;
            break;
        case ST: case STX:
            if (o->k > 15) return false;
            break;
        case ALU:
            if (what > 0xa0 || ((what == 0x30 || what == 0x90) && !(o->code & 8) && !o->k)) return false;
            break;
        case JMP:
            if (what > 0x40 || (!what ? o->k >= (uint32_t)left : o->yes >= left || o->no >= left)) return false;
            break;
        case RET: case MISC: break;
        }
    }
    return f->n && (f->op[f->n - 1].code & 7) == RET;
}
typedef struct {
    const uint8_t *p;
    size_t len;
    uint16_t proto;
    int card;
    uint8_t whose;
} Seen;
static uint32_t run(const Filter *f, const Seen *s) /* so much of it is wanted; 0: none */
{
    uint32_t a = 0, x = 0, mem[16] = {0};
    for (int i = 0; i < f->n; i++) {
        const Op *o = &f->op[i];
        uint32_t v = o->k;
        int kind = o->code & 7;
        if (kind == LD || kind == LDX) {
            int how = o->code & 0xe0, size = o->code & 0x18;
            if (how == 0x20 || how == 0x40) { /* from the frame, there or x further on */
                uint64_t at = (uint64_t)v + (how == 0x40 ? x : 0);
                size_t n = size == 0 ? 4 : size == 8 ? 2 : 1;
                if (how == 0x20 && v >= 0xfffff000) { /* what is not in it */
                    v -= 0xfffff000;
                    v = v == 0 ? s->proto : v == 4 ? s->whose : v == 8 ? (uint32_t)s->card : v == 28 ? (s->card == 1 ? 772 : 1) : 0;
                } else if (at + n > s->len) return 0;
                else v = n == 4 ? get32(s->p + at) : n == 2 ? get16(s->p + at) : s->p[at];
            } else if (how == 0x60) v = mem[v];
            else if (how == 0x80) v = (uint32_t)s->len;
            else if (how == 0xa0) { /* four times the low half of a byte: the length of an IP head */
                if (v >= s->len) return 0;
                v = (s->p[v] & 15) * 4u;
            }
            kind == LD ? (a = v) : (x = v);
        } else if (kind == ST) mem[v] = a;
        else if (kind == STX) mem[v] = x;
        else if (kind == ALU) {
            if (o->code & 8) v = x;
            switch (o->code >> 4) {
            case 0: a += v; break;
            case 1: a -= v; break;
            case 2: a *= v; break;
            case 3: case 9:
                if (!v) return 0;
                a = o->code >> 4 == 3 ? a / v : a % v;
                break;
            case 4: a |= v; break;
            case 5: a &= v; break;
            case 6: a = v < 32 ? a << v : 0; break;
            case 7: a = v < 32 ? a >> v : 0; break;
            case 8: a = -a; break;
            case 10: a ^= v; break;
            }
        } else if (kind == JMP) {
            if (o->code & 8) v = x;
            int how = o->code >> 4;
            i += !how ? (int)o->k : (how == 1 ? a == v : how == 2 ? a > v : how == 3 ? a >= v : (a & v) != 0) ? o->yes : o->no;
        } else if (kind == RET) return (o->code & 0x18) == 0x10 ? a : v;
        else if (o->code & 0x80) a = x;
        else x = a;
    }
    return 0;
}
static void filter_put(Sock *s, Filter *f) /* another, or none */
{
    uint64_t fl = spin_lock(&socks);
    Filter *was = s->filter;
    s->filter = f;
    spin_unlock(&socks, fl);
    kfree(was);
}
static long filter_in(Sock *s, uint64_t at, uint64_t len)
{
    struct {
        uint16_t n;
        uint64_t p;
    } h;
    if (len < sizeof h) return -EINVAL;
    if (copy_in(&h, at, sizeof h)) return -EFAULT;
    if (!h.n || h.n > OPS) return -EINVAL;
    Filter *f = kmalloc(sizeof *f + h.n * sizeof(Op));
    if (!f) return -ENOMEM;
    f->n = h.n;
    long r = copy_in(f->op, h.p, h.n * sizeof(Op)) ? -EFAULT : sound(f) ? 0 : -EINVAL;
    return r ? kfree(f), r : (filter_put(s, f), 0);
}

/* ---- what comes ---- */

/* p, len: what it gets; from: whose address goes with it. A lot's who[] says the rest: how long it was, what is known of its checksum and how far it could still go, whom it was for. */
static void give(Sock *s, const Seen *n, const void *from, uint32_t fromlen, uint32_t state, Ip dst)
{
    uint32_t want = s->filter ? run(s->filter, n) : ~0u;
    if (!want) return;
    uint32_t len = (uint32_t)MIN(want, n->len);
    Lot *q = lot_new(len, from, fromlen);
    if (!q) return;
    memcpy(q->data, n->p, len), q->who[0] = (uint32_t)n->len, q->who[1] = state, q->to = dst;
    if (tray_put(&s->tray, q, false, 0)) lot_put(q), s->lost++;
}
static void frame(int card, const uint8_t *f, size_t len, bool good, uint8_t whose)
{
    uint16_t proto = get16(f + 12);
    Link from = {.family = AF_PACKET, .proto = swap16(proto), .card = card, .kind = card == 1 ? 772 : 1, .whose = whose, .halen = 6};
    memcpy(from.mac, f + 6, 6);
    uint64_t fl = spin_lock(&socks);
    for (Sock *s = all; s; s = s->next) {
        if (s->kind != FRAMES || (s->card && s->card != card) || (whose == 4 ? s->proto != EVERY : s->proto != EVERY && s->proto != proto)) continue;
        size_t skip = s->bare ? HEAD : 0;
        give(s, &(Seen){f + skip, len - skip, proto, card, whose}, &from, sizeof from, 1 | (good ? 8 : 0) /* USER; CSUMNOTREADY: not to be looked at */, 0);
    }
    spin_unlock(&socks, fl);
}
void packet_frame(Nic *n, const uint8_t *f, size_t len, bool good, bool out)
{
    static const uint8_t every[6] = {255, 255, 255, 255, 255, 255};
    frame(n->index, f, len, good, out ? 4 : !memcmp(f, every, 6) ? 1 : f[0] & 1 ? 2 : memcmp(f, n->mac, 6) ? 3 : 0);
}
void packet_loop(const uint8_t *ip, size_t len)
{
    uint8_t *f = kzalloc(HEAD + len);
    if (!f) return;
    f[12] = ip[0] >> 4 == 6 ? 0x86 : 8, f[13] = ip[0] >> 4 == 6 ? 0xdd : 0, memcpy(f + HEAD, ip, len);
    frame(1, f, HEAD + len, false, 0);
    kfree(f);
}
void packet_ip(Ip src, Ip dst, uint8_t proto, uint8_t ttl, const uint8_t *ip, size_t hl, size_t len)
{
    From from = {src};
    bool six = !is4(dst);
    uint64_t fl = spin_lock(&socks);
    for (Sock *s = all; s; s = s->next) {
        if (s->kind == FRAMES || s->six != six || s->proto != proto || (!ip_any(s->ip) && s->ip != dst) || (!ip_any(s->to) && s->to != src) || (s->card && six && ip_card(src) && ip_card(src) != s->card)) continue;
        bool echo = s->kind == ECHO;
        if (echo && (len < hl + 8 || ip[hl] != (six ? 129 : 0) || get16(ip + hl + 4) != s->id)) continue;
        if (six && proto == ICMP6 && (s->deaf[ip[hl] >> 5] >> (ip[hl] & 31) & 1)) continue;
        size_t skip = echo || six ? hl : 0;
        give(s, &(Seen){ip + skip, len - skip, six ? 0x86dd : 0x800, 0, 0}, &from, sizeof from, ttl, dst);
    }
    spin_unlock(&socks, fl);
}

/* ---- the sockets ---- */

static long send(File *f, Where *w, uint64_t total, const void *to) /* to: a Link or a From, or null */
{
    Sock *s = f->priv;
    uint8_t *t;
    long r = -EMSGSIZE;
    if (total > 65535) return -EMSGSIZE;
    if (!(t = kmalloc(total + HEAD))) return -ENOBUFS;
    uint8_t *d = t + HEAD;
    if (where_move(w, d, total, false)) return kfree(t), -EFAULT;
    if (s->kind == FRAMES) {
        const Link *l = to;
        NetIf i;
        int card = l ? l->card : s->card;
        if (!net_if(card, &i)) r = -ENXIO;
        else if (!i.on || !i.link) r = -ENETDOWN;
        else if (i.loop) r = -EOPNOTSUPP;
        else if (total > i.mtu + (s->bare ? 0 : HEAD) || (!s->bare && total < HEAD)) r = total < HEAD ? -EINVAL : -EMSGSIZE;
        else if (s->bare && !l) r = -EDESTADDRREQ;
        else {
            uint16_t proto = l && l->proto ? swap16(l->proto) : s->proto;
            if (s->bare) d = t, memcpy(d, l->mac, 6), memcpy(d + 6, i.mac, 6), d[12] = (uint8_t)(proto >> 8), d[13] = (uint8_t)proto;
            r = net_frame(i.nic, d, total + (s->bare ? HEAD : 0)) ? -ENOBUFS : 0;
        }
    } else {
        Ip dst = to ? ((const From *)to)->ip : s->to, src = s->ip;
        uint8_t proto = (uint8_t)s->proto, ttl = ip_wide(dst) ? s->ttl_wide : s->ttl;
        const size_t il = s->six ? 40 : 20;
        size_t skip = 0;
        if (to && ip_any(dst)) dst = s->six ? 1 : ip4(0x7f000001);
        r = ip_any(dst) ? -EDESTADDRREQ : is4(dst) == s->six ? -ENETUNREACH : 0;
        if (!r && s->whole) {
            if (total < il || (skip = s->six ? 40 : (d[0] & 15) * 4u) < 20 || skip > total) r = -EINVAL;
            else if (skip != il) r = -EOPNOTSUPP; /* (what is in a head besides) */
            else proto = d[s->six ? 6 : 9], ttl = d[s->six ? 7 : 8], src = s->six ? ip_on(ip_load(d + 8), ip_card(dst)) : ip4(get32(d + 12));
        }
        if (!r && s->kind == ECHO) {
            if (total < 8 || d[0] != (s->six ? 128 : 8) || d[1]) r = -EINVAL;
            else d[4] = (uint8_t)(s->id >> 8), d[5] = (uint8_t)s->id;
        }
        if (!r && ip_any(src) && !(src = net_src(dst))) r = -ENETUNREACH;
        if (!r && !net_src(dst)) r = -ENETUNREACH;
        int at = s->six ? s->sum : s->kind == ECHO ? 2 : -1;
        if (!r && at >= 0 && !s->whole) {
            if (total < (size_t)at + 2) r = -EINVAL;
            else {
                d[at] = d[at + 1] = 0;
                uint16_t sum = net_fold(net_sum(d, total, s->six ? net_pseudo(src, dst, proto, total) : 0));
                d[at] = (uint8_t)(sum >> 8), d[at + 1] = (uint8_t)sum;
            }
        }
        if (!r && total - skip > net_mtu(dst) - il) r = -EMSGSIZE;
        if (!r && net_proto(src, dst, proto, ttl, d + skip, total - skip)) r = -EHOSTUNREACH;
    }
    kfree(t);
    return r ? r : (long)total;
}
static long get(File *f, uint64_t flags, Lot **q)
{
    Sock *s = f->priv;
    if (flags & MSG_ERRQUEUE) return -EAGAIN;
    return tray_get(&s->tray, !(f->flags & O_NONBLOCK) && !(flags & MSG_DONTWAIT), s->patience ? poll_deadline(s->patience) : 0, flags & MSG_PEEK, q);
}
static long pk_read(File *f, uint64_t buf, uint64_t n, uint64_t)
{
    Lot *q;
    uint32_t said = 0;
    long r = get(f, 0, &q);
    return r || !q ? r : lot_out(q, &(Where){.at = buf, .left = n}, n, 0, &said);
}
static long pk_write(File *f, uint64_t buf, uint64_t n, uint64_t) { return send(f, &(Where){.at = buf, .left = n}, n, nullptr); }
static long pk_many(File *f, void *w, uint64_t total, bool write)
{
    Lot *q;
    uint32_t said = 0;
    if (write) return send(f, w, total, nullptr);
    long r = get(f, 0, &q);
    return r || !q ? r : lot_out(q, w, total, 0, &said);
}
static uint32_t pk_poll(File *f, uint32_t *stamp) { return tray_poll(&((Sock *)f->priv)->tray, stamp, nullptr) | POLLOUT; }
static void pk_close(File *f)
{
    Sock *s = f->priv;
    atomic_fetch_sub(s->kind == FRAMES ? &packet_taps : &packet_raws, 1);
    uint64_t fl = spin_lock(&socks);
    for (Sock **at = &all; *at; at = &(*at)->next)
        if (*at == s) {
            *at = s->next;
            break;
        }
    spin_unlock(&socks, fl);
    tray_close(&s->tray);
    joined_end(&s->joined);
    kfree(s->filter), kfree(s);
}
static long pk_ioctl(File *f, uint64_t cmd, uint64_t arg)
{
    int v = 0;
    Lot *q;
    if (cmd == 0x541b) { /* FIONREAD */
        if (!tray_get(&((Sock *)f->priv)->tray, false, 0, true, &q) && q) v = (int)q->len, lot_put(q);
        return copy_out(arg, &v, 4) ? -EFAULT : 0;
    }
    if (cmd != 0x5421) return net_ioctl(cmd, arg); /* FIONBIO */
    if (copy_in(&v, arg, 4)) return -EFAULT;
    f->flags = (f->flags & ~(uint32_t)O_NONBLOCK) | (v ? O_NONBLOCK : 0);
    return 0;
}
static const FileOps pk_ops = {.read = pk_read, .write = pk_write, .poll = pk_poll, .close = pk_close, .ioctl = pk_ioctl, .many = pk_many};
bool packet_is(File *f) { return f->ops == &pk_ops; }
long packet_open(Proc *p, uint64_t family, uint64_t type, uint64_t protocol)
{
    int t = (int)(type & 0xf);
    bool six = family == AF_INET6, echo = family != AF_PACKET && t == 2;
    if (family == AF_PACKET ? t != 2 && t != 3 : echo ? protocol != (six ? ICMP6 : ICMP) : t != 3) return -ESOCKTNOSUPPORT;
    if (!echo && !can(CAP_NET_RAW)) return -EPERM;
    if (family != AF_PACKET && (!protocol || protocol > 255)) return -EPROTONOSUPPORT;
    Sock *s = kzalloc(sizeof *s);
    File *f = s ? file_new(&pk_ops, 2 | (type & O_NONBLOCK), nullptr) : nullptr;
    if (!f) return kfree(s), -ENOMEM;
    s->kind = family == AF_PACKET ? FRAMES : echo ? ECHO : RAW, s->bare = t == 2, s->ttl = 64, s->ttl_wide = 1, s->six = six, s->ip = s->to = six ? 0 : ip4(0), s->sum = six && protocol == ICMP6 ? 2 : -1, s->whole = s->kind == RAW && protocol == 255 /* IPPROTO_RAW: only to send */;
    s->proto = family == AF_PACKET ? swap16((uint16_t)protocol) : protocol == 255 ? 0 : (uint16_t)protocol, f->priv = s;
    tray_init(&s->tray, 1024);
    uint64_t fl = spin_lock(&socks);
    if (echo)
        for (bool taken = true; taken;) {
            static uint16_t next;
            if (!(s->id = ++next)) continue;
            taken = false;
            for (const Sock *o = all; o; o = o->next) taken |= o->kind == ECHO && o->six == six && o->id == s->id;
        }
    s->next = all, all = s;
    spin_unlock(&socks, fl);
    atomic_fetch_add(s->kind == FRAMES ? &packet_taps : &packet_raws, 1);
    long r = fd_install(p, f, type & O_CLOEXEC);
    if (r < 0) file_put(f);
    return r;
}
typedef union {
    Link link;
    From inet;
} Any;
static long addr_in(const Sock *s, Any *a, uint16_t *port, uint64_t at, uint64_t len)
{
    memset(a, 0, sizeof *a);
    if (s->kind != FRAMES) return inet_in(s->six ? AF_INET6 : AF_INET, s->card ? s->card : s->wide, at, len, &a->inet.ip, port);
    if (len < 12) return -EINVAL;
    if (copy_in(a, at, MIN(len, sizeof(Link)))) return -EFAULT;
    return a->link.family == AF_PACKET ? 0 : -EAFNOSUPPORT;
}
static long addr_out(const Sock *s, uint64_t at, uint64_t ulen, const Any *a, uint16_t port)
{
    uint32_t len, is = sizeof(Link);
    if (!at) return 0;
    if (s->kind != FRAMES) return inet_out(s->six ? AF_INET6 : AF_INET, at, ulen, a->inet.ip, port);
    return copy_in(&len, ulen, 4) || copy_out(at, a, MIN(len, is)) || copy_out(ulen, &is, 4) ? -EFAULT : 0;
}
static long option(Sock *s, bool set, uint64_t level, uint64_t opt, uint64_t uval, uint64_t ulen)
{
    enum { SOCKET = 1, IP = 0, IP6 = 41, PACKET = 263 };
    uint64_t v[2] = {0};
    uint32_t len, n = 4;
    if (set) {
        if (level == SOCKET && opt == 26) return filter_in(s, uval, ulen);
        if (level == SOCKET && opt == 27) return filter_put(s, nullptr), 0;
        if (ulen && copy_in(v, uval, MIN(ulen, 16))) return -EFAULT;
        uint32_t x = (uint32_t)v[0];
        if (level == SOCKET && opt == 20 && ulen >= 16) s->patience = v[0] * 1000000000 + v[1] * 1000;
        if (level == SOCKET && opt == 25) { /* BINDTODEVICE */
            char name[16] = {0};
            memcpy(name, v, 15);
            int i = *name ? net_named(name) : 0;
            if (*name && !i) return -ENODEV;
            s->card = i;
        }
        if (level == SOCKET && opt == 62) s->card = (int)x; /* BINDTOIFINDEX */
        if ((level == IP6 || level == ICMP6) && !s->six) return -ENOPROTOOPT;
        if (level == IP6) {
            NetIf i;
            if (opt == 20 || opt == 21) return joined_set(&s->joined, opt, uval, ulen, s->wide ? s->wide : s->card);
            if (opt == 7) { /* CHECKSUM */
                if (s->proto == ICMP6) return -EINVAL;
                if ((int)x > 0 && x % 2) return -EINVAL;
                s->sum = (int)x < 0 ? -1 : (int)x;
            }
            if (opt == 16) s->ttl = (uint8_t)(x > 255 ? 64 : x);
            if (opt == 17 && x && !net_if((int)x, &i)) return -ENODEV;
            if (opt == 17) s->wide = (int)x;
            if (opt == 18) s->ttl_wide = (uint8_t)(x > 255 ? 1 : x);
            if (opt == 36) s->whole = x;
            if (opt == 49) s->says_where = x;
            if (opt == 51) s->says_ttl = x;
        }
        if (level == ICMP6 && opt == 1) return copy_in(s->deaf, uval, MIN(ulen, sizeof s->deaf)) ? -EFAULT : 0; /* ICMP6_FILTER */
        if (level == IP && s->kind != FRAMES) {
            if (opt == 33) s->ttl_wide = (uint8_t)x;
            if (opt == 2) s->ttl = (uint8_t)(x > 255 || !x ? 64 : x);
            if (opt == 3) s->whole = x;
            if (opt == 8) s->says_where = x;
            if (opt == 12) s->says_ttl = x;
        }
        if (level == PACKET && opt == 8) s->aux = x;
        if (level == PACKET && (opt == 5 || opt == 13 || opt == 18)) return -EOPNOTSUPP; /* rings shared with the program; going on as another; several in turn */
        return 0;
    }
    if (copy_in(&len, ulen, 4)) return -EFAULT;
    if (level == SOCKET) {
        if (opt == 3) v[0] = s->bare ? 2 : 3;
        if (opt == 7 || opt == 8) v[0] = 1 * MiB;
        if (opt == 38) v[0] = s->proto;
        if (opt == 39) v[0] = s->kind == FRAMES ? AF_PACKET : s->six ? AF_INET6 : AF_INET;
    } else if (level == ICMP6 && s->six && opt == 1) return n = MIN(len, sizeof s->deaf), copy_out(uval, s->deaf, n) || copy_out(ulen, &n, 4) ? -EFAULT : 0;
    else if (level == IP6 && s->six) v[0] = opt == 16 ? s->ttl : opt == 18 ? s->ttl_wide : opt == 7 ? (uint32_t)s->sum : opt == 24 ? net_mtu(s->to) : opt == 49 ? s->says_where : opt == 51 ? s->says_ttl : 0;
    else if (level == IP && opt == 2) v[0] = s->ttl;
    else if (level == PACKET && opt == 6) { /* STATISTICS, since the last time */
        uint64_t fl = spin_lock(&socks);
        uint32_t w[2] = {s->tray.came + s->lost, s->lost};
        s->tray.came = 0, s->lost = 0;
        spin_unlock(&socks, fl);
        memcpy(v, w, n = 8);
    } else if (level == PACKET && opt != 8) return -ENOPROTOOPT;
    n = MIN(n, len);
    return copy_out(uval, v, n) || copy_out(ulen, &n, 4) ? -EFAULT : 0;
}
static long extras(const Sock *s, const Msg *m, const Lot *q, const Any *from, uint64_t *used, uint32_t *said) /* what is said beside a message, to who asked for it */
{
    struct {
        uint64_t len;
        int32_t level, type;
        union {
            struct {
                uint32_t state, len, snap;
                uint16_t mac, net, vlan, vproto;
            } aux;
            uint32_t ttl;
            uint32_t where[3];
            struct {
                uint8_t ip[16];
                uint32_t card;
            } where6;
        };
        uint32_t pad;
    } c;
    for (int i = 0; i < 3; i++) {
        memset(&c, 0, sizeof c);
        if (i == 0 && s->aux) c.len = 16 + 20, c.level = 263, c.type = 8, c.aux.state = q->who[1], c.aux.len = q->who[0], c.aux.snap = q->len, c.aux.net = s->bare ? 0 : HEAD;
        if (i == 1 && s->says_ttl) c.len = 16 + 4, c.level = s->six ? 41 : 0, c.type = s->six ? 52 : 2, c.ttl = q->who[1];
        if (i == 2 && s->says_where) {
            NetWay w;
            uint32_t to = (uint32_t)q->to, wire = to << 24 | (to & 0xff00) << 8 | (to >> 8 & 0xff00) | to >> 24;
            int card = ip_card(from->inet.ip) ? ip_card(from->inet.ip) : net_way(from->inet.ip, &w) ? w.card : 0;
            if (s->six) c.len = 16 + 20, c.level = 41, c.type = 50, ip_store(c.where6.ip, ip_bare(q->to)), c.where6.card = (uint32_t)card;
            else c.len = 16 + 12, c.type = 8, c.where[0] = (uint32_t)card, c.where[1] = c.where[2] = wire;
        }
        if (!c.len) continue;
        if (*used + c.len > m->controllen) {
            *said |= MSG_CTRUNC;
            break;
        }
        uint64_t n = MIN(UP(c.len, 8), m->controllen - *used);
        if (copy_out(m->control + *used, &c, n)) return -EFAULT;
        *used += n;
    }
    return 0;
}
long packet_call(Proc *, File *f, uint64_t nr, const uint64_t a[6])
{
    Sock *s = f->priv;
    Any to, from;
    uint16_t port = 0;
    const uint32_t size = s->kind == FRAMES ? sizeof(Link) : sizeof(From);
    Msg m;
    Where w = {.at = a[1], .left = a[2]};
    uint64_t total, used = 0, fl;
    uint32_t said = 0;
    NetIf i;
    Lot *q;
    long r;
    switch (nr) {
    case 42: /* connect */
        if (s->kind == FRAMES) return -EOPNOTSUPP;
        if (a[2] >= 2 && !copy_in(&port, a[1], 2) && !port) to.inet.ip = s->six ? 0 : ip4(0); /* AF_UNSPEC: to nobody more than to others */
        else if ((r = addr_in(s, &to, &port, a[1], a[2]))) return r;
        else if (ip_any(to.inet.ip)) to.inet.ip = s->six ? 1 : ip4(0x7f000001);
        return ip_any(to.inet.ip) || net_src(to.inet.ip) ? s->to = to.inet.ip, 0 : -ENETUNREACH;
    case 49: /* bind */
        if ((r = addr_in(s, &to, &port, a[1], a[2]))) return r;
        if (s->kind != FRAMES) {
            Ip ip = to.inet.ip;
            if (!ip_any(ip) && net_to(ip) != 2) return -EADDRNOTAVAIL;
            fl = spin_lock(&socks);
            bool taken = false;
            for (const Sock *o = all; s->kind == ECHO && port && o; o = o->next) taken |= o != s && o->kind == ECHO && o->six == s->six && o->id == port;
            if (!taken) s->ip = ip;
            if (!taken && s->kind == ECHO && port) s->id = port;
            spin_unlock(&socks, fl);
            return taken ? -EADDRINUSE : 0;
        }
        if (to.link.card && !net_if(to.link.card, &i)) return -ENODEV;
        fl = spin_lock(&socks);
        s->card = to.link.card;
        if (to.link.proto) s->proto = swap16(to.link.proto);
        spin_unlock(&socks, fl);
        return 0;
    case 51: /* getsockname */
        memset(&to, 0, sizeof to);
        if (s->kind == FRAMES) {
            to.link = (Link){.family = AF_PACKET, .proto = swap16(s->proto), .card = s->card};
            if (s->card && net_if(s->card, &i)) to.link.kind = i.loop ? 772 : 1, to.link.halen = 6, memcpy(to.link.mac, i.mac, 6);
        } else to.inet.ip = ip_any(s->ip) && !ip_any(s->to) ? net_src(s->to) : s->ip;
        return addr_out(s, a[1], a[2], &to, s->kind == ECHO ? s->id : 0);
    case 52: /* getpeername */
        if (s->kind == FRAMES || ip_any(s->to)) return s->kind == FRAMES ? -EOPNOTSUPP : -ENOTCONN;
        to.inet.ip = s->to;
        return addr_out(s, a[1], a[2], &to, 0);
    case 44: /* sendto */
        if (a[4] && (r = addr_in(s, &to, &port, a[4], a[5]))) return r;
        return send(f, &w, a[2], a[4] ? &to : nullptr);
    case 46:
        if ((r = msg_in(a[1], &m, &w, &total)) || (m.name && (r = addr_in(s, &to, &port, m.name, m.namelen)))) return r;
        return send(f, &w, total, m.name ? &to : nullptr);
    case 45: /* recvfrom */
        if ((r = get(f, a[3], &q)) || !q) return r;
        memcpy(&from, q->data + q->len, size);
        r = lot_out(q, &w, a[2], a[3], &said);
        return r >= 0 && a[4] && addr_out(s, a[4], a[5], &from, 0) ? -EFAULT : r;
    case 47:
        if ((r = msg_in(a[1], &m, &w, &total)) || (r = get(f, a[2], &q))) return r;
        if (!q) return msg_done(a[1], 0, 0);
        memcpy(&from, q->data + q->len, size);
        if ((r = extras(s, &m, q, &from, &used, &said))) return lot_put(q), r;
        if ((r = lot_out(q, &w, total, a[2], &said)) < 0) return r;
        if (m.name && addr_out(s, m.name, a[1] + 8, &from, 0)) return -EFAULT;
        return msg_done(a[1], used, said) ? -EFAULT : r;
    case 48: return !ip_any(s->to) ? 0 : -ENOTCONN;
    case 54: return option(s, true, a[1], a[2], a[3], a[4]);
    case 55: return option(s, false, a[1], a[2], a[3], a[4]);
    }
    return -EOPNOTSUPP;
}
