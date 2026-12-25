/* FAT12, FAT16, FAT32 and exFAT, with long names, which is what Linux calls vfat: the partition that firmware starts from, and most USB sticks. As
   with ext4.c, all there is to know of the volume is in memory from the start, and what happens to it comes here as records
   (vol_commit), which become changes of the table, of directories and of nothing else.

   A cluster is some blocks (of 4 KiB) or a block some clusters. In the second case what is made here has all clusters of a block for itself
   (the last ones may stay free in the table, but nobody else gets them), and so is in blocks as everywhere else. A file that somebody else has
   put down differently is read all the same: its blocks have numbers from ODD on, and `odd` says where their clusters
   are. Before such a file is changed all of it gets proper blocks (cache.c).
   There are no holes: what a file is made longer by is written as zeroes.

   exFAT (`ex`) is the same with other entries in its directories, and with a map of what is free. There the table says nothing of files that are in one piece; in memory it
   says it of all of them, and it is still where to look for what is free. So the map is written from it, and it itself only where it counts, or did.

   There is no journal, so the order has to do, and no more than on Linux: a crash may leave clusters that are nobody's, and a file that was
   being renamed both its names, but no file without what an fsync has made sure of, and no cluster with two files.
   First the table gets the new links; then the directories what is new; then what is gone goes from them; then what is free is marked so. */
#include "vol.h"

#define ODD FAT_ODD
enum { SLOT = 32, DIR_MOST = 65536, KEEP = 4 << 20, A_RO = 1, A_LABEL = 8, A_DIR = 16, A_ARCHIVE = 32, A_LONG = 15, GONE = 0xe5, END = 0x0fffffff };
typedef struct Fi Fi;
typedef struct Name {
    struct Name *hnext;
    Fi *dir, *f;
    uint32_t slot; /* the first of its n entries in the directory */
    uint8_t n, len;
    bool gone; /* to be taken out at the end of this commit */
    char s[];
} Name;
struct Fi { /* a file or directory, as the disk has it, or is to have it at the end of this commit */
    Fi *hnext, *tnext;
    uint64_t ino, size, mtime;
    Ext *run; /* its clusters */
    uint32_t n, cap;
    uint32_t good; /* so many of them, from the first on, are linked in the table */
    uint32_t mode;
    bool solid; /* exFAT: in one piece, and the table on the disk does not know its clusters */
    bool touched, cut; /* cut: some at the end are gone, or others */
    bool moved; /* some in the middle are others now */
    Name *name;
    uint8_t *buf, *dirty; /* a directory's contents, while they are here; and a bit for each sector (512 bytes) that is to be written */
    uint32_t len, hint;
};
struct Fat {
    Vol *v;
    const char *bad;
    int bits; /* 12, 16 or 32 */
    bool open, damaged;
    uint8_t *boot;                       /* the first sector */
    uint32_t ssize, per, spc, csize;     /* a sector's bytes, and blocks of the disk's; a cluster's sectors, and bytes */
    uint32_t clu, inb;                   /* blocks in a cluster; or clusters in a block; the other is 1 */
    uint64_t fat0, fatsz, root0, data0;  /* in sectors */
    uint32_t nfats, nclusters, rootlen /* bytes; 0: the root is like other directories */, info /* the sector with what is free */;
    uint8_t **tab, *tabdirty;            /* the table, in pages */
    uint32_t ntab;
    Runs over; /* (commit) blocks that nobody has any more, of which `odd` had some */
    uint32_t *odd, nodd, codd;
    bool ex;
    uint32_t most;                       /* entries in a directory */
    uint8_t *map, *mapdirty;             /* exFAT: a bit for each cluster, from the second on; and a byte for each 512 of that */
    uint32_t maplen;
    Fi *mapfi;
    uint16_t *up;                        /* and each letter's capital */
    Fi *hash[1024], *touched, *root;
    Name *names[4096];
    size_t held; /* in directories' bufs */
};

static bool fail(Fat *x, const char *why)
{
    if (!x->bad) x->bad = why;
    return false;
}

/* ---- names ---- */

static uint32_t utf8(const char **s, const char *end) /* the next letter; ~0: that is none */
{
    const uint8_t *p = (const uint8_t *)*s;
    const uint32_t c = *p, n = c < 0x80 ? 0 : (c & 0xe0) == 0xc0 ? 1 : (c & 0xf0) == 0xe0 ? 2 : (c & 0xf8) == 0xf0 ? 3 : 9;
    if (n == 9 || end - *s <= (ptrdiff_t)n) return ++*s, ~0u;
    uint32_t v = n ? c & (0x3f >> n) : c;
    for (uint32_t i = 1; i <= n; i++) {
        if ((p[i] & 0xc0) != 0x80) return ++*s, ~0u;
        v = v << 6 | (p[i] & 0x3f);
    }
    *s += n + 1;
    return (n == 1 && v < 0x80) || (n == 2 && (v < 0x800 || (v >= 0xd800 && v < 0xe000))) || (n == 3 && (v < 0x10000 || v > 0x10ffff)) ? ~0u : v;
}
static size_t to_utf8(char *o, uint32_t v)
{
    if (v < 0x80) return o[0] = (char)v, 1;
    if (v < 0x800) return o[0] = (char)(0xc0 | v >> 6), o[1] = (char)(0x80 | (v & 63)), 2;
    if (v < 0x10000) return o[0] = (char)(0xe0 | v >> 12), o[1] = (char)(0x80 | (v >> 6 & 63)), o[2] = (char)(0x80 | (v & 63)), 3;
    return o[0] = (char)(0xf0 | v >> 18), o[1] = (char)(0x80 | (v >> 12 & 63)), o[2] = (char)(0x80 | (v >> 6 & 63)), o[3] = (char)(0x80 | (v & 63)), 4;
}
static uint32_t fold(uint32_t c) /* small and capital letters are the same: of Latin, Greek and Cyrillic */
{
    if (c < 0x80) return c >= 'A' && c <= 'Z' ? c + 32 : c;
    if ((c >= 0xc0 && c <= 0xde && c != 0xd7) || (c >= 0x391 && c <= 0x3a9) || (c >= 0x410 && c <= 0x42f)) return c + 32;
    if (c >= 0x400 && c <= 0x40f) return c + 80;
    if ((c >= 0x100 && c < 0x130) || (c >= 0x14a && c < 0x178)) return c | 1;
    return (c >= 0x139 && c < 0x149) || (c >= 0x179 && c < 0x17f) ? c + (c & 1) : c;
}
uint32_t fat_hash(const char *s, size_t len)
{
    uint32_t h = 2166136261;
    for (const char *end = s + len; s < end;) h = (h ^ fold(utf8(&s, end))) * 16777619;
    return h ^ h >> 15;
}
bool fat_same(const char *a, size_t la, const char *b, size_t lb)
{
    const char *ea = a + la, *eb = b + lb;
    while (a < ea && b < eb)
        if (fold(utf8(&a, ea)) != fold(utf8(&b, eb))) return false;
    return a == ea && b == eb;
}
static uint32_t to16(const char *s, size_t len, uint16_t *o /* or null */) /* how many */
{
    uint32_t n = 0;
    for (const char *end = s + len; s < end;) {
        uint32_t c = utf8(&s, end);
        if (c < 0x10000) {
            if (o) o[n] = (uint16_t)c;
            n++;
        } else {
            if (o) o[n] = (uint16_t)(0xd7c0 + (c >> 10)), o[n + 1] = (uint16_t)(0xdc00 | (c & 0x3ff));
            n += 2;
        }
    }
    return n;
}
static bool among(const char *all, char c)
{
    while (*all && *all != c) all++;
    return *all;
}
static bool plain(char c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || among("!#$%&'()-@^_`{}~", c); } /* may be in a short name as it is */
static bool short_as_is(const char *s, size_t len, uint8_t o[11]) /* NAME.EXT, in capitals: it needs no long one */
{
    size_t dot = 0, i = 0;
    memset(o, ' ', 11);
    while (dot < len && s[dot] != '.') dot++;
    if (!dot || dot > 8 || len > dot + 4 || len == dot + 1) return false;
    for (; i < len; i++)
        if (i != dot && !(s[i] && plain(s[i]))) return false;
        else if (i != dot) o[i < dot ? i : 8 + i - dot - 1] = (uint8_t)s[i];
    return true;
}
static uint32_t slots(const Fat *x, const char *s, size_t len)
{
    uint8_t o[11];
    if (x->ex) return 2 + (to16(s, len, nullptr) + 14) / 15;
    return short_as_is(s, len, o) ? 1 : 1 + (to16(s, len, nullptr) + 12) / 13;
}
uint32_t fat_slots(const Vol *v, const char *s, size_t len) { return slots(v->p->f, s, len); }
long fat_name_ok(const Node *dir, const char *s, size_t len) /* (tree) may something be called so, and is there room for it in the directory? */
{
    const Vol *v = dir->vol;
    const Fat *x = v->p->f;
    for (const char *p = s, *end = s + len; p < end;) {
        uint32_t c = utf8(&p, end);
        if (c == ~0u || c < 32 || (c < 128 && among("\"*/:<>?\\|", (char)c))) return -EINVAL;
    }
    if (!len || s[len - 1] == '.' || s[len - 1] == ' ') return -EINVAL; /* (Windows would not find it) */
    if (to16(s, len, nullptr) > 255) return -ENAMETOOLONG;
    if (dir->dsize + slots(x, s, len) > (dir == v->root && x->rootlen ? x->rootlen / SLOT : x->most)) return -ENOSPC;
    const long need = v->p->more.dirs + 2 + (x->ex + 1) * (long)(v->p->more.slots + slots(x, s, len)) * SLOT / (long)(x->csize * x->inb); /* clusters, or blocks, for this and what has not been written yet */
    return atomic_load(&v->nfree) - atomic_load(&v->promised) < need * (long)x->clu ? -ENOSPC : 0;
}

/* ---- where things are ---- */

static uint64_t block_of(const Fat *x, uint32_t c) { return x->inb == 1 ? (uint64_t)(c - 1) * x->clu : 1 + (c - 2) / x->inb; }
static uint32_t cluster_of(const Fat *x, uint64_t b) { return x->inb == 1 ? (uint32_t)(b / x->clu + 1) : (uint32_t)(2 + (b - 1) * x->inb); } /* the first of a block's */
static bool rw(Fat *x, uint64_t sector, uint32_t n, void *buf, bool write)
{
    Blk *b = x->v->b;
    for (uint32_t c; n; sector += c, n -= c, buf = (char *)buf + (size_t)c * x->ssize) {
        c = MIN(n, MiB / x->ssize);
        if (b->rw(b, sector * x->per, c * x->per, buf, write)) return fail(x, write ? "writing failed" : "it cannot be read");
    }
    return true;
}
static uint32_t get(const Fat *x, uint32_t c)
{
    if (x->ex) {
        const uint32_t v = ((const uint32_t *)x->tab[c / 1024])[c % 1024];
        return MIN(v, (uint32_t)END); /* (its end is larger, and here it is as elsewhere) */
    }
    if (x->bits == 32) return ((const uint32_t *)x->tab[c / 1024])[c % 1024] & END;
    uint32_t at = x->bits == 16 ? c * 2 : c + c / 2, v = x->tab[at / PAGE][at % PAGE];
    at++, v |= (uint32_t)x->tab[at / PAGE][at % PAGE] << 8;
    return x->bits == 16 ? v : c & 1 ? v >> 4 : v & 0xfff;
}
static void put(Fat *x, uint32_t c, uint32_t v)
{
    if (get(x, c) == (v & (x->bits == 32 ? END : (1u << x->bits) - 1))) return;
    if (x->bits == 32) {
        uint32_t *e = &((uint32_t *)x->tab[c / 1024])[c % 1024];
        if (x->ex) {
            if (!*e != !v) x->map[(c - 2) / 8] ^= (uint8_t)(1 << (c - 2) % 8), x->mapdirty[(c - 2) / 8 / 512] = 1;
            *e = v == END ? ~0u : v, x->tabdirty[c / 1024] = 1;
            return;
        }
        *e = (*e & ~(uint32_t)END) | v, x->tabdirty[c / 1024] = 1;
        return;
    }
    uint32_t at = x->bits == 16 ? c * 2 : c + c / 2;
    uint8_t *lo = &x->tab[at / PAGE][at % PAGE], *hi = &x->tab[(at + 1) / PAGE][(at + 1) % PAGE];
    x->tabdirty[at / PAGE] = x->tabdirty[(at + 1) / PAGE] = 1;
    if (x->bits == 16) *lo = (uint8_t)v, *hi = (uint8_t)(v >> 8);
    else if (c & 1) *lo = (uint8_t)((*lo & 0x0f) | v << 4), *hi = (uint8_t)(v >> 4);
    else *lo = (uint8_t)v, *hi = (uint8_t)((*hi & 0xf0) | (v >> 8 & 0x0f));
}
static bool is_end(const Fat *x, uint32_t v) { return v >= (x->bits == 32 ? 0x0ffffff8u : x->bits == 16 ? 0xfff8u : 0xff8u); }
static bool map_out(Fat *x);
static bool table_out(Fat *x)
{
    const uint32_t pers = PAGE / x->ssize;
    for (uint32_t i = 0; i < x->ntab; i++) {
        if (!x->tabdirty[i]) continue;
        const uint32_t n = (uint32_t)MIN(pers, x->fatsz - (uint64_t)i * pers);
        for (uint32_t k = 0; k < x->nfats; k++)
            if (!rw(x, x->fat0 + k * x->fatsz + (uint64_t)i * pers, n, x->tab[i], true)) return false;
        x->tabdirty[i] = 0;
    }
    return !x->ex || map_out(x);
}
static uint32_t nth(const Fi *f, uint32_t i) /* its i-th cluster, or 0 */
{
    uint32_t lo = 0, hi = f->n;
    while (lo < hi) {
        uint32_t m = (lo + hi) / 2;
        if (f->run[m].at + f->run[m].count <= i) lo = m + 1;
        else hi = m;
    }
    return lo < f->n && f->run[lo].at <= i ? (uint32_t)(f->run[lo].disk + (i - f->run[lo].at)) : 0;
}
static bool map_out(Fat *x) /* exFAT's of what is free */
{
    const uint32_t unit = x->ssize / 512;
    for (uint32_t i = 0; i * 512 < x->maplen; i += unit) {
        bool on = false;
        for (uint32_t k = 0; k < unit; k++) on |= x->mapdirty[i + k];
        if (!on) continue;
        const uint32_t c = nth(x->mapfi, i * 512 / x->csize);
        if (!c || !rw(x, x->data0 + (uint64_t)(c - 2) * x->spc + i * 512 % x->csize / x->ssize, 1, x->map + i * 512, true)) return false;
        memset(x->mapdirty + i, 0, unit);
    }
    return true;
}
static bool clusters(Fat *x, Fi *f, uint64_t at, uint64_t disk, uint64_t count) /* more of them, that it does not have: at their place */
{
    uint32_t i = f->n;
    while (i && f->run[i - 1].at > at) i--;
    if (i && f->run[i - 1].at + f->run[i - 1].count == at && f->run[i - 1].disk + f->run[i - 1].count == disk) return f->run[i - 1].count += count, true;
    if (f->n == f->cap) {
        uint32_t c = MAX(2 * f->cap, 1);
        Ext *a = kmalloc(c * sizeof *a);
        if (!a) return fail(x, "no memory");
        if (f->n) memcpy(a, f->run, f->n * sizeof *a);
        kfree(f->run), f->run = a, f->cap = c;
    }
    memmove(f->run + i + 1, f->run + i, (f->n++ - i) * sizeof *f->run);
    f->run[i] = (Ext){at, disk, count};
    return true;
}
static bool without(Fat *x, Fi *f, uint64_t from, uint64_t to) /* it does not have these any more */
{
    Ext *a = f->n ? kmalloc((f->n + 1) * sizeof *a) : nullptr;
    uint32_t k = 0;
    if (!f->n) return true;
    if (!a) return fail(x, "no memory");
    for (uint32_t i = 0; i < f->n; i++) {
        const Ext e = f->run[i];
        if (e.at < from) a[k++] = (Ext){e.at, e.disk, MIN(e.count, from - e.at)};
        if (e.at + e.count > to) {
            const uint64_t s = MAX(e.at, to);
            a[k++] = (Ext){s, e.disk + (s - e.at), e.at + e.count - s};
        }
    }
    kfree(f->run), f->run = a, f->cap = f->n + 1, f->n = k;
    f->good = (uint32_t)MIN(f->good, from), f->cut = true;
    return true;
}
bool fat_odd_read(Vol *v, uint64_t disk, uint64_t pa) /* a block whose clusters are anywhere */
{
    Fat *x = v->p->f;
    const uint32_t *c = &x->odd[(disk - ODD) * x->inb];
    uint8_t *to = P2V(pa);
    for (uint32_t i = 0, k; i < x->inb; i += k) {
        for (k = 1; c[i] && i + k < x->inb && c[i + k] == c[i] + k;) k++;
        if (!c[i]) memset(to + i * x->csize, 0, k * x->csize);
        else if (v->b->rw(v->b, (x->data0 + (uint64_t)(c[i] - 2) * x->spc) * x->per, k * x->spc * x->per, to + i * x->csize, false)) return false;
    }
    return true;
}

/* ---- files and names, by number and by name ---- */

static Fi *fi(Fat *x, uint64_t ino, bool make)
{
    Fi **s = &x->hash[ino % countof(x->hash)], *f = *s;
    while (f && f->ino != ino) f = f->hnext;
    if (f || !make) return f;
    if (!(f = kzalloc(sizeof *f))) return fail(x, "no memory"), nullptr;
    f->ino = ino, f->hnext = *s;
    return *s = f;
}
static void buf_off(Fat *x, Fi *f)
{
    if (f->buf) x->held -= f->len, kfree(f->buf), kfree(f->dirty), f->buf = f->dirty = nullptr;
}
static void fi_free(Fat *x, Fi *f)
{
    Fi **s = &x->hash[f->ino % countof(x->hash)];
    while (*s != f) s = &(*s)->hnext;
    *s = f->hnext;
    buf_off(x, f), kfree(f->run), kfree(f);
}
static Name **name_slot(Fat *x, const Fi *dir, const char *s, size_t len)
{
    uint64_t h = dir->ino * 0x9e3779b97f4a7c15;
    for (size_t i = 0; i < len; i++) h = (h ^ (uint8_t)s[i]) * 0x100000001b3;
    return &x->names[(h ^ h >> 29) % countof(x->names)];
}
static Name *name_find(Fat *x, const Fi *dir, const char *s, size_t len, bool gone)
{
    Name *e = *name_slot(x, dir, s, len);
    while (e && (e->dir != dir || e->gone != gone || e->len != len || memcmp(e->s, s, len))) e = e->hnext;
    return e;
}
static Name *name_new(Fat *x, Fi *dir, const char *s, size_t len, Fi *f)
{
    Name *e = kzalloc(sizeof *e + len), **to = name_slot(x, dir, s, len);
    if (!e) return fail(x, "no memory"), nullptr;
    e->dir = dir, e->f = f, e->len = (uint8_t)len, memcpy(e->s, s, len);
    e->hnext = *to, *to = e;
    return f->name = e;
}

/* ---- directories ---- */

static uint32_t dir_len(const Fat *x, const Fi *d)
{
    if (d == x->root && x->rootlen) return x->rootlen;
    return d->n ? (uint32_t)MIN((d->run[d->n - 1].at + d->run[d->n - 1].count) * x->csize, (uint64_t)x->most * SLOT + MiB) : 0;
}
static bool dir_rw(Fat *x, const Fi *d, uint8_t *buf, uint32_t at, uint32_t n, bool write) /* bytes, of whole sectors */
{
    if (d == x->root && x->rootlen) return rw(x, x->root0 + at / x->ssize, n / x->ssize, buf + at, write);
    for (uint32_t k; n; at += k, n -= k) {
        uint32_t c = nth(d, at / x->csize), o = at % x->csize;
        k = MIN(n, x->csize - o);
        if (!c) return fail(x, "a directory without an end");
        while (k < n && nth(d, (at + k) / x->csize) == c + (o + k) / x->csize) k = MIN(n, k + x->csize);
        if (!rw(x, x->data0 + (uint64_t)(c - 2) * x->spc + o / x->ssize, k / x->ssize, buf + at, write)) return false;
    }
    return true;
}
static uint8_t *entry(Fi *d, uint32_t slot, bool change)
{
    if (change) d->dirty[slot / 16 / 8] |= (uint8_t)(1 << slot / 16 % 8);
    return d->buf + slot * SLOT;
}
static bool dir_in(Fat *x, Fi *d) /* its contents are in memory */
{
    if (d->buf) return true;
    d->len = dir_len(x, d), d->hint = 0;
    if (!d->len || !(d->buf = kmalloc(d->len)) || !(d->dirty = kzalloc(((size_t)x->most * SLOT + 2 * MiB) / 512 / 8))) {
        kfree(d->buf), d->buf = nullptr;
        return fail(x, "no memory");
    }
    x->held += d->len;
    if (!dir_rw(x, d, d->buf, 0, d->len, false)) return false;
    uint32_t end = 0;
    while (end < d->len / SLOT && d->buf[end * SLOT]) end++;
    for (uint32_t i = end * SLOT; i < d->len; i += 8) /* what follows the end may be anything, and is not to be seen when that moves */
        if (*(uint64_t *)(d->buf + i)) memset(entry(d, i / SLOT, true), 0, SLOT);
    return true;
}
static bool dirs_out(Fat *x, bool *any)
{
    for (uint32_t h = 0; h < countof(x->hash); h++)
        for (Fi *d = x->hash[h]; d; d = d->hnext)
            for (uint32_t i = 0, k; d->buf && i < d->len / 512; i += k) {
                const uint32_t unit = x->ssize / 512;
                bool on = false;
                for (k = 0; k < unit; k++) on |= d->dirty[(i + k) / 8] >> (i + k) % 8 & 1;
                if (!on) continue;
                *any = true;
                if (!dir_rw(x, d, d->buf, i * 512, x->ssize, true)) return false;
                for (k = 0; k < unit; k++) d->dirty[(i + k) / 8] &= (uint8_t) ~(1 << (i + k) % 8);
            }
    return true;
}
static uint32_t days(uint64_t t, uint32_t *y, uint32_t *m) /* since 1970, in seconds: the day of the month */
{
    uint64_t z = t / 86400 + 719468, era = z / 146097, doe = z % 146097, yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    *m = (uint32_t)(mp < 10 ? mp + 3 : mp - 9), *y = (uint32_t)(yoe + era * 400 + (*m <= 2));
    return (uint32_t)(doy - (153 * mp + 2) / 5 + 1);
}
static void stamp(uint64_t ns, uint16_t *time, uint16_t *date)
{
    const uint64_t t = MIN(MAX(ns / 1000000000, 315532800), 4354819199ull); /* 1980 to 2107 */
    uint32_t y, m, d = days(t, &y, &m);
    if (time) *time = (uint16_t)(t % 86400 / 3600 << 11 | t % 3600 / 60 << 5 | t % 60 / 2);
    *date = (uint16_t)((y - 1980) << 9 | m << 5 | d);
}
static uint64_t since(uint16_t time, uint16_t date) /* and back */
{
    uint32_t y = 1980 + (date >> 9), m = MIN(MAX(date >> 5 & 15, 1), 12), d = MAX(date & 31, 1);
    y -= m <= 2;
    const uint64_t era = y / 400, yoe = y % 400, doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1, day = era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
    return (day * 86400 + (uint64_t)(time >> 11) * 3600 + (time >> 5 & 63) * 60u + (time & 31) * 2u) * 1000000000;
}
static uint8_t sum_of(const uint8_t *n)
{
    uint8_t s = 0;
    for (int i = 0; i < 11; i++) s = (uint8_t)((s << 7 | s >> 1) + n[i]);
    return s;
}
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return le16(p) | (uint32_t)le16(p + 2) << 16; }
static void set16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8); }
static void set32(uint8_t *p, uint32_t v) { set16(p, v), set16(p + 2, v >> 16); }
static const uint8_t long_at[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};

static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }
static void set64(uint8_t *p, uint64_t v) { set32(p, (uint32_t)v), set32(p + 4, (uint32_t)(v >> 32)); }
static bool vacant(const Fat *x, uint8_t first) { return x->ex ? !(first & 0x80) : !first || first == GONE; }

static bool taken(const Fi *d, const uint8_t n[11])
{
    for (uint32_t i = 0; i < d->len / SLOT && d->buf[i * SLOT]; i++)
        if (d->buf[i * SLOT] != GONE && (d->buf[i * SLOT + 11] & A_LONG) != A_LONG && !(d->buf[i * SLOT + 11] & A_LABEL) && !memcmp(d->buf + i * SLOT, n, 11)) return true;
    return false;
}
static void shorten(const Fi *d, const char *s, size_t len, uint8_t o[11]) /* a short name for a long one, that nothing else there has */
{
    size_t dot = len, n = 0, e = 0;
    bool lossy = false;
    memset(o, ' ', 11);
    for (size_t i = 1; i < len; i++)
        if (s[i] == '.') dot = i;
    for (size_t i = 0; i < len; i++) {
        char c = s[i] >= 'a' && s[i] <= 'z' ? (char)(s[i] - 32) : s[i];
        if (i == dot) continue;
        if (c == '.' || c == ' ' || (c & 0xc0) == 0x80) {
            lossy = true;
            continue;
        }
        if (!plain(c)) c = '_', lossy = true;
        if (i < dot ? n < 8 : e < 3) o[i < dot ? n++ : 8 + e++] = (uint8_t)c;
        else lossy = true;
    }
    if (!n) o[n++] = '_', lossy = true;
    if (!lossy && !taken(d, o)) return;
    for (uint32_t k = 1, h = fat_hash(s, len);; k++) { /* NAME~1 to ~9, then with more of a number in it */
        char t[12];
        const uint32_t l = (uint32_t)(k < 10 ? ksnprintf(t, 12, "~%u", k) : ksnprintf(t, 12, "%04X~%u", (h + k / 10) & 0xffff, k % 10));
        const size_t at = MIN(n, 8 - l);
        memset(o + at, ' ', 8 - at), memcpy(o + at, t, l);
        if (!taken(d, o)) return;
    }
}
static void touch(Fat *x, Fi *f);
static uint32_t more_dir(Fat *x, Fi *d) /* another cluster for it, or as many as are in a block: the first, or 0 */
{
    Vol *v = x->v;
    uint64_t got = 0;
    const uint32_t last = d->n ? (uint32_t)(d->run[d->n - 1].at + d->run[d->n - 1].count) : 0;
    mutex_lock(&v->lock);
    uint64_t b = vol_alloc(v, 0, x->clu, &got);
    mutex_unlock(&v->lock);
    if (!b) return fail(x, "no room for a directory"), 0;
    const uint32_t c = cluster_of(x, b);
    uint8_t *none = kzalloc(x->csize * x->inb);
    if (!none) return fail(x, "no memory"), 0;
    bool ok = clusters(x, d, last, c, x->inb) && rw(x, x->data0 + (uint64_t)(c - 2) * x->spc, x->spc * x->inb, none, true); /* nothing is in it before it is linked */
    kfree(none);
    for (uint32_t i = 0; ok && i < x->inb; i++) put(x, c + i, i + 1 < x->inb ? c + i + 1 : END);
    if (ok && last) put(x, nth(d, last - 1), c);
    d->good = last + x->inb;
    if (x->ex && d->name) touch(x, d); /* its name says how long it is */
    return ok ? c : 0;
}
static bool longer(Fat *x, Fi *d)
{
    const uint32_t was = d->len, is = was + x->csize * x->inb;
    if (d == x->root && x->rootlen) return fail(x, "its root directory is full");
    uint8_t *b = kzalloc(is);
    if (!b || !more_dir(x, d)) return kfree(b), fail(x, "no memory");
    memcpy(b, d->buf, was), kfree(d->buf), d->buf = b, d->len = is, x->held += is - was;
    return true;
}
static bool gone_out(Fat *x, const Fi *of) /* what is gone from that directory, or from all (null) */
{
    for (uint32_t h = 0; h < countof(x->names); h++)
        for (Name **s = &x->names[h], *e; (e = *s);) {
            if (!e->gone || (of && e->dir != of)) {
                s = &e->hnext;
                continue;
            }
            if (!dir_in(x, e->dir)) return false;
            for (uint32_t i = 0; i < e->n; i++) *entry(e->dir, e->slot + i, true) = x->ex ? *entry(e->dir, e->slot + i, false) & 0x7f : GONE;
            e->dir->hint = MIN(e->dir->hint, e->slot);
            *s = e->hnext, kfree(e);
        }
    return true;
}
static bool closer(Fat *x, Fi *d) /* the root of a small one, with room in too many pieces: all its entries, one after the other */
{
    uint32_t to = 0, from = 0, *moved = kmalloc(d->len / SLOT * sizeof *moved);
    if (!moved) return fail(x, "no memory");
    for (; from < d->len / SLOT; from++) {
        moved[from] = to;
        if (!d->buf[from * SLOT] || d->buf[from * SLOT] == GONE) continue;
        if (to != from) memcpy(entry(d, to, true), d->buf + from * SLOT, SLOT);
        to++;
    }
    for (uint32_t i = to; i < d->len / SLOT; i++) memset(entry(d, i, true), 0, SLOT);
    for (uint32_t h = 0; h < countof(x->names); h++)
        for (Name *e = x->names[h]; e; e = e->hnext)
            if (e->dir == d) e->slot = moved[e->slot];
    kfree(moved);
    return true;
}
static uint32_t ex_hash(const Fat *x, const uint16_t *w, uint32_t n) /* a name's, in capitals */
{
    uint16_t h = 0;
    for (uint32_t i = 0; i < 2 * n; i++) h = (uint16_t)((h << 15 | h >> 1) + (x->up[w[i / 2]] >> i % 2 * 8 & 255));
    return h;
}
static uint16_t ex_sum(const uint8_t *e, uint32_t n) /* of the entries that belong to one name */
{
    uint16_t s = 0;
    for (uint32_t i = 0; i < n * SLOT; i++)
        if (i != 2 && i != 3) s = (uint16_t)((s << 15 | s >> 1) + e[i]);
    return s;
}
static bool dir_add(Fat *x, Name *e) /* entries for it: the time and what else is there of the file come later (dir_put) */
{
    Fi *d = e->dir;
    uint16_t w[256 + 13];
    uint8_t o[11];
    if (!dir_in(x, d)) return false;
    const uint32_t n = slots(x, e->s, e->len), n16 = to16(e->s, e->len, w);
    uint32_t at = d->hint, k = 0;
    for (bool tight = false; k < n;) {
        for (k = 0; at + k < d->len / SLOT && k < n;)
            if (x->ex && !k && n <= 16 && at % 16 + n > 16) at = UP(at, 16); /* in one sector: so a power cut leaves all of it, or nothing */
            else
            if (vacant(x, d->buf[(at + k) * SLOT])) k++;
            else at += k + 1, k = 0;
        if (k == n) break;
        if (d == x->root && x->rootlen && !tight) tight = true, at = 0;
        else if (d == x->root && x->rootlen) {
            if (!gone_out(x, d) || !closer(x, d)) return false; /* (now, as there is no other room) */
            for (at = 0; at < d->len / SLOT && d->buf[at * SLOT];) at++;
            if (at + n > d->len / SLOT) return fail(x, "its root directory is full");
            k = n;
        } else if (!longer(x, d)) return false;
    }
    if (x->ex) {}
    else if (n == 1) short_as_is(e->s, e->len, o);
    else shorten(d, e->s, e->len, o);
    d->hint = at + n; /* (what is given up later is found again when the directory comes from the disk the next time) */
    e->slot = at, e->n = (uint8_t)n;
    for (uint32_t i = at; x->ex && i-- && !d->buf[i * SLOT];) entry(d, i, true)[0] = 5; /* what is left out before it is free, and not the end */
    for (uint32_t i = 0; x->ex && i < n; i++) {
        uint8_t *l = entry(d, at + i, true);
        memset(l, 0, SLOT), l[0] = i > 1 ? 0xc1 : i ? 0xc0 : 0x85;
        if (!i) l[1] = (uint8_t)(n - 1);
        else if (i == 1) l[1] = 1, l[3] = (uint8_t)n16, set16(l + 4, ex_hash(x, w, n16));
        else for (uint32_t c = 0; c < 15; c++) set16(l + 2 + 2 * c, (i - 2) * 15 + c < n16 ? w[(i - 2) * 15 + c] : 0);
    }
    if (x->ex) return true;
    for (uint32_t i = 0; i + 1 < n; i++) {
        uint8_t *l = entry(d, at + i, true);
        const uint32_t part = n - 2 - i;
        memset(l, 0, SLOT), l[0] = (uint8_t)((part + 1) | (i ? 0 : 0x40)), l[11] = A_LONG, l[13] = sum_of(o);
        for (uint32_t c = 0; c < 13; c++) set16(l + long_at[c], part * 13 + c < n16 ? w[part * 13 + c] : part * 13 + c == n16 ? 0 : 0xffff);
    }
    uint8_t *s = entry(d, at + n - 1, true);
    memset(s, 0, SLOT), memcpy(s, o, 11);
    return true;
}
static uint32_t first_of(const Fat *x, const Fi *f) { return !f->n || (f == x->root) || (!(TYPE(f) == S_IFDIR) && !f->size) ? 0 : (uint32_t)f->run[0].disk; }
static void ex_put(Fat *x, Fi *f)
{
    const Name *e = f->name;
    uint8_t *s = entry(e->dir, e->slot, true), *l = s + SLOT;
    for (uint32_t i = 1; i < e->n; i++) entry(e->dir, e->slot + i, true);
    const bool dir = TYPE(f) == S_IFDIR;
    const uint64_t size = dir ? (uint64_t)dir_len(x, f) : f->size;
    uint16_t t, d;
    stamp(f->mtime, &t, &d);
    const uint8_t odd = (uint8_t)(MAX(f->mtime, 315532800000000000ul) / 10000000 % 200); /* hundredths, of two seconds */
    if (!le32(s + 8)) set16(s + 8, t), set16(s + 10, d), s[20] = odd, s[22] = 0x80; /* it is new; and its time is UTC */
    set16(s + 4, (le16(s + 4) & 6u) | (dir ? A_DIR : A_ARCHIVE) | (f->mode & 0222 ? 0 : A_RO));
    set16(s + 12, t), set16(s + 14, d), s[21] = odd, s[23] = 0x80;
    set16(s + 16, t), set16(s + 18, d), s[24] = 0x80;
    l[1] = f->n == 1 && size ? 3 : 1; /* (in one piece: Windows, and cameras, need not look at the table then) */
    set32(l + 20, size ? (uint32_t)f->run[0].disk : 0), set64(l + 8, size), set64(l + 24, size);
    set16(s + 2, ex_sum(s, e->n));
}
static bool dir_put(Fat *x, Fi *f) /* what a file is now goes to its name */
{
    Name *e = f->name;
    if (!e || !dir_in(x, e->dir)) return !e;
    if (x->ex) return ex_put(x, f), true;
    uint8_t *s = entry(e->dir, e->slot + e->n - 1, true);
    const bool dir = TYPE(f) == S_IFDIR;
    uint16_t t, d;
    stamp(f->mtime, &t, &d);
    if (!le16(s + 16)) set16(s + 14, t), set16(s + 16, d); /* it is new */
    s[11] = (uint8_t)(dir ? A_DIR : (s[11] & 6) | A_ARCHIVE) | (f->mode & 0222 ? 0 : A_RO);
    if (!dir) s[12] &= 0x18;
    set16(s + 18, d), set16(s + 22, t), set16(s + 24, d);
    const uint32_t c = first_of(x, f);
    set16(s + 26, c), set16(s + 20, x->bits == 32 ? c >> 16 : 0), set32(s + 28, dir ? 0 : (uint32_t)f->size);
    return true;
}

/* ---- a change ---- */

static void touch(Fat *x, Fi *f)
{
    for (uint32_t i = 0; f->solid && i < f->n; i++) /* it may be in pieces soon */
        for (uint64_t c = f->run[i].disk / 1024; c <= (f->run[i].disk + f->run[i].count - 1) / 1024; c++) x->tabdirty[c] = 1;
    f->solid = false;
    if (!f->touched) f->touched = true, f->tnext = x->touched, x->touched = f;
}
static bool name_on(Fat *x, Fi *dir, const MfsRec *r)
{
    Fi *f = fi(x, r->u.name.ino, false);
    if (!f || !dir) return fail(x, "a name for nothing");
    Name *old = name_find(x, dir, r->u.name.s, r->arg, true);
    touch(x, f);
    if (TYPE(f) == S_IFDIR) { /* "." and ".." */
        const bool new = !f->n;
        const uint32_t up = x->ex ? 0 : first_of(x, dir);
        if (new && !more_dir(x, f)) return false;
        if (x->ex) goto named;
        if (!dir_in(x, f)) return false;
        if (new) memcpy(entry(f, 0, true), ".          \x10", 12), memcpy(entry(f, 1, true), "..         \x10", 12);
        uint8_t *me = entry(f, 0, false), *it = entry(f, 1, true);
        if (new) set16(me + 26, first_of(x, f)), set16(me + 20, x->bits == 32 ? first_of(x, f) >> 16 : 0);
        for (int i = 0; new && i < 2; i++) {
            uint16_t t, d;
            stamp(f->mtime, &t, &d), set16(f->buf + i * SLOT + 14, t), set16(f->buf + i * SLOT + 16, d), set16(f->buf + i * SLOT + 18, d), set16(f->buf + i * SLOT + 22, t), set16(f->buf + i * SLOT + 24, d);
        }
        if (!memcmp(it, "..         ", 11)) set16(it + 26, up), set16(it + 20, x->bits == 32 ? up >> 16 : 0);
    }
named:
    if (old) return old->gone = false, old->f = f, f->name = old, true; /* in place of what had that name: at one stroke */
    Name *e = name_new(x, dir, r->u.name.s, r->arg, f);
    return e && dir_add(x, e);
}
static bool apply(Fat *x, const MfsRec *r)
{
    Fi *f = fi(x, r->ino, r->type == MFS_INODE);
    const uint64_t clu = x->clu, inb = x->inb;
    if (!f) return !x->bad;
    switch (r->type) {
    case MFS_INODE:
        f->mode = r->arg, f->mtime = r->u.inode.mtime;
        if (TYPE(f) == S_IFREG) f->size = r->u.inode.size;
        return touch(x, f), true;
    case MFS_MAP: {
        const uint64_t from = r->u.map.at / clu * inb, to = UP(r->u.map.at + r->u.map.count, clu) / clu * inb;
        uint64_t have = from, c = cluster_of(x, DOWN(r->u.map.disk, clu));
        while (have < to && nth(f, (uint32_t)have)) have++; /* (the rest of a cluster that it has) */
        return touch(x, f), have == to || clusters(x, f, have, c + (have - from), to - have);
    }
    case MFS_CUT: return touch(x, f), without(x, f, UP(r->u.cut.at, clu) / clu * inb, ~0ull);
    case MFS_PUNCH: return touch(x, f), f->moved = true, without(x, f, r->u.punch.at / clu * inb, (r->u.punch.at + r->u.punch.count) / clu * inb); /* (only odd ones, so clu is 1) */
    case MFS_NAME: return name_on(x, f, r);
    case MFS_UNNAME: {
        Name *e = name_find(x, f, r->u.unname.s, r->arg, false);
        if (!e) return fail(x, "a name gone that never was");
        e->gone = true;
        if (e->f->name == e) e->f->name = nullptr;
        if (TYPE(e->f) == S_IFDIR) touch(x, e->f);
        return true;
    }
    }
    return true;
}
static bool all_free(const Fat *x, uint64_t b)
{
    const uint32_t c = cluster_of(x, b);
    for (uint32_t i = 0; i < x->inb; i++)
        if (get(x, c + i)) return false;
    return true;
}
/* A file that has got shorter inside a block of `odd`'s: what it does not need of it is somebody else's from now on, and `odd` is not to say otherwise. (Of a block like ours the
   rest stays with the file, to grow into.) If it grows again, what it has in that block is written to one like ours first. */
static bool odd_end(Fat *x, Fi *f, uint32_t want)
{
    const uint32_t in = want % x->inb, first = want - in, c0 = in ? nth(f, first) : 0;
    bool even = (c0 - 2) % x->inb == 0;
    if (!in) return true;
    for (uint32_t i = 1; i < x->inb && even; i++) even = nth(f, first + i) == c0 + i;
    if (even) return true;
    for (uint32_t i = in; i < x->inb; i++) {
        const uint32_t c = nth(f, first + i);
        for (uint64_t k = 0; c && k < (uint64_t)x->nodd * x->inb; k++)
            if (x->odd[k] == c) x->odd[k] = 0;
        const uint64_t b = c ? block_of(x, c) : ~0ull;
        bool said = false; /* (two of them may have been in it) */
        for (uint32_t k = 0; k < x->over.n; k++) said |= x->over.a[k].start == b;
        if (b < x->v->nblocks && !said && all_free(x, b) && !runs_add(&x->over, b, 1, false)) return fail(x, "no memory");
    }
    return without(x, f, want, ~0ull);
}
enum { NEW, INTO, LAST };
static bool links(Fat *x, Fi *f, int when, bool *late) /* its part of the table. NEW: what is new, but for the links that lead from what there was into the middle of it: they are
    to go only once the rest is on the disk (INTO). LAST: what it does not have any more */
{
    if (TYPE(f) == S_IFDIR || !f->name) return true;
    const uint32_t want = (uint32_t)(UP(f->size, x->csize) / x->csize), have = f->n ? (uint32_t)(f->run[f->n - 1].at + f->run[f->n - 1].count) : 0;
    if (want > have || (f->n && f->run[0].at)) return fail(x, "a file longer than what it has");
    if (when != LAST) {
        if (want <= f->good || (when == INTO && !f->moved)) return true;
        uint32_t i = f->good ? f->good - 1 : 0;
        for (uint32_t c = nth(f, i), next; i < want; i++, c = next) {
            next = i + 1 < want ? nth(f, i + 1) : 0;
            if (!c || (i + 1 < want && !next)) return fail(x, "a file with a hole");
            const uint32_t to = next ? next : END;
            if (when == NEW && f->moved && get(x, c) && get(x, c) != to) *late = true;
            else put(x, c, to);
        }
        if (when == NEW && f->moved) return true;
        return f->good = want, f->cut = f->moved = false, true;
    }
    if (want < f->good || f->cut) {
        if (want) put(x, nth(f, want - 1), END);
        for (uint32_t i = want; i < have; i++) put(x, nth(f, i), 0); /* (the rest of its last block) */
        if (x->inb > 1 && !odd_end(x, f, want)) return false;
        f->good = want, f->cut = false;
    }
    f->moved = false;
    return true;
}
static bool release(Fat *x, Runs *frees) /* what is given up is free in the table; and odd ones become the blocks that are free with them */
{
    Runs r = x->over;
    bool ok = true;
    x->over = (Runs){};
    for (uint32_t i = 0; ok && i < frees->n; i++) {
        const BlkRun f = frees->a[i];
        if (f.start < ODD) {
            const uint64_t n = f.count / x->clu * x->inb;
            for (uint64_t k = 0, c = cluster_of(x, f.start); k < n; k++) put(x, (uint32_t)(c + k), 0);
            ok = runs_add(&r, f.start, f.count, true);
        } else
            for (uint64_t k = 0; k < f.count * x->inb; k++) {
                const uint32_t c = x->odd[(f.start - ODD) * x->inb + k];
                if (!c || !get(x, c)) continue;
                put(x, c, 0);
                const uint64_t b = block_of(x, c);
                if (b < x->v->nblocks && all_free(x, b)) ok &= runs_add(&r, b, 1, true);
            }
    }
    kfree(frees->a), *frees = r;
    return ok || fail(x, "no memory");
}
static bool state(Fat *x, bool open) /* whether somebody is at it is in the first sector */
{
    uint8_t *b = &x->boot[x->ex ? 106 : x->bits == 32 ? 0x41 : 0x25];
    *b = (uint8_t)(x->ex ? (*b & ~2) | open << 1 : (*b & ~1) | open);
    return rw(x, 0, 1, x->boot, true);
}
static bool all_there(Fat *x) { return !x->v->b->flush(x->v->b) || fail(x, "writing failed"); }
static bool info_out(Fat *x)
{
    uint8_t *s = x->v->p->io;
    uint32_t n = 0;
    if (!x->info) return true;
    if (!rw(x, x->info, 1, s, false)) return false;
    if (le32(s) != 0x41615252 || le32(s + 484) != 0x61417272) return true;
    for (uint32_t c = 2; c < x->nclusters + 2; c++) n += !get(x, c);
    set32(s + 488, n);
    return rw(x, x->info, 1, s, true);
}
long fat_commit(Vol *v, const uint8_t *recs, size_t n, Runs *frees)
{
    Fat *x = v->p->f;
    bool ok = !x->bad, any = false, late = false;
    if (x->held > KEEP)
        for (uint32_t h = 0; h < countof(x->hash); h++)
            for (Fi *f = x->hash[h]; f; f = f->hnext) buf_off(x, f);
    if (ok && !x->open && (n || frees->n)) ok = state(x, true) && all_there(x), x->open = ok;
    for (const MfsRec *r; ok && n; recs += r->size, n -= r->size) r = (const MfsRec *)recs, ok = apply(x, r);
    for (Fi *f = x->touched; f && ok; f = f->tnext) ok = links(x, f, NEW, &late);
    if (late) ok = ok && table_out(x) && all_there(x);
    for (Fi *f = x->touched; f && ok; f = f->tnext) ok = links(x, f, INTO, &late);
    ok = ok && table_out(x) && all_there(x);
    for (Fi *f = x->touched; f && ok; f = f->tnext) ok = dir_put(x, f);
    ok = ok && dirs_out(x, &any) && (!any || all_there(x));
    any = false;
    ok = ok && gone_out(x, nullptr);
    ok = ok && dirs_out(x, &any) && (!any || all_there(x));
    for (Fi *f = x->touched, *next; f; f = next) {
        next = f->tnext, f->touched = false;
        if (ok) ok = links(x, f, LAST, &late);
        if (ok && !f->name && f != x->root && TYPE(f) == S_IFDIR && f->n) { /* a directory that is no more: its clusters are in no list but ours */
            for (uint32_t i = 0; ok && i < f->n; i++) ok = runs_add(frees, block_of(x, (uint32_t)f->run[i].disk), f->run[i].count / x->inb * x->clu, false) || fail(x, "no memory");
            f->n = f->good = 0, buf_off(x, f);
        }
    }
    x->touched = nullptr;
    ok = ok && release(x, frees) && table_out(x);
    if (!ok) kprintf("%s: %s\n", v->name, x->bad);
    return ok ? 0 : -EIO;
}
void fat_ino_free(Vol *v, uint64_t ino)
{
    Fi *f = fi(v->p->f, ino, false);
    if (f && !f->name) fi_free(v->p->f, f);
}
long fat_rest(Vol *v) /* as if it had been unmounted */
{
    Fat *x = v->p->f;
    if (!x->open || x->bad) return x->bad ? -EIO : 0;
    const bool ok = info_out(x) && all_there(x) && state(x, false) && all_there(x);
    x->open = !ok;
    return ok ? 0 : -EIO;
}

/* ---- finding it ---- */

bool exfat_is(const uint8_t *s) { return !memcmp(s + 3, "EXFAT   ", 8); }
bool fat_is(const uint8_t *s)
{
    const uint32_t ssize = le16(s + 11), spc = s[13];
    return (s[0] == 0xeb || s[0] == 0xe9) && ssize >= 512 && ssize <= PAGE && !(ssize & (ssize - 1)) && spc && !(spc & (spc - 1)) && le16(s + 14) && s[16] && s[16] <= 4 && s[21] >= 0xf0;
}
static const uint16_t cp437[128] = {
    0xc7, 0xfc, 0xe9, 0xe2, 0xe4, 0xe0, 0xe5, 0xe7, 0xea, 0xeb, 0xe8, 0xef, 0xee, 0xec, 0xc4, 0xc5, 0xc9, 0xe6, 0xc6, 0xf4, 0xf6, 0xf2, 0xfb, 0xf9, 0xff, 0xd6, 0xdc, 0xa2, 0xa3, 0xa5, 0x20a7, 0x192,
    0xe1, 0xed, 0xf3, 0xfa, 0xf1, 0xd1, 0xaa, 0xba, 0xbf, 0x2310, 0xac, 0xbd, 0xbc, 0xa1, 0xab, 0xbb, 0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556, 0x2555, 0x2563, 0x2551, 0x2557, 0x255d, 0x255c, 0x255b, 0x2510,
    0x2514, 0x2534, 0x252c, 0x251c, 0x2500, 0x253c, 0x255e, 0x255f, 0x255a, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256c, 0x2567, 0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256b, 0x256a, 0x2518, 0x250c, 0x2588, 0x2584, 0x258c, 0x2590, 0x2580,
    0x3b1, 0xdf, 0x393, 0x3c0, 0x3a3, 0x3c3, 0xb5, 0x3c4, 0x3a6, 0x398, 0x3a9, 0x3b4, 0x221e, 0x3c6, 0x3b5, 0x2229, 0x2261, 0xb1, 0x2265, 0x2264, 0x2320, 0x2321, 0xf7, 0x2248, 0xb0, 0x2219, 0xb7, 0x221a, 0x207f, 0xb2, 0x25a0, 0xa0};
static size_t short_said(const uint8_t *s, char *o)
{
    size_t n = 0;
    for (int part = 0; part < 2; part++) {
        const uint8_t *p = s + (part ? 8 : 0);
        int l = part ? 3 : 8;
        while (l && p[l - 1] == ' ') l--;
        if (part && l) o[n++] = '.';
        for (int i = 0; i < l; i++) {
            const uint8_t c = !part && !i && p[0] == 5 ? 0xe5 : p[i];
            n += to_utf8(o + n, c >= 0x80 ? cp437[c - 0x80] : c >= 'A' && c <= 'Z' && s[12] & (part ? 0x10 : 8) ? c + 32u : c);
        }
    }
    return n;
}
typedef struct {
    uint16_t w[260];
    uint32_t left; /* parts that are to come; ~0: there is none */
    uint32_t n;
    uint8_t sum;
} Long;
static size_t long_said(const Long *l, char *o, size_t cap)
{
    size_t n = 0;
    for (uint32_t i = 0; i < l->n && l->w[i]; i++) {
        uint32_t c = l->w[i];
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < l->n && (l->w[i + 1] & 0xfc00) == 0xdc00) c = 0x10000 + ((c & 0x3ff) << 10) + (l->w[++i] & 0x3ff);
        if (c < 32 || c == '/' || (c >= 0xd800 && c < 0xe000) || n + 4 > cap) return 0;
        n += to_utf8(o + n, c);
    }
    return n;
}
static bool chain(Fat *x, Fi *f, uint32_t c, uint64_t *seen) /* its clusters, from the table. What makes no sense ends it */
{
    uint32_t i = 0;
    for (; c >= 2 && c < x->nclusters + 2 && !(seen[c / 64] >> c % 64 & 1); c = get(x, c), i++) {
        seen[c / 64] |= 1ull << c % 64;
        if (!clusters(x, f, i, c, 1)) return false;
    }
    f->good = i;
    if (i ? !is_end(x, c) : c) x->damaged = true;
    return true;
}
static bool blocks_in(Load *l, Fat *x, Node *n, Fi *f) /* where the file's blocks are */
{
    const uint32_t want = (uint32_t)(UP(f->size, x->csize) / x->csize);
    if (want > f->good) x->damaged = true, n->size = f->size = (uint64_t)f->good * x->csize;
    n->dsize = n->size;
    const uint64_t nb = UP(n->size, PAGE) / PAGE;
    if (x->inb == 1) {
        for (uint32_t i = 0; i < f->n && f->run[i].at * x->clu < nb; i++) {
            const uint64_t at = f->run[i].at * x->clu;
            if (!map_put(n, at, block_of(x, (uint32_t)f->run[i].disk), MIN(f->run[i].count * x->clu, nb - at))) return fail(x, "no memory");
        }
        return true;
    }
    for (uint32_t b = 0; b < nb; b++) {
        const uint32_t c = nth(f, b * x->inb), have = MIN(x->inb, want - b * x->inb);
        bool even = (c - 2) % x->inb == 0 && block_of(x, c) < l->v->nblocks;
        for (uint32_t i = 1; i < x->inb && even; i++) even = i < have ? nth(f, b * x->inb + i) == c + i : !get(x, c + i);
        if (even && have < x->inb && !clusters(x, f, b * x->inb + have, c + have, x->inb - have)) return false; /* the rest of its last block is for it to grow into */
        uint64_t disk = even ? block_of(x, c) : ODD + x->nodd;
        if (!even) {
            if (x->nodd == x->codd) {
                const uint32_t cap = MAX(2 * x->codd, 256);
                uint32_t *a = kzalloc((size_t)cap * x->inb * 4);
                if (!a) return fail(x, "no memory");
                if (x->nodd) memcpy(a, x->odd, (size_t)x->nodd * x->inb * 4);
                kfree(x->odd), x->odd = a, x->codd = cap;
            }
            for (uint32_t i = 0; i < have; i++) x->odd[x->nodd * x->inb + i] = nth(f, b * x->inb + i);
            x->nodd++, n->odd = true;
        }
        if (!map_put(n, b, disk, 1)) return fail(x, "no memory");
    }
    return true;
}
static bool solid(Fat *x, Fi *f, uint32_t c, uint64_t *seen) /* exFAT: its clusters follow each other. In memory the table says so */
{
    const uint64_t n = UP(f->size, x->csize) / x->csize;
    uint64_t i = 0;
    for (; i < n && c + i >= 2 && c + i < x->nclusters + 2 && !(seen[(c + i) / 64] >> (c + i) % 64 & 1) && get(x, (uint32_t)(c + i)); i++) {
        seen[(c + i) / 64] |= 1ull << (c + i) % 64;
        ((uint32_t *)x->tab[(c + i) / 1024])[(c + i) % 1024] = i + 1 < n ? (uint32_t)(c + i + 1) : ~0u;
    }
    if (i < n) x->damaged = true;
    f->good = (uint32_t)i, f->solid = true;
    return !i || clusters(x, f, 0, c, i);
}
static bool zeroes(Fat *x, const Fi *f, uint64_t from) /* exFAT: a file's length, and how much of it has ever been written: the rest are zeroes, from now on on the disk as well */
{
    uint8_t *b = x->v->p->io;
    for (uint64_t at = from, k; at < f->size; at += k) {
        const uint32_t c = nth(f, (uint32_t)(at / x->csize)), in = (uint32_t)(at % x->csize), part = in % x->ssize;
        const uint64_t to = x->data0 + (uint64_t)(c - 2) * x->spc + in / x->ssize;
        k = part ? x->ssize - part : MIN(x->csize - in, MiB);
        if (!c || (part && !rw(x, to, 1, b, false))) return false;
        memset(b + part, 0, k);
        if (!rw(x, to, (uint32_t)((part + k) / x->ssize), b, true)) return false;
    }
    return true;
}
static uint64_t ex_time(const uint8_t *s, const uint8_t *odd, uint8_t zone)
{
    const int64_t quarters = zone & 0x80 ? (int8_t)(uint8_t)(zone << 1) / 2 : 0;
    return since(le16(s), le16(s + 2)) + (odd ? MIN(*odd, 199) * 10000000ull : 0) - (uint64_t)(quarters * 900 * 1000000000);
}
static bool see_ex(Load *l, Fat *x, Fi *d, uint64_t *ino, uint64_t *seen, const FatOptions *o) /* see_dir, for exFAT */
{
    Node *dir = by_ino(l, d->ino);
    Long *name = kmalloc(sizeof *name + 1100);
    bool ok = true, fixed = false;
    if (!name) return fail(x, "no memory");
    char *text = (char *)(name + 1);
    if (dir_len(x, d) > x->most * SLOT) return kfree(name), fail(x, "a directory too long");
    if (dir_len(x, d) && !dir_in(x, d)) return kfree(name), false;
    dir->dsize = 0;
    for (uint32_t i = 0, n; ok && d->buf && i < d->len / SLOT && d->buf[i * SLOT]; i += n) {
        const uint8_t *e = d->buf + i * SLOT, *st = e + SLOT;
        n = 1;
        if (!(e[0] & 0x80)) continue;
        if (e[0] == 0x83 && d == x->root) { /* what the volume is called */
            *name = (Long){.n = MIN(e[1], 11)};
            for (uint32_t c = 0; c < name->n; c++) name->w[c] = le16(e + 2 + 2 * c);
            text[long_said(name, text, 32)] = 0, strlcpy(l->v->p->super.label, text, 32);
        }
        if (e[0] == 0x85) {
            const uint32_t all = 1u + e[1], len = i + 1 < d->len / SLOT ? st[3] : 0, parts = 2 + (len + 14) / 15;
            bool sound = all >= 3 && all <= 19 && i + all <= d->len / SLOT && st[0] == 0xc0 && len && parts <= all;
            for (uint32_t k = 2; k < all && sound; k++) sound = k < parts ? e[k * SLOT] == 0xc1 : e[k * SLOT] & 0x80;
            if (sound) n = all; /* (the sum over it may be wrong: a power cut has left one of two sectors as it was, and what they say is right either way) */
        }
        dir->dsize += n;
        if (e[0] != 0x85) continue;
        *name = (Long){.n = n > 1 ? st[3] : 0};
        for (uint32_t c = 0; c < name->n; c++) name->w[c] = le16(e + (2 + c / 15) * SLOT + 2 + c % 15 * 2);
        const size_t len = long_said(name, text, 1100);
        if (!len || len > NAME_MAX || ent_find(dir, text, len)) continue; /* one that is no name here; or not whole, as it was being made or taken away: that is fsck's to see to */
        const bool isdir = le16(e + 4) & A_DIR;
        const uint64_t size = le64(st + 24), valid = isdir ? size : MIN(le64(st + 8), size);
        Fi *f = fi(x, ++*ino, true);
        Node *t = f ? ino_new(l, *ino, isdir ? S_IFDIR | (0777 & ~o->dmask) : S_IFREG | (0777 & ~o->fmask & (le16(e + 4) & A_RO ? 0555 : 0777))) : nullptr;
        Name *m = t ? name_new(x, d, text, len, f) : nullptr;
        Ent *ent = m ? ent_new(text, len) : nullptr;
        if (!ent) {
            ok = fail(x, "no memory");
            break;
        }
        m->slot = i, m->n = (uint8_t)n;
        f->mode = t->mode, f->size = size > (uint64_t)x->nclusters * x->csize ? x->damaged = true, 0 : size;
        t->mtime = f->mtime = ex_time(e + 12, e + 21, e[23]), t->ctime = f->mtime, t->atime = MAX(ex_time(e + 16, nullptr, e[24]), f->mtime);
        t->uid = o->uid, t->gid = o->gid;
        const uint32_t c = le32(st + 20);
        ok = !f->size || (st[1] & 2 ? solid(x, f, c, seen) : chain(x, f, c, seen));
        if (ok && !isdir) t->size = f->size, ok = blocks_in(l, x, t, f);
        if (ok && !isdir && valid < f->size) {
            if (x->v->b->ro || x->damaged) t->size = t->dsize = f->size = valid; /* (that much can be read) */
            else ok = zeroes(x, f, valid), ex_put(x, f), fixed = true;
        }
        if (isdir) f->size = 0;
        if (isdir && !f->n) x->damaged = true, ok = ok || !x->bad;
        ent_attach(dir, ent, t);
    }
    kfree(name);
    if (ok && fixed) ok = !x->v->b->flush(x->v->b) && dirs_out(x, &fixed);
    buf_off(x, d);
    return ok && !x->bad;
}
static bool whole(Fat *x, const Fi *f, uint8_t *to, uint64_t n) /* so many bytes of that, up to a sector's end */
{
    for (uint64_t at = 0, k; at < n; at += k) {
        const uint32_t c = nth(f, (uint32_t)(at / x->csize));
        k = MIN(x->csize, UP(n - at, x->ssize));
        if (!c || !rw(x, x->data0 + (uint64_t)(c - 2) * x->spc, (uint32_t)(k / x->ssize), to + at, false)) return fail(x, "what it needs to know of itself is not there");
    }
    return true;
}
static bool ex_load(Fat *x, uint64_t *seen) /* its map, and the capital letters: they are in the root directory */
{
    Fi *up = fi(x, ~0ull, true);
    if (!up || !(x->mapfi = fi(x, ~1ull, true)) || !dir_in(x, x->root)) return false;
    uint64_t nmap = 0, nup = 0;
    bool ok = true;
    for (uint32_t i = 0; ok && i < x->root->len / SLOT && x->root->buf[i * SLOT]; i++) {
        const uint8_t *e = x->root->buf + i * SLOT;
        if (e[0] == 0x81 && !nmap && !(e[1] & 1)) nmap = le64(e + 24), ok = chain(x, x->mapfi, le32(e + 20), seen);
        if (e[0] == 0x82 && !nup) nup = le64(e + 24), ok = chain(x, up, le32(e + 20), seen);
    }
    x->maplen = (x->nclusters + 7) / 8;
    if (ok && (nmap < x->maplen || !nup || nup > 2 * 65536 || nup % 2)) ok = fail(x, "what it needs to know of itself is not there");
    uint8_t *t = ok ? kmalloc(2 * 65536 + PAGE) : nullptr;
    if (!t || !(x->map = kzalloc(UP(x->maplen, PAGE))) || !(x->mapdirty = kzalloc(UP(x->maplen, PAGE) / 512)) || !(x->up = kmalloc(65536 * 2))) return kfree(t), fail(x, "no memory");
    ok = whole(x, x->mapfi, x->map, x->maplen) && whole(x, up, t, nup);
    for (uint32_t i = 0; i < 65536; i++) x->up[i] = (uint16_t)i;
    for (uint32_t i = 0, c = 0; ok && i < nup / 2 && c < 65536; i++) { /* 0xffff and a number: so many are their own */
        const uint16_t v = le16(t + 2 * i);
        if (v == 0xffff && i + 1 < nup / 2) c += le16(t + 2 * ++i);
        else x->up[c++] = v;
    }
    kfree(t);
    for (uint32_t c = 2; ok && c < x->nclusters + 2; c++) { /* the table may say anything of what is free, and nothing of what is in one piece */
        uint32_t *e = &((uint32_t *)x->tab[c / 1024])[c % 1024];
        if (!(x->map[(c - 2) / 8] >> (c - 2) % 8 & 1)) *e = 0;
        else if (!*e) *e = ~0u;
    }
    return ok;
}
static bool see_dir(Load *l, Fat *x, Fi *d, uint64_t *ino, uint64_t *seen, const FatOptions *o)
{
    Node *dir = by_ino(l, d->ino);
    Long name = {.left = ~0u};
    char *text = kmalloc(1100);
    if (!text) return fail(x, "no memory");
    if (dir_len(x, d) > DIR_MOST * SLOT) return kfree(text), fail(x, "a directory without an end");
    if (dir_len(x, d) && !dir_in(x, d)) return kfree(text), false;
    dir->dsize = d == x->root ? 0 : 2;
    bool ok = true;
    for (uint32_t i = 0; ok && d->buf && i < d->len / SLOT && d->buf[i * SLOT]; i++) {
        const uint8_t *e = d->buf + i * SLOT;
        if (e[0] == GONE) {
            name.left = ~0u;
            continue;
        }
        if ((e[11] & 0x3f) == A_LONG) {
            const uint32_t k = e[0] & 0x3f;
            if (e[0] & 0x40 && k && k <= 20) name = (Long){.left = k, .n = k * 13, .sum = e[13]};
            if (name.left != k || !k || name.sum != e[13]) name.left = ~0u;
            else {
                name.left--;
                for (uint32_t c = 0; c < 13; c++) name.w[(k - 1) * 13 + c] = le16(e + long_at[c]);
            }
            continue;
        }
        size_t len = !name.left && name.sum == sum_of(e) ? long_said(&name, text, 1100) : 0;
        const uint32_t slot = len && len <= NAME_MAX ? i - name.n / 13 : i;
        if (slot == i) len = short_said(e, text);
        name.left = ~0u;
        if (e[11] & A_LABEL) {
            if (d == x->root && !l->v->p->super.label[0]) memcpy(l->v->p->super.label, e, 11);
            dir->dsize += 1 + i - slot;
            continue;
        }
        if (d != x->root && (!memcmp(e, ".          ", 11) || !memcmp(e, "..         ", 11))) continue;
        if (!len || ent_find(dir, text, len)) { /* two of one name: the first counts */
            dir->dsize += 1 + i - slot;
            continue;
        }
        const bool isdir = e[11] & A_DIR;
        const uint32_t c = le16(e + 26) | (x->bits == 32 ? (uint32_t)le16(e + 20) << 16 : 0);
        Fi *f = fi(x, ++*ino, true);
        Node *n = f ? ino_new(l, *ino, isdir ? S_IFDIR | (0777 & ~o->dmask) : S_IFREG | (0777 & ~o->fmask & (e[11] & A_RO ? 0555 : 0777))) : nullptr;
        Name *m = n ? name_new(x, d, text, len, f) : nullptr;
        Ent *ent = m ? ent_new(text, len) : nullptr;
        if (!ent) return kfree(text), fail(x, "no memory");
        m->slot = slot, m->n = (uint8_t)(1 + i - slot), dir->dsize += slots(x, text, len);
        f->mode = n->mode, f->size = n->size = isdir ? 0 : le32(e + 28);
        f->mtime = n->mtime = n->ctime = since(le16(e + 22), le16(e + 24)), n->atime = MAX(since(0, le16(e + 18)), n->mtime);
        n->uid = o->uid, n->gid = o->gid;
        ok = chain(x, f, c, seen) && (isdir || blocks_in(l, x, n, f));
        if (isdir && !f->n) x->damaged = true, ok = ok || !x->bad;
        ent_attach(dir, ent, n);
    }
    kfree(text), buf_off(x, d);
    return ok && !x->bad;
}
static bool load(Load *l, Fat *x, const FatOptions *o)
{
    Vol *v = l->v;
    uint64_t *seen = kzalloc((x->nclusters + 2) / 8 + 16), ino = 1;
    Node *root = ino_new(l, 1, S_IFDIR | (0777 & ~o->dmask));
    if (!seen || !root || !(x->root = fi(x, 1, true))) return kfree(seen), fail(x, "no memory");
    root->uid = o->uid, root->gid = o->gid, root->mtime = root->ctime = root->atime = 0, x->root->mode = root->mode, v->root = root;
    bool ok = x->rootlen || chain(x, x->root, x->ex ? le32(x->boot + 96) : le32(x->boot + 44) & END, seen);
    if (ok && !x->rootlen && !x->root->n) ok = fail(x, "it has no root directory");
    if (ok && x->ex) ok = ex_load(x, seen) || fail(x, "no memory");
    for (uint64_t at = 1; ok && at <= ino; at++) { /* (their numbers follow each other: what is in a directory comes after it) */
        Fi *f = fi(x, at, false);
        if (f && TYPE(f) == S_IFDIR) ok = (x->ex ? see_ex : see_dir)(l, x, f, &ino, seen, o);
    }
    kfree(seen);
    return ok;
}
uint64_t fat_run(const Vol *v, uint64_t b, bool *used) /* from block b on: how many are like it */
{
    const Fat *x = v->p->f;
    uint64_t n = 0;
    for (; b + n < v->nblocks; n += x->clu) {
        const bool u = x->inb == 1 ? get(x, cluster_of(x, b + n)) : !all_free(x, b + n);
        if (!n) *used = u;
        else if (u != *used) break;
    }
    return n;
}
static const char *known_ex(Fat *x, const uint8_t *s)
{
    const Blk *b = x->v->b;
    const uint64_t total = le64(s + 72), n = le32(s + 92);
    if (s[108] < 9 || s[108] > 12 || s[109] > 25 - s[108]) return "its numbers make no sense";
    x->ex = true, x->bits = 32, x->ssize = 1u << s[108], x->spc = 1u << s[109], x->csize = x->ssize * x->spc, x->nfats = 1, x->most = 4 * DIR_MOST;
    x->fat0 = le32(s + 80), x->fatsz = le32(s + 84), x->data0 = le32(s + 88), x->nclusters = (uint32_t)n;
    if (x->ssize < b->block_size) return "its sectors are smaller than the disk's";
    if (x->csize > MiB) return "its clusters are larger than any known here";
    if (s[110] != 1 || s[105] != 1) return "an exFAT of a kind not known here";
    x->per = x->ssize / b->block_size;
    if (!n || n > 0x0ffffff4 || x->fat0 < 24 || x->fat0 + x->fatsz > x->data0 || x->data0 + n * x->spc > total || total * x->per > b->nblocks || (n + 2) * 4 > x->fatsz * x->ssize) return "its numbers make no sense";
    x->clu = MAX(x->csize / PAGE, 1), x->inb = MAX(PAGE / x->csize, 1);
    return nullptr;
}
static const char *known(Fat *x, const uint8_t *s)
{
    const Blk *b = x->v->b;
    if (exfat_is(s)) return known_ex(x, s);
    x->most = DIR_MOST;
    const uint32_t reserved = le16(s + 14), roots = le16(s + 17);
    const uint64_t total = le16(s + 19) ? le16(s + 19) : le32(s + 32);
    x->ssize = le16(s + 11), x->spc = s[13], x->nfats = s[16], x->fatsz = le16(s + 22) ? le16(s + 22) : le32(s + 36);
    if (x->ssize < b->block_size) return "its sectors are smaller than the disk's";
    x->per = x->ssize / b->block_size, x->csize = x->spc * x->ssize;
    x->fat0 = reserved, x->root0 = reserved + x->nfats * x->fatsz, x->data0 = x->root0 + UP(roots * SLOT, x->ssize) / x->ssize;
    if (!x->fatsz || total <= x->data0 || total * x->per > b->nblocks || x->csize > 256 * KiB) return "its numbers make no sense";
    const uint64_t n = (total - x->data0) / x->spc;
    x->bits = !le16(s + 22) ? 32 : n < 4085 ? 12 : 16;
    if (!n || n > 0x0ffffff4 || (x->bits == 32) != !roots) return "its numbers make no sense";
    if ((n + 2) * (uint32_t)x->bits / 8 > x->fatsz * x->ssize) return "its table is too short";
    if (x->bits == 32 && le16(s + 40) & 0x80) return "it has only one table that counts";
    if (x->bits == 32 && le16(s + 42)) return "a FAT32 of a version not known here";
    x->nclusters = (uint32_t)n, x->rootlen = roots * SLOT, x->info = x->bits == 32 && le16(s + 48) && le16(s + 48) < reserved ? le16(s + 48) : 0;
    x->clu = MAX(x->csize / PAGE, 1), x->inb = MAX(PAGE / x->csize, 1);
    if (x->rootlen % x->ssize) return "its numbers make no sense";
    return nullptr;
}
Fat *fat_open(Load *l, const uint8_t *first, const FatOptions *o, const char **bad)
{
    Vol *v = l->v;
    Fat *x = kzalloc(sizeof *x);
    *bad = "no memory";
    if (!x) return nullptr;
    x->v = v;
    if ((*bad = known(x, first))) return fat_free(x), nullptr;
    *bad = "no memory";
    const uint32_t pers = PAGE / x->ssize;
    x->ntab = (uint32_t)(UP((((uint64_t)x->nclusters + 2) * (uint32_t)x->bits + 7) / 8 + 1, PAGE) / PAGE);
    if (!(x->boot = kmalloc(PAGE)) || !(x->tab = kzalloc(x->ntab * sizeof *x->tab)) || !(x->tabdirty = kzalloc(x->ntab))) return fat_free(x), nullptr;
    memcpy(x->boot, first, x->ssize);
    bool ok = true;
    for (uint32_t i = 0; ok && i < x->ntab; i += 256) {
        const uint32_t n = MIN(x->ntab - i, 256);
        const uint64_t at = (uint64_t)i * pers;
        memset(v->p->io, 0, MiB);
        ok = at >= x->fatsz || rw(x, x->fat0 + at, (uint32_t)MIN(n * pers, x->fatsz - at), v->p->io, false);
        for (uint32_t k = 0; ok && k < n; k++) {
            uint64_t pa = page_alloc(0);
            if (!pa) ok = fail(x, "no memory");
            else memcpy(x->tab[i + k] = P2V(pa), v->p->io + k * PAGE, PAGE);
        }
    }
    v->p->f = x; /* (names are compared as here from now on) */
    v->clu = x->clu, v->nblocks = x->inb == 1 ? ((uint64_t)x->nclusters + 1) * x->clu : 1 + x->nclusters / x->inb;
    v->lba0 = x->data0 * x->per - x->clu * (PAGE / v->b->block_size); /* (block 0 is nowhere: it can lie before the disk's beginning) */
    if (!x->ex) memcpy(v->p->super.label, first + (x->bits == 32 ? 71 : 43), 11);
    if (!x->ex && (first[x->bits == 32 ? 66 : 38] != 0x29 || !memcmp(v->p->super.label, "NO NAME", 7))) memset(v->p->super.label, 0, 12);
    ok = ok && load(l, x, o);
    char *label = v->p->super.label;
    for (int i = x->ex ? 0 : 11; i-- && (label[i] == ' ' || !label[i]);) label[i] = 0;
    if (!ok) return *bad = x->bad, v->p->f = nullptr, fat_free(x), nullptr;
    const char *fsck = x->ex ? "fsck.exfat" : "fsck.fat";
    if (x->ex ? x->boot[106] & 2 : x->boot[x->bits == 32 ? 0x41 : 0x25] & 1) kprintf("%s: it was not unmounted the last time: %s should look at it\n", v->name, fsck);
    if (x->damaged) kprintf("%s: there is damage in it, so nothing is written to it: %s should look at it\n", v->name, fsck);
    return *bad = nullptr, x;
}
bool fat_damaged(const Vol *v) { return v->p->f->damaged; }
void fat_free(Fat *x)
{
    for (uint32_t h = 0; h < countof(x->names); h++)
        for (Name *e; (e = x->names[h]);) x->names[h] = e->hnext, kfree(e);
    for (uint32_t h = 0; h < countof(x->hash); h++)
        while (x->hash[h]) fi_free(x, x->hash[h]);
    for (uint32_t i = 0; x->tab && i < x->ntab; i++)
        if (x->tab[i]) page_free(V2P(x->tab[i]), 0);
    kfree(x->map), kfree(x->mapdirty), kfree(x->up);
    kfree(x->tab), kfree(x->tabdirty), kfree(x->boot), kfree(x->odd), kfree(x->over.a), kfree(x);
}
bool fat_adds_up(Vol *v, uint64_t nfree) /* the table says the same of what is free */
{
    uint64_t n = 0;
    bool used;
    for (uint64_t b = v->clu, k; b < v->nblocks; b += k) k = fat_run(v, b, &used), n += used ? 0 : k;
    /* (what a file does not have of its last block is free in the table and nobody's to have, so that whole blocks are what is counted) */
    if (n != nfree) kprintf("%s: %lu blocks free, the table has %lu\n", v->name, nfree, n);
    return n == nfree;
}
