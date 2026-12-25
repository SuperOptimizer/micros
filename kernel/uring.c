/* io_uring: a program writes what it wants done into memory that it shares with the kernel, any number of things at once, and reads there what came of them.
   Each is one of the system calls there are anyway. What can be done at once is done where it is submitted. What would have to wait for a file that says when it
   is ready (a socket, a pipe) waits in `armed`, which one thread of the ring looks after, together with its times; it tries again when there is something. What waits
   for a disk goes to other threads, which do nothing but such calls. All of these are threads of the program's process, so that its memory and files are theirs, but
   they never run any of its code (proc_helper).

   Not here, and io_uring_register says so to who asks: buffers that the ring chooses (PROVIDE_BUFFERS), splice, answers that come many times to one request, but for
   POLL_ADD's. A polling thread for submissions (SQPOLL) is promised, and always asleep, so that the program calls. The structures that a call points at (iovec, msghdr)
   have to stay until it is done. */
#include "fs.h"

enum { NOP, READV, WRITEV, FSYNC, READ_FIXED, WRITE_FIXED, POLL_ADD, POLL_REMOVE, SYNC_RANGE, SENDMSG, RECVMSG, TIMEOUT, TIMEOUT_REMOVE, ACCEPT, CANCEL, LINK_TIMEOUT, CONNECT, FALLOCATE, OPENAT, CLOSE, FILES_UPDATE, STATX, READ, WRITE, FADVISE, MADVISE,
       SEND, RECV, OPENAT2, EPOLL_CTL, SPLICE, PROVIDE, REMOVE, TEE, SHUTDOWN, RENAMEAT, UNLINKAT, MKDIRAT, SYMLINKAT, LINKAT, NOPS };
enum { FIXED = 1, DRAIN = 2, LINK = 4, HARDLINK = 8, ASYNC = 16, SKIP_OK = 64 }; /* an entry's flags */
enum { S_SQPOLL = 2, S_CQSIZE = 8, S_CLAMP = 16, S_DISABLED = 64, S_ALL = 128, S_KNOWN = 0x37fe & ~0xc00 };
enum { SQ_HEAD = 0, SQ_TAIL = 64, CQ_HEAD = 128, CQ_TAIL = 192, SQ_MASK = 256, CQ_MASK = 260, SQ_N = 264, CQ_N = 268, SQ_DROPPED = 272, SQ_FLAGS = 276, CQ_FLAGS = 280, CQ_LOST = 284, CQES = 320 };
enum { MOST_WORKERS = 16, MINE = 0x7ffffff0 /* the number that a request's own file has while it runs: Thread.lent */, O_CLOEXEC_ = 0x80000, O_NONBLOCK_ = 0x800, ETIME = 62 };

typedef struct {
    uint8_t op, flags;
    uint16_t prio;
    int32_t fd;
    uint64_t off, addr;
    uint32_t len, how; /* how: the call's own flags */
    uint64_t user;
    uint16_t buffer, who;
    int32_t file;
    uint64_t addr3, none;
} Entry;
static_assert(sizeof(Entry) == 64);
typedef struct Req {
    struct Req *next;  /* in armed, todo, busy or held */
    struct Req *after; /* what is to be done once this is, and has gone well (LINK) */
    struct Req *limit; /* its LINK_TIMEOUT */
    struct Req *victim; /* of a LINK_TIMEOUT */
    Uring *r;
    Entry e;
    File *f;
    uint32_t want, stamp[2], had;
    uint64_t until; /* 0: no time */
    uint64_t count; /* a TIMEOUT's: it is over once so many have been done in all; 0: only by its time */
    bool nofile;
    bool begun;     /* CONNECT: it has been asked for */
} Req;
struct Uring {
    Spin lock;
    atomic_int refs; /* the open file, its threads */
    Proc *p;         /* whose it is */
    Node *rings, *entries;
    uint32_t nsq, ncq, setup, array; /* array: where the list of entries is, in `rings` */
    WaitQ done, work;
    Req *armed, *todo, **todo_last, *busy, *held, **held_last;
    int nworkers, nidle;
    bool looker, closing, off;
    uint32_t inflight;
    uint64_t ndone;
    struct Late {
        struct Late *next;
        uint64_t v[2];
    } *late, **late_last; /* there was no room for them yet */
    File **files, *bell;
    uint32_t nfiles;
};

static _Atomic uint32_t *word(const Node *n, uint64_t at) { return (_Atomic uint32_t *)(void *)((char *)P2V(n->pages[at / PAGE]) + at % PAGE); }
static uint32_t ready(const Uring *r) { return atomic_load(word(r->rings, CQ_TAIL)) - atomic_load(word(r->rings, CQ_HEAD)); }
static bool put(Uring *r, const uint64_t v[2]) /* lock held */
{
    if (ready(r) >= r->ncq) return false;
    _Atomic uint32_t *tail = word(r->rings, CQ_TAIL);
    const uint32_t t = atomic_load(tail);
    memcpy((void *)(uintptr_t)word(r->rings, CQES + 16ull * (t & (r->ncq - 1))), v, 16);
    atomic_store(tail, t + 1);
    return true;
}
static void flush(Uring *r) /* lock held: what there was no room for */
{
    for (struct Late *l; (l = r->late) && put(r, l->v); kfree(l))
        if (!(r->late = l->next)) r->late_last = &r->late;
    if (!r->late) atomic_fetch_and(word(r->rings, SQ_FLAGS), ~2u);
}
static void post(Uring *r, uint64_t user, int res, uint32_t flags) /* lock held */
{
    const uint64_t v[2] = {user, (uint32_t)res | (uint64_t)flags << 32};
    flush(r);
    if (r->late || !put(r, v)) {
        struct Late *l = kmalloc(sizeof *l);
        if (l) *l = (struct Late){nullptr, {v[0], v[1]}}, *r->late_last = l, r->late_last = &l->next, atomic_fetch_or(word(r->rings, SQ_FLAGS), 2u); /* CQ_OVERFLOW */
        else atomic_fetch_add(word(r->rings, CQ_LOST), 1);
    }
    wq_wake(&r->done, ALL);
}
static void rung(Uring *r) /* who sleeps on the file hears it */
{
    if (r->bell) eventfd_signal(r->bell);
    poll_notify();
}

/* ---- its life ---- */

static void letgo(Uring *r)
{
    if (atomic_fetch_sub(&r->refs, 1) != 1) return;
    for (struct Late *l; (l = r->late); kfree(l)) r->late = l->next;
    if (r->rings) node_put(r->rings);
    if (r->entries) node_put(r->entries);
    kfree(r);
}
static void drop(Req *q)
{
    if (q->f) file_put(q->f);
    kfree(q);
}
static void looker(void *arg);
static void worker(void *arg);
static bool helper(Uring *r, void (*fn)(void *), const char *name)
{
    atomic_fetch_add(&r->refs, 1);
    if (proc_helper(r->p, fn, r, name)) return true;
    letgo(r);
    return false;
}
static void begin(Req *q, bool alone);
static bool unlist(Req **at, const Req *q)
{
    for (; *at; at = &(*at)->next)
        if (*at == q) return *at = q->next, true;
    return false;
}
/* It is over: that is said, and what comes after it begins or is given up. */
static void finish(Req *q, long res)
{
    Uring *r = q->r;
    if (res == -ERESTART) res = -EINTR;
    const bool rw = q->e.op == READ || q->e.op == WRITE || q->e.op == READ_FIXED || q->e.op == WRITE_FIXED || q->e.op == SEND || q->e.op == RECV;
    const bool well = res >= 0 && !(rw && (uint64_t)res < q->e.len);
    Req *next = q->after, *gone = nullptr, *limit = nullptr, *go = nullptr;
    uint64_t f = spin_lock(&r->lock);
    if (q->limit && unlist(&r->armed, q->limit)) limit = q->limit, post(r, limit->e.user, -ECANCELED, 0), r->inflight--, r->ndone++;
    if (!(q->e.flags & SKIP_OK) || res < 0) post(r, q->e.user, (int)res, 0);
    r->inflight--, r->ndone++;
    if (next && !well && !(q->e.flags & HARDLINK)) {
        for (Req *x = gone = next; x; x = x->after) {
            post(r, x->e.user, -ECANCELED, 0);
            if (x->limit) post(r, x->limit->e.user, -ECANCELED, 0);
        }
        next = nullptr;
    }
    if (next) r->inflight++;
    else if (r->held && !r->inflight) { /* those that were to wait for all before them: up to the next that says so */
        Req **last = &r->held;
        do last = &(*last)->next;
        while (*last && !((*last)->e.flags & DRAIN));
        go = r->held, r->held = *last, *last = nullptr;
        if (!r->held) r->held_last = &r->held;
        for (Req *x = go; x; x = x->next) r->inflight++;
    }
    bool counted = false;
    for (const Req *x = r->armed; x; x = x->next) counted |= x->count && r->ndone >= x->count;
    spin_unlock(&r->lock, f);
    (void)counted; /* (rung() wakes who looks after those) */
    if (limit) drop(limit);
    for (Req *x; (x = gone); drop(x)) {
        gone = x->after;
        if (x->limit) drop(x->limit);
    }
    drop(q);
    rung(r);
    if (next) begin(next, false);
    for (Req *x; (x = go);) go = x->next, begin(x, false);
}

/* ---- the calls ---- */

enum { NOW, WAITS, DISK }; /* how it is done: it does not take long; it may wait for the file to be ready; for a disk */
static int kind(const Req *q)
{
    const bool disk = q->f && q->f->node && (TYPE(q->f->node) == S_IFREG || TYPE(q->f->node) == S_IFBLK);
    switch (q->e.op) {
    case READV: case WRITEV: case READ: case WRITE: case READ_FIXED: case WRITE_FIXED: return disk ? DISK : WAITS;
    case SENDMSG: case RECVMSG: case ACCEPT: case CONNECT: case SEND: case RECV: return WAITS;
    case FSYNC: case SYNC_RANGE: case FALLOCATE: return DISK;
    }
    return NOW;
}
static bool wants_file(int op) { return op == READV || op == WRITEV || op == FSYNC || op == READ_FIXED || op == WRITE_FIXED || op == POLL_ADD || (op >= SYNC_RANGE && op <= RECVMSG) || op == ACCEPT || op == CONNECT || op == FALLOCATE || op == READ || op == WRITE || op == FADVISE || op == SEND || op == RECV || op == SHUTDOWN; }
static bool writes(int op) { return op == WRITEV || op == WRITE_FIXED || op == SENDMSG || op == CONNECT || op == WRITE || op == SEND; }
static long call(uint64_t nr, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t g)
{
    Proc *p = this_thread()->proc;
    const uint64_t v[6] = {a, b, c, d, e, g};
    long r = -EINVAL;
    if (!fs_syscall(p, nr, v, &r) && !sock_syscall(p, nr, v, &r)) epoll_syscall(p, nr, v, &r);
    return r;
}
static long run(Req *q)
{
    const Entry *e = &q->e;
    Thread *t = this_thread();
    const bool at = q->f && q->f->ops->seek && e->off != ~0ull;
    const uint64_t dir = (uint64_t)(int64_t)e->fd;
    long r;
    t->lent = q->f;
    switch (e->op) {
    case NOP: r = 0; break;
    case READ: case READ_FIXED: r = at ? call(17, MINE, e->addr, e->len, e->off, 0, 0) : call(0, MINE, e->addr, e->len, 0, 0, 0); break;
    case WRITE: case WRITE_FIXED: r = at ? call(18, MINE, e->addr, e->len, e->off, 0, 0) : call(1, MINE, e->addr, e->len, 0, 0, 0); break;
    case READV: r = call(327, MINE, e->addr, e->len, at ? e->off : ~0ull, 0, e->how); break;
    case WRITEV: r = call(328, MINE, e->addr, e->len, at ? e->off : ~0ull, 0, e->how); break;
    case FSYNC: r = call(e->how & 1 ? 75 : 74, MINE, 0, 0, 0, 0, 0); break;
    case SYNC_RANGE: r = call(277, MINE, e->off, e->len, e->how, 0, 0); break;
    case FALLOCATE: r = call(285, MINE, e->len, e->off, e->addr, 0, 0); break;
    case FADVISE: r = call(221, MINE, e->off, e->len, e->how, 0, 0); break;
    case MADVISE: r = mem_advise(t->proc->space, e->addr, e->len, e->how); break;
    case SENDMSG: r = call(46, MINE, e->addr, e->how, 0, 0, 0); break;
    case RECVMSG: r = call(47, MINE, e->addr, e->how, 0, 0, 0); break;
    case SEND: r = call(44, MINE, e->addr, e->len, e->how, 0, 0); break;
    case RECV: r = call(45, MINE, e->addr, e->len, e->how, 0, 0); break;
    case ACCEPT: r = call(288, MINE, e->addr, e->off, e->how, 0, 0); break;
    case CONNECT: r = call(42, MINE, e->addr, e->off, 0, 0, 0); break;
    case SHUTDOWN: r = call(48, MINE, e->len, 0, 0, 0, 0); break;
    case OPENAT: r = call(257, dir, e->addr, e->how, e->len, 0, 0); break;
    case OPENAT2: r = call(437, dir, e->addr, e->off, e->len, 0, 0); break;
    case CLOSE: r = call(3, (uint32_t)e->fd, 0, 0, 0, 0, 0); break;
    case STATX: r = call(332, dir, e->addr, e->how, e->len, e->off, 0); break;
    case EPOLL_CTL: r = call(233, (uint32_t)e->fd, e->len, e->off, e->addr, 0, 0); break;
    case RENAMEAT: r = call(316, dir, e->addr, (uint64_t)(int32_t)e->len, e->off, e->how, 0); break;
    case UNLINKAT: r = call(263, dir, e->addr, e->how, 0, 0, 0); break;
    case MKDIRAT: r = call(258, dir, e->addr, e->len, 0, 0, 0); break;
    case SYMLINKAT: r = call(266, e->addr, dir, e->off, 0, 0, 0); break;
    case LINKAT: r = call(265, dir, e->addr, (uint64_t)(int32_t)e->len, e->off, e->how, 0); break;
    default: r = -EINVAL;
    }
    t->lent = nullptr;
    return r;
}
static void arm(Req *q) /* until its file is ready, or its time has come */
{
    Uring *r = q->r;
    uint64_t f = spin_lock(&r->lock);
    const bool first = !r->looker;
    r->looker = true;
    q->next = r->armed, r->armed = q;
    spin_unlock(&r->lock, f);
    if (first && !helper(r, looker, "iou-poll")) {
        f = spin_lock(&r->lock);
        r->looker = false;
        const bool mine = unlist(&r->armed, q);
        spin_unlock(&r->lock, f);
        if (mine) finish(q, -EAGAIN);
        return;
    }
    poll_notify();
}
static bool try(Req *q) /* false: it has to wait. True: it is over */
{
    Thread *t = this_thread();
    t->nowait = true;
    long r = run(q);
    t->nowait = false;
    const bool rw = q->e.op != SENDMSG && q->e.op != RECVMSG && q->e.op != ACCEPT && q->e.op != CONNECT && q->e.op != SEND && q->e.op != RECV;
    if (q->e.op == CONNECT) {
        if (q->begun && (r == -EISCONN || r == -EALREADY)) {
            int v = 0;
            r = r == -EALREADY ? -EINPROGRESS : (v = sock_error(q->f)) ? -v : 0;
        }
        if (r == -EINTR || r == -EINPROGRESS || r == -ERESTART) return q->begun = true, false;
        if (q->begun && r < 0) {
            const int v = sock_error(q->f);
            if (v) r = -v;
        }
    } else if (r == -ERESTART || r == -EINTR || (r == -EAGAIN && !(rw ? q->f->flags & O_NONBLOCK_ : (q->e.op == ACCEPT ? 0 : q->e.how & 0x40 /* DONTWAIT */)))) return false;
    finish(q, r);
    return true;
}
static void hire(Req *q) /* another thread does it */
{
    Uring *r = q->r;
    uint64_t f = spin_lock(&r->lock);
    const bool more = !r->nidle && r->nworkers < MOST_WORKERS;
    r->nworkers += more;
    q->next = nullptr, *r->todo_last = q, r->todo_last = &q->next;
    wq_wake(&r->work, 1);
    spin_unlock(&r->lock, f);
    if (!more || helper(r, worker, "iou-wrk")) return;
    f = spin_lock(&r->lock);
    const bool none = !--r->nworkers && unlist(&r->todo, q);
    if (none) {
        r->todo_last = &r->todo;
        while (*r->todo_last) r->todo_last = &(*r->todo_last)->next;
    }
    spin_unlock(&r->lock, f);
    if (none) finish(q, run(q)); /* then here */
}
static long give_up(Uring *r, uint64_t user, int fd, uint32_t how) /* CANCEL, POLL_REMOVE */
{
    enum { EVERY = 1, BY_FD = 2, ANY = 4 };
    long n = 0;
    bool busy = false;
    for (;;) {
        Req *q = nullptr;
        uint64_t f = spin_lock(&r->lock);
        for (int k = 0; k < 3 && !q; k++) {
            Req **at = k == 0 ? &r->armed : k == 1 ? &r->todo : &r->held;
            for (; *at && !q; at = q ? at : &(*at)->next)
                if (!(*at)->victim && (how & ANY || (how & BY_FD ? (*at)->e.fd == fd && (*at)->f : (*at)->e.user == user))) q = *at, *at = q->next;
            if (k == 1 && q)
                for (r->todo_last = &r->todo; *r->todo_last;) r->todo_last = &(*r->todo_last)->next;
            if (k == 2 && q)
                for (r->inflight++, r->held_last = &r->held; *r->held_last;) r->held_last = &(*r->held_last)->next;
        }
        for (const Req *x = r->busy; x; x = x->next) busy |= x->e.user == user;
        spin_unlock(&r->lock, f);
        if (!q) break;
        finish(q, -ECANCELED), n++;
        if (!(how & (EVERY | ANY))) break;
    }
    return how & (EVERY | ANY) ? n : n ? 0 : busy ? -EALREADY : -ENOENT;
}
static long time_of(uint64_t at, uint32_t how, uint64_t *until)
{
    enum { ABS = 1, REAL = 8 };
    uint64_t t[2];
    if (copy_in(t, at, 16)) return -EFAULT;
    if ((int64_t)t[0] < 0 || t[1] >= 1000000000) return -EINVAL;
    const uint64_t ns = MIN(t[0], 1ull << 33) * 1000000000 + t[1];
    *until = !(how & ABS) ? now_ns() + ns + 1 : how & REAL ? (ns > wall_base ? ns - wall_base : 1) : ns + 1;
    return 0;
}
static long prepare(Req *q) /* what of it has to be looked at when it is submitted */
{
    const Entry *e = &q->e;
    Uring *r = q->r;
    if (e->op >= NOPS || e->op == SPLICE || e->op == PROVIDE || e->op == REMOVE || e->op == TEE || e->flags & 0xa0) return -EINVAL;
    if ((e->op == ACCEPT || e->op == RECV || e->op == RECVMSG || e->op == SEND || e->op == SENDMSG) && e->prio & (e->op == ACCEPT ? 3 : 0x16)) return -EINVAL; /* (one answer for each request) */
    if (wants_file(e->op)) {
        if (e->flags & FIXED) {
            uint64_t f = spin_lock(&r->lock);
            if ((uint32_t)e->fd < r->nfiles && (q->f = r->files[e->fd])) atomic_fetch_add(&q->f->refs, 1);
            spin_unlock(&r->lock, f);
        } else q->f = fd_get(r->p, (uint32_t)e->fd);
        q->nofile = !q->f || file_only_place(q->f); /* (which it says when its turn has come) */
    }
    q->want = e->op == POLL_ADD ? (e->how & 0xffff) | POLLERR | POLLHUP : writes(e->op) ? POLLOUT | POLLERR | POLLHUP : POLLIN | POLLERR | POLLHUP | POLLRDHUP;
    if (e->op == TIMEOUT || e->op == LINK_TIMEOUT) {
        if (e->len != 1 || e->how & ~0x2dfu) return -EINVAL;
        return time_of(e->addr, e->how, &q->until);
    }
    return 0;
}
static void begin(Req *q, bool alone) /* (it counts as in flight) */
{
    Uring *r = q->r;
    const Entry *e = &q->e;
    if (q->limit) { /* its time runs from now on */
        uint64_t f = spin_lock(&r->lock);
        r->inflight++;
        spin_unlock(&r->lock, f);
        arm(q->limit);
    }
    if (q->nofile) return finish(q, -EBADF);
    switch (e->op) {
    case TIMEOUT: {
        uint64_t f = spin_lock(&r->lock);
        q->count = e->off ? r->ndone + e->off : 0;
        spin_unlock(&r->lock, f);
        return arm(q);
    }
    case POLL_ADD: q->stamp[0] = q->stamp[1] = ~0u; return arm(q);
    case POLL_REMOVE: return finish(q, e->len ? -EINVAL : give_up(r, e->addr, 0, 0));
    case CANCEL: return finish(q, give_up(r, e->addr, e->fd, e->how & 7));
    case TIMEOUT_REMOVE: {
        uint64_t until = 0;
        long res = e->how & 2 ? time_of(e->off, e->how, &until) : 0; /* UPDATE */
        if (!res && !until) res = give_up(r, e->addr, 0, 0);
        else if (!res) {
            uint64_t f = spin_lock(&r->lock);
            Req *x = r->armed;
            while (x && x->e.user != e->addr) x = x->next;
            if (x) x->until = until;
            else res = -ENOENT;
            spin_unlock(&r->lock, f);
        }
        return finish(q, res);
    }
    case FILES_UPDATE: return finish(q, uring_files(r, e->addr, (uint32_t)e->off, e->len));
    }
    const int k = kind(q);
    if (k == WAITS && !(e->flags & ASYNC)) {
        if (!try(q)) arm(q);
    } else if (k == NOW || (k == DISK && alone && !(e->flags & ASYNC))) finish(q, run(q));
    else if (k == WAITS) arm(q);
    else hire(q);
}
static void worker(void *arg)
{
    Uring *r = arg;
    Proc *p = this_thread()->proc;
    uint64_t f = spin_lock(&r->lock);
    for (;;) {
        Req *q = r->todo;
        if (q) {
            if (!(r->todo = q->next)) r->todo_last = &r->todo;
            q->next = r->busy, r->busy = q;
            spin_unlock(&r->lock, f);
            const long res = run(q);
            f = spin_lock(&r->lock);
            unlist(&r->busy, q);
            spin_unlock(&r->lock, f);
            finish(q, res);
            f = spin_lock(&r->lock);
            continue;
        }
        if (r->closing || p->exiting) break;
        r->nidle++;
        const int why = wq_wait(&r->work, &r->lock, now_ns() + 5000000000, ATT_KILL);
        r->nidle--;
        if (why != WOKEN && !r->todo) break;
    }
    r->nworkers--;
    spin_unlock(&r->lock, f);
    letgo(r);
    thread_die(0);
}
static void looker(void *arg)
{
    Uring *r = arg;
    Proc *p = this_thread()->proc;
    for (;;) {
        const uint64_t gen = poll_begin(), now = now_ns();
        uint64_t first = 0;
        Req *go = nullptr;
        uint64_t f = spin_lock(&r->lock);
        if (r->closing || p->exiting) {
            spin_unlock(&r->lock, f);
            break;
        }
        for (Req **at = &r->armed, *q; (q = *at);) {
            const bool over = (q->until && now >= q->until) || (q->count && r->ndone >= q->count);
            if (!over && q->f) {
                uint32_t stamp[2], m = poll_bits(q->f, stamp) & q->want;
                const bool many = q->e.op == POLL_ADD && q->e.len & 1, news = m && (stamp[0] != q->stamp[0] || stamp[1] != q->stamp[1] || m & ~q->had);
                q->had = m;
                if (many && news) q->stamp[0] = stamp[0], q->stamp[1] = stamp[1], post(r, q->e.user, (int)m, 2 /* MORE */), r->bell ? eventfd_signal(r->bell) : (void)0;
                if (m && !many) {
                    *at = q->next, q->next = go, go = q;
                    continue;
                }
            } else if (over) {
                *at = q->next, q->next = go, go = q, q->had = 0;
                continue;
            }
            if (q->until && (!first || q->until < first)) first = q->until;
            at = &q->next;
        }
        spin_unlock(&r->lock, f);
        if (!go) {
            if (poll_sleep(gen, first) == INTERRUPTED) break;
            continue;
        }
        for (Req *q; (q = go);) {
            go = q->next;
            if (q->e.op == POLL_ADD) finish(q, (long)q->had);
            else if (q->e.op == TIMEOUT) finish(q, q->count && !(q->until && now >= q->until) ? 0 : q->e.how & 32 ? 0 : -ETIME);
            else if (q->e.op == LINK_TIMEOUT) { /* what it is about is given up */
                f = spin_lock(&r->lock);
                Req *v = q->victim;
                const bool waits = unlist(&r->armed, v);
                if (waits) v->limit = nullptr;
                else if (v) v->limit = v->limit == q ? nullptr : v->limit;
                spin_unlock(&r->lock, f);
                if (waits) finish(v, -ECANCELED);
                finish(q, waits ? -ETIME : -EALREADY);
            } else if (!try(q)) arm(q);
        }
    }
    letgo(r);
    thread_die(0);
}

/* ---- what the program calls ---- */

static long submit(Uring *r, uint32_t n) /* how many of the entries were taken */
{
    _Atomic uint32_t *head = word(r->rings, SQ_HEAD);
    const uint32_t tail = atomic_load(word(r->rings, SQ_TAIL));
    uint32_t at = atomic_load(head), taken = 0;
    n = MIN(n, tail - at);
    Req *first = nullptr, *last = nullptr;
    const bool alone = n == 1;
    for (; taken < n; taken++) {
        const uint32_t i = atomic_load(word(r->rings, r->array + 4ull * (at++ & (r->nsq - 1))));
        if (i >= r->nsq) {
            atomic_fetch_add(word(r->rings, SQ_DROPPED), 1), atomic_store(head, at);
            continue;
        }
        Req *q = kzalloc(sizeof *q);
        if (!q) break;
        memcpy(&q->e, (const void *)(uintptr_t)word(r->entries, 64ull * i), sizeof q->e), q->r = r;
        atomic_store(head, at);
        const long bad = prepare(q);
        const bool more = q->e.flags & (LINK | HARDLINK);
        if (!bad && q->e.op == LINK_TIMEOUT && last) last->limit = q, q->victim = last, last->e.flags |= more ? 0 : 0;
        else {
            if (last) last->after = q;
            else first = q;
            last = q;
            if (bad || q->e.op == LINK_TIMEOUT) { /* the whole chain is not to be: it says why, and the others that they are not done */
                q->e.op = NOP, q->e.flags &= (uint8_t)~(LINK | HARDLINK | SKIP_OK);
                uint64_t f = spin_lock(&r->lock);
                for (Req *x = first; x; x = x->after) {
                    post(r, x->e.user, x == q ? (int)(bad ? bad : -EINVAL) : -ECANCELED, 0);
                    if (x->limit) post(r, x->limit->e.user, -ECANCELED, 0);
                }
                spin_unlock(&r->lock, f);
                for (Req *x; (x = first); drop(x)) {
                    first = x->after;
                    if (x->limit) drop(x->limit);
                }
                last = nullptr, rung(r);
                if (!(r->setup & S_ALL)) {
                    taken++;
                    break;
                }
                continue;
            }
        }
        if (more && taken + 1 < n) continue;
        /* a chain, or one alone, is whole */
        Req *go = first;
        first = last = nullptr;
        uint64_t f = spin_lock(&r->lock);
        const bool wait = r->held || ((go->e.flags & DRAIN) && r->inflight);
        if (wait) *r->held_last = go, r->held_last = &go->next;
        else r->inflight++;
        spin_unlock(&r->lock, f);
        if (!wait) begin(go, alone);
    }
    return taken;
}
static long wait_for(Uring *r, uint32_t least, uint64_t until)
{
    long res = 0;
    least = MIN(least, r->ncq);
    uint64_t f = spin_lock(&r->lock);
    flush(r);
    while (ready(r) < least && !res) {
        const int why = wq_wait(&r->done, &r->lock, until, ATT_SIG | ATT_KILL);
        flush(r);
        if (why != WOKEN && ready(r) < least) res = why == TIMEDOUT ? -ETIME : -EINTR;
    }
    if (res == -ETIME && ready(r)) res = 0;
    spin_unlock(&r->lock, f);
    return res;
}
static const FileOps ops;
static long enter(Proc *p, uint64_t fd, uint32_t n, uint32_t least, uint32_t flags, uint64_t arg, uint64_t size)
{
    enum { GET = 1, EXT = 8 };
    struct {
        uint64_t mask;
        uint32_t masksize, pad;
        uint64_t ts;
    } x = {0};
    if (flags & ~0xfu) return -EINVAL;
    File *file = fd_get(p, fd);
    if (!file) return -EBADF;
    if (file->ops != &ops) return file_put(file), -EOPNOTSUPP;
    Uring *r = file->priv;
    long res = r->off ? -EBADFD : r->p != p ? -EOPNOTSUPP : 0, done = 0;
    uint64_t until = 0, t[2];
    if (!res && (flags & GET) && (flags & EXT)) {
        if (size != sizeof x) res = -EINVAL;
        else if (copy_in(&x, arg, sizeof x) || (x.ts && copy_in(t, x.ts, 16))) res = -EFAULT;
        else if (x.ts) until = poll_deadline(t[0] * 1000000000 + t[1]);
    } else if (flags & GET) x.mask = arg, x.masksize = (uint32_t)size;
    if (!res && n) done = submit(r, n);
    if (!res && (flags & GET)) {
        Thread *th = this_thread();
        if (!(res = sig_mask_swap(th, x.mask, x.masksize))) res = wait_for(r, least, until), sig_mask_back(th, res == -EINTR);
    }
    file_put(file);
    return done ? done : res;
}
static Node *shared(uint64_t bytes)
{
    Node *n = node_new(S_IFREG | 0600, nullptr);
    uint8_t *none = kzalloc(PAGE);
    for (uint64_t at = 0; n && at < bytes; at += PAGE)
        if (!none || node_put_in(n, none, PAGE, at) != PAGE) node_put(n), n = nullptr;
    kfree(none);
    return n;
}
static long set_up(Proc *p, uint32_t n, uint64_t uparams)
{
    struct {
        uint32_t nsq, ncq, flags, cpu, idle, features, wq, none[3];
        struct {
            uint32_t head, tail, mask, n, flags, dropped, array, none;
            uint64_t none2;
        } sq;
        struct {
            uint32_t head, tail, mask, n, lost, cqes, flags, none;
            uint64_t none2;
        } cq;
    } s;
    static_assert(sizeof s == 120);
    enum { SINGLE_MMAP = 1, NODROP = 2, CUR_POS = 8, CUR_PERSONALITY = 16, FAST_POLL = 32, POLL_32 = 64, EXT_ARG = 256, NATIVE = 512, SKIP = 2048 };
    if (copy_in(&s, uparams, sizeof s)) return -EFAULT;
    if (s.none[0] | s.none[1] | s.none[2]) return -EINVAL;
    if (s.flags & ~(uint32_t)S_KNOWN) return -EINVAL;
    if (!n || (n > 32768 && !(s.flags & S_CLAMP))) return -EINVAL;
    uint32_t nsq = 1, ncq = 1;
    while (nsq < MIN(n, 32768u)) nsq *= 2;
    const uint32_t want = s.flags & S_CQSIZE ? s.ncq : 2 * nsq;
    if (!want || (want > 65536 && !(s.flags & S_CLAMP)) || want < nsq) return -EINVAL;
    while (ncq < MIN(want, 65536u)) ncq *= 2;
    Uring *r = kzalloc(sizeof *r);
    if (!r) return -ENOMEM;
    r->refs = 1, r->p = p, r->nsq = nsq, r->ncq = ncq, r->setup = s.flags, r->off = s.flags & S_DISABLED, r->array = CQES + 16 * ncq;
    r->todo_last = &r->todo, r->held_last = &r->held, r->late_last = &r->late;
    r->rings = shared(r->array + 4ull * nsq), r->entries = shared(64ull * nsq);
    if (!r->rings || !r->entries) return letgo(r), -ENOMEM;
    atomic_store(word(r->rings, SQ_MASK), nsq - 1), atomic_store(word(r->rings, CQ_MASK), ncq - 1), atomic_store(word(r->rings, SQ_N), nsq), atomic_store(word(r->rings, CQ_N), ncq);
    if (s.flags & S_SQPOLL) atomic_store(word(r->rings, SQ_FLAGS), 1); /* NEED_WAKEUP, always */
    s.nsq = nsq, s.ncq = ncq, s.features = SINGLE_MMAP | NODROP | CUR_POS | CUR_PERSONALITY | FAST_POLL | POLL_32 | EXT_ARG | NATIVE | SKIP;
    memset(&s.sq, 0, sizeof s.sq), memset(&s.cq, 0, sizeof s.cq);
    s.sq.head = SQ_HEAD, s.sq.tail = SQ_TAIL, s.sq.mask = SQ_MASK, s.sq.n = SQ_N, s.sq.flags = SQ_FLAGS, s.sq.dropped = SQ_DROPPED, s.sq.array = r->array;
    s.cq.head = CQ_HEAD, s.cq.tail = CQ_TAIL, s.cq.mask = CQ_MASK, s.cq.n = CQ_N, s.cq.lost = CQ_LOST, s.cq.cqes = CQES, s.cq.flags = CQ_FLAGS;
    if (copy_out(uparams, &s, sizeof s)) return letgo(r), -EFAULT;
    return fd_make(p, &ops, r, O_CLOEXEC_);
}
static void close(File *f) /* nobody submits, or waits, any more */
{
    Uring *r = f->priv;
    uint64_t fl = spin_lock(&r->lock);
    r->closing = true;
    Req *q[3] = {r->armed, r->todo, r->held};
    r->armed = r->todo = r->held = nullptr, r->todo_last = &r->todo, r->held_last = &r->held;
    File **files = r->files, *bell = r->bell;
    const uint32_t n = r->nfiles;
    r->files = nullptr, r->nfiles = 0, r->bell = nullptr;
    wq_wake(&r->work, ALL), wq_wake(&r->done, ALL);
    spin_unlock(&r->lock, fl);
    poll_notify();
    for (int k = 0; k < 3; k++)
        for (Req *x; (x = q[k]);) {
            q[k] = x->next;
            for (Req *y; (y = x); drop(y)) {
                x = y->after;
                if (y->limit && k != 0) drop(y->limit); /* (armed ones are in the list themselves) */
            }
        }
    for (uint32_t i = 0; i < n; i++)
        if (files[i]) file_put(files[i]);
    kfree(files);
    if (bell) file_put(bell);
    letgo(r);
}
static uint32_t poll(File *f, uint32_t *stamp)
{
    Uring *r = f->priv;
    uint64_t fl = spin_lock(&r->lock);
    const uint32_t m = (ready(r) || r->late ? POLLIN : 0) | POLLOUT;
    stamp[0] = atomic_load(word(r->rings, CQ_TAIL)), stamp[1] = 0;
    spin_unlock(&r->lock, fl);
    return m;
}
static const FileOps ops = {.name = "[io_uring]", .poll = poll, .close = close};
bool uring_is(const File *f) { return f->ops == &ops; }
File *uring_memory(File *f, uint64_t *off, uint64_t len) /* what is mapped of it */
{
    const Uring *r = f->priv;
    const bool entries = *off == 0x10000000;
    if (!entries && *off && *off != 0x8000000) return nullptr;
    Node *n = entries ? r->entries : r->rings;
    *off = 0;
    return UP(len, PAGE) <= UP(n->size, PAGE) ? mem_file(n, true) : nullptr;
}
long uring_files(Uring *r, uint64_t ufds, uint32_t at, uint32_t n) /* others in these places; how many */
{
    uint32_t done = 0;
    if (!r->files) return -ENXIO;
    if (at >= r->nfiles || n > r->nfiles - at) return -EINVAL;
    for (; done < n; done++) {
        int fd;
        if (copy_in(&fd, ufds + 4ull * done, 4)) return done ? done : -EFAULT;
        if (fd == -2) continue; /* SKIP */
        File *new = fd == -1 ? nullptr : fd_get(r->p, (uint32_t)fd);
        if (fd != -1 && !new) return done ? done : -EBADF;
        uint64_t f = spin_lock(&r->lock);
        File *was = r->files[at + done];
        r->files[at + done] = new;
        spin_unlock(&r->lock, f);
        if (was) file_put(was);
    }
    return done;
}
static long told(Proc *p, uint64_t fd, uint32_t what, uint64_t arg, uint32_t n) /* io_uring_register */
{
    enum { BUFFERS, NO_BUFFERS, FILES, NO_FILES, BELL, NO_BELL, UPDATE, BELL_ASYNC, PROBE, PERSONALITY, NO_PERSONALITY, RESTRICT, ENABLE, WORKERS = 19 };
    File *file = fd_get(p, fd);
    if (!file) return -EBADF;
    if (file->ops != &ops) return file_put(file), -EOPNOTSUPP;
    Uring *r = file->priv;
    long res = 0;
    switch (what) {
    case BUFFERS: res = !n || n > 16384 ? -EINVAL : ureach(arg, 16ull * n) ? 0 : -EFAULT; break; /* (they are looked up each time: nothing is kept) */
    case NO_BUFFERS: break;
    case FILES: {
        if (r->files || !n || n > 32768) {
            res = r->files ? -EBUSY : -EINVAL;
            break;
        }
        File **v = kzalloc(n * sizeof *v);
        if (!v) {
            res = -ENOMEM;
            break;
        }
        uint64_t f = spin_lock(&r->lock);
        r->files = v, r->nfiles = n;
        spin_unlock(&r->lock, f);
        res = uring_files(r, arg, 0, n);
        res = res == n ? 0 : res < 0 ? res : -EBADF;
        if (!res) break;
        [[fallthrough]];
    }
    case NO_FILES: {
        uint64_t f = spin_lock(&r->lock);
        File **v = r->files;
        const uint32_t k = r->nfiles;
        r->files = nullptr, r->nfiles = 0;
        spin_unlock(&r->lock, f);
        for (uint32_t i = 0; i < k; i++)
            if (v[i]) file_put(v[i]);
        kfree(v);
        if (!v) res = -ENXIO;
        break;
    }
    case BELL: case BELL_ASYNC: {
        int e;
        if (n != 1) res = -EINVAL;
        else if (copy_in(&e, arg, 4)) res = -EFAULT;
        else if (r->bell) res = -EBUSY;
        else if (!(r->bell = eventfd_get(p, (uint32_t)e))) res = -EBADF;
        break;
    }
    case NO_BELL:
        if (r->bell) file_put(r->bell), r->bell = nullptr;
        else res = -ENXIO;
        break;
    case UPDATE: {
        struct {
            uint32_t at, none;
            uint64_t fds;
        } u;
        res = copy_in(&u, arg, sizeof u) ? -EFAULT : u.none ? -EINVAL : uring_files(r, u.fds, u.at, n);
        break;
    }
    case PROBE: {
        uint8_t v[16 + 8 * NOPS] = {NOPS - 1, (uint8_t)MIN(n, (uint32_t)NOPS)};
        for (int i = 0; i < NOPS; i++) v[16 + 8 * i] = (uint8_t)i, v[16 + 8 * i + 2] = i != SPLICE && i != PROVIDE && i != REMOVE && i != TEE;
        res = n > 256 ? -EINVAL : copy_out(arg, v, 16 + 8 * MIN(n, (uint32_t)NOPS)) ? -EFAULT : 0;
        break;
    }
    case ENABLE: res = r->off ? (r->off = false, 0) : -EBADFD; break;
    case WORKERS: res = n != 2 ? -EINVAL : copy_out(arg, (uint32_t[2]){MOST_WORKERS, MOST_WORKERS}, 8) ? -EFAULT : 0; break;
    default: res = -EINVAL;
    }
    file_put(file);
    return res;
}
long uring_syscall(Proc *p, uint64_t nr, const uint64_t a[6])
{
    return nr == 425 ? set_up(p, (uint32_t)a[0], a[1]) : nr == 426 ? enter(p, a[0], (uint32_t)a[1], (uint32_t)a[2], (uint32_t)a[3], a[4], a[5]) : told(p, a[0], (uint32_t)a[1], a[2], (uint32_t)a[3]);
}
