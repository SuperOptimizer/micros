/* Sockets within the machine (AF_UNIX): two ends, and what one writes the other reads. A server's has a name in the tree, which is how others
   find it; socketpair makes two that have found each other. Streams, and packets in order (SOCK_SEQPACKET), of which each is read by itself; no
   datagrams, and no names outside the tree (Linux's "abstract" ones).

   Open files can go along with what is written (SCM_RIGHTS): whoever reads it has them open too. Not such sockets themselves: two of them could be
   on their way through each other with nobody left who could read, and stay for ever. */
#include "fs.h"

enum { O_NONBLOCK = 0x800, O_CLOEXEC = 0x80000, STREAM = 1, SEQPACKET = 5, AF_UNIX = 1,
       MSG_PEEK = 2, MSG_CTRUNC = 8, MSG_TRUNC = 0x20, MSG_DONTWAIT = 0x40, MSG_WAITALL = 0x100, MSG_NOSIGNAL = 0x4000, MSG_CMSG_CLOEXEC = 0x40000000,
       LOT = 32 * KiB - 128 /* of a stream, as it waits to be read */, PACKET_MAX = 200 * KiB, ROOM = 256 * KiB /* once so much waits, a writer does too */, FILES_MAX = 253 };

typedef struct Lot {
    struct Lot *next;
    File **file;
    uint32_t nfile, len, at; /* at: how much of it has been read */
    uint8_t data[];
} Lot;
typedef struct {
    Lot *first, **last;
    uint64_t bytes;
    bool shut, deaf; /* nothing more will be written; nobody will read it */
    WaitQ more, room;
    uint32_t came, full; /* for poll's stamp */
} Way;
typedef struct {
    uint16_t len; /* of the address; 2: no name */
    char path[108 + 1];
} Name;
typedef struct Pair { /* a connection */
    Spin lock;
    int ends;    /* that are open */
    Way way[2];  /* what end i has written */
    int pid[2];
    uint32_t who[2][2]; /* and the user and group */
    Name name[2];
    struct Pair *next; /* waiting to be accepted (names) */
} Pair;
typedef struct Local { /* a socket */
    int type, refs; /* refs: its file, and those that wait for it to accept them (names) */
    _Atomic(Pair *) pair; /* once it is connected, for good. It is then end `side` */
    int side;
    Node *node; /* its name, or null */
    Name name;
    uint64_t patience[2]; /* ns to read and to write; 0: any time */
    /* one that listens (names): */
    bool listens;
    int pid;
    uint32_t who[2];
    uint32_t backlog, npending;
    Pair *pending, **last;
    WaitQ come, room;
} Local;
static Spin names; /* every Node's `local`, and what is said above */

/* Where a call's bytes are in the program's memory: in one piece, or in several that a list names. */
typedef struct {
    uint64_t at, left, iov, n;
} Where;
static long move(Where *w, uint8_t *k, uint64_t n, bool out)
{
    while (n) {
        uint64_t v[2], c = MIN(n, w->left);
        if (!c) {
            if (!w->n || copy_in(v, w->iov, 16)) return -EFAULT;
            w->at = v[0], w->left = v[1], w->iov += 16, w->n--;
            continue;
        }
        if (out ? copy_out(w->at, k, c) : copy_in(k, w->at, c)) return -EFAULT;
        w->at += c, w->left -= c, k += c, n -= c;
    }
    return 0;
}

static bool reaches(Where w, uint64_t n) /* the program may write to the next n bytes of it, and can now also with a lock held (k.h: copy_out) */
{
    for (uint64_t v[2], c; n; w.left -= c, w.at += c, n -= c) {
        for (; !w.left; w.at = v[0], w.left = v[1], w.iov += 16, w.n--)
            if (!w.n || copy_in(v, w.iov, 16)) return false;
        c = MIN(n, w.left);
        if (!ureach(w.at, c)) return false;
    }
    return true;
}

static void files_drop(File **f, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) file_put(f[i]);
    kfree(f);
}
static void lots_drop(Lot *p)
{
    for (Lot *next; p; p = next) next = p->next, files_drop(p->file, p->nfile), kfree(p);
}
static Pair *pair_new(void)
{
    Pair *p = kzalloc(sizeof *p);
    if (!p) return nullptr;
    p->ends = 2, p->name[0].len = p->name[1].len = 2;
    for (int i = 0; i < 2; i++) p->way[i].last = &p->way[i].first;
    return p;
}
static void shut(Pair *p, int side, bool reading, bool writing) /* lock held */
{
    if (writing) p->way[side].shut = true;
    if (reading) p->way[!side].shut = p->way[!side].deaf = true;
    for (int i = 0; i < 2; i++) wq_wake(&p->way[i].more, ALL), wq_wake(&p->way[i].room, ALL);
}
static void pair_leave(Pair *p, int side)
{
    uint64_t fl = spin_lock(&p->lock);
    Way *in = &p->way[!side];
    Lot *lost = in->first;
    in->first = nullptr, in->last = &in->first, in->bytes = 0;
    shut(p, side, true, true);
    bool last = !--p->ends;
    spin_unlock(&p->lock, fl);
    lots_drop(lost);
    if (last) kfree(p);
    poll_notify();
}

/* `total` bytes, or one packet of them, for the other end. The files' references are taken, whatever comes of it. */
static long put(File *f, Where *w, uint64_t total, uint64_t flags, File **file, uint32_t nfile)
{
    Local *s = f->priv;
    Pair *p = atomic_load(&s->pair);
    bool stream = s->type == STREAM, nonblock = (f->flags & O_NONBLOCK) || (flags & MSG_DONTWAIT);
    uint64_t done = 0, until = s->patience[1] ? poll_deadline(s->patience[1]) : 0, fl;
    long err = !p ? -ENOTCONN : !stream && total > PACKET_MAX ? -EMSGSIZE : 0;
    for (bool first = true; !err && (done < total || (first && !stream)); first = false) {
        Way *out = &p->way[s->side];
        Lot *q = nullptr;
        fl = spin_lock(&p->lock);
        while (!err && !out->deaf && !out->shut && out->bytes >= ROOM) {
            out->full++;
            int why = nonblock ? TIMEDOUT : wq_wait(&out->room, &p->lock, until, ATT_SIG | ATT_KILL);
            if (why != WOKEN) err = why == TIMEDOUT ? -EAGAIN : until ? -EINTR : -ERESTART;
        }
        if (out->deaf || out->shut) err = -EPIPE;
        spin_unlock(&p->lock, fl);
        if (err) break;
        uint32_t n = (uint32_t)(stream ? MIN(total - done, LOT) : total);
        if (!(q = kmalloc(sizeof *q + n))) {
            err = -ENOBUFS;
            break;
        }
        q->next = nullptr, q->file = file, q->nfile = nfile, q->len = n, q->at = 0;
        if ((err = move(w, q->data, n, false))) {
            kfree(q);
            break;
        }
        fl = spin_lock(&p->lock);
        if (out->deaf || out->shut) err = -EPIPE;
        else {
            *out->last = q, out->last = &q->next, out->bytes += n + sizeof *q, out->came++;
            file = nullptr, nfile = 0, done += n;
            wq_wake(&out->more, ALL);
        }
        spin_unlock(&p->lock, fl);
        if (err) kfree(q);
        else poll_notify();
    }
    files_drop(file, nfile);
    Thread *t = this_thread();
    if (err == -EPIPE && !done && !(flags & MSG_NOSIGNAL)) sig_send(t->proc, t->tid, 13 /* SIGPIPE */, nullptr);
    return done ? (long)done : err;
}
/* Up to `total` bytes from the other end; of a packet what does not fit is lost. The files that came with them are the caller's from then on; a
   stream is read no further than the bytes that they came with. A look (MSG_PEEK) says nothing of files. */
static long get(File *f, Where *w, uint64_t total, uint64_t flags, File ***file, uint32_t *nfile, uint32_t *said)
{
    Local *s = f->priv;
    Pair *p = atomic_load(&s->pair);
    bool stream = s->type == STREAM, nonblock = (f->flags & O_NONBLOCK) || (flags & MSG_DONTWAIT), peek = flags & MSG_PEEK, all = (flags & MSG_WAITALL) && !peek;
    uint64_t done = 0, until = s->patience[0] ? poll_deadline(s->patience[0]) : 0;
    long err = 0, whole = -1;
    Lot *read = nullptr;
    Where start = *w;
    *file = nullptr, *nfile = 0;
    if (!p) return -ENOTCONN;
    if (stream && !total) return 0;
    Way *in = &p->way[!s->side];
    uint64_t fl = spin_lock(&p->lock);
    for (Lot **at = &in->first; !err && (stream ? done < total : whole < 0);) {
        Lot *q = *at;
        if (!q) {
            if (in->shut || (done && !all)) break;
            int why = nonblock ? TIMEDOUT : wq_wait(&in->more, &p->lock, until, ATT_SIG | ATT_KILL);
            if (why != WOKEN) err = why == TIMEDOUT ? -EAGAIN : until ? -EINTR : -ERESTART;
            at = &in->first;
            continue;
        }
        uint32_t c = (uint32_t)MIN(total - done, q->len - q->at);
        Where was = *w;
        if (move(w, q->data + q->at, c, true)) { /* (under the lock, as a pipe's) */
            spin_unlock(&p->lock, fl);
            if (!reaches(was, c)) err = -EFAULT;
            fl = spin_lock(&p->lock);
            if (peek) was = start, done = 0, whole = -1; /* (what has been looked at may be gone) */
            *w = was, at = &in->first;
            continue;
        }
        done += c;
        if (!stream) whole = q->len;
        if (peek) {
            at = &q->next;
            continue;
        }
        bool with = q->nfile;
        if (with) *file = q->file, *nfile = q->nfile, q->file = nullptr, q->nfile = 0;
        q->at += c;
        if (!stream || q->at == q->len) {
            if (!(in->first = q->next)) in->last = &in->first;
            in->bytes -= q->len + sizeof *q;
            q->next = read, read = q;
            if (in->bytes < ROOM) wq_wake(&in->room, ALL);
        }
        if (with) break;
    }
    spin_unlock(&p->lock, fl);
    if (read) lots_drop(read), poll_notify();
    if (!stream && whole > (long)done) *said |= MSG_TRUNC;
    if (!stream && whole >= 0 && !err) return flags & MSG_TRUNC ? whole : (long)done;
    return done ? (long)done : err;
}

static long local_read(File *f, uint64_t buf, uint64_t n, uint64_t)
{
    File **file;
    uint32_t nfile, said = 0;
    long r = get(f, &(Where){.at = buf, .left = n}, n, 0, &file, &nfile, &said);
    files_drop(file, nfile);
    return r;
}
static long local_write(File *f, uint64_t buf, uint64_t n, uint64_t) { return put(f, &(Where){.at = buf, .left = n}, n, 0, nullptr, 0); }
static uint32_t local_poll(File *f, uint32_t *stamp)
{
    Local *s = f->priv;
    Pair *p = atomic_load(&s->pair);
    uint32_t m;
    if (!p) {
        uint64_t fl = spin_lock(&names);
        m = !s->listens ? POLLOUT | POLLHUP : s->pending ? POLLIN : 0;
        stamp[0] = s->npending, stamp[1] = 0;
        spin_unlock(&names, fl);
        return m;
    }
    uint64_t fl = spin_lock(&p->lock);
    Way *in = &p->way[!s->side], *out = &p->way[s->side];
    m = (in->first || in->shut ? POLLIN : 0) | (in->shut ? POLLRDHUP : 0) | (in->shut && (out->deaf || out->shut) ? POLLHUP : 0) | (out->bytes < ROOM || out->deaf ? POLLOUT : 0);
    stamp[0] = in->came, stamp[1] = out->full;
    spin_unlock(&p->lock, fl);
    return m;
}
static void unref(Local *s) /* names held */
{
    if (!--s->refs) kfree(s);
}
static void local_close(File *f)
{
    Local *s = f->priv;
    Pair *p = atomic_load(&s->pair), *waiting;
    Node *n = s->node;
    int side = s->side;
    uint64_t fl = spin_lock(&names);
    if (n && n->local == s) n->local = nullptr;
    waiting = s->pending, s->listens = false, s->pending = nullptr;
    wq_wake(&s->room, ALL);
    unref(s);
    spin_unlock(&names, fl);
    if (n) node_put(n);
    if (p) pair_leave(p, side);
    for (Pair *next; waiting; waiting = next) next = waiting->next, pair_leave(waiting, 1);
}
static long local_ioctl(File *f, uint64_t cmd, uint64_t arg)
{
    int v;
    if (cmd != 0x5421) return -ENOTTY; /* FIONBIO */
    if (copy_in(&v, arg, 4)) return -EFAULT;
    f->flags = (f->flags & ~(uint32_t)O_NONBLOCK) | (v ? O_NONBLOCK : 0);
    return 0;
}
const FileOps local_ops = {.read = local_read, .write = local_write, .poll = local_poll, .close = local_close, .ioctl = local_ioctl};

static File *local_new(int type, uint64_t flags, Pair *p, int side) /* p: a connection it is to be an end of; that stays the caller's if there is no memory */
{
    Local *s = kzalloc(sizeof *s);
    File *f = s ? file_new(&local_ops, 2 /* read and write */ | (flags & O_NONBLOCK), nullptr) : nullptr;
    if (!f) return kfree(s), nullptr;
    s->type = type, s->refs = 1, s->last = &s->pending, s->name.len = 2, s->pair = p, s->side = side;
    if (p) s->name = p->name[side];
    f->priv = s;
    return f;
}
static bool kind(int type) { return type == STREAM || type == SEQPACKET; }
long local_open(Proc *p, uint64_t type)
{
    if (!kind(type & 0xf)) return -EPROTONOSUPPORT;
    File *f = local_new(type & 0xf, type, nullptr, 0);
    long r = f ? fd_install(p, f, type & O_CLOEXEC) : -ENOMEM;
    if (f && r < 0) file_put(f);
    return r;
}
long local_pair(Proc *p, uint64_t type, uint64_t ufds)
{
    if (!kind(type & 0xf)) return -EPROTONOSUPPORT;
    Pair *pair = pair_new();
    File *f[2] = {pair ? local_new(type & 0xf, type, pair, 0) : nullptr};
    if (f[0]) f[1] = local_new(type & 0xf, type, pair, 1);
    if (!f[1]) {
        if (f[0]) pair_leave(pair, 1), file_put(f[0]);
        else kfree(pair);
        return -ENOMEM;
    }
    pair->pid[0] = pair->pid[1] = p->pid;
    for (int i = 0; i < 2; i++) pair->who[i][0] = p->cred.euid, pair->who[i][1] = p->cred.egid;
    return fd_install2(p, f, type & O_CLOEXEC, ufds);
}

static long name_in(Name *n, uint64_t uaddr, uint64_t len)
{
    uint16_t family;
    if (len < 2 || len > 2 + sizeof n->path - 1) return -EINVAL;
    memset(n, 0, sizeof *n);
    if (copy_in(&family, uaddr, 2) || copy_in(n->path, uaddr + 2, len - 2)) return -EFAULT;
    n->len = (uint16_t)(2 + MIN(strlen(n->path) + 1, sizeof n->path - 1));
    return family != AF_UNIX || !n->path[0] ? -EINVAL : 0;
}
static long name_out(uint64_t uaddr, uint64_t ulen, const Name *n, bool none /* say nothing at all of an end without a name */)
{
    uint16_t family = AF_UNIX;
    uint32_t len, is = none && n->len == 2 ? 0 : n->len;
    if (!uaddr) return 0;
    if (copy_in(&len, ulen, 4)) return -EFAULT;
    len = MIN(len, is);
    if (copy_out(uaddr, &family, MIN(len, 2)) || (len > 2 && copy_out(uaddr + 2, n->path, len - 2))) return -EFAULT;
    return copy_out(ulen, &is, 4);
}
static long local_bind(Proc *p, Local *s, uint64_t uaddr, uint64_t len)
{
    Name n;
    Node *made;
    long r = name_in(&n, uaddr, len);
    if (r) return r;
    if (s->node || atomic_load(&s->pair)) return -EINVAL;
    if ((r = node_local(p, n.path, true, &made))) return r == -EEXIST ? -EADDRINUSE : r;
    uint64_t fl = spin_lock(&names);
    bool lost = s->node; /* another thread was faster */
    if (!lost) s->node = made, s->name = n, made->local = s;
    spin_unlock(&names, fl);
    if (lost) node_put(made);
    return lost ? -EINVAL : 0;
}
static long local_listen(Proc *p, Local *s, int backlog)
{
    uint64_t fl = spin_lock(&names);
    long r = !s->node || atomic_load(&s->pair) ? -EINVAL : 0;
    if (!r) s->listens = true, s->pid = p->pid, s->who[0] = p->cred.euid, s->who[1] = p->cred.egid, s->backlog = (uint32_t)MAX(MIN(backlog, 4096), 0), wq_wake(&s->room, ALL);
    spin_unlock(&names, fl);
    return r;
}
static long local_connect(Proc *p, File *f, uint64_t uaddr, uint64_t len)
{
    Local *s = f->priv, *l;
    Name name;
    Node *n;
    long r = name_in(&name, uaddr, len);
    if (r || (r = node_local(p, name.path, false, &n))) return r;
    uint64_t until = s->patience[1] ? poll_deadline(s->patience[1]) : 0;
    Pair *pair = pair_new();
    uint64_t fl = spin_lock(&names);
    r = !pair ? -ENOMEM : s->listens ? -EINVAL : 0;
    while (!r) {
        if (atomic_load(&s->pair)) r = -EISCONN;
        else if (!(l = n->local) || !l->listens) r = -ECONNREFUSED;
        else if (l->type != s->type) r = -EPROTOTYPE;
        else if (l->npending <= l->backlog) break;
        else if (f->flags & O_NONBLOCK) r = -EAGAIN;
        else {
            l->refs++;
            int why = wq_wait(&l->room, &names, until, ATT_SIG | ATT_KILL);
            unref(l);
            if (why != WOKEN) r = why == TIMEDOUT ? -EAGAIN : until ? -EINTR : -ERESTART;
        }
    }
    if (!r) {
        pair->who[0][0] = p->cred.euid, pair->who[0][1] = p->cred.egid, memcpy(pair->who[1], l->who, sizeof l->who);
        pair->pid[0] = p->pid, pair->pid[1] = l->pid, pair->name[0] = s->name, pair->name[1] = l->name;
        atomic_store(&s->pair, pair); /* what it writes from now on waits there */
        *l->last = pair, l->last = &pair->next, l->npending++;
        wq_wake(&l->come, 1);
    }
    spin_unlock(&names, fl);
    node_put(n);
    if (r) kfree(pair);
    else poll_notify();
    return r;
}
static long local_accept(Proc *p, File *f, uint64_t uaddr, uint64_t ulen, uint64_t flags)
{
    Local *s = f->priv;
    uint64_t until = s->patience[0] ? poll_deadline(s->patience[0]) : 0, fl = spin_lock(&names);
    long r = s->listens ? 0 : -EINVAL;
    while (!r && !s->pending) {
        int why = f->flags & O_NONBLOCK ? TIMEDOUT : wq_wait(&s->come, &names, until, ATT_SIG | ATT_KILL);
        if (why != WOKEN) r = why == TIMEDOUT ? -EAGAIN : until ? -EINTR : -ERESTART;
    }
    Pair *pair = r ? nullptr : s->pending;
    if (pair) {
        if (!(s->pending = pair->next)) s->last = &s->pending;
        s->npending--, wq_wake(&s->room, ALL);
    }
    spin_unlock(&names, fl);
    if (r) return r;
    Name peer = pair->name[0];
    File *a = local_new(s->type, flags, pair, 1);
    if (!a) return pair_leave(pair, 1), -ENOMEM;
    if ((r = fd_install(p, a, flags & O_CLOEXEC)) < 0) file_put(a);
    else if (name_out(uaddr, ulen, &peer, false)) return -EFAULT; /* (the socket stays: it was accepted) */
    return r;
}

/* The files that a message brings, by the numbers they have here: with a reference each. */
typedef struct {
    uint64_t len;
    int level, type;
} Control;
enum { SOL_SOCKET = 1, SCM_RIGHTS = 1, SCM_CREDENTIALS = 2 };
static long files_in(Proc *p, uint64_t at, uint64_t len, File ***file, uint32_t *nfile)
{
    Control c;
    *file = nullptr, *nfile = 0;
    for (long r = 0; len >= sizeof c; at += UP(c.len, 8), len -= MIN(len, UP(c.len, 8))) {
        if (copy_in(&c, at, sizeof c)) r = -EFAULT;
        else if (c.len < sizeof c || c.len > len || c.level != SOL_SOCKET || (c.type != SCM_RIGHTS && c.type != SCM_CREDENTIALS)) r = -EINVAL;
        uint64_t n = r || c.type != SCM_RIGHTS ? 0 : (c.len - sizeof c) / 4;
        if (n && (*file || n > FILES_MAX)) r = -EINVAL; /* (all in one) */
        else if (n && !(*file = kmalloc(n * sizeof **file))) r = -ENOMEM;
        for (uint64_t i = 0; !r && i < n; i++) {
            int fd;
            File *f = nullptr;
            if (copy_in(&fd, at + sizeof c + 4 * i, 4)) r = -EFAULT;
            else if (!(f = fd_get(p, (uint64_t)fd))) r = -EBADF;
            else if (f->ops == &local_ops) file_put(f), r = -EINVAL;
            else (*file)[(*nfile)++] = f, vfio_given(f);
        }
        if (r) return files_drop(*file, *nfile), r;
    }
    return 0;
}
static uint64_t files_out(Proc *p, uint64_t at, uint64_t len, File **file, uint32_t n, bool cloexec, uint32_t *said) /* how much of `len` it took */
{
    uint64_t fit = len < sizeof(Control) + 4 ? 0 : (len - sizeof(Control)) / 4;
    uint32_t k = 0;
    for (; k < n && k < fit; k++) {
        long fd = fd_install(p, file[k], cloexec);
        int v = (int)fd;
        if (fd < 0) break;
        if (copy_out(at + sizeof(Control) + 4 * k, &v, 4)) {
            fd_drop(p, (uint64_t)fd), file[k] = nullptr;
            break;
        }
        file[k] = nullptr;
    }
    if (k < n) *said |= MSG_CTRUNC;
    for (uint32_t i = 0; i < n; i++)
        if (file[i]) file_put(file[i]);
    kfree(file);
    Control c = {sizeof c + 4ull * k, SOL_SOCKET, SCM_RIGHTS};
    return !k || copy_out(at, &c, sizeof c) ? 0 : MIN(UP(c.len, 8), len);
}
typedef struct {
    uint64_t name;
    uint32_t namelen, pad;
    uint64_t iov, iovlen, control, controllen;
    uint32_t flags;
} Msg;
static long local_msg(Proc *p, File *f, uint64_t umsg, uint64_t flags, bool send)
{
    Msg m;
    uint64_t total = 0, v[2];
    uint32_t nfile, said = 0;
    File **file;
    if (copy_in(&m, umsg, sizeof m)) return -EFAULT;
    if (m.iovlen > 1024) return -EMSGSIZE;
    for (uint64_t i = 0; i < m.iovlen; i++) {
        if (copy_in(v, m.iov + 16 * i, 16)) return -EFAULT;
        if (v[1] > 1ull << 40) return -EINVAL;
        total += v[1];
    }
    Where w = {.iov = m.iov, .n = m.iovlen};
    long r = send ? files_in(p, m.control, m.controllen, &file, &nfile) : 0;
    if (r) return r;
    if (send) return put(f, &w, total, flags, file, nfile);
    if ((r = get(f, &w, total, flags, &file, &nfile, &said)) < 0) return r;
    m.controllen = nfile ? files_out(p, m.control, m.controllen, file, nfile, flags & MSG_CMSG_CLOEXEC, &said) : 0;
    Pair *pair = atomic_load(&((Local *)f->priv)->pair);
    if (m.name && name_out(m.name, umsg + 8, &pair->name[!((Local *)f->priv)->side], true)) return -EFAULT;
    return copy_out(umsg + 40, &m.controllen, 8) || copy_out(umsg + 48, &said, 4) ? -EFAULT : r;
}
static long local_option(Local *s, bool set, uint64_t level, uint64_t name, uint64_t uval, uint64_t ulen)
{
    enum { TYPE_ = 3, PEERCRED = 17, RCVTIMEO = 20, SNDTIMEO = 21, ACCEPTCONN = 30, DOMAIN = 39 };
    Pair *p = atomic_load(&s->pair);
    uint64_t *t = level != SOL_SOCKET ? nullptr : name == RCVTIMEO ? &s->patience[0] : name == SNDTIMEO ? &s->patience[1] : nullptr, v[2] = {0};
    uint32_t len, n = t ? 16 : 4;
    if (set && t) {
        if (ulen < 16) return -EINVAL;
        if (copy_in(v, uval, 16)) return -EFAULT;
        if (v[1] >= 1000000) return -EDOM;
        return *t = (long)v[0] < 0 || v[0] > 1ull << 32 ? 0 : v[0] * 1000000000 + v[1] * 1000, 0;
    }
    if (set) return 0; /* as for the other kinds of socket */
    if (copy_in(&len, ulen, 4)) return -EFAULT;
    if (t) v[0] = *t / 1000000000, v[1] = *t % 1000000000 / 1000;
    if (level == SOL_SOCKET && name == PEERCRED) v[0] = p ? (uint32_t)p->pid[!s->side] | (uint64_t)p->who[!s->side][0] << 32 : 0, v[1] = p ? p->who[!s->side][1] : 0, n = 12;
    if (level == SOL_SOCKET && name == PEERCRED && !p) v[0] = 0xffffffff00000000, v[1] = 0xffffffff;
    if (level == SOL_SOCKET && name == TYPE_) v[0] = (uint32_t)s->type;
    if (level == SOL_SOCKET && name == ACCEPTCONN) v[0] = s->listens;
    if (level == SOL_SOCKET && name == DOMAIN) v[0] = AF_UNIX;
    n = MIN(n, len);
    return copy_out(uval, v, n) || copy_out(ulen, &n, 4) ? -EFAULT : 0;
}
long local_call(Proc *p, File *f, uint64_t nr, const uint64_t a[6]) /* what sock.c has found to be about one of these */
{
    Local *s = f->priv;
    Pair *pair = atomic_load(&s->pair);
    File **file;
    uint32_t nfile, said = 0;
    long r;
    switch (nr) {
    case 42: return local_connect(p, f, a[1], a[2]);
    case 43: case 288: return local_accept(p, f, a[1], a[2], nr == 288 ? a[3] : 0);
    case 44: return put(f, &(Where){.at = a[1], .left = a[2]}, a[2], a[3], nullptr, 0); /* sendto */
    case 45: /* recvfrom */
        if ((r = get(f, &(Where){.at = a[1], .left = a[2]}, a[2], a[3], &file, &nfile, &said)) < 0) return r;
        files_drop(file, nfile);
        return a[4] && name_out(a[4], a[5], &pair->name[!s->side], true) ? -EFAULT : r;
    case 46: case 47: return local_msg(p, f, a[1], a[2], nr == 46);
    case 48: /* shutdown */
        if (a[1] > 2) return -EINVAL;
        if (!pair) return -ENOTCONN;
        uint64_t fl = spin_lock(&pair->lock);
        shut(pair, s->side, a[1] != 1, a[1] != 0);
        spin_unlock(&pair->lock, fl);
        poll_notify();
        return 0;
    case 49: return local_bind(p, s, a[1], a[2]);
    case 50: return local_listen(p, s, (int)a[1]);
    case 51: return name_out(a[1], a[2], pair ? &pair->name[s->side] : &s->name, false);
    case 52: return pair ? name_out(a[1], a[2], &pair->name[!s->side], false) : -ENOTCONN;
    case 54: return local_option(s, true, a[1], a[2], a[3], a[4]);
    case 55: return local_option(s, false, a[1], a[2], a[3], a[4]);
    }
    return -ENOSYS;
}
