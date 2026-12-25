/* Programs: an executable's segments into an address space. Those that are only read or run (code, constants) are in memory
   once, however many processes run the file: its image, which every one of them maps and fork hands on. What a program may
   write is a copy of its own from the start, so sharing costs no page faults. An image is of the file as it was when it
   was read. When the file changes the next program started from it gets a new one, and those that run keep theirs. After the
   last of them has ended an image waits a while for the next, as long as there are not too many of those. */
#include "fs.h"

typedef struct {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} Ehdr;
typedef struct {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
} Phdr;
static_assert(sizeof(Phdr) == PHDR_SIZE);

struct Image {
    uint64_t root, bytes; /* its pages, in an address space that nothing runs in; and how much that is */
    uint64_t changes;     /* the file's count of them when it was read */
    uint64_t bias;        /* how far from its own addresses it is */
    Node *node;           /* the file whose image it is; null once it is that no more */
    int users;            /* address spaces */
    Image *next, *prev;   /* while there are none: among those that wait, the longest first */
};
static Spin lock; /* every image's node, users and place in the list, and a node's image when it is set */
static Image idle = {.next = &idle, .prev = &idle};
static uint64_t idle_bytes;

static void unidle(Image *m)
{
    m->next->prev = m->prev, m->prev->next = m->next, m->next = m->prev = nullptr;
    idle_bytes -= m->bytes;
}
static void detach(Image *m) { atomic_store(&m->node->image, nullptr), m->node = nullptr; }
static void image_free(Image *m) { space_free(m->root), kfree(m); }

Image *image_ref(Image *m)
{
    uint64_t f = spin_lock(&lock);
    m->users++;
    spin_unlock(&lock, f);
    return m;
}
void image_put(Image *m) /* by a space whose page tables are gone */
{
    Image *gone = nullptr;
    uint64_t f = spin_lock(&lock);
    if (!--m->users) {
        if (m->node) {
            m->next = &idle, m->prev = idle.prev, m->prev->next = idle.prev = m;
            idle_bytes += m->bytes;
        } else
            m->next = nullptr, gone = m;
        while (idle_bytes > pmm_total_bytes() / 32) {
            Image *o = idle.next;
            unidle(o), detach(o), o->next = gone, gone = o;
        }
    }
    spin_unlock(&lock, f);
    for (Image *n; gone; gone = n) n = gone->next, image_free(gone);
}
static void forget(Node *n)
{
    uint64_t f = spin_lock(&lock);
    Image *m = atomic_load(&n->image);
    if (m) {
        detach(m);
        if (m->users) m = nullptr;
        else unidle(m);
    }
    spin_unlock(&lock, f);
    if (m) image_free(m);
}
/* The file has other contents now, or is going. Counted after the change was made: an image read while it was being made has the
   old count, and is nobody's but the program's that was being started. */
bool image_runs(Node *n) /* somebody runs that file: it is not to be written to */
{
    if (!atomic_load(&n->image)) return false;
    uint64_t f = spin_lock(&lock);
    const Image *m = atomic_load(&n->image);
    const bool r = m && m->users;
    spin_unlock(&lock, f);
    return r;
}
void image_stale(Node *n)
{
    atomic_fetch_add(&n->changes, 1);
    if (atomic_load(&n->image)) forget(n);
    if (atomic_load(&n->library)) library_stale(n);
}

static bool fill(uint64_t root, Node *n, const Phdr *p, uint64_t va, uint64_t flags)
{
    uint64_t lo = DOWN(va, PAGE), hi = UP(va + p->memsz, PAGE), mid = flags & PTE_W ? UP(va + p->filesz, PAGE) : hi; /* above: zeroes, when they are touched */
    if (uvm_alloc(root, lo, mid - lo, flags) || uvm_promise(root, mid, hi - mid, flags)) return false;
    for (uint64_t done = 0, c; done < p->filesz; done += c) { /* straight from the file into the pages it will run from */
        c = MIN(p->filesz - done, PAGE - ((va + done) & (PAGE - 1)));
        if (node_read(n, P2V(uvm_resolve(root, va + done)), c, p->offset + done) != (long)c) return false;
        if (!(flags & PTE_NX)) code_sync(P2V(uvm_resolve(root, va + done)), c);
    }
    return true;
}
static uint64_t prot(const Phdr *p) { return PTE_U | (p->flags & 2 ? PTE_W : 0) | (p->flags & 1 ? 0 : PTE_NX); }

/* The file's image with a user more: the one there is, or one made of the segments in `which`. */
static Image *image_get(Node *n, uint64_t changes, const Phdr *ph, uint32_t which, uint64_t bias)
{
    uint64_t f = spin_lock(&lock);
    Image *m = atomic_load(&n->image), *old = nullptr;
    if (m && m->changes == changes && m->bias == bias) {
        if (!m->users++) unidle(m);
        spin_unlock(&lock, f);
        return m;
    }
    spin_unlock(&lock, f);
    if (!(m = kzalloc(sizeof *m))) return nullptr;
    m->users = 1, m->changes = changes, m->bias = bias;
    bool ok = (m->root = space_new());
    for (int i = 0; ok && i < 32; i++)
        if (which >> i & 1) {
            ok = fill(m->root, n, &ph[i], ph[i].vaddr + bias, prot(&ph[i]));
            m->bytes += UP(ph[i].vaddr + ph[i].memsz, PAGE) - DOWN(ph[i].vaddr, PAGE);
        }
    if (!ok) {
        if (m->root) space_free(m->root);
        kfree(m);
        return nullptr;
    }
    f = spin_lock(&lock);
    if (atomic_load(&n->changes) == changes) { /* another may have made one at the same time: the last stays */
        if ((old = atomic_load(&n->image))) {
            detach(old);
            if (old->users) old = nullptr;
            else unidle(old);
        }
        m->node = n, atomic_store(&n->image, m);
    }
    spin_unlock(&lock, f);
    if (old) image_free(old);
    return m;
}

/* The segments of file n into s, where there is nothing else yet: a program's (which 0), or its dynamic linker's (1), which is a program
   that needs none. That maps the libraries itself, from the outside, as on Linux. */
static bool load(Space *s, Place at, const char *path, int which, Loaded *l)
{
    Node *n = at.n;
    Ehdr eh;
    Phdr ph[32];
    if (atomic_load(&n->mapped)) image_stale(n); /* (nobody tells of what is written to it) */
    uint64_t changes = atomic_load(&n->changes); /* before anything is read */
    if (node_read(n, &eh, sizeof eh, 0) != sizeof eh || memcmp(eh.ident, "\177ELF\2\1", 6) || eh.machine != ELF_MACHINE || (eh.type != 2 && eh.type != 3) ||
        eh.phentsize != sizeof(Phdr) || eh.phnum > countof(ph) || node_read(n, ph, eh.phnum * sizeof *ph, eh.phoff) != (long)(eh.phnum * sizeof *ph))
        return false;
    if (which && eh.type != 3) return false;
    uint64_t bias = which ? INTERP_BASE : eh.type == 3 ? PIE_BASE : 0, top = 0, phdr = 0, limit = which ? MMAP_BASE : INTERP_BASE;
    uint32_t shared = 0;
    for (int i = 0; i < eh.phnum; i++) {
        if (ph[i].type == 3) {
            uint64_t len = ph[i].filesz;
            if (which || l->interp || len < 2 || len > PATH_MAX || !(l->interp = kmalloc(len)) || node_read(n, l->interp, len, ph[i].offset) != (long)len ||
                l->interp[len - 1])
                return false;
        }
        if (ph[i].type != 1) continue;
        if (ph[i].vaddr >= limit - bias || ph[i].memsz >= limit - bias - ph[i].vaddr || ph[i].filesz > ph[i].memsz) return false;
        uint64_t va = ph[i].vaddr + bias, lo = DOWN(va, PAGE), hi = UP(va + ph[i].memsz, PAGE);
        if (lo < USER_MIN) return false;
        if (ph[i].offset <= eh.phoff && eh.phoff - ph[i].offset < ph[i].filesz) phdr = va + eh.phoff - ph[i].offset;
        top = MAX(top, hi);
        if (!(ph[i].flags & 2) && ph[i].memsz) shared |= 1u << i;
    }
    for (int i = 0; i < eh.phnum; i++) /* a page with something of another segment in it cannot be shared: then neither is */
        for (int j = 0; j < eh.phnum; j++)
            if (i != j && ph[i].type == 1 && ph[j].type == 1 && DOWN(ph[i].vaddr, PAGE) < UP(ph[j].vaddr + ph[j].memsz, PAGE) &&
                DOWN(ph[j].vaddr, PAGE) < UP(ph[i].vaddr + ph[i].memsz, PAGE))
                shared &= ~(1u << i);
    if (shared && (!(s->image[which] = image_get(n, changes, ph, shared, bias)) || uvm_share(s->root, s->image[which]->root))) return false;
    for (int i = 0; i < eh.phnum; i++)
        if (ph[i].type == 1 && !(shared >> i & 1) && !fill(s->root, n, &ph[i], ph[i].vaddr + bias, prot(&ph[i]))) return false;
    AreaName *name = area_name(at, path);
    for (int i = 0; i < eh.phnum; i++) {
        if (ph[i].type != 1 || !ph[i].memsz) continue;
        const uint64_t va = ph[i].vaddr + bias, mid = UP(va + ph[i].filesz, PAGE), hi = UP(va + ph[i].memsz, PAGE);
        const uint32_t may = (ph[i].flags >> 2 & 1) | (ph[i].flags & 2) | (ph[i].flags & 1) << 2;
        if (ph[i].filesz) area_program(s, DOWN(va, PAGE), mid, may, name, DOWN(ph[i].offset, PAGE));
        area_add(s, ph[i].filesz ? mid : DOWN(va, PAGE), hi, may, false, (Place){0}, 0);
    }
    area_name_put(name);
    l->start = eh.entry + bias;
    if (which) l->base = bias;
    else l->entry = l->start, l->phdr = phdr, l->phnum = eh.phnum, s->brk0 = s->brk = top;
    return top && l->start < top;
}
bool image_load(Space *s, Place at, const char *path, Loaded *l) { return load(s, at, path, 0, l); }
bool image_load_linker(Space *s, Place at, const char *path, Loaded *l) { return load(s, at, path, 1, l); }
