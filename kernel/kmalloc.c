/* The kernel's heap. Up to 1 KiB: size classes cut from single pages. Above: whole blocks from the page allocator. Either
   way the page an allocation starts in begins with a header saying which, so kfree needs only the pointer. */
#include "k.h"

#define HDR   64
#define NCLS  7 /* 16 .. 1024 */
#define MAGIC 0x6b6d /* "mk" */
typedef struct {
    uint16_t magic, cls; /* cls < NCLS: a page of objects of 16 << cls bytes; else NCLS + the block's order */
} Hdr;
static struct {
    Spin lock;
    void *free; /* each free object's first word is the next one */
} classes[NCLS];

void *kmalloc(size_t n)
{
    if (n > 1024) {
        unsigned order = 0;
        while ((PAGE << order) < n + HDR) order++;
        if (order > MAX_ORDER) return nullptr;
        uint64_t pa = page_alloc(order);
        if (!pa) return nullptr;
        *(Hdr *)P2V(pa) = (Hdr){MAGIC, (uint16_t)(NCLS + order)};
        return (char *)P2V(pa) + HDR;
    }
    unsigned c = 0;
    while ((16u << c) < n) c++;
    uint64_t f = spin_lock(&classes[c].lock);
    if (!classes[c].free) {
        uint64_t pa = page_alloc(0), size = 16u << c;
        if (!pa) {
            spin_unlock(&classes[c].lock, f);
            return nullptr;
        }
        char *page = P2V(pa);
        *(Hdr *)page = (Hdr){MAGIC, (uint16_t)c};
        for (uint64_t off = UP(HDR, size); off + size <= PAGE; off += size) { /* objects aligned to their size */
            *(void **)(page + off) = classes[c].free;
            classes[c].free = page + off;
        }
    }
    void *p = classes[c].free;
    classes[c].free = *(void **)p;
    spin_unlock(&classes[c].lock, f);
    return p;
}
void *kzalloc(size_t n)
{
    void *p = kmalloc(n);
    if (p) memset(p, 0, n);
    return p;
}
void kfree(void *p)
{
    if (!p) return;
    Hdr *h = (Hdr *)DOWN((uint64_t)p, PAGE);
    if (h->magic != MAGIC) panic("kfree: %p is not a heap pointer", p);
    if (h->cls >= NCLS) {
        unsigned order = h->cls - NCLS;
        h->magic = 0;
        page_free(V2P(h), order);
        return;
    }
    uint64_t f = spin_lock(&classes[h->cls].lock);
    *(void **)p = classes[h->cls].free;
    classes[h->cls].free = p;
    spin_unlock(&classes[h->cls].lock, f);
}
