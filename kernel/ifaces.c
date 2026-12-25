/* Which cards there are, the machine's addresses, and the ways out: what net.c asks about every datagram, and what programs see and set, as on
   Linux, through netlink (netlink.c) or the older calls on any socket (ioctl, here). Card 1 is the machine itself ("lo"), the others follow.

   Who sends or receives a datagram looks without a lock: whoever changes something counts before and after, and who has looked meanwhile looks again.
   Of routes there is one table that counts (Linux's "main", and "default" with it); others are kept, but nothing asks for them. */
#include "fs.h"

enum { ADDRS = NET_ADDRS, ROUTES = NET_ROUTES, GROUPS = NET_GROUPS, MAIN = 254, DEFAULT = 253, LOCAL = 255, UNICAST = 1, HERE = 254, LINK = 253, BY_KERNEL = 2, BY_LINK = 3 /* an address: made of the card's number */, REPLACE = 0x100, EXCL = 0x200, CREATE = 0x400, ONLINK = 4 };
/* Of the network that one is in: */
#define nics  (net_now()->nics)
#define nnics (net_now()->nnics)
#define now   (net_now()->now)
#define knob6 (net_now()->knob6)
static atomic_uint turn; /* odd: it is being changed */
static Spin writing;
static NetNs *all = &net0; /* (nets) */
static Spin nets; /* that list, and which network a card is in */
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

/* ---- which network ---- */

NetNs *net_now(void)
{
    const Thread *t = this_thread();
    return t && t->net ? t->net : &nses()->net->net;
}
NetNs *net_enter(NetNs *n)
{
    Thread *t = this_thread();
    if (!t) return nullptr;
    NetNs *was = t->net;
    t->net = n;
    return was;
}
NetNs *net_ref(NetNs *n) { return ns_ref(n->ns), n; }
void net_put(NetNs *n) { if (n) ns_put(n->ns); }
static NetNs *held(NetNs *n) /* (nets) with a reference, if it is not about to go */
{
    int r = n ? atomic_load(&n->ns->refs) : 0;
    while (r > 0 && !atomic_compare_exchange_weak(&n->ns->refs, &r, r + 1)) {}
    return r > 0 ? n : nullptr;
}
NetNs *net_of(Nic *n)
{
    uint64_t f = spin_lock(&nets);
    NetNs *r = held(n->net);
    spin_unlock(&nets, f);
    return r;
}
static NetNs *net_after(NetNs *n) /* null: the first; the reference is taken, and one given */
{
    uint64_t f = spin_lock(&nets);
    NetNs *r = n ? n->next : all;
    while (r && !held(r)) r = r->next;
    spin_unlock(&nets, f);
    net_put(n);
    return r;
}
bool net_can(int cap) { return can_in(net_now()->ns->user, cap); }

static Nic *card(int index) { return index >= 2 && index - 2 < atomic_load(&nnics) ? nics[index - 2] : nullptr; }

/* ---- asking ---- */

static bool usable(const NetAddr *a) { return !(a->flags & ADDR_TENTATIVE); }
int net_to(Ip dst) /* what comes for that address is for: 2 us, 1 everybody on a network of ours, or a group that we are in, 0 others */
{
    if (dst == ip4(~0u)) return 1;
    if (ip_self(dst)) return net_now()->lo ? 2 : 0;
    bool wide = ip_wide(dst), asks = (ip_bare(dst) >> 24) == ((Ip)0xff02 << 88 | 0x1ff) /* ff02::1:ffXX:XXXX: about whoever has an address that ends so */;
    if (ip_bare(dst) == ((Ip)0xff02 << 112 | 1) || dst == ip4(0xe0000001)) return 1;
    for (;;) {
        unsigned t = look();
        int r = 0, n = MIN(now.naddr, ADDRS);
        for (int i = 0; i < n && r < 2 && (!wide || asks); i++) {
            const NetAddr *a = &now.addr[i];
            if (asks) r = !is4(a->ip) && a->card == ip_card(dst) && !(((uint32_t)a->ip ^ (uint32_t)dst) & 0xffffff) ? 1 : r;
            else r = a->ip == dst && usable(a) ? 2 : a->bcast == dst ? 1 : r;
        }
        for (int i = 0; i < GROUPS && wide && !r; i++) r = now.group[i].times && now.group[i].ip == dst;
        if (!stale(t)) return r;
    }
}
static int reach(Ip a) { return ip_local(a) ? 2 : a >> 118 == 0x3fb ? 5 : 14; } /* RFC 4007: how far it means something: on the link, on a site, everywhere */
static int kind(Ip a) { return a >> 121 == 0x7e ? 1 : a >> 112 == 0x2002 ? 2 : a >> 96 == 0x20010000 ? 3 : 0; } /* what does not go well together: addresses of one's own making, two sorts of tunnels, others */
static Ip source6(int card, Ip dst, uint64_t t) /* the same for IPv6: RFC 6724, 5 */
{
    Ip best = 0;
    int most = -1, far = reach(dst);
    if (ip_wide(dst)) far = MIN((int)(dst >> 112 & 15), 14);
    for (int i = 0, n = MIN(now.naddr, ADDRS); i < n; i++) {
        const NetAddr *a = &now.addr[i];
        if (is4(a->ip) || a->scope == HERE || !usable(a) || (ip_local(a->ip) && a->card != card)) continue;
        int is = reach(a->ip), same = 0;
        for (Ip x = a->ip ^ dst; same < 64 && !(x >> 127); x <<= 1) same++;
        bool old = a->preferred != ~0u && t > a->since + a->preferred * 1000000000ull;
        int is_good = (is >= far ? 64 - is : is) << 16 | !old << 15 | (a->card == card) << 14 | (kind(a->ip) == kind(dst)) << 13 | same;
        if (is_good > most) most = is_good, best = a->ip;
    }
    return best;
}
static Ip source(int card, Ip hop) /* our address to speak from to one that is there; (looking) */
{
    Ip some = 0, other = 0;
    for (int i = 0, n = MIN(now.naddr, ADDRS); i < n; i++) {
        const NetAddr *a = &now.addr[i];
        if (a->scope >= HERE || !is4(a->ip)) continue;
        if (a->card != card) other = other ? other : a->ip;
        else if (!((a->ip ^ hop) & a->mask)) return a->ip;
        else if (!some) some = a->ip;
    }
    return some ? some : other;
}
bool net_way(Ip dst, NetWay *w) /* false: there is none */
{
    if (ip_self(dst)) return *w = (NetWay){.src = dst, .hop = dst, .card = 1}, net_now()->lo;
    bool four = is4(dst);
    uint64_t time = four ? 0 : now_ns();
    for (;;) {
        unsigned t = look();
        const NetRoute *best = nullptr;
        bool wide = dst == ip4(~0u) || ip_wide(dst), ours = false;
        int first = 0;
        *w = (NetWay){.hop = dst, .all = dst == ip4(~0u)};
        for (int i = 0, n = MIN(now.naddr, ADDRS); i < n && !ours; i++) {
            const NetAddr *a = &now.addr[i];
            if (is4(a->ip) != four) continue;
            ours = a->ip == dst && usable(a);
            if (a->bcast == dst) w->all = true;
            if (!first && a->card > 1) first = a->card;
        }
        if (wide && ip_card(dst)) first = ip_card(dst);
        else for (int i = 0, n = MIN(now.nroute, ROUTES); i < n && !ours; i++) {
            const NetRoute *r = &now.route[i];
            if (((dst ^ r->dst) & r->mask) || is4(r->dst) != four || r->table > MAIN || r->table < DEFAULT || (wide && !four && !r->mask)) continue;
            if (!best || r->mask > best->mask || (r->mask == best->mask && (r->metric < best->metric || (r->metric == best->metric && (r->pref ^ 2) > (best->pref ^ 2))))) best = r;
        }
        if (ours) w->src = dst, w->card = 1;
        else if (best && best->type == UNICAST) {
            w->card = best->card;
            if (best->gw && !w->all) w->hop = best->gw;
            w->src = best->src ? best->src : four ? source(w->card, w->hop) : source6(w->card, dst, time);
        } else if (!best && wide && first) w->card = first, w->src = four ? source(first, 0) : source6(first, dst, time);
        if (stale(t)) continue;
        w->nic = card(w->card);
        return w->nic || w->card == 1;
    }
}
bool net_way_by(int index, Ip dst, NetWay *w)
{
    for (;;) {
        unsigned t = look();
        *w = (NetWay){.hop = dst, .card = index, .src = index == 1 ? ip4(0x7f000001) : source(index, 0)};
        if (stale(t)) continue;
        w->nic = card(index);
        return w->nic || index == 1;
    }
}
uint32_t net_card_ip4(int card)
{
    for (;;) {
        unsigned t = look();
        uint32_t r = 0;
        for (int i = 0, n = MIN(now.naddr, ADDRS); i < n && !r; i++)
            if (is4(now.addr[i].ip) && now.addr[i].card == card) r = (uint32_t)now.addr[i].ip;
        if (!stale(t)) return r;
    }
}
Ip net_src(Ip dst)
{
    NetWay w;
    return net_way(dst, &w) ? w.src : 0;
}
uint32_t net_most(Ip dst)
{
    NetWay w;
    return net_way(dst, &w) && w.nic && (is4(dst) || w.nic->six) ? w.nic->most : 0;
}
/* What did not fit somewhere on the way, as a router there said (RFC 1191, 8201): believed for ten minutes. */
static struct {
    const NetNs *net;
    Ip dst;
    uint32_t mtu;
    uint64_t until;
} narrow[16];
static atomic_int nnarrow;
static Spin narrow_lock;
void net_too_big(Ip dst, uint32_t mtu)
{
    unsigned at = 0;
    uint64_t f = spin_lock(&narrow_lock), t = now_ns();
    for (unsigned i = 0; i < countof(narrow); i++) {
        if (narrow[i].dst == dst && narrow[i].net == net_now() && narrow[i].until) {
            at = i;
            break;
        }
        if (narrow[i].until < narrow[at].until) at = i;
    }
    narrow[at].net = net_now(), narrow[at].dst = dst, narrow[at].mtu = MAX(mtu, is4(dst) ? 576u : 1280u), narrow[at].until = t + 600000000000;
    atomic_store(&nnarrow, countof(narrow));
    spin_unlock(&narrow_lock, f);
}
uint32_t net_mtu(Ip dst)
{
    NetWay w;
    if (!net_way(dst, &w) || !w.nic) return 65536;
    uint32_t mtu = w.nic->mtu, six = w.nic->mtu6;
    if (!is4(dst) && six && six < mtu) mtu = six;
    if (!atomic_load_explicit(&nnarrow, memory_order_relaxed)) return mtu;
    uint64_t f = spin_lock(&narrow_lock), t = now_ns();
    for (int i = 0; i < (int)countof(narrow); i++)
        if (narrow[i].dst == dst && narrow[i].net == net_now() && t < narrow[i].until) mtu = MIN(mtu, narrow[i].mtu);
    spin_unlock(&narrow_lock, f);
    return mtu;
}
uint32_t net_primary(void) /* an address of ours that others can reach; 0: we have none */
{
    for (;;) {
        unsigned t = look();
        Ip ip = source(0, 0);
        if (!stale(t)) return (uint32_t)ip;
    }
}
bool net_if(int index, NetIf *i)
{
    if (index == 1) {
        const NetNs *n = net_now();
        *i = (NetIf){.name = "lo", .index = 1, .loop = true, .on = n->lo, .link = n->lo, .mtu = 65536, .count = {n->looped[0], n->looped[1], n->looped[0], n->looped[1]}};
        return true;
    }
    Nic *n = card(index);
    if (!n) return false;
    *i = (NetIf){.index = index, .on = n->on, .link = n->up, .mtu = n->mtu, .mbps = n->mbps, .nic = n}, memcpy(i->count, n->count, sizeof i->count);
    memcpy(i->mac, n->mac, 6);
    uint64_t f = spin_lock(&writing);
    memcpy(i->name, n->ifname, sizeof i->name);
    spin_unlock(&writing, f);
    return true;
}
bool net_from(int *index, NetIf *i)
{
    for (; *index < 2 || *index - 2 < atomic_load(&nnics); ++*index)
        if (net_if(*index, i)) return true;
    return false;
}
int net_named(const char *name) /* its index, or 0 */
{
    NetIf n;
    for (int i = 1; net_from(&i, &n); i++)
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

bool net_group(int i, Ip *group, int *card)
{
    uint64_t f = spin_lock(&writing);
    bool is = false;
    for (int k = 0; k < GROUPS && !is; k++)
        if (now.group[k].times && !i--) *group = now.group[k].ip, *card = now.group[k].card, is = true;
    spin_unlock(&writing, f);
    return is;
}
int net_knob6(int index, int which)
{
    if (index < 0 || index > K6_DEFAULT) return 0;
    const Nic *n = which == K6_MTU ? card(index) : nullptr;
    return n ? (int)(n->mtu6 ? n->mtu6 : n->mtu) : knob6[which == K6_ONLY ? K6_ALL : index][which];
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
        if (o->dst != r->dst || o->mask != r->mask || o->metric != r->metric || o->table != r->table || ((how & ROUTE_SAME) && (o->gw != r->gw || o->card != r->card))) continue;
        if ((how & EXCL) || (!(how & REPLACE) && o->gw == r->gw && o->card == r->card && o->src == r->src)) return -EEXIST;
        if (at < 0) at = i;
    }
    if (at < 0 && !(how & CREATE)) return -ENOENT;
    if (at < 0 || !(how & REPLACE)) at = now.nroute;
    if (at == ROUTES) return -ENOBUFS;
    uint64_t f = begin();
    NetRoute was = now.route[at];
    bool news = at == now.nroute || was.gw != r->gw || was.card != r->card || was.src != r->src || was.pref != r->pref || was.type != r->type || was.proto != r->proto;
    now.route[at] = *r, now.nroute = MAX(now.nroute, at + 1);
    end(f);
    if (news || !(how & ROUTE_SAME)) netlink_route(false, r); /* (not that it is there for longer) */
    return 0;
}
static void connect(const NetAddr *a) /* its network is there for whoever has an address in it */
{
    bool four = is4(a->ip);
    if (a->card > 1 && a->mask != ~(Ip)0 && !(a->flags & ADDR_NOROUTE) && card(a->card) && card(a->card)->on)
        route_on(&(NetRoute){.dst = a->ip & a->mask, .mask = a->mask, .src = four ? a->ip : 0, .metric = a->metric || four ? a->metric : 256, .table = MAIN, .card = a->card, .proto = BY_KERNEL, .scope = four ? LINK : 0, .type = UNICAST}, CREATE | EXCL);
}
static void addr_off(int i)
{
    NetAddr was = now.addr[i];
    uint64_t f = begin();
    memmove(&now.addr[i], &now.addr[i + 1], (size_t)(--now.naddr - i) * sizeof was);
    end(f);
    for (int k = now.nroute; k--;) /* what went out from it does no more */
        if (now.route[k].src == was.ip || (!is4(was.ip) && !(was.flags & ADDR_NOROUTE) && was.mask != ~(Ip)0 && now.route[k].proto == BY_KERNEL && now.route[k].card == was.card && now.route[k].mask == was.mask && now.route[k].dst == (was.ip & was.mask))) route_off(k);
    netlink_addr(true, &was);
    for (int k = 0; k < now.naddr; k++) /* (another one there may have relied on its route) */
        if (now.addr[k].card == was.card) connect(&now.addr[k]);
}
static long addr_on(const NetAddr *a, uint32_t how)
{
    int at = 0;
    while (at < now.naddr && !(now.addr[at].ip == a->ip && now.addr[at].mask == a->mask && now.addr[at].card == a->card)) at++;
    if (at < now.naddr && ((how & EXCL) || !(how & REPLACE))) return -EEXIST;
    if (at == ADDRS) return -ENOBUFS;
    NetAddr b = *a, was = now.addr[at];
    bool new = at == now.naddr;
    b.since = now_ns(), b.asked = new ? 0 : was.asked, b.flags &= ~(uint32_t)(ADDR_TENTATIVE | ADDR_TAKEN);
    if (!is4(a->ip) && a->card > 1) { /* nobody speaks from it before it is known to be nobody else's (ndp.c, look_around) */
        const int *k = knob6[a->card];
        if (!new) b.flags |= was.flags & (ADDR_TENTATIVE | ADDR_TAKEN);
        else if (!(a->flags & ADDR_NODAD) && !(nics[a->card - 2] && nics[a->card - 2]->bare) && k[K6_DAD] > 0 && k[K6_ACCEPT_DAD] > 0) b.flags |= ADDR_TENTATIVE;
        if (new) ndp_member(a->card, ip_on((Ip)0xff02 << 112 | (Ip)0x1ff << 24 | ((uint32_t)a->ip & 0xffffff), a->card), true);
    }
    uint64_t f = begin();
    now.addr[at] = b, now.naddr = MAX(now.naddr, at + 1);
    end(f);
    netlink_addr(false, &b);
    connect(&b);
    if (new && !(b.flags & ADDR_TENTATIVE) && ip_local(b.ip)) ndp_ready(b.card);
    wake();
    return 0;
}
long net_addr_set(const NetAddr *a, uint32_t how)
{
    if (a->card != 1 && !card(a->card)) return -ENODEV;
    if (ip_any(a->ip) || a->ip == ip4(~0u) || ip_wide(a->ip) || !a->valid || a->preferred > a->valid) return -EINVAL;
    if (!is4(a->ip) && a->ip != 1 && knob6[a->card][K6_DISABLE]) return -EACCES;
    mutex_lock(&change);
    long r = addr_on(a, how);
    mutex_unlock(&change);
    return r;
}
long net_addr_drop(int index, Ip ip, Ip mask)
{
    long r = -EADDRNOTAVAIL;
    mutex_lock(&change);
    for (int i = 0; i < now.naddr && r; i++)
        if (now.addr[i].ip == ip && now.addr[i].mask == mask && now.addr[i].card == index) addr_off(i), r = 0;
    mutex_unlock(&change);
    return r;
}
bool net_addr_taken(Ip ip)
{
    bool r = false;
    uint64_t f = begin();
    for (int i = 0; i < now.naddr; i++) {
        NetAddr *a = &now.addr[i];
        if (a->ip != ip || (a->flags & (ADDR_TENTATIVE | ADDR_TAKEN)) != ADDR_TENTATIVE) continue;
        a->flags |= ADDR_TAKEN, r = true; /* (it stays tentative; the thread says so) */
    }
    end(f);
    if (r) wake();
    return r;
}
static void link_addr(Nic *n) /* the address that every card has by itself, once it is in use */
{
    const int *k = knob6[n->index];
    if (!n->on || !n->up || k[K6_DISABLE] || k[K6_GEN] == 1) return;
    for (int i = 0; i < now.naddr; i++)
        if (now.addr[i].card == n->index && now.addr[i].proto == BY_LINK) return;
    addr_on(&(NetAddr){.ip = ndp_own(n, ip_on((Ip)0xfe80 << 112, n->index)), .mask = ~(Ip)0 << 64, .flags = ADDR_FOREVER, .valid = ~0u, .preferred = ~0u, .card = n->index, .scope = LINK, .proto = BY_LINK}, CREATE);
}
static void six_off(int index) /* no address of IPv6's there any more, and no way */
{
    for (int i = now.naddr; i--;)
        if (now.addr[i].card == index && !is4(now.addr[i].ip)) addr_off(i);
    for (int i = now.nroute; i--;)
        if (now.route[i].card == index && !is4(now.route[i].dst)) route_off(i);
}
long net_join(Ip group, int index, bool in)
{
    int at = -1, some = -1;
    bool told = false;
    if (!ip_wide(group)) return -EINVAL;
    if (index > 1 && !card(index)) return -ENODEV;
    mutex_lock(&change);
    for (int i = 0; i < GROUPS; i++)
        if (!now.group[i].times) some = some < 0 ? i : some;
        else if (now.group[i].ip == group && now.group[i].card == index) at = i;
    if (at < 0) at = in ? some : -1;
    if (at >= 0) {
        uint64_t f = begin();
        if (!now.group[at].times) now.group[at].ip = group, now.group[at].card = index;
        now.group[at].times += in ? 1 : -1, told = now.group[at].times == in;
        end(f);
    }
    if (told) ndp_member(index, group, in), igmp_member(index, group, in);
    mutex_unlock(&change);
    return at >= 0 ? 0 : in ? -ENOBUFS : -EADDRNOTAVAIL;
}
long net_knob6_set(int index, int which, int to)
{
    if (which == K6_ONLY) return knob6[K6_ALL][K6_ONLY] = to, 0;
    if (which == K6_MTU && index >= 2 && index < K6_DEFAULT && (to < 1280 || !card(index) || (uint32_t)to > card(index)->mtu)) return -EINVAL;
    mutex_lock(&change);
    for (int i = index == K6_ALL ? 0 : index; i <= (index == K6_ALL ? K6_DEFAULT : index); i++) {
        if (which == K6_DISABLE || which == K6_FORWARD || i == index) knob6[i][which] = to; /* (of the others "all" says nothing of the cards, as on Linux) */
        Nic *n = card(i);
        if (!n || i >= K6_DEFAULT) continue;
        if (which == K6_DISABLE && to) six_off(i);
        if (which == K6_MTU && i == index) n->mtu6 = (uint32_t)to;
        if (which == K6_DISABLE || which == K6_GEN) link_addr(n);
    }
    mutex_unlock(&change);
    return 0;
}
long net_route_set(NetRoute r, uint32_t how)
{
    long e = 0;
    if ((r.dst & ~r.mask) || (r.gw && is4(r.gw) != is4(r.dst)) || (r.src && is4(r.src) != is4(r.dst))) return -EINVAL;
    if (ip_local(r.gw) && !ip_card(r.gw)) return -EINVAL;
    if (!is4(r.dst) && !r.metric) r.metric = 1024;
    if (!r.table) r.table = MAIN;
    if (r.table == LOCAL || (r.type != UNICAST && (r.type < 6 || r.type > 8))) return -EOPNOTSUPP; /* (6 to 8: nothing gets there, for one reason or another) */
    mutex_lock(&change);
    if (r.type != UNICAST) r.card = r.card ? r.card : 1, r.gw = 0;
    else if (r.gw && !(r.flags & ONLINK)) { /* that has to be on a network where we are */
        const NetRoute *best = nullptr;
        for (int i = 0; i < now.nroute; i++) {
            const NetRoute *o = &now.route[i];
            if (!o->gw && is4(o->dst) == is4(r.gw) && o->type == UNICAST && !((r.gw ^ o->dst) & o->mask) && (!r.card || o->card == r.card) && (!best || o->mask > best->mask)) best = o;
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
static void self(bool on) /* the addresses that a machine has without a card */
{
    if (on) net_now()->lo = true;
    for (int i = now.naddr; !on && i--;)
        if (now.addr[i].card == 1) addr_off(i);
    for (int i = now.nroute; !on && i--;)
        if (now.route[i].card == 1) route_off(i);
    if (!on) net_now()->lo = false;
    else {
        addr_on(&(NetAddr){.ip = ip4(0x7f000001), .mask = ip_mask4(0xff000000), .valid = ~0u, .preferred = ~0u, .card = 1, .scope = HERE, .flags = 0x80, .label = "lo"}, CREATE);
        addr_on(&(NetAddr){.ip = 1, .mask = ~(Ip)0, .valid = ~0u, .preferred = ~0u, .card = 1, .scope = HERE, .flags = 0x80, .proto = 1}, CREATE);
    }
}
static bool named_well(const char *name)
{
    size_t l = strlen(name);
    if (!l || l >= 16 || !strcmp(name, ".") || !strcmp(name, "..")) return false;
    for (size_t i = 0; i < l; i++)
        if (name[i] == '/' || name[i] == ':' || (uint8_t)name[i] <= ' ') return false;
    return true;
}
long net_if_set(int index, const char *name, int on /* 1, 0; -1: as it is */, uint32_t mtu /* 0: as it is */)
{
    Nic *n = card(index);
    long r = 0;
    if (index == 1) {
        if ((mtu && mtu != 65536) || (name && strcmp(name, "lo"))) return -EOPNOTSUPP;
        mutex_lock(&change);
        if (on >= 0 && on != net_now()->lo) self(on), netlink_link(1);
        mutex_unlock(&change);
        return 0;
    }
    if (!n) return -ENODEV;
    if (mtu && (mtu < 576 || mtu > 1500)) return -EINVAL;
    mutex_lock(&change);
    bool told = false;
    if (name && strcmp(name, n->ifname)) {
        size_t l = strlen(name);
        if (!named_well(name)) r = -EINVAL;
        if (!r && net_named(name)) r = -EEXIST;
        if (!r) {
            char was[16];
            uint64_t f = begin();
            memcpy(was, n->ifname, sizeof was), memset(n->ifname, 0, sizeof n->ifname), memcpy(n->ifname, name, l);
            for (int i = 0; i < now.naddr; i++)
                if (now.addr[i].card == index && !strcmp(now.addr[i].label, was)) memcpy(now.addr[i].label, n->ifname, 16);
            end(f);
            told = true;
            if (!n->made) kprintf("%s: is called %s now, not %s\n", n->name, name, was);
            if (net_now() == &net0) sys_net_named(index, was);
        }
    }
    if (!r && mtu && mtu != n->mtu) n->mtu = mtu, told = true;
    if (!r && on >= 0 && on != n->on) {
        n->on = on, told = true;
        if (n->peer) n->up = n->peer->up = on && n->peer->on;
        for (int i = now.nroute; !on && i--;)
            if (now.route[i].card == index) route_off(i);
        if (!on) six_off(index);
        for (int i = 0; on && i < now.naddr; i++)
            if (now.addr[i].card == index) connect(&now.addr[i]);
    }
    if (told) netlink_link(index);
    if (told && on > 0) link_addr(n);
    if (n->peer) n->was_up = n->up, wake(); /* (the other hears of it as of any cable) */
    mutex_unlock(&change);
    return r;
}
/* ---- into a network, and out of one ---- */

static void take_out(Nic *n) /* (change; in its network) */
{
    NetIf i;
    const int index = n->index;
    net_if(index, &i), n->on = false;
    for (int k = now.nroute; k--;)
        if (now.route[k].card == index) route_off(k);
    for (int k = now.naddr; k--;)
        if (now.addr[k].card == index) addr_off(k);
    uint64_t f = begin();
    for (int k = 0; k < GROUPS; k++)
        if (now.group[k].card == index) now.group[k].times = 0;
    nics[index - 2] = nullptr;
    end(f);
    f = spin_lock(&nets), n->net = nullptr, spin_unlock(&nets, f);
    i.on = i.link = false;
    netlink_unlink(&i), arp_forget(n);
    if (n->made && net_now() == &net0) sys_net(&i, true);
}
static long put_in(Nic *n, NetNs *to, const char *name) /* (change) */
{
    NetNs *was = net_enter(to);
    char is[16];
    int at = 0;
    long r = 0;
    strlcpy(is, name ? name : n->ifname, sizeof is);
    const size_t l = strlen(is);
    if (l > 2 && !strcmp(is + l - 2, "%d")) { /* the first number that is free */
        is[l - 2] = 0;
        char stem[16];
        memcpy(stem, is, sizeof stem);
        for (int k = 0; !k || net_named(is); k++) ksnprintf(is, sizeof is, "%s%d", stem, k);
    }
    while (at < NET_MOST && nics[at]) at++;
    if (!named_well(is)) r = -EINVAL;
    else if (net_named(is)) r = -EEXIST;
    else if (at == NET_MOST) r = -ENOSPC;
    else {
        memcpy(knob6[at + 2], knob6[K6_DEFAULT], sizeof knob6[0]);
        uint64_t f = begin();
        memset(n->ifname, 0, sizeof n->ifname), memcpy(n->ifname, is, strlen(is));
        n->index = at + 2, n->on = false, n->mtu6 = 0, n->older = 0, n->ask_left = 0, nics[at] = n;
        if (atomic_load(&nnics) <= at) atomic_store(&nnics, at + 1);
        end(f);
        f = spin_lock(&nets), n->net = to, spin_unlock(&nets, f);
        netlink_link(n->index);
        NetIf i;
        if (n->made && to == &net0 && net_if(n->index, &i)) sys_net(&i, false);
    }
    net_enter(was);
    return r;
}
long net_if_put(Nic *n, NetNs *to, const char *name)
{
    long r = 0;
    mutex_lock(&change);
    if (n->net) {
        NetNs *was = net_enter(to);
        if (n->net != to && net_named(name ? name : n->ifname)) r = -EEXIST;
        net_enter(was);
        if (!r && n->net != to) {
            if (n->peer) n->up = n->peer->up = false;
            was = net_enter(n->net), take_out(n), net_enter(was);
            r = put_in(n, to, name);
        }
    } else r = put_in(n, to, name);
    wake();
    mutex_unlock(&change);
    return r;
}
static void away(Nic *n) /* (change) */
{
    Nic *o = n->peer;
    if (o) n->up = o->up = false;
    for (int k = 0; k < 2; k++, n = o) {
        if (!n) break;
        if (n->net) {
            NetNs *was = net_enter(n->net);
            take_out(n), net_enter(was);
        }
        veth_free(n);
    }
}
long net_if_away(Nic *n)
{
    if (!n->made) return -EOPNOTSUPP;
    mutex_lock(&change);
    if (n->net) away(n);
    mutex_unlock(&change);
    return 0;
}
void net_gone(NetNs *n)
{
    tcp_gone(n);
    mutex_lock(&change);
    NetNs *was = net_enter(n);
    for (int k = 0; k < NET_MOST; k++) {
        Nic *c = nics[k];
        if (c && c->made) away(c);
        else if (c) { /* a real one goes back to where it came from */
            take_out(c);
            if (put_in(c, &net0, nullptr)) put_in(c, &net0, "eth%d");
        }
    }
    net_enter(was);
    uint64_t f = spin_lock(&nets);
    NetNs **at = &all;
    while (*at != n) at = &(*at)->next;
    *at = n->next;
    spin_unlock(&nets, f);
    mutex_unlock(&change);
}
/* A new address of IPv6's is asked for first (RFC 4862, 5.4): if nobody says within a second that it is his, it is ours. */
static uint64_t look_around(NetAddr *a, uint64_t t, uint64_t next)
{
    enum : uint64_t { WAIT = 1000000000 };
    char text[IP_TEXT];
    if (!(a->flags & ADDR_TENTATIVE) || a->asked == ~0ull) return next;
    Nic *n = card(a->card);
    if (a->flags & ADDR_TAKEN) {
        kprintf("%s: another machine has the address %s\n", n->name, ip_text(text, a->ip));
        a->asked = ~0ull, netlink_addr(false, a);
    } else if (!n->on || !n->up) a->asked = 0;
    else if (!a->asked) ndp_ask(n, 0, a->ip, nullptr), a->asked = t;
    else if (t >= a->asked + WAIT) {
        uint64_t f = begin();
        bool ours = !(a->flags & ADDR_TAKEN);
        if (ours) a->flags &= ~(uint32_t)ADDR_TENTATIVE;
        end(f);
        if (!ours) return look_around(a, t, next);
        netlink_addr(false, a);
        if (ip_local(a->ip)) ndp_ready(a->card);
        return !next || t < next ? t : next; /* (and whoever waited for it goes on) */
    }
    return a->asked && a->asked != ~0ull && (!next || a->asked + WAIT < next) ? a->asked + WAIT : next;
}
static uint64_t tend(uint64_t t, uint64_t next) /* (change) what happens by itself in one: a cable, and an address whose time is over */
{
    NetIf i;
    for (int k = now.naddr; k--;) {
        next = look_around(&now.addr[k], t, next);
        const NetAddr *a = &now.addr[k];
        uint64_t over = a->since + a->valid * 1000000000ull;
        if (a->valid == ~0u) continue;
        if (over <= t) addr_off(k);
        else if (!next || over < next) next = over;
    }
    for (int k = now.nroute; k--;) {
        uint64_t over = now.route[k].until;
        if (!over) continue;
        if (over <= t) route_off(k);
        else if (!next || over < next) next = over;
    }
    for (int k = 2; net_from(&k, &i); k++)
        if (i.link != i.nic->was_up) i.nic->was_up = i.link, netlink_link(k), link_addr(i.nic);
    return next;
}
static void teller(void *)
{
    for (;;) {
        uint64_t t = now_ns(), next = 0;
        ndp_heard();
        for (NetNs *n = net_after(nullptr); n; n = net_after(n)) {
            NetNs *was = net_enter(n);
            uint64_t at = ndp_work(t);
            if (at && (!next || at < next)) next = at;
            mutex_lock(&change);
            next = tend(t, next);
            mutex_unlock(&change);
            net_enter(was);
        }
        uint64_t f = spin_lock(&news);
        if (!stirred) wq_wait(&news_wait, &news, next, 0);
        stirred = false;
        spin_unlock(&news, f);
    }
}
void net_stir(void) { wake(); } /* a link has changed, it may be; from anywhere */
bool net_if_new(Nic *n)
{
    n->mtu = 1500;
    return !net_if_put(n, &net0, "eth%d");
}
void net_begin(NetNs *n)
{
    NetNs *was = net_enter(n);
    for (int i = 0; i <= K6_DEFAULT; i++) memcpy(knob6[i], (int[K6_COUNT]){[K6_ACCEPT_RA] = 1, [K6_AUTOCONF] = 1, [K6_DAD] = 1, [K6_ACCEPT_DAD] = 1, [K6_MTU] = 1500, [K6_DEFRTR] = 1, [K6_PINFO] = 1, [K6_RA_MTU] = 1, [K6_INERT + 2] = 1 /* accept_redirects */, [K6_INERT + 4] = 64, [K6_INERT + 5] = -1, [K6_INERT + 11] = 1}, sizeof knob6[0]);
    net_enter(was);
    if (n == &net0) return;
    uint64_t f = spin_lock(&nets);
    n->next = all->next, all->next = n;
    spin_unlock(&nets, f);
}
void net_ifs_init(void)
{
    net_begin(&net0);
    mutex_lock(&change);
    self(true);
    mutex_unlock(&change);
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
static uint32_t ip_of(const Req *q) /* (IPv4 only) */ { return (uint32_t)q->a.data[2] << 24 | (uint32_t)q->a.data[3] << 16 | (uint32_t)q->a.data[4] << 8 | q->a.data[5]; }
static void ip_put(Req *q, Ip v)
{
    uint32_t ip = (uint32_t)v;
    memset(&q->a, 0, sizeof q->a), q->a.family = 2;
    for (int i = 0; i < 4; i++) q->a.data[2 + i] = (uint8_t)(ip >> (24 - 8 * i));
}
uint16_t net_if_type(const NetIf *i) { return i->loop ? 772 : i->nic && i->nic->bare ? 65534 : 1; } /* ARPHRD_ */
uint32_t net_if_flags(const NetIf *i) { return i->loop ? 0x10049 : (i->nic && i->nic->bare ? 0x1090 /* POINTOPOINT, NOARP */ : 0x1002) | (i->on ? 1 | (i->link ? 0x10040 : 0) : 0); } /* UP, LOOPBACK or BROADCAST and MULTICAST, RUNNING, LOWER_UP */
static bool first(int index, NetAddr *a) /* its address, for who thinks that it has one */
{
    for (int i = 0; net_addr(i, a); i++)
        if (a->card == index && is4(a->ip)) return true;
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
        if (!is4(a.ip)) continue;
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
    if (cmd == 0x894c) return net_can(CAP_NET_ADMIN) ? ns_fd(ns_ref(net_now()->ns)) : -EPERM; /* SIOCGSKNS: which network it belongs to */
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
    if (sets && !net_can(CAP_NET_ADMIN)) return -EPERM;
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
        if (cmd == SIFADDR) b.ip = ip4(v), b.mask = ip_mask4(v >> 31 == 0 ? 0xff000000 : v >> 30 == 2 ? 0xffff0000 : 0xffffff00), memcpy(b.label, i.name, 16);
        else if (!has) return -EADDRNOTAVAIL;
        else if (cmd == SIFNETMASK) b.mask = ip_mask4(v);
        if (~b.mask & (~b.mask + 1)) return -EINVAL;
        b.bcast = cmd == SIFBRDADDR ? ip4(v) : i.loop ? 0 : b.ip | ~b.mask;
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
    case GIFHWADDR: memset(&q.a, 0, sizeof q.a), q.a.family = net_if_type(&i), memcpy(q.a.data, i.mac, 6); break;
    case GIFINDEX: q.v = index; break;
    case GIFTXQLEN: q.v = 1000; break;
    case SIFTXQLEN: return 0;
    case ETHTOOL: return ethtool(&i, q.p);
    default: return -EOPNOTSUPP;
    }
    return copy_out(arg, &q, sizeof q) ? -EFAULT : 0;
}
