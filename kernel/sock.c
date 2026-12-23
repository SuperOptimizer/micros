/* Sockets: what a process opens to use the network, through Linux's calls (those within the machine are local.c's). Internet addresses only (IPv4), of two
   kinds: datagrams (UDP) and streams (TCP, in tcp.c). A socket is an open file, so read, write, poll, dup and close
   work on it as on any other. Of options only those mean something here that are looked at below; of a message's flags "do not
   wait", "wait for all of it", "only look", "no signal" and, for a datagram, "say how long it really was" are known. */
#include "fs.h"

enum { O_NONBLOCK = 0x800, O_CLOEXEC = 0x80000, MSG_DONTWAIT = 0x40, MSG_WAITALL = 0x100, MSG_PEEK = 2, MSG_TRUNC = 0x20, MSG_NOSIGNAL = 0x4000, AF_UNIX = 1, AF_INET = 2, STREAM = 1, DGRAM = 2 };
#define UDP_MAX   65507
#define UDP_QUEUE (1 * MiB) /* of datagrams waiting to be read; more are dropped, as UDP may */
typedef struct Dgram {
    struct Dgram *next;
    uint32_t src, dst, len;
    uint16_t sport;
    uint8_t data[];
} Dgram;
typedef struct Sock {
    struct Sock *next, **prev; /* the datagram sockets (mine) */
    int type;
    Tcp *tcp;
    /* a datagram socket: */
    Spin lock;
    WaitQ wait;
    uint16_t port, rport; /* port 0: not bound yet; rport 0: not connected */
    uint32_t ip, rip; /* ip 0: any of ours */
    bool early /* it may have an address that is not here yet: IP_FREEBIND */;
    bool shares, refused, says_where; /* the last it sent, or some before, found nobody; what comes is said to have come to which address (IP_PKTINFO) */
    Dgram *head, **tail;
    uint64_t queued;
    uint32_t came; /* for poll's stamp */
    uint32_t uid;
    uint64_t ino; /* its file's number */
} Sock;
typedef struct {
    uint16_t family, port; /* the port and the address as they go on the wire */
    uint8_t addr[4], zero[8];
} Addr;

static Spin mine;
static Sock *dgrams;

static uint32_t addr_ip(const Addr *a) { return (uint32_t)a->addr[0] << 24 | (uint32_t)a->addr[1] << 16 | (uint32_t)a->addr[2] << 8 | a->addr[3]; }
static uint32_t swap32(uint32_t v) { return v << 24 | (v & 0xff00) << 8 | (v >> 8 & 0xff00) | v >> 24; }
static uint16_t swap16(uint16_t v) { return (uint16_t)(v << 8 | v >> 8); }
static long addr_in(Addr *a, uint64_t uaddr, uint64_t len)
{
    if (len < sizeof *a) return -EINVAL;
    if (copy_in(a, uaddr, sizeof *a)) return -EFAULT;
    return a->family == AF_INET ? 0 : -EAFNOSUPPORT;
}
static long addr_out(uint64_t uaddr, uint64_t ulen, uint32_t ip, uint16_t port)
{
    Addr a = {AF_INET, swap16(port), {(uint8_t)(ip >> 24), (uint8_t)(ip >> 16), (uint8_t)(ip >> 8), (uint8_t)ip}, {0}};
    uint32_t len;
    if (!uaddr) return 0;
    if (copy_in(&len, ulen, 4)) return -EFAULT;
    if (copy_out(uaddr, &a, MIN(len, sizeof a))) return -EFAULT;
    len = sizeof a;
    return copy_out(ulen, &len, 4);
}

static void udp_arrived(void *arg, uint32_t src, uint16_t sport, const uint8_t *data, size_t len, uint32_t dst) /* in an interrupt */
{
    Sock *s = arg;
    if (!data) { /* told only to a socket that is connected there: another would not know what of */
        spin_acquire(&s->lock);
        if (s->rport && s->rip == src && s->rport == sport) s->refused = true, s->came++, wq_wake(&s->wait, ALL);
        spin_release(&s->lock);
        poll_notify();
        return;
    }
    Dgram *d = s->queued + len <= UDP_QUEUE ? kmalloc(sizeof *d + len) : nullptr;
    if (!d) return;
    d->next = nullptr, d->src = src, d->dst = dst, d->sport = sport, d->len = (uint32_t)len;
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
static long udp_bind(Sock *s, uint32_t ip, uint16_t port)
{
    if (s->port) return -EINVAL;
    int p = udp_listen(ip, port, udp_arrived, s, s->shares);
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
static long udp_tx(Sock *s, Where *w, uint64_t n, uint32_t ip, uint16_t port)
{
    uint8_t few[1472], *data = few;
    if (!port) ip = s->rip, port = s->rport;
    if (!port) return -EDESTADDRREQ;
    if (n > UDP_MAX || n > net_mtu(ip) - 28) return -EMSGSIZE;
    if (!net_src(ip)) return -ENETUNREACH;
    if (n > sizeof few && !(data = kmalloc(n))) return -ENOBUFS;
    long r = where_move(w, data, n, false) ? -EFAULT : s->refused ? refusal(s) : s->port ? 0 : udp_bind(s, 0, 0);
    if (!r) r = udp_send(s->ip, ip, s->port, port, data, n, true) ? -EHOSTUNREACH : (long)n;
    if (data != few) kfree(data);
    return r;
}
static long udp_rx(Sock *s, Where *w, uint64_t n, bool nonblock, uint64_t flags, uint64_t uaddr, uint64_t ulen, uint32_t *dst)
{
    uint64_t f = spin_lock(&s->lock);
    while (!s->head)
        if (s->refused) {
            spin_unlock(&s->lock, f);
            return refusal(s);
        } else if (nonblock || wq_wait(&s->wait, &s->lock, 0, ATT_SIG | ATT_KILL) == INTERRUPTED) {
            spin_unlock(&s->lock, f);
            return nonblock ? -EAGAIN : -ERESTART;
        }
    Dgram *d = s->head;
    if (dst) *dst = d->dst;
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
    long r = where_move(w, d->data, MIN(n, d->len), true) ? -EFAULT : addr_out(uaddr, ulen, d->src, d->sport); /* what does not fit is lost, as it is said to be */
    if (!r) r = (long)(flags & MSG_TRUNC ? d->len : MIN(n, d->len));
    kfree(d);
    return r;
}

static long sock_tx(File *f, uint64_t ubuf, uint64_t n, uint64_t flags, uint32_t ip, uint16_t port)
{
    Sock *s = f->priv;
    if (s->type == DGRAM) return udp_tx(s, &(Where){.at = ubuf, .left = n}, n, ip, port);
    long r = tcp_write(s->tcp, ubuf, n, (f->flags & O_NONBLOCK) || (flags & MSG_DONTWAIT));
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
static long sock_read(File *f, uint64_t buf, uint64_t n, uint64_t) { return sock_rx(f, buf, n, 0, 0, 0, 0); }
static long sock_write(File *f, uint64_t buf, uint64_t n, uint64_t) { return sock_tx(f, buf, n, 0, 0, 0); }
static long sock_many(File *f, void *w, uint64_t total, bool write)
{
    Sock *s = f->priv;
    if (s->type == STREAM) return -ENOSYS;
    return write ? udp_tx(s, w, total, 0, 0) : udp_rx(s, w, total, f->flags & O_NONBLOCK, 0, 0, 0, nullptr);
}
static uint32_t sock_poll(File *f, uint32_t *stamp)
{
    Sock *s = f->priv;
    if (s->type == STREAM) return tcp_poll(s->tcp, stamp);
    uint64_t fl = spin_lock(&s->lock);
    uint32_t m = POLLOUT | (s->head ? POLLIN : 0) | (s->refused ? POLLERR | POLLIN : 0);
    stamp[0] = s->came, stamp[1] = 0;
    spin_unlock(&s->lock, fl);
    return m;
}
static void sock_close(File *f)
{
    Sock *s = f->priv;
    if (s->tcp) tcp_close(s->tcp);
    else if (s->prev) {
        uint64_t fl = spin_lock(&mine);
        if ((*s->prev = s->next)) s->next->prev = s->prev;
        spin_unlock(&mine, fl);
    }
    if (s->port) udp_unlisten(s, s->port);
    for (Dgram *d = s->head, *next; d; d = next) next = d->next, kfree(d);
    kfree(s);
    poll_notify();
}
static long sock_ioctl(File *f, uint64_t cmd, uint64_t arg)
{
    int v;
    if (cmd == 0x541b && ((Sock *)f->priv)->type == DGRAM) { /* FIONREAD: how long the next one is */
        Sock *s = f->priv;
        uint64_t fl = spin_lock(&s->lock);
        v = s->head ? (int)s->head->len : 0;
        spin_unlock(&s->lock, fl);
        return copy_out(arg, &v, 4) ? -EFAULT : 0;
    }
    if (cmd != 0x5421) return net_ioctl(cmd, arg); /* FIONBIO: wait or do not, the old way to say it */
    if (copy_in(&v, arg, 4)) return -EFAULT;
    f->flags = (f->flags & ~(uint32_t)O_NONBLOCK) | (v ? O_NONBLOCK : 0);
    return 0;
}
static const FileOps sock_ops = {.read = sock_read, .write = sock_write, .poll = sock_poll, .close = sock_close, .ioctl = sock_ioctl, .many = sock_many};

size_t udp_list(SockInfo *to, size_t room)
{
    size_t n = 0;
    uint64_t f = spin_lock(&mine);
    for (const Sock *s = dgrams; s; s = s->next)
        if (s->port && n++ < room) to[n - 1] = (SockInfo){.type = DGRAM, .state = s->rport ? 1 : 7, .lip = s->ip, .rip = s->rip, .lport = s->port, .rport = s->rport, .in = (uint32_t)s->queued, .uid = s->uid, .ino = s->ino};
    spin_unlock(&mine, f);
    return n;
}
static long sock_open(Proc *p, int type, Tcp *tcp, uint64_t flags) /* a socket and a number for it; tcp: a connection it is to be of */
{
    Sock *s = kzalloc(sizeof *s);
    File *f = s ? file_new(&sock_ops, 2 /* read and write */ | (flags & O_NONBLOCK), nullptr) : nullptr;
    if (f && type == STREAM && !tcp) tcp = tcp_new();
    long r = !f || (type == STREAM && !tcp) ? -ENOMEM : 0;
    if (!r) {
        s->type = type, s->tcp = tcp, s->tail = &s->head, f->priv = s, s->ino = (uint64_t)f >> 6, s->uid = p->cred.uid;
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
/* sendmsg and recvmsg: the same as sendto and recvfrom, with the address and the pieces of the buffer in a structure.
   They are one datagram; a stream takes or gives them in turn. */
static long sock_msg(File *f, uint64_t umsg, uint64_t flags, bool send)
{
    Sock *s = f->priv;
    Msg m;
    Addr a = {0};
    uint64_t v[2];
    long r, total = 0;
    uint32_t dst = 0;
    bool cut = false;
    if (copy_in(&m, umsg, sizeof m)) return -EFAULT;
    if (send && m.name && (r = addr_in(&a, m.name, m.namelen))) return r;
    if (s->type == DGRAM) {
        Where w;
        uint64_t room;
        if ((r = msg_in(umsg, &m, &w, &room))) return r;
        if (send) return udp_tx(s, &w, room, addr_ip(&a), swap16(a.port));
        r = udp_rx(s, &w, room, (f->flags & O_NONBLOCK) || (flags & MSG_DONTWAIT), flags | MSG_TRUNC, m.name, umsg + 8, &dst);
        if (r < 0) return r;
        cut = (uint64_t)r > room, total = cut && !(flags & MSG_TRUNC) ? (long)room : r;
    } else for (uint64_t i = 0; i < m.iovlen; i++) {
        if (copy_in(v, m.iov + 16 * i, 16)) return total ? total : -EFAULT;
        r = send ? sock_tx(f, v[0], v[1], flags, addr_ip(&a), swap16(a.port)) : sock_rx(f, v[0], v[1], flags | MSG_TRUNC | (total && !(flags & MSG_WAITALL) ? MSG_DONTWAIT : 0), m.name, umsg + 8, (uint64_t)total);
        if (r < 0 && !total) return r;
        if (r < 0) break;
        total += r;
        if ((uint64_t)r < v[1]) break;
    }
    if (!send) { /* what comes with it: at most to which address it was sent */
        struct {
            uint64_t len;
            int32_t level, type;
            uint32_t index, spec, to, pad;
        } c = {28, 0, 8 /* IP_PKTINFO */, 0, swap32(dst), swap32(dst), 0};
        NetAddr at;
        bool where = s->says_where && dst && m.control && m.controllen >= sizeof c;
        for (int i = 0; where && net_addr(i, &at); i++)
            if (at.ip == dst || at.bcast == dst || (!c.index && at.card > 1)) c.index = (uint32_t)at.card; /* (for one to everybody everywhere: some card) */
        if (dst >> 24 == 127) c.index = 1;
        if (where && copy_out(m.control, &c, sizeof c)) return -EFAULT;
        m.controllen = where ? sizeof c : 0, m.flags = cut ? MSG_TRUNC : 0;
        if (copy_out(umsg + 40, &m.controllen, 8) || copy_out(umsg + 48, &m.flags, 4)) return -EFAULT;
    }
    return total;
}

bool sock_is(File *f) { return f->ops == &sock_ops || f->ops == &local_ops || netlink_is(f) || packet_is(f); }
bool sock_syscall(Proc *p, uint64_t nr, const uint64_t a[6], long *r)
{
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
    if (nr == 41) { /* socket */
        int type = (int)(a[1] & 0xf);
        *r = a[0] == AF_UNIX ? local_open(p, a[1]) : a[0] == 16 /* AF_NETLINK */ ? netlink_open(p, a[1], a[2]) : a[0] == 17 /* AF_PACKET */ || (a[0] == AF_INET && (type == 3 || (type == DGRAM && a[2] == 1))) ? packet_open(p, a[0], a[1], a[2]) : a[0] != AF_INET ? -EAFNOSUPPORT : (type != STREAM && type != DGRAM) || (a[2] && a[2] != (type == STREAM ? 6 : 17)) ? -EPROTONOSUPPORT : sock_open(p, type, nullptr, a[1]);
        return true;
    }
    if (nr == 53) { /* socketpair */
        *r = a[0] == AF_UNIX ? local_pair(p, a[1], a[3]) : a[0] == AF_INET ? -EOPNOTSUPP : -EAFNOSUPPORT;
        return true;
    }
    File *f = fd_get(p, a[0]);
    if (f && (f->ops == &local_ops || netlink_is(f) || packet_is(f))) {
        *r = f->ops == &local_ops ? local_call(p, f, nr, a) : packet_is(f) ? packet_call(p, f, nr, a) : netlink_call(p, f, nr, a);
        file_put(f);
        return true;
    }
    if (!f || f->ops != &sock_ops) {
        if (f) file_put(f);
        *r = f ? -ENOTSOCK : -EBADF;
        return true;
    }
    Sock *s = f->priv;
    bool tcp = s->type == STREAM, nonblock = f->flags & O_NONBLOCK;
    Addr ad = {0};
    uint32_t lip = 0, rip = 0, len;
    uint16_t lport = 0, rport = 0;
    int v = 0;
    Tcp *c;
    switch (nr) {
    case 42: /* connect */
        if ((*r = addr_in(&ad, a[1], a[2]))) break;
        if (tcp)
            *r = tcp_connect(s->tcp, addr_ip(&ad), swap16(ad.port), nonblock);
        else if (!(*r = s->port ? 0 : udp_bind(s, 0, 0))) {
            uint64_t fl = spin_lock(&s->lock);
            s->rip = addr_ip(&ad), s->rport = swap16(ad.port);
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
        if ((*r = sock_open(p, STREAM, c, nr == 288 ? a[3] : 0)) >= 0 && addr_out(a[1], a[2], rip, rport)) *r = -EFAULT; /* (the socket stays: it was accepted) */
        break;
    case 44: /* sendto */
        if (a[4] && (*r = addr_in(&ad, a[4], a[5]))) break;
        *r = sock_tx(f, a[1], a[2], a[3], addr_ip(&ad), swap16(ad.port));
        break;
    case 45: *r = sock_rx(f, a[1], a[2], a[3], a[4], a[5], 0); break; /* recvfrom */
    case 46: *r = sock_msg(f, a[1], a[2], true); break;
    case 47: *r = sock_msg(f, a[1], a[2], false); break;
    case 48: /* shutdown: of the writing side is all that does anything */
        if (tcp && a[1] != 0) tcp_shutdown(s->tcp);
        *r = 0;
        break;
    case 49: /* bind */
        if ((*r = addr_in(&ad, a[1], a[2]))) break;
        *r = ad.port && swap16(ad.port) < 1024 && !can(CAP_NET_BIND_SERVICE) ? -EACCES : tcp ? tcp_bind(s->tcp, addr_ip(&ad), swap16(ad.port), s->early) : addr_ip(&ad) && !s->early && !net_to(addr_ip(&ad)) && addr_ip(&ad) >> 28 != 14 ? -EADDRNOTAVAIL : udp_bind(s, addr_ip(&ad), swap16(ad.port));
        break;
    case 50: *r = tcp ? tcp_listen(s->tcp, (int)a[1]) : -EOPNOTSUPP; break;
    case 51: case 52: /* getsockname, getpeername */
        if (tcp)
            tcp_names(s->tcp, &lip, &lport, &rip, &rport);
        else
            lip = s->ip ? s->ip : s->rip ? net_src(s->rip) : 0, lport = s->port, rip = s->rip, rport = s->rport;
        *r = nr == 52 && !rport ? -ENOTCONN : addr_out(a[1], a[2], nr == 51 ? lip : rip, nr == 51 ? lport : rport);
        break;
    case 54: /* setsockopt: whatever it was, as far as anybody can tell it was done */
        *r = 0;
        if (a[1] == 1 && (a[2] == 2 || a[2] == 15) && a[4] >= 4 && !(*r = copy_in(&v, a[3], 4) ? -EFAULT : 0)) s->shares = v; /* REUSEADDR, REUSEPORT */
        if (a[1] == 0 && a[2] == 15 && a[4] >= 4 && !(*r = copy_in(&v, a[3], 4) ? -EFAULT : 0)) s->early = v;
        if (a[1] == 1 && a[2] == 25) { /* BINDTODEVICE: there has to be such a card */
            char name[16] = {0};
            *r = copy_in(name, a[3], MIN(a[4], 15)) ? -EFAULT : *name && !net_named(name) ? -ENODEV : 0;
        }
        if (a[1] == 0 && a[2] == 8 && !tcp && a[4] >= 4 && !(*r = copy_in(&v, a[3], 4) ? -EFAULT : 0)) s->says_where = v; /* IP_PKTINFO */
        break;
    case 55: /* getsockopt: the error a connection ended with (read once) and the socket's kind are real; the rest are 0 */
        if (a[1] == 1 && a[2] == 4) v = tcp ? tcp_error(s->tcp) : (int)-refusal(s);
        if (a[1] == 1 && a[2] == 3) v = s->type;
        if (a[1] == 1 && (a[2] == 2 || a[2] == 15)) v = s->shares;
        if (a[1] == 1 && (a[2] == 7 || a[2] == 8)) v = tcp ? 1 * MiB : UDP_QUEUE;
        if (a[1] == 1 && a[2] == 38) v = tcp ? 6 : 17;
        if (a[1] == 1 && a[2] == 39) v = AF_INET;
        if (a[1] == 0 && a[2] == 2) v = 64;
        if (a[1] == 0 && a[2] == 15) v = s->early;
        if (a[1] == 0 && a[2] == 14) { /* IP_MTU, on the way to its other end */
            if (tcp) tcp_names(s->tcp, &lip, &lport, &rip, &rport);
            else rip = s->rip;
            v = (int)net_mtu(rip);
        }
        if (a[1] == 0 && a[2] == 4) { /* IP_OPTIONS: none, and that is no bytes */
            len = 0, *r = copy_out(a[4], &len, 4) ? -EFAULT : 0;
            break;
        }
        *r = copy_in(&len, a[4], 4) || copy_out(a[3], &v, MIN(len, 4)) || (len = MIN(len, 4), copy_out(a[4], &len, 4)) ? -EFAULT : 0;
        break;
    default: *r = -ENOSYS;
    }
    file_put(f);
    return true;
}
