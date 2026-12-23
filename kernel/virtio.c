/* The network card of a virtual machine: virtio-net, as QEMU, KVM's other programs and many hosters have it. It is made to be driven, not to
   resemble something, and is described in the open (OASIS, "Virtual I/O Device"). This is its form of version 1 and later, over PCI; the one
   before that, with I/O ports, is not driven.

   The device's PCI capabilities say where in its memory its registers are: those that every virtio device has, a word a queue to tell it that
   there is something new, and what only a network card has. A queue is three arrays in our memory: descriptors, each naming a buffer; the
   numbers of those we hand to the device; the numbers of those it has done with. The last two count up for ever, and wrap.

   One queue in, one out, up to 256 buffers of 2 KiB each. What was sent is taken back when the next is sent, so nothing has to
   interrupt us for that. The device writes to our memory: what it says there is checked before it is used.

   A frame has twelve bytes before it (Head) that say what work on it is left to the other side: checksums, and the cutting into segments.
   Where the device can do that, which it says it can if whatever is behind it can, we leave it to it, and take it upon us in turn, for what comes
   from it: then data between us and the host's own programs is never cut up, and nobody adds it up. Such frames, of up to 64 KiB, take several buffers.
   On their way in these follow each other in memory, as long as the device uses them in the order we handed them over, for that is the order they
   go back in; only where the last one is followed by the first, and if a device does it otherwise, is the frame put together elsewhere. */
#include "k.h"

enum {
    CAP_COMMON = 1, CAP_NOTIFY = 2, CAP_DEVICE = 4,
    /* the registers every virtio device has */
    FEATURES_SEL = 0x00, FEATURES = 0x04, ACCEPT_SEL = 0x08, ACCEPT = 0x0c, CONFIG_VEC = 0x10, STATUS = 0x14, Q_SEL = 0x16, Q_SIZE = 0x18,
    Q_VEC = 0x1a, Q_ON = 0x1c, Q_BELL = 0x1e, Q_DESC = 0x20, Q_AVAIL = 0x28, Q_USED = 0x30, COMMON_SIZE = 0x38,
    SEEN = 1, DRIVER = 2, READY = 4, AGREED = 8, BROKEN = 0x40, FAILED = 0x80,
    /* a network card's own */
    NET_MAC = 0, NET_LINK = 6, NET_MTU = 10, NET_SPEED = 12,
    F_SUM = 0, F_SUM_IN = 1, F_CUT_IN = 7, F_CUT6_IN = 8, F_CUT = 11, F_CUT6 = 12, F_MERGE = 15, /* checksums and cutting, by the device and, "in", by us; a frame in several buffers */
    F_MTU = 3, F_MAC = 5, F_LINK = 16, F_VERSION_1 = 32, F_IOMMU = 33, F_ORDER = 36, F_SPEED = 63,
    TO_SUM = 1, SUM_SEEN = 2, CUT_TCP4 = 1, CUT_TCP6 = 4, /* a Head's flags, and its `cut` */
    LONGER = 1, TO_WRITE = 2,        /* a descriptor: the frame goes on in the one that `next` says; the device writes there */
    QUIET = 1,                       /* in what we hand over: no interrupts, please; in what comes back: no need to tell me */
    NBUF = 256, SIZE = 2048, HEAD = 12, NONE = 0xffff,
    MOST = 44 * 1460, WHOLE = 1 << 16, PARTS = (HEAD + WHOLE + SIZE - 1) / SIZE, /* data in a frame, a frame, and how many buffers it can take */
};
typedef struct {
    uint8_t flags, cut;
    uint16_t head, mss, at, sum, parts; /* as in Rest; parts: on the way in, how many buffers the frame is in */
} Head;
static_assert(sizeof(Head) == HEAD);
typedef struct {
    uint64_t addr;
    uint32_t len;
    uint16_t flags, next;
} Desc;
typedef struct {
    uint16_t flags;
    _Atomic uint16_t at;
    uint16_t id[];
} Avail;
typedef struct {
    volatile uint16_t flags;
    _Atomic uint16_t at;
    struct {
        uint32_t id, len;
    } done[];
} Used;
typedef struct {
    Spin lock;
    uint16_t no, size, given, taken; /* size: a power of two; given: how many we ever handed over, taken: how many we have had back */
    Desc *desc;
    Avail *avail;
    Used *used;
    bool untold;  /* some were handed over and tell() has not followed */
    uint8_t *buf; /* SIZE for each descriptor */
    volatile uint16_t *bell;
} Queue;
typedef struct {
    PciDev *pci;
    volatile uint8_t *regs, *net;
    uint32_t net_len;
    uint64_t features;
    Nic nic;
    Queue in, out;
    uint16_t free[NBUF], nfree; /* the buffers to send from that the device does not have */
    Spin lock;                  /* the two below */
    WaitQ wait;
    bool link_changed;
    bool poll, lost, stopped, broken;
    uint8_t *whole; /* a frame put together, HEAD and all */
} Virtio;

static uint8_t r8(Virtio *n, unsigned off) { return n->regs[off]; }
static uint16_t r16(Virtio *n, unsigned off) { return *(volatile uint16_t *)(n->regs + off); }
static uint32_t r32(Virtio *n, unsigned off) { return *(volatile uint32_t *)(n->regs + off); }
static void w8(Virtio *n, unsigned off, uint8_t v) { n->regs[off] = v; }
static void w16(Virtio *n, unsigned off, uint16_t v) { *(volatile uint16_t *)(n->regs + off) = v; }
static void w32(Virtio *n, unsigned off, uint32_t v) { *(volatile uint32_t *)(n->regs + off) = v; }
static void w64(Virtio *n, unsigned off, uint64_t v) { w32(n, off, (uint32_t)v), w32(n, off + 4, (uint32_t)(v >> 32)); }
#define BIT(f) (1ull << (f))
static bool has(Virtio *n, unsigned feature) { return n->features >> feature & 1; }

static bool reset(Virtio *n) /* it has done when it says so; from then on it leaves our memory alone */
{
    w8(n, STATUS, 0);
    for (int i = 0; i < 1000; i++) {
        if (!r8(n, STATUS)) return true;
        udelay(100);
    }
    kprintf("%s: the reset did not end\n", n->nic.name);
    return false;
}

static void hand(Queue *q, uint16_t id) /* q->lock held: this buffer is the device's; tell() has to follow */
{
    q->avail->id[q->given++ & (q->size - 1)] = id;
    atomic_store(&q->avail->at, q->given); /* (all before it is there for the device to see, and it is out before tell() looks) */
}
static void tell(Queue *q)
{
    if (!(q->used->flags & QUIET)) *q->bell = q->no;
    q->untold = false;
}
/* The next buffer that the device has done with, and how much it says it wrote there; NONE: there is none yet. */
static uint16_t back(Queue *q, uint32_t *len)
{
    while (q->taken != atomic_load(&q->used->at)) {
        uint32_t i = q->taken++ & (q->size - 1u), id = q->used->done[i].id;
        *len = q->used->done[i].len;
        if (id < q->size) return (uint16_t)id;
    }
    return NONE;
}

static int virtio_send(Nic *nic, const Piece *p, int np, const Rest *rest, bool more)
{
    Virtio *n = nic->dev;
    Queue *q = &n->out;
    if (n->stopped) return -1;
    uint64_t f = irq_save();
    if (atomic_load(&panicking)) { /* (whoever holds the lock may never run again) */
        if (!spin_try(&q->lock)) {
            irq_restore(f);
            return -1;
        }
    } else
        spin_acquire(&q->lock);
    uint32_t wrote;
    for (uint16_t id; n->nfree < q->size && (id = back(q, &wrote)) != NONE;)
        for (bool longer = true; longer && n->nfree < q->size; id = q->desc[id].next & (q->size - 1)) n->free[n->nfree++] = id, longer = q->desc[id].flags & LONGER;
    size_t len = 0;
    for (int i = 0; i < np; i++) len += p[i].n;
    int r = -1;
    if (len <= (rest && rest->mss ? WHOLE : 1514) && (HEAD + len + SIZE - 1) / SIZE <= n->nfree) {
        uint16_t first = n->free[--n->nfree], id = first;
        uint8_t *b = q->buf + (size_t)id * SIZE;
        Head h = rest ? (Head){TO_SUM, !rest->mss ? 0 : rest->at == 54 ? CUT_TCP6 : CUT_TCP4 /* (a longer head before it) */, rest->head, rest->mss, rest->at, rest->sum, 0} : (Head){};
        memcpy(b, &h, HEAD);
        size_t used = HEAD;
        for (int i = 0; i < np; i++)
            for (size_t done = 0, k; done < p[i].n; done += k, used += k) {
                if (used == SIZE) {
                    uint16_t next = n->free[--n->nfree];
                    q->desc[id].len = SIZE, q->desc[id].flags = LONGER, q->desc[id].next = next;
                    id = next, b = q->buf + (size_t)id * SIZE, used = 0;
                }
                k = MIN(p[i].n - done, SIZE - used);
                memcpy(b + used, (const uint8_t *)p[i].p + done, k);
            }
        if (len < 60) memset(b + used, 0, 60 - len), used += 60 - len; /* the least a frame may be, less its check sequence */
        q->desc[id].len = (uint32_t)used, q->desc[id].flags = 0;
        hand(q, first), q->untold = true, net_went(nic, len, rest);
        r = 0;
    }
    if (q->untold && (!more || r || !n->nfree)) tell(q);
    spin_unlock(&q->lock, f);
    return r;
}
static void virtio_push(Nic *nic)
{
    Queue *q = &((Virtio *)nic->dev)->out;
    uint64_t f = spin_lock(&q->lock);
    if (q->untold) tell(q);
    spin_unlock(&q->lock, f);
}
static int rx_poll(Virtio *n) /* every frame that has arrived, up to the stack; how many there were */
{
    Queue *q = &n->in;
    int got = 0;
    uint32_t len;
    uint64_t f = spin_lock(&q->lock);
    for (uint16_t id; !n->stopped && (id = back(q, &len)) != NONE; got++) {
        const uint8_t *b = q->buf + (size_t)id * SIZE;
        Head h;
        memcpy(&h, b, HEAD);
        unsigned parts = has(n, F_MERGE) ? h.parts : 1;
        bool ok = len > HEAD && len <= SIZE && parts && parts <= PARTS;
        if (ok && parts > 1) {
            uint16_t ids[PARTS] = {id};
            bool straight = true; /* they follow each other, and all but the last are full */
            size_t total = len;
            unsigned k = 1;
            for (; k < parts && (ids[k] = back(q, &len)) != NONE; total += len, k++) {
                straight = straight && ids[k] == ids[k - 1] + 1 && total == k * SIZE;
                if (len > SIZE) ok = false, len = 0;
                if (ok && !straight) {
                    if (b != n->whole) memcpy(n->whole, b, total), b = n->whole;
                    memcpy(n->whole + total, q->buf + (size_t)ids[k] * SIZE, len);
                }
            }
            if (ok && k == parts) net_rx(&n->nic, b + HEAD, total - HEAD, h.flags & (TO_SUM | SUM_SEEN));
            for (unsigned i = 0; i < k; i++) hand(q, ids[i]);
            continue;
        }
        if (ok) net_rx(&n->nic, b + HEAD, len - HEAD, h.flags & (TO_SUM | SUM_SEEN));
        hand(q, id);
    }
    if (got) net_rx_end(), tell(q);
    spin_unlock(&q->lock, f);
    return got;
}
static void rx_irq(Frame *, void *arg) { rx_poll(arg); }
static void link_irq(Frame *, void *arg)
{
    Virtio *n = arg;
    spin_acquire(&n->lock);
    n->link_changed = true;
    wq_wake(&n->wait, 1);
    spin_release(&n->lock);
}

static void link_look(Virtio *n)
{
    if ((r8(n, STATUS) & BROKEN) && !n->broken) {
        n->broken = true;
        kprintf("%s: the device says that it has stopped working\n", n->nic.name);
    }
    bool up = !n->broken && (!has(n, F_LINK) || (*(volatile uint16_t *)(n->net + NET_LINK) & 1));
    uint32_t mbps = up && has(n, F_SPEED) ? *(volatile uint32_t *)(n->net + NET_SPEED) : 0;
    if (mbps > 0x7fffffff) mbps = 0; /* it does not know */
    if (up == n->nic.up && mbps == n->nic.mbps) return;
    n->nic.up = up, n->nic.mbps = mbps;
    if (mbps) kprintf("%s: link up, %u Mb/s\n", n->nic.name, mbps);
    else kprintf("%s: link %s\n", n->nic.name, up ? "up" : "down");
    net_link(&n->nic);
}
/* The card's thread: the link, looked at when the device says it changed and once a second besides; and what has arrived, looked at ten
   times a second for an interrupt that should have come and did not. */
static void virtio_thread(void *arg)
{
    Virtio *n = arg;
    uint64_t period = n->poll ? 1000000 : 100000000, looked = 0;
    for (bool changed = true;;) {
        if (changed || now_ns() - looked >= 1000000000) link_look(n), looked = now_ns();
        uint64_t f = spin_lock(&n->lock);
        if (!n->link_changed) wq_wait(&n->wait, &n->lock, now_ns() + period, 0);
        changed = n->link_changed, n->link_changed = false;
        spin_unlock(&n->lock, f);
        if (n->stopped) return;
        if (n->poll) {
            rx_poll(n);
            continue;
        }
        uint16_t at = n->in.taken;
        if (at == atomic_load(&n->in.used->at)) continue;
        thread_sleep(2000000); /* an interrupt on its way has arrived by then */
        if (n->in.taken != at || !rx_poll(n) || n->lost) continue;
        n->lost = true, period = 10000000;
        kprintf("%s: frames were waiting and no interrupt said so; looking 100 times a second from now on\n", n->nic.name);
    }
}
/* The device sends when it gets to it, and a reset, or the end of the virtual machine, is the end of what it has not got to. */
static void virtio_drain(Nic *nic)
{
    Virtio *n = nic->dev;
    for (int i = 0; i < 2000 && atomic_load(&n->out.used->at) != n->out.given; i++) udelay(100);
}
static void virtio_stop(Nic *nic) /* the power is about to go, or the machine to start again: nothing more into memory */
{
    Virtio *n = nic->dev;
    n->stopped = true;
    if (n->nic.up) virtio_drain(nic);
    reset(n);
}

/* What a capability of this kind points to, mapped, with its size and, if it is the one with the bells, how far these are apart. Several may be
   of one kind, for a driver to choose the first that it can use. */
static volatile uint8_t *part(PciDev *d, uint8_t kind, uint32_t least, uint32_t *len, uint32_t *apart)
{
    for (unsigned p = pci_r8(d, 0x34) & 0xfc, i = 0; p && i < 48; p = pci_r8(d, p + 1) & 0xfc, i++) {
        if (pci_r8(d, p) != 9 || pci_r8(d, p + 3) != kind || pci_r8(d, p + 4) > 5) continue;
        PciBar *b = &d->bar[pci_r8(d, p + 4)];
        uint32_t off = pci_r32(d, p + 8);
        *len = pci_r32(d, p + 12);
        if (b->io || !b->base || *len < least || (uint64_t)off + *len > b->size) continue;
        if (apart) *apart = pci_r32(d, p + 16);
        return vm_map_mmio(b->base + off, *len, PTE_UC);
    }
    return nullptr;
}
static bool queue(Virtio *n, Queue *q, uint16_t no, volatile uint8_t *bells, uint32_t bells_len, uint32_t apart, int vec)
{
    w16(n, Q_SEL, no);
    uint32_t size = MIN(r16(n, Q_SIZE), NBUF);
    uint64_t bell = (uint64_t)r16(n, Q_BELL) * apart, pa = page_zalloc(2), buf = page_zalloc(7); /* a page for each of the three; 256 * 2 KiB */
    if (!size || (size & (size - 1)) || bell + 2 > bells_len || !pa || !buf) return false;
    q->no = no, q->size = (uint16_t)size, q->bell = (volatile uint16_t *)(bells + bell);
    q->desc = P2V(pa), q->avail = P2V(pa + PAGE), q->used = P2V(pa + 2 * PAGE), q->buf = P2V(buf);
    for (uint32_t i = 0; i < size; i++) q->desc[i] = (Desc){.addr = buf + i * SIZE, .len = SIZE, .flags = no ? 0 : TO_WRITE};
    w16(n, Q_SIZE, (uint16_t)size);
    w16(n, Q_VEC, (uint16_t)vec);
    w64(n, Q_DESC, pa), w64(n, Q_AVAIL, pa + PAGE), w64(n, Q_USED, pa + 2 * PAGE);
    if (r16(n, Q_VEC) != vec) return false; /* it has no room for the interrupt */
    w16(n, Q_ON, 1);
    return true;
}
static const char *attach(Virtio *n) /* what is wrong with it, or null */
{
    PciDev *d = n->pci;
    uint32_t len, bells_len, apart = 0;
    pci_enable(d);
    n->regs = part(d, CAP_COMMON, COMMON_SIZE, &len, nullptr);
    n->net = part(d, CAP_DEVICE, 8, &n->net_len, nullptr);
    volatile uint8_t *bells = part(d, CAP_NOTIFY, 2, &bells_len, &apart);
    if (!n->regs || !n->net || !bells) return "it is of the kind before version 1, or firmware gave it no memory";
    if (!reset(n)) return "it does not answer";
    w8(n, STATUS, SEEN), w8(n, STATUS, SEEN | DRIVER);
    for (uint32_t i = 0; i < 2; i++) w32(n, FEATURES_SEL, i), n->features |= (uint64_t)r32(n, FEATURES) << 32 * i;
    uint32_t mtu = has(n, F_MTU) && n->net_len >= NET_MTU + 2 ? *(volatile uint16_t *)(n->net + NET_MTU) : 1500;
    const char *offload = cmdline_get("offload");
    if (offload && !strcmp(offload, "off")) n->features &= ~(BIT(F_SUM) | BIT(F_SUM_IN) | BIT(F_CUT) | BIT(F_CUT_IN) | BIT(F_CUT6) | BIT(F_CUT6_IN) | BIT(F_MERGE));
    if (!has(n, F_SUM)) n->features &= ~BIT(F_CUT);
    if (!has(n, F_SUM_IN) || !has(n, F_MERGE)) n->features &= ~BIT(F_CUT_IN);
    if (!has(n, F_CUT)) n->features &= ~BIT(F_CUT6);
    if (!has(n, F_CUT_IN)) n->features &= ~BIT(F_CUT6_IN);
    if (!has(n, F_CUT_IN)) n->features &= ~BIT(F_MERGE); /* (no other frame needs more than one buffer) */
    n->features &= BIT(F_SUM) | BIT(F_SUM_IN) | BIT(F_CUT) | BIT(F_CUT_IN) | BIT(F_CUT6) | BIT(F_CUT6_IN) | BIT(F_MERGE) |
                   BIT(F_MAC) | BIT(F_LINK) | BIT(F_VERSION_1) | BIT(F_IOMMU) | BIT(F_ORDER) | (n->net_len >= NET_SPEED + 4 ? BIT(F_SPEED) : 0);
    if (!has(n, F_VERSION_1)) return "it is of the kind before version 1";
    for (uint32_t i = 0; i < 2; i++) w32(n, ACCEPT_SEL, i), w32(n, ACCEPT, (uint32_t)(n->features >> 32 * i));
    w8(n, STATUS, SEEN | DRIVER | AGREED);
    if (!(r8(n, STATUS) & AGREED)) return "it wants something of its driver that this one cannot do";

    uint8_t *mac = n->nic.mac;
    if (has(n, F_MAC))
        for (unsigned i = 0; i < 6; i++) mac[i] = n->net[NET_MAC + i];
    else { /* one of our own making */
        uint64_t r = rand64();
        memcpy(mac, &r, 6), mac[0] = (uint8_t)((mac[0] & ~1) | 2);
    }
    int nvec = pci_msix_enable(d), vec = nvec > 0 ? irq_alloc(rx_irq, n) : -1, vec2 = vec >= 0 && nvec > 1 ? irq_alloc(link_irq, n) : -1;
    if (vec >= 0) pci_msix_set(d, 0, vec, this_cpu()->apic_id);
    if (vec2 >= 0) pci_msix_set(d, 1, vec2, this_cpu()->apic_id);
    n->poll = vec < 0;
    w16(n, CONFIG_VEC, vec2 >= 0 ? 1 : NONE); /* (if it has no room for that one, the thread's look once a second has to do) */
    if (!queue(n, &n->in, 0, bells, bells_len, apart, n->poll ? NONE : 0) || !queue(n, &n->out, 1, bells, bells_len, apart, NONE)) return "its queues cannot be set up";
    n->out.avail->flags = QUIET;
    uint64_t whole = has(n, F_MERGE) ? page_alloc(5) : 0; /* PARTS buffers fit there */
    static_assert(PARTS * SIZE <= PAGE << 5);
    if (has(n, F_MERGE) && !whole) return "there is no memory for it";
    if (whole) n->whole = P2V(whole);
    n->nic.sums = has(n, F_SUM), n->nic.most = has(n, F_CUT) ? MOST : 0, n->nic.six = has(n, F_CUT6) || !has(n, F_CUT);
    for (; n->nfree < n->out.size; n->nfree++) n->free[n->nfree] = n->nfree;
    w8(n, STATUS, SEEN | DRIVER | AGREED | READY);
    uint64_t f = spin_lock(&n->in.lock);
    for (uint16_t i = 0; i < n->in.size; i++) hand(&n->in, i);
    tell(&n->in);
    spin_unlock(&n->in.lock, f);

    n->nic.send = virtio_send, n->nic.push = virtio_push, n->nic.stop = virtio_stop, n->nic.drain = virtio_drain, n->nic.dev = n;
    kprintf("%s: virtio-net at %02x:%02x.%u, %02x:%02x:%02x:%02x:%02x:%02x, %u buffers in, %u out%s\n", n->nic.name, d->bus, d->dev, d->fn, mac[0],
            mac[1], mac[2], mac[3], mac[4], mac[5], n->in.size, n->out.size, n->poll ? ", no MSI-X: looked at 1000 times a second" : "");
    if (n->nic.sums || has(n, F_SUM_IN))
        kprintf("%s: checksums%s are left to the device%s\n", n->nic.name, n->nic.most ? " and segments" : "", has(n, F_CUT_IN) ? ", and it leaves them to us" : "");
    if (mtu < 1500) kprintf("%s: datagrams of more than %u bytes do not get through there, it says, and we may send some\n", n->nic.name, mtu);
    n->nic.pci = d, n->nic.driver = "virtio_net", d->driver = "virtio-pci";
    net_attach(&n->nic);
    thread_spawn(virtio_thread, n, n->nic.name, -1);
    return nullptr;
}
void virtio_init(void)
{
    for (PciDev *d = pci_devs; d; d = d->next) {
        if (d->left || d->vendor != 0x1af4 || (d->device != 0x1041 && !(d->device == 0x1000 && d->class == 2))) continue; /* the second: both kinds in one */
        Virtio *n = kzalloc(sizeof *n);
        if (!n) return;
        n->pci = d;
        ksnprintf(n->nic.name, sizeof n->nic.name, "net%d", net_ncards);
        const char *bad = attach(n);
        if (!bad) continue;
        if (n->regs) reset(n), w8(n, STATUS, FAILED);
        kprintf("%s: a virtio-net at %02x:%02x.%u, not driven: %s\n", n->nic.name, d->bus, d->dev, d->fn, bad);
    }
}
