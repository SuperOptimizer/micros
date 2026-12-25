/* The memory of a Mali GPU whose jobs are started by registers (the T820's G57). Here is what can be had without the GPU (gpu.c has it at work): address spaces, and
   the objects that programs make in them, which render.c offers as Linux's panfrost_drm.h has it, for Mesa. What an entry looks like is known from Linux
   (io-pgtable-arm.c, the Mali format).

   The GPU is not told what is in the processors' caches (the device tree says so: system-coherency 31), so a table is written out to memory after every
   change, and an object's memory is written out before anybody has it; programs are to see it past the caches. */
#include "../fs.h"
#include "mali.h"

enum : uint64_t { BLOCK = 1, TABLE = 3, CACHED = 1 << 2 /* the second kind in MEMATTR */, READS = 1 << 6, WRITES = 1 << 7, OUTER = 2 << 8, NO_RUN = 3ull << 53, WHERE = 0x000000fffffff000ull };

static void write_out(const void *p, uint64_t n)
{
    const uint64_t line = 4ull << (SYSREG_RD("ctr_el0") >> 16 & 15);
    for (uint64_t x = DOWN((uint64_t)p, line); x < (uint64_t)p + n; x += line) __asm__ volatile("dc civac, %0" : : "r"(x) : "memory");
    __asm__ volatile("dsb sy");
}
void gpu_out(const void *p, uint64_t n) { write_out(p, n); }
static uint64_t blank(unsigned order)
{
    const uint64_t pa = page_alloc_for(order, false);
    if (pa) memset(P2V(pa), 0, PAGE << order), write_out(P2V(pa), PAGE << order);
    return pa;
}

/* ---- address spaces: four levels of 512, 48 bits. A page and a block of 2 MiB are marked alike; the level tells ---- */

static void put(uint64_t *e, uint64_t v) { *(volatile uint64_t *)e = v, write_out(e, sizeof *e); }
static uint64_t *entry(uint64_t root, uint64_t va, int level, bool make) /* level 2: of 2 MiB, 3: of a page; null: there is none, or no memory, or a block is in the way */
{
    uint64_t *t = P2V(root);
    for (int l = 0;; l++) {
        uint64_t *e = &t[va >> (39 - 9 * l) & 511];
        if (l == level) return e;
        if (!*e) {
            const uint64_t pa = make ? blank(0) : 0;
            if (!pa) return nullptr;
            put(e, pa | TABLE);
        } else if ((*e & 3) != TABLE)
            return nullptr;
        t = P2V(*e & WHERE);
    }
}
uint64_t gpu_space_new(void) { return blank(0); }
static void tables_free(uint64_t pa, int level)
{
    const uint64_t *t = P2V(pa);
    for (int i = 0; i < 512 && level < 3; i++)
        if ((t[i] & 3) == TABLE) tables_free(t[i] & WHERE, level + 1);
    page_free(pa, 0);
}
void gpu_space_free(uint64_t root) { tables_free(root, 0); }
bool gpu_map(uint64_t root, uint64_t va, uint64_t pa, uint64_t len, uint32_t may)
{
    const uint64_t how = BLOCK | CACHED | READS | OUTER | (may & GPU_WRITE ? WRITES : 0) | (may & GPU_RUN ? 0 : NO_RUN);
    for (uint64_t n; len; va += n, pa += n, len -= n) {
        uint64_t *e = nullptr;
        n = 2 * MiB;
        if (!((va | pa) & (n - 1)) && len >= n) {
            if (!(e = entry(root, va, 2, true))) return false;
            if ((*e & 3) == TABLE) { /* pages were there once: an empty table may go (whoever took them out has told the GPU) */
                const uint64_t old = *e & WHERE, *t = P2V(old);
                bool empty = true;
                for (int i = 0; i < 512; i++) empty &= !t[i];
                if (empty) put(e, 0), page_free(old, 0);
                else e = nullptr;
            }
        }
        if (!e) n = PAGE, e = entry(root, va, 3, true);
        if (!e || *e) return false;
        put(e, pa | how);
    }
    return true;
}
void gpu_unmap(uint64_t root, uint64_t va, uint64_t len)
{
    const uint64_t end = va + len;
    while (va < end) {
        uint64_t *e = entry(root, va, 2, false);
        const uint64_t next = DOWN(va, 2 * MiB) + 2 * MiB;
        if (e && (*e & 3) == BLOCK) {
            if ((va & (2 * MiB - 1)) || end < next) panic("a part of a GPU's block is taken away"); /* what is mapped as one goes as one */
            put(e, 0);
        } else if (e && *e) {
            for (; va < end && va < next; va += PAGE) {
                uint64_t *p = entry(root, va, 3, false);
                if (*p) put(p, 0);
            }
        }
        va = next;
    }
}
uint64_t gpu_walk(uint64_t root, uint64_t va, uint32_t *may)
{
    const uint64_t *t = P2V(root);
    for (int l = 0; l < 4; l++) {
        const uint64_t e = t[va >> (39 - 9 * l) & 511], within = (1ull << (39 - 9 * l)) - 1;
        if ((e & 3) == TABLE && l < 3) {
            t = P2V(e & WHERE);
            continue;
        }
        if ((e & 3) != BLOCK || l < 1 || !(e & READS)) return 0;
        if (may) *may = (e & WRITES ? GPU_WRITE : 0) | (e & NO_RUN ? 0 : GPU_RUN);
        return (e & WHERE & ~within) | (va & within);
    }
    return 0;
}

/* ---- objects ---- */

static void memory_free(Bo *b, uint64_t first, uint64_t n)
{
    for (uint64_t i = first; i < first + n; i++) {
        const uint64_t pa = b->pages[i];
        if (!pa) continue;
        page_free(pa & ~BO_BIG, pa & BO_BIG ? ORDER_2M : 0);
        if (pa & BO_BIG) memset(&b->pages[i], 0, 512 * 8), i += 511;
        else b->pages[i] = 0;
    }
}
static bool memory_get(Bo *b, uint64_t first, uint64_t n) /* false: no memory, and none was taken */
{
    for (uint64_t i = first; i < first + n;) {
        const uint64_t big = i % 512 == 0 && first + n - i >= 512 ? blank(ORDER_2M) : 0;
        if (big) {
            for (uint64_t k = 0; k < 512; k++) b->pages[i + k] = big + k * PAGE;
            b->pages[i] |= BO_BIG, i += 512;
        } else if ((b->pages[i] = blank(0)))
            i++;
        else
            return memory_free(b, first, i - first), false;
    }
    return true;
}
static bool show(GpuFile *g, const Hold *h, uint64_t first, uint64_t n)
{
    const Bo *b = h->bo;
    const uint32_t may = GPU_WRITE | (b->flags & BO_NOEXEC ? 0 : GPU_RUN);
    for (uint64_t i = first; i < first + n;) {
        const uint64_t pa = b->pages[i], pages = pa & BO_BIG ? 512 : 1;
        if (!gpu_map(g->root, h->va + i * PAGE, pa & ~BO_BIG, pages * PAGE, may)) return gpu_unmap(g->root, h->va + first * PAGE, (i - first) * PAGE), false;
        i += pages;
    }
    return true;
}
void bo_put(Bo *b)
{
    if (b && atomic_fetch_sub(&b->refs, 1) == 1) memory_free(b, 0, b->size / PAGE), set_put(b->busy), kfree(b);
}
/* A place for so much. What is run stays within 16 MiB, as jumps do not leave them: a power of two that is no larger, at a multiple of itself. */
static bool place(GpuFile *g, Hold *h)
{
    const uint64_t size = h->bo->size;
    uint64_t align = size >= 2 * MiB ? 2 * MiB : PAGE, at = GPU_LOW;
    if (!(h->bo->flags & BO_NOEXEC))
        for (align = PAGE; align < size;) align *= 2;
    Hold **p = &g->holds;
    for (;; p = &(*p)->next) {
        at = UP(at, align);
        if (at + size > GPU_HIGH) return false;
        if (!*p || at + size <= (*p)->va) break;
        at = (*p)->va + (*p)->bo->size;
    }
    h->va = at, h->next = *p, *p = h;
    return true;
}
static Hold *held(GpuFile *g, uint32_t handle) /* (not 0) */
{
    for (Hold *h = g->holds; h; h = h->next)
        if (h->handle == handle) return h;
    return nullptr;
}
static void drop(GpuFile *g, Hold *h) /* (locked) */
{
    Hold **p = &g->holds;
    while (*p != h) p = &(*p)->next;
    *p = h->next;
    gpu_unmap(g->root, h->va, h->bo->size), gpu_forget(g->root, false);
    bo_put(h->bo), kfree(h);
}
static long hold_new(GpuFile *g, Bo *b /* the reference is taken */, uint32_t *handle, uint64_t *va) /* (locked) */
{
    Hold *h = kzalloc(sizeof *h);
    if (!h) return bo_put(b), -ENOMEM;
    h->bo = b, h->refs = 1;
    if (!place(g, h)) return bo_put(b), kfree(h), -ENOSPC;
    if (!(b->flags & BO_HEAP) && !show(g, h, 0, b->size / PAGE)) return drop(g, h), -ENOMEM;
    if (!(b->flags & BO_HEAP)) gpu_forget(g->root, false); /* it may have read this part of the tables for what lies next to it, and know that nothing is here */
    do g->numbers++;
    while (!g->numbers || held(g, g->numbers));
    *handle = h->handle = g->numbers, *va = h->va;
    return 0;
}
static void let(GpuFile *g, Hold *h) /* (locked) */
{
    if (!--h->refs) drop(g, h);
}
Hold *hold_get(GpuFile *g, uint32_t handle)
{
    mutex_lock(&g->lock);
    Hold *h = handle ? held(g, handle) : nullptr;
    if (h) h->refs++;
    mutex_unlock(&g->lock);
    return h;
}
void hold_put(GpuFile *g, Hold *h) { mutex_lock(&g->lock), let(g, h), mutex_unlock(&g->lock); }
long bo_create(GpuFile *g, uint64_t size, uint32_t flags, uint32_t *handle, uint64_t *va)
{
    if (!size || size > GPU_HIGH || (flags & ~(BO_NOEXEC | BO_HEAP)) || (flags & (BO_NOEXEC | BO_HEAP)) == BO_HEAP) return -EINVAL;
    size = UP(size, flags & BO_HEAP ? 2 * MiB : PAGE);
    if (size > GPU_HIGH - GPU_LOW || (!(flags & BO_NOEXEC) && size > 16 * MiB)) return -EINVAL;
    const uint64_t n = size / PAGE;
    Bo *b = kzalloc(sizeof *b + n * sizeof *b->pages);
    if (b) b->refs = 1, b->flags = flags, b->size = size;
    if (!b || (!(flags & BO_HEAP) && !memory_get(b, 0, n))) return kfree(b), -ENOMEM;
    mutex_lock(&g->lock);
    const long r = hold_new(g, b, handle, va);
    mutex_unlock(&g->lock);
    return r;
}
long bo_open(GpuFile *g, Bo *b, uint32_t *handle)
{
    uint64_t va;
    long r = 0;
    mutex_lock(&g->lock);
    Hold *h = g->holds;
    while (h && (h->bo != b || !h->handle)) h = h->next;
    if (h) *handle = h->handle;
    else atomic_fetch_add(&b->refs, 1), r = hold_new(g, b, handle, &va);
    mutex_unlock(&g->lock);
    return r;
}
long bo_close(GpuFile *g, uint32_t handle)
{
    mutex_lock(&g->lock);
    Hold *h = handle ? held(g, handle) : nullptr;
    if (h) h->handle = 0, let(g, h);
    mutex_unlock(&g->lock);
    return h ? 0 : -EINVAL;
}
Bo *bo_get(GpuFile *g, uint32_t handle, uint64_t *va)
{
    mutex_lock(&g->lock);
    Hold *h = handle ? held(g, handle) : nullptr;
    Bo *b = h ? h->bo : nullptr;
    if (b) atomic_fetch_add(&b->refs, 1);
    if (b && va) *va = h->va;
    mutex_unlock(&g->lock);
    return b;
}
long bo_grow(GpuFile *g, uint64_t va)
{
    long r = -EFAULT;
    mutex_lock(&g->lock);
    Hold *h = g->holds;
    while (h && va >= h->va + h->bo->size) h = h->next;
    if (h && va >= h->va && (h->bo->flags & BO_HEAP)) {
        const uint64_t first = (va - h->va) / (2 * MiB) * 512;
        if (gpu_walk(g->root, va, nullptr)) r = 0; /* somebody was faster */
        else if (!h->bo->pages[first] && !memory_get(h->bo, first, 512)) r = -ENOMEM;
        else r = show(g, h, first, 512) ? 0 : -ENOMEM;
    }
    mutex_unlock(&g->lock);
    return r;
}
GpuFile *gpu_file_new(void)
{
    GpuFile *g = kzalloc(sizeof *g);
    if (g && !(g->root = gpu_space_new())) kfree(g), g = nullptr;
    if (g) g->refs = 1;
    return g;
}
void gpu_file_close(GpuFile *g)
{
    mutex_lock(&g->lock);
    for (Hold *h = g->holds, *next; h; h = next)
        if (next = h->next, h->handle) h->handle = 0, let(g, h);
    mutex_unlock(&g->lock);
    gpu_file_put(g);
}
void gpu_file_put(GpuFile *g)
{
    if (atomic_fetch_sub(&g->refs, 1) != 1) return;
    const bool uses = g->uses;
    set_put(g->last[0]), set_put(g->last[1]);
    gpu_forget(g->root, true), gpu_space_free(g->root), kfree(g); /* (its objects are gone: each was held by the program or by a job) */
    if (uses) gpu_unuse();
}
bool gpu_poke(GpuFile *g, uint64_t va, uint32_t v)
{
    uint32_t may = 0;
    mutex_lock(&g->lock);
    const uint64_t pa = va % 4 ? 0 : gpu_walk(g->root, va, &may);
    if (pa && may & GPU_WRITE) write_out(P2V(pa), 4), *(volatile uint32_t *)P2V(pa) = v, write_out(P2V(pa), 4); /* (the first: what else is in that line may be newer in memory) */
    mutex_unlock(&g->lock);
    return pa && may & GPU_WRITE;
}

/* ---- and whether that is so ---- */

int gpu_test(void)
{
    int wrong = 0;
#define IS(x) ((x) ? (void)0 : (void)(wrong++, kprintf("test: gpu: not so: %s (line %d)\n", #x, __LINE__)))
    uint64_t before = 0;
    for (int round = 0; round < 3; round++) {
        if (round == 1) before = pmm_free_bytes(); /* the heap keeps what it once had */
        uint32_t may = 0;
        const uint64_t root = gpu_space_new();
        IS(gpu_map(root, 64 * MiB - PAGE, 0x81000000 - PAGE, 2 * MiB + 2 * PAGE, GPU_WRITE)); /* a page, a block, a page */
        IS(gpu_walk(root, 64 * MiB - 1, &may) == 0x81000000 - 1 && may == GPU_WRITE);
        IS(gpu_walk(root, 64 * MiB + 0x123456, nullptr) == 0x81123456 && gpu_walk(root, 66 * MiB + 5, nullptr) == 0x81200005);
        IS(!gpu_walk(root, 66 * MiB + PAGE, nullptr) && !gpu_walk(root, 64 * MiB - PAGE - 1, nullptr) && !gpu_walk(root, 0, nullptr));
        IS((*entry(root, 64 * MiB, 2, false) & 0xfff) == (BLOCK | CACHED | READS | WRITES | OUTER) && *entry(root, 64 * MiB, 2, false) >> 53 == 3);
        IS(!gpu_map(root, 64 * MiB, 0x90000000, PAGE, 0)); /* something is there */
        gpu_unmap(root, 64 * MiB, 2 * MiB);
        IS(!gpu_walk(root, 64 * MiB, nullptr) && gpu_walk(root, 66 * MiB, nullptr) && gpu_walk(root, 64 * MiB - 1, nullptr));
        gpu_unmap(root, 64 * MiB - PAGE, 2 * MiB + 2 * PAGE);
        IS(gpu_map(root, 66 * MiB, 0x82000000, 2 * MiB, GPU_RUN) && gpu_walk(root, 66 * MiB + 7, &may) == 0x82000007 && may == GPU_RUN); /* where a page was */
        gpu_space_free(root);

        GpuFile *g = gpu_file_new();
        uint32_t h[64], x = 0;
        uint64_t va[64], at = 0;
        for (int i = 0; i < 64; i++) { /* of all sizes, some of them to run */
            const uint64_t size = i % 8 == 7 ? 5 * MiB : (uint64_t)(i * 37 % 60 + 1) * PAGE - 5;
            IS(!bo_create(g, size, i & 1 ? BO_NOEXEC : 0, &h[i], &va[i]));
            IS(va[i] >= GPU_LOW && va[i] + size <= GPU_HIGH && ((i & 1) || va[i] / (16 * MiB) == (va[i] + size - 1) / (16 * MiB)));
            for (int k = 0; k < i; k++) IS(h[k] != h[i] && va[k] != va[i]);
        }
        for (const Hold *a = g->holds; a; a = a->next) IS(!a->next || a->va + a->bo->size <= a->next->va);
        for (int i = 0; i < 64; i++) {
            Bo *b = bo_get(g, h[i], &at);
            IS(b && at == va[i] && atomic_load(&b->refs) == 2);
            for (uint64_t k = 0; b && k < b->size / PAGE; k++) {
                const uint64_t pa = b->pages[k] & ~BO_BIG;
                if (gpu_walk(g->root, at + k * PAGE + 9, &may) != pa + 9 || may != (uint32_t)(GPU_WRITE | (i & 1 ? 0 : GPU_RUN)) || *(uint64_t *)P2V(pa)) {
                    IS(!"a page of an object is as it should be");
                    break;
                }
            }
            bo_put(b);
        }
        for (int i = 0; i < 64; i += 2) IS(!bo_close(g, h[i]) && !gpu_walk(g->root, va[i], nullptr) && bo_close(g, h[i]) == -EINVAL);
        IS(!bo_create(g, PAGE, BO_NOEXEC, &x, &at) && at < va[63] && gpu_walk(g->root, at, nullptr)); /* a hole is used again */

        IS(!bo_create(g, 100 * MiB, BO_NOEXEC | BO_HEAP, &x, &at) && !(at & (2 * MiB - 1)) && !gpu_walk(g->root, at, nullptr));
        const uint64_t was = pmm_free_bytes();
        IS(!bo_grow(g, at + 33 * MiB) && gpu_walk(g->root, at + 32 * MiB, nullptr) && gpu_walk(g->root, at + 34 * MiB - 1, nullptr) && !gpu_walk(g->root, at + 34 * MiB, nullptr));
        IS(was - pmm_free_bytes() >= 2 * MiB && was - pmm_free_bytes() < 3 * MiB && !bo_grow(g, at + 33 * MiB));
        IS(bo_grow(g, va[1]) == -EFAULT && bo_grow(g, GPU_HIGH - 1) == -EFAULT && bo_grow(g, 0) == -EFAULT);

        IS(bo_create(g, 0, 0, &x, &at) == -EINVAL && bo_create(g, PAGE, BO_HEAP, &x, &at) == -EINVAL && bo_create(g, PAGE, 4, &x, &at) == -EINVAL);
        IS(bo_create(g, 17 * MiB, 0, &x, &at) == -EINVAL && bo_create(g, ~0ull, BO_NOEXEC, &x, &at) == -EINVAL && !bo_get(g, 0, nullptr) && !bo_get(g, 99999, nullptr));
        Bo *kept = bo_get(g, h[1], nullptr);
        GpuFile *other = gpu_file_new();
        IS(!bo_open(other, kept, &x) && !bo_open(other, kept, &h[0]) && x == h[0] && atomic_load(&kept->refs) == 3);
        Hold *job = hold_get(other, x);
        IS(job && !bo_close(other, x) && !hold_get(other, x) && gpu_walk(other->root, job->va, nullptr) == (kept->pages[0] & ~BO_BIG)); /* it is there as long as a job needs it */
        IS(!bo_open(other, kept, &h[0]) && h[0] != x);
        IS(gpu_poke(other, job->va + 8, 77) && ((uint32_t *)P2V(kept->pages[0] & ~BO_BIG))[2] == 77 && !gpu_poke(other, 0, 1));
        hold_put(other, job), gpu_file_close(other);
        gpu_file_close(g);
        IS(kept && atomic_load(&kept->refs) == 1);
        bo_put(kept);
    }
    IS(pmm_free_bytes() == before);
#undef IS
    return wrong;
}
