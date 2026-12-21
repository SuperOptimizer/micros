/* NVMe. One admin queue and one I/O queue pair a controller so far, completions by MSI-X (polled where there is none,
   or before threads can sleep), synchronous reads and writes of physically contiguous buffers. Every namespace of a
   controller is a disk. */
#include "k.h"

typedef struct {
    uint8_t opc, flags;
    uint16_t cid;
    uint32_t nsid;
    uint64_t rsv, mptr, prp1, prp2;
    uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
} Cmd; /* 64 bytes */
typedef struct {
    uint32_t result, rsv;
    uint16_t sq_head, sq_id, cid, status; /* status bit 0: the phase, flipped on every pass round the queue */
} Cpl; /* 16 bytes */

#define DEPTH 64 /* a page of commands */
typedef struct {
    Spin lock;
    Cmd *sq;
    Cpl *cq;
    volatile uint32_t *sq_bell, *cq_bell;
    uint16_t sq_tail, cq_head, phase;
    struct {
        bool busy, done, left; /* left: its command timed out; the slot is free again when the controller answers */
        uint16_t status;
        uint32_t result;
        WaitQ wait;
    } slot[DEPTH]; /* a command's id is its slot */
    WaitQ full;    /* threads waiting for a free slot */
} Queue;
typedef struct {
    PciDev *pci;
    volatile uint8_t *regs;
    Queue admin, io;
    bool cached;     /* it keeps writes in memory that forgets, until told to flush */
    bool poll, lost; /* lost: an interrupt has gone missing before */
    int index;
} Nvme;
typedef struct {
    Nvme *n;
    uint32_t nsid, lba_shift, max_blocks;
    Blk blk;
} Ns;
Blk *blks;
static Blk **blks_tail = &blks; /* in the order they are found */
static Nvme *ctrls[16];
static int nctrls;
#define MAX_NS 16
#define TIMEOUT ((uint64_t)30000000000)

enum { CAP = 0, CC = 0x14, CSTS = 0x1c, AQA = 0x24, ASQ = 0x28, ACQ = 0x30, BELLS = 0x1000 };
static uint32_t r32(Nvme *n, unsigned off) { return *(volatile uint32_t *)(n->regs + off); }
static uint64_t r64(Nvme *n, unsigned off) { return *(volatile uint64_t *)(n->regs + off); }
static void w32(Nvme *n, unsigned off, uint32_t v) { *(volatile uint32_t *)(n->regs + off) = v; }
static void w64(Nvme *n, unsigned off, uint64_t v) { *(volatile uint64_t *)(n->regs + off) = v; }

static void reap(Queue *q) /* q->lock held: every completion that has arrived */
{
    bool any = false;
    for (Cpl *e; ((e = &q->cq[q->cq_head])->status & 1) == q->phase; any = true) {
        if (e->cid < DEPTH && q->slot[e->cid].left) {
            q->slot[e->cid].left = q->slot[e->cid].busy = false;
            wq_wake(&q->full, 1);
        } else if (e->cid < DEPTH && q->slot[e->cid].busy) {
            q->slot[e->cid].status = e->status >> 1, q->slot[e->cid].result = e->result;
            q->slot[e->cid].done = true;
            wq_wake(&q->slot[e->cid].wait, 1);
        }
        if (++q->cq_head == DEPTH) q->cq_head = 0, q->phase ^= 1;
    }
    if (any) *q->cq_bell = q->cq_head;
}
static void nvme_irq(Frame *, void *arg)
{
    Nvme *n = arg;
    for (Queue *q = &n->admin; q; q = q == &n->admin ? &n->io : nullptr) {
        if (!q->cq) continue;
        spin_acquire(&q->lock);
        reap(q);
        spin_release(&q->lock);
    }
}

/* Runs one command to completion: 0, or -1 with the controller's status printed. A thread sleeps meanwhile; anything
   that cannot (interrupts off, the idle thread, a controller without interrupts) polls. A sleeper looks for itself once
   a second, so an interrupt that never arrives costs time and not the machine; a command the controller never answers
   fails after half a minute, and its slot stays taken until it does. */
static int submit(Nvme *n, Queue *q, Cmd *c, uint32_t *result)
{
    uint64_t f = spin_lock(&q->lock);
    Cpu *cpu = this_cpu();
    bool sleep = !n->poll && sched_up && (f & RFLAGS_IF) && cpu->cur != cpu->idle;
    unsigned id;
    for (;;) {
        for (id = 0; id < DEPTH - 1 && q->slot[id].busy; id++) {}
        if (id < DEPTH - 1) break;
        if (sleep)
            wq_sleep(&q->full, &q->lock);
        else
            reap(q);
    }
    q->slot[id].busy = true, q->slot[id].done = false;
    c->cid = (uint16_t)id;
    q->sq[q->sq_tail] = *c;
    if (++q->sq_tail == DEPTH) q->sq_tail = 0;
    *q->sq_bell = q->sq_tail;
    uint64_t deadline = now_ns() + TIMEOUT;
    while (!q->slot[id].done) {
        if (sleep) {
            if (wq_wait(&q->slot[id].wait, &q->lock, now_ns() + 1000000000, 0) != TIMEDOUT || q->slot[id].done) continue;
            reap(q);
            if (q->slot[id].done && !n->lost) {
                n->lost = true;
                kprintf("nvme%d: a command was done and no interrupt said so\n", n->index);
            }
        } else {
            reap(q);
            if (!q->slot[id].done) spin_release(&q->lock), cpu_relax(), spin_acquire(&q->lock);
        }
        if (!q->slot[id].done && now_ns() > deadline) {
            q->slot[id].left = true;
            spin_unlock(&q->lock, f);
            kprintf("nvme%d: command %x was not answered in %lu seconds\n", n->index, c->opc, TIMEOUT / 1000000000);
            return -1;
        }
    }
    uint16_t status = q->slot[id].status;
    if (result) *result = q->slot[id].result;
    q->slot[id].busy = false;
    wq_wake(&q->full, 1);
    spin_unlock(&q->lock, f);
    if (status) kprintf("nvme%d: command %x failed, status %x\n", n->index, c->opc, status);
    return status ? -1 : 0;
}

static int rw(Blk *b, uint64_t lba, uint32_t count, void *buf, bool write)
{
    Ns *ns = b->dev;
    Nvme *n = ns->n;
    if (lba + count > b->nblocks) return -1;
    while (count) {
        uint32_t nb = MIN(count, ns->max_blocks);
        uint64_t pa = V2P(buf), len = (uint64_t)nb << ns->lba_shift, first = PAGE - (pa & (PAGE - 1)), *list = nullptr;
        Cmd c = {.opc = write ? 1 : 2, .nsid = ns->nsid, .prp1 = pa, .cdw10 = (uint32_t)lba, .cdw11 = (uint32_t)(lba >> 32), .cdw12 = nb - 1};
        /* PRPs: the first may start inside a page; the second is the next page, or a page listing all the rest */
        if (len > first + PAGE) {
            uint64_t lpa = page_alloc(0);
            if (!lpa) return -1;
            list = P2V(lpa), c.prp2 = lpa;
            for (uint64_t i = 0; first + i * PAGE < len; i++) list[i] = pa + first + i * PAGE;
        } else if (len > first)
            c.prp2 = pa + first;
        int r = submit(n, &n->io, &c, nullptr);
        if (list) page_free(V2P(list), 0);
        if (r) return -1;
        lba += nb, count -= nb, buf = (char *)buf + len;
    }
    return 0;
}

/* Whole pages, each wherever it is. The list of them can be the controller's own: it is in one page, and names no more
   than a page of PRPs holds. */
static int rw_pages(Blk *b, uint64_t lba, const uint64_t *pa, uint32_t npages, bool write)
{
    Ns *ns = b->dev;
    uint32_t per = 1u << (12 - ns->lba_shift), most = MAX(ns->max_blocks / per, 1);
    if (lba + (uint64_t)npages * per > b->nblocks) return -1;
    for (uint32_t n; npages; npages -= n, pa += n, lba += (uint64_t)n * per) {
        n = MIN(npages, most);
        Cmd c = {.opc = write ? 1 : 2, .nsid = ns->nsid, .prp1 = pa[0], .prp2 = n < 2 ? 0 : n == 2 ? pa[1] : V2P(pa + 1),
                 .cdw10 = (uint32_t)lba, .cdw11 = (uint32_t)(lba >> 32), .cdw12 = n * per - 1};
        if (submit(ns->n, &ns->n->io, &c, nullptr)) return -1;
    }
    return 0;
}
static int flush(Blk *b)
{
    Ns *ns = b->dev;
    Cmd c = {.nsid = ns->nsid};
    return ns->n->cached ? submit(ns->n, &ns->n->io, &c, nullptr) : 0;
}

static bool wait_ready(Nvme *n, uint32_t want, uint64_t ms)
{
    for (uint64_t end = now_ns() + ms * 1000000; (r32(n, CSTS) & 1) != want;) {
        if ((r32(n, CSTS) & 2) || now_ns() > end) return false;
        cpu_relax();
    }
    return true;
}
static void queue_init(Nvme *n, Queue *q, unsigned id, unsigned stride)
{
    q->sq = P2V(page_zalloc(0)), q->cq = P2V(page_zalloc(0));
    q->phase = 1;
    q->sq_bell = (volatile uint32_t *)(n->regs + BELLS + (2 * id) * stride);
    q->cq_bell = (volatile uint32_t *)(n->regs + BELLS + (2 * id + 1) * stride);
}
static void trim(char *s, const uint8_t *src, int n)
{
    while (n && src[n - 1] == ' ') n--;
    memcpy(s, src, (size_t)n);
    s[n] = 0;
}

/* One namespace as a disk, if it is one we can use: blocks of 512 to 4096 bytes with no metadata beside them. */
static void namespace(Nvme *n, uint32_t nsid, uint64_t max_bytes, uint8_t *id, const char *model, const char *serial)
{
    Cmd c = {.opc = 6, .nsid = nsid, .prp1 = V2P(id)}; /* identify: the namespace */
    memset(id, 0, PAGE);
    if (submit(n, &n->admin, &c, nullptr)) return;
    uint64_t nblocks;
    memcpy(&nblocks, id, 8);
    const uint8_t *fmt = id + 128 + 4 * (id[26] & 0xf); /* the format in use: metadata bytes (16 bits), block size as a power of two */
    uint32_t shift = fmt[2], meta = fmt[0] | (uint32_t)fmt[1] << 8;
    if (!nblocks) return; /* not there */
    if (shift < 9 || shift > 12 || meta) {
        kprintf("nvme%dn%u: not usable (blocks of 2^%u bytes, %u bytes of metadata each)\n", n->index, nsid, shift, meta);
        return;
    }
    Ns *ns = kzalloc(sizeof *ns);
    if (!ns) return;
    ns->n = n, ns->nsid = nsid, ns->lba_shift = shift;
    ns->max_blocks = (uint32_t)(MIN(max_bytes, 512 * PAGE) >> shift); /* 512 pages: what one PRP list page holds */
    ksnprintf(ns->blk.name, sizeof ns->blk.name, "nvme%dn%u", n->index, nsid);
    ns->blk.nblocks = nblocks, ns->blk.block_size = 1u << shift, ns->blk.rw = rw, ns->blk.pages = rw_pages, ns->blk.flush = flush, ns->blk.dev = ns;
    *blks_tail = &ns->blk, blks_tail = &ns->blk.next;
    kprintf("%s: %s (%s), %lu MiB, %u-byte blocks, %s\n", ns->blk.name, model, serial, nblocks << shift >> 20, ns->blk.block_size,
            n->poll ? "polled" : "MSI-X");
}

static void attach(PciDev *d, int index)
{
    Nvme *n = kzalloc(sizeof *n);
    if (!n || !d->bar[0].size) return;
    n->pci = d, n->index = index;
    pci_enable(d);
    n->regs = vm_map_mmio(d->bar[0].base, d->bar[0].size, PTE_UC);
    uint64_t cap = r64(n, CAP), ms = ((cap >> 24 & 0xff) + 1) * 500;
    unsigned stride = 4u << (cap >> 32 & 0xf);
    if (cap == ~0ull || (cap >> 48 & 0xf) || (cap & 0xffff) + 1 < DEPTH) { /* gone; pages larger than ours only; short queues */
        kprintf("nvme%d: not a controller we can drive (capabilities %lx)\n", index, cap);
        return;
    }
    w32(n, CC, r32(n, CC) & ~1u);
    if (!wait_ready(n, 0, ms)) {
        kprintf("nvme%d: would not stop\n", index);
        return;
    }
    /* Interrupts before the controller is enabled: it decides how to signal a queue when the queue is made. */
    int vec = pci_msix_enable(d) > 0 ? irq_alloc(nvme_irq, n) : -1;
    if (vec >= 0)
        pci_msix_set(d, 0, vec, this_cpu()->apic_id);
    else
        n->poll = true;
    queue_init(n, &n->admin, 0, stride);
    w32(n, AQA, (DEPTH - 1) << 16 | (DEPTH - 1));
    w64(n, ASQ, V2P(n->admin.sq)), w64(n, ACQ, V2P(n->admin.cq));
    w32(n, CC, 4 << 20 | 6 << 16 | 1); /* 16-byte completions, 64-byte commands, 4 KiB pages, go */
    if (!wait_ready(n, 1, ms)) {
        kprintf("nvme%d: would not start (status %x)\n", index, r32(n, CSTS));
        return;
    }

    if (nctrls < (int)countof(ctrls)) ctrls[nctrls++] = n;
    uint8_t *id = P2V(page_zalloc(0));
    char model[41], serial[21];
    Cmd c = {.opc = 6, .prp1 = V2P(id), .cdw10 = 1}; /* identify: the controller */
    if (submit(n, &n->admin, &c, nullptr)) return;
    trim(model, id + 24, 40), trim(serial, id + 4, 20);
    n->cached = id[525] & 1;
    uint64_t max_bytes = id[77] ? PAGE << ((cap >> 48 & 0xf) + id[77]) : ~0ull;
    queue_init(n, &n->io, 1, stride);
    c = (Cmd){.opc = 9, .cdw10 = 7}; /* set features: one I/O queue pair */
    if (submit(n, &n->admin, &c, nullptr)) return;
    c = (Cmd){.opc = 5, .prp1 = V2P(n->io.cq), .cdw10 = (DEPTH - 1) << 16 | 1, .cdw11 = n->poll ? 1 : 3}; /* completion queue 1, interrupt 0 */
    if (submit(n, &n->admin, &c, nullptr)) return;
    c = (Cmd){.opc = 1, .prp1 = V2P(n->io.sq), .cdw10 = (DEPTH - 1) << 16 | 1, .cdw11 = 1 << 16 | 1}; /* submission queue 1, onto it */
    if (submit(n, &n->admin, &c, nullptr)) return;

    uint32_t *list = P2V(page_zalloc(0)), nsids[MAX_NS], nns = 0;
    c = (Cmd){.opc = 6, .prp1 = V2P(list), .cdw10 = 2}; /* identify: the namespaces in use, lowest first */
    if (!submit(n, &n->admin, &c, nullptr))
        while (nns < MAX_NS && list[nns]) nsids[nns] = list[nns], nns++;
    page_free(V2P(list), 0);
    for (uint32_t i = 0; i < nns; i++) namespace(n, nsids[i], max_bytes, id, model, serial);
    if (!nns) kprintf("nvme%d: %s (%s) has no namespace in use\n", index, model, serial);
    page_free(V2P(id), 0);
}

/* Before the power goes: each controller is told, and given the time it asks for to put away what it keeps in
   memory. A drive that is not told counts an unsafe shutdown and has to find its place again at the next start. */
void nvme_shutdown(void)
{
    for (int i = 0; i < nctrls; i++) {
        Nvme *n = ctrls[i];
        w32(n, CC, (r32(n, CC) & ~(3u << 14)) | 1 << 14);
        uint64_t end = now_ns() + 10000000000;
        while ((r32(n, CSTS) >> 2 & 3) != 2 && now_ns() < end) cpu_relax();
        kprintf((r32(n, CSTS) >> 2 & 3) == 2 ? "nvme%d: shut down\n" : "nvme%d: did not say it had shut down\n", n->index);
    }
}

void nvme_init(void)
{
    int i = 0;
    for (PciDev *d = nullptr; (d = pci_find_class(1, 8, 2, d));) attach(d, i++);
}
