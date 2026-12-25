/* Swap: memory that a process has not used for a while goes to a partition or a file that swapon named, and comes back when it is touched. Only what a
   process has for itself: not what is shared (tmpfs too), nor files' pages, which need no other place, nor what it has locked.

   What has gone is a promise of a page (vm.c) that says where: a slot of 4 KiB. A fork has the same slot; each that touches it gets a copy.
   A slot is free once nobody says so any more, and what was written there has been. Looked for are pages that have not been used since the last look
   (the processor marks them), process by process in turn: a thread does so in the background when memory gets short, and whoever finds none, for himself.

   Locks: `swapping`, for who sends pages away, one at a time; then only tries for a process's own (its lock, and `lent`), so that whoever has them can wait for
   memory; then the page tables'; then `lock`, for the slots. */
#include "fs.h"

enum { AREAS = 8, BATCH = 64, BUSY = 0x8000, MOST = 0x7f00, AT = 32 /* a slot's number: the area from this bit on */ };
typedef struct {
    File *file;
    Blk *b;
    const Vol *v; /* it is a file there, in these pieces; or null */
    Ext *run;
    uint32_t nrun, n /* slots, with 0, which is never used */, used, next;
    uint16_t *count; /* how many entries say each; BUSY: it is being written */
    int prio;
    bool on, going;
    char *name;
} Area;
static Area areas[AREAS];
static Spin lock;
static WaitQ settled; /* something has been written */
static Mutex swapping, turning; /* turning: swapon and swapoff, one at a time */
static atomic_int non;
static atomic_ulong nin, nout;
static struct {
    Spin lock;
    WaitQ wait;
    bool wanted;
} keeper;

static uint64_t low(void) { return RESERVE + MIN(pmm_total_bytes() / 32, 128 * MiB); }
void swap_totals(uint64_t *total, uint64_t *left, uint64_t *in, uint64_t *out) /* bytes; and pages, since the start */
{
    *total = *left = 0;
    uint64_t f = spin_lock(&lock);
    for (int i = 0; i < AREAS; i++)
        if (areas[i].on) *total += (uint64_t)(areas[i].n - 1) * PAGE, *left += (uint64_t)(areas[i].n - 1 - areas[i].used) * PAGE;
    spin_unlock(&lock, f);
    *in = atomic_load(&nin), *out = atomic_load(&nout);
}
uint64_t swap_bytes(bool left)
{
    uint64_t t, l, x;
    if (!atomic_load(&non)) return 0;
    swap_totals(&t, &l, &x, &x);
    return left ? l : t;
}
bool swap_says(int i, char *line, size_t cap) /* /proc/swaps; false: there are no more */
{
    uint64_t f = spin_lock(&lock);
    for (int k = 0; k < AREAS; k++) {
        const Area *a = &areas[k];
        if (!a->on || i--) continue;
        ksnprintf(line, cap, "%-39s %-15s %lu\t\t%lu\t\t%d\n", a->name, a->v ? "file" : "partition", (uint64_t)(a->n - 1) * (PAGE / KiB), (uint64_t)a->used * (PAGE / KiB), a->prio);
        spin_unlock(&lock, f);
        return true;
    }
    spin_unlock(&lock, f);
    return false;
}

/* ---- slots ---- */

uint64_t swap_slot(void) /* one for a page that is about to be written there; or 0 */
{
    uint64_t f = spin_lock(&lock), r = 0;
    Area *best = nullptr;
    for (int i = 0; i < AREAS; i++)
        if (areas[i].on && !areas[i].going && areas[i].used < areas[i].n - 1 && (!best || areas[i].prio > best->prio)) best = &areas[i];
    for (uint32_t tries = best ? best->n : 0, i = best ? best->next : 0; tries-- && !r; i++) {
        if (i >= best->n) i = 1;
        if (best->count[i]) continue;
        best->count[i] = 1 | BUSY, best->used++, best->next = i + 1;
        r = (uint64_t)(best - areas) << AT | i;
    }
    spin_unlock(&lock, f);
    return r;
}
bool swap_hold(uint64_t slot) /* one more says so */
{
    uint64_t f = spin_lock(&lock);
    uint16_t *c = &areas[slot >> AT].count[(uint32_t)slot];
    const bool ok = (*c & ~BUSY) < MOST;
    *c += ok;
    spin_unlock(&lock, f);
    return ok;
}
void swap_drop(uint64_t slot)
{
    uint64_t f = spin_lock(&lock);
    Area *a = &areas[slot >> AT];
    if (!--a->count[(uint32_t)slot]) a->used--;
    spin_unlock(&lock, f);
}
static uint64_t place_of(const Area *a, uint32_t i, uint32_t *n) /* where on the disk it is, and how many (of *n) follow it there */
{
    if (!a->v) return (uint64_t)i * (PAGE / a->b->block_size);
    uint32_t lo = 0, hi = a->nrun;
    while (lo < hi) {
        const uint32_t m = (lo + hi) / 2;
        if (a->run[m].at + a->run[m].count <= i) lo = m + 1;
        else hi = m;
    }
    *n = (uint32_t)MIN(*n, a->run[lo].at + a->run[lo].count - i);
    return vol_lba(a->v, a->run[lo].disk + (i - a->run[lo].at));
}
static bool io(uint64_t slot, uint64_t *list /* inside one page */, uint32_t n, bool write) /* slots that follow each other */
{
    const Area *a = &areas[slot >> AT];
    bool ok = true;
    for (uint32_t done = 0, k; done < n; done += k) {
        k = n - done;
        const uint64_t lba = place_of(a, (uint32_t)slot + done, &k);
        ok &= !a->b->pages(a->b, lba, list + done, k, write);
    }
    if (!ok) kprintf("swap: %s could not be %s\n", a->name, write ? "written" : "read");
    return ok;
}

/* ---- away ---- */

static uint32_t from(Space *s, uint64_t *hand, uint64_t end, bool now, uint32_t want, uint64_t *list, bool *round) /* how many pages it has lost, from *hand on. round: all of it has been looked at */
{
    uint64_t va[BATCH], pa[BATCH], slot[BATCH];
    uint32_t n = 0;
    *round = true;
    if (s->pinned || s->upfront || !mutex_try(&s->lock)) return 0;
    if (rw_try(&s->lent, true)) {
        n = uvm_evict(s->root, hand, end, now, s->locked, MIN(want, BATCH), va, pa, slot);
        *round = !*hand;
        rw_unlock(&s->lent);
    }
    mutex_unlock(&s->lock);
    for (uint32_t i = 0, k; i < n; i += k) { /* (nobody can reach them any more, and who touches them waits until they are written) */
        for (k = 1; i + k < n && slot[i + k] == slot[i] + k;) k++;
        memcpy(list, pa + i, k * sizeof *pa);
        const bool ok = io(slot[i], list, k, true);
        for (uint32_t j = i; j < i + k; j++) {
            const bool back = !ok && uvm_back(s->root, va[j], slot[j], pa[j]); /* it stays, then */
            uint64_t f = spin_lock(&lock);
            Area *a = &areas[slot[j] >> AT];
            uint16_t *c = &a->count[(uint32_t)slot[j]];
            *c &= (uint16_t)~BUSY;
            if (!*c) a->used--; /* (it was given up meanwhile) */
            spin_unlock(&lock, f);
            if (back) swap_drop(slot[j]);
            else page_free(pa[j], 0);
        }
        if (!ok) n = i;
    }
    uint64_t f = spin_lock(&lock);
    wq_wake(&settled, ALL);
    spin_unlock(&lock, f);
    atomic_fetch_add(&nout, n);
    return n;
}
static Space *left; /* (keeper.lock) that ended meanwhile: the keeper frees them, as who is here may hold anything */
static void let(Space *s)
{
    int refs = atomic_load(&s->refs);
    while (refs > 1)
        if (atomic_compare_exchange_weak(&s->refs, &refs, refs - 1)) return;
    uint64_t f = spin_lock(&keeper.lock);
    s->later = left, left = s, keeper.wanted = true;
    wq_wake(&keeper.wait, 1);
    spin_unlock(&keeper.lock, f);
}
uint32_t swap_out(uint32_t want) /* so many pages, or more: how many. For who can sleep */
{
    static int turn;
    static uint64_t list_at;
    uint32_t got = 0;
    if (!atomic_load(&non)) return 0;
    mutex_lock(&swapping);
    if (!list_at) list_at = page_alloc(0);
    for (int rounds = 0; list_at && got < want && rounds < 3 && swap_bytes(true);) { /* (twice round everybody: the first time says what has been used) */
        Space *s = proc_space_after(&turn);
        if (!s) {
            rounds++, turn = 0;
            continue;
        }
        bool round = false;
        const uint32_t k = from(s, &s->hand, USER_END, false, want - got, P2V(list_at), &round);
        got += k;
        if (!round) turn--; /* there is more of it */
        let(s);
    }
    mutex_unlock(&swapping);
    return got;
}
void swap_push(Space *s, uint64_t va, uint64_t end)
{
    uint64_t list = atomic_load(&non) ? page_alloc(0) : 0;
    for (bool round = false; list && !round && swap_bytes(true);) from(s, &va, end, true, BATCH, P2V(list), &round);
    if (list) page_free(list, 0);
}
bool swap_tight(void) { return atomic_load_explicit(&non, memory_order_relaxed) && pmm_free_bytes() < low(); }
void swap_stir(void) /* memory gets short: anywhere, but for an interrupt */
{
    if (!atomic_load(&non) || pmm_free_bytes() >= low() || keeper.wanted) return;
    uint64_t f = spin_lock(&keeper.lock);
    keeper.wanted = true;
    wq_wake(&keeper.wait, 1);
    spin_unlock(&keeper.lock, f);
}
bool swap_more(void) /* there was no memory: is there now? */
{
    return atomic_load(&non) && ((pmm_free_bytes() < low() && swap_out(2 * BATCH)) || pmm_free_bytes() >= RESERVE + 64 * PAGE);
}
void swap_ready(uint64_t bytes) /* so much is about to be needed at once, by who cannot wait half way: it is there now, if it can be */
{
    bytes = MIN(bytes, pmm_total_bytes() / 4) + 8 * MiB;
    while (atomic_load(&non) && pmm_free_bytes() < RESERVE + bytes && swap_out(4 * BATCH)) {}
}
static void keeps(void *)
{
    for (;;) {
        uint64_t f = spin_lock(&keeper.lock);
        while (!keeper.wanted) wq_sleep(&keeper.wait, &keeper.lock);
        Space *s = left;
        left = nullptr;
        spin_unlock(&keeper.lock, f);
        for (Space *next; s; s = next) next = s->later, space_put(s);
        while (pmm_free_bytes() < low() + low() / 2 && swap_out(4 * BATCH)) {}
        thread_sleep(20000000);
        f = spin_lock(&keeper.lock);
        keeper.wanted = left;
        spin_unlock(&keeper.lock, f);
    }
}

/* ---- and back ---- */

int swap_in(uint64_t root, uint64_t va) /* 1; 0: it was not away; -1: there is no memory, or the disk failed */
{
    enum { AROUND = 8 }; /* what was written with it comes with it */
    uint64_t slot[AROUND], lpa, *list;
    const uint32_t n = uvm_away(root, va, slot, AROUND);
    if (!n) return 0;
    int r = -1;
    uint32_t k = 0;
    uint64_t f = spin_lock(&lock);
    for (uint32_t i = 0; i < n; i++)
        while (areas[slot[i] >> AT].count[(uint32_t)slot[i]] & BUSY) wq_sleep(&settled, &lock);
    spin_unlock(&lock, f);
    if ((lpa = page_alloc(0))) {
        for (list = P2V(lpa); k < n && (pmm_free_bytes() >= RESERVE || (!k && swap_more() && pmm_free_bytes() >= RESERVE)) && (list[k] = page_alloc_for(0, false));) k++;
        const bool ok = k && io(slot[0], list, k, false);
        for (uint32_t i = 0; i < k; i++)
            if (!ok || !uvm_back(root, va + i * PAGE, slot[i], list[i])) page_free(list[i], 0);
            else swap_drop(slot[i]);
        if (ok) r = 1, atomic_fetch_add(&nin, k);
        page_free(lpa, 0);
    }
    for (uint32_t i = 0; i < n; i++) swap_drop(slot[i]); /* (uvm_away held them) */
    return r;
}

/* ---- on and off ---- */

static void end(Area *a)
{
    if (a->v) a->file->node->swapped = false;
    if (a->file) file_put(a->file);
    kfree(a->run), kfree(a->name);
    if (a->count) page_free(V2P(a->count), (unsigned)a->next);
    *a = (Area){0};
}
long swap_on(Place at /* the references are taken */, char *name /* taken */, uint64_t flags)
{
    enum { PREFER = 0x8000, DISCARDS = 0x70000 };
    static int falling = -2;
    uint32_t *head = nullptr;
    long r = flags & ~(uint64_t)(PREFER | 0x7fff | DISCARDS) ? -EINVAL : 0;
    Area a = {.name = name, .prio = flags & PREFER ? (int)(flags & 0x7fff) : falling};
    uint64_t pages = 0;
    int k = 0;
    mutex_lock(&turning);
    if (!r) r = fs_open_for(at, &a.file); /* for reading and writing */
    else place_put(at);
    Node *n = r ? nullptr : a.file->node;
    while (!r && k < AREAS && areas[k].on) r = areas[k++].file->node == n ? -EBUSY : 0;
    for (int i = k; !r && i < AREAS; i++) r = areas[i].on && areas[i].file->node == n ? -EBUSY : 0;
    if (!r && k == AREAS) r = -EPERM;
    if (!r && TYPE(n) == S_IFBLK) a.b = a.file->priv, pages = a.b->nblocks / (PAGE / a.b->block_size);
    else if (!r && (TYPE(n) != S_IFREG || !n->vol || n->odd)) r = -EINVAL;
    else if (!r) {
        rw_lock(&n->lock, true);
        r = file_flush(n, false);
        a.v = n->vol, a.b = n->vol->b, pages = n->size / PAGE;
        for (uint64_t i = 0, run; !r && i < pages; i += run)
            if (!map_find(n, i, &run)) r = -EINVAL; /* it has a hole */
        if (!r && !(a.run = kmalloc((n->next + 1) * sizeof *a.run))) r = -ENOMEM;
        if (!r) memcpy(a.run, n->ext, n->next * sizeof *a.run), a.nrun = n->next, n->swapped = true; /* nobody writes to it from now on, or makes it shorter */
        else a.v = nullptr;
        rw_unlock(&n->lock);
    }
    if (!r && (!(head = kmalloc(PAGE)) || pages < 10)) r = head ? -EINVAL : -ENOMEM;
    if (!r) {
        uint32_t one = 1;
        const uint64_t lba = place_of(&a, 0, &one);
        if (a.b->rw(a.b, lba, (uint32_t)(PAGE / a.b->block_size), head, false)) r = -EIO;
        else if (memcmp((char *)head + PAGE - 10, "SWAPSPACE2", 10) || head[256] != 1 || head[258] /* bad pages */) r = -EINVAL;
        else a.n = (uint32_t)MIN(MIN(pages, (uint64_t)head[257] + 1), 1ull << 31);
    }
    kfree(head);
    if (!r) {
        unsigned order = 0;
        while ((PAGE << order) < a.n * sizeof *a.count) order++;
        const uint64_t pa = a.n < 10 || order > MAX_ORDER ? 0 : page_zalloc(order);
        if (!pa) r = -ENOMEM;
        else a.count = P2V(pa), a.next = 1;
    }
    if (r) end(&a);
    else {
        static bool started;
        if (!started) started = true, thread_spawn(keeps, nullptr, "swap", -1);
        if (!(flags & PREFER)) falling--;
        a.on = true;
        uint64_t f = spin_lock(&lock);
        areas[k] = a;
        spin_unlock(&lock, f);
        atomic_fetch_add(&non, 1);
        kprintf("swap: %lu MiB on %s\n", (uint64_t)a.n * PAGE / MiB, a.name);
    }
    mutex_unlock(&turning);
    return r;
}
long swap_off(const Node *n) /* all that is there comes back first */
{
    long r = -EINVAL;
    mutex_lock(&turning);
    Area *a = nullptr;
    for (int i = 0; i < AREAS && !a; i++)
        if (areas[i].on && (areas[i].file->node == n || (TYPE(n) == S_IFBLK && TYPE(areas[i].file->node) == S_IFBLK && areas[i].file->node->rdev == n->rdev))) a = &areas[i];
    if (a) {
        r = 0;
        uint64_t f = spin_lock(&lock);
        a->going = true;
        spin_unlock(&lock, f);
        while (!r && a->used) {
            for (int pid = 0; !r;) {
                Space *s = proc_space_after(&pid);
                if (!s) break;
                for (uint64_t va = 0; !r && (va = uvm_away_next(s->root, va, (uint64_t)(a - areas))) < USER_END;)
                    if (swap_in(s->root, va) < 0) r = -ENOMEM;
                space_put(s);
                if (!r && (atomic_load(&this_thread()->attention) & (ATT_SIG | ATT_KILL))) r = -EINTR;
            }
            if (!r && a->used) thread_sleep(1000000); /* somebody is just being made, or ending */
        }
        if (r) a->going = false;
        else {
            mutex_lock(&swapping); /* nobody writes there any more */
            f = spin_lock(&lock);
            Area was = *a;
            *a = (Area){0};
            spin_unlock(&lock, f);
            mutex_unlock(&swapping);
            atomic_fetch_sub(&non, 1);
            unsigned order = 0;
            while ((PAGE << order) < was.n * sizeof *was.count) order++;
            was.next = order, end(&was);
        }
    }
    mutex_unlock(&turning);
    return r;
}
