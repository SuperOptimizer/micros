/* What programs share by a number and not by a file: System V's shared memory, semaphores and messages (ipcs lists them), and POSIX's queues of messages,
   which are files of a file system of their own (mqueue). A namespace has all of that for itself.

   Shared memory is a file in memory that has no name; who has it attached has mapped it, and each address space keeps a list of where (Space.shms), so
   that it is known how many there are, and the last to go takes what has been removed along. */
#include "fs.h"

enum { CREAT = 01000, EXCL = 02000, NOWAIT = 04000, UNDO = 0x1000, RMID = 0, SET = 1, STAT = 2, INFO = 3, CAP_IPC_OWNER = 15, SLOTS = 4096 };
enum { SEMS = 32000, OPS = 500, SEM_TOP = 32767, MSG_BIG = 8192, QBYTES = 16384 };
typedef struct {
    atomic_int refs;
    int id, key;
    uint32_t uid, gid, cuid, cgid, mode;
    bool gone; /* removed: only who has it already has it still */
} Obj;
typedef struct Shm {
    Obj o;
    IpcNs *ns; /* whose table it is in, or null */
    Node *n;
    uint64_t size, atime, dtime, ctime;
    int cpid, lpid;
    uint32_t nattch;
} Shm;
typedef struct ShmAt {
    struct ShmAt *next;
    uint64_t base, start, end; /* base: where the whole began */
    Shm *m;
} ShmAt;
typedef struct Undone { /* what a process's end does to the semaphores of a set */
    struct Undone *next, *also; /* of the process, of the set */
    struct Sem *sem; /* null: that is no more */
    Proc *p;
    int16_t adj[];
} Undone;
typedef struct Sem {
    Obj o;
    uint32_t n;
    uint64_t otime, ctime;
    WaitQ wait;
    Undone *undo;
    struct {
        int val, pid, more, zero; /* so many wait that it be more, or 0 */
    } v[];
} Sem;
typedef struct Letter {
    struct Letter *next;
    long type; /* a POSIX one's: its priority */
    size_t n;
    uint8_t data[];
} Letter;
typedef struct {
    Obj o;
    Letter *head, **tail;
    uint64_t stime, rtime, ctime, bytes, count, most;
    int spid, rpid;
    WaitQ wait;
} Queue;
typedef struct {
    Obj *v[SLOTS];
    uint32_t used, seq;
} Table;
enum { SHM, SEM, MSG, KINDS };
struct IpcNs {
    Ns ns;
    Table *t[KINDS];
    Super *mq;
};
const size_t ipc_size = sizeof(IpcNs);
IpcNs ipc0 = {.ns = {.refs = 1, .kind = NS_IPC, .ino = 0xefffffff, .user = &user0}};
static Spin lock; /* all of it */
static uint64_t secs(void) { return wall_ns() / 1000000000; }
static int me(void) { return this_thread()->proc->pid; }

static void obj_put(Obj *o, int kind)
{
    if (atomic_fetch_sub(&o->refs, 1) != 1) return;
    if (kind == SHM) node_put(((Shm *)o)->n);
    for (Letter *m = kind == MSG ? ((Queue *)o)->head : nullptr, *n; m; m = n) n = m->next, kfree(m);
    kfree(o);
}
static bool mine(const Obj *o) { uint32_t u = this_thread()->proc->cred.euid; return u == o->uid || u == o->cuid; }
static bool of_mine(uint32_t gid) { const Cred *c = &this_thread()->proc->cred; return gid == c->egid || in_group(gid); }
static long may(const IpcNs *ns, const Obj *o, uint32_t want /* 4 read, 2 write */)
{
    uint32_t has = o->mode >> (mine(o) ? 6 : of_mine(o->gid) || of_mine(o->cgid) ? 3 : 0);
    return !(want & ~has & 7) || can_in(ns->ns.user, CAP_IPC_OWNER) ? 0 : -EACCES;
}
static Obj *find(IpcNs *ns, int kind, int id, long *err) /* (lock) */
{
    Obj *o = id < 0 || !ns->t[kind] ? nullptr : ns->t[kind]->v[id % SLOTS];
    *err = !o ? -EINVAL : o->id != id ? -EIDRM : 0;
    return *err ? nullptr : o;
}
static void taken_out(IpcNs *ns, int kind, Obj *o) /* (lock) nobody finds it any more; the table's reference is the caller's now */
{
    ns->t[kind]->v[o->id % SLOTS] = nullptr, ns->t[kind]->used--, o->gone = true;
}
/* shmget and its like: what goes by that key, or `new`, which is taken either way. fits: what is there will do. A new one's number says its place, and how many there were before. */
static long get(IpcNs *ns, int kind, int key, uint64_t flags, Obj *new, long (*fits)(const Obj *, uint64_t), uint64_t arg, long err /* why there is no `new` */)
{
    const Cred *c = &this_thread()->proc->cred;
    Table *made = ns->t[kind] ? nullptr : kzalloc(sizeof *made);
    long r = -ENOENT;
    uint64_t f = spin_lock(&lock);
    if (!ns->t[kind]) ns->t[kind] = made, made = nullptr;
    Table *t = ns->t[kind];
    int slot = -1;
    for (int i = 0; t && i < SLOTS && r == -ENOENT; i++) {
        Obj *o = t->v[i];
        if (!o) {
            if (slot < 0) slot = i;
            continue;
        }
        if (!key || o->key != key) continue;
        r = (flags & (CREAT | EXCL)) == (CREAT | EXCL) ? -EEXIST : fits(o, arg);
        if (!r) r = may(ns, o, (uint32_t)(flags >> 6 | flags >> 3 | flags) & 6);
        if (!r) r = o->id;
    }
    if (r == -ENOENT && (!key || (flags & CREAT))) {
        if (!t || !new) r = !t || !err ? -ENOMEM : err;
        else if (slot < 0) r = -ENOSPC;
        else {
            *new = (Obj){1, (int)(t->seq++ % 0x7ffff * SLOTS) + slot, key, c->euid, c->egid, c->euid, c->egid, (uint32_t)flags & 0777, false};
            if (kind == SHM) ((Shm *)new)->ns = ns;
            t->v[slot] = new, t->used++, r = new->id, new = nullptr;
        }
    }
    spin_unlock(&lock, f);
    kfree(made);
    if (new) new->refs = 1, obj_put(new, kind);
    return r;
}
typedef struct { /* struct ipc64_perm */
    int key;
    uint32_t uid, gid, cuid, cgid, mode;
    uint16_t seq, pad;
    uint32_t pad2;
    uint64_t unused[2];
} Perm;
static Perm perm(const Obj *o) { return (Perm){o->key, uid_said(o->uid), gid_said(o->gid), uid_said(o->cuid), gid_said(o->cgid), o->mode, (uint16_t)(o->id / SLOTS), 0, 0, {0, 0}}; }
static long set_perm(const IpcNs *ns, Obj *o, const Perm *p) /* (lock) IPC_SET */
{
    if (!mine(o) && !can_in(ns->ns.user, CAP_SYS_ADMIN)) return -EPERM;
    uint32_t u = id_in(user_here(), 0, p->uid), g = id_in(user_here(), 1, p->gid);
    if (u == ~0u || g == ~0u) return -EINVAL;
    o->uid = u, o->gid = g, o->mode = (o->mode & ~0777u) | (p->mode & 0777);
    return 0;
}
static Obj *listed(IpcNs *ns, int kind, int at, long *err) /* (lock) by its place, as those ask who list them all */
{
    Obj *o = at >= 0 && at < SLOTS && ns->t[kind] ? ns->t[kind]->v[at] : nullptr;
    *err = o ? 0 : -EINVAL;
    return o;
}
static int highest(IpcNs *ns, int kind)
{
    int r = 0;
    for (int i = 0; ns->t[kind] && i < SLOTS; i++)
        if (ns->t[kind]->v[i]) r = i;
    return r;
}

/* ---- shared memory ---- */

static long shm_fits(const Obj *o, uint64_t size) { return size > ((const Shm *)o)->size ? -EINVAL : 0; }
static long sys_shmget(IpcNs *ns, int key, uint64_t size, uint64_t flags)
{
    Shm *m = nullptr;
    long err = size && size <= pmm_total_bytes() ? 0 : size ? -ENOMEM : -EINVAL;
    if (!err && (!key || (flags & CREAT)) && (m = kzalloc(sizeof *m))) {
        if (!(m->n = node_new(S_IFREG | 0777, nullptr))) kfree(m), m = nullptr;
        else m->n->unnamed = true, m->n->size = UP(size, PAGE), m->size = size, m->ctime = secs(), m->cpid = me();
    }
    return get(ns, SHM, key, flags, (Obj *)m, shm_fits, size, err);
}
static void detach(Shm *m)
{
    uint64_t f = spin_lock(&lock);
    m->nattch--, m->dtime = secs(), m->lpid = this_thread()->proc ? me() : 0;
    bool last = m->o.gone && !m->nattch;
    if (last && m->ns) taken_out(m->ns, SHM, &m->o), m->ns = nullptr;
    spin_unlock(&lock, f);
    if (last) obj_put(&m->o, SHM); /* (the table's: it was left for whoever is the last) */
    obj_put(&m->o, SHM);
}
static void attach(Shm *m) /* (lock) */
{
    atomic_fetch_add(&m->o.refs, 1), m->nattch++, m->atime = secs(), m->lpid = me();
}
void shm_drop(Space *s, uint64_t start, uint64_t end) /* (s->lock) nothing is mapped there any more */
{
    for (ShmAt **at = &s->shms, *a; (a = *at);) {
        if (a->end <= start || end <= a->start) at = &a->next;
        else if (start <= a->start && end >= a->end) *at = a->next, detach(a->m), kfree(a);
        else {
            if (start <= a->start) a->start = end;
            else if (end >= a->end) a->end = start; /* (a hole in the middle changes nothing) */
            at = &a->next;
        }
    }
}
bool shm_fork(Space *to, const Space *from) /* (from->lock) */
{
    for (const ShmAt *a = from->shms; a; a = a->next) {
        bool not = false;
        for (const Vma *v = from->unforked; v; v = v->next) not |= v->start <= a->start && v->end >= a->end;
        if (not) continue;
        ShmAt *b = kmalloc(sizeof *b);
        if (!b) return false;
        *b = *a, b->next = to->shms, to->shms = b;
        uint64_t f = spin_lock(&lock);
        attach(b->m);
        spin_unlock(&lock, f);
    }
    return true;
}
static long sys_shmat(Proc *p, IpcNs *ns, int id, uint64_t addr, uint64_t flags)
{
    enum { RDONLY = 010000, RND = 020000, REMAP = 040000, EXEC = 0100000 };
    long r;
    if (addr & (PAGE - 1)) {
        if (!(flags & RND)) return -EINVAL;
        addr = DOWN(addr, PAGE);
    }
    if ((flags & REMAP) && !addr) return -EINVAL;
    uint64_t f = spin_lock(&lock);
    Shm *m = (Shm *)find(ns, SHM, id, &r);
    if (m && !(r = may(ns, &m->o, (flags & RDONLY ? 4 : 6) | (flags & EXEC ? 1 : 0)))) attach(m);
    spin_unlock(&lock, f);
    if (r) return r;
    ShmAt *a = kmalloc(sizeof *a);
    File *x = a ? mem_file(m->n, !(flags & RDONLY)) : nullptr;
    const uint64_t len = m->n->size;
    r = x ? file_mmap(p, addr, len, 1 | (flags & RDONLY ? 0 : 2) | (flags & EXEC ? 4 : 0), 1 | (!addr ? 0 : flags & REMAP ? 0x10 : 0x100000), x, 0, a, m) : -ENOMEM;
    if (r >= 0) return r;
    detach(m), kfree(a);
    return r == -EEXIST ? -EINVAL : r;
}
void shm_mapped(Space *s, void *at, void *m, uint64_t addr, uint64_t len) /* (s->lock) */
{
    ShmAt *a = at;
    *a = (ShmAt){s->shms, addr, addr, addr + len, m}, s->shms = a;
}
static long sys_shmdt(Proc *p, uint64_t addr)
{
    uint64_t start = 0, end = 0;
    mutex_lock(&p->space->lock);
    for (const ShmAt *a = p->space->shms; a && !end; a = a->next)
        if (a->base == addr) start = a->start, end = a->end;
    mutex_unlock(&p->space->lock);
    return end ? mem_unmap(p->space, start, end - start) : -EINVAL;
}
static long sys_shmctl(IpcNs *ns, int id, int cmd, uint64_t arg)
{
    enum { LOCK = 11, UNLOCK, SHM_STAT, SHM_INFO, SHM_STAT_ANY };
    struct {
        Perm p;
        uint64_t size, atime, dtime, ctime;
        int cpid, lpid;
        uint64_t nattch, unused[2];
    } d = {0};
    static_assert(sizeof d == 112);
    long r;
    if (cmd == INFO || cmd == SHM_INFO) {
        uint64_t f = spin_lock(&lock), pages = 0, i[9] = {18446744073692774399ull, 1, SLOTS, SLOTS, 18446744073692774399ull}; /* (as /proc/sys/kernel has it) */
        for (int k = 0; ns->t[SHM] && k < SLOTS; k++)
            if (ns->t[SHM]->v[k]) pages += UP(((Shm *)ns->t[SHM]->v[k])->size, PAGE) / PAGE;
        if (cmd == SHM_INFO) memset(i, 0, sizeof i), i[0] = ns->t[SHM] ? ns->t[SHM]->used : 0, i[1] = i[2] = pages;
        int most = highest(ns, SHM);
        spin_unlock(&lock, f);
        return copy_out(arg, i, cmd == INFO ? 72 : 48) ? -EFAULT : most;
    }
    if (cmd == SET && copy_in(&d, arg, sizeof d)) return -EFAULT;
    uint64_t f = spin_lock(&lock);
    Shm *m = (Shm *)(cmd == SHM_STAT || cmd == SHM_STAT_ANY ? listed(ns, SHM, id, &r) : find(ns, SHM, id, &r));
    bool drop = false, out = false;
    if (m) switch (cmd) {
    case STAT: case SHM_STAT: case SHM_STAT_ANY:
        if (cmd != SHM_STAT_ANY && (r = may(ns, &m->o, 4))) break;
        d.p = perm(&m->o), d.size = m->size, d.atime = m->atime, d.dtime = m->dtime, d.ctime = m->ctime, d.cpid = m->cpid, d.lpid = m->lpid, d.nattch = m->nattch;
        out = true, r = cmd == STAT ? 0 : m->o.id;
        break;
    case SET:
        if (!(r = set_perm(ns, &m->o, &d.p))) m->ctime = secs();
        break;
    case RMID:
        if (!mine(&m->o) && !can_in(ns->ns.user, CAP_SYS_ADMIN)) r = -EPERM;
        else if (m->nattch) { /* it goes with the last who has it; until then its number is good, but no longer its key */
            if (!m->o.gone) m->o.gone = true, m->o.key = 0, m->o.mode |= 01000;
        } else taken_out(ns, SHM, &m->o), drop = true;
        break;
    case LOCK: case UNLOCK: /* nothing is ever taken from memory: it is only said */
        if (!mine(&m->o) && !can_in(ns->ns.user, CAP_IPC_LOCK)) r = -EPERM;
        else m->o.mode = cmd == LOCK ? m->o.mode | 02000 : m->o.mode & ~02000u;
        break;
    default: r = -EINVAL;
    }
    spin_unlock(&lock, f);
    if (drop) obj_put(&m->o, SHM);
    if (!out) return r;
    d.cpid = pid_said(d.cpid), d.lpid = pid_said(d.lpid);
    return copy_out(arg, &d, sizeof d) ? -EFAULT : r;
}

/* ---- semaphores ---- */

static long sem_fits(const Obj *o, uint64_t n) { return n > ((const Sem *)o)->n ? -EINVAL : 0; }
static long sys_semget(IpcNs *ns, int key, int n, uint64_t flags)
{
    if (n < 0 || n > SEMS) return -EINVAL;
    Sem *s = n && (!key || (flags & CREAT)) ? kzalloc(sizeof *s + (size_t)n * sizeof s->v[0]) : nullptr;
    if (s) s->n = (uint32_t)n, s->ctime = secs();
    long r = get(ns, SEM, key, flags, (Obj *)s, sem_fits, (uint64_t)n, n ? 0 : -EINVAL);
    return r;
}
typedef struct {
    uint16_t num;
    int16_t op, flags;
} Op;
static int blocked(Sem *s, const Op *o, uint32_t n) /* (lock) does all of them: -1; or none, since that one cannot be done; -2: too much */
{
    for (uint32_t i = 0; i < n; i++) {
        int *v = &s->v[o[i].num].val, to = *v + o[i].op, r = o[i].op ? to < 0 ? (int)i : to > SEM_TOP ? -2 : -1 : *v ? (int)i : -1;
        if (r != -1) {
            while (i--) s->v[o[i].num].val -= o[i].op;
            return r;
        }
        *v = to;
    }
    return -1;
}
static long sys_semop(Proc *p, IpcNs *ns, int id, uint64_t uops, uint64_t n, uint64_t utime)
{
    Op few[8], *o = few;
    uint64_t t[2], until = 0;
    if (!n || id < 0) return -EINVAL;
    if (n > OPS) return -E2BIG;
    if (utime) {
        if (copy_in(t, utime, 16)) return -EFAULT;
        if (t[1] >= 1000000000 || t[0] >> 33) return -EINVAL;
        until = now_ns() + t[0] * 1000000000 + t[1];
    }
    if (n > countof(few) && !(o = kmalloc(n * sizeof *o))) return -ENOMEM;
    long r = copy_in(o, uops, n * sizeof *o) ? -EFAULT : 0;
    bool undo = false, change = false;
    for (uint64_t i = 0; !r && i < n; i++) undo |= o[i].flags & UNDO, change |= o[i].op;
    Undone *u = nullptr, *new = nullptr;
    uint64_t f = spin_lock(&lock);
    Sem *s = r ? nullptr : (Sem *)find(ns, SEM, id, &r);
    if (s) r = may(ns, &s->o, change ? 2 : 4);
    for (uint64_t i = 0; s && !r && i < n; i++)
        if (o[i].num >= s->n) r = -EFBIG;
    if (s && !r) atomic_fetch_add(&s->o.refs, 1);
    else s = nullptr;
    const size_t size = s && undo ? sizeof *u + s->n * sizeof u->adj[0] : 0;
    spin_unlock(&lock, f);
    if (size && !(new = kzalloc(size))) r = -ENOMEM;
    f = spin_lock(&lock);
    for (int which; s && !r;) {
        if (s->o.gone) {
            r = -EIDRM;
            break;
        }
        if ((which = blocked(s, o, (uint32_t)n)) == -2) r = -ERANGE;
        else if (which == -1) {
            for (u = undo ? s->undo : nullptr; u && u->p != p;) u = u->also;
            if (undo && !u) u = new, new = nullptr, u->sem = s, u->p = p, u->next = p->undo, p->undo = u, u->also = s->undo, s->undo = u;
            for (uint64_t i = 0; i < n; i++) {
                s->v[o[i].num].pid = p->pid;
                if (u && (o[i].flags & UNDO)) u->adj[o[i].num] = (int16_t)(u->adj[o[i].num] - o[i].op);
            }
            s->otime = secs();
            if (change) wq_wake(&s->wait, ALL);
            break;
        } else if (o[which].flags & NOWAIT) r = -EAGAIN;
        else {
            int *count = o[which].op ? &s->v[o[which].num].more : &s->v[o[which].num].zero;
            ++*count;
            int why = wq_wait(&s->wait, &lock, until, ATT_SIG | ATT_KILL);
            --*count;
            if (why != WOKEN) r = s->o.gone ? -EIDRM : why == TIMEDOUT ? -EAGAIN : -EINTR;
        }
    }
    spin_unlock(&lock, f);
    if (s) obj_put(&s->o, SEM);
    kfree(new);
    if (o != few) kfree(o);
    return r;
}
void sem_exit(Proc *p) /* what it has left to be undone */
{
    if (!p->undo) return;
    Undone *all, *n;
    uint64_t f = spin_lock(&lock);
    all = p->undo, p->undo = nullptr;
    for (Undone *u = all; u; u = u->next) {
        Sem *s = u->sem;
        if (!s) continue;
        Undone **at = &s->undo;
        while (*at != u) at = &(*at)->also;
        *at = u->also;
        for (uint32_t i = 0; i < s->n; i++)
            if (u->adj[i]) s->v[i].val = MIN(MAX(s->v[i].val + u->adj[i], 0), SEM_TOP), s->v[i].pid = p->pid;
        wq_wake(&s->wait, ALL);
    }
    spin_unlock(&lock, f);
    for (; all; all = n) n = all->next, kfree(all);
}
static void sem_gone(Sem *s) /* (lock) */
{
    for (Undone *u = s->undo; u; u = u->also) u->sem = nullptr;
    s->undo = nullptr;
    wq_wake(&s->wait, ALL);
}
static long sys_semctl(IpcNs *ns, int id, int num, int cmd, uint64_t arg)
{
    enum { GETPID = 11, GETVAL, GETALL, GETNCNT, GETZCNT, SETVAL, SETALL, SEM_STAT, SEM_INFO, SEM_STAT_ANY };
    struct {
        Perm p;
        uint64_t otime, pad, ctime, pad2, n, unused[2];
    } d = {0};
    static_assert(sizeof d == 104);
    long r;
    if (cmd == INFO || cmd == SEM_INFO) {
        uint64_t f = spin_lock(&lock);
        int i[10] = {SLOTS * SEMS, SLOTS, SLOTS * SEMS, SLOTS * SEMS, SEMS, OPS, OPS, 20, SEM_TOP, SEM_TOP}, sums = 0, most = highest(ns, SEM);
        for (int k = 0; ns->t[SEM] && k < SLOTS; k++)
            if (ns->t[SEM]->v[k]) sums += (int)((Sem *)ns->t[SEM]->v[k])->n;
        if (cmd == SEM_INFO) i[7] = ns->t[SEM] ? (int)ns->t[SEM]->used : 0, i[9] = sums;
        spin_unlock(&lock, f);
        return copy_out(arg, i, sizeof i) ? -EFAULT : most;
    }
    uint16_t *all = nullptr;
    if (cmd == SET && copy_in(&d, arg, sizeof d)) return -EFAULT;
    if ((cmd == GETALL || cmd == SETALL) && !(all = kzalloc(SEMS * sizeof *all))) return -ENOMEM;
    uint64_t f = spin_lock(&lock);
    Sem *s = (Sem *)(cmd == SEM_STAT || cmd == SEM_STAT_ANY ? listed(ns, SEM, id, &r) : find(ns, SEM, id, &r));
    const uint32_t n = s ? s->n : 0;
    if (s && cmd == SETALL) { /* its values are needed first */
        spin_unlock(&lock, f);
        if (copy_in(all, arg, n * 2)) r = -EFAULT;
        for (uint32_t i = 0; !r && i < n; i++)
            if (all[i] > SEM_TOP) r = -ERANGE;
        long e;
        f = spin_lock(&lock), s = (Sem *)find(ns, SEM, id, &e), r = e ? e : r;
        if (s && s->n != n) r = -EIDRM;
    }
    bool out = false, drop = false;
    if (s && !r) switch (cmd) {
    case GETPID: case GETVAL: case GETNCNT: case GETZCNT:
        if ((r = may(ns, &s->o, 4))) break;
        if (num < 0 || (uint32_t)num >= n) r = -EINVAL;
        else r = cmd == GETPID ? s->v[num].pid : cmd == GETVAL ? s->v[num].val : cmd == GETNCNT ? s->v[num].more : s->v[num].zero;
        break;
    case GETALL:
        if ((r = may(ns, &s->o, 4))) break;
        for (uint32_t i = 0; i < n; i++) all[i] = (uint16_t)s->v[i].val;
        break;
    case SETVAL: case SETALL:
        if ((r = may(ns, &s->o, 2))) break;
        if (cmd == SETVAL && (num < 0 || (uint32_t)num >= n)) r = -EINVAL;
        else if (cmd == SETVAL && (int)arg != (int)MIN((uint32_t)arg, SEM_TOP)) r = -ERANGE;
        else {
            for (uint32_t i = cmd == SETVAL ? (uint32_t)num : 0; i < (cmd == SETVAL ? (uint32_t)num + 1 : n); i++) {
                s->v[i].val = cmd == SETVAL ? (int)arg : all[i], s->v[i].pid = me();
                for (Undone *u = s->undo; u; u = u->also) u->adj[i] = 0;
            }
            s->ctime = secs(), wq_wake(&s->wait, ALL);
        }
        break;
    case STAT: case SEM_STAT: case SEM_STAT_ANY:
        if (cmd != SEM_STAT_ANY && (r = may(ns, &s->o, 4))) break;
        d.p = perm(&s->o), d.otime = s->otime, d.ctime = s->ctime, d.n = n, out = true, r = cmd == STAT ? 0 : s->o.id;
        break;
    case SET:
        if (!(r = set_perm(ns, &s->o, &d.p))) s->ctime = secs();
        break;
    case RMID:
        if (!mine(&s->o) && !can_in(ns->ns.user, CAP_SYS_ADMIN)) r = -EPERM;
        else taken_out(ns, SEM, &s->o), sem_gone(s), drop = true;
        break;
    default: r = -EINVAL;
    }
    spin_unlock(&lock, f);
    if (drop) obj_put(&s->o, SEM);
    if (!r && cmd == GETALL && copy_out(arg, all, n * 2)) r = -EFAULT;
    if (r > 0 && cmd == GETPID) r = pid_said((int)r);
    kfree(all);
    return out && copy_out(arg, &d, sizeof d) ? -EFAULT : r;
}

/* ---- messages ---- */

static long msg_fits(const Obj *, uint64_t) { return 0; }
static long sys_msgget(IpcNs *ns, int key, uint64_t flags)
{
    Queue *q = !key || (flags & CREAT) ? kzalloc(sizeof *q) : nullptr;
    if (q) q->tail = &q->head, q->most = QBYTES, q->ctime = secs();
    return get(ns, MSG, key, flags, (Obj *)q, msg_fits, 0, 0);
}
static Queue *queue_of(IpcNs *ns, int id, uint32_t want, long *r) /* (lock) with a reference */
{
    Queue *q = (Queue *)find(ns, MSG, id, r);
    if (q && !(*r = may(ns, &q->o, want))) atomic_fetch_add(&q->o.refs, 1);
    return *r ? nullptr : q;
}
static Letter *msg_new(uint64_t from, uint64_t n, long *r)
{
    Letter *m = kmalloc(sizeof *m + n);
    *r = !m ? -ENOMEM : 0;
    if (m && copy_in(m->data, from, n)) kfree(m), m = nullptr, *r = -EFAULT;
    if (m) m->next = nullptr, m->n = n;
    return m;
}
static long sys_msgsnd(IpcNs *ns, int id, uint64_t umsg, uint64_t n, uint64_t flags)
{
    long type, r;
    if (copy_in(&type, umsg, 8)) return -EFAULT;
    if (type < 1 || n > MSG_BIG || id < 0) return -EINVAL;
    Letter *m = msg_new(umsg + 8, n, &r);
    if (!m) return r;
    m->type = type;
    uint64_t f = spin_lock(&lock);
    Queue *q = queue_of(ns, id, 2, &r);
    while (q && !r) {
        if (q->o.gone) r = -EIDRM;
        else if (q->bytes + n <= q->most && q->count + 1 <= q->most) {
            *q->tail = m, q->tail = &m->next, q->bytes += n, q->count++, q->stime = secs(), q->spid = me(), m = nullptr;
            wq_wake(&q->wait, ALL);
            break;
        } else if (flags & NOWAIT) r = -EAGAIN;
        else if (wq_wait(&q->wait, &lock, 0, ATT_SIG | ATT_KILL) == INTERRUPTED) r = q->o.gone ? -EIDRM : -EINTR;
    }
    spin_unlock(&lock, f);
    if (q) obj_put(&q->o, MSG);
    kfree(m);
    return r;
}
static long sys_msgrcv(IpcNs *ns, int id, uint64_t umsg, uint64_t n, long type, uint64_t flags)
{
    enum { NOERROR = 010000, EXCEPT = 020000, COPY = 040000 };
    long r;
    if (id < 0 || (long)n < 0) return -EINVAL;
    if ((flags & COPY) && (!(flags & NOWAIT) || (flags & EXCEPT) || type < 0)) return -EINVAL;
    Letter *copy = flags & COPY ? kmalloc(sizeof *copy + MSG_BIG) : nullptr;
    if ((flags & COPY) && !copy) return -ENOMEM;
    Letter *m = nullptr;
    uint64_t f = spin_lock(&lock);
    Queue *q = queue_of(ns, id, 4, &r);
    while (q && !r) {
        Letter **got = nullptr;
        for (Letter **at = &q->head; *at; at = &(*at)->next) {
            const long is = (*at)->type;
            if (type < 0 ? (type == (long)(1ull << 63) || is <= -type) && (!got || is < (*got)->type) : !got && (!type || (flags & EXCEPT ? is != type : is == type))) got = at;
        }
        if (copy && !q->o.gone) { /* the one at that place, which stays */
            Letter *at = q->head;
            for (long i = type; at && i; i--) at = at->next;
            if (!at) r = -ENOMSG;
            else if (at->n > n && !(flags & NOERROR)) r = -E2BIG;
            else memcpy(copy, at, sizeof *copy + at->n), m = copy, copy = nullptr;
            break;
        }
        if (q->o.gone) r = -EIDRM;
        else if (got && (*got)->n > n && !(flags & NOERROR)) r = -E2BIG;
        else if (got) {
            m = *got;
            if (!(*got = m->next)) q->tail = got;
            q->bytes -= m->n, q->count--, q->rtime = secs(), q->rpid = me();
            wq_wake(&q->wait, ALL);
            break;
        } else if (flags & NOWAIT) r = -ENOMSG;
        else if (wq_wait(&q->wait, &lock, 0, ATT_SIG | ATT_KILL) == INTERRUPTED) r = q->o.gone ? -EIDRM : -EINTR;
    }
    spin_unlock(&lock, f);
    if (q) obj_put(&q->o, MSG);
    kfree(copy);
    if (!m) return r;
    n = MIN(n, m->n);
    r = copy_out(umsg, &m->type, 8) || copy_out(umsg + 8, m->data, n) ? -EFAULT : (long)n;
    kfree(m);
    return r;
}
static long sys_msgctl(IpcNs *ns, int id, int cmd, uint64_t arg)
{
    enum { MSG_STAT = 11, MSG_INFO, MSG_STAT_ANY };
    struct {
        Perm p;
        uint64_t stime, rtime, ctime, bytes, count, most;
        int spid, rpid;
        uint64_t unused[2];
    } d = {0};
    static_assert(sizeof d == 120);
    long r;
    if (cmd == INFO || cmd == MSG_INFO) {
        int i[8] = {SLOTS * QBYTES / 1024, SLOTS, MSG_BIG, QBYTES, SLOTS, 16, SLOTS, 0xffff}, all[3] = {0};
        uint64_t f = spin_lock(&lock);
        for (int k = 0; ns->t[MSG] && k < SLOTS; k++)
            if (ns->t[MSG]->v[k]) all[0]++, all[1] += (int)((Queue *)ns->t[MSG]->v[k])->count, all[2] += (int)((Queue *)ns->t[MSG]->v[k])->bytes;
        if (cmd == MSG_INFO) i[0] = all[0], i[1] = all[1], i[6] = all[2];
        int most = highest(ns, MSG);
        spin_unlock(&lock, f);
        return copy_out(arg, i, sizeof i) ? -EFAULT : most;
    }
    if (cmd == SET && copy_in(&d, arg, sizeof d)) return -EFAULT;
    uint64_t f = spin_lock(&lock);
    Queue *q = (Queue *)(cmd == MSG_STAT || cmd == MSG_STAT_ANY ? listed(ns, MSG, id, &r) : find(ns, MSG, id, &r));
    bool out = false, drop = false;
    if (q) switch (cmd) {
    case STAT: case MSG_STAT: case MSG_STAT_ANY:
        if (cmd != MSG_STAT_ANY && (r = may(ns, &q->o, 4))) break;
        d.p = perm(&q->o), d.stime = q->stime, d.rtime = q->rtime, d.ctime = q->ctime, d.bytes = q->bytes, d.count = q->count, d.most = q->most, d.spid = q->spid, d.rpid = q->rpid;
        out = true, r = cmd == STAT ? 0 : q->o.id;
        break;
    case SET:
        if (d.most > QBYTES && !can_in(ns->ns.user, CAP_SYS_RESOURCE)) r = -EPERM;
        else if (!(r = set_perm(ns, &q->o, &d.p))) q->most = d.most, q->ctime = secs(), wq_wake(&q->wait, ALL);
        break;
    case RMID:
        if (!mine(&q->o) && !can_in(ns->ns.user, CAP_SYS_ADMIN)) r = -EPERM;
        else taken_out(ns, MSG, &q->o), wq_wake(&q->wait, ALL), drop = true;
        break;
    default: r = -EINVAL;
    }
    spin_unlock(&lock, f);
    if (drop) obj_put(&q->o, MSG);
    if (!out) return r;
    d.spid = pid_said(d.spid), d.rpid = pid_said(d.rpid);
    return copy_out(arg, &d, sizeof d) ? -EFAULT : r;
}

/* ---- POSIX's queues: the highest priority first, and among equals the oldest ---- */

struct Mq {
    Spin lock;
    WaitQ readers, writers;
    Letter *head;
    long most, big, count, bytes;
    int waiting;     /* readers */
    uint32_t stamp;
    int tell, sig;   /* the process that wants to hear when there is something after there was nothing; 0: none. sig 0: it only holds the place */
    uint64_t value;
    File *line;       /* SIGEV_THREAD: a netlink socket that is told instead, */
    uint8_t word[32]; /* with these bytes, of which the last says why */
};
enum { MQ_MOST = 10, MQ_BIG = 8192, MQ_ANY = 65536, MQ_ANY_BIG = 16 << 20 };
static Mq *mq_new(long most, long big)
{
    Mq *q = kzalloc(sizeof *q);
    if (q) q->most = most, q->big = big;
    return q;
}
void mq_free(Mq *q)
{
    for (Letter *m = q ? q->head : nullptr, *n; m; m = n) n = m->next, kfree(m);
    kfree(q);
}
static long mq_read(File *f, uint64_t buf, uint64_t n, uint64_t off)
{
    Mq *q = f->node->mq;
    char t[96];
    size_t l = (size_t)ksnprintf(t, sizeof t, "QSIZE:%ld NOTIFY:%d SIGNO:%d NOTIFY_PID:%d\n", q->bytes, 0, q->sig, q->tell ? pid_said(q->tell) : 0);
    n = off < l ? MIN(n, l - off) : 0;
    return copy_out(buf, t + off, n) ? -EFAULT : (long)n;
}
static long mq_write(File *, uint64_t, uint64_t, uint64_t) { return -EINVAL; }
static uint32_t mq_poll(File *f, uint32_t *stamp)
{
    Mq *q = f->node->mq;
    uint64_t fl = spin_lock(&q->lock);
    uint32_t r = (q->count ? 1 | 0x40 : 0) | (q->count < q->most ? 4 | 0x100 : 0);
    *stamp = q->stamp;
    spin_unlock(&q->lock, fl);
    return r;
}
static void said(File *line, uint8_t word[32], int why /* 1: there is something, 2: it is not to be told any more */)
{
    if (!line) return;
    word[31] = (uint8_t)why, netlink_say(line, word, 32), file_put(line);
}
static void mq_close(File *f)
{
    Mq *q = f->node->mq;
    Proc *p = this_thread()->proc;
    uint64_t fl = spin_lock(&q->lock);
    File *line = nullptr;
    if (p && q->tell == p->pid) q->tell = q->sig = 0, line = q->line, q->line = nullptr;
    spin_unlock(&q->lock, fl);
    said(line, q->word, 2);
}
const FileOps mq_ops = {.read = mq_read, .write = mq_write, .poll = mq_poll, .close = mq_close};
static long mq_name(char t[256], uint64_t uname)
{
    long r = copy_str(t, uname, 256);
    if (r < 0) return r == -EFAULT ? r : -ENAMETOOLONG;
    if (!*t || !strcmp(t, ".") || !strcmp(t, "..")) return *t ? -EACCES : -ENOENT;
    for (const char *c = t; *c; c++)
        if (*c == '/') return -EACCES;
    return 0;
}
static long sys_mq_open(Proc *p, IpcNs *ns, uint64_t uname, uint64_t flags, uint64_t mode, uint64_t uattr)
{
    enum { O_CREAT = 0100, O_EXCL = 0200, O_CLOEXEC = 0x80000, O_NONBLOCK = 0x800 };
    char t[256];
    long a[8], most = MQ_MOST, big = MQ_BIG, r = mq_name(t, uname);
    if (!r && (flags & O_CREAT) && uattr) {
        if (copy_in(a, uattr, sizeof a)) return -EFAULT;
        most = a[1], big = a[2];
        const bool any = can_in(ns->ns.user, CAP_SYS_RESOURCE);
        if (most <= 0 || big <= 0 || most > (any ? MQ_ANY : MQ_MOST) || big > (any ? MQ_ANY_BIG : MQ_BIG)) r = -EINVAL;
    }
    if (r) return r;
    if (!ns->mq) return -ENOSYS;
    Mq *q = mq_new(most, big);
    Node *dir = ns->mq->root, *n = nullptr;
    bool new = false;
    mutex_lock(&tree);
    Ent *e = ent_find(dir, t, strlen(t));
    if (e) {
        if (flags & O_CREAT && flags & O_EXCL) r = -EEXIST;
        else {
            n = node_ref(e->node);
            if (!n->mq && TYPE(n) == S_IFREG) n->mq = q, q = nullptr; /* (made as any file is) */
            if (!n->mq) r = -EACCES;
        }
    } else if (!(flags & O_CREAT)) r = -ENOENT;
    else if (!(r = node_may(dir, 3))) {
        n = q ? node_new(S_IFREG | ((uint32_t)mode & 0777 & ~p->umask), nullptr) : nullptr;
        e = n ? ent_new(t, strlen(t)) : nullptr;
        if (e) n->mq = q, q = nullptr, new = true, ent_attach(dir, e, n);
        else r = -ENOMEM;
    }
    mutex_unlock(&tree);
    mq_free(q);
    if (r) return n ? node_put(n) : (void)0, r;
    return node_open(p, n, (flags & (3 | O_NONBLOCK)) | O_CLOEXEC, new);
}
static long sys_mq_unlink(IpcNs *ns, uint64_t uname)
{
    char t[256];
    long r = mq_name(t, uname);
    if (r) return r;
    if (!ns->mq) return -ENOENT;
    Node *dir = ns->mq->root;
    mutex_lock(&tree);
    Ent *e = ent_find(dir, t, strlen(t));
    if (!e) r = -ENOENT;
    else if (!(r = node_may(dir, 3))) {
        if (!node_mine(e->node) && !node_mine(dir)) r = -EPERM; /* (as in /tmp) */
        else ent_remove(dir, e);
    }
    mutex_unlock(&tree);
    return r;
}
static long until_of(uint64_t utime, uint64_t *until) /* a time of day, as now_ns() counts */
{
    uint64_t t[2];
    *until = 0;
    if (!utime) return 0;
    if (copy_in(t, utime, 16)) return -EFAULT;
    if (t[1] >= 1000000000 || (long)t[0] < 0) return -EINVAL;
    const uint64_t at = MIN(t[0], 1ull << 33) * 1000000000 + t[1], wall = wall_ns();
    *until = now_ns() + (at > wall ? at - wall : 0) + 1;
    return 0;
}
static Mq *mq_of(Proc *p, uint64_t fd, int how /* 0 to read, 1 to write, 2 either */, File **file, long *r)
{
    File *f = fd_get(p, fd);
    *r = !f || f->ops != &mq_ops || (how == 0 ? (f->flags & 3) == 1 : how == 1 && !(f->flags & 3)) ? -EBADF : 0;
    if (*r && f) file_put(f);
    return *r ? nullptr : (*file = f, f->node->mq);
}
static long sys_mq_send(Proc *p, uint64_t fd, uint64_t umsg, uint64_t n, uint64_t prio, uint64_t utime)
{
    File *f;
    long r;
    uint64_t until;
    if (prio >= 32768) return -EINVAL;
    if ((r = until_of(utime, &until))) return r;
    Mq *q = mq_of(p, fd, 1, &f, &r);
    if (!q) return r;
    Letter *m = n > (uint64_t)q->big ? nullptr : msg_new(umsg, n, &r);
    if (n > (uint64_t)q->big) r = -EMSGSIZE;
    int tell = 0, sig = 0;
    uint64_t value = 0;
    File *line = nullptr;
    uint64_t fl = spin_lock(&q->lock);
    while (m && !r) {
        if (q->count < q->most) {
            Letter **at = &q->head;
            while (*at && (*at)->type >= (long)prio) at = &(*at)->next;
            m->type = (long)prio, m->next = *at, *at = m, m = nullptr;
            if (!q->count++ && !q->waiting && q->tell) tell = q->tell, sig = q->sig, value = q->value, line = q->line, q->tell = q->sig = 0, q->line = nullptr; /* told once */
            q->bytes += (long)n, q->stamp++;
            wq_wake(&q->readers, 1);
            break;
        }
        if (f->flags & 0x800) r = -EAGAIN;
        else {
            int why = wq_wait(&q->writers, &q->lock, until, ATT_SIG | ATT_KILL);
            if (why != WOKEN) r = why == TIMEDOUT ? -ETIMEDOUT : -EINTR;
        }
    }
    spin_unlock(&q->lock, fl);
    said(line, q->word, 1);
    kfree(m), file_put(f);
    if (tell && sig) proc_kill_with(nullptr, tell, 0, sig, &(SigInfo){.code = -3 /* SI_MESGQ */, .pid = p->pid, .uid = (int32_t)p->cred.uid, .val = value});
    if (!r) poll_notify();
    return r;
}
static long sys_mq_receive(Proc *p, uint64_t fd, uint64_t umsg, uint64_t n, uint64_t uprio, uint64_t utime)
{
    File *f;
    long r;
    uint64_t until;
    if ((r = until_of(utime, &until))) return r;
    Mq *q = mq_of(p, fd, 0, &f, &r);
    if (!q) return r;
    if (n < (uint64_t)q->big) return file_put(f), -EMSGSIZE;
    Letter *m = nullptr;
    uint64_t fl = spin_lock(&q->lock);
    while (!r && !(m = q->head)) {
        if (f->flags & 0x800) r = -EAGAIN;
        else {
            q->waiting++;
            int why = wq_wait(&q->readers, &q->lock, until, ATT_SIG | ATT_KILL);
            q->waiting--;
            if (why != WOKEN) r = why == TIMEDOUT ? -ETIMEDOUT : -EINTR;
        }
    }
    if (m) r = 0, q->head = m->next, q->count--, q->bytes -= (long)m->n, q->stamp++, wq_wake(&q->writers, 1);
    if (m && q->head) wq_wake(&q->readers, 1);
    spin_unlock(&q->lock, fl);
    file_put(f);
    if (!m) return r;
    uint32_t prio = (uint32_t)m->type;
    r = copy_out(umsg, m->data, m->n) || (uprio && copy_out(uprio, &prio, 4)) ? -EFAULT : (long)m->n;
    kfree(m), poll_notify();
    return r;
}
static long sys_mq_notify(Proc *p, uint64_t fd, uint64_t uevent)
{
    struct {
        uint64_t value;
        int32_t sig, how;
    } e;
    File *f, *line = nullptr;
    uint8_t word[32], old[32];
    long r;
    if (uevent) {
        if (copy_in(&e, uevent, sizeof e)) return -EFAULT;
        if (e.how < 0 || e.how > 2) return -EINVAL;
        if (e.how == 2) { /* a thread of the program's reads a socket */
            if (copy_in(word, e.value, 32)) return -EFAULT;
            if (!(line = fd_get(p, (uint32_t)e.sig))) return -EBADF;
            if (!netlink_is(line)) return file_put(line), -ENOTSOCK;
        }
        if (!e.how && (e.sig < 1 || e.sig > 64)) return -EINVAL;
    }
    Mq *q = mq_of(p, fd, 2, &f, &r);
    if (!q) return line ? file_put(line) : (void)0, r;
    uint64_t fl = spin_lock(&q->lock);
    if (!uevent) {
        if (q->tell == p->pid) q->tell = q->sig = 0, line = q->line, q->line = nullptr, memcpy(old, q->word, 32);
    } else if (q->tell) r = -EBUSY;
    else q->tell = p->pid, q->sig = e.how ? 0 : e.sig, q->value = e.value, q->line = line, line ? memcpy(q->word, word, 32) : nullptr, line = nullptr;
    spin_unlock(&q->lock, fl);
    if (line && !uevent) said(line, old, 2), line = nullptr;
    if (line) file_put(line);
    file_put(f);
    return r;
}
static long sys_mq_attr(Proc *p, uint64_t fd, uint64_t uset, uint64_t uget)
{
    long a[8] = {0}, was[8] = {0}, r;
    File *f;
    if (uset && copy_in(a, uset, sizeof a)) return -EFAULT;
    if (a[0] & ~0x800l) return -EINVAL;
    Mq *q = mq_of(p, fd, 2, &f, &r);
    if (!q) return r;
    was[0] = f->flags & 0x800, was[1] = q->most, was[2] = q->big, was[3] = q->count;
    if (uset) f->flags = (f->flags & ~0x800u) | (uint32_t)a[0];
    file_put(f);
    return uget && copy_out(uget, was, sizeof was) ? -EFAULT : 0;
}

/* ---- all of it ---- */

bool ipc_text(int kind, int at, char *line, size_t cap) /* at -1: the headings */
{
    static const char *const heads[KINDS] = {
        "       key      shmid perms                  size  cpid  lpid nattch   uid   gid  cuid  cgid      atime      dtime      ctime                   rss                  swap\n",
        "       key      semid perms      nsems   uid   gid  cuid  cgid      otime      ctime\n",
        "       key      msqid perms      cbytes       qnum lspid lrpid   uid   gid  cuid  cgid      stime      rtime      ctime\n"};
    IpcNs *ns = this_thread()->nses->ipc;
    *line = 0;
    if (at < 0) return strlcpy(line, heads[kind], cap), true;
    if (at >= SLOTS || !ns->t[kind]) return false;
    uint64_t f = spin_lock(&lock);
    const Obj *o = ns->t[kind]->v[at];
    if (o) {
        const Perm m = perm(o);
        if (kind == SHM) {
            const Shm *s = (const Shm *)o;
            ksnprintf(line, cap, "%10d %10d  %4o %21lu %5d %5d  %5u %5u %5u %5u %5u %10lu %10lu %10lu %21lu %21u\n", o->key, o->id, o->mode, s->size, s->cpid, s->lpid, s->nattch, m.uid, m.gid, m.cuid, m.cgid, s->atime, s->dtime, s->ctime, UP(s->size, PAGE), 0);
        } else if (kind == SEM) {
            const Sem *s = (const Sem *)o;
            ksnprintf(line, cap, "%10d %10d  %4o %10u %5u %5u %5u %5u %10lu %10lu\n", o->key, o->id, o->mode, s->n, m.uid, m.gid, m.cuid, m.cgid, s->otime, s->ctime);
        } else {
            const Queue *q = (const Queue *)o;
            ksnprintf(line, cap, "%10d %10d  %4o  %10lu %10lu %5d %5d %5u %5u %5u %5u %10lu %10lu %10lu\n", o->key, o->id, o->mode, q->bytes, q->count, q->spid, q->rpid, m.uid, m.gid, m.cuid, m.cgid, q->stime, q->rtime, q->ctime);
        }
    }
    spin_unlock(&lock, f);
    return true;
}
bool ipc_syscall(Proc *p, uint64_t nr, const uint64_t a[6], long *r)
{
    IpcNs *ns = nses()->ipc;
    const int id = (int)a[0], one = (int)a[1], two = (int)a[2];
    switch (nr) {
    case 29: *r = sys_shmget(ns, id, a[1], a[2]); break;
    case 30: *r = sys_shmat(p, ns, id, a[1], a[2]); break;
    case 31: *r = sys_shmctl(ns, id, one & ~0x100, a[2]); break;
    case 64: *r = sys_semget(ns, id, one, a[2]); break;
    case 65: *r = sys_semop(p, ns, id, a[1], a[2], 0); break;
    case 220: *r = sys_semop(p, ns, id, a[1], a[2], a[3]); break;
    case 66: *r = sys_semctl(ns, id, one, two & ~0x100, a[3]); break;
    case 67: *r = sys_shmdt(p, a[0]); break;
    case 68: *r = sys_msgget(ns, id, a[1]); break;
    case 69: *r = sys_msgsnd(ns, id, a[1], a[2], a[3]); break;
    case 70: *r = sys_msgrcv(ns, id, a[1], a[2], (long)a[3], a[4]); break;
    case 71: *r = sys_msgctl(ns, id, one & ~0x100, a[2]); break;
    case 240: *r = sys_mq_open(p, ns, a[0], a[1], a[2], a[3]); break;
    case 241: *r = sys_mq_unlink(ns, a[0]); break;
    case 242: *r = sys_mq_send(p, a[0], a[1], a[2], a[3], a[4]); break;
    case 243: *r = sys_mq_receive(p, a[0], a[1], a[2], a[3], a[4]); break;
    case 244: *r = sys_mq_notify(p, a[0], a[1]); break;
    case 245: *r = sys_mq_attr(p, a[0], a[1], a[2]); break;
    default: return false;
    }
    return true;
}
void ipc_new(IpcNs *ns) /* its file system; without memory for that there are no queues in it */
{
    mutex_lock(&tree);
    if ((ns->mq = super_own("mqueue", 01777))) ns->mq->user = ns->ns.user == &user0 ? nullptr : (UserNs *)ns_ref(&ns->ns.user->ns);
    mutex_unlock(&tree);
}
Super *ipc_queues(void) { return nses()->ipc->mq; }
void ipc_gone(IpcNs *ns) /* a thread: nobody is in it any more */
{
    for (int k = 0; k < KINDS; k++) {
        for (int i = 0; ns->t[k] && i < SLOTS; i++) {
            Obj *o = ns->t[k]->v[i];
            if (!o) continue;
            uint64_t f = spin_lock(&lock);
            bool left = k == SHM && ((Shm *)o)->nattch;
            if (k == SHM) ((Shm *)o)->ns = nullptr;
            if (k == SEM) sem_gone((Sem *)o);
            o->gone = true;
            spin_unlock(&lock, f);
            if (!left) obj_put(o, k); /* (or it goes with the last who has it attached) */
        }
        kfree(ns->t[k]);
    }
    if (ns->mq) super_let(ns->mq);
}
