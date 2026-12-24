/* Locks on files, which hold back nobody but others who ask for one. Of two kinds that know nothing of each other: flock(2)'s, on all of a file, had by an
   open file, with all numbers for it wherever they went; and fcntl(2)'s, on some of its bytes, had by a process and gone as soon as that closes any
   number it has for the file, or (F_OFD_SETLK) by an open file, too. */
#include "fs.h"

typedef struct Lock {
    struct Lock *next;
    const void *owner; /* a File, or a process's Files */
    uint64_t from, to; /* both locked */
    int pid;           /* the process's, or -1 */
    bool flock, write;
} Lock;
typedef struct Waiter { /* a process that waits for fcntl's kind */
    struct Waiter *next;
    const void *owner, *for_whom;
} Waiter;
enum { READ, WRITE, NONE, /* fcntl's numbers */ END = 0x7fffffffffffffff };
static Spin spin; /* every node's locks, and: */
static WaitQ freed;
static Waiter *waiters;

static Lock *against(Node *n, const Lock *w) /* who has it: the first, by where it is */
{
    Lock *first = nullptr;
    for (Lock *l = atomic_load(&n->locks); l; l = l->next)
        if (l->flock == w->flock && l->owner != w->owner && l->from <= w->to && w->from <= l->to && (l->write || w->write) && (!first || l->from < first->from)) first = l;
    return first;
}
static bool would_never(const void *owner, const void *for_whom) /* it waits for somebody who waits for it */
{
    for (int i = 0; i < 64; i++) {
        Waiter *w = waiters;
        if (for_whom == owner) return true;
        while (w && w->owner != for_whom) w = w->next;
        if (!w) return false;
        for_whom = w->for_whom;
    }
    return false;
}
/* What w's owner has of that kind from w->from to w->to is from now on w, or nothing. spare: for the piece that is left of one behind it. */
static void change(Node *n, Lock *w, Lock **spare, bool none)
{
    Lock *all = atomic_load(&n->locks), **pp = &all, *l;
    while ((l = *pp)) {
        bool same = !none && l->write == w->write; /* then they become one, also if they only touch */
        if (l->flock != w->flock || l->owner != w->owner || l->from > w->to + same || w->from > l->to + same) {
            pp = &l->next;
            continue;
        }
        if (same) w->from = MIN(w->from, l->from), w->to = MAX(w->to, l->to);
        else if (l->from < w->from && l->to > w->to) {
            Lock *rest = *spare;
            *spare = nullptr;
            *rest = *l, rest->from = w->to + 1, l->to = w->from - 1, l->next = rest;
            pp = &rest->next;
            continue;
        } else if (l->from < w->from || l->to > w->to) {
            *(l->from < w->from ? &l->to : &l->from) = l->from < w->from ? w->from - 1 : w->to + 1;
            pp = &l->next;
            continue;
        }
        *pp = l->next, kfree(l);
    }
    if (!none) w->next = all, all = w;
    atomic_store(&n->locks, all);
    wq_wake(&freed, ALL);
}
static long set(Node *n, const Lock *as, bool none, bool wait)
{
    Lock *w = kmalloc(sizeof *w), *spare = kmalloc(sizeof *spare), *l;
    long r = w && spare ? 0 : -ENOLCK;
    if (!r) *w = *as;
    uint64_t f = spin_lock(&spin);
    if (!r && w->flock && !none) { /* what it had goes first, whatever comes then; the same once more is nothing */
        for (l = atomic_load(&n->locks); l && !(l->flock && l->owner == w->owner); l = l->next) {}
        if (l && l->write != w->write) change(n, w, &spare, true);
    }
    while (!r && !none && (l = against(n, w))) {
        Waiter me = {waiters, w->owner, l->owner}, **pp = &waiters;
        if (!wait) r = -EAGAIN;
        else if (!w->flock && w->pid != -1 && would_never(w->owner, l->owner)) r = -EDEADLK;
        else {
            if (!w->flock) waiters = &me;
            if (wq_wait(&freed, &spin, 0, ATT_SIG | ATT_KILL) == INTERRUPTED) r = -ERESTART;
            if (w->flock) continue;
            while (*pp != &me) pp = &(*pp)->next;
            *pp = me.next;
        }
    }
    if (!r) change(n, w, &spare, none);
    spin_unlock(&spin, f);
    if (r || none) kfree(w);
    kfree(spare);
    return r;
}
static Node *node_of(File *f) /* whose locks are asked for; null: no memory */
{
    if (f->node) return f->node;
    Node *n = atomic_load(&f->held), *new = n ? nullptr : node_new(S_IFREG, nullptr);
    if (new && atomic_compare_exchange_strong(&f->held, &n, new)) return new;
    if (new) node_put(new);
    return n;
}
void locks_drop(File *file, const void *owner) /* the owner has closed it: a File all numbers, a process one */
{
    Node *n = file->node ? file->node : atomic_load(&file->held);
    if (!n || !atomic_load(&n->locks)) return;
    uint64_t f = spin_lock(&spin);
    change(n, &(Lock){.owner = owner, .to = END, .flock = true}, nullptr, true);
    change(n, &(Lock){.owner = owner, .to = END}, nullptr, true);
    spin_unlock(&spin, f);
}

long sys_flock(Proc *p, uint64_t fd, uint64_t how)
{
    enum { SHARED = 1, EXCLUSIVE = 2, NOWAIT = 4, UNLOCK = 8 };
    uint64_t what = how & ~(uint64_t)NOWAIT;
    File *f = fd_get(p, fd);
    long r = !f ? -EBADF : what != SHARED && what != EXCLUSIVE && what != UNLOCK ? -EINVAL : !node_of(f) ? -ENOMEM : 0;
    if (!r) r = set(node_of(f), &(Lock){.owner = f, .to = END, .pid = -1, .flock = true, .write = what == EXCLUSIVE}, what == UNLOCK, !(how & NOWAIT));
    if (f) file_put(f);
    return r;
}
typedef struct {
    int16_t type, whence;
    int64_t start, len;
    int pid;
} Flock;
long locks_fcntl(Proc *p, File *f, uint64_t fd, uint64_t cmd, uint64_t arg)
{
    enum { GET = 5, SET, SETW, OFD = 31 /* the same three */ };
    bool ofd = cmd >= OFD + GET;
    Flock q;
    Node *n = node_of(f);
    if (ofd) cmd -= OFD;
    if (copy_in(&q, arg, sizeof q)) return -EFAULT;
    if (!n) return -ENOMEM;
    if (q.type < READ || q.type > NONE || q.whence < 0 || q.whence > 2 || (ofd && q.pid)) return -EINVAL;
    uint32_t acc = f->flags & 3;
    if (cmd != GET && ((q.type == READ && acc == 1) || (q.type == WRITE && acc == 0))) return -EBADF;
    int64_t base = q.whence == 1 ? (int64_t)f->off : q.whence == 2 ? (int64_t)n->size : 0, from, to;
    if (__builtin_add_overflow(base, q.start, &from)) return -EOVERFLOW;
    if (from < 0 || (q.len < 0 && from + q.len < 0)) return -EINVAL;
    if (q.len > 0 && __builtin_add_overflow(from, q.len - 1, &to)) return -EOVERFLOW;
    if (q.len < 0) to = from - 1, from += q.len;
    if (!q.len) to = END;
    const void *owner = ofd ? (const void *)f : p->files;
    Lock w = {.owner = owner, .from = (uint64_t)from, .to = (uint64_t)to, .pid = ofd ? -1 : p->pid, .write = q.type == WRITE};
    if (cmd == GET) {
        if (q.type == NONE) return -EINVAL;
        uint64_t fl = spin_lock(&spin);
        Lock *l = against(n, &w);
        if (l) q = (Flock){l->write ? WRITE : READ, 0, (int64_t)l->from, l->to == END ? 0 : (int64_t)(l->to - l->from + 1), l->pid};
        else q.type = NONE;
        spin_unlock(&spin, fl);
        if (q.type != NONE && q.pid > 0) q.pid = pid_said(q.pid);
        return copy_out(arg, &q, sizeof q);
    }
    long r = set(n, &w, q.type == NONE, cmd == SETW);
    if (!r && !ofd && q.type != NONE) { /* another thread may have closed it meanwhile, and nobody would take the lock away */
        File *now = fd_get(p, fd);
        if (now != f) locks_drop(f, owner);
        if (now) file_put(now);
        if (now != f) r = -EBADF;
    }
    return r;
}
