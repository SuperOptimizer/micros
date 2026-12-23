/* Which cards there are, the machine's addresses, and the ways out: what net.c asks about every datagram, and what programs see and set, as on
   Linux, through netlink (netlink.c) or the older calls on any socket (ioctl, here). Card 1 is the machine itself ("lo"), the others follow.

   Who sends or receives a datagram looks without a lock: whoever changes something counts before and after, and who has looked meanwhile looks again.
   Of routes there is one table that counts (Linux's "main", and "default" with it); others are kept, but nothing asks for them. */
#include "fs.h"

enum { ADDRS = 64, ROUTES = 256, MAIN = 254, DEFAULT = 253, LOCAL = 255, UNICAST = 1, HERE = 254, LINK = 253, BY_KERNEL = 2, REPLACE = 0x100, EXCL = 0x200, CREATE = 0x400, ONLINK = 4 };
static Nic *nics[NET_MOST];
static atomic_int nnics;
static struct {
    NetAddr addr[ADDRS];
    NetRoute route[ROUTES];
    int naddr, nroute;
} now;
static atomic_uint turn; /* odd: it is being changed */
static Spin writing;
static Mutex change; /* one at a time, a thread; what has changed is told with it held, so that all hear it in order */
static Spin news;
static WaitQ news_wait;
static bool stirred;

static uint64_t begin(void)
{
    uint64_t f = spin_lock(&writing);
    atomic_fetch_add(&turn, 1);
    atomic_thread_fence(memory_order_seq_cst);
    return f;
}
static void end(uint64_t f)
{
    atomic_thread_fence(memory_order_seq_cst);
    atomic_fetch_add(&turn, 1);
    spin_unlock(&writing, f);
}
static unsigned look(void)
{
    unsigned t;
    while ((t = atomic_load_explicit(&turn, memory_order_acquire)) & 1) cpu_relax();
    return t;
}
static bool stale(unsigned t)
{
    atomic_thread_fence(memory_order_acquire);
    return atomic_load_explicit(&turn, memory_order_relaxed) != t;
}

/* ---- asking ---- */

int net_to(uint32_t dst) /* what comes for that address is for: 2 us, 1 everybody on a network of ours, 0 others */
{
    if (dst == ~0u) return 1;
    for (;;) {
        unsigned t = look();
        int r = 0, n = MIN(now.naddr, ADDRS);
        for (int i = 0; i < n && r < 2; i++) r = now.addr[i].ip == dst ? 2 : now.addr[i].bcast == dst ? 1 : r;
        if (!stale(t)) return dst >> 24 == 127 ? 2 : r;
    }
}
static uint32_t source(int card, uint32_t hop) /* our address to speak from to one that is there; (looking) */
{
    uint32_t some = 0, other = 0;
    for (int i = 0, n = MIN(now.naddr, ADDRS); i < n; i++) {
        const NetAddr *a = &now.addr[i];
        if (a->scope >= HERE) continue;
        if (a->card != card) other = other ? other : a->ip;
        else if (!((a->ip ^ hop) & a->mask)) return a->ip;
        else if (!some) some = a->ip;
    }
    return some ? some : other;
}
bool net_way(uint32_t dst, NetWay *w) /* false: there is none */
{
    if (dst >> 24 == 127) return *w = (NetWay){.src = dst, .hop = dst, .card = 1}, true;
    for (;;) {
        unsigned t = look();
        const NetRoute *best = nullptr;
        bool wide = dst == ~0u || dst >> 28 == 14, ours = false;
        int first = 0;
        *w = (NetWay){.hop = dst, .all = dst == ~0u};
        for (int i = 0, n = MIN(now.naddr, ADDRS); i < n && !ours; i++) {
            ours = now.addr[i].ip == dst;
            if (now.addr[i].bcast == dst) w->all = true;
            if (!first && now.addr[i].card > 1) first = now.addr[i].card;
        }
        for (int i = 0, n = MIN(now.nroute, ROUTES); i < n && !ours; i++) {
            const NetRoute *r = &now.route[i];
            if (((dst ^ r->dst) & r->mask) || r->table > MAIN || r->table < DEFAULT) continue;
            if (!best || r->mask > best->mask || (r->mask == best->mask && r->metric < best->metric)) best = r;
        }
        if (ours) w->src = dst, w->card = 1;
        else if (best && best->type == UNICAST) {
            w->card = best->card;
            if (best->gw && !w->all) w->hop = best->gw;
            w->src = best->src ? best->src : source(w->card, w->hop);
        } else if (!best && wide && first) w->card = first, w->src = source(first, 0);
        if (stale(t)) continue;
        if (w->card >= 2) w->nic = nics[w->card - 2];
        return w->card;
    }
}
uint32_t net_src(uint32_t dst)
{
    NetWay w;
    return net_way(dst, &w) ? w.src : 0;
}
uint32_t net_most(uint32_t dst)
{
    NetWay w;
    return net_way(dst, &w) && w.nic ? w.nic->most : 0;
}
uint32_t net_mtu(uint32_t dst)
{
    NetWay w;
    return net_way(dst, &w) && w.nic ? w.nic->mtu : 65536;
}
uint32_t net_primary(void) /* an address of ours that others can reach; 0: we have none */
{
    for (;;) {
        unsigned t = look();
        uint32_t ip = source(0, 0);
        if (!stale(t)) return ip;
    }
}
bool net_if(int index, NetIf *i)
{
    if (index == 1) {
        *i = (NetIf){.name = "lo", .index = 1, .loop = true, .on = true, .link = true, .mtu = 65536}, net_loop_count(i->count);
        return true;
    }
    if (index < 2 || index - 2 >= atomic_load(&nnics)) return false;
    Nic *n = nics[index - 2];
    *i = (NetIf){.index = index, .on = n->on, .link = n->up, .mtu = n->mtu, .mbps = n->mbps, .nic = n}, memcpy(i->count, n->count, sizeof i->count);
    memcpy(i->mac, n->mac, 6);
    uint64_t f = spin_lock(&writing);
    memcpy(i->name, n->ifname, sizeof i->name);
    spin_unlock(&writing, f);
    return true;
}
int net_named(const char *name) /* its index, or 0 */
{
    NetIf n;
    for (int i = 1; net_if(i, &n); i++)
        if (!strcmp(n.name, name)) return i;
    return 0;
}
bool net_addr(int i, NetAddr *a) /* the i-th */
{
    uint64_t f = spin_lock(&writing);
    bool is = i < now.naddr;
    if (is) *a = now.addr[i];
    spin_unlock(&writing, f);
    return is;
}
bool net_route(int i, NetRoute *r)
{
    uint64_t f = spin_lock(&writing);
    bool is = i < now.nroute;
    if (is) *r = now.route[i];
    spin_unlock(&writing, f);
    return is;
}

/* ---- setting (`change` held) ---- */

static void wake(void)
{
    uint64_t f = spin_lock(&news);
    stirred = true, wq_wake(&news_wait, ALL);
    spin_unlock(&news, f);
}
static void route_off(int i)
{
    NetRoute was = now.route[i];
    uint64_t f = begin();
    memmove(&now.route[i], &now.route[i + 1], (size_t)(--now.nroute - i) * sizeof was);
    end(f);
    netlink_route(true, &was);
}
static long route_on(const NetRoute *r, uint32_t how)
{
    int at = -1;
    for (int i = 0; i < now.nroute; i++) {
        const NetRoute *o = &now.route[i];
        if (o->dst != r->dst || o->mask != r->mask || o->metric != r->metric || o->table != r->table) continue;
        if ((how & EXCL) || (!(how & REPLACE) && o->gw == r->gw && o->card == r->card && o->src == r->src)) return -EEXIST;
        if (at < 0) at = i;
    }
    if (at < 0 && !(how & CREATE)) return -ENOENT;
    if (at < 0 || !(how & REPLACE)) at = now.nroute;
    if (at == ROUTES) return -ENOBUFS;
    uint64_t f = begin();
    now.route[at] = *r, now.nroute = MAX(now.nroute, at + 1);
    end(f);
    netlink_route(false, r);
    return 0;
}
static void connect(const NetAddr *a) /* its network is there for whoever has an address in it */
{
    if (a->card > 1 && a->mask != ~0u && !(a->flags & ADDR_NOROUTE) && nics[a->card - 2]->on)
        route_on(&(NetRoute){.dst = a->ip & a->mask, .mask = a->mask, .src = a->ip, .metric = a->metric, .table = MAIN, .card = a->card, .proto = BY_KERNEL, .scope = LINK, .type = UNICAST}, CREATE | EXCL);
}
static void addr_off(int i)
{
    NetAddr was = now.addr[i];
    uint64_t f = begin();
    memmove(&now.addr[i], &now.addr[i + 1], (size_t)(--now.naddr - i) * sizeof was);
    end(f);
    for (int k = now.nroute; k--;) /* what went out from it does no more */
        if (now.route[k].src == was.ip) route_off(k);
    netlink_addr(true, &was);
    for (int k = 0; k < now.naddr; k++) /* (another one there may have relied on its route) */
        if (now.addr[k].card == was.card) connect(&now.addr[k]);
}
static Nic *card(int index) { return index >= 2 && index - 2 < atomic_load(&nnics) ? nics[index - 2] : nullptr; }
long net_addr_set(const NetAddr *a, uint32_t how)
{
    long r = 0;
    int at = 0;
    if (a->card != 1 && !card(a->card)) return -ENODEV;
    if (!a->ip || a->ip == ~0u || a->ip >> 28 == 14 || !a->valid) return -EINVAL;
    mutex_lock(&change);
    while (at < now.naddr && !(now.addr[at].ip == a->ip && now.addr[at].mask == a->mask && now.addr[at].card == a->card)) at++;
    if (at < now.naddr && ((how & EXCL) || !(how & REPLACE))) r = -EEXIST;
    if (at == ADDRS) r = -ENOBUFS;
    if (!r) {
        uint64_t f = begin();
        now.addr[at] = *a, now.addr[at].since = now_ns(), now.naddr = MAX(now.naddr, at + 1);
        end(f);
        netlink_addr(false, &now.addr[at]);
        connect(&now.addr[at]);
        wake();
    }
    mutex_unlock(&change);
    return r;
}
long net_addr_drop(int index, uint32_t ip, uint32_t mask)
{
    long r = -EADDRNOTAVAIL;
    mutex_lock(&change);
    for (int i = 0; i < now.naddr && r; i++)
        if (now.addr[i].ip == ip && now.addr[i].mask == mask && now.addr[i].card == index) r = ip == 0x7f000001 ? -EOPNOTSUPP : (addr_off(i), 0);
    mutex_unlock(&change);
    return r;
}
long net_route_set(NetRoute r, uint32_t how)
{
    long e = 0;
    if (r.dst & ~r.mask) return -EINVAL;
    if (!r.table) r.table = MAIN;
    if (r.table == LOCAL || (r.type != UNICAST && (r.type < 6 || r.type > 8))) return -EOPNOTSUPP; /* (6 to 8: nothing gets there, for one reason or another) */
    mutex_lock(&change);
    if (r.type != UNICAST) r.card = r.card ? r.card : 1, r.gw = 0;
    else if (r.gw && !(r.flags & ONLINK)) { /* that has to be on a network where we are */
        const NetRoute *best = nullptr;
        for (int i = 0; i < now.nroute; i++) {
            const NetRoute *o = &now.route[i];
            if (!o->gw && o->type == UNICAST && !((r.gw ^ o->dst) & o->mask) && (!r.card || o->card == r.card) && (!best || o->mask > best->mask)) best = o;
        }
        if (net_to(r.gw) == 2) e = -EINVAL;
        else if (!best) e = -ENETUNREACH;
        else r.card = best->card;
    }
    if (!e && r.type == UNICAST && r.card != 1 && !card(r.card)) e = -ENODEV;
    if (!e && card(r.card) && !card(r.card)->on) e = -ENETDOWN;
    if (!e && r.src && net_to(r.src) != 2) e = -EINVAL;
    if (!e) e = route_on(&r, how);
    mutex_unlock(&change);
    return e;
}
long net_route_drop(const NetRoute *r) /* the first that is as it says, where it says something */
{
    long e = -ESRCH;
    mutex_lock(&change);
    for (int i = 0; i < now.nroute && e; i++) {
        const NetRoute *o = &now.route[i];
        if (o->dst == r->dst && o->mask == r->mask && o->table == (r->table ? r->table : MAIN) && (!r->metric || r->metric == o->metric) && (!r->gw || r->gw == o->gw) &&
            (!r->card || r->card == o->card) && (!r->src || r->src == o->src) && (!r->proto || r->proto == o->proto) && (!r->type || r->type == o->type))
            route_off(i), e = 0;
    }
    mutex_unlock(&change);
    return e;
}
long net_if_set(int index, const char *name, int on /* 1, 0; -1: as it is */, uint32_t mtu /* 0: as it is */)
{
    Nic *n = card(index);
    long r = 0;
    if (index == 1) return on == 0 || (mtu && mtu != 65536) || (name && strcmp(name, "lo")) ? -EOPNOTSUPP : 0;
    if (!n) return -ENODEV;
    if (mtu && (mtu < 576 || mtu > 1500)) return -EINVAL;
    mutex_lock(&change);
    bool told = false;
    if (name && strcmp(name, n->ifname)) {
        size_t l = strlen(name);
        if (!l || l >= sizeof n->ifname || !strcmp(name, ".") || !strcmp(name, "..")) r = -EINVAL;
        for (size_t i = 0; i < l && !r; i++)
            if (name[i] == '/' || name[i] == ':' || (uint8_t)name[i] <= ' ') r = -EINVAL;
        if (!r && net_named(name)) r = -EEXIST;
        if (!r) {
            char was[16];
            uint64_t f = begin();
            memcpy(was, n->ifname, sizeof was), memset(n->ifname, 0, sizeof n->ifname), memcpy(n->ifname, name, l);
            for (int i = 0; i < now.naddr; i++)
                if (now.addr[i].card == index && !strcmp(now.addr[i].label, was)) memcpy(now.addr[i].label, n->ifname, 16);
            end(f);
            kprintf("%s: is called %s now, not %s\n", n->name, name, was);
            told = true;
            sys_net_named(index, was);
        }
    }
    if (!r && mtu && mtu != n->mtu) n->mtu = mtu, told = true;
    if (!r && on >= 0 && on != n->on) {
        n->on = on, told = true;
        for (int i = now.nroute; !on && i--;)
            if (now.route[i].card == index) route_off(i);
        for (int i = 0; on && i < now.naddr; i++)
            if (now.addr[i].card == index) connect(&now.addr[i]);
    }
    if (told) netlink_link(index);
    mutex_unlock(&change);
    return r;
}
static void teller(void *) /* what happens by itself: a cable, and an address whose time is over */
{
    for (;;) {
        uint64_t next = 0, t = now_ns();
        NetIf i;
        static bool link[NET_MOST + 2];
        mutex_lock(&change);
        for (int k = now.naddr; k--;) {
            const NetAddr *a = &now.addr[k];
            uint64_t over = a->since + a->valid * 1000000000ull;
            if (a->valid == ~0u) continue;
            if (over <= t) addr_off(k);
            else if (!next || over < next) next = over;
        }
        for (int k = 2; net_if(k, &i); k++)
            if (i.link != link[k]) link[k] = i.link, netlink_link(k);
        mutex_unlock(&change);
        uint64_t f = spin_lock(&news);
        if (!stirred) wq_wait(&news_wait, &news, next, 0);
        stirred = false;
        spin_unlock(&news, f);
    }
}
void net_stir(void) { wake(); } /* a link has changed, it may be; from anywhere */
bool net_if_new(Nic *n)
{
    int i = atomic_load(&nnics);
    if (i == NET_MOST) return false;
    ksnprintf(n->ifname, sizeof n->ifname, "eth%d", i);
    n->index = i + 2, n->mtu = 1500, nics[i] = n;
    atomic_store(&nnics, i + 1);
    return true;
}
void net_ifs_init(void)
{
    now.addr[0] = (NetAddr){.ip = 0x7f000001, .mask = 0xff000000, .valid = ~0u, .preferred = ~0u, .card = 1, .scope = HERE, .flags = 0x80, .label = "lo"}, now.naddr = 1;
    thread_spawn(teller, nullptr, "net", -1);
}

/* ---- the calls from before netlink: SIOC..., on any socket ---- */

typedef struct {
    char name[16];
    union {
        struct {
            uint16_t family;
            uint8_t data[14];
        } a;
        int32_t v;
        int16_t flags;
        uint64_t p;
        uint8_t all[24];
    };
} Req;
static uint32_t ip_of(const Req *q) { return (uint32_t)q->a.data[2] << 24 | (uint32_t)q->a.data[3] << 16 | (uint32_t)q->a.data[4] << 8 | q->a.data[5]; }
static void ip_put(Req *q, uint32_t ip)
{
    memset(&q->a, 0, sizeof q->a), q->a.family = 2;
    for (int i = 0; i < 4; i++) q->a.data[2 + i] = (uint8_t)(ip >> (24 - 8 * i));
}
uint32_t net_if_flags(const NetIf *i) { return i->loop ? 0x10049 : 0x1002 | (i->on ? 1 | (i->link ? 0x10040 : 0) : 0); } /* UP, LOOPBACK or BROADCAST and MULTICAST, RUNNING, LOWER_UP */
static bool first(int index, NetAddr *a) /* its address, for who thinks that it has one */
{
    for (int i = 0; net_addr(i, a); i++)
        if (a->card == index) return true;
    return false;
}
static long list(uint64_t arg) /* SIOCGIFCONF */
{
    struct {
        int32_t len, pad;
        uint64_t p;
    } c;
    NetAddr a;
    int32_t n = 0;
    if (copy_in(&c, arg, sizeof c)) return -EFAULT;
    for (int i = 0; net_addr(i, &a); i++) {
        Req q = {0};
        memcpy(q.name, a.label, 16), ip_put(&q, a.ip);
        if (c.p && n + (int)sizeof q > c.len) break;
        if (c.p && copy_out(c.p + (uint32_t)n, &q, sizeof q)) return -EFAULT;
        n += (int)sizeof q;
    }
    return copy_out(arg, &n, 4) ? -EFAULT : 0;
}
static long ethtool(const NetIf *i, uint64_t at)
{
    uint32_t cmd;
    if (copy_in(&cmd, at, 4)) return -EFAULT;
    if (i->loop) return -EOPNOTSUPP;
    switch (cmd) {
    case 1: { /* GSET: the old form of what follows */
        struct {
            uint32_t cmd, can, says;
            uint16_t speed;
            uint8_t duplex, port, phy, trans, autoneg, mdio;
            uint32_t tx, rx;
            uint16_t high;
            uint8_t rest[10];
        } s = {.cmd = 1, .speed = (uint16_t)(i->mbps ? i->mbps : 0xffff), .high = (uint16_t)(i->mbps ? i->mbps >> 16 : 0xffff), .duplex = i->mbps ? 1 : 0xff, .port = 0xff};
        return copy_out(at, &s, sizeof s) ? -EFAULT : 0;
    }
    case 3: { /* GDRVINFO */
        struct {
            uint32_t cmd;
            char driver[32], version[32], firmware[32], bus[32], rom[32], pad[12];
            uint32_t n[5];
        } s = {.cmd = 3, .version = "micros"};
        size_t l = strlen(i->nic->driver);
        memcpy(s.driver, i->nic->driver, l);
        PciDev *d = i->nic->pci;
        if (d) ksnprintf(s.bus, sizeof s.bus, "%04x:%02x:%02x.%x", d->seg, d->bus, d->dev, d->fn);
        return copy_out(at, &s, sizeof s) ? -EFAULT : 0;
    }
    case 10: { /* GLINK */
        uint32_t v = i->link;
        return copy_out(at + 4, &v, 4) ? -EFAULT : 0;
    }
    case 0x20: { /* GPERMADDR */
        uint32_t n, six = 6;
        if (copy_in(&n, at + 4, 4)) return -EFAULT;
        return n < 6 ? -EINVAL : copy_out(at + 4, &six, 4) || copy_out(at + 8, i->mac, 6) ? -EFAULT : 0;
    }
    case 0x4c: { /* GLINKSETTINGS: who asks says how many words he has for each of three lists of what the card can do; it is told how many there are (negative) and asks again */
        struct {
            uint32_t cmd, speed;
            uint8_t duplex, port, phy, autoneg, mdio, tp, tpctrl;
            int8_t words;
            uint8_t trans, master, state, rate;
            uint32_t rest[7], list[9];
        } s;
        enum { HAS = 3 };
        if (copy_in(&s, at, 48)) return -EFAULT;
        int8_t asked = s.words;
        memset(&s, 0, sizeof s);
        s.cmd = 0x4c, s.words = -HAS;
        if (asked != HAS) return copy_out(at, &s, 48) ? -EFAULT : 0;
        s.words = HAS, s.speed = i->mbps ? i->mbps : ~0u, s.duplex = i->mbps ? 1 : 0xff, s.port = 0xff;
        return copy_out(at, &s, sizeof s) ? -EFAULT : 0;
    }
    }
    return -EOPNOTSUPP;
}
long net_ioctl(uint64_t cmd, uint64_t arg)
{
    enum { GIFNAME = 0x8910, GIFCONF = 0x8912, GIFFLAGS, SIFFLAGS, GIFADDR, SIFADDR, GIFDSTADDR, GIFBRDADDR = 0x8919, SIFBRDADDR, GIFNETMASK, SIFNETMASK, GIFMETRIC = 0x891d, GIFMTU = 0x8921, SIFMTU, SIFNAME, GIFHWADDR = 0x8927,
           GIFINDEX = 0x8933, GIFTXQLEN = 0x8942, SIFTXQLEN, ETHTOOL = 0x8946 };
    Req q;
    NetIf i;
    NetAddr a = {0};
    if (cmd < 0x8900 || cmd > 0x89ff) return -ENOTTY;
    if (cmd == 0x894c) return -EOPNOTSUPP; /* SIOCGSKNS: which network it belongs to; there is one */
    if (cmd == GIFCONF) return list(arg);
    if (cmd == 0x8906 || cmd == 0x8907) return -ENOENT; /* SIOCGSTAMP: nothing has come with a time */
    if (copy_in(&q, arg, sizeof q)) return -EFAULT;
    if (cmd == GIFNAME) {
        if (!net_if(q.v, &i)) return -ENODEV;
        memcpy(q.name, i.name, 16);
        return copy_out(arg, &q, sizeof q) ? -EFAULT : 0;
    }
    q.name[15] = 0;
    char *colon = q.name;
    while (*colon && *colon != ':') colon++;
    if (*colon) *colon = 0;
    int index = net_named(q.name);
    if (!index || !net_if(index, &i)) return cmd == 0x890b || cmd == 0x890c ? -EOPNOTSUPP : -ENODEV; /* (0x890b: a route, of another form) */
    bool sets = cmd == SIFFLAGS || cmd == SIFADDR || cmd == SIFBRDADDR || cmd == SIFNETMASK || cmd == SIFMTU || cmd == SIFNAME || cmd == SIFTXQLEN, has = first(index, &a);
    if (sets && !can(CAP_NET_ADMIN)) return -EPERM;
    switch (cmd) {
    case GIFFLAGS: q.flags = (int16_t)net_if_flags(&i); break;
    case SIFFLAGS: return net_if_set(index, nullptr, q.flags & 1, 0);
    case GIFADDR: case GIFDSTADDR: case GIFBRDADDR: case GIFNETMASK:
        if (!has) return -EADDRNOTAVAIL;
        ip_put(&q, cmd == GIFBRDADDR ? a.bcast : cmd == GIFNETMASK ? a.mask : a.ip);
        break;
    case SIFADDR: case SIFNETMASK: case SIFBRDADDR: { /* the address is another: of the size that such had once, until told */
        uint32_t v = ip_of(&q);
        NetAddr b = has ? a : (NetAddr){.valid = ~0u, .preferred = ~0u, .flags = 0x80, .card = index};
        if (cmd == SIFADDR) b.ip = v, b.mask = v >> 31 == 0 ? 0xff000000 : v >> 30 == 2 ? 0xffff0000 : 0xffffff00, memcpy(b.label, i.name, 16);
        else if (!has) return -EADDRNOTAVAIL;
        else if (cmd == SIFNETMASK) b.mask = v;
        if (b.mask & (~b.mask >> 1)) return -EINVAL;
        b.bcast = cmd == SIFBRDADDR ? v : i.loop ? 0 : b.ip | ~b.mask;
        if (has && index > 1) net_addr_drop(index, a.ip, a.mask);
        long r = cmd == SIFADDR && !v ? 0 : net_addr_set(&b, CREATE | REPLACE);
        return r || cmd != SIFADDR ? r : net_if_set(index, nullptr, 1, 0);
    }
    case GIFMETRIC: q.v = 0; break;
    case GIFMTU: q.v = (int32_t)i.mtu; break;
    case SIFMTU: return q.v <= 0 ? -EINVAL : net_if_set(index, nullptr, -1, (uint32_t)q.v);
    case SIFNAME: {
        char to[16];
        memcpy(to, q.all, 16), to[15] = 0;
        return net_if_set(index, to, -1, 0);
    }
    case GIFHWADDR: memset(&q.a, 0, sizeof q.a), q.a.family = i.loop ? 772 : 1, memcpy(q.a.data, i.mac, 6); break;
    case GIFINDEX: q.v = index; break;
    case GIFTXQLEN: q.v = 1000; break;
    case SIFTXQLEN: return 0;
    case ETHTOOL: return ethtool(&i, q.p);
    default: return -EOPNOTSUPP;
    }
    return copy_out(arg, &q, sizeof q) ? -EFAULT : 0;
}
