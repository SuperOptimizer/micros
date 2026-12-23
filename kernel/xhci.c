/* xHCI, the USB controller of every machine of the last ten years, by Intel's public description of it (revision 1.2). It is told what to do by entries in rings
   (commands; for each endpoint of each device what is to be transferred) and says what came of it in another, with an interrupt. An entry is 16 bytes and
   whose it is, the reader's or not yet, is one bit that means the opposite each time round. What the controller knows of a device is in memory, in
   "contexts" of 32 or 64 bytes that only it writes; it is told of changes in a copy. Isochronous transfers, streams and saving power are left out. */
#include "usb.h"

enum {
    USBCMD = 0, USBSTS = 4, PAGESIZE = 8, CRCR = 0x18, DCBAAP = 0x30, CONFIG = 0x38, PORTSC = 0x400,
    RUN = 1, RESET = 2, INTE = 4, HALTED = 1, HOST_ERROR = 4, EVENT = 8, NOT_READY = 0x800, CONTROLLER_ERROR = 0x1000,
    IMAN = 0x20, IMOD = 0x24, ERSTSZ = 0x28, ERSTBA = 0x30, ERDP = 0x38,
    NTRB = PAGE / 16, KIND = 10 /* where in an entry's last word it says what it is */,
    NORMAL = 1, SETUP = 2, DATA = 3, STATUS = 4, LINK = 6, ENABLE_SLOT = 9, DISABLE_SLOT, ADDRESS, CONFIGURE, EVALUATE, RESET_EP, STOP_EP, SET_DEQUEUE,
    TRANSFER = 32, COMMAND = 33, PORT = 34,
    CYCLE = 1, TOGGLE = 2, TELL_SHORT = 4, TELL = 32, INLINE = 64, INWARD = 1 << 16,
};
static uint32_t r32(volatile uint8_t *b, unsigned off) { return *(volatile uint32_t *)(b + off); }
static void w32(volatile uint8_t *b, unsigned off, uint32_t v) { *(volatile uint32_t *)(b + off) = v; }
static void w64(volatile uint8_t *b, unsigned off, uint64_t v) { w32(b, off, (uint32_t)v), w32(b, off + 4, (uint32_t)(v >> 32)); }

static bool ring_new(Ring *r)
{
    uint64_t pa = page_zalloc(0);
    *r = (Ring){pa ? P2V(pa) : nullptr, 0, CYCLE};
    return pa;
}
static void ring_free(Ring *r)
{
    if (r->t) page_free(V2P(r->t), 0);
    r->t = nullptr;
}
static uint64_t push(Ring *r, uint64_t param, uint32_t status, uint32_t control) /* the entry's address */
{
    Trb *t = &r->t[r->at];
    t->param = param, t->status = status;
    atomic_store_explicit(&t->control, control | r->cycle, memory_order_release);
    if (++r->at == NTRB - 1) { /* back to the beginning */
        r->t[r->at].param = V2P(r->t), r->t[r->at].status = 0;
        atomic_store_explicit(&r->t[r->at].control, (uint32_t)LINK << KIND | TOGGLE | r->cycle, memory_order_release);
        r->at = 0, r->cycle ^= CYCLE;
    }
    return V2P(t);
}

/* ---- what it says ---- */

static void ring_bell(Hc *hc, int slot, int id)
{
    atomic_thread_fence(memory_order_seq_cst);
    hc->bell[slot] = (uint32_t)id;
}
void usb_listen(Pipe *p)
{
    push(&p->ring, V2P(p->buf), (uint32_t)p->size, (uint32_t)NORMAL << KIND | TELL | TELL_SHORT);
    ring_bell(p->dev->hc, p->dev->slot, p->id);
}
static void transferred(Hc *hc, const Trb *e, uint32_t control)
{
    uint32_t slot = control >> 24, id = control >> 16 & 31, code = e->status >> 24, left = e->status & 0xffffff;
    Usb *u = slot <= USB_SLOTS ? hc->slots[slot] : nullptr;
    if (!u) return;
    if (id == 1) {
        if (e->param == u->last || (code != DONE && code != SHORT)) u->ended = true, u->code = (int)code, wq_wake(&hc->wait, ALL);
        else u->left = left;
        return;
    }
    for (int i = 0; i < u->npipes; i++) {
        Pipe *p = u->pipe[i];
        if (p->id != (int)id) continue;
        if (code == DONE || code == SHORT) p->errors = 0, p->said(p, (uint32_t)p->size - MIN(left, (uint32_t)p->size)), usb_listen(p);
        else p->halted = hc->work = true, wq_wake(&hc->wait, ALL);
    }
}
static void events(Hc *hc) /* lock held */
{
    Ring *r = &hc->events;
    bool any = false;
    for (;;) {
        Trb *e = &r->t[r->at];
        uint32_t c = atomic_load_explicit(&e->control, memory_order_acquire), kind = c >> KIND & 63;
        if ((c & CYCLE) != r->cycle) break;
        if (kind == TRANSFER) transferred(hc, e, c);
        if (kind == COMMAND && e->param == hc->command) hc->ended = true, hc->code = (int)(e->status >> 24), hc->slot = (int)(c >> 24), wq_wake(&hc->wait, ALL);
        if (kind == PORT) hc->work = true, wq_wake(&hc->wait, ALL);
        if (++r->at == NTRB) r->at = 0, r->cycle ^= CYCLE;
        any = true;
    }
    if (any) w64(hc->run, ERDP, V2P(&r->t[r->at]) | 8 /* and it may interrupt again */);
}
static void irq(Frame *, void *arg)
{
    Hc *hc = arg;
    uint64_t f = spin_lock(&hc->lock);
    w32(hc->op, USBSTS, EVENT);
    w32(hc->run, IMAN, 3);
    if (!hc->dead) events(hc);
    spin_unlock(&hc->lock, f);
}
/* Also without interrupts, or if one should be lost: it is looked every now and then. */
bool hc_wait(Hc *hc, const bool *what, uint64_t until)
{
    while (!hc->dead) {
        events(hc);
        uint64_t now = now_ns();
        if (*what || now >= until) return *what;
        wq_wait(&hc->wait, &hc->lock, MIN(until, now + (hc->interrupts ? 1000000000 : 8000000)), 0);
        if (r32(hc->op, USBSTS) & (HOST_ERROR | CONTROLLER_ERROR)) {
            kprintf("usb%d: the controller has failed (status %x)\n", hc->number, r32(hc->op, USBSTS));
            hc->dead = true;
        }
    }
    return false;
}

/* ---- what it is told ---- */

enum { SECOND = 1000000000 };
static int command(Hc *hc, uint32_t kind, uint64_t param, uint32_t control) /* how it ended; 0: not at all */
{
    uint64_t f = spin_lock(&hc->lock);
    hc->ended = false;
    hc->command = push(&hc->commands, param, 0, kind << KIND | control);
    ring_bell(hc, 0, 0);
    int code = hc_wait(hc, &hc->ended, now_ns() + 5ull * SECOND) ? hc->code : 0;
    if (!code && !hc->dead) { /* a device that does not answer to its address: enough of that */
        w64(hc->op, CRCR, 4);
        if (!hc_wait(hc, &hc->ended, now_ns() + 5ull * SECOND) && !hc->dead) hc->dead = true, kprintf("usb%d: the controller does not answer\n", hc->number);
    }
    hc->command = 0;
    spin_unlock(&hc->lock, f);
    return code;
}
static uint32_t *in_ctx(Hc *hc, int i) { return (uint32_t *)(hc->in + i * hc->ctx_size); } /* 0: what is meant; 1: the device; 1 + id: an endpoint */
static void in_device(Usb *u, uint32_t entries)
{
    Hc *hc = u->hc;
    uint32_t *s = in_ctx(hc, 1);
    memset(hc->in, 0, PAGE);
    s[0] = u->route | (uint32_t)u->speed << 20 | (u->hub ? 1u << 26 : 0) | entries << 27;
    s[1] = (uint32_t)u->root << 16 | (u->hub ? (uint32_t)u->hub->nports << 24 : 0);
    s[2] = (u->tt ? (uint32_t)u->tt->slot | (uint32_t)u->tt_port << 8 : 0) | (u->hub ? (uint32_t)u->hub->think << 16 : 0);
}
static void in_endpoint(Hc *hc, int id, uint32_t type, uint32_t packet, uint32_t burst, uint32_t interval, Ring *r, uint32_t usual, uint32_t most)
{
    uint32_t *e = in_ctx(hc, 1 + id);
    uint64_t at = V2P(&r->t[r->at]) | r->cycle;
    in_ctx(hc, 0)[1] |= 1u << id;
    e[0] = interval << 16, e[1] = 3 << 1 | type << 3 | burst << 8 | packet << 16;
    e[2] = (uint32_t)at, e[3] = (uint32_t)(at >> 32), e[4] = usual | most << 16;
}
void usb_forget(Usb *u)
{
    Hc *hc = u->hc;
    if (u->slot) {
        command(hc, DISABLE_SLOT, 0, (uint32_t)u->slot << 24);
        uint64_t f = spin_lock(&hc->lock);
        hc->slots[u->slot] = nullptr, hc->devices[u->slot] = 0;
        spin_unlock(&hc->lock, f);
    }
    if (hc->dead) return; /* (who knows what it still writes to) */
    if (u->ctx) page_free(V2P(u->ctx), 0);
    ring_free(&u->ring);
    for (int i = 0; i < u->npipes; i++) ring_free(&u->pipe[i]->ring), kfree(u->pipe[i]->buf);
}
bool usb_address(Usb *u, uint32_t packet)
{
    Hc *hc = u->hc;
    uint64_t pa = page_zalloc(0);
    if (!pa) return false;
    u->ctx = P2V(pa);
    if (!ring_new(&u->ring) || command(hc, ENABLE_SLOT, 0, 0) != DONE || hc->slot < 1 || hc->slot > hc->nslots) return false;
    u->slot = hc->slot;
    uint64_t f = spin_lock(&hc->lock);
    hc->devices[u->slot] = pa, hc->slots[u->slot] = u;
    spin_unlock(&hc->lock, f);
    in_device(u, 1), in_ctx(hc, 0)[1] |= 1;
    in_endpoint(hc, 1, 4, packet, 0, 0, &u->ring, 8, 0);
    return command(hc, ADDRESS, V2P(hc->in), (uint32_t)u->slot << 24) == DONE;
}
bool usb_packet(Usb *u, uint32_t packet)
{
    in_device(u, 1);
    in_endpoint(u->hc, 1, 4, packet, 0, 0, &u->ring, 8, 0);
    return command(u->hc, EVALUATE, V2P(u->hc->in), (uint32_t)u->slot << 24) == DONE;
}
bool usb_configure(Usb *u)
{
    Hc *hc = u->hc;
    int most = 1;
    for (int i = 0; i < u->npipes; i++) {
        Pipe *p = u->pipe[i];
        p->id = (p->address & 15) * 2 + 1, most = MAX(most, p->id);
        if (!ring_new(&p->ring) || !(p->buf = kzalloc((size_t)p->size))) return false;
    }
    in_device(u, (uint32_t)most), in_ctx(hc, 0)[1] |= 1;
    for (int i = 0; i < u->npipes; i++) {
        Pipe *p = u->pipe[i];
        uint32_t n = (uint32_t)MAX(p->interval, 1), every = 0; /* 125 us, doubled so often */
        if (u->speed >= HIGH) every = MIN(n, 16) - 1;
        else for (every = 3; n >>= 1;) every++;
        in_endpoint(hc, p->id, 7, (uint32_t)p->size, 0, every, &p->ring, (uint32_t)p->size, (uint32_t)p->size);
    }
    return command(hc, CONFIGURE, V2P(hc->in), (uint32_t)u->slot << 24) == DONE;
}
static bool again(Usb *u, Ring *r, int id, bool halted) /* an endpoint that stopped at something: it goes on behind it */
{
    uint32_t which = (uint32_t)u->slot << 24 | (uint32_t)id << 16;
    command(u->hc, halted ? RESET_EP : STOP_EP, 0, which);
    return command(u->hc, SET_DEQUEUE, V2P(&r->t[r->at]) | r->cycle, which) == DONE;
}
long usb_control(Usb *u, uint8_t type, uint8_t request, uint16_t value, uint16_t index, uint16_t len)
{
    Hc *hc = u->hc;
    bool in = type & 0x80;
    uint64_t f = spin_lock(&hc->lock);
    u->ended = false, u->left = 0;
    push(&u->ring, type | (uint64_t)request << 8 | (uint64_t)value << 16 | (uint64_t)index << 32 | (uint64_t)len << 48, 8, (uint32_t)SETUP << KIND | INLINE | (!len ? 0 : in ? 3u << 16 : 2u << 16));
    if (len) push(&u->ring, V2P(hc->buf), len, (uint32_t)DATA << KIND | (in ? INWARD | TELL_SHORT : 0));
    u->last = push(&u->ring, 0, 0, (uint32_t)STATUS << KIND | TELL | (len && in ? 0 : INWARD));
    ring_bell(hc, u->slot, 1);
    int code = hc_wait(hc, &u->ended, now_ns() + 5ull * SECOND) ? u->code : 0;
    uint32_t left = u->left;
    spin_unlock(&hc->lock, f);
    if (code == DONE || code == SHORT) return len - (long)MIN(left, len);
    if (!hc->dead) again(u, &u->ring, 1, code);
    return -(code ? code : BROKEN);
}
bool usb_revive(Pipe *p)
{
    Usb *u = p->dev;
    p->halted = false;
    if (++p->errors > 8 || !again(u, &p->ring, p->id, true)) return false;
    usb_control(u, 2, 1 /* the halt is over */, 0, (uint16_t)p->address, 0);
    uint64_t f = spin_lock(&u->hc->lock);
    usb_listen(p);
    spin_unlock(&u->hc->lock, f);
    return true;
}
uint32_t hc_port(Hc *hc, int port) { return r32(hc->op, PORTSC + 16 * (unsigned)(port - 1)); }
void hc_port_set(Hc *hc, int port, uint32_t bits) /* what can be written and is kept is; most of the others would do something */
{
    w32(hc->op, PORTSC + 16 * (unsigned)(port - 1), (hc_port(hc, port) & (1u << 9 | 3u << 14 | 7u << 25)) | bits);
}

/* ---- its start and its end ---- */

static bool until(volatile uint8_t *b, unsigned off, uint32_t mask, uint32_t want, int ms)
{
    for (; (r32(b, off) & mask) != want; ms--) {
        if (ms <= 0) return false;
        thread_sleep(1000000);
    }
    return true;
}
static void abilities(Hc *hc, uint32_t at) /* the list of what it has besides: firmware's hold on it, which ports are which */
{
    for (int i = 0; at && at < hc->pci->bar[0].size - 16 && i < 64; i++) {
        uint32_t c = r32(hc->cap, at);
        if ((c & 0xff) == 1) {
            w32(hc->cap, at, c | 1u << 24);
            if (!until(hc->cap, at, 1u << 16, 0, 1000)) w32(hc->cap, at, (r32(hc->cap, at) | 1u << 24) & ~(1u << 16)), kprintf("usb%d: firmware does not let go\n", hc->number);
            w32(hc->cap, at + 4, (r32(hc->cap, at + 4) & 0x000e1fee) | 7u << 29); /* and is not called any more for what happens */
        }
        if ((c & 0xff) == 2) {
            uint32_t p = r32(hc->cap, at + 8), first = p & 0xff, n = p >> 8 & 0xff;
            for (uint32_t k = first; k < first + n && k <= (uint32_t)hc->nports; k++) hc->fast[k] = c >> 24 >= 3;
        }
        at = c >> 8 & 0xff ? at + (c >> 8 & 0xff) * 4 : 0;
    }
}
static bool memory(Hc *hc)
{
    uint32_t p2 = r32(hc->cap, 8), scratch = (p2 >> 21 & 31) << 5 | p2 >> 27;
    uint64_t dev = page_zalloc(0), in = page_zalloc(0), buf = page_zalloc(0), table = page_zalloc(0), list = scratch ? page_zalloc(scratch > 512 ? 1 : 0) : 0;
    if (!dev || !in || !buf || !table || (scratch && !list) || !ring_new(&hc->commands) || !ring_new(&hc->events)) return false;
    hc->devices = P2V(dev), hc->in = P2V(in), hc->buf = P2V(buf);
    for (uint32_t i = 0; i < scratch; i++)
        if (!(((uint64_t *)P2V(list))[i] = page_zalloc(0))) return false;
    hc->devices[0] = list;
    uint64_t *t = P2V(table);
    t[0] = V2P(hc->events.t), t[1] = NTRB;
    w32(hc->op, CONFIG, (uint32_t)hc->nslots);
    w64(hc->op, DCBAAP, dev);
    w64(hc->op, CRCR, V2P(hc->commands.t) | CYCLE);
    w32(hc->run, ERSTSZ, 1);
    w64(hc->run, ERDP, V2P(hc->events.t));
    w64(hc->run, ERSTBA, table);
    return true;
}
bool hc_start(Hc *hc)
{
    PciDev *d = hc->pci;
    pci_enable(d);
    hc->cap = vm_map_mmio(d->bar[0].base, d->bar[0].size, PTE_UC);
    uint32_t c0 = r32(hc->cap, 0), p1 = r32(hc->cap, 4), cc = r32(hc->cap, 0x10);
    if (c0 == ~0u || !(c0 & 0xff)) return kprintf("usb%d: the controller is not there\n", hc->number), false;
    hc->op = hc->cap + (c0 & 0xff), hc->bell = (volatile uint32_t *)(hc->cap + (r32(hc->cap, 0x14) & ~3u)), hc->run = hc->cap + (r32(hc->cap, 0x18) & ~31u);
    hc->nports = (int)(p1 >> 24), hc->nslots = (int)MIN(p1 & 0xff, USB_SLOTS), hc->ctx_size = cc & 4 ? 64 : 32, hc->wide = cc & 1;
    abilities(hc, (cc >> 16) * 4);
    until(hc->op, USBSTS, NOT_READY, 0, 1000);
    w32(hc->op, USBCMD, r32(hc->op, USBCMD) & ~(uint32_t)(RUN | INTE));
    bool ok = until(hc->op, USBSTS, HALTED, HALTED, 100);
    w32(hc->op, USBCMD, RESET);
    thread_sleep(1000000); /* (some must not be looked at in the first moment) */
    ok = until(hc->op, USBCMD, RESET, 0, 1000) && until(hc->op, USBSTS, NOT_READY, 0, 1000);
    if (!ok || !(r32(hc->op, PAGESIZE) & 1) || (!hc->wide && pmm_top() > 4 * GiB /* it cannot reach all */)) return kprintf("usb%d: the controller does not %s\n", hc->number, ok ? "suit this machine" : "come back from a reset"), false;
    if (!memory(hc)) return kprintf("usb%d: no memory\n", hc->number), false;
    int vec = irq_alloc(irq, hc), nvec = vec >= 0 ? pci_msix_enable(d) : 0;
    if (nvec > 0) pci_msix_set(d, 0, vec, this_cpu()->apic_id);
    else if (vec >= 0 && d->cap_msi) pci_msi_set(d, vec, this_cpu()->apic_id);
    hc->interrupts = nvec > 0 || (vec >= 0 && d->cap_msi);
    w32(hc->run, IMOD, 4000); /* at most one a millisecond */
    w32(hc->run, IMAN, 3);
    w32(hc->op, USBCMD, RUN | INTE);
    if (!until(hc->op, USBSTS, HALTED, 0, 100)) return kprintf("usb%d: the controller does not start\n", hc->number), false;
    kprintf("usb%d: xHCI %x.%x, %d ports, %s\n", hc->number, c0 >> 24, c0 >> 20 & 15, hc->nports, nvec > 0 ? "MSI-X" : hc->interrupts ? "MSI" : "polled");
    return true;
}
void hc_stop(Hc *hc) /* before the power goes, or another system starts: it writes to memory no more */
{
    if (!hc->op) return;
    hc->dead = true;
    w32(hc->op, USBCMD, 0);
    for (int i = 0; i < 100 && !(r32(hc->op, USBSTS) & HALTED); i++) udelay(1000);
}
