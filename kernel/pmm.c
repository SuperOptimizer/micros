/* Physical memory: a buddy allocator up to 1 GiB blocks, so huge pages are ordinary allocations. A free block holds its
   own list links (reached through the direct map), and a bitmap per order says which blocks are free at that order: about
   two bits of bookkeeping a page, and no per-page structure. */
#include "k.h"

typedef struct FreeBlk {
    struct FreeBlk *next, **pprev;
} FreeBlk;
static FreeBlk *lists[MAX_ORDER + 1];
static uint64_t *bits[MAX_ORDER + 1]; /* bit i of order o: the block at page i << o is free at order o */
static uint64_t npfn, nfree, ntotal;
static Spin lock;
static uint16_t *_Atomic *owners; /* of each page on the account of a control group: whose, OWNERS to a table; made as they are needed */
#define OWNERS (PAGE / sizeof(uint16_t))

static bool bit_test(unsigned o, uint64_t i) { return bits[o][i >> 6] >> (i & 63) & 1; }
static void bit_flip(unsigned o, uint64_t i) { bits[o][i >> 6] ^= 1ull << (i & 63); }

static void push(uint64_t pfn, unsigned o)
{
    FreeBlk *b = P2V(pfn << 12);
    b->next = lists[o], b->pprev = &lists[o];
    if (b->next) b->next->pprev = &b->next;
    lists[o] = b;
    bit_flip(o, pfn >> o);
}
static void unlink(uint64_t pfn, unsigned o)
{
    FreeBlk *b = P2V(pfn << 12);
    *b->pprev = b->next;
    if (b->next) b->next->pprev = b->pprev;
    bit_flip(o, pfn >> o);
}
static void block_free(uint64_t pfn, unsigned o)
{
    for (; o < MAX_ORDER; o++) { /* while its buddy is free too, the two are one block of the next order */
        uint64_t buddy = pfn ^ 1ull << o;
        if (buddy >= npfn || !bit_test(o, buddy >> o)) break;
        unlink(buddy, o);
        pfn &= ~(1ull << o);
    }
    push(pfn, o);
}

uint64_t page_alloc(unsigned order)
{
    uint64_t f = spin_lock(&lock), pa = 0;
    unsigned o = order;
    while (o <= MAX_ORDER && !lists[o]) o++;
    if (o <= MAX_ORDER) {
        uint64_t pfn = V2P(lists[o]) >> 12;
        unlink(pfn, o);
        while (o > order) o--, push(pfn + (1ull << o), o); /* the upper halves go back */
        nfree -= 1ull << order;
        pa = pfn << 12;
    }
    spin_unlock(&lock, f);
    return pa;
}
uint64_t page_zalloc(unsigned order)
{
    uint64_t pa = page_alloc(order);
    if (pa) memset(P2V(pa), 0, PAGE << order);
    return pa;
}
uint64_t page_alloc_for(unsigned order, bool file)
{
    const uint32_t n = 1u << order, who = cgroup_charge(n, file);
    uint64_t pa = who == ~0u ? 0 : page_alloc(order);
    for (uint64_t i = pa / PAGE; pa && who && i < pa / PAGE + n; i++) {
        uint16_t *t = atomic_load(&owners[i / OWNERS]);
        if (!t) {
            uint64_t new = page_zalloc(0);
            if (new && atomic_compare_exchange_strong(&owners[i / OWNERS], &t, P2V(new))) t = P2V(new);
            else if (new) page_free(new, 0);
        }
        if (t) t[i % OWNERS] = (uint16_t)who;
        else cgroup_uncharge(who, 1); /* (no room to note it: then it is nobody's) */
    }
    if (!pa && who && who != ~0u) cgroup_uncharge(who, n);
    return pa;
}
static void disown(uint64_t i, uint64_t end)
{
    uint32_t who = 0, n = 0;
    while (i < end) {
        uint16_t *t = atomic_load_explicit(&owners[i / OWNERS], memory_order_relaxed);
        if (!t) {
            i = (i / OWNERS + 1) * OWNERS;
            continue;
        }
        for (uint64_t to = MIN(end, (i / OWNERS + 1) * OWNERS); i < to; i++) {
            uint32_t w = t[i % OWNERS];
            if (w != who) {
                if (who) cgroup_uncharge(who, n);
                who = w, n = 0;
            }
            if (w) t[i % OWNERS] = 0, n++;
        }
    }
    if (who) cgroup_uncharge(who, n);
}
void page_free(uint64_t pa, unsigned order)
{
    if (owners) disown(pa / PAGE, pa / PAGE + (1ull << order));
    assert(pa && !(pa & ((PAGE << order) - 1)) && (pa >> 12) + (1ull << order) <= npfn);
    uint64_t f = spin_lock(&lock);
    assert(!bit_test(order, pa >> 12 >> order)); /* the cheap half of double-free detection */
    block_free(pa >> 12, order);
    nfree += 1ull << order;
    spin_unlock(&lock, f);
}
uint64_t pmm_free_bytes(void) { return nfree * PAGE; }
uint64_t pmm_top(void) { return npfn * PAGE; }
uint64_t pmm_total_bytes(void) { return ntotal * PAGE; }

static void free_range(uint64_t a, uint64_t b) /* pages [a, b), in the largest aligned blocks */
{
    while (a < b) {
        unsigned o = MAX_ORDER;
        while (o && ((a & ((1ull << o) - 1)) || a + (1ull << o) > b)) o--;
        block_free(a, o);
        a += 1ull << o, ntotal += 1ull << o;
    }
}

void pmm_init(void)
{
    BootMem *m = P2V(boot->mem);
    uint64_t top = 0, need = 0, at = 0;
    for (uint32_t i = 0; i < boot->nmem; i++)
        if (m[i].type == MEM_FREE) top = MAX(top, m[i].base + m[i].len);
    npfn = top >> 12;
    for (unsigned o = 0; o <= MAX_ORDER; o++) need += ((npfn >> o) + 64) / 64 * 8;
    const uint64_t tables = (npfn / OWNERS + 1) * sizeof *owners;
    need = UP(need, PAGE) + UP(tables, PAGE);
    /* The first megabyte stays out: firmware has habits there, and smp.c starts the other processors from it. */
    for (uint32_t i = 0; i < boot->nmem && !at; i++) {
        uint64_t a = MAX(m[i].base, MiB);
        if (m[i].type == MEM_FREE && a + need <= m[i].base + m[i].len) at = a;
    }
    if (!at) panic("no room for the page allocator's bitmaps (%lu bytes)", need);
    uint64_t *p = memset(P2V(at), 0, need);
    for (unsigned o = 0; o <= MAX_ORDER; o++) bits[o] = p, p += ((npfn >> o) + 64) / 64;
    owners = (void *)UP((uint64_t)p, PAGE);
    for (uint32_t i = 0; i < boot->nmem; i++) {
        uint64_t a = MAX(m[i].base, MiB), b = m[i].base + m[i].len;
        if (m[i].type != MEM_FREE || a >= b) continue;
        if (a == at) a += need;
        free_range(a >> 12, b >> 12);
    }
    nfree = ntotal;
}
