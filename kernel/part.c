/* Partitions: the GPT of each disk, from its start or, if that copy is not whole, its end; or the older kind of table (MBR), as most USB sticks have one. Each partition is a disk of its
   own to whoever reads it, that starts further on; so is all of the disk.

   They are files in /dev, for programs that make volumes and tables. Such a file is the disk itself: a write is with the drive when it returns, and
   there to stay after fsync or when the file is closed. A little of what has been read is kept (`kept`), for programs that read it
   by the word, until somebody writes to the disk. Nobody writes to a disk, or a part of one, that a
   volume is mounted from, and what somebody has open for himself (O_EXCL) is not mounted. When a program has changed a disk's table it says so (BLKRRPART), and
   the disk has other partitions from then on; not while anybody has one of the old ones. */
#include "fs.h"

typedef struct {
    Blk blk, *of;
    uint64_t start;
    bool parted;
    int mounted;
    int writers, claims, unders; /* claims: open to nobody else, as they asked for (O_EXCL), or to swap to; unders: other disks that are made of it */
    int users; /* users: who has it, to whatever end, apart from a mounted volume */
    uint64_t rdev, seq;
    int index, has; /* 0: all of the disk; and that has so many partitions */
} Part;
static Blk *drives;
static uint64_t seqs;
static struct { /* what was read last of disks from which nothing is mounted (a volume's writes are not counted) */
    Mutex lock;
    struct { const Blk *of; uint64_t at, writes, used; uint32_t n; char *b; } a[16];
    uint64_t clock;
} kept;
static void forget(const Blk *of) /* a disk that is gone */
{
    mutex_lock(&kept.lock);
    for (unsigned i = 0; i < countof(kept.a); i++)
        if (kept.a[i].of == of) kept.a[i].of = nullptr;
    mutex_unlock(&kept.lock);
}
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
    if (lba + n > b->nblocks) return -1;
    if (write) atomic_fetch_add(&p->of->writes, 1);
    const int r = p->of->rw(p->of, p->start + lba, n, buf, write);
    if (write) atomic_fetch_add(&p->of->writes, 1); /* (what was read meanwhile may be either) */
    return r;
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
    atomic_fetch_add(&p->of->writes, 1);
    int e = bad ? -1 : p->of->trim(p->of, a, n);
    atomic_fetch_add(&p->of->writes, 1);
    kfree(a);
    return e;
}
static Blk **add(Blk **tail, Blk *of, int index, uint64_t start, uint64_t n, uint64_t rdev /* or 0: the next */) /* a partition; index 0: all of the disk */
{
    static uint32_t minor;
    Part *p = kzalloc(sizeof *p);
    if (!p) return tail;
    p->blk = (Blk){.nblocks = n, .block_size = of->block_size, .rw = rw, .pages = pages, .begin = begin, .flush = flush, .dev = p, .from = of->from}, p->of = of, p->start = start, p->index = index, p->rdev = rdev ? rdev : DEV(BLK_MAJOR, minor), minor += !rdev;
    if (!index) p->seq = ++seqs;
    p->blk.ro = of->ro;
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
/* The older table, in the first block: four partitions, of which one may be a chain of more (from number 5 on). How many; or -1: there is no such table. */
static int mbr(Blk *b, uint8_t *t, Blk ***tail)
{
    int n = 0, next = 5;
    if (b->rw(b, 0, 1, t, false) || t[510] != 0x55 || t[511] != 0xaa) return -1;
    struct { uint32_t type, start, count; } e[4];
    for (int i = 0; i < 4; i++) {
        const uint8_t *p = t + 446 + 16 * i;
        if (p[0] & 0x7f) return -1; /* (a volume's first block, which ends in the same way) */
        e[i].type = p[4], memcpy(&e[i].start, p + 8, 4), memcpy(&e[i].count, p + 12, 4);
        if (e[i].type == 0xee) return -1; /* it says that there is a GPT, and there was none */
        if (e[i].type && e[i].count && (!e[i].start || (uint64_t)e[i].start + e[i].count > b->nblocks)) return -1;
    }
    for (int i = 0; i < 4; i++) {
        const bool more = e[i].type == 5 || e[i].type == 0xf || e[i].type == 0x85;
        if (!e[i].type || !e[i].count) continue;
        *tail = add(*tail, b, i + 1, e[i].start, more ? MIN(e[i].count, 2) : e[i].count, 0), n++; /* (of the chain only its first link is a disk, as on Linux) */
        for (uint64_t at = e[i].start, left = 64; more && left--;) {
            if (b->rw(b, at, 1, t, false) || t[510] != 0x55 || t[511] != 0xaa) break;
            uint32_t start, count, on;
            memcpy(&start, t + 446 + 8, 4), memcpy(&count, t + 446 + 12, 4), memcpy(&on, t + 462 + 8, 4);
            if (t[446 + 4] && count && start && at + start + count <= b->nblocks) *tail = add(*tail, b, next++, at + start, count, 0), n++;
            if (!t[462 + 4] || !on || (uint64_t)e[i].start + on >= b->nblocks) break;
            at = (uint64_t)e[i].start + on;
        }
    }
    return n;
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
    const int old = !e && pa && b->nblocks > 2 ? mbr(b, buf, &tail) : -1;
    if (old > 0) n = old;
    for (uint32_t i = 0; e && i < h.n; i++) {
        static const uint8_t none[16];
        if (!memcmp(e[i].type, none, 16) || e[i].first > e[i].last || e[i].last >= b->nblocks) continue;
        tail = add(tail, b, (int)i + 1, e[i].first, e[i].last - e[i].first + 1, 0), n++;
    }
    *tail = rest;
    const bool any = e || old > 0;
    if ((any || w->parted) && !(any && w->parted && n == w->has)) kprintf("%s: %d partitions\n", b->name, n);
    w->parted = any, w->has = n;
    for (Blk *p = whole->next; p != rest; p = p->next) ((Part *)p->dev)->seq = w->seq;
    if (pa) page_free(pa, 4);
}
void parts_find(void)
{
    Blk **tail = &drives;
    for (Blk *b = blks; b; b = b->next) {
        Blk **whole = tail;
        tail = add(tail, b, 0, 0, b->nblocks, 0);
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
long part_rescan(Blk *whole)
{
    Part *w = whole->dev;
    if (w->index) return -EINVAL;
    long r = 0;
    mutex_lock(&taking);
    for (Blk *b = whole->next; b && ((Part *)b->dev)->of == w->of; b = b->next)
        if (((Part *)b->dev)->mounted || ((Part *)b->dev)->users) r = -EBUSY;
    if (!r) {
        for (Blk *b; (b = whole->next) && ((Part *)b->dev)->of == w->of;) fs_disk(b, ((Part *)b->dev)->rdev, true, ""), whole->next = b->next, kfree(b->dev);
        scan(whole);
        for (Blk *b = whole->next; b && ((Part *)b->dev)->of == w->of; b = b->next) fs_disk(b, ((Part *)b->dev)->rdev, false, "");
    }
    mutex_unlock(&taking);
    return r;
}
const Blk *part_whole(const Blk *b, int *index, uint64_t *start)
{
    const Part *p = b->dev;
    return *index = p->index, *start = p->start, p->of;
}
Blk *disk_new(Blk *of, uint64_t rdev)
{
    mutex_lock(&taking);
    Blk **tail = &drives;
    while (*tail) tail = &(*tail)->next;
    add(tail, of, 0, 0, of->nblocks, rdev);
    Blk *b = *tail;
    if (b) fs_disk(b, rdev, false, "");
    mutex_unlock(&taking);
    return b;
}
bool disk_gone(Blk *b, const char *more)
{
    Part *p = b->dev;
    mutex_lock(&taking);
    bool free = true;
    for (Blk *o = b; o && ((Part *)o->dev)->of == p->of; o = o->next) free &= !((Part *)o->dev)->mounted && !((Part *)o->dev)->users;
    if (free) {
        Blk **at = &drives;
        while (*at != b) at = &(*at)->next;
        for (Blk *o; (o = b->next) && ((Part *)o->dev)->of == p->of;) fs_disk(o, ((Part *)o->dev)->rdev, true, ""), b->next = o->next, kfree(o->dev);
        fs_disk(b, p->rdev, true, more), *at = b->next;
        forget(p->of), kfree(p);
    }
    mutex_unlock(&taking);
    return free;
}
void disk_size(Blk *b)
{
    Part *p = b->dev;
    mutex_lock(&taking);
    if (b->nblocks != p->of->nblocks) p->seq = ++seqs;
    b->nblocks = p->of->nblocks, b->block_size = p->of->block_size, b->ro = p->of->ro, b->trim = p->of->trim ? trim : nullptr, b->trim_unit = p->of->trim_unit;
    atomic_fetch_add(&p->of->writes, 1);
    mutex_unlock(&taking);
}
int part_users(const Blk *b)
{
    int n = 0;
    mutex_lock(&taking);
    for (const Blk *o = b; o && ((const Part *)o->dev)->of == ((const Part *)b->dev)->of; o = o->next) n += ((const Part *)o->dev)->users + ((const Part *)o->dev)->mounted;
    mutex_unlock(&taking);
    return n;
}
uint64_t part_rdev(const Blk *b) { return ((const Part *)b->dev)->rdev; }
uint64_t part_seq(const Blk *b) { return ((const Part *)b->dev)->seq; }
bool part_parted(const Blk *b) { return ((const Part *)b->dev)->parted; }
bool part_take(Blk *b, int how)
{
    Part *p = b->dev;
    bool free = true;
    mutex_lock(&taking);
    for (Blk *o = drives; o; o = o->next) {
        const Part *q = o->dev;
        if (q->of != p->of || q->start >= p->start + b->nblocks || p->start >= q->start + o->nblocks) continue;
        if (how != TAKE_WRITE && (q->mounted || q->claims || (how != TAKE_UNDER && q->unders))) free = false;
    }
    if (free) *(how == TAKE_WRITE ? &p->writers : how == TAKE_CLAIM ? &p->claims : how == TAKE_UNDER ? &p->unders : &p->mounted) += 1;
    if (free && (how == TAKE_MOUNT || how == TAKE_UNDER)) atomic_fetch_add(&p->of->nmounted, 1); /* (what is written to it that way does not count its writes) */
    mutex_unlock(&taking);
    return free;
}
void part_leave(Blk *b, int how)
{
    Part *p = b->dev;
    mutex_lock(&taking);
    *(how == TAKE_WRITE ? &p->writers : how == TAKE_CLAIM ? &p->claims : how == TAKE_UNDER ? &p->unders : &p->mounted) -= 1;
    if (how == TAKE_MOUNT || how == TAKE_UNDER) atomic_fetch_add(&p->of->writes, 1), atomic_fetch_sub(&p->of->nmounted, 1);
    Blk *of = !p->users && !p->mounted ? p->of : nullptr;
    mutex_unlock(&taking);
    if (of && of->idle) of->idle(of);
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
    Part *p = b->dev;
    Blk *of = !--p->users && !p->mounted ? p->of : nullptr;
    mutex_unlock(&taking);
    if (of && of->idle) of->idle(of);
}
static uint64_t size_of(const Blk *b) { return b->nblocks * b->block_size; }
uint64_t blk_size(const File *f) { return size_of(f->priv); }
/* Some of the disk, from there or from what is kept: how many bytes, or 0: not this way. */
static long read_kept(Blk *b, uint64_t buf, uint64_t n, uint64_t off)
{
    enum { ORDER = 4, SIZE = PAGE << ORDER };
    Blk *of = ((Part *)b->dev)->of;
    if (n > SIZE / 2 || atomic_load(&of->nmounted)) return 0;
    const uint64_t at = ((Part *)b->dev)->start * b->block_size + off, from = DOWN(at, SIZE), now = atomic_load(&of->writes);
    unsigned k = 0;
    mutex_lock(&kept.lock);
    for (unsigned i = 0; i < countof(kept.a); i++) {
        if (kept.a[i].of == of && kept.a[i].at == from && kept.a[i].writes == now) {
            k = i;
            break;
        }
        if (kept.a[i].used < kept.a[k].used) k = i;
    }
    typeof(kept.a[0]) *e = &kept.a[k];
    if (e->of != of || e->at != from || e->writes != now) {
        const uint64_t pa = e->b ? V2P(e->b) : page_alloc(ORDER);
        const uint32_t some = (uint32_t)MIN(SIZE, size_of(of) - from);
        if (pa) e->b = P2V(pa);
        e->of = pa && !of->rw(of, from / of->block_size, some / of->block_size, e->b, false) ? of : nullptr;
        e->at = from, e->writes = now, e->n = some;
    }
    e->used = ++kept.clock;
    const uint64_t c = e->of ? MIN(n, from + e->n - at) : 0;
    const long r = c && copy_out(buf, e->b + (at - from), c) ? -EFAULT : (long)c;
    mutex_unlock(&kept.lock);
    return r;
}
static bool in_use(Blk *b) /* a volume is mounted from there: nobody writes to it but that */
{
    const Part *p = b->dev;
    if (!atomic_load(&p->of->nmounted)) return false;
    bool r = false;
    mutex_lock(&taking);
    for (Blk *o = drives; o && !r; o = o->next) {
        const Part *q = o->dev;
        r = q->of == p->of && q->mounted && q->start < p->start + b->nblocks && p->start < q->start + o->nblocks;
    }
    mutex_unlock(&taking);
    return r;
}
static long blk_rw(File *f, uint64_t buf, uint64_t n, uint64_t off, bool write)
{
    enum { ORDER = 6 }; /* so much at a time */
    Blk *b = f->priv;
    uint64_t bs = b->block_size, done = 0, pa;
    if (write && b->ro) return -EPERM;
    if (write && in_use(b) && (mounts_reap(), in_use(b))) return -EBUSY;
    if (off >= size_of(b)) return write && n ? -ENOSPC : 0;
    n = MIN(n, size_of(b) - off);
    if (!write && !(f->flags & 0x4000 /* O_DIRECT */)) {
        long r = read_kept(b, buf, n, off);
        if (r) return r > 0 && (uint64_t)r < n && (n = (uint64_t)blk_rw(f, buf + (uint64_t)r, n - (uint64_t)r, off + (uint64_t)r, false), (long)n > 0) ? r + (long)n : r;
    }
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
static long zeroes(Blk *b, uint64_t at, uint64_t n)
{
    enum { ORDER = 5 };
    const uint32_t most = (uint32_t)((PAGE << ORDER) / b->block_size);
    uint64_t pa = page_zalloc(ORDER);
    long r = pa ? 0 : -ENOMEM;
    for (uint32_t k; n && !r; at += k, n -= k) {
        k = (uint32_t)MIN(n, most);
        r = b->rw(b, at, k, P2V(pa), true) ? -EIO : atomic_load(&this_thread()->attention) & ATT_KILL ? -EINTR : 0;
    }
    if (pa) page_free(pa, ORDER);
    return r;
}
static long blk_ioctl(File *f, uint64_t what, uint64_t arg)
{
    long r;
    Blk *b = f->priv;
    uint64_t v = size_of(b);
    Blk *of = ((Part *)b->dev)->of;
    if (of->ioctl && ((r = of->ioctl(of, f, (uint32_t)what, arg)) != -ENOTTY)) return r;
    switch ((uint32_t)what) {
    case 0x80081272: break;                    /* BLKGETSIZE64 */
    case 0x1260: v /= 512; break;              /* BLKGETSIZE */
    case 0x80081280: v = part_seq(b); break;     /* BLKGETDISKSEQ: udev wants to know that it is still the same disk */
    case 0x1268: case 0x127b: v = b->block_size; return copy_out(arg, &v, 4) ? -EFAULT : 0; /* BLKSSZGET, BLKPBSZGET */
    case 0x125e: return copy_out(arg, &(int){b->ro}, 4);           /* BLKROGET */
    case 0x127a: return copy_out(arg, &(int){0}, 4);              /* BLKALIGNOFF */
    case 0x127e: return copy_out(arg, &(uint16_t){0}, 2);         /* BLKROTATIONAL */
    case 0x1263: case 0x1265: v = b->ahead ? b->ahead - 1 : 256; break;  /* BLKRAGET, BLKFRAGET: how much is read ahead is not to be chosen, but what was asked for is told */
    case 0x1262: case 0x1264: return can(CAP_SYS_ADMIN) ? b->ahead = (uint32_t)MIN(arg, 1u << 30) + 1, 0 : -EACCES;
    case 0x1278: case 0x1279: return copy_out(arg, &(uint32_t){PAGE}, 4); /* BLKIOMIN, BLKIOOPT */
    case 0x1267: return copy_out(arg, &(uint16_t){2560}, 2);      /* BLKSECTGET */
    case 0x125f: return part_rescan(b);            /* BLKRRPART */
    case 0x1277: case 0x127d: case 0x127f: { /* BLKDISCARD, BLKSECDISCARD (nobody promises that here), BLKZEROOUT */
        uint64_t a[2];
        if (!(f->flags & 3)) return -EBADF;
        if (copy_in(a, arg, sizeof a)) return -EFAULT;
        if (b->ro) return -EPERM;
        if (in_use(b)) return -EBUSY;
        if (a[0] % b->block_size || a[1] % b->block_size || !a[1] || a[0] + a[1] < a[0] || a[0] + a[1] > size_of(b)) return -EINVAL;
        if ((uint32_t)what == 0x127f) return zeroes(b, a[0] / b->block_size, a[1] / b->block_size);
        return (uint32_t)what == 0x1277 && b->trim ? b->trim(b, &(BlkRun){a[0] / b->block_size, a[1] / b->block_size}, 1) ? -EIO : 0 : -EOPNOTSUPP;
    }
    case 0x127c: return copy_out(arg, &(int){0}, 4); /* BLKDISCARDZEROES */
    case 0x1261: return flush(b) ? -EIO : 0;   /* BLKFLSBUF */
    default: return -ENOTTY;
    }
    return copy_out(arg, &v, 8) ? -EFAULT : 0;
}
static void blk_close(File *f)
{
    if (!f->priv) return;
    if (f->only) part_leave(f->priv, TAKE_CLAIM);
    if (f->flags & 3) flush(f->priv), part_leave(f->priv, TAKE_WRITE);
    part_put(f->priv);
}
const FileOps blk_ops = {.seek = true, .read = blk_read, .write = blk_write, .ioctl = blk_ioctl, .close = blk_close};
long blk_open(File *f, bool only /* O_EXCL */)
{
    Blk *b = part_get(f->node->rdev);
    if (!b) return -ENXIO;
    const bool writes = f->flags & 3;
    if (writes) part_take(b, TAKE_WRITE);
    if (only && (mounts_reap() /* (a volume that the last one to have it has just let go of) */, !part_take(b, TAKE_CLAIM))) {
        if (writes) part_leave(b, TAKE_WRITE);
        return part_put(b), -EBUSY;
    }
    f->priv = b, f->only = only;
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
