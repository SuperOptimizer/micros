/* squashfs: a file system in one packed piece that is only ever read, as Ubuntu's snaps and most live systems are. Mounted like the other volumes (mfs.c), with all
   that is known of its files in memory from the start. A file is in blocks of 128 KiB or so, each packed by itself, and what is left at its end lies with that of
   others in a block of theirs. The cache asks for a page at a time: the block it is in is unpacked, and kept a while for the next pages of it. */
#include "vol.h"
#include "unpack.h"

enum { META = 8192, PLAIN = 1 << 24 /* it was not packed */, NONE = ~0u };
typedef struct {
    uint32_t magic, inodes, mtime, block, frags;
    uint16_t how, log, flags, ids, major, minor;
    uint64_t root, used, id_at, xattr_at, inode_at, dir_at, frag_at, export_at;
} First;
static_assert(sizeof(First) == 96);
typedef struct {
    uint64_t at;
    uint32_t size, rsv;
} Frag;
typedef struct {
    uint64_t first, npages; /* of all pages of all files: which are its */
    uint64_t *block;        /* where each of its blocks is, and how much it takes: place << 25 | size, 0 of a hole */
    uint32_t nblock, frag, frag_off;
    uint64_t size;
} Is;
struct Squash {
    Vol *v;
    uint64_t id; /* no other has had it since the start (as other volumes have been on the same disk) */
    First s;
    uint32_t *ids;
    Frag *frags;
    Is *files;
    uint32_t nfile, cfile;
    uint64_t pages;
    struct Loading *l;
};
typedef struct Loading { /* what is needed only while it is mounted */
    struct { uint64_t at, next; uint32_t n; uint8_t *b; } meta[64]; /* descriptions that have been unpacked: from there on, and where the one after it is */
    uint8_t *packed;
    void *work;
    uint64_t *xids; /* attributes: where each list of them is, how many there are; */
    uint32_t nxid, *xcount;
    uint64_t xkv;
    const char *bad;
} Loading;

/* ---- blocks that have been unpacked: of all such volumes ---- */

typedef struct {
    Mutex lock; /* what is in it */
    uint64_t of, at, used; /* (picking); of: whose, or 0 */
    int users;
    bool good;
    uint8_t *b, *packed;
    void *work;
    uint32_t cap, n;
    unsigned order;
} Slot;
static Slot slots[12];
static Mutex picking;

static bool bytes(Vol *v, uint64_t at, uint32_t n, uint8_t *to, uint8_t **is) /* n bytes from there: `to` is page-aligned, and has room for two pages more; *is: where they are in it */
{
    Blk *b = v->b;
    const uint64_t from = at / b->block_size, end = (at + n + b->block_size - 1) / b->block_size;
    *is = to + at % b->block_size;
    return end <= b->nblocks && end - from <= n / b->block_size + 2 && !b->rw(b, from, (uint32_t)(end - from), to, false);
}
static unsigned order_of(size_t n)
{
    unsigned o = 0;
    while ((PAGE << o) < n) o++;
    return o;
}
static void slot_let(Slot *s)
{
    if (s->b) page_free(V2P(s->b), s->order);
    if (s->packed) page_free(V2P(s->packed), s->order + 1);
    if (s->work) page_free(V2P(s->work), order_of(UNPACK_WORK));
    s->b = s->packed = nullptr, s->work = nullptr, s->cap = 0;
}
static bool slot_room(Slot *s, uint32_t cap)
{
    if (s->cap >= cap) return true;
    slot_let(s);
    s->order = order_of(cap);
    const uint64_t b = page_alloc(s->order), p = page_alloc(s->order + 1), w = page_alloc(order_of(UNPACK_WORK));
    if (b) s->b = P2V(b);
    if (p) s->packed = P2V(p);
    if (w) s->work = P2V(w);
    if (!b || !p || !w) return slot_let(s), false;
    return s->cap = cap, true;
}
static bool part(Squash *q, uint64_t at, uint32_t size, uint32_t off, uint32_t n, uint8_t *to) /* n bytes of what a block unpacks to, or zeroes where it ends */
{
    Slot *s = nullptr;
    while (!s) {
        static uint64_t clock;
        Slot *old = nullptr;
        mutex_lock(&picking);
        for (unsigned i = 0; i < countof(slots) && !s; i++) {
            Slot *k = &slots[i];
            if (k->of == q->id && k->at == at) s = k;
            else if (!k->users && (!old || k->used < old->used)) old = k;
        }
        if (!s && old) s = old, s->of = q->id, s->at = at, s->good = false; /* (nobody has it, so nobody has its lock) */
        if (s) s->users++, s->used = ++clock;
        mutex_unlock(&picking);
        if (!s) thread_sleep(1000000);
    }
    mutex_lock(&s->lock);
    if (!s->good && slot_room(s, q->s.block)) {
        const uint32_t len = size & (PLAIN - 1);
        uint8_t *is;
        if (len <= q->s.block && bytes(q->v, at, len, s->packed, &is)) {
            const long r = size & PLAIN ? (memcpy(s->b, is, len), (long)len) : unpack(q->s.how, is, len, s->b, q->s.block, s->work);
            s->good = r >= 0, s->n = r >= 0 ? (uint32_t)r : 0;
        }
        if (!s->good) kprintf("%s: a block of its files at %lx is damaged, or cannot be read\n", q->v->name, at);
    }
    const bool ok = s->good;
    const uint32_t c = ok && off < s->n ? MIN(n, s->n - off) : 0;
    if (ok) memcpy(to, s->b + off, c), memset(to + c, 0, n - c);
    mutex_unlock(&s->lock);
    mutex_lock(&picking);
    s->users--;
    if (!ok && !s->users) s->of = 0; /* (it is tried again) */
    mutex_unlock(&picking);
    return ok;
}
bool squash_read(Vol *v, uint64_t page, uint64_t pa) /* one of all the files' pages */
{
    Squash *q = v->p->q;
    uint32_t lo = 0, hi = q->nfile;
    while (hi - lo > 1) {
        const uint32_t m = (lo + hi) / 2;
        if (q->files[m].first <= page) lo = m;
        else hi = m;
    }
    const Is *f = &q->files[lo];
    if (lo >= q->nfile || page < f->first || page >= f->first + f->npages) return false;
    const uint64_t at = (page - f->first) * PAGE, k = at / q->s.block;
    const uint32_t o = (uint32_t)(at % q->s.block);
    uint8_t *to = P2V(pa);
    if (k < f->nblock) return f->block[k] ? part(q, f->block[k] >> 25, f->block[k] & (2 * PLAIN - 1), o, PAGE, to) : (memset(to, 0, PAGE), true);
    const Frag *g = &q->frags[f->frag]; /* (it has one: see_file) */
    const uint32_t c = (uint32_t)MIN(f->size - at, PAGE);
    if (!part(q, g->at, g->size & (2 * PLAIN - 1), f->frag_off + o, c, to)) return false;
    return memset(to + c, 0, PAGE - c), true;
}

/* ---- descriptions: packed too, 8 KiB at a time ---- */

typedef struct {
    uint64_t at; /* the block */
    uint32_t off;
} Pos;
static bool fail(Squash *q, const char *why)
{
    if (!q->l->bad) q->l->bad = why;
    return false;
}
static bool get(Squash *q, Pos *p, void *to, size_t n)
{
    Loading *l = q->l;
    for (size_t c; n; to = (char *)to + c, n -= c) {
        typeof(l->meta[0]) *m = &l->meta[(p->at * 0x9e3779b97f4a7c15) >> 58];
        if (m->at != p->at + 1) { /* (so that 0 is none) */
            uint8_t *is;
            m->at = 0;
            if (p->at + 2 > q->s.used || !bytes(q->v, p->at, 2, l->packed, &is)) return fail(q, "a description past its end");
            const uint32_t h = is[0] | (uint32_t)is[1] << 8, len = h & 0x7fff;
            if (!len || len > META || p->at + 2 + len > q->s.used || !bytes(q->v, p->at + 2, len, l->packed, &is)) return fail(q, "a description that is damaged");
            if (!m->b && !(m->b = kmalloc(META))) return fail(q, "no memory");
            const long r = h & 0x8000 ? (memcpy(m->b, is, len), (long)len) : unpack(q->s.how, is, len, m->b, META, l->work);
            if (r <= 0) return fail(q, "a description that is damaged");
            m->n = (uint32_t)r, m->next = p->at + 2 + len, m->at = p->at + 1;
        }
        if (p->off >= m->n) {
            if (p->off > m->n || m->n < META) return fail(q, "a description that ends too early");
            *p = (Pos){m->next, 0}, c = 0;
            continue;
        }
        c = MIN(n, m->n - p->off);
        memcpy(to, m->b + p->off, c), p->off += (uint32_t)c;
    }
    return true;
}
static void *list(Squash *q, uint64_t at, uint32_t n, uint32_t size) /* a table of so many, which is in blocks that a list of their places is of */
{
    char *t = kmalloc(MAX((size_t)n * size, 1));
    uint64_t *where = kmalloc(PAGE), left = (uint64_t)n * size;
    uint8_t *is;
    bool ok = t && where ? true : fail(q, "no memory");
    for (uint64_t done = 0, k = 0; ok && done < left; done += META, k++) {
        if (k % 512 == 0) {
            const uint64_t from = at + 8 * k, c = MIN(PAGE, 8 * ((left - done + META - 1) / META));
            if (from + c > q->s.used || !bytes(q->v, from, (uint32_t)c, q->l->packed, &is)) ok = fail(q, "a list past its end");
            else memcpy(where, is, c);
        }
        Pos p = {ok ? where[k % 512] : 0, 0};
        ok = ok && get(q, &p, t + done, MIN(META, left - done));
    }
    kfree(where);
    if (ok) return t;
    return kfree(t), nullptr;
}

/* ---- files ---- */

static bool attrs(Squash *q, Node *n, uint32_t idx)
{
    static const char *const before[] = {"user.", "trusted.", "security."};
    const Loading *l = q->l;
    if (idx == NONE) return true;
    if (idx >= l->nxid) return !l->nxid || fail(q, "attributes that are not there");
    Pos p = {l->xkv + (l->xids[idx] >> 16), (uint32_t)(l->xids[idx] & 0xffff)};
    char *name = kmalloc(NAME_MAX + 1), *v = kmalloc(65536);
    bool ok = name && v ? true : fail(q, "no memory");
    for (uint32_t i = 0; ok && i < l->xcount[idx]; i++) {
        struct { uint16_t kind, len; } h;
        uint32_t size;
        if (!(ok = get(q, &p, &h, 4))) break;
        const unsigned kind = h.kind & 0xff;
        if (kind > 2 || !h.len) {
            ok = fail(q, "an attribute of a kind not known");
            break;
        }
        const size_t b = strlen(before[kind]);
        if (b + h.len > NAME_MAX) ok = fail(q, "an attribute with a name that is too long");
        memcpy(name, before[kind], b);
        if (!ok || !(ok = get(q, &p, name + b, h.len) && get(q, &p, &size, 4))) break;
        if (h.kind & 0x100) { /* it is somewhere else, where another has it too */
            uint64_t ref;
            if (!(ok = size == 8 ? get(q, &p, &ref, 8) : fail(q, "an attribute that is damaged"))) break;
            Pos far = {l->xkv + (ref >> 16), (uint32_t)(ref & 0xffff)};
            ok = get(q, &far, &size, 4) && (size <= 65536 || fail(q, "an attribute that is too large")) && get(q, &far, v, size);
        } else ok = (size <= 65536 || fail(q, "an attribute that is too large")) && get(q, &p, v, size);
        if (ok && !attr_load(n, name, b + h.len, v, size)) ok = fail(q, "no memory");
    }
    kfree(name), kfree(v);
    return ok;
}
static bool contents(Squash *q, Node *n, Pos *p, uint64_t start, uint64_t size, uint32_t frag, uint32_t off)
{
    const uint32_t bs = q->s.block;
    if (size > FILE_MAX || size / bs > 1u << 24) return fail(q, "a file that is too large");
    Is f = {.first = q->pages, .npages = UP(size, PAGE) / PAGE, .nblock = (uint32_t)(frag == NONE ? (size + bs - 1) / bs : size / bs), .frag = frag, .frag_off = off, .size = size};
    if (frag != NONE && (frag >= q->s.frags || off >= bs || size % bs > bs - off)) return fail(q, "a file whose end is not there");
    n->size = n->dsize = size;
    if (!size) return true;
    if (f.nblock && !(f.block = kmalloc(f.nblock * sizeof *f.block))) return fail(q, "no memory");
    for (uint32_t k = 0; k < f.nblock; k++) {
        uint32_t c;
        if (!get(q, p, &c, 4)) return kfree(f.block), false;
        const uint32_t len = c & (PLAIN - 1);
        if (len > bs || (c && !len) || c >= 2 * PLAIN || start + len > q->s.used) return kfree(f.block), fail(q, "a file with a block that is not there");
        f.block[k] = c ? start << 25 | c : 0, start += len;
    }
    if (q->nfile == q->cfile) {
        Is *a = kmalloc((q->cfile = MAX(2 * q->cfile, 64)) * sizeof *a);
        if (a && q->nfile) memcpy(a, q->files, q->nfile * sizeof *a);
        if (a) kfree(q->files), q->files = a;
        else return q->cfile = q->nfile, kfree(f.block), fail(q, "no memory");
    }
    q->files[q->nfile++] = f, q->pages += f.npages;
    n->odd = true;
    return map_put(n, 0, FAT_ODD + f.first, f.npages) || fail(q, "no memory");
}
typedef struct {
    Pos at;
    uint32_t size;
} Listing;
static Node *file(Load *l, Squash *q, uint64_t ref, Listing *dir) /* the one described there; null: something is wrong. dir: of a directory: where its names are */
{
    static const uint32_t kinds[] = {S_IFDIR, S_IFREG, S_IFLNK, S_IFBLK, S_IFCHR, S_IFIFO, S_IFSOCK};
    struct { uint16_t kind, mode, uid, gid; uint32_t mtime, ino; } h;
    Pos p = {q->s.inode_at + (ref >> 16), (uint32_t)(ref & 0xffff)};
    if (p.at >= q->s.dir_at) return fail(q, "a file that is not there"), nullptr;
    if (!get(q, &p, &h, sizeof h)) return nullptr;
    if (!h.kind || h.kind > 14 || h.uid >= q->s.ids || h.gid >= q->s.ids || !h.ino) return fail(q, "a file that is damaged"), nullptr;
    const uint32_t kind = kinds[(h.kind - 1) % 7];
    const bool more = h.kind > 7;
    Node *n = by_ino(l, h.ino);
    if (n) return kind == S_IFDIR || (n->mode & S_IFMT) != kind ? fail(q, "a directory in two places"), nullptr : n; /* another name of it */
    if (!(n = ino_new(l, h.ino, kind | (h.mode & 07777)))) return fail(q, "no memory"), nullptr;
    n->uid = q->ids[h.uid], n->gid = q->ids[h.gid], n->mtime = n->atime = n->ctime = (uint64_t)h.mtime * 1000000000;
    uint32_t w[8], x = NONE;
    bool ok;
    if (kind == S_IFDIR) {
        if ((ok = get(q, &p, w, more ? 24 : 16))) {
            const uint32_t block = more ? w[2] : w[0], size = more ? w[1] : w[2] & 0xffff, off = more ? w[4] >> 16 : w[2] >> 16;
            if (more) x = w[5];
            *dir = (Listing){{q->s.dir_at + block, off}, size > 3 ? size - 3 : 0};
        }
    } else if (kind == S_IFREG && more) {
        struct [[gnu::packed]] { uint64_t start, size, holes; uint32_t links, frag, off, x; } f;
        if ((ok = get(q, &p, &f, sizeof f))) x = f.x, ok = contents(q, n, &p, f.start, f.size, f.frag, f.off);
    } else if (kind == S_IFREG) ok = get(q, &p, w, 16) && contents(q, n, &p, w[0], w[3], w[1], w[2]);
    else if (kind == S_IFLNK) {
        if ((ok = get(q, &p, w, 8) && ((w[1] && w[1] < PATH_MAX) || fail(q, "a link that is too long")))) {
            ok = ((n->link = kzalloc(w[1] + 1)) || fail(q, "no memory")) && get(q, &p, n->link, w[1]), n->size = w[1];
            if (ok && more) ok = get(q, &p, &x, 4);
        }
    } else {
        const bool dev = kind == S_IFBLK || kind == S_IFCHR;
        ok = get(q, &p, w, 4u + 4 * dev + 4 * more);
        if (ok && dev) n->rdev = DEV(w[1] >> 8 & 0xfff, (w[1] & 0xff) | (w[1] >> 12 & 0xfff00));
        if (ok && more) x = w[1 + dev];
    }
    return ok && attrs(q, n, x) ? n : nullptr;
}
static bool all_of(Load *l, Squash *q)
{
    typedef struct { Node *n; Listing at; } Todo;
    Todo *todo = nullptr;
    uint32_t n = 0, cap = 0;
    Listing at = {0};
    Node *dir = l->v->root = file(l, q, q->s.root, &at);
    bool ok = dir;
    char *name = kmalloc(256);
    if (!name) ok = fail(q, "no memory");
    if (ok && (dir->mode & S_IFMT) != S_IFDIR) ok = fail(q, "it has no root directory");
    while (ok) {
        while (ok && at.size) {
            struct { uint32_t count, block, ino; } h;
            if (at.size < sizeof h || !get(q, &at.at, &h, sizeof h) || h.count > 255) {
                ok = fail(q, "a directory that is damaged");
                break;
            }
            at.size -= sizeof h;
            for (uint32_t i = 0; ok && i <= h.count; i++) {
                struct { uint16_t off; int16_t ino; uint16_t kind, len; } e;
                if (at.size < sizeof e || !get(q, &at.at, &e, sizeof e) || e.len > 255 || at.size < sizeof e + e.len + 1 || !get(q, &at.at, name, e.len + 1u)) {
                    ok = fail(q, "a directory that is damaged");
                    break;
                }
                at.size -= (uint32_t)sizeof e + e.len + 1;
                const size_t len = e.len + 1u;
                bool odd = (len == 1 && name[0] == '.') || (len == 2 && name[0] == '.' && name[1] == '.');
                for (size_t k = 0; k < len; k++) odd |= !name[k] || name[k] == '/';
                if (odd || ent_find(dir, name, len)) {
                    ok = fail(q, "a name that cannot be");
                    break;
                }
                Listing in = {0};
                Node *f = file(l, q, (uint64_t)h.block << 16 | e.off, &in);
                Ent *new = f ? ent_new(name, len) : nullptr;
                if (!(ok = new)) {
                    fail(q, "no memory");
                    break;
                }
                ent_attach(dir, new, f);
                if (!in.size) continue;
                if (n == cap) {
                    Todo *a = kmalloc((cap = MAX(2 * cap, 64)) * sizeof *a);
                    if (a && n) memcpy(a, todo, n * sizeof *a);
                    if (!a) {
                        ok = fail(q, "no memory");
                        break;
                    }
                    kfree(todo), todo = a;
                }
                todo[n++] = (Todo){f, in};
            }
        }
        if (!n) break;
        dir = todo[--n].n, at = todo[n].at;
    }
    kfree(todo), kfree(name);
    return ok;
}

/* ---- all of it ---- */

bool squash_is(const uint8_t *first) { return !memcmp(first, "hsqs", 4) && first[28] == 4 && !first[29]; }
void squash_free(Squash *q)
{
    for (uint32_t i = 0; i < q->nfile; i++) kfree(q->files[i].block);
    kfree(q->files), kfree(q->ids), kfree(q->frags), kfree(q);
}
Squash *squash_open(Load *l, const uint8_t *first, const char **bad)
{
    static atomic_ulong many;
    Squash *q = kzalloc(sizeof *q);
    Loading *m = q ? kzalloc(sizeof *m) : nullptr;
    if (!m) return kfree(q), *bad = "no memory", nullptr;
    const First *s = &q->s;
    memcpy(&q->s, first, sizeof q->s), q->v = l->v, q->l = m, q->id = atomic_fetch_add(&many, 1) + 1;
    const Blk *b = l->v->b;
    bool ok = true;
    if (s->block < PAGE || s->block > MiB || s->block & (s->block - 1) || 1u << (s->log & 31) != s->block || s->used > b->nblocks * b->block_size || s->used >> 38 || s->inode_at >= s->dir_at || s->dir_at > s->used || !s->ids)
        ok = fail(q, "its first block makes no sense");
    else if (s->how != UNPACK_ZLIB && s->how != UNPACK_LZO && s->how != UNPACK_XZ && s->how != UNPACK_LZ4 && s->how != UNPACK_ZSTD) ok = fail(q, "packed in a way not known here");
    l->v->nblocks = UP(s->used, PAGE) / PAGE;
    if (ok && (!(m->packed = kmalloc(META + 2 * PAGE)) || !(m->work = kmalloc(UNPACK_WORK)))) ok = fail(q, "no memory");
    if (ok) ok = (q->ids = list(q, s->id_at, s->ids, 4));
    if (ok && s->frags) ok = s->frags <= s->used / 16 ? (q->frags = list(q, s->frag_at, s->frags, sizeof(Frag))) != nullptr : fail(q, "its first block makes no sense");
    for (uint32_t i = 0; ok && i < s->frags; i++)
        if ((q->frags[i].size & (PLAIN - 1)) > s->block || q->frags[i].at + (q->frags[i].size & (PLAIN - 1)) > s->used) ok = fail(q, "ends of files that are not there");
    if (ok && s->xattr_at != ~0ull) {
        struct { uint64_t kv; uint32_t n, rsv; } h;
        struct { uint64_t ref; uint32_t count, size; } *x = nullptr;
        uint8_t *is;
        if (s->xattr_at + sizeof h > s->used || !bytes(q->v, s->xattr_at, sizeof h, m->packed, &is)) ok = fail(q, "attributes that are not there");
        else memcpy(&h, is, sizeof h), ok = h.n <= s->used / 16 && h.kv < s->used ? (x = list(q, s->xattr_at + sizeof h, h.n, 16)) != nullptr : fail(q, "attributes that are not there");
        if (ok && (!(m->xids = kmalloc(MAX(h.n, 1u) * 8)) || !(m->xcount = kmalloc(MAX(h.n, 1u) * 4)))) ok = fail(q, "no memory");
        for (uint32_t i = 0; ok && i < h.n; i++) m->xids[i] = x[i].ref, m->xcount[i] = x[i].count;
        if (ok) m->nxid = h.n, m->xkv = h.kv;
        kfree(x);
    }
    ok = ok && all_of(l, q);
    for (unsigned i = 0; i < countof(m->meta); i++) kfree(m->meta[i].b);
    kfree(m->packed), kfree(m->work), kfree(m->xids), kfree(m->xcount);
    if (!ok) *bad = m->bad ? m->bad : "it is damaged";
    kfree(m), q->l = nullptr;
    if (ok) return q;
    return squash_free(q), nullptr;
}
