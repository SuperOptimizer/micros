/* What the volumes' common part (mfs.c) and ext4.c know of each other. */
#ifndef VOL_H
#define VOL_H
#include "fs.h"
#include "mfs.h"

#define GROUP 32768u /* blocks whose bits fill a page; an ext4's groups are as large */
typedef struct {
    uint64_t *bits; /* 1: somebody's; null: all free */
    uint64_t *stale; /* 1: free, and the disk has not been told; null: none. What is given out before it was is not in it any more */
    uint32_t nfree, most; /* most: no run of free blocks inside it is longer */
} Group;
typedef struct {
    BlkRun *a;
    uint32_t n, cap;
} Runs;
typedef struct {
    uint64_t id, seq, at, left, used; /* where the next chunk goes, and how many blocks there are; how many it has written */
    uint32_t prev;
    Runs runs;
} Log;
typedef struct Ext4 Ext4;
typedef struct VolPrivate {
    Ext4 *x; /* it is one of those; or null */
    MfsSuper super;
    Log log; /* (commit) */
    int slot; /* which super block counted: the other one is written first */
    uint64_t base; /* how long the log was when it was new */
    uint8_t *io; /* MFS_CHUNK_BLOCKS of memory (commit) */
    uint8_t *pend;
    size_t npend, cpend;
    Runs frees; /* blocks given up by what is in pend */
    Runs ifrees; /* and files' numbers, which are used again (ext4) */
    bool freeing; /* and there are some that a vol_commit under way is about to free */
    Group *g;
    uint64_t cursor;
    bool tell;      /* the disk is to be told of what becomes free */
    uint32_t unit;  /* in pieces of so many blocks */
    uint32_t held;  /* free blocks that the disk is being told of just now, which nobody can have until it has answered */
    Mutex trimming; /* held as long as there are any; before `lock` */
} VolPrivate;
typedef struct { /* one that is being mounted */
    Vol *v;
    Node **by_ino; /* a hash, open; each node in it has a reference */
    uint32_t n, cap;
    const char *bad;
} Load;
Node *by_ino(Load *l, uint64_t ino);
Node *ino_new(Load *l, uint64_t ino, uint32_t mode);
bool runs_add(Runs *r, uint64_t start, uint64_t count, bool join);
int blocks_rw(Vol *v, uint64_t at, uint32_t n, void *buf, bool write);
uint32_t next_bit(const uint64_t *bits, uint32_t from, bool set); /* the first from `from` on that is set, or clear; or GROUP */
bool put_bits(uint64_t *bits, uint32_t from, uint32_t n, bool set); /* false: some of them were so already */

/* ext4.c */
bool ext4_is(const uint8_t *two); /* the disk's first two blocks */
Ext4 *ext4_open(Load *l, const uint8_t *two, const char **bad); /* v has its disk, name, p->io: the rest of v is filled in, files and all. Null: *bad */
long ext4_commit(Vol *v, const uint8_t *recs, size_t n, Runs *frees /* and what it frees itself is added */);
long ext4_rest(Vol *v); /* everything is in its place, and the journal empty: as if it had been unmounted. The next change opens it again */
void ext4_free(Ext4 *x);
uint64_t ext4_ino(Vol *v); /* lock held: a number for a new file, or 0: there is none */
void ext4_ino_free(Vol *v, uint64_t ino);
bool ext4_attr_fits(const Attr *all, const char *name, const void *v, size_t size);
bool ext4_adds_up(Vol *v, uint64_t nfree); /* (commit, lock) so many blocks are free, the disk says as well */
#endif
