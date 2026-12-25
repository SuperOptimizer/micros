/* epoll, and eventfd, which goes with it. An epoll is an open file that knows of others: which bits each is watched for, and what the
   program wants back when one is ready. Waiting is poll's way (fs.c): anything that changes anywhere wakes every waiter, and it
   looks again at all it watches. "Edge" watches tell of a thing once each time something comes: every kind of file counts for
   itself what has come (its poll's `stamp`), so two looks can be compared even when nobody looked in between. */
#include "fs.h"

enum { O_NONBLOCK = 0x800, O_CLOEXEC = 0x80000 };
enum { ONESHOT = 1u << 30, EDGE = 1u << 31 };
typedef struct Watch {
    struct Watch *next, **prev;   /* the epoll's, those told of longest ago first */
    struct Watch *fnext, **fprev; /* the file's */
    struct Epoll *ep;
    File *f; /* not a reference: a file is closed when its last number goes, watched or not */
    int fd;
    bool off; /* told of once, as was asked, and not to be again until the next epoll_ctl */
    uint32_t want, seen; /* seen: the bits at the last look */
    uint64_t data;
    uint32_t stamp[2];
} Watch;
typedef struct Epoll {
    Watch *first, **last;
    const File *self;
} Epoll;
#ifdef __aarch64__
typedef struct {
#else
typedef struct [[gnu::packed]] { /* only there */
#endif
    uint32_t events;
    uint64_t data;
} Event;
static Spin lock; /* every watch. The locks inside files' polls come after it */

static void link_last(Epoll *e, Watch *w)
{
    w->next = nullptr, w->prev = e->last;
    *e->last = w, e->last = &w->next;
}
static void unlink_ep(Epoll *e, Watch *w)
{
    if (w->next) w->next->prev = w->prev;
    else e->last = w->prev;
    *w->prev = w->next;
}
static void drop(Watch *w) /* lock held; the caller frees it */
{
    unlink_ep(w->ep, w);
    if (w->fnext) w->fnext->fprev = w->fprev;
    *w->fprev = w->fnext;
}
void epoll_gone(File *f) /* f is about to be closed */
{
    uint64_t fl = spin_lock(&lock);
    for (Watch *w; (w = f->watch);) drop(w), kfree(w);
    spin_unlock(&lock, fl);
}

/* What w's file is ready for that has not been told yet; 0: nothing. */
static const FileOps ep_ops;
static uint32_t ready(Epoll *e, uint32_t *stamp);
static uint32_t look(Watch *w)
{
    uint32_t stamp[2] = {0}, m = w->f->ops == &ep_ops ? ready(w->f->priv, stamp) : poll_bits(w->f, stamp), was = w->seen;
    bool news = (m & w->want & ~was) || (m & (POLLERR | POLLHUP) & ~was) || (stamp[0] != w->stamp[0] && (m & w->want & ~(uint32_t)(POLLOUT | 0x100))) ||
                (stamp[1] != w->stamp[1] && (m & w->want & POLLOUT));
    w->seen = m, w->stamp[0] = stamp[0], w->stamp[1] = stamp[1];
    if (w->off || ((w->want & EDGE) && !news)) return 0;
    return m & (w->want | POLLERR | POLLHUP);
}
static uint32_t ready(Epoll *e, uint32_t *stamp) /* lock held */
{
    uint32_t m = 0;
    for (Watch *w = e->first; w; w = w->next) {
        Watch as_it_was = *w; /* being asked about is not being told */
        if (look(w)) m = POLLIN | 0x40;
        stamp[0] += w->stamp[0] + w->stamp[1]; /* another as soon as any of theirs is */
        w->seen = as_it_was.seen, w->stamp[0] = as_it_was.stamp[0], w->stamp[1] = as_it_was.stamp[1];
    }
    return m;
}
static uint32_t ep_poll(File *f, uint32_t *stamp)
{
    uint64_t fl = spin_lock(&lock);
    uint32_t m = ready(f->priv, stamp);
    spin_unlock(&lock, fl);
    return m;
}
static bool may_hold(const Epoll *e, const Epoll *in, int deep) /* lock held: not itself, however far down, and not too far */
{
    if (e == in || deep > 4) return false;
    for (const Watch *w = in->first; w; w = w->next)
        if (w->f->ops == &ep_ops && !may_hold(e, w->f->priv, deep + 1)) return false;
    return true;
}
static long ep_rw(File *, uint64_t, uint64_t, uint64_t) { return -EINVAL; }
static void ep_close(File *f)
{
    Epoll *e = f->priv;
    uint64_t fl = spin_lock(&lock);
    for (Watch *w; (w = e->first);) drop(w), kfree(w);
    spin_unlock(&lock, fl);
    kfree(e);
}
static const FileOps ep_ops = {.name = "[eventpoll]", .read = ep_rw, .write = ep_rw, .poll = ep_poll, .close = ep_close};

long fd_make(Proc *p, const FileOps *ops, void *priv, uint32_t flags)
{
    File *f = priv ? file_new(ops, 2 /* O_RDWR */ | (flags & O_NONBLOCK), nullptr) : nullptr;
    if (!f) {
        kfree(priv);
        return -ENOMEM;
    }
    f->priv = priv;
    long fd = fd_install(p, f, flags & O_CLOEXEC);
    if (fd < 0) file_put(f);
    return fd;
}
static long ep_create(Proc *p, uint32_t flags)
{
    if (flags & ~(uint32_t)O_CLOEXEC) return -EINVAL;
    Epoll *e = kzalloc(sizeof *e);
    if (e) e->last = &e->first;
    return fd_make(p, &ep_ops, e, flags);
}
static int above(const File *f, int deep) /* (lock) how many of them stand in a row, each watched by the next: from this up, and from this down */
{
    int most = 1;
    for (const Watch *w = f ? f->watch : nullptr; w && deep < 8; w = w->fnext) most = MAX(most, 1 + above(w->ep->self, deep + 1));
    return most;
}
static int below(const Epoll *e, int deep)
{
    int most = 1;
    for (const Watch *w = e->first; w && deep < 8; w = w->next)
        if (w->f->ops == &ep_ops) most = MAX(most, 1 + below(w->f->priv, deep + 1));
    return most;
}
static long ep_ctl(Epoll *e, int op, int fd, File *f, const Event *ev)
{
    enum { ADD = 1, DEL, MOD };
    if (op < ADD || op > MOD) return -EINVAL;
    if (!f->ops->poll) return -EPERM; /* always ready, so nothing to wait for: Linux says so too */
    Watch *fresh = op == ADD ? kzalloc(sizeof *fresh) : nullptr, *gone = fresh;
    if (op == ADD && !fresh) return -ENOMEM;
    long r = 0;
    uint64_t fl = spin_lock(&lock);
    Watch *w = f->watch;
    while (w && (w->ep != e || w->fd != fd)) w = w->fnext;
    if (op == ADD ? w != nullptr : !w)
        r = op == ADD ? -EEXIST : -ENOENT;
    else if (op == ADD && f->ops == &ep_ops && (!may_hold(e, f->priv, 0) || above(e->self, 0) + below(f->priv, 0) > 5))
        r = e == f->priv ? -EINVAL : -ELOOP;
    else if (op == DEL)
        drop(w), gone = w;
    else if (op == ADD || op == MOD) {
        if (op == ADD) {
            w = fresh, gone = nullptr;
            w->ep = e, w->f = f, w->fd = fd;
            link_last(e, w);
            if ((w->fnext = f->watch)) w->fnext->fprev = &w->fnext;
            w->fprev = &f->watch, f->watch = w;
        }
        w->want = ev->events, w->data = ev->data, w->seen = 0, w->off = false; /* what is ready already is news */
    } else
        r = -EINVAL;
    spin_unlock(&lock, fl);
    kfree(gone);
    if (!r && op != DEL) poll_notify(); /* somebody may be waiting on it already */
    return r;
}
static long ep_wait(Epoll *e, uint64_t uevents, int max, uint64_t deadline)
{
    if (max <= 0) return -EINVAL;
    max = MIN(max, 128);
    Event *ev = kmalloc((size_t)max * sizeof *ev);
    if (!ev) return -ENOMEM;
    long n = 0;
    for (;;) {
        uint64_t gen = poll_begin(), fl = spin_lock(&lock);
        Watch *end = nullptr; /* the first that was told of just now, and so moved behind the rest */
        for (Watch *w = e->first, *next; w && w != end && n < max; w = next) {
            next = w->next;
            uint32_t m = look(w);
            if (!m) continue;
            ev[n++] = (Event){m, w->data};
            w->off = w->want & ONESHOT;
            if (!next) break;
            unlink_ep(e, w), link_last(e, w);
            if (!end) end = w;
        }
        spin_unlock(&lock, fl);
        if (n || deadline == 1) break;
        int why = poll_sleep(gen, deadline);
        if (why != WOKEN) {
            n = why == TIMEDOUT ? 0 : -EINTR;
            break;
        }
    }
    if (n > 0 && copy_out(uevents, ev, (uint64_t)n * sizeof *ev)) n = -EFAULT;
    kfree(ev);
    return n;
}

/* ---- eventfd: a number that is added to and taken ---- */

typedef struct {
    Spin lock;
    uint64_t n;
    bool one_by_one;
    uint32_t came, full; /* for poll's stamp */
    WaitQ wait;
} Counter;
#define COUNTER_MAX (~0ull - 1)

static long ev_rw(File *f, uint64_t buf, uint64_t len, bool write)
{
    Counter *c = f->priv;
    uint64_t v = 0;
    if (len < 8 || (write && copy_in(&v, buf, 8))) return len < 8 ? -EINVAL : -EFAULT;
    if (write && v == ~0ull) return -EINVAL;
    uint64_t fl = spin_lock(&c->lock);
    while (write ? COUNTER_MAX - c->n < v : !c->n) {
        c->full += write;
        if ((f->flags & O_NONBLOCK) || wq_wait(&c->wait, &c->lock, 0, ATT_SIG | ATT_KILL) == INTERRUPTED) {
            spin_unlock(&c->lock, fl);
            return f->flags & O_NONBLOCK ? -EAGAIN : -ERESTART;
        }
    }
    if (write) c->n += v, c->came++;
    else v = c->one_by_one ? 1 : c->n, c->n -= v;
    wq_wake(&c->wait, ALL);
    spin_unlock(&c->lock, fl);
    poll_notify();
    return !write && copy_out(buf, &v, 8) ? -EFAULT : 8;
}
static long ev_read(File *f, uint64_t buf, uint64_t len, uint64_t) { return ev_rw(f, buf, len, false); }
static long ev_write(File *f, uint64_t buf, uint64_t len, uint64_t) { return ev_rw(f, buf, len, true); }
static uint32_t ev_poll(File *f, uint32_t *stamp)
{
    Counter *c = f->priv;
    uint64_t fl = spin_lock(&c->lock);
    uint32_t m = (c->n ? POLLIN : 0) | (c->n < COUNTER_MAX ? POLLOUT : 0);
    stamp[0] = c->came, stamp[1] = c->full;
    spin_unlock(&c->lock, fl);
    return m;
}
static void ev_close(File *f) { kfree(f->priv); }
static const FileOps ev_ops = {.name = "[eventfd]", .read = ev_read, .write = ev_write, .poll = ev_poll, .close = ev_close};
File *eventfd_get(Proc *p, uint64_t fd)
{
    File *f = fd_get(p, fd);
    if (f && f->ops != &ev_ops) file_put(f), f = nullptr;
    return f;
}
void eventfd_signal(File *f)
{
    Counter *c = f->priv;
    uint64_t fl = spin_lock(&c->lock);
    if (c->n < COUNTER_MAX) c->n++, c->came++;
    wq_wake(&c->wait, ALL);
    spin_unlock(&c->lock, fl);
    poll_notify();
}
static long ev_create(Proc *p, uint32_t n, uint32_t flags)
{
    if (flags & ~(uint32_t)(O_CLOEXEC | O_NONBLOCK | 1)) return -EINVAL;
    Counter *c = kzalloc(sizeof *c);
    if (c) c->n = n, c->one_by_one = flags & 1;
    return fd_make(p, &ev_ops, c, flags);
}

static File *ep_get(Proc *p, uint64_t fd, long *r)
{
    File *f = fd_get(p, fd);
    if (f && f->ops == &ep_ops) return f;
    *r = f ? -EINVAL : -EBADF;
    if (f) file_put(f);
    return nullptr;
}
bool epoll_syscall(Proc *p, uint64_t nr, const uint64_t a[6], long *r)
{
    Thread *t = this_thread();
    File *e, *f;
    Event ev = {0};
    uint64_t ts[2], deadline = 0;
    switch (nr) {
    case 284: *r = ev_create(p, (uint32_t)a[0], 0); return true;
    case 290: *r = ev_create(p, (uint32_t)a[0], (uint32_t)a[1]); return true;
    case 213: *r = (int)a[0] <= 0 ? -EINVAL : ep_create(p, 0); return true;
    case 291: *r = ep_create(p, (uint32_t)a[0]); return true;
    case 233: /* epoll_ctl */
        if (a[1] != 2 && copy_in(&ev, a[3], sizeof ev)) return *r = -EFAULT, true;
        if (!(e = ep_get(p, a[0], r))) return true;
        ((Epoll *)e->priv)->self = e;
        if ((f = fd_get(p, a[2]))) *r = ep_ctl(e->priv, (int)a[1], (int)a[2], f, &ev), file_put(f);
        else *r = -EBADF;
        file_put(e);
        return true;
    case 232: case 281: case 441: /* epoll_wait; epoll_pwait, with signals blocked meanwhile; epoll_pwait2, with a finer time */
        if (nr == 441 && a[3] && copy_in(ts, a[3], 16)) return *r = -EFAULT, true;
        if (nr == 441 && a[3] && (ts[0] >> 63 || ts[1] >= 1000000000)) return *r = -EINVAL, true;
        if (nr == 441) deadline = a[3] ? poll_deadline(ts[0] * 1000000000 + ts[1]) : 0;
        else deadline = (int)a[3] < 0 ? 0 : poll_deadline((uint64_t)(int)a[3] * 1000000);
        if (!(e = ep_get(p, a[0], r))) return true;
        if (!(*r = nr == 232 ? 0 : sig_mask_swap(t, a[4], a[5]))) {
            *r = ep_wait(e->priv, a[1], (int)a[2], deadline);
            if (nr != 232) sig_mask_back(t, *r == -EINTR);
        }
        file_put(e);
        return true;
    }
    return false;
}
