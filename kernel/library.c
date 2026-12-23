/* Libraries: files that programs map for themselves (MAP_PRIVATE), or shared but only to read from a disk. What of such a file has been mapped
   once is kept, and every process that maps it gets the same pages, as after a fork (PTE_FORK): who writes to one gets a copy. So a
   dynamic linker's work costs neither reading nor memory, but for what a program changes. Processes have the pages, not the
   library: it may go before they do. It is of the file as it was when it was read; when that changes, the next to map it starts a new one.
   Libraries that no process has a page of are kept for the next, as long as all of them together are not too much (library_trim). */
#include "fs.h"

struct Library {
    uint64_t root;    /* its pages, in an address space that nothing runs in: the file's byte `off` at BASE + off */
    uint64_t bytes;   /* that it has */
    Mutex filling;    /* its pages: held by who reads some in, or hands them out */
    Node *node;       /* the file; null once it is that file's no more */
    int users;        /* at it just now */
    Library *next, *prev; /* the one that was mapped longest ago first; not in the list once `node` is null */
};
#define BASE (1ull * GiB)
static Spin lock; /* the list, and every library's node, bytes and users, and a node's library */
static Library list = {.next = &list, .prev = &list};
static _Atomic uint64_t bytes; /* in the list */

static uint64_t most(void) { return pmm_total_bytes() / 32; }
static void unlist(Library *l) /* lock held */
{
    l->next->prev = l->prev, l->prev->next = l->next, l->next = l->prev = nullptr;
    atomic_fetch_sub(&bytes, l->bytes);
    atomic_store(&l->node->library, nullptr), l->node = nullptr;
}
static void library_free(Library *l) { space_free(l->root), kfree(l); }
static void put(Library *l)
{
    uint64_t f = spin_lock(&lock);
    bool gone = !--l->users && !l->node;
    spin_unlock(&lock, f);
    if (gone) library_free(l);
}
void library_stale(Node *n)
{
    uint64_t f = spin_lock(&lock);
    Library *l = atomic_load(&n->library);
    if (l) unlist(l);
    bool gone = l && !l->users;
    spin_unlock(&lock, f);
    if (gone) library_free(l);
}
/* If there is too much of them, those that nobody has mapped go, the longest unused first. (One that somebody has would free little, and the next to map it
   would have to read it again. That is seen at its first pages mostly, so it is no great matter to look.) */
void library_trim(void)
{
    if (atomic_load(&bytes) <= most()) return;
    Library *gone = nullptr;
    uint64_t f = spin_lock(&lock);
    for (Library *l = list.next, *next; l != &list && atomic_load(&bytes) > most(); l = next) {
        next = l->next;
        if (l->users || !uvm_alone(l->root)) continue;
        unlist(l), l->next = gone, gone = l;
    }
    spin_unlock(&lock, f);
    for (Library *next; gone; gone = next) next = gone->next, library_free(gone);
}

static Library *get(Node *n) /* the file's, as it is now; a new one if there is none */
{
    Library *new = nullptr, *l;
    for (;;) {
        uint64_t f = spin_lock(&lock);
        if ((l = atomic_load(&n->library))) {
            l->next->prev = l->prev, l->prev->next = l->next;
        } else if ((l = new)) {
            l->node = n, atomic_store(&n->library, l), new = nullptr;
        }
        if (l) l->next = &list, l->prev = list.prev, l->prev->next = list.prev = l, l->users++;
        spin_unlock(&lock, f);
        if (l) break;
        if (!(new = kzalloc(sizeof *new))) return nullptr;
        if (!(new->root = space_new())) return kfree(new), nullptr;
    }
    if (new) library_free(new); /* another was quicker */
    return l;
}
static bool fill(Library *l, Node *n, uint64_t off, uint64_t len) /* what is missing of that */
{
    uint64_t end = BASE + off + len;
    for (uint64_t va = BASE + off, to; (va = uvm_next(l->root, va, end, false)) < end; va = to) {
        to = uvm_next(l->root, va, end, true);
        bool ok = !uvm_alloc(l->root, va, to - va, PTE_U | PTE_NX | PTE_FORK);
        for (uint64_t at = va, c, pa; ok && at < to && at - BASE < n->size; at += c) { /* as much at a time as lies in one piece */
            for (pa = uvm_resolve(l->root, at), c = PAGE; at + c < to && c < 2 * MiB && uvm_resolve(l->root, at + c) == pa + c;) c += PAGE;
            ok = node_read(n, P2V(pa), c, at - BASE) >= 0;
        }
        if (!ok) return uvm_free(l->root, va, to - va), false;
        uint64_t f = spin_lock(&lock);
        l->bytes += to - va;
        if (l->node) atomic_fetch_add(&bytes, to - va);
        spin_unlock(&lock, f);
    }
    return true;
}
bool library_map(Node *n, uint64_t root, uint64_t va, uint64_t len, uint64_t off, uint64_t flags)
{
    uint64_t size = UP(n->size, PAGE), there = off < size ? MIN(len, size - off) : 0;
    if (!there || len > pmm_total_bytes() / 8) return false; /* (much of one, and hardly a library's: it does not stay behind) */
    Library *l = get(n);
    if (!l) return false;
    mutex_lock(&l->filling);
    bool ok = fill(l, n, off, there) && !uvm_lend(root, va, l->root, BASE + off, there, flags) && !uvm_promise(root, va + there, len - there, flags);
    mutex_unlock(&l->filling);
    put(l);
    library_trim();
    return ok;
}
