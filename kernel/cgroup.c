/* Control groups, as a file system (cgroup2): every process is in one, its children start in the same, and a directory made there is a
   new one. What they are for here is to know what belongs together: who is in a group, that nobody is any more (cgroup.events, which inotify hears), and to
   end all of it at once. There are no controllers, and cgroup.controllers says so: nothing is held to an amount. */
#include "fs.h"

struct Cgroup {
    atomic_int refs; /* its processes, its nodes, the groups in it */
    Cgroup *parent;
    int own, all;  /* (lock) processes that live: in it, and with those in the groups below */
    Node *dir, *events; /* (tree) not references; null once it has been removed */
};
static Spin lock; /* every process's group, and the counts */
static Cgroup *top;

Cgroup *cgroup_ref(Cgroup *g)
{
    atomic_fetch_add(&g->refs, 1);
    return g;
}
void cgroup_put(Cgroup *g)
{
    while (g && atomic_fetch_sub(&g->refs, 1) == 1) {
        Cgroup *p = g->parent;
        kfree(g), g = p;
    }
}
static Node *add(Node *dir, const char *name, uint32_t mode, int made, Cgroup *g)
{
    Node *n = node_new(mode, nullptr);
    Ent *e = n ? ent_new(name, strlen(name)) : nullptr;
    if (e) n->made = (uint8_t)made, n->cg = cgroup_ref(g), n->uid = dir->uid, n->gid = dir->gid, ent_attach(dir, e, n);
    if (n) node_put(n);
    return e ? n : nullptr;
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
    return true;
}
void cgroup_init(void)
{
    Node *dir = super_only("cgroup2", 0755);
    if (!(top = kzalloc(sizeof *top))) panic("no memory for the first files");
    top->refs = 1, dir->made = CG_DIR, dir->cg = cgroup_ref(top);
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
    if (!strncmp(name, "cgroup.", 7)) return -EINVAL;
    Cgroup *g = kzalloc(sizeof *g);
    if (!g) return -ENOMEM;
    g->refs = 1, g->parent = cgroup_ref(dir->cg);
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
void cgroup_leave(Proc *p) /* it has ended */
{
    uint64_t f = spin_lock(&lock);
    Cgroup *g = p->cg;
    p->cg = nullptr;
    spin_unlock(&lock, f);
    if (g) count(g, -1), cgroup_put(g);
}
static void move(Proc *p, void *arg) /* (proc_with) */
{
    Cgroup **g = arg;
    spin_acquire(&lock);
    if (p->cg) {
        Cgroup *was = p->cg;
        p->cg = *g, *g = was; /* the references change hands */
    }
    spin_release(&lock);
}
static long into(Cgroup *g, const char *t)
{
    int pid = 0;
    if (*t < '0' || *t > '9') return -EINVAL;
    while (*t >= '0' && *t <= '9' && pid < 100000000) pid = pid * 10 + *t++ - '0';
    pid = pid ? pid_real(pid) : this_thread()->proc->pid;
    if (!g->dir) return -ENODEV;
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

static bool within(const Cgroup *g, const Cgroup *top)
{
    while (g && g != top) g = g->parent;
    return g;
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
    case CG_CONTROLLERS: case CG_CONTROL: say(x, "\n"); break;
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
    case CG_CONTROL: return *t == '+' || *t == '-' ? -ENOENT /* no such controller */ : 0;
    case CG_TYPE: return -EOPNOTSUPP;
    }
    return -EINVAL;
}
