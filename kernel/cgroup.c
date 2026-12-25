/* Control groups, as a file system (cgroup2): every process is in one, its children start in the same, and a directory made there is a
   new one. What they are for here is to know what belongs together: who is in a group, that nobody is any more (cgroup.events, which inotify hears), and to
   end all of it at once; and to hold it to an amount, of memory, of threads, of a processor's time. A group is bound by what is said of it and of all those it is in.

   Memory: each page that a process gets, for itself or for a file in memory, is on the account of the group that it was in then, until it is given back (pmm.c has
   whose it is). What disks' files have in the cache is nobody's, nor is what the kernel needs for itself. If a group may have no more, whoever of it has most ends for that.
   Time: a period's worth is there at its beginning; who has used it up waits on the way back to his program, with nothing held, and what was too much is missing from
   the next. cpu.weight makes the turns of a group's threads longer or shorter, as niceness does: it is not a share of the whole that all of them have together. */
#include "fs.h"

enum { CPU = 1, MEMORY = 2, PIDS = 4 };
enum { E_HIGH, E_MAX, E_OOM, E_KILL, E_GROUP, E_COUNT };
#define PERIOD   100000000ull
#define ACCOUNTS 32768u /* half of 16 bits: the rest say that it is a file's */
struct Cgroup {
    atomic_int refs; /* its processes, its nodes, the groups in it, the pages on its account */
    Cgroup *parent;
    int own, all;  /* (lock) processes that live: in it, and with those in the groups below */
    Node *dir, *events; /* (tree) not references; null once it has been removed */
    uint8_t on, sub;    /* (tree) the controllers that it has, and that the groups in it have */
    /* threads (lock) */
    int tasks, tasks_most, tasks_max /* -1: none */;
    uint64_t tasks_no; /* times one more was refused */
    /* memory, in pages, with that of the groups below */
    uint32_t account;
    atomic_ulong mem, file, most;
    _Atomic uint64_t max, high, low, min;
    bool together; /* if one ends for want of memory, all do */
    atomic_ulong seen[E_COUNT], seen_here[E_COUNT];
    /* time (lock), in ns */
    uint32_t weight;
    uint64_t spent[2]; /* of who has ended or gone elsewhere; with that of the groups below */
    uint64_t quota /* 0: no bounds */, period, used, at /* of which period */, periods, periods_over, waited;
    bool over;
    /* what is to be told to who listens: by the thread below, since the tree may be held where it comes up */
    atomic_uint news;
};
enum { NEWS_MEMORY = 1, NEWS_PIDS = 2 };
static Spin lock; /* every process's group, and the counts */
static Cgroup *top;
static Cgroup *_Atomic *accounts;
static atomic_uint next_account = 1;
static Spin news_lock;
static WaitQ news_wait;
static atomic_uint news;

Cgroup *cgroup_ref(Cgroup *g)
{
    atomic_fetch_add(&g->refs, 1);
    return g;
}
void cgroup_put(Cgroup *g)
{
    while (g && atomic_fetch_sub(&g->refs, 1) == 1) {
        Cgroup *p = g->parent;
        if (g->account) atomic_store(&accounts[g->account], nullptr);
        kfree(g), g = p;
    }
}
static bool within(const Cgroup *g, const Cgroup *top)
{
    while (g && g != top) g = g->parent;
    return g;
}
static Node *add(Node *dir, const char *name, uint32_t mode, int made, Cgroup *g)
{
    Node *n = node_new(mode, nullptr);
    Ent *e = n ? ent_new(name, strlen(name)) : nullptr;
    const Proc *p = this_thread() ? this_thread()->proc : nullptr;
    if (e) n->made = (uint8_t)made, n->cg = cgroup_ref(g), n->uid = p ? p->cred.fsuid : 0, n->gid = p ? p->cred.fsgid : 0, ent_attach(dir, e, n);
    if (n) node_put(n);
    return e ? n : nullptr;
}
/* What there is to say and to set of each controller. */
enum { CPU_STAT, CPU_MAX, CPU_BURST, CPU_WEIGHT, CPU_NICE, CPU_IDLE, M_NOW, M_PEAK, M_MIN, M_LOW, M_HIGH, M_MAX, M_EVENTS, M_LOCAL, M_STAT, M_GROUP, M_RECLAIM, M_SWAP, M_SWAP_MAX, P_NOW, P_PEAK, P_MAX, P_EVENTS };
static const struct {
    const char *name;
    uint16_t mode;
    uint8_t of; /* 0: in every group */
} knobs[] = {[CPU_STAT] = {"cpu.stat", 0444, 0}, [CPU_MAX] = {"cpu.max", 0644, CPU}, [CPU_BURST] = {"cpu.max.burst", 0644, CPU}, [CPU_WEIGHT] = {"cpu.weight", 0644, CPU}, [CPU_NICE] = {"cpu.weight.nice", 0644, CPU},
             [CPU_IDLE] = {"cpu.idle", 0644, CPU}, [M_NOW] = {"memory.current", 0444, MEMORY}, [M_PEAK] = {"memory.peak", 0444, MEMORY}, [M_MIN] = {"memory.min", 0644, MEMORY}, [M_LOW] = {"memory.low", 0644, MEMORY},
             [M_HIGH] = {"memory.high", 0644, MEMORY}, [M_MAX] = {"memory.max", 0644, MEMORY}, [M_EVENTS] = {"memory.events", 0444, MEMORY}, [M_LOCAL] = {"memory.events.local", 0444, MEMORY},
             [M_STAT] = {"memory.stat", 0444, MEMORY}, [M_GROUP] = {"memory.oom.group", 0644, MEMORY}, [M_RECLAIM] = {"memory.reclaim", 0200, MEMORY}, [M_SWAP] = {"memory.swap.current", 0444, MEMORY},
             [M_SWAP_MAX] = {"memory.swap.max", 0644, MEMORY}, [P_NOW] = {"pids.current", 0444, PIDS}, [P_PEAK] = {"pids.peak", 0444, PIDS}, [P_MAX] = {"pids.max", 0644, PIDS}, [P_EVENTS] = {"pids.events", 0444, PIDS}};
static void reset(Cgroup *g, int of) /* (lock) to where nothing is bounded */
{
    if (of & CPU) g->weight = 100, g->quota = 0, g->period = PERIOD, g->over = false;
    if (of & MEMORY) g->max = g->high = ~0ull, g->low = g->min = 0, g->together = false;
    if (of & PIDS) g->tasks_max = -1;
}
static void settle(Proc *p, void *) { cgroup_settle(p); }
static bool control(Node *dir, Cgroup *g, int on) /* (tree) g has these controllers now: their files come, and those of others go */
{
    bool ok = true;
    const int was = g->on;
    g->on = (uint8_t)on;
    if (!g->parent) return true;
    for (unsigned i = 0; i < countof(knobs); i++) {
        const int of = knobs[i].of;
        if (!of || !((was ^ on) & of)) continue;
        if (on & of) {
            Node *n = add(dir, knobs[i].name, S_IFREG | knobs[i].mode, CG_KNOB, g);
            if (n) n->rdev = i;
            else ok = false;
        } else {
            Ent *e = ent_find(dir, knobs[i].name, strlen(knobs[i].name));
            if (e) ent_remove(dir, e);
        }
    }
    if (was & ~on) {
        uint64_t f = spin_lock(&lock);
        reset(g, was & ~on);
        spin_unlock(&lock, f);
        procs_each(g, settle, nullptr);
    }
    return ok;
}
static bool files(Node *dir, Cgroup *g)
{
    static const struct {
        const char *name;
        uint16_t mode;
        uint8_t made, below; /* below: not in the first group */
    } f[] = {{"cgroup.procs", 0644, CG_PROCS, 0}, {"cgroup.threads", 0644, CG_THREADS, 0}, {"cgroup.controllers", 0444, CG_CONTROLLERS, 0}, {"cgroup.subtree_control", 0644, CG_CONTROL, 0},
             {"cgroup.stat", 0444, CG_STAT, 0}, {"cgroup.max.depth", 0644, CG_MAX, 0}, {"cgroup.max.descendants", 0644, CG_MAX, 0},
             {"cgroup.events", 0444, CG_EVENTS, 1}, {"cgroup.type", 0644, CG_TYPE, 1}, {"cgroup.kill", 0200, CG_KILL, 1}};
    g->dir = dir;
    for (unsigned i = 0; i < countof(f); i++) {
        if (f[i].below && !g->parent) continue;
        Node *n = add(dir, f[i].name, S_IFREG | f[i].mode, f[i].made, g);
        if (!n) return false;
        if (f[i].made == CG_EVENTS) g->events = n;
    }
    Node *n = add(dir, knobs[CPU_STAT].name, S_IFREG | 0444, CG_KNOB, g);
    if (n) n->rdev = CPU_STAT;
    return n && control(dir, g, g->parent ? g->parent->sub : CPU | MEMORY | PIDS);
}
void cgroup_init(void)
{
    Node *dir = super_only("cgroup2", 0755);
    if (!(top = kzalloc(sizeof *top))) panic("no memory for the first files");
    accounts = P2V(page_zalloc(6)); /* a pointer for each */
    static_assert(ACCOUNTS * sizeof *accounts == PAGE << 6);
    top->refs = 1, reset(top, CPU | MEMORY | PIDS), dir->made = CG_DIR, dir->cg = cgroup_ref(top);
    files(dir, top);
}
static void empty(Node *dir)
{
    while (dir->ents) ent_remove(dir, dir->ents);
}
long cgroup_mkdir(Node *dir, const char *name, uint32_t mode) /* (tree) */
{
    for (const char *c = name; *c; c++)
        if (*c == '\n') return -EINVAL;
    if (!strncmp(name, "cgroup.", 7) || !strncmp(name, "cpu.", 4) || !strncmp(name, "memory.", 7) || !strncmp(name, "pids.", 5)) return -EINVAL;
    Cgroup *g = kzalloc(sizeof *g);
    if (!g) return -ENOMEM;
    g->refs = 1, g->parent = cgroup_ref(dir->cg), reset(g, CPU | MEMORY | PIDS);
    for (unsigned tries = 0; tries < ACCOUNTS && !g->account; tries++) {
        uint32_t k = atomic_fetch_add(&next_account, 1) % ACCOUNTS;
        Cgroup *none = nullptr;
        if (k && atomic_compare_exchange_strong(&accounts[k], &none, g)) g->account = k;
    }
    Node *n = add(dir, name, S_IFDIR | (mode & 0777), CG_DIR, g);
    Thread *t = this_thread();
    if (n) n->uid = t->proc->cred.fsuid, n->gid = t->proc->cred.fsgid;
    long r = n && files(n, g) ? 0 : -ENOMEM;
    if (r && n) empty(n), ent_remove(dir, ent_find(dir, name, strlen(name)));
    cgroup_put(g);
    return r;
}
long cgroup_rmdir(Node *n) /* (tree) its files go, if it may; the caller takes its name away */
{
    for (Ent *e = n->ents; e; e = e->next)
        if (TYPE(e->node) == S_IFDIR) return -EBUSY;
    Cgroup *g = n->cg;
    uint64_t f = spin_lock(&lock);
    bool used = g->all;
    spin_unlock(&lock, f);
    if (used) return -EBUSY;
    g->dir = g->events = nullptr;
    empty(n);
    return 0;
}

static void count(Cgroup *g, int by) /* one more or one less in it; who listens hears of a group that is empty now, or no longer */
{
    bool any = false;
    uint64_t f = spin_lock(&lock);
    g->own += by;
    for (Cgroup *x = g; x; x = x->parent)
        if (!(x->all += by) || (by > 0 && x->all == by)) any = true;
    spin_unlock(&lock, f);
    if (!any) return;
    mutex_lock(&tree);
    for (Cgroup *x = g; x; x = x->parent)
        if (x->events && x->events->heard && (by > 0 ? x->all == 1 : !x->all)) inotify_tell(x->events, IN_MODIFY, 0, nullptr, 0);
    mutex_unlock(&tree);
}
Cgroup *cgroup_of(Proc *p)
{
    uint64_t f = spin_lock(&lock);
    Cgroup *g = cgroup_ref(p->cg ? p->cg : top);
    spin_unlock(&lock, f);
    return g;
}
Node *cgroup_dir(const Cgroup *g) { return (g ? g : top)->dir; }
Cgroup *cgroup_named(Proc *p, uint64_t fd, long *err) /* by an open directory, that the caller may put processes into */
{
    File *f = fd_get(p, fd);
    Cgroup *g = nullptr;
    *err = !f ? -EBADF : !f->node || f->node->made != CG_DIR ? -EBADF : 0;
    if (!*err) {
        mutex_lock(&tree);
        Ent *e = ent_find(f->node, "cgroup.procs", 12);
        *err = !e ? -ENODEV : node_may(e->node, 2);
        if (!*err) g = cgroup_ref(f->node->cg);
        mutex_unlock(&tree);
    }
    if (f) file_put(f);
    return g;
}
void cgroup_join(Proc *p, Cgroup *g /* the reference is taken; or null: the first */) /* a new process */
{
    p->cg = g ? g : cgroup_ref(top);
    count(p->cg, 1);
}
static void bill(Cgroup *g, Proc *p, const uint64_t t[2]) /* (lock) what p has run for in it */
{
    for (; g; g = g->parent)
        for (int i = 0; i < 2; i++) g->spent[i] += t[i] - MIN(t[i], p->billed[i]);
    memcpy(p->billed, t, sizeof p->billed);
}
void cgroup_leave(Proc *p) /* it has ended */
{
    uint64_t f = spin_lock(&lock);
    Cgroup *g = p->cg;
    bill(g, p, p->spent);
    p->cg = nullptr;
    spin_unlock(&lock, f);
    if (g) count(g, -1), cgroup_put(g);
}
static void move(Proc *p, void *arg) /* (proc_with) */
{
    Cgroup **g = arg, *was = p->cg;
    if (!was) return;
    uint64_t t[2];
    proc_spent(p, t);
    cgroup_tasks(*g, p->nthreads, true), cgroup_tasks(was, -p->nthreads, true);
    spin_acquire(&lock);
    bill(was, p, t);
    p->cg = *g, *g = was; /* the references change hands */
    spin_release(&lock);
    cgroup_settle(p);
}

/* ---- threads ---- */

static void tell(Cgroup *g, unsigned what)
{
    atomic_fetch_or(&g->news, what);
    uint64_t f = spin_lock(&news_lock);
    atomic_store(&news, 1), wq_wake(&news_wait, 1);
    spin_unlock(&news_lock, f);
}
bool cgroup_tasks(Cgroup *g, int by, bool force)
{
    uint64_t f = spin_lock(&lock);
    Cgroup *full = nullptr;
    for (Cgroup *x = g; x && !force && !full; x = x->parent)
        if (x->tasks_max >= 0 && x->tasks + by > x->tasks_max) full = x;
    if (full) full->tasks_no++;
    for (Cgroup *x = g; x && !full; x = x->parent) x->tasks += by, x->tasks_most = MAX(x->tasks_most, x->tasks);
    spin_unlock(&lock, f);
    if (full) tell(full, NEWS_PIDS);
    return !full;
}

/* ---- memory ---- */

uint32_t cgroup_charge(uint32_t pages, bool file)
{
    Thread *t = this_thread();
    if (!t || !t->proc || atomic_load_explicit(&t->proc->cg, memory_order_relaxed) == top) return 0;
    uint64_t f = spin_lock(&lock);
    Cgroup *g = t->proc->cg, *full = nullptr;
    if (g && g->account) atomic_fetch_add(&g->refs, (int)pages);
    else g = nullptr;
    spin_unlock(&lock, f);
    if (!g) return 0;
    Cgroup *x = g;
    for (; x && !full; x = x->parent) {
        uint64_t now = atomic_fetch_add(&x->mem, pages) + pages, most = atomic_load_explicit(&x->most, memory_order_relaxed);
        if (now > x->max) full = x;
        if (now > x->high && x->parent) t->squeezed = true;
        while (now > most && !full && !atomic_compare_exchange_weak(&x->most, &most, now)) {}
        if (file) atomic_fetch_add(&x->file, pages);
    }
    if (!full) return g->account | (file ? ACCOUNTS : 0);
    for (Cgroup *y = g; y != x; y = y->parent) {
        atomic_fetch_sub(&y->mem, pages);
        if (file) atomic_fetch_sub(&y->file, pages);
    }
    t->tight = true;
    if (pages == 1) atomic_fetch_add(&full->seen_here[E_MAX], 1);
    for (Cgroup *y = full; y && pages == 1; y = y->parent) atomic_fetch_add(&y->seen[E_MAX], 1);
    atomic_fetch_sub(&g->refs, (int)pages); /* (its process holds it, or whoever has moved that) */
    return ~0u;
}
void cgroup_uncharge(uint32_t account, uint32_t pages)
{
    Cgroup *g = atomic_load(&accounts[account % ACCOUNTS]);
    for (Cgroup *x = g; x; x = x->parent) {
        atomic_fetch_sub(&x->mem, pages);
        if (account & ACCOUNTS) atomic_fetch_sub(&x->file, pages);
    }
    if (atomic_fetch_sub(&g->refs, (int)pages - 1) > 0) cgroup_put(g); /* (the last of them as anybody's) */
}
static void happened(Cgroup *g, int what, int times)
{
    atomic_fetch_add(&g->seen_here[what], (uint64_t)times);
    for (Cgroup *x = g; x; x = x->parent) {
        atomic_fetch_add(&x->seen[what], (uint64_t)times);
        if (x->parent) tell(x, NEWS_MEMORY);
    }
}
static bool in_it(const Cgroup *g)
{
    uint64_t f = spin_lock(&lock);
    bool r = within(this_thread()->proc->cg, g);
    spin_unlock(&lock, f);
    return r;
}
static int one_ends(Cgroup *g) /* for want of memory in g: who it is */
{
    const int me = this_thread()->proc->pid;
    int pid = proc_heaviest(g, g->max);
    happened(g, E_OOM, 1);
    if (!pid) return 0;
    Cgroup *all = nullptr;
    int n = 1;
    for (Cgroup *x = proc_part(pid, PART_CGROUP), *was = x; x; x = x->parent) {
        if (x->together) all = x;
        if (x == g || !x->parent) {
            if (all) cgroup_ref(all);
            cgroup_put(was);
            break;
        }
    }
    kprintf("proc %d: its control group may have no more than %lu KiB of memory: killed%s\n", pid, g->max * 4, all ? ", and all that are with it" : "");
    if (all) n = (int)procs_in(all, nullptr, 0, false), procs_kill(all), happened(all, E_GROUP, 1);
    else proc_kill(nullptr, pid, 0, 9);
    happened(all ? all : g, E_KILL, n);
    const bool mine = pid == me || (all && in_it(all));
    cgroup_put(all);
    return mine ? me : pid;
}
static Cgroup *full_of(void) /* which of those that the caller is in may have no more; with a reference */
{
    uint64_t f = spin_lock(&lock);
    Cgroup *x = this_thread()->proc->cg;
    while (x && x->mem < x->max) x = x->parent;
    if (x) cgroup_ref(x);
    spin_unlock(&lock, f);
    return x;
}
bool cgroup_tight(void)
{
    Thread *t = this_thread();
    Cgroup *g = full_of();
    t->tight = true;
    if (!g) return true;
    bool again = true;
    int i = 0; /* one that is ending already gives back what it had: nobody else has to go for that */
    for (; again && i < 2000 && g->mem >= g->max && proc_going(g); i++)
        if (thread_sleep_until(now_ns() + 1000000, ATT_KILL) == INTERRUPTED) again = false;
    if (i && i < 2000) return cgroup_put(g), again;
    int pid = one_ends(g);
    again = pid && pid != t->proc->pid;
    for (i = 0; again && i < 2000 && g->mem >= g->max && proc_there(pid); i++)
        if (thread_sleep_until(now_ns() + 1000000, ATT_KILL) == INTERRUPTED) again = false;
    cgroup_put(g);
    return again;
}
bool memory_out(void) /* there is no more at all, for a page that the caller touched: the heaviest process ends for it. False: that is the caller himself, or nobody can */
{
    static Mutex one; /* at a time: else each that waits here ends another */
    const uint64_t pages = pmm_total_bytes() / PAGE;
    bool again = true;
    while (!mutex_try(&one)) /* (it may be the caller who is to end) */
        if (thread_sleep_until(now_ns() + 1000000, ATT_KILL) == INTERRUPTED) return false;
    for (int i = 0; again && i < 500 && pmm_free_bytes() < RESERVE + 64 * PAGE && proc_going(nullptr); i++) again = thread_sleep_until(now_ns() + 1000000, ATT_KILL) != INTERRUPTED;
    if (again && pmm_free_bytes() < RESERVE + 64 * PAGE) {
        const int pid = proc_heaviest(nullptr, pages + swap_bytes(false) / PAGE);
        again = pid && pid != this_thread()->proc->pid;
        if (pmm_free_bytes() >= RESERVE + 64 * PAGE) return mutex_unlock(&one), true; /* (looking took a while) */
        if (pid) kprintf("proc %d: out of memory, and it has most: killed (%lu KiB left, and %lu of swap)\n", pid, pmm_free_bytes() / KiB, swap_bytes(true) / KiB);
        if (again) proc_kill(nullptr, pid, 0, 9);
        for (int i = 0; again && i < 2000 && pmm_free_bytes() < RESERVE + 64 * PAGE && proc_there(pid); i++) again = thread_sleep_until(now_ns() + 1000000, ATT_KILL) != INTERRUPTED;
    }
    mutex_unlock(&one);
    return again;
}
void cgroup_squeeze(void)
{
    Thread *t = this_thread();
    t->squeezed = false;
    uint64_t f = spin_lock(&lock);
    Cgroup *x = t->proc->cg;
    while (x && x->mem <= x->high) x = x->parent;
    if (x) cgroup_ref(x);
    spin_unlock(&lock, f);
    if (!x) return;
    happened(x, E_HIGH, 1), cgroup_put(x);
    thread_sleep_until(now_ns() + 10000000, ATT_KILL | ATT_SIG);
}

/* ---- time ---- */

static void refill(Cgroup *g, uint64_t now) /* (lock) */
{
    const uint64_t at = now / g->period, n = at - g->at;
    if (!n) return;
    g->used -= MIN(g->used, n > 1000000 ? g->used : n * g->quota), g->at = at;
    g->periods++, g->over = g->used >= g->quota;
    if (g->over) g->periods_over++;
}
void cgroup_settle(Proc *p)
{
    uint64_t share = 1024, cap = 0;
    spin_acquire(&lock);
    for (const Cgroup *x = p->cg; x; x = x->parent) {
        share = MIN(MAX(share * x->weight / 100, 8ull), 1024 * 64ull);
        uint64_t c = x->quota ? MIN(MAX(x->quota / 4, 500000ull), 5000000ull) : 0;
        if (c && (!cap || c < cap)) cap = c;
    }
    spin_release(&lock);
    for (Thread *t = p->threads; t; t = t->pnext) t->share = share == 1024 ? 0 : (uint32_t)share, thread_cap(t, (uint32_t)cap);
}
void cgroup_spend(Thread *t, uint64_t ns)
{
    if (!t->proc) return;
    const uint64_t now = now_ns();
    bool over = false;
    spin_acquire(&lock);
    for (Cgroup *x = t->proc->cg; x; x = x->parent) {
        if (!x->quota) continue;
        refill(x, now);
        x->used += ns;
        if (x->used >= x->quota && !x->over) x->over = true, x->periods_over++;
        over |= x->over;
    }
    spin_release(&lock);
    if (over) atomic_fetch_or(&t->attention, ATT_CPU);
}
void cgroup_rest(Thread *t)
{
    for (;;) {
        const uint64_t now = now_ns();
        uint64_t until = 0, f = spin_lock(&lock);
        Cgroup *who = nullptr;
        for (Cgroup *x = t->proc->cg; x; x = x->parent) {
            if (!x->quota) continue;
            refill(x, now);
            if (x->over && (x->at + 1) * x->period > until) until = (x->at + 1) * x->period, who = x;
        }
        if (who) cgroup_ref(who);
        spin_unlock(&lock, f);
        if (!who) return;
        const int why = thread_sleep_until(until, ATT_KILL | ATT_SIG | ATT_STOP);
        f = spin_lock(&lock), who->waited += now_ns() - now, spin_unlock(&lock, f);
        cgroup_put(who);
        if (why == INTERRUPTED) return;
    }
}
static void add_spent(Proc *p, void *arg)
{
    uint64_t t[2], *to = arg;
    proc_spent(p, t);
    for (int i = 0; i < 2; i++) to[i] += t[i] - MIN(t[i], p->billed[i]);
}

/* ---- who listens to the files is told ---- */

static void tell_below(Cgroup *g, Node *dir)
{
    unsigned what = atomic_exchange(&g->news, 0);
    static const char *const names[] = {"memory.events", "memory.events.local", "pids.events"};
    for (unsigned i = 0; what && i < countof(names); i++) {
        Ent *e = what & (i < 2 ? NEWS_MEMORY : NEWS_PIDS) ? ent_find(dir, names[i], strlen(names[i])) : nullptr;
        if (e && e->node->heard) inotify_tell(e->node, IN_MODIFY, 0, nullptr, 0);
    }
    for (Ent *e = dir->ents; e; e = e->next)
        if (TYPE(e->node) == S_IFDIR) tell_below(e->node->cg, e->node);
}
static void teller(void *)
{
    for (;;) {
        uint64_t f = spin_lock(&news_lock);
        while (!atomic_exchange(&news, 0)) wq_sleep(&news_wait, &news_lock);
        spin_unlock(&news_lock, f);
        mutex_lock(&tree);
        tell_below(top, top->dir);
        mutex_unlock(&tree);
    }
}
void cgroup_start(void) { thread_spawn(teller, nullptr, "cgroups", -1); }

static long into(Cgroup *g, const char *t)
{
    int pid = 0;
    if (*t < '0' || *t > '9') return -EINVAL;
    while (*t >= '0' && *t <= '9' && pid < 100000000) pid = pid * 10 + *t++ - '0';
    pid = pid ? pid_real(pid) : this_thread()->proc->pid;
    if (!g->dir) return -ENODEV;
    if (g->parent && (g->sub & MEMORY)) return -EBUSY; /* what has groups that memory is shared out among has no processes of its own */
    Cgroup *x = cgroup_ref(g);
    count(g, 1);
    if (!proc_with(pid, move, &x) || x == g) return count(g, -1), cgroup_put(x), x == g && proc_there(pid) ? 0 : -ESRCH;
    count(x, -1), cgroup_put(x);
    return 0;
}
bool cgroup_has(Proc *p, const Cgroup *g, bool deep)
{
    spin_acquire(&lock);
    const Cgroup *x = p->cg;
    while (deep && x && x != g) x = x->parent;
    spin_release(&lock);
    return x == g;
}

void cgroup_path(Text *x, int pid)
{
    char *b = kmalloc(PATH_MAX), *end = b + PATH_MAX - 1, *s = end;
    if (!b) {
        x->bad = true;
        return;
    }
    Cgroup *g = proc_part(pid, PART_CGROUP);
    *end = 0;
    mutex_lock(&tree);
    bool gone = g && !g->dir;
    const Cgroup *a = nses()->cg->root ? nses()->cg->root : top;
    int up = 0; /* what is not below the reader's own root is said from there */
    for (; g && a->parent && !within(g, a); a = a->parent) up++;
    for (Node *n = g ? g->dir : nullptr; n && n->parent && n != a->dir; n = n->parent) {
        Ent *e = n->parent->ents;
        while (e && e->node != n) e = e->next;
        if (!e || s - b < e->len + 1) break;
        s -= e->len, memcpy(s, e->name, e->len), *--s = '/';
    }
    mutex_unlock(&tree);
    say(x, "0::");
    for (int i = 0; i < up; i++) say(x, "/..");
    say(x, "%s%s\n", s == end && !up ? "/" : s, gone ? " (deleted)" : "");
    cgroup_put(g), kfree(b);
}
static void below(const Node *dir, int *n)
{
    for (Ent *e = dir->ents; e; e = e->next)
        if (TYPE(e->node) == S_IFDIR) ++*n, below(e->node, n);
}
static void say_most(Text *x, uint64_t v, uint64_t unit) { v == ~0ull ? say(x, "max\n") : say(x, "%lu\n", v * unit); }
static int nice_of(uint32_t weight) /* the nearest: each step is a quarter */
{
    int n = 0;
    for (uint64_t w = 102400; n > -20 && weight * 1024ull > w * 9 / 8; w = w * 5 / 4) n--;
    for (uint64_t w = 102400; n < 19 && weight * 1024ull < w * 9 / 10; w = w * 4 / 5) n++;
    return n;
}
static void knob_text(Text *x, Cgroup *g, unsigned which)
{
    uint64_t t[2] = {0}, f;
    switch (which) {
    case CPU_STAT:
        procs_each(g, add_spent, t);
        f = spin_lock(&lock);
        Cgroup c = *g;
        spin_unlock(&lock, f);
        for (int i = 0; i < 2; i++) t[i] += c.spent[i];
        say(x, "usage_usec %lu\nuser_usec %lu\nsystem_usec %lu\n", (t[0] + t[1]) / 1000, t[0] / 1000, t[1] / 1000);
        if (g->on & CPU && g->parent) say(x, "nr_periods %lu\nnr_throttled %lu\nthrottled_usec %lu\nnr_bursts 0\nburst_usec 0\n", c.periods, c.periods_over, c.waited / 1000);
        break;
    case CPU_MAX: g->quota ? say(x, "%lu %lu\n", g->quota / 1000, g->period / 1000) : say(x, "max %lu\n", g->period / 1000); break;
    case CPU_BURST: case CPU_IDLE: case M_SWAP: say(x, "0\n"); break;
    case CPU_WEIGHT: say(x, "%u\n", g->weight); break;
    case CPU_NICE: say(x, "%d\n", nice_of(g->weight)); break;
    case M_NOW: say(x, "%lu\n", g->mem * PAGE); break;
    case M_PEAK: say(x, "%lu\n", g->most * PAGE); break;
    case M_MIN: say_most(x, g->min, PAGE); break;
    case M_LOW: say_most(x, g->low, PAGE); break;
    case M_HIGH: say_most(x, g->high, PAGE); break;
    case M_MAX: say_most(x, g->max, PAGE); break;
    case M_SWAP_MAX: say(x, "max\n"); break;
    case M_EVENTS: case M_LOCAL: {
        const atomic_ulong *e = which == M_LOCAL ? g->seen_here : g->seen;
        say(x, "low 0\nhigh %lu\nmax %lu\noom %lu\noom_kill %lu\noom_group_kill %lu\n", e[E_HIGH], e[E_MAX], e[E_OOM], e[E_KILL], e[E_GROUP]);
        break;
    }
    case M_STAT: say(x, "anon %lu\nfile %lu\nkernel 0\nshmem %lu\nfile_mapped 0\nfile_dirty 0\ninactive_file 0\nactive_file 0\nslab 0\n", (g->mem - g->file) * PAGE, g->file * PAGE, g->file * PAGE); break;
    case M_GROUP: say(x, "%d\n", g->together); break;
    case P_NOW: say(x, "%d\n", g->tasks); break;
    case P_PEAK: say(x, "%d\n", g->tasks_most); break;
    case P_MAX: g->tasks_max < 0 ? say(x, "max\n") : say(x, "%d\n", g->tasks_max); break;
    case P_EVENTS: say(x, "max %lu\n", g->tasks_no); break;
    }
}
/* A number, or "max" (~0), with K, M or G after it if `bytes`; *t goes on after it. */
static bool value(const char **t, bool bytes, uint64_t *v)
{
    const char *s = *t;
    *v = 0;
    if (!strncmp(s, "max", 3)) *v = ~0ull, s += 3;
    else {
        if (*s < '0' || *s > '9') return false;
        for (; *s >= '0' && *s <= '9'; s++) {
            if (*v > (1ull << 60) / 10) return false;
            *v = *v * 10 + (uint64_t)(*s - '0');
        }
        const char c = bytes ? (char)(*s | 32) : 0;
        if (c == 'k' || c == 'm' || c == 'g') *v <<= c == 'k' ? 10 : c == 'm' ? 20 : 30, s++;
    }
    if (*s && *s != ' ' && *s != '\n') return false;
    while (*s == ' ' || *s == '\n') s++;
    return *t = s, true;
}
static long knob_set(Cgroup *g, unsigned which, const char *t)
{
    uint64_t v = 0, w = g->period / 1000, f;
    if (which == CPU_NICE) {
        const bool less = *t == '-';
        t += less;
        if (!value(&t, false, &v) || v > (less ? 20 : 19)) return -EINVAL;
        uint64_t to = 100 * 1024;
        while (v--) to = less ? to * 5 / 4 : to * 4 / 5;
        v = MAX(to / 1024, 1ull), which = CPU_WEIGHT;
    } else if (!value(&t, which >= M_NOW && which <= M_SWAP_MAX, &v) || (*t && (which != CPU_MAX || !value(&t, false, &w) || *t))) return -EINVAL;
    const uint64_t pages = v == ~0ull ? v : v / PAGE;
    long r = 0;
    f = spin_lock(&lock);
    switch (which) {
    case CPU_MAX:
        if (w < 1000 || w > 1000000 || (v != ~0ull && v < 1000)) r = -EINVAL;
        else g->period = w * 1000, g->quota = v == ~0ull ? 0 : v * 1000, g->used = 0, g->at = now_ns() / g->period, g->over = false;
        break;
    case CPU_WEIGHT:
        if (v < 1 || v > 10000) r = -ERANGE;
        else g->weight = (uint32_t)v;
        break;
    case CPU_BURST: case CPU_IDLE: r = v ? -EINVAL : 0; break;
    case M_MIN: g->min = pages; break;
    case M_LOW: g->low = pages; break;
    case M_HIGH: g->high = pages; break;
    case M_MAX: g->max = pages; break;
    case M_SWAP_MAX: break; /* (there is none) */
    case M_GROUP:
        if (v > 1) r = -EINVAL;
        else g->together = v;
        break;
    case M_RECLAIM: r = v ? -EAGAIN : 0; break; /* (nothing is on its account that could be had back) */
    case P_MAX:
        if (v != ~0ull && v > 4194304) r = -EINVAL;
        else g->tasks_max = v == ~0ull ? -1 : (int)v;
        break;
    default: r = -EINVAL;
    }
    spin_unlock(&lock, f);
    if (!r && (which == CPU_MAX || which == CPU_WEIGHT)) procs_each(g, settle, nullptr);
    for (int tries = 0; !r && which == M_MAX && g->mem > g->max && tries < 1000; tries++) { /* it has more already */
        int pid = one_ends(g);
        if (!pid || pid == this_thread()->proc->pid) break;
        for (int i = 0; i < 1000 && proc_there(pid) && g->mem > g->max; i++) thread_sleep(1000000);
    }
    return r;
}
static void say_control(Text *x, int c) { say(x, "%s%s%s%s%s\n", c & CPU ? "cpu" : "", c & CPU && c & ~CPU ? " " : "", c & MEMORY ? "memory" : "", c & MEMORY && c & PIDS ? " " : "", c & PIDS ? "pids" : ""); }
static long control_set(Cgroup *g, const char *t) /* "+memory -cpu": what the groups in it are to have */
{
    static const char *const names[] = {"cpu", "memory", "pids"};
    int on = 0, off = 0;
    long r = 0;
    while (*t) {
        while (*t == ' ' || *t == '\n') t++;
        if (!*t) break;
        const char sign = *t++;
        size_t l = 0;
        while (t[l] && t[l] != ' ' && t[l] != '\n') l++;
        int bit = 0;
        for (unsigned i = 0; i < countof(names); i++)
            if (strlen(names[i]) == l && !memcmp(t, names[i], l)) bit = 1 << i;
        if (!bit || (sign != '+' && sign != '-')) return -EINVAL;
        if (sign == '+') on |= bit, off &= ~bit;
        else off |= bit, on &= ~bit;
        t += l;
    }
    mutex_lock(&tree);
    if (!g->dir) r = -ENODEV;
    else if (on & ~g->on) r = -ENOENT; /* it has none of that itself */
    else if (g->parent && (on & ~g->sub & MEMORY) && g->own) r = -EBUSY;
    for (Ent *e = g->dir ? g->dir->ents : nullptr; e && !r; e = e->next)
        if (TYPE(e->node) == S_IFDIR && (e->node->cg->sub & off)) r = -EBUSY;
    if (!r) {
        g->sub = (uint8_t)((g->sub | on) & ~off);
        for (Ent *e = g->dir->ents; e; e = e->next)
            if (TYPE(e->node) == S_IFDIR && !control(e->node, e->node->cg, g->sub)) r = -ENOMEM;
    }
    mutex_unlock(&tree);
    return r;
}
void cgroup_text(Text *x, const Node *n)
{
    Cgroup *g = n->cg;
    int k = 0;
    switch (n->made) {
    case CG_PROCS: case CG_THREADS: {
        size_t cap = 0, c;
        int *v = nullptr;
        while ((c = procs_in(g, v, cap, n->made == CG_THREADS)) > cap) {
            kfree(v);
            if (!(v = kmalloc((cap = c + 16) * sizeof *v))) {
                x->bad = true;
                return;
            }
        }
        for (size_t i = 0; i < c; i++) say(x, "%d\n", v[i]);
        kfree(v);
        break;
    }
    case CG_EVENTS: say(x, "populated %d\nfrozen 0\n", g->all != 0); break;
    case CG_TYPE: say(x, "domain\n"); break;
    case CG_MAX: say(x, "max\n"); break;
    case CG_STAT:
        mutex_lock(&tree);
        if (g->dir) below(g->dir, &k);
        mutex_unlock(&tree);
        say(x, "nr_descendants %d\nnr_dying_descendants 0\n", k);
        break;
    case CG_CONTROLLERS: say_control(x, g->on); break;
    case CG_CONTROL: say_control(x, g->sub); break;
    case CG_KNOB: knob_text(x, g, (unsigned)n->rdev); break;
    }
}
long cgroup_write(const Node *n, const char *t)
{
    switch (n->made) {
    case CG_PROCS: case CG_THREADS: return into(n->cg, t);
    case CG_KILL:
        if (*t != '1') return -EINVAL;
        procs_kill(n->cg);
        return 0;
    case CG_MAX: return strncmp(t, "max", 3) ? -EINVAL : 0;
    case CG_CONTROL: return control_set(n->cg, t);
    case CG_KNOB: return knob_set(n->cg, (unsigned)n->rdev, t);
    case CG_TYPE: return -EOPNOTSUPP;
    }
    return -EINVAL;
}
