/* vol: micros's volumes from within: what disks there are, their partitions, a new volume on one, and volumes coming and going.

     vol                                every disk and partition, and what is on it
     vol make DEVICE LABEL [--force]    an empty volume on all of it. --force: whatever is there now
     vol table DISK [--force]           a partition table with nothing in it
     vol add DISK SIZE [NAME]           a partition of so much (500M, 20G, 2T, or all: the longest free stretch)
     vol remove PARTITION [--force]     its place is free; what was in it stays there until something is written over it
     vol mount DEVICE [DIRECTORY]       at /LABEL, or in place of a directory in memory
     vol unmount DEVICE|DIRECTORY       everything of it is on the disk when this returns; refused while anybody uses it

   No partition is moved or changed by any of this, whoever made it. A table is on a disk twice, and is written one copy after
   the other, so that at any moment one is whole.

   DEVICE: /dev/nvme0n1p4, or nvme0n1p4. It speaks to the kernel as any program would (mount(2), files in /dev), and
   writes the format as include/mfs.h has it; tools/mfs.py does the same from Linux. */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "../include/mfs.h"

static int fail(const char *what, const char *why)
{
    fprintf(stderr, "vol: %s: %s\n", what, why);
    return 1;
}
static uint32_t crc32(const void *p, size_t n)
{
    const uint8_t *b = p;
    uint32_t c = ~0u;
    while (n--) {
        c ^= *b++;
        for (int i = 0; i < 8; i++) c = c >> 1 ^ (c & 1 ? 0xedb88320u : 0);
    }
    return ~c;
}
static const char *device(const char *s) /* its path */
{
    static char t[128];
    if (strchr(s, '/')) return s;
    snprintf(t, sizeof t, "/dev/%s", s);
    return t;
}
static int all(int fd, void *p, size_t n, off_t at, int write) /* 0: all of it went */
{
    for (size_t done = 0; done < n;) {
        ssize_t r = write ? pwrite(fd, (char *)p + done, n - done, at + (off_t)done) : pread(fd, (char *)p + done, n - done, at + (off_t)done);
        if (r <= 0) {
            if (!r) errno = EIO;
            return -1;
        }
        done += (size_t)r;
    }
    return 0;
}
static int super(int fd, MfsSuper *s) /* the one that counts; 0: there is one */
{
    MfsSuper two[2];
    int found = -1;
    if (all(fd, two, sizeof two, 0, 0)) return -1;
    for (int i = 0; i < 2; i++) {
        uint32_t crc = two[i].crc;
        two[i].crc = 0;
        if (two[i].magic == MFS_MAGIC && crc32(&two[i], sizeof two[i]) == crc && (found || two[i].gen > s->gen)) *s = two[i], s->label[sizeof s->label - 1] = 0, found = 0;
    }
    return found;
}
static int good_label(const char *l) { return *l && strlen(l) < 32 && !strchr(l, '/') && strcmp(l, ".") && strcmp(l, ".."); }
static void unescape(char *s) /* as /proc/mounts has it: \040 for a space */
{
    char *d = s;
    for (; *s; d++)
        if (*s == '\\' && s[1] && s[2] && s[3]) *d = (char)((s[1] - '0') * 64 + (s[2] - '0') * 8 + s[3] - '0'), s += 4;
        else *d = *s++;
    *d = 0;
}
static char *mounted(const char *dev, const char *dir, char *of) /* where dev is, or, if that is null, whatever is at dir; null: nowhere. To be freed. of: its device */
{
    FILE *f = fopen("/proc/mounts", "r");
    char *line = NULL, *r = NULL;
    size_t cap = 0;
    while (f && !r && getline(&line, &cap, f) > 0) {
        char *at = strchr(line, ' '), *end = at ? strchr(at + 1, ' ') : NULL;
        if (!end) continue;
        *at++ = *end = 0;
        unescape(at);
        if (dev ? !strcmp(line, dev) : !strcmp(at, dir)) r = strdup(at), snprintf(of, 128, "%s", line);
    }
    free(line);
    if (f) fclose(f);
    return r;
}
static int nothing(const char *p, size_t n)
{
    while (n && !*p) p++, n--;
    return !n;
}
/* Is there anything? Whatever a system or a table of partitions leaves on a disk has a part of it at its start or its end. 1: yes; -1: it cannot be read */
static int taken(int fd, uint64_t size)
{
    enum { SOME = 1 << 20 };
    char *b = malloc(SOME);
    size_t n = size < SOME ? (size_t)size : SOME;
    int r = !b || all(fd, b, n, 0, 0) ? -1 : !nothing(b, n) ? 1 : all(fd, b, n, (off_t)(size - n), 0) ? -1 : !nothing(b, n);
    free(b);
    return r;
}

/* ---- partitions: the GPT ---- */

enum { ENTRIES = 128, TABLE = ENTRIES * 128, REREAD = 0x125f /* BLKRRPART */, SECTOR = 0x1268 /* BLKSSZGET */ };
typedef struct __attribute__((packed)) {
    char sig[8];
    uint32_t rev, size, crc, rsv;
    uint64_t me, other, first, last; /* blocks: this header, the other one; the first and the last that partitions may have */
    uint8_t disk[16];
    uint64_t table;
    uint32_t n, esize, tcrc;
} Head;
typedef struct {
    uint8_t type[16], id[16];
    uint64_t first, last, flags;
    uint16_t name[36];
} Entry;
typedef struct {
    int fd, bs;
    uint64_t blocks;
    Head h; /* the first one's */
    uint64_t table2; /* where the copy's entries are */
    Entry e[ENTRIES];
} Table;
static_assert(sizeof(Head) == 92 && sizeof(Entry) == 128, "");

static int used(const Entry *e)
{
    static const uint8_t none[16];
    return memcmp(e->type, none, 16) != 0;
}
static int head_at(Table *t, uint64_t at) /* 0: there is a whole one, with its entries; 1: not; 2: one that is not of our kind */
{
    static union { Head h; char b[4096]; } u;
    if (all(t->fd, &u, (size_t)t->bs, (off_t)(at * (uint64_t)t->bs), 0) || memcmp(u.h.sig, "EFI PART", 8) || u.h.size < sizeof(Head) || u.h.size > (uint32_t)t->bs || u.h.me != at) return 1;
    uint32_t crc = u.h.crc;
    u.h.crc = 0;
    if (crc32(&u, u.h.size) != crc) return 1;
    if (u.h.size != sizeof(Head) || u.h.n != ENTRIES || u.h.esize != sizeof(Entry)) return 2;
    t->h = u.h;
    if (all(t->fd, t->e, TABLE, (off_t)(u.h.table * (uint64_t)t->bs), 0) || crc32(t->e, TABLE) != u.h.tcrc) return 1;
    return 0;
}
static int geometry(Table *t, int fd)
{
    off_t size = lseek(fd, 0, SEEK_END);
    t->fd = fd;
    if (ioctl(fd, SECTOR, &t->bs) || size < 0 || t->bs < 512 || t->bs > 4096) return -1;
    t->blocks = (uint64_t)size / (uint64_t)t->bs;
    return 0;
}
static int table_read(Table *t, int fd) /* as head_at */
{
    if (geometry(t, fd)) return 1;
    uint64_t end = t->blocks - 1, its = TABLE / (uint64_t)t->bs;
    int r = head_at(t, 1);
    if (r == 1 && !(r = head_at(t, end))) t->h.other = end; /* the copy: it is told of from the first one's side from here on */
    if (r) return r;
    t->h.me = 1, t->h.table = 2, t->table2 = t->h.other - its;
    if (t->h.first < 2 + its || t->h.other > end || t->h.other <= its || t->h.last >= t->table2 || t->h.first > t->h.last) return 2;
    return 0;
}
static int head_write(Table *t, uint64_t me, uint64_t other, uint64_t table)
{
    static union { Head h; char b[4096]; } u;
    memset(&u, 0, sizeof u);
    u.h = t->h, u.h.me = me, u.h.other = other, u.h.table = table, u.h.tcrc = crc32(t->e, TABLE), u.h.crc = 0;
    u.h.crc = crc32(&u, sizeof(Head));
    return all(t->fd, t->e, TABLE, (off_t)(table * (uint64_t)t->bs), 1) || all(t->fd, &u, (size_t)t->bs, (off_t)(me * (uint64_t)t->bs), 1) || fsync(t->fd);
}
static int table_write(Table *t) /* the copy first: when the other is touched it is there, and whole */
{
    return head_write(t, t->h.other, 1, t->table2) || head_write(t, 1, t->h.other, 2);
}
static int by_place(const void *a, const void *b)
{
    uint64_t x = ((const Entry *)a)->first, y = ((const Entry *)b)->first;
    return x < y ? -1 : x > y;
}
/* The free stretch that `want` blocks go into, from a whole MiB on: the shortest that will do, or the longest there is if want is 0. Its length; 0: none. */
static uint64_t gap(const Table *t, uint64_t want, uint64_t *at)
{
    Entry e[ENTRIES];
    uint64_t mib = (1 << 20) / (uint64_t)t->bs, from = t->h.first, best = 0;
    int n = 0;
    for (int i = 0; i < ENTRIES; i++)
        if (used(&t->e[i]) && t->e[i].last >= t->e[i].first) e[n++] = t->e[i];
    qsort(e, (size_t)n, sizeof *e, by_place);
    for (int i = 0; i <= n; i++) {
        uint64_t end = i < n && e[i].first <= t->h.last ? e[i].first : t->h.last + 1, lo = (from + mib - 1) / mib * mib, hi = end / mib * mib;
        uint64_t len = hi > lo ? hi - lo : 0;
        if (len && len >= want && (!best || (want ? len < best : len > best))) best = len, *at = lo;
        if (i < n && e[i].last >= from) from = e[i].last + 1;
    }
    return best;
}
static int disk_open(const char *dev, int *fd) /* 0: it is one, and ours to write to */
{
    struct stat st;
    *fd = open(dev, O_RDWR | O_EXCL);
    if (*fd < 0) return fail(dev, errno == EBUSY ? "a volume on it is mounted" : strerror(errno));
    if (fstat(*fd, &st) || !S_ISBLK(st.st_mode)) return fail(dev, "not a disk");
    return 0;
}
static int reread(const char *dev, int fd) /* what has been written is what counts from now on */
{
    if (!ioctl(fd, REREAD)) return 0;
    if (errno == EBUSY) return fail(dev, "the table is written, but somebody has one of the old partitions open: it counts once vol table, add or remove is used again, or from the next start");
    return fail(dev, errno == EINVAL ? "a partition: it cannot have any itself" : strerror(errno));
}
static int whole(const char *dev, int fd) /* refused before anything is written: is it all of a disk? */
{
    return ioctl(fd, REREAD) ? fail(dev, errno == EBUSY ? "somebody has one of its partitions open" : errno == EINVAL ? "a partition, not a disk" : strerror(errno)) : 0;
}
static int table_of(const char *dev, Table *t, int fd)
{
    int r = table_read(t, fd);
    return r ? fail(dev, r == 2 ? "its partition table is of a kind that is not known here: it is let alone" : "there is no partition table on it (vol table makes one)") : 0;
}
static int new_table(const char *dev, int force)
{
    static Table t;
    int fd, some;
    if (disk_open(dev, &fd) || whole(dev, fd)) return 1;
    if (geometry(&t, fd) || t.blocks * (uint64_t)t.bs < 4 << 20) return fail(dev, "too small: 4 MiB at least");
    if (!force && (some = taken(fd, t.blocks * (uint64_t)t.bs))) return fail(dev, some < 0 ? strerror(errno) : "there is something there already; --force if it can go");
    uint64_t its = TABLE / (uint64_t)t.bs, end = t.blocks - 1;
    t.h = (Head){.sig = "EFI PART", .rev = 0x10000, .size = sizeof(Head), .me = 1, .other = end, .first = 2 + its, .last = end - its - 1, .table = 2, .n = ENTRIES, .esize = sizeof(Entry)};
    t.table2 = end - its;
    if (getrandom(t.h.disk, 16, 0) != 16) return fail("random numbers", strerror(errno));
    t.h.disk[7] = (uint8_t)((t.h.disk[7] & 15) | 0x40), t.h.disk[8] = (uint8_t)((t.h.disk[8] & 63) | 0x80);
    /* Before it, for systems that know no such table: one partition of a kind they do not know has the whole disk. */
    static uint8_t mbr[4096];
    uint32_t all_of_it = end > 0xffffffff ? 0xffffffff : (uint32_t)end;
    mbr[448] = 2, mbr[450] = 0xee, mbr[451] = mbr[452] = mbr[453] = 0xff, mbr[454] = 1, mbr[510] = 0x55, mbr[511] = 0xaa;
    memcpy(mbr + 458, &all_of_it, 4);
    if (head_write(&t, end, 1, t.table2) || all(fd, mbr, (size_t)t.bs, 0, 1) || head_write(&t, 1, end, 2)) return fail(dev, strerror(errno));
    if (reread(dev, fd)) return 1;
    printf("%s: a partition table, with nothing in it yet\n", dev);
    return 0;
}
static int size_in(const char *s, uint64_t *bytes) /* "20G"; "all" is 0 */
{
    char *end;
    if (!strcmp(s, "all")) return *bytes = 0, 0;
    errno = 0;
    unsigned long long n = strtoull(s, &end, 10);
    const char *units = "MGT", *u = *end ? strchr(units, *end) : NULL;
    if (*s < '0' || *s > '9' || errno || !n || !u || end[1] || n > (1ull << 40) >> 10 * (u - units)) return -1;
    *bytes = n << (20 + 10 * (u - units));
    return 0;
}
static void its_name(const char *dev, int i, char *t, size_t cap) { snprintf(t, cap, "%sp%d", dev, i + 1); }
static int add(const char *dev, const char *size, const char *name)
{
    static const uint8_t data[16] = {0xaf, 0x3d, 0xc6, 0x0f, 0x83, 0x84, 0x72, 0x47, 0x8e, 0x79, 0x3d, 0x69, 0xd8, 0x47, 0x7d, 0xe4}; /* "Linux filesystem data": what other tools let alone */
    static Table t;
    uint64_t bytes, want, at = 0;
    char part[160];
    MfsSuper s;
    int fd, i = 0;
    if (size_in(size, &bytes)) return fail(size, "not a size: 500M, 20G, 2T or all");
    if (!*name || strlen(name) > 35) return fail(name, "a partition's name has 1 to 35 letters");
    for (const char *c = name; *c; c++)
        if (*c < ' ' || *c > '~') return fail(name, "a partition's name is plain letters here");
    if (disk_open(dev, &fd) || whole(dev, fd) || table_of(dev, &t, fd)) return 1;
    while (i < ENTRIES && used(&t.e[i])) i++;
    if (i == ENTRIES) return fail(dev, "it has as many partitions as there can be");
    want = bytes / (uint64_t)t.bs;
    uint64_t len = gap(&t, want, &at);
    if (!len) {
        uint64_t most = gap(&t, 0, &at);
        char why[96];
        snprintf(why, sizeof why, "there is no free stretch as long as that: the longest has %lu MiB", (unsigned long)(most * (uint64_t)t.bs >> 20));
        return fail(dev, why);
    }
    if (!want) want = len;
    t.e[i] = (Entry){.first = at, .last = at + want - 1};
    memcpy(t.e[i].type, data, 16);
    if (getrandom(t.e[i].id, 16, 0) != 16) return fail("random numbers", strerror(errno));
    t.e[i].id[7] = (uint8_t)((t.e[i].id[7] & 15) | 0x40), t.e[i].id[8] = (uint8_t)((t.e[i].id[8] & 63) | 0x80);
    for (int k = 0; name[k]; k++) t.e[i].name[k] = (uint16_t)name[k];
    if (table_write(&t)) return fail(dev, strerror(errno));
    if (reread(dev, fd)) return 1;
    its_name(dev, i, part, sizeof part);
    printf("%s: %lu MiB\n", part, (unsigned long)(want * (uint64_t)t.bs >> 20));
    int p = open(part, O_RDONLY);
    if (p >= 0 && !super(p, &s)) printf("%s: there is a volume from before on it, \"%s\"\n", part, s.label);
    else if (p >= 0 && taken(p, want * (uint64_t)t.bs) > 0) printf("%s: there is something from before on it\n", part);
    if (p >= 0) close(p);
    return 0;
}
static int remove_it(const char *part, int force)
{
    static Table t;
    char dev[160];
    int fd, i = -1;
    snprintf(dev, sizeof dev, "%s", part);
    char *p = strrchr(dev, 'p'), *end = NULL;
    if (p && p[1] >= '1' && p[1] <= '9') i = (int)strtol(p + 1, &end, 10) - 1;
    if (i < 0 || i >= ENTRIES || *end) return fail(part, "not a partition's name");
    if (!force) {
        if ((fd = open(part, O_RDONLY)) < 0) return fail(part, strerror(errno));
        int some = taken(fd, (uint64_t)lseek(fd, 0, SEEK_END));
        close(fd);
        if (some) return fail(part, some < 0 ? strerror(errno) : "there is something on it; --force if it can go");
    }
    *p = 0;
    if (disk_open(dev, &fd) || whole(dev, fd) || table_of(dev, &t, fd)) return 1;
    if (!used(&t.e[i])) return fail(part, "there is no such partition");
    memset(&t.e[i], 0, sizeof t.e[i]);
    if (table_write(&t)) return fail(dev, strerror(errno));
    if (reread(dev, fd)) return 1;
    printf("%s: gone\n", part);
    return 0;
}

static int list(void)
{
    static Table t;
    FILE *f = fopen("/proc/partitions", "r");
    char line[256], name[64], dev[80], of[128];
    unsigned long kib;
    int n = 0;
    if (!f) return fail("/proc/partitions", strerror(errno));
    while (fgets(line, sizeof line, f)) {
        MfsSuper s;
        if (sscanf(line, "%*u %*u %lu %63s", &kib, name) != 2) continue;
        snprintf(dev, sizeof dev, "/dev/%s", name);
        int fd = open(dev, O_RDONLY), is = fd >= 0 && !super(fd, &s), some = fd < 0 ? -1 : is ? 1 : taken(fd, kib * 1024);
        char *at = is ? mounted(dev, NULL, of) : NULL;
        printf("%-20s %10lu MiB  ", dev, kib / 1024), n++;
        if (is) printf("volume \"%s\"%s%s\n", s.label, at ? ", mounted at " : ", not mounted", at ? at : "");
        else if (fd >= 0 && !table_read(&t, fd)) {
            uint64_t at, most = gap(&t, 0, &at);
            printf("partitions; the longest free stretch has %lu MiB\n", (unsigned long)(most * (uint64_t)t.bs >> 20));
        } else printf("%s\n", some < 0 ? "cannot be read" : some ? "something else" : "nothing");
        free(at);
        if (fd >= 0) close(fd);
    }
    fclose(f);
    if (!n) printf("no disks\n");
    return 0;
}
static int make(const char *dev, const char *label, int force)
{
    static union { MfsSuper s; struct { MfsChunk c; MfsRec r; } l; char b[MFS_BLOCK]; } u;
    char none[2 * MFS_BLOCK] = {0};
    MfsSuper s = {.magic = MFS_MAGIC, .version = MFS_VERSION, .gen = 1, .log_start = 2};
    struct timespec now;
    if (!good_label(label)) return fail(label, "a label is a directory's name of at most 31 bytes");
    int fd;
    if (disk_open(dev, &fd)) return 1;
    off_t size = lseek(fd, 0, SEEK_END);
    if ((s.nblocks = (uint64_t)size / MFS_BLOCK) < 1024) return fail(dev, "too small: 4 MiB at least");
    int some = force ? 0 : taken(fd, (uint64_t)size);
    if (some) return fail(dev, some < 0 ? strerror(errno) : "there is something there already; --force if it can go");
    s.log_blocks = s.nblocks / 64 < 256 ? s.nblocks / 64 : 256;
    if (getrandom(&s.log_id, 8, 0) != 8 || getrandom(s.uuid, 16, 0) != 16) return fail("random numbers", strerror(errno));
    strcpy(s.label, label);
    clock_gettime(CLOCK_REALTIME, &now);
    /* Nothing old may count: neither super block, nor the copy of a partition table that is a disk's last block. */
    if (all(fd, none, sizeof none, 0, 1) || all(fd, none, MFS_BLOCK, size - MFS_BLOCK, 1) || fsync(fd)) return fail(dev, strerror(errno));
    /* A log that has one file, the root directory; and once that is there, who names it. */
    u.l.r = (MfsRec){.type = MFS_INODE, .size = 32, .arg = 040755, .ino = 1};
    u.l.r.u.inode.mtime = (uint64_t)now.tv_sec * 1000000000 + (uint64_t)now.tv_nsec;
    static_assert(offsetof(MfsRec, u) + 16 == 32, "");
    u.l.c = (MfsChunk){.magic = MFS_CHUNK, .id = s.log_id, .len = u.l.r.size};
    u.l.c.crc = crc32(&u, sizeof u.l.c + u.l.c.len);
    if (all(fd, &u, MFS_BLOCK, 2 * MFS_BLOCK, 1) || fsync(fd)) return fail(dev, strerror(errno));
    s.crc = crc32(&s, sizeof s);
    u.s = s;
    for (int i = 0; i < 2; i++)
        if (all(fd, &u, MFS_BLOCK, i * MFS_BLOCK, 1) || fsync(fd)) return fail(dev, strerror(errno));
    ioctl(fd, REREAD); /* if it is a whole disk that had partitions, it has none now */
    if (close(fd)) return fail(dev, strerror(errno));
    printf("%s: an empty volume, %s, of %lu MiB\n", dev, label, (unsigned long)size >> 20);
    return 0;
}
static int label_of(const char *dev, char *dir) /* "/LABEL" */
{
    MfsSuper s;
    int fd = open(dev, O_RDONLY), r = fd < 0 || super(fd, &s) || !good_label(s.label);
    if (fd >= 0) close(fd);
    if (!r) dir[0] = '/', strcpy(dir + 1, s.label);
    return r;
}
static int mount_it(const char *dev, const char *dir)
{
    char own[40];
    int made = 0;
    if (!dir) {
        if (label_of(dev, own)) return fail(dev, "there is no volume there, or it has no name to go by");
        dir = own, made = !mkdir(dir, 0755);
        if (!made && rmdir(dir)) return fail(dir, errno == EBUSY ? "a volume is mounted there" : errno == ENOTEMPTY ? "there is a directory of that name with something in it" : strerror(errno));
        if (!made) made = !mkdir(dir, 0755);
    }
    if (!mount(dev, dir, "mfs", 0, NULL)) return 0;
    int e = errno;
    if (made) rmdir(dir);
    return fail(dev, e == EBUSY ? "it is in use, or something is mounted there already" : e == EINVAL ? "there is no volume there, or the directory is on one itself" :
                     e == EIO ? "it cannot be read, or does not add up" : strerror(e));
}
static int unmount(const char *what)
{
    struct stat st;
    char own[40] = "", of[128], full[PATH_MAX];
    const char *dev = device(what);
    int is = !stat(dev, &st) && S_ISBLK(st.st_mode);
    if (!is && !realpath(what, full)) return fail(what, strerror(errno));
    char *at = mounted(is ? dev : NULL, full, of);
    if (!at) return fail(what, "not mounted");
    label_of(of, own);
    int r = umount2(at, 0), e = errno;
    if (r) fail(at, e == EBUSY ? "somebody has a file of it open, or is in it" : e == EINVAL ? "nothing is mounted there" :
                      e != EIO ? strerror(e) : access(at, F_OK) || !mounted(of, NULL, full) ? "unmounted, but the disk failed: what was written last is not on it" :
                      "the disk failed: what was written last is not on it. It is still there, to be read; once more, and it goes as it is");
    else if (!strcmp(at, own)) rmdir(at); /* what "vol mount" made for it; a volume that was there from the start leaves none */
    free(at);
    return r != 0;
}
int main(int argc, char **argv)
{
    int force = argc > 2 && !strcmp(argv[argc - 1], "--force");
    argc -= force;
    if (argc == 1 && !force) return list();
    if (argc == 4 && !strcmp(argv[1], "make")) return make(device(argv[2]), argv[3], force);
    if (argc == 3 && !strcmp(argv[1], "table")) return new_table(device(argv[2]), force);
    if ((argc == 4 || argc == 5) && !force && !strcmp(argv[1], "add")) return add(device(argv[2]), argv[3], argc == 5 ? argv[4] : "micros volume");
    if (argc == 3 && !strcmp(argv[1], "remove")) return remove_it(device(argv[2]), force);
    if ((argc == 3 || argc == 4) && !force && !strcmp(argv[1], "mount")) return mount_it(device(argv[2]), argc == 4 ? argv[3] : NULL);
    if (argc == 3 && !force && !strcmp(argv[1], "unmount")) return unmount(argv[2]);
    fprintf(stderr, "vol                              every disk, and what is on it\nvol make DEVICE LABEL [--force]  an empty volume on it\n"
                    "vol table DISK [--force]         a partition table with nothing in it\nvol add DISK SIZE [NAME]         a partition of so much: 500M, 20G, all\n"
                    "vol remove PARTITION [--force]   its place is free again\n"
                    "vol mount DEVICE [DIRECTORY]     ... comes: at /LABEL\nvol unmount DEVICE|DIRECTORY     ... and goes\n");
    return 2;
}
