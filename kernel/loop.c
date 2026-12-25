/* Files as disks: /dev/loop0 and so on, each of which is a disk with nothing in it until a program (losetup, or mount -o loop) says which file, from where on
   and how much of it. What is written there is written to the file, by way of its pages in the cache, and there to stay when the disk is told to make it so. */
#include "fs.h"

enum { MAJOR = 7, FEW = 8 /* that there are from the start */, MOST = 256 };
enum { READONLY = 1, CLEARS = 4 /* itself, when nobody has it any more */, PARTS = 8, DIRECT = 16 };
typedef struct { /* struct loop_info64 */
    uint64_t dev, ino, rdev, off, limit;
    uint32_t number, crypt, keylen, flags;
    char name[64], cryptname[64], key[32];
    uint64_t init[2];
} Info;
typedef struct {
    Blk blk, *top;
    File *file; /* or null */
    Node *node;
    char *path;
    Info info;
    RwLock lock; /* for reading: something is under way */
    Mutex edges;
} Loop;
static Loop *loops[MOST];
static Mutex setting; /* which there are, and of what; before part.c's */

/* ---- as a disk ---- */

static bool whole(Loop *l, uint64_t at, const uint64_t *pa, uint64_t n, bool write) /* n pages, to or from a place in the file where one begins */
{
    if (l->node->vol) return !file_pages(l->node, pa, at / PAGE, n, write);
    for (; n--; at += PAGE, pa++) { /* (it is in memory) */
        const uint64_t c = at < l->node->size ? MIN(PAGE, l->node->size - at) : 0;
        if (write ? node_put_in(l->node, P2V(*pa), c, at) != (long)c : node_read(l->node, P2V(*pa), c, at) != (long)c) return false;
        if (!write) memset((char *)P2V(*pa) + c, 0, PAGE - c);
    }
    return true;
}
static bool move(Loop *l, uint64_t at, char *buf, uint64_t n, bool write) /* any bytes */
{
    at += l->info.off;
    uint64_t pa = 0;
    bool ok = !(write && l->blk.ro);
    for (uint64_t c; ok && n; at += c, buf += c, n -= c) {
        const uint64_t o = at % PAGE;
        c = MIN(n, PAGE - o);
        if (!o && c == PAGE && !((uint64_t)buf % PAGE)) {
            uint64_t list[32];
            for (c = 0; c < countof(list) && (c + 1) * PAGE <= n; c++) list[c] = V2P(buf) + c * PAGE;
            ok = whole(l, at, list, c, write), c *= PAGE;
            continue;
        }
        if (!pa && !(pa = page_alloc(0))) return false;
        if (write) mutex_lock(&l->edges); /* (who writes a part of a page reads the rest of it) */
        ok = (write && c == PAGE) || whole(l, at - o, &pa, 1, false);
        if (ok && !write) memcpy(buf, (char *)P2V(pa) + o, c);
        else if (ok) memcpy((char *)P2V(pa) + o, buf, c), ok = whole(l, at - o, &pa, 1, true);
        if (write) mutex_unlock(&l->edges);
    }
    if (pa) page_free(pa, 0);
    return ok;
}
static int loop_rw(Blk *b, uint64_t lba, uint32_t n, void *buf, bool write)
{
    Loop *l = b->dev;
    rw_lock(&l->lock, false);
    const bool ok = l->node && lba + n <= b->nblocks && move(l, lba * b->block_size, buf, (uint64_t)n * b->block_size, write);
    rw_unlock(&l->lock);
    return ok ? 0 : -1;
}
static int loop_pages(Blk *b, uint64_t lba, const uint64_t *pa, uint32_t n, bool write)
{
    Loop *l = b->dev;
    rw_lock(&l->lock, false);
    bool ok = l->node && lba + (uint64_t)n * (PAGE / b->block_size) <= b->nblocks;
    if (ok && !((l->info.off + lba * b->block_size) % PAGE)) ok = !(write && b->ro) && whole(l, l->info.off + lba * b->block_size, pa, n, write), n = 0;
    for (uint32_t i = 0, k; i < n && ok; i += k) {
        for (k = 1; i + k < n && pa[i + k] == pa[i] + k * PAGE;) k++;
        ok = move(l, lba * b->block_size + i * PAGE, P2V(pa[i]), k * PAGE, write);
    }
    rw_unlock(&l->lock);
    return ok ? 0 : -1;
}
static bool loop_begin(Blk *, uint64_t, const uint64_t *, uint32_t, bool, BlkIo *) { return false; } /* (whoever wants it waits for it) */
static int loop_flush(Blk *b)
{
    Loop *l = b->dev;
    rw_lock(&l->lock, false);
    const long r = l->file ? file_sync(l->file) : 0;
    rw_unlock(&l->lock);
    return r ? -1 : 0;
}
static int loop_trim(Blk *b, const BlkRun *r, uint32_t n)
{
    Loop *l = b->dev;
    long e = 0;
    rw_lock(&l->lock, false);
    for (uint32_t i = 0; i < n && !e && l->node; i++) {
        const uint64_t at = l->info.off + r[i].start * b->block_size, end = at + r[i].count * b->block_size;
        if (UP(at, PAGE) < DOWN(end, PAGE)) e = node_punch(nullptr, l->node, UP(at, PAGE), DOWN(end, PAGE));
    }
    rw_unlock(&l->lock);
    return e ? -1 : 0;
}

/* ---- which file ---- */

static uint64_t blocks_of(const Loop *l)
{
    const uint64_t has = l->node && l->node->size > l->info.off ? l->node->size - l->info.off : 0;
    return (l->info.limit ? MIN(has, l->info.limit) : has) / l->blk.block_size;
}
static void tell(Loop *l) /* (setting) */
{
    char t[32];
    const bool on = l->node;
    l->blk.nblocks = blocks_of(l), l->info.flags = (l->info.flags & ~(uint32_t)READONLY) | (l->blk.ro ? READONLY : 0);
    disk_size(l->top);
#define SAY(name, ...) (ksnprintf(t, sizeof t, __VA_ARGS__), sys_disk_text(l->top, "loop", name, on ? t : nullptr))
    sys_disk_text(l->top, "loop", "backing_file", l->path);
    SAY("offset", "%lu\n", l->info.off), SAY("sizelimit", "%lu\n", l->info.limit), SAY("autoclear", "%d\n", !!(l->info.flags & CLEARS));
    SAY("partscan", "%d\n", !!(l->info.flags & PARTS)), SAY("dio", "0\n");
    sys_disk_event(l->top, "");
    if (l->info.flags & PARTS || !on) part_rescan(l->top);
}
static void let_go(Loop *l) /* (setting) */
{
    rw_lock(&l->lock, true);
    File *f = l->file;
    char *path = l->path;
    l->file = nullptr, l->node = nullptr, l->path = nullptr, l->info = (Info){.number = l->info.number};
    l->blk.ro = false, l->blk.trim = nullptr, l->blk.block_size = 512;
    rw_unlock(&l->lock);
    tell(l);
    file_put(f), kfree(path);
}
static void loop_idle(Blk *b)
{
    Loop *l = b->dev;
    if (!(l->info.flags & CLEARS)) return;
    mutex_lock(&setting);
    if (l->file && (l->info.flags & CLEARS) && !part_users(l->top)) let_go(l);
    mutex_unlock(&setting);
}
static long info_ok(const Info *i) { return i->crypt || i->keylen ? -EINVAL : i->off >> 62 || i->limit >> 62 ? -EOVERFLOW : 0; }
static long set(Loop *l, uint64_t fd, uint32_t bs, const Info *i, uint32_t mode) /* (setting) */
{
    long r = info_ok(i);
    if (r) return r;
    if (l->file) return -EBUSY;
    if (bs && (bs < 512 || bs > PAGE || (bs & (bs - 1)))) return -EINVAL;
    if (i->flags & ~(uint32_t)(READONLY | CLEARS | PARTS | DIRECT)) return -EINVAL;
    File *f = fd_get(this_thread()->proc, fd);
    if (!f) return -EBADF;
    if (!node_plain(f)) return file_put(f), -EINVAL;
    char *b = kmalloc(PATH_MAX), *path = nullptr;
    if (b) {
        long e;
        b[PATH_MAX - 1] = 0;
        const char *s = file_path(f, b + PATH_MAX - 1, &e);
        if (s && (path = kmalloc(strlen(s) + 3))) ksnprintf(path, strlen(s) + 3, "%s%s\n", *s ? "" : "/", s);
        kfree(b);
    }
    rw_lock(&l->lock, true);
    const uint32_t number = l->info.number;
    l->file = f, l->node = f->node, l->path = path;
    l->info = *i, l->info.number = number, l->info.dev = node_dev(f->node), l->info.ino = f->node->ino, l->info.rdev = 0, l->info.name[63] = 0, l->info.flags &= ~(uint32_t)DIRECT;
    l->blk.block_size = bs ? bs : 512, l->blk.ro = i->flags & READONLY || !(mode & 3) || !(f->flags & 3);
    l->blk.trim = l->blk.ro ? nullptr : loop_trim, l->blk.trim_unit = PAGE / l->blk.block_size;
    rw_unlock(&l->lock);
    tell(l);
    return 0;
}
static long loop_ioctl(Blk *b, File *f, uint64_t what, uint64_t arg)
{
    Loop *l = b->dev;
    struct { uint32_t fd, bs; Info i; uint64_t rest[8]; } c = {0};
    long r = 0;
    if (what >> 8 != 0x4c) return -ENOTTY;
    mutex_lock(&setting);
    switch (what) {
    case 0x4c00: r = set(l, arg, 0, &c.i, f->flags); break; /* LOOP_SET_FD */
    case 0x4c0a:                                             /* LOOP_CONFIGURE */
        r = copy_in(&c, arg, sizeof c) ? -EFAULT : 0;
        for (int i = 0; i < 8; i++) r = !r && c.rest[i] ? -EINVAL : r;
        if (!r) r = set(l, c.fd, c.bs, &c.i, f->flags);
        break;
    case 0x4c80 ... 0x4c82: r = -ENOTTY; break;
    default:
        if (!l->file) {
            r = -ENXIO;
            break;
        }
        switch (what) {
        case 0x4c01: /* LOOP_CLR_FD: now, or, if it is in use, as soon as it is not */
            if (part_users(l->top) > 1) l->info.flags |= CLEARS;
            else let_go(l);
            break;
        case 0x4c04: /* LOOP_SET_STATUS64 */
            if (copy_in(&c.i, arg, sizeof c.i)) r = -EFAULT;
            else if (!(r = info_ok(&c.i))) {
                rw_lock(&l->lock, true);
                l->info.off = c.i.off, l->info.limit = c.i.limit, memcpy(l->info.name, c.i.name, 63);
                l->info.flags = (l->info.flags & ~(uint32_t)CLEARS) | (c.i.flags & (CLEARS | PARTS));
                rw_unlock(&l->lock);
                tell(l);
            }
            break;
        case 0x4c05: r = copy_out(arg, &l->info, sizeof l->info) ? -EFAULT : 0; break; /* LOOP_GET_STATUS64 */
        case 0x4c07: tell(l); break;                                                   /* LOOP_SET_CAPACITY: the file has grown */
        case 0x4c08: r = arg ? -EINVAL : 0; break;                                     /* LOOP_SET_DIRECT_IO: not here */
        case 0x4c09:                                                                   /* LOOP_SET_BLOCK_SIZE */
            if (arg < 512 || arg > PAGE || (arg & (arg - 1))) r = -EINVAL;
            else {
                rw_lock(&l->lock, true);
                l->blk.block_size = (uint32_t)arg, l->blk.trim_unit = PAGE / (uint32_t)arg;
                rw_unlock(&l->lock);
                tell(l);
            }
            break;
        default: r = -EINVAL; break;
        }
    }
    mutex_unlock(&setting);
    return r;
}

/* ---- /dev/loop-control ---- */

static long add(uint64_t n) /* (setting) */
{
    if (n >= MOST) return -EINVAL;
    if (loops[n]) return -EEXIST;
    Loop *l = kzalloc(sizeof *l);
    if (!l) return -ENOMEM;
    l->info.number = (uint32_t)n;
    l->blk = (Blk){.block_size = 512, .rw = loop_rw, .pages = loop_pages, .begin = loop_begin, .flush = loop_flush, .ioctl = loop_ioctl, .idle = loop_idle, .dev = l};
    ksnprintf(l->blk.name, sizeof l->blk.name, "loop%lu", n);
    if (!(l->top = disk_new(&l->blk, DEV(MAJOR, n)))) return kfree(l), -ENOMEM;
    loops[n] = l;
    return (long)n;
}
static long control(File *, uint64_t what, uint64_t arg)
{
    long r = -ENOTTY;
    if (!can(CAP_SYS_ADMIN)) return -EPERM;
    mutex_lock(&setting);
    if (what == 0x4c80) { /* LOOP_CTL_ADD: that one, or any */
        if ((int64_t)(arg << 32) < 0)
            for (arg = 0; arg < MOST && loops[arg];) arg++;
        r = add(arg);
    } else if (what == 0x4c81) { /* LOOP_CTL_REMOVE */
        Loop *l = arg < MOST ? loops[arg] : nullptr;
        r = !l ? -ENODEV : l->file || !disk_gone(l->top, "") ? -EBUSY : 0;
        if (!r) loops[arg] = nullptr, kfree(l);
    } else if (what == 0x4c82) { /* LOOP_CTL_GET_FREE */
        r = 0;
        while (r < MOST && loops[r] && loops[r]->file) r++;
        if (r == MOST) r = -ENOSPC;
        else if (!loops[r]) r = add((uint64_t)r);
    }
    mutex_unlock(&setting);
    return r;
}
const FileOps loop_ops = {.name = "loop-control", .ioctl = control};
void loop_start(void)
{
    mutex_lock(&setting);
    for (uint64_t i = 0; i < FEW; i++) add(i);
    mutex_unlock(&setting);
}
