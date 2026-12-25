/* Disks that are made of pieces of others, by a table: Linux's "device mapper", as far as LVM needs it for volumes that are simply somewhere ("linear") or
   spread over several disks ("striped"). Programs make them through /dev/mapper/control. Not here: what copies or changes the data on the way (mirrors,
   snapshots, thin volumes). What is enciphered ("crypt") crypt.c sees to.

   Ubuntu's installer puts "/" on such a volume, and there is no program yet to find it when "/" is wanted. So the kernel reads LVM's description itself when it
   starts (`lvm_look`), and makes what vgchange would make, under the same names, so that it finds them made. It writes nothing of that description. */
#include "fs.h"
#include "dm.h"

enum { SECTOR = 512, MAJOR = 253, STRIPES = 64, NAME = 128, UUID = 129 };
enum { LINEAR, STRIPED, CRYPT, NOTHING /* zeroes */, BROKEN };
static const char *const kinds[] = {"linear", "striped", "crypt", "zero", "error"};
static bool within(const char *s, char c, size_t n)
{
    while (n && *s != c) s++, n--;
    return n;
}
typedef struct {
    Blk *b;
    uint64_t off; /* (all in sectors of 512 bytes) */
} Leg;
typedef struct {
    uint64_t start, len;
    uint32_t kind, n, chunk;
    Leg *leg;
    Crypt *crypt;
} Run;
typedef struct {
    uint32_t n, bs;
    bool ro;
    Run r[];
} Table;
typedef struct Dm {
    Blk blk, *top; /* top: as what everybody has it (part.c) */
    struct Dm *next;
    uint32_t minor, events;
    char name[NAME], uuid[UUID];
    Table *live, *new;
    bool suspended, found; /* found: by lvm_look; */
    char vg[NAME], lv[NAME]; /* which has links to it in /dev */
    RwLock lock; /* for reading: something is under way */
    Spin wait_lock;
    WaitQ wait;
} Dm;
static Dm *all;
static Mutex dms; /* them, their names and `new`; before part.c's */

/* ---- tables ---- */

static void table_free(Table *t)
{
    for (uint32_t i = 0; t && i < t->n; i++) {
        for (uint32_t k = 0; t->r[i].leg && k < t->r[i].n; k++)
            if (t->r[i].leg[k].b) part_leave(t->r[i].leg[k].b, TAKE_UNDER), part_put(t->r[i].leg[k].b);
        kfree(t->r[i].leg), crypt_free(t->r[i].crypt);
    }
    kfree(t);
}
static const Run *run_at(const Table *t, uint64_t s)
{
    uint32_t lo = 0, hi = t ? t->n : 0;
    while (lo < hi) {
        const uint32_t m = (lo + hi) / 2;
        if (t->r[m].start + t->r[m].len <= s) lo = m + 1;
        else hi = m;
    }
    return t && lo < t->n ? &t->r[lo] : nullptr;
}
static Blk *place(const Table *t, uint64_t s, uint64_t *n, uint64_t *at, const Run **run) /* where sector s is, and how many of *n follow it there; by which row (or null). null: nowhere */
{
    const Run *r = run_at(t, s);
    *run = r;
    if (!r) return nullptr;
    uint64_t in = s - r->start, left = r->len - in;
    const Leg *l = r->leg;
    if (r->kind == STRIPED) {
        const uint64_t chunk = in / r->chunk, o = in % r->chunk;
        l = &r->leg[chunk % r->n], in = chunk / r->n * r->chunk + o, left = r->chunk - o;
    }
    *n = MIN(*n, left);
    if (r->kind > CRYPT) return nullptr;
    return *at = l->off + in, l->b;
}
static bool depends(const Blk *b, const Dm *on, int deep);
static bool table_on(const Table *t, const Dm *d, int deep)
{
    for (uint32_t i = 0; t && i < t->n; i++)
        for (uint32_t k = 0; k < t->r[i].n; k++)
            if (depends(t->r[i].leg[k].b, d, deep)) return true;
    return false;
}
static bool depends(const Blk *b, const Dm *on, int deep) /* (dms) is that disk made of this one? Or of too many on top of each other */
{
    for (const Dm *d = all; b && d; d = d->next) {
        int index;
        uint64_t start;
        if (part_whole(b, &index, &start) == &d->blk) return d == on || deep > 8 || table_on(d->live, on, deep + 1) || table_on(d->new, on, deep + 1);
    }
    return false;
}
static const char *number(const char *s, uint64_t *v) /* null: there is none */
{
    while (*s == ' ') s++;
    if (*s < '0' || *s > '9') return nullptr;
    for (*v = 0; *s >= '0' && *s <= '9'; s++) *v = *v * 10 + (uint64_t)(*s - '0');
    return *s && *s != ' ' && *s != ':' ? nullptr : s;
}
static const char *leg_of(const char *s, Leg *l, long *err) /* "MAJOR:MINOR OFFSET", or a path in its place */
{
    uint64_t major, minor;
    while (*s == ' ') s++;
    if (*s == '/') {
        char path[256];
        size_t n = 0;
        while (s[n] && s[n] != ' ' && n < sizeof path - 1) path[n] = s[n], n++;
        path[n] = 0, s += n;
        Node *f;
        if ((*err = node_local(this_thread()->proc, path, false, &f))) return nullptr;
        if ((f->mode & S_IFMT) == S_IFBLK) l->b = part_get(f->rdev);
        node_put(f);
    } else if ((s = number(s, &major)) && *s == ':' && (s = number(s + 1, &minor)))
        l->b = part_get(DEV(major, minor));
    if (s && !l->b) *err = -ENXIO;
    if (l->b && !part_take(l->b, TAKE_UNDER)) part_put(l->b), l->b = nullptr, *err = -EBUSY;
    return l->b && s ? number(s, &l->off) : nullptr;
}
static long run_set(Run *r, const char *kind, const char *s) /* its start and length are there */
{
    long err = -EINVAL;
    uint64_t n = 1, chunk = r->len;
    r->kind = 0;
    while (r->kind < countof(kinds) && strcmp(kinds[r->kind], kind)) r->kind++;
    if (r->kind > CRYPT) return r->kind < countof(kinds) ? 0 : err;
    if (r->kind == CRYPT && !(r->crypt = crypt_new(&s, &err))) return err;
    if (r->kind == STRIPED && (!(s = number(s, &n)) || !(s = number(s, &chunk)))) return err;
    if (!n || n > STRIPES || !chunk || chunk > 1u << 30 || (r->kind == STRIPED && (chunk % (PAGE / SECTOR) || r->len % n || r->len / n % chunk))) {
        if (r->kind == STRIPED) return err;
    }
    if (!(r->leg = kzalloc(n * sizeof *r->leg))) return -ENOMEM;
    r->n = (uint32_t)n, r->chunk = (uint32_t)MIN(chunk, 1u << 30);
    for (uint32_t i = 0; i < n; i++) {
        Leg *l = &r->leg[i];
        if (!(s = leg_of(s, l, &err))) return err;
        const uint64_t per = l->b->block_size / SECTOR, has = l->b->nblocks * per;
        if (l->off % per || r->len % per || r->start % per || r->len / n > has || l->off > has - r->len / n) return -EINVAL;
    }
    if (r->kind == CRYPT) {
        if ((err = crypt_more(r->crypt, s))) return err;
        const uint32_t each = crypt_sector(r->crypt) / SECTOR;
        if (r->leg->off % each || r->len % each || r->start % each) return -EINVAL;
    }
    return 0;
}

/* ---- as a disk ---- */

static const Table *hold(Dm *d) /* the table, which stays until rw_unlock */
{
    for (;;) {
        rw_lock(&d->lock, false);
        if (!d->suspended) return d->live;
        rw_unlock(&d->lock);
        uint64_t f = spin_lock(&d->wait_lock);
        while (d->suspended) wq_sleep(&d->wait, &d->wait_lock);
        spin_unlock(&d->wait_lock, f);
    }
}
static bool ciphered(const Run *r, Blk *b, uint64_t s /* in the row */, uint64_t at, uint64_t n, char *buf, bool write) /* (in, what is written: a piece at a time, in memory of our own) */
{
    enum { MOST = 64 * KiB / SECTOR };
    const uint32_t per = b->block_size / SECTOR;
    if (!write) return !b->rw(b, at / per, (uint32_t)(n / per), buf, false) && (crypt_run(r->crypt, s, (uint8_t *)buf, (uint8_t *)buf, n * SECTOR, false), true);
    unsigned order = 4;
    uint64_t pa;
    while (!(pa = page_alloc(order)))
        if (!order--) return false;
    bool ok = true;
    for (uint64_t k; n && ok; s += k, at += k, n -= k, buf += k * SECTOR) {
        k = MIN(n, (PAGE << order) / SECTOR);
        crypt_run(r->crypt, s, (uint8_t *)buf, P2V(pa), k * SECTOR, true);
        ok = !b->rw(b, at / per, (uint32_t)(k / per), P2V(pa), true);
    }
    return page_free(pa, order), ok;
}
static bool ciphered_pages(const Run *r, Blk *b, uint64_t s, uint64_t at, const uint64_t *pa, uint32_t n, bool write)
{
    const uint32_t per = b->block_size / SECTOR;
    if (!write) {
        if (b->pages(b, at / per, pa, n, false)) return false;
        for (uint32_t i = 0; i < n; i++) crypt_run(r->crypt, s + i * (PAGE / SECTOR), P2V(pa[i]), P2V(pa[i]), PAGE, false);
        return true;
    }
    const uint64_t lpa = page_alloc(0);
    uint64_t *list = lpa ? P2V(lpa) : nullptr;
    bool ok = list;
    for (uint32_t done = 0, k; ok && done < n; done += k) {
        for (k = 0; k < 32 && done + k < n && (list[k] = page_alloc(0)); k++) crypt_run(r->crypt, s + (done + k) * (PAGE / SECTOR), P2V(pa[done + k]), P2V(list[k]), PAGE, true);
        ok = k && !b->pages(b, (at + done * (PAGE / SECTOR)) / per, list, k, true);
        for (uint32_t i = 0; i < k; i++) page_free(list[i], 0);
    }
    if (lpa) page_free(lpa, 0);
    return ok;
}
static bool move(const Table *t, uint64_t s, uint64_t n, char *buf, bool write)
{
    for (uint64_t k, at; n; s += k, n -= k, buf += k * SECTOR) {
        const Run *run;
        k = n;
        Blk *b = place(t, s, &k, &at, &run);
        if (b) {
            const uint32_t per = b->block_size / SECTOR;
            if (at % per || k % per || (run->crypt ? !ciphered(run, b, s - run->start, at, k, buf, write) : b->rw(b, at / per, (uint32_t)(k / per), buf, write))) return false;
        } else if (!run || run->kind == BROKEN) return false;
        else if (!write) memset(buf, 0, k * SECTOR);
    }
    return true;
}
static int dm_rw(Blk *b, uint64_t lba, uint32_t n, void *buf, bool write)
{
    Dm *d = b->dev;
    const Table *t = hold(d);
    const uint32_t per = b->block_size / SECTOR;
    const bool ok = !(write && b->ro) && move(t, lba * per, (uint64_t)n * per, buf, write);
    rw_unlock(&d->lock);
    return ok ? 0 : -1;
}
static int dm_pages(Blk *b, uint64_t lba, const uint64_t *pa, uint32_t n, bool write)
{
    enum { PER = PAGE / SECTOR };
    Dm *d = b->dev;
    const Table *t = hold(d);
    uint64_t s = lba * (b->block_size / SECTOR), at;
    bool ok = !(write && b->ro);
    for (uint32_t k; n && ok; s += (uint64_t)k * PER, pa += k, n -= k) {
        uint64_t some = (uint64_t)n * PER;
        const Run *run;
        Blk *on = place(t, s, &some, &at, &run);
        k = (uint32_t)(some / PER);
        if (on && k) ok = !(at % (on->block_size / SECTOR)) && (run->crypt ? ciphered_pages(run, on, s - run->start, at, pa, k, write) : !on->pages(on, at / (on->block_size / SECTOR), pa, k, write));
        else k = 1, ok = move(t, s, PER, P2V(*pa), write); /* (a page that is in two places, or none at all) */
    }
    rw_unlock(&d->lock);
    return ok ? 0 : -1;
}
static bool dm_begin(Blk *b, uint64_t lba, const uint64_t *pa, uint32_t n, bool write, BlkIo *io)
{
    Dm *d = b->dev;
    if ((write && b->ro) || !rw_try(&d->lock, false)) return false;
    uint64_t want = (uint64_t)n * (PAGE / SECTOR), some = want, at;
    const Run *run;
    Blk *on = d->suspended ? nullptr : place(d->live, lba * (b->block_size / SECTOR), &some, &at, &run);
    const bool ok = on && !run->crypt && some == want && !(at % (on->block_size / SECTOR)) && on->begin(on, at / (on->block_size / SECTOR), pa, n, write, io);
    rw_unlock(&d->lock);
    return ok;
}
static int dm_flush(Blk *b)
{
    Dm *d = b->dev;
    int r = 0;
    const Table *t = hold(d);
    const Blk *last = nullptr;
    for (uint32_t i = 0; t && i < t->n; i++)
        for (uint32_t k = 0; k < t->r[i].n; k++) {
            Blk *on = t->r[i].leg[k].b;
            if (on != last) r |= on->flush(on);
            last = on;
        }
    rw_unlock(&d->lock);
    return r;
}
static int dm_trim(Blk *b, const BlkRun *r, uint32_t n)
{
    Dm *d = b->dev;
    const uint32_t per = b->block_size / SECTOR;
    int e = 0;
    const Table *t = hold(d);
    for (uint32_t i = 0; i < n && !e; i++)
        for (uint64_t s = r[i].start * per, left = r[i].count * per, k, at; left && !e; s += k, left -= k) {
            const Run *run;
            k = left;
            Blk *on = place(t, s, &k, &at, &run);
            const uint32_t p = on ? on->block_size / SECTOR : 1;
            if (on && on->trim && at % p + k % p == 0) e = on->trim(on, &(BlkRun){at / p, k / p}, 1);
        }
    rw_unlock(&d->lock);
    return e;
}

/* ---- them ---- */

static Dm *find(const char *name, const char *uuid, uint64_t dev) /* (dms) */
{
    Dm *d = all;
    while (d && !(uuid[0] ? !strcmp(d->uuid, uuid) : name[0] ? !strcmp(d->name, name) : dev && DEV(MAJOR, d->minor) == dev)) d = d->next;
    return d;
}
static void tell(const Dm *d) /* what /sys says of it */
{
    char t[UUID + 2];
    ksnprintf(t, sizeof t, "%s\n", d->name), sys_disk_text(d->top, "dm", "name", t);
    ksnprintf(t, sizeof t, "%s\n", d->uuid), sys_disk_text(d->top, "dm", "uuid", t);
    sys_disk_text(d->top, "dm", "suspended", d->suspended ? "1\n" : "0\n");
}
static void holds(const Dm *d, const Table *t, bool on)
{
    for (uint32_t i = 0; t && i < t->n; i++)
        for (uint32_t k = 0; k < t->r[i].n; k++) sys_disk_holds(d->top, t->r[i].leg[k].b, on);
}
static Dm *make(const char *name, const char *uuid, uint32_t minor, long *err) /* (dms) minor ~0: any */
{
    Dm *d = kzalloc(sizeof *d);
    *err = -ENOMEM;
    if (!d) return nullptr;
    d->minor = minor == ~0u ? 0 : minor;
    for (const Dm *o = all; o;) /* the lowest that is free */
        if (o->minor != d->minor) o = o->next;
        else if (minor != ~0u) return *err = -EBUSY, kfree(d), nullptr;
        else d->minor++, o = all;
    strlcpy(d->name, name, sizeof d->name), strlcpy(d->uuid, uuid, sizeof d->uuid);
    d->blk = (Blk){.block_size = SECTOR, .rw = dm_rw, .pages = dm_pages, .begin = dm_begin, .flush = dm_flush, .dev = d};
    ksnprintf(d->blk.name, sizeof d->blk.name, "dm-%u", d->minor);
    if (!(d->top = disk_new(&d->blk, DEV(MAJOR, d->minor)))) return kfree(d), nullptr;
    Dm **at = &all;
    while (*at) at = &(*at)->next;
    *at = d;
    return *err = 0, d;
}
static void pause(Dm *d) /* what is under way ends, and nothing else begins */
{
    rw_lock(&d->lock, true);
    d->suspended = true;
    rw_unlock(&d->lock);
}
static void go(Dm *d) /* (dms) with the new table, if there is one */
{
    Table *was = nullptr;
    rw_lock(&d->lock, true);
    if (d->new) {
        was = d->live, d->live = d->new, d->new = nullptr;
        const Table *t = d->live;
        const Run *last = &t->r[t->n - 1];
        uint32_t unit = 1;
        bool trims = true;
        for (uint32_t i = 0; i < t->n; i++)
            for (uint32_t k = 0; k < t->r[i].n; k++) {
                const Blk *b = t->r[i].leg[k].b;
                trims &= !!b->trim && (!t->r[i].crypt || crypt_discards(t->r[i].crypt)), unit = MAX(unit, b->trim_unit * (b->block_size / SECTOR));
            }
        d->blk.block_size = t->bs, d->blk.nblocks = (last->start + last->len) / (t->bs / SECTOR), d->blk.ro = t->ro;
        d->blk.trim = trims ? dm_trim : nullptr, d->blk.trim_unit = MAX(unit / (t->bs / SECTOR), 1);
    }
    uint64_t f = spin_lock(&d->wait_lock);
    d->suspended = false;
    wq_wake(&d->wait, ALL);
    spin_unlock(&d->wait_lock, f);
    rw_unlock(&d->lock);
    disk_size(d->top);
    if (was) holds(d, was, false);
    holds(d, d->live, true), table_free(was);
}
static Table *table_new(uint32_t n, bool ro)
{
    Table *t = kzalloc(sizeof *t + n * sizeof t->r[0]);
    if (t) t->ro = ro, t->bs = SECTOR;
    return t;
}
static long table_done(Table *t) /* does it hang together? */
{
    uint64_t at = 0;
    for (uint32_t i = 0; i < t->n; i++) {
        if (t->r[i].start != at || !t->r[i].len) return -EINVAL;
        at += t->r[i].len;
        for (uint32_t k = 0; k < t->r[i].n; k++) {
            t->bs = MAX(t->bs, t->r[i].leg[k].b->block_size);
            if (t->r[i].crypt) t->bs = MAX(t->bs, crypt_sector(t->r[i].crypt));
            if (t->r[i].leg[k].b->ro && !t->ro) return -EACCES;
        }
    }
    for (uint32_t i = 0; i < t->n; i++)
        if (t->r[i].start % (t->bs / SECTOR)) return -EINVAL;
    return t->n && !(at % (t->bs / SECTOR)) ? 0 : -EINVAL;
}

/* ---- /dev/mapper/control ---- */

typedef struct {
    uint32_t version[3], size, start, count;
    int32_t open;
    uint32_t flags, event, pad;
    uint64_t dev;
    char name[NAME], uuid[UUID], rest[7];
} Head;
typedef struct {
    uint64_t start, len;
    int32_t status;
    uint32_t next;
    char kind[16];
} Spec;
enum { READONLY = 1, SUSPEND = 2, PERSISTENT = 8, WANT_TABLE = 0x10, ACTIVE = 0x20, INACTIVE = 0x40, FULL = 0x100, OF_NEW = 0x1000, TOLD = 0x2000, IS_UUID = 0x4000 };
enum { VERSION, REMOVE_ALL, LIST, CREATE, REMOVE, RENAME, SUSPENDS, STATUS, WAIT, LOAD, CLEAR, DEPS, TABLE, VERSIONS, MESSAGE, GEOMETRY };
typedef struct { /* what goes back */
    char *t;
    size_t n, cap;
    bool full;
} Out;
static void *room(Out *o, size_t n) /* aligned, zeroed; null: it does not go in */
{
    const size_t at = UP(o->n, 8);
    if (o->full || at + n > o->cap) return o->full = true, nullptr;
    memset(o->t + o->n, 0, at + n - o->n), o->n = at + n;
    return o->t + at;
}
static void says(const Dm *d, Head *h) /* (dms) */
{
    const Table *t = h->flags & OF_NEW ? d->new : d->live;
    h->flags &= ~(uint32_t)(READONLY | SUSPEND | ACTIVE | INACTIVE);
    h->flags |= (d->suspended ? SUSPEND : 0) | (d->live ? ACTIVE : 0) | (d->new ? INACTIVE : 0) | (t && t->ro ? READONLY : 0);
    h->count = t ? t->n : 0, h->open = part_users(d->top), h->event = d->events, h->dev = DEV(MAJOR, d->minor);
    strlcpy(h->name, d->name, sizeof h->name), strlcpy(h->uuid, d->uuid, sizeof h->uuid);
}
static long load(Dm *d, const Head *h, const char *in, size_t n) /* (dms) */
{
    if (!h->count || h->count > 4096) return -EINVAL;
    Table *t = table_new(h->count, h->flags & READONLY);
    long r = t ? 0 : -ENOMEM;
    size_t at = 0;
    for (uint32_t i = 0; i < h->count && !r; i++) {
        Spec s;
        if (at > n || n - at <= sizeof s) r = -EINVAL;
        if (r) break;
        memcpy(&s, in + at, sizeof s), s.kind[15] = 0;
        const char *text = in + at + sizeof s;
        if (!within(text, 0, n - at - sizeof s)) r = -EINVAL;
        t->r[i].start = s.start, t->r[i].len = s.len, t->n = i + 1;
        if (!r) r = run_set(&t->r[i], s.kind, text);
        if (i + 1 < h->count && (s.next < sizeof s || s.next > n)) r = r ? r : -EINVAL;
        at += s.next;
    }
    if (!r) r = table_done(t);
    if (!r && table_on(t, d, 0)) r = -ELOOP;
    if (r) return table_free(t), r;
    table_free(d->new), d->new = t;
    return 0;
}
static void table_text(const Table *t, bool table, Out *o)
{
    for (uint32_t i = 0; t && i < t->n; i++) {
        const Run *r = &t->r[i];
        char x[STRIPES * 32 + 64] = "";
        size_t n = 0;
        if (r->kind == STRIPED) n = (size_t)(table ? ksnprintf(x, sizeof x, "%u %u ", r->n, r->chunk) : ksnprintf(x, sizeof x, "%u ", r->n));
        if (r->crypt && table) n = crypt_text(r->crypt, x, sizeof x, false);
        for (uint32_t k = 0; k < r->n && (table || r->kind == STRIPED); k++) {
            const uint64_t dev = part_rdev(r->leg[k].b);
            n += (size_t)ksnprintf(x + n, sizeof x - n, table ? "%u:%u %lu " : "%u:%u ", (unsigned)(dev >> 8 & 0xfff), (unsigned)((dev & 0xff) | (dev >> 12 & 0xfff00)), r->leg[k].off);
        }
        if (r->crypt && table) n += crypt_text(r->crypt, x + n, sizeof x - n, true);
        if (r->kind == STRIPED && !table) {
            n += (size_t)ksnprintf(x + n, sizeof x - n, "1 ");
            for (uint32_t k = 0; k < r->n; k++) x[n++] = 'A';
            x[n++] = ' ';
        }
        if (n) x[--n] = 0;
        Spec *s = room(o, sizeof *s + n + 1);
        if (!s) return;
        s->start = r->start, s->len = r->len, strlcpy(s->kind, kinds[r->kind], sizeof s->kind);
        memcpy(s + 1, x, n + 1), s->next = (uint32_t)UP(o->n, 8);
    }
}
static void links(const Dm *d, bool on) /* those that the kernel made; what udev makes is its own affair */
{
    if (!d->found) return;
    char to[24];
    ksnprintf(to, sizeof to, "../%s", d->blk.name);
    dev_link("mapper", d->name, to, on), dev_link(d->vg, d->lv, to, on);
}
static long gone(Dm *d, uint32_t cookie) /* (dms) */
{
    char more[32] = "";
    if (cookie) ksnprintf(more, sizeof more, "DM_COOKIE=%u\n", cookie);
    if (part_users(d->top)) return -EBUSY;
    holds(d, d->live, false);
    if (!disk_gone(d->top, more)) return holds(d, d->live, true), -EBUSY;
    links(d, false);
    Dm **at = &all;
    while (*at != d) at = &(*at)->next;
    *at = d->next;
    table_free(d->live), table_free(d->new), kfree(d);
    return 0;
}
static long command(uint32_t nr, Head *h, const char *in, size_t n, Out *o) /* (dms) */
{
    const uint32_t cookie = h->event;
    Dm *d = nr == VERSION || nr == LIST || nr == VERSIONS || nr == REMOVE_ALL || nr == CREATE ? nullptr : find(h->name, h->uuid, h->dev);
    char more[32];
    long r = 0;
    ksnprintf(more, sizeof more, "DM_COOKIE=%u\n", cookie);
    switch (nr) {
    case VERSION: return 0;
    case REMOVE_ALL:
        for (bool some = true; some;) {
            some = false;
            for (Dm *k = all, *next; k; k = next) next = k->next, some |= !gone(k, 0);
        }
        return 0;
    case LIST: {
        uint32_t *last = nullptr;
        size_t from = 0;
        for (const Dm *k = all; k; k = k->next) {
            char *e = room(o, 12 + strlen(k->name) + 1);
            if (!e) return 0;
            if (last) *last = (uint32_t)((size_t)(e - o->t) - from);
            from = (size_t)(e - o->t), last = (uint32_t *)(void *)(e + 8);
            memcpy(e, &(uint64_t){DEV(MAJOR, k->minor)}, 8), memcpy(e + 12, k->name, strlen(k->name));
        }
        if (!last) room(o, 16);
        return 0;
    }
    case VERSIONS: {
        uint32_t *last = nullptr;
        for (unsigned i = 0; i < countof(kinds); i++) {
            if (i == CRYPT && !crypt_can()) continue;
            uint32_t *e = room(o, 16 + strlen(kinds[i]) + 1);
            if (!e) return 0;
            if (last) *last = (uint32_t)((char *)e - (char *)last);
            last = e, e[1] = 1, e[2] = i == CRYPT ? 17 : 6 /* since when they can do what they can */, memcpy(e + 4, kinds[i], strlen(kinds[i]));
        }
        return 0;
    }
    case CREATE:
        if (!h->name[0] || within(h->name, '/', strlen(h->name))) return -EINVAL;
        if (find(h->name, "", 0) || (h->uuid[0] && find("", h->uuid, 0))) return -EBUSY;
        if (!(d = make(h->name, h->uuid, h->flags & PERSISTENT ? (uint32_t)((h->dev & 0xff) | (h->dev >> 12 & 0xfff00)) : ~0u, &r))) return r;
        return tell(d), says(d, h), 0;
    }
    if (!d) return -ENXIO;
    switch (nr) {
    case REMOVE:
        if (!(r = gone(d, cookie))) h->flags |= cookie ? TOLD : 0;
        return r;
    case RENAME: { /* or a uuid, for one that has none */
        if (!n || !within(in, 0, n) || !*in || strlen(in) >= (h->flags & IS_UUID ? UUID : NAME)) return -EINVAL;
        if (h->flags & IS_UUID) {
            if (d->uuid[0]) return -EINVAL;
            if (find("", in, 0)) return -EBUSY;
            strlcpy(d->uuid, in, sizeof d->uuid);
        } else {
            if (within(in, '/', strlen(in))) return -EINVAL;
            if (find(in, "", 0)) return -EBUSY;
            links(d, false), d->found = false, strlcpy(d->name, in, sizeof d->name);
        }
        tell(d), sys_disk_event(d->top, cookie ? more : "");
        h->flags |= cookie ? TOLD : 0;
        break;
    }
    case SUSPENDS:
        if (h->flags & SUSPEND) {
            if (!d->suspended) pause(d);
        } else {
            if (!d->live && !d->new) return -EINVAL;
            go(d), sys_disk_event(d->top, cookie ? more : "");
            h->flags |= cookie ? TOLD : 0;
        }
        tell(d);
        break;
    case STATUS: break;
    case LOAD: r = load(d, h, in, n); break;
    case CLEAR: table_free(d->new), d->new = nullptr; break;
    case DEPS: {
        const Table *t = h->flags & OF_NEW ? d->new : d->live;
        uint32_t *e = room(o, 8), count = 0;
        for (uint32_t i = 0; t && i < t->n; i++)
            for (uint32_t k = 0; k < t->r[i].n; k++) {
                const uint64_t dev = part_rdev(t->r[i].leg[k].b);
                uint32_t j = 0;
                while (j < count && ((uint64_t *)(void *)(e + 2))[j] != dev) j++;
                uint64_t *to = j < count ? nullptr : room(o, 8);
                if (to) *to = dev, count++;
            }
        if (e) *e = count;
        break;
    }
    case TABLE: table_text(h->flags & OF_NEW ? d->new : d->live, h->flags & WANT_TABLE, o); break;
    case GEOMETRY: break;
    default: return -EINVAL;
    }
    if (!r) says(d, h);
    return r;
}
static long dm_ioctl(File *, uint64_t what, uint64_t arg)
{
    enum { DATA = 305 /* where Linux's structure has it */, MOST = 1 << 20 };
    static const uint32_t version[3] = {4, 27, 0};
    const uint32_t nr = what & 0xff;
    Head h;
    if ((what >> 8 & 0xff) != 0xfd) return -ENOTTY;
    if (!can(CAP_SYS_ADMIN)) return -EACCES;
    if (nr > GEOMETRY) return -ENOTTY;
    if (copy_in(&h, arg, sizeof h.version)) return -EFAULT;
    const bool ours = h.version[0] == version[0] && h.version[1] <= version[1];
    if (copy_out(arg, version, sizeof version)) return -EFAULT;
    if (!ours) return -EINVAL;
    if (nr == VERSION) return 0;
    if (copy_in(&h, arg, DATA)) return -EFAULT;
    if (h.size < DATA || h.size > MOST) return -EINVAL;
    memcpy(h.version, version, sizeof version);
    h.name[NAME - 1] = h.uuid[UUID - 1] = 0;
    const size_t cap = h.size > sizeof h ? h.size - sizeof h : 0, n = h.start >= DATA && h.start < h.size ? h.size - h.start : 0;
    char *in = n ? kmalloc(n) : nullptr;
    Out o = {.t = cap ? kmalloc(cap) : nullptr, .cap = cap};
    long r = (n && !in) || (cap && !o.t) ? -ENOMEM : n && copy_in(in, arg + h.start, n) ? -EFAULT : 0;
    h.flags &= ~(uint32_t)(FULL | TOLD);
    if (!r) {
        mutex_lock(&dms);
        r = command(nr, &h, in, n, &o);
        mutex_unlock(&dms);
    }
    if (!r) {
        h.start = sizeof h, h.size = o.n ? (uint32_t)(sizeof h + o.n) : DATA, h.flags |= o.full ? FULL : 0;
        if (copy_out(arg, &h, DATA) || (o.n && copy_out(arg + sizeof h, o.t, o.n))) r = -EFAULT;
    }
    kfree(in), kfree(o.t);
    return r;
}
const FileOps dm_ops = {.name = "device-mapper", .ioctl = dm_ioctl};
const char *dm_name(const Blk *b, char *to, size_t cap) /* what it is called in /dev: "mapper/NAME", or of another disk what that is called */
{
    for (const Dm *d = all; d; d = d->next)
        if (d->top == b) return ksnprintf(to, cap, "mapper/%s", d->name), to;
    return b->name;
}
bool dm_called(const Blk *b, const char *name) /* "mapper/NAME" or "VG/LV" */
{
    for (const Dm *d = all; d; d = d->next) {
        const size_t l = strlen(d->vg);
        if (d->top == b) return (!strncmp(name, "mapper/", 7) && !strcmp(name + 7, d->name)) || (l && !strncmp(name, d->vg, l) && name[l] == '/' && !strcmp(name + l + 1, d->lv));
    }
    return false;
}

/* ---- LVM's volumes, at the start ----

   A disk or partition that belongs to a group of them says so in one of its first four sectors, with its own number, and where the group's description is: text,
   the same on each of its disks. The newest counts. */

typedef struct { /* one line of it: NAME = VALUE or NAME { ... } */
    const char *name, *at, *end;
    size_t len;
    bool group;
} Item;
static const char *past(const char *t, const char *end) /* a string, a comment, or a character */
{
    if (*t == '#') {
        while (t < end && *t != '\n') t++;
        return t;
    }
    if (*t != '"') return t + 1;
    for (t++; t < end && *t != '"'; t++) t += *t == '\\' && t + 1 < end;
    return MIN(t + 1, end);
}
static bool item(const char **t, const char *end, Item *i)
{
    const char *s = *t;
    while (s < end && (*s <= ' ' || *s == '#')) s = *s == '#' ? past(s, end) : s + 1;
    i->name = s;
    while (s < end && *s > ' ' && *s != '=' && *s != '{' && *s != '#') s++;
    i->len = (size_t)(s - i->name);
    while (s < end && *s <= ' ') s++;
    if (s >= end || !i->len || (*s != '=' && *s != '{')) return false;
    i->group = *s++ == '{', i->at = s;
    for (int deep = 1; s < end; s = past(s, end)) {
        if (i->group ? *s == '}' && !--deep : *s == '\n' && deep == 1) break;
        deep += i->group ? *s == '{' : *s == '[' ? 1 : *s == ']' ? -1 : 0;
    }
    i->end = s, *t = s < end ? s + 1 : end;
    return true;
}
static bool get(Item of, const char *name, Item *i)
{
    for (const char *t = of.at; item(&t, of.end, i);)
        if (i->len == strlen(name) && !memcmp(i->name, name, i->len)) return true;
    return *i = (Item){0}, false;
}
static uint64_t value(Item of, const char *name)
{
    Item i;
    uint64_t v = 0;
    if (!get(of, name, &i)) return 0;
    while (i.at < i.end && *i.at == ' ') i.at++;
    for (; i.at < i.end && *i.at >= '0' && *i.at <= '9'; i.at++) v = v * 10 + (uint64_t)(*i.at - '0');
    return v;
}
static bool string(const char **t, const char *end, char *to, size_t cap) /* the next one there; without the dashes, if it is to be a number of 32 letters */
{
    size_t n = 0;
    while (*t < end && **t != '"') ++*t;
    if (*t >= end) return false;
    for (++*t; *t < end && **t != '"'; ++*t)
        if (n + 1 < cap && !(cap == 33 && **t == '-')) to[n++] = **t;
    to[n] = 0;
    return *t < end && (++*t, true);
}
static bool has(Item of, const char *name, const char *word)
{
    Item i;
    char w[32];
    if (get(of, name, &i))
        for (const char *t = i.at; string(&t, i.end, w, sizeof w);)
            if (!strcmp(w, word)) return true;
    return false;
}
typedef struct Pv {
    struct Pv *next;
    Blk *b;
    char id[33];
    char *text;
    size_t len;
    bool done;
} Pv;
static bool bytes(Blk *b, uint64_t at, void *to, size_t n) /* any of them */
{
    uint64_t pa = page_alloc(0);
    bool ok = pa;
    for (size_t k; ok && n; at += k, to = (char *)to + k, n -= k) {
        const uint64_t from = DOWN(at, PAGE);
        k = MIN(n, from + PAGE - at);
        ok = from + PAGE <= b->nblocks * b->block_size && !b->rw(b, from / b->block_size, PAGE / b->block_size, P2V(pa), false);
        if (ok) memcpy(to, (char *)P2V(pa) + (at - from), k);
    }
    if (pa) page_free(pa, 0);
    return ok;
}
static uint32_t lvm_sum(const void *p, size_t n) { return ~crc32(~0xf597a6cfu, p, n); }
static Pv *pv_of(Blk *b) /* or null */
{
    struct { char is[8]; uint64_t sector; uint32_t sum, off; char kind[8]; } l;
    struct { uint64_t at, len; } area;
    struct [[gnu::packed]] { uint32_t sum; char magic[16]; uint32_t version; uint64_t start, len, off, size; uint32_t tsum, flags; } m;
    uint64_t at = 0;
    if (b->nblocks * b->block_size < MiB) return nullptr;
    for (;; at += SECTOR)
        if (at == 4 * SECTOR || !bytes(b, at, &l, sizeof l)) return nullptr;
        else if (!memcmp(l.is, "LABELONE", 8) && !memcmp(l.kind, "LVM2 001", 8) && l.off < SECTOR) break;
    Pv *v = kzalloc(sizeof *v);
    if (!v || !bytes(b, at + l.off, v->id, 32)) return kfree(v), nullptr;
    v->b = b, at += l.off + 40;
    int lists = 0; /* where the data is, and then the descriptions */
    for (int i = 0; i < 16 && lists < 2 && !v->text && bytes(b, at, &area, sizeof area); i++, at += sizeof area) {
        if (!area.at) lists++;
        else if (lists && bytes(b, area.at, &m, sizeof m) && !memcmp(m.magic, " LVM2 x[5A%r0N*>", 16) && m.off && m.size && m.size <= 4 * MiB && m.off < m.len && m.size < m.len && (v->text = kmalloc(m.size + 1))) {
            const size_t first = (size_t)MIN(m.size, m.len - m.off); /* (it goes on after the area's first sector) */
            v->len = m.size, v->text[m.size] = 0;
            if (!bytes(b, m.start + m.off, v->text, first) || !bytes(b, m.start + SECTOR, v->text + first, m.size - first) || lvm_sum(v->text, m.size) != m.tsum) kfree(v->text), v->text = nullptr;
        }
    }
    return v;
}
static size_t mangled(char *to, size_t n, size_t cap, const char *s) /* a dash is written twice, as one is between the group's name and the volume's */
{
    for (; *s && n + 2 < cap; s++) {
        to[n++] = *s;
        if (*s == '-') to[n++] = '-';
    }
    return to[n] = 0, n;
}
static Table *lv_table(Item vg, Item lv, const Pv *pvs) /* or null: it is of a kind that is not for us, or not all of it is here */
{
    const uint64_t extent = value(vg, "extent_size"), n = value(lv, "segment_count");
    Item known, seg, list, pv;
    Table *t = n && n <= 4096 && extent && get(vg, "physical_volumes", &known) ? table_new((uint32_t)n, false) : nullptr;
    bool ok = t;
    for (uint32_t i = 0; ok && i < n; i++) {
        Run *r = &t->r[i];
        char name[NAME], id[33];
        ksnprintf(name, sizeof name, "segment%u", i + 1);
        ok = get(lv, name, &seg) && has(seg, "type", "striped") && get(seg, "stripes", &list);
        const uint64_t legs = ok ? value(seg, "stripe_count") : 0;
        if (!(ok = legs && legs <= STRIPES && (r->leg = kzalloc(legs * sizeof *r->leg)))) break;
        r->start = value(seg, "start_extent") * extent, r->len = value(seg, "extent_count") * extent, r->kind = legs > 1 ? STRIPED : LINEAR, t->n = i + 1;
        r->chunk = legs > 1 ? (uint32_t)value(seg, "stripe_size") : 1;
        if (!r->chunk || (legs > 1 && r->chunk % (PAGE / SECTOR))) ok = false;
        const char *at = list.at;
        for (uint32_t k = 0; ok && k < legs; k++) { /* "pv0", 0, "pv1", 0 */
            uint64_t from = 0;
            if (!(ok = string(&at, list.end, name, sizeof name) && get(known, name, &pv) && get(pv, "id", &seg))) break;
            const char *s = seg.at;
            string(&s, seg.end, id, sizeof id);
            while (at < list.end && (*at < '0' || *at > '9')) at++;
            for (; at < list.end && *at >= '0' && *at <= '9'; at++) from = from * 10 + (uint64_t)(*at - '0');
            const Pv *v = pvs;
            while (v && strcmp(v->id, id)) v = v->next;
            if (!(ok = v)) break;
            Blk *b = part_get(part_rdev(v->b));
            Leg *l = &r->leg[k];
            l->off = value(pv, "pe_start") + from * extent;
            if (!(ok = b && l->off + r->len / legs <= b->nblocks * (b->block_size / SECTOR)) || !(ok = part_take(b, TAKE_UNDER))) {
                if (b) part_put(b);
                break;
            }
            l->b = b, r->n = k + 1;
        }
    }
    if (ok && !table_done(t)) return t;
    return table_free(t), nullptr;
}
void dm_told(void) /* /sys is there now */
{
    for (const Dm *d = all; d; d = d->next) tell(d), holds(d, d->live, true), sys_disk_env(d->top, "DM_UDEV_PRIMARY_SOURCE_FLAG=1\n"); /* (udev's rules do nothing for one that they do not know, unless they hear that it is ready) */
}
void dm_start(void)
{
    Pv *pvs = nullptr, *v;
    for (Blk *b = parts_first(); b; b = b->next)
        if (!part_parted(b) && (v = pv_of(b))) v->next = pvs, pvs = v;
    mutex_lock(&dms);
    for (Pv *p = pvs; p; p = p->next) {
        Item vg, i, lvs, lv;
        char id[33], name[NAME];
        const char *t = p->text;
        if (p->done || !t) continue;
        do {
            if (!item(&t, p->text + p->len, &vg)) vg.group = true, vg.len = 0;
        } while (!vg.group);
        if (!vg.len || vg.len >= sizeof name) continue;
        bool newer = false;
        for (Pv *o = pvs; o; o = o->next) { /* the same group on other disks */
            Item g;
            const char *u = o->text;
            if (o == p || !u) continue;
            while (item(&u, o->text + o->len, &g) && !g.group) {}
            char other[33] = "", mine[33] = "";
            if (get(g, "id", &i)) string(&i.at, i.end, other, sizeof other);
            if (get(vg, "id", &i)) string(&i.at, i.end, mine, sizeof mine);
            if (strcmp(mine, other)) continue;
            if (value(g, "seqno") > value(vg, "seqno")) newer = true;
            else o->done = true;
        }
        if (newer || has(vg, "status", "EXPORTED") || !get(vg, "id", &i) || !string(&i.at, i.end, id, sizeof id) || !get(vg, "logical_volumes", &lvs)) continue;
        memcpy(name, vg.name, vg.len), name[vg.len] = 0;
        int n = 0, left = 0;
        for (t = lvs.at; item(&t, lvs.end, &lv);) {
            char lname[NAME], lid[33], full[2 * NAME], uuid[UUID];
            long err;
            if (!lv.group || lv.len >= sizeof lname || !has(lv, "status", "VISIBLE") || !get(lv, "id", &i) || !string(&i.at, i.end, lid, sizeof lid)) continue;
            memcpy(lname, lv.name, lv.len), lname[lv.len] = 0;
            size_t l = mangled(full, 0, sizeof full - 1, name);
            full[l++] = '-', mangled(full, l, sizeof full, lname);
            ksnprintf(uuid, sizeof uuid, "LVM-%s%s", id, lid);
            Table *table = strlen(full) < NAME ? lv_table(vg, lv, pvs) : nullptr;
            Dm *d = table ? make(full, uuid, ~0u, &err) : nullptr;
            if (!d) {
                left++, table_free(table);
                continue;
            }
            d->found = true, strlcpy(d->vg, name, sizeof d->vg), strlcpy(d->lv, lname, sizeof d->lv);
            d->new = table, go(d), links(d, true), n++;
        }
        kprintf("LVM: group %s: %d volumes%s\n", name, n, left ? "; and some that are of a kind we do not know, or not all here" : "");
    }
    mutex_unlock(&dms);
    for (; (v = pvs); kfree(v)) pvs = v->next, kfree(v->text);
}
