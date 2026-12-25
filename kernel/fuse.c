/* File systems whose server is a program (FUSE): sshfs, NTFS and exFAT drivers, AppImages. It opens /dev/fuse, mounts with that file's number, and from then on
   reads from it what is asked of the file system, and writes the answers there.
   The names, whose attributes hold for as long as the server says, are in the tree as any other's. Nobody may wait for a program while he has the tree: a walk
   that comes to a name which has to be asked for says so (WANTED), lets go of the tree, asks (fuse_ask), and begins again. What is asked for since the walk began
   is taken as it is, however short it holds.
   Contents are read from the server and written to it directly. Only what is mapped or run is in memory, as a file's in a tmpfs, all of it, from then on (fuse_fill). */
#include "fs.h"

enum { LOOKUP = 1, FORGET, GETATTR, SETATTR, READLINK, SYMLINK, MKNOD = 8, MKDIR, UNLINK, RMDIR, RENAME, LINK, OPEN, READ, WRITE, STATFS, RELEASE, FSYNC = 20, SETXATTR, GETXATTR, LISTXATTR, REMOVEXATTR, FLUSH, INIT, OPENDIR,
       READDIR, RELEASEDIR, FSYNCDIR, ACCESS = 34, CREATE, INTERRUPT, DESTROY = 38, FALLOCATE = 43, RENAME2 = 45, LSEEK };
enum { PIECE = 60 * KiB /* no more of a file at once: with what goes before it, it has to fit what splice moves in one go */, SOME = 8192 /* nodes, from which on those that nobody uses are let go */, DIRECT = 1, NOSEEK = 4 };
#define NOT_ITS (~(0x40u | 0x80 | 0x100 | 0x200 | 0x8000 | 0x10000 | 0x20000 | 0x80000)) /* of open's flags: CREAT, EXCL, NOCTTY, TRUNC and so on are seen to here */
enum { S_MODE = 1, S_UID = 2, S_GID = 4, S_SIZE = 8, S_ATIME = 16, S_MTIME = 32, S_FH = 64, S_ATIME_NOW = 128, S_MTIME_NOW = 256 };

typedef struct {
    uint32_t len, op;
    uint64_t unique, node;
    uint32_t uid, gid, pid, more;
} InHead;
typedef struct {
    uint32_t len;
    int32_t err;
    uint64_t unique;
} OutHead;
typedef struct {
    uint64_t ino, size, blocks, atime, mtime, ctime;
    uint32_t atimensec, mtimensec, ctimensec, mode, nlink, uid, gid, rdev, blksize, flags;
} Attrs;
typedef struct {
    uint64_t valid;
    uint32_t nsec, pad;
    Attrs a;
} AttrOut;
typedef struct {
    uint64_t node, gen, valid, attr_valid;
    uint32_t nsec, attr_nsec;
    Attrs a;
} Entry;
typedef struct {
    uint64_t fh;
    uint32_t flags, pad;
} OpenOut;
typedef struct {
    uint32_t valid, pad;
    uint64_t fh, size, owner, atime, mtime, ctime;
    uint32_t atimensec, mtimensec, ctimensec, mode, unused, uid, gid, unused2;
} SetIn;
typedef struct {
    uint64_t fh, off;
    uint32_t size, how;
    uint64_t owner;
    uint32_t flags, pad;
} RwIn;
static_assert(sizeof(InHead) == 40 && sizeof(OutHead) == 16 && sizeof(Attrs) == 88 && sizeof(AttrOut) == 104 && sizeof(Entry) == 128 && sizeof(SetIn) == 88 && sizeof(RwIn) == 40);

typedef struct Req {
    struct Req *next;
    InHead *in; /* with what follows it; to be freed */
    void *out;  /* where the answer goes */
    uint32_t cap, got;
    long err;
    enum { QUEUED, SENT, ANSWERED, DONE } state;
    bool left; /* nobody waits for it: who is done with it frees it */
    WaitQ wait;
} Req;
typedef struct Conn {
    atomic_int refs; /* its nodes, its Super, files that are /dev/fuse */
    Spin lock;       /* the rest of this */
    Req *first, **last, *sent;
    uint64_t unique;
    int devs;
    bool ready, dead; /* it has answered INIT; nobody answers any more */
    WaitQ start;
    uint32_t came;
    uint32_t minor, most /* bytes it takes in one write */, max_read;
    bool checks /* the kernel may say who may do what, by the attributes */, others /* than who mounted it may use it */, disk /* "fuseblk" */, unmasked /* it wants to see modes as they were asked for */;
    atomic_uint cannot[2]; /* by operation: it has said that it does not know that */
    uint32_t uid, gid;
    UserNs *user;
    char type[32];
    Node *root;
    struct Fuse *nodes[256];
    atomic_uint n, swept;
} Conn;
struct Fuse { /* what a node of such a file system has besides */
    Conn *c;
    struct Fuse *next; /* in c->nodes */
    Node *n;
    uint64_t id, gen, lookups;
    uint64_t name_until, attr_until, asked; /* (tree, mostly) that is its name; those are its attributes; when it was last said */
    uint64_t ino, blocks;
    uint32_t nlink, blksize;
    atomic_uint wrote; /* times we have changed its contents */
    bool filled;       /* n->pages has all of them, as they were at that time, that long */
    uint64_t mtime, size;
};
typedef struct {
    uint64_t fh;
    uint32_t flags;
    bool dir;
    Mutex lock; /* the rest */
    uint8_t *ahead; /* what has been read of it before it was asked for; a directory: all of it */
    uint64_t at, len, next;
    uint32_t wrote;
} Opened;

/* ---- questions ---- */

static void conn_put(Conn *c)
{
    if (atomic_fetch_sub(&c->refs, 1) == 1) ns_put(&c->user->ns), kfree(c);
}
static void req_free(Req *q) { kfree(q->in), kfree(q); }
static void done(Req *q, long err) /* (c->lock) */
{
    q->err = err, q->state = DONE;
    if (!q->left) return wq_wake(&q->wait, ALL);
    if (q->out) kfree(q->out);
    req_free(q);
}
static void end(Conn *c) /* nobody answers any more */
{
    uint64_t f = spin_lock(&c->lock);
    c->dead = true;
    for (int i = 0; i < 2; i++)
        for (Req *q = i ? c->sent : c->first, *next; q; q = next) next = q->next, done(q, -ECONNABORTED);
    c->first = c->sent = nullptr, c->last = &c->first, c->came++;
    wq_wake(&c->start, ALL);
    spin_unlock(&c->lock, f);
    poll_notify();
}
typedef struct {
    const void *p;
    size_t n;
} Part;
static Req *req_new(Conn *c, uint32_t op, uint64_t node, const Part *in, int n, uint8_t **rest /* where the last part goes, if its p is null */)
{
    size_t len = sizeof(InHead);
    for (int i = 0; i < n; i++) len += in[i].n;
    Req *q = kzalloc(sizeof *q);
    uint8_t *b = q ? kmalloc(len) : nullptr, *to = b + sizeof(InHead);
    if (!b) return kfree(q), nullptr;
    const Thread *t = this_thread();
    const uint32_t uid = t && t->proc ? id_out(c->user, 0, t->proc->cred.fsuid) : 0, gid = t && t->proc ? id_out(c->user, 1, t->proc->cred.fsgid) : 0;
    q->in = (InHead *)b, *q->in = (InHead){.len = (uint32_t)len, .op = op, .node = node, .uid = uid == ~0u ? 65534 : uid, .gid = gid == ~0u ? 65534 : gid, .pid = t && t->proc ? (uint32_t)t->proc->pid : 0};
    for (int i = 0; i < n; to += in[i++].n)
        if (in[i].p) memcpy(to, in[i].p, in[i].n);
        else if (rest) *rest = to;
    return q;
}
static void queue(Conn *c, Req *q) /* (c->lock) */
{
    if (q->in->op != INTERRUPT) c->unique += 2, q->in->unique = c->unique;
    q->next = nullptr, *c->last = q, c->last = &q->next, c->came++;
}
static bool cannot(Conn *c, uint32_t op) { return atomic_load(&c->cannot[op / 32]) >> op % 32 & 1; }
/* q is asked, and freed. How many bytes the answer has, which are in `out`; or the error. least: with fewer it is none. */
static long ask(Conn *c, Req *q, void *out, uint32_t cap, uint32_t least)
{
    if (!q) return -ENOMEM;
    const uint32_t op = q->in->op;
    uint8_t *mine = cap ? kmalloc(cap) : nullptr; /* (who asks can go before the answer comes) */
    if (cap && !mine) return req_free(q), -ENOMEM;
    bool cut = false;
    long r = 0;
    q->out = mine, q->cap = cap;
    uint64_t f = spin_lock(&c->lock);
    while (!c->ready && !c->dead && !r)
        if (wq_wait(&c->start, &c->lock, 0, ATT_SIG | ATT_KILL) == INTERRUPTED) r = -ERESTART;
    if (c->dead) r = -ENOTCONN;
    if (r) {
        spin_unlock(&c->lock, f);
        return kfree(mine), req_free(q), r;
    }
    queue(c, q);
    spin_unlock(&c->lock, f);
    poll_notify();
    f = spin_lock(&c->lock);
    while (q->state != DONE) {
        if (wq_wait(&q->wait, &c->lock, 0, q->state == ANSWERED ? 0 : cut ? ATT_KILL : ATT_SIG | ATT_KILL) != INTERRUPTED || q->state >= ANSWERED) continue;
        if (q->state == QUEUED) { /* nobody has seen it */
            Req **at = &c->first;
            while (*at != q) at = &(*at)->next;
            if (!(*at = q->next)) c->last = at;
            spin_unlock(&c->lock, f);
            return kfree(mine), req_free(q), -ERESTART;
        }
        if (atomic_load(&this_thread()->attention) & ATT_KILL) {
            q->left = true;
            spin_unlock(&c->lock, f);
            return -EINTR;
        }
        cut = true; /* the server may end it sooner now; it answers in any case */
        const uint64_t which = q->in->unique;
        spin_unlock(&c->lock, f);
        Req *i = req_new(c, INTERRUPT, 0, &(Part){&which, 8}, 1, nullptr);
        f = spin_lock(&c->lock);
        if (i) i->left = true, i->in->unique = which | 1, c->dead || q->state != SENT ? req_free(i) : queue(c, i);
        spin_unlock(&c->lock, f);
        poll_notify();
        f = spin_lock(&c->lock);
    }
    spin_unlock(&c->lock, f);
    r = q->err ? q->err : q->got < least ? -EIO : (long)q->got;
    if (r == -ENOSYS) atomic_fetch_or(&c->cannot[op / 32], 1u << op % 32);
    if (r >= 0) memcpy(out, mine, q->got);
    return kfree(mine), req_free(q), r;
}
static long ask1(Conn *c, uint32_t op, uint64_t node, const void *in, size_t n, void *out, uint32_t cap, uint32_t least) { return ask(c, req_new(c, op, node, &(Part){in, n}, 1, nullptr), out, cap, least); }
static void say_only(Conn *c, uint32_t op, uint64_t node, const void *in, size_t n) /* nobody waits for an answer */
{
    Req *q = req_new(c, op, node, &(Part){in, n}, 1, nullptr);
    if (!q) return;
    q->left = true;
    uint64_t f = spin_lock(&c->lock);
    const bool no = c->dead;
    if (!no) queue(c, q);
    spin_unlock(&c->lock, f);
    no ? req_free(q) : poll_notify();
}

/* ---- /dev/fuse ---- */

static long dev_get(File *f, Where *w, uint64_t n) /* the next question */
{
    Conn *c = f->priv;
    if (!c) return -EPERM;
    for (;;) {
        uint64_t fl = spin_lock(&c->lock);
        const uint64_t gen = poll_begin();
        Req *q = c->dead ? nullptr : c->first;
        const bool dead = c->dead;
        if (q && !(c->first = q->next)) c->last = &c->first;
        const bool lone = q && (q->in->op == FORGET || q->in->op == INTERRUPT), fits = q && q->in->len <= n; /* nobody answers those */
        InHead *in = nullptr;
        if (q && !fits) done(q, -EIO), q = nullptr;
        else if (q && !lone) {
            in = q->in, q->in = kmalloc(sizeof *in);
            if (q->in) *q->in = *in, q->state = SENT, q->next = c->sent, c->sent = q;
            else q->in = in, in = nullptr, done(q, -ENOMEM), q = nullptr;
        } else if (q) in = q->in, q->in = nullptr;
        spin_unlock(&c->lock, fl);
        if (dead) return -ENODEV;
        if (in) {
            const long len = in->len, bad = where_move(w, (uint8_t *)in, in->len, true);
            const uint64_t un = in->unique;
            if (lone) kfree(q);
            kfree(in);
            if (!bad) return len;
            fl = spin_lock(&c->lock);
            for (Req **at = lone ? nullptr : &c->sent; at && *at; at = &(*at)->next)
                if ((*at)->in->unique == un) {
                    q = *at, *at = q->next, done(q, -EIO);
                    break;
                }
            spin_unlock(&c->lock, fl);
            return -EFAULT;
        }
        if (c->first) continue;
        if (f->flags & 04000 /* O_NONBLOCK */) return -EAGAIN;
        if (poll_sleep(gen, 0) == INTERRUPTED) return -ERESTART;
    }
}
static struct Fuse *by_id(Conn *c, uint64_t id) /* with a reference to its node; or null */
{
    uint64_t f = spin_lock(&c->lock);
    struct Fuse *x = c->nodes[id % 256];
    for (; x; x = x->next) {
        int r = x->id == id ? atomic_load(&x->n->refs) : 0;
        while (r && !atomic_compare_exchange_weak(&x->n->refs, &r, r + 1)) {}
        if (r) break;
    }
    spin_unlock(&c->lock, f);
    return x;
}
static long told(Conn *c, int what, Where *w, uint64_t n) /* the server says by itself that something is another now */
{
    enum { POLL = 1, INVAL_INODE, INVAL_ENTRY, STORE, RETRIEVE, DELETE };
    struct { uint64_t parent, child; uint32_t len, flags; } v = {0};
    char name[NAME_MAX + 1];
    const size_t head = what == INVAL_ENTRY ? 16 : 24;
    if (what != INVAL_INODE && what != INVAL_ENTRY && what != DELETE) return what == POLL ? 0 : -EINVAL;
    if (n < head || where_move(w, (uint8_t *)&v, head, false)) return -EINVAL;
    if (what == INVAL_ENTRY) v.len = (uint32_t)v.child;
    if (what != INVAL_INODE && (v.len > NAME_MAX || n < head + v.len + 1 || where_move(w, (uint8_t *)name, v.len, false))) return -EINVAL;
    struct Fuse *x = by_id(c, v.parent);
    if (!x) return -ENOENT;
    if (what == INVAL_INODE) x->attr_until = 0, x->filled = false, atomic_fetch_add(&x->wrote, 1);
    else {
        mutex_lock(&tree);
        Ent *e = ent_find(x->n, name, v.len);
        if (e && e->node->fuse) e->node->fuse->name_until = 0;
        mutex_unlock(&tree);
    }
    return node_put(x->n), 0;
}
static long begun(Conn *c, const uint8_t *b, uint32_t n) /* (c->lock) INIT's answer: -1, that is no server for us */
{
    uint32_t v[6] = {0}; /* major, minor, what it wants to read ahead, flags, how many at once, bytes in a write */
    if (n < 8) return -1;
    memcpy(v, b, MIN(n, sizeof v));
    if (v[0] != 7 || v[1] < 12) return -1;
    c->minor = v[1], c->most = MIN(MAX(v[3] & 32 /* BIG_WRITES */ || v[1] >= 31 ? v[5] : PAGE, PAGE), PIECE), c->unmasked = v[3] & 64, c->ready = true, wq_wake(&c->start, ALL);
    return 0;
}
static long dev_put(File *f, Where *w, uint64_t n) /* an answer */
{
    Conn *c = f->priv;
    OutHead h;
    if (!c) return -EPERM;
    if (n < sizeof h) return -EINVAL;
    if (where_move(w, (uint8_t *)&h, sizeof h, false)) return -EFAULT;
    if (h.len > n && this_thread()->kbuf) h.len = (uint32_t)n; /* (libfuse puts the head into a pipe, by vmsplice, before it knows how much there will be to read, and corrects it then in its own memory, which Linux has not copied yet) */
    if (h.len != n) return -EINVAL;
    if (!h.unique) {
        const long r = told(c, h.err, w, n - sizeof h);
        return r ? r : (long)n;
    }
    if (h.err > 0 || h.err <= -512 || (h.err && n != sizeof h)) return -EINVAL;
    uint64_t fl = spin_lock(&c->lock);
    Req **at = &c->sent, *q;
    while (*at && (*at)->in->unique != h.unique) at = &(*at)->next;
    if (c->dead || !(q = *at)) {
        const bool dead = c->dead;
        spin_unlock(&c->lock, fl);
        return dead ? -ENODEV : h.unique & 1 ? (long)n : -ENOENT; /* (an interruption's: it could do nothing) */
    }
    *at = q->next, q->state = ANSWERED;
    spin_unlock(&c->lock, fl);
    const uint64_t some = n - sizeof h;
    const bool big = some > q->cap;
    const long bad = !big && some ? where_move(w, q->out, some, false) : 0;
    fl = spin_lock(&c->lock);
    q->got = big ? 0 : (uint32_t)some;
    bool end_it = false;
    if (q->in->op == INIT) end_it = h.err || big || bad || begun(c, q->out, q->got);
    done(q, big || bad ? -EIO : h.err);
    spin_unlock(&c->lock, fl);
    if (end_it) end(c);
    return bad ? -EFAULT : big ? -EINVAL : (long)n;
}
static long dev_many(File *f, void *where, uint64_t n, bool write) { return write ? dev_put(f, where, n) : dev_get(f, where, n); }
static long dev_read(File *f, uint64_t buf, uint64_t n, uint64_t) { return dev_get(f, &(Where){.at = buf, .left = n}, n); }
static long dev_write(File *f, uint64_t buf, uint64_t n, uint64_t) { return dev_put(f, &(Where){.at = buf, .left = n}, n); }
static uint32_t dev_poll(File *f, uint32_t *stamp)
{
    Conn *c = f->priv;
    if (!c) return POLLERR;
    uint64_t fl = spin_lock(&c->lock);
    const uint32_t m = c->dead ? POLLERR : POLLOUT | (c->first ? POLLIN : 0);
    stamp[0] = c->came, stamp[1] = 0;
    spin_unlock(&c->lock, fl);
    return m;
}
static void dev_close(File *f)
{
    Conn *c = f->priv;
    if (!c) return;
    uint64_t fl = spin_lock(&c->lock);
    const bool last = !--c->devs;
    spin_unlock(&c->lock, fl);
    if (last) end(c);
    conn_put(c);
}
static Spin joining;
static bool join(File *f, Conn *c) /* f is one of its files now; false: it is one already */
{
    uint64_t fl = spin_lock(&joining);
    const bool free = !f->priv;
    if (free) atomic_fetch_add(&c->refs, 1), f->priv = c;
    spin_unlock(&joining, fl);
    if (!free) return false;
    fl = spin_lock(&c->lock), c->devs++;
    spin_unlock(&c->lock, fl);
    return true;
}
static long dev_ioctl(File *f, uint64_t cmd, uint64_t arg)
{
    int fd;
    if ((uint32_t)cmd != 0x8004e500) return -ENOTTY; /* FUSE_DEV_IOC_CLONE: this file reads the same one's questions as that */
    if (copy_in(&fd, arg, 4)) return -EFAULT;
    File *of = fd_get(this_thread()->proc, (uint64_t)fd);
    long r = !of || of->ops != &fuse_ops || !of->priv ? -EINVAL : join(f, of->priv) ? 0 : -EINVAL;
    if (of) file_put(of);
    return r;
}
const FileOps fuse_ops = {.read = dev_read, .write = dev_write, .many = dev_many, .poll = dev_poll, .close = dev_close, .ioctl = dev_ioctl};

/* ---- names and attributes ---- */

static uint64_t until(uint64_t s, uint32_t ns) { return s >= 1u << 30 ? ~0ull : now_ns() + s * 1000000000 + ns; }
static uint64_t in_ns(uint64_t s, uint32_t ns) { return s * 1000000000 + ns; }
static void attrs(Node *n, const Attrs *a, uint64_t to)
{
    struct Fuse *x = n->fuse;
    const uint32_t uid = id_in(x->c->user, 0, a->uid), gid = id_in(x->c->user, 1, a->gid);
    n->mode = (n->mode & S_IFMT) | (a->mode & 07777), n->uid = uid == ~0u ? 65534 : uid, n->gid = gid == ~0u ? 65534 : gid;
    if (TYPE(n) != S_IFLNK) n->size = MIN(a->size, FILE_MAX); /* (a link's is as long as what it says) */
    n->atime = in_ns(a->atime, a->atimensec), n->mtime = in_ns(a->mtime, a->mtimensec), n->ctime = in_ns(a->ctime, a->ctimensec);
    n->rdev = a->rdev;
    x->ino = a->ino, x->blocks = a->blocks, x->nlink = a->nlink, x->blksize = a->blksize, x->attr_until = to, x->asked = now_ns();
}
static Node *node_make(Conn *c, uint64_t id, uint64_t gen, uint32_t mode)
{
    Node *n = node_new(mode, nullptr);
    struct Fuse *x = n ? kzalloc(sizeof *x) : nullptr;
    if (!x) return n ? node_put(n) : (void)0, nullptr;
    *x = (struct Fuse){.c = c, .n = n, .id = id, .gen = gen, .nlink = 1, .ino = id};
    atomic_fetch_add(&c->refs, 1), atomic_fetch_add(&c->n, 1);
    n->fuse = x, n->listed = true /* so that node_may asks us */;
    uint64_t f = spin_lock(&c->lock);
    x->next = c->nodes[id % 256], c->nodes[id % 256] = x;
    spin_unlock(&c->lock, f);
    return n;
}
void fuse_node_gone(Node *n) /* its last reference went */
{
    struct Fuse *x = n->fuse;
    Conn *c = x->c;
    uint64_t f = spin_lock(&c->lock);
    struct Fuse **at = &c->nodes[x->id % 256];
    while (*at != x) at = &(*at)->next;
    *at = x->next;
    spin_unlock(&c->lock, f);
    if (x->lookups) say_only(c, FORGET, x->id, &x->lookups, 8);
    atomic_fetch_sub(&c->n, 1);
    conn_put(c), kfree(x);
}
static bool taken(const Node *n) /* (tree) something is mounted there, or below */
{
    if (n->mounted) return true;
    for (const Ent *e = n->ents; e; e = e->next)
        if (taken(e->node)) return true;
    return false;
}
static bool drop(Node *dir, Ent *e) /* (tree) that name is no longer there. False: it has to be */
{
    const uint64_t was = dir->mtime;
    if (taken(e->node)) return false;
    if (TYPE(e->node) == S_IFDIR) tree_clear(e->node);
    ent_remove(dir, e), dir->mtime = was;
    return true;
}
static void prune(Node *dir, int deep) /* (tree) of what is only known in case somebody asks for it again */
{
    const uint64_t was = dir->mtime;
    for (Ent *e = dir->ents, *next; e; e = next) {
        Node *n = e->node;
        next = e->next;
        if (n->ents && deep < 32) prune(n, deep + 1);
        if (!n->ents && !n->mounted && !n->heard && atomic_load(&n->refs) == 1) ent_remove(dir, e);
    }
    dir->mtime = was;
}
static void sweep(Conn *c) /* (tree) */
{
    if (!c->root || atomic_load(&c->n) < MAX(SOME, 2 * atomic_load(&c->swept))) return;
    prune(c->root, 0), atomic_store(&c->swept, atomic_load(&c->n));
}
/* What the server says of a name in dir: it is in the tree from now on. *got: with a reference */
static long found(Node *dir, const char *name, const Entry *e, char *link /* a link's target; taken */, Node **got)
{
    Conn *c = dir->fuse->c;
    const uint32_t type = e->a.mode & S_IFMT;
    if (!e->node || e->node == 1 || (type != S_IFREG && type != S_IFDIR && type != S_IFLNK && type != S_IFCHR && type != S_IFBLK && type != S_IFIFO && type != S_IFSOCK)) return kfree(link), e->node ? -EIO : -ENOENT;
    long r = 0;
    const size_t len = strlen(name);
    mutex_lock(&tree);
    const uint64_t was = dir->mtime;
    Ent *at = ent_find(dir, name, len), *new = nullptr;
    Node *n = at && at->node->fuse->id == e->node && at->node->fuse->gen == e->gen && TYPE(at->node) == type ? node_ref(at->node) : nullptr;
    if (!n) {
        struct Fuse *x = by_id(c, e->node);
        if (x && (x->gen != e->gen || TYPE(x->n) != type)) node_put(x->n), x = nullptr; /* the number is another file's now */
        n = x ? x->n : node_make(c, e->node, e->gen, e->a.mode);
        if (!n || !(new = ent_new(name, len))) r = -ENOMEM;
        else if (at && !drop(dir, at)) r = -EBUSY;
        else if (TYPE(n) == S_IFDIR && n->parent) { /* it was somewhere else, before somebody else moved it */
            Ent *o = n->parent->ents;
            while (o && o->node != n) o = o->next;
            for (const Node *up = dir; up; up = up->parent)
                if (up == n) r = -EIO;
            if (!r && o) ent_remove(n->parent, o);
        }
        if (!r) ent_attach(dir, new, n), new = nullptr;
    }
    if (n) {
        n->fuse->lookups++;
        if (!r) attrs(n, &e->a, until(e->attr_valid, e->attr_nsec)), n->fuse->name_until = until(e->valid, e->nsec);
        if (!r && link) kfree(n->link), n->link = link, n->size = strlen(link), link = nullptr;
    }
    dir->mtime = was;
    if (!r) sweep(c);
    mutex_unlock(&tree);
    kfree(new), kfree(link);
    if (r || !got) {
        if (n) node_put(n);
    } else *got = n;
    return r;
}
static long read_link(Conn *c, uint64_t id, char **to)
{
    char *t = kmalloc(PATH_MAX);
    if (!t) return -ENOMEM;
    long r = ask(c, req_new(c, READLINK, id, nullptr, 0, nullptr), t, PATH_MAX - 1, 1);
    if (r < 0) return kfree(t), r;
    t[r] = 0;
    return *to = t, 0;
}
static long lookup(Node *dir, const char *name)
{
    Entry e = {0};
    char *link = nullptr;
    Conn *c = dir->fuse->c;
    long r = ask1(c, LOOKUP, dir->fuse->id, name, strlen(name) + 1, &e, sizeof e, sizeof e);
    if (r >= 0 && e.node && (e.a.mode & S_IFMT) == S_IFLNK) {
        r = read_link(c, e.node, &link);
        if (r < 0) say_only(c, FORGET, e.node, &(uint64_t){1}, 8);
    }
    if (r >= 0) r = found(dir, name, &e, link, nullptr);
    if (r == -ENOENT) { /* it is not there, or not any more */
        mutex_lock(&tree);
        Ent *at = ent_find(dir, name, strlen(name));
        if (at) drop(dir, at);
        mutex_unlock(&tree);
    }
    return r;
}
static bool allowed(const Conn *c)
{
    const Proc *p = this_thread()->proc;
    if (!p) return true;
    const Cred *k = &p->cred;
    if (c->others) return user_below(k->user, c->user);
    return k->uid == c->uid && k->euid == c->uid && k->suid == c->uid && k->gid == c->gid && k->egid == c->gid && k->sgid == c->gid;
}
long fuse_attrs(Node *n) /* that they are what the server says */
{
    struct Fuse *x = n->fuse;
    if (!allowed(x->c)) return -EACCES;
    if (x->attr_until > now_ns()) return 0;
    AttrOut a = {0};
    struct { uint32_t flags, pad; uint64_t fh; } in = {0};
    long r = ask1(x->c, GETATTR, x->id, &in, sizeof in, &a, sizeof a, sizeof a);
    if (r < 0) return r;
    if ((a.a.mode & S_IFMT) != TYPE(n)) return -EIO;
    attrs(n, &a.a, until(a.valid, a.nsec));
    return 0;
}
/* (tree) A walk is in dir and goes on to that name: 0, what the tree has is so; or WANTED, and it is noted what is */
long fuse_fresh(Node *dir, const char *name, size_t len)
{
    Thread *t = this_thread();
    struct Fuse *x = dir->fuse;
    const uint64_t now = now_ns();
    if (!allowed(x->c)) return -EACCES;
    const bool stale = len ? false : x->attr_until <= now && x->asked < t->fuse_since;
    if (len) {
        const Ent *e = ent_find(dir, name, len);
        if (e && (e->node->mounted || e->node->fuse->name_until > now || e->node->fuse->asked >= t->fuse_since)) return 0;
    } else if (!stale || !x->c->checks) return 0;
    char *copy = kmalloc(len + 1);
    if (!copy) return -ENOMEM;
    memcpy(copy, name, len), copy[len] = 0;
    kfree(t->fuse_name), t->fuse_name = copy, t->fuse_dir = node_ref(dir);
    return -WANTED;
}
long fuse_ask(void) /* (not the tree) for that: the walk can begin again; or what is wrong */
{
    Thread *t = this_thread();
    Node *dir = t->fuse_dir;
    char *name = t->fuse_name;
    t->fuse_dir = nullptr, t->fuse_name = nullptr;
    const long r = *name ? lookup(dir, name) : fuse_attrs(dir);
    kfree(name), node_put(dir);
    return r;
}
long fuse_may(const Node *n, uint32_t want) /* 0, it may; -EACCES; or 1: that is to be found out by its attributes */
{
    const Conn *c = n->fuse->c;
    if (!allowed(c)) return -EACCES;
    if (c->checks) return 1;
    return (want & 1) && TYPE(n) == S_IFREG && !(n->mode & 0111) ? -EACCES : 0;
}
long fuse_access(Node *n, uint32_t want)
{
    struct Fuse *x = n->fuse;
    long r = fuse_attrs(n);
    if (r) return r;
    if (x->c->checks || !want || cannot(x->c, ACCESS)) return node_may(n, want);
    r = ask1(x->c, ACCESS, x->id, (uint32_t[2]){want}, 8, nullptr, 0, 0);
    return r == -ENOSYS ? node_may(n, want) : MIN(r, 0);
}
void fuse_stat(const Node *n, uint64_t *ino, uint64_t *nlink, uint64_t *blocks, uint64_t *blksize)
{
    const struct Fuse *x = n->fuse;
    *ino = x->ino, *nlink = x->nlink, *blocks = x->blocks, *blksize = x->blksize ? x->blksize : PAGE;
}
long fuse_statfs(Node *n, uint64_t v[15])
{
    struct { uint64_t blocks, bfree, bavail, files, ffree; uint32_t bsize, namelen, frsize, pad, spare[6]; } s = {0};
    if (!allowed(n->fuse->c)) return -EACCES;
    long r = ask(n->fuse->c, req_new(n->fuse->c, STATFS, n->fuse->id, nullptr, 0, nullptr), &s, sizeof s, sizeof s);
    if (r < 0) return r;
    v[0] = 0x65735546, v[1] = s.bsize, v[2] = s.blocks, v[3] = s.bfree, v[4] = s.bavail, v[5] = s.files, v[6] = s.ffree, v[7] = n->dev, v[8] = s.namelen, v[9] = s.frsize ? s.frsize : s.bsize;
    return 0;
}

/* ---- changes ---- */

static bool ours(const char *name) { return name[0] && strcmp(name, ".") && strcmp(name, ".."); }
static void changed(Node *n) { n->fuse->attr_until = 0; }
static long may_make(Place at, const char *name)
{
    if (!ours(name)) return -EEXIST;
    long r = mount_ro(at.m);
    return r ? r : node_may(at.n, 3);
}
static uint32_t masked(const Conn *c, uint32_t mode) { return c->unmasked ? mode : mode & ~this_thread()->proc->umask; }
long fuse_make(Place at, const char *name, uint32_t mode, const char *target, Node *existing, uint64_t rdev, Node **made)
{
    Node *dir = at.n;
    Conn *c = dir->fuse->c;
    const size_t len = strlen(name) + 1;
    const uint32_t umask = this_thread()->proc->umask, type = existing ? TYPE(existing) : mode & S_IFMT;
    Entry e = {0};
    char *link = nullptr;
    if (existing && (!existing->fuse || existing->fuse->c != c)) return -EXDEV;
    long r = may_make(at, name);
    if (r) return r;
    if (target && !(link = kmalloc(strlen(target) + 1))) return -ENOMEM;
    if (link) memcpy(link, target, strlen(target) + 1);
    Req *q = existing ? req_new(c, LINK, dir->fuse->id, (Part[]){{&existing->fuse->id, 8}, {name, len}}, 2, nullptr) :
             target ? req_new(c, SYMLINK, dir->fuse->id, (Part[]){{name, len}, {target, strlen(target) + 1}}, 2, nullptr) :
             type == S_IFDIR ? req_new(c, MKDIR, dir->fuse->id, (Part[]){{(uint32_t[]){masked(c, mode), umask}, 8}, {name, len}}, 2, nullptr) :
             req_new(c, MKNOD, dir->fuse->id, (Part[]){{(uint32_t[]){masked(c, mode), (uint32_t)rdev, umask, 0}, 16}, {name, len}}, 2, nullptr);
    if ((r = ask(c, q, &e, sizeof e, sizeof e)) < 0) return kfree(link), r == -ENOSYS ? -EPERM : r;
    if ((e.a.mode & S_IFMT) != type) return kfree(link), -EIO;
    if ((r = found(dir, name, &e, link, made))) return r;
    changed(dir), inotify_tell(dir, IN_CREATE | (type == S_IFDIR ? IN_ISDIR : 0), 0, name, strlen(name));
    if (existing) changed(existing);
    return 0;
}
long fuse_create(Place at, const char *name, uint32_t mode, uint64_t flags, Node **made) /* a new file, that is open then: fuse_open, next, knows */
{
    Node *dir = at.n;
    Conn *c = dir->fuse->c;
    Thread *t = this_thread();
    struct { Entry e; OpenOut o; } a = {0};
    long r = may_make(at, name);
    if (r) return r;
    if (cannot(c, CREATE)) return fuse_make(at, name, S_IFREG | mode, nullptr, nullptr, 0, made);
    const uint32_t in[4] = {(uint32_t)flags & ~(0x100u | 0x8000 | 0x10000 | 0x20000 | 0x80000), S_IFREG | masked(c, mode), t->proc->umask, 0};
    r = ask(c, req_new(c, CREATE, dir->fuse->id, (Part[]){{in, sizeof in}, {name, strlen(name) + 1}}, 2, nullptr), &a, sizeof a, sizeof a);
    if (r == -ENOSYS) return fuse_make(at, name, S_IFREG | mode, nullptr, nullptr, 0, made);
    if (r < 0) return r;
    if ((r = found(dir, name, &a.e, nullptr, made))) return r;
    changed(dir), inotify_tell(dir, IN_CREATE, 0, name, strlen(name));
    t->fuse_new = *made, t->fuse_fh = a.o.fh, t->fuse_how = a.o.flags;
    return 0;
}
long fuse_remove(Place at, const char *name, bool isdir)
{
    Node *dir = at.n;
    Conn *c = dir->fuse->c;
    if (!ours(name)) return isdir ? -EINVAL : -EISDIR;
    long r = mount_ro(at.m);
    if (!r) r = node_may(dir, 3);
    if (!r && (r = lookup(dir, name))) return r; /* (so that what is there now is known: whether it may go) */
    if (r) return r;
    mutex_lock(&tree);
    Ent *e = ent_find(dir, name, strlen(name));
    Node *n = e ? node_ref(e->node) : nullptr;
    r = !n ? -ENOENT : c->checks && (r = fs_may_remove(dir, n)) ? r : isdir != (TYPE(n) == S_IFDIR) ? (isdir ? -ENOTDIR : -EISDIR) : mounts_off(n);
    mutex_unlock(&tree);
    if (!r) r = MIN(ask1(c, isdir ? RMDIR : UNLINK, dir->fuse->id, name, strlen(name) + 1, nullptr, 0, 0), 0);
    if (!r) {
        mutex_lock(&tree);
        if ((e = ent_find(dir, name, strlen(name))) && e->node == n) drop(dir, e);
        mutex_unlock(&tree);
        changed(dir), changed(n);
        if (!isdir) inotify_tell(n, IN_ATTRIB, 0, nullptr, 0);
        inotify_tell(dir, IN_DELETE | (isdir ? IN_ISDIR : 0), 0, name, strlen(name));
    }
    if (n) node_put(n);
    return r;
}
long fuse_rename(Place from, const char *old, Place to, const char *new, uint32_t flags)
{
    Node *od = from.n, *nd = to.n;
    if (!od->fuse || !nd->fuse || from.m != to.m) return -EXDEV;
    Conn *c = od->fuse->c;
    if (!ours(old) || !ours(new)) return -EINVAL;
    long r = mount_ro(to.m);
    if (!r) r = node_may(od, 3);
    if (!r) r = node_may(nd, 3);
    if (!r) r = lookup(od, old);
    if (r) return r;
    if ((r = lookup(nd, new)) == -ENOENT) r = 0;
    if (r) return r;
    mutex_lock(&tree);
    Ent *e = ent_find(od, old, strlen(old)), *o = ent_find(nd, new, strlen(new));
    Node *n = e ? node_ref(e->node) : nullptr, *over = o ? node_ref(o->node) : nullptr;
    r = !n ? -ENOENT : 0;
    if (!r && c->checks && !(r = fs_may_remove(od, n)) && over) r = fs_may_remove(nd, over);
    if (!r && over && flags & 1) r = -EEXIST;
    if (!r && !over && flags & 2) r = -ENOENT;
    for (const Node *up = nd; !r && up; up = up->parent)
        if (up == n) r = -EINVAL;
    if (!r && over != n && !(r = mounts_off(n)) && over) r = mounts_off(over);
    mutex_unlock(&tree);
    const uint64_t id = nd->fuse->id;
    const struct { uint64_t dir; uint32_t flags, pad; } two = {id, flags, 0};
    if (!r && flags && (c->minor < 23 || cannot(c, RENAME2))) r = -EINVAL;
    if (!r) r = ask(c, req_new(c, flags ? RENAME2 : RENAME, od->fuse->id, (Part[]){{&two, flags ? 16 : 8}, {old, strlen(old) + 1}, {new, strlen(new) + 1}}, 3, nullptr), nullptr, 0, 0);
    if (r == -ENOSYS) r = -EINVAL;
    if (r >= 0 && over != n) {
        const uint32_t dir = TYPE(n) == S_IFDIR ? IN_ISDIR : 0;
        static uint32_t cookie; /* (tree) */
        Ent *in = ent_new(new, strlen(new));
        mutex_lock(&tree);
        const uint64_t was[2] = {od->mtime, nd->mtime};
        if ((o = ent_find(nd, new, strlen(new)))) drop(nd, o);
        if ((e = ent_find(od, old, strlen(old))) && e->node == n && in) ent_remove(od, e), ent_attach(nd, in, n), in = nullptr; /* (without memory for it the next who asks finds out) */
        od->mtime = was[0], nd->mtime = was[1];
        const uint32_t k = ++cookie | 1u << 31;
        mutex_unlock(&tree);
        kfree(in);
        inotify_tell(od, IN_MOVED_FROM | dir | (od == nd ? IN_RENAMED : 0), k, old, strlen(old)), inotify_tell(nd, IN_MOVED_TO | dir, k, new, strlen(new)), inotify_tell(n, IN_MOVE_SELF, 0, nullptr, 0);
    }
    changed(od), changed(nd);
    if (n) changed(n), node_put(n);
    if (over) changed(over), node_put(over);
    return MIN(r, 0);
}
static long set(Node *n, SetIn *in)
{
    AttrOut a = {0};
    long r = ask1(n->fuse->c, SETATTR, n->fuse->id, in, sizeof *in, &a, sizeof a, sizeof a);
    if (r < 0) return r == -ENOSYS ? -EPERM : r;
    if ((a.a.mode & S_IFMT) != TYPE(n)) return -EIO;
    attrs(n, &a.a, until(a.valid, a.nsec));
    return 0;
}
long fuse_change(Node *n, const uint32_t *mode, const uint32_t *own, const uint64_t t[4]) /* chmod, chown, utimensat */
{
    Conn *c = n->fuse->c;
    SetIn in = {0};
    long r = fuse_attrs(n);
    if (r) return r;
    if (mode) in.valid = S_MODE, in.mode = TYPE(n) | (*mode & 07777);
    if (own) {
        const UserNs *u = user_here();
        const uint32_t uid = own[0] == ~0u ? ~0u : id_in(u, 0, own[0]), gid = own[1] == ~0u ? ~0u : id_in(u, 1, own[1]);
        if ((own[0] != ~0u && (uid == ~0u || (in.uid = id_out(c->user, 0, uid)) == ~0u)) || (own[1] != ~0u && (gid == ~0u || (in.gid = id_out(c->user, 1, gid)) == ~0u))) return -EINVAL;
        in.valid = (own[0] != ~0u ? S_UID : 0) | (own[1] != ~0u ? S_GID : 0);
        if (c->checks && !can_over(n, CAP_CHOWN) && (my_uid() != n->uid || (own[0] != ~0u && uid != n->uid) || (own[1] != ~0u && gid != n->gid && !in_group(gid)))) return -EPERM;
    }
    const bool now = t && t[1] == 0x3fffffff && t[3] == 0x3fffffff;
    if (c->checks && (mode || t) && !node_mine(n) && (!now || (r = node_may(n, 2)))) return now ? r : -EPERM;
    if (mode && TYPE(n) == S_IFLNK) return -EOPNOTSUPP;
    if (t && t[1] != 0x3ffffffe) in.valid |= S_ATIME | (t[1] == 0x3fffffff ? S_ATIME_NOW : 0), in.atime = t[0], in.atimensec = t[1] == 0x3fffffff ? 0 : (uint32_t)t[1];
    if (t && t[3] != 0x3ffffffe) in.valid |= S_MTIME | (t[3] == 0x3fffffff ? S_MTIME_NOW : 0), in.mtime = t[2], in.mtimensec = t[3] == 0x3fffffff ? 0 : (uint32_t)t[3];
    if (!in.valid) return 0;
    if (in.valid & (S_ATIME_NOW | S_MTIME_NOW)) {
        const uint64_t w = wall_ns();
        if (in.valid & S_ATIME_NOW) in.atime = w / 1000000000, in.atimensec = (uint32_t)(w % 1000000000);
        if (in.valid & S_MTIME_NOW) in.mtime = w / 1000000000, in.mtimensec = (uint32_t)(w % 1000000000);
    }
    return set(n, &in);
}
static void wrote(Node *n) { n->fuse->filled = false, atomic_fetch_add(&n->fuse->wrote, 1), image_stale(n); }
long fuse_truncate(Node *n, uint64_t size)
{
    SetIn in = {.valid = S_SIZE, .size = size};
    if (TYPE(n) != S_IFREG) return TYPE(n) == S_IFDIR ? -EISDIR : -EINVAL;
    const long r = set(n, &in);
    wrote(n);
    return r;
}
long fuse_xattr(Node *n, int kind /* set, get, list, remove */, const uint64_t a[6])
{
    enum { MOST = 65536 };
    Conn *c = n->fuse->c;
    static const uint8_t ops[] = {SETXATTR, GETXATTR, LISTXATTR, REMOVEXATTR};
    char name[NAME_MAX + 1] = "";
    if (!allowed(c)) return -EACCES;
    if (cannot(c, ops[kind])) return -EOPNOTSUPP;
    if (kind != 2) {
        const long l = copy_str(name, a[1], sizeof name);
        if (l < 0) return l == -EFAULT ? l : -ERANGE;
        if (!l) return -ERANGE;
    }
    const uint64_t to = kind == 2 ? a[1] : a[2], room = kind == 2 ? a[2] : a[3];
    long r;
    if (kind == 3) r = ask1(c, REMOVEXATTR, n->fuse->id, name, strlen(name) + 1, nullptr, 0, 0);
    else if (kind == 0) {
        uint8_t *rest = nullptr;
        if (a[3] > MOST) return -E2BIG;
        Req *q = req_new(c, SETXATTR, n->fuse->id, (Part[]){{(uint32_t[]){(uint32_t)a[3], (uint32_t)a[4]}, 8}, {name, strlen(name) + 1}, {nullptr, a[3]}}, 3, &rest);
        if (q && copy_in(rest, a[2], a[3])) return req_free(q), -EFAULT;
        r = ask(c, q, nullptr, 0, 0);
    } else {
        const uint32_t size = (uint32_t)MIN(room, MOST);
        uint32_t says[2] = {0};
        uint8_t *b = size ? kmalloc(size) : nullptr;
        if (size && !b) return -ENOMEM;
        r = ask(c, req_new(c, ops[kind], n->fuse->id, (Part[]){{(uint32_t[]){size, 0}, 8}, {name, kind == 2 ? 0 : strlen(name) + 1}}, 2, nullptr), size ? (void *)b : says, size ? size : 8, size ? 0 : 8);
        if (r >= 0 && !size) r = says[0];
        else if (r > 0 && copy_out(to, b, (uint64_t)r)) r = -EFAULT;
        kfree(b);
        return r == -ENOSYS ? -EOPNOTSUPP : r;
    }
    if (r >= 0) changed(n);
    return r == -ENOSYS ? -EOPNOTSUPP : MIN(r, 0);
}

/* ---- open files ---- */

static uint64_t whose(void) { return (uint64_t)this_thread()->proc >> 6; }
static void let(Conn *c, uint64_t id, const Opened *o, uint32_t flags)
{
    const struct { uint64_t fh; uint32_t flags, how; uint64_t owner; } in = {.fh = o->fh, .flags = flags};
    if (!cannot(c, o->dir ? OPENDIR : OPEN)) say_only(c, o->dir ? RELEASEDIR : RELEASE, id, &in, sizeof in);
}
static long open_as(Node *n, uint32_t flags, Opened *o)
{
    Conn *c = n->fuse->c;
    OpenOut a = {0};
    o->dir = TYPE(n) == S_IFDIR;
    const uint32_t op = o->dir ? OPENDIR : OPEN;
    if (cannot(c, op)) return 0;
    long r = ask1(c, op, n->fuse->id, (uint32_t[2]){flags & NOT_ITS}, 8, &a, sizeof a, sizeof a);
    if (r < 0) return r == -ENOSYS ? 0 : r;
    o->fh = a.fh, o->flags = a.flags;
    return 0;
}
long fuse_open(File *f)
{
    Thread *t = this_thread();
    Node *n = f->node;
    Opened *o = kzalloc(sizeof *o);
    if (!o) return -ENOMEM;
    long r = 0;
    if (t->fuse_new == n) o->fh = t->fuse_fh, o->flags = t->fuse_how;
    else r = open_as(n, f->flags, o);
    t->fuse_new = nullptr;
    if (r) return kfree(o), r;
    f->priv = o;
    return 0;
}
void fuse_close(File *f) /* the last reference to it went */
{
    Opened *o = f->priv;
    if (!o) return;
    let(f->node->fuse->c, f->node->fuse->id, o, f->flags);
    kfree(o->ahead), kfree(o);
}
long fuse_flush(File *f) /* one of its numbers is closed */
{
    const Opened *o = f->priv;
    Conn *c = f->node->fuse->c;
    if (!o || o->dir || cannot(c, FLUSH)) return 0;
    const struct { uint64_t fh, pad, owner; } in = {o->fh, 0, whose()};
    if (atomic_load(&this_thread()->attention) & ATT_KILL) return say_only(c, FLUSH, f->node->fuse->id, &in, sizeof in), 0; /* who is killed does not wait, but the server is told */
    const long r = ask1(c, FLUSH, f->node->fuse->id, &in, sizeof in, nullptr, 0, 0);
    changed(f->node);
    return r == -ENOSYS || r == -ERESTART ? 0 : MIN(r, 0);
}
long fuse_sync(File *f, bool data)
{
    const Opened *o = f->priv;
    if (!o) return 0;
    const uint32_t op = o->dir ? FSYNCDIR : FSYNC;
    Conn *c = f->node->fuse->c;
    if (cannot(c, op)) return 0;
    const struct { uint64_t fh; uint32_t flags, pad; } in = {o->fh, data, 0};
    const long r = ask1(c, op, f->node->fuse->id, &in, sizeof in, nullptr, 0, 0);
    return r == -ENOSYS ? 0 : MIN(r, 0);
}
static long get(Node *n, const Opened *o, uint32_t flags, void *to, uint32_t len, uint64_t off)
{
    const RwIn in = {.fh = o->fh, .off = off, .size = len, .flags = flags};
    return ask1(n->fuse->c, READ, n->fuse->id, &in, sizeof in, to, len, 0);
}
static long give(uint64_t buf, const void *b, uint64_t n, bool user) { return !user ? memcpy((void *)buf, b, n), 0 : copy_out(buf, b, n) ? -EFAULT : 0; }
long fuse_read(File *f, uint64_t buf, uint64_t len, uint64_t off, bool user)
{
    Node *n = f->node;
    Opened *o = f->priv;
    uint64_t did = 0;
    long r = 0;
    if (!o) return -EBADF;
    if (off > FILE_MAX) return -EINVAL;
    const uint32_t most = MIN(PIECE, n->fuse->c->max_read), stamp = atomic_load(&n->fuse->wrote);
    const bool own = !(o->flags & DIRECT) && !(f->flags & 040000 /* O_DIRECT */) && len < most && mutex_try(&o->lock);
    if (own) { /* one piece after the other, in small ones: more is read at once */
        if (o->ahead && o->wrote == stamp && off >= o->at && off < o->at + o->len) {
            did = MIN(len, o->at + o->len - off);
            r = give(buf, o->ahead + (off - o->at), did, user);
            if (r) did = 0;
        }
        if (!r && did < len && off + did == o->next && (o->ahead || (o->ahead = kmalloc(PIECE)))) {
            o->len = 0;
            const long k = get(n, o, f->flags, o->ahead, most, off + did);
            if (k < 0) r = k;
            else {
                o->at = off + did, o->len = (uint64_t)k, o->wrote = stamp;
                const uint64_t c = MIN(len - did, (uint64_t)k);
                if (!(r = give(buf + did, o->ahead, c, user))) did += c;
                if (!r && (uint64_t)k < most) r = 1; /* that was its end */
            }
        }
        if (!r) o->next = off + did;
        else if (r == 1) o->next = off + did, r = 0, len = did;
        mutex_unlock(&o->lock);
    }
    uint8_t *b = !r && did < len ? kmalloc(MIN(most, len - did)) : nullptr;
    if (!r && did < len && !b) r = -ENOMEM;
    while (!r && did < len) {
        const uint32_t c = (uint32_t)MIN(most, len - did);
        const long k = get(n, o, f->flags, b, c, off + did);
        if (k < 0) r = k;
        else if (!(r = give(buf + did, b, (uint64_t)k, user))) did += (uint64_t)k;
        if (k < c) break;
    }
    kfree(b);
    return did ? (long)did : r;
}
long fuse_write(File *f, uint64_t buf, uint64_t len, uint64_t off, bool user)
{
    Node *n = f->node;
    Conn *c = n->fuse->c;
    const Opened *o = f->priv;
    uint64_t did = 0;
    long r = 0;
    if (!o) return -EBADF;
    if (off > FILE_MAX || len > FILE_MAX - off) return -EFBIG;
    while (did < len && !r) {
        const uint32_t k = (uint32_t)MIN(c->most ? c->most : PAGE, len - did); /* (before it has said how much it takes: a page) */
        const RwIn in = {.fh = o->fh, .off = off + did, .size = k, .flags = f->flags};
        uint8_t *rest = nullptr;
        uint32_t took[2] = {0};
        Req *q = req_new(c, WRITE, n->fuse->id, (Part[]){{&in, sizeof in}, {nullptr, k}}, 2, &rest);
        if (q && (user ? copy_in(rest, buf + did, k) : (memcpy(rest, (void *)(buf + did), k), 0))) req_free(q), r = -EFAULT;
        else r = ask(c, q, took, sizeof took, sizeof took);
        if (r < 0) break;
        r = took[0] > k ? -EIO : 0;
        if (!r) did += took[0];
        if (took[0] < k) break;
    }
    if (did) n->size = MAX(n->size, off + did), changed(n), wrote(n);
    return did ? (long)did : r;
}
long fuse_seek(File *f, uint64_t off, bool hole)
{
    Node *n = f->node;
    const Opened *o = f->priv;
    long r = fuse_attrs(n);
    if (r) return r;
    if ((int64_t)off < 0 || off >= n->size) return -ENXIO;
    const struct { uint64_t fh, off; uint32_t whence, pad; } in = {o->fh, off, hole ? 4 : 3, 0};
    uint64_t at = 0;
    r = cannot(n->fuse->c, LSEEK) ? -ENOSYS : ask1(n->fuse->c, LSEEK, n->fuse->id, &in, sizeof in, &at, 8, 8);
    return r == -ENOSYS ? (long)(hole ? n->size : off) : r < 0 ? r : (long)at;
}
long fuse_allocate(File *f, uint32_t mode, uint64_t off, uint64_t len)
{
    const Opened *o = f->priv;
    Conn *c = f->node->fuse->c;
    const struct { uint64_t fh, off, len; uint32_t mode, pad; } in = {o->fh, off, len, mode, 0};
    if (cannot(c, FALLOCATE)) return -EOPNOTSUPP;
    const long r = ask1(c, FALLOCATE, f->node->fuse->id, &in, sizeof in, nullptr, 0, 0);
    changed(f->node), wrote(f->node);
    return r == -ENOSYS ? -EOPNOTSUPP : MIN(r, 0);
}
static bool slash(const uint8_t *s, uint32_t n) /* (that is no name, and would lead elsewhere) */
{
    while (n && s[n - 1] != '/') n--;
    return n;
}
/* A directory's names go to the program as the server has them: from the start on all of them are read, and a position is one in that. */
long fuse_list(File *f, uint64_t ubuf, uint64_t cap)
{
    struct { uint64_t ino, off; uint32_t len, type; } d;
    struct [[gnu::packed]] { uint64_t ino, off; uint16_t reclen; uint8_t type; char name[NAME_MAX + 6]; } out;
    static_assert(sizeof d == 24);
    Node *n = f->node;
    Opened *o = f->priv;
    if (!o) return -EBADF;
    mutex_lock(&f->lock);
    long r = 0;
    uint64_t pos = 0;
    if (!f->off || !o->ahead) {
        uint64_t have = 0, room = 16 * PAGE, from = 0;
        uint8_t *b = kmalloc(room), *part = kmalloc(PAGE);
        if (!b || !part) r = -ENOMEM;
        while (!r) {
            const RwIn in = {.fh = o->fh, .off = from, .size = PAGE, .flags = f->flags};
            const long k = ask1(n->fuse->c, READDIR, n->fuse->id, &in, sizeof in, part, PAGE, 0);
            if (k <= 0) {
                r = k;
                break;
            }
            uint64_t used = 0;
            for (uint64_t at = 0; at + sizeof d <= (uint64_t)k; at = used) {
                memcpy(&d, part + at, sizeof d);
                if (!d.len || d.len > NAME_MAX || at + sizeof d + d.len > (uint64_t)k || slash(part + at + sizeof d, d.len)) break;
                used = at + UP(sizeof d + d.len, 8), from = d.off;
            }
            used = MIN(used, (uint64_t)k);
            if (!used) {
                r = -EIO;
                break;
            }
            if (have + PAGE > room) {
                uint8_t *more = room < 64 * MiB ? kmalloc(2 * room) : nullptr;
                if (!more) {
                    r = -ENOMEM;
                    break;
                }
                memcpy(more, b, have), kfree(b), b = more, room *= 2;
            }
            memcpy(b + have, part, used), have += UP(used, 8);
        }
        kfree(part);
        if (r) kfree(b);
        else kfree(o->ahead), o->ahead = b, o->len = have;
    }
    while (!r && f->off + sizeof d <= o->len) {
        memcpy(&d, o->ahead + f->off, sizeof d);
        if (!d.len || d.len > NAME_MAX || f->off + sizeof d + d.len > o->len) break; /* (a position that is none) */
        const uint64_t next = f->off + UP(sizeof d + d.len, 8);
        memset(&out, 0, sizeof out);
        out.ino = d.ino, out.off = next, out.reclen = (uint16_t)UP(19 + d.len + 1, 8), out.type = (uint8_t)d.type;
        memcpy(out.name, o->ahead + f->off + sizeof d, d.len);
        if (pos + out.reclen > cap) {
            if (!pos) r = -EINVAL;
            break;
        }
        if (copy_out(ubuf + pos, &out, out.reclen)) {
            r = -EFAULT;
            break;
        }
        pos += out.reclen, f->off = next;
    }
    mutex_unlock(&f->lock);
    return pos ? (long)pos : r;
}
/* All of its contents are in n->pages when that returns, as a tmpfs has them: to be mapped, or run. */
long fuse_fill(Node *n, File *f /* or null */)
{
    struct Fuse *x = n->fuse;
    static Mutex filling;
    long r = fuse_attrs(n);
    if (r) return r;
    if (x->filled && x->mtime == n->mtime && x->size == n->size) return 0;
    Opened mine = {0}, *o = f ? f->priv : &mine;
    uint8_t *b = kmalloc(PIECE);
    if (!b) return -ENOMEM;
    if (!f && (r = open_as(n, 0, &mine))) return kfree(b), r;
    const uint32_t most = MIN(PIECE, x->c->max_read), stamp = atomic_load(&x->wrote);
    const uint64_t size = n->size, mtime = n->mtime;
    Node *t = node_new(S_IFREG, nullptr); /* what comes, meanwhile */
    if (!t) r = -ENOMEM;
    for (uint64_t at = 0; !r && at < size;) {
        const long k = get(n, o, 0, b, (uint32_t)MIN(most, size - at), at);
        if (k <= 0) {
            r = k;
            break;
        }
        const long w = node_put_in(t, b, (uint64_t)k, at);
        if (w != k) r = w < 0 ? w : -ENOMEM;
        at += (uint64_t)k;
    }
    if (!r) {
        mutex_lock(&filling);
        rw_lock(&n->lock, true);
        uint64_t *was = n->pages, np = n->npages;
        n->pages = t->pages, n->npages = t->npages, n->nmapped = t->nmapped, t->pages = was, t->npages = np;
        atomic_store(&n->mapped, false), x->filled = atomic_load(&x->wrote) == stamp, x->mtime = mtime, x->size = size;
        rw_unlock(&n->lock);
        mutex_unlock(&filling);
        image_stale(n);
    }
    if (t) node_put(t);
    if (!f) let(x->c, x->id, &mine, 0);
    kfree(b);
    return r;
}

/* ---- mounting ---- */

bool fuse_type(const char *type) { return !strcmp(type, "fuse") || !strcmp(type, "fuseblk") || !strncmp(type, "fuse.", 5) || !strncmp(type, "fuseblk.", 8); }
static bool number(const char *o, const char *name, uint32_t base, uint32_t *v)
{
    for (size_t l = strlen(name); *o; o += *o == ',') {
        if (!strncmp(o, name, l) && (base ? o[l] == '=' : !o[l] || o[l] == ',')) {
            if (!base) return true;
            *v = 0;
            for (o += l + 1; *o >= '0' && *o < (char)('0' + base); o++) *v = *v * base + (uint32_t)(*o - '0');
            return !*o || *o == ',';
        }
        while (*o && *o != ',') o++;
    }
    return false;
}
/* The root of a new one, whose server has the /dev/fuse that opts name; and what /proc/mounts is to say of it, to be freed. Or null, and why */
Node *fuse_mount(const char *type, const char *opts, const char **called, char **said, long *err)
{
    Proc *p = this_thread()->proc;
    uint32_t fd, mode, uid, gid, max = PIECE;
    *err = -EINVAL;
    if (strlen(type) >= sizeof((Conn *)nullptr)->type) return nullptr;
    if (!number(opts, "fd", 10, &fd) || !number(opts, "rootmode", 8, &mode) || !number(opts, "user_id", 10, &uid) || !number(opts, "group_id", 10, &gid) || (mode & S_IFMT) != S_IFDIR) return nullptr;
    if ((uid = id_in(p->cred.user, 0, uid)) == ~0u || (gid = id_in(p->cred.user, 1, gid)) == ~0u) return nullptr;
    number(opts, "max_read", 10, &max);
    File *f = fd_get(p, fd);
    Conn *c = f && f->ops == &fuse_ops ? kzalloc(sizeof *c) : nullptr;
    char *t = c ? kmalloc(160) : nullptr;
    if (!t) return kfree(c), f ? *err = f->ops == &fuse_ops ? -ENOMEM : -EINVAL, file_put(f) : (void)0, nullptr;
    *c = (Conn){.refs = 1, .last = &c->first, .unique = 0, .uid = uid, .gid = gid, .max_read = MAX(max ? max : PIECE, PAGE), .checks = number(opts, "default_permissions", 0, &mode), .others = number(opts, "allow_other", 0, &mode), .disk = !strncmp(type, "fuseblk", 7),
                .user = (UserNs *)ns_ref(&p->cred.user->ns)};
    c->last = &c->first;
    strlcpy(c->type, type, sizeof c->type);
    ksnprintf(t, 160, "user_id=%u,group_id=%u%s%s", id_out(c->user, 0, uid), id_out(c->user, 1, gid), c->checks ? ",default_permissions" : "", c->others ? ",allow_other" : "");
    Node *n = node_make(c, 1, 0, mode & (S_IFMT | 07777));
    /* major, minor, how far we would read ahead; that we can: read several pieces at once, take large writes, leave the umask to it, splice, do without open and opendir */
    const uint32_t in[4] = {7, 31, 128 * KiB, 1 | 32 | 64 | 128 | 256 | 512 | 1 << 17 | 1 << 24};
    Req *q = n ? req_new(c, INIT, 0, &(Part){in, sizeof in}, 1, nullptr) : nullptr;
    if (q && !(q->out = kzalloc(q->cap = 64))) req_free(q), q = nullptr;
    if (!q || !join(f, c)) {
        *err = q ? -EINVAL : -ENOMEM; /* (that file is another's already) */
        if (q) kfree(q->out), req_free(q);
        if (n) node_put(n);
        return kfree(t), file_put(f), conn_put(c), nullptr;
    }
    n->uid = uid, n->gid = gid, c->root = n, q->left = true;
    uint64_t fl = spin_lock(&c->lock);
    queue(c, q);
    spin_unlock(&c->lock, fl);
    poll_notify(), file_put(f);
    return *called = c->type, *said = t, *err = 0, n; /* (our reference to it is the mount's: fuse_unmount) */
}
void *fuse_of(const Node *root) { return root->fuse->c; }
void fuse_cut(void *conn) { end(conn); } /* umount -f: whoever waits for the server waits no longer */
void fuse_leave(void *conn) { ((Conn *)conn)->root = nullptr; } /* (tree) what is in it goes */
void fuse_unmount(void *conn) /* what was in it has gone */
{
    Conn *c = conn;
    if (c->disk && !c->dead && c->ready) ask(c, req_new(c, DESTROY, 0, nullptr, 0, nullptr), nullptr, 0, 0);
    end(c), conn_put(c);
}
