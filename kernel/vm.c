/* The kernel's address space: the page tables the loader built, kept and extended. One upper half, shared by every
   processor (and later by every process). */
#include "k.h"

static uint64_t *pml4;
static Spin lock;
static uint64_t kva_next = KVA_BASE; /* KVA is handed out upwards and not taken back yet */
static bool has_1g;

/* The entry that maps va at `level` (0: 4 KiB, 1: 2 MiB, 2: 1 GiB), the tables above it made on the way if `make`. */
static uint64_t *entry(uint64_t va, int level, bool make)
{
    uint64_t *t = pml4;
    for (int l = 3; l > level; l--) {
        uint64_t *e = &t[va >> (12 + 9 * l) & 511];
        if (!(*e & PTE_P)) {
            if (!make) return nullptr;
            uint64_t pa = page_zalloc(0);
            if (!pa) panic("out of memory for page tables");
            *e = pa | PTE_P | PTE_W;
        } else if (*e & PTE_PS)
            panic("vm: %lx is inside a larger page", va);
        t = P2V(*e & PTE_ADDR);
    }
    return &t[va >> (12 + 9 * level) & 511];
}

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
        uint64_t size = PAGE << 9 * level, *e = entry(va, level, true);
        if (*e & PTE_P) panic("vm: %lx is mapped already", va);
        *e = pa | flags | PTE_P | (level ? PTE_PS : 0);
        va += size, pa += size, len -= size;
    }
    spin_unlock(&lock, f);
}

/* The leaf that maps va and its level, or null. */
static uint64_t *leaf(uint64_t va, int *level)
{
    uint64_t *t = pml4;
    for (int l = 3;; l--) {
        uint64_t *e = &t[va >> (12 + 9 * l) & 511];
        if (!(*e & PTE_P)) return nullptr;
        if (l == 0 || (*e & PTE_PS)) {
            *level = l;
            return e;
        }
        t = P2V(*e & PTE_ADDR);
    }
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

void vm_unmap(uint64_t va, uint64_t len)
{
    Range r = {va, len};
    uint64_t f = spin_lock(&lock);
    for (uint64_t end = va + len; va < end;) {
        int level = 0;
        uint64_t *e = leaf(va, &level), size = PAGE << 9 * level;
        if (e) {
            if ((va & (size - 1)) || va + size > end) panic("vm: unmapping part of a large page at %lx", va);
            *e = 0;
        }
        va += size;
    }
    spin_unlock(&lock, f);
    flush_all_cpus(&r); /* after the lock is released: see smp_call */
}
uint64_t vm_resolve(uint64_t va)
{
    int level;
    uint64_t f = spin_lock(&lock), *e = leaf(va, &level), pa = 0;
    if (e) pa = (*e & PTE_ADDR & ~((PAGE << 9 * level) - 1)) | (va & ((PAGE << 9 * level) - 1));
    spin_unlock(&lock, f);
    return pa;
}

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
    pml4 = P2V(rdcr3() & PTE_ADDR);
    /* Every upper-half slot gets its table now, so the top level never changes again: a process's own top level can
       copy these 256 entries once and always see the same kernel. */
    for (int i = 256; i < 512; i++)
        if (!(pml4[i] & PTE_P)) pml4[i] = page_zalloc(0) | PTE_P | PTE_W;
}
void vm_drop_low(void)
{
    memset(pml4, 0, 256 * 8);
    flush_all_cpus(nullptr);
}
