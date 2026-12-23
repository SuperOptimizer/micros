/* Address spaces. The kernel's: the page tables the loader built, kept and extended, one upper half shared by every
   processor and every process. A process's: a top-level table of its own whose upper half is a copy of the kernel's
   (which never changes: vm_init) and whose lower half is its memory. That is allocated when it is mapped, in 2 MiB
   pages where it can be: a running program takes no page faults (its stack growing is the one exception, proc.c). */
#include "k.h"

uint64_t kernel_cr3;
static uint64_t *kroot;
static Spin lock;                    /* all page tables, for now */
static uint64_t kva_next = KVA_BASE; /* KVA is handed out upwards and not taken back yet */
static bool has_1g;
/* Memory that several processes have (PTE_COMMON): for each of its pages how many have it besides the first, in a table of which only
   the parts that were ever needed are there. */
#define PART 2048 /* pages that a page of the table is for */
static uint16_t **holders;
static Spin holders_lock;
#define SIZE(level) (PAGE << 9 * (level)) /* what an entry at a level maps: 0 4 KiB, 1 2 MiB, 2 1 GiB */


/* The entry that maps va at `level`, the tables above it made on the way if `make`. Null if they are not there, or if
   a larger page already maps va. */
static uint64_t *entry(uint64_t *root, uint64_t va, int level, bool make)
{
    uint64_t *t = root;
    for (int l = 3; l > level; l--) {
        uint64_t *e = &t[va >> (12 + 9 * l) & 511];
        if (!(*e & PTE_P)) {
            if (!make) return nullptr;
            uint64_t pa = page_zalloc(0);
            if (!pa) return nullptr;
            *e = pa | PTE_P | PTE_W | (va < USER_END ? PTE_U : 0);
        } else if (*e & PTE_PS)
            return nullptr;
        t = P2V(*e & PTE_ADDR);
    }
    return &t[va >> (12 + 9 * level) & 511];
}
/* The leaf that maps va and its level; or null and the level at which nothing is there. */
static uint64_t *leaf(uint64_t *root, uint64_t va, int *level)
{
    uint64_t *t = root;
    for (int l = 3;; l--) {
        uint64_t *e = &t[va >> (12 + 9 * l) & 511];
        *level = l;
        if (!(*e & PTE_P)) return nullptr;
        if (l == 0 || (*e & PTE_PS)) return e;
        t = P2V(*e & PTE_ADDR);
    }
}
#define NEXT(va, level) (DOWN(va, SIZE(level)) + SIZE(level)) /* past the entry that covers va */
static uint64_t resolve(uint64_t *root, uint64_t va)
{
    int level;
    uint64_t f = spin_lock(&lock), *e = leaf(root, va, &level), pa = 0;
    if (e) pa = (*e & PTE_ADDR & ~(SIZE(level) - 1)) | (va & (SIZE(level) - 1));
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
        uint64_t cr4 = rdcr4();
        wrcr4(cr4 & ~(1ull << 7)); /* global pages too */
        wrcr4(cr4);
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
        if (!e || (*e & PTE_P)) panic("vm: cannot map %lx (%s)", va, e ? "mapped already" : "no memory, or inside a larger page");
        *e = pa | flags | PTE_P | (level ? PTE_PS : 0);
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
            *e = 0;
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
void *vm_map_mmio(uint64_t pa, uint64_t len, uint64_t cache)
{
    uint64_t p0 = DOWN(pa, PAGE), n = UP(pa + len, PAGE) - p0;
    uint64_t align = n >= GiB ? GiB : n >= 2 * MiB ? 2 * MiB : PAGE; /* congruent with the physical address, so large pages fit */
    uint64_t va = kva_take(n, align, p0 & (align - 1));
    vm_map(va, p0, n, PTE_W | PTE_NX | PTE_G | cache);
    return (void *)(va + (pa - p0));
}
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
    uint32_t r[4];
    cpuid(0x80000001, 0, r);
    has_1g = r[3] >> 26 & 1;
    kernel_cr3 = rdcr3() & PTE_ADDR;
    kroot = P2V(kernel_cr3);
    /* Every upper-half slot gets its table now, so the top level never changes again: a process's own top level
       copies these 256 entries once and always sees the same kernel. */
    for (int i = 256; i < 512; i++)
        if (!(kroot[i] & PTE_P)) kroot[i] = page_zalloc(0) | PTE_P | PTE_W;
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

static bool hold(uint64_t pa, int level) /* one more has it; false: no memory to note that, or no number that high */
{
    uint64_t f = spin_lock(&holders_lock), n = SIZE(level) / PAGE, i;
    for (i = 0; i < n; i++) {
        uint64_t pfn = pa / PAGE + i, new;
        uint16_t **part = &holders[pfn / PART];
        if (!*part && (new = page_zalloc(0))) *part = P2V(new);
        if (!*part || (*part)[pfn % PART] == 0xffff) break;
        (*part)[pfn % PART]++;
    }
    bool ok = i == n;
    while (!ok && i--) holders[(pa / PAGE + i) / PART][(pa / PAGE + i) % PART]--;
    spin_unlock(&holders_lock, f);
    return ok;
}
static void let_go(uint64_t e, unsigned order) /* what an entry that is no more mapped, which no processor can reach any longer */
{
    uint64_t pa = e & PTE_ADDR & ~((PAGE << order) - 1), f;
    if (!(e & PTE_COMMON)) {
        page_free(pa, order);
        return;
    }
    f = spin_lock(&holders_lock);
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
    if (pmm_free_bytes() < RESERVE || !hold(pa, 0)) return -1;
    uint64_t f = spin_lock(&lock), *d = entry(P2V(root), va, 0, true);
    if (d) *d = pa | flags | PTE_P | PTE_COMMON;
    spin_unlock(&lock, f);
    if (!d) page_put(pa);
    return d ? 0 : -1;
}
uint64_t uvm_common(uint64_t root, uint64_t va)
{
    int level;
    uint64_t f = spin_lock(&lock), *e = leaf(P2V(root), va, &level), pa = 0;
    if (e && (*e & PTE_COMMON)) pa = (*e & PTE_ADDR & ~(SIZE(level) - 1)) | (va & (SIZE(level) - 1));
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
        uint64_t e = t[i];
        if (!(e & PTE_P)) continue;
        if (level == 0 || (e & PTE_PS)) {
            if (!(e & PTE_SHARED)) let_go(e, 9 * (unsigned)level);
        } else {
            free_table(P2V(e & PTE_ADDR), level - 1, 512);
            page_free(e & PTE_ADDR, 0);
        }
    }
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

/* One page of `from`, at `level`, copied into `to` at the same address with the same permissions. A 2 MiB page stays
   one if there is a free block for it, and becomes 512 small ones if not. A page that is an image's, or
   memory that is shared, is mapped, not copied. */
static int copy_page(uint64_t *to, uint64_t va, uint64_t e, int level)
{
    uint64_t src = e & PTE_ADDR & ~(SIZE(level) - 1), flags = e & ~PTE_ADDR, pa;
    if (e & PTE_DEVICE) return 0; /* the one process has it */
    if (pmm_free_bytes() < RESERVE + SIZE(e & (PTE_SHARED | PTE_COMMON) ? 0 : level)) return -1;
    if (e & (PTE_SHARED | PTE_COMMON)) {
        if ((e & PTE_COMMON) && !hold(src, level)) return -1;
        uint64_t f = spin_lock(&lock), *d = entry(to, va, level, true);
        if (d) *d = e;
        spin_unlock(&lock, f);
        if (!d && (e & PTE_COMMON)) let_go(e, 9 * (unsigned)level);
        return d ? 0 : -1;
    }
    if (level && !(pa = page_alloc(9 * (unsigned)level))) {
        for (uint64_t off = 0; off < SIZE(level); off += SIZE(level - 1))
            if (copy_page(to, va + off, (src + off) | (flags & ~(level == 1 ? PTE_PS : 0)), level - 1)) return -1;
        return 0;
    }
    if (!level && !(pa = page_alloc(0))) return -1;
    memcpy(P2V(pa), P2V(src), SIZE(level)); /* not under the lock: the tables are not touched */
    uint64_t f = spin_lock(&lock), *d = entry(to, va, level, true);
    if (d) *d = pa | flags;
    spin_unlock(&lock, f);
    if (!d) page_free(pa, 9 * (unsigned)level);
    return d ? 0 : -1;
}
/* The same, but for what the list has of it. */
static int copy_but(uint64_t *to, uint64_t va, uint64_t e, int level, const Vma *but)
{
    const Vma *v = but;
    while (v && v->start >= va + SIZE(level)) v = v->next;
    if (!v || v->end <= va) return copy_page(to, va, e, level);
    if (v->start <= va && v->end >= va + SIZE(level)) return 0;
    for (uint64_t off = 0; off < SIZE(level); off += SIZE(level - 1)) /* a part of a large page */
        if (copy_but(to, va + off, ((e & ~(level == 1 ? PTE_PS : 0)) + off), level - 1, v)) return -1;
    return 0;
}
static int copy_table(uint64_t *to, uint64_t *t, int level, uint64_t va, int n, uint64_t share /* or PTE_SHARED: every page */, const Vma *but)
{
    for (int i = 0; i < n; i++) {
        uint64_t e = t[i], at = va + (uint64_t)i * SIZE(level);
        if (!(e & PTE_P)) continue;
        if (level == 0 || (e & PTE_PS) ? copy_but(to, at, e | share, level, but) : copy_table(to, P2V(e & PTE_ADDR), level - 1, at, 512, share, but)) return -1;
    }
    return 0;
}
/* All of one process's memory again in another's empty address space: fork. The process whose memory it is must be
   the caller, so nothing changes under the copy. 0, or -1 when memory runs out (what was copied stays, for the caller
   to free with the space). */
int uvm_copy(uint64_t to, uint64_t from, const Vma *but) { return copy_table(P2V(to), P2V(from), 3, 0, 256, 0, but); }
int uvm_share(uint64_t to, uint64_t from) { return copy_table(P2V(to), P2V(from), 3, 0, 256, PTE_SHARED, nullptr); }

/* A 2 MiB page as 512 small ones with the same permissions: for an unmap or a protection change of part of it. The
   buddy allocator takes the pieces back one by one just as well. */
static bool split(uint64_t *e)
{
    uint64_t pa = page_alloc(0), *t = P2V(pa), base = *e & PTE_ADDR, flags = *e & ~PTE_ADDR & ~PTE_PS;
    if (!pa) return false;
    for (int i = 0; i < 512; i++) t[i] = (base + (uint64_t)i * PAGE) | flags;
    *e = pa | PTE_P | PTE_W | PTE_U;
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
    if (r->len > FLUSH_PAGES * PAGE)
        wrcr3(rdcr3());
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

uint64_t uvm_flags(uint64_t root, uint64_t va)
{
    int level;
    uint64_t f = spin_lock(&lock), *e = leaf(P2V(root), va, &level), flags = e ? *e & (PTE_U | PTE_W | PTE_NX | PTE_COMMON) : 0;
    spin_unlock(&lock, f);
    return flags;
}
uint64_t uvm_next(uint64_t root, uint64_t va, uint64_t end, bool there)
{
    uint64_t f = spin_lock(&lock);
    for (int level, n = 1; va < end && !leaf(P2V(root), va, &level) == there; va = NEXT(va, level))
        if (!(n++ % 512)) spin_unlock(&lock, f), f = spin_lock(&lock); /* a moment for interrupts */
    spin_unlock(&lock, f);
    return MIN(va, end);
}
uint32_t uvm_pages(uint64_t root, uint64_t va, uint32_t n, bool into, uint64_t *pa)
{
    uint32_t k = 0;
    uint64_t f = spin_lock(&lock);
    while (k < n && va < USER_END) {
        int level;
        uint64_t *e = leaf(P2V(root), va, &level);
        if (!e || (*e & (PTE_U | (into ? PTE_W : 0) | PTE_SHARED)) != (PTE_U | (into ? PTE_W : 0))) break;
        uint64_t base = *e & PTE_ADDR & ~(SIZE(level) - 1), end = NEXT(va, level);
        for (; k < n && va < end; va += PAGE) pa[k++] = base + (va & (SIZE(level) - 1));
    }
    spin_unlock(&lock, f);
    return k;
}
int uvm_move(uint64_t root, uint64_t from, uint64_t to, uint64_t len)
{
    uint64_t *r = P2V(root), f = spin_lock(&lock), off = 0;
    int ret = 0, level;
    /* First a place for every page, a large one in small ones where it will not fit as it is; then nothing can fail. */
    while (off < len) {
        uint64_t *e = leaf(r, from + off, &level), *d;
        if (!e) {
            off = NEXT(from + off, level) - from;
            continue;
        }
        bool whole = !((from + off) & (SIZE(level) - 1)) && !((to + off) & (SIZE(level) - 1)) && len - off >= SIZE(level);
        if (level && (!whole || !(d = entry(r, to + off, level, true)) || (*d & PTE_P))) {
            if (level == 1 && split(e)) continue;
            ret = -1;
            break;
        }
        if (!level && !entry(r, to + off, 0, true)) {
            ret = -1;
            break;
        }
        off += SIZE(level);
        spin_unlock(&lock, f); /* a moment for interrupts: the caller sees to it that nothing here changes meanwhile */
        f = spin_lock(&lock);
    }
    for (off = 0; !ret && off < len;) {
        uint64_t *e = leaf(r, from + off, &level);
        if (!e) {
            off = NEXT(from + off, level) - from;
            continue;
        }
        *entry(r, to + off, level, false) = *e, *e = 0;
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
            ret = -1;
            break;
        }
        if (!(va & (2 * MiB - 1)) && end - va >= 2 * MiB && (e = entry(r, va, 1, true)) && !(*e & PTE_P) && (pa = page_alloc(ORDER_2M))) {
            spin_unlock(&lock, f); /* zeroing 2 MiB is long enough to let interrupts in */
            memset(P2V(pa), 0, 2 * MiB);
            f = spin_lock(&lock);
            *e = pa | flags | PTE_P | PTE_PS;
            va += 2 * MiB;
            continue;
        }
        if (!(e = entry(r, va, 0, true)) || !(pa = page_zalloc(0))) {
            ret = -1;
            break;
        }
        *e = pa | flags | PTE_P;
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
        if (level && e && (*e & PTE_P)) e = entry(r, va, level = 0, true); /* a table is there from before */
        if (!e) break;
        *e = pa | flags | PTE_P | PTE_SHARED | PTE_DEVICE | (level ? PTE_PS : 0), n = SIZE(level);
    }
    spin_unlock(&lock, f);
    return va < end ? -1 : 0;
}
enum { FREE, PROTECT, ZERO };
/* Every page in [va, va + len) that is there: freed, given `flags`, or zeroed (an image's is what it always was already, and
   what is shared with other processes is not given up by one of them).
   -1 if a shared page was to become the process's own and there was no memory for it: that one is left as it was. */
static int uvm_each(uint64_t root, uint64_t va, uint64_t len, int op, uint64_t flags)
{
    /* Pages taken out of the tables are not free until no processor can still reach them through a cached
       translation: they wait here, physical address and order, and go back to the allocator after the flush. */
    uint64_t gone[128];
    unsigned ngone = 0;
    int ret = 0;
    uint64_t *r = P2V(root), f = spin_lock(&lock), start = va, end = va + len;
    while (va < end) {
        int level;
        if (ngone == countof(gone)) {
            spin_unlock(&lock, f);
            flush_user(root, start, va - start);
            while (ngone) ngone--, let_go(gone[ngone], (unsigned)(gone[ngone] & 0xff));
            start = va;
            f = spin_lock(&lock);
        }
        uint64_t *e = leaf(r, va, &level);
        if (!e) {
            va = NEXT(va, level);
            continue;
        }
        if (op == ZERO) { /* as much of this page as is in the range; not under the lock, which only the tables need */
            uint64_t base = DOWN(va, SIZE(level)), n = MIN(end, base + SIZE(level)) - va;
            bool shared = *e & (PTE_SHARED | PTE_COMMON);
            char *p = (char *)P2V(*e & PTE_ADDR & ~(SIZE(level) - 1)) + (va - base);
            spin_unlock(&lock, f);
            if (!shared) memset(p, 0, n);
            f = spin_lock(&lock);
            va += n;
            continue;
        }
        if (level && ((va & (SIZE(level) - 1)) || end - va < SIZE(level))) { /* part of a large page */
            if (level != 1 || !split(e)) {
                va = NEXT(va, level);
                continue;
            }
            e = leaf(r, va, &level);
        }
        if (op == PROTECT && (flags & PTE_W) && (*e & PTE_SHARED)) {
            uint64_t old = *e & PTE_ADDR & ~(SIZE(level) - 1), pa = pmm_free_bytes() < RESERVE ? 0 : page_alloc(9 * (unsigned)level);
            if (!pa && level == 1 && split(e)) continue; /* in small ones, then */
            if (!pa) {
                ret = -1, va += SIZE(level);
                continue;
            }
            spin_unlock(&lock, f); /* nobody else changes what is mapped here meanwhile, or can write to it */
            memcpy(P2V(pa), P2V(old), SIZE(level));
            f = spin_lock(&lock);
            *e = pa | (*e & PTE_PS) | flags | PTE_P;
        } else if (op == PROTECT)
            *e = (*e & (PTE_ADDR | PTE_PS | PTE_SHARED | PTE_COMMON)) | flags | PTE_P;
        else if (*e & PTE_SHARED)
            *e = 0;
        else {
            gone[ngone++] = (*e & PTE_ADDR & ~(SIZE(level) - 1)) | (*e & PTE_COMMON) | 9 * (unsigned)level;
            *e = 0;
        }
        va += SIZE(level);
    }
    spin_unlock(&lock, f);
    if (op != ZERO) flush_user(root, start, end - start);
    while (ngone) ngone--, let_go(gone[ngone], (unsigned)(gone[ngone] & 0xff));
    return ret;
}
void uvm_free(uint64_t root, uint64_t va, uint64_t len) { uvm_each(root, va, len, FREE, 0); }
int uvm_protect(uint64_t root, uint64_t va, uint64_t len, uint64_t flags) { return uvm_each(root, va, len, PROTECT, flags); }
void uvm_zero(uint64_t root, uint64_t va, uint64_t len) { uvm_each(root, va, len, ZERO, 0); }
int uvm_write(uint64_t root, uint64_t va, const void *src, uint64_t n)
{
    while (n) {
        uint64_t pa = uvm_resolve(root, va), c = MIN(n, PAGE - (va & (PAGE - 1)));
        if (!pa) return -1;
        memcpy(P2V(pa), src, c);
        va += c, src = (const char *)src + c, n -= c;
    }
    return 0;
}
