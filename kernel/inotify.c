/* inotify: an open file that says what happens to others. A watch is on a node; one on a directory also hears of what is done to the files in it, under
   their names. What happens is told where it is done (fs.c), and costs next to nothing where nobody listens: a node knows whether anybody does
   (`heard`), and whether the directory that it is in is listened to (`overheard`). */
#include "fs.h"

typedef struct Note {
    struct Note *next;
    int32_t wd;
    uint32_t mask, cookie, len; /* len: of the name, with zeroes up to a multiple of 16 */
    char name[];
} Note;
typedef struct Inotify {
    Note *first, **last;
    int n, next_wd;
    uint32_t came;
    WaitQ wait;
    struct Heard *watches;
} Inotify;
struct Heard {
    struct Heard *next, **prev;   /* the node's */
    struct Heard *inext, **iprev; /* the file's */
    Inotify *to; /* or, for F_NOTIFY, null, and */
    File *f;     /* the open directory (no reference: it goes with that), whose owner gets a signal */
    const Node *n;
    int wd;
    uint32_t mask;
};
typedef struct Heard Heard;
static Spin lock; /* all of it */
static Heard *dnotes; /* F_NOTIFY's, by `inext` */
enum { MOST = 16384, O_NONBLOCK = 0x800, O_CLOEXEC = 0x80000 };

static void queue(Inotify *i, int wd, uint32_t mask, uint32_t cookie, const char *name, size_t len) /* lock held */
{
    if (i->n > MOST) return;
    if (i->n == MOST) wd = -1, mask = IN_Q_OVERFLOW, cookie = 0, name = nullptr;
    uint32_t room = name ? (uint32_t)UP(len + 1, 16) : 0;
    Note *l = i->n ? (Note *)(void *)((char *)i->last - offsetof(Note, next)) : nullptr;
    if (l && l->wd == wd && l->mask == mask && l->cookie == cookie && l->len == room && (!room || (!memcmp(l->name, name, len) && !l->name[len]))) return; /* the same again */
    Note *n = kzalloc(sizeof *n + room);
    if (!n) return;
    n->wd = wd, n->mask = mask, n->cookie = cookie, n->len = room;
    if (name) memcpy(n->name, name, len);
    *i->last = n, i->last = &n->next, i->n++, i->came++;
    wq_wake(&i->wait, ALL);
}
static void drop(Heard *w) /* lock held */
{
    if ((*w->prev = w->next)) w->next->prev = w->prev;
    if ((*w->iprev = w->inext)) w->inext->iprev = w->iprev;
    kfree(w);
}
void inotify_tell(Node *n, uint32_t mask, uint32_t cookie, const char *name, size_t len)
{
    if (!n->heard) return;
    bool any = false;
    File *tell[8];
    int k = 0;
    uint64_t f = spin_lock(&lock);
    for (Heard *w = n->heard, *next; w; w = next) {
        next = w->next;
        if (!(w->mask & mask & (IN_ALL | IN_RENAMED))) continue;
        if (!w->to) { /* only of what is done to what is in the directory */
            if ((!name && !(mask & IN_ATTRIB)) || k == (int)countof(tell)) continue;
            atomic_fetch_add(&w->f->refs, 1), tell[k++] = w->f;
            if (w->mask & IN_ONESHOT) drop(w);
            continue;
        }
        any = true, queue(w->to, w->wd, mask & ~IN_RENAMED, cookie, name, len);
        if (w->mask & IN_ONESHOT) queue(w->to, w->wd, IN_IGNORED, 0, nullptr, 0), drop(w);
    }
    spin_unlock(&lock, f);
    for (int i = 0; i < k; i++) sigio_tell(tell[i], 3 /* POLL_MSG */), file_put(tell[i]);
    if (any) poll_notify();
}
void inotify_file(Node *n, uint32_t mask)
{
    if (TYPE(n) == S_IFDIR) mask |= IN_ISDIR;
    if (!n->overheard) return inotify_tell(n, mask, 0, nullptr, 0);
    mutex_lock(&tree);
    Ent *e = n->parent && n->parent->heard ? n->parent->ents : nullptr;
    while (e && e->node != n) e = e->next;
    if (e) inotify_tell(n->parent, mask, 0, e->name, e->len); /* (the directory first, as on Linux) */
    mutex_unlock(&tree);
    inotify_tell(n, mask, 0, nullptr, 0);
}
void inotify_gone(Node *n) /* its last reference went */
{
    uint64_t f = spin_lock(&lock);
    for (Heard *w; (w = n->heard);) {
        if (!w->to) {
            drop(w);
            continue;
        }
        if (n->vol && n->vol->loading) queue(w->to, w->wd, IN_UNMOUNT, 0, nullptr, 0); /* (it is there still, on a disk that nobody has mounted) */
        else if (w->mask & IN_DELETE_SELF) queue(w->to, w->wd, IN_DELETE_SELF, 0, nullptr, 0);
        queue(w->to, w->wd, IN_IGNORED, 0, nullptr, 0), drop(w);
    }
    spin_unlock(&lock, f);
    poll_notify();
}

static long read(File *f, uint64_t buf, uint64_t n, uint64_t)
{
    Inotify *i = f->priv;
    uint64_t done = 0;
    long r = 0;
    while (!r) {
        uint64_t fl = spin_lock(&lock);
        while (!i->first && !done && !(f->flags & O_NONBLOCK) && !r)
            if (wq_wait(&i->wait, &lock, 0, ATT_SIG | ATT_KILL) == INTERRUPTED) r = -ERESTART;
        Note *x = r ? nullptr : i->first;
        if (!x && !r) r = done ? 1 : -EAGAIN;
        if (x && n - done < 16 + x->len) r = done ? 1 : -EINVAL, x = nullptr;
        if (x) {
            if (!(i->first = x->next)) i->last = &i->first;
            i->n--;
        }
        spin_unlock(&lock, fl);
        if (!x) break;
        if (copy_out(buf + done, &x->wd, 16 + x->len)) r = -EFAULT;
        else done += 16 + x->len;
        kfree(x);
    }
    return done ? (long)done : r;
}
static uint32_t poll(File *f, uint32_t *stamp)
{
    Inotify *i = f->priv;
    uint64_t fl = spin_lock(&lock);
    uint32_t m = i->first ? POLLIN : 0;
    stamp[0] = i->came, stamp[1] = 0;
    spin_unlock(&lock, fl);
    return m;
}
static long ioctl(File *f, uint64_t cmd, uint64_t arg)
{
    if (cmd != 0x541b /* FIONREAD */) return -ENOTTY;
    int n = 0;
    uint64_t fl = spin_lock(&lock);
    for (Note *x = ((Inotify *)f->priv)->first; x; x = x->next) n += 16 + (int)x->len;
    spin_unlock(&lock, fl);
    return copy_out(arg, &n, 4);
}
static void close(File *f)
{
    Inotify *i = f->priv;
    uint64_t fl = spin_lock(&lock);
    while (i->watches) drop(i->watches);
    spin_unlock(&lock, fl);
    for (Note *x; (x = i->first);) i->first = x->next, kfree(x);
    kfree(i);
}
static const FileOps ops = {.name = "inotify", .read = read, .poll = poll, .ioctl = ioctl, .close = close};

size_t inotify_text(File *f, char *to, size_t cap) /* what /proc/PID/fdinfo says of its watches */
{
    size_t n = 0;
    *to = 0;
    if (f->ops != &ops) return 0;
    uint64_t fl = spin_lock(&lock);
    for (const Heard *w = ((Inotify *)f->priv)->watches; w && n + 100 < cap; w = w->inext)
        n += (size_t)ksnprintf(to + n, cap - n, "inotify wd:%x ino:%lx sdev:%x mask:%x ignored_mask:0\n", w->wd, w->n->ino, w->n->dev, w->mask & (IN_ALL | IN_EXCL_UNLINK | IN_ONESHOT));
    spin_unlock(&lock, fl);
    return n;
}
long inotify_make(Proc *p, uint32_t flags)
{
    if (flags & ~(uint32_t)(O_NONBLOCK | O_CLOEXEC)) return -EINVAL;
    Inotify *i = kzalloc(sizeof *i);
    if (i) i->last = &i->first, i->next_wd = 1;
    return fd_make(p, &ops, i, flags);
}
long inotify_watch(File *f, Node *n, uint32_t mask)
{
    if (f->ops != &ops || !(mask & IN_ALL)) return -EINVAL;
    Inotify *i = f->priv;
    Heard *new = kzalloc(sizeof *new);
    long r = 0;
    if (!new) return -ENOMEM;
    if (TYPE(n) == S_IFDIR) { /* what is in it, and (ent_attach) what comes, says so to it */
        mutex_lock(&tree);
        for (Ent *e = n->ents; e; e = e->next) e->node->overheard = true;
    }
    uint64_t fl = spin_lock(&lock);
    Heard *w = n->heard;
    while (w && w->to != i) w = w->next;
    if (w && (mask & IN_MASK_CREATE)) r = -EEXIST;
    else if (w) w->mask = (mask & IN_MASK_ADD ? w->mask : 0) | mask, r = w->wd;
    else {
        w = new, new = nullptr;
        w->to = i, w->n = n, w->wd = i->next_wd++, w->mask = mask, r = w->wd;
        if ((w->next = n->heard)) w->next->prev = &w->next;
        if ((w->inext = i->watches)) w->inext->iprev = &w->inext;
        w->prev = &n->heard, n->heard = w, w->iprev = &i->watches, i->watches = w;
    }
    spin_unlock(&lock, fl);
    if (TYPE(n) == S_IFDIR) mutex_unlock(&tree);
    kfree(new);
    return r;
}
void dnotify_gone(File *f)
{
    uint64_t fl = spin_lock(&lock);
    for (Heard *w = dnotes, *next; w; w = next) {
        next = w->inext;
        if (w->f == f) drop(w);
    }
    spin_unlock(&lock, fl);
}
long dnotify(File *f, int fd, uint32_t what)
{
    static const uint32_t is[6] = {IN_ACCESS, IN_MODIFY, IN_CREATE | IN_MOVED_TO, IN_DELETE | IN_MOVED_FROM, IN_RENAMED, IN_ATTRIB};
    Node *n = f->node;
    uint32_t mask = what & 1u << 31 ? 0 : IN_ONESHOT;
    if (!n || TYPE(n) != S_IFDIR) return -ENOTDIR;
    for (int i = 0; i < 6; i++)
        if (what >> i & 1) mask |= is[i];
    if (!(mask & (IN_ALL | IN_RENAMED))) return dnotify_gone(f), 0;
    Heard *new = kzalloc(sizeof *new);
    if (!new || sigio_mine(f, fd)) return kfree(new), -ENOMEM;
    mutex_lock(&tree);
    for (Ent *e = n->ents; e; e = e->next) e->node->overheard = true;
    uint64_t fl = spin_lock(&lock);
    Heard *w = n->heard;
    while (w && w->f != f) w = w->next;
    if (w) w->mask = ((w->mask | mask) & ~IN_ONESHOT) | (w->mask & mask & IN_ONESHOT);
    else {
        w = new, new = nullptr, w->f = f, w->n = n, w->mask = mask;
        if ((w->next = n->heard)) w->next->prev = &w->next;
        if ((w->inext = dnotes)) w->inext->iprev = &w->inext;
        w->prev = &n->heard, n->heard = w, w->iprev = &dnotes, dnotes = w;
    }
    spin_unlock(&lock, fl);
    mutex_unlock(&tree);
    kfree(new);
    return 0;
}
long inotify_unwatch(File *f, int wd)
{
    if (f->ops != &ops) return -EINVAL;
    Inotify *i = f->priv;
    uint64_t fl = spin_lock(&lock);
    Heard *w = i->watches;
    while (w && w->wd != wd) w = w->inext;
    if (w) queue(i, wd, IN_IGNORED, 0, nullptr, 0), drop(w);
    spin_unlock(&lock, fl);
    if (w) poll_notify();
    return w ? 0 : -EINVAL;
}
