/* Pipes: what is written at one end, in order, to be read at the other; with a name in the tree or without. And splice, tee and vmsplice, which move
   what is in one, or bring it from a file or a socket, without a program having it in its hands. Here it is copied all the same. */
#include "fs.h"

enum { O_RDONLY = 0, O_WRONLY = 1, O_ACCMODE = 3, O_NONBLOCK = 0x800, O_APPEND = 0x400, O_CLOEXEC = 0x80000, ORDER = 4 /* 64 KiB, as on Linux */, BIGGEST = 1 * MiB };
typedef struct Pipe {
    Spin lock;
    char *buf;
    uint32_t head, len, cap; /* cap: what it holds, a power of two of pages */
    int files;            /* that have it (pipes_lock); the last takes it along */
    int readers, writers; /* open ends */
    uint32_t reads, writes; /* times each kind of end has been opened */
    uint32_t came, full; /* for poll's stamp */
    WaitQ rwait, wwait;
} Pipe;

static long pipe_read(File *f, uint64_t buf, uint64_t n, uint64_t)
{
    Pipe *p = f->priv;
    long r = 0;
    if (!n) return 0;
again:;
    uint64_t fl = spin_lock(&p->lock);
    while (!p->len && p->writers && !(f->flags & O_NONBLOCK))
        if (wq_wait(&p->rwait, &p->lock, 0, ATT_SIG | ATT_KILL) == INTERRUPTED) {
            spin_unlock(&p->lock, fl);
            return -ERESTART;
        }
    if (p->len) {
        /* Copied under the lock: a fault in the process's buffer is fixed up, or gets what is promised there, without sleeping. */
        uint32_t c = (uint32_t)MIN(n, p->len), c1 = MIN(c, p->cap - p->head);
        if (copy_out(buf, p->buf + p->head, c1) || copy_out(buf + c1, p->buf, c - c1)) {
            spin_unlock(&p->lock, fl);
            if (ureach(buf, c)) goto again;
            return -EFAULT;
        } else {
            p->head = (p->head + c) % p->cap, p->len -= c, r = c;
            wq_wake(&p->wwait, ALL);
            poll_notify();
        }
    } else if (p->writers)
        r = -EAGAIN;
    spin_unlock(&p->lock, fl);
    return r;
}
static long pipe_write(File *f, uint64_t buf, uint64_t n, uint64_t)
{
    Pipe *p = f->priv;
    uint64_t done = 0, fl = spin_lock(&p->lock);
    long err = 0;
    while (done < n && !err) {
        uint32_t room = p->cap - p->len, want = (uint32_t)MIN(n - done, p->cap);
        if (!p->readers)
            err = -EPIPE;
        else if (!room || (n <= PAGE && room < n)) { /* up to a page goes in whole or not at all */
            p->full++;
            if (f->flags & O_NONBLOCK)
                err = -EAGAIN;
            else if (wq_wait(&p->wwait, &p->lock, 0, ATT_SIG | ATT_KILL) == INTERRUPTED)
                err = -ERESTART;
        } else {
            uint32_t c = MIN(room, want), tail = (p->head + p->len) % p->cap, c1 = MIN(c, p->cap - tail);
            if (copy_in(p->buf + tail, buf + done, c1) || copy_in(p->buf, buf + done + c1, c - c1)) {
                spin_unlock(&p->lock, fl);
                if (!uread(buf + done, c)) err = -EFAULT;
                fl = spin_lock(&p->lock);
            }
            else {
                p->len += c, done += c, p->came++;
                wq_wake(&p->rwait, ALL);
                poll_notify();
            }
        }
    }
    spin_unlock(&p->lock, fl);
    Thread *t = this_thread();
    if (err == -EPIPE) sig_send(t->proc, t->tid, 13 /* SIGPIPE */, nullptr); /* acted on as the call returns, with the file let go */
    return done ? (long)done : err;
}
static uint32_t pipe_poll(File *f, uint32_t *stamp)
{
    Pipe *p = f->priv;
    uint64_t fl = spin_lock(&p->lock);
    uint32_t m = (f->flags & O_ACCMODE) == O_WRONLY ? (p->cap - p->len >= PAGE ? POLLOUT : 0) | (p->readers ? 0 : POLLERR)
                                                    : (p->len ? POLLIN : 0) | (p->writers || p->writes == f->off ? 0 : POLLHUP);
    if ((f->flags & O_ACCMODE) == 2 && p->cap - p->len >= PAGE) m |= POLLOUT; /* (one with a name, open for both) */
    stamp[0] = p->came, stamp[1] = p->full;
    spin_unlock(&p->lock, fl);
    return m;
}
static Spin pipes_lock; /* every Node's pipe, every Pipe's files */
static Pipe *pipe_new(int files)
{
    Pipe *p = kzalloc(sizeof *p);
    uint64_t pa = p ? page_alloc(ORDER) : 0;
    if (!pa) return kfree(p), nullptr;
    p->buf = P2V(pa), p->files = files, p->cap = PAGE << ORDER;
    return p;
}
static void pipe_free(Pipe *p)
{
    if (p) page_free(V2P(p->buf), (unsigned)__builtin_ctz(p->cap / PAGE)), kfree(p);
}
static void pipe_put(File *f)
{
    Pipe *p = f->priv;
    uint64_t fl = spin_lock(&pipes_lock);
    bool last = !--p->files;
    if (last && f->node) f->node->pipe = nullptr;
    spin_unlock(&pipes_lock, fl);
    f->priv = nullptr;
    if (last) pipe_free(p);
}
static void pipe_close(File *f)
{
    Pipe *p = f->priv;
    if (!p) return; /* it never came to be open */
    uint32_t acc = f->flags & O_ACCMODE;
    uint64_t fl = spin_lock(&p->lock);
    p->readers -= acc != O_WRONLY, p->writers -= acc != O_RDONLY;
    wq_wake(&p->rwait, ALL), wq_wake(&p->wwait, ALL);
    spin_unlock(&p->lock, fl);
    poll_notify();
    pipe_put(f);
}
static long pipe_ioctl(File *f, uint64_t cmd, uint64_t arg)
{
    if (cmd != 0x541b) return -ENOTTY; /* FIONREAD: how much there is to read */
    Pipe *p = f->priv;
    return copy_out(arg, &(int){(int)p->len}, 4);
}
const FileOps pipe_ops = {.read = pipe_read, .write = pipe_write, .close = pipe_close, .poll = pipe_poll, .ioctl = pipe_ioctl};
/* A pipe with a name, being opened: each kind of end waits until there is the other, even if that has gone again by the time we
   look. With O_NONBLOCK reading goes ahead and writing is refused. On an error the caller lets go of f, which undoes the rest. */
long pipe_open(File *f)
{
    uint32_t acc = f->flags & O_ACCMODE;
    long r = 0;
    Pipe *mine = pipe_new(0), *p;
    if (!mine) return -ENOMEM;
    uint64_t fl = spin_lock(&pipes_lock);
    if (!f->node->pipe) f->node->pipe = mine, mine = nullptr;
    p = f->priv = f->node->pipe, p->files++;
    spin_unlock(&pipes_lock, fl);
    pipe_free(mine);
    fl = spin_lock(&p->lock);
    bool wait = !f->node->unnamed; /* (one without a name has had both ends from the start) */
    if (wait && acc == O_WRONLY && (f->flags & O_NONBLOCK) && !p->readers) {
        spin_unlock(&p->lock, fl);
        pipe_put(f);
        return -ENXIO;
    }
    if (acc != O_WRONLY) p->readers++, p->reads++, wq_wake(&p->wwait, ALL);
    if (acc != O_RDONLY) p->writers++, p->writes++, wq_wake(&p->rwait, ALL);
    if (wait && acc == O_RDONLY && !p->writers) {
        uint32_t seen = p->writes;
        if (f->flags & O_NONBLOCK) f->off = seen; /* nobody has hung up on it yet (pipe_poll) */
        else
            while (!r && p->writes == seen) r = wq_wait(&p->rwait, &p->lock, 0, ATT_SIG | ATT_KILL) == INTERRUPTED ? -ERESTART : 0;
    } else if (wait && acc == O_WRONLY && !p->readers)
        for (uint32_t seen = p->reads; !r && p->reads == seen;) r = wq_wait(&p->wwait, &p->lock, 0, ATT_SIG | ATT_KILL) == INTERRUPTED ? -ERESTART : 0;
    spin_unlock(&p->lock, fl);
    poll_notify();
    return r;
}
long sys_pipe(Proc *p, uint64_t ufds, uint64_t flags)
{
    Pipe *pi = pipe_new(2);
    Node *n = pi ? node_new(S_IFIFO | 0600, nullptr) : nullptr; /* it can be opened again, by way of /proc */
    File *r = n ? file_new(&pipe_ops, flags & O_NONBLOCK, n) : nullptr, *w = r ? file_new(&pipe_ops, O_WRONLY | (flags & O_NONBLOCK), n) : nullptr;
    if (!w) {
        pipe_free(pi), kfree(r);
        if (n) node_put(n);
        return -ENOMEM;
    }
    n->pipe = pi, n->unnamed = true, node_ref(n);
    pi->readers = pi->writers = pi->reads = pi->writes = 1;
    r->priv = w->priv = pi;
    return fd_install2(p, (File *[2]){r, w}, flags & O_CLOEXEC, ufds);
}

/* F_SETPIPE_SZ: room for that much, at least; or how much there is (0) */
long pipe_size(File *f, uint64_t want)
{
    Pipe *p = f->priv;
    if (f->ops != &pipe_ops) return -EBADF;
    if (!want) return p->cap;
    if (want > 1u << 31) return -EINVAL;
    if (want > BIGGEST) return can(CAP_SYS_RESOURCE) ? -ENOMEM : -EPERM;
    unsigned order = 0;
    while (PAGE << order < want) order++;
    const uint32_t cap = (uint32_t)(PAGE << order);
    uint64_t pa = page_alloc(order);
    if (!pa) return -ENOMEM;
    char *b = P2V(pa);
    uint64_t fl = spin_lock(&p->lock);
    if (p->len > cap) return spin_unlock(&p->lock, fl), page_free(pa, order), -EBUSY;
    const uint32_t c = MIN(p->len, p->cap - p->head);
    memcpy(b, p->buf + p->head, c), memcpy(b + c, p->buf, p->len - c);
    char *old = p->buf;
    order = (unsigned)__builtin_ctz(p->cap / PAGE), p->buf = b, p->cap = cap, p->head = 0;
    wq_wake(&p->wwait, ALL);
    spin_unlock(&p->lock, fl);
    page_free(V2P(old), order), poll_notify();
    return cap;
}

/* ---- splice ---- */

static uint32_t peek(Pipe *p, uint32_t skip, char *b, uint32_t n) /* what is there, from `skip` on */
{
    uint64_t fl = spin_lock(&p->lock);
    n = p->len > skip ? MIN(n, p->len - skip) : 0;
    const uint32_t at = (p->head + skip) % p->cap, c = MIN(n, p->cap - at);
    memcpy(b, p->buf + at, c), memcpy(b + c, p->buf, n - c);
    spin_unlock(&p->lock, fl);
    return n;
}
static void took(Pipe *p, uint32_t n)
{
    uint64_t fl = spin_lock(&p->lock);
    n = MIN(n, p->len), p->head = (p->head + n) % p->cap, p->len -= n;
    wq_wake(&p->wwait, ALL);
    spin_unlock(&p->lock, fl);
    poll_notify();
}
/* Until there is something in it, or (room) room for something. >0: there is; 0: there will be nothing, the other end is closed */
static long until(File *f, bool room, bool nowait)
{
    Pipe *p = f->priv;
    long r = 1;
    uint64_t fl = spin_lock(&p->lock);
    while (r == 1 && (room ? p->len == p->cap || !p->readers : !p->len)) {
        if (room && !p->readers) r = -EPIPE;
        else if (!room && !p->writers) r = 0;
        else if (nowait) r = -EAGAIN;
        else if (wq_wait(room ? &p->wwait : &p->rwait, &p->lock, 0, ATT_SIG | ATT_KILL) == INTERRUPTED) r = -ERESTART;
    }
    if (r > 0 && room) r = p->cap - p->len;
    spin_unlock(&p->lock, fl);
    Thread *t = this_thread();
    if (r == -EPIPE) sig_send(t->proc, t->tid, 13 /* SIGPIPE */, nullptr);
    return r;
}
static long moved(File *f, char *b, uint64_t n, uint64_t *at, bool write) /* to or from a file, at *at or where it is */
{
    Thread *t = this_thread();
    long (*op)(File *, uint64_t, uint64_t, uint64_t) = write ? f->ops->write : f->ops->read;
    bool own = f->ops->seek && !at;
    if (own) mutex_lock(&f->lock);
    uint64_t off = at ? *at : !own ? 0 : write && (f->flags & O_APPEND) && f->node ? f->node->size : f->off;
    t->kbuf = true;
    long r = op(f, (uint64_t)b, n, off);
    t->kbuf = false;
    if (r > 0 && at) *at += (uint64_t)r;
    if (r > 0 && own) f->off = off + (uint64_t)r;
    if (own) mutex_unlock(&f->lock);
    return r;
}
static bool may(const File *f, bool write) { return write ? f->flags & O_ACCMODE : (f->flags & O_ACCMODE) != O_WRONLY; }
long sys_splice(Proc *p, uint64_t ifd, uint64_t uiat, uint64_t ofd, uint64_t uoat, uint64_t n, uint64_t flags)
{
    enum { NONBLOCK = 2 };
    uint64_t iat, oat, pa = 0, done = 0;
    if (flags & ~15ull) return -EINVAL;
    if (!n) return 0;
    File *in = fd_get(p, ifd), *out = in ? fd_get(p, ofd) : nullptr;
    long r = !out ? -EBADF : 0;
    if (!r && (!may(in, false) || !may(out, true) || in->ops->map /* nothing to be read in passing */)) r = -EBADF;
    bool from = !r && in->ops == &pipe_ops, to = !r && out->ops == &pipe_ops, nowait = flags & NONBLOCK;
    if (!r && !from && !to) r = -EINVAL;
    if (!r && ((from && uiat) || (to && uoat) || (uiat && !in->ops->seek) || (uoat && !out->ops->seek))) r = -ESPIPE;
    if (!r && (!in->ops->read || !out->ops->write || (in->node && TYPE(in->node) == S_IFDIR) || (from && to && in->priv == out->priv) || (!to && (out->flags & O_APPEND)))) r = -EINVAL;
    if (!r && ((uiat && copy_in(&iat, uiat, 8)) || (uoat && copy_in(&oat, uoat, 8)))) r = -EFAULT;
    if (!r && ((uiat && (int64_t)iat < 0) || (uoat && (int64_t)oat < 0))) r = -EINVAL;
    if (!r && !(pa = page_alloc(ORDER))) r = -ENOMEM;
    while (!r && done < n) {
        uint64_t c = MIN(n - done, PAGE << ORDER);
        if (from && (r = until(in, false, nowait || done || (in->flags & O_NONBLOCK))) <= 0) break;
        if (to && (r = until(out, true, nowait || done || (out->flags & O_NONBLOCK))) <= 0) break;
        if (to) c = MIN(c, (uint64_t)r);
        r = from ? (long)peek(in->priv, 0, P2V(pa), (uint32_t)c) : moved(in, P2V(pa), c, uiat ? &iat : nullptr, false);
        if (r <= 0) break;
        const long w = moved(out, P2V(pa), (uint64_t)r, uoat ? &oat : nullptr, true);
        if (from && w > 0) took(in->priv, (uint32_t)w);
        done += w > 0 ? (uint64_t)w : 0;
        const bool all = w == r;
        r = w < 0 ? w : 0;
        if (!all || (!from && !in->ops->seek)) break; /* (a socket gives what it has) */
    }
    if (done && ((uiat && copy_out(uiat, &iat, 8)) || (uoat && copy_out(uoat, &oat, 8)))) r = -EFAULT, done = 0;
    if (pa) page_free(pa, ORDER);
    if (in) file_put(in);
    if (out) file_put(out);
    return done ? (long)done : r;
}
long sys_vmsplice(Proc *p, uint64_t fd, uint64_t iov, uint64_t n, uint64_t flags)
{
    uint64_t v[2];
    long done = 0, r = 0;
    if (n > 1024) return -EINVAL;
    File *f = fd_get(p, fd);
    if (!f) return -EBADF;
    for (uint64_t i = 0; i < n && !r; i++) {
        if (copy_in(v, iov + 16 * i, 16)) r = -EFAULT;
        else if (v[1] >> 63) r = -EINVAL;
        for (long k; !r && v[1]; v[0] += (uint64_t)k, v[1] -= (uint64_t)k, done += k) {
            if ((k = until(f, true, done || (flags & 2) || (f->flags & O_NONBLOCK))) <= 0) r = k;
            else if ((k = f->ops->write(f, v[0], MIN(v[1], (uint64_t)k), 0)) <= 0) r = k ? k : -EAGAIN;
            if (r) break;
        }
    }
    file_put(f);
    return done ? done : r;
}
long sys_tee(Proc *p, uint64_t ifd, uint64_t ofd, uint64_t n, uint64_t flags) /* it stays in the one as well */
{
    if (flags & ~15ull) return -EINVAL;
    File *in = fd_get(p, ifd), *out = in ? fd_get(p, ofd) : nullptr;
    long r = !out || !may(in, false) || !may(out, true) ? -EBADF : in->ops != &pipe_ops || out->ops != &pipe_ops || in->priv == out->priv ? -EINVAL : !n ? 0 : 1;
    if (r > 0 && (r = until(in, false, flags & 2)) > 0 && (r = until(out, true, flags & 2)) > 0) {
        uint64_t pa = page_alloc(8); /* BIGGEST */
        uint32_t c = pa ? peek(in->priv, 0, P2V(pa), (uint32_t)MIN(n, (uint64_t)r)) : 0;
        r = !pa ? -ENOMEM : c ? moved(out, P2V(pa), c, nullptr, true) : 0;
        if (pa) page_free(pa, 8);
    }
    if (in) file_put(in);
    if (out) file_put(out);
    return r;
}
int pipe_which(File *f) { return f->ops != &pipe_ops ? -1 : may(f, true); } /* the end to write to: 1; to read from: 0; no pipe: -1 */
