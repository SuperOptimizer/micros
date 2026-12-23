/* Files on volumes that programs have mapped shared (MAP_SHARED). What they have is the cache's own pages (cache.c), so whoever maps the file, reads
   it or writes it sees the same. An entry for such a page has PTE_FILE. At first it is a promise; who touches it gets the page, not to be written to yet.
   Who writes to it comes here again, and the page is among those that the disk is to get (and has a block promised there, or the program hears of it
   now, by a signal, and not never). When it is written there nobody may write to it any more without coming here first.

   A Share is a range of one process's memory that is one such mapping, or what is left of it. It keeps the file open.
   Locks: a process's `lock`, then the file's, then `list` for a moment. The shares of a file, and which of their pages are there, are changed with the
   file locked for writing only; pages come with it locked for reading. So whoever has the file locked knows all who can reach its pages, and may look at
   their tables: a process gives up its shares before those.

   A page that somebody has mapped cannot be used for anything else. If there are too many, the files that are mapped lose all their pages in
   turn: they are in the cache still, and come back when they are touched.

   A fault needs the file, so it cannot be dealt with where a spin lock is held, nor where a file is locked and a program's memory is being copied
   (Thread.still): the copy fails there, and whoever made it lets go of what he holds, calls ureach() or uread(), and tries again. */
#include "fs.h"

typedef struct Share Share;
struct Share {
    Space *s;
    File *f;
    uint64_t start, end, off;
    bool looks;            /* the file is open for reading only: nothing can be written this way */
    Share *next;           /* the process's (list) */
    Share *nnext, **nprev; /* the file's */
    Share *anext, *aprev;  /* all there are: those that lost their pages last at the end (list) */
};
static Spin list;
static Share all = {.anext = &all, .aprev = &all};

static Share *find(Space *s, uint64_t start, uint64_t end) /* list held: the first that has some of that */
{
    Share *best = nullptr;
    for (Share *h = s->shares; h; h = h->next)
        if (h->start < end && start < h->end && (!best || h->start < best->start)) best = h;
    return best;
}
static Share *find_now(Space *s, uint64_t start, uint64_t end)
{
    uint64_t f = spin_lock(&list);
    Share *h = find(s, start, end);
    spin_unlock(&list, f);
    return h;
}
static void enlist(Share *h) /* the file locked for writing */
{
    Node *n = h->f->node;
    if ((h->nnext = n->shares)) n->shares->nprev = &h->nnext;
    h->nprev = &n->shares, n->shares = h;
    if (!h->looks && !n->nwriting++) atomic_store(&n->mapped, true), n->scribbled = true;
    uint64_t f = spin_lock(&list);
    h->next = h->s->shares, h->s->shares = h;
    h->anext = all.anext, h->aprev = &all, all.anext->aprev = h, all.anext = h;
    spin_unlock(&list, f);
}
static void unlist(Share *h) /* the same */
{
    Node *n = h->f->node;
    if ((*h->nprev = h->nnext)) h->nnext->nprev = h->nprev;
    if (!h->looks && !--n->nwriting) atomic_store(&n->mapped, false);
    uint64_t f = spin_lock(&list);
    Share **pp = &h->s->shares;
    while (*pp != h) pp = &(*pp)->next;
    *pp = h->next;
    h->anext->aprev = h->aprev, h->aprev->anext = h->anext;
    spin_unlock(&list, f);
}

bool share_wants(File *f) { return f->node->vol; }
long share_map(Space *s, File *f, uint64_t va, uint64_t len, uint64_t off, uint64_t flags)
{
    Share *h = kmalloc(sizeof *h);
    if (!h || uvm_promise(s->root, va, len, flags | PTE_FILE)) return kfree(h), -ENOMEM;
    atomic_fetch_add(&f->refs, 1);
    *h = (Share){.s = s, .f = f, .start = va, .end = va + len, .off = off, .looks = flags & PTE_LOOK};
    rw_lock(&f->node->lock, true);
    enlist(h);
    rw_unlock(&f->node->lock);
    image_stale(f->node);
    return 0;
}
bool share_split(Space *s, uint64_t at) /* no share goes on across `at` from now on; false: no memory */
{
    Share *h = s->shares ? find_now(s, at - 1, at) : nullptr;
    if (!h || h->end == at) return true;
    Share *b = kmalloc(sizeof *b);
    if (!b) return false;
    Node *n = h->f->node;
    atomic_fetch_add(&h->f->refs, 1);
    rw_lock(&n->lock, true);
    *b = (Share){.s = s, .f = h->f, .start = at, .end = h->end, .off = h->off + (at - h->start), .looks = h->looks};
    enlist(b);
    uint64_t f = spin_lock(&list);
    h->end = at;
    spin_unlock(&list, f);
    rw_unlock(&n->lock);
    return true;
}
void share_unmap(Space *s, uint64_t start, uint64_t end) /* the shares there, which do not go on outside, end, and their memory is given back */
{
    if (!s->shares) return;
    for (Share *h; (h = find_now(s, start, end));) {
        Node *n = h->f->node;
        rw_lock(&n->lock, true);
        uvm_free(s->root, h->start, h->end - h->start);
        unlist(h);
        bool last = !h->looks && !n->nwriting;
        rw_unlock(&n->lock);
        if (last) image_stale(n);
        file_put(h->f), kfree(h);
    }
}
bool share_copy(Space *to, Space *from, const Vma *but) /* fork: `to` has the promises already, but for those ranges */
{
    for (Share *h = from->shares; h; h = h->next) { /* (from->lock is held) */
        uint64_t at = h->start;
        while (at < h->end) {
            uint64_t end = h->end, next = h->end;
            for (const Vma *v = but; v; v = v->next)
                if (v->start <= at && at < v->end) next = MIN(v->end, h->end), end = at;
                else if (v->start > at && end > at) end = MIN(end, v->start), next = end;
            if (end > at) {
                Share *c = kmalloc(sizeof *c);
                if (!c) return false;
                atomic_fetch_add(&h->f->refs, 1);
                *c = (Share){.s = to, .f = h->f, .start = at, .end = end, .off = h->off + (at - h->start), .looks = h->looks};
                rw_lock(&h->f->node->lock, true);
                enlist(c);
                rw_unlock(&h->f->node->lock);
            }
            at = next;
        }
    }
    return true;
}
/* mremap, of a range that has to be in one share: what of it fits is at `to`, `len` long, from now on. The rest is left for the caller to unmap */
long share_move(Space *s, uint64_t addr, uint64_t old, uint64_t to, uint64_t len, uint64_t flags)
{
    uint64_t keep = MIN(old, len);
    if (!share_split(s, addr) || !share_split(s, addr + old) || !share_split(s, addr + keep)) return -ENOMEM;
    Share *h = find_now(s, addr, addr + 1);
    Node *n = h->f->node;
    long r = 0;
    rw_lock(&n->lock, true);
    if (len > keep && uvm_promise(s->root, to + keep, len - keep, flags)) r = -ENOMEM;
    if (!r && to != addr && uvm_move(s->root, addr, to, keep)) r = -ENOMEM;
    if (r && len > keep) uvm_free(s->root, to + keep, len - keep);
    if (!r) {
        uint64_t f = spin_lock(&list);
        h->start = to, h->end = to + len;
        spin_unlock(&list, f);
    }
    rw_unlock(&n->lock);
    return r;
}
bool share_covers(Space *s, uint64_t start, uint64_t end, bool *any) /* one has all of that; *any: some of it is a share's */
{
    Share *h = s->shares ? find_now(s, start, end) : nullptr;
    *any = h;
    return h && h->start <= start && h->end >= end;
}
File *share_file(Space *s, uint64_t *va, uint64_t end) /* the file that is mapped at *va, or next after it; *va: where that ends. With a reference; or null */
{
    if (!s->shares) return nullptr;
    uint64_t f = spin_lock(&list);
    Share *h = find(s, *va, end);
    File *file = h ? h->f : nullptr;
    if (h) atomic_fetch_add(&file->refs, 1), *va = h->end;
    spin_unlock(&list, f);
    return file;
}
bool share_place(Space *s, uint64_t va, void **n, uint64_t *off) /* what stands for that memory, whoever has it mapped and wherever */
{
    if (!s->shares) return false;
    uint64_t f = spin_lock(&list);
    Share *h = find(s, va, va + 1);
    if (h) *n = h->f->node, *off = h->off + (va - h->start);
    spin_unlock(&list, f);
    return h;
}

/* ---- for the cache: the file is locked for writing ---- */

void shares_forget(Node *n, uint64_t from, uint64_t to) /* nobody has any of these blocks any more; who touches one comes for it again */
{
    for (Share *h = n->shares; h; h = h->nnext) {
        uint64_t a = MAX(from, h->off / PAGE), b = MIN(to, (h->off + (h->end - h->start)) / PAGE);
        if (a < b) uvm_forget(h->s->root, h->start + (a * PAGE - h->off), (b - a) * PAGE);
    }
}
void shares_still(Node *n, uint64_t at) /* nobody may write to it any more, once shares_flush has followed */
{
    for (Share *h = n->shares; h; h = h->nnext)
        if (!h->looks && at * PAGE >= h->off && at * PAGE - h->off < h->end - h->start) uvm_file_still(h->s->root, h->start + (at * PAGE - h->off));
}
void shares_flush(Node *n, uint64_t from, uint64_t to) /* ... of these: no processor remembers that it could */
{
    for (Share *h = n->shares; h; h = h->nnext) {
        uint64_t a = MAX(from, h->off / PAGE), b = MIN(to, (h->off + (h->end - h->start)) / PAGE);
        if (!h->looks && a < b) uvm_flush(h->s->root, h->start + (a * PAGE - h->off), (b - a) * PAGE);
    }
}

/* ---- faults ---- */

static void fewer(void) /* the file whose turn it is loses its pages, but not the cache */
{
    uint64_t f = spin_lock(&list);
    Share *h = all.aprev;
    Node *n = h == &all ? nullptr : node_ref(h->f->node);
    if (n) { /* and it is the last one's turn again */
        h->anext->aprev = h->aprev, h->aprev->anext = h->anext;
        h->anext = all.anext, h->aprev = &all, all.anext->aprev = h, all.anext = h;
    }
    spin_unlock(&list, f);
    if (!n) return;
    rw_lock(&n->lock, true);
    shares_forget(n, 0, ~0ull / PAGE);
    rw_unlock(&n->lock);
    node_put(n);
}
int share_touch(Space *s, uint64_t va, bool write)
{
    enum { AROUND = 16 };
    Thread *t = this_thread();
    if (!(rdflags() & 0x200) || t->still || !s->shares) return 0;
    va = DOWN(va, PAGE);
    uint64_t f = spin_lock(&list);
    Share *h = find(s, va, va + PAGE);
    Node *n = h ? node_ref(h->f->node) : nullptr;
    spin_unlock(&list, f);
    if (!n) return 0;
    int r = 0;
    for (int full = 0;;) {
        long err = 0;
        for (int i = 0; i < 1000 && cache_crowded(); i++) fewer();
        cache_room();
        rw_lock(&n->lock, write);
        h = find_now(s, va, va + PAGE); /* it stays now, if it is there still */
        if (h && h->f->node == n && !(write && h->looks)) {
            uint64_t at = (h->off + (va - h->start)) / PAGE, pa = file_page(n, at, write, &err);
            int got = pa ? uvm_file_map(s->root, va, pa, write) : 0;
            if (pa && got <= 0) cache_left(pa);
            r = pa ? got < 0 ? -1 : 1 : 0;
            for (uint64_t k = 1; r > 0 && !write && k < AROUND && va + k * PAGE < h->end && (pa = file_here(n, at + k)); k++) /* its neighbours that are here */
                if (uvm_file_map(s->root, va + k * PAGE, pa, false) <= 0) cache_left(pa);
        }
        rw_unlock(&n->lock);
        if (err == -EAGAIN) {
            disk_stir(true), thread_sleep(1000000);
            continue;
        }
        if (err == -ENOSPC && !full++ && more_room(n->vol)) continue;
        if (err) r = SHARE_BUS;
        break;
    }
    if (write && r > 0) image_stale(n);
    node_put(n);
    return r;
}
