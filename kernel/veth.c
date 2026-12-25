/* Cards that are made of nothing: a pair of them ("veth"), of which each gets what the other sends, so that two networks can be joined; and one that
   swallows what it is given ("dummy"). What goes over a pair is brought in at the other end by a thread, as an interrupt would (net_queue). */
#include "k.h"

static Spin lock;
static Nic *gone[64]; /* somebody may be just about to send by one that is no more: its memory stays that of a card, and is used again only after a while */

static int veth_send(Nic *n, const Piece *p, int np, const Rest *, bool)
{
    size_t len = 0;
    for (int i = 0; i < np; i++) len += p[i].n;
    if (n->peer && (!n->up || net_queue(n->peer, p, np))) return -1;
    n->count[NET_OUT] += len, n->count[NET_OUTS]++;
    return 0;
}
static void nothing(Nic *) {}
Nic *veth_card(const char *kind)
{
    enum : uint64_t { WHILE = 10000000000 };
    Nic *n = nullptr;
    uint64_t f = spin_lock(&lock), now = now_ns(), mac = rand64();
    for (unsigned i = 0; i < countof(gone) && !n; i++)
        if (gone[i] && now - gone[i]->gone_at > WHILE) n = gone[i], gone[i] = nullptr;
    spin_unlock(&lock, f);
    if (!n && !(n = kmalloc(sizeof *n))) return nullptr;
    *n = (Nic){.name = "virtual", .send = veth_send, .push = nothing, .stop = nothing, .driver = kind, .made = kind, .mtu = 1500, .mac = {2}, .ifname = ""};
    memcpy(n->mac + 1, &mac, 5);
    return n;
}
void veth_free(Nic *n) /* it is in no network any more */
{
    if (n->gone) n->gone(n);
    n->up = n->on = false, n->peer = nullptr, n->gone_at = now_ns();
    uint64_t f = spin_lock(&lock);
    unsigned i = 0;
    while (i < countof(gone) && gone[i]) i++;
    if (i < countof(gone)) gone[i] = n; /* (or its memory stays where it is) */
    spin_unlock(&lock, f);
}
long veth_new(const char *kind, const char *name, NetNs *there, const char *other, uint32_t mtu) /* in the network that one is in; the other end in `there`. Its index */
{
    const bool pair = !strcmp(kind, "veth");
    if (mtu && (mtu < 576 || mtu > 1500)) return -EINVAL;
    Nic *a = veth_card(kind), *b = pair ? veth_card(kind) : nullptr;
    if (!a || (pair && !b)) {
        if (a) veth_free(a);
        return -ENOMEM;
    }
    a->up = !pair, a->peer = b;
    if (b) b->peer = a;
    if (mtu) a->mtu = mtu;
    long r = net_if_put(a, net_now(), *name ? name : pair ? "veth%d" : "dummy%d");
    if (!r && b && (r = net_if_put(b, there, *other ? other : "veth%d"))) return net_if_away(a), r;
    if (r) {
        veth_free(a);
        if (b) veth_free(b);
    }
    return r ? r : a->index;
}
