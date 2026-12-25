/* Address spaces. The kernel's: the page tables the loader built, kept and extended, one upper half shared by every
   processor and every process. A process's: a top-level table of its own whose upper half is a copy of the kernel's
   (which never changes: vm_init) and whose lower half is its memory. Memory of its own is promised when it is mapped: an
   entry that is not present says so, and what the page may be used for, at the level of the largest page that fits. Who touches
   it gets the memory (uvm_touch), more of it at a time the more was touched before it, up to a 2 MiB page. Nothing else is filled
   in by page faults; and a promise that is kept takes no other processor's attention, so that the kernel may touch one with a lock held.
   A fork copies nothing: parent and child have the same pages until one writes to them (uvm_copy, own). */
#include "k.h"

uint64_t kernel_cr3;
static uint64_t *kroot;
static Spin lock;                    /* all page tables, for now */
static uint64_t kva_next = KVA_BASE; /* KVA is handed out upwards and not taken back yet */
static bool has_1g;
/* Memory that several processes have (PTE_COMMON, PTE_FORK): for each of its pages how many have it besides the first, in a table of which only
   the parts that were ever needed are there. */
#define PART 2048 /* pages that a page of the table is for */
static uint16_t **holders;
static Spin holders_lock;
static atomic_int forks; /* going on: some process's memory is no more to be written to, and not every processor may know (own) */
static atomic_int news;  /* somewhere there may be PTE_NEW */
#define COUNTED (PTE_COMMON | PTE_FORK)
#define KIND (PTE_FILE | PTE_LOOK) /* what the promise of a page says besides what it may be used for */
#define SIZE(level) (PAGE << 9 * (level)) /* what an entry at a level maps: 0 4 KiB, 1 2 MiB, 2 1 GiB */


/* The entry that maps va at `level`, the tables above it made on the way if `make`. Null if they are not there, or if
   a larger page already maps va, or is promised there. */
static uint64_t *entry(uint64_t *root, uint64_t va, int level, bool make)
{
    uint64_t *t = root;
    for (int l = 3; l > level; l--) {
        uint64_t *e = &t[va >> (12 + 9 * l) & 511];
        if (!(PTE_RD(e) & PTE_P)) {
            if (!make || (PTE_RD(e) & PTE_PROMISE)) return nullptr;
            uint64_t pa = page_zalloc(0);
            if (!pa) return nullptr;
            PTE_WR(e, pa | PTE_P | PTE_W | (va < USER_END ? PTE_U : 0));
        } else if (PTE_RD(e) & PTE_PS)
            return nullptr;
        t = P2V(PTE_RD(e) & PTE_ADDR);
    }
    return &t[va >> (12 + 9 * level) & 511];
}
/* The leaf that maps va, or promises to, and its level; or null and the level at which nothing is there. */
static uint64_t *leaf(uint64_t *root, uint64_t va, int *level)
{
    uint64_t *t = root;
    for (int l = 3;; l--) {
        uint64_t *e = &t[va >> (12 + 9 * l) & 511];
        *level = l;
        if (!(PTE_RD(e) & PTE_P)) return PTE_RD(e) & PTE_PROMISE ? e : nullptr;
        if (l == 0 || (PTE_RD(e) & PTE_PS)) return e;
        t = P2V(PTE_RD(e) & PTE_ADDR);
    }
}
static uint64_t may(uint64_t e) { return e & PTE_COW ? e | PTE_W : e; } /* as an entry that says itself what the process may do */
#define NEXT(va, level) (DOWN(va, SIZE(level)) + SIZE(level)) /* past the entry that covers va */
static uint64_t resolve(uint64_t *root, uint64_t va)
{
    int level;
    uint64_t f = spin_lock(&lock), *e = leaf(root, va, &level), pa = 0;
    if (e && (PTE_RD(e) & PTE_P)) pa = (PTE_RD(e) & PTE_ADDR & ~(SIZE(level) - 1)) | (va & (SIZE(level) - 1));
    spin_unlock(&lock, f);
    return pa;
}

/* A range is flushed page by page up to this many pages; past it, the whole TLB goes. */
#define FLUSH_PAGES 32
typedef struct {
    uint64_t va, len;
} Range;
static void flush(void *arg)
{
    Range *r = arg;
    if (!r || r->len > FLUSH_PAGES * PAGE) {
        tlb_all();
    } else
        for (uint64_t off = 0; off < r->len; off += PAGE) invlpg(r->va + off);
}
static void flush_all_cpus(Range *r)
{
    flush(r);
    if (sched_up) smp_call(flush, r);
}

/* ---- the kernel's ---- */

void vm_map(uint64_t va, uint64_t pa, uint64_t len, uint64_t flags)
{
    assert(!((va | pa | len) & (PAGE - 1)));
    uint64_t f = spin_lock(&lock);
    while (len) {
        int level = 0;
        if (has_1g && !((va | pa) & (GiB - 1)) && len >= GiB)
            level = 2;
        else if (!((va | pa) & (2 * MiB - 1)) && len >= 2 * MiB)
            level = 1;
        uint64_t *e = entry(kroot, va, level, true);
        if (!e || (PTE_RD(e) & PTE_P)) panic("vm: cannot map %lx (%s)", va, e ? "mapped already" : "no memory, or inside a larger page");
        PTE_WR(e, pa | flags | PTE_P | (level ? PTE_PS : 0));
        va += SIZE(level), pa += SIZE(level), len -= SIZE(level);
    }
    spin_unlock(&lock, f);
}
void vm_unmap(uint64_t va, uint64_t len)
{
    Range r = {va, len};
    uint64_t f = spin_lock(&lock);
    for (uint64_t end = va + len; va < end;) {
        int level;
        uint64_t *e = leaf(kroot, va, &level);
        if (e) {
            if ((va & (SIZE(level) - 1)) || va + SIZE(level) > end) panic("vm: unmapping part of a large page at %lx", va);
            PTE_WR(e, 0);
        }
        va = NEXT(va, level);
    }
    spin_unlock(&lock, f);
    flush_all_cpus(&r); /* after the lock is released: see smp_call */
}
uint64_t vm_resolve(uint64_t va) { return resolve(kroot, va); }

static uint64_t kva_take(uint64_t len, uint64_t align, uint64_t phase)
{
    uint64_t f = spin_lock(&lock), va = UP(kva_next, align) + phase;
    kva_next = va + len + PAGE; /* a hole after every range */
    spin_unlock(&lock, f);
    return va;
}
static void *map_there(uint64_t pa, uint64_t len, uint64_t how)
{
    uint64_t p0 = DOWN(pa, PAGE), n = UP(pa + len, PAGE) - p0;
    uint64_t align = n >= GiB ? GiB : n >= 2 * MiB ? 2 * MiB : PAGE; /* congruent with the physical address, so large pages fit */
    uint64_t va = kva_take(n, align, p0 & (align - 1));
    vm_map(va, p0, n, PTE_NX | PTE_G | how);
    return (void *)(va + (pa - p0));
}
void *vm_map_mmio(uint64_t pa, uint64_t len, uint64_t cache) { return map_there(pa, len, PTE_W | cache); }
const volatile void *vm_map_look(uint64_t pa, uint64_t len) { return map_there(pa, len, PTE_UC); }
void *phys_ptr(uint64_t pa, uint64_t len) { return pa + len <= boot->dmap_size ? P2V(pa) : vm_map_mmio(pa, len, 0); }

void *vm_alloc_stack(uint64_t size)
{
    uint64_t va = kva_take(size, PAGE, 0);
    for (uint64_t off = 0; off < size; off += PAGE) {
        uint64_t pa = page_alloc(0);
        if (!pa) panic("out of memory for a stack");
        vm_map(va + off, pa, PAGE, PTE_W | PTE_NX | PTE_G);
    }
    return (void *)va;
}
void vm_free_stack(void *base, uint64_t size)
{
    for (uint64_t off = 0; off < size; off += PAGE) {
        uint64_t pa = vm_resolve((uint64_t)base + off);
        vm_unmap((uint64_t)base + off, PAGE);
        page_free(pa, 0);
    }
}

void vm_init(void)
{
    has_1g = large_1g();
    kernel_cr3 = rdcr3() & PTE_ADDR;
    kroot = P2V(kernel_cr3);
    /* Every upper-half slot gets its table now, so the top level never changes again: a process's own top level
       copies these 256 entries once and always sees the same kernel. */
    for (int i = 256; i < 512; i++)
        if (!(PTE_RD(&kroot[i]) & PTE_P)) PTE_WR(&kroot[i], page_zalloc(0) | PTE_P | PTE_W);
    unsigned order = 0;
    while (PAGE << order < (boot->dmap_size / (PART * PAGE) + 1) * sizeof *holders) order++;
    uint64_t pa = page_zalloc(order);
    if (!pa) panic("no memory for the table of shared pages");
    holders = P2V(pa);
}
void vm_drop_low(void)
{
    memset(kroot, 0, 256 * 8);
    flush_all_cpus(nullptr);
}

/* ---- a process's ---- */

static bool hold(uint64_t pa, int level) /* holders_lock held: one more has it; false: no memory to note that, or no number that high */
{
    enum { TOP = 0xff00 }; /* (some more for a moment, in own) */
    uint64_t pfn = pa / PAGE, n = SIZE(level) / PAGE, done = 0, new, i;
    for (uint64_t c; done < n; done += c) {
        uint16_t **part = &holders[(pfn + done) / PART], *h;
        c = MIN(n - done, PART - (pfn + done) % PART);
        if (!*part && (new = page_zalloc(0))) *part = P2V(new);
        if (!*part) break;
        h = *part + (pfn + done) % PART;
        for (i = 0; i < c && h[i] < TOP; i++) h[i]++;
        if (i == c) continue;
        done += i;
        break;
    }
    if (done == n) return true;
    while (done--) holders[(pfn + done) / PART][(pfn + done) % PART]--;
    return false;
}
static bool alone(uint64_t pa, uint64_t n) /* holders_lock held: nobody else has any of these pages */
{
    for (uint64_t pfn = pa / PAGE, end = pfn + n, c; pfn < end; pfn += c) {
        const uint16_t *part = holders[pfn / PART];
        c = MIN(end - pfn, PART - pfn % PART);
        for (uint64_t i = 0; part && i < c; i++)
            if (part[pfn % PART + i]) return false;
    }
    return true;
}
static void let_go(uint64_t e, unsigned order) /* what an entry that is no more mapped, which no processor can reach any longer */
{
    uint64_t pa = e & PTE_ADDR & ~((PAGE << order) - 1), f;
    if (e & PTE_FILE) return cache_left(pa);
    if (!(e & COUNTED)) {
        page_free(pa, order);
        return;
    }
    f = spin_lock(&holders_lock);
    if (alone(pa, 1ull << order)) page_free(pa, order);
    else
        for (uint64_t pfn = pa / PAGE, end = pfn + (1ull << order); pfn < end; pfn++) { /* (page by page: another may have only some of a large one) */
            uint16_t *part = holders[pfn / PART];
            if (part && part[pfn % PART]) part[pfn % PART]--;
            else page_free(pfn * PAGE, 0);
        }
    spin_unlock(&holders_lock, f);
}
void page_put(uint64_t pa) { let_go(pa | PTE_COMMON, 0); }
int uvm_common_map(uint64_t root, uint64_t va, uint64_t pa, uint64_t flags)
{
    uint64_t f = spin_lock(&holders_lock), *d;
    bool ok = pmm_free_bytes() >= RESERVE / 2 && hold(pa, 0);
    spin_unlock(&holders_lock, f);
    if (!ok) return -1;
    f = spin_lock(&lock), d = entry(P2V(root), va, 0, true);
    if (d) PTE_WR(d, pa | flags | PTE_P | PTE_COMMON);
    spin_unlock(&lock, f);
    if (!d) page_put(pa);
    return d ? 0 : -1;
}
uint64_t uvm_common(uint64_t root, uint64_t va)
{
    int level;
    uint64_t f = spin_lock(&lock), *e = leaf(P2V(root), va, &level), pa = 0;
    if (e && (PTE_RD(e) & PTE_COMMON)) pa = (PTE_RD(e) & PTE_ADDR & ~(SIZE(level) - 1)) | (va & (SIZE(level) - 1));
    spin_unlock(&lock, f);
    return pa;
}

uint64_t space_new(void)
{
    uint64_t pa = page_zalloc(0);
    if (pa) memcpy((uint64_t *)P2V(pa) + 256, kroot + 256, 256 * 8);
    return pa;
}
static void free_table(uint64_t *t, int level, int n)
{
    for (int i = 0; i < n; i++) {
        uint64_t e = PTE_RD(&t[i]);
        if (!(e & PTE_P)) {
            if (e & PTE_SWAP) swap_drop((e & PTE_ADDR) / PAGE);
            continue;
        }
        if (level == 0 || (e & PTE_PS)) {
            if (!(e & PTE_SHARED)) let_go(e, 9 * (unsigned)level);
        } else {
            free_table(P2V(e & PTE_ADDR), level - 1, 512);
            page_free(e & PTE_ADDR, 0);
        }
    }
}
#define TABLE 0x100 /* of small pages; else the low byte is a page's order */
static void drop(uint64_t gone)
{
    if (!(gone & TABLE)) return let_go(gone, (unsigned)(gone & 0xff));
    free_table(P2V(gone & PTE_ADDR), 0, 512);
    page_free(gone & PTE_ADDR, 0);
}
static void leave(void *arg)
{
    if (this_cpu()->user_root == *(uint64_t *)arg) user_root_set(0);
}
/* Nobody is in it any more. But a processor that one of its threads was on, and that has run nothing but the kernel since,
   still has it loaded, wherever the thread went from there: it lets go of it first. */
void space_free(uint64_t root)
{
    atomic_thread_fence(memory_order_seq_cst);
    for (int i = 0; i < ncpu; i++)
        if (atomic_load(&cpus[i]->user_root) == root) {
            smp_call(leave, &root);
            break;
        }
    free_table(P2V(root), 3, 256);
    page_free(root, 0);
}
uint64_t uvm_resolve(uint64_t root, uint64_t va) { return resolve(P2V(root), va); }

/* What `e`, an entry at `level`, is for the part of its page at `off`, as an entry one level down. */
static uint64_t part(uint64_t e, int level, uint64_t off) { return e & PTE_PROMISE ? e : (e & ~(level == 1 ? PTE_PS : 0)) + off; }
static uint64_t promise(uint64_t flags) { return (may(flags) & (PTE_U | PTE_W | PTE_NX | KIND)) | PTE_PROMISE; }

/* fork: all of one process's memory in another's empty address space as well. Nothing is copied: a page of the process's own is from now
   on both of theirs, as it is, and who writes to it first gets a copy (own). What is an image's, or shared, is mapped again. */
typedef struct {
    uint64_t *to, share; /* share: PTE_SHARED if every page is to be the other's as an image's is; or 0 */
    const Vma *but;      /* it is not to have these */
    uint64_t *small, at; /* its table for the 2 MiB from `at` on, the last one used */
    bool wrote;          /* something can be written to no more that could be before */
} Copy;
static int give(Copy *c, uint64_t va, uint64_t e, int level) /* both locks held */
{
    const Vma *v = c->but;
    while (v && v->start >= va + SIZE(level)) v = v->next;
    if ((e & PTE_DEVICE) /* the one process has it */ || (v && v->start <= va && v->end >= va + SIZE(level))) return 0;
    if (v && v->end > va) { /* a part of a large page */
        for (uint64_t off = 0; off < SIZE(level); off += SIZE(level - 1))
            if (give(c, va + off, part(e, level, off), level - 1)) return -1;
        return 0;
    }
    uint64_t *d;
    if (!level && c->small && c->at == DOWN(va, SIZE(1)))
        d = &c->small[va / PAGE & 511];
    else if ((d = entry(c->to, va, level, true)) && !level)
        c->small = d - (va / PAGE & 511), c->at = DOWN(va, SIZE(1));
    if (e & PTE_FILE) e = promise(e); /* it can come for them itself */
    if (d && e & PTE_SWAP && !swap_hold((e & PTE_ADDR) / PAGE)) return -1;
    if (!d || ((e & COUNTED) && !hold(e & PTE_ADDR & ~(SIZE(level) - 1), level))) return -1;
    PTE_WR(d, e & ~PTE_NEW); /* (nobody has read the old one there) */
    return 0;
}
static bool gets(const Copy *c, uint64_t va, int level) /* some of it */
{
    const Vma *v = c->but;
    while (v && v->start > va) v = v->next;
    return !v || v->end < va + SIZE(level);
}
static int copy_table(Copy *c, uint64_t *t, int level, uint64_t va, int n)
{
    int r = 0;
    uint64_t f = spin_lock(&lock); /* another thread may touch a promise meanwhile, or write to what an earlier fork left */
    spin_acquire(&holders_lock);
    for (int i = 0; i < n && !r; i++, va += SIZE(level)) {
        uint64_t e = PTE_RD(&t[i]);
        if (!(e & (PTE_P | PTE_PROMISE))) continue;
        if (pmm_free_bytes() < RESERVE / 2) { /* (it is only for tables) */
            r = -1;
            break;
        }
        bool table = level && (e & (PTE_P | PTE_PS)) == PTE_P;
        if (!table) {
            if ((e & PTE_P) && !(e & (PTE_SHARED | PTE_FILE | COUNTED)) && !c->share && gets(c, va, level)) {
                if (e & PTE_W) c->wrote = true;
                PTE_WR(&t[i], e = (e & ~PTE_W) | PTE_FORK | (e & PTE_W ? PTE_COW : 0));
            }
            r = give(c, va, e | c->share, level);
            if (!level) continue;
        }
        spin_release(&holders_lock), spin_unlock(&lock, f); /* (a moment for interrupts) */
        if (table) r = copy_table(c, P2V(e & PTE_ADDR), level - 1, va, 512);
        f = spin_lock(&lock), spin_acquire(&holders_lock);
    }
    spin_release(&holders_lock), spin_unlock(&lock, f);
    return r;
}
/* A large page, or the promise of one, as 512 of the next size with the same permissions: for an unmap or a protection change of part of
   it. The buddy allocator takes the pieces back one by one just as well. */
static bool split(uint64_t *e, int level)
{
    uint64_t pa = page_alloc(0), *t = P2V(pa);
    if (!pa) return false;
    for (int i = 0; i < 512; i++) PTE_WR(&t[i], part(PTE_RD(e), level, (uint64_t)i * SIZE(level - 1)));
    PTE_WR(e, pa | PTE_P | PTE_W | PTE_U);
    return true;
}
/* A range of one address space out of the translation caches: this processor's, and every other's that has the space
   loaded (a process's threads run on several, and a processor keeps the last space it ran through kernel threads).
   A processor that loads the space after we looked has announced it first (user_root_set), and so reads the tables as
   they are now. */
typedef struct {
    uint64_t root, va, len;
} URange;
static void flush_user_here(void *arg)
{
    URange *r = arg;
    if (this_cpu()->user_root != r->root) return;
    Thread *t = this_thread();
    if (!t || !t->proc || !t->proc->space /* it is only being started, by a thread of the kernel's */ || t->proc->space->root != r->root) return user_root_set(0); /* loaded still, but not in use: nor is it to be told the next time */
    if (r->len > FLUSH_PAGES * PAGE)
        tlb_user();
    else
        for (uint64_t off = 0; off < r->len; off += PAGE) invlpg(r->va + off);
}
static void flush_user(uint64_t root, uint64_t va, uint64_t len)
{
    URange r = {root, va, len};
    uint64_t f = irq_save();
    Cpu *me = this_cpu();
    flush_user_here(&r);
    irq_restore(f);
    atomic_thread_fence(memory_order_seq_cst); /* our changes to the tables are out before we read who has them */
    for (int i = 0; i < ncpu; i++)
        if (cpus[i] != me && atomic_load(&cpus[i]->user_root) == root) {
            smp_call(flush_user_here, &r);
            break;
        }
}

/* The process whose memory it is must be the caller, with its space locked, so that nothing is mapped or unmapped meanwhile. 0, or -1 when memory
   runs out (what was given stays, for the caller to free with the space). Other threads may go on writing until their processors have been told; the
   child does not run yet, and sees it or not. */
int uvm_copy(uint64_t to, uint64_t from, const Vma *but)
{
    Copy c = {.to = P2V(to), .but = but};
    atomic_fetch_add(&forks, 1);
    int r = copy_table(&c, P2V(from), 3, 0, 256);
    if (c.wrote) flush_user(from, 0, USER_END);
    atomic_fetch_sub(&forks, 1);
    return r;
}
int uvm_share(uint64_t to, uint64_t from)
{
    Copy c = {.to = P2V(to), .share = PTE_SHARED};
    return copy_table(&c, P2V(from), 3, 0, 256);
}

int uvm_lend(uint64_t root, uint64_t va, uint64_t from, uint64_t at, uint64_t len, uint64_t flags)
{
    int r = 0, level;
    flags = (flags & ~PTE_W) | PTE_P | PTE_FORK | (flags & PTE_W ? PTE_COW : 0);
    uint64_t f = spin_lock(&lock);
    spin_acquire(&holders_lock);
    for (uint64_t done = 0, n = 1; done < len && !r; done += SIZE(level), n++) {
        uint64_t *e = leaf(P2V(from), at + done, &level), *d = nullptr;
        if (!e || !(PTE_RD(e) & PTE_FORK) || pmm_free_bytes() < RESERVE / 2) {
            r = -1;
            break;
        }
        uint64_t pa = (PTE_RD(e) & PTE_ADDR & ~(SIZE(level) - 1)) | ((at + done) & (SIZE(level) - 1));
        if (level == 1 && !((at + done) & (SIZE(1) - 1)) && !((va + done) & (SIZE(1) - 1)) && len - done >= SIZE(1)) d = entry(P2V(root), va + done, 1, true);
        if (!d || (PTE_RD(d) & PTE_P)) d = entry(P2V(root), va + done, level = 0, true); /* (a table from before may be there) */
        if (!d || !hold(pa, level)) r = -1;
        else PTE_WR(d, pa | flags | (level ? PTE_PS : 0));
        if (level || !(n % 512)) { /* a moment for interrupts; nobody else changes either of the two */
            spin_release(&holders_lock), spin_unlock(&lock, f);
            f = spin_lock(&lock), spin_acquire(&holders_lock);
        }
    }
    spin_release(&holders_lock), spin_unlock(&lock, f);
    return r;
}
bool page_alone(uint64_t pa) /* nobody has it mapped besides who asks */
{
    uint64_t f = spin_lock(&holders_lock);
    bool yes = alone(pa, 1);
    spin_unlock(&holders_lock, f);
    return yes;
}
static bool table_alone(const uint64_t *t, int level, int n)
{
    for (int i = 0; i < n; i++)
        if (!(PTE_RD(&t[i]) & PTE_P)) continue;
        else if (level && !(PTE_RD(&t[i]) & PTE_PS) ? !table_alone(P2V(PTE_RD(&t[i]) & PTE_ADDR), level - 1, 512) : !alone(PTE_RD(&t[i]) & PTE_ADDR & ~(SIZE(level) - 1), SIZE(level) / PAGE)) return false;
    return true;
}
bool uvm_alone(uint64_t root) /* nobody maps or unmaps anything in it meanwhile */
{
    uint64_t f = spin_lock(&holders_lock);
    bool yes = table_alone(P2V(root), 3, 256);
    spin_unlock(&holders_lock, f);
    return yes;
}

uint64_t uvm_flags(uint64_t root, uint64_t va)
{
    int level;
    uint64_t f = spin_lock(&lock), *e = leaf(P2V(root), va, &level), flags = e ? may(PTE_RD(e)) & (PTE_U | PTE_W | PTE_NX | PTE_COMMON | KIND) : 0;
    spin_unlock(&lock, f);
    return flags;
}
UvmRun uvm_run(uint64_t root, uint64_t va)
{
    const uint64_t what = PTE_U | PTE_W | PTE_NX | PTE_COMMON | PTE_FILE;
    UvmRun r = {.end = va};
    uint64_t f = spin_lock(&lock), *e;
    for (int level, n = 1; r.end < USER_END && (e = leaf(P2V(root), r.end, &level)); n++) {
        if (r.end == va) r.flags = may(PTE_RD(e)) & what;
        else if ((may(PTE_RD(e)) & what) != r.flags) break;
        uint64_t next = NEXT(r.end, level);
        if (PTE_RD(e) & PTE_P) r.there += (next - r.end) / PAGE;
        else if (PTE_RD(e) & PTE_SWAP) r.away++;
        r.end = next;
        if (!(n % 512)) spin_unlock(&lock, f), f = spin_lock(&lock); /* a moment for interrupts */
    }
    spin_unlock(&lock, f);
    return r;
}
uint64_t uvm_next(uint64_t root, uint64_t va, uint64_t end, bool there)
{
    uint64_t f = spin_lock(&lock);
    for (int level, n = 1; va < end && !leaf(P2V(root), va, &level) == there; va = NEXT(va, level))
        if (!(n++ % 512)) spin_unlock(&lock, f), f = spin_lock(&lock); /* a moment for interrupts */
    spin_unlock(&lock, f);
    return MIN(va, end);
}
int uvm_promise(uint64_t root, uint64_t va, uint64_t len, uint64_t flags)
{
    uint64_t *r = P2V(root), f = spin_lock(&lock), end = va + len, *e = nullptr;
    for (int level, n = 1; va < end; n++) {
        if (leaf(r, va, &level)) {
            va = NEXT(va, level);
            continue;
        }
        level = MIN(level, 2);
        while (level && ((va & (SIZE(level) - 1)) || end - va < SIZE(level))) level--;
        if (!(e = entry(r, va, level, true))) break;
        PTE_WR(e, promise(flags));
        va += SIZE(level);
        if (!(n % 512)) spin_unlock(&lock, f), f = spin_lock(&lock); /* a moment for interrupts */
    }
    spin_unlock(&lock, f);
    return va < end ? -1 : 0;
}
/* There was no memory, and no lock is held now but maybe mutexes; f: whether interrupts were on. Is it worth another try? */
static bool more(uint64_t f) { return (f & 0x200) && pmm_free_bytes() < RESERVE + 256 * PAGE && swap_more(); }
static bool there(uint64_t *r, uint64_t va)
{
    int level;
    uint64_t *e = va < USER_END ? leaf(r, va, &level) : nullptr;
    return e && (PTE_RD(e) & PTE_P);
}
/* Memory for what is promised at va: for `n` pages, a power of two up to 512, around it that are promised as well, or, if that is 0, for a few,
   and for as much as there is already just below or above them: who goes through memory from one end to the other soon gets large pages, and
   who needs a little of it here and there does not pay for them. 1 if there is memory at va now, 0 if none is promised, -1 if there is none to be had. */
static int keep(uint64_t *r, uint64_t va, uint64_t n)
{
    enum { FEW = 4, MOST = 512 };
    uint64_t f, *e, pa = 0, at;
    int level;
    const uint64_t want = n;
again:
    n = want;
    for (;;) {
        f = spin_lock(&lock);
        e = leaf(r, va, &level);
        if (!e || (PTE_RD(e) & (PTE_P | PTE_FILE))) {
            const bool is = e && (PTE_RD(e) & PTE_P); /* (read while it is held: on AArch64 an entry that is being changed is none for a moment, pte_put) */
            return spin_unlock(&lock, f), is;
        }
        if (PTE_RD(e) & PTE_SWAP) {
            spin_unlock(&lock, f);
            const int back = f & 0x200 ? swap_in(V2P(r), va) : -1; /* (it takes a while: not with a lock held) */
            if (back) return back;
            continue;
        }
        if (level < 2) break;
        bool ok = pmm_free_bytes() >= RESERVE / 2 && split(e, level);
        spin_unlock(&lock, f);
        if (!ok && more(f)) goto again;
        if (!ok) return -1;
    }
    at = DOWN(va, (n ? n : FEW) * PAGE);
    if (!n) {
        uint64_t end = at + FEW * PAGE;
        for (n = FEW; n < MOST && !(at & (2 * n * PAGE - 1)) && at >= n * PAGE && there(r, at - n * PAGE);) n *= 2;
        if (n == FEW)
            while (n < MOST && !(end & (2 * n * PAGE - 1)) && there(r, end + (n - 1) * PAGE)) n *= 2, at = end - n * PAGE;
    }
    if (swap_tight()) n = 1; /* (what is left in large pieces is for who needs one) */
    for (; n && !pa; n /= 2) /* as much of that as there is in one piece */
        if (pmm_free_bytes() >= RESERVE + n * PAGE && (pa = page_alloc_for((unsigned)__builtin_ctzll(n), false))) break;
    spin_unlock(&lock, f);
    swap_stir();
    if (!pa && more(f)) goto again;
    if (!pa) return -1;
    at = DOWN(va, n * PAGE);
    memset(P2V(pa), 0, n * PAGE); /* not under the lock: another may do the same at the same time, or unmap it */
    f = spin_lock(&lock);
    e = leaf(r, va, &level);
    int ret = 1;
    if (e && level == 1 && (PTE_RD(e) & PTE_PROMISE)) {
        if (n == MOST) {
            PTE_WR(e, (PTE_RD(e) & ~PTE_PROMISE) | pa | PTE_P | PTE_PS);
            n = 0;
        } else if (!split(e, 1))
            ret = -1;
    }
    for (uint64_t i = 0; i < n; i++) {
        e = entry(r, at + i * PAGE, 0, false);
        if (e && (PTE_RD(e) & (PTE_PROMISE | PTE_U | PTE_FILE | PTE_SWAP)) == (PTE_PROMISE | PTE_U)) PTE_WR(e, (PTE_RD(e) & ~PTE_PROMISE) | (pa + i * PAGE) | PTE_P);
        else page_free(pa + i * PAGE, 0);
    }
    spin_unlock(&lock, f);
    return ret;
}
/* The page at va, which is there, the process's alone to write to, if it may: a copy, or the page itself if no other process has it any more. Who writes to
   one page after another gets more at a time, up to 256 KiB. 1; 0: it may not, or other processors would have to be told, and `wait` says that this one
   cannot wait for them; -1: no memory. */
static int own(uint64_t root, uint64_t va, bool wait)
{
    enum { MOST = 64 };
    uint64_t *r = P2V(root), src[MOST], at = DOWN(va, MOST * PAGE), n = 1, pa = 0, f, *e, *t;
    int level;
again:
    n = 1;
    for (;;) {
        f = spin_lock(&lock);
        e = leaf(r, va, &level);
        if (!e || !(PTE_RD(e) & PTE_P) || (PTE_RD(e) & PTE_W) || !(PTE_RD(e) & PTE_COW) || (PTE_RD(e) & PTE_FILE)) {
            int ret = e && ((PTE_RD(e) & (PTE_P | PTE_W)) == (PTE_P | PTE_W) || (PTE_RD(e) & PTE_SWAP)); /* (it has gone again: another try brings it back) */
            return spin_unlock(&lock, f), ret;
        }
        if (PTE_RD(e) & PTE_NEW) { /* another thread is at it */
            spin_unlock(&lock, f), cpu_relax();
            return wait;
        }
        if (!level) break;
        spin_acquire(&holders_lock);
        bool mine = alone(PTE_RD(e) & PTE_ADDR & ~(SIZE(level) - 1), SIZE(level) / PAGE);
        spin_release(&holders_lock);
        if (mine) PTE_WR(e, (PTE_RD(e) & ~(PTE_FORK | PTE_COW)) | PTE_W);
        bool ok = mine || (pmm_free_bytes() >= RESERVE / 2 && split(e, level));
        spin_unlock(&lock, f);
        if (!ok && more(f)) goto again;
        if (!ok) return -1;
    }
#define FORKED(e) (((e) & (PTE_P | PTE_COW | PTE_NEW | PTE_FILE)) == (PTE_P | PTE_COW))
#define OWNED(e) (((e) & (PTE_P | PTE_W | PTE_SHARED | PTE_FILE | COUNTED)) == (PTE_P | PTE_W))
    unsigned me = va / PAGE % MOST, lo = me;
    t = e - me;
    spin_acquire(&holders_lock);
    for (unsigned i = 0; i < MOST; i++) /* what others have left, all around */
        if (FORKED(PTE_RD(&t[i])) && alone(PTE_RD(&t[i]) & PTE_ADDR, 1)) PTE_WR(&t[i], (PTE_RD(&t[i]) & ~(PTE_FORK | PTE_COW)) | PTE_W);
    if ((PTE_RD(e) & PTE_W) || !wait) {
        int ret = PTE_RD(e) & PTE_W ? 1 : 0;
        spin_release(&holders_lock), spin_unlock(&lock, f);
        return ret; /* (another processor that does not know yet finds out when it tries) */
    }
    while (n < MOST && !(lo & (2 * n - 1)) && lo >= n && OWNED(PTE_RD(&t[lo - n]))) n *= 2; /* as many as were written to just before it */
    if (n == 1)
        for (unsigned end = me + 1; n < MOST && !(end & (2 * n - 1)) && end + n <= MOST && OWNED(PTE_RD(&t[end + n - 1]));) n *= 2, lo = end - (unsigned)n;
    if (swap_tight()) n = 1;
    for (; n && !pa; n /= 2)
        if (pmm_free_bytes() >= RESERVE + n * PAGE && (pa = page_alloc_for((unsigned)__builtin_ctzll(n), false))) break;
    lo = me & ~((unsigned)n - 1);
    for (unsigned i = 0; pa && i < n; i++) { /* held, so that they stay what they are while they are copied */
        src[i] = FORKED(PTE_RD(&t[lo + i])) ? PTE_RD(&t[lo + i]) & PTE_ADDR : 0;
        if (src[i]) holders[src[i] / PAGE / PART][src[i] / PAGE % PART]++;
    }
    spin_release(&holders_lock), spin_unlock(&lock, f);
    if (!pa && wait && more(f)) goto again;
    if (!pa) return -1;
    at += lo * PAGE;
    if (atomic_load(&forks)) flush_user(root, at, n * PAGE); /* a thread of the process may still write to them, if it is being forked */
    for (unsigned i = 0; i < n; i++)
        if (src[i]) memcpy(P2V(pa + i * PAGE), P2V(src[i]), PAGE);
    uint64_t in = 0; /* those that took their place */
    atomic_fetch_add(&news, 1);
    f = spin_lock(&lock);
    for (unsigned i = 0; i < n; i++) {
        e = entry(r, at + i * PAGE, 0, false); /* another thread may have done the same meanwhile, or unmapped it */
        if (!src[i] || !e || !FORKED(PTE_RD(e)) || (PTE_RD(e) & PTE_ADDR) != src[i]) continue;
        PTE_WR(e, (PTE_RD(e) & ~PTE_ADDR) | (pa + i * PAGE) | PTE_NEW), in |= 1ull << i;
    }
    spin_unlock(&lock, f);
    if (in) flush_user(root, at, n * PAGE);
    /* Now no thread reads the old ones any more, and not before, one may write to the new: else what it writes and tells another of would be missing there. */
    f = spin_lock(&lock), spin_acquire(&holders_lock);
    for (unsigned i = 0; i < n; i++) {
        e = in >> i & 1 ? entry(r, at + i * PAGE, 0, false) : nullptr;
        if (!e || !(PTE_RD(e) & PTE_P) || !(PTE_RD(e) & PTE_NEW) || (PTE_RD(e) & PTE_ADDR) != pa + i * PAGE) continue;
        PTE_WR(e, PTE_RD(e) & ~PTE_NEW);
        if ((PTE_RD(e) & PTE_COW) && alone(PTE_RD(e) & PTE_ADDR, 1)) PTE_WR(e, (PTE_RD(e) & ~(PTE_FORK | PTE_COW)) | PTE_W); /* (or it has been forked again) */
    }
    spin_release(&holders_lock), spin_unlock(&lock, f);
    atomic_fetch_sub(&news, 1);
    for (unsigned i = 0; i < n; i++) {
        if (in >> i & 1) page_put(src[i]);
        else page_free(pa + i * PAGE, 0);
        if (src[i]) page_put(src[i]);
    }
    return 1; /* (or it is tried again) */
}
int uvm_touch(uint64_t root, uint64_t va, uint64_t want, bool run)
{
    uint64_t has = uvm_flags(root, va);
    if (!(has & PTE_U) || (want & ~has) || (run && (has & PTE_NX))) return 0;
    if (has & PTE_FILE) return TOUCH_FILE;
    int r = keep(P2V(root), va, 0);
    return r > 0 && (want & PTE_W) ? own(root, va, rdflags() & 0x200) : r;
}
static bool whole(uint64_t *r, uint64_t va, uint64_t n) /* there is memory for all of it */
{
    uint64_t f = spin_lock(&lock), i = 0;
    while (i < n && there(r, va + i * PAGE)) i++;
    spin_unlock(&lock, f);
    return i == n;
}
int uvm_populate(uint64_t root, uint64_t va, uint64_t len)
{
    int level;
    for (uint64_t at = va, end = va + len; at < end;) { /* what is there is not to be copied later either */
        uint64_t f = spin_lock(&lock), *e = leaf(P2V(root), at, &level);
        bool forked = e && (PTE_RD(e) & PTE_COW) && !(PTE_RD(e) & PTE_FILE);
        spin_unlock(&lock, f);
        if (!forked) at = NEXT(at, level);
        else if (own(root, at, true) < 0) return -1;
    }
    for (uint64_t end = va + len, n; va < end; va += n * PAGE) {
        if ((va = uvm_next(root, va, end, true)) >= end) break;
        for (n = 512; (va & (n * PAGE - 1)) || end - va < n * PAGE;) n /= 2;
        uint64_t flags = uvm_flags(root, va);
        if (flags & PTE_FILE) { /* (that comes when it is touched, whatever is asked for) */
            int level;
            uint64_t f = spin_lock(&lock);
            leaf(P2V(root), va, &level);
            spin_unlock(&lock, f);
            va = NEXT(va, level), n = 0;
            continue;
        }
        if (!(flags & PTE_U)) n = 1;
        else if (keep(P2V(root), va, n) < 0) return -1;
        else if (!whole(P2V(root), va, n)) n = 1; /* (some of it was there, or there was no block that large) */
    }
    return 0;
}
uint32_t uvm_pages(uint64_t root, uint64_t va, uint32_t n, bool into, uint64_t *pa)
{
    uint32_t k = 0;
    uint64_t f = spin_lock(&lock);
    while (k < n && va < USER_END) {
        int level;
        uint64_t *e = leaf(P2V(root), va, &level);
        if (e && (PTE_RD(e) & (PTE_NEW | PTE_FILE))) break;
        if (e && (PTE_RD(e) & PTE_FORK)) { /* only if nobody else has it any more: a disk is not to use what another may give back, or the program change for a copy */
            spin_acquire(&holders_lock);
            if (alone(PTE_RD(e) & PTE_ADDR & ~(SIZE(level) - 1), SIZE(level) / PAGE)) PTE_WR(e, may(PTE_RD(e)) & ~(PTE_FORK | PTE_COW));
            spin_release(&holders_lock);
            if (PTE_RD(e) & PTE_FORK) break;
        }
        if (!e || (PTE_RD(e) & (PTE_U | (into ? PTE_W : 0) | PTE_SHARED)) != (PTE_U | (into ? PTE_W : 0))) break;
        if (PTE_RD(e) & PTE_PROMISE) {
            uint64_t m = 512;
            while ((va & (m * PAGE - 1)) || m > n - k) m /= 2;
            spin_unlock(&lock, f);
            int got = keep(P2V(root), va, m);
            f = spin_lock(&lock);
            if (got < 0) break;
            continue;
        }
        uint64_t base = PTE_RD(e) & PTE_ADDR & ~(SIZE(level) - 1), end = NEXT(va, level);
        for (; k < n && va < end; va += PAGE) pa[k++] = base + (va & (SIZE(level) - 1));
    }
    spin_unlock(&lock, f);
    return k;
}
int uvm_move(uint64_t root, uint64_t from, uint64_t to, uint64_t len)
{
    uint64_t *r = P2V(root), f = spin_lock(&lock), off = 0;
    int ret = 0, level;
    /* First a place for every page: for what an entry at level 1 has, large page, promise or table, as it is, where it fits and is to have a place with nothing
       in it; else for small ones. Then nothing can fail. Only promises are kept meanwhile, by other threads that touch them; and that makes no large page of small ones. */
#define FITS(s, d) ((s) && (d) && !(PTE_RD(d) & PTE_P))
#define PLACE(at, make) (!((from + off) & (SIZE(1) - 1)) && !((to + off) & (SIZE(1) - 1)) && len - off >= SIZE(1) ? entry(r, (at) + off, 1, make) : nullptr)
    while (off < len) {
        uint64_t *e = leaf(r, from + off, &level), *s, *d;
        if (!e) {
            off = MIN(NEXT(from + off, level) - from, len);
            continue;
        }
        if (level == 2) {
            if (split(e, 2)) continue;
            ret = -1;
            break;
        }
        s = PLACE(from, false), d = PLACE(to, true);
        if (FITS(s, d)) {
            off += SIZE(1);
            continue;
        }
        if (level ? !split(e, 1) : !entry(r, to + off, 0, true)) {
            ret = -1;
            break;
        }
        if (level) continue;
        off += PAGE;
        spin_unlock(&lock, f); /* a moment for interrupts: the caller sees to it that nothing else here changes meanwhile */
        f = spin_lock(&lock);
    }
    for (off = 0; !ret && off < len;) {
        uint64_t *e = leaf(r, from + off, &level), *s = PLACE(from, false), *d = PLACE(to, false);
        if (!e) {
            off = MIN(NEXT(from + off, level) - from, len);
            continue;
        }
        if (FITS(s, d)) level = 1, e = s;
        else d = entry(r, to + off, level = 0, false);
        if (atomic_load(&news) && (PTE_RD(e) & PTE_P)) /* nobody has read an old page at the new address, and who made the copy will not find it there (own) */
            for (int i = 0; i < 512; i++) {
                uint64_t *one = !level ? e : PTE_RD(e) & PTE_PS ? nullptr : (uint64_t *)P2V(PTE_RD(e) & PTE_ADDR) + i;
                if (one) PTE_WR(one, PTE_RD(one) & ~PTE_NEW);
                if (!level || !one) break;
            }
        PTE_WR(d, PTE_RD(e)), PTE_WR(e, 0);
        off += SIZE(level);
        spin_unlock(&lock, f);
        f = spin_lock(&lock);
    }
    spin_unlock(&lock, f);
    if (!ret) flush_user(root, from, len);
    return ret;
}

/* Zeroed memory at [va, va + len): 2 MiB pages wherever the range and free memory allow, 4 KiB ones for the rest;
   pages already there are kept. 0, or -1 when memory runs out (what was mapped stays, for the caller to free). */
int uvm_alloc(uint64_t root, uint64_t va, uint64_t len, uint64_t flags)
{
    uint64_t *r = P2V(root), f = spin_lock(&lock), end = va + len;
    int ret = 0;
    while (va < end) {
        int level;
        uint64_t *e = leaf(r, va, &level), pa;
        if (e) {
            va = NEXT(va, level);
            continue;
        }
        if (pmm_free_bytes() < RESERVE) {
            spin_unlock(&lock, f);
            const bool some = more(f);
            f = spin_lock(&lock);
            if (some) continue;
            ret = -1;
            break;
        }
        if (!(va & (2 * MiB - 1)) && end - va >= 2 * MiB && (e = entry(r, va, 1, true)) && !(PTE_RD(e) & PTE_P) && (pa = page_alloc_for(ORDER_2M, false))) {
            spin_unlock(&lock, f); /* zeroing 2 MiB is long enough to let interrupts in */
            memset(P2V(pa), 0, 2 * MiB);
            f = spin_lock(&lock);
            PTE_WR(e, pa | flags | PTE_P | PTE_PS);
            va += 2 * MiB;
            continue;
        }
        if (!(e = entry(r, va, 0, true)) || !(pa = page_alloc_for(0, false))) {
            ret = -1;
            break;
        }
        memset(P2V(pa), 0, PAGE);
        PTE_WR(e, pa | flags | PTE_P);
        va += PAGE;
    }
    spin_unlock(&lock, f);
    return ret;
}
int uvm_device(uint64_t root, uint64_t va, uint64_t pa, uint64_t len, uint64_t flags)
{
    uint64_t *r = P2V(root), f = spin_lock(&lock), end = va + len, n;
    for (; va < end; va += n, pa += n) {
        int level = !((va | pa) & (2 * MiB - 1)) && end - va >= 2 * MiB;
        uint64_t *e = entry(r, va, level, true);
        if (level && e && (PTE_RD(e) & PTE_P)) e = entry(r, va, level = 0, true); /* a table is there from before */
        if (!e) break;
        PTE_WR(e, pa | flags | PTE_P | PTE_SHARED | PTE_DEVICE | (level ? PTE_PS : 0)), n = SIZE(level);
    }
    spin_unlock(&lock, f);
    return va < end ? -1 : 0;
}
enum { FREE, PROTECT, FORGET };
/* Whether the pages of a table are all the process's own, and may be used for the same: then the promise that says so; or 0. */
static uint64_t alike(const uint64_t *t)
{
    const uint64_t what = PTE_U | PTE_W | PTE_NX, others = PTE_SHARED | PTE_COMMON | PTE_FILE;
    for (int i = 0; i < 512; i++)
        if (!(PTE_RD(&t[i]) & (PTE_P | PTE_PROMISE)) || (PTE_RD(&t[i]) & (others | PTE_SWAP)) || ((may(PTE_RD(&t[i])) ^ may(PTE_RD(&t[0]))) & what)) return 0;
    return promise(PTE_RD(&t[0]));
}
/* Every page in [va, va + len) that is there: freed, given `flags`, or forgotten: promised again (an image's is what it always was
   already, and what is shared with other processes is not given up by one of them).
   -1 if a shared page was to become the process's own and there was no memory for it: that one is left as it was. */
static int uvm_each(uint64_t root, uint64_t va, uint64_t len, int op, uint64_t flags)
{
    /* Pages taken out of the tables are not free until no processor can still reach them through a cached
       translation: they wait here, physical address and order, and go back to the allocator after the flush. A whole table of
       them goes as one: where small pages were, there can be a large one then. */
    uint64_t gone[128];
    unsigned ngone = 0;
    int ret = 0;
    bool changed = false; /* something that a processor may have cached */
    uint64_t *r = P2V(root), f = spin_lock(&lock), start = va, end = va + len;
    while (va < end) {
        int level;
        if (ngone == countof(gone)) {
            spin_unlock(&lock, f);
            flush_user(root, start, va - start);
            while (ngone) drop(gone[--ngone]);
            start = va;
            f = spin_lock(&lock);
        }
        uint64_t *e = op != PROTECT && !(va & (SIZE(1) - 1)) && end - va >= SIZE(1) ? entry(r, va, 1, false) : nullptr, again = 0;
        if (e && (PTE_RD(e) & (PTE_P | PTE_PS)) == PTE_P && (op == FREE || (again = alike(P2V(PTE_RD(e) & PTE_ADDR))))) {
            gone[ngone++] = (PTE_RD(e) & PTE_ADDR) | TABLE;
            PTE_WR(e, again), changed = true;
            va += SIZE(1);
            continue;
        }
        e = leaf(r, va, &level);
        if (!e || (op == FORGET && (PTE_RD(e) & (PTE_PROMISE | PTE_SHARED | PTE_COMMON)) && !(PTE_RD(e) & PTE_SWAP))) {
            va = NEXT(va, level);
            continue;
        }
        if (level && ((va & (SIZE(level) - 1)) || end - va < SIZE(level))) { /* part of a large page */
            if (!split(e, level)) {
                uint64_t n = MIN(end, NEXT(va, level)) - va;
                if (op == FORGET && (PTE_RD(e) & PTE_FORK)) ret = -1;
                else if (op == FORGET) memset((char *)P2V(PTE_RD(e) & PTE_ADDR & ~(SIZE(level) - 1)) + (va & (SIZE(level) - 1)), 0, n);
                va += n;
                continue;
            }
            continue;
        }
        if (PTE_RD(e) & PTE_PROMISE) {
            const uint64_t was = PTE_RD(e);
            PTE_WR(e, op == FREE ? 0 : op == FORGET ? promise(was) : promise(flags | (was & KIND)) | (was & PTE_SWAP ? was & (PTE_SWAP | PTE_ADDR) : 0));
            if (was & PTE_SWAP && op != PROTECT) swap_drop((was & PTE_ADDR) / PAGE);
            va += SIZE(level);
            continue;
        }
        changed = true;
        if (op == PROTECT && (PTE_RD(e) & PTE_FILE))
            PTE_WR(e, (PTE_RD(e) & (PTE_ADDR | KIND)) | (flags & ~PTE_W) | (flags & PTE_W ? PTE_RD(e) & PTE_W ? PTE_W : PTE_COW : 0) | PTE_P);
        else if (op == PROTECT && (flags & PTE_W) && (PTE_RD(e) & PTE_SHARED)) {
            uint64_t old = PTE_RD(e) & PTE_ADDR & ~(SIZE(level) - 1), pa = pmm_free_bytes() < RESERVE ? 0 : page_alloc_for(9 * (unsigned)level, false);
            if (!pa && level == 1 && split(e, 1)) continue; /* in small ones, then */
            if (!pa) {
                ret = -1, va += SIZE(level);
                continue;
            }
            spin_unlock(&lock, f); /* nobody else changes what is mapped here meanwhile, or can write to it */
            memcpy(P2V(pa), P2V(old), SIZE(level));
            f = spin_lock(&lock);
            PTE_WR(e, pa | (PTE_RD(e) & PTE_PS) | flags | PTE_P);
        } else if (op == PROTECT && (PTE_RD(e) & PTE_FORK))
            PTE_WR(e, (PTE_RD(e) & (PTE_ADDR | PTE_PS | PTE_FORK | PTE_NEW)) | (flags & ~PTE_W) | (flags & PTE_W ? PTE_COW : 0) | PTE_P);
        else if (op == PROTECT)
            PTE_WR(e, (PTE_RD(e) & (PTE_ADDR | PTE_PS | PTE_SHARED | PTE_COMMON | PTE_LOOK)) | flags | PTE_P);
        else if (PTE_RD(e) & PTE_SHARED)
            PTE_WR(e, 0);
        else {
            gone[ngone++] = (PTE_RD(e) & PTE_ADDR & ~(SIZE(level) - 1)) | (PTE_RD(e) & COUNTED ? PTE_COMMON : 0) | (PTE_RD(e) & PTE_FILE) | 9 * (unsigned)level;
            PTE_WR(e, op == FORGET ? promise(PTE_RD(e)) : 0);
        }
        va += SIZE(level);
    }
    spin_unlock(&lock, f);
    if (changed) flush_user(root, start, end - start);
    while (ngone) drop(gone[--ngone]);
    return ret;
}
int uvm_file_map(uint64_t root, uint64_t va, uint64_t pa, bool write)
{
    int level, r = 0;
    uint64_t f = spin_lock(&lock), *e;
    while ((e = leaf(P2V(root), va, &level)) && level && (PTE_RD(e) & PTE_FILE))
        if (pmm_free_bytes() < RESERVE / 2 || !split(e, level)) break;
    if (e && level) r = -1;
    else if (e && (PTE_RD(e) & PTE_FILE)) {
        uint64_t old = PTE_RD(e), was = may(old);
        if (old & PTE_PROMISE) r = 1, PTE_WR(e, (was & ~(PTE_PROMISE | PTE_W)) | pa | PTE_P | (!(was & PTE_W) ? 0 : write ? PTE_W : PTE_COW));
        else if (write && (was & PTE_W)) PTE_WR(e, was & ~PTE_COW); /* (another processor that does not know yet finds out when it tries) */
    }
    spin_unlock(&lock, f);
    return r;
}
void uvm_file_still(uint64_t root, uint64_t va)
{
    int level;
    uint64_t f = spin_lock(&lock), *e = leaf(P2V(root), va, &level);
    if (e && (PTE_RD(e) & (PTE_P | PTE_FILE | PTE_W)) == (PTE_P | PTE_FILE | PTE_W)) PTE_WR(e, (PTE_RD(e) & ~PTE_W) | PTE_COW);
    spin_unlock(&lock, f);
}
void uvm_flush(uint64_t root, uint64_t va, uint64_t len) { flush_user(root, va, len); }
void uvm_free(uint64_t root, uint64_t va, uint64_t len) { uvm_each(root, va, len, FREE, 0); }
bool uvm_looks(uint64_t root, uint64_t va, uint64_t len)
{
    bool any = false;
    int level;
    uint64_t f = spin_lock(&lock);
    for (uint64_t end = va + len; va < end && !any; va = NEXT(va, level)) {
        uint64_t *e = leaf(P2V(root), va, &level);
        any = e && (PTE_RD(e) & PTE_LOOK);
    }
    spin_unlock(&lock, f);
    return any;
}
int uvm_protect(uint64_t root, uint64_t va, uint64_t len, uint64_t flags) { return uvm_each(root, va, len, PROTECT, flags); }
int uvm_forget(uint64_t root, uint64_t va, uint64_t len) { return uvm_each(root, va, len, FORGET, 0); }
int uvm_read(uint64_t root, uint64_t va, void *dst, uint64_t n)
{
    int level;
    uint64_t f, *e;
    while (f = spin_lock(&lock), (e = leaf(P2V(root), va, &level)) && PTE_RD(e) & PTE_SWAP) {
        spin_unlock(&lock, f);
        if (swap_in(root, va) < 0) return -1;
    } /* held: a write by the process would put another page there, and this one could go */
    if (e && (PTE_RD(e) & PTE_P)) memcpy(dst, (char *)P2V(PTE_RD(e) & PTE_ADDR & ~(SIZE(level) - 1)) + (va & (SIZE(level) - 1)), n);
    else if (e) memset(dst, 0, n);
    spin_unlock(&lock, f);
    return e ? 0 : -1;
}
int uvm_write(uint64_t root, uint64_t va, const void *src, uint64_t n)
{
    while (n) {
        const uint64_t c = MIN(n, PAGE - (va & (PAGE - 1)));
        if (keep(P2V(root), va, 0) <= 0 || own(root, va, true) <= 0) return -1;
        int level;
        const uint64_t f = spin_lock(&lock), *e = leaf(P2V(root), va, &level);
        const bool there = e && (PTE_RD(e) & (PTE_P | PTE_FORK)) == PTE_P;
        if (there) {
            char *to = (char *)P2V(PTE_RD(e) & PTE_ADDR & ~(SIZE(level) - 1)) + (va & (SIZE(level) - 1));
            memcpy(to, src, c);
            if (!(PTE_RD(e) & PTE_NX)) code_sync(to, c); /* a debugger's breakpoint, say */
        }
        spin_unlock(&lock, f);
        if (!there) continue; /* it has just gone to swap */
        va += c, src = (const char *)src + c, n -= c;
    }
    return 0;
}

/* ---- to swap and back (swap.c) ---- */

uint32_t uvm_evict(uint64_t root, uint64_t *hand, uint64_t end, bool now, const Vma *but, uint32_t n, uint64_t *va, uint64_t *pa, uint64_t *slot)
{
    enum { LOOK = 8192 };
    const uint64_t others = PTE_SHARED | PTE_COMMON | PTE_FILE | PTE_DEVICE | PTE_NEW | PTE_LOOK, first = *hand;
    uint64_t at = first, f = spin_lock(&lock);
    uint32_t k = 0;
    for (int looked = 1, level; at < end && k < n && looked < LOOK; looked++) {
        uint64_t *e = leaf(P2V(root), at, &level);
        const uint64_t next = NEXT(at, level);
        if (!(looked % 256)) spin_unlock(&lock, f), f = spin_lock(&lock), e = leaf(P2V(root), at, &level); /* a moment for interrupts */
        const Vma *v = but;
        while (v && v->start >= next) v = v->next;
        if (!e || !(PTE_RD(e) & PTE_P) || (PTE_RD(e) & others) || (v && v->end > at)) {
            at = next;
            continue;
        }
        if (PTE_RD(e) & PTE_A && !now) { /* the next time, if it has not been used again */
            PTE_WR(e, PTE_RD(e) & ~PTE_A), at = next;
            continue;
        }
        if (PTE_RD(e) & PTE_FORK) { /* (or somebody else has it as well) */
            spin_acquire(&holders_lock);
            if (alone(PTE_RD(e) & PTE_ADDR & ~(SIZE(level) - 1), SIZE(level) / PAGE)) PTE_WR(e, may(PTE_RD(e)) & ~(PTE_FORK | PTE_COW));
            spin_release(&holders_lock);
            if (PTE_RD(e) & PTE_FORK) {
                at = next;
                continue;
            }
        }
        if (level) {
            if (!split(e, level)) break;
            continue;
        }
        if (!(slot[k] = swap_slot())) break;
        va[k] = at, pa[k++] = PTE_RD(e) & PTE_ADDR;
        PTE_WR(e, promise(PTE_RD(e)) | PTE_SWAP | slot[k - 1] * PAGE);
        at = next;
    }
    *hand = at < end ? at : 0;
    spin_unlock(&lock, f);
    flush_user(root, first, at - first); /* (also that the processor marks them again) */
    return k;
}
#define SAYS(e, slot) ((e) && ((PTE_RD(e) & (PTE_PROMISE | PTE_SWAP | PTE_P)) == (PTE_PROMISE | PTE_SWAP)) && (PTE_RD(e) & PTE_ADDR) / PAGE == (slot))
bool uvm_back(uint64_t root, uint64_t va, uint64_t slot, uint64_t pa)
{
    int level;
    uint64_t f = spin_lock(&lock), *e = leaf(P2V(root), va, &level);
    const bool ok = SAYS(e, slot);
    if (ok) PTE_WR(e, (PTE_RD(e) & (PTE_U | PTE_W | PTE_NX)) | pa | PTE_P | PTE_A);
    spin_unlock(&lock, f);
    return ok;
}
uint32_t uvm_away(uint64_t root, uint64_t va, uint64_t *slot, uint32_t n)
{
    int level;
    uint32_t k = 0;
    uint64_t f = spin_lock(&lock);
    for (; k < n && va + k * PAGE < USER_END; k++) {
        const uint64_t *e = leaf(P2V(root), va + k * PAGE, &level), is = e ? (PTE_RD(e) & PTE_ADDR) / PAGE : 0;
        if (!SAYS(e, k ? slot[0] + k : is) || !swap_hold(is)) break;
        slot[k] = is;
    }
    spin_unlock(&lock, f);
    return k;
}
uint64_t uvm_away_next(uint64_t root, uint64_t va, uint64_t area)
{
    uint64_t f = spin_lock(&lock);
    for (int level, n = 1; va < USER_END; va = NEXT(va, level)) {
        const uint64_t *e = leaf(P2V(root), va, &level);
        if (SAYS(e, (PTE_RD(e) & PTE_ADDR) / PAGE) && (PTE_RD(e) & PTE_ADDR) / PAGE >> 32 == area) break;
        if (!(n++ % 512)) spin_unlock(&lock, f), f = spin_lock(&lock);
    }
    spin_unlock(&lock, f);
    return MIN(va, USER_END);
}
