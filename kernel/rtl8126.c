/* The Realtek RTL8126, a 5 Gb/s Ethernet controller, the wired port of the first machine micros is meant for. Realtek
   publishes no description of it: what is here is what the drivers written for it show the card to need, said in our own
   words, and it has run against microemu's model of the card and not yet against the card. Where the two could differ,
   the choice here is to do what is known to work on the card, in the order it is known to work in, rather than less.

   One transmit ring and one receive ring of 256 descriptors, each 16 bytes: two words of flags and length, and the
   address of a buffer. A descriptor belongs to the card while its top bit is set. Frames are copied into the transmit
   buffers; received ones are handed up where they lie and the buffer goes back to the card when the stack returns.

   The card can do TCP's checksums and cut up data into segments. It is asked to only with offload=on: how it is asked is known from Linux's
   driver, and microemu's model answers as that one expects, but the card has not been asked by this one. */
#include "k.h"

enum {
    MAC0 = 0x00, MAR0 = 0x08, TX_RING = 0x20, INT_CFG0 = 0x34, CMD = 0x37, IMR = 0x38, ISR = 0x3c, TXCFG = 0x40, RXCFG = 0x44, CFG9346 = 0x50,
    CONFIG1 = 0x52, CONFIG3 = 0x54, CONFIG5 = 0x56, INT_CFG1 = 0x7a, TXPOLL = 0x90, OCPDR = 0xb0, GPHY_OCP = 0xb8, MCU = 0xd3, RX_MAX = 0xda,
    CPLUS = 0xe0, INTR_MITIGATE = 0xe2, RX_RING = 0xe4, MISC = 0xf0, MAC0_BKP = 0x19e0, RSS_CTRL = 0x4500, Q_NUM_CTRL = 0x4800, EEE_TXIDLE = 0x6048,
    CMD_STOP = 0x80, CMD_RESET = 0x10, CMD_RX = 0x08, CMD_TX = 0x04,
    RX_OK = 1 << 0, RX_ERR = 1 << 1, TX_OK = 1 << 2, TX_ERR = 1 << 3, LINK_CHG = 1 << 5,
    RXDV_GATE = 1 << 19,
    OWN = 1u << 31, RING_END = 1 << 30, FIRST = 1 << 29, LAST = 1 << 28, RX_BAD = 1 << 21,
    /* and what is left to the card. On the way out: cut up, with where TCP's header is, and mss in the second word; or, all in the second, IP's and
       TCP's checksum, and where that header is. On the way in: what it was, and which checksum was wrong */
    CUT = 1 << 26, CUT_AT = 18, MSS_AT = 18, SUM_IP = 1 << 29, SUM_TCP = 1 << 30, SUM_AT = 18, IS_UDP = 1 << 18, IS_TCP = 1 << 17, SUM_BAD = 7 << 14,
    SUM_IN = 1 << 5, /* in CPLUS */
    MOST = 42 * 1460, /* the card takes 64000 bytes and 64 segments */
    /* the PHY's registers: the standard ones at 0xa400 + 2 * their number, then Realtek's own */
    BMCR = 0xa400, BMSR = 0xa402, PHYSR = 0xa434, ADV_FAST = 0xa5d4,
    NDESC = 256,
    RX_ORDER = 2, RX_SIZE = 16 * 1024 - 1, /* a buffer a descriptor, of four pages: what the card is known to work with */
    TX_SIZE = 2048,
};
typedef struct {
    _Atomic uint32_t opts1;
    uint32_t opts2;
    uint64_t addr;
} Desc;
typedef struct {
    PciDev *pci;
    volatile uint8_t *regs;
    Nic nic;
    Desc *tx, *rx;
    uint8_t *txbuf, *rxbuf[NDESC];
    Spin tx_lock, rx_lock;
    uint32_t tx_head, tx_tail, rx_at; /* tx_head: the next to fill; tx_tail: the oldest the card may still have */
    bool untold; /* frames were handed over and the card has not been told */
    Spin lock; /* the two below */
    WaitQ wait;
    bool link_changed;
    bool poll, lost, stopped;
    uint16_t cplus;
} Rtl;
static Rtl *cards[4];
static int ncards;

static uint8_t r8(Rtl *n, unsigned off) { return n->regs[off]; }
static uint16_t r16(Rtl *n, unsigned off) { return *(volatile uint16_t *)(n->regs + off); }
static uint32_t r32(Rtl *n, unsigned off) { return *(volatile uint32_t *)(n->regs + off); }
static void w8(Rtl *n, unsigned off, uint8_t v) { n->regs[off] = v; }
static void w16(Rtl *n, unsigned off, uint16_t v) { *(volatile uint16_t *)(n->regs + off) = v; }
static void w32(Rtl *n, unsigned off, uint32_t v) { *(volatile uint32_t *)(n->regs + off) = v; }

/* Two more sets of 16-bit registers, the MAC's own and the PHY's, each behind one register that takes the number and
   gives or takes the value. The PHY's says when it is done. */
static uint16_t ocp_r(Rtl *n, uint32_t reg)
{
    w32(n, OCPDR, reg << 15);
    return (uint16_t)r32(n, OCPDR);
}
static void ocp_w(Rtl *n, uint32_t reg, uint16_t v) { w32(n, OCPDR, 0x80000000 | reg << 15 | v); }
static void ocp_mod(Rtl *n, uint32_t reg, uint16_t clear, uint16_t set) { ocp_w(n, reg, (uint16_t)((ocp_r(n, reg) & ~clear) | set)); }
static int phy_r(Rtl *n, uint32_t reg)
{
    w32(n, GPHY_OCP, reg << 15);
    for (int i = 0; i < 10; i++) {
        udelay(25);
        if (r32(n, GPHY_OCP) >> 31) return (int)(r32(n, GPHY_OCP) & 0xffff);
    }
    return -1;
}
static void phy_w(Rtl *n, uint32_t reg, uint16_t v)
{
    w32(n, GPHY_OCP, 0x80000000 | reg << 15 | v);
    for (int i = 0; i < 10 && r32(n, GPHY_OCP) >> 31; i++) udelay(25);
}
static bool wait_for(Rtl *n, unsigned reg, int size, uint32_t mask, uint32_t want, unsigned us, int tries)
{
    for (int i = 0; i < tries; i++) {
        if (((size == 1 ? r8(n, reg) : r16(n, reg)) & mask) == want) return true;
        udelay(us);
    }
    return false;
}
static void rx_gate(Rtl *n, bool closed) /* closed: nothing gets from the wire to the receiver, and what was under way is let out */
{
    if (!closed) {
        w32(n, MISC, r32(n, MISC) & ~(uint32_t)RXDV_GATE);
        return;
    }
    w32(n, MISC, r32(n, MISC) | RXDV_GATE);
    udelay(2000);
    w8(n, CMD, r8(n, CMD) | CMD_STOP);
    wait_for(n, MCU, 1, 0x30, 0x30, 100, 42);             /* both FIFOs empty */
    wait_for(n, INTR_MITIGATE, 2, 0x103, 0x103, 100, 42); /* ... and the rest of the path */
}
static void reset(Rtl *n)
{
    w8(n, CMD, CMD_RESET);
    if (!wait_for(n, CMD, 1, CMD_RESET, 0, 100, 100)) kprintf("%s: the reset did not end\n", n->nic.name);
}

/* The card away from whoever had it, firmware's network boot or its own management processor, and reset. */
static void take(Rtl *n)
{
    w32(n, RXCFG, 8u << 27 | 7 << 8 | 1 << 11);
    w32(n, IMR, 0), w32(n, ISR, ~0u);
    rx_gate(n, true);
    w8(n, CMD, r8(n, CMD) & ~(CMD_TX | CMD_RX));
    udelay(1000);
    w8(n, MCU, r8(n, MCU) & ~0x80); /* no longer the management processor's */
    ocp_mod(n, 0xe8de, 1 << 14, 0);
    wait_for(n, MCU, 1, 2, 2, 100, 42);
    ocp_w(n, 0xc0aa, 0x07d0), ocp_w(n, 0xc0a6, 0x0150), ocp_w(n, 0xc01e, 0x5555);
    wait_for(n, MCU, 1, 2, 2, 100, 42);
    reset(n);
}
/* From reset to running: a long list of settings that mean something to Realtek, then ours. */
static void start(Rtl *n)
{
    PciDev *d = n->pci;
    w8(n, CFG9346, 0xc0); /* the configuration registers can be written */
    ocp_mod(n, 0xe092, 0x00ff, 0); /* no link power saving, which is where this family's reputation for hanging comes from */
    w8(n, INT_CFG0, r8(n, INT_CFG0) & ~8);
    w8(n, CONFIG5, r8(n, CONFIG5) & ~1);
    w16(n, CPLUS, n->cplus);
    w16(n, EEE_TXIDLE, 1500 + 14 + 0x20);
    w8(n, INT_CFG0, 0);
    for (unsigned i = 0xa00; i < 0xa80; i += 4) w32(n, i, 0); /* an interrupt for every event, none held back to be batched */
    w16(n, INT_CFG1, 0);
    ocp_mod(n, 0xea84, 0, 3);
    d->cfg[0x890] &= ~1;
    d->cfg[0x70f] = 0x27;
    w8(n, CONFIG3, r8(n, CONFIG3) & ~2);
    w16(n, 0x382, 0x221b);
    w32(n, RSS_CTRL, 0), w16(n, Q_NUM_CTRL, 0); /* one receive queue */
    ocp_mod(n, 0xd40a, 0x0010, 0);
    w8(n, CONFIG1, r8(n, CONFIG1) & ~0x10);
    ocp_w(n, 0xc140, 0xffff), ocp_w(n, 0xc142, 0xffff);
    ocp_mod(n, 0xd3e2, 0x0fff, 0x03a9), ocp_mod(n, 0xd3e4, 0x00ff, 0), ocp_mod(n, 0xe860, 0, 0x0080);
    ocp_mod(n, 0xeb58, 0x0001, 0); /* descriptors of the form above, not the newer one */
    w8(n, 0xd8, r8(n, 0xd8) & ~2);
    ocp_mod(n, 0xe614, 0x0700, 0x0400), ocp_mod(n, 0xe63e, 0x0c30, 0x0020);
    ocp_mod(n, 0xc0b4, 0, 0x000c), ocp_mod(n, 0xeb6a, 0x00ff, 0x0033), ocp_mod(n, 0xeb50, 0x03e0, 0x0040);
    ocp_mod(n, 0xe056, 0x00f0, 0), ocp_mod(n, 0xe040, 0x1000, 0);
    ocp_mod(n, 0xea1c, 0x0003, 0x0001), ocp_mod(n, 0xea1c, 0x0300, 0);
    ocp_mod(n, 0xe0c0, 0x4f0f, 0x4403), ocp_mod(n, 0xe052, 0x0080, 0x0068), ocp_mod(n, 0xd430, 0x0fff, 0x047f);
    ocp_mod(n, 0xea1c, 0x0004, 0);
    ocp_mod(n, 0xeb54, 0, 1);
    udelay(1);
    ocp_mod(n, 0xeb54, 1, 0);
    w16(n, 0x1880, r16(n, 0x1880) & ~0x30);
    ocp_w(n, 0xe098, 0xc302);
    for (int i = 0; i < 10 && (ocp_r(n, 0xe00e) & 1 << 13); i++) udelay(1000);
    rx_gate(n, false);
    ocp_mod(n, 0xc0ac, 0, 0x1f80);
    w16(n, RX_MAX, RX_SIZE + 1);
    w32(n, TX_RING + 4, (uint32_t)(V2P(n->tx) >> 32)), w32(n, TX_RING, (uint32_t)V2P(n->tx));
    w32(n, RX_RING + 4, (uint32_t)(V2P(n->rx) >> 32)), w32(n, RX_RING, (uint32_t)V2P(n->rx));
    w32(n, RSS_CTRL, 0);
    w8(n, CFG9346, 0);
    w8(n, CMD, CMD_TX | CMD_RX);
    w32(n, RXCFG, 8u << 27 | 7 << 8 | 1 << 11);
    w32(n, TXCFG, 7 << 8 | 3 << 24);
    w32(n, MAR0, ~0u), w32(n, MAR0 + 4, ~0u);
    w32(n, RXCFG, (r32(n, RXCFG) & ~(0x3fu | 3 << 22)) | 2 | 4 | 8); /* frames to this address, to groups (all of them: MAR0) and to everybody; no error frames, VLAN tags left in */
    w32(n, IMR, n->poll ? 0 : RX_OK | RX_ERR | TX_OK | TX_ERR | LINK_CHG);
}

static void tx_done(Rtl *n) /* tx_lock held: the descriptors the card has finished with are free again */
{
    while (n->tx_tail != n->tx_head && !(atomic_load(&n->tx[n->tx_tail].opts1) & OWN)) n->tx_tail = (n->tx_tail + 1) % NDESC;
}
static int rtl_send(Nic *nic, const Piece *p, int np, const Rest *rest, bool more)
{
    Rtl *n = nic->dev;
    if (n->stopped) return -1;
    uint64_t f = irq_save();
    if (atomic_load(&panicking)) { /* (whoever holds the lock may never run again) */
        if (!spin_try(&n->tx_lock)) {
            irq_restore(f);
            return -1;
        }
    } else
        spin_acquire(&n->tx_lock);
    tx_done(n);
    size_t len = 0;
    for (int k = 0; k < np; k++) len += p[k].n;
    uint32_t first = n->tx_head, free = (n->tx_tail + NDESC - 1 - first) % NDESC, one = 0, two = 0, one0 = 0;
    int r = -1;
    if (rest && rest->mss) one = CUT | (uint32_t)rest->at << CUT_AT, two = (uint32_t)rest->mss << MSS_AT;
    else if (rest) two = SUM_IP | SUM_TCP | (uint32_t)rest->at << SUM_AT;
    if (len <= (rest && rest->mss ? MOST + 114u : 1514) && (len + TX_SIZE - 1) / TX_SIZE <= free) {
        size_t all = MAX(len, 60), done = 0; /* the least a frame may be, less its check sequence */
        size_t at = 0; /* in the piece that is being copied */
        while (done < all) {
            uint32_t i = n->tx_head;
            uint8_t *b = n->txbuf + (size_t)i * TX_SIZE;
            size_t part = MIN(all - done, TX_SIZE), used = 0;
            while (used < part && np) {
                size_t k = MIN(p->n - at, part - used);
                memcpy(b + used, (const uint8_t *)p->p + at, k);
                used += k, at += k;
                if (at == p->n) p++, np--, at = 0;
            }
            memset(b + used, 0, part - used);
            done += part;
            n->tx[i].addr = V2P(b), n->tx[i].opts2 = two;
            uint32_t word = one | (i == first ? FIRST : 0) | (done == all ? LAST : 0) | (i == NDESC - 1 ? RING_END : 0) | (uint32_t)part;
            if (i == first) one0 = word;
            else atomic_store(&n->tx[i].opts1, OWN | word);
            n->tx_head = (i + 1) % NDESC;
        }
        atomic_store(&n->tx[first].opts1, OWN | one0); /* last: with it the card may start */
        n->untold = true, net_went(nic, len, rest);
        r = 0;
    }
    if (n->untold && (!more || r)) n->untold = false, w16(n, TXPOLL, 1);
    spin_unlock(&n->tx_lock, f);
    return r;
}
static void rtl_push(Nic *nic)
{
    Rtl *n = nic->dev;
    uint64_t f = spin_lock(&n->tx_lock);
    if (n->untold && !n->stopped) n->untold = false, w16(n, TXPOLL, 1);
    spin_unlock(&n->tx_lock, f);
}
static int rx_poll(Rtl *n) /* every frame that has arrived, up to the stack; how many there were */
{
    int got = 0;
    uint64_t f = spin_lock(&n->rx_lock);
    for (;; got++) {
        Desc *d = &n->rx[n->rx_at];
        uint32_t s = atomic_load(&d->opts1), len = s & 0x3fff;
        if (s & OWN) break;
        bool good = n->nic.sums && ((s & (IS_TCP | IS_UDP | SUM_BAD)) == IS_TCP || (s & (IS_TCP | IS_UDP | SUM_BAD)) == IS_UDP);
        if (!(s & RX_BAD) && (s & (FIRST | LAST)) == (FIRST | LAST) && len >= 18) net_rx(&n->nic, n->rxbuf[n->rx_at], len - 4, good); /* less the check sequence */
        d->opts2 = 0;
        atomic_store(&d->opts1, OWN | (s & RING_END) | RX_SIZE);
        n->rx_at = (n->rx_at + 1) % NDESC;
    }
    if (got) net_rx_end();
    spin_unlock(&n->rx_lock, f);
    return got;
}
static void rtl_irq(Frame *, void *arg)
{
    Rtl *n = arg;
    uint32_t s = r32(n, ISR);
    if (!s || s == ~0u) return;
    w32(n, ISR, s);
    if (s & LINK_CHG) {
        spin_acquire(&n->lock);
        n->link_changed = true;
        wq_wake(&n->wait, 1);
        spin_release(&n->lock);
    }
    if (s & (RX_OK | RX_ERR)) rx_poll(n);
}

static void link_look(Rtl *n)
{
    static const uint16_t speeds[][2] = {{0x0000, 10}, {0x0010, 100}, {0x0020, 1000}, {0x0210, 2500}, {0x0220, 5000}};
    phy_r(n, BMSR); /* (it remembers a link that went down until it has been read once) */
    int st = phy_r(n, BMSR), sr = phy_r(n, PHYSR);
    bool up = st >= 0 && (st & 4);
    uint32_t mbps = 0;
    for (unsigned i = 0; up && sr >= 0 && i < countof(speeds); i++)
        if ((sr & 0x0630) == speeds[i][0]) mbps = speeds[i][1];
    if (up == n->nic.up && mbps == n->nic.mbps) return;
    n->nic.up = up, n->nic.mbps = mbps;
    if (up)
        kprintf("%s: link up, %u Mb/s%s\n", n->nic.name, mbps, sr >= 0 && !(sr & 8) ? " half duplex" : "");
    else
        kprintf("%s: link down\n", n->nic.name);
    net_link(&n->nic);
}
/* The card's thread: the link, looked at when the card says it changed and once a second besides; and the receive ring,
   looked at ten times a second for an interrupt that should have come and did not, so that a lost one costs time and
   not the network. */
static void rtl_thread(void *arg)
{
    Rtl *n = arg;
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
        uint32_t at = n->rx_at;
        if (atomic_load(&n->rx[at].opts1) & OWN) continue;
        thread_sleep(2000000); /* an interrupt on its way has arrived by then */
        if (n->rx_at != at || !rx_poll(n) || n->lost) continue;
        n->lost = true, period = 10000000;
        kprintf("%s: frames were waiting and no interrupt said so; looking 100 times a second from now on\n", n->nic.name);
    }
}
static void rtl_stop(Nic *nic) /* the power is about to go, or the machine to start again: nothing more into memory */
{
    Rtl *n = nic->dev;
    n->stopped = true;
    w32(n, IMR, 0), w32(n, ISR, ~0u);
    w32(n, RXCFG, r32(n, RXCFG) & ~0x3fu);
    rx_gate(n, true);
    udelay(2000);
    reset(n);
}

static bool attach(PciDev *d)
{
    Rtl *n = kzalloc(sizeof *n);
    PciBar *b = nullptr;
    for (int i = 0; i < 6 && !b; i++)
        if (d->bar[i].size && !d->bar[i].io) b = &d->bar[i]; /* (the first is of I/O ports, an older way to the same registers) */
    if (!n || !b || b->size < 0x8000) return false;
    n->pci = d;
    ksnprintf(n->nic.name, sizeof n->nic.name, "net%d", ncards);
    pci_enable(d);
    n->regs = vm_map_mmio(b->base, b->size, PTE_UC);
    uint32_t xid = r32(n, TXCFG) >> 20 & 0xfcf;
    if ((xid & 0x7cf) != 0x649 && (xid & 0x7cf) != 0x64a) {
        kprintf("%s: %04x:%04x is no RTL8126 this driver knows (it calls itself %03x); left alone\n", n->nic.name, d->vendor, d->device, xid);
        return false;
    }
    n->cplus = r16(n, CPLUS) & (1 << 13 | 1 << 6 | 1 << 5 | 3);
    const char *offload = cmdline_get("offload");
    if (offload && !strcmp(offload, "on")) n->cplus |= SUM_IN, n->nic.sums = true, n->nic.most = MOST;
    take(n);
    uint8_t *mac = n->nic.mac;
    for (unsigned i = 0; i < 6; i++) mac[i] = r8(n, MAC0_BKP + i); /* the one it was made with */
    if ((mac[0] & 1) || !(mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]))
        for (unsigned i = 0; i < 6; i++) mac[i] = r8(n, MAC0 + i); /* else the one firmware gave it */
    if ((mac[0] & 1) || !(mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5])) { /* else one of our own making */
        uint64_t r = rand64();
        memcpy(mac, &r, 6), mac[0] = (uint8_t)((mac[0] & ~1) | 2);
    }
    w8(n, CFG9346, 0xc0);
    w32(n, MAC0 + 4, mac[4] | (uint32_t)mac[5] << 8);
    w32(n, MAC0, mac[0] | (uint32_t)mac[1] << 8 | (uint32_t)mac[2] << 16 | (uint32_t)mac[3] << 24);
    w8(n, CFG9346, 0);

    uint64_t rings = page_zalloc(1), txbuf = page_alloc(7); /* 2 * 256 * 16 bytes; 256 * 2 KiB */
    if (!rings || !txbuf) return false;
    n->tx = P2V(rings), n->rx = P2V(rings + PAGE), n->txbuf = P2V(txbuf);
    for (unsigned i = 0; i < NDESC; i++) {
        uint64_t pa = page_alloc(RX_ORDER);
        if (!pa) return false;
        n->rxbuf[i] = P2V(pa);
        n->rx[i].addr = pa;
        atomic_store(&n->rx[i].opts1, OWN | (i == NDESC - 1 ? RING_END : 0) | RX_SIZE);
    }
    atomic_store(&n->tx[NDESC - 1].opts1, RING_END);

    int vec = pci_msix_enable(d) > 0 ? irq_alloc(rtl_irq, n) : -1;
    if (vec >= 0)
        pci_msix_set(d, 0, vec, this_cpu()->apic_id);
    else
        n->poll = true;
    /* The PHY: awake, offering every speed it has, and negotiating. */
    int adv = phy_r(n, ADV_FAST), ctl = phy_r(n, BMCR);
    if (adv >= 0) phy_w(n, ADV_FAST, (uint16_t)(adv | 1 << 7 | 1 << 8)); /* 2.5 and 5 Gb/s */
    phy_w(n, BMCR, (uint16_t)(((ctl < 0 ? 0 : ctl) & ~(0x8000 | 0x0800 | 0x0400)) | 0x1000 | 0x0200));
    start(n);
    n->nic.send = rtl_send, n->nic.push = rtl_push, n->nic.stop = rtl_stop, n->nic.dev = n;
    kprintf("%s: RTL8126 (%03x) at %02x:%02x.%u, %02x:%02x:%02x:%02x:%02x:%02x%s\n", n->nic.name, xid, d->bus, d->dev, d->fn, mac[0], mac[1], mac[2],
            mac[3], mac[4], mac[5], n->poll ? ", no MSI-X: looked at 1000 times a second" : "");
    if (n->nic.sums) kprintf("%s: checksums and segments are left to the card (offload=on)\n", n->nic.name);
    cards[ncards++] = n;
    n->nic.pci = d, n->nic.driver = d->driver = "r8169";
    net_attach(&n->nic);
    thread_spawn(rtl_thread, n, n->nic.name, -1);
    return true;
}
void rtl8126_init(void)
{
    for (PciDev *d = nullptr; (d = pci_find_class(2, 0, -1, d)) && ncards < (int)countof(cards);)
        if (d->vendor == 0x10ec && d->device == 0x8126) attach(d);
}
