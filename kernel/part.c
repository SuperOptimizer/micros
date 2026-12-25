/* Partitions: the GPT of each disk, from its start or, if that copy is not whole, its end. Each partition is a disk of its
   own to whoever reads it, that starts further on; so is all of the disk.

   They are files in /dev, for programs that make volumes and tables. Such a file is the disk itself: nothing of it is kept in memory, and a write
   is with the drive when it returns, and there to stay after fsync or when the file is closed. Nobody writes to a disk, or a part of one, that a
   volume is mounted from, and what somebody has open to write is not mounted. When a program has changed a disk's table it says so (BLKRRPART), and
   the disk has other partitions from then on; not while anybody has one of the old ones. */
#include "fs.h"

typedef struct {
    Blk blk, *of;
    uint64_t start;
    bool parted, mounted;
    int writers, users; /* users: who has it, to whatever end, apart from a mounted volume */
    uint64_t rdev;
    int index, has; /* 0: all of the disk; and that has so many partitions */
} Part;
static Blk *drives;
static Mutex taking; /* the list, and who has what of it; before `tree` */
static Mutex edges;  /* who changes less than a block reads it first, and nobody may change the rest of it meanwhile */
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
static Blk **add(Blk **tail, Blk *of, int index, uint64_t start, uint64_t n) /* a partition; index 0: all of the disk */
{
    static uint32_t minor;
    Part *p = kzalloc(sizeof *p);
    if (!p) return tail;
    p->blk = (Blk){.nblocks = n, .block_size = of->block_size, .rw = rw, .pages = pages, .begin = begin, .flush = flush, .dev = p, .from = of->from}, p->of = of, p->start = start, p->index = index, p->rdev = DEV(BLK_MAJOR, minor), minor++;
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
/* The partitions of `whole`, by the table that is on it now, into the list after it. */
static void scan(Blk *whole)
{
    Part *w = whole->dev;
    Blk *b = w->of, *rest = whole->next, **tail = &whole->next;
    uint64_t pa = page_alloc(4);
    void *buf = P2V(pa);
    Gpt h;
    Entry *e = pa && b->nblocks > 2 ? table(b, 1, buf, &h) : nullptr;
    if (!e && pa && b->nblocks > 2 && (e = table(b, b->nblocks - 1, buf, &h))) kprintf("%s: its partition table is damaged; by the copy at its end\n", b->name);
    int n = 0;
    for (uint32_t i = 0; e && i < h.n; i++) {
        static const uint8_t none[16];
        if (!memcmp(e[i].type, none, 16) || e[i].first > e[i].last || e[i].last >= b->nblocks) continue;
        tail = add(tail, b, (int)i + 1, e[i].first, e[i].last - e[i].first + 1), n++;
    }
    *tail = rest;
    if ((e || w->parted) && !(e && w->parted && n == w->has)) kprintf("%s: %d partitions\n", b->name, n);
    w->parted = e, w->has = n;
    if (pa) page_free(pa, 4);
}
void parts_find(void)
{
    Blk **tail = &drives;
    for (Blk *b = blks; b; b = b->next) {
        Blk **whole = tail;
        tail = add(tail, b, 0, 0, b->nblocks);
        if (*whole) scan(*whole);
        while (*tail) tail = &(*tail)->next;
    }
}
Blk *parts_first(void) { return drives; }
void parts_each(void (*f)(Blk *b, uint64_t rdev, void *arg), void *arg)
{
    mutex_lock(&taking);
    for (Blk *b = drives; b; b = b->next) f(b, ((Part *)b->dev)->rdev, arg);
    mutex_unlock(&taking);
}
static long rescan(Blk *whole)
{
    Part *w = whole->dev;
    if (w->index) return -EINVAL;
    long r = 0;
    mutex_lock(&taking);
    for (Blk *b = whole->next; b && ((Part *)b->dev)->of == w->of; b = b->next)
        if (((Part *)b->dev)->mounted || ((Part *)b->dev)->users) r = -EBUSY;
    if (!r) {
        for (Blk *b; (b = whole->next) && ((Part *)b->dev)->of == w->of;) fs_disk(b, ((Part *)b->dev)->rdev, true), whole->next = b->next, kfree(b->dev);
        scan(whole);
        for (Blk *b = whole->next; b && ((Part *)b->dev)->of == w->of; b = b->next) fs_disk(b, ((Part *)b->dev)->rdev, false);
    }
    mutex_unlock(&taking);
    return r;
}
const Blk *part_whole(const Blk *b, int *index, uint64_t *start)
{
    const Part *p = b->dev;
    return *index = p->index, *start = p->start, p->of;
}
bool part_parted(const Blk *b) { return ((const Part *)b->dev)->parted; }
bool part_take(Blk *b, bool mount)
{
    Part *p = b->dev;
    bool free = true;
    mutex_lock(&taking);
    for (Blk *o = drives; o; o = o->next) {
        Part *q = o->dev;
        if (q->of == p->of && q->start < p->start + b->nblocks && p->start < q->start + o->nblocks && (q->mounted || (mount && q->writers))) free = false;
    }
    if (free && mount) p->mounted = true;
    else if (free) p->writers++;
    mutex_unlock(&taking);
    return free;
}
void part_leave(Blk *b, bool mount)
{
    Part *p = b->dev;
    mutex_lock(&taking);
    if (mount) p->mounted = false;
    else p->writers--;
    mutex_unlock(&taking);
}

/* ---- as files ---- */

Blk *part_get(uint64_t rdev)
{
    mutex_lock(&taking);
    Blk *b = drives;
    while (b && ((Part *)b->dev)->rdev != rdev) b = b->next;
    if (b) ((Part *)b->dev)->users++;
    mutex_unlock(&taking);
    return b;
}
void part_put(Blk *b)
{
    mutex_lock(&taking);
    ((Part *)b->dev)->users--;
    mutex_unlock(&taking);
}
static uint64_t size_of(const Blk *b) { return b->nblocks * b->block_size; }
static long blk_rw(File *f, uint64_t buf, uint64_t n, uint64_t off, bool write)
{
    enum { ORDER = 6 }; /* so much at a time */
    Blk *b = f->priv;
    uint64_t bs = b->block_size, done = 0, pa;
    if (off >= size_of(b)) return write && n ? -ENOSPC : 0;
    n = MIN(n, size_of(b) - off);
    if (!(pa = page_alloc(ORDER))) return -ENOMEM;
    char *t = P2V(pa);
    long r = 0;
    while (done < n && !r) {
        uint64_t at = off + done, o = at % bs, c = MIN(n - done, (PAGE << ORDER) - o), all = UP(o + c, bs);
        bool part = write && (o || c % bs);
        if (part) mutex_lock(&edges);
        if ((!write || part) && b->rw(b, at / bs, (uint32_t)(all / bs), t, false)) r = -EIO;
        if (!r && (write ? copy_in(t + o, buf + done, c) : copy_out(buf + done, t + o, c))) r = -EFAULT;
        if (!r && write && b->rw(b, at / bs, (uint32_t)(all / bs), t, true)) r = -EIO;
        if (part) mutex_unlock(&edges);
        if (!r) done += c;
    }
    page_free(pa, ORDER);
    return done ? (long)done : r;
}
static long blk_read(File *f, uint64_t buf, uint64_t n, uint64_t off) { return blk_rw(f, buf, n, off, false); }
static long blk_write(File *f, uint64_t buf, uint64_t n, uint64_t off)
{
    long r = blk_rw(f, buf, n, off, true);
    return r > 0 && (f->flags & 0x1000 /* O_DSYNC */) && flush(f->priv) ? -EIO : r;
}
static uint64_t seq_of(Blk *b) /* the disk's number, also for its partitions: as /sys has it (sysdev.c) */
{
    uint64_t r = 0;
    mutex_lock(&taking);
    for (Blk *d = parts_first(); d; d = d->next)
        if (!((Part *)d->dev)->index && ((Part *)d->dev)->of == ((Part *)b->dev)->of) r = (((Part *)d->dev)->rdev & 0xff) + 1;
    mutex_unlock(&taking);
    return r;
}
static long blk_ioctl(File *f, uint64_t what, uint64_t arg)
{
    Blk *b = f->priv;
    uint64_t v = size_of(b);
    switch ((uint32_t)what) {
    case 0x80081272: break;                    /* BLKGETSIZE64 */
    case 0x1260: v /= 512; break;              /* BLKGETSIZE */
    case 0x80081280: v = seq_of(b); break;     /* BLKGETDISKSEQ: udev wants to know that it is still the same disk */
    case 0x1268: case 0x127b: v = b->block_size; return copy_out(arg, &v, 4) ? -EFAULT : 0; /* BLKSSZGET, BLKPBSZGET */
    case 0x125e: case 0x127a: return copy_out(arg, &(int){0}, 4); /* BLKROGET, BLKALIGNOFF */
    case 0x127e: return copy_out(arg, &(uint16_t){0}, 2);         /* BLKROTATIONAL */
    case 0x1263: case 0x1265: v = b->ahead ? b->ahead - 1 : 256; break;  /* BLKRAGET, BLKFRAGET: how much is read ahead is not to be chosen, but what was asked for is told */
    case 0x1262: case 0x1264: return can(CAP_SYS_ADMIN) ? b->ahead = (uint32_t)MIN(arg, 1u << 30) + 1, 0 : -EACCES;
    case 0x1278: case 0x1279: return copy_out(arg, &(uint32_t){PAGE}, 4); /* BLKIOMIN, BLKIOOPT */
    case 0x1267: return copy_out(arg, &(uint16_t){2560}, 2);      /* BLKSECTGET */
    case 0x125f: return rescan(b);             /* BLKRRPART */
    case 0x1261: return flush(b) ? -EIO : 0;   /* BLKFLSBUF */
    default: return -ENOTTY;
    }
    return copy_out(arg, &v, 8) ? -EFAULT : 0;
}
static void blk_close(File *f)
{
    if (!f->priv) return;
    if (f->flags & 3) flush(f->priv), part_leave(f->priv, false);
    part_put(f->priv);
}
const FileOps blk_ops = {.seek = true, .read = blk_read, .write = blk_write, .ioctl = blk_ioctl, .close = blk_close};
long blk_open(File *f)
{
    Blk *b = part_get(f->node->rdev);
    if (!b) return -ENXIO;
    if ((f->flags & 3) && !part_take(b, false)) {
        part_put(b);
        return -EBUSY;
    }
    f->priv = b;
    f->node->size = b->nblocks * b->block_size; /* (mknod did not know) */
    return 0;
}
long blk_sync(const Node *n)
{
    Blk *b = part_get(n->rdev);
    long r = b && flush(b) ? -EIO : 0;
    if (b) part_put(b);
    return r;
}
