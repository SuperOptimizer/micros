/* /dev/dri/renderD128: a Mali GPU for programs, as Linux's panfrost_drm.h and drm.h have it, for Mesa's driver as it is. Objects (mali.c) that a program
   has by number, maps, and gives to others as files; what one can wait for; and the jobs, which go to the GPU in the order they came, each when what it
   needs is over.

   It is there if "gpu=on" is on the command line, and the GPU is on while somebody has it open. "gpu=dry" makes one up that does nothing, and each job is over after
   a millisecond: with that, all but the pictures can be tried in an emulator.

   Not as in Linux: what a program has mapped of an object its children do not have (nor of any device here); they can map it themselves. */
#include "../fs.h"
#include "mali.h"

enum { MOST = 4096 /* numbers in one call */, WAITING = 1024 /* jobs of one file that are not over */, ETIME = 62, O_CLOEXEC = 02000000 };

/* ---- what is waited for: that a job is over; some of those together ---- */

typedef struct {
    atomic_int refs;
    atomic_bool over;
    int error; /* it went wrong */
    uint64_t at;
} Fence;
struct Set { /* never changed once others can see it */
    atomic_int refs;
    uint32_t n;
    Fence *of[];
};
static Set nothing = {.refs = 1}; /* what is over from the start */
static Spin lock; /* what follows, every Sync's and Bo's set, the jobs */
static WaitQ waiting; /* for any of it to change */

static Set *set_ref(Set *s)
{
    if (s) atomic_fetch_add(&s->refs, 1);
    return s;
}
static void fence_put(Fence *f)
{
    if (f && atomic_fetch_sub(&f->refs, 1) == 1) kfree(f);
}
void set_put(Set *s)
{
    if (!s || atomic_fetch_sub(&s->refs, 1) != 1) return;
    for (uint32_t i = 0; i < s->n; i++) fence_put(s->of[i]);
    kfree(s);
}
static bool over(const Set *s) /* null: nobody was at it */
{
    for (uint32_t i = 0; s && i < s->n; i++)
        if (!atomic_load(&s->of[i]->over)) return false;
    return true;
}
static int wrong(const Set *s)
{
    for (uint32_t i = 0; i < s->n; i++)
        if (s->of[i]->error) return s->of[i]->error;
    return 0;
}
static long both(const Set *a, const Set *b, Set **to) /* what is not over yet of either */
{
    if (a->n + b->n > MOST) return -EINVAL;
    Set *s = kzalloc(sizeof *s + (a->n + b->n) * sizeof *s->of);
    if (!s) return -ENOMEM;
    s->refs = 1;
    for (uint32_t i = 0; i < a->n + b->n; i++) {
        Fence *f = i < a->n ? a->of[i] : b->of[i - a->n];
        bool had = atomic_load(&f->over) && !f->error;
        for (uint32_t k = 0; k < s->n && !had; k++) had = s->of[k] == f;
        if (!had) atomic_fetch_add(&f->refs, 1), s->of[s->n++] = f;
    }
    return *to = s, 0;
}
static Set *look(Set **at) /* with a reference */
{
    const uint64_t f = spin_lock(&lock);
    Set *s = set_ref(*at);
    spin_unlock(&lock, f);
    return s;
}
static void change(Set **at, Set *s) /* the reference is taken */
{
    const uint64_t f = spin_lock(&lock);
    Set *old = *at;
    *at = s;
    wq_wake(&waiting, ALL);
    spin_unlock(&lock, f);
    set_put(old);
}
static long rest(int64_t until) /* (locked) sleeps till something has changed. Not longer than that time, which is on the clock that counts from the start */
{
    if (until <= 0 || (uint64_t)until <= now_ns()) return -ETIME;
    return wq_wait(&waiting, &lock, until == INT64_MAX ? 0 : (uint64_t)until, ATT_SIG | ATT_KILL) == INTERRUPTED ? -ERESTART : 0;
}
static long set_wait(const Set *s, int64_t until)
{
    long r = 0;
    const uint64_t f = spin_lock(&lock);
    while (!over(s) && !(r = rest(until))) {}
    spin_unlock(&lock, f);
    return r;
}

/* ---- files that are not of the tree ---- */

static long give(const FileOps *ops, void *priv, uint32_t flags) /* its number; what priv has a reference to is the file's, or gone */
{
    File *f = file_new(ops, flags & 3, nullptr);
    if (!f) return ops->close(&(File){.priv = priv}), -ENOMEM;
    f->priv = priv;
    const long r = fd_install(this_thread()->proc, f, flags & O_CLOEXEC);
    if (r < 0) file_put(f);
    return r;
}
static File *taken(int32_t fd, const FileOps *ops, long *r) /* with a reference */
{
    File *f = fd_get(this_thread()->proc, (uint32_t)fd);
    if (f && f->ops == ops) return f;
    *r = f ? -EINVAL : -EBADF;
    if (f) file_put(f);
    return nullptr;
}

/* A set as a file: Linux's sync_file. */
static uint32_t set_poll(File *f, uint32_t *stamp) { return (stamp[1] = 0, stamp[0] = over(f->priv)) ? POLLIN : 0; }
static void set_close(File *f) { set_put(f->priv); }
static long set_ioctl(File *f, uint64_t cmd, uint64_t arg);
static const FileOps set_ops = {.name = "sync_file", .poll = set_poll, .ioctl = set_ioctl, .close = set_close};
static long set_ioctl(File *f, uint64_t cmd, uint64_t arg)
{
    const Set *s = f->priv;
    long r = 0;
    if ((uint32_t)cmd == 0xc0303e03) { /* SYNC_IOC_MERGE */
        struct { char name[32]; int32_t with, made; uint32_t flags, pad; } q;
        Set *new;
        if (copy_in(&q, arg, sizeof q)) return -EFAULT;
        if (q.flags || q.pad) return -EINVAL;
        File *other = taken(q.with, &set_ops, &r);
        if (!other) return r == -EINVAL ? -ENOENT : r;
        r = both(s, other->priv, &new), file_put(other);
        if (!r && (r = give(&set_ops, new, O_CLOEXEC)) >= 0) q.made = (int32_t)r, r = 0;
        return r ? r : copy_out(arg, &q, sizeof q) ? -EFAULT : 0;
    }
    if ((uint32_t)cmd == 0xc0383e04) { /* SYNC_IOC_FILE_INFO */
        struct { char name[32]; int32_t state; uint32_t flags, n, pad; uint64_t at; } q;
        struct { char what[32], whose[32]; int32_t state; uint32_t flags; uint64_t at; } one;
        const uint32_t n = MAX(s->n, 1u);
        if (copy_in(&q, arg, sizeof q)) return -EFAULT;
        if (q.flags || q.pad) return -EINVAL;
        if (q.n && q.n < n) return -EINVAL;
        for (uint32_t i = 0; q.n && i < n; i++) {
            const Fence *x = s->n ? s->of[i] : nullptr;
            const bool done = !x || atomic_load(&x->over);
            memset(&one, 0, sizeof one), memcpy(one.what, "job", 4), memcpy(one.whose, "panfrost", 9);
            one.state = !done ? 0 : x && x->error ? x->error : 1, one.at = done && x ? x->at : 0;
            if (copy_out(q.at + i * sizeof one, &one, sizeof one)) return -EFAULT;
        }
        memset(q.name, 0, sizeof q.name), memcpy(q.name, "panfrost", 9);
        q.state = !over(s) ? 0 : wrong(s) ? wrong(s) : 1, q.n = n;
        return copy_out(arg, &q, sizeof q) ? -EFAULT : 0;
    }
    return -ENOTTY;
}

/* An object as a file: Linux's dma-buf. What is mapped of the node is mapped of one of these. */
static long buf_map(File *f, uint64_t off, uint64_t len, bool write, uint64_t *pa)
{
    const Bo *b = f->priv;
    uint64_t n = PAGE;
    if (write && (f->flags & 3) != 2) return -EACCES;
    if (off >= b->size || len > b->size - off) return -EINVAL;
    *pa = b->pages[off / PAGE] & ~BO_BIG;
    while (n < len && (b->pages[(off + n) / PAGE] & ~BO_BIG) == *pa + n) n += PAGE;
    return n < len ? (long)n : 0;
}
static uint64_t buf_size(const File *f) { return ((const Bo *)f->priv)->size; }
static uint32_t buf_poll(File *f, uint32_t *stamp)
{
    Set *s = look(&((Bo *)f->priv)->busy);
    const bool idle = stamp[0] = stamp[1] = over(s);
    return set_put(s), idle ? POLLIN | POLLOUT : 0;
}
static Mutex submits; /* who gives objects something to wait for */
static long buf_ioctl(File *f, uint64_t cmd, uint64_t arg)
{
    Bo *b = f->priv;
    struct { uint32_t flags; int32_t fd; } q;
    Set *s, *new;
    long r = 0;
    if ((cmd >> 8 & 0xff) != 'b') return -ENOTTY;
    if (copy_in(&q, arg, sizeof q)) return -EFAULT;
    switch ((uint32_t)cmd) {
    case 0x40086200: /* DMA_BUF_IOCTL_SYNC: the processor is going to use it (4: has used it), which it does past its caches */
        if (q.fd || q.flags & ~7u || !(q.flags & 3)) return -EINVAL;
        __asm__ volatile("dsb sy");
        if (q.flags & 4) return 0;
        s = look(&b->busy), r = set_wait(s, INT64_MAX), set_put(s);
        return r;
    case 0xc0086202: /* DMA_BUF_IOCTL_EXPORT_SYNC_FILE */
        if (q.flags & ~3u || !(q.flags & 3)) return -EINVAL;
        if (!(s = look(&b->busy))) s = set_ref(&nothing);
        if ((r = give(&set_ops, s, O_CLOEXEC)) < 0) return r;
        q.fd = (int32_t)r;
        return copy_out(arg, &q, sizeof q) ? -EFAULT : 0;
    case 0x40086203: /* DMA_BUF_IOCTL_IMPORT_SYNC_FILE */
        if (q.flags & ~3u || !(q.flags & 3)) return -EINVAL;
        File *x = taken(q.fd, &set_ops, &r);
        if (!x) return r;
        mutex_lock(&submits);
        s = look(&b->busy), r = both(s ? s : &nothing, x->priv, &new), set_put(s);
        if (!r) change(&b->busy, new);
        mutex_unlock(&submits), file_put(x);
        return r;
    }
    return -ENOTTY;
}
static void buf_close(File *f) { bo_put(f->priv); }
static const FileOps buf_ops = {.name = "/dmabuf:", .seek = true, .size = buf_size, .map = buf_map, .combine = true, .poll = buf_poll, .ioctl = buf_ioctl, .close = buf_close};

/* ---- sync objects: a set under a number, which can be another later ---- */

typedef struct {
    atomic_int refs;
    Set *set; /* null: none yet */
} Sync;
typedef struct { /* an open file */
    GpuFile *g;
    Mutex lock;
    Sync **of; /* number 1 is the first */
    uint32_t n;
} Card;

static void sync_put(Sync *s)
{
    if (s && atomic_fetch_sub(&s->refs, 1) == 1) set_put(s->set), kfree(s);
}
static Sync *sync_get(Card *c, uint32_t handle) /* with a reference, or null */
{
    mutex_lock(&c->lock);
    Sync *s = handle && handle <= c->n ? c->of[handle - 1] : nullptr;
    if (s) atomic_fetch_add(&s->refs, 1);
    mutex_unlock(&c->lock);
    return s;
}
static long sync_add(Card *c, Sync *s /* the reference is taken */, uint32_t *handle)
{
    uint32_t i = 0;
    if (!s) return -ENOMEM;
    mutex_lock(&c->lock);
    while (i < c->n && c->of[i]) i++;
    if (i == c->n) {
        const uint32_t n = MAX(2 * c->n, 32u);
        Sync **more = n <= 1 << 20 ? kzalloc(n * sizeof *more) : nullptr;
        if (!more) return mutex_unlock(&c->lock), sync_put(s), -ENOMEM;
        if (c->n) memcpy(more, c->of, c->n * sizeof *more);
        kfree(c->of), c->of = more, c->n = n;
    }
    c->of[i] = s, *handle = i + 1;
    mutex_unlock(&c->lock);
    return 0;
}
static Sync *sync_new(Set *s)
{
    Sync *y = kzalloc(sizeof *y);
    if (y) y->refs = 1, y->set = s;
    else set_put(s);
    return y;
}
static void sync_close(File *f) { sync_put(f->priv); }
static const FileOps sync_ops = {.name = "syncobj_file", .close = sync_close};

typedef struct { uint32_t handle, flags; int32_t fd; uint32_t pad; uint64_t point; } AsFile;
static long sync_out(Card *c, AsFile *q)
{
    if (q->flags > 1 || q->pad || q->point) return -EINVAL;
    Sync *s = sync_get(c, q->handle);
    Set *set = s && q->flags ? look(&s->set) : nullptr;
    if (!s) return -EINVAL;
    if (q->flags) sync_put(s);
    if (q->flags && !set) return -EINVAL; /* EXPORT_SYNC_FILE: of what there is now */
    const long r = q->flags ? give(&set_ops, set, O_CLOEXEC) : give(&sync_ops, s, O_CLOEXEC);
    if (r >= 0) q->fd = (int32_t)r;
    return MIN(r, 0);
}
static long sync_in(Card *c, AsFile *q)
{
    long r = 0;
    if (q->flags > 1 || q->pad || q->point) return -EINVAL;
    File *f = taken(q->fd, q->flags ? &set_ops : &sync_ops, &r);
    if (!f) return r;
    if (q->flags) { /* IMPORT_SYNC_FILE: into one that there is */
        Sync *s = sync_get(c, q->handle);
        if (s) change(&s->set, set_ref(f->priv)), sync_put(s);
        else r = -ENOENT;
    } else
        atomic_fetch_add(&((Sync *)f->priv)->refs, 1), r = sync_add(c, f->priv, &q->handle);
    file_put(f);
    return r;
}
static long sync_each(Card *c, uint64_t handles, uint32_t n, Set *to) /* null: they have none again */
{
    uint32_t h;
    for (uint32_t i = 0; i < n; i++) {
        if (copy_in(&h, handles + 4ull * i, 4)) return -EFAULT;
        Sync *s = sync_get(c, h);
        if (!s) return -ENOENT;
        change(&s->set, set_ref(to)), sync_put(s);
    }
    if (to) poll_notify();
    return 0;
}
typedef struct { uint64_t handles; int64_t until; uint32_t n, flags, first, pad; uint64_t hint; } Wait;
static long sync_wait(Card *c, Wait *q)
{
    enum { EVERY = 1, LATER = 2 /* they may have none yet: that is waited for too */, HINT = 8 };
    if (q->flags & ~(uint32_t)(EVERY | LATER | HINT) || q->n > MOST) return -EINVAL;
    if (!q->n) return 0;
    struct { Sync *s; Set *is; } *w = kzalloc(q->n * sizeof *w);
    long r = w ? 0 : -ENOMEM;
    for (uint32_t i = 0, h; i < q->n && !r; i++) r = copy_in(&h, q->handles + 4ull * i, 4) ? -EFAULT : (w[i].s = sync_get(c, h)) ? 0 : -ENOENT;
    const uint64_t f = spin_lock(&lock);
    while (!r) {
        uint32_t done = 0;
        for (uint32_t i = q->n; i-- && !r;) {
            if (!w[i].is) w[i].is = set_ref(w[i].s->set);
            if (!w[i].is) r = q->flags & LATER ? 0 : -EINVAL;
            else if (over(w[i].is)) done++, q->first = i;
        }
        if (r || done == q->n || (done && !(q->flags & EVERY))) break;
        r = rest(q->until);
    }
    spin_unlock(&lock, f);
    for (uint32_t i = 0; w && i < q->n; i++) set_put(w[i].is), sync_put(w[i].s);
    kfree(w);
    return r;
}

/* ---- jobs ---- */

typedef struct Job {
    struct Job *next;
    GpuFile *g;
    uint64_t at; /* the first of a chain, to the GPU */
    uint32_t needs;
    Fence *done;
    uint32_t nwait, nhold;
    Set **wait;  /* what is over before it starts */
    Hold **hold; /* the objects it uses: they stay where they are until it is over */
} Job;
enum { PIXELS = 1, CYCLES = 2 }; /* its needs: that it draws pixels, which another part of the GPU does; that cycles are counted */
static Job *jobs, **last = &jobs;

static void job_free(Job *j)
{
    for (uint32_t i = 0; i < j->nwait; i++) set_put(j->wait[i]);
    for (uint32_t i = 0; i < j->nhold; i++) hold_put(j->g, j->hold[i]);
    fence_put(j->done), gpu_file_put(j->g), kfree(j);
}
static bool dry(void)
{
    const char *s = cmdline_get("gpu");
    return s && !strcmp(s, "dry");
}
static int job_dry(const Job *j) /* what a GPU does last: the first word of a job says how it ended, 1: well */
{
    thread_sleep(1000000);
    return gpu_poke(j->g, j->at, 1) ? 0 : -EFAULT;
}
static void run(void *pixels) /* a thread for each of the two parts */
{
    uint64_t f = spin_lock(&lock);
    for (;;) {
        Job **p = &jobs, *j;
        for (; (j = *p); p = &j->next) {
            bool ready = !(j->needs & PIXELS) == !pixels;
            for (uint32_t i = 0; i < j->nwait && ready; i++) ready = over(j->wait[i]);
            if (ready) break;
        }
        if (!j) {
            wq_sleep(&waiting, &lock);
            continue;
        }
        if (!(*p = j->next)) last = p;
        spin_unlock(&lock, f);
        const int e = dry() ? job_dry(j) : gpu_run(j->g, j->at, !pixels, j->needs & CYCLES);
        f = spin_lock(&lock);
        j->done->error = e, j->done->at = now_ns(), atomic_store(&j->done->over, true);
        atomic_fetch_sub(&j->g->jobs, 1);
        wq_wake(&waiting, ALL);
        spin_unlock(&lock, f);
        poll_notify(), job_free(j);
        f = spin_lock(&lock);
    }
}
typedef struct { uint64_t at, in; uint32_t nin, out; uint64_t bos; uint32_t nbos, needs; } Submit;
static long submit(Card *c, const Submit *q)
{
    if (!q->at || (q->needs & ~(uint32_t)(PIXELS | CYCLES)) || q->nin > MOST || q->nbos > MOST) return -EINVAL;
    const int part = q->needs & PIXELS;
    Job *j = kzalloc(sizeof *j + (q->nin + 2 * (q->nbos + 1)) * sizeof(void *));
    Set *mine = kzalloc(sizeof *mine + sizeof *mine->of);
    Sync *out = nullptr;
    long r = 0;
    uint32_t h;
    if (j) j->g = c->g, atomic_fetch_add(&c->g->refs, 1), j->at = q->at, j->needs = q->needs, j->wait = (Set **)(j + 1), j->hold = (Hold **)(j->wait + q->nin + q->nbos + 1), j->done = kzalloc(sizeof *j->done);
    if (j && j->done) j->done->refs = 1;
    if (!j || !mine || !j->done) r = -ENOMEM;
    else mine->refs = 1, mine->n = 1, mine->of[0] = j->done, j->done->refs = 2;
    if (!r && q->out && !(out = sync_get(c, q->out))) r = -ENODEV;
    for (uint32_t i = 0; i < q->nin && !r; i++) {
        if (copy_in(&h, q->in + 4ull * i, 4)) { r = -EFAULT; break; }
        Sync *s = sync_get(c, h);
        Set *w = s ? look(&s->set) : nullptr;
        if (w) j->wait[j->nwait++] = w;
        else r = s ? -EINVAL : -ENOENT; /* nobody has said yet what it waits for */
        sync_put(s);
    }
    for (uint32_t i = 0; i < q->nbos && !r; i++) {
        if (copy_in(&h, q->bos + 4ull * i, 4)) r = -EFAULT;
        else if ((j->hold[j->nhold] = hold_get(c->g, h))) j->nhold++;
        else r = -ENOENT;
    }
    uint64_t f = spin_lock(&lock);
    while (!r && atomic_load(&c->g->jobs) >= WAITING) r = rest(INT64_MAX);
    spin_unlock(&lock, f);
    if (r) {
        if (mine && !mine->n) kfree(mine);
        else set_put(mine);
        if (j) job_free(j);
        return sync_put(out), r;
    }
    /* From here on nothing fails. Whoever used one of its objects before is waited for, and so is the job before it on the same part; the next ones wait for this one. */
    mutex_lock(&submits);
    for (uint32_t i = 0; i < j->nhold; i++) {
        Set *w = look(&j->hold[i]->bo->busy);
        if (over(w)) set_put(w);
        else j->wait[j->nwait++] = w;
    }
    if (c->g->last[part]) j->wait[j->nwait++] = look(&c->g->last[part]);
    for (uint32_t i = 0; i < j->nhold; i++) change(&j->hold[i]->bo->busy, set_ref(mine));
    change(&c->g->last[part], set_ref(mine));
    if (out) change(&out->set, set_ref(mine));
    atomic_fetch_add(&c->g->jobs, 1);
    f = spin_lock(&lock);
    *last = j, last = &j->next;
    wq_wake(&waiting, ALL);
    spin_unlock(&lock, f);
    mutex_unlock(&submits);
    set_put(mine), sync_put(out);
    return 0;
}

/* ---- the node ---- */

bool render_there(void)
{
    const char *s = cmdline_get("gpu");
    return dry() || (s && !strcmp(s, "on") && board.gpu && board.gpu_irq);
}
static bool param(uint32_t which, uint64_t *v)
{
    enum { STAMP = 41, STAMPS };
    /* that of the Unisoc T820 */
    static const uint32_t made_up[GPU_FACTS] = {0x9091, 0x10, 0x50005, 1, 1, 0x55, 0xff, 7, 0x7120206, 0, 0x809, 0x101, 0x2830, 0x48000, 0x400, 0x200, 0x200, 0, 0xf7fffffe, 0xc3fff7ff, 0xbfe1ff9f, 0x10f6, 0x20e, 0x1c9e, 0x1e, [38] = 1};
    if (which >= STAMPS + 1) return false;
    *v = which == STAMP ? SYSREG_RD("cntvct_el0") : which == STAMPS ? SYSREG_RD("cntfrq_el0") : dry() ? made_up[which] : gpu_facts[which];
    return true;
}
static long tell(uint64_t to, uint64_t *len, const char *s) /* as much as there is room for, and how long it is */
{
    const uint64_t n = strlen(s), room = *len;
    *len = n;
    return to && room && copy_out(to, s, MIN(n, room)) ? -EFAULT : 0;
}
static long render_ioctl(File *f, uint64_t cmd, uint64_t arg)
{
    Card *c = f->priv;
    const uint32_t nr = cmd & 0xff, size = cmd >> 16 & 0x3fff;
    union {
        struct { int32_t major, minor, patch, pad; uint64_t nname, name, ndate, date, nabout, about; } version;
        struct { uint64_t which, value; } cap;
        struct { uint32_t handle, flags; union { uint64_t at; int64_t until; }; } one;
        struct { uint32_t size, flags, handle, pad; uint64_t at; } make;
        struct { uint32_t handle, how, kept; } keep;
        struct { uint64_t handles; uint32_t n, pad; } many;
        AsFile file;
        Wait wait;
        Submit submit;
    } q = {0};
    uint64_t va = 0;
    Bo *b = nullptr;
    long r = 0;
    if ((cmd >> 8 & 0xff) != 'd') return -ENOTTY;
    if ((cmd >> 30 & 1) && copy_in(&q, arg, MIN(size, sizeof q))) return -EFAULT; /* what a newer or older program has more or less is 0 */
    if ((nr == 0x41 || nr == 0x43 || nr == 0x45 || nr == 0x48 || nr == 0x2d) && !(b = bo_get(c->g, q.one.handle, &va))) return -ENOENT; /* they are about an object */
    switch (nr) {
    case 0x00: /* VERSION */
        q.version.major = 1, q.version.minor = 3, q.version.patch = 0;
        r = tell(q.version.name, &q.version.nname, "panfrost");
        if (!r) r = tell(q.version.date, &q.version.ndate, "0");
        if (!r) r = tell(q.version.about, &q.version.nabout, "micros's own, for a Mali GPU");
        break;
    case 0x0c: /* GET_CAP */
        if (q.cap.which == 5) q.cap.value = 3;                               /* PRIME: both ways */
        else if (q.cap.which == 6 || q.cap.which == 0x13) q.cap.value = 1; /* TIMESTAMP_MONOTONIC, SYNCOBJ */
        else if (q.cap.which == 0x14) q.cap.value = 0;                       /* SYNCOBJ_TIMELINE */
        else r = -EOPNOTSUPP;
        break;
    case 0x09: r = bo_close(c->g, q.one.handle); break; /* GEM_CLOSE */
    case 0x2d:                                         /* PRIME_HANDLE_TO_FD */
        if (q.file.flags & ~(uint32_t)(O_CLOEXEC | 2) || (b->flags & BO_HEAP)) r = -EINVAL;
        else if ((r = give(&buf_ops, b, q.file.flags)), b = nullptr, r >= 0) q.file.fd = (int32_t)r, r = 0;
        break;
    case 0x2e: { /* PRIME_FD_TO_HANDLE */
        File *x = taken(q.file.fd, &buf_ops, &r);
        if (x) r = bo_open(c->g, x->priv, &q.file.handle), file_put(x);
        break;
    }
    case 0xbf: /* SYNCOBJ_CREATE */
        r = q.one.flags > 1 ? -EINVAL : sync_add(c, sync_new(q.one.flags ? set_ref(&nothing) : nullptr), &q.one.handle);
        break;
    case 0xc0: { /* SYNCOBJ_DESTROY */
        mutex_lock(&c->lock);
        Sync *s = q.one.flags || !q.one.handle || q.one.handle > c->n ? nullptr : c->of[q.one.handle - 1];
        if (s) c->of[q.one.handle - 1] = nullptr;
        mutex_unlock(&c->lock);
        sync_put(s), r = s ? 0 : -EINVAL;
        break;
    }
    case 0xc1: r = sync_out(c, &q.file); break;
    case 0xc2: r = sync_in(c, &q.file); break;
    case 0xc3: r = sync_wait(c, &q.wait); break;
    case 0xc4: case 0xc5: /* SYNCOBJ_RESET, SYNCOBJ_SIGNAL */
        r = q.many.pad || !q.many.n || q.many.n > MOST ? -EINVAL : sync_each(c, q.many.handles, q.many.n, nr == 0xc5 ? &nothing : nullptr);
        break;
    case 0xca: case 0xcb: case 0xcc: case 0xcd: case 0xcf: r = -EOPNOTSUPP; break; /* with points in time */
    case 0x40: r = submit(c, &q.submit); break;
    case 0x41: { /* WAIT_BO */
        Set *s = look(&b->busy);
        r = q.one.flags ? -EINVAL : set_wait(s, q.one.until);
        if (r == -ETIME) r = q.one.until ? -ETIMEDOUT : -EBUSY;
        set_put(s);
        break;
    }
    case 0x42: r = q.make.pad ? -EINVAL : bo_create(c->g, q.make.size, q.make.flags, &q.make.handle, &q.make.at); break;
    case 0x43: /* MMAP_BO: what to give mmap */
        if (q.one.flags || (b->flags & BO_HEAP)) r = -EINVAL;
        else q.one.at = (uint64_t)q.one.handle << 32;
        break;
    case 0x44: r = q.one.flags || !param(q.one.handle, &q.one.at) ? -EINVAL : 0; break; /* GET_PARAM */
    case 0x45: q.one.at = va, r = q.one.flags ? -EINVAL : 0; break;                      /* GET_BO_OFFSET */
    case 0x48: q.keep.kept = 1, r = q.keep.how > 1 ? -EINVAL : 0; break; /* MADVISE: it may go if memory is short. So far it never does */
    case 0x01: case 0x02: case 0x0a: case 0x0b: case 0x0d: case 0x11: case 0x1e: case 0x1f: r = -EACCES; break; /* for who has the screen */
    default: r = nr >= 0xa0 && nr < 0xbf ? -EACCES : -EINVAL;
    }
    bo_put(b);
    return (cmd >> 31 & 1) && copy_out(arg, &q, MIN(size, sizeof q)) ? -EFAULT : r;
}
File *render_memory(File *f, uint64_t *off) /* what is mapped there of it */
{
    Bo *b = bo_get(((Card *)f->priv)->g, (uint32_t)(*off >> 32), nullptr);
    File *m = b && !(b->flags & BO_HEAP) ? file_new(&buf_ops, f->flags & 3, nullptr) : nullptr;
    if (m) m->priv = b;
    else bo_put(b);
    *off &= 0xffffffff;
    return m;
}
static void render_close(File *f)
{
    Card *c = f->priv;
    if (!c) return;
    for (uint32_t i = 0; i < c->n; i++) sync_put(c->of[i]);
    gpu_file_close(c->g), kfree(c->of), kfree(c);
}
long render_open(File *f)
{
    static bool begun;
    Card *c = kzalloc(sizeof *c);
    if (c && !(c->g = gpu_file_new())) kfree(c), c = nullptr;
    if (!c) return -ENOMEM;
    if (!dry() && !(c->g->uses = gpu_use())) return gpu_file_close(c->g), kfree(c), -ENODEV;
    f->priv = c;
    mutex_lock(&submits);
    if (!begun) thread_spawn(run, nullptr, "gpu", -1), thread_spawn(run, (void *)1, "gpu pixels", -1), begun = true;
    mutex_unlock(&submits);
    return 0;
}
const FileOps render_ops = {.name = "renderD128", .ioctl = render_ioctl, .close = render_close};
bool render_is(const File *f) { return f->ops == &render_ops; }
