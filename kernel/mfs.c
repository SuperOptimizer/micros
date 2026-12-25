/* Volumes: the file system on a disk (include/mfs.h says what is where). All there is to know of a volume but the files'
   data is in memory from the start: its directories are part of the one tree, its files' places on the disk hang
   from their nodes, and what is free is a bit a block. On the disk the same is one log, which is read once, when the
   volume is found.

   Whoever changes something adds records to `pend`; vol_commit writes them, all that there are, as one change: after a
   crash the volume is as some commit left it. The order that makes this true: data is on the disk before the records
   that name it are written, and blocks that were given up are given out again only once the records that say so are on the disk.

   At the start volumes are found on every partition and on disks without partitions, by their own mark, and put at /LABEL; nothing
   else on a disk is touched, and mounting writes nothing. mount=off on the command line leaves them alone, mount=all has ext4 (ext4.c) found as well. Later they come and go by mount(2)
   and umount2(2). A volume goes only when nobody has anything of it open or is in it, and then all of it is on the disk first.
   trim=SECONDS is how long blocks have been free when the disk is told, trim=off that it is not;
   trim=SECONDS:MS, for the tests, makes every disk take at least that long for a trim. */
#include "vol.h"

Vol *vols;
RwLock vols_lock;
static Mutex mounting; /* one volume comes or goes at a time; before all other locks */
static struct {
    Spin lock;
    WaitQ wait;
    bool work;
    uint64_t delay, slow;
} trimmer;

bool runs_add(Runs *r, uint64_t start, uint64_t count, bool join)
{
    if (join && r->n && r->a[r->n - 1].start + r->a[r->n - 1].count == start) {
        r->a[r->n - 1].count += count;
        return true;
    }
    if (r->n == r->cap) {
        uint32_t c = MAX(2 * r->cap, 16);
        BlkRun *a = kmalloc(c * sizeof *a);
        if (!a) return false;
        if (r->n) memcpy(a, r->a, r->n * sizeof *a);
        kfree(r->a), r->a = a, r->cap = c;
    }
    r->a[r->n++] = (BlkRun){start, count};
    return true;
}
static void failed(Vol *v, const char *why)
{
    if (!atomic_exchange(&v->failed, true)) kprintf("%s: %s: nothing more is written to it\n", v->name, why);
}

/* ---- blocks ---- */

uint32_t next_bit(const uint64_t *bits, uint32_t from, bool set) /* the first from `from` on that is set, or clear; or GROUP */
{
    for (uint32_t i = from / 64; i < GROUP / 64; i++) {
        uint64_t w = set ? bits[i] : ~bits[i];
        if (i == from / 64) w &= ~0ull << from % 64;
        if (w) return i * 64 + (uint32_t)__builtin_ctzll(w);
    }
    return GROUP;
}
bool put_bits(uint64_t *bits, uint32_t from, uint32_t n, bool set) /* false: some of them were so already */
{
    bool ok = true;
    for (uint32_t i = from, k; i < from + n; i += k) {
        k = MIN(64 - i % 64, from + n - i);
        uint64_t m = (k == 64 ? ~0ull : (1ull << k) - 1) << i % 64;
        if (set ? bits[i / 64] & m : ~bits[i / 64] & m) ok = false;
        set ? (bits[i / 64] |= m) : (bits[i / 64] &= ~m);
    }
    return ok;
}
static uint64_t *new_bits(void)
{
    uint64_t pa = page_zalloc(0);
    return pa ? P2V(pa) : nullptr;
}
static bool mark(Vol *v, uint64_t at, uint64_t count, bool used) /* false: some of them were so already */
{
    bool ok = true;
    while (count) {
        Group *g = &v->p->g[at / GROUP];
        uint32_t o = at % GROUP, n = (uint32_t)MIN(count, GROUP - o);
        if (!g->bits && !(g->bits = new_bits())) return failed(v, "no memory for its map of blocks"), false;
        ok &= put_bits(g->bits, o, n, used);
        if (!used && v->p->tell && !g->stale) g->stale = new_bits(); /* (no memory: it is not told, then) */
        if (g->stale) put_bits(g->stale, o, n, !used);
        if (used) g->nfree -= n, atomic_fetch_sub(&v->nfree, n);
        else g->nfree += n, g->most = GROUP, atomic_fetch_add(&v->nfree, n);
        at += n, count -= n;
    }
    if (!used && v->p->tell) {
        uint64_t f = spin_lock(&trimmer.lock);
        trimmer.work = true;
        wq_wake(&trimmer.wait, 1);
        spin_unlock(&trimmer.lock, f);
    }
    return ok;
}
static uint64_t free_from(Vol *v, uint64_t at, uint64_t want) /* how many are free from there on, up to want */
{
    uint64_t n = 0;
    while (n < want && at + n < v->nblocks) {
        Group *g = &v->p->g[(at + n) / GROUP];
        uint32_t o = (at + n) % GROUP, e = g->bits ? next_bit(g->bits, o, true) : GROUP;
        n += e - o;
        if (e < GROUP) break;
    }
    return MIN(MIN(n, want), v->nblocks - at);
}
uint64_t vol_alloc(Vol *v, uint64_t goal, uint64_t want, uint64_t *got)
{
    VolPrivate *p = v->p;
    uint64_t at = 0, ng = (v->nblocks + GROUP - 1) / GROUP;
again:
    if (goal && goal < v->nblocks && (*got = free_from(v, goal, want))) at = goal;
    if (!at && p->cursor < v->nblocks && (*got = free_from(v, p->cursor, want)) == want) at = p->cursor;
    for (uint64_t i = 0, need = MIN(want, GROUP); !at && i < ng; i++) { /* the first run that is long enough, from where the last one was */
        uint64_t k = (p->cursor / GROUP + i) % ng;
        Group *g = &p->g[k];
        if (g->nfree < need || g->most < need) continue;
        uint32_t most = 0;
        for (uint32_t a = g->bits ? next_bit(g->bits, 0, false) : 0, e; a < GROUP && !at; a = next_bit(g->bits, e, false)) {
            e = g->bits ? next_bit(g->bits, a, true) : GROUP;
            most = MAX(most, e - a);
            if (e - a >= need) at = k * GROUP + a;
            if (!g->bits) break;
        }
        if (!at) g->most = most;
        else *got = free_from(v, at, want);
    }
    if (!at && p->held) { /* there will be more in a moment */
        mutex_unlock(&v->lock);
        mutex_lock(&p->trimming), mutex_unlock(&p->trimming);
        mutex_lock(&v->lock);
        goto again;
    }
    if (!at) { /* there is none: the longest there is */
        Group *best = nullptr;
        for (uint64_t k = 0; k < ng; k++)
            if (p->g[k].nfree && (!best || MIN(p->g[k].most, p->g[k].nfree) > MIN(best->most, best->nfree))) best = &p->g[k];
        if (!best) return *got = 0;
        uint32_t most = 0, from = 0;
        for (uint32_t a = next_bit(best->bits, 0, false), e; a < GROUP; a = next_bit(best->bits, e, false)) {
            e = next_bit(best->bits, a, true);
            if (e - a > most) most = e - a, from = a;
        }
        best->most = most;
        at = (uint64_t)(best - p->g) * GROUP + from, *got = MIN(most, want);
    }
    mark(v, at, *got, true);
    if (at != goal) p->cursor = at + *got;
    return at;
}
uint64_t vol_room(Vol *v, uint64_t at, uint64_t before, uint64_t want, uint64_t *got)
{
    if (at % v->clu) return *got = MIN(want, v->clu - at % v->clu), before + 1; /* it has them already */
    uint64_t b = vol_alloc(v, before ? before + 1 : 0, UP(want, v->clu), got);
    return *got = MIN(*got, want), b;
}
static BlkRun whole(const Vol *v, uint64_t at, uint64_t count) /* what is free without these blocks at a file's end */
{
    if (at >= FAT_ODD) return (BlkRun){at, count};
    const uint64_t a = UP(at, v->clu), e = UP(at + count, v->clu);
    return (BlkRun){a, e - a};
}
void vol_unalloc(Vol *v, uint64_t at, uint64_t count)
{
    const BlkRun r = whole(v, at, count);
    mark(v, r.start, r.count, false);
}
static void give_up(Vol *v, uint64_t at, uint64_t count) /* free once what is in pend is on the disk */
{
    const BlkRun r = whole(v, at, count);
    if (!v->loading && r.count && !runs_add(&v->p->frees, r.start, r.count, true)) failed(v, "no memory");
}
bool vol_frees(Vol *v)
{
    mutex_lock(&v->lock);
    bool r = v->p->frees.n || v->p->freeing;
    mutex_unlock(&v->lock);
    return r;
}

/* ---- telling the disk what is free ----

   A drive that knows which blocks hold nothing has more room to work in. What becomes free is marked stale, and told of some seconds later, by
   when much of it lies together, and some has been given out again and is none of the drive's business. A block becomes free only when the disk
   has the change that says so, so no start after a power cut ever finds one that it needs trimmed. While the drive is at it the blocks are
   nobody's to have: what is written to one before the trim is done could be lost with what was there before. */

/* Runs of stale blocks (all: of free ones) in group k from *at to end, taken: how many. A stale one is told of with the free ones round it, as
   far as the drive's unit goes; if some of the unit is in use it stays stale until that is free as well. */
static uint32_t gather(Vol *v, uint64_t k, uint32_t *at, uint32_t end, uint64_t least, bool all, BlkRun *runs)
{
    VolPrivate *p = v->p;
    Group *g = &p->g[k];
    uint32_t n = 0, unit = p->unit, a = *at;
    if ((!all && !g->stale) || (!g->bits && !(g->bits = new_bits()))) a = end;
    while (n < BLK_RUNS && a < end && (a = all ? next_bit(g->bits, a, false) : next_bit(g->stale, a, true)) < end) {
        uint32_t e = MIN(all ? next_bit(g->bits, a, true) : next_bit(g->stale, a, false), end);
        uint32_t lo = UP(a, unit), hi = DOWN(e, unit);
        if (!all && next_bit(g->bits, DOWN(a, unit), true) >= a) lo = DOWN(a, unit);
        if (!all && next_bit(g->bits, e, true) >= UP(e, unit)) hi = UP(e, unit);
        if (hi > lo && hi - lo >= least) {
            put_bits(g->bits, lo, hi - lo, true), g->nfree -= hi - lo, p->held += hi - lo;
            if (g->stale) put_bits(g->stale, lo, hi - lo, false);
            runs[n++] = (BlkRun){k * GROUP + lo, hi - lo};
        }
        a = MAX(e, hi);
    }
    *at = a;
    return n;
}
static void give_back(Vol *v, uint64_t k, const BlkRun *runs, uint32_t n)
{
    Group *g = &v->p->g[k];
    for (uint32_t i = 0; i < n; i++) put_bits(g->bits, (uint32_t)(runs[i].start % GROUP), (uint32_t)runs[i].count, false), g->nfree += (uint32_t)runs[i].count;
    if (n) g->most = GROUP;
    if (g->bits && g->nfree == GROUP) page_free(V2P(g->bits), 0), g->bits = nullptr;
    if (g->stale && next_bit(g->stale, 0, true) == GROUP) page_free(V2P(g->stale), 0), g->stale = nullptr;
}
/* Blocks [from, to): how many the disk has been told are free. least: shorter runs are not worth it. all: also those it may know of. */
static long trim(Vol *v, uint64_t from, uint64_t to, uint64_t least, bool all)
{
    VolPrivate *p = v->p;
    uint64_t per = PAGE / v->b->block_size;
    BlkRun *runs = kmalloc(2 * BLK_RUNS * sizeof *runs), *lbas = runs + BLK_RUNS;
    if (!runs) return -ENOMEM;
    long told = 0, r = 0;
    for (uint64_t k = from / GROUP; k * GROUP < to && !r; k++) {
        uint32_t end = (uint32_t)MIN(to - k * GROUP, GROUP), n;
        for (uint32_t at = k == from / GROUP ? (uint32_t)(from % GROUP) : 0; at < end && !r;) {
            mutex_lock(&p->trimming), mutex_lock(&v->lock);
            n = atomic_load(&v->failed) ? r = -EIO, 0 : gather(v, k, &at, end, least, all, runs);
            mutex_unlock(&v->lock);
            for (uint32_t i = 0; i < n; i++) lbas[i] = (BlkRun){vol_lba(v, runs[i].start), runs[i].count * per};
            if (n && trimmer.slow) thread_sleep(trimmer.slow);
            int e = n ? v->b->trim(v->b, lbas, n) : 0;
            mutex_lock(&v->lock);
            if (e == -2) failed(v, "a trim was not answered"), atomic_fetch_sub(&v->nfree, p->held); /* it may do it yet, and to whoever had them by then */
            else if (!r) give_back(v, k, runs, n);
            if (e == -1 && p->tell) p->tell = false, kprintf("%s: the disk refused a trim: it is not told any more what is free\n", v->name);
            if (e) r = -EIO;
            else told += p->held;
            p->held = 0;
            mutex_unlock(&v->lock), mutex_unlock(&p->trimming);
            if (all && (atomic_load(&this_thread()->attention) & (ATT_SIG | ATT_KILL))) r = r ? r : -ERESTART;
        }
    }
    kfree(runs);
    return r ? r : told;
}
void vols_trim(void)
{
    rw_lock(&vols_lock, false);
    for (Vol *v = vols; v; v = v->next)
        if (v->p->tell) trim(v, 0, v->nblocks, 1, false);
    rw_unlock(&vols_lock);
}
static void trims(void *)
{
    for (;;) {
        uint64_t f = spin_lock(&trimmer.lock);
        while (!trimmer.work) wq_sleep(&trimmer.wait, &trimmer.lock);
        spin_unlock(&trimmer.lock, f);
        if (trimmer.delay) thread_sleep(trimmer.delay);
        f = spin_lock(&trimmer.lock);
        trimmer.work = false;
        spin_unlock(&trimmer.lock, f);
        vols_trim();
    }
}
long vol_trim(Vol *v, uint64_t start, uint64_t *len, uint64_t least) /* FITRIM */
{
    if (v->still || v->b->ro) return -EOPNOTSUPP;
    uint64_t size = v->nblocks * PAGE;
    if (!v->b->trim) return -EOPNOTSUPP;
    if (start >= size || *len < PAGE) return -EINVAL;
    long r = vol_commit(v); /* what has just been removed is meant as well */
    if (!r) r = trim(v, UP(start, PAGE) / PAGE, (start + MIN(*len, size - start)) / PAGE, UP(MIN(least, size), PAGE) / PAGE, true);
    if (r < 0) return r;
    *len = (uint64_t)r * PAGE;
    return 0;
}

/* ---- where a file's blocks are ---- */

static uint32_t ext_after(Node *n, uint64_t at) /* the first of its extents that starts after `at` */
{
    uint32_t lo = 0, hi = n->next;
    while (lo < hi) {
        uint32_t m = (lo + hi) / 2;
        if (n->ext[m].at <= at) lo = m + 1;
        else hi = m;
    }
    return lo;
}
uint64_t map_find(Node *n, uint64_t at, uint64_t *run)
{
    uint32_t i = ext_after(n, at);
    if (i) {
        Ext *e = &n->ext[i - 1];
        if (at - e->at < e->count) {
            *run = e->count - (at - e->at);
            return e->disk + (at - e->at);
        }
    }
    *run = i < n->next ? n->ext[i].at - at : ~0ull - at;
    return 0;
}
static MfsRec *record(Vol *v, int type, uint32_t arg, uint64_t ino, size_t size)
{
    VolPrivate *p = v->p;
    if (v->loading || atomic_load(&v->failed)) return nullptr;
    size = UP(size, 8);
    if (p->npend + size > p->cpend) {
        size_t cap = MAX(2 * p->cpend, MAX(4096 - 64, p->npend + size));
        uint8_t *a = kmalloc(cap);
        if (!a) return failed(v, "no memory"), nullptr;
        if (p->npend) memcpy(a, p->pend, p->npend);
        kfree(p->pend), p->pend = a, p->cpend = cap;
    }
    MfsRec *r = (MfsRec *)(p->pend + p->npend);
    p->npend += size;
    memset(r, 0, size);
    r->type = (uint16_t)type, r->size = (uint16_t)size, r->arg = arg, r->ino = ino;
    disk_stir(false);
    return r;
}
/* A file that was made without a name (O_TMPFILE) is not told of until it gets one: then all of it is (log_name). */
static MfsRec *record_of(const Node *n, int type, uint32_t arg, uint64_t ino, size_t size) { return (n->linkable && !n->nlink) || n->vol->still ? nullptr : record(n->vol, type, arg, ino, size); }
void log_inode(Node *n)
{
    MfsRec *r = record_of(n, MFS_INODE, n->mode, n->ino, n->uid || n->gid ? offsetof(MfsRec, u) + sizeof r->u.inode : offsetof(MfsRec, u.inode.uid));
    if (r) r->u.inode.size = TYPE(n) == S_IFREG ? n->dsize : TYPE(n) == S_IFCHR || TYPE(n) == S_IFBLK ? n->rdev : 0, r->u.inode.mtime = n->mtime;
    if (r && (n->uid || n->gid)) r->u.inode.uid = n->uid, r->u.inode.gid = n->gid;
}
void log_marks(Node *n) { record_of(n, MFS_MARKS, n->marks, n->ino, sizeof(MfsRec) - sizeof((MfsRec){}.u)); }
static void log_map(Node *n, const Ext *e)
{
    MfsRec *r = record_of(n, MFS_MAP, 0, n->ino, offsetof(MfsRec, u) + sizeof r->u.map);
    if (r) r->u.map.at = e->at, r->u.map.disk = e->disk, r->u.map.count = e->count;
}
void log_target(Node *n)
{
    MfsRec *r = record_of(n, MFS_TARGET, (uint32_t)n->size, n->ino, offsetof(MfsRec, u) + n->size);
    if (r) memcpy(r->u.target.s, n->link, n->size);
}
void log_attr(Node *n, const char *name, size_t len, const void *v, size_t size)
{
    bool gone = size == ~0ul;
    size_t head = gone ? offsetof(MfsRec, u.unattr.s) : offsetof(MfsRec, u.attr.s);
    MfsRec *r = record_of(n, gone ? MFS_UNATTR : MFS_ATTR, (uint32_t)len, n->ino, head + len + (gone ? 0 : size));
    if (!r) return;
    memcpy((char *)r + head, name, len);
    if (!gone) r->u.attr.size = size;
    if (!gone && size) memcpy((char *)r + head + len, v, size);
}
static void log_attrs(Node *n)
{
    for (const Attr *a = n->attrs; a; a = a->next) log_attr(n, a->name, a->len, a->name + a->len + 1, a->size);
}
static bool ours(const VolPrivate *p) { return !p->x && !p->f && !p->q; }
static long rest(Vol *v) { return v->p->q ? 0 : v->p->f ? fat_rest(v) : ext4_rest(v); }
bool vol_attr_fits(const Node *n, const char *name, const void *v, size_t size) { return !n->vol->p->x || ext4_attr_fits(n->attrs, name, v, size); }
static void log_ent(Node *dir, Ent *e, bool gone)
{
    size_t head = gone ? offsetof(MfsRec, u.unname.s) : offsetof(MfsRec, u.name.s);
    MfsRec *r = record(dir->vol, gone ? MFS_UNNAME : MFS_NAME, e->len, dir->ino, head + e->len);
    if (r && !gone) r->u.name.ino = e->node->ino;
    if (r) memcpy((char *)r + head, e->name, e->len);
}
static void log_all(Node *n)
{
    log_inode(n);
    if (n->link) log_target(n);
    if (n->marks) log_marks(n);
    log_attrs(n);
    for (uint32_t i = 0; i < n->next; i++) log_map(n, &n->ext[i]);
}
void log_name(Node *dir, Ent *e, bool gone)
{
    if (dir->vol->loading) return;
    mutex_lock(&dir->vol->lock);
    if (dir->vol->fat && !gone) {
        VolPrivate *p = dir->vol->p;
        if (dir->cext != p->more.round + 1) dir->cext = p->more.round + 1, p->more.dirs++; /* (a directory has no use for that otherwise) */
        p->more.dirs += TYPE(e->node) == S_IFDIR, p->more.slots += fat_slots(dir->vol, e->name, e->len);
    }
    if (dir->vol->fat) dir->dsize += (gone ? -1ull : 1) * fat_slots(dir->vol, e->name, e->len); /* (how much of it is used) */
    if (!gone && e->node->linkable && e->node->nlink == 1) log_all(e->node), e->node->linkable = false;
    log_ent(dir, e, gone);
    log_inode(dir); /* its time */
    mutex_unlock(&dir->vol->lock);
}
bool map_put(Node *n, uint64_t at, uint64_t disk, uint64_t count)
{
    uint32_t i = ext_after(n, at);
    Ext *l = i ? &n->ext[i - 1] : nullptr;
    if ((l && at - l->at < l->count) || (i < n->next && n->ext[i].at - at < count)) return false; /* some of it is somewhere */
    log_map(n, &(Ext){at, disk, count});
    n->nmapped += count;
    if (l && l->at + l->count == at && l->disk + l->count == disk) {
        l->count += count;
        return true;
    }
    if (n->next == n->cext) {
        uint32_t c = MAX(2 * n->cext, 2);
        Ext *a = kmalloc(c * sizeof *a);
        if (!a) return false;
        if (n->next) memcpy(a, n->ext, n->next * sizeof *a);
        kfree(n->ext), n->ext = a, n->cext = c;
    }
    memmove(n->ext + i + 1, n->ext + i, (n->next++ - i) * sizeof *n->ext);
    n->ext[i] = (Ext){at, disk, count};
    return true;
}
void map_cut(Node *n, uint64_t at)
{
    bool any = false;
    for (; n->next; any = true) {
        Ext *e = &n->ext[n->next - 1];
        if (e->at + e->count <= at) break;
        uint64_t keep = e->at < at ? at - e->at : 0, gone = e->count - keep;
        give_up(n->vol, e->disk + keep, gone);
        n->nmapped -= gone, e->count = keep;
        if (keep) {
            any = true;
            break;
        }
        n->next--;
    }
    MfsRec *r = any ? record_of(n, MFS_CUT, 0, n->ino, offsetof(MfsRec, u) + sizeof r->u.cut) : nullptr;
    if (r) r->u.cut.at = at;
}

bool map_punch(Node *n, uint64_t at, uint64_t end)
{
    uint32_t i = ext_after(n, at);
    bool any = false;
    if (i && n->ext[i - 1].at + n->ext[i - 1].count > at) i--;
    while (i < n->next && n->ext[i].at < end) {
        Ext was = n->ext[i], *e;
        const uint64_t a = MAX(was.at, at), b = MIN(was.at + was.count, end);
        if (a > was.at && b < was.at + was.count) { /* one becomes two */
            if (n->next == n->cext) {
                uint32_t c = 2 * n->cext;
                Ext *w = kmalloc(c * sizeof *w);
                if (!w) return false;
                memcpy(w, n->ext, n->next * sizeof *w), kfree(n->ext), n->ext = w, n->cext = c;
            }
            memmove(n->ext + i + 1, n->ext + i, (n->next++ - i) * sizeof *n->ext);
        }
        e = &n->ext[i];
        any = true, give_up(n->vol, was.disk + (a - was.at), b - a), n->nmapped -= b - a;
        if (a > was.at) e++->count = a - was.at, i++;
        if (b < was.at + was.count) *e = (Ext){b, was.disk + (b - was.at), was.at + was.count - b}, i++;
        else if (a == was.at) memmove(e, e + 1, (--n->next - i) * sizeof *e);
    }
    MfsRec *r = any ? record_of(n, MFS_PUNCH, 0, n->ino, offsetof(MfsRec, u) + sizeof r->u.punch) : nullptr;
    if (r) r->u.punch.at = at, r->u.punch.count = end - at;
    return true;
}

bool vol_node(Vol *v, Node *n) /* false: there is no number left for it */
{
    mutex_lock(&v->lock);
    if (!v->loading) n->ino = v->p->x ? ext4_ino(v) : v->next_ino++;
    if (!v->loading && !n->ino) return mutex_unlock(&v->lock), false;
    n->vol = v;
    if ((n->vnext = v->nodes)) n->vnext->vprev = &n->vnext;
    v->nodes = n, n->vprev = &v->nodes;
    log_inode(n);
    mutex_unlock(&v->lock);
    return true;
}
void vol_node_gone(Node *n)
{
    Vol *v = n->vol;
    rw_lock(&n->lock, true); /* nobody has it open, but what was read ahead may still be on its way */
    file_drop(n);
    rw_unlock(&n->lock);
    mutex_lock(&v->lock);
    for (uint32_t i = 0; i < n->next; i++) give_up(v, n->ext[i].disk, n->ext[i].count);
    if ((*n->vprev = n->vnext)) n->vnext->vprev = n->vprev;
    if ((v->p->x || v->fat) && !v->loading && !runs_add(&v->p->ifrees, n->ino, 1, true)) failed(v, "no memory");
    if (n->next) disk_stir(false);
    mutex_unlock(&v->lock);
    kfree(n->ext);
}

/* ---- the log ---- */

int blocks_rw(Vol *v, uint64_t at, uint32_t n, void *buf, bool write)
{
    uint32_t per = (uint32_t)(PAGE / v->b->block_size);
    return v->b->rw(v->b, vol_lba(v, at), n * per, buf, write);
}
static uint32_t chunk_crc(MfsChunk *c) /* and with crc 0, for the moment */
{
    uint32_t was = c->crc;
    c->crc = 0;
    uint32_t r = crc32(0, c, sizeof *c + c->len);
    c->crc = was;
    return r;
}
static uint64_t log_run(Vol *v, Log *l, uint64_t want, uint64_t *got) /* more room for it */
{
    uint64_t some = MIN(256, MAX(v->nblocks / 64, 4));
    mutex_lock(&v->lock);
    uint64_t at = vol_alloc(v, l->at, MAX(want, some), got);
    if (at && !runs_add(&l->runs, at, *got, false)) mark(v, at, *got, false), at = 0;
    mutex_unlock(&v->lock);
    return at;
}
/* n bytes of records at the log's end, as one change. 0; -ENOSPC or -EIO, and then the log is as it was, or lost. */
static long log_write(Vol *v, Log *l, const uint8_t *p, size_t n)
{
    MfsChunk *c = (MfsChunk *)v->p->io;
    const size_t head = sizeof *c;
    uint32_t most = MFS_CHUNK_BLOCKS;
    if (!l->left && !(l->at = log_run(v, l, UP(n + head, PAGE) / PAGE + 1, &l->left))) return -ENOSPC;
    while (n) {
        uint32_t nb = (uint32_t)MIN(MIN(UP(n + head, PAGE) / PAGE, l->left), most);
        uint32_t len = (uint32_t)MIN(n, nb * PAGE - head);
        *c = (MfsChunk){.magic = MFS_CHUNK, .id = l->id, .seq = l->seq, .len = len, .flags = len < n ? MFS_MORE : 0, .prev = l->prev};
        memcpy(c + 1, p, len), memset((char *)(c + 1) + len, 0, nb * PAGE - head - len);
        if (nb == l->left) {
            uint64_t end = l->at + nb, at = l->at;
            l->at = end;
            uint64_t next = log_run(v, l, UP(n - len + head, PAGE) / PAGE + 1, &c->next_blocks);
            l->at = at;
            if (!next) return -ENOSPC;
            c->next = next;
        }
        c->crc = chunk_crc(c);
        if (blocks_rw(v, l->at, nb, c, true)) return -EIO;
        l->seq++, l->prev = c->crc, l->used += nb;
        l->at = c->next ? c->next : l->at + nb, l->left = c->next ? c->next_blocks : l->left - nb;
        p += len, n -= len;
    }
    return 0;
}
/* Everything there is, as records in pend, which was empty (tree and lock held). */
static void describe(Vol *v)
{
    for (Node *n = v->nodes; n; n = n->vnext)
        if (n->nlink) log_all(n); /* (else open and without a name: a crash would take it anyway) */
    for (Node *n = v->nodes; n; n = n->vnext)
        if (n->nlink)
            for (Ent *e = n->ents; e; e = e->next) log_ent(n, e, false);
}
static int flush(Vol *v) { return v->b->flush(v->b); }
/* A new log in place of the old one: written whole, and only then named by the other Super. */
static long renew(Vol *v, const uint8_t *p, size_t n)
{
    Log new = {.id = rand64()}, old = v->p->log;
    MfsSuper *s = (MfsSuper *)v->p->io;
    uint64_t first;
    long r = log_write(v, &new, p, n);
    if (!r && flush(v)) r = -EIO;
    if (r) {
        mutex_lock(&v->lock);
        for (uint32_t i = 0; i < new.runs.n; i++) mark(v, new.runs.a[i].start, new.runs.a[i].count, false);
        mutex_unlock(&v->lock);
        kfree(new.runs.a);
        return r;
    }
    v->p->super.gen++, v->p->super.log_id = new.id, v->p->super.log_start = first = new.runs.a[0].start;
    v->p->super.log_blocks = new.runs.a[0].count, v->p->super.crc = 0;
    *s = v->p->super;
    s->crc = v->p->super.crc = crc32(0, s, sizeof *s);
    for (int i = 0; i < 2; i++) /* at any moment one of them is whole, and its log untouched; and in the end one can be lost */
        if (blocks_rw(v, (uint64_t)(v->p->slot ^ !i), 1, s, true) || flush(v)) return -EIO;
    mutex_lock(&v->lock);
    for (uint32_t i = 0; i < old.runs.n; i++) mark(v, old.runs.a[i].start, old.runs.a[i].count, false);
    mutex_unlock(&v->lock);
    kfree(old.runs.a);
    v->p->log = new, v->p->base = new.used;
    return 0;
}
long vol_commit(Vol *v)
{
    if (v->still) return 0;
    VolPrivate *p = v->p;
    mutex_lock(&v->commit);
    mutex_lock(&tree); /* between two changes of the tree, not in the middle of one */
    mutex_lock(&v->lock);
    bool big = ours(p) && p->npend && p->log.used > 2 * p->base + MIN(4096, v->nblocks / 32);
    uint8_t *recs = p->pend, *all = nullptr;
    size_t n = p->npend, nall = 0;
    if (big) {
        p->pend = nullptr, p->npend = p->cpend = 0;
        describe(v);
        all = p->pend, nall = p->npend;
    }
    Runs frees = p->frees, ifrees = p->ifrees;
    p->pend = nullptr, p->npend = p->cpend = 0, p->frees = p->ifrees = (Runs){}, p->freeing = frees.n;
    p->more.round++, p->more.dirs = p->more.slots = 0;
    mutex_unlock(&v->lock);
    mutex_unlock(&tree);
    long r = atomic_load(&v->failed) ? -EIO : 0;
    bool wrote = !r && atomic_exchange(&v->wrote, false);
    if (!r && p->x) r = wrote || n || frees.n ? ext4_commit(v, recs, n, &frees) : 0;
    else if (!r && p->f) r = wrote || n || frees.n ? fat_commit(v, recs, n, &frees) : 0;
    else if (!r && (wrote || n) && flush(v)) r = -EIO; /* the data first */
    if (!r && n && ours(p)) {
        r = big ? renew(v, all, nall) : -ENOSPC;
        if (r == -ENOSPC) {
            if (big) p->base = p->log.used; /* no room for a new one now: not again until it has grown a good deal more */
            r = log_write(v, &p->log, recs, n);
            if (!r && flush(v)) r = -EIO;
        }
    }
    if (r) failed(v, "writing failed");
    else if (frees.n || ifrees.n) {
        mutex_lock(&v->lock);
        for (uint32_t i = 0; i < ifrees.n; i++)
            for (uint64_t k = 0; k < ifrees.a[i].count; k++) p->f ? fat_ino_free(v, ifrees.a[i].start + k) : ext4_ino_free(v, ifrees.a[i].start + k);
        for (uint32_t i = 0; i < frees.n; i++)
            if (!mark(v, frees.a[i].start, frees.a[i].count, false)) failed(v, "blocks were freed twice");
        p->freeing = false;
        mutex_unlock(&v->lock);
    }
    kfree(frees.a), kfree(ifrees.a), kfree(recs), kfree(all);
    mutex_unlock(&v->commit);
    return r;
}

long vol_grow(Vol *v, uint64_t nblocks) /* as far as that, as its disk has got larger */
{
    if (!v->p->x) return -EOPNOTSUPP;
    long r = vol_commit(v);
    if (r) return r;
    mutex_lock(&v->commit);
    r = atomic_load(&v->failed) ? -EIO : ext4_grow(v, nblocks);
    if (r == -EIO) mutex_lock(&v->lock), failed(v, "it could not be made larger"), mutex_unlock(&v->lock);
    mutex_unlock(&v->commit);
    return r;
}
bool vol_check(Vol *v)
{
    disks_sync();
    if (v->still) return true;
    if (vol_commit(v)) return false;
    mutex_lock(&v->commit), mutex_lock(&v->lock);
    uint64_t used = 2;
    for (uint32_t i = 0; i < v->p->log.runs.n; i++) used += v->p->log.runs.a[i].count;
    for (Node *n = v->nodes; n; n = n->vnext) used += n->nmapped;
    long left = (long)(v->nblocks - used), nfree = atomic_load(&v->nfree), promised = atomic_load(&v->promised);
    if (v->p->f) left = fat_adds_up(v, (uint64_t)nfree) ? nfree : -1;
    if (v->p->x) left = ext4_adds_up(v, (uint64_t)nfree) ? nfree : -1;
    bool ok = left == nfree && !promised && !v->p->frees.n && !v->p->npend;
    if (!ok) kprintf("%s: %ld blocks free, %ld nobody's, %ld promised\n", v->name, nfree, left, promised);
    mutex_unlock(&v->lock), mutex_unlock(&v->commit);
    return ok;
}

/* ---- mounting ---- */

static Node **ino_slot(Load *l, uint64_t ino)
{
    uint32_t i = (uint32_t)(ino * 0x9e3779b97f4a7c15 >> 32) & (l->cap - 1);
    while (l->by_ino[i] && l->by_ino[i]->ino != ino) i = (i + 1) & (l->cap - 1);
    return &l->by_ino[i];
}
Node *by_ino(Load *l, uint64_t ino) { return l->cap ? *ino_slot(l, ino) : nullptr; }
Node *ino_new(Load *l, uint64_t ino, uint32_t mode)
{
    if (2 * l->n >= l->cap) {
        Load w = {.cap = MAX(2 * l->cap, 256)};
        if (!(w.by_ino = kzalloc(w.cap * sizeof *w.by_ino))) return nullptr;
        for (uint32_t i = 0; i < l->cap; i++)
            if (l->by_ino[i]) *ino_slot(&w, l->by_ino[i]->ino) = l->by_ino[i];
        kfree(l->by_ino), l->by_ino = w.by_ino, l->cap = w.cap;
    }
    Node *n = node_new(mode, l->v);
    if (!n) return nullptr;
    n->ino = ino, l->n++;
    if (ino >= l->v->next_ino) l->v->next_ino = ino + 1;
    return *ino_slot(l, ino) = n;
}
static const char *apply(Load *l, const uint8_t *p, size_t len) /* null, or what is wrong */
{
    Vol *v = l->v;
    for (const MfsRec *r; len; p += r->size, len -= r->size) {
        r = (const MfsRec *)p;
        if (len < 16 || r->size < 16 || r->size % 8 || r->size > len) return "a record of no size";
        Node *n = by_ino(l, r->ino), *o;
        size_t room = r->size - offsetof(MfsRec, u);
        Ent *e;
        char *s;
        switch (r->type) {
        case MFS_INODE:
            if (room < 16 || !r->ino) return "a short record";
            if (!n && !(n = ino_new(l, r->ino, r->arg))) return "no memory";
            if (TYPE(n) != (r->arg & S_IFMT)) return "a file that turned into something else";
            n->mode = r->arg, n->mtime = n->atime = n->ctime = r->u.inode.mtime;
            n->uid = room < sizeof r->u.inode ? 0 : r->u.inode.uid, n->gid = room < sizeof r->u.inode ? 0 : r->u.inode.gid;
            if (TYPE(n) == S_IFCHR || TYPE(n) == S_IFBLK) n->rdev = r->u.inode.size;
            if (TYPE(n) == S_IFREG) n->size = n->dsize = r->u.inode.size;
            break;
        case MFS_MAP: /* (one that is not known was open and without a name when the log was made) */
            if (room < sizeof r->u.map) return "a short record";
            if (r->u.map.disk < 2 || r->u.map.disk >= v->nblocks || r->u.map.count > v->nblocks - r->u.map.disk) return "blocks past the end";
            if (n && !map_put(n, r->u.map.at, r->u.map.disk, r->u.map.count)) return "a part of a file in two places";
            break;
        case MFS_CUT:
            if (room < sizeof r->u.cut) return "a short record";
            if (n) map_cut(n, r->u.cut.at);
            break;
        case MFS_MARKS:
            if (n) n->marks = r->arg & MARKS;
            break;
        case MFS_PUNCH:
            if (room < sizeof r->u.punch || r->u.punch.count > ~0ull - r->u.punch.at) return "a short record";
            if (n && !map_punch(n, r->u.punch.at, r->u.punch.at + r->u.punch.count)) return "no memory";
            break;
        case MFS_TARGET:
            if (room < r->arg) return "a short record";
            if (!n) break;
            if (!(s = kzalloc(r->arg + 1))) return "no memory";
            memcpy(s, r->u.target.s, r->arg), kfree(n->link), n->link = s, n->size = r->arg;
            break;
        case MFS_ATTR:
            if (room < 8 + (uint64_t)r->arg || !r->arg || r->arg > NAME_MAX || r->u.attr.size > room - 8 - r->arg) return "a short record";
            if (n && !attr_load(n, r->u.attr.s, r->arg, r->u.attr.s + r->arg, r->u.attr.size)) return "no memory";
            break;
        case MFS_UNATTR:
            if (room < r->arg) return "a short record";
            if (n) attr_load(n, r->u.unattr.s, r->arg, nullptr, ~0ul);
            break;
        case MFS_NAME:
            o = room < 8 + r->arg || r->arg > NAME_MAX ? nullptr : by_ino(l, r->u.name.ino);
            if (!n || !o || TYPE(n) != S_IFDIR || !r->arg || ent_find(n, r->u.name.s, r->arg)) return "a name for nothing";
            if (!(e = ent_new(r->u.name.s, r->arg))) return "no memory";
            ent_attach(n, e, o);
            break;
        case MFS_UNNAME:
            if (room < r->arg || !n || !(e = ent_find(n, r->u.unname.s, r->arg))) return "a name gone that never was";
            ent_remove(n, e);
            break;
        default: return "a record of a kind not known";
        }
    }
    return nullptr;
}
/* Does the log go on after what seemed its end, in w[0..n)? Then it is not the end, but a block that has gone bad. */
static bool goes_on(uint8_t *w, uint64_t n, uint64_t id, uint64_t seq)
{
    const MfsChunk *last = nullptr;
    for (uint64_t i = 0; i < n; i++) {
        MfsChunk *c = (MfsChunk *)(w + i * PAGE);
        if (c->magic != MFS_CHUNK || c->id != id || c->seq < seq || c->len > (n - i) * PAGE - sizeof *c || chunk_crc(c) != c->crc) continue;
        if (last && !(last->flags & MFS_MORE) && c->seq == last->seq + 1 && c->prev == last->crc) return true;
        last = c;
    }
    return false;
}
static const char *replay(Load *l)
{
    Vol *v = l->v;
    VolPrivate *p = v->p;
    enum { WINDOW = 512 };
    uint8_t *w = P2V(page_alloc(ORDER_2M)), *acc = nullptr;
    uint64_t wat = 0, wn = 0;
    size_t nacc = 0, cacc = 0;
    Log g = {.id = p->super.log_id, .at = p->super.log_start, .left = p->super.log_blocks};
    const char *bad = nullptr;
    if ((uint64_t)w == DMAP_BASE) return "no memory";
    if (g.at < 2 || g.at >= v->nblocks || !g.left || g.left > v->nblocks - g.at) bad = "a log past the end";
    else if (!runs_add(&g.runs, g.at, g.left, false)) bad = "no memory";
    p->log = g;
    p->log.runs = (Runs){};
    uint32_t nruns = 0;
    while (!bad) {
        MfsChunk *c = nullptr;
        for (uint64_t need = 1; need; need = c && UP(sizeof *c + c->len, PAGE) / PAGE > wat + wn - g.at ? UP(sizeof *c + c->len, PAGE) / PAGE : 0) {
            if (g.at < wat || g.at + need > wat + wn) { /* what is wanted is not in the window: it moves */
                wat = g.at, wn = MIN(g.left, WINDOW);
                if (blocks_rw(v, wat, (uint32_t)wn, w, false)) bad = "it cannot be read", wn = 0;
            }
            c = bad ? nullptr : (MfsChunk *)(w + (g.at - wat) * PAGE);
            if (c && (c->magic != MFS_CHUNK || c->id != g.id || c->seq != g.seq || c->prev != g.prev || !c->len || c->len > MFS_CHUNK_BLOCKS * PAGE - sizeof *c ||
                      UP(sizeof *c + c->len, PAGE) / PAGE > g.left))
                c = nullptr;
            if (!c) break;
        }
        if (!c || chunk_crc(c) != c->crc) break; /* the end */
        uint32_t nb = (uint32_t)(UP(sizeof *c + c->len, PAGE) / PAGE);
        if (nacc + c->len > cacc && ((c->flags & MFS_MORE) || nacc)) {
            uint8_t *a = kmalloc(cacc = MAX(2 * cacc, nacc + c->len));
            if (a && nacc) memcpy(a, acc, nacc);
            kfree(acc), acc = a;
            if (!a) bad = "no memory";
        }
        if (!bad && ((c->flags & MFS_MORE) || nacc)) memcpy(acc + nacc, c + 1, c->len), nacc += c->len;
        g.seq++, g.prev = c->crc, g.used += nb, g.at += nb, g.left -= nb;
        if (!bad && c->next) {
            g.at = c->next, g.left = c->next_blocks;
            if (g.at < 2 || g.at >= v->nblocks || !g.left || g.left > v->nblocks - g.at) bad = "a log past the end";
            else if (!runs_add(&g.runs, g.at, g.left, false)) bad = "no memory";
        } else if (!g.left)
            bad = "a log that does not say where it goes on";
        if (bad || (c->flags & MFS_MORE)) continue;
        bad = nacc ? apply(l, acc, nacc) : apply(l, (uint8_t *)(c + 1), c->len);
        nacc = 0;
        if (!p->base) p->base = g.used;
        p->log = g, nruns = g.runs.n; /* the log goes on from here, whatever may follow of a change that was cut off */
    }
    p->log.runs = g.runs, p->log.runs.n = nruns;
    if (!bad && nruns) {
        uint64_t n = MIN(v->nblocks - g.at, WINDOW); /* (a run is often followed by the next) */
        if (blocks_rw(v, g.at, (uint32_t)n, w, false)) bad = "it cannot be read";
        else if (goes_on(w, n, g.id, g.seq)) bad = "a block in the middle of its log has gone bad (tools/mfs.py can get at what came before it)";
    }
    kfree(acc), page_free(V2P(w), ORDER_2M);
    return bad ? bad : nruns ? nullptr : "its log is not there";
}
static bool super_ok(MfsSuper *s, Blk *b)
{
    uint32_t crc = s->crc;
    if (s->magic != MFS_MAGIC) return false;
    s->crc = 0;
    bool ok = crc32(0, s, sizeof *s) == crc;
    s->crc = crc;
    if (ok && s->version != MFS_VERSION) {
        kprintf("%s: a volume of version %u, which is not known here\n", b->name, s->version);
        return false;
    }
    return ok && s->nblocks >= 16 && s->nblocks <= b->nblocks / (PAGE / b->block_size);
}
/* All its memory. It is in no list and in nobody's hands, so the nodes' references are what we say they are. */
static void vol_free(Vol *v)
{
    VolPrivate *p = v->p;
    v->loading = true;
    for (Node *n = v->nodes; n; n = n->vnext) atomic_store(&n->refs, 1 << 30); /* none goes before all names have */
    for (Node *n = v->nodes; n; n = n->vnext)
        while (n->ents) ent_remove(n, n->ents);
    for (Node *n; (n = v->nodes);) atomic_store(&n->refs, 1), node_put(n);
    for (uint64_t i = 0; p->g && i < (v->nblocks + GROUP - 1) / GROUP; i++) {
        if (p->g[i].bits) page_free(V2P(p->g[i].bits), 0);
        if (p->g[i].stale) page_free(V2P(p->g[i].stale), 0);
    }
    if (p->x) ext4_free(p->x);
    if (p->f) fat_free(p->f);
    if (p->q) squash_free(p->q);
    page_free(V2P(p->io), 8);
    kfree(p->g), kfree(p->log.runs.a), kfree(p->frees.a), kfree(p->ifrees.a), kfree(p->pend), kfree(p), kfree(v);
}
enum { MFS = 1, EXT4 = 2, VFAT = 4, SQUASH = 8, EXFAT = 16 };
static int kinds; /* what it may be: at the start ext4 only if somebody asks for it */
static const char *wanted; /* the label that it is to have, or UUID= and that; or null */
static bool is_wanted(const char *label, size_t most, const uint8_t *uuid)
{
    if (!wanted) return true;
    if (strncmp(wanted, "UUID=", 5)) return !strncmp(wanted, label, most) && strlen(wanted) <= most;
    char t[40], *o = t;
    for (int i = 0; i < 16; i++) o += ksnprintf(o, 5, i == 4 || i == 6 || i == 8 || i == 10 ? "-%02x" : "%02x", uuid[i]);
    for (o = t; *o && *o == (wanted[5 + (o - t)] | (wanted[5 + (o - t)] >= 'A' && wanted[5 + (o - t)] <= 'F' ? 32 : 0));) o++;
    return !*o && !wanted[5 + (o - t)];
}
/* The volume on b, whole in memory and in no list yet; or null and why not. b is taken. */
static Vol *load(Blk *b, const FatOptions *o, uint64_t *files, uint64_t *dirs, long *err)
{
    uint64_t io;
    *err = -EINVAL;
    if (b->nblocks < (kinds & SQUASH ? 1 : 16) * PAGE / b->block_size) return nullptr;
    *err = -ENOMEM;
    if (!(io = page_alloc(8))) return nullptr;
    MfsSuper *s = P2V(io), *best = nullptr;
    static_assert(MFS_CHUNK_BLOCKS == 1 << 8);
    memset(s, 0, 2 * PAGE);
    *err = b->rw(b, 0, (uint32_t)(MIN(b->nblocks, 2 * PAGE / b->block_size)), s, false) ? -EIO : -EINVAL;
    if (*err != -EIO)
        for (int i = 0; i < 2; i++)
            if (super_ok(&s[i], b) && (!best || s[i].gen > best->gen)) best = &s[i];
    bool other = !best && kinds & EXT4 && *err != -EIO && ext4_is((uint8_t *)s);
    const uint8_t *e = (uint8_t *)s + 1024;
    if ((best && (!(kinds & MFS) || !is_wanted(best->label, sizeof best->label - 1, best->uuid))) || (other && !is_wanted((const char *)e + 0x78, 16, e + 0x68))) *err = !best || kinds & MFS ? -ENOENT : -EINVAL, best = nullptr, other = false;
    const bool ex = !best && !other && *err == -EINVAL && kinds & EXFAT && exfat_is((uint8_t *)s), fat = ex || (!best && !other && *err == -EINVAL && kinds & VFAT && fat_is((uint8_t *)s));
    const bool still = !best && !other && !fat && kinds & SQUASH && *err == -EINVAL && squash_is((uint8_t *)s);
    if (best || other || fat || still) *err = -ENOMEM;
    Vol *v = (best || other || fat || still) && cache_init() ? kzalloc(sizeof *v) : nullptr;
    VolPrivate *p = v ? kzalloc(sizeof *p) : nullptr;
    if (!p) {
        kfree(v), page_free(io, 8);
        return nullptr;
    }
    v->p = p, v->b = b, v->dev = part_rdev(b), v->loading = true, v->next_ino = 2;
    p->io = P2V(io), v->clu = 1, v->fat = fat, v->still = still, v->says = *o;
    if (best) p->slot = (int)(best - s), p->super = *best, p->super.label[31] = 0, v->nblocks = p->super.nblocks;
    else if (other) memcpy(p->super.label, e + 0x78, 16);
    strlcpy(v->name, b->name, sizeof v->name);
    Load l = {.v = v};
    const char *bad = nullptr;
    if (other || fat || still) {
        uint8_t *first = kmalloc(PAGE);
        if (first) memcpy(first, s, PAGE); /* (its place is wanted) */
        else bad = "no memory";
        if (first && !(still ? (void *)(p->q = squash_open(&l, first, &bad)) : fat ? (void *)(p->f = fat_open(&l, first, o, &bad)) : (void *)(p->x = ext4_open(&l, first, &bad))) && !bad) bad = "no memory";
        kfree(first), v->type = still ? "squashfs" : fat ? ex ? "exfat" : "vfat" : "ext4", v->most = fat && !ex ? 0xffffffff : FILE_MAX;
    } else
        bad = replay(&l), v->root = by_ino(&l, 1), v->type = "mfs";
    if (!bad && (!v->root || TYPE(v->root) != S_IFDIR)) bad = "it has no root directory";
    *files = *dirs = 0;
    for (uint32_t i = 0; i < l.cap && !bad; i++) {
        Node *n = l.by_ino[i];
        if (!n || n == v->root) continue;
        if (n->nlink) TYPE(n) == S_IFDIR ? ++*dirs : ++*files;
        node_put(n); /* the names' references stay; what has no name goes */
    }
    kfree(l.by_ino);
    uint64_t ng = (v->nblocks + GROUP - 1) / GROUP;
    if (!bad && !other && !still && !(p->g = kzalloc(ng * sizeof *p->g))) bad = "no memory";
    if (!bad && !other && !still) {
        for (uint64_t i = 0; i < ng; i++) p->g[i].nfree = p->g[i].most = GROUP;
        atomic_store(&v->nfree, (long)(ng * GROUP));
        bool ok = mark(v, 0, fat ? v->clu : 2, true) && mark(v, v->nblocks, ng * GROUP - v->nblocks, true);
        for (uint32_t i = 0; i < p->log.runs.n && ok; i++) ok = mark(v, p->log.runs.a[i].start, p->log.runs.a[i].count, true);
        for (uint64_t at = v->clu, k; fat && ok && at < v->nblocks; at += k) {
            bool used;
            k = fat_run(v, at, &used);
            if (used) ok = mark(v, at, k, true);
        }
        for (Node *n = fat ? nullptr : v->nodes; n && ok; n = n->vnext)
            for (uint32_t i = 0; i < n->next && ok; i++) ok = mark(v, n->ext[i].disk, n->ext[i].count, true);
        if (!ok) bad = "blocks that belong to two files";
    }
    if (bad) {
        kprintf("%s: %s, \"%s\", that cannot be used: %s. It is left alone.\n", b->name, still ? "a squashfs" : fat ? "a FAT" : other ? "an ext4" : "a volume", p->super.label, bad);
        vol_free(v);
        *err = -EIO;
        return nullptr;
    }
    v->margin = fat ? MIN(v->nblocks / 32, 256) : MIN(v->nblocks / 16, best ? 16384 : 1024);
    p->unit = MIN(MAX((uint32_t)((uint64_t)b->trim_unit * b->block_size / PAGE), 1), GROUP);
    const char *t = cmdline_get("trim");
    uint64_t wait[2] = {0, 0};
    for (const char *c = t, *colon = nullptr; c && ((*c >= '0' && *c <= '9') || (*c == ':' && !colon)); c++)
        if (*c == ':') colon = c;
        else wait[!!colon] = wait[!!colon] * 10 + (uint64_t)(*c - '0');
    trimmer.slow = wait[1] * 1000000;
    if (b->trim && !still && !b->ro && !(t && !strcmp(t, "off"))) {
        static bool on;
        trimmer.delay = (t ? wait[0] : 10) * 1000000000, p->tell = true;
        if (!on) on = true, thread_spawn(trims, nullptr, "trim", -1);
    }
    v->loading = false;
    return v;
}
static void enlist(Vol *v) /* (vols_lock) at the end: the first found is the first */
{
    Vol **t = &vols;
    while (*t) t = &(*t)->next;
    *t = v;
}
/* The volume on b into the tree: at a place, or, if that is null, at /LABEL, or as "/" itself. */
static long mount(Blk *b, const Place *over, bool top, const FatOptions *o)
{
    uint64_t t0 = now_ns(), files, dirs;
    long err;
    if (!part_take(b, TAKE_MOUNT)) return -EBUSY;
    Vol *v = load(b, o, &files, &dirs, &err);
    if (!v) {
        part_leave(b, TAKE_MOUNT);
        return err;
    }
    VolPrivate *p = v->p;
    char other[NAME_MAX + 1], label[32], as[136];
    strlcpy(label, p->super.label, sizeof label);
    for (char *c = label; *c; c++)
        if (*c == '/') *c = '_';
    if (!label[0] || !strcmp(label, ".") || !strcmp(label, "..")) strlcpy(label, "disk", sizeof label);
    ksnprintf(other, sizeof other, "%s-%s", label, b->name);
    uint64_t left = (uint64_t)atomic_load(&v->nfree), used = p->log.used; /* (somebody may be at it as soon as it is there) */
    rw_lock(&vols_lock, true);
    strlcpy(v->label, label, sizeof v->label);
    if (!(err = mount_vol(v, dm_name(b, as, sizeof as), over, over || top ? nullptr : label, other))) enlist(v);
    if (!err && (b->ro || v->still)) mutex_lock(&tree), v->sb->ro = true, mutex_unlock(&tree);
    if (!err && v->fat) {
        char *o = kmalloc(160);
        if (o) ksnprintf(o, 160, "uid=%u,gid=%u,fmask=%04o,dmask=%04o,%siocharset=utf8%s,errors=remount-ro", v->says.uid, v->says.gid, v->says.fmask, v->says.dmask, v->most == 0xffffffff ? "codepage=437,shortname=mixed," : "", v->says.quiet ? ",quiet" : "");
        mutex_lock(&tree);
        v->sb->opts = o, v->sb->ro |= fat_damaged(v);
        mutex_unlock(&tree);
    }
    rw_unlock(&vols_lock);
    if (err) {
        if (!over) kprintf("%s: a volume, and no name for it\n", b->name);
        vol_free(v), part_leave(b, TAKE_MOUNT);
        return err;
    }
    kprintf("%s: %s %s%s: %lu files, %lu directories, %lu of %lu MiB free (its log: %lu KiB, %lu ms)\n", b->name, p->q ? "squashfs" : p->f ? (v->most == 0xffffffff ? "FAT" : "exFAT") : p->x ? "ext4" : "volume", over || top ? "" : "/", v->label, files, dirs, left * PAGE / MiB,
            v->nblocks * PAGE / MiB, used * PAGE / KiB, (now_ns() - t0) / 1000000);
    return 0;
}
void vols_mount(void)
{
    const char *m = cmdline_get("mount");
    const char *r = cmdline_get("root"); /* root=/dev/NAME or root=LABEL: "/" is that volume, and what else there is waits to be mounted */
    if (r && *r) {
        bool dev = !strncmp(r, "/dev/", 5);
        long err = -ENOENT;
        kinds = MFS | EXT4;
        if (!dev) wanted = strncmp(r, "LABEL=", 6) ? r : r + 6; /* (or UUID=) */
        for (Blk *b = parts_first(); b && err; b = b->next)
            if (!part_parted(b) && (!dev || !strcmp(r + 5, b->name) || dm_called(b, r + 5))) err = mount(b, nullptr, true, &(FatOptions){});
        kinds = MFS, wanted = nullptr;
        if (!err) return;
        kprintf("root: there is no volume %s\n", r);
    }
    if (m && !strcmp(m, "off")) return;
    kinds = m && !strcmp(m, "all") ? MFS | EXT4 : MFS;
    for (Blk *b = parts_first(); b; b = b->next)
        if (!part_parted(b)) mount(b, nullptr, false, &(FatOptions){});
}
long vol_mount(Blk *b, Place over, const char *type, const FatOptions *o) /* type: "" is any */
{
    mutex_lock(&mounting);
    kinds = !type[0] ? MFS | EXT4 | VFAT | SQUASH | EXFAT : !strcmp(type, "exfat") ? EXFAT : !strcmp(type, "squashfs") ? SQUASH : !strcmp(type, "ext4") ? EXT4 : !strcmp(type, "vfat") ? VFAT : MFS;
    long r = mount(b, &over, false, o);
    mutex_unlock(&mounting);
    return r;
}
/* (disks_hold, tree) Has anybody anything of it but the names that are in it? */
static bool in_use(Vol *v, const Mount *m) /* m: its mount, which has the node it shows; its file system has the root */
{
    bool r = false;
    mutex_lock(&v->lock);
    for (Node *n = v->nodes; n && !r; n = n->vnext) r = !n->nlink || atomic_load(&n->refs) != (n == v->root ? 2 : (int)n->nlink) + (m && n == m->root);
    mutex_unlock(&v->lock);
    return r;
}
static bool written(Vol *v) /* (disks_hold) all that there was to write? A failed one has nothing */
{
    bool r = true;
    mutex_lock(&v->lock);
    if (!atomic_load(&v->failed)) {
        r = !v->p->npend && !atomic_load(&v->wrote);
        for (Node *n = v->nodes; n && r; n = n->vnext) r = !n->ndirty;
    }
    mutex_unlock(&v->lock);
    return r;
}
/* -EIO: the disk failed. If it did so at once the volume is still where it was, for what is in memory to be saved, and goes when asked again.
   m: the only mount of it; null: there is none any more, and whoever still has something of it is about to let go. */
static long unmount(Vol *v, Mount *m)
{
    mutex_lock(&mounting);
    bool was = atomic_load(&v->failed);
    long r = 0;
    disks_sync();
    if (m && !was && atomic_load(&v->failed)) r = -EIO;
    for (bool out = r; !out;) {
        disks_hold(true), mutex_lock(&tree);
        bool used = in_use(v, m);
        out = true;
        if (used) out = m, r = m ? -EBUSY : 0;
        else if (m && !mount_away(m)) r = -EBUSY; /* nobody gets in any more after this; so what has been written since is the last */
        mutex_unlock(&tree), disks_hold(false);
        if (!out) thread_sleep(1000000);
    }
    for (bool gone = r; !gone;) {
        disks_sync();
        rw_lock(&vols_lock, true), disks_hold(true);
        if ((gone = written(v))) {
            Vol **t = &vols;
            while (*t != v) t = &(*t)->next;
            *t = v->next;
        }
        disks_hold(false), rw_unlock(&vols_lock);
    }
    if (!r) {
        Blk *b = v->b;
        if (!ours(v->p) && !atomic_load(&v->failed) && rest(v)) failed(v, "writing failed");
        if (!was && atomic_load(&v->failed)) r = -EIO;
        if (v->p->tell && !atomic_load(&v->failed)) trim(v, 0, v->nblocks, 1, false); /* nobody else would tell the disk */
        kprintf("%s: volume %s is unmounted%s\n", b->name, v->label, r ? ", and what was written last is not on it" : "");
        vol_free(v), part_leave(b, TAKE_MOUNT);
    }
    mutex_unlock(&mounting);
    return r;
}
void vols_rest(void)
{
    rw_lock(&vols_lock, false);
    for (Vol *v = vols; v; v = v->next) {
        if (ours(v->p)) continue;
        vol_commit(v);
        mutex_lock(&v->commit);
        if (!atomic_load(&v->failed) && rest(v)) failed(v, "writing failed");
        mutex_unlock(&v->commit);
    }
    rw_unlock(&vols_lock);
}
long vol_unmount(Vol *v, Mount *m) { return unmount(v, m); }
void vol_close(Vol *v) { unmount(v, nullptr); }
