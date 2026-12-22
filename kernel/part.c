/* Partitions: the GPT of each disk, from its start or, if that copy is not whole, its end. Each partition is a disk of its
   own to whoever reads it, that starts further on. A disk without a table is offered as it is. */
#include "k.h"

typedef struct {
    Blk blk, *of;
    uint64_t start;
} Part;
typedef struct [[gnu::packed]] {
    char sig[8];
    uint32_t rev, size, crc, rsv;
    uint64_t me, other, first, last;
    uint8_t disk[16];
    uint64_t table;
    uint32_t n, esize, tcrc;
} Gpt;
typedef struct {
    uint8_t type[16], id[16];
    uint64_t first, last, flags;
    uint16_t name[36];
} Entry;

static int rw(Blk *b, uint64_t lba, uint32_t n, void *buf, bool write)
{
    Part *p = b->dev;
    return lba + n > b->nblocks ? -1 : p->of->rw(p->of, p->start + lba, n, buf, write);
}
static int pages(Blk *b, uint64_t lba, const uint64_t *pa, uint32_t n, bool write)
{
    Part *p = b->dev;
    return lba + (uint64_t)n * (PAGE / b->block_size) > b->nblocks ? -1 : p->of->pages(p->of, p->start + lba, pa, n, write);
}
static bool begin(Blk *b, uint64_t lba, const uint64_t *pa, uint32_t n, bool write, BlkIo *io)
{
    Part *p = b->dev;
    return lba + (uint64_t)n * (PAGE / b->block_size) <= b->nblocks && p->of->begin(p->of, p->start + lba, pa, n, write, io);
}
static int flush(Blk *b)
{
    Part *p = b->dev;
    return p->of->flush(p->of);
}
static int trim(Blk *b, const BlkRun *r, uint32_t n)
{
    Part *p = b->dev;
    BlkRun *a = kmalloc(MAX(n, 1) * sizeof *a);
    if (!a) return -1;
    int bad = 0;
    for (uint32_t i = 0; i < n; i++) bad |= r[i].count > b->nblocks || r[i].start > b->nblocks - r[i].count, a[i] = (BlkRun){p->start + r[i].start, r[i].count};
    int e = bad ? -1 : p->of->trim(p->of, a, n);
    kfree(a);
    return e;
}
static Blk **add(Blk **tail, Blk *of, int index, uint64_t start, uint64_t n) /* index 0: all of it */
{
    Part *p = kzalloc(sizeof *p);
    if (!p) return tail;
    p->blk = (Blk){.nblocks = n, .block_size = of->block_size, .rw = rw, .pages = pages, .begin = begin, .flush = flush, .dev = p}, p->of = of, p->start = start;
    if (of->trim) p->blk.trim = trim, p->blk.trim_unit = start ? (uint32_t)MIN(of->trim_unit, start & -start) : of->trim_unit; /* (where it starts between two units there is only a smaller one) */
    ksnprintf(p->blk.name, sizeof p->blk.name, index ? "%sp%d" : "%s", of->name, index);
    return *tail = &p->blk, &p->blk.next;
}
/* The table whose header is in block lba, checked, into buf (64 KiB): its entries, or null. */
static Entry *table(Blk *b, uint64_t lba, void *buf, Gpt *h)
{
    uint32_t bs = b->block_size;
    if (b->rw(b, lba, 1, buf, false)) return nullptr;
    memcpy(h, buf, sizeof *h);
    if (memcmp(h->sig, "EFI PART", 8) || h->size < sizeof *h || h->size > bs || h->me != lba) return nullptr;
    memset((char *)buf + 16, 0, 4);
    if (crc32(0, buf, h->size) != h->crc) return nullptr;
    uint64_t len = (uint64_t)h->n * h->esize;
    if (h->esize != sizeof(Entry) || !len || len > 64 * KiB || b->rw(b, h->table, (uint32_t)(UP(len, bs) / bs), buf, false)) return nullptr;
    return crc32(0, buf, len) == h->tcrc ? buf : nullptr;
}
Blk *parts_find(void)
{
    Blk *all = nullptr, **tail = &all;
    uint64_t pa = page_alloc(4);
    void *buf = P2V(pa);
    for (Blk *b = pa ? blks : nullptr; b; b = b->next) {
        Gpt h;
        Entry *e = b->nblocks > 2 ? table(b, 1, buf, &h) : nullptr;
        if (!e && b->nblocks > 2 && (e = table(b, b->nblocks - 1, buf, &h))) kprintf("%s: its partition table is damaged; by the copy at its end\n", b->name);
        if (!e) {
            tail = add(tail, b, 0, 0, b->nblocks);
            continue;
        }
        int n = 0;
        for (uint32_t i = 0; i < h.n; i++) {
            static const uint8_t none[16];
            if (!memcmp(e[i].type, none, 16) || e[i].first > e[i].last || e[i].last >= b->nblocks) continue;
            tail = add(tail, b, (int)i + 1, e[i].first, e[i].last - e[i].first + 1), n++;
        }
        kprintf("%s: %d partitions\n", b->name, n);
    }
    if (pa) page_free(pa, 4);
    return all;
}
