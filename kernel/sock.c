/* Sockets: what a process opens to use the network, through Linux's calls (those within the machine are local.c's). Internet addresses, of IPv4
   or, for a socket of IPv6's, of both (IPv4's as ::ffff:a.b.c.d); two kinds: datagrams (UDP) and streams (TCP, in tcp.c). A socket is an open file, so read, write, poll, dup and close
   work on it as on any other. Of options only those mean something here that are looked at below; of a message's flags "do not
   wait", "wait for all of it", "only look", "no signal" and, for a datagram, "say how long it really was" are known. */
#include "fs.h"

enum { O_NONBLOCK = 0x800, O_CLOEXEC = 0x80000, MSG_DONTWAIT = 0x40, MSG_WAITALL = 0x100, MSG_PEEK = 2, MSG_TRUNC = 0x20, MSG_NOSIGNAL = 0x4000, AF_UNIX = 1, AF_INET = 2, AF_INET6 = 10, STREAM = 1, DGRAM = 2 };
#define UDP_MAX   65507
#define UDP_QUEUE (1 * MiB) /* of datagrams waiting to be read; more are dropped, as UDP may */
typedef struct Dgram {
    struct Dgram *next;
    Ip src, dst;
    uint32_t len;
    uint16_t sport;
    uint8_t ttl, tos;
    uint64_t when;
    uint8_t data[];
} Dgram;
typedef struct {
    Ip dst; /* where it was sent */
    uint8_t ttl, tos;
    uint64_t when; /* it came */
} Came;
typedef struct Sock {
    struct Sock *next, **prev; /* the datagram sockets (mine) */
    NetNs *net; /* with a reference */
    int type;
    bool six, only; /* of IPv6's; and only for that (IPV6_V6ONLY) */
    Tcp *tcp;
    Joined joined;
    int card;       /* the one it is about: SO_BINDTODEVICE; 0: any */
    int wide;       /* ... that what goes to a group leaves by */
    bool quiet, strict, uncut; /* what it sends to a group is not heard here; it hears only its own groups; what it sends does not go in pieces */
    uint8_t ttl, ttl_wide; /* how far what it sends may go, to one and to a group */
    /* a datagram socket: */
    Spin lock;
    WaitQ wait;
    uint16_t port, rport; /* port 0: not bound yet; rport 0: not connected */
    Ip ip, rip; /* ip 0, ip4(0): any of ours */
    bool early /* it may have an address that is not here yet: IP_FREEBIND */;
    bool shut; /* nothing more is waited for */
    struct { /* what is to become one datagram with what comes (MSG_MORE, UDP_CORK) */
        uint8_t *p; /* UDP_MAX bytes */
        uint32_t n;
        Ip ip;
        uint16_t port;
        bool on;
    } cork;
    uint8_t tos, says_when /* 1: in microseconds, 2: ns */;
    bool says_ttl, says_tos, says_ttl6, says_tos6; /* ... with what in its head */
    uint64_t patience[2]; /* SO_RCVTIMEO, SO_SNDTIMEO */
    bool lite;            /* UDP-Lite: with a checksum of so much of what it sends, and of that much at least of what comes; 0: of all */
    int cover, least;
    uint32_t most;        /* of data that waits: SO_RCVBUF */
    struct Kept {
        uint8_t level, opt;
        uint8_t n; /* words */
        int v[2];
    } kept[14]; /* options that were set, and are only told again */
    int nkept;
    bool shares_ip, shares_port; /* REUSEADDR, REUSEPORT: `shares`, as it was asked for */
    bool shares, refused, says_where, says_where6; /* the last it sent, or some before, found nobody; what comes is said to have come to which address (IP_PKTINFO) */
    Dgram *head, **tail;
    uint64_t queued;
    uint32_t came; /* for poll's stamp */
    uint32_t uid;
    uint64_t ino; /* its file's number */
} Sock;
typedef union {
    struct {
        uint16_t family, port; /* the port and the address as they go on the wire */
        uint8_t addr[4], zero[8];
    };
    struct {
        uint16_t family6, port6;
        uint32_t flow;
        uint8_t addr6[16];
        uint32_t card;
    };
} Addr;

static Spin mine;
static Sock *dgrams;

static uint32_t swap32(uint32_t v) { return v << 24 | (v & 0xff00) << 8 | (v >> 8 & 0xff00) | v >> 24; }
static uint16_t swap16(uint16_t v) { return (uint16_t)(v << 8 | v >> 8); }
long inet_in(int family, int card, uint64_t uaddr, uint64_t len, Ip *ip, uint16_t *port) /* an address of that family; card: where it is meant, if it does not say and it matters */
{
    Addr a = {0};
    if (len < 2) return -EINVAL;
    if (copy_in(&a, uaddr, MIN(len, sizeof a))) return -EFAULT;
    if (a.family != family) return -EAFNOSUPPORT;
    if (len < (family == AF_INET ? 16 : 24)) return -EINVAL;
    *port = swap16(a.port);
    if (family == AF_INET) return *ip = ip4((uint32_t)a.addr[0] << 24 | (uint32_t)a.addr[1] << 16 | (uint32_t)a.addr[2] << 8 | a.addr[3]), 0;
    *ip = ip_load(a.addr6);
    if (!ip_local(*ip)) return 0;
    if (len >= 28 && a.card) card = (int)a.card;
    NetIf i;
    if (!card || !net_if(card, &i)) return -EINVAL; /* such an address means nothing without a card */
    *ip = ip_on(*ip, card);
    return 0;
}
long inet_out(int family, uint64_t uaddr, uint64_t ulen, Ip ip, uint16_t port)
{
    Addr a = {0};
    uint32_t len, is = family == AF_INET ? 16 : 28;
    if (!uaddr) return 0;
    a.family = (uint16_t)family, a.port = swap16(port);
    if (family == AF_INET) memcpy(a.addr, &(uint32_t){swap32((uint32_t)ip)}, 4);
    else ip_store(a.addr6, ip_bare(ip)), a.card = (uint32_t)ip_card(ip);
    if (copy_in(&len, ulen, 4)) return -EFAULT;
    if (copy_out(uaddr, &a, MIN(len, is))) return -EFAULT;
    return copy_out(ulen, &is, 4);
}
static int family(const Sock *s) { return s->six ? AF_INET6 : AF_INET; }
static Ip any(const Sock *s) { return s->six ? 0 : ip4(0); }
static long addr_in(const Sock *s, uint64_t uaddr, uint64_t len, Ip *ip, uint16_t *port, bool either /* an address of IPv4's as such will do, too */)
{
    uint16_t f;
    if (s->six && either && len >= 16 && !copy_in(&f, uaddr, 2) && f == AF_INET) return s->only ? -EAFNOSUPPORT : inet_in(AF_INET, 0, uaddr, len, ip, port);
    return inet_in(family(s), s->card ? s->card : s->wide, uaddr, len, ip, port);
}
/* The groups that a socket is in, which it leaves when it is closed: from anybody's, whatever is sent to them comes to all who listen at that port. */
long joined_set(Joined *j, uint64_t opt, uint64_t uval, uint64_t ulen, int card) /* IPV6_JOIN_GROUP, IPV6_LEAVE_GROUP */
{
    struct {
        uint8_t ip[16];
        int32_t card;
    } q;
    if (ulen < sizeof q) return -EINVAL;
    if (copy_in(&q, uval, sizeof q)) return -EFAULT;
    bool in = opt == 20;
    Ip ip = ip_load(q.ip);
    if (q.card) card = q.card;
    NetIf n;
    for (int i = 2; !card && net_from(&i, &n); i++)
        if (n.on) card = i;
    if (is4(ip) || !ip_wide(ip)) return -EINVAL;
    if (!card || !net_if(card, &n)) return -ENODEV;
    return joined_one(j, in, ip_on(ip, card), card);
}
long joined_one(Joined *j, bool in, Ip ip, int card)
{
    int at = 0;
    while (at < j->n && !(j->ip[at] == ip && j->card[at] == card)) at++;
    if (in ? at < j->n : at == j->n) return in ? -EADDRINUSE : -EADDRNOTAVAIL;
    if (in && at == countof(j->ip)) return -ENOBUFS;
    long r = net_join(ip, card, in);
    if (r) return r;
    if (in) j->ip[at] = ip, j->card[at] = card, j->n++;
    else j->n--, j->ip[at] = j->ip[j->n], j->card[at] = j->card[j->n];
    return 0;
}
static int card_of(Ip ip) /* whose address that is; 0: none's */
{
    NetAddr a;
    if (ip_self(ip)) return 1;
    for (int i = 0; net_addr(i, &a); i++)
        if (a.ip == ip) return a.card;
    return 0;
}
/* IP_ADD_MEMBERSHIP and IP_DROP_MEMBERSHIP; IP_MULTICAST_IF, with *card: struct ip_mreq, ip_mreqn, or for the last an address alone */
static long group4(Joined *j, uint64_t opt, uint64_t uval, uint64_t ulen, int *card)
{
    uint8_t q[12] = {0};
    int32_t at = 0;
    if (ulen < (opt == 32 ? 4 : 8)) return -EINVAL;
    if (copy_in(q, uval, MIN(ulen, sizeof q))) return -EFAULT;
    const uint8_t *a = opt == 32 && ulen < 8 ? q : q + 4;
    Ip group = ip4((uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8 | q[3]), ip = ip4((uint32_t)a[0] << 24 | (uint32_t)a[1] << 16 | (uint32_t)a[2] << 8 | a[3]);
    if (ulen >= 12) memcpy(&at, q + 8, 4);
    NetIf i;
    if (at) {
        if (!net_if(at, &i)) return -ENODEV;
    } else if (!ip_any(ip) && !(at = card_of(ip))) return opt == 32 ? -EADDRNOTAVAIL : -ENODEV;
    if (opt == 32) return *card = at, 0;
    if (!ip_wide(group)) return -EINVAL;
    NetWay w;
    if (!at) at = *card;
    if (!at && net_way(group, &w)) at = w.card;
    return at ? joined_one(j, opt == 35, group, at) : -ENODEV;
}
static long group_any(Joined *j, bool in, int family, uint64_t uval, uint64_t ulen, int card) /* MCAST_JOIN_GROUP, MCAST_LEAVE_GROUP: struct group_req */
{
    uint32_t at;
    Ip ip;
    uint16_t port;
    NetIf i;
    NetWay w;
    if (ulen < 136) return -EINVAL;
    if (copy_in(&at, uval, 4)) return -EFAULT;
    if (at) card = (int)at;
    if (!card && family == AF_INET6)
        for (int k = 2; !card && net_from(&k, &i); k++)
            if (i.on) card = k;
    long r = inet_in(family, card, uval + 8, 128, &ip, &port);
    if (r) return r;
    if (!ip_wide(ip)) return -EINVAL;
    if (!card && net_way(ip, &w)) card = w.card;
    return card && net_if(card, &i) ? joined_one(j, in, ip_on(ip, card), card) : -ENODEV;
}
void joined_end(Joined *j)
{
    while (j->n) j->n--, net_join(j->ip[j->n], j->card[j->n], false);
}

static void udp_arrived(void *arg, Ip src, uint16_t sport, const uint8_t *data, size_t len, Ip dst, unsigned how) /* in an interrupt */
{
    Sock *s = arg;
    if (!data) { /* told only to a socket that is connected there: another would not know what of */
        spin_acquire(&s->lock);
        if (s->rport && s->rip == src && s->rport == sport) s->refused = true, s->came++, wq_wake(&s->wait, ALL);
        spin_release(&s->lock);
        poll_notify();
        return;
    }
    if (s->card && ip_card(src) && ip_card(src) != s->card) return;
    if (s->least && how >> 16 && (int)(how >> 16) < s->least) return;
    if (s->strict && ip_wide(dst)) {
        int i = 0;
        while (i < s->joined.n && s->joined.ip[i] != dst) i++;
        if (i == s->joined.n) return;
    }
    Dgram *d = s->queued + len <= s->most ? kmalloc(sizeof *d + len) : nullptr;
    if (!d) return;
    d->next = nullptr, d->src = src, d->dst = dst, d->sport = sport, d->len = (uint32_t)len, d->ttl = (uint8_t)how, d->tos = (uint8_t)(how >> 8), d->when = s->says_when ? wall_ns() : 0;
    memcpy(d->data, data, len);
    spin_acquire(&s->lock);
    if (s->rport && (s->rip != src || s->rport != sport)) { /* connected: from its other end only */
        spin_release(&s->lock);
        kfree(d);
        return;
    }
    *s->tail = d, s->tail = &d->next, s->queued += len, s->came++;
    wq_wake(&s->wait, ALL);
    spin_release(&s->lock);
    poll_notify();
}
static long udp_bind(Sock *s, Ip ip, uint16_t port)
{
    if (s->port) return -EINVAL;
    int p = udp_listen(ip, port, udp_arrived, s, s->shares, s->only, s->lite);
    if (p < 0) return -EADDRINUSE;
    s->ip = ip, s->port = (uint16_t)p;
    return 0;
}
static long refusal(Sock *s) /* said once */
{
    uint64_t f = spin_lock(&s->lock);
    long r = s->refused ? -ECONNREFUSED : 0;
    s->refused = false;
    spin_unlock(&s->lock, f);
    return r;
}
static long udp_out_of(Sock *s, const uint8_t *data, uint64_t n, Ip ip, uint16_t port, Ip from, int ttl, int tos) /* all is known */
{
    long r = s->refused ? refusal(s) : s->port ? 0 : udp_bind(s, any(s), 0);
    if (!r) r = udp_send(from, ip, s->port, port, data, n, ttl >= 0 ? (uint8_t)ttl : ip_wide(ip) ? s->ttl_wide : s->ttl, (tos >= 0 ? tos : s->tos) * NET_TOS | NET_WAIT | (s->quiet ? NET_QUIET : 0) | (s->wide ? s->wide : s->card) * NET_CARD, s->lite ? s->cover : -1) ? -EHOSTUNREACH : (long)n;
    return r;
}
static long udp_tx(Sock *s, Where *w, uint64_t n, Ip ip, uint16_t port, Ip from /* any: its own */, int ttl, int tos /* less than 0: its own */, bool more)
{
    uint8_t few[1472], *data = few;
    if (!port) ip = s->rip, port = s->rport;
    if (!port) return -EDESTADDRREQ;
    if (ip_any(ip)) ip = ip ? ip4(0x7f000001) : 1;
    if (ip_any(from)) from = s->ip;
    if (n > UDP_MAX || (s->uncut && n > net_mtu(ip) - (is4(ip) ? 28 : 48))) return -EMSGSIZE;
    if (!net_src(ip) || (s->only && is4(ip)) || (!ip_any(from) && is4(from) != is4(ip))) return -ENETUNREACH;
    if (more || s->cork.on || s->cork.p) {
        uint8_t *room = kmalloc(UDP_MAX), *whole = nullptr;
        if (!room) return -ENOBUFS;
        long e = where_move(w, room, n, false) ? -EFAULT : 0;
        uint64_t f = spin_lock(&s->lock);
        uint32_t all = 0;
        if (!e && s->cork.p && s->cork.n + n > UDP_MAX) e = -EMSGSIZE;
        if (!e && !s->cork.p) s->cork.p = room, s->cork.n = (uint32_t)n, s->cork.ip = ip, s->cork.port = port, room = nullptr;
        else if (!e) memcpy(s->cork.p + s->cork.n, room, n), s->cork.n += (uint32_t)n;
        if (!e && !more && !s->cork.on) whole = s->cork.p, all = s->cork.n, ip = s->cork.ip, port = s->cork.port, s->cork.p = nullptr;
        spin_unlock(&s->lock, f);
        kfree(room);
        if (!whole) return e ? e : (long)n;
        e = udp_out_of(s, whole, all, ip, port, from, ttl, tos);
        kfree(whole);
        return e < 0 ? e : (long)n;
    }
    if (n > sizeof few && !(data = kmalloc(n))) return -ENOBUFS;
    long r = where_move(w, data, n, false) ? -EFAULT : udp_out_of(s, data, n, ip, port, from, ttl, tos);
    if (data != few) kfree(data);
    return r;
}
static long udp_rx(Sock *s, Where *w, uint64_t n, bool nonblock, uint64_t flags, uint64_t uaddr, uint64_t ulen, Came *came)
{
    uint64_t f = spin_lock(&s->lock);
    const uint64_t end = s->patience[0] ? now_ns() + s->patience[0] : 0;
    while (!s->head)
        if (s->shut) {
            spin_unlock(&s->lock, f);
            return 0;
        } else if (s->refused) {
            spin_unlock(&s->lock, f);
            return refusal(s);
        } else {
            const int why = nonblock ? TIMEDOUT : wq_wait(&s->wait, &s->lock, end, ATT_SIG | ATT_KILL);
            if (why == WOKEN) continue;
            spin_unlock(&s->lock, f);
            return why == TIMEDOUT ? -EAGAIN : end ? -EINTR : -ERESTART;
        }
    Dgram *d = s->head;
    if (came) *came = (Came){d->dst, d->ttl, d->tos, d->when};
    if (flags & MSG_PEEK) { /* it stays, for anybody to take */
        Dgram *c = kmalloc(sizeof *c + d->len);
        if (c) memcpy(c, d, sizeof *c + d->len);
        d = c;
    } else {
        if (!(s->head = d->next)) s->tail = &s->head;
        s->queued -= d->len;
    }
    spin_unlock(&s->lock, f);
    if (!d) return -ENOBUFS;
    long r = where_move(w, d->data, MIN(n, d->len), true) ? -EFAULT : inet_out(family(s), uaddr, ulen, d->src, d->sport); /* what does not fit is lost, as it is said to be */
    if (!r) r = (long)(flags & MSG_TRUNC ? d->len : MIN(n, d->len));
    kfree(d);
    return r;
}

static long sock_tx(File *f, uint64_t ubuf, uint64_t n, uint64_t flags, Ip ip, uint16_t port)
{
    Sock *s = f->priv;
    if (s->type == DGRAM) return udp_tx(s, &(Where){.at = ubuf, .left = n}, n, ip, port, 0, -1, -1, flags & 0x8000);
    long r = tcp_write(s->tcp, ubuf, n, (f->flags & O_NONBLOCK) || (flags & MSG_DONTWAIT), flags & 0x8000);
    Thread *t = this_thread();
    if (r == -EPIPE && !(flags & MSG_NOSIGNAL)) sig_send(t->proc, t->tid, 13 /* SIGPIPE */, nullptr);
    return r;
}
static long sock_rx(File *f, uint64_t ubuf, uint64_t n, uint64_t flags, uint64_t uaddr, uint64_t ulen, uint64_t before)
{
    Sock *s = f->priv;
    bool nonblock = (f->flags & O_NONBLOCK) || (flags & MSG_DONTWAIT);
    return s->type == DGRAM ? udp_rx(s, &(Where){.at = ubuf, .left = n}, n, nonblock, flags, uaddr, ulen, nullptr)
                            : tcp_read(s->tcp, ubuf, n, (nonblock ? READ_NOWAIT : 0) | (flags & MSG_WAITALL ? READ_ALL : 0) | (flags & MSG_PEEK ? READ_PEEK : 0), before);
}
#define ITS(f, call) IN_NET(((Sock *)(f)->priv)->net, call)
static long sock_read(File *f, uint64_t buf, uint64_t n, uint64_t) { return ITS(f, sock_rx(f, buf, n, 0, 0, 0, 0)); }
static long sock_write(File *f, uint64_t buf, uint64_t n, uint64_t) { return ITS(f, sock_tx(f, buf, n, 0, 0, 0)); }
static long many(File *f, void *w, uint64_t total, bool write)
{
    Sock *s = f->priv;
    if (s->type == STREAM) return -ENOSYS;
    return write ? udp_tx(s, w, total, 0, 0, 0, -1, -1, false) : udp_rx(s, w, total, f->flags & O_NONBLOCK, 0, 0, 0, nullptr);
}
static uint32_t sock_poll(File *f, uint32_t *stamp)
{
    Sock *s = f->priv;
    if (s->type == STREAM) return tcp_poll(s->tcp, stamp);
    uint64_t fl = spin_lock(&s->lock);
    uint32_t m = POLLOUT | (s->head || s->shut ? POLLIN : 0) | (s->shut ? POLLRDHUP : 0) | (s->refused ? POLLERR | POLLIN : 0);
    stamp[0] = s->came, stamp[1] = 0;
    spin_unlock(&s->lock, fl);
    return m;
}
static void sock_close(File *f)
{
    Sock *s = f->priv;
    NetNs *was = net_enter(s->net);
    if (s->tcp) tcp_close(s->tcp);
    else if (s->prev) {
        uint64_t fl = spin_lock(&mine);
        if ((*s->prev = s->next)) s->next->prev = s->prev;
        spin_unlock(&mine, fl);
    }
    joined_end(&s->joined), kfree(s->cork.p);
    if (s->port) udp_unlisten(s, s->port);
    for (Dgram *d = s->head, *next; d; d = next) next = d->next, kfree(d);
    net_enter(was), net_put(s->net), kfree(s);
    poll_notify();
}
static long ioctl(File *f, uint64_t cmd, uint64_t arg)
{
    int v = 0;
    Sock *s = f->priv;
    if (s->type == STREAM && (cmd == 0x541b || cmd == 0x5411 || cmd == 0x8905)) { /* FIONREAD, TIOCOUTQ, SIOCATMARK (no byte goes before others) */
        v = cmd == 0x8905 ? 0 : (int)tcp_left(s->tcp, cmd == 0x5411);
        return copy_out(arg, &v, 4) ? -EFAULT : 0;
    }
    if (cmd == 0x8905) return -ENOTTY;
    if (cmd == 0x5411) return copy_out(arg, &v, 4) ? -EFAULT : 0; /* (a datagram has gone, or not) */
    if (cmd == 0x541b) { /* how long the next one is */
        uint64_t fl = spin_lock(&s->lock);
        v = s->head ? (int)s->head->len : 0;
        spin_unlock(&s->lock, fl);
        return copy_out(arg, &v, 4) ? -EFAULT : 0;
    }
    if (s->six && (cmd == 0x8916 || cmd == 0x8936 || cmd == 0x890b || cmd == 0x890c)) return -EOPNOTSUPP; /* (an address and a route of IPv6's the old way) */
    if (cmd != 0x5421) return net_ioctl(cmd, arg); /* FIONBIO: wait or do not, the old way to say it */
    if (copy_in(&v, arg, 4)) return -EFAULT;
    f->flags = (f->flags & ~(uint32_t)O_NONBLOCK) | (v ? O_NONBLOCK : 0);
    return 0;
}
static long sock_many(File *f, void *w, uint64_t total, bool write) { return ITS(f, many(f, w, total, write)); }
static long sock_ioctl(File *f, uint64_t cmd, uint64_t arg) { return ITS(f, ioctl(f, cmd, arg)); }
static const FileOps sock_ops = {.read = sock_read, .write = sock_write, .poll = sock_poll, .close = sock_close, .ioctl = sock_ioctl, .many = sock_many};

size_t udp_list(SockInfo *to, size_t room)
{
    size_t n = 0;
    uint64_t f = spin_lock(&mine);
    for (const Sock *s = dgrams; s; s = s->next)
        if (s->port && s->net == net_now() && n++ < room) to[n - 1] = (SockInfo){.type = DGRAM, .state = s->rport ? 1 : 7, .six = s->six, .only = s->only, .lip = s->ip, .rip = s->rip, .lport = s->port, .rport = s->rport, .in = (uint32_t)s->queued, .uid = s->uid, .ino = s->ino};
    spin_unlock(&mine, f);
    return n;
}
static long sock_open(Proc *p, int type, bool six, Tcp *tcp, const Sock *like /* a listener, or null */, uint64_t flags) /* a socket and a number for it; tcp: a connection it is to be of */
{
    Sock *s = kzalloc(sizeof *s);
    File *f = s ? file_new(&sock_ops, 2 /* read and write */ | (flags & O_NONBLOCK), nullptr) : nullptr;
    bool came = tcp;
    if (f && type == STREAM && !tcp) tcp = tcp_new(six);
    long r = !f || (type == STREAM && !tcp) ? -ENOMEM : 0;
    if (!r) {
        s->net = net_ref(net_now()), s->type = type, s->most = UDP_QUEUE, s->six = six, s->ip = any(s), s->ttl = 64, s->ttl_wide = 1, s->only = six && !came && net_knob6(K6_ALL, K6_ONLY), s->tcp = tcp, s->tail = &s->head, f->priv = s, s->ino = (uint64_t)f >> 6, s->uid = p->cred.uid;
        if (like) memcpy(s->kept, like->kept, sizeof s->kept), s->nkept = like->nkept, memcpy(s->patience, like->patience, sizeof s->patience), s->tos = like->tos;
        if (s->only && tcp) tcp_only(tcp, true);
        if (tcp) tcp_owned(tcp, s->ino, s->uid);
        else {
            uint64_t fl = spin_lock(&mine);
            if ((s->next = dgrams)) dgrams->prev = &s->next;
            s->prev = &dgrams, dgrams = s;
            spin_unlock(&mine, fl);
        }
        if ((r = fd_install(p, f, flags & O_CLOEXEC)) >= 0) return r;
        s->tcp = nullptr; /* (the caller's still, or ours to end here) */
        file_put(f);
        f = nullptr, s = nullptr;
    }
    if (tcp) tcp_close(tcp);
    kfree(f), kfree(s);
    return r;
}
/* What a message says beside its data: from which address of ours it is to go, or by which card. */
static long said_in(const Sock *s, const Msg *m, Ip *from, int *card, int *ttl, int *tos)
{
    struct {
        uint64_t len;
        int32_t level, type;
        uint8_t v[20];
        uint32_t pad;
    } c;
    for (uint64_t at = 0; m->control && at + 16 <= m->controllen; at += UP(c.len, 8)) {
        memset(&c, 0, sizeof c);
        if (copy_in(&c, m->control + at, MIN(m->controllen - at, sizeof c))) return -EFAULT;
        if (c.len < 16 || c.len > m->controllen - at) return -EINVAL;
        uint32_t w[3];
        memcpy(w, c.v, 12);
        if (c.level == 0 && c.type == 8 && c.len >= 28) *card = (int)w[0], *from = ip4(swap32(w[1]));
        if (c.len >= 20 && ((c.level == 0 && c.type == 2) || (c.level == 41 && c.type == 52))) { /* TTL, HOPLIMIT */
            if ((int)w[0] < -1 || (int)w[0] > 255 || (!w[0] && !c.level)) return -EINVAL;
            *ttl = (int)w[0];
        }
        if ((c.len >= 20 && c.level == 41 && c.type == 67) || (c.len >= 17 && c.level == 0 && c.type == 1)) { /* TCLASS, TOS */
            if (c.len >= 20 && ((int)w[0] < -1 || (int)w[0] > 255)) return -EINVAL;
            *tos = c.len >= 20 ? (int)w[0] : c.v[0];
        }
        if (c.level == 41 && c.type == 50 && c.len >= 36 && s->six) memcpy(card, c.v + 16, 4), *from = ip_on(ip_load(c.v), *card);
    }
    if (!ip_any(*from) && !s->early && net_to(*from) != 2) return -EINVAL;
    return 0;
}
/* A word of what comes with a message, as much of it as there is room for. */
static void keep(Sock *s, uint64_t level, uint64_t opt, uint64_t at, uint64_t len)
{
    struct Kept k = {.level = (uint8_t)level, .opt = (uint8_t)opt, .n = len >= 8 ? 2 : 1};
    if (len < 4 || level > 255 || opt > 255 || copy_in(k.v, at, k.n * 4u)) return;
    if (level == 1 && (opt == 1 || opt == 5 || opt == 6 || opt == 9 || opt == 10)) k.v[0] = k.v[0] != 0, k.n = 1;
    int i = 0;
    while (i < s->nkept && (s->kept[i].level != k.level || s->kept[i].opt != k.opt)) i++;
    if (i < (int)countof(s->kept)) s->kept[i] = k, s->nkept = MAX(s->nkept, i + 1);
}
static long tcp_option(Sock *s, uint64_t level, uint64_t opt, uint64_t at, uint64_t len) /* those that a connection wants to know of */
{
    static const uint64_t S = 1000000000;
    uint64_t t[2];
    int v[2] = {0};
    if (level == 1 && (opt == 20 || opt == 21)) {
        if (len < 16) return -EINVAL;
        if (copy_in(t, at, 16)) return -EFAULT;
        if (t[1] >= 1000000) return -EDOM;
        s->patience[opt == 21] = (long)t[0] < 0 || t[0] > 1ull << 32 ? 0 : t[0] * S + t[1] * 1000;
        if (s->tcp) tcp_want(s->tcp, opt == 20 ? TCP_RPATIENCE : TCP_WPATIENCE, s->patience[opt == 21]);
        return 0;
    }
    if (len < 4 || copy_in(v, at, MIN(len, 8))) return len < 4 ? 0 : -EFAULT;
    if (level == 1 && (opt == 8 || opt == 33) && !s->tcp) s->most = (uint32_t)MIN(MAX(2ll * v[0], 2304), (long long)UDP_QUEUE);
    if (s->lite && level == 136 && (opt == 10 || opt == 11)) { /* UDPLITE_SEND_CSCOV, RECV_ */
        const int n = v[0] < 0 ? 0 : v[0] > 65535 ? 65535 : v[0] && v[0] < 8 ? 8 : v[0];
        return opt == 10 ? (s->cover = n) : (s->least = n), 0;
    }
    if (level == 17 && opt == 1) { /* UDP_CORK */
        uint64_t f = spin_lock(&s->lock);
        uint8_t *whole = v[0] ? nullptr : s->cork.p;
        const uint32_t n = s->cork.n;
        s->cork.on = v[0];
        if (whole) s->cork.p = nullptr;
        spin_unlock(&s->lock, f);
        const long r = whole ? udp_out_of(s, whole, n, s->cork.ip, s->cork.port, s->ip, -1, -1) : 0;
        return kfree(whole), r < 0 ? r : 0;
    }
    if (!s->tcp) return 0;
    if (level == 1 && (opt == 7 || opt == 32 || opt == 8 || opt == 33)) tcp_want(s->tcp, opt == 7 || opt == 32 ? TCP_SMOST : TCP_RMOST, v[0] < 0 ? 0 : 2ull * (uint32_t)v[0]);
    if (level == 1 && opt == 13) tcp_want(s->tcp, TCP_HARD, len >= 8 && v[0] && !v[1]);
    if (level == 1 && opt == 9) tcp_want(s->tcp, TCP_ALIVE, v[0] != 0);
    if (level == 6 && opt == 3) tcp_want(s->tcp, TCP_CORK, v[0] != 0);
    if (level == 6 && opt >= 4 && opt <= 6) {
        if (v[0] < 1 || v[0] > (opt == 6 ? 127 : 32767)) return -EINVAL;
        tcp_want(s->tcp, opt == 4 ? TCP_IDLE : opt == 5 ? TCP_GAP : TCP_MOST, opt == 6 ? (uint64_t)v[0] : (uint64_t)v[0] * S);
    }
    return 0;
}
static bool tell(Msg *m, uint64_t *used, int level, int type, const void *v, size_t n) /* false: EFAULT */
{
    struct {
        uint64_t len;
        int32_t level, type;
        uint8_t v[24];
    } c = {MIN(16 + n, m->controllen - *used), level, type, {0}};
    if (!m->control || m->controllen - *used < 16) return m->flags |= 8 /* MSG_CTRUNC */, true;
    if (c.len < 16 + n) m->flags |= 8;
    memcpy(c.v, v, n);
    if (copy_out(m->control + *used, &c, c.len)) return false;
    *used += MIN(UP(16 + n, 8), m->controllen - *used);
    return true;
}
/* sendmsg and recvmsg: the same as sendto and recvfrom, with the address and the pieces of the buffer in a structure.
   They are one datagram; a stream takes or gives them in turn. */
static long sock_msg(File *f, uint64_t umsg, uint64_t flags, bool send)
{
    Sock *s = f->priv;
    Msg m;
    Ip to = 0, from = 0;
    Came came = {0};
    int ttl = -1, tos = -1;
    uint16_t port = 0;
    uint64_t v[2];
    long r, total = 0;
    bool cut = false;
    int card = 0;
    if (copy_in(&m, umsg, sizeof m)) return -EFAULT;
    if (m.name && (int)m.namelen < 0) return -EINVAL;
    if (m.iovlen > 1024) return -EMSGSIZE;
    if (send && s->type == DGRAM && (flags & 1)) return -EOPNOTSUPP; /* MSG_OOB */
    if (send && s->type == DGRAM && (r = said_in(s, &m, &from, &card, &ttl, &tos))) return r;
    if (send && s->type == DGRAM && m.name) {
        int was = s->wide; /* (the card may be told only here) */
        if (card) s->wide = card;
        r = addr_in(s, m.name, m.namelen, &to, &port, true), s->wide = was;
        if (r) return r;
    }
    if (s->type == DGRAM) {
        Where w;
        uint64_t room;
        if ((r = msg_in(umsg, &m, &w, &room))) return r;
        if (send) return udp_tx(s, &w, room, to, port, from, ttl, tos, flags & 0x8000);
        r = udp_rx(s, &w, room, (f->flags & O_NONBLOCK) || (flags & MSG_DONTWAIT), flags | MSG_TRUNC, m.name, umsg + 8, &came);
        if (r < 0) return r;
        cut = (uint64_t)r > room, total = cut && !(flags & MSG_TRUNC) ? (long)room : r;
    } else for (uint64_t i = 0; i < m.iovlen; i++) {
        if (copy_in(v, m.iov + 16 * i, 16)) return total ? total : -EFAULT;
        r = send ? sock_tx(f, v[0], v[1], flags | (s->tcp && i + 1 < m.iovlen ? 0x8000 : 0) /* they go together */, 0, 0) : sock_rx(f, v[0], v[1], flags | MSG_TRUNC | (total && !(flags & MSG_WAITALL) ? MSG_DONTWAIT : 0), m.name, umsg + 8, (uint64_t)total);
        if (r < 0 && !total) return r;
        if (r < 0) break;
        total += r;
        if ((uint64_t)r < v[1]) break;
    }
    if (!send) { /* what comes with it: when, to which address, and what is in its head */
        const Ip dst = came.dst;
        uint64_t used = 0;
        m.flags = (cut ? MSG_TRUNC : 0) | (uint32_t)(flags & (1u << 30));
        const bool any = s->type == DGRAM;
        bool ok = true;
        if (any && s->says_when) { /* SO_TIMESTAMP, SO_TIMESTAMPNS */
            const uint64_t t = came.when ? came.when : wall_ns(), v2[2] = {t / 1000000000, s->says_when == 2 ? t % 1000000000 : t % 1000000000 / 1000};
            ok = tell(&m, &used, 1, s->says_when == 2 ? 35 : 29, v2, 16);
        }
        if (any && dst && (s->says_where6 || (s->says_where && is4(dst)))) {
            NetAddr at;
            card = ip_self(dst) ? 1 : ip_card(dst);
            for (int i = 0; !ip_self(dst) && !ip_card(dst) && net_addr(i, &at); i++)
                if (at.ip == dst || at.bcast == dst || (!card && at.card > 1)) card = at.card; /* (for one to everybody everywhere: some card) */
            uint8_t six[20];
            const uint32_t four[3] = {(uint32_t)card, swap32((uint32_t)dst), swap32((uint32_t)dst)};
            ip_store(six, ip_bare(dst)), memcpy(six + 16, &card, 4);
            ok = ok && (s->says_where6 ? tell(&m, &used, 41, 50, six, 20) : tell(&m, &used, 0, 8, four, 12)); /* IPV6_PKTINFO, IP_PKTINFO */
        }
        const int hops = came.ttl, kind = came.tos;
        if (any && dst && is4(dst)) {
            if (s->says_ttl) ok = ok && tell(&m, &used, 0, 2, &hops, 4);
            if (s->says_tos) ok = ok && tell(&m, &used, 0, 1, &came.tos, 1);
        } else if (any && dst) {
            if (s->says_ttl6) ok = ok && tell(&m, &used, 41, 52, &hops, 4);
            if (s->says_tos6) ok = ok && tell(&m, &used, 41, 67, &kind, 4);
        }
        m.controllen = used;
        if (!ok || copy_out(umsg + 40, &m.controllen, 8) || copy_out(umsg + 48, &m.flags, 4)) return -EFAULT;
    }
    return total;
}

int sock_error(File *f)
{
    if (f->ops != &sock_ops) return 0;
    Sock *s = f->priv;
    return s->type == STREAM ? tcp_error(s->tcp) : (int)-refusal(s);
}
bool sock_is(File *f) { return f->ops == &sock_ops || f->ops == &local_ops || netlink_is(f) || packet_is(f); }
static long option6(Sock *s, uint64_t opt, uint64_t uval, uint64_t ulen) /* setsockopt's, level IPPROTO_IPV6; one that is not known does nothing */
{
    int v = 0;
    if (opt == 20 || opt == 21) return joined_set(&s->joined, opt, uval, ulen, s->wide ? s->wide : s->card);
    if (opt == 42 || opt == 45) return group_any(&s->joined, opt == 42, AF_INET6, uval, ulen, s->wide ? s->wide : s->card);
    if (ulen >= 4 && copy_in(&v, uval, 4)) return -EFAULT;
    bool known = opt == 19 || opt == 29 || opt == 23 || opt == 62 || opt == 26 || opt == 16 || opt == 17 || opt == 18 || opt == 49 || opt == 78 || opt == 51 || opt == 66 || opt == 67;
    if (known && ulen < 4) return -EINVAL;
    NetIf i;
    switch (opt) {
    case 26: /* V6ONLY */
        if (s->tcp ? tcp_bound(s->tcp) : s->port) return -EINVAL;
        s->only = v;
        if (s->tcp) tcp_only(s->tcp, v);
        break;
    case 16: case 18: /* UNICAST_HOPS, MULTICAST_HOPS */
        if (v < -1 || v > 255) return -EINVAL;
        *(opt == 16 ? &s->ttl : &s->ttl_wide) = (uint8_t)(v < 0 ? opt == 16 ? 64 : 1 : v);
        break;
    case 17: /* MULTICAST_IF */
        if (v && !net_if(v, &i)) return -ENODEV;
        s->wide = v;
        break;
    case 19: s->quiet = !v; break; /* MULTICAST_LOOP */
    case 29: s->strict = !v; break; /* MULTICAST_ALL */
    case 23: s->uncut = v == 2 || v == 3; break; /* MTU_DISCOVER: DO, PROBE */
    case 62: s->uncut = v; break; /* DONTFRAG */
    case 49: s->says_where6 = v; break; /* RECVPKTINFO */
    case 51: s->says_ttl6 = v; break; /* RECVHOPLIMIT */
    case 66: s->says_tos6 = v; break; /* RECVTCLASS */
    case 67: /* TCLASS */
        if (v < -1 || v > 255) return -EINVAL;
        s->tos = v < 0 ? 0 : (uint8_t)v;
        break;
    case 78: s->early = v; break; /* FREEBIND */
    }
    return 0;
}
/* recvmmsg: several messages, until there is one to wait for that need not be, or the time is over (looked at between two of them only, as on Linux) */
static long rx_many(Proc *p, uint64_t fd, uint64_t at, uint64_t most, uint64_t flags, uint64_t utime)
{
    enum { EACH = 64, WAITFORONE = 0x10000 };
    uint64_t ts[2], until = 0, now;
    long n = 0, one = 0;
    if (utime && copy_in(ts, utime, 16)) return -EFAULT;
    if (utime && (ts[0] >> 63 || ts[1] >= 1000000000)) return -EINVAL;
    if (utime) until = now_ns() + MIN(ts[0], 1ull << 32) * 1000000000 + ts[1];
    for (; n < (long)MIN(most, 1024); n++, at += EACH) {
        sock_syscall(p, 47, (uint64_t[6]){fd, at, flags & ~(uint64_t)WAITFORONE}, &one);
        if (one < 0) break;
        uint32_t len = (uint32_t)one;
        if (copy_out(at + EACH - 8, &len, 4)) return n ? n : -EFAULT;
        if (flags & WAITFORONE) flags |= MSG_DONTWAIT;
        if (utime && now_ns() >= until) {
            n++;
            break;
        }
    }
    now = now_ns();
    if (utime && n && copy_out(utime, (uint64_t[2]){now < until ? (until - now) / 1000000000 : 0, now < until ? (until - now) % 1000000000 : 0}, 16)) return -EFAULT;
    return n ? n : one;
}
/* What is wrong with a call whatever socket it is about; or 0 */
static long amiss(uint64_t nr, const uint64_t a[6])
{
    enum { ERRQUEUE = 0x2000, OOB = 1 };
    const uint64_t flags = nr == 45 ? a[3] : nr == 47 ? a[2] : 0;
    if (flags & ERRQUEUE) return -EAGAIN; /* there is nothing ever there */
    if (flags & OOB) return -EINVAL;      /* and no byte goes before others */
    if ((nr == 42 || nr == 49) && (uint32_t)a[2] > 128) return -EINVAL;
    if (nr == 44 && a[4] && (uint32_t)a[5] > 128) return -EINVAL;
    if (nr == 48 && a[1] > 2) return -EINVAL;
    if (nr == 54 && ((int)a[4] < 0)) return -EINVAL;
    int len;
    const uint64_t at = nr == 43 || nr == 288 || nr == 51 || nr == 52 ? a[2] : nr == 45 ? a[5] : nr == 55 ? a[4] : 0;
    if (nr == 51 || nr == 52 || nr == 55 || (at && a[nr == 45 ? 4 : 1])) {
        if (copy_in(&len, at, 4)) return -EFAULT;
        if (len < 0) return -EINVAL;
        if ((nr == 51 || nr == 52) && len && !a[1]) return -EFAULT;
    }
    return 0;
}
static long kind_of(uint64_t family, uint64_t how, uint64_t proto) /* socket's and socketpair's arguments */
{
    const int type = (int)(how & 0xf);
    if ((how & ~0x8080full) || type > 10 || !type) return -EINVAL;
    if (family == AF_UNIX && proto && proto != AF_UNIX) return -EPROTONOSUPPORT;
    return 0;
}
bool sock_syscall(Proc *p, uint64_t nr, const uint64_t a[6], long *r)
{
    if (nr == 299) return *r = rx_many(p, a[0], a[1], (uint32_t)a[2], (uint32_t)a[3], a[4]), true;
    if (nr == 307) { /* sendmmsg: several messages, until one does not go */
        enum { EACH = 64 };
        uint32_t n = 0, len;
        for (*r = 0; n < MIN(a[2], 1024); n++) {
            uint64_t at = a[1] + n * EACH;
            long one;
            sock_syscall(p, 46, (uint64_t[6]){a[0], at, a[3]}, &one);
            if (one < 0) {
                if (!n) *r = one;
                break;
            }
            len = (uint32_t)one;
            if (copy_out(at + EACH - 8, &len, 4)) {
                *r = n ? 0 : -EFAULT;
                break;
            }
        }
        if (n) *r = n;
        return true;
    }
    if (!(nr >= 41 && nr <= 55) && nr != 288) return false;
    if ((nr == 41 || nr == 53) && (*r = kind_of((uint32_t)a[0], (uint32_t)a[1], (uint32_t)a[2]))) return true;
    if (nr == 41) { /* socket */
        int type = (int)(a[1] & 0xf);
        bool six = a[0] == AF_INET6;
        *r = a[0] == AF_UNIX ? local_open(p, a[1]) : a[0] == 16 /* AF_NETLINK */ ? netlink_open(p, a[1], a[2]) : a[0] == 17 /* AF_PACKET */ || ((a[0] == AF_INET || six) && (type == 3 || (type == DGRAM && a[2] == (six ? 58 : 1)))) ? packet_open(p, a[0], a[1], a[2]) : a[0] != AF_INET && !six ? -EAFNOSUPPORT : (type != STREAM && type != DGRAM) || (a[2] && a[2] != (type == STREAM ? 6 : 17) && !(type == DGRAM && a[2] == 136)) ? -EPROTONOSUPPORT : sock_open(p, type, six, nullptr, nullptr, a[1]);
        File *made = *r >= 0 && type == DGRAM && a[2] == 136 && (a[0] == AF_INET || six) ? fd_get(p, (uint64_t)*r) : nullptr;
        if (made && made->ops == &sock_ops) ((Sock *)made->priv)->lite = true;
        if (made) file_put(made);
        return true;
    }
    if (nr == 53) { /* socketpair */
        *r = a[0] == AF_UNIX ? local_pair(p, a[1], a[3]) : a[0] == AF_INET || a[0] == AF_INET6 ? ((a[1] & 15) == 3 && !a[2]) || (a[2] && a[2] != ((a[1] & 15) == STREAM ? 6 : 17)) ? -EPROTONOSUPPORT : -EOPNOTSUPP : -EAFNOSUPPORT;
        return true;
    }
    File *f = fd_get(p, a[0]);
    if (f && sock_is(f) && (*r = amiss(nr, a))) return file_put(f), true;
    if (f && (f->ops == &local_ops || netlink_is(f) || packet_is(f))) {
        *r = f->ops == &local_ops ? local_call(p, f, nr, a) : packet_is(f) ? packet_call(p, f, nr, a) : netlink_call(p, f, nr, a);
        file_put(f);
        return true;
    }
    if (!f || f->ops != &sock_ops) {
        const bool path = f && file_only_place(f);
        if (f) file_put(f);
        *r = f && !path ? -ENOTSOCK : -EBADF;
        return true;
    }
    Sock *s = f->priv;
    bool tcp = s->type == STREAM, nonblock = f->flags & O_NONBLOCK;
    Ip ip = 0, lip = 0, rip = 0;
    uint32_t len;
    uint16_t port = 0, lport = 0, rport = 0;
    int v = 0;
    Tcp *c;
    NetNs *was = net_enter(s->net);
    switch (nr) {
    case 42: /* connect */
        if (tcp && a[2] >= 2 && !copy_in(&port, a[1], 2) && !port) {
            tcp_disconnect(s->tcp), *r = 0;
            break;
        }
        if (!tcp && a[2] >= 2 && !copy_in(&port, a[1], 2) && !port) *r = 0; /* AF_UNSPEC: not any more */
        else if ((*r = addr_in(s, a[1], a[2], &ip, &port, !tcp))) break;
        if (ip_any(ip) && port) ip = ip ? ip4(0x7f000001) : 1;
        if (tcp)
            *r = tcp_connect(s->tcp, ip, port, nonblock);
        else if (ip && (!net_src(ip) || (s->only && is4(ip)) || (!ip_any(s->ip) && is4(s->ip) != is4(ip)))) *r = -ENETUNREACH; /* (who asks for a name's addresses finds out so which of them will do) */
        else if (!(*r = s->port ? 0 : udp_bind(s, any(s), 0))) {
            uint64_t fl = spin_lock(&s->lock);
            s->rip = ip, s->rport = port;
            spin_unlock(&s->lock, fl);
        }
        break;
    case 43: case 288: /* accept, accept4 */
        if (!tcp) {
            *r = -EOPNOTSUPP;
            break;
        }
        if (!(c = tcp_accept(s->tcp, nonblock, r))) break;
        tcp_names(c, &lip, &lport, &rip, &rport);
        if ((*r = sock_open(p, STREAM, s->six, c, s, nr == 288 ? a[3] : 0)) >= 0 && inet_out(family(s), a[1], a[2], rip, rport)) *r = -EFAULT; /* (the socket stays: it was accepted) */
        break;
    case 44: /* sendto */
        if (!tcp && (a[3] & 1)) {
            *r = -EOPNOTSUPP;
            break;
        }
        if (a[4] && !tcp && (*r = addr_in(s, a[4], a[5], &ip, &port, true))) break;
        *r = sock_tx(f, a[1], a[2], a[3], ip, port);
        break;
    case 45: *r = sock_rx(f, a[1], a[2], a[3], a[4], a[5], 0); break; /* recvfrom */
    case 46: *r = sock_msg(f, a[1], a[2], true); break;
    case 47: *r = sock_msg(f, a[1], a[2], false); break;
    case 48: /* shutdown. A datagram socket's reader is woken, connected or not */
        if (tcp) {
            *r = tcp_shutdown(s->tcp, a[1] != 1, a[1] != 0);
            break;
        }
        if (a[1] != 1) {
            uint64_t held = spin_lock(&s->lock);
            s->shut = true, s->came++;
            wq_wake(&s->wait, ALL);
            spin_unlock(&s->lock, held);
            poll_notify();
        }
        *r = s->rport ? 0 : -ENOTCONN;
        break;
    case 49: /* bind */
        if ((*r = addr_in(s, a[1], a[2], &ip, &port, false))) break;
        *r = port && port < 1024 && !net_can(CAP_NET_BIND_SERVICE) ? -EACCES : s->only && is4(ip) ? -EINVAL : tcp ? tcp_bind(s->tcp, ip, port, s->early) : !ip_any(ip) && !s->early && !net_to(ip) && !ip_wide(ip) ? -EADDRNOTAVAIL : udp_bind(s, ip, port);
        break;
    case 50: *r = tcp ? tcp_listen(s->tcp, (int)a[1]) : -EOPNOTSUPP; break;
    case 51: case 52: /* getsockname, getpeername */
        if (tcp)
            tcp_names(s->tcp, &lip, &lport, &rip, &rport);
        else
            lip = !ip_any(s->ip) ? s->ip : s->rip ? net_src(s->rip) : s->ip, lport = s->port, rip = s->rip, rport = s->rport;
        *r = nr == 52 && (!rport || (tcp && tcp_over(s->tcp))) ? -ENOTCONN : inet_out(family(s), a[1], a[2], nr == 51 ? lip : rip, nr == 51 ? lport : rport);
        break;
    case 54: /* setsockopt: whatever it was, as far as anybody can tell it was done */
        *r = 0;
        if (!a[1] && a[2] >= 64) *r = -ENOPROTOOPT; /* (iptables', of the old kind) */
        else if ((a[1] != 0 && a[1] != 1 && a[1] != 41 && a[1] != (tcp ? 6 : s->lite ? 136 : 17)) || (int)a[2] < 0) *r = -ENOPROTOOPT;
        else if (a[1] == 1 && a[2] != 25 && a[2] != 13 && a[4] < 4) *r = -EINVAL;
        else if (a[4] && copy_in(&v, a[3], MIN(a[4], 4))) *r = -EFAULT;
        v = 0;
        if (*r || (*r = tcp_option(s, a[1], a[2], a[3], a[4]))) break;
        keep(s, a[1], a[2], a[3], a[4]);
        if (a[1] == 1 && (a[2] == 2 || a[2] == 15) && a[4] >= 4 && !(*r = copy_in(&v, a[3], 4) ? -EFAULT : 0)) *(a[2] == 2 ? &s->shares_ip : &s->shares_port) = v, s->shares = s->shares_ip || s->shares_port; /* REUSEADDR, REUSEPORT */
        if (a[1] == 1 && (a[2] == 29 || a[2] == 35) && !(*r = copy_in(&v, a[3], 4) ? -EFAULT : 0)) s->says_when = v ? a[2] == 35 ? 2 : 1 : 0; /* TIMESTAMP, TIMESTAMPNS */
        if (a[1] == 0 && (a[2] == 1 || a[2] == 12 || a[2] == 13) && a[4] && !(*r = copy_in(&v, a[3], a[4] < 4 ? 1 : 4) ? -EFAULT : 0)) { /* TOS, RECVTTL, RECVTOS */
            if (a[2] == 1) s->tos = (uint8_t)v;
            else *(a[2] == 12 ? &s->says_ttl : &s->says_tos) = v;
        }
        if (a[1] == 0 && a[2] == 15 && a[4] >= 4 && !(*r = copy_in(&v, a[3], 4) ? -EFAULT : 0)) s->early = v;
        if (a[1] == 1 && a[2] == 25) { /* BINDTODEVICE: there has to be such a card */
            char name[16] = {0};
            *r = copy_in(name, a[3], MIN(a[4], 15)) ? -EFAULT : *name && !net_named(name) ? -ENODEV : 0;
            if (!*r) s->card = *name ? net_named(name) : 0;
        }
        if (a[1] == 1 && a[2] == 62 && a[4] >= 4 && !(*r = copy_in(&v, a[3], 4) ? -EFAULT : 0)) s->card = v; /* BINDTOIFINDEX */
        if (a[1] == 0 && (a[2] == 2 || a[2] == 33) && a[4] && !(*r = copy_in(&v, a[3], MIN(a[4], 4)) ? -EFAULT : v < -1 || v > 255 || (!v && a[2] == 2) ? -EINVAL : 0)) *(a[2] == 2 ? &s->ttl : &s->ttl_wide) = (uint8_t)(v < 0 ? a[2] == 2 ? 64 : 1 : v); /* IP_TTL, IP_MULTICAST_TTL */
        if (a[1] == 0 && (a[2] == 32 || a[2] == 35 || a[2] == 36)) v = s->wide ? s->wide : s->card, *r = group4(&s->joined, a[2], a[3], a[4], a[2] == 32 ? &s->wide : &v); /* IP_MULTICAST_IF, ADD_, DROP_MEMBERSHIP */
        if (a[1] == 0 && (a[2] == 42 || a[2] == 45)) *r = group_any(&s->joined, a[2] == 42, AF_INET, a[3], a[4], s->wide ? s->wide : s->card);
        if (a[1] == 0 && (a[2] == 37 || a[2] == 38 || a[2] == 39 || a[2] == 40)) *r = -ENOPROTOOPT; /* (from some and not from others: not here) */
        if (a[1] == 0 && (a[2] == 34 || a[2] == 49 || a[2] == 10) && a[4] && !(*r = copy_in(&v, a[3], MIN(a[4], 4)) ? -EFAULT : 0)) *(a[2] == 34 ? &s->quiet : a[2] == 49 ? &s->strict : &s->uncut) = a[2] == 10 ? v == 2 || v == 3 : !v; /* IP_MULTICAST_LOOP, IP_MULTICAST_ALL, IP_MTU_DISCOVER */
        if (a[1] == 41) *r = s->six ? option6(s, a[2], a[3], a[4]) : -ENOPROTOOPT;
        if (a[1] == 0 && a[2] == 8 && !tcp && a[4] >= 4 && !(*r = copy_in(&v, a[3], 4) ? -EFAULT : 0)) s->says_where = v; /* IP_PKTINFO */
        break;
    case 55: /* getsockopt: the error a connection ended with (read once) and the socket's kind are real; the rest are 0 */
        if ((a[1] != 0 && a[1] != 1 && a[1] != 41 && a[1] != (tcp ? 6 : s->lite ? 136 : 17)) || (int)a[2] < 0) {
            *r = (int)a[2] < 0 ? -ENOPROTOOPT : -EOPNOTSUPP;
            break;
        }
        if (a[1] == 1 && (a[2] == 20 || a[2] == 21)) {
            const uint64_t t = s->patience[a[2] == 21], tv[2] = {t / 1000000000, t % 1000000000 / 1000};
            *r = copy_in(&len, a[4], 4) || copy_out(a[3], tv, MIN(len, 16)) || (len = MIN(len, 16), copy_out(a[4], &len, 4)) ? -EFAULT : 0;
            break;
        }
        int two[2] = {0};
        uint32_t whole = a[1] == 1 && a[2] == 13 ? 8 : 4; /* (SO_LINGER has two) */
        for (int i = 0; i < s->nkept; i++)
            if (s->kept[i].level == a[1] && s->kept[i].opt == a[2]) v = two[0] = s->kept[i].v[0], two[1] = s->kept[i].v[1];
        if (a[1] == 6 && !v) v = a[2] == 4 ? 7200 : a[2] == 5 ? 75 : a[2] == 6 ? 9 : a[2] == 2 ? 536 : 0;
        if (a[1] == 1 && a[2] == 30) v = tcp && tcp_listens(s->tcp);
        if (a[1] == 1 && a[2] == 4) v = tcp ? tcp_error(s->tcp) : (int)-refusal(s);
        if (a[1] == 1 && a[2] == 3) v = s->type;
        if (a[1] == 1 && (a[2] == 2 || a[2] == 15)) v = a[2] == 2 ? s->shares_ip : s->shares_port;
        if (a[1] == 1 && (a[2] == 29 || a[2] == 35)) v = s->says_when == (a[2] == 35 ? 2 : 1);
        if (a[1] == 0 && (a[2] == 1 || a[2] == 12 || a[2] == 13)) v = a[2] == 1 ? s->tos : a[2] == 12 ? s->says_ttl : s->says_tos;
        if (a[1] == 1 && (a[2] == 7 || a[2] == 8)) v = v ? (int)MIN(MAX(2ll * v, a[2] == 7 ? 4608 : 2304), (long long)MiB) : tcp ? 1 * MiB : UDP_QUEUE;
        if (a[1] == 1 && a[2] == 38) v = tcp ? 6 : s->lite ? 136 : 17;
        if (a[1] == 136 && s->lite) v = a[2] == 10 ? s->cover : a[2] == 11 ? s->least : 0;
        if (a[1] == 1 && a[2] == 39) v = family(s);
        if (a[1] == 0 && a[2] == 2) v = s->ttl;
        if (a[1] == 0 && a[2] == 33) v = s->ttl_wide;
        if (a[1] == 0 && a[2] == 32) v = s->wide ? (int)swap32(net_card_ip4(s->wide)) : 0;
        if (a[1] == 0 && a[2] == 34) v = !s->quiet;
        if (a[1] == 0 && a[2] == 49) v = !s->strict;
        if (a[1] == 41 && !s->six) {
            *r = -ENOPROTOOPT;
            break;
        }
        if (a[1] == 41) v = a[2] == 26 ? s->only : a[2] == 16 ? s->ttl : a[2] == 18 ? s->ttl_wide : a[2] == 17 ? s->wide : a[2] == 19 ? !s->quiet : a[2] == 29 ? !s->strict : a[2] == 62 ? s->uncut : a[2] == 49 ? s->says_where6 : a[2] == 78 ? s->early : a[2] == 51 ? s->says_ttl6 : a[2] == 66 ? s->says_tos6 : a[2] == 67 ? s->tos : 0;
        if (a[1] == 0 && a[2] == 15) v = s->early;
        if ((a[1] == 0 && a[2] == 14) || (a[1] == 41 && a[2] == 24)) { /* IP_MTU, on the way to its other end */
            if (tcp) tcp_names(s->tcp, &lip, &lport, &rip, &rport);
            else rip = s->rip;
            v = (int)net_mtu(rip);
        }
        if (a[1] == 0 && a[2] == 4) { /* IP_OPTIONS: none, and that is no bytes */
            len = 0, *r = copy_out(a[4], &len, 4) ? -EFAULT : 0;
            break;
        }
        two[0] = v;
        *r = copy_in(&len, a[4], 4) || copy_out(a[3], two, MIN(len, whole)) || (len = MIN(len, whole), copy_out(a[4], &len, 4)) ? -EFAULT : 0;
        break;
    default: *r = -ENOSYS;
    }
    net_enter(was);
    file_put(f);
    return true;
}
