/* NVMe. An admin queue and an I/O queue pair for every processor a controller, if it has that many; what a processor asks for is
   done, and said to be, on its own. Completions come by MSI-X (polled where there is none, or before threads can sleep). A
   request may take several commands, which the disk has all at once; whoever makes it sleeps until they are done, or goes on
   and is told. Every namespace of a controller is a disk. A drive without memory of its own is lent some of ours. */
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
    uint16_t sq_tail, cq_head, phase, id;
    uint32_t nbusy;
    struct {
        bool busy;
        BlkIo *io; /* whose it is; null: nobody's any more, and the slot is free again when the controller answers after all */
        uint64_t since;
    } slot[DEPTH]; /* a command's id is its slot */
    WaitQ full;    /* threads waiting for a free slot */
} Queue;
typedef struct {
    PciDev *pci;
    volatile uint8_t *regs;
    Queue admin, **io; /* I/O queue i is processor i's, and that of those `nio` further on */
    uint32_t nio, stride;
    uint32_t trim_runs, trim_most; /* how many runs of blocks a command to forget them may name (0: it has no such command), and how long one may be */
    uint64_t trim_sum;             /* and all of them together */
    bool cached;     /* it keeps writes in memory that forgets, until told to flush */
    bool poll, lost; /* lost: an interrupt has gone missing before */
    bool lent;       /* it has some of our memory */
    int index;
} Nvme;
typedef struct {
    Nvme *n;
    uint32_t nsid, lba_shift, max_blocks;
    Blk blk;
} Part;
Blk *blks;
static Blk **blks_tail = &blks; /* in the order they are found */
static Nvme *ctrls[16];
static int nctrls;
#define MAX_NS 16
#define SECOND ((uint64_t)1000000000)
#define TIMEOUT (30 * SECOND)
enum { NO_ANSWER = 0xffff };
static void ended(BlkIo *io);

enum { CAP = 0, VS = 8, CC = 0x14, CSTS = 0x1c, AQA = 0x24, ASQ = 0x28, ACQ = 0x30, BELLS = 0x1000 };
static uint32_t r32(Nvme *n, unsigned off) { return *(volatile uint32_t *)(n->regs + off); }
static uint64_t r64(Nvme *n, unsigned off) { return *(volatile uint64_t *)(n->regs + off); }
static void w32(Nvme *n, unsigned off, uint32_t v) { *(volatile uint32_t *)(n->regs + off) = v; }
static void w64(Nvme *n, unsigned off, uint64_t v) { *(volatile uint64_t *)(n->regs + off) = v; }

/* Every completion that has arrived (q->lock held): true if one of them had been there for long, or so it seems. */
static bool reap(Queue *q)
{
    bool any = false, old = false;
    for (Cpl *e; ((e = &q->cq[q->cq_head])->status & 1) == q->phase; any = true) {
        atomic_thread_fence(memory_order_acquire); /* the rest of it is there if the phase is */
        if (e->cid < DEPTH && q->slot[e->cid].busy) {
            BlkIo *io = q->slot[e->cid].io;
            old |= now_ns() - q->slot[e->cid].since > SECOND / 2;
            q->slot[e->cid].busy = false, q->nbusy--;
            wq_wake(&q->full, 1);
            if (io) {
                if (e->status >> 1) io->status = e->status >> 1;
                io->result = e->result;
                ended(io);
            }
        }
        if (++q->cq_head == DEPTH) q->cq_head = 0, q->phase ^= 1;
    }
    if (any) *q->cq_bell = q->cq_head;
    return old;
}
static void ended(BlkIo *io) /* one of its commands; with the last it is done */
{
    if (--io->left) return;
    if (io->done) io->done(io);
    else wq_wake(&io->wait, 1);
}
static void expire(Nvme *n, Queue *q) /* commands the controller has not answered for too long have failed */
{
    for (unsigned id = 0; id < DEPTH && q->nbusy; id++) {
        BlkIo *io = q->slot[id].io;
        if (!q->slot[id].busy || !io || now_ns() - q->slot[id].since < TIMEOUT) continue;
        kprintf("nvme%d: a command was not answered in %lu seconds (queue %u)\n", n->index, TIMEOUT / SECOND, q->id);
        q->slot[id].io = nullptr, io->status = NO_ANSWER;
        ended(io);
    }
}
static void nvme_irq(Frame *, void *arg) /* one vector a controller, on every processor that has a queue: this one's */
{
    Nvme *n = arg;
    uint32_t cpu = this_cpu()->id;
    for (Queue *q = cpu ? nullptr : &n->admin, *own = cpu < n->nio ? n->io[cpu] : nullptr; q || own; q = own, own = nullptr) {
        if (!q) continue;
        spin_acquire(&q->lock);
        if (q->cq) reap(q);
        spin_release(&q->lock);
    }
}

/* Once a second while anything is under way: an interrupt that never arrives costs time and not the machine, and a command the
   controller never answers fails after half a minute; its slot stays taken until it does. */
static struct {
    Spin lock;
    WaitQ wait;
    atomic_bool on;
} watch;
static bool look(void) /* is anything under way? */
{
    bool busy = false;
    for (int i = 0; i < nctrls; i++) {
        Nvme *n = ctrls[i];
        for (uint32_t k = 0; k <= n->nio; k++) {
            Queue *q = k ? n->io[k - 1] : &n->admin;
            uint64_t f = spin_lock(&q->lock);
            if (q->nbusy && reap(q) && !n->poll && !n->lost) {
                n->lost = true;
                kprintf("nvme%d: a command was done and no interrupt said so\n", n->index);
            }
            expire(n, q);
            for (unsigned id = 0; id < DEPTH; id++) busy |= q->slot[id].busy && q->slot[id].io;
            spin_unlock(&q->lock, f);
        }
    }
    return busy;
}
static void watcher(void *)
{
    for (;;) {
        uint64_t f = spin_lock(&watch.lock);
        while (!atomic_load(&watch.on)) wq_sleep(&watch.wait, &watch.lock);
        spin_unlock(&watch.lock, f);
        do thread_sleep(SECOND);
        while (look());
        atomic_store(&watch.on, false);
        if (look()) atomic_store(&watch.on, true); /* it began just before, and saw us still here */
    }
}

/* A command into q (its lock held, and a slot free), not yet told to the controller. */
static void issue(Queue *q, Cmd *c, BlkIo *io)
{
    unsigned id = 0;
    while (q->slot[id].busy) id++;
    q->slot[id].busy = true, q->slot[id].io = io, q->slot[id].since = now_ns();
    q->nbusy++, io->left++;
    c->cid = (uint16_t)id;
    q->sq[q->sq_tail] = *c;
    if (++q->sq_tail == DEPTH) q->sq_tail = 0;
}
static void ring(Queue *q)
{
    atomic_thread_fence(memory_order_release);
    *q->sq_bell = q->sq_tail;
    if (!atomic_load(&watch.on)) {
        spin_acquire(&watch.lock);
        atomic_store(&watch.on, true);
        wq_wake(&watch.wait, 1);
        spin_release(&watch.lock);
    }
}
/* q's lock held, with f from taking it: may this thread sleep until an interrupt? Not with interrupts off, nor the idle thread. */
static bool sleepy(Nvme *n, uint64_t f) { return !n->poll && sched_up && (f & RFLAGS_IF) && this_thread() != this_cpu()->idle; }
static void pause(Nvme *n, Queue *q) /* for who may not */
{
    reap(q), expire(n, q);
    spin_release(&q->lock), cpu_relax(), spin_acquire(&q->lock);
}
static void room(Nvme *n, Queue *q, bool sleep) /* until there is a slot */
{
    if (q->nbusy < DEPTH - 1) return;
    ring(q);
    while (q->nbusy >= DEPTH - 1)
        if (sleep) wq_sleep(&q->full, &q->lock);
        else pause(n, q);
}
/* Until all of io's commands are done: 0; -1 with the controller's status printed; -2: it does not answer, and may yet do what it was asked. */
static int await(Nvme *n, Queue *q, BlkIo *io, uint64_t f, const char *what)
{
    bool sleep = sleepy(n, f);
    ring(q);
    while (io->left)
        if (sleep) wq_sleep(&io->wait, &q->lock);
        else pause(n, q);
    spin_unlock(&q->lock, f);
    if (io->status && io->status != NO_ANSWER && what) kprintf("nvme%d: %s failed, status %x\n", n->index, what, io->status);
    return !io->status ? 0 : io->status == NO_ANSWER ? -2 : -1;
}
static int submit(Nvme *n, Queue *q, Cmd *c, uint32_t *result, const char *what)
{
    BlkIo io = {0};
    uint64_t f = spin_lock(&q->lock);
    room(n, q, sleepy(n, f));
    issue(q, c, &io);
    int r = await(n, q, &io, f, what);
    if (result) *result = io.result;
    return r;
}
static Queue *mine(Nvme *n) { return n->io[this_cpu()->id % n->nio]; }

static int rw(Blk *b, uint64_t lba, uint32_t count, void *buf, bool write)
{
    Part *ns = b->dev;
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
        int r = submit(n, mine(n), &c, nullptr, write ? "a write" : "a read");
        if (list) page_free(V2P(list), 0);
        if (r) return -1;
        lba += nb, count -= nb, buf = (char *)buf + len;
    }
    return 0;
}

/* Whole pages, each wherever it is: the command for the first of them, and for how many. The list of them can be the controller's
   own: it is in one page, and names no more than a page of PRPs holds. */
static uint32_t most(Part *ns) { return MAX(ns->max_blocks >> (12 - ns->lba_shift), 1); }
static Cmd pages_cmd(Part *ns, uint64_t lba, const uint64_t *pa, uint32_t n, bool write)
{
    return (Cmd){.opc = write ? 1 : 2, .nsid = ns->nsid, .prp1 = pa[0], .prp2 = n < 2 ? 0 : n == 2 ? pa[1] : V2P(pa + 1),
                 .cdw10 = (uint32_t)lba, .cdw11 = (uint32_t)(lba >> 32), .cdw12 = (n << (12 - ns->lba_shift)) - 1};
}
static int rw_pages(Blk *b, uint64_t lba, const uint64_t *pa, uint32_t npages, bool write)
{
    Part *ns = b->dev;
    Nvme *n = ns->n;
    if (lba + ((uint64_t)npages << (12 - ns->lba_shift)) > b->nblocks) return -1;
    if (!npages) return 0;
    Queue *q = mine(n);
    BlkIo io = {0};
    uint64_t f = spin_lock(&q->lock);
    bool sleep = sleepy(n, f);
    for (uint32_t k; npages; npages -= k, pa += k, lba += (uint64_t)k << (12 - ns->lba_shift)) {
        k = MIN(npages, most(ns));
        Cmd c = pages_cmd(ns, lba, pa, k, write);
        room(n, q, sleep);
        issue(q, &c, &io);
    }
    return await(n, q, &io, f, write ? "a write" : "a read");
}
/* The same, and nobody waits. Only if there is room for all of it at once, and half the queue is left for those who do wait. */
static bool begin(Blk *b, uint64_t lba, const uint64_t *pa, uint32_t npages, bool write, BlkIo *io)
{
    Part *ns = b->dev;
    Nvme *n = ns->n;
    if (n->poll || !npages || lba + ((uint64_t)npages << (12 - ns->lba_shift)) > b->nblocks) return false;
    Queue *q = mine(n);
    uint64_t f = spin_lock(&q->lock);
    bool fits = q->nbusy + UP(npages, most(ns)) / most(ns) <= DEPTH / 2;
    if (fits) {
        io->left = 0, io->status = 0;
        for (uint32_t k; npages; npages -= k, pa += k, lba += (uint64_t)k << (12 - ns->lba_shift)) {
            k = MIN(npages, most(ns));
            Cmd c = pages_cmd(ns, lba, pa, k, write);
            issue(q, &c, io);
        }
        ring(q);
    }
    spin_unlock(&q->lock, f);
    return fits;
}
static int flush(Blk *b)
{
    Part *ns = b->dev;
    Cmd c = {.nsid = ns->nsid};
    return ns->n->cached ? submit(ns->n, mine(ns->n), &c, nullptr, "a flush") : 0;
}
/* Dataset management, deallocate. A run longer than the controller takes is several. */
static int trim(Blk *b, const BlkRun *r, uint32_t n)
{
    Part *ns = b->dev;
    Nvme *c = ns->n;
    struct {
        uint32_t attr, count;
        uint64_t lba;
    } *d;
    static_assert(BLK_RUNS * sizeof *d <= PAGE);
    for (uint32_t i = 0; i < n; i++)
        if (r[i].count > b->nblocks || r[i].start > b->nblocks - r[i].count) return -1;
    uint64_t pa = page_alloc(0), done = 0; /* done: of r[0] */
    int e = pa ? 0 : -1;
    for (d = P2V(pa); n && !e;) {
        uint32_t k = 0;
        for (uint64_t sum = 0, some; n && k < c->trim_runs && sum < c->trim_sum; sum += some) {
            some = MIN(r->count - done, MIN(c->trim_most, c->trim_sum - sum));
            if (some) d[k].attr = 0, d[k].count = (uint32_t)some, d[k++].lba = r->start + done;
            if ((done += some) == r->count) r++, n--, done = 0;
        }
        Cmd cmd = {.opc = 9, .nsid = ns->nsid, .prp1 = pa, .cdw10 = k - 1, .cdw11 = 4};
        if (k) e = submit(c, mine(c), &cmd, nullptr, "a trim");
    }
    if (pa && e != -2) page_free(pa, 0); /* (it may still read the list if it has not answered) */
    return e;
}

static bool wait_ready(Nvme *n, uint32_t want, uint64_t ms)
{
    for (uint64_t end = now_ns() + ms * 1000000; (r32(n, CSTS) & 1) != want;) {
        if ((r32(n, CSTS) & 2) || now_ns() > end) return false;
        cpu_relax();
    }
    return true;
}
static bool queue_init(Nvme *n, Queue *q, unsigned id)
{
    uint64_t sq = page_zalloc(0), cq = page_zalloc(0);
    if (!sq || !cq) return false;
    q->sq = P2V(sq), q->cq = P2V(cq);
    q->phase = 1, q->id = (uint16_t)id;
    q->sq_bell = (volatile uint32_t *)(n->regs + BELLS + (2 * id) * n->stride);
    q->cq_bell = (volatile uint32_t *)(n->regs + BELLS + (2 * id + 1) * n->stride);
    return true;
}
/* I/O queues for as many processors as it has queues and interrupts for: how many there are. */
static uint32_t queues_make(Nvme *n, uint32_t want)
{
    uint32_t got;
    Cmd c = {.opc = 9, .cdw10 = 7, .cdw11 = (want - 1) << 16 | (want - 1)}; /* set features: so many of either kind; it says how many we may have */
    if (submit(n, &n->admin, &c, &got, "asking for queues")) return 0;
    want = MIN(want, MIN(got & 0xffff, got >> 16) + 1);
    if (!(n->io = kzalloc(want * sizeof *n->io))) return 0;
    for (uint32_t i = 0; i < want; i++) {
        Queue *q = kzalloc(sizeof *q);
        if (!q || !queue_init(n, q, i + 1)) break;
        c = (Cmd){.opc = 5, .prp1 = V2P(q->cq), .cdw10 = (DEPTH - 1) << 16 | (i + 1), .cdw11 = n->poll ? 1 : i << 16 | 3}; /* its completion queue, interrupt i */
        if (submit(n, &n->admin, &c, nullptr, "making a queue")) break;
        c = (Cmd){.opc = 1, .prp1 = V2P(q->sq), .cdw10 = (DEPTH - 1) << 16 | (i + 1), .cdw11 = (i + 1) << 16 | 1}; /* its submission queue, onto that */
        if (submit(n, &n->admin, &c, nullptr, "making a queue")) break;
        n->io[i] = q;
        atomic_thread_fence(memory_order_release);
        n->nio = i + 1;
    }
    return n->nio;
}
/* Memory for a drive that has little or none of its own, in which it keeps its map of what is where; without, it reads that from
   its flash again and again. It says how much it would like and what is of any use to it (in pages), how long a piece has to be and how many
   there may be (0: as many as we like). What it gets is its own until it is told to stop: nobody else writes there. Not more than 128 MiB, which is
   what Linux gives, so no drive has more here than it has been tried with, and not more than a 32nd of all there is (or so: whole MiB). */
enum { HOST_MEMORY = 0x0d };
static void lend(Nvme *n, uint32_t want, uint32_t least, uint32_t piece, uint32_t pieces)
{
    struct {
        uint64_t pa;
        uint32_t pages, rsv;
    } *list;
    const char *how = cmdline_get("hmb");
    if (!want || (how && !strcmp(how, "off"))) return;
    uint32_t give = (uint32_t)MIN(want, MIN(128 * MiB, UP(pmm_total_bytes() / 32, MiB)) / PAGE), left = give, k = 0, o = MAX_ORDER;
    uint64_t lpa = give >= least ? page_zalloc(0) : 0;
    if (!pieces || pieces > PAGE / sizeof *list) pieces = PAGE / sizeof *list;
    list = P2V(lpa);
    while (lpa && left && k < pieces) {
        while (1u << o > left) o--;
        if (1u << o < piece) break;
        uint64_t pa = page_zalloc(o); /* (zeroed: what was in it is none of the drive's business) */
        if (pa)
            list[k].pa = pa, list[k++].pages = 1u << o, left -= 1u << o;
        else if (o--) /* no block as large as that is free: smaller ones, then */
            continue;
        else
            break;
    }
    give = lpa ? give - left : 0;
    int e = -1;
    if (give && give >= least) {
        Cmd c = {.opc = 9, .cdw10 = HOST_MEMORY, .cdw11 = 1, .cdw12 = give, .cdw13 = (uint32_t)lpa, .cdw14 = (uint32_t)(lpa >> 32), .cdw15 = k};
        e = submit(n, &n->admin, &c, nullptr, "lending it memory");
    }
    if (!e) {
        n->lent = true;
        kprintf("nvme%d: %lu KiB of our memory lent to it, in %u piece%s (it would like %lu KiB)\n", n->index, give * PAGE / KiB, k, k == 1 ? "" : "s", want * PAGE / KiB);
        return;
    }
    kprintf("nvme%d: goes without the memory it would like of us (%lu KiB, %lu at least)\n", n->index, want * PAGE / KiB, least * PAGE / KiB);
    if (e == -2 || !lpa) return; /* no answer: it may have taken it after all, so it is not used for anything else */
    while (k--) page_free(list[k].pa, (unsigned)__builtin_ctz(list[k].pages));
    page_free(lpa, 0);
}
static void tidy(char *s, const uint8_t *src, int n)
{
    while (n && src[n - 1] == ' ') n--;
    memcpy(s, src, (size_t)n);
    s[n] = 0;
}

/* One namespace as a disk, if it is one we can use: blocks of 512 to 4096 bytes with no metadata beside them. */
static void namespace(Nvme *n, uint32_t nsid, uint64_t max_bytes, uint8_t *id, const char *model, const char *serial, const char *rev)
{
    Cmd c = {.opc = 6, .nsid = nsid, .prp1 = V2P(id)}; /* identify: the namespace */
    memset(id, 0, PAGE);
    if (submit(n, &n->admin, &c, nullptr, "looking at a namespace")) return;
    uint64_t nblocks;
    memcpy(&nblocks, id, 8);
    const uint8_t *fmt = id + 128 + 4 * (id[26] & 0xf); /* the format in use: metadata bytes (16 bits), block size as a power of two */
    uint32_t shift = fmt[2], meta = fmt[0] | (uint32_t)fmt[1] << 8;
    if (!nblocks) return; /* not there */
    if (shift < 9 || shift > 12 || meta) {
        kprintf("nvme%dn%u: not usable (blocks of 2^%u bytes, %u bytes of metadata each)\n", n->index, nsid, shift, meta);
        return;
    }
    Part *ns = kzalloc(sizeof *ns);
    if (!ns) return;
    BlkFrom *from = kzalloc(sizeof *from);
    if (from) *from = (BlkFrom){.pci = n->pci, .index = n->index, .ns = nsid}, memcpy(from->model, model, sizeof from->model), memcpy(from->serial, serial, sizeof from->serial), memcpy(from->rev, rev, sizeof from->rev);
    ns->blk.from = from;
    ns->n = n, ns->nsid = nsid, ns->lba_shift = shift;
    ns->max_blocks = (uint32_t)(MIN(max_bytes, 512 * PAGE) >> shift); /* 512 pages: what one PRP list page holds */
    ksnprintf(ns->blk.name, sizeof ns->blk.name, "nvme%dn%u", n->index, nsid);
    ns->blk.nblocks = nblocks, ns->blk.block_size = 1u << shift, ns->blk.rw = rw, ns->blk.pages = rw_pages, ns->blk.begin = begin,
    ns->blk.flush = flush, ns->blk.dev = ns;
    if (n->trim_runs) {
        uint32_t unit = id[24] & 1 << 4 ? MAX(id[68] | (uint32_t)id[69] << 8, id[70] | (uint32_t)id[71] << 8) + 1 : 1; /* its preferred granularity and alignment, if it has any */
        ns->blk.trim = trim, ns->blk.trim_unit = unit & (unit - 1) ? 1 : unit;
    }
    *blks_tail = &ns->blk, blks_tail = &ns->blk.next;
    kprintf("%s: %s (%s), %lu MiB, %u-byte blocks, %u queue%s, %s%s\n", ns->blk.name, model, serial, nblocks << shift >> 20, ns->blk.block_size,
            n->nio, n->nio == 1 ? "" : "s", n->poll ? "polled" : "MSI-X", n->trim_runs ? ", trim" : "");
}

static void attach(PciDev *d, int index)
{
    Nvme *n = kzalloc(sizeof *n);
    if (!n || !d->bar[0].size || nctrls == countof(ctrls)) return;
    n->pci = d, n->index = index;
    pci_enable(d);
    n->regs = vm_map_mmio(d->bar[0].base, d->bar[0].size, PTE_UC);
    uint64_t cap = r64(n, CAP), ms = ((cap >> 24 & 0xff) + 1) * 500;
    n->stride = 4u << (cap >> 32 & 0xf);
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
    uint32_t want = 1; /* the first queue and the admin queue share the first interrupt, on this processor: the first */
    int nvec = pci_msix_enable(d), vec = nvec > 0 ? irq_alloc(nvme_irq, n) : -1;
    if (vec < 0) n->poll = true;
    else {
        pci_msix_set(d, 0, vec, cpus[0]->apic_id);
        for (; want < (uint32_t)MIN(nvec, ncpu) && atomic_load(&cpus[want]->online) && cpus[want]->apic_id < 255; want++)
            pci_msix_set(d, (int)want, vec, cpus[want]->apic_id);
    }
    if (!queue_init(n, &n->admin, 0)) return;
    w32(n, AQA, (DEPTH - 1) << 16 | (DEPTH - 1));
    w64(n, ASQ, V2P(n->admin.sq)), w64(n, ACQ, V2P(n->admin.cq));
    w32(n, CC, 4 << 20 | 6 << 16 | 1); /* 16-byte completions, 64-byte commands, 4 KiB pages, go */
    if (!wait_ready(n, 1, ms)) {
        kprintf("nvme%d: would not start (status %x)\n", index, r32(n, CSTS));
        return;
    }

    ctrls[nctrls++] = n; /* (the watcher sees it from here on) */
    uint8_t *id = P2V(page_zalloc(0));
    char model[41] = "", serial[21] = "", rev[9] = "";
    Cmd c = {.opc = 6, .prp1 = V2P(id), .cdw10 = 1}; /* identify: the controller */
    if (submit(n, &n->admin, &c, nullptr, "looking at the controller")) return;
    tidy(model, id + 24, 40), tidy(serial, id + 4, 20), tidy(rev, id + 64, 8);
    d->driver = "nvme";
    n->cached = id[525] & 1;
    if (id[520] & 1 << 2) n->trim_runs = BLK_RUNS, n->trim_most = ~0u, n->trim_sum = ~0ull;
    uint32_t want_mem, least_mem, piece;
    memcpy(&want_mem, id + 272, 4), memcpy(&least_mem, id + 276, 4), memcpy(&piece, id + 332, 4);
    lend(n, want_mem, least_mem, piece, id[336] | (uint32_t)id[337] << 8);
    uint64_t max_bytes = id[77] ? PAGE << ((cap >> 48 & 0xf) + id[77]) : ~0ull;
    if (n->trim_runs && r32(n, VS) >= 2 << 16) { /* it may have limits to that, and would have to say so. One that does not know the question has none */
        c = (Cmd){.opc = 6, .prp1 = V2P(id), .cdw10 = 6}; /* identify: the controller, for the commands on blocks */
        memset(id, 0, PAGE);
        if (!submit(n, &n->admin, &c, nullptr, nullptr)) {
            uint32_t most;
            uint64_t sum;
            memcpy(&most, id + 4, 4), memcpy(&sum, id + 8, 8);
            if (id[3]) n->trim_runs = id[3];
            if (most) n->trim_most = most;
            if (sum) n->trim_sum = sum;
        }
    }
    if (!queues_make(n, want)) return;

    uint32_t *list = P2V(page_zalloc(0)), nsids[MAX_NS], nns = 0;
    c = (Cmd){.opc = 6, .prp1 = V2P(list), .cdw10 = 2}; /* identify: the namespaces in use, lowest first */
    if (!submit(n, &n->admin, &c, nullptr, "listing the namespaces"))
        while (nns < MAX_NS && list[nns]) nsids[nns] = list[nns], nns++;
    page_free(V2P(list), 0);
    for (uint32_t i = 0; i < nns; i++) namespace(n, nsids[i], max_bytes, id, model, serial, rev);
    if (!nns) kprintf("nvme%d: %s (%s) has no namespace in use\n", index, model, serial);
    page_free(V2P(id), 0);
}

/* Before the power goes: each controller is told, and given the time it asks for to put away what it keeps in
   memory. A drive that is not told counts an unsafe shutdown and has to find its place again at the next start. */
void nvme_shutdown(void)
{
    for (int i = 0; i < nctrls; i++) {
        Nvme *n = ctrls[i];
        Cmd c = {.opc = 9, .cdw10 = HOST_MEMORY}; /* our memory back first: it puts away what it had in there */
        if (n->lent && !(r32(n, CSTS) & 2) && !submit(n, &n->admin, &c, nullptr, "taking our memory back")) n->lent = false;
        w32(n, CC, (r32(n, CC) & ~(3u << 14)) | 1 << 14);
        uint64_t end = now_ns() + 10000000000;
        while ((r32(n, CSTS) >> 2 & 3) != 2 && now_ns() < end) cpu_relax();
        kprintf((r32(n, CSTS) >> 2 & 3) == 2 ? "nvme%d: shut down\n" : "nvme%d: did not say it had shut down\n", n->index);
    }
}

void nvme_init(void)
{
    int i = 0;
    if (pci_find_class(1, 8, 2, nullptr)) thread_spawn(watcher, nullptr, "nvme", 0);
    for (PciDev *d = nullptr; (d = pci_find_class(1, 8, 2, d));) attach(d, i++);
}
