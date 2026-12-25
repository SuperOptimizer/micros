/* Cards whose other end is a program: /dev/net/tun. What the system sends by such a card the program reads, and what it writes has come by the card: this is
   how programs for private networks (OpenVPN, WireGuard's and others) are part of ours. As whole frames ("tap"), or as datagrams without Ethernet's head
   ("tun"), of which the card knows nobody's address and asks nobody. */
#include "fs.h"

enum { TUN = 1, TAP = 2, EXCL = 0x8000, BARE = 0x1000 /* nothing comes before a packet */, ONE = 0x2000, REST = 0x4000 /* virtio's words about checksums do */, KNOWN = TUN | TAP | BARE | ONE | REST };
enum { MOST = 512 /* frames that wait to be read */, ETHER = 14 };
typedef struct Pack {
    struct Pack *next;
    size_t len;
    uint8_t data[];
} Pack;
typedef struct Tun {
    struct Tun *next;
    Nic *nic;     /* null: there is none any more */
    File *file;   /* null: it stays, for the next program to take */
    bool stays;
    uint32_t flags, owner, group, rest /* bytes of virtio's words */, n, came;
    Pack *first, **last;
} Tun;
static Tun *all;
static Mutex tuns; /* who has which */
static Spin lock;  /* frames that wait, and `nic` */

static int tun_send(Nic *n, const Piece *p, int np, const Rest *, bool)
{
    size_t len = 0;
    for (int i = 0; i < np; i++) len += p[i].n;
    Pack *a = kmalloc(sizeof *a + len);
    if (!a) return -1;
    a->next = nullptr, a->len = len;
    net_gather(a->data, len, p, np);
    uint64_t f = spin_lock(&lock);
    Tun *t = n->dev;
    const bool ok = t && t->file && t->n < MOST;
    if (ok) *t->last = a, t->last = &a->next, t->n++, t->came++, n->count[NET_OUT] += len - (n->bare ? ETHER : 0), n->count[NET_OUTS]++;
    spin_unlock(&lock, f);
    if (!ok) return kfree(a), -1;
    poll_notify();
    return 0;
}
static void clear(Tun *t) /* nobody reads those any more */
{
    uint64_t f = spin_lock(&lock);
    Pack *a = t->first;
    t->first = nullptr, t->last = &t->first, t->n = 0;
    spin_unlock(&lock, f);
    for (Pack *next; a; a = next) next = a->next, kfree(a);
}
static void tun_gone(Nic *n) /* it is taken away (veth_free): the program finds out */
{
    uint64_t f = spin_lock(&lock);
    Tun *t = n->dev;
    n->dev = nullptr;
    if (t) t->nic = nullptr, t->came++;
    spin_unlock(&lock, f);
    poll_notify();
}
static long tun_read(File *f, uint64_t buf, uint64_t len, uint64_t)
{
    for (;;) {
        Tun *t = f->priv;
        const uint64_t gen = poll_begin();
        if (!t) return -77 /* EBADFD */;
        uint64_t fl = spin_lock(&lock);
        const bool gone = !t->nic;
        Pack *a = gone ? nullptr : t->first;
        if (a && !(t->first = a->next)) t->last = &t->first;
        t->n -= !!a;
        spin_unlock(&lock, fl);
        if (gone) return -77;
        if (a) {
            const size_t skip = t->flags & TUN ? ETHER : 0, n = a->len - skip;
            const size_t info = t->flags & BARE ? 0 : 4, rest = t->flags & REST ? t->rest : 0;
            uint8_t head[4 + 64] = {0}; /* that nothing is wanting: neither a checksum nor to be cut up */
            head[2] = a->data[12], head[3] = a->data[13];
            long r = len < info + rest ? -EINVAL : 0;
            const size_t c = r ? 0 : MIN(n, len - info - rest);
            if (!r && info && c < n) head[0] = 1; /* (only a part of it) */
            if (!r && (copy_out(buf, head, info) || copy_out(buf + info, (uint8_t[64]){0}, rest) || copy_out(buf + info + rest, a->data + skip, c))) r = -EFAULT;
            kfree(a);
            return r ? r : (long)(info + rest + c);
        }
        if (f->flags & 04000 /* O_NONBLOCK */) return -EAGAIN;
        if (poll_sleep(gen, 0) == INTERRUPTED) return -ERESTART;
    }
}
static long tun_write(File *f, uint64_t buf, uint64_t len, uint64_t)
{
    Tun *t = f->priv;
    if (!t) return -77;
    const size_t info = t->flags & BARE ? 0 : 4, rest = t->flags & REST ? t->rest : 0, before = t->flags & TUN ? ETHER : 0;
    struct [[gnu::packed]] { uint8_t flags, gso; uint16_t head, size, at, off; } v = {0};
    uint8_t type[4] = {0};
    if (len < info + rest || len - info - rest < (before ? 1 : ETHER)) return -EINVAL;
    const size_t n = len - info - rest;
    if (n > 65535) return -EMSGSIZE;
    uint8_t *b = kmalloc(before + n);
    if (!b) return -ENOMEM;
    long r = copy_in(type, buf, info) || (rest && copy_in(&v, buf + info, sizeof v)) || copy_in(b + before, buf + info + rest, n) ? -EFAULT : 0;
    if (!r && v.gso) r = -EINVAL; /* (that they may do so was not said) */
    if (!r && v.flags & 1) { /* the checksum is still to be made */
        if ((size_t)v.at + v.off + 2 > n) r = -EINVAL;
        else {
            uint8_t *at = b + before + v.at;
            const uint16_t s = net_fold(net_sum(at, n - v.at, 0));
            at[v.off] = (uint8_t)(s >> 8), at[v.off + 1] = (uint8_t)s;
        }
    }
    if (!r && before) {
        memset(b, 0, ETHER);
        const unsigned kind = b[ETHER] >> 4;
        b[12] = info ? type[2] : kind == 6 ? 0x86 : 8, b[13] = info ? type[3] : kind == 6 ? 0xdd : 0;
        if (!info && kind != 4 && kind != 6) r = -EINVAL;
    }
    if (!r) {
        uint64_t fl = spin_lock(&lock);
        Nic *to = t->nic;
        if (!to) r = -77;
        else if (!to->on) r = -EIO;
        else net_queue(to, &(Piece){b, before + n}, 1); /* (if there is no room it is lost, as on any wire) */
        spin_unlock(&lock, fl);
    }
    kfree(b);
    return r ? r : (long)len;
}
static uint32_t tun_poll(File *f, uint32_t *stamp)
{
    Tun *t = f->priv;
    if (!t) return POLLERR;
    uint64_t fl = spin_lock(&lock);
    const uint32_t m = !t->nic ? POLLERR : (t->first ? POLLIN | 0x40 : 0) | (t->nic->on ? POLLOUT | 0x100 : 0);
    stamp[0] = t->came, stamp[1] = 0;
    spin_unlock(&lock, fl);
    return m;
}
static void forget(Tun *t) /* (tuns) */
{
    Tun **at = &all;
    while (*at != t) at = &(*at)->next;
    *at = t->next;
    clear(t), kfree(t);
}
static void tun_close(File *f)
{
    Tun *t = f->priv;
    if (!t) return;
    mutex_lock(&tuns);
    uint64_t fl = spin_lock(&lock);
    Nic *n = t->nic;
    t->file = nullptr;
    if (n && t->stays) n->up = false;
    spin_unlock(&lock, fl);
    if (n && t->stays) clear(t), net_stir();
    else {
        if (n) net_if_away(n);
        forget(t);
    }
    mutex_unlock(&tuns);
}
static bool his(const Tun *t) /* the caller may have one that stayed */
{
    const Cred *c = &this_thread()->proc->cred;
    return net_can(CAP_NET_ADMIN) || ((t->owner != ~0u || t->group != ~0u) && (t->owner == ~0u || t->owner == c->euid) && (t->group == ~0u || t->group == c->egid));
}
static void tell(const Tun *t) /* (tuns) for `ip tuntap` */
{
    char x[16];
    if (!t->nic || t->nic->net != &net0) return;
    ksnprintf(x, sizeof x, "0x%x\n", t->flags), sys_net_text(t->nic->ifname, "tun_flags", x);
    ksnprintf(x, sizeof x, "%d\n", (int)t->owner), sys_net_text(t->nic->ifname, "owner", x);
    ksnprintf(x, sizeof x, "%d\n", (int)t->group), sys_net_text(t->nic->ifname, "group", x);
}
static long set(File *f, uint64_t arg)
{
    struct { char name[16]; uint16_t flags; uint8_t pad[22]; } q;
    if (f->priv) return -EINVAL;
    if (copy_in(&q, arg, sizeof q)) return -EFAULT;
    q.name[15] = 0;
    if ((q.flags & (TUN | TAP)) == 0 || (q.flags & (TUN | TAP)) == (TUN | TAP) || q.flags & 0x100 /* several queues: not here */) return -EINVAL;
    Tun *t = all;
    while (t && !(t->nic && q.name[0] && t->nic->net == net_now() && !strcmp(t->nic->ifname, q.name))) t = t->next;
    if (t) {
        if (q.flags & EXCL || t->file) return -EBUSY;
        if (!his(t)) return -EPERM;
        if ((q.flags & (TUN | TAP)) != (t->flags & (TUN | TAP))) return -EINVAL;
    } else {
        if (q.name[0] && net_named(q.name)) return -EINVAL; /* it is a card of another kind */
        if (!net_can(CAP_NET_ADMIN)) return -EPERM;
        Nic *n = veth_card(q.flags & TUN ? "tun" : "tap");
        t = n ? kzalloc(sizeof *t) : nullptr;
        if (!t) return n ? veth_free(n) : (void)0, -ENOMEM;
        t->last = &t->first, t->nic = n, t->owner = t->group = ~0u, t->rest = 10;
        n->made = "tun", n->send = tun_send, n->gone = tun_gone, n->dev = t, n->bare = q.flags & TUN;
        if (n->bare) memset(n->mac, 0, 6);
        const long r = net_if_put(n, net_now(), q.name[0] ? q.name : q.flags & TUN ? "tun%d" : "tap%d");
        if (r) return veth_free(n), kfree(t), r;
        t->next = all, all = t;
    }
    t->flags = q.flags & KNOWN;
    uint64_t fl = spin_lock(&lock);
    t->file = f, f->priv = t;
    if (t->nic) t->nic->up = true, memcpy(q.name, t->nic->ifname, 16);
    spin_unlock(&lock, fl);
    tell(t), net_stir();
    return copy_out(arg, &q, sizeof q) ? -EFAULT : 0;
}
static long tun_ioctl(File *f, uint64_t what, uint64_t arg)
{
    struct { char name[16]; union { uint16_t flags; struct { uint16_t kind; uint8_t mac[14]; } hw; uint8_t all[24]; }; } q = {0};
    Tun *t = f->priv;
    int32_t v = 0;
    long r = 0;
    if ((uint32_t)what == 0x800454cf) return copy_out(arg, &(uint32_t){KNOWN}, 4) ? -EFAULT : 0; /* TUNGETFEATURES */
    mutex_lock(&tuns);
    if ((uint32_t)what == 0x400454ca) r = set(f, arg); /* TUNSETIFF */
    else if (!t || !t->nic) r = -77;
    else switch ((uint32_t)what) {
    case 0x800454d2: /* TUNGETIFF */
        memcpy(q.name, t->nic->ifname, 16), q.flags = (uint16_t)t->flags;
        r = copy_out(arg, &q, sizeof q) ? -EFAULT : 0;
        break;
    case 0x400454cb: t->stays = arg; break;                                /* TUNSETPERSIST */
    case 0x400454cc: t->owner = (int32_t)arg == -1 ? ~0u : id_in(user_here(), 0, (uint32_t)arg), tell(t); break; /* TUNSETOWNER */
    case 0x400454ce: t->group = (int32_t)arg == -1 ? ~0u : id_in(user_here(), 1, (uint32_t)arg), tell(t); break; /* TUNSETGROUP */
    case 0x400454c8: case 0x400454c9: break;                               /* TUNSETNOCSUM, TUNSETDEBUG */
    case 0x400454d0: r = arg ? -EINVAL : 0; break;                         /* TUNSETOFFLOAD: whole packets only, with their checksums */
    case 0x800454d3: case 0x800454d7: r = copy_out(arg, (uint32_t)what == 0x800454d7 ? &t->rest : &(uint32_t){1 << 20}, 4) ? -EFAULT : 0; break; /* TUNGETSNDBUF, TUNGETVNETHDRSZ */
    case 0x400454d4: r = copy_in(&v, arg, 4) ? -EFAULT : v <= 0 ? -EINVAL : 0; break; /* TUNSETSNDBUF */
    case 0x400454d8: /* TUNSETVNETHDRSZ */
        if (copy_in(&v, arg, 4)) r = -EFAULT;
        else if (v < 10 || v > 64) r = -EINVAL;
        else t->rest = (uint32_t)v;
        break;
    case 0x8927: /* SIOCGIFHWADDR */
        memcpy(q.name, t->nic->ifname, 16), q.hw.kind = t->nic->bare ? 0xfffe : 1, memcpy(q.hw.mac, t->nic->mac, 6);
        r = copy_out(arg, &q, sizeof q) ? -EFAULT : 0;
        break;
    case 0x8924: /* SIOCSIFHWADDR */
        if (copy_in(&q, arg, sizeof q)) r = -EFAULT;
        else if (!net_can(CAP_NET_ADMIN)) r = -EPERM;
        else if (t->nic->bare || q.hw.mac[0] & 1) r = -EINVAL;
        else memcpy(t->nic->mac, q.hw.mac, 6), arp_forget(t->nic);
        break;
    default: r = -EINVAL; break;
    }
    mutex_unlock(&tuns);
    return r;
}
const FileOps tun_ops = {.name = "tun", .read = tun_read, .write = tun_write, .poll = tun_poll, .ioctl = tun_ioctl, .close = tun_close};
