/* ext4, as Linux makes it: mounted like our own volumes (mfs.c), with all that is known of its files in memory from the start, and only their contents
   read when they are wanted (cache.c). What changes arrives here as the same records that our own log is made of (mfs.h); a commit carries
   them out on the tables as they are on the disk, in memory (`Block`), and writes every block that is different now to the journal, whole, as Linux does:
   after a crash either system finds all of a commit or nothing of it. The blocks go to their own places later, when the journal is full, when something in it
   is given up (so no block is ever used for something else while the journal has an old one to put there, and there is nothing to revoke), or at the end.

   What of a file is on the disk is what the records say, no more: one that was made and has no name yet, or has none any more and is still
   open, is not there, and its blocks are free there, though nobody gets them here. So after a crash there are no orphans to be found.

   All extent trees and directories are written whole or searched from one end: they are small, and who looks for a name asks the tree in memory. A directory that
   had an index (htree) loses it when it is changed; Linux takes it as it is, and `e2fsck -D` makes a new one. Files that were laid out in the old way, with
   indirect blocks, are read, and get extents when they change.

   Not known here, and then the disk is left alone: blocks of other than 4 KiB, clusters (bigalloc), data in inodes, encryption, quotas, names without case, and
   what came later. */
#include "vol.h"

#define BPB   (GROUP) /* what a block has bits for; and so many blocks are in a group, but for some small volumes, where it is less (Ext4.bpg) */
#define TREE_MOST 340u /* entries in a block of an extent tree */
enum { ROOT_INO = 2, JOURNAL_INO = 8, FAST_LINK = 60, JMAGIC = 0xc03b3998, KEEP_BLOCKS = 8192 /* of these tables, once they are on the disk */ };
enum { C_ORPHANS = 0x1000 };
enum { I_FILETYPE = 2, I_RECOVER = 4, I_META_BG = 0x10, I_EXTENTS = 0x40, I_64BIT = 0x80, I_FLEX_BG = 0x200, I_CSUM_SEED = 0x2000 };
enum { R_SPARSE = 1, R_LARGE = 2, R_HUGE = 8, R_GDT_CSUM = 0x10, R_DIR_NLINK = 0x20, R_EXTRA_ISIZE = 0x40, R_CSUM = 0x400, R_ORPHANS = 0x10000 };
enum { G_INODES_NEW = 1, G_BLOCKS_NEW = 2, G_ZEROED = 4 };
enum { F_INDEX = 0x1000, F_HUGE = 0x40000, F_EXTENTS = 0x80000 };
enum { J_REVOKE = 1, J_64BIT = 2, J_ASYNC = 4, J_CSUM2 = 8, J_CSUM3 = 0x10 };

typedef struct {
    uint32_t inodes, blocks_lo, reserved_lo, free_blocks_lo, free_inodes, first, log_block, log_cluster, blocks_per_group, clusters_per_group, inodes_per_group;
    uint32_t mtime, wtime;
    uint16_t mounts, max_mounts, magic, state, errors, minor;
    uint32_t checked, interval, creator, revision;
    uint16_t resuid, resgid;
    uint32_t first_ino;
    uint16_t inode_size, group;
    uint32_t compat, incompat, ro_compat;
    uint8_t uuid[16];
    char label[16], last_at[64];
    uint32_t bitmap_algorithm;
    uint8_t prealloc[2];
    uint16_t reserved_gdt;
    uint8_t journal_uuid[16];
    uint32_t journal_ino, journal_dev, last_orphan, hash_seed[4];
    uint8_t hash, backup;
    uint16_t desc_size;
    uint32_t options, first_meta_bg, made, journal_blocks[17], blocks_hi, reserved_hi, free_blocks_hi;
    uint16_t min_extra, want_extra;
    uint32_t flags;
    uint8_t rest1[0x270 - 0x164];
    uint32_t checksum_seed;
    uint8_t rest2[0x280 - 0x274];
    uint32_t orphan_ino, rest3[94], checksum;
} Super4;
static_assert(sizeof(Super4) == 1024 && offsetof(Super4, uuid) == 0x68 && offsetof(Super4, journal_ino) == 0xe0 && offsetof(Super4, desc_size) == 0xfe && offsetof(Super4, blocks_hi) == 0x150);
typedef struct {
    uint32_t blocks_lo, inodes_lo, table_lo;
    uint16_t free_blocks_lo, free_inodes_lo, dirs_lo, flags;
    uint32_t exclude_lo;
    uint16_t blocks_crc_lo, inodes_crc_lo, unused_lo, crc;
    uint32_t blocks_hi, inodes_hi, table_hi; /* from here on only if it is 64 bytes long */
    uint16_t free_blocks_hi, free_inodes_hi, dirs_hi, unused_hi;
    uint32_t exclude_hi;
    uint16_t blocks_crc_hi, inodes_crc_hi;
    uint32_t rest;
} Desc;
static_assert(sizeof(Desc) == 64);
typedef struct {
    uint16_t mode, uid_lo;
    uint32_t size_lo, atime, ctime, mtime, dtime;
    uint16_t gid_lo, links;
    uint32_t sectors_lo, flags, version;
    union {
        uint32_t block[15];
        char link[60];
    };
    uint32_t generation, acl_lo, size_hi, fragment;
    uint16_t sectors_hi, acl_hi, uid_hi, gid_hi, crc_lo, rest;
    uint16_t extra, crc_hi; /* from here on only as far as `extra` says */
    uint32_t ctime_extra, mtime_extra, atime_extra, made, made_extra, version_hi, project;
} Inode;
static_assert(sizeof(Inode) == 160);
typedef struct {
    uint16_t magic, n, max, depth;
    uint32_t generation;
} TreeHead;
typedef struct {
    uint32_t at;
    uint16_t len, disk_hi; /* len: more than 32768: they have a place, but were never written; it is so many less than it says */
    uint32_t disk_lo;
} Leaf;
typedef struct {
    uint32_t at, disk_lo;
    uint16_t disk_hi, rest;
} Branch;
typedef struct {
    uint32_t ino;
    uint16_t size;
    uint8_t len, type;
    char name[];
} Dirent;
typedef struct Block { /* one of the tables' */
    struct Block *next;
    uint64_t at;
    uint8_t *d, *old; /* old: as it was at the last commit; null: it has not been asked for to change since */
    bool live, new;   /* live: the journal has it, and its own place not yet; new: nobody has read what was there */
} Block;
typedef struct {
    uint64_t at, disk, count;
    bool blank; /* never written: zeroes to who reads it. The file in the tree here (Node.ext) has no such blocks */
} Piece4;
typedef struct In { /* a file that something happens to in this commit */
    struct In *next, *all;
    uint64_t ino;
    Inode *raw; /* a copy, inode_size long */
    enum { ABSENT, NEW, THERE } is; /* on the disk */
    bool dropped; /* it is no more, and that has been seen to */
    bool named; /* a directory: it has a name. (Its links say that only if there are not too many) */
    bool read, moved; /* read: where its blocks are is known here; moved: and is something else now */
    Piece4 *p;
    uint32_t n, cap, ntree, room, gone; /* directory: where to look first for room, for a name that is gone */
    uint64_t *tree; /* the blocks of the tree itself */
} In;
struct Ext4 {
    Vol *v;
    uint32_t ngroups, bpg, ipg, isize, dsize, per; /* per: descriptors in a block */
    uint64_t nblocks;
    bool csum, gcsum, open; /* open: the disk says that its journal is to be looked at */
    uint32_t seed;
    uint8_t *super; /* of the first block, which has it, the 4096 bytes: as they were when it was mounted; what changes in it is in the table's block */
    Block *hash[8192];
    uint32_t nblock;
    Block **touched;
    uint32_t ntouched, ctouched;
    In *in[1024], *ins;
    uint64_t **inodes; /* a group's numbers that are taken, here; null: none */
    uint32_t *ileft, ihint;
    uint8_t *dirty; /* groups whose bits have changed: 1 the blocks', 2 the inodes' */
    int64_t dfree, difree;
    const char *bad;
    Runs *frees, orphans, acls; /* acls: while it is mounted: a block of attributes, and whose (the Node) */
    bool cleaned;
    /* the journal */
    Ext *jext;
    uint32_t njext, jfirst, jlen, jhead, jused, jseq, jseed;
    uint8_t *jsuper;
};

static uint64_t lohi(uint32_t lo, uint32_t hi) { return lo | (uint64_t)hi << 32; }
static uint32_t be(uint32_t v) { return __builtin_bswap32(v); }
static bool fail(Ext4 *x, const char *why)
{
    if (!x->bad) x->bad = why;
    return false;
}

/* ---- the tables' blocks ---- */

static Block *cached(Ext4 *x, uint64_t at)
{
    Block *b = x->hash[(at ^ at >> 13) % countof(x->hash)];
    while (b && b->at != at) b = b->next;
    return b;
}
static void uncache(Ext4 *x, Block *b)
{
    Block **s = &x->hash[(b->at ^ b->at >> 13) % countof(x->hash)];
    while (*s != b) s = &(*s)->next;
    *s = b->next, x->nblock--;
    page_free(V2P(b->d), 0), kfree(b);
}
/* What block `at` has now, or null (x->bad). write: it is about to change. new: what was there does not matter, and it is zeroes. */
static uint8_t *block(Ext4 *x, uint64_t at, bool write, bool new)
{
    if (at >= x->nblocks) return fail(x, "a table past the end"), nullptr;
    Block *b = cached(x, at);
    if (!b) {
        uint64_t pa = page_alloc(0);
        b = pa ? kzalloc(sizeof *b) : nullptr;
        if (!b) {
            if (pa) page_free(pa, 0);
            return fail(x, "no memory"), nullptr;
        }
        b->at = at, b->d = P2V(pa), b->new = new;
        if (!new && blocks_rw(x->v, at, 1, b->d, false)) {
            page_free(pa, 0), kfree(b);
            return fail(x, "it cannot be read"), nullptr;
        }
        Block **s = &x->hash[(at ^ at >> 13) % countof(x->hash)];
        b->next = *s, *s = b, x->nblock++;
    }
    if (write && !b->old) {
        uint64_t pa = page_alloc(0);
        if (x->ntouched == x->ctouched) {
            Block **a = kmalloc((x->ctouched = MAX(2 * x->ctouched, 256)) * sizeof *a);
            if (a && x->ntouched) memcpy(a, x->touched, x->ntouched * sizeof *a);
            kfree(x->touched), x->touched = a;
        }
        if (!pa || !x->touched) {
            if (pa) page_free(pa, 0);
            if (!x->touched) x->ntouched = x->ctouched = 0;
            return fail(x, "no memory"), nullptr;
        }
        b->old = P2V(pa), memcpy(b->old, b->d, PAGE);
        x->touched[x->ntouched++] = b;
    }
    if (new) memset(b->d, 0, PAGE);
    return b->d;
}
static Super4 *super4(Ext4 *x, bool write)
{
    uint8_t *d = block(x, 0, write, false);
    return d ? (Super4 *)(d + 1024) : nullptr;
}
static void super_sum(Ext4 *x, Super4 *s)
{
    if (x->csum) s->checksum = crc32c(~0u, s, offsetof(Super4, checksum));
}
static bool has_super(const Super4 *s, uint64_t g)
{
    if (!(s->ro_compat & R_SPARSE) || g <= 1) return true;
    if (s->compat & 0x200) return g == ((const uint32_t *)s)[0x24c / 4] || g == ((const uint32_t *)s)[0x250 / 4]; /* sparse_super2 */
    for (uint64_t b = 3; b <= 7; b += 2) {
        uint64_t p = b;
        while (p < g) p *= b;
        if (p == g) return true;
    }
    return false;
}
static uint64_t desc_block(Ext4 *x, uint64_t i) /* the i-th of the group descriptors' */
{
    const Super4 *s = (const Super4 *)(x->super + 1024);
    if (!(s->incompat & I_META_BG) || i < s->first_meta_bg) return 1 + i;
    uint64_t g = i * x->per;
    return g * x->bpg + has_super(s, g);
}
static Desc *desc(Ext4 *x, uint64_t g, bool write)
{
    uint8_t *d = block(x, desc_block(x, g / x->per), write, false);
    return d ? (Desc *)(d + g % x->per * x->dsize) : nullptr;
}
static uint64_t wide(Ext4 *x, uint32_t lo, uint32_t hi) { return lohi(lo, x->dsize >= 64 ? hi : 0); }
static uint32_t wide16(Ext4 *x, uint16_t lo, uint16_t hi) { return lo | (x->dsize >= 64 ? (uint32_t)hi << 16 : 0); }
#define GET(x, d, f) wide(x, (d)->f##_lo, (d)->f##_hi)
#define GET16(x, d, f) wide16(x, (d)->f##_lo, (d)->f##_hi)
#define PUT16(x, d, f, v) \
    do { \
        uint32_t v_ = (v); \
        (d)->f##_lo = (uint16_t)v_; \
        if ((x)->dsize >= 64) (d)->f##_hi = (uint16_t)(v_ >> 16); \
    } while (0)
static uint16_t crc16(uint16_t crc, const uint8_t *p, size_t n)
{
    while (n--) {
        crc ^= *p++;
        for (int i = 0; i < 8; i++) crc = (uint16_t)(crc >> 1 ^ (crc & 1 ? 0xa001 : 0));
    }
    return crc;
}
static uint16_t desc_sum(Ext4 *x, uint64_t g, const Desc *d)
{
    uint32_t le = (uint32_t)g;
    uint8_t b[64] = {};
    memcpy(b, d, x->dsize), ((Desc *)b)->crc = 0;
    if (x->csum) return (uint16_t)crc32c(crc32c(x->seed, &le, 4), b, x->dsize);
    const Super4 *s = (const Super4 *)(x->super + 1024);
    uint16_t c = crc16(crc16(0xffff, s->uuid, 16), (uint8_t *)&le, 4);
    c = crc16(c, b, offsetof(Desc, crc));
    return x->dsize > 32 ? crc16(c, b + 32, x->dsize - 32) : c;
}
static uint32_t group_blocks(Ext4 *x, uint64_t g) { return (uint32_t)MIN(x->nblocks - g * x->bpg, x->bpg); }
static void set_in(Ext4 *x, uint64_t *bits, uint64_t g, uint64_t at, uint64_t n) /* as far as they are in group g */
{
    uint64_t a = MAX(at, g * x->bpg), e = MIN(at + n, MIN((g + 1) * x->bpg, x->nblocks));
    if (a < e) put_bits(bits, (uint32_t)(a - g * x->bpg), (uint32_t)(e - a), true);
}
static bool blocks_new(Ext4 *x, uint64_t g, uint64_t *bits) /* the bits of a group that nothing has been written in: what the file system itself has there */
{
    const Super4 *s = (const Super4 *)(x->super + 1024);
    Desc *d = desc(x, g, false);
    if (!d) return false;
    memset(bits, 0, PAGE);
    uint64_t base = g * x->bpg, ndesc = (x->ngroups + x->per - 1) / x->per, meta = g / x->per;
    if (!(s->incompat & I_META_BG) || meta < s->first_meta_bg) {
        if (has_super(s, g)) set_in(x, bits, g, base, 1 + (s->incompat & I_META_BG ? s->first_meta_bg : ndesc) + s->reserved_gdt);
    } else {
        uint64_t in = g % x->per;
        if (has_super(s, g)) set_in(x, bits, g, base, 1);
        if (in == 0 || in == 1 || in == x->per - 1) set_in(x, bits, g, base + has_super(s, g), 1);
    }
    uint64_t t = (x->ipg * (uint64_t)x->isize + PAGE - 1) / PAGE;
    set_in(x, bits, g, GET(x, d, blocks), 1), set_in(x, bits, g, GET(x, d, inodes), 1), set_in(x, bits, g, GET(x, d, table), t);
    if (group_blocks(x, g) < BPB) put_bits(bits, group_blocks(x, g), BPB - group_blocks(x, g), true);
    return true;
}

/* ---- what is taken, on the disk ---- */

static uint64_t *block_bits(Ext4 *x, uint64_t g) /* to be changed */
{
    Desc *d = desc(x, g, true);
    if (!d) return nullptr;
    bool new = x->gcsum && (d->flags & G_BLOCKS_NEW);
    uint64_t *b = (uint64_t *)block(x, GET(x, d, blocks), true, new);
    if (!b || (new && !blocks_new(x, g, b))) return nullptr;
    if (new) d->flags &= (uint16_t)~G_BLOCKS_NEW;
    x->dirty[g] |= 1;
    return b;
}
static bool take(Ext4 *x, uint64_t at, uint64_t count, bool on)
{
    if (!count || at >= x->nblocks || count > x->nblocks - at) return fail(x, "blocks past the end");
    while (count) {
        uint64_t g = at / x->bpg;
        uint32_t o = at % x->bpg, n = (uint32_t)MIN(count, x->bpg - o);
        uint64_t *b = block_bits(x, g);
        Desc *d = b ? desc(x, g, true) : nullptr;
        if (!d) return false;
        if (!put_bits(b, o, n, on)) return fail(x, on ? "blocks that two have" : "blocks were freed twice");
        PUT16(x, d, free_blocks, GET16(x, d, free_blocks) + (on ? 0 - n : n));
        x->dfree += on ? -(int64_t)n : n;
        at += n, count -= n;
    }
    return true;
}
static uint64_t get_block(Ext4 *x, uint64_t goal) /* one for a table, taken; or 0 */
{
    uint64_t got = 0;
    mutex_lock(&x->v->lock);
    uint64_t at = vol_alloc(x->v, goal, 1, &got);
    mutex_unlock(&x->v->lock);
    if (!at) return fail(x, "it is full"), 0;
    return take(x, at, 1, true) ? at : 0;
}
static bool lose(Ext4 *x, uint64_t at, uint64_t count) /* nobody in the tree here knows of these: they are free for all once this is on the disk */
{
    return take(x, at, count, false) && (runs_add(x->frees, at, count, true) || fail(x, "no memory"));
}
static uint64_t inode_at(Ext4 *x, uint64_t ino, uint32_t *off, bool write) /* its block in the table, or 0 */
{
    uint64_t g = (ino - 1) / x->ipg, i = (ino - 1) % x->ipg;
    Desc *d = g < x->ngroups ? desc(x, g, write) : nullptr;
    if (!d) return fail(x, "a file with no such number"), 0;
    *off = (uint32_t)(i * x->isize % PAGE);
    return GET(x, d, table) + i * x->isize / PAGE;
}
static int is_taken(Ext4 *x, uint64_t ino) /* 1, 0, or -1 */
{
    uint64_t g = (ino - 1) / x->ipg, i = (ino - 1) % x->ipg;
    Desc *d = ino && g < x->ngroups ? desc(x, g, false) : nullptr;
    if (!d) return fail(x, "a file with no such number"), -1;
    if (x->gcsum && (d->flags & G_INODES_NEW)) return 0;
    uint64_t *b = (uint64_t *)block(x, GET(x, d, inodes), false, false);
    return b ? (int)(b[i / 64] >> i % 64 & 1) : -1;
}
static bool take_ino(Ext4 *x, uint64_t ino, bool on, bool dir)
{
    uint64_t g = (ino - 1) / x->ipg;
    uint32_t i = (uint32_t)((ino - 1) % x->ipg);
    Desc *d = desc(x, g, true);
    if (!d) return false;
    bool new = x->gcsum && (d->flags & G_INODES_NEW);
    uint64_t *b = (uint64_t *)block(x, GET(x, d, inodes), true, new);
    if (!b) return false;
    if (new) {
        put_bits(b, x->ipg, BPB - x->ipg, true), d->flags &= (uint16_t)~G_INODES_NEW;
        if (!block_bits(x, g)) return false;
    }
    if (!put_bits(b, i, 1, on)) return fail(x, on ? "a file's number that another has" : "a file was freed twice");
    x->dirty[g] |= 2;
    PUT16(x, d, free_inodes, GET16(x, d, free_inodes) + (on ? ~0u : 1u));
    if (dir) PUT16(x, d, dirs, GET16(x, d, dirs) + (on ? 1u : ~0u));
    x->difree += on ? -1 : 1;
    uint32_t used = x->gcsum ? x->ipg - MIN(GET16(x, d, unused), x->ipg) : x->ipg;
    if (!on || i < used) return true;
    PUT16(x, d, unused, x->ipg - i - 1); /* the table is not looked at after that; and what is before it now has to be something */
    for (uint32_t k = used, per = PAGE / x->isize, n; k <= i; k += n) {
        uint32_t o = k % per * x->isize;
        n = MIN(per - k % per, i + 1 - k);
        uint8_t *t = block(x, GET(x, d, table) + k / per, true, !o);
        if (!t) return false;
        memset(t + o, 0, PAGE - o);
    }
    return true;
}
static uint32_t inode_seed(Ext4 *x, uint64_t ino, const Inode *n)
{
    uint32_t le = (uint32_t)ino;
    return crc32c(crc32c(x->seed, &le, 4), &n->generation, 4);
}
static uint32_t inode_sum(Ext4 *x, uint64_t ino, Inode *n)
{
    uint16_t lo = n->crc_lo, hi = 0;
    bool two = x->isize > 128 && n->extra >= 4;
    n->crc_lo = 0;
    if (two) hi = n->crc_hi, n->crc_hi = 0;
    uint32_t c = crc32c(inode_seed(x, ino, n), n, x->isize);
    n->crc_lo = lo;
    if (two) n->crc_hi = hi;
    return two ? c : c & 0xffff;
}

/* ---- where a file's blocks are, on the disk ---- */

static bool piece(In *n, Piece4 p, uint32_t i) /* before the i-th */
{
    Piece4 *l = i ? &n->p[i - 1] : nullptr;
    if (l && l->at + l->count == p.at && l->disk + l->count == p.disk && l->blank == p.blank) {
        l->count += p.count;
        return true;
    }
    if (n->n == n->cap) {
        uint32_t c = MAX(2 * n->cap, 4);
        Piece4 *a = kmalloc(c * sizeof *a);
        if (!a) return false;
        if (n->n) memcpy(a, n->p, n->n * sizeof *a);
        kfree(n->p), n->p = a, n->cap = c;
    }
    memmove(n->p + i + 1, n->p + i, (n->n++ - i) * sizeof *n->p);
    n->p[i] = p;
    return true;
}
static bool tree_block(In *n, uint64_t at)
{
    if (!(n->ntree & (n->ntree - 1))) { /* 1, 2, 4, 8 ... are full */
        uint64_t *a = kmalloc(MAX(2 * n->ntree, 1) * sizeof *a);
        if (!a) return false;
        if (n->ntree) memcpy(a, n->tree, n->ntree * sizeof *a);
        kfree(n->tree), n->tree = a;
    }
    n->tree[n->ntree++] = at;
    return true;
}
static bool tree_read(Ext4 *x, In *n, const uint8_t *t, uint32_t most, int depth)
{
    const TreeHead *h = (const TreeHead *)t;
    if (h->magic != 0xf30a || h->n > most || h->max > most || (depth >= 0 && h->depth != depth) || h->depth > 5) return fail(x, "a file whose tree is damaged");
    for (uint32_t i = 0; i < h->n; i++) {
        if (!h->depth) {
            Leaf l = ((const Leaf *)(h + 1))[i];
            Piece4 p = {l.at, lohi(l.disk_lo, l.disk_hi), l.len > 32768 ? l.len - 32768u : l.len, l.len > 32768};
            Piece4 *e = n->n ? &n->p[n->n - 1] : nullptr;
            if (!p.count || !p.disk || p.disk >= x->nblocks || p.count > x->nblocks - p.disk || (e && e->at + e->count > p.at)) return fail(x, "a file whose tree is damaged");
            if (!piece(n, p, n->n)) return fail(x, "no memory");
            continue;
        }
        Branch b = ((const Branch *)(h + 1))[i];
        uint64_t at = lohi(b.disk_lo, b.disk_hi);
        const uint8_t *d = block(x, at, false, false);
        if (!d || !tree_block(n, at)) return fail(x, "no memory");
        uint32_t end = sizeof(TreeHead) + ((const TreeHead *)d)->max * (uint32_t)sizeof(Leaf);
        if (x->csum && (end > PAGE - 4 || crc32c(inode_seed(x, n->ino, n->raw), d, end) != *(const uint32_t *)(d + end))) return fail(x, "a file whose tree is damaged");
        if (!tree_read(x, n, d, TREE_MOST, h->depth - 1)) return false;
    }
    return true;
}
static bool indirect(Ext4 *x, In *n, uint64_t at, uint64_t disk, int level) /* the old way */
{
    if (!disk) return true;
    if (!level) return (disk < x->nblocks && piece(n, (Piece4){at, disk, 1, false}, n->n)) || fail(x, "a file whose tree is damaged");
    const uint32_t *d = (const uint32_t *)block(x, disk, false, false);
    if (!d || !tree_block(n, disk)) return fail(x, "no memory");
    uint64_t each = level == 1 ? 1 : level == 2 ? 1024 : 1024 * 1024;
    for (uint32_t i = 0; i < 1024; i++)
        if (!indirect(x, n, at + i * each, d[i], level - 1)) return false;
    return true;
}
static uint64_t acl_of(const Inode *n) { return lohi(n->acl_lo, n->acl_hi); }
static bool mapped(Ext4 *x, const Inode *n) /* it has blocks, or could */
{
    (void)x;
    uint32_t t = n->mode & S_IFMT;
    return t == S_IFREG || t == S_IFDIR || (t == S_IFLNK && ((n->flags & F_EXTENTS) || lohi(n->sectors_lo, n->sectors_hi) != (acl_of(n) ? 8 : 0)));
}
static bool pieces(Ext4 *x, In *n)
{
    if (n->read) return true;
    n->read = true;
    if (!mapped(x, n->raw)) return true;
    if (n->raw->flags & F_EXTENTS) return tree_read(x, n, (uint8_t *)n->raw->block, 4, -1);
    for (uint32_t i = 0; i < 12; i++)
        if (!indirect(x, n, i, n->raw->block[i], 0)) return false;
    return indirect(x, n, 12, n->raw->block[12], 1) && indirect(x, n, 12 + 1024, n->raw->block[13], 2) && indirect(x, n, 12 + 1024 + 1024 * 1024, n->raw->block[14], 3);
}
static uint32_t piece_after(const In *n, uint64_t at) /* the first that ends after it */
{
    uint32_t lo = 0, hi = n->n;
    while (lo < hi) {
        uint32_t m = (lo + hi) / 2;
        if (n->p[m].at + n->p[m].count <= at) lo = m + 1;
        else hi = m;
    }
    return lo;
}
/* Its blocks from `from` to `to` are gone. The written ones of a file are known in the tree here, which gives them back itself; all: not of this one's. */
static bool cut(Ext4 *x, In *n, uint64_t from, uint64_t to, bool blank_only, bool all)
{
    for (uint32_t i = piece_after(n, from); i < n->n && n->p[i].at < to;) {
        Piece4 *p = &n->p[i], was = *p;
        if (blank_only && !p->blank) return fail(x, "a part of a file in two places");
        uint64_t a = MAX(was.at, from), e = MIN(was.at + was.count, to);
        if (!(all || was.blank ? lose(x, was.disk + (a - was.at), e - a) : take(x, was.disk + (a - was.at), e - a, false))) return false;
        n->moved = true;
        if (a == was.at && e == was.at + was.count) {
            memmove(p, p + 1, (--n->n - i) * sizeof *p);
            continue;
        }
        if (a == was.at) p->at = e, p->disk += e - a, p->count -= e - a;
        else p->count = a - was.at;
        if (a > was.at && e < was.at + was.count) {
            Piece4 rest = {e, was.disk + (e - was.at), was.at + was.count - e, was.blank};
            if (!piece(n, rest, i + 1)) return fail(x, "no memory");
            i++;
        }
        i++;
    }
    return true;
}
static uint64_t disk_of(const In *n, uint64_t at) /* or 0 */
{
    uint32_t i = piece_after(n, at);
    return i < n->n && n->p[i].at <= at ? n->p[i].disk + (at - n->p[i].at) : 0;
}
static void leaf_sum(Ext4 *x, In *n, uint8_t *d)
{
    uint32_t end = sizeof(TreeHead) + TREE_MOST * sizeof(Leaf);
    if (x->csum) *(uint32_t *)(d + end) = crc32c(inode_seed(x, n->ino, n->raw), d, end);
}
static bool tree_write(Ext4 *x, In *n)
{
    uint32_t m = 0, used = 0, count;
    for (uint32_t i = 0; i < n->n; i++) m += (uint32_t)((n->p[i].count + (n->p[i].blank ? 32766 : 32767)) / (n->p[i].blank ? 32767 : 32768));
    Leaf *l = kmalloc(MAX(m, 1) * sizeof *l);
    if (!l) return fail(x, "no memory");
    m = 0;
    for (uint32_t i = 0; i < n->n; i++)
        for (uint64_t o = 0, c; o < n->p[i].count; o += c) {
            uint64_t disk = n->p[i].disk + o;
            c = MIN(n->p[i].count - o, n->p[i].blank ? 32767u : 32768u);
            l[m++] = (Leaf){(uint32_t)(n->p[i].at + o), (uint16_t)(c + (n->p[i].blank ? 32768 : 0)), (uint16_t)(disk >> 32), (uint32_t)disk};
        }
    uint16_t depth = 0;
    static_assert(sizeof(Leaf) == sizeof(Branch) && sizeof(Leaf) == 12);
    bool ok = true;
    for (count = m; ok && count > 4; depth++) { /* a level: what there is goes into blocks, and what says where these are takes its place */
        uint32_t k = 0;
        for (uint32_t i = 0; ok && i < count; i += TREE_MOST, k++) {
            if (used == n->ntree) {
                uint64_t b = get_block(x, used ? n->tree[used - 1] + 1 : n->n ? n->p[0].disk : 0);
                ok = b && (tree_block(n, b) || fail(x, "no memory"));
            }
            uint8_t *d = ok ? block(x, n->tree[used], true, true) : nullptr;
            if (!d) {
                ok = false;
                break;
            }
            uint32_t c = MIN(count - i, TREE_MOST), first = l[i].at;
            *(TreeHead *)d = (TreeHead){0xf30a, (uint16_t)c, TREE_MOST, depth, 0};
            memcpy(d + sizeof(TreeHead), l + i, c * sizeof *l), leaf_sum(x, n, d);
            Branch up = {first, (uint32_t)n->tree[used], (uint16_t)(n->tree[used] >> 32), 0};
            memcpy(&l[k], &up, sizeof up), used++;
        }
        count = k;
    }
    while (ok && n->ntree > used) ok = lose(x, n->tree[--n->ntree], 1);
    if (ok) {
        memset(n->raw->block, 0, sizeof n->raw->block);
        *(TreeHead *)n->raw->block = (TreeHead){0xf30a, (uint16_t)count, 4, depth, 0};
        memcpy((uint8_t *)n->raw->block + sizeof(TreeHead), l, count * sizeof *l);
        n->raw->flags = (n->raw->flags | F_EXTENTS) & ~(uint32_t)F_HUGE;
        uint64_t s = n->ntree + (acl_of(n->raw) ? 1 : 0);
        for (uint32_t i = 0; i < n->n; i++) s += n->p[i].count;
        n->raw->sectors_lo = (uint32_t)(s * 8), n->raw->sectors_hi = (uint16_t)(s * 8 >> 32);
    }
    kfree(l);
    return ok;
}

/* ---- attributes with names ---- */

/* They are in what is left of the inode behind its own fields, and in one block more that others with the same ones may share. Either is a list of
   Attr4, and their values from the end down. The first word of a name is a number there, and access lists are shorter than programs give them. */
enum { XMAGIC = 0xea020000, XHEAD = 32 };
typedef struct {
    uint8_t len, kind;
    uint16_t at; /* of the value, from the start of the block; in an inode from the first of these */
    uint32_t file, size, hash;
    char name[];
} Attr4;
typedef struct { /* where there are some */
    uint8_t *base, *first, *end;
} Area;
typedef struct { /* one as it is there */
    uint8_t kind, len;
    const char *name;
    uint32_t size, need;
} Name4;
static const struct {
    uint8_t kind;
    const char *name;
} words[] = {{2, "system.posix_acl_access"}, {3, "system.posix_acl_default"}, {1, "user."}, {4, "trusted."}, {6, "security."}, {7, "system."}};

static Name4 name4(const char *name, size_t len, const uint8_t *v, size_t size)
{
    Name4 r = {.size = (uint32_t)size};
    for (size_t i = 0; i < countof(words) && !r.kind; i++) {
        size_t l = strlen(words[i].name);
        if (len < l || memcmp(name, words[i].name, l) || (i < 2 && len != l)) continue;
        r.kind = words[i].kind, r.name = name + l, r.len = (uint8_t)(len - l);
    }
    if (r.kind == 2 || r.kind == 3) { /* {tag, bits} each, and a number only where it says anything */
        r.size = 4;
        for (size_t at = 4; at + 8 <= size; at += 8) r.size += *(const uint16_t *)(v + at) & 10 ? 8 : 4;
    }
    r.need = (uint32_t)(UP(sizeof(Attr4) + r.len, 4) + UP(r.size, 4));
    return r;
}
bool ext4_attr_fits(const Attr *all, const char *name, const void *v, size_t size) /* they all fit into the block, whatever the inode holds */
{
    size_t need = name4(name, strlen(name), v, size).need;
    for (const Attr *a = all; a; a = a->next)
        if (strcmp(a->name, name)) need += name4(a->name, a->len, (const uint8_t *)a->name + a->len + 1, a->size).need;
    return need <= PAGE - XHEAD - 4;
}
static void value4(uint8_t *to, const Name4 *k, const uint8_t *v, size_t size)
{
    if (k->kind != 2 && k->kind != 3) return (void)(size ? memcpy(to, v, size) : nullptr);
    *(uint32_t *)to = 1, to += 4;
    for (size_t at = 4; at + 8 <= size; at += 8) {
        size_t n = *(const uint16_t *)(v + at) & 10 ? 8 : 4;
        memcpy(to, v + at, n), to += n;
    }
}
static bool attr_next(Ext4 *x, const Area *a, uint8_t **p, Attr4 **e) /* false: it was the last (*e null), or x->bad */
{
    *e = nullptr;
    if (*p + 4 > a->end) return fail(x, "attributes that are damaged");
    if (!*(uint32_t *)*p) return false;
    Attr4 *n = (Attr4 *)*p;
    size_t room = (size_t)(a->end - a->base);
    if (*p + sizeof *n > a->end || *p + UP(sizeof *n + n->len, 4) + 4 > a->end || n->file || (n->size && (n->at > room || n->size > room - n->at))) return fail(x, "attributes that are damaged");
    *e = n, *p += UP(sizeof *n + n->len, 4);
    return true;
}
static bool attrs_see(Ext4 *x, Node *n, const Area *a) /* into the tree here */
{
    uint8_t *p = a->first;
    for (Attr4 *e; attr_next(x, a, &p, &e);) {
        char name[NAME_MAX + 32];
        const char *w = nullptr;
        for (size_t i = 0; i < countof(words); i++)
            if (words[i].kind == e->kind) w = words[i].name;
        if (!w) return fail(x, "attributes of a kind not known");
        size_t l = strlen(w);
        memcpy(name, w, l), memcpy(name + l, e->name, e->len);
        if (l + e->len > NAME_MAX) return fail(x, "an attribute's name that is too long");
        const uint8_t *v = a->base + e->at;
        bool ok;
        if (e->kind == 2 || e->kind == 3) {
            uint32_t c = 0, at = 4;
            uint8_t *t = e->size >= 4 && *(const uint32_t *)v == 1 ? kmalloc(4 + 2 * (size_t)e->size) : nullptr;
            if (!t) return fail(x, "an access list that is damaged");
            for (*(uint32_t *)t = 2; at + 4 <= e->size; c++) {
                size_t k = *(const uint16_t *)(v + at) & 10 ? 8 : 4;
                if (at + k > e->size) break;
                *(uint32_t *)(t + 4 + 8 * c + 4) = ~0u, memcpy(t + 4 + 8 * c, v + at, k), at += k;
            }
            ok = attr_load(n, name, l, t, 4 + 8 * (size_t)c), kfree(t);
        } else
            ok = attr_load(n, name, l + e->len, v, e->size);
        if (!ok) return fail(x, "no memory");
    }
    return !x->bad;
}
static bool in_inode(Ext4 *x, Inode *i, Area *a, bool make)
{
    if (x->isize <= 128 || 128u + i->extra + 8 > x->isize) return false;
    uint8_t *h = (uint8_t *)i + 128 + i->extra;
    *a = (Area){h + 4, h + 4, (uint8_t *)i + x->isize};
    if (*(uint32_t *)h == XMAGIC) return true;
    if (make) memset(h, 0, (size_t)(a->end - h)), *(uint32_t *)h = XMAGIC;
    return make;
}
static bool block_sound(Ext4 *x, uint64_t at, const uint32_t *h)
{
    uint32_t c = 0;
    if (x->csum) {
        static const uint32_t none = 0;
        c = crc32c(crc32c(crc32c(crc32c(x->seed, &at, 8), h, 16), &none, 4), h + 5, PAGE - 20);
    }
    return (h[0] == XMAGIC && h[1] && h[2] == 1 && (!x->csum || c == h[4])) || fail(x, "attributes that are damaged");
}
static void block_sum(Ext4 *x, uint64_t at, uint32_t *h)
{
    h[4] = 0;
    if (x->csum) h[4] = crc32c(crc32c(x->seed, &at, 8), h, PAGE);
}
static uint32_t hash4(const Name4 *k, const uint8_t *v)
{
    uint32_t h = 0;
    for (uint32_t i = 0; i < k->len; i++) h = (h << 5 | h >> 27) ^ (uint8_t)k->name[i];
    for (uint32_t i = 0; i < k->size; i += 4) h = (h << 16 | h >> 16) ^ *(const uint32_t *)(v + i);
    return h;
}
/* The one of k's name goes, if it is there, and with `set` k comes in its place. False without x->bad: there is no room, and nothing has changed. *left: how many there are then. */
static bool area_write(Ext4 *x, const Area *a, const Name4 *k, bool set, const uint8_t *v, size_t size, uint32_t *left)
{
    size_t all = (size_t)(a->end - a->base), need = 4;
    uint8_t *copy = kmalloc(all);
    if (!copy) return fail(x, "no memory");
    memcpy(copy, a->base, all);
    const Area was = {copy, copy + (a->first - a->base), copy + all};
    bool is = false;
    uint8_t *p = was.first;
    for (Attr4 *e; attr_next(x, &was, &p, &e);) {
        if (e->kind == k->kind && e->len == k->len && !memcmp(e->name, k->name, k->len)) is = true;
        else need += UP(sizeof *e + e->len, 4) + UP(e->size, 4);
    }
    *left = 0;
    if (set) need += k->need;
    if (x->bad || need > (size_t)(a->end - a->first)) return kfree(copy), false;
    uint8_t *to = a->first, *low = a->end;
    const bool change = is || set;
    if (change) memset(to, 0, (size_t)(a->end - to));
    p = was.first;
    for (Attr4 *e = nullptr; change;) { /* in order: by kind, length, name */
        bool more = attr_next(x, &was, &p, &e);
        int by = !more ? 1 : e->kind != k->kind ? e->kind - k->kind : e->len != k->len ? e->len - k->len : memcmp(e->name, k->name, k->len);
        if (by >= 0 && set) {
            Attr4 *n = (Attr4 *)to;
            low -= UP(k->size, 4), to += UP(sizeof *n + k->len, 4), set = false, ++*left;
            value4(low, k, v, size);
            n->len = k->len, n->kind = k->kind, n->at = k->size ? (uint16_t)(low - a->base) : 0, n->size = k->size, n->hash = hash4(k, low);
            memcpy(n->name, k->name, k->len);
        }
        if (!more) break;
        if (!by) continue;
        size_t head = UP(sizeof *e + e->len, 4);
        memcpy(to, e, head), low -= UP(e->size, 4);
        if (e->size) memcpy(low, was.base + e->at, e->size), ((Attr4 *)to)->at = (uint16_t)(low - a->base);
        to += head, ++*left;
    }
    if (!change)
        for (p = was.first; attr_next(x, &was, &p, &(Attr4 *){nullptr});) ++*left;
    kfree(copy);
    return !x->bad;
}
static void acl_at(In *n, uint64_t at) /* that is its block of them now; 0: it has none. And counts, as one of its */
{
    uint64_t s = lohi(n->raw->sectors_lo, n->raw->sectors_hi), one = n->raw->flags & F_HUGE ? 1 : 8;
    s += (at ? one : 0) - (acl_of(n->raw) ? one : 0);
    n->raw->acl_lo = (uint32_t)at, n->raw->acl_hi = (uint16_t)(at >> 32), n->raw->sectors_lo = (uint32_t)s, n->raw->sectors_hi = (uint16_t)(s >> 32);
}
static bool acl_leave(Ext4 *x, In *n) /* it has the block no more, which others may have too */
{
    uint64_t at = acl_of(n->raw);
    uint32_t *h = at ? (uint32_t *)block(x, at, true, false) : nullptr;
    if (!at) return true;
    if (!h || !block_sound(x, at, h)) return false;
    if (h[1] > 1) h[1]--, block_sum(x, at, h);
    else if (!lose(x, at, 1)) return false;
    return acl_at(n, 0), true;
}
static bool acl_own(Ext4 *x, In *n, uint8_t **d) /* its block, for it alone and to be changed; a new one if need be */
{
    uint64_t at = acl_of(n->raw);
    uint8_t *was = at ? block(x, at, true, false) : nullptr;
    if (at && (!was || !block_sound(x, at, (uint32_t *)was))) return false;
    if (was && ((uint32_t *)was)[1] == 1) return *d = was, true;
    uint64_t new = get_block(x, 0);
    if (!new || !(*d = block(x, new, true, true))) return false;
    if (was) memcpy(*d, was, PAGE);
    uint32_t *h = (uint32_t *)*d;
    h[0] = XMAGIC, h[1] = 1, h[2] = 1;
    if (!acl_leave(x, n)) return false;
    return acl_at(n, new), true;
}
static bool put_attr(Ext4 *x, In *n, const char *name, size_t len, const uint8_t *v, size_t size, bool set)
{
    Name4 k = name4(name, len, v, size);
    Area a;
    uint32_t left;
    uint8_t *d;
    if (!k.kind) return fail(x, "an attribute that it cannot have");
    if (set) { /* the first block says that there may be some */
        Super4 *s = super4(x, false);
        if (!s || (!(s->compat & 8) && !(s = super4(x, true)))) return false;
        if (!(s->compat & 8)) s->compat |= 8;
    }
    if (in_inode(x, n->raw, &a, false) && !area_write(x, &a, &k, false, nullptr, 0, &left)) return false;
    if (set && in_inode(x, n->raw, &a, true)) {
        if (area_write(x, &a, &k, true, v, size, &left)) set = false;
        else if (x->bad) return false;
    }
    if (!set) { /* is there one in the block? */
        const uint8_t *b = acl_of(n->raw) ? block(x, acl_of(n->raw), false, false) : nullptr;
        if (!b) return !x->bad;
        bool is = false;
        a = (Area){(uint8_t *)(uintptr_t)b, (uint8_t *)(uintptr_t)b + XHEAD, (uint8_t *)(uintptr_t)b + PAGE}, d = a.first;
        for (Attr4 *e; attr_next(x, &a, &d, &e);) is |= e->kind == k.kind && e->len == k.len && !memcmp(e->name, k.name, k.len);
        if (!is) return !x->bad;
    }
    if (!acl_own(x, n, &d)) return false;
    a = (Area){d, d + XHEAD, d + PAGE};
    if (!area_write(x, &a, &k, set, v, size, &left)) return x->bad ? false : fail(x, "an attribute that it has no room for");
    uint32_t *h = (uint32_t *)d, all = 0;
    if (!left) return block_sum(x, acl_of(n->raw), h), acl_leave(x, n);
    uint8_t *p = a.first;
    for (Attr4 *e; attr_next(x, &a, &p, &e);) all = (all << 16 | all >> 16) ^ e->hash;
    h[3] = all, block_sum(x, acl_of(n->raw), h);
    return !x->bad;
}

/* ---- files that change ---- */

static In *in_get(Ext4 *x, uint64_t ino)
{
    In **s = &x->in[ino % countof(x->in)], *n = *s;
    while (n && n->ino != ino) n = n->next;
    if (n) return n;
    int there = is_taken(x, ino);
    uint32_t off;
    if (there < 0) return nullptr;
    n = kzalloc(sizeof *n);
    if (!n || !(n->raw = kzalloc(MAX(x->isize, sizeof(Inode))))) return kfree(n), fail(x, "no memory"), nullptr;
    n->ino = ino, n->is = there ? THERE : ABSENT, n->named = there, n->next = *s, *s = n, n->all = x->ins, x->ins = n;
    if (there) {
        uint64_t at = inode_at(x, ino, &off, false);
        const uint8_t *t = at ? block(x, at, false, false) : nullptr;
        if (!t) return nullptr;
        memcpy(n->raw, t + off, x->isize);
    }
    return n;
}
static void ins_drop(Ext4 *x)
{
    for (In *n = x->ins, *next; n; n = next) next = n->all, kfree(n->raw), kfree(n->p), kfree(n->tree), kfree(n);
    x->ins = nullptr, memset(x->in, 0, sizeof x->in);
}
static uint32_t extra_time(uint64_t ns) { return (uint32_t)(ns % 1000000000) << 2 | (uint32_t)((ns / 1000000000 + 0x80000000) >> 32 & 3); }
static void set_attrs(Ext4 *x, In *n, const MfsRec *r)
{
    Inode *i = n->raw;
    uint64_t now = wall_ns(), size = r->u.inode.size, mtime = r->u.inode.mtime;
    bool new = n->is == ABSENT, whose = r->size >= offsetof(MfsRec, u) + sizeof r->u.inode;
    if (new) {
        memset(i, 0, x->isize);
        n->is = NEW, n->read = true, n->moved = (r->arg & S_IFMT) == S_IFREG || (r->arg & S_IFMT) == S_IFDIR, n->n = n->ntree = 0;
        i->generation = (uint32_t)rand64();
        if (x->isize > 128) i->extra = 32, i->made = (uint32_t)(now / 1000000000), i->made_extra = extra_time(now);
        i->atime = (uint32_t)(mtime / 1000000000);
        if (x->isize > 128) i->atime_extra = extra_time(mtime);
    }
    uint32_t uid = whose ? r->u.inode.uid : 0, gid = whose ? r->u.inode.gid : 0;
    i->mode = (uint16_t)r->arg, i->uid_lo = (uint16_t)uid, i->uid_hi = (uint16_t)(uid >> 16), i->gid_lo = (uint16_t)gid, i->gid_hi = (uint16_t)(gid >> 16);
    i->mtime = (uint32_t)(mtime / 1000000000), i->ctime = (uint32_t)(now / 1000000000);
    if (x->isize > 128 && i->extra >= 8) i->ctime_extra = extra_time(now);
    if (x->isize > 128 && i->extra >= 12) i->mtime_extra = extra_time(mtime);
    uint32_t t = r->arg & S_IFMT;
    if (t == S_IFREG) i->size_lo = (uint32_t)size, i->size_hi = (uint32_t)(size >> 32);
    if (t == S_IFCHR || t == S_IFBLK) {
        uint32_t major = (uint32_t)(size >> 8 & 0xfff), minor = (uint32_t)((size & 0xff) | (size >> 12 & 0xfff00));
        i->block[0] = major < 256 && minor < 256 ? major << 8 | minor : 0;
        i->block[1] = major < 256 && minor < 256 ? 0 : (minor & 0xff) | major << 8 | (minor & ~0xffu) << 12;
    }
}

/* ---- directories ---- */

static uint32_t dir_end(Ext4 *x) { return PAGE - (x->csum ? 12 : 0); }
static void dir_sum(Ext4 *x, In *n, uint8_t *d)
{
    if (!x->csum) return;
    uint32_t *t = (uint32_t *)(d + PAGE - 12);
    t[0] = 0, t[1] = 12 | 0xdeu << 24, t[2] = crc32c(inode_seed(x, n->ino, n->raw), d, PAGE - 12);
}
static uint64_t dir_blocks(const In *n) { return lohi(n->raw->size_lo, n->raw->size_hi) / PAGE; }
static uint8_t *dir_block(Ext4 *x, In *n, uint64_t k, bool write)
{
    uint64_t at = disk_of(n, k);
    if (!at) return fail(x, "a directory with a hole"), nullptr;
    return block(x, at, write, false);
}
static bool dir_grow(Ext4 *x, In *n)
{
    uint64_t k = dir_blocks(n), at = get_block(x, k ? disk_of(n, k - 1) + 1 : 0);
    uint8_t *d = at ? block(x, at, true, true) : nullptr;
    if (!d) return false;
    if (!piece(n, (Piece4){k, at, 1, false}, n->n)) return fail(x, "no memory");
    ((Dirent *)d)->size = (uint16_t)dir_end(x), dir_sum(x, n, d);
    n->raw->size_lo = (uint32_t)((k + 1) * PAGE), n->moved = true;
    return true;
}
static bool dir_plain(Ext4 *x, In *n) /* without its index: the blocks of that become empty ones */
{
    if (!pieces(x, n)) return false;
    if (!(n->raw->flags & F_INDEX)) return true;
    uint8_t *d = dir_block(x, n, 0, true);
    if (!d) return false;
    uint32_t levels = d[0x1e], count = *(uint16_t *)(d + 0x22), k = 0;
    uint32_t *inner = levels ? kmalloc(MAX(count, 1) * 4 * (levels > 1 ? 512 : 1)) : nullptr;
    if (levels > 2 || count > 508 || (levels && !inner)) return kfree(inner), fail(x, "a directory whose index is damaged");
    for (uint32_t i = 0; levels && i < count; i++) inner[k++] = *(uint32_t *)(d + 0x24 + 8 * i) & 0xfffffff;
    if (levels == 2)
        for (uint32_t i = 0; i < count; i++) {
            const uint8_t *e = dir_block(x, n, inner[i], false);
            uint32_t c = e ? *(uint16_t *)(e + 10) : 512;
            if (c > 511) return kfree(inner), fail(x, "a directory whose index is damaged");
            for (uint32_t j = 0; j < c; j++) inner[k++] = *(uint32_t *)(e + 12 + 8 * j) & 0xfffffff;
        }
    Dirent *up = (Dirent *)(d + 12); /* ".", "..", and nothing */
    up->size = 12;
    memset(d + 24, 0, PAGE - 24), ((Dirent *)(d + 24))->size = (uint16_t)(dir_end(x) - 24);
    dir_sum(x, n, d);
    bool ok = true;
    for (uint32_t i = 0; ok && i < k; i++) {
        uint8_t *e = dir_block(x, n, inner[i], true);
        if ((ok = e)) memset(e, 0, PAGE), ((Dirent *)e)->size = (uint16_t)dir_end(x), dir_sum(x, n, e);
    }
    kfree(inner);
    n->raw->flags &= ~(uint32_t)F_INDEX;
    return ok;
}
static Dirent *next_ent(Ext4 *x, uint8_t *d, uint32_t *at) /* the one at *at, which is then the next one's; null: the end, or it is damaged */
{
    uint32_t end = dir_end(x);
    if (*at >= end) return nullptr;
    Dirent *e = (Dirent *)(d + *at);
    if (e->size < 12 || e->size % 4 || e->size > PAGE - *at || (e->ino && UP(8u + e->len, 4) > e->size)) return fail(x, "a directory that is damaged"), nullptr;
    *at += e->size;
    return e;
}
static const uint8_t kinds[16] = {[S_IFREG >> 12] = 1, [S_IFDIR >> 12] = 2, [S_IFCHR >> 12] = 3, [S_IFBLK >> 12] = 4, [S_IFIFO >> 12] = 5, [S_IFSOCK >> 12] = 6, [S_IFLNK >> 12] = 7};
static bool dir_add(Ext4 *x, In *n, const char *name, uint8_t len, uint64_t ino, uint32_t mode)
{
    const Super4 *s = (const Super4 *)(x->super + 1024);
    uint32_t need = UP(8u + len, 4);
    if (!dir_plain(x, n)) return false;
    for (uint64_t k = n->room;; k++) {
        if (k == dir_blocks(n) && !dir_grow(x, n)) return false;
        uint8_t *d = dir_block(x, n, k, false);
        if (!d) return false;
        for (uint32_t at = 0, o = 0; o = at, at < dir_end(x);) {
            Dirent *e = next_ent(x, d, &at);
            if (!e) return false;
            uint32_t has = e->ino ? UP(8u + e->len, 4) : 0;
            if (e->size < need + has) continue;
            if (!(d = dir_block(x, n, k, true))) return false;
            e = (Dirent *)(d + o);
            if (has) {
                Dirent *b = (Dirent *)(d + o + has);
                b->size = (uint16_t)(e->size - has), e->size = (uint16_t)has, e = b;
            }
            e->ino = (uint32_t)ino, e->len = len, e->type = s->incompat & I_FILETYPE ? kinds[mode >> 12 & 15] : 0;
            memcpy(e->name, name, len);
            dir_sum(x, n, d), n->room = (uint32_t)k;
            return true;
        }
    }
}
static uint64_t dir_del(Ext4 *x, In *n, const char *name, uint8_t len) /* whose name it was, or 0 */
{
    if (!dir_plain(x, n)) return 0;
    uint64_t nb = dir_blocks(n);
    for (uint64_t i = 0; i < nb; i++) {
        uint64_t k = (n->gone + i) % nb;
        uint8_t *d = dir_block(x, n, k, false);
        if (!d) return 0;
        for (uint32_t at = 0, o = 0, last = ~0u; o = at, at < dir_end(x); last = o) {
            Dirent *e = next_ent(x, d, &at);
            if (!e) return 0;
            if (!e->ino || e->len != len || memcmp(e->name, name, len)) continue;
            if (!(d = dir_block(x, n, k, true))) return 0;
            e = (Dirent *)(d + o);
            uint64_t ino = e->ino;
            if (last != ~0u) ((Dirent *)(d + last))->size = (uint16_t)(((Dirent *)(d + last))->size + e->size);
            else e->ino = 0;
            dir_sum(x, n, d), n->gone = (uint32_t)k, n->room = MIN(n->room, (uint32_t)k);
            return ino;
        }
    }
    return fail(x, "a name gone that never was"), 0;
}
static bool dir_in(Ext4 *x, In *n, uint64_t parent) /* it is in that one now */
{
    if (!pieces(x, n)) return false;
    if (!dir_blocks(n)) return dir_grow(x, n) && dir_add(x, n, ".", 1, n->ino, S_IFDIR) && dir_add(x, n, "..", 2, parent, S_IFDIR) && (n->raw->links++, true);
    uint8_t *d = dir_block(x, n, 0, false);
    Dirent *e = d ? (Dirent *)(d + 12) : nullptr;
    if (!e || ((Dirent *)d)->size != 12 || e->len != 2 || memcmp(e->name, "..", 2)) return fail(x, "a directory that is damaged");
    if (e->ino == parent) return true;
    if (!dir_plain(x, n) || !(d = dir_block(x, n, 0, true))) return false;
    ((Dirent *)(d + 12))->ino = (uint32_t)parent, dir_sum(x, n, d);
    return true;
}
static void child(In *n, int by) /* a directory in it, whose ".." counts as a link; past 65000 nobody counts any more, and it says 1 */
{
    if (n->raw->links > 1) n->raw->links = (uint16_t)(n->raw->links + by > 64999 ? 1 : n->raw->links + by);
}

/* ---- records ---- */

static bool put_link(Ext4 *x, In *n, const char *s, uint32_t len)
{
    if (!pieces(x, n) || !cut(x, n, 0, ~0ull, false, true)) return false;
    while (n->ntree)
        if (!lose(x, n->tree[--n->ntree], 1)) return false;
    memset(n->raw->block, 0, sizeof n->raw->block);
    n->raw->size_lo = len, n->moved = false, n->raw->flags &= ~(uint32_t)F_EXTENTS;
    n->raw->sectors_lo = acl_of(n->raw) ? 8 : 0, n->raw->sectors_hi = 0;
    if (len < FAST_LINK) {
        memcpy(n->raw->link, s, len);
        return true;
    }
    uint64_t at = get_block(x, 0);
    uint8_t *d = at ? block(x, at, true, true) : nullptr;
    if (!d) return false;
    memcpy(d, s, len), n->moved = true;
    return piece(n, (Piece4){0, at, 1, false}, 0) || fail(x, "no memory");
}
static bool apply(Ext4 *x, const MfsRec *r)
{
    In *n = in_get(x, r->ino), *o;
    if (!n) return false;
    bool dir = (n->raw->mode & S_IFMT) == S_IFDIR;
    switch (r->type) {
    case MFS_INODE: return set_attrs(x, n, r), true;
    case MFS_MAP:
        if (n->is == ABSENT) return true; /* (open still, and without a name) */
        if (!pieces(x, n) || !cut(x, n, r->u.map.at, r->u.map.at + r->u.map.count, true, false)) return false;
        n->moved = true;
        return take(x, r->u.map.disk, r->u.map.count, true) &&
               (piece(n, (Piece4){r->u.map.at, r->u.map.disk, r->u.map.count, false}, piece_after(n, r->u.map.at)) || fail(x, "no memory"));
    case MFS_CUT: return n->is == ABSENT || (pieces(x, n) && cut(x, n, r->u.cut.at, ~0ull, false, false));
    case MFS_MARKS: return n->raw->flags = (n->raw->flags & ~(uint32_t)MARKS) | r->arg, true;
    case MFS_PUNCH: return n->is == ABSENT || (pieces(x, n) && cut(x, n, r->u.punch.at, r->u.punch.at + r->u.punch.count, false, false));
    case MFS_TARGET: return n->is == ABSENT || put_link(x, n, r->u.target.s, r->arg);
    case MFS_ATTR: return n->is == ABSENT || put_attr(x, n, r->u.attr.s, r->arg, (const uint8_t *)r->u.attr.s + r->arg, r->u.attr.size, true);
    case MFS_UNATTR: return n->is == ABSENT || put_attr(x, n, r->u.unattr.s, r->arg, nullptr, 0, false);
    case MFS_NAME:
        if (!(o = in_get(x, r->u.name.ino))) return false;
        if (n->is == ABSENT || o->is == ABSENT || !dir) return fail(x, "a name for nothing");
        if (!dir_add(x, n, r->u.name.s, (uint8_t)r->arg, o->ino, o->raw->mode)) return false;
        if ((o->raw->mode & S_IFMT) != S_IFDIR) return o->raw->links++, true;
        if (!dir_in(x, o, n->ino)) return false;
        return o->raw->links += !o->named, o->named = true, child(n, 1), true;
    case MFS_UNNAME: {
        uint64_t ino = n->is == ABSENT ? 0 : dir_del(x, n, r->u.unname.s, (uint8_t)r->arg);
        if (!ino || !(o = in_get(x, ino))) return fail(x, "a name gone that never was");
        if ((o->raw->mode & S_IFMT) == S_IFDIR) o->named = false, o->raw->links -= o->raw->links > 1, child(n, -1);
        else o->raw->links--;
        return true;
    }
    }
    return true;
}
static bool nameless(const In *n) { return n->is != ABSENT && ((n->raw->mode & S_IFMT) == S_IFDIR ? !n->named : !n->raw->links) && n->ino != ROOT_INO; }
static bool drop(Ext4 *x, In *n, bool all) /* the file is no more; all: nobody here has its blocks */
{
    bool dir = (n->raw->mode & S_IFMT) == S_IFDIR;
    if (!pieces(x, n) || !cut(x, n, 0, ~0ull, false, all || (n->raw->mode & S_IFMT) != S_IFREG)) return false;
    while (n->ntree)
        if (!lose(x, n->tree[--n->ntree], 1)) return false;
    if (!acl_leave(x, n)) return false;
    n->raw->links = 0, n->raw->size_lo = n->raw->size_hi = 0, n->raw->sectors_lo = 0, n->raw->sectors_hi = 0, n->raw->dtime = (uint32_t)(wall_ns() / 1000000000);
    if (n->is == NEW) return n->is = ABSENT, true;
    memset(n->raw->block, 0, sizeof n->raw->block);
    if (n->raw->flags & F_EXTENTS) *(TreeHead *)n->raw->block = (TreeHead){0xf30a, 0, 4, 0, 0};
    n->moved = false, n->dropped = true;
    return take_ino(x, n->ino, false, dir);
}
static bool settle(Ext4 *x) /* all that has been done to files is in the tables */
{
    for (In *n = x->ins; n; n = n->all) {
        if (n->is == ABSENT) continue;
        if (nameless(n) && !n->dropped && !drop(x, n, false)) return false;
        if (n->is == ABSENT) continue;
        if (n->is == NEW && !take_ino(x, n->ino, true, (n->raw->mode & S_IFMT) == S_IFDIR)) return false;
        if (n->moved && !tree_write(x, n)) return false;
        uint32_t off;
        uint64_t at = inode_at(x, n->ino, &off, false);
        uint8_t *t = at ? block(x, at, true, false) : nullptr;
        if (!t) return false;
        if (x->csum) {
            uint32_t c = inode_sum(x, n->ino, n->raw);
            n->raw->crc_lo = (uint16_t)c;
            if (x->isize > 128 && n->raw->extra >= 4) n->raw->crc_hi = (uint16_t)(c >> 16);
        }
        memcpy(t + off, n->raw, x->isize);
    }
    ins_drop(x);
    for (uint64_t g = 0; g < x->ngroups; g++) {
        if (!x->dirty[g]) continue;
        Desc *d = desc(x, g, true);
        if (!d) return false;
        if (x->csum) {
            const uint8_t *b = block(x, GET(x, d, blocks), false, false), *i = b ? block(x, GET(x, d, inodes), false, false) : nullptr;
            if (!i) return false;
            if (x->dirty[g] & 1) PUT16(x, d, blocks_crc, crc32c(x->seed, b, x->bpg / 8));
            if (x->dirty[g] & 2) PUT16(x, d, inodes_crc, crc32c(x->seed, i, x->ipg / 8));
        }
        if (x->gcsum) d->crc = desc_sum(x, g, d);
        x->dirty[g] = 0;
    }
    if (!x->ntouched) return true;
    Super4 *s = super4(x, true);
    if (!s) return false;
    uint64_t left = lohi(s->free_blocks_lo, s->free_blocks_hi) + (uint64_t)x->dfree;
    s->free_blocks_lo = (uint32_t)left, s->free_blocks_hi = (uint32_t)(left >> 32), s->free_inodes += (uint32_t)x->difree, x->dfree = x->difree = 0;
    s->wtime = (uint32_t)(wall_ns() / 1000000000), super_sum(x, s);
    return true;
}

/* ---- the journal ---- */

static uint64_t journal_at(Ext4 *x, uint32_t i, uint32_t *run)
{
    for (uint32_t k = 0; k < x->njext; k++)
        if (i - x->jext[k].at < x->jext[k].count) return *run = (uint32_t)MIN(x->jext[k].count - (i - x->jext[k].at), x->jlen - i), x->jext[k].disk + (i - x->jext[k].at);
    return *run = 0;
}
static bool jsuper_write(Ext4 *x, uint32_t start) /* where to begin after a crash; 0: there is nothing in it */
{
    uint32_t *s = (uint32_t *)x->jsuper, run;
    s[6] = be(x->jseq), s[7] = be(start);
    s[10] = be((be(s[10]) & ~(uint32_t)(J_CSUM2 | J_ASYNC)) | J_REVOKE | J_64BIT | J_CSUM3), s[9] &= ~be(1);
    x->jsuper[80] = 4 /* crc32c */, s[63] = 0;
    s[63] = be(crc32c(~0u, s, 1024));
    return !blocks_rw(x->v, journal_at(x, 0, &run), 1, s, true) || fail(x, "writing failed");
}
static bool all_there(Ext4 *x) { return !x->v->b->flush(x->v->b) || fail(x, "writing failed"); }
static bool super_mark(Ext4 *x, bool open) /* in its place at once, as it was at the last commit but for that */
{
    Block *b = super4(x, false) ? cached(x, 0) : nullptr;
    if (!b) return false;
    for (int i = 0; i < 2; i++) {
        uint8_t *d = i ? b->old : b->d;
        if (!d) continue;
        Super4 *s = (Super4 *)(d + 1024);
        s->incompat = open ? s->incompat | I_RECOVER : s->incompat & ~(uint32_t)I_RECOVER, super_sum(x, s);
    }
    memcpy(x->v->p->io, b->old ? b->old : b->d, PAGE);
    return !blocks_rw(x->v, 0, 1, x->v->p->io, true) || fail(x, "writing failed");
}
static void sort_blocks(Block **a, uint32_t n) /* by place */
{
    for (uint32_t i = n / 2, m = n; m > 1;) {
        if (i) i--;
        else {
            Block *t = a[--m];
            a[m] = a[0], a[0] = t;
        }
        for (uint32_t k = i, c; (c = 2 * k + 1) < m; k = c) {
            if (c + 1 < m && a[c + 1]->at > a[c]->at) c++;
            if (a[k]->at >= a[c]->at) break;
            Block *t = a[k];
            a[k] = a[c], a[c] = t;
        }
    }
}
static bool checkpoint(Ext4 *x) /* what the journal has goes to its place, and it is empty */
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < countof(x->hash); i++)
        for (Block *b = x->hash[i]; b; b = b->next) n += b->live;
    if (!n && !x->jused) return true;
    Block **a = kmalloc(MAX(n, 1) * sizeof *a);
    if (!a) return fail(x, "no memory");
    n = 0;
    for (uint32_t i = 0; i < countof(x->hash); i++)
        for (Block *b = x->hash[i]; b; b = b->next)
            if (b->live) a[n++] = b;
    sort_blocks(a, n);
    bool ok = true;
    for (uint32_t i = 0, k; ok && i < n; i += k) {
        for (k = 0; k < MFS_CHUNK_BLOCKS && i + k < n && a[i + k]->at == a[i]->at + k; k++) memcpy(x->v->p->io + k * PAGE, a[i + k]->old ? a[i + k]->old : a[i + k]->d, PAGE);
        ok = !blocks_rw(x->v, a[i]->at, k, x->v->p->io, true) || fail(x, "writing failed");
    }
    ok = ok && all_there(x) && jsuper_write(x, x->jhead) && all_there(x);
    for (uint32_t i = 0; ok && i < n; i++) a[i]->live = false;
    if (ok) x->jused = 0;
    kfree(a);
    return ok;
}
typedef struct { /* what goes to the journal, a piece at a time */
    Ext4 *x;
    uint32_t n;
    uint32_t at;
} Out;
static bool out_go(Out *o)
{
    for (uint32_t i = 0, run; i < o->n; i += run) {
        uint64_t d = journal_at(o->x, o->at, &run);
        run = MIN(run, o->n - i);
        if (!run || blocks_rw(o->x->v, d, run, o->x->v->p->io + i * PAGE, true)) return fail(o->x, "writing failed");
        o->at += run;
        if (o->at == o->x->jlen) o->at = o->x->jfirst;
    }
    o->n = 0;
    return true;
}
static uint8_t *out_block(Out *o)
{
    if (o->n == MFS_CHUNK_BLOCKS && !out_go(o)) return nullptr;
    return o->x->v->p->io + o->n++ * PAGE;
}
static bool journal(Ext4 *x) /* what is different now is in it when this returns, for good */
{
    enum { TAGS = (PAGE - 12 - 16 - 4) / 16 };
    uint32_t n = 0;
    for (uint32_t i = 0; i < x->ntouched; i++) { /* the same as before, some of them */
        Block *b = x->touched[i];
        if (!b->new && !memcmp(b->d, b->old, PAGE)) {
            page_free(V2P(b->old), 0), b->old = nullptr;
            continue;
        }
        x->touched[n++] = b;
    }
    x->ntouched = n;
    if (!n) return all_there(x);
    sort_blocks(x->touched, n);
    uint32_t need = n + (n + TAGS - 1) / TAGS + 1, room = x->jlen - x->jfirst;
    if (need > room) return fail(x, "a change that is larger than the journal");
    if (need > room - x->jused && !checkpoint(x)) return false;
    if (!x->open) {
        x->jused = 0;
        if (!super_mark(x, true) || !all_there(x) || !jsuper_write(x, x->jhead) || !all_there(x)) return false; /* (in that order: it is an error to have something in it and not say so) */
        x->open = true;
    }
    uint32_t seq = be(x->jseq), crc0 = crc32c(x->jseed, &seq, 4);
    Out o = {.x = x, .at = x->jhead};
    for (uint32_t i = 0; i < n; i += TAGS) {
        uint32_t k = MIN(n - i, TAGS), tags[1024] = {be(JMAGIC), be(1), seq}, *t = tags + 3;
        for (uint32_t j = 0; j < k; j++) {
            const Block *b = x->touched[i + j];
            uint32_t flags = (j ? 2 : 0) | (j == k - 1 ? 8 : 0), c;
            if (*(uint32_t *)b->d == be(JMAGIC)) { /* it could be taken for one of the journal's own */
                uint32_t z = 0;
                flags |= 1, c = crc32c(crc32c(crc0, &z, 4), b->d + 4, PAGE - 4);
            } else
                c = crc32c(crc0, b->d, PAGE);
            t[0] = be((uint32_t)b->at), t[1] = be(flags), t[2] = be((uint32_t)(b->at >> 32)), t[3] = be(c), t += 4;
            if (!j) memcpy(t, x->jsuper + 48, 16), t += 4;
        }
        tags[1023] = 0, tags[1023] = be(crc32c(x->jseed, tags, PAGE));
        uint8_t *d = out_block(&o);
        if (!d) return false;
        memcpy(d, tags, PAGE);
        for (uint32_t j = 0; j < k; j++) {
            if (!(d = out_block(&o))) return false;
            memcpy(d, x->touched[i + j]->d, PAGE);
            if (*(uint32_t *)d == be(JMAGIC)) *(uint32_t *)d = 0;
        }
    }
    if (!out_go(&o) || !all_there(x)) return false;
    uint32_t *c = (uint32_t *)out_block(&o);
    uint64_t now = wall_ns();
    memset(c, 0, PAGE);
    c[0] = be(JMAGIC), c[1] = be(2), c[2] = seq, c[13] = be((uint32_t)(now / 1000000000)), c[12] = be((uint32_t)(now / 1000000000 >> 32)), c[14] = be((uint32_t)(now % 1000000000));
    c[4] = be(crc32c(x->jseed, c, PAGE));
    if (!out_go(&o) || !all_there(x)) return false;
    x->jhead = o.at, x->jused += need, x->jseq++;
    for (uint32_t i = 0; i < n; i++) {
        Block *b = x->touched[i];
        page_free(V2P(b->old), 0), b->old = nullptr, b->live = true, b->new = false;
    }
    x->ntouched = 0;
    return true;
}
static bool in_runs(const Runs *r, uint64_t at)
{
    for (uint32_t i = 0; i < r->n; i++)
        if (at - r->a[i].start < r->a[i].count) return true;
    return false;
}
static bool release(Ext4 *x, const Runs *r) /* these are about to be used for something else: neither the journal nor we have anything to put there */
{
    uint64_t sum = 0;
    for (uint32_t i = 0; i < r->n; i++) sum += r->a[i].count;
    if (!sum) return true;
    if (sum < x->nblock) {
        for (int pass = 0; pass < 2; pass++)
            for (uint32_t i = 0; i < r->n; i++)
                for (uint64_t k = 0; k < r->a[i].count; k++) {
                    Block *b = cached(x, r->a[i].start + k);
                    if (b && !pass && b->live && !checkpoint(x)) return false;
                    if (b && pass) uncache(x, b);
                }
        return true;
    }
    for (int pass = 0; pass < 2; pass++)
        for (uint32_t i = 0; i < countof(x->hash); i++)
            for (Block *b = x->hash[i], *next; b; b = next) {
                next = b->next;
                if (!pass && !b->live) continue;
                if (!in_runs(r, b->at)) continue;
                if (!pass && !checkpoint(x)) return false;
                if (pass) uncache(x, b);
            }
    return true;
}
static bool orphans(Ext4 *x) /* files that Linux had not got round to removing when it was stopped, once */
{
    x->cleaned = true;
    for (uint32_t i = 0; i < x->orphans.n; i++) {
        In *c = x->orphans.a[i].count ? nullptr : in_get(x, x->orphans.a[i].start);
        if (!x->orphans.a[i].count && (!c || !pieces(x, c) || !cut(x, c, UP(lohi(c->raw->size_lo, c->raw->size_hi), PAGE) / PAGE, ~0ull, false, false))) return false;
        for (uint64_t k = 0; k < x->orphans.a[i].count; k++) {
            In *n = in_get(x, x->orphans.a[i].start + k);
            if (!n || !drop(x, n, true)) return false;
            mutex_lock(&x->v->lock), ext4_ino_free(x->v, n->ino), mutex_unlock(&x->v->lock);
        }
    }
    Super4 *s = super4(x, false);
    if (!s) return false;
    if (s->last_orphan) {
        if (!(s = super4(x, true))) return false;
        s->last_orphan = 0;
    }
    if (!(s->compat & C_ORPHANS) || !(s->ro_compat & R_ORPHANS)) return true;
    In *n = in_get(x, s->orphan_ino);
    if (!n || !pieces(x, n)) return false;
    for (uint64_t k = 0, nb = lohi(n->raw->size_lo, n->raw->size_hi) / PAGE; k < nb; k++) {
        uint64_t at = disk_of(n, k);
        uint8_t *d = at ? block(x, at, true, false) : nullptr;
        if (!d) return fail(x, "its list of orphans is damaged");
        memset(d, 0, PAGE - 8);
        if (x->csum) *(uint32_t *)(d + PAGE - 4) = crc32c(crc32c(inode_seed(x, n->ino, n->raw), &at, 8), d, PAGE - 8);
    }
    if (!(s = super4(x, true))) return false;
    s->ro_compat &= ~(uint32_t)R_ORPHANS;
    return true;
}
/* May the change end here, though more records follow? Not if a file that has no name just now is about to get one. */
static bool may_end(Ext4 *x, const uint8_t *p, size_t n)
{
    for (const MfsRec *r; n; p += r->size, n -= r->size) {
        r = (const MfsRec *)p;
        if (r->type != MFS_NAME) continue;
        In *o = x->in[r->u.name.ino % countof(x->in)];
        while (o && o->ino != r->u.name.ino) o = o->next;
        if (o && nameless(o)) return false;
    }
    return true;
}
long ext4_commit(Vol *v, const uint8_t *recs, size_t n, Runs *frees)
{
    Ext4 *x = v->p->x;
    x->frees = frees;
    if (x->nblock > KEEP_BLOCKS)
        for (uint32_t i = 0; i < countof(x->hash); i++)
            for (Block *b = x->hash[i], *next; b; b = next)
                if (next = b->next, !b->live) uncache(x, b);
    bool ok = !x->bad && ((!n && !frees->n) || x->cleaned || orphans(x));
    const uint32_t most = (x->jlen - x->jfirst) / 2;
    uint32_t since = 0;
    for (const MfsRec *r; ok && n; recs += r->size, n -= r->size) {
        r = (const MfsRec *)recs;
        if (x->ntouched > most && !(since++ % 64) && may_end(x, recs, n)) ok = settle(x) && journal(x);
        ok = ok && apply(x, r);
    }
    ok = ok && settle(x) && journal(x) && release(x, frees);
    ins_drop(x);
    if (!ok) kprintf("%s: %s\n", v->name, x->bad);
    return ok ? 0 : -EIO;
}
/* ---- it gets larger, while it is in use ----

   Its disk has (part.c). New groups of blocks follow the old ones, each with its own tables in itself; where they are is said in blocks after the first that were kept free for that
   when it was made (file 7 has them, and their copies). A step at a time, so that the journal has room for it; after each the file system is whole. */

static uint32_t copies(const Super4 *s, uint64_t g) /* groups before g, but for the first, that have copies of the first block */
{
    uint32_t n = 0;
    for (uint64_t k = 1; k < g; k++) n += has_super(s, k);
    return n;
}
static void set_wide(uint32_t *lo, uint32_t *hi, bool both, uint64_t v)
{
    *lo = (uint32_t)v;
    if (both) *hi = (uint32_t)(v >> 32);
}
static bool room_for(Ext4 *x, uint64_t ng) /* what is known here of each group */
{
    VolPrivate *p = x->v->p;
    Group *g = kzalloc(ng * sizeof *g), *g0 = p->g;
    uint64_t **in = kzalloc(ng * sizeof *in), **in0 = x->inodes;
    uint32_t *left = kzalloc(ng * sizeof *left), *left0 = x->ileft;
    uint8_t *dirty = kzalloc(ng), *dirty0 = x->dirty;
    bool ok = g && in && left && dirty;
    for (uint64_t k = x->ngroups; ok && k < ng; k++) {
        const uint64_t pa = page_alloc(0);
        if (!(ok = pa)) break;
        memset(P2V(pa), 0xff, PAGE), g[k].bits = P2V(pa), left[k] = x->ipg; /* (nobody gets anything there yet) */
    }
    if (!ok) {
        for (uint64_t k = x->ngroups; g && k < ng; k++)
            if (g[k].bits) page_free(V2P(g[k].bits), 0);
        return kfree(g), kfree(in), kfree(left), kfree(dirty), false;
    }
    mutex_lock(&x->v->lock);
    memcpy(g, g0, x->ngroups * sizeof *g), memcpy(in, in0, x->ngroups * sizeof *in), memcpy(left, left0, x->ngroups * sizeof *left), memcpy(dirty, dirty0, x->ngroups);
    p->g = g, x->inodes = in, x->ileft = left, x->dirty = dirty;
    mutex_unlock(&x->v->lock);
    return kfree(g0), kfree(in0), kfree(left0), kfree(dirty0), true;
}
static bool zeroes(Ext4 *x, uint64_t at, uint64_t n) /* straight to the disk: nobody has these yet */
{
    memset(x->v->p->io, 0, MFS_CHUNK_BLOCKS * PAGE);
    for (uint32_t k; n; at += k, n -= k) {
        k = (uint32_t)MIN(n, MFS_CHUNK_BLOCKS);
        if (blocks_rw(x->v, at, k, x->v->p->io, true)) return fail(x, "writing failed");
    }
    return true;
}
static bool grow(Ext4 *x, uint64_t to) /* one step */
{
    Vol *v = x->v;
    const uint64_t was = x->nblocks, og = x->ngroups, ng = (to + BPB - 1) / BPB, tn = (x->ipg * (uint64_t)x->isize + PAGE - 1) / PAGE;
    const uint32_t od = (uint32_t)((og + x->per - 1) / x->per), nd = (uint32_t)((ng + x->per - 1) / x->per);
    const bool wide = x->dsize >= 64;
    if ((was % BPB && !block_bits(x, og - 1)) /* (it is written out while its end is where it was) */ || !room_for(x, ng)) return fail(x, "no memory");
    Super4 *s = super4(x, true);
    if (!s) return false;
    const uint32_t res = s->reserved_gdt - (nd - od);
    x->nblocks = to, x->ngroups = (uint32_t)ng;
    if (s->compat & 0x10) { /* file 7: its blocks that are descriptions now are its no more, and it has the copies' in the new groups */
        uint32_t off;
        const uint64_t at = inode_at(x, 7, &off, false);
        uint8_t *t = at ? block(x, at, true, false) : nullptr;
        Inode *i = (Inode *)(t + off);
        uint32_t *of = t ? (uint32_t *)block(x, i->block[13], true, false) : nullptr;
        if (!of) return false;
        const uint32_t had = copies(s, og);
        for (uint32_t k = od; k < nd; k++) {
            if (of[k % 1024] != 1 + k) return fail(x, "what it kept to get larger is not as it should be");
            of[k % 1024] = 0, i->sectors_lo -= (had + 1) * 8;
            if (!block(x, 1 + k, true, true)) return false;
        }
        for (uint64_t g = og; g < ng; g++) {
            if (!has_super(s, g)) continue;
            const uint32_t n = copies(s, g);
            for (uint32_t k = 0; k < res; k++) {
                if (of[(nd + k) % 1024] != 1 + nd + k) return fail(x, "what it kept to get larger is not as it should be");
                uint32_t *b = (uint32_t *)block(x, 1 + nd + k, true, false);
                if (!b) return false;
                b[n] = (uint32_t)(g * BPB + 1 + nd + k);
            }
            i->sectors_lo += res * 8;
        }
        if (x->csum) {
            const uint32_t c = inode_sum(x, 7, i);
            i->crc_lo = (uint16_t)c;
            if (x->isize > 128 && i->extra >= 4) i->crc_hi = (uint16_t)(c >> 16);
        }
    }
    if (was % BPB && !take(x, was, MIN(to, og * BPB) - was, false)) return false;
    for (uint64_t g = og; g < ng; g++) {
        const uint64_t base = g * BPB, bb = base + (has_super(s, g) ? 1 + nd + res : 0);
        const uint32_t n = group_blocks(x, g), used = (uint32_t)(bb + 2 + tn - base);
        Desc *d = desc(x, g, true);
        uint64_t *b = (uint64_t *)block(x, bb, true, true), *i = (uint64_t *)block(x, bb + 1, true, true);
        if (!d || !b || !i) return false;
        if ((has_super(s, g) && !zeroes(x, base, bb - base)) || (!x->gcsum && !zeroes(x, bb + 2, tn))) return false;
        memset(d, 0, x->dsize);
        set_wide(&d->blocks_lo, &d->blocks_hi, wide, bb), set_wide(&d->inodes_lo, &d->inodes_hi, wide, bb + 1), set_wide(&d->table_lo, &d->table_hi, wide, bb + 2);
        PUT16(x, d, free_blocks, n - used);
        PUT16(x, d, free_inodes, x->ipg);
        if (x->gcsum) { /* (nothing is in that table, and nobody has cleared it) */
            d->flags = G_INODES_NEW;
            PUT16(x, d, unused, x->ipg);
        }
        put_bits(b, 0, used, true);
        if (n < BPB) put_bits(b, n, BPB - n, true);
        if (x->ipg < BPB) put_bits(i, x->ipg, BPB - x->ipg, true);
        x->dirty[g] = 3, x->dfree += n - used, x->difree += x->ipg;
    }
    if (!(s = super4(x, true))) return false;
    s->blocks_lo = (uint32_t)to, s->blocks_hi = (uint32_t)(to >> 32), s->inodes += x->ipg * (uint32_t)(ng - og), s->reserved_gdt = (uint16_t)res;
    memset((uint8_t *)s + 0x248, 0, 4); /* how much its tables take: whoever wants to know may count */
    if (!settle(x) || !journal(x) || !(s = super4(x, false))) return false;
    memcpy(x->super, (uint8_t *)s - 1024, PAGE);
    mutex_lock(&v->lock);
    v->nblocks = to;
    if (was % BPB) vol_unalloc(v, was, MIN(to, og * BPB) - was);
    for (uint64_t g = og; g < ng; g++) {
        const uint32_t used = (has_super(s, g) ? 1 + nd + res : 0) + 2 + (uint32_t)tn;
        vol_unalloc(v, g * BPB + used, group_blocks(x, g) - used);
    }
    mutex_unlock(&v->lock);
    return true;
}
static bool copies_write(Ext4 *x) /* the first block and the descriptions, for who has to mend it one day. They are nobody's else, and no change depends on them */
{
    const Super4 *s = super4(x, false);
    uint8_t *one = kzalloc(PAGE);
    bool ok = s && one;
    for (uint64_t g = 1; ok && g < x->ngroups; g++) {
        if (!has_super(s, g)) continue;
        Super4 *c = (Super4 *)one;
        *c = *s, c->group = (uint16_t)g, c->incompat &= ~(uint32_t)I_RECOVER, super_sum(x, c);
        ok = !blocks_rw(x->v, g * BPB, 1, one, true);
        for (uint32_t k = 0; ok && !(s->incompat & I_META_BG) && k < (x->ngroups + x->per - 1) / x->per; k++) {
            const uint8_t *d = block(x, 1 + k, false, false);
            ok = d && !blocks_rw(x->v, g * BPB + 1 + k, 1, (void *)(uintptr_t)d, true);
        }
    }
    kfree(one);
    return ok || fail(x, "writing failed");
}
long ext4_grow(Vol *v, uint64_t to) /* (commit, and nothing waits to be written) */
{
    Ext4 *x = v->p->x;
    Runs none = {0};
    if (x->bad) return -EIO;
    const Super4 *s = (const Super4 *)(x->super + 1024);
    const uint64_t tn = (x->ipg * (uint64_t)x->isize + PAGE - 1) / PAGE;
    const uint32_t room = x->jlen - x->jfirst, all = s->reserved_gdt + (x->ngroups + x->per - 1) / x->per;
    if (x->bpg != BPB) return to == x->nblocks ? 0 : (kprintf("%s: it can only be made larger while it is not mounted, for how it was made\n", v->name), -EOPNOTSUPP);
    if (to > v->b->nblocks / (PAGE / v->b->block_size)) return -EINVAL;
    if (to % BPB && to % BPB < 1 + all + 2 + tn + 50 && to / BPB >= x->ngroups) to -= to % BPB; /* a last group that would have room for little but its tables */
    if (to <= x->nblocks) return to == x->nblocks || (to / BPB * BPB <= x->nblocks && x->nblocks % BPB == 0) ? 0 : -EINVAL;
    const uint64_t ng = (to + BPB - 1) / BPB;
    const uint32_t nd = (uint32_t)((ng + x->per - 1) / x->per);
    if (to >> 32 || ng * x->ipg >> 32 || s->incompat & I_META_BG) return -EOPNOTSUPP;
    if (nd > all || (nd > (x->ngroups + x->per - 1) / x->per && !(s->compat & 0x10))) return kprintf("%s: it was not made to get that large\n", v->name), -EPERM;
    if (room < all + 300u) return -EOPNOTSUPP;
    const uint64_t most = MIN((room - all - 200u) / 4, 1024u); /* groups at a time */
    x->frees = &none;
    bool ok = x->cleaned || (orphans(x) && settle(x) && journal(x));
    while (ok && x->nblocks < to) ok = grow(x, MIN(to, (x->nblocks / BPB + most) * BPB));
    ok = ok && copies_write(x) && all_there(x);
    ins_drop(x);
    if (!ok) return kprintf("%s: %s\n", v->name, x->bad), -EIO;
    kprintf("%s: it has %lu MiB now\n", v->name, x->nblocks * PAGE / MiB);
    return 0;
}
long ext4_rest(Vol *v)
{
    Ext4 *x = v->p->x;
    if (!x->open || x->bad) return x->bad ? -EIO : 0;
    x->jhead = x->jfirst;
    bool ok = checkpoint(x);
    ok = ok && jsuper_write(x, 0) && all_there(x) && super_mark(x, false) && all_there(x);
    x->open = !ok, x->jhead = x->jfirst;
    return ok ? 0 : -EIO;
}

/* What Linux left in the journal when it was stopped, or we, goes to its place now. */
typedef struct {
    uint64_t at;
    uint32_t seq;
} Revoked;
static uint8_t *jread(Ext4 *x, uint32_t i, uint32_t *have, uint32_t *from) /* the window is v->p->io */
{
    if (i < *from || i >= *from + *have) {
        uint32_t run;
        uint64_t d = journal_at(x, i, &run);
        run = MIN(run, MFS_CHUNK_BLOCKS);
        if (!run || blocks_rw(x->v, d, run, x->v->p->io, false)) return *have = 0, fail(x, "its journal cannot be read"), nullptr;
        *from = i, *have = run;
    }
    return x->v->p->io + (i - *from) * PAGE;
}
static bool replay(Ext4 *x)
{
    const uint32_t *js = (const uint32_t *)x->jsuper;
    uint32_t start = be(js[7]), first = be(js[6]), inc = be(js[10]), end = first, have = 0, from = 0, nrev = 0, crev = 0, count = 0;
    bool sums = inc & (J_CSUM2 | J_CSUM3), ok = true;
    uint32_t each = inc & J_CSUM3 ? 16 : 8 + (inc & J_CSUM2 ? 2 : 0) + (inc & J_64BIT ? 4 : 0), last = PAGE - (sums ? 4 : 0);
    Revoked *rev = nullptr;
    uint8_t *own = P2V(page_alloc(0));
    if (start && (start < x->jfirst || start >= x->jlen)) return fail(x, "its journal is damaged");
    if ((uint64_t)own == DMAP_BASE) return fail(x, "no memory");
#define NEXT_J(i) ((i) + 1 == x->jlen ? x->jfirst : (i) + 1)
    for (int pass = 0; ok && start && pass < 2; pass++) { /* how far it goes, and what is not to be written; then the blocks */
        uint32_t seq = first, i = start;
        for (uint32_t steps = 0; ok && steps < x->jlen && (!pass || seq != end); steps++) {
            const uint8_t *b = jread(x, i, &have, &from);
            if (!b) ok = false;
            if (!ok) break;
            memcpy(own, b, PAGE);
            const uint32_t *h = (const uint32_t *)own;
            uint32_t type = be(h[1]), was = 0;
            if (h[0] != be(JMAGIC) || h[2] != be(seq)) break;
            uint32_t *sum = type == 2 ? (uint32_t *)own + 4 : (uint32_t *)own + 1023;
            if (sums && (type == 1 || type == 2 || type == 5)) {
                was = *sum, *sum = 0;
                if (was != be(crc32c(x->jseed, own, PAGE))) break; /* cut off there, or damaged: Linux takes it for the end as well */
            }
            i = NEXT_J(i);
            if (type == 2) {
                seq++;
                if (!pass) end = seq;
            } else if (type == 5 && !pass) {
                uint32_t w = inc & J_64BIT ? 8 : 4, n = MIN(be(h[3]), last);
                for (uint32_t o = 16; ok && o + w <= n; o += w) {
                    if (nrev == crev) {
                        Revoked *a = kmalloc((crev = MAX(2 * crev, 256)) * sizeof *a);
                        if (a && nrev) memcpy(a, rev, nrev * sizeof *a);
                        kfree(rev), rev = a;
                        if (!a) ok = fail(x, "no memory");
                    }
                    if (ok) rev[nrev++] = (Revoked){w == 8 ? lohi(be(*(uint32_t *)(own + o + 4)), be(*(uint32_t *)(own + o))) : be(*(uint32_t *)(own + o)), seq};
                }
            } else if (type == 1) {
                uint32_t crc0 = crc32c(x->jseed, &(uint32_t){be(seq)}, 4);
                for (uint32_t o = 12, flags = 0; ok && !(flags & 8) && o + each <= last; o += each + (flags & 2 ? 0 : 16), i = NEXT_J(i)) {
                    const uint8_t *t = own + o;
                    uint32_t crc = 0;
                    uint64_t at = be(*(uint32_t *)t);
                    if (inc & J_CSUM3) flags = be(*(uint32_t *)(t + 4)), at |= (uint64_t)be(*(uint32_t *)(t + 8)) << 32, crc = be(*(uint32_t *)(t + 12));
                    else {
                        flags = (uint32_t)(t[6] << 8 | t[7]), crc = (uint32_t)(t[4] << 8 | t[5]);
                        if (inc & J_64BIT) at |= (uint64_t)be(*(uint32_t *)(t + 8)) << 32;
                    }
                    bool skip = !pass;
                    for (uint32_t k = 0; !skip && k < nrev; k++) skip = rev[k].at == at && (int32_t)(rev[k].seq - seq) >= 0;
                    if (skip) continue;
                    uint8_t *d = jread(x, i, &have, &from);
                    if (!d) ok = false;
                    else if (at >= x->nblocks) ok = fail(x, "its journal is damaged");
                    else if (sums && (inc & J_CSUM3 ? crc != crc32c(crc0, d, PAGE) : crc != (crc32c(crc0, d, PAGE) & 0xffff))) ok = fail(x, "its journal is damaged");
                    if (!ok) break;
                    if (flags & 1) memcpy(d, &(uint32_t){be(JMAGIC)}, 4);
                    if (blocks_rw(x->v, at, 1, d, true)) ok = fail(x, "writing failed");
                    count++;
                }
            } else if (type != 5)
                break;
        }
    }
    kfree(rev), page_free(V2P(own), 0);
    x->jseq = end + 1; /* (nothing that is left there can be taken for the next) */
    if (!ok || !start) return ok;
    kprintf("%s: its journal had %u blocks in %u changes that were not in their places yet\n", x->v->name, count, end - first);
    return all_there(x) && jsuper_write(x, 0) && all_there(x);
}
static bool journal_open(Ext4 *x, uint32_t ino)
{
    In n = {.ino = ino, .is = THERE, .raw = kzalloc(MAX(x->isize, sizeof(Inode)))};
    uint32_t off, run;
    uint64_t at = n.raw ? inode_at(x, ino, &off, false) : 0;
    const uint8_t *t = at ? block(x, at, false, false) : nullptr;
    if (t) memcpy(n.raw, t + off, x->isize);
    bool ok = t && pieces(x, &n) && n.n;
    if (ok && (ok = (x->jext = kmalloc(n.n * sizeof *x->jext)))) {
        for (uint32_t i = 0; i < n.n; i++) x->jext[i] = (Ext){n.p[i].at, n.p[i].disk, n.p[i].count};
        x->njext = n.n, x->jlen = (uint32_t)(lohi(n.raw->size_lo, n.raw->size_hi) / PAGE);
    }
    kfree(n.raw), kfree(n.p), kfree(n.tree);
    if (!ok || !(at = journal_at(x, 0, &run)) || blocks_rw(x->v, at, 1, x->jsuper, false)) return fail(x, "its journal cannot be read");
    const uint32_t *s = (const uint32_t *)x->jsuper;
    if (s[0] != be(JMAGIC) || be(s[1]) != 4 || be(s[3]) != PAGE || be(s[4]) > x->jlen || be(s[5]) < 1 || be(s[4]) < be(s[5]) + 64) return fail(x, "its journal is damaged");
    if (be(s[10]) & ~(uint32_t)(J_REVOKE | J_64BIT | J_ASYNC | J_CSUM2 | J_CSUM3) || s[11]) return fail(x, "a journal of a kind not known here");
    x->jlen = be(s[4]), x->jhead = x->jfirst = be(s[5]), x->jseed = crc32c(~0u, x->jsuper + 48, 16);
    for (uint32_t i = 0; i < x->jlen; i += run)
        if (!journal_at(x, i, &run)) return fail(x, "a journal with a hole");
    return true;
}

/* ---- mounting ---- */

typedef struct {
    uint64_t at, tag;
} Want;
static void sort_wants(Want *a, uint64_t n)
{
    for (uint64_t i = n / 2, m = n; m > 1;) {
        if (i) i--;
        else {
            Want t = a[--m];
            a[m] = a[0], a[0] = t;
        }
        for (uint64_t k = i, c; (c = 2 * k + 1) < m; k = c) {
            if (c + 1 < m && a[c + 1].at > a[c].at) c++;
            if (a[k].at >= a[c].at) break;
            Want t = a[k];
            a[k] = a[c], a[c] = t;
        }
    }
}
/* All these blocks, in the order that is best for the disk, are read and shown to f. */
static bool all_of(Load *l, Ext4 *x, Want *w, uint64_t n, bool (*f)(Load *l, Ext4 *x, uint64_t tag, const uint8_t *d))
{
    enum { GAP = 16 };
    sort_wants(w, n);
    for (uint64_t i = 0, k; i < n; i = k) {
        for (k = i + 1; k < n && w[k].at - w[k - 1].at <= GAP && w[k].at - w[i].at < MFS_CHUNK_BLOCKS;) k++;
        if (w[k - 1].at >= x->nblocks) return fail(x, "a table past the end");
        if (blocks_rw(x->v, w[i].at, (uint32_t)(w[k - 1].at - w[i].at + 1), x->v->p->io, false)) return fail(x, "it cannot be read");
        for (uint64_t j = i; j < k; j++)
            if (!f(l, x, w[j].tag, x->v->p->io + (w[j].at - w[i].at) * PAGE)) return false;
    }
    return true;
}
static void merge(Ext4 *x, uint64_t g, const uint64_t *bits) /* what is taken in a group, into what the volumes' common part has of all blocks */
{
    Group *to = x->v->p->g;
    if (x->bpg == GROUP) memcpy(to[g].bits, bits, PAGE);
    else
        for (uint32_t i = 0, end; (i = next_bit(bits, i, true)) < group_blocks(x, g); i = end) {
            end = MIN(next_bit(bits, i, false), group_blocks(x, g));
            for (uint64_t at = g * x->bpg + i, left = end - i, k; left; at += k, left -= k) k = MIN(left, GROUP - at % GROUP), put_bits(to[at / GROUP].bits, at % GROUP, (uint32_t)k, true);
        }
}
static uint32_t free_in(Ext4 *x, uint64_t at, uint64_t n) /* so many of those are nobody's */
{
    uint32_t sum = 0;
    for (uint64_t k; n; at += k, n -= k) {
        const uint64_t *b = x->v->p->g[at / GROUP].bits;
        const uint32_t o = at % GROUP;
        k = MIN(n, GROUP - o);
        if (o % 64 || k % 64) k = MIN(k, 64 - o % 64), sum += (uint32_t)k - (uint32_t)__builtin_popcountll(b[o / 64] >> o % 64 & (k == 64 ? ~0ull : (1ull << k) - 1));
        else
            for (uint32_t i = o / 64; i < (o + k) / 64; i++) sum += 64 - (uint32_t)__builtin_popcountll(b[i]);
    }
    return sum;
}
static bool see_blocks(Load *, Ext4 *x, uint64_t g, const uint8_t *d)
{
    Desc *e = desc(x, g, false);
    if (!e) return false;
    uint32_t crc = x->csum ? crc32c(x->seed, d, x->bpg / 8) : 0;
    if (x->csum && (x->dsize >= 64 ? crc != wide16(x, e->blocks_crc_lo, e->blocks_crc_hi) : (crc & 0xffff) != e->blocks_crc_lo)) return fail(x, "a table of blocks is damaged");
    return merge(x, g, (const uint64_t *)d), true;
}
static bool inodes_new(Ext4 *x, uint64_t g)
{
    uint64_t *b = x->inodes[g] ? x->inodes[g] : kzalloc(UP(x->ipg / 8, 8));
    if (b && x->ipg % 64) b[x->ipg / 64] |= ~0ull << x->ipg % 64; /* (there are no such) */
    return x->inodes[g] = b;
}
static bool see_inodes(Load *, Ext4 *x, uint64_t g, const uint8_t *d)
{
    Desc *e = desc(x, g, false);
    if (!e) return false;
    uint32_t crc = x->csum ? crc32c(x->seed, d, x->ipg / 8) : 0;
    if (x->csum && (x->dsize >= 64 ? crc != wide16(x, e->inodes_crc_lo, e->inodes_crc_hi) : (crc & 0xffff) != e->inodes_crc_lo)) return fail(x, "a table of files is damaged");
    memcpy(x->inodes[g], d, x->ipg / 8);
    return inodes_new(x, g);
}
static uint64_t time_of(uint32_t s, uint32_t extra) { int64_t t = (int64_t)(int32_t)s + ((int64_t)(extra & 3) << 32); return t < 0 ? 0 : (uint64_t)t * 1000000000 + MIN(extra >> 2, 999999999u); }
static bool taken_here(Ext4 *x, uint64_t at, uint64_t n)
{
    for (uint64_t k; n; at += k, n -= k) {
        const Group *g = &x->v->p->g[at / BPB];
        uint32_t o = at % BPB;
        k = MIN(n, BPB - o);
        if (!g->bits || next_bit(g->bits, o, false) < o + k) return false;
    }
    return true;
}
static bool see_file(Load *l, Ext4 *x, uint64_t ino, Inode *i)
{
    const Super4 *s = (const Super4 *)(x->super + 1024);
    if (ino != ROOT_INO && ino < s->first_ino) return true;
    if ((s->compat & C_ORPHANS) && ino == s->orphan_ino) return true;
    if (x->csum) {
        uint32_t c = inode_sum(x, ino, i), has = i->crc_lo | (x->isize > 128 && i->extra >= 4 ? (uint32_t)i->crc_hi << 16 : 0);
        if (c != has) return fail(x, "a file's description is damaged");
    }
    uint32_t t = i->mode & S_IFMT;
    if (!kinds[t >> 12]) return fail(x, "a file of a kind not known");
    if (i->flags & (0x800 | 0x100000 | 0x10000000 | 0x200000)) return fail(x, "a file that is stored in a way not known here"); /* encrypted, verity, data in the inode, attributes in a file */
    Node *n = ino_new(l, ino, i->mode);
    if (!n) return fail(x, "no memory");
    n->uid = i->uid_lo | (uint32_t)i->uid_hi << 16, n->gid = i->gid_lo | (uint32_t)i->gid_hi << 16;
    n->marks = i->flags & MARKS;
    n->mtime = time_of(i->mtime, x->isize > 128 && i->extra >= 12 ? i->mtime_extra : 0);
    n->atime = time_of(i->atime, x->isize > 128 && i->extra >= 16 ? i->atime_extra : 0), n->ctime = time_of(i->ctime, x->isize > 128 && i->extra >= 8 ? i->ctime_extra : 0);
    Area a;
    if (in_inode(x, i, &a, false) && !attrs_see(x, n, &a)) return false;
    if (acl_of(i) && (!taken_here(x, acl_of(i), 1) || !runs_add(&x->acls, acl_of(i), (uint64_t)n, false))) return fail(x, "attributes in a block that is free");
    uint64_t size = lohi(i->size_lo, i->size_hi);
    if (t == S_IFREG) n->size = n->dsize = size;
    if (t == S_IFCHR || t == S_IFBLK) {
        uint32_t d = i->block[1];
        n->rdev = i->block[0] ? DEV(i->block[0] >> 8 & 0xff, i->block[0] & 0xff) : DEV(d >> 8 & 0xfff, (d & 0xff) | (d >> 12 & 0xfff00));
    }
    if (t == S_IFLNK) {
        if (size >= (mapped(x, i) ? PAGE : FAST_LINK)) return fail(x, "a link that is too long");
        if (!(n->link = kzalloc(size + 1))) return fail(x, "no memory");
        n->size = size;
        if (!mapped(x, i)) memcpy(n->link, i->link, size);
    }
    if (!mapped(x, i)) return true;
    In f = {.ino = ino, .is = THERE, .raw = i};
    bool ok = pieces(x, &f), past = false;
    for (uint32_t k = 0; ok && k < f.n; k++) {
        Piece4 p = f.p[k];
        uint64_t end = UP(size, PAGE) / PAGE;
        if (!taken_here(x, p.disk, p.count)) ok = fail(x, "a file with blocks that are free");
        if (p.blank || !ok) continue;
        if (p.at + p.count > end) { /* Linux was cutting it off: nobody is to see that */
            past = true;
            ok = runs_add(&x->v->p->frees, p.disk + (MAX(end, p.at) - p.at), p.at + p.count - MAX(end, p.at), true) || fail(x, "no memory");
            if (p.at >= end) continue;
            p.count = end - p.at;
        }
        if (ok && !map_put(n, p.at, p.disk, p.count)) ok = fail(x, "no memory");
    }
    if (ok && past) ok = runs_add(&x->orphans, ino, 0, false) || fail(x, "no memory"); /* (0 of them: it is only to be cut) */
    kfree(f.p), kfree(f.tree);
    return ok;
}
static bool see_table(Load *l, Ext4 *x, uint64_t first, const uint8_t *d) /* files from number `first` on */
{
    uint64_t *copy = kmalloc(MAX(x->isize, sizeof(Inode)));
    if (!copy) return fail(x, "no memory");
    bool ok = true;
    for (uint32_t k = 0; ok && k < PAGE / x->isize; k++) {
        uint64_t ino = first + k, i = (ino - 1) % x->ipg;
        if (!(x->inodes[(ino - 1) / x->ipg][i / 64] >> i % 64 & 1)) continue;
        memset(copy, 0, sizeof(Inode)), memcpy(copy, d + k * x->isize, x->isize);
        ok = see_file(l, x, ino, (Inode *)copy); /* (it may read others; d stays) */
    }
    kfree(copy);
    return ok;
}
static bool see_attrs(Load *, Ext4 *x, uint64_t tag, const uint8_t *d)
{
    uint8_t *b = (uint8_t *)(uintptr_t)d;
    for (uint64_t i = tag; i < x->acls.n && x->acls.a[i].start == x->acls.a[tag].start; i++) /* (everybody's who shares it) */
        if (!block_sound(x, x->acls.a[i].start, (uint32_t *)b) || !attrs_see(x, (Node *)x->acls.a[i].count, &(Area){b, b + XHEAD, b + PAGE})) return false;
    return true;
}
static bool see_link(Load *, Ext4 *, uint64_t tag, const uint8_t *d)
{
    Node *n = (Node *)tag;
    memcpy(n->link, d, n->size);
    return true;
}
static bool see_dir(Load *l, Ext4 *x, uint64_t tag, const uint8_t *d)
{
    Node *n = (Node *)tag;
    const Dirent *e0 = (const Dirent *)d;
    if (!e0->ino && e0->size == PAGE) return true; /* (of an index) */
    for (uint32_t at = 0; at < dir_end(x);) {
        const Dirent *e = next_ent(x, (uint8_t *)(uintptr_t)d, &at);
        if (!e) return false;
        if (!e->ino || (e->name[0] == '.' && (e->len == 1 || (e->len == 2 && e->name[1] == '.')))) continue;
        Node *o = by_ino(l, e->ino);
        if (!o || !e->len || ent_find(n, e->name, e->len) || (TYPE(o) == S_IFDIR && (o->nlink || o == n))) return fail(x, "a name for nothing");
        Ent *c = ent_new(e->name, e->len);
        if (!c) return fail(x, "no memory");
        ent_attach(n, c, o);
    }
    return true;
}
static bool load(Load *l, Ext4 *x)
{
    Vol *v = x->v;
    VolPrivate *p = v->p;
    const Super4 *s = (const Super4 *)(x->super + 1024);
    uint64_t tn = (x->ipg * (uint64_t)x->isize + PAGE - 1) / PAGE, n = 0, nfree = 0;
    Want *w = kmalloc(x->ngroups * sizeof *w);
    uint64_t *new = kmalloc(PAGE);
    const uint64_t all = (x->nblocks + GROUP - 1) / GROUP;
    bool ok = (w && new) || fail(x, "no memory");
    for (uint64_t g = 0, pa; ok && g < all; g++) (pa = page_zalloc(0)) ? (void)(p->g[g].bits = P2V(pa)) : (void)(ok = fail(x, "no memory"));
    for (uint64_t g = 0; ok && g < x->ngroups; g++) { /* what is taken */
        Desc *d = desc(x, g, false);
        if (!d) ok = false;
        else if (x->gcsum && d->crc != desc_sum(x, g, d)) ok = fail(x, "the description of a group is damaged");
        else if (x->gcsum && (d->flags & G_BLOCKS_NEW)) (ok = blocks_new(x, g, new)) ? merge(x, g, new) : (void)0;
        else w[n++] = (Want){GET(x, d, blocks), g};
    }
    ok = ok && all_of(l, x, w, n, see_blocks);
    kfree(new);
    for (uint64_t g = 0; ok && g < all; g++) {
        const uint32_t in = (uint32_t)MIN(x->nblocks - g * GROUP, GROUP), left = free_in(x, g * GROUP, in);
        if (in < GROUP) put_bits(p->g[g].bits, in, GROUP - in, true);
        p->g[g].nfree = left, nfree += left, p->g[g].most = left ? GROUP : 0;
    }
    n = 0;
    uint64_t tables = 0;
    for (uint64_t g = 0; ok && g < x->ngroups; g++) {
        Desc *d = desc(x, g, false);
        if (free_in(x, g * x->bpg, group_blocks(x, g)) != GET16(x, d, free_blocks)) ok = fail(x, "a group's free blocks are not as many as it says");
        x->ileft[g] = x->ipg;
        if (x->gcsum && (d->flags & G_INODES_NEW)) continue;
        if (!inodes_new(x, g)) ok = fail(x, "no memory");
        w[n++] = (Want){GET(x, d, inodes), g};
        tables += (x->ipg - (x->gcsum ? MIN(GET16(x, d, unused), x->ipg) : 0) + PAGE / x->isize - 1) / (PAGE / x->isize);
    }
    ok = ok && all_of(l, x, w, n, see_inodes);
    kfree(w), w = ok ? kmalloc(MAX(tables, 1) * sizeof *w) : nullptr;
    if (ok && !w) ok = fail(x, "no memory");
    n = 0;
    for (uint64_t g = 0; ok && g < x->ngroups; g++) { /* the files */
        if (!x->inodes[g]) continue;
        Desc *d = desc(x, g, false);
        x->ileft[g] += UP(x->ipg, 64) - x->ipg;
        for (uint32_t i = 0; i < UP(x->ipg, 64) / 64; i++) x->ileft[g] -= (uint32_t)__builtin_popcountll(x->inodes[g][i]);
        uint32_t per = PAGE / x->isize, used = x->ipg - (x->gcsum ? MIN(GET16(x, d, unused), x->ipg) : 0);
        for (uint32_t k = 0; k * per < used && k < tn; k++) {
            uint64_t any = x->inodes[g][k * per / 64] >> k * per % 64 & (per == 64 ? ~0ull : (1ull << per) - 1);
            if (any) w[n++] = (Want){GET(x, d, table) + k, g * x->ipg + k * per + 1};
        }
    }
    /* (see_file reads blocks of trees one by one: through x's own memory, not the window) */
    ok = ok && all_of(l, x, w, n, see_table);
    kfree(w), w = nullptr, n = 0;
    if (ok && x->acls.n) { /* attributes with names, in blocks */
        static_assert(sizeof(Want) == sizeof *x->acls.a);
        sort_wants((Want *)x->acls.a, x->acls.n);
        if (!(w = kmalloc(x->acls.n * sizeof *w))) ok = fail(x, "no memory");
        for (uint64_t i = 0; ok && i < x->acls.n; i++)
            if (!i || x->acls.a[i].start != x->acls.a[i - 1].start) w[n++] = (Want){x->acls.a[i].start, i};
        ok = ok && all_of(l, x, w, n, see_attrs);
        kfree(w), w = nullptr;
    }
    kfree(x->acls.a), x->acls = (Runs){0};
    for (int pass = 0; ok && pass < 2; pass++) { /* links that are long; then directories. Their blocks are not the nodes' own from then on, but the tables' */
        uint64_t c = 0;
        n = 0;
        for (Node *o = v->nodes; o; o = o->vnext) c += TYPE(o) == (pass ? S_IFDIR : S_IFLNK) ? o->nmapped : 0;
        if (!(w = kmalloc(MAX(c, 1) * sizeof *w))) ok = fail(x, "no memory");
        for (Node *o = v->nodes; ok && o; o = o->vnext) {
            if (TYPE(o) != (pass ? S_IFDIR : S_IFLNK)) continue;
            for (uint32_t i = 0; i < o->next; i++)
                for (uint64_t k = 0; k < o->ext[i].count; k++) w[n++] = (Want){o->ext[i].disk + k, (uint64_t)o};
            kfree(o->ext), o->ext = nullptr, o->next = o->cext = 0, o->nmapped = 0;
        }
        ok = ok && all_of(l, x, w, n, pass ? see_dir : see_link);
        kfree(w), w = nullptr;
    }
    atomic_store(&v->nfree, (long)nfree);
    v->root = ok ? by_ino(l, ROOT_INO) : nullptr;
    if (ok && (!v->root || TYPE(v->root) != S_IFDIR)) ok = fail(x, "it has no root directory");
    for (Node *o = v->nodes; ok && o; o = o->vnext)
        if (!o->nlink && o != v->root && !runs_add(&x->orphans, o->ino, 1, true)) ok = fail(x, "no memory");
    if (ok && (s->last_orphan || x->orphans.n)) kprintf("%s: files that were being removed when it was stopped are gone with the next change\n", v->name);
    return ok;
}
bool ext4_is(const uint8_t *two) { return ((const Super4 *)(two + 1024))->magic == 0xef53; }
static const char *known(const Super4 *s, const Blk *b)
{
    const uint32_t incompat = I_FILETYPE | I_RECOVER | I_META_BG | I_EXTENTS | I_64BIT | I_FLEX_BG | I_CSUM_SEED;
    const uint32_t ro = R_SPARSE | R_LARGE | R_HUGE | R_GDT_CSUM | R_DIR_NLINK | R_EXTRA_ISIZE | R_CSUM | R_ORPHANS;
    uint64_t n = lohi(s->blocks_lo, s->incompat & I_64BIT ? s->blocks_hi : 0);
    if (s->log_block != 2) return "its blocks are not of 4 KiB";
    if (!(s->compat & 4) || !s->journal_ino || s->journal_dev) return "it has no journal of its own";
    if (!(s->incompat & I_EXTENTS)) return "it is older than ext4";
    if ((s->incompat & ~incompat) || (s->ro_compat & ~ro) || (s->compat & 0x400 /* fast commits */)) return "it has features that are not known here";
    if (s->blocks_per_group > BPB || s->blocks_per_group < 256 || s->blocks_per_group % 8 || (s->incompat & I_META_BG && s->blocks_per_group != BPB) || !s->inodes_per_group || s->inodes_per_group > BPB || s->inodes_per_group % 8 || s->first || s->inode_size < 128 || s->inode_size > 1024 || (s->inode_size & (s->inode_size - 1)) ||
        ((s->incompat & I_64BIT) && s->desc_size != 64) || n < 64 || n > b->nblocks / (PAGE / b->block_size) || s->revision < 1)
        return "its numbers make no sense";
    if ((s->ro_compat & R_CSUM) && s->checksum != crc32c(~0u, s, offsetof(Super4, checksum))) return "its first block is damaged";
    return nullptr;
}
static void setup(Ext4 *x) /* from the first block, as it is now */
{
    const Super4 *s = (const Super4 *)(x->super + 1024);
    x->csum = s->ro_compat & R_CSUM, x->gcsum = s->ro_compat & (R_CSUM | R_GDT_CSUM);
    x->seed = s->incompat & I_CSUM_SEED ? s->checksum_seed : crc32c(~0u, s->uuid, 16);
    x->nblocks = lohi(s->blocks_lo, s->incompat & I_64BIT ? s->blocks_hi : 0);
    x->bpg = s->blocks_per_group, x->ngroups = (uint32_t)((x->nblocks + x->bpg - 1) / x->bpg), x->ipg = s->inodes_per_group, x->isize = s->inode_size;
    x->dsize = s->incompat & I_64BIT ? 64 : 32, x->per = PAGE / x->dsize;
}
static void forget_all(Ext4 *x)
{
    for (uint32_t i = 0; i < x->ntouched; i++) page_free(V2P(x->touched[i]->old), 0);
    for (uint32_t i = 0; i < countof(x->hash); i++)
        while (x->hash[i]) uncache(x, x->hash[i]);
    x->ntouched = 0;
}
Ext4 *ext4_open(Load *l, const uint8_t *two, const char **bad)
{
    Vol *v = l->v;
    VolPrivate *p = v->p;
    const Super4 *s0 = (const Super4 *)(two + 1024);
    if ((*bad = known(s0, v->b))) return nullptr;
    Ext4 *x = kzalloc(sizeof *x);
    *bad = "no memory";
    if (!x) return nullptr;
    x->v = v;
    if (!(x->super = kmalloc(PAGE)) || !(x->jsuper = P2V(page_zalloc(0))) || (uint64_t)x->jsuper == DMAP_BASE) {
        if ((uint64_t)x->jsuper == DMAP_BASE) x->jsuper = nullptr;
        return ext4_free(x), nullptr;
    }
    memcpy(x->super, two, PAGE), setup(x);
    const Super4 *s = (const Super4 *)(x->super + 1024);
    bool dirty = s->incompat & I_RECOVER;
    bool ok = journal_open(x, s->journal_ino) && replay(x);
    if (ok && dirty) { /* that may have been any of the tables */
        forget_all(x);
        ok = !blocks_rw(v, 0, 1, p->io, false) || fail(x, "it cannot be read");
        if (ok) memcpy(x->super, p->io, PAGE);
        if (ok && known(s, v->b)) ok = fail(x, known(s, v->b));
        if (ok) setup(x), ok = super_mark(x, false) && all_there(x);
    }
    v->nblocks = x->nblocks;
    p->g = ok ? kzalloc(x->ngroups * sizeof *p->g) : nullptr;
    x->inodes = kzalloc(x->ngroups * sizeof *x->inodes), x->ileft = kzalloc(x->ngroups * sizeof *x->ileft), x->dirty = kzalloc(x->ngroups);
    if (ok && (!p->g || !x->inodes || !x->ileft || !x->dirty)) ok = fail(x, "no memory");
    ok = ok && load(l, x);
    if (ok && ((s->state & 2) || !(s->state & 1))) kprintf("%s: Linux found errors on it once: e2fsck should look at it\n", v->name);
    if (!ok) {
        *bad = x->bad;
        return ext4_free(x), nullptr;
    }
    memcpy(p->super.uuid, s->uuid, 16), memcpy(p->super.label, s->label, 16), p->super.label[16] = 0;
    return *bad = nullptr, x;
}
void ext4_free(Ext4 *x)
{
    ins_drop(x), forget_all(x);
    for (uint32_t g = 0; x->inodes && g < x->ngroups; g++) kfree(x->inodes[g]);
    if (x->jsuper) page_free(V2P(x->jsuper), 0);
    kfree(x->touched), kfree(x->super), kfree(x->inodes), kfree(x->ileft), kfree(x->dirty), kfree(x->jext), kfree(x->orphans.a), kfree(x->acls.a), kfree(x);
}
uint64_t ext4_ino(Vol *v)
{
    Ext4 *x = v->p->x;
    for (uint32_t k = 0; k < x->ngroups; k++) {
        uint32_t g = (x->ihint + k) % x->ngroups;
        if (!x->ileft[g]) continue;
        if (!x->inodes[g] && !inodes_new(x, g)) return 0;
        for (uint32_t i = 0; i < UP(x->ipg, 64) / 64; i++)
            if (~x->inodes[g][i]) {
                uint32_t b = (uint32_t)__builtin_ctzll(~x->inodes[g][i]);
                x->inodes[g][i] |= 1ull << b, x->ileft[g]--, x->ihint = g;
                return (uint64_t)g * x->ipg + i * 64 + b + 1;
            }
    }
    return 0;
}
void ext4_ino_free(Vol *v, uint64_t ino)
{
    Ext4 *x = v->p->x;
    uint64_t g = (ino - 1) / x->ipg, i = (ino - 1) % x->ipg;
    x->inodes[g][i / 64] &= ~(1ull << i % 64), x->ileft[g]++;
    if (g < x->ihint) x->ihint = (uint32_t)g;
}
bool ext4_adds_up(Vol *v, uint64_t nfree)
{
    Ext4 *x = v->p->x;
    Super4 *s = super4(x, false);
    uint64_t sum = 0, isum = 0, left = 0;
    for (uint64_t g = 0; s && g < x->ngroups; g++) {
        Desc *d = desc(x, g, false);
        if (!d) return false;
        sum += GET16(x, d, free_blocks), isum += GET16(x, d, free_inodes), left += x->ileft[g];
    }
    bool ok = s && sum == nfree && sum == lohi(s->free_blocks_lo, s->free_blocks_hi) && isum == left && isum == s->free_inodes;
    if (!ok) kprintf("%s: %lu blocks free, the disk has %lu; %lu files, %lu\n", v->name, nfree, sum, left, isum);
    return ok;
}
