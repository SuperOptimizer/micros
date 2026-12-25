/* What is where in a process's memory, as it asked for it: which file, from where on, and what may be done there. Memory works without that (the page
   tables and Space.vmas say all there is to know): this is for /proc/PID/maps, which debuggers, profilers and some programs' own runtimes read. If there is
   no memory to note something, it is missing there and nowhere else. All with the space's lock held. */
#include "fs.h"

typedef struct MapArea Area;
struct MapArea {
    Area *next; /* upwards */
    uint64_t start, end, off;
    Place at;     /* the file; or none */
    AreaName *name;
    uint8_t prot; /* mmap's: 1 read, 2 write, 4 run; AREA_READ */
    bool shared;
};

AreaName *area_name(Place at, const char *path)
{
    const size_t len = path ? strlen(path) : 0;
    AreaName *n = kzalloc(sizeof *n + len + 1);
    if (!n) return nullptr;
    atomic_store(&n->refs, 1), n->dev = at.n ? node_dev(at.n) : 0, n->ino = at.n ? at.n->ino : 0;
    if (len) memcpy(n->path, path, len);
    return n;
}
void area_name_put(AreaName *n)
{
    if (n && atomic_fetch_sub(&n->refs, 1) == 1) kfree(n);
}
static Place ref(Place at) { return at.n ? place_ref(at) : at; }
static AreaName *name_ref(AreaName *n) { return n ? atomic_fetch_add(&n->refs, 1), n : n; }
static bool goes_on(const Area *a, const Area *b) { return a->end == b->start && a->prot == b->prot && a->shared == b->shared && a->at.n == b->at.n && a->name == b->name && ((!a->at.n && !a->name) || a->off + (a->end - a->start) == b->off); }
static void drop(Space *s, Area *a) { s->nareas--, place_put(a->at), area_name_put(a->name), kfree(a); }
static void merge(Space *s, Area *a) /* with the next, and that with its next */
{
    for (Area *n; a && (n = a->next);)
        if (goes_on(a, n)) a->end = n->end, a->next = n->next, drop(s, n);
        else a = n->start > a->end ? nullptr : n;
}
static bool cut(Space *s, Area *a, uint64_t at) /* in two, if it goes over `at` */
{
    if (at <= a->start || at >= a->end) return true;
    Area *b = kmalloc(sizeof *b);
    if (!b) return false;
    *b = *a, b->start = at, b->off += at - a->start, ref(b->at), name_ref(b->name);
    a->end = at, a->next = b, s->nareas++;
    return true;
}
static Area **from(Space *s, uint64_t start, uint64_t end) /* the link to the first that is in there, cut so that none is so only in part */
{
    Area **pp = &s->areas;
    while (*pp && (*pp)->end <= start) pp = &(*pp)->next;
    if (*pp && (*pp)->start < start && cut(s, *pp, start) && (*pp)->start < start) pp = &(*pp)->next;
    for (Area *a = *pp; a && a->start < end; a = a->next) cut(s, a, end);
    return pp;
}
void area_remove(Space *s, uint64_t start, uint64_t end)
{
    for (Area **pp = from(s, start, end), *a; (a = *pp) && a->start < end;) *pp = a->next, drop(s, a);
}
static void put(Space *s, Area *new)
{
    Area **pp = &s->areas, *before = nullptr;
    while (*pp && (*pp)->start < new->start) before = *pp, pp = &before->next;
    new->next = *pp, *pp = new, s->nareas++;
    merge(s, before ? before : new);
}
static void add(Space *s, uint64_t start, uint64_t end, uint32_t prot, bool shared, Place at, AreaName *name, uint64_t off)
{
    if (start >= end) return;
    area_remove(s, start, end);
    Area *a = kmalloc(sizeof *a);
    if (!a) return;
    *a = (Area){nullptr, start, end, at.n || name ? off : 0, ref(at), name_ref(name), (uint8_t)(prot & 31), shared};
    put(s, a);
}
void area_add(Space *s, uint64_t start, uint64_t end, uint32_t prot, bool shared, Place at, uint64_t off) { add(s, start, end, prot, shared, at, nullptr, off); }
void area_program(Space *s, uint64_t start, uint64_t end, uint32_t prot, AreaName *name, uint64_t off) { add(s, start, end, prot, false, (Place){0}, name, off); }
void area_protect(Space *s, uint64_t start, uint64_t end, uint32_t prot)
{
    for (Area *a = *from(s, start, end); a && a->start < end; a = a->next) a->prot = (uint8_t)((prot & 7) | (a->prot & (AREA_READ | AREA_GROWS)));
    merge(s, s->areas);
    for (Area *a = s->areas; a; a = a->next)
        if (a->next && a->end >= start && a->start <= end) merge(s, a);
}
void area_move(Space *s, uint64_t start, uint64_t old, uint64_t to, uint64_t len) /* mremap */
{
    const Area *a = s->areas;
    while (a && a->end <= start) a = a->next;
    if (!a || a->start > start) return;
    Area was = *a;
    was.off += start - was.start, ref(was.at), name_ref(was.name);
    if (to != start) area_remove(s, start, start + old);
    else area_remove(s, start, start + MAX(old, len));
    add(s, to, to + len, was.prot, was.shared, was.at, was.name, was.off);
    place_put(was.at), area_name_put(was.name);
}
void areas_copy(Space *to, const Space *s, const Vma *but)
{
    for (const Area *a = s->areas; a; a = a->next) {
        Area *n = kmalloc(sizeof *n);
        if (!n) break;
        *n = *a, ref(n->at), name_ref(n->name), put(to, n);
    }
    for (; but; but = but->next) area_remove(to, but->start, but->end);
}
void areas_drop(Space *s)
{
    for (Area *a = s->areas, *n; a; a = n) n = a->next, drop(s, a);
    s->areas = nullptr;
}
uint64_t area_below(const Space *s, uint64_t va, uint64_t most, uint32_t *prot)
{
    enum { APART = 256 * PAGE }; /* so far it stays from what is below it */
    uint64_t under = 0;
    const Area *a = s->areas;
    for (; a && a->end <= va; a = a->next) under = a->end;
    if (!a || a->start <= va || !(a->prot & AREA_GROWS) || a->end - va > most || (under && DOWN(va, PAGE) < under + APART)) return 0;
    return *prot = a->prot, a->start;
}
bool area_read(const Space *s, uint64_t start, uint64_t end)
{
    bool any = false;
    for (const Area *a = s->areas; a && a->start < end && !any; a = a->next) any = a->end > start && (a->prot & AREA_READ);
    return any;
}
bool area_shared(const Space *s, uint64_t start, uint64_t end)
{
    bool any = false;
    for (const Area *a = s->areas; a && a->start < end && !any; a = a->next) any = a->end > start && a->shared;
    return any;
}
bool area_file(Space *s, uint64_t at, Place *file, uint64_t *off, uint64_t *end)
{
    mutex_lock(&s->lock);
    const Area *a = s->areas;
    while (a && a->end <= at) a = a->next;
    const bool r = a && a->start <= at && a->at.n;
    if (r) *file = ref(a->at), *off = a->off + (at - a->start), *end = a->end;
    mutex_unlock(&s->lock);
    return r;
}
AreaSeen *areas_see(Space *s, size_t *n) /* the lock not held: a copy, to be let go of with areas_seen */
{
    AreaSeen *v = nullptr;
    size_t cap = 0;
    for (*n = 0;;) {
        mutex_lock(&s->lock);
        size_t k = 0;
        for (const Area *a = s->areas; a; a = a->next, k++)
            if (k < cap) v[k] = (AreaSeen){a->start, a->end, a->off, ref(a->at), a->prot, a->shared, name_ref(a->name)};
        mutex_unlock(&s->lock);
        if (k <= cap) return *n = k, v;
        areas_seen(v, cap), v = kmalloc((cap = k + 16) * sizeof *v);
        if (!v) return nullptr;
    }
}
void areas_seen(AreaSeen *v, size_t n)
{
    for (size_t i = 0; i < n; i++) place_put(v[i].at), area_name_put(v[i].name);
    kfree(v);
}
