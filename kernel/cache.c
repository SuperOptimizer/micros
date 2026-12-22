/* The contents of files on volumes. What is read stays in memory, a page (which is a block) at a time, for as long as
   nothing else needs the room; what is written waits there, and gets its place on the disk only when it goes there: a
   file written in many small pieces lies on the disk in one. It goes after a few seconds, when half the memory set aside
   is full of it, or when a program asks (fsync, sync).

   The memory is taken 2 MiB at a time as it is needed, up to an eighth of the machine's (cache=MiB on the command
   line), and kept: taken page by page from the allocator it would leave no large pages for anybody else.

   A page is found by its file and place in a hash. `lock` guards all of that, and is held for moments only: whoever uses
   a page's memory has it pinned. A page being read in is there but not `valid`; whoever wants it waits.

   Who reads a file from one end to the other should not wait for the disk at every step, so what comes next is asked for ahead of
   time. The first page of each such stretch is marked with its length; whoever comes by the mark, and that is when he has all of
   the stretch before him, asks for the one after it, twice as long, up to 4 MiB. The marks are in the pages, so any number of readers go
   through one file at once, each at his own place, and a file that is all here costs nothing but the marks. */
#include "fs.h"

typedef struct {
    Node *n; /* null: nobody's */
    uint64_t at;
    uint32_t hnext, dnext; /* in its hash chain, or among the free; among its file's dirty ones */
    uint16_t pins, mark; /* mark: here begins a stretch of so many pages, and what follows it has not been asked for */
    bool valid, dirty, used /* since the hand last passed */, held /* it has been promised a block */;
} CPage;
enum { PER = 512, LIST = 512, FEW = 32, FAR = 1024 }; /* pages in 2 MiB; the most in one request to a disk; the shortest and the longest stretch read ahead */
static Spin lock;
static CPage *pg; /* from 1: 0 is none */
static uint32_t cap, made, hand, freed, *hash, nhash;
static uint64_t *chunk;
static uint32_t ndirty;
static Node *dirty_nodes, *dirty_last;
static WaitQ filled;
static struct {
    Spin lock;
    WaitQ wait;
    atomic_bool work;
    bool now;
} writer;

static uint64_t phys(uint32_t i) { return chunk[(i - 1) / PER] + (i - 1) % PER * PAGE; }
uint64_t cache_bytes(void) { return made * PAGE; }
static uint32_t *slot(Node *n, uint64_t at) { return &hash[((uint64_t)n / 64 * 0x9e3779b97f4a7c15 + at * 0xff51afd7ed558ccd) >> 32 & (nhash - 1)]; }
static uint32_t find(Node *n, uint64_t at)
{
    uint32_t i = *slot(n, at);
    while (i && (pg[i].n != n || pg[i].at != at)) i = pg[i].hnext;
    return i;
}
static void unhash(uint32_t i)
{
    uint32_t *p = slot(pg[i].n, pg[i].at);
    while (*p != i) p = &pg[*p].hnext;
    *p = pg[i].hnext, pg[i].n = nullptr;
}
static void discard(uint32_t i) { unhash(i), pg[i].hnext = freed, freed = i; }
/* A page for block `at` of n, pinned and with nothing in it yet; 0: every one is in use just now. */
static uint32_t take(Node *n, uint64_t at)
{
    uint32_t i = freed;
    if (i)
        freed = pg[i].hnext;
    else {
        if (made < cap && pmm_free_bytes() > RESERVE + 2 * MiB && (chunk[made / PER] = page_alloc(ORDER_2M))) {
            for (uint32_t k = made + PER; k > made; k--) pg[k].hnext = freed, freed = k;
            made += PER;
            return take(n, at);
        }
        for (uint32_t tries = MIN(2 * made, 8192); tries-- && !i;) {
            CPage *p = &pg[hand = hand >= made ? 1 : hand + 1];
            if (!p->n || p->pins || p->dirty || !p->valid) continue;
            if (p->used) p->used = false;
            else i = hand;
        }
        if (!i) return 0;
        unhash(i);
    }
    uint32_t *s = slot(n, at);
    pg[i] = (CPage){.n = n, .at = at, .hnext = *s, .pins = 1, .used = true};
    return *s = i;
}
static void unpin(uint32_t i)
{
    uint64_t f = spin_lock(&lock);
    pg[i].pins--;
    spin_unlock(&lock, f);
}
static uint64_t blocks(uint64_t size) { return UP(size, PAGE) / PAGE; }

void disk_stir(bool now)
{
    if (atomic_load(&writer.work) && !now) return;
    uint64_t f = spin_lock(&writer.lock);
    writer.work = true, writer.now |= now;
    wq_wake(&writer.wait, 1);
    spin_unlock(&writer.lock, f);
}

/* Pages for up to `want` blocks from `at` on, none of which is there yet: how many, their numbers in ids and their memory in list. */
static uint32_t claim(Node *n, uint64_t at, uint64_t want, uint32_t *ids, uint64_t *list, bool *there)
{
    uint32_t k = 0;
    uint64_t f = spin_lock(&lock);
    *there = find(n, at);
    while (!*there && k < want && !find(n, at + k) && (ids[k] = take(n, at + k))) list[k] = phys(ids[k]), k++;
    spin_unlock(&lock, f);
    return k;
}
static void came(Node *n, uint64_t at, const uint32_t *ids, const uint64_t *list, uint32_t k, bool well) /* and now they are read, or not */
{
    if (at + k > n->size / PAGE) memset((char *)P2V(list[k - 1]) + n->size % PAGE, 0, PAGE - n->size % PAGE); /* what lies past the end is anything */
    uint64_t f = spin_lock(&lock);
    for (uint32_t i = 0; i < k; i++) {
        pg[ids[i]].pins = 0, pg[ids[i]].valid = well;
        if (!well) discard(ids[i]);
    }
    wq_wake(&filled, ALL);
    spin_unlock(&lock, f);
}
/* Up to `want` blocks from `at` on, none of which is there yet, read in with one request: 0, an error, or 1 if there was no page
   to be had. It may be fewer. The file is locked, one way or the other. */
static long fill(Node *n, uint64_t at, uint64_t want, bool mark)
{
    uint64_t run, disk = map_find(n, at, &run), lpa = page_alloc(0), *list = P2V(lpa);
    uint32_t ids[LIST];
    bool there;
    if (!lpa) return -ENOMEM;
    uint32_t k = claim(n, at, MIN(MIN(want, LIST), MIN(run, blocks(n->size) - at)), ids, list, &there);
    if (!k) {
        page_free(lpa, 0);
        return there ? 0 : 1;
    }
    long r = 0;
    if (mark) pg[ids[0]].mark = (uint16_t)k; /* (ours until it is valid) */
    if (!disk)
        for (uint32_t i = 0; i < k; i++) memset(P2V(list[i]), 0, PAGE);
    else if (n->vol->b->pages(n->vol->b, disk * (PAGE / n->vol->b->block_size), list, k, false))
        r = -EIO;
    came(n, at, ids, list, k, !r);
    page_free(lpa, 0);
    return r;
}

/* The same without waiting. The file stays locked for reading until it is done: nothing is cut off it, and none of its blocks
   given to another, while the disk writes to its pages. */
typedef struct {
    BlkIo io;
    Node *n;
    uint64_t at, *list;
    uint32_t k, ids[LIST];
} Ahead;
static void ahead_done(BlkIo *io)
{
    Ahead *a = (Ahead *)io; /* its first member */
    Node *n = a->n;
    came(n, a->at, a->ids, a->list, a->k, !io->status); /* (a failure is for whoever wants the page to find out) */
    page_free(V2P(a->list), 0);
    kfree(a);
    rw_unlock(&n->lock);
}
static uint32_t ahead_some(Node *n, uint64_t at, uint64_t want) /* one request: how many blocks it is for */
{
    uint64_t run, disk = map_find(n, at, &run), lpa;
    bool there;
    if (!disk) return 0; /* a hole: nothing to wait for */
    Ahead *a = kmalloc(sizeof *a);
    if (!a || !(lpa = page_alloc(0))) {
        kfree(a);
        return 0;
    }
    *a = (Ahead){.io.done = ahead_done, .n = n, .at = at, .list = P2V(lpa)};
    uint32_t k = a->k = claim(n, at, MIN(MIN(want, LIST), run), a->ids, a->list, &there);
    rw_again(&n->lock);
    if (k && n->vol->b->begin(n->vol->b, disk * (PAGE / n->vol->b->block_size), a->list, k, &a->io)) return k;
    if (k) came(n, at, a->ids, a->list, k, false);
    rw_unlock(&n->lock);
    page_free(lpa, 0);
    kfree(a);
    return 0;
}
static void ahead(Node *n, uint64_t at, uint64_t want) /* the next stretch, or what is missing of it; n->lock held for reading */
{
    uint64_t end = blocks(n->size), got = 0, f;
    if (at >= end) return;
    want = MIN(MIN(want, end - at), MAX(cap / 16, 1));
    for (bool here = true; here && got < want;) { /* some of it may be here */
        f = spin_lock(&lock);
        for (int i = 0; i < 64 && got < want && (here = find(n, at + got)); i++) got++;
        spin_unlock(&lock, f);
    }
    for (uint32_t k, tries = 8; got < want && tries-- && (k = ahead_some(n, at + got, want - got)); got += k) {}
    f = spin_lock(&lock);
    uint32_t i = got ? find(n, at) : 0;
    if (i) pg[i].mark = (uint16_t)got;
    spin_unlock(&lock, f);
}
/* Block `at` is not here. Is somebody going through the file who will want what comes after it? He is if the eight before it are here. */
static bool onward(Node *n, uint64_t at)
{
    bool yes = true;
    uint64_t f = spin_lock(&lock);
    for (uint64_t i = 1; yes && i <= 8 && i <= at; i++) yes = find(n, at - i);
    spin_unlock(&lock, f);
    return yes;
}

static long move(uint64_t buf, void *k, uint64_t n, bool write, bool user)
{
    if (user) return write ? copy_in(k, buf, n) : copy_out(buf, k, n);
    write ? memcpy(k, (void *)buf, n) : memcpy((void *)buf, k, n);
    return 0;
}
/* n->lock held for reading. alone: nothing is wanted but this. */
static long read_some(Node *n, uint64_t buf, uint64_t len, uint64_t off, bool user, bool alone)
{
    uint64_t done = 0;
    long err = 0;
    len = off < n->size ? MIN(len, n->size - off) : 0;
    while (!err && done < len) {
        uint64_t at = (off + done) / PAGE, last = (off + len - 1) / PAGE;
        uint32_t ids[32], k = 0, mark = 0;
        uint64_t next = 0, f = spin_lock(&lock);
        for (uint32_t i; k < countof(ids) && at + k <= last && (i = find(n, at + k));) {
            if (pg[i].valid) {
                if (pg[i].mark && !alone) mark = pg[i].mark, next = at + k + mark, pg[i].mark = 0;
                pg[i].pins++, pg[i].used = true, ids[k++] = i;
            } else if (k)
                break;
            else
                wq_sleep(&filled, &lock);
        }
        spin_unlock(&lock, f);
        if (mark) ahead(n, next, MIN(MAX(2 * mark, FEW), FAR));
        if (!k) { /* not here */
            bool on = !alone && onward(n, at);
            err = fill(n, at, on ? MAX(last - at + 1, FEW) : last - at + 1, on);
            if (err == 1) disk_stir(true), thread_sleep(1000000), err = 0;
            continue;
        }
        for (uint32_t i = 0; i < k && !err; i++) {
            uint64_t o = (off + done) % PAGE, c = MIN(len - done, PAGE - o);
            if (!(err = move(buf + done, (char *)P2V(phys(ids[i])) + o, c, false, user))) done += c;
        }
        f = spin_lock(&lock);
        for (uint32_t i = 0; i < k; i++) pg[ids[i]].pins--;
        spin_unlock(&lock, f);
    }
    return done ? (long)done : err;
}
long file_read(Node *n, uint64_t buf, uint64_t len, uint64_t off, bool user)
{
    rw_lock(&n->lock, false);
    long r = read_some(n, buf, len, off, user, false);
    rw_unlock(&n->lock);
    return r;
}

/* ---- straight into a program's memory (O_DIRECT) ---- */

/* For whole pages, to where a page of the program begins. What the cache has is taken from there: it may be newer than the disk. */
typedef struct {
    Spin lock;
    WaitQ wait;
    uint32_t left;   /* requests under way */
    uint64_t failed; /* the first block of the first one that did, or ~0 */
} Flight;
typedef struct {
    BlkIo io;
    Flight *f;
    bool busy;
    uint64_t at, *list; /* blocks from where all began */
} Leg;
static void leg_done(BlkIo *io)
{
    Leg *l = (Leg *)io; /* its first member */
    Flight *t = l->f;
    uint64_t f = spin_lock(&t->lock);
    if (io->status) t->failed = MIN(t->failed, l->at);
    l->busy = false, t->left--;
    wq_wake(&t->wait, 1);
    spin_unlock(&t->lock, f); /* the last that is seen of either */
}
/* Up to `want` blocks from `at` on, none of which the cache has: how many came, or an error. 0: the first is a hole, or the memory is not
   there or not the program's to write to. */
static long straight(Node *n, uint64_t buf, uint64_t at, uint64_t want)
{
    enum { LEGS = 4 };
    Blk *b = n->vol->b;
    Space *s = this_cpu()->cur->proc->space;
    Flight t = {.failed = ~0ull};
    Leg leg[LEGS] = {0};
    uint64_t off = 0, run, f;
    bool nomem = false;
    rw_lock(&s->lent, false);
    for (uint64_t k; off < want; off += k) {
        uint64_t disk = map_find(n, at + off, &run), lba = disk * (PAGE / b->block_size);
        Leg *l = nullptr;
        f = spin_lock(&t.lock);
        while (!l) {
            for (int i = 0; i < LEGS && !l; i++)
                if (!leg[i].busy) l = &leg[i];
            if (!l) wq_sleep(&t.wait, &t.lock);
        }
        bool bad = t.failed != ~0ull;
        spin_unlock(&t.lock, f);
        if (!disk || bad) break;
        if (!l->list) {
            uint64_t lpa = page_alloc(0);
            if ((nomem = !lpa)) break;
            l->list = P2V(lpa);
        }
        if (!(k = uvm_pages(s->root, buf + off * PAGE, (uint32_t)MIN(MIN(run, want - off), LIST), l->list))) break;
        l->io = (BlkIo){.done = leg_done}, l->f = &t, l->at = off, l->busy = true;
        f = spin_lock(&t.lock);
        t.left++;
        spin_unlock(&t.lock, f);
        if (off + k < want && b->begin(b, lba, l->list, (uint32_t)k, &l->io)) continue; /* the last one is for us to wait for anyway */
        l->io.status = b->pages(b, lba, l->list, (uint32_t)k, false) ? 1 : 0;
        leg_done(&l->io);
    }
    f = spin_lock(&t.lock);
    while (t.left) wq_sleep(&t.wait, &t.lock);
    spin_unlock(&t.lock, f);
    rw_unlock(&s->lent);
    for (int i = 0; i < LEGS; i++)
        if (leg[i].list) page_free(V2P(leg[i].list), 0);
    off = MIN(off, t.failed);
    return off ? (long)off : t.failed != ~0ull ? -EIO : nomem ? -ENOMEM : 0;
}
/* Whether the cache has block `at`, and for how many, of `most`, that is so. */
static bool cached(Node *n, uint64_t at, uint64_t most, uint64_t *run)
{
    uint64_t k = 1, f = spin_lock(&lock);
    bool has = find(n, at);
    for (; k < most && !find(n, at + k) == !has; k++)
        if (k % 64 == 0) spin_unlock(&lock, f), f = spin_lock(&lock);
    spin_unlock(&lock, f);
    *run = k;
    return has;
}
long file_direct(Node *n, uint64_t buf, uint64_t len, uint64_t off)
{
    static const char none[PAGE];
    if ((buf | off) % PAGE || !urange(buf, len)) return file_read(n, buf, len, off, true);
    uint64_t done = 0, k;
    long r = 0;
    rw_lock(&n->lock, false); /* nobody writes to the file, and no block of it is given to another, until this is done */
    len = off < n->size ? MIN(len, n->size - off) : 0;
    while (done < len) {
        uint64_t at = (off + done) / PAGE, whole = (len - done) / PAGE, part = len - done, run;
        if (whole) {
            bool has = cached(n, at, MIN(whole, 8 * LIST), &k);
            part = k * PAGE;
            if (!has && !map_find(n, at, &run)) { /* a hole */
                if ((r = copy_out(buf + done, none, PAGE))) break;
                done += PAGE;
                continue;
            }
            if (!has) {
                if ((r = straight(n, buf + done, at, k)) < 0) break;
                done += (uint64_t)r * PAGE;
                if (r) continue;
                part = PAGE; /* that page of the program's is not there, or not to be written to: a copy finds out what is to be done */
            }
        }
        if ((r = read_some(n, buf + done, part, off + done, true, true)) <= 0) break;
        done += (uint64_t)r;
    }
    rw_unlock(&n->lock);
    return done ? (long)done : r;
}

/* ---- to the disk ---- */

static void dirty_node(Node *n, bool on) /* lock held: among the files that have something to write, at the end; or no longer */
{
    if (on) {
        n->dnext = nullptr, n->dprev = dirty_last;
        *(dirty_last ? &dirty_last->dnext : &dirty_nodes) = n, dirty_last = n;
    } else {
        *(n->dprev ? &n->dprev->dnext : &dirty_nodes) = n->dnext;
        *(n->dnext ? &n->dnext->dprev : &dirty_last) = n->dprev;
    }
}
static void sort(uint32_t *a, uint32_t n) /* pages by their place in the file: mostly in order already */
{
    uint32_t i = 1;
    while (i < n && pg[a[i - 1]].at < pg[a[i]].at) i++;
    if (i >= n) return;
    for (uint32_t end = n, root = n / 2; end > 1;) { /* a heap */
        uint32_t v;
        if (root)
            v = a[--root];
        else
            v = a[--end], a[end] = a[0];
        uint32_t p = root;
        for (uint32_t c; (c = 2 * p + 1) < end; a[p] = a[c], p = c) {
            if (c + 1 < end && pg[a[c]].at < pg[a[c + 1]].at) c++;
            if (pg[a[c]].at <= pg[v].at) break;
        }
        a[p] = v;
    }
}
static long put(Node *n, const uint32_t *ids, uint64_t disk, uint64_t count, uint64_t *list)
{
    Blk *b = n->vol->b;
    atomic_store(&n->vol->wrote, true);
    for (uint64_t i = 0, k; i < count; i += k) {
        k = MIN(count - i, LIST);
        for (uint64_t j = 0; j < k; j++) list[j] = phys(ids[i + j]);
        if (b->pages(b, (disk + i) * (PAGE / b->block_size), list, (uint32_t)k, true)) return -EIO;
    }
    return 0;
}
long file_flush(Node *n, bool attrs)
{
    Vol *v = n->vol;
    uint32_t count = n->ndirty, *ids = nullptr, nnew = 0, cnew = 0;
    Ext *new = nullptr; /* blocks that got a place now; the file has them once all is written, all at once and with its new size */
    long r = 0;
    if (count) {
        uint64_t lpa = page_alloc(0);
        if (!lpa || !(ids = kmalloc(count * sizeof *ids))) {
            if (lpa) page_free(lpa, 0);
            return -ENOMEM;
        }
        uint32_t k = count;
        for (uint32_t i = n->dirty; i; i = pg[i].dnext) ids[--k] = i;
        sort(ids, count);
        for (uint32_t i = 0, m; i < count && !r; i += m) { /* stretches of the file that are, or can be, in one place */
            uint64_t at = pg[ids[i]].at, run, disk = map_find(n, at, &run);
            for (m = 1; i + m < count && m < run && pg[ids[i + m]].at == at + m;) m++;
            if (atomic_load(&v->failed)) r = -EIO;
            else if (disk) r = put(n, ids + i, disk, m, P2V(lpa));
            else {
                uint64_t got = 0, goal = nnew && new[nnew - 1].at + new[nnew - 1].count == at ? new[nnew - 1].disk + new[nnew - 1].count - 1 :
                                         at ? map_find(n, at - 1, &run) : 0;
                mutex_lock(&v->lock);
                disk = vol_alloc(v, goal ? goal + 1 : 0, m, &got);
                mutex_unlock(&v->lock);
                m = (uint32_t)got;
                if (!disk) {
                    r = -ENOSPC;
                    break;
                }
                r = put(n, ids + i, disk, m, P2V(lpa));
                if (nnew == cnew) {
                    Ext *a = kmalloc((cnew = MAX(2 * cnew, 16)) * sizeof *a);
                    if (a && nnew) memcpy(a, new, nnew * sizeof *a);
                    kfree(new), new = a;
                    if (!a) {
                        r = -ENOMEM;
                        break;
                    }
                }
                new[nnew++] = (Ext){at, disk, m};
            }
        }
        page_free(lpa, 0);
    }
    if (!r && (count || attrs || n->dsize != n->size)) {
        mutex_lock(&v->lock);
        for (uint32_t i = 0; i < nnew && !r; i++)
            if (!map_put(n, new[i].at, new[i].disk, new[i].count)) r = -ENOMEM;
        n->dsize = n->size;
        log_inode(n);
        mutex_unlock(&v->lock);
    }
    kfree(new);
    if (count) {
        if (r && !atomic_exchange(&v->failed, true)) kprintf("%s: writing failed (%ld): nothing more is written to it\n", v->name, r);
        uint64_t f = spin_lock(&lock); /* done with, or given up */
        for (uint32_t i = 0; i < count; i++) {
            CPage *p = &pg[ids[i]];
            if (p->held) atomic_fetch_sub(&v->promised, 1);
            p->dirty = p->held = false;
        }
        n->dirty = n->ndirty = 0, ndirty -= count;
        dirty_node(n, false);
        spin_unlock(&lock, f);
        kfree(ids);
    }
    return r;
}
static bool flush_one(void) /* the file that has waited longest; false: there is none */
{
    uint64_t f = spin_lock(&lock);
    Node *n = dirty_nodes;
    int refs = n ? atomic_load(&n->refs) : 0;
    while (refs && !atomic_compare_exchange_weak(&n->refs, &refs, refs + 1)) {}
    if (refs) dirty_node(n, false), dirty_node(n, true); /* to the end of the line, in case it is written to for ever */
    spin_unlock(&lock, f);
    if (!n) return false;
    if (!refs) { /* it is just going */
        thread_sleep(100000);
        return true;
    }
    rw_lock(&n->lock, true);
    if (n->ndirty) file_flush(n, false);
    rw_unlock(&n->lock);
    node_put(n);
    return true;
}
void disks_sync(void)
{
    uint32_t count = 0;
    uint64_t f = spin_lock(&lock);
    for (Node *n = dirty_nodes; n; n = n->dnext) count++;
    spin_unlock(&lock, f);
    while (count-- && flush_one()) {}
    for (Vol *v = vols; v; v = v->next) vol_commit(v);
}
static void write_back(void *)
{
    for (;;) {
        uint64_t f = spin_lock(&writer.lock);
        while (!writer.work) wq_sleep(&writer.wait, &writer.lock);
        for (uint64_t end = now_ns() + 5000000000; !writer.now && now_ns() < end;) wq_wait(&writer.wait, &writer.lock, end, 0);
        writer.work = writer.now = false;
        spin_unlock(&writer.lock, f);
        disks_sync();
    }
}

/* ---- writing ---- */

static void starved(Node *n) /* n is locked for writing, and there is no page to be had: its own are what we can free */
{
    if (n->ndirty) file_flush(n, false);
    else disk_stir(true), thread_sleep(1000000);
}
/* The page for block `at`, pinned and locked with its file; 0 and *err. load: what the file has there is wanted. *fresh: it was
   not there and holds zeroes. */
static uint32_t page_of(Node *n, uint64_t at, bool load, bool *fresh, long *err)
{
    *fresh = false;
    for (;;) {
        uint64_t f = spin_lock(&lock);
        uint32_t i = find(n, at);
        bool new = !i && !(load && at < blocks(n->size)) && (i = take(n, at));
        if (i && !new) pg[i].pins++, pg[i].used = true;
        spin_unlock(&lock, f);
        if (new) {
            memset(P2V(phys(i)), 0, PAGE);
            pg[i].valid = *fresh = true;
        }
        if (i) return i;
        long r = load && at < blocks(n->size) ? fill(n, at, 1, false) : 1;
        if (r < 0) {
            *err = r;
            return 0;
        }
        if (r) starved(n);
    }
}
static bool make_dirty(Node *n, uint32_t i) /* false: the disk has no room for it */
{
    Vol *v = n->vol;
    CPage *p = &pg[i];
    uint64_t run;
    if (p->dirty) return true;
    bool held = !map_find(n, p->at, &run);
    if (held && atomic_fetch_add(&v->promised, 1) + 1 + (long)v->margin > atomic_load(&v->nfree)) {
        atomic_fetch_sub(&v->promised, 1);
        return false;
    }
    uint64_t f = spin_lock(&lock);
    p->held = held, p->dirty = true, p->dnext = n->dirty, n->dirty = i, ndirty++;
    if (!n->ndirty++) dirty_node(n, true);
    spin_unlock(&lock, f);
    disk_stir(false);
    return true;
}
/* The file is about to grow past an end inside a block. What is in that block on the disk past the end was never the file's, and
   will be read as if it were: it goes there again, with zeroes. */
static long settle(Node *n)
{
    uint64_t at = n->size / PAGE, run;
    long err = 0;
    bool fresh;
    if (!(n->size % PAGE) || !map_find(n, at, &run)) return 0;
    uint32_t i = page_of(n, at, true, &fresh, &err);
    if (i) make_dirty(n, i), unpin(i);
    return err;
}
static long write_some(Node *n, uint64_t buf, uint64_t len, uint64_t off, bool user)
{
    uint64_t done = 0;
    long err = atomic_load(&n->vol->failed) ? -EIO : 0;
    if (!err && off + len > n->size && off / PAGE > n->size / PAGE) err = settle(n);
    while (!err && done < len) {
        uint64_t at = (off + done) / PAGE, o = (off + done) % PAGE, c = MIN(len - done, PAGE - o);
        bool fresh;
        uint32_t i = page_of(n, at, c < PAGE, &fresh, &err);
        if (!i) break;
        if ((err = move(buf + done, (char *)P2V(phys(i)) + o, c, true, user)) || !make_dirty(n, i)) {
            if (!err) err = -ENOSPC;
            uint64_t f = spin_lock(&lock);
            pg[i].pins--;
            if (!pg[i].dirty) discard(i); /* (half of it may have come) */
            spin_unlock(&lock, f);
            break;
        }
        unpin(i);
        done += c;
        n->size = MAX(n->size, off + done); /* (at once: the next page may have to wait for these to be written, and that tells the disk the size) */
    }
    if (done) n->mtime = wall_ns();
    return done ? (long)done : err;
}
long file_write(Node *n, uint64_t buf, uint64_t len, uint64_t off, bool user)
{
    uint64_t done = 0;
    long r = 0;
    bool again = false;
    if (off > FILE_MAX || len > FILE_MAX - off) return -EFBIG;
    while (done < len) {
        while (ndirty > cap / 2 && flush_one()) {}
        uint64_t some = MIN(len - done, MIN(MiB, cap * PAGE / 16));
        rw_lock(&n->lock, true);
        r = write_some(n, buf + done, some, off + done, user);
        rw_unlock(&n->lock);
        if (r == -ENOSPC && !again && vol_frees(n->vol)) { /* there is room that only waits to be told of */
            again = true;
            if (!vol_commit(n->vol)) continue;
        }
        if (r <= 0) break;
        done += (uint64_t)r;
    }
    return done ? (long)done : r;
}

static void drop(Node *n, uint64_t from, uint64_t to) /* its pages from `from` on are gone, written or not; there are none from `to` on */
{
    uint64_t f = spin_lock(&lock);
    for (uint32_t *p = &n->dirty, i; (i = *p);) {
        if (pg[i].at < from) {
            p = &pg[i].dnext;
            continue;
        }
        if (pg[i].held) atomic_fetch_sub(&n->vol->promised, 1);
        *p = pg[i].dnext, pg[i].dirty = pg[i].held = false, ndirty--;
        if (!--n->ndirty) dirty_node(n, false);
    }
    bool all = to > from && to - from > made; /* fewer pages than places to look: through the pages, then */
    for (uint64_t k = all ? 1 : from; k < (all ? made + 1 : to); k++) {
        uint32_t i = all ? (uint32_t)k : find(n, k);
        if (i && pg[i].n == n && pg[i].at >= from) discard(i);
        if (k % 1024 == 0) spin_unlock(&lock, f), f = spin_lock(&lock);
    }
    spin_unlock(&lock, f);
}
void file_drop(Node *n) { drop(n, 0, blocks(n->size)); }
long file_truncate(Node *n, uint64_t size)
{
    Vol *v = n->vol;
    if (atomic_load(&v->failed)) return -EIO;
    if (size > n->size) {
        long r = settle(n);
        if (r) return r;
        n->size = size, n->mtime = wall_ns();
        return file_flush(n, true);
    }
    drop(n, blocks(size), blocks(n->size));
    if (size % PAGE) {
        uint64_t f = spin_lock(&lock);
        uint32_t i = find(n, size / PAGE);
        if (i) memset((char *)P2V(phys(i)) + size % PAGE, 0, PAGE - size % PAGE);
        spin_unlock(&lock, f);
    }
    mutex_lock(&v->lock);
    map_cut(n, blocks(size));
    n->size = size, n->dsize = MIN(n->dsize, size), n->mtime = wall_ns();
    log_inode(n);
    mutex_unlock(&v->lock);
    return 0;
}

void cache_init(void)
{
    const char *s = cmdline_get("cache");
    uint64_t mib = 0;
    for (; s && *s >= '0' && *s <= '9'; s++) mib = mib * 10 + (uint64_t)(*s - '0');
    uint64_t want = MIN(MAX(mib ? mib * MiB : pmm_total_bytes() / 8, 8 * MiB), 1024 * GiB) / PAGE / PER * PER;
    nhash = 1024;
    while (nhash < want) nhash *= 2;
    pg = kzalloc((want + 1) * sizeof *pg), hash = kzalloc(nhash * sizeof *hash), chunk = kzalloc(want / PER * sizeof *chunk);
    if (!pg || !hash || !chunk) panic("no memory for the disk cache (cache=MiB asks for less)");
    cap = (uint32_t)want;
    thread_spawn(write_back, nullptr, "disks", -1);
}
