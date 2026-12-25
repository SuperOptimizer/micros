/* The contents of files on volumes. What is read stays in memory, a page (which is a block) at a time, for as long as
   nothing else needs the room; what is written waits there, and gets its place on the disk only when it goes there: a
   file written in many small pieces lies on the disk in one. It goes after a few seconds, when half the memory set aside
   is full of it, or when a program asks (fsync, sync).

   The memory is taken 2 MiB at a time as it is needed, up to an eighth of the machine's (cache=MiB on the command
   line), and kept: taken page by page from the allocator it would leave no large pages for anybody else.

   A page is found by its file and place in a hash. That is in 64 parts with a lock each, so that processors that want different
   things seldom meet: 64 blocks of a file that lie together are in one part, and those after them in any other. A part's lock guards its
   chains and the pages in them, and is held for moments only: whoever uses a page's memory has it pinned. A page being read in is there
   but not `valid`; whoever wants it waits. Nobody holds two parts at once. Pages in no part are free (`pool`), or in the hands of who
   has just taken them out to put them elsewhere. Which pages of a file are dirty is the file's own business, for whoever has it
   locked for writing; the files that have any are in a list with a lock of its own (`todo`). Those two locks come after a part's.

   Who reads a file from one end to the other should not wait for the disk at every step, so what comes next is asked for ahead of
   time. The first page of each such stretch is marked with its length; whoever comes by the mark, and that is when he has all of
   the stretch before him, asks for the one after it, twice as long, up to 4 MiB. The marks are in the pages, so any number of readers go
   through one file at once, each at his own place, and a file that is all here costs nothing but the marks. */
#include "fs.h"

typedef struct {
    _Atomic(Node *) n; /* null: nobody's */
    uint64_t at;
    uint32_t hnext, dnext; /* in its hash chain, or among the free; among its file's dirty ones */
    uint32_t maps; /* how many processes' tables have it (share.c). While there are any it stays */
    uint16_t pins, mark; /* mark: here begins a stretch of so many pages, and what follows it has not been asked for */
    _Atomic uint16_t home; /* 1 + the part that it is in, or 0. Changed with that part's lock held only, so whoever has the lock and finds it here can believe it */
    bool valid, dirty, used /* since the hand last passed */, held /* it has been promised a block */;
} CPage;
enum { PER = 512, LIST = 512, FEW = 32, FAR = 1024 }; /* pages in 2 MiB; the most in one request to a disk; the shortest and the longest stretch read ahead */
enum { PARTS = 64, STRETCH = 64 };
typedef struct {
    alignas(64) Spin lock;
    WaitQ filled;
    uint32_t *hash;
} Part;
static Part parts[PARTS];
static CPage *pg; /* from 1: 0 is none */
static uint32_t cap, nhash; /* nhash: chains in each part */
static uint64_t *chunk;
static uint32_t *where; /* 1 + the number of the chunk that is at so many times 2 MiB of the machine's memory */
static _Atomic uint32_t nmapped; /* pages with `maps` */
static struct {
    alignas(64) Spin lock;
    uint32_t freed;
    _Atomic uint32_t made;
} pool;
alignas(64) static _Atomic uint32_t hand;
static struct {
    alignas(64) Spin lock;
    Node *first, *last;
} todo;
static _Atomic uint32_t ndirty;
static struct {
    Spin lock;
    WaitQ wait;
    atomic_bool work;
    bool now;
} writer;

static uint64_t phys(uint32_t i) { return chunk[(i - 1) / PER] + (i - 1) % PER * PAGE; }
uint64_t cache_bytes(void) { return atomic_load(&pool.made) * PAGE; }
static Part *part_of(const Node *n, uint64_t at) { return &parts[((uint64_t)n / 64 * 0x9e3779b97f4a7c15 + at / STRETCH * 0xff51afd7ed558ccd) >> 40 & (PARTS - 1)]; }
/* The following four: the part of block `at`, or of page i, is locked. */
static uint32_t *slot(const Node *n, uint64_t at) { return &part_of(n, at)->hash[((uint64_t)n / 64 * 0x9e3779b97f4a7c15 + at * 0xff51afd7ed558ccd) >> 32 & (nhash - 1)]; }
static uint32_t find(const Node *n, uint64_t at)
{
    uint32_t i = *slot(n, at);
    while (i && (pg[i].n != n || pg[i].at != at)) i = pg[i].hnext;
    return i;
}
static void unhash(uint32_t i)
{
    uint32_t *p = slot(pg[i].n, pg[i].at);
    while (*p != i) p = &pg[*p].hnext;
    *p = pg[i].hnext, pg[i].n = nullptr, pg[i].home = 0;
}
static void give(const uint32_t *ids, uint32_t k) /* pages that are in no part: they are free (a part may be locked) */
{
    if (!k) return;
    uint64_t f = spin_lock(&pool.lock);
    while (k--) pg[ids[k]].hnext = pool.freed, pool.freed = ids[k];
    spin_unlock(&pool.lock, f);
}
static void discard(uint32_t i) { unhash(i), give(&i, 1); }

/* Up to `want` pages that are nobody's any more: free ones, or new ones, or what has not been used for longest, more or less. How many;
   fewer if the others are in use just now. No lock held. */
static uint32_t spare(uint32_t *ids, uint32_t want)
{
    uint32_t got = 0, made;
    uint64_t f = spin_lock(&pool.lock);
    for (;;) {
        for (; got < want && pool.freed; pool.freed = pg[pool.freed].hnext) ids[got++] = pool.freed;
        made = pool.made;
        if (got == want || made >= cap || pmm_free_bytes() <= RESERVE + 2 * MiB || !(chunk[made / PER] = page_alloc(ORDER_2M))) break;
        for (uint32_t k = made + PER; k > made; k--) pg[k].hnext = pool.freed, pool.freed = k;
        where[chunk[made / PER] / (PER * PAGE)] = made / PER + 1;
        pool.made = made + PER;
    }
    spin_unlock(&pool.lock, f);
    uint32_t home = 0; /* the part we have locked, as in CPage */
    for (uint32_t tries = MIN(2 * made, 8192); got < want && tries; tries--) {
        uint32_t i = atomic_fetch_add(&hand, 1) % made + 1, h = pg[i].home; /* (whom the page belongs to can change until we have the lock) */
        if (home && (h != home || i % 64 == 0)) spin_unlock(&parts[home - 1].lock, f), home = 0;
        if (!h) continue;
        if (!home) f = spin_lock(&parts[(home = h) - 1].lock);
        CPage *p = &pg[i];
        if (p->home != home || p->pins || p->maps || p->dirty || !p->valid) continue;
        if (p->used) p->used = false;
        else unhash(i), ids[got++] = i, tries = MIN(2 * made, 8192);
    }
    if (home) spin_unlock(&parts[home - 1].lock, f);
    return got;
}
static void unpin(uint32_t i)
{
    Part *p = &parts[pg[i].home - 1]; /* (it stays there while it is pinned) */
    uint64_t f = spin_lock(&p->lock);
    pg[i].pins--;
    spin_unlock(&p->lock, f);
}
/* How many blocks from `at` on, of `most`, are here (or: are not)? */
static uint64_t run_of(const Node *n, uint64_t at, uint64_t most, bool here)
{
    uint64_t k = 0;
    for (bool same = true; same && k < most;) {
        Part *p = part_of(n, at + k);
        uint64_t f = spin_lock(&p->lock);
        do same = !find(n, at + k) == !here;
        while (same && ++k < most && (at + k) % STRETCH);
        spin_unlock(&p->lock, f);
    }
    return k;
}
static uint64_t blocks(uint64_t size) { return UP(size, PAGE) / PAGE; }
static uint64_t most_of(const Node *n) { return n->vol->fat ? n->vol->most : FILE_MAX; }
static long price(const Vol *v, uint64_t at, uint64_t m) { return (long)(UP(at + m, v->clu) - UP(at, v->clu)); } /* what m blocks from `at` on take, when all before them are there */

void disk_stir(bool now)
{
    if (atomic_load(&writer.work) && !now) return;
    uint64_t f = spin_lock(&writer.lock);
    writer.work = true, writer.now |= now;
    wq_wake(&writer.wait, 1);
    spin_unlock(&writer.lock, f);
}

/* Pages for up to `want` blocks from `at` on, none of which is there yet: how many, their numbers in ids and their memory in list. They are
   pinned, with nothing in them yet. *there: the first is here already, or it may not come now: the caller is to look again. */
static uint32_t claim(Node *n, uint64_t at, uint64_t want, uint32_t *ids, uint64_t *list, bool *there)
{
    uint32_t k = 0, got = (uint32_t)run_of(n, at, want, false);
    if ((*there = !got)) return 0;
    got = spare(ids, got);
    for (bool on = true; on && k < got;) {
        Part *p = part_of(n, at + k);
        uint64_t f = spin_lock(&p->lock);
        do {
            if (!(on = !find(n, at + k) && !n->over)) break; /* somebody else has been quicker, or is writing past us */
            CPage *c = &pg[ids[k]];
            uint32_t *s = slot(n, at + k);
            c->n = n, c->at = at + k, c->hnext = *s, c->pins = 1, c->mark = 0, c->valid = c->dirty = c->held = false, c->used = true;
            c->home = (uint16_t)(p - parts + 1), *s = ids[k], list[k] = phys(ids[k]);
        } while (++k < got && (at + k) % STRETCH);
        spin_unlock(&p->lock, f);
    }
    give(ids + k, got - k);
    *there = !k && got;
    return k;
}
static void came(Node *n, uint64_t at, const uint32_t *ids, const uint64_t *list, uint32_t k, bool well) /* and now they are read, or not */
{
    if (at + k > n->size / PAGE) memset((char *)P2V(list[k - 1]) + n->size % PAGE, 0, PAGE - n->size % PAGE); /* what lies past the end is anything */
    for (uint32_t i = 0; i < k;) {
        Part *p = part_of(n, at + i);
        uint64_t f = spin_lock(&p->lock);
        do {
            pg[ids[i]].pins = 0, pg[ids[i]].valid = well;
            if (!well) discard(ids[i]);
        } while (++i < k && (at + i) % STRETCH);
        wq_wake(&p->filled, ALL);
        spin_unlock(&p->lock, f);
    }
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
    else if (disk >= FAT_ODD) {
        for (uint32_t i = 0; i < k && !r; i++)
            if (!(n->vol->still ? squash_read(n->vol, disk + i - FAT_ODD, list[i]) : fat_odd_read(n->vol, disk + i, list[i]))) r = -EIO;
    } else if (n->vol->b->pages(n->vol->b, vol_lba(n->vol, disk), list, k, false))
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
    if (!disk || disk >= FAT_ODD) return 0; /* a hole: nothing to wait for */
    Ahead *a = kmalloc(sizeof *a);
    if (!a || !(lpa = page_alloc(0))) {
        kfree(a);
        return 0;
    }
    *a = (Ahead){.io.done = ahead_done, .n = n, .at = at, .list = P2V(lpa)};
    uint32_t k = a->k = claim(n, at, MIN(MIN(want, LIST), run), a->ids, a->list, &there);
    rw_again(&n->lock);
    if (k && n->vol->b->begin(n->vol->b, vol_lba(n->vol, disk), a->list, k, false, &a->io)) return k;
    if (k) came(n, at, a->ids, a->list, k, false);
    rw_unlock(&n->lock);
    page_free(lpa, 0);
    kfree(a);
    return 0;
}
static void ahead(Node *n, uint64_t at, uint64_t want) /* the next stretch, or what is missing of it; n->lock held for reading */
{
    uint64_t end = blocks(n->size), got;
    if (at >= end) return;
    want = MIN(MIN(want, end - at), MAX(cap / 16, 1));
    got = run_of(n, at, want, true); /* some of it may be here */
    for (uint32_t k, tries = 8; got < want && tries-- && (k = ahead_some(n, at + got, want - got)); got += k) {}
    Part *p = part_of(n, at);
    uint64_t f = spin_lock(&p->lock);
    uint32_t i = got ? find(n, at) : 0;
    if (i) pg[i].mark = (uint16_t)got;
    spin_unlock(&p->lock, f);
}
/* Block `at` is not here. Is somebody going through the file who will want what comes after it? He is if the eight before it are here. */
static bool onward(Node *n, uint64_t at)
{
    uint64_t k = MIN(at, 8);
    return run_of(n, at - k, k, true) == k;
}

static long move(uint64_t buf, void *k, uint64_t n, bool write, bool user)
{
    if (user) return write ? copy_in(k, buf, n) : copy_out(buf, k, n);
    write ? memcpy(k, (void *)buf, n) : memcpy((void *)buf, k, n);
    return 0;
}
/* Up to a page from the disk, and the cache does not get it: what it had would be out of date in a moment. */
static long read_past(Node *n, uint64_t buf, uint64_t len, uint64_t off, bool user)
{
    uint64_t at = off / PAGE, run, disk = map_find(n, at, &run), pa = page_zalloc(0);
    if (!pa) return -ENOMEM;
    long r = disk && n->vol->b->pages(n->vol->b, vol_lba(n->vol, disk), &pa, 1, false) ? -EIO : 0;
    if (!r) r = move(buf, (char *)P2V(pa) + off % PAGE, len, false, user);
    page_free(pa, 0);
    return r;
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
        Part *p = part_of(n, at); /* and no further than that goes */
        uint64_t next = 0, f = spin_lock(&p->lock);
        for (uint32_t i; k < countof(ids) && at + k <= last && (!k || (at + k) % STRETCH) && (i = find(n, at + k));) {
            if (pg[i].valid) {
                if (pg[i].mark && !alone) mark = pg[i].mark, next = at + k + mark, pg[i].mark = 0;
                pg[i].pins++, pg[i].used = true, ids[k++] = i;
            } else if (k)
                break;
            else
                wq_sleep(&p->filled, &p->lock);
        }
        spin_unlock(&p->lock, f);
        if (mark) ahead(n, next, MIN(MAX(2 * mark, FEW), FAR));
        if (!k && n->over) {
            uint64_t c = MIN(len - done, PAGE - (off + done) % PAGE);
            if (!(err = read_past(n, buf + done, c, off + done, user))) done += c;
            continue;
        }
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
        f = spin_lock(&p->lock);
        for (uint32_t i = 0; i < k; i++) pg[ids[i]].pins--;
        spin_unlock(&p->lock, f);
    }
    return done ? (long)done : err;
}
/* The program's memory may be a file's itself, even this one's, and not there. That cannot be seen to with a file locked: the copy ended there,
   and is made from there on once that memory has come. */
static bool come(uint64_t buf, uint64_t left, bool write)
{
    Space *s = this_thread()->proc ? this_thread()->proc->space : nullptr;
    if (!left || !s || !s->shares || !urange(buf, left)) return false;
    uint64_t n = MIN(left, PAGE), a = uvm_flags(s->root, buf) | uvm_flags(s->root, buf + n - 1); /* (a copy goes a page of the file's at a time, and that may be in two of the program's) */
    return (a & PTE_FILE) && (write ? uread(buf, n) : ureach(buf, n));
}
#define AGAIN(some, write) \
    do { \
        uint64_t all = 0; \
        long got; \
        do { \
            this_thread()->still++; \
            got = some; \
            this_thread()->still--; \
            if (got > 0) all += (uint64_t)got; \
        } while (all < len && got && (got > 0 || got == -EFAULT) && come(buf + all, len - all, write)); \
        return all ? (long)all : got; \
    } while (0)
static long read_all(Node *n, uint64_t buf, uint64_t len, uint64_t off, bool user)
{
    rw_lock(&n->lock, false);
    long r = read_some(n, buf, len, off, user, false);
    rw_unlock(&n->lock);
    return r;
}
long file_read(Node *n, uint64_t buf, uint64_t len, uint64_t off, bool user)
{
    if (!user) return read_all(n, buf, len, off, false);
    AGAIN(read_all(n, buf + all, len - all, off + all, true), false);
}

/* ---- straight into a program's memory, or from it (O_DIRECT) ---- */

/* For whole pages, to where a page of the program begins. What the cache has is read from there: it may be newer than the disk. What is written
   takes the place of what the cache had, which is thrown away.

   Whoever writes over blocks that the file has, and of which the cache has none, needs the file only as a reader does: any number do so at once. They
   say so first (n->over), and then look whether the cache has any; and who brings something into the cache looks for that under the lock that
   the other has to take to look. So one of them sees the other. All else (new blocks, a longer file, something in the cache) is for one at a time. */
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
   there or not the program's to write to. write: the other way, to block `to` of the disk and those after it, or, if that is 0, to where the
   file has them; if anything of it fails it is an error. */
static long straight(Node *n, uint64_t buf, const uint64_t *pa /* or null: these pages are meant, and no program's memory */, uint64_t at, uint64_t want, bool write, uint64_t to)
{
    enum { LEGS = 4 };
    Blk *b = n->vol->b;
    Space *s = pa ? nullptr : this_thread()->proc->space;
    Flight t = {.failed = ~0ull};
    Leg leg[LEGS] = {0};
    uint64_t off = 0, run, f;
    bool nomem = false;
    if (s) rw_lock(&s->lent, false);
    for (uint64_t k; off < want; off += k) {
        uint64_t disk = to ? run = want - off, to + off : map_find(n, at + off, &run), lba = vol_lba(n->vol, disk);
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
        if (pa) k = MIN(MIN(run, want - off), LIST), memcpy(l->list, pa + off, k * sizeof *pa);
        else if (!(k = uvm_pages(s->root, buf + off * PAGE, (uint32_t)MIN(MIN(run, want - off), LIST), !write, l->list))) break;
        l->io = (BlkIo){.done = leg_done}, l->f = &t, l->at = off, l->busy = true;
        f = spin_lock(&t.lock);
        t.left++;
        spin_unlock(&t.lock, f);
        if (off + k < want && b->begin(b, lba, l->list, (uint32_t)k, write, &l->io)) continue; /* the last one is for us to wait for anyway */
        l->io.status = b->pages(b, lba, l->list, (uint32_t)k, write) ? 1 : 0;
        leg_done(&l->io);
    }
    f = spin_lock(&t.lock);
    while (t.left) wq_sleep(&t.wait, &t.lock);
    spin_unlock(&t.lock, f);
    if (s) rw_unlock(&s->lent);
    for (int i = 0; i < LEGS; i++)
        if (leg[i].list) page_free(V2P(leg[i].list), 0);
    if (write) atomic_store(&n->vol->wrote, true); /* (now, and not before: who makes it last until then would not have made it) */
    if (write && t.failed != ~0ull) return -EIO;
    off = MIN(off, t.failed);
    return off ? (long)off : t.failed != ~0ull ? -EIO : nomem ? -ENOMEM : 0;
}
/* Whether the cache has block `at`, and for how many, of `most`, that is so. (What comes there meanwhile is what the disk has, too.) */
static bool cached(Node *n, uint64_t at, uint64_t most, uint64_t *run)
{
    if ((*run = run_of(n, at, most, true))) return true;
    *run = MAX(run_of(n, at, most, false), 1);
    return false;
}
static long direct(Node *n, uint64_t buf, uint64_t len, uint64_t off)
{
    static const char none[PAGE];
    if ((buf | off) % PAGE || !urange(buf, len) || n->odd) return read_all(n, buf, len, off, true);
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
                if ((r = straight(n, buf + done, nullptr, at, k, false, 0)) < 0) break;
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

long file_direct(Node *n, uint64_t buf, uint64_t len, uint64_t off) { AGAIN(direct(n, buf + all, len - all, off + all), false); }

/* ---- to the disk ---- */

static void dirty_node(Node *n, bool on) /* todo locked: among the files that have something to write, at the end; or no longer */
{
    if (on) {
        n->dnext = nullptr, n->dprev = todo.last;
        *(todo.last ? &todo.last->dnext : &todo.first) = n, todo.last = n;
    } else {
        *(n->dprev ? &n->dprev->dnext : &todo.first) = n->dnext;
        *(n->dnext ? &n->dnext->dprev : &todo.last) = n->dprev;
    }
}
static void clean(Node *n, uint32_t i) /* page i has nothing to write any more: it was written, or given up; n locked for writing */
{
    Part *p = &parts[pg[i].home - 1]; /* (where it stays as long as it is dirty) */
    if (pg[i].held) atomic_fetch_sub(&n->vol->promised, price(n->vol, pg[i].at, 1)), atomic_fetch_sub(&n->nheld, 1);
    uint64_t f = spin_lock(&p->lock);
    pg[i].dirty = pg[i].held = false;
    spin_unlock(&p->lock, f);
    atomic_fetch_sub(&ndirty, 1);
    if (--n->ndirty) return;
    f = spin_lock(&todo.lock);
    dirty_node(n, false);
    spin_unlock(&todo.lock, f);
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
        if (b->pages(b, vol_lba(n->vol, disk + i), list, (uint32_t)k, true)) return -EIO;
    }
    return 0;
}
static void tidy(Node *n) /* zeroes after its end, where programs that had its last page mapped could write */
{
    uint64_t at = n->size / PAGE;
    if (!n->scribbled || !(n->size % PAGE)) return;
    Part *p = part_of(n, at);
    uint64_t f = spin_lock(&p->lock);
    uint32_t i = find(n, at);
    if (i && pg[i].valid) memset((char *)P2V(phys(i)) + n->size % PAGE, 0, PAGE - n->size % PAGE);
    spin_unlock(&p->lock, f);
}
static void broken(Vol *v, long r)
{
    if (!atomic_exchange(&v->failed, true)) kprintf("%s: writing failed (%ld): nothing more is written to it\n", v->name, r);
}
long file_flush(Node *n, bool attrs)
{
    Vol *v = n->vol;
    uint32_t count = n->ndirty, *ids = nullptr, nnew = 0, cnew = 0;
    Ext *new = nullptr; /* blocks that got a place now; the file has them once all is written, all at once and with its new size */
    long r = 0;
    bool moved = false;
    if (count) {
        uint64_t lpa = page_alloc(0);
        if (!lpa || !(ids = kmalloc(count * sizeof *ids))) {
            if (lpa) page_free(lpa, 0);
            return -ENOMEM;
        }
        uint32_t k = count;
        for (uint32_t i = n->dirty; i; i = pg[i].dnext) ids[--k] = i;
        sort(ids, count);
        if (n->nwriting) { /* what is written is what it is now: who writes to one of them after this comes here first, and waits until that is done */
            for (uint32_t i = 0; i < count; i++) shares_still(n, pg[ids[i]].at);
            shares_flush(n, pg[ids[0]].at, pg[ids[count - 1]].at + 1);
        }
        tidy(n);
        for (uint32_t i = 0, m; i < count && !r; i += m) { /* stretches of the file that are, or can be, in one place */
            uint64_t at = pg[ids[i]].at, run, disk = map_find(n, at, &run);
            for (m = 1; i + m < count && m < run && pg[ids[i + m]].at == at + m;) m++;
            if (atomic_load(&v->failed)) r = -EIO;
            else if (disk && disk < FAT_ODD) r = put(n, ids + i, disk, m, P2V(lpa));
            else {
                const bool odd = disk; /* it gets a block of its own */
                uint64_t got = 0, goal = nnew && new[nnew - 1].at + new[nnew - 1].count == at ? new[nnew - 1].disk + new[nnew - 1].count - 1 :
                                         at ? map_find(n, at - 1, &run) : 0;
                mutex_lock(&v->lock);
                disk = vol_room(v, at, goal < FAT_ODD ? goal : 0, m, &got);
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
                new[nnew++] = (Ext){at, disk, m}, moved |= odd;
            }
        }
        page_free(lpa, 0);
    }
    if (!r && (count || attrs || n->dsize != n->size)) {
        mutex_lock(&v->lock);
        for (uint32_t i = 0; i < nnew && !r; i++)
            if ((moved && !map_punch(n, new[i].at, new[i].at + new[i].count)) || !map_put(n, new[i].at, new[i].disk, new[i].count)) r = -ENOMEM;
        n->dsize = n->size;
        log_inode(n);
        mutex_unlock(&v->lock);
    }
    kfree(new);
    if (count) {
        if (r) broken(v, r);
        n->dirty = 0;
        for (uint32_t i = 0; i < count; i++) clean(n, ids[i]);
        kfree(ids);
    }
    return r;
}
static RwLock flushing; /* for reading by who writes a file back, which keeps the file and its blocks, also if it is removed meanwhile */
static bool flush_one(void) /* the file that has waited longest; false: there is none */
{
    rw_lock(&flushing, false);
    uint64_t f = spin_lock(&todo.lock);
    Node *n = todo.first;
    int refs = n ? atomic_load(&n->refs) : 0;
    while (refs && !atomic_compare_exchange_weak(&n->refs, &refs, refs + 1)) {}
    if (refs) dirty_node(n, false), dirty_node(n, true); /* to the end of the line, in case it is written to for ever */
    spin_unlock(&todo.lock, f);
    if (refs) {
        rw_lock(&n->lock, true);
        if (n->ndirty) file_flush(n, false);
        rw_unlock(&n->lock);
        node_put(n);
    }
    rw_unlock(&flushing);
    if (n && !refs) thread_sleep(100000); /* it is just going */
    return n;
}
void disks_hold(bool on) { on ? rw_lock(&flushing, true) : rw_unlock(&flushing); }
void disks_sync(void)
{
    uint32_t count = 0;
    uint64_t f = spin_lock(&todo.lock);
    for (Node *n = todo.first; n; n = n->dnext) count++;
    spin_unlock(&todo.lock, f);
    while (count-- && flush_one()) {}
    rw_lock(&vols_lock, false);
    for (Vol *v = vols; v; v = v->next) vol_commit(v);
    rw_unlock(&vols_lock);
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
        Part *p = part_of(n, at);
        uint64_t f = spin_lock(&p->lock), list;
        uint32_t i = find(n, at), id;
        if (i) pg[i].pins++, pg[i].used = true;
        spin_unlock(&p->lock, f);
        bool there, new = !i && !(load && at < blocks(n->size)) && claim(n, at, 1, &id, &list, &there);
        if (new) {
            memset(P2V(list), 0, PAGE);
            i = id;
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
    const uint64_t disk = map_find(n, p->at, &run);
    const bool held = !disk || disk >= FAT_ODD;
    const long cost = held ? price(v, p->at, 1) : 0;
    if (held && atomic_fetch_add(&v->promised, cost) + cost + (long)v->margin > atomic_load(&v->nfree)) {
        atomic_fetch_sub(&v->promised, cost);
        return false;
    }
    p->held = held, p->dirty = true, p->dnext = n->dirty, n->dirty = i; /* (pinned: nobody looks at these until unpin) */
    atomic_fetch_add(&ndirty, 1), atomic_fetch_add(&n->nheld, held);
    if (!n->ndirty++) {
        uint64_t f = spin_lock(&todo.lock);
        dirty_node(n, true);
        spin_unlock(&todo.lock, f);
    }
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
    if (n->vol->fat && off > n->size) return -EAGAIN; /* (somebody has just made it shorter: file_fill comes first) */
    if (off + len > n->size) tidy(n);
    if (!err && off + len > n->size && off / PAGE > n->size / PAGE) err = settle(n);
    while (!err && done < len) {
        uint64_t at = (off + done) / PAGE, o = (off + done) % PAGE, c = MIN(len - done, PAGE - o);
        bool fresh;
        uint32_t i = page_of(n, at, c < PAGE, &fresh, &err);
        if (!i) break;
        if ((err = move(buf + done, (char *)P2V(phys(i)) + o, c, true, user)) || !make_dirty(n, i)) {
            if (!err) err = -ENOSPC;
            if (pg[i].maps) make_dirty(n, i); /* (half of it may have come, and is seen) */
            Part *p = part_of(n, at);
            uint64_t f = spin_lock(&p->lock);
            pg[i].pins--;
            if (!pg[i].dirty && !pg[i].maps) discard(i); /* (half of it may have come) */
            spin_unlock(&p->lock, f);
            break;
        }
        unpin(i);
        done += c;
        n->size = MAX(n->size, off + done); /* (at once: the next page may have to wait for these to be written, and that tells the disk the size) */
    }
    if (done) n->mtime = wall_ns();
    return done ? (long)done : err;
}
bool more_room(Vol *v) /* there was none: may there be now? Some may only wait to be told of */
{
    rw_lock(&flushing, true), rw_unlock(&flushing); /* what is being written back now may be a file that is gone */
    return !vol_frees(v) || !vol_commit(v);
}
static long write_all(Node *n, uint64_t buf, uint64_t len, uint64_t off, bool user)
{
    uint64_t done = 0;
    long r = 0;
    bool again = false;
    if (off > most_of(n) || len > most_of(n) - off) return -EFBIG;
    while (done < len) {
        while (ndirty > cap / 2 && flush_one()) {}
        uint64_t some = MIN(len - done, MIN(MiB, cap * PAGE / 16));
        if (n->vol->fat && off + done > n->size && (r = file_fill(n, n->size, off + done, false))) break;
        rw_lock(&n->lock, true);
        r = write_some(n, buf + done, some, off + done, user);
        rw_unlock(&n->lock);
        if (r == -EAGAIN || (r == -ENOSPC && !again && (again = true) && more_room(n->vol))) continue;
        if (r <= 0) break;
        done += (uint64_t)r;
    }
    return done ? (long)done : r;
}

long file_write(Node *n, uint64_t buf, uint64_t len, uint64_t off, bool user)
{
    if (!user) return write_all(n, buf, len, off, false);
    AGAIN(write_all(n, buf + all, len - all, off + all, true), true);
}

static void drop(Node *n, uint64_t from, uint64_t to) /* its pages from `from` up to `to` are gone, written or not */
{
    if (n->shares) shares_forget(n, from, to);
    for (uint32_t *p = &n->dirty, i; (i = *p);) {
        if (pg[i].at < from || pg[i].at >= to) p = &pg[i].dnext;
        else *p = pg[i].dnext, clean(n, i);
    }
    uint32_t made = pool.made;
    if (to > from && to - from > made) { /* fewer pages than places to look: through the pages, then */
        for (uint32_t i = 1; i <= made; i++) {
            uint32_t h = pg[i].n == n ? pg[i].home : 0; /* (no more of them come, but any may be taken for something else) */
            if (!h) continue;
            uint64_t f = spin_lock(&parts[h - 1].lock);
            if (pg[i].home == h && pg[i].n == n && pg[i].at >= from && pg[i].at < to) discard(i);
            spin_unlock(&parts[h - 1].lock, f);
        }
        return;
    }
    while (from < to) {
        Part *p = part_of(n, from);
        uint64_t f = spin_lock(&p->lock);
        do {
            uint32_t i = find(n, from);
            if (i) discard(i);
        } while (++from < to && from % STRETCH);
        spin_unlock(&p->lock, f);
    }
}
/* k blocks of the program's memory to blocks `at` on of the file, which is ours alone: how many went, or an error. 0: there is no room, or that
   memory is not a disk's to read. */
static long place(Node *n, uint64_t buf, const uint64_t *pa /* as with straight */, uint64_t at, uint64_t k)
{
    Vol *v = n->vol;
    uint64_t done = 0, run;
    if (v->fat && at * PAGE > n->size) return -EAGAIN;
    if (n->shares) shares_forget(n, at, at + k); /* (who wants them waits until this is done) */
    if ((at + k) * PAGE > n->size) tidy(n);
    long r = at > n->size / PAGE ? settle(n) : 0;
    if (!r && n->ndirty && n->dsize < (at + k) * PAGE) r = file_flush(n, false); /* the disk is about to be told a size, and has to have all before that */
    while (!r && done < k) {
        uint64_t disk = map_find(n, at + done, &run), m = MIN(k - done, run), new = 0;
        if (!disk) {
            const long cost = price(v, at + done, m);
            if (atomic_fetch_add(&v->promised, cost) + cost + (long)v->margin > atomic_load(&v->nfree)) {
                atomic_fetch_sub(&v->promised, cost);
                break;
            }
            uint64_t goal = at + done ? map_find(n, at + done - 1, &run) : 0;
            mutex_lock(&v->lock);
            disk = vol_room(v, at + done, goal, m, &new);
            mutex_unlock(&v->lock);
            atomic_fetch_sub(&v->promised, cost);
            if (!disk) break;
            m = new;
        }
        long w = straight(n, buf + done * PAGE, pa ? pa + done : nullptr, at + done, m, true, disk);
        uint64_t went = w > 0 ? (uint64_t)w : 0;
        if (w == -EIO) broken(v, w);
        mutex_lock(&v->lock);
        if (new > went) vol_unalloc(v, disk + went, new - went);
        if (went) {
            if (new && !map_put(n, at + done, disk, went)) broken(v, r = -ENOMEM);
            if ((at + done + went) * PAGE > n->size) n->size = n->dsize = (at + done + went) * PAGE;
            n->mtime = wall_ns();
            log_inode(n);
        }
        mutex_unlock(&v->lock);
        if (went) drop(n, at + done, at + done + went);
        done += went;
        if (w < 0) r = w;
        if (went < m) break;
    }
    return done ? (long)done : r;
}
static bool all_there(Node *n, uint64_t at, uint64_t k) /* the file has blocks for all of these */
{
    for (uint64_t run; k && map_find(n, at, &run);) run = MIN(run, k), at += run, k -= run;
    return !k;
}
static long direct_write(Node *n, uint64_t buf, uint64_t len, uint64_t off)
{
    if ((buf | off) % PAGE || !urange(buf, len) || off > most_of(n) || len > most_of(n) - off) return write_all(n, buf, len, off, true);
    Vol *v = n->vol;
    uint64_t done = 0;
    long r = 0;
    bool again = false;
    if (n->odd) return write_all(n, buf, len, off, true);
    while (len - done >= PAGE) {
        if (v->fat && off + done > n->size && (r = file_fill(n, n->size, off + done, false))) break;
        uint64_t at = (off + done) / PAGE, k = MIN((len - done) / PAGE, 8 * LIST);
        if (atomic_load(&v->failed)) {
            r = -EIO;
            break;
        }
        rw_lock(&n->lock, false);
        atomic_fetch_add(&n->over, 1);
        r = (at + k) * PAGE <= n->size && all_there(n, at, k) && run_of(n, at, k, false) == k ? straight(n, buf + done, nullptr, at, k, true, 0) : 0;
        atomic_fetch_sub(&n->over, 1);
        if (r == -EIO) broken(v, r);
        if (r > 0) {
            uint64_t now = wall_ns(), was = n->mtime;
            n->mtime = now;
            if (now / 1000000000 != was / 1000000000) mutex_lock(&v->lock), log_inode(n), mutex_unlock(&v->lock); /* (not each time: they may be many) */
        }
        rw_unlock(&n->lock);
        if (r == -EIO) break;
        if (r > 0) {
            done += (uint64_t)r * PAGE;
            continue;
        }
        while (ndirty > cap / 2 && flush_one()) {}
        rw_lock(&n->lock, true);
        if ((r = place(n, buf + done, nullptr, at, k)) > 0) r *= PAGE;
        else if (!r) r = write_some(n, buf + done, MIN(k * PAGE, MIN(MiB, cap * PAGE / 16)), off + done, true); /* by way of the cache, then */
        rw_unlock(&n->lock);
        if (r == -EAGAIN || (r == -ENOSPC && !again && (again = true) && more_room(v))) continue;
        if (r <= 0) break;
        done += (uint64_t)r;
    }
    if (len - done && len - done < PAGE && (r = write_all(n, buf + done, len - done, off + done, true)) > 0) done += (uint64_t)r;
    return done ? (long)done : r;
}
/* The same for a file that is a disk itself (loop.c), from and to pages of the kernel's: k of them, whole blocks of the file. The cache keeps nothing of it, and
   nobody has to wait for room in it: who writes may be just he who is to make some. The file gets no longer. 0, or an error. */
long file_pages(Node *n, const uint64_t *pa, uint64_t at, uint64_t k, bool write)
{
    long r = 0;
    bool again = false;
    for (uint64_t got, run; k && r >= 0; at += got, pa += got, k -= got) {
        const uint64_t off = at * PAGE;
        got = 1;
        rw_lock(&n->lock, false);
        const uint64_t size = n->size, whole = MIN(k, size / PAGE > at ? size / PAGE - at : 0);
        if (off >= size) {
            if (!write) memset(P2V(*pa), 0, PAGE);
            rw_unlock(&n->lock);
        } else if (!write) {
            const bool has = cached(n, at, MIN(whole ? whole : 1, 8 * LIST), &run);
            if (!has && !map_find(n, at, &(uint64_t){0})) memset(P2V(*pa), 0, PAGE);
            else if (has || !whole || n->odd) {
                if ((r = read_some(n, (uint64_t)P2V(*pa), PAGE, off, false, true)) >= 0) memset((char *)P2V(*pa) + r, 0, PAGE - (uint64_t)r);
            } else if ((r = straight(n, 0, pa, at, MIN(run, whole), false, 0)) > 0) got = (uint64_t)r;
            else if (!r) r = -ENOMEM;
            rw_unlock(&n->lock);
        } else {
            if (atomic_load(&n->vol->failed)) return rw_unlock(&n->lock), -EIO;
            atomic_fetch_add(&n->over, 1);
            r = whole && !n->odd && all_there(n, at, whole) && run_of(n, at, whole, false) == whole ? straight(n, 0, pa, at, whole, true, 0) : 0;
            atomic_fetch_sub(&n->over, 1);
            if (r == -EIO) broken(n->vol, r);
            if (r > 0) got = (uint64_t)r, n->mtime = wall_ns();
            rw_unlock(&n->lock);
            if (r) continue;
            rw_lock(&n->lock, true);
            if (n->size != size) got = 0;
            else if (whole && !n->odd) {
                if ((r = place(n, 0, pa, at, whole)) > 0) got = (uint64_t)r;
                else if (!r) r = -ENOSPC;
            } else
                r = write_some(n, (uint64_t)P2V(*pa), MIN(PAGE, size - off), off, false);
            rw_unlock(&n->lock);
            if (r == -ENOSPC && !again && (again = true) && more_room(n->vol)) r = 0, got = 0;
        }
    }
    return MIN(r, 0);
}
static bool written(Node *n, uint64_t at, uint64_t *run) /* the page is data: it has a block, or is to get one (what is read from a hole is kept as a page, too) */
{
    if (map_find(n, at, run)) return true;
    *run = 1;
    Part *p = part_of(n, at);
    const uint64_t f = spin_lock(&p->lock);
    const uint32_t i = find(n, at);
    const bool r = i && pg[i].dirty;
    spin_unlock(&p->lock, f);
    return r;
}
uint64_t file_seek(Node *n, uint64_t off, bool hole)
{
    rw_lock(&n->lock, false);
    uint64_t at = off / PAGE, run = 1;
    const uint64_t end = blocks(n->size);
    while (at < end && written(n, at, &run) == hole) at += run;
    off = at < end ? MAX(off, at * PAGE) : n->size;
    rw_unlock(&n->lock);
    return MIN(off, n->size);
}
long file_fill(Node *n, uint64_t off, uint64_t end, bool over)
{
    static const uint8_t none[PAGE];
    long r = 0;
    bool again = false;
    for (uint64_t c, k; off < end; off += c) {
        while (ndirty > cap / 2 && flush_one()) {}
        c = MIN(end - off, PAGE - off % PAGE);
        rw_lock(&n->lock, true);
        const bool has = map_find(n, off / PAGE, &k) || cached(n, off / PAGE, 1, &k);
        const uint64_t from = has == over ? off : MAX(off, n->size); /* (after the end there is nothing, whatever the page holds) */
        r = from < off + c ? write_some(n, (uint64_t)none, off + c - from, from, false) : 0;
        rw_unlock(&n->lock);
        if (r == -EAGAIN) off = MIN(off, n->size), c = 0;
        else if (r == -ENOSPC && !again && (again = true) && more_room(n->vol)) c = 0;
        else if (r < 0) return r;
    }
    return 0;
}
long file_punch(Node *n, uint64_t off, uint64_t end)
{
    const uint64_t a = blocks(off), b = end >= n->size ? blocks(n->size) : end / PAGE;
    if (off >= n->size) return 0;
    long r = a > b ? file_fill(n, off, MIN(end, n->size), true) : off % PAGE ? file_fill(n, off, MIN(a * PAGE, n->size), true) : 0; /* (it gets no longer) */
    if (r || a > b) return r;
    if (end < n->size && end % PAGE && (r = file_fill(n, b * PAGE, end, true))) return r;
    if (a == b) return 0;
    rw_lock(&n->lock, true);
    if (atomic_load(&n->vol->failed)) r = -EIO;
    else {
        drop(n, a, b);
        mutex_lock(&n->vol->lock);
        if (!map_punch(n, a, b)) r = -ENOMEM;
        n->mtime = n->ctime = wall_ns(), log_inode(n);
        mutex_unlock(&n->vol->lock);
    }
    rw_unlock(&n->lock);
    return r;
}
long file_direct_write(Node *n, uint64_t buf, uint64_t len, uint64_t off) { AGAIN(direct_write(n, buf + all, len - all, off + all), true); }
void file_drop(Node *n) { drop(n, 0, blocks(n->size)); }
long file_truncate(Node *n, uint64_t size)
{
    Vol *v = n->vol;
    if (atomic_load(&v->failed)) return -EIO;
    if (size > n->size) {
        tidy(n);
        long r = settle(n);
        if (r) return r;
        n->size = size, n->mtime = wall_ns();
        return file_flush(n, true);
    }
    drop(n, blocks(size), blocks(n->size));
    if (size % PAGE) {
        Part *p = part_of(n, size / PAGE);
        uint64_t f = spin_lock(&p->lock);
        uint32_t i = find(n, size / PAGE);
        if (i) memset((char *)P2V(phys(i)) + size % PAGE, 0, PAGE - size % PAGE);
        spin_unlock(&p->lock, f);
    }
    mutex_lock(&v->lock);
    map_cut(n, blocks(size));
    n->size = size, n->dsize = MIN(n->dsize, size), n->mtime = wall_ns();
    log_inode(n);
    mutex_unlock(&v->lock);
    return 0;
}

/* ---- for who has files mapped (share.c) ---- */

static void mapped(uint32_t i, uint64_t *pa) /* its part locked */
{
    if (!pg[i].maps++) atomic_fetch_add(&nmapped, 1);
    pg[i].used = true, *pa = phys(i);
}
uint64_t file_page(Node *n, uint64_t at, bool write, long *err)
{
    uint64_t pa = 0;
    if (at >= blocks(n->size)) return *err = -ERANGE, 0;
    if (write) {
        bool fresh;
        uint32_t i = atomic_load(&n->vol->failed) ? (*err = -EIO, 0) : page_of(n, at, true, &fresh, err);
        if (!i) return 0;
        bool ok = make_dirty(n, i);
        Part *p = part_of(n, at);
        uint64_t f = spin_lock(&p->lock);
        pg[i].pins--;
        if (ok) mapped(i, &pa);
        spin_unlock(&p->lock, f);
        if (ok) n->mtime = wall_ns();
        else *err = -ENOSPC;
        return pa;
    }
    for (;;) {
        Part *p = part_of(n, at);
        uint64_t f = spin_lock(&p->lock);
        uint32_t i = find(n, at), mark = 0;
        if (i && !pg[i].valid) {
            wq_sleep(&p->filled, &p->lock);
            spin_unlock(&p->lock, f);
            continue;
        }
        if (i) mark = pg[i].mark, pg[i].mark = 0, mapped(i, &pa);
        spin_unlock(&p->lock, f);
        if (mark) ahead(n, at + mark, MIN(MAX(2 * mark, FEW), FAR));
        if (i) return pa;
        if (n->over) return *err = -EAGAIN, 0; /* the disk is getting it from elsewhere just now */
        bool on = onward(n, at);
        long r = fill(n, at, on ? FEW : 1, on);
        if (r) return *err = r < 0 ? r : -EAGAIN, 0;
    }
}
uint64_t file_here(Node *n, uint64_t at)
{
    uint64_t pa = 0;
    if (at >= blocks(n->size)) return 0;
    Part *p = part_of(n, at);
    uint64_t f = spin_lock(&p->lock);
    uint32_t i = find(n, at);
    if (i && pg[i].valid && !pg[i].mark) mapped(i, &pa);
    spin_unlock(&p->lock, f);
    return pa;
}
void cache_left(uint64_t pa)
{
    uint32_t i = (where[pa / (PER * PAGE)] - 1) * PER + (uint32_t)(pa / PAGE % PER) + 1;
    Part *p = &parts[pg[i].home - 1]; /* (it stays there while it is mapped) */
    uint64_t f = spin_lock(&p->lock);
    assert(pg[i].maps);
    if (!--pg[i].maps) atomic_fetch_sub(&nmapped, 1);
    spin_unlock(&p->lock, f);
}
bool cache_crowded(void) { return nmapped > cap / 4; }
void cache_room(void)
{
    while (ndirty > cap / 2 && flush_one()) {}
}

bool cache_init(void)
{
    if (cap) return true;
    const char *s = cmdline_get("cache");
    uint64_t mib = 0;
    for (; s && *s >= '0' && *s <= '9'; s++) mib = mib * 10 + (uint64_t)(*s - '0');
    uint64_t want = MIN(MAX(mib ? mib * MiB : pmm_total_bytes() / 8, 8 * MiB), 1024 * GiB) / PAGE / PER * PER;
    nhash = 16;
    while (nhash * PARTS < want) nhash *= 2;
    uint32_t *hash = kzalloc((uint64_t)nhash * PARTS * sizeof *hash);
    pg = kzalloc((want + 1) * sizeof *pg), chunk = kzalloc(want / PER * sizeof *chunk);
    where = kzalloc((boot->dmap_size / (PER * PAGE) + 1) * sizeof *where);
    if (!pg || !hash || !chunk || !where) {
        kfree(pg), kfree(hash), kfree(chunk), kfree(where);
        kprintf("fs: no memory for the disk cache (cache=MiB asks for less)\n");
        return false;
    }
    for (int i = 0; i < PARTS; i++) parts[i].hash = hash + (uint64_t)i * nhash;
    cap = (uint32_t)want;
    thread_spawn(write_back, nullptr, "disks", -1);
    return true;
}
