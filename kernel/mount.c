/* What is mounted where. A file system (Super) is a tree of nodes: one in memory (tmpfs), a volume, or one of those there is one of: /proc, /sys, /dev, /dev/pts.
   A Mount shows such a tree, or a part of it, in the place of a directory or a file of another mount; a process's view (View) is a list of
   mounts, and a process may have a view of its own. So where a file is takes two to say: a Place, the mount and the node. What is mounted or unmounted in a
   mount that is shared (it has a `group`) happens in the others of its group as well, whatever views they are in, and in those that follow it (their `master`).
   Everything here is changed with `tree` held. A mount that is in no view any more lives as long as something of it is open or somebody is in it, and
   is then given back by a thread of its own, since the last to let go may hold anything. */
#include "fs.h"

struct View {
    Ns ns;
    Mount *list, *last; /* parents before what is mounted in them */
    View *next;           /* all of them; or those that nobody has any more */
    View *lost;
    bool loose; /* nobody's: what is in it has been made, or taken, and not been put anywhere yet (fsmount, open_tree) */
    atomic_uint events; /* times it has changed: for who polls mountinfo */
};
static View *all, first;
static int next_id = 1, next_group = 1;
static uint32_t next_dev = 16, stamp, round;

/* ---- file systems ---- */

static Super *super_new(const char *type, Node *root /* the reference is taken */, const char *source, Vol *v)
{
    Super *s = root ? kzalloc(sizeof *s) : nullptr;
    if (!s) {
        if (root) node_put(root);
        return nullptr;
    }
    s->type = type, s->root = root, s->vol = v;
    strlcpy(s->source, source, sizeof s->source);
    root->nlink = 1;
    if (!v) s->dev = root->dev = (uint16_t)next_dev++;
    return s;
}
static Super *only[8]; /* those there is one of; they stay */
Node *super_only(const char *type, uint32_t mode)
{
    unsigned i = 0;
    while (only[i]) i++;
    Super *s = super_new(type, node_new(S_IFDIR | mode, nullptr), type, nullptr);
    if (!s || i == countof(only) - 1) panic("no memory for the first files");
    s->root->uid = s->root->gid = 0, s->mounts = 1;
    only[i] = s;
    return s->root;
}
Super *super_own(const char *type, uint32_t mode)
{
    Super *s = super_new(type, node_new(S_IFDIR | mode, nullptr), type, nullptr);
    if (s) s->mounts = 1;
    return s;
}
static Super *super_of(const char *type)
{
    if (!strcmp(type, "mqueue")) return ipc_queues();
    for (unsigned i = 0; only[i]; i++)
        if (!strcmp(only[i]->type, type)) return only[i];
    return nullptr;
}
void tree_clear(Node *dir) /* (tree) a file system in memory that nobody has any more */
{
    for (Ent *e; (e = dir->ents);) {
        if (TYPE(e->node) == S_IFDIR) tree_clear(e->node);
        ent_remove(dir, e);
    }
}
static void super_free(Super *s)
{
    mutex_lock(&tree);
    if (s->fuse) fuse_leave(s->fuse);
    tree_clear(s->root), s->root->nlink = 0;
    mutex_unlock(&tree);
    node_put(s->root);
    if (s->fuse) fuse_unmount(s->fuse);
    room_back(s->room, 1), kfree(s->opts), ns_put(s->user ? &s->user->ns : nullptr), kfree(s);
}

void super_let(Super *s) /* it is his no more; who has mounted it may have it still */
{
    mutex_lock(&tree);
    bool last = !--s->mounts;
    mutex_unlock(&tree);
    if (last) super_free(s);
}

/* ---- mounts ---- */

static Spin dead_lock;
static Mount *dead;
static View *forgotten;
static WaitQ dead_wait;
static Mutex reaping;
void mount_put(Mount *m)
{
    if (!m || atomic_fetch_sub(&m->refs, 1) != 1) return;
    uint64_t f = spin_lock(&dead_lock);
    m->next = dead, dead = m;
    wq_wake(&dead_wait, 1);
    spin_unlock(&dead_lock, f);
}
void place_put(Place p)
{
    if (p.n) node_put(p.n);
    mount_put(p.m);
}
void view_free(View *v) /* (whoever lets go of the last reference may hold anything) */
{
    uint64_t f = spin_lock(&dead_lock);
    v->lost = forgotten, forgotten = v;
    wq_wake(&dead_wait, 1);
    spin_unlock(&dead_lock, f);
}
static void detach(Mount *top);
static void forget(View *v)
{
    mutex_lock(&tree);
    while (v->list) detach(v->list);
    View **at = &all;
    while (*at != v) at = &(*at)->next;
    *at = v->next;
    mutex_unlock(&tree);
    ns_put(&v->ns.user->ns), kfree(v);
}
void mounts_reap(void)
{
    mutex_lock(&reaping);
    for (;;) {
        uint64_t f = spin_lock(&dead_lock);
        View *v = forgotten;
        if (v) forgotten = v->lost;
        Mount *m = v ? nullptr : dead;
        if (m) dead = m->next;
        spin_unlock(&dead_lock, f);
        if (v) {
            forget(v);
            continue;
        }
        if (!m) break;
        Super *s = m->sb;
        if (m->root) node_put(m->root);
        kfree(m);
        mutex_lock(&tree);
        bool last = !--s->mounts;
        mutex_unlock(&tree);
        if (!last) continue;
        if (s->vol) vol_close(s->vol), kfree(s->opts), kfree(s);
        else if (s->gone) kfree(s->opts), kfree(s); /* (vol_unmount sees to the volume) */
        else super_free(s);
    }
    mutex_unlock(&reaping);
}
static void reaper(void *)
{
    for (;;) {
        uint64_t f = spin_lock(&dead_lock);
        while (!dead && !forgotten) wq_sleep(&dead_wait, &dead_lock);
        spin_unlock(&dead_lock, f);
        mounts_reap();
    }
}
static Mount *mount_new(Super *s, Node *root, uint32_t flags, View *ns) /* at the end of that view, and nowhere yet */
{
    Mount *m = kzalloc(sizeof *m);
    if (!m) return nullptr;
    m->refs = 1, m->id = next_id++, m->sb = s, m->root = node_ref(root), m->flags = flags, s->mounts++;
    m->ns = ns, m->prev = ns->last, *(ns->last ? &ns->last->next : &ns->list) = m, ns->last = m;
    return m;
}
static void place(Mount *m, Mount *parent, Node *at)
{
    m->parent = mount_ref(parent), m->at = node_ref(at), at->mounted++;
    atomic_fetch_add(&m->ns->events, 1);
}
static void displace(Mount *m)
{
    Mount *parent = m->parent;
    Node *at = m->at;
    m->parent = nullptr, m->at = nullptr;
    if (at) at->mounted--, node_put(at);
    mount_put(parent);
}
static void unlist(Mount *m)
{
    View *ns = m->ns;
    *(m->prev ? &m->prev->next : &ns->list) = m->next, *(m->next ? &m->next->prev : &ns->last) = m->prev;
    m->next = m->prev = nullptr, m->ns = nullptr;
}
static uint32_t mark(Mount *top) /* it and all that is mounted in it, by a new stamp */
{
    top->mark = ++stamp;
    for (Mount *m = top->next; m; m = m->next)
        if (m->parent && m->parent->mark == stamp) m->mark = stamp;
    return stamp;
}
static void in_order(View *ns) /* parents before children, after something has got another parent */
{
    Mount *left = ns->list, *m, **at;
    uint32_t s = ++stamp;
    ns->list = ns->last = nullptr;
    while (left) {
        for (at = &left; (m = *at) && m->parent && m->parent->mark != s;) at = &m->next;
        if (!m) at = &left, m = left; /* (it does not happen) */
        *at = m->next, m->next = nullptr, m->mark = s;
        m->prev = ns->last, *(ns->last ? &ns->last->next : &ns->list) = m, ns->last = m;
    }
}
static void detach(Mount *top) /* out of the view, with all that is mounted in it */
{
    uint32_t s = mark(top);
    View *ns = top->ns;
    atomic_fetch_add(&ns->events, 1);
    for (Mount *m = ns->last, *prev; m; m = prev) {
        prev = m->prev;
        if (m->mark != s) continue;
        if (m->own_dir && m->at && !m->at->ents && m->at->parent) { /* the directory was made for it */
            Node *dir = m->at->parent;
            Ent *e = dir->ents;
            while (e && e->node != m->at) e = e->next;
            displace(m);
            if (e && !e->node->mounted) ent_remove(dir, e);
        } else
            displace(m);
        unlist(m), mount_put(m);
    }
}
static Mount *child(const Mount *m, const Node *at)
{
    for (Mount *c = m->ns ? m->ns->list : nullptr; c; c = c->next)
        if (c->parent == m && c->at == at) return c;
    return nullptr;
}
Place mount_down(Place p)
{
    for (Mount *c; p.m && p.n->mounted && (c = child(p.m, p.n));) p = (Place){c, c->root};
    return p;
}
static bool under(const Node *n, const Node *top)
{
    while (n && n != top) n = n->parent;
    return n;
}
/* A mount, from the node `root` of it on, once more, into the view `to`; with `deep` all that is mounted there as well. Each old one's `copy` is its new
   one until copied() is called. */
enum { PEER, SLAVE, PRIVATE };
static Mount *copy(Mount *top, Node *root, View *to, int how, bool deep)
{
    uint32_t s = ++stamp;
    Mount *end = top->ns ? top->ns->last : top, *r = nullptr;
    for (Mount *m = top; m; m = m == end ? nullptr : m->next) {
        if (m != top && (!deep || !m->parent || m->parent->mark != s || (m->parent == top && !under(m->at, root)) || (m->unbindable && how == PEER && to == top->ns))) continue;
        Mount *c = mount_new(m->sb, m == top ? root : m->root, m->flags, to);
        if (!c) {
            if (r) detach(r);
            return nullptr;
        }
        m->copy = c, m->mark = s, c->round = round, c->bound = m->bound, c->stays = m->stays && m != top;
        c->group = how == PEER ? m->group : 0, c->master = how == SLAVE ? (m->group ? m->group : m->master) : how == PEER ? m->master : 0;
        if (m == top) r = c;
        else place(c, m->parent->copy, m->at);
    }
    return r;
}
enum { KEPT_BACK = 1 | 2 | 4 | 8 | 1024 /* read-only, no setuid, no devices, no programs, no access times */ };
static void bound(Mount *top) /* a copy in the view of who may less: what is in it stays as it is */
{
    uint32_t s = mark(top);
    for (Mount *m = top; m; m = m->next)
        if (m->mark == s) m->bound |= m->flags & KEPT_BACK, m->stays |= m != top;
}
static void copied(View *ns)
{
    for (Mount *m = ns->list; m; m = m->next) m->copy = nullptr;
}
static void share(Mount *top) /* each in it gets a group if it has none */
{
    uint32_t s = mark(top);
    for (Mount *m = top; m; m = m->next)
        if (m->mark == s && !m->group) m->group = next_group++;
}
/* What has happened in a mount of the group g happens in all others of it and in those that follow: fn is called for each (made: what was mounted
   where they get theirs from), but for `not` and those where `at` does not show. */
static bool spread(int g, Node *at, const Mount *not, Mount *made, Mount *(*fn)(Mount *to, Node *at, Mount *made, int how))
{
    bool ok = true;
    for (View *ns = all; ns; ns = ns->next)
        for (Mount *m = ns->list, *next; m; m = next) {
            next = m->next;
            if (m == not || m->round == round) continue; /* (what is new gets nothing, nor anyone twice) */
            bool peer = m->group == g;
            if ((!peer && m->master != g) || !under(at, m->root)) continue;
            m->round = round;
            Mount *got = fn(m, at, made, peer ? PEER : SLAVE);
            if (made && !got) ok = false;
            else if (!peer && m->group) ok &= spread(m->group, at, m, got, fn);
            next = m->next; /* (what came is at the end of a list, what went is not m) */
        }
    return ok;
}
static Mount *also_mount(Mount *to, Node *at, Mount *made, int how)
{
    Mount *c = copy(made, made->root, to->ns, how, true);
    copied(made->ns);
    if (!c) return nullptr;
    if (to->ns->ns.user != made->ns->ns.user) bound(c);
    Place p = mount_down((Place){to, at});
    place(c, p.m, p.n);
    if (how == SLAVE && to->group) share(c);
    return c;
}
static Mount *also_unmount(Mount *to, Node *at, Mount *, int)
{
    Mount *c = child(to, at);
    if (c) detach(c);
    return nullptr;
}
static long attach(Mount *m, Place at) /* and what that brings about elsewhere */
{
    if (at.m->group) share(m);
    place(m, at.m, at.n);
    if (!at.m->group) return 0;
    round++;
    uint32_t s = mark(m);
    for (Mount *x = m; x; x = x->next)
        if (x->mark == s) x->round = round;
    if (spread(at.m->group, at.n, at.m, m, also_mount)) return 0;
    detach(m);
    return -ENOMEM;
}
static void remove(Mount *m)
{
    int g = m->parent ? m->parent->group : 0;
    Mount *from = m->parent;
    Node *at = m->at ? node_ref(m->at) : nullptr;
    detach(m);
    round++;
    if (g) spread(g, at, from, nullptr, also_unmount);
    if (at) node_put(at);
}
long mounts_off(Node *n)
{
    View *mine = this_thread()->proc ? this_thread()->proc->ns : &first;
    if (!n->mounted) return 0;
    for (Mount *m = mine->list; m; m = m->next)
        if (m->at == n) return -EBUSY;
    for (View *ns = all; ns; ns = ns->next)
        for (Mount *m = ns->list, *next; m; m = next)
            if (next = m->next, m->at == n) detach(m), next = ns->list;
    return 0;
}

/* ---- views ---- */

uint32_t view_events(const View *v) { return atomic_load(&v->events); }
/* p's view, once more, for itself; its working directory and its root are the same in that. In another user's what was mounted before stays, and what happens
   to the old ones happens to the new, but not the other way. */
long view_own(Proc *p, UserNs *u)
{
    View *ns = kzalloc(sizeof *ns), *old = p->ns;
    if (!ns) return -ENOMEM;
    const bool other = old->ns.user != u;
    ns->ns = (Ns){.refs = 1, .kind = NS_MNT, .ino = ns_number(), .user = (UserNs *)ns_ref(&u->ns)};
    mutex_lock(&tree);
    ns->next = all, all = ns;
    Mount *top = copy(old->list, old->list->root, ns, other ? SLAVE : PEER, true);
    if (!top) {
        copied(old);
        mutex_unlock(&tree);
        ns_put(&ns->ns);
        return -ENOMEM;
    }
    if (other) bound(top);
    Place *at[2] = {&p->cwd, &p->root};
    Mount *was[2] = {nullptr, nullptr};
    uint64_t f = spin_lock(&p->sig);
    for (int i = 0; i < 2; i++)
        if (at[i]->m && at[i]->m->copy) was[i] = at[i]->m, at[i]->m = mount_ref(at[i]->m->copy);
    p->ns = ns;
    spin_unlock(&p->sig, f);
    copied(old);
    mutex_unlock(&tree);
    mount_put(was[0]), mount_put(was[1]), ns_put(&old->ns);
    return 0;
}
View *view_loose(UserNs *u, Place *at) /* with nothing in it but an empty directory, where something is to go (with references) */
{
    View *ns = kzalloc(sizeof *ns);
    Super *s = ns ? super_new("none", node_new(S_IFDIR | 0700, nullptr), "none", nullptr) : nullptr;
    if (!s) return kfree(ns), nullptr;
    ns->ns = (Ns){.refs = 1, .kind = NS_MNT, .ino = ns_number(), .user = (UserNs *)ns_ref(&u->ns)}, ns->loose = true;
    mutex_lock(&tree);
    ns->next = all, all = ns;
    Mount *m = mount_new(s, s->root, 0, ns);
    if (m) *at = place_ref((Place){m, m->root});
    mutex_unlock(&tree);
    if (!m) return s->mounts = 1, super_let(s), ns_put(&ns->ns), nullptr;
    return ns;
}
Place view_top(View *ns) /* what has been put there, with references */
{
    mutex_lock(&tree);
    Mount *m = ns->list ? child(ns->list, ns->list->root) : nullptr;
    Place at = m ? place_ref((Place){m, m->root}) : (Place){0};
    mutex_unlock(&tree);
    return at;
}
long view_enter(Proc *p, View *ns) /* setns */
{
    mutex_lock(&tree);
    Place top = mount_down((Place){ns->list, ns->list->root}), cwd = p->cwd, root = p->root;
    place_ref(top), place_ref(top);
    uint64_t f = spin_lock(&p->sig);
    View *old = p->ns;
    p->ns = (View *)ns_ref(&ns->ns), p->cwd = top, p->root = top;
    spin_unlock(&p->sig, f);
    mutex_unlock(&tree);
    place_put(cwd), place_put(root), ns_put(&old->ns);
    return 0;
}
bool view_chrooted(Proc *p)
{
    mutex_lock(&tree);
    bool r = !same_place(mount_down((Place){p->ns->list, p->ns->list->root}), p->root);
    mutex_unlock(&tree);
    return r;
}
Place fs_root(View **ns)
{
    mutex_lock(&tree);
    Place top = place_ref(mount_down((Place){first.list, first.list->root}));
    mutex_unlock(&tree);
    if (ns) *ns = (View *)ns_ref(&first.ns);
    return top;
}

/* ---- what the kernel mounts itself ---- */

static Mount *mount_first(Super *s, Node *at, bool own_dir)
{
    Mount *m = mount_new(s, s->root, 0, &first);
    if (!m) panic("no memory for the first files");
    if (at) {
        Place p = mount_down((Place){first.list, at});
        place(m, p.m, p.n);
    }
    m->own_dir = own_dir;
    return m;
}
void mounts_init(Node *root, Node *(*make)(Node *dir, const char *name, uint32_t mode)) /* "/", and in it what there is one of */
{
    first = (View){.ns = {.refs = 1, .kind = NS_MNT, .ino = 0xf0000000, .user = &user0}}, all = &first;
    Super *s = super_new("tmpfs", node_ref(root), "tmpfs", nullptr);
    if (!s) panic("no memory for the first files");
    mount_first(s, nullptr, false);
    static const char *const where[][2] = {{"proc", "proc"}, {"sysfs", "sys"}, {"devtmpfs", "dev"}};
    for (unsigned i = 0; i < countof(where); i++)
        if (super_of(where[i][0])) mount_first(super_of(where[i][0]), make(root, where[i][1], S_IFDIR | 0755), false);
    Mount *dev = child(first.list, make(root, "dev", S_IFDIR | 0755)), *pts = mount_new(super_of("devpts"), super_of("devpts")->root, 0, &first);
    if (!pts) panic("no memory for the first files");
    place(pts, dev, make(dev->root, "pts", S_IFDIR | 0755));
    thread_spawn(reaper, nullptr, "unmount", -1);
}
static void forsake(Mount *m) /* its volume is somebody else's to give back, soon */
{
    Super *s = m->sb;
    node_put(m->root), node_put(s->root);
    m->root = s->root = nullptr, s->vol = nullptr, s->gone = true;
}
/* A volume that has been found: over `at`, a place, or, if that is null, at /NAME, or over "/" itself (name null). */
long mount_vol(Vol *v, const char *dev, const Place *at, const char *name, const char *other)
{
    mutex_lock(&tree);
    long r = 0;
    Node *root = first.list->root, *dir = nullptr;
    if (at && (TYPE(at->n) != S_IFDIR || !at->m->ns || !at->n->nlink)) r = TYPE(at->n) != S_IFDIR ? -ENOTDIR : -ENOENT;
    if (!at && name) {
        if (ent_find(root, name, strlen(name))) name = other;
        Ent *e = ent_find(root, name, strlen(name)) ? nullptr : ent_new(name, strlen(name));
        dir = e ? node_new(S_IFDIR | 0755, nullptr) : nullptr;
        if (dir) ent_attach(root, e, dir), node_put(dir);
        else kfree(e), r = -EEXIST;
    }
    char source[64];
    ksnprintf(source, sizeof source, "/dev/%s", dev);
    Super *s = r ? nullptr : super_new(v->type, node_ref(v->root), source, v);
    if (!r && !s) r = -ENOMEM;
    if (!r && at) {
        Mount *m = mount_new(s, s->root, 0, at->m->ns);
        if (!m) kfree(s), node_put(v->root), r = -ENOMEM;
        else {
            mount_ref(m);
            if ((r = attach(m, *at))) forsake(m);
            mount_put(m);
        }
    } else if (!r) {
        Mount *m = mount_first(s, dir ? dir : root, dir);
        Ent *e = dir ? nullptr : ent_find(v->root, "dev", 3); /* a root has its devices from the start */
        if (e && TYPE(e->node) == S_IFDIR) {
            Mount *d = mount_new(super_of("devtmpfs"), super_of("devtmpfs")->root, 0, &first);
            if (d) place(d, m, e->node);
        }
    }
    if (!r && s) v->sb = s;
    if (!r && dir) strlcpy(v->label, name, sizeof v->label);
    mutex_unlock(&tree);
    return r;
}

/* ---- what programs mount ---- */

enum { MS_RDONLY = 1, MS_NOSUID = 2, MS_NODEV = 4, MS_NOEXEC = 8, MS_REMOUNT = 32, MS_NOSYMFOLLOW = 256, MS_NOATIME = 1024, MS_NODIRATIME = 2048, MS_BIND = 4096, MS_MOVE = 8192, MS_REC = 16384,
       MS_UNBINDABLE = 1 << 17, MS_PRIVATE = 1 << 18, MS_SLAVE = 1 << 19, MS_SHARED = 1 << 20, MS_RELATIME = 1 << 21,
       KEPT = MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_NOATIME | MS_NODIRATIME | MS_RELATIME | MS_NOSYMFOLLOW | MOUNT_STRICTATIME,
       ANY = KEPT | 16 | 64 | 128 | 32768 | 1 << 25 /* synchronous and the like, silent, access times: as it is anyway */ };
static void propagate(Mount *m, uint32_t how)
{
    if (how == MS_SHARED) {
        if (!m->group) m->group = next_group++;
        m->unbindable = false;
        return;
    }
    int g = m->group, heir = 0;
    for (View *ns = all; ns && g; ns = ns->next) /* it follows its group if anybody else is left in that */
        for (Mount *o = ns->list; o; o = o->next)
            if (o != m && o->group == g) heir = g;
    if (g && !heir) /* those that followed it follow whom it follows */
        for (View *ns = all; ns; ns = ns->next)
            for (Mount *o = ns->list; o; o = o->next)
                if (o->master == g) o->master = m->master;
    m->group = 0;
    if (how == MS_SLAVE) m->master = heir ? heir : m->master;
    else m->master = 0;
    m->unbindable = how == MS_UNBINDABLE;
}
static uint64_t amount(const char *s, uint64_t of) /* "64M", "10%" */
{
    uint64_t v = 0;
    while (*s >= '0' && *s <= '9') v = v * 10 + (uint64_t)(*s++ - '0');
    return *s == '%' ? of / 100 * v : *s == 'k' || *s == 'K' ? v * KiB : *s == 'm' || *s == 'M' ? v * MiB : *s == 'g' || *s == 'G' ? v * GiB : v;
}
static uint32_t option(const char *o, const char *name, uint32_t base, uint32_t none) /* "name=NUMBER" of them */
{
    for (size_t l = strlen(name); *o; o += *o == ',') {
        if (!strncmp(o, name, l) && o[l] == '=') {
            uint32_t v = 0;
            for (o += l + 1; *o >= '0' && *o < (char)('0' + base); o++) v = v * base + (uint32_t)(*o - '0');
            return v;
        }
        while (*o && *o != ',') o++;
    }
    return none;
}
static void options(Super *s, const char *o, bool new) /* a file system's in memory */
{
    if (new && !strcmp(s->type, "tmpfs")) s->size = pmm_total_bytes() / 2; /* (as on Linux; `size=0` is no limit) */
    char *t = kmalloc(strlen(o) + 1);
    if (t) strlcpy(t, o, strlen(o) + 1), kfree(s->opts), s->opts = t;
    for (; *o; o += *o == ',') {
        uint64_t v = 0;
        const char *is = o;
        while (*is && *is != ',' && *is != '=') is++;
        size_t l = (size_t)(is - o);
        is += *is == '=';
        if (l == 4 && !memcmp(o, "size", 4)) s->size = amount(is, pmm_total_bytes());
        if (l == 4 && !memcmp(o, "mode", 4)) {
            for (const char *c = is; *c >= '0' && *c <= '7'; c++) v = v * 8 + (uint64_t)(*c - '0');
            s->root->mode = S_IFDIR | (v & 07777);
        }
        while (*o && *o != ',') o++;
    }
    uint32_t uid = id_in(user_here(), 0, option(t ? t : "", "uid", 10, ~0u)), gid = id_in(user_here(), 1, option(t ? t : "", "gid", 10, ~0u));
    if (new && uid != ~0u) s->root->uid = uid;
    if (new && gid != ~0u) s->root->gid = gid;
    if (new && !strcmp(s->type, "tmpfs") && (s->root->room = s->room = kzalloc(sizeof *s->room))) atomic_store(&s->room->used, 1);
    if (s->room) atomic_store(&s->room->most, UP(s->size, PAGE) / PAGE);
}
static long remount(Place to, uint32_t flags, const char *opts)
{
    if (to.n != to.m->root) return -EINVAL;
    Super *s = to.m->sb;
    if (to.m->bound & ~flags) return -EPERM;
    if (!(flags & MS_BIND) && s->room && opts && !strncmp(opts, "size=", 5) && amount(opts + 5, pmm_total_bytes()) && UP(amount(opts + 5, pmm_total_bytes()), PAGE) / PAGE < (uint64_t)atomic_load(&s->room->used) - 1) return -EINVAL; /* there is more in it */
    if (!(flags & MS_BIND) && !can_in(s->user ? s->user : &user0, CAP_SYS_ADMIN)) return -EPERM;
    if (flags & MS_BIND) return to.m->flags = flags & KEPT, atomic_fetch_add(&to.m->ns->events, 1), 0;
    if (!s->ro && (flags & MS_RDONLY) && s->vol) /* not while somebody may write */
        for (const Node *n = s->vol->nodes; n; n = n->vnext)
            if (atomic_load(&n->writers)) return -EBUSY;
    if (s->vol && !s->ro && (flags & MS_RDONLY)) {
        mutex_unlock(&tree);
        fs_sync(), vols_rest();
        mutex_lock(&tree);
    }
    s->ro = flags & MS_RDONLY;
    to.m->flags = flags & KEPT & ~(uint32_t)MS_RDONLY;
    if (to.m->ns) atomic_fetch_add(&to.m->ns->events, 1);
    bool memory = !strcmp(s->type, "tmpfs");
    if (memory && opts && *opts) options(s, opts, false);
    return 0;
}
static long bind(Place from, Place to, bool deep, View *ns)
{
    if ((TYPE(from.n) == S_IFDIR) != (TYPE(to.n) == S_IFDIR) && !ns->loose) return -ENOTDIR;
    if (from.n->made == NS_FILE && !from.m) { /* a namespace, that is to have a name */
        if (from.n->ns->kind == NS_MNT && from.n->ns->ino >= ns->ns.ino) return -EINVAL; /* (not one in itself: they would keep each other) */
        Mount *m = mount_new(super_of("nsfs"), from.n, 0, ns);
        return m ? attach(m, to) : -ENOMEM;
    }
    if (!from.m || from.m->unbindable || !from.m->ns) return -EINVAL;
    for (Mount *m = from.m->ns->list; !deep && m; m = m->next)
        if (m->stays && m->parent == from.m && under(m->at, from.n)) return -EINVAL; /* what is under it was hidden from him */
    Mount *c = copy(from.m, from.n, ns, PEER, deep);
    copied(from.m->ns);
    return c ? attach(c, to) : -ENOMEM;
}
static long move_to(Place from, Place to)
{
    Mount *m = from.m;
    const bool loose = m && m->ns && m->ns->loose && m->ns != to.m->ns;
    if (!m || !m->ns || from.n != m->root || !m->parent || (m->ns != to.m->ns && !loose) || m->parent->group || m->stays) return -EINVAL;
    if ((TYPE(from.n) == S_IFDIR) != (TYPE(to.n) == S_IFDIR)) return -ENOTDIR;
    uint32_t s = mark(m);
    if (to.m->mark == s) return -ELOOP;
    if (to.m->group) share(m), s = mark(m);
    displace(m);
    View *was = m->ns, *is = to.m->ns;
    for (Mount *x = loose ? was->list : nullptr, *next; x; x = next) { /* into the other view */
        next = x->next;
        if (x->mark != s) continue;
        *(x->prev ? &x->prev->next : &was->list) = x->next, *(x->next ? &x->next->prev : &was->last) = x->prev;
        x->ns = is, x->next = nullptr, x->prev = is->last, *(is->last ? &is->last->next : &is->list) = x, is->last = x;
    }
    place(m, to.m, to.n), in_order(m->ns);
    if (!to.m->group) return 0;
    round++, s = mark(m);
    for (Mount *x = m; x; x = x->next)
        if (x->mark == s) x->round = round;
    return spread(to.m->group, to.n, to.m, m, also_mount) ? 0 : -ENOMEM;
}
long mount_take(Place from, Place to, bool deep) /* a copy of it, into a view of its own */
{
    mutex_lock(&tree);
    const long r = bind(from, mount_down(to), deep, to.m->ns);
    mutex_unlock(&tree);
    return r;
}
bool mount_knows(const char *type) { return fuse_type(type) || !strcmp(type, "tmpfs") || !strcmp(type, "ramfs") || mount_volume(type) || super_of(type); }
bool mount_hint(const char *name)
{
    static const char *const any[] = {"sync", "async", "dirsync", "lazytime", "nolazytime", "mand", "nomand"};
    unsigned i = 0;
    while (i < countof(any) && strcmp(any[i], name)) i++;
    return i < countof(any);
}
long mount_again(const Blk *b, Place to)
{
    long r = -EBUSY;
    mutex_lock(&tree);
    to = mount_down(to);
    Super *s = nullptr;
    for (View *v = all; v && !s; v = v->next)
        for (Mount *m = v->list; m && !s; m = m->next)
            if (m->sb->vol && m->sb->vol->b == b) s = m->sb;
    if (s && to.m && to.m->ns && to.n != s->root) {
        Mount *m = TYPE(to.n) == S_IFDIR ? mount_new(s, s->root, 0, to.m->ns) : nullptr;
        r = m ? attach(m, to) : TYPE(to.n) != S_IFDIR ? -ENOTDIR : -ENOMEM;
    }
    mutex_unlock(&tree);
    return r;
}
bool mount_option(const char *type, const char *name)
{
    static const char *const mine[] = {"size", "mode", "uid", "gid", "nr_inodes", "nr_blocks", "huge", "inode64", "inode32", "mpol", "noswap", "ptmxmode", "newinstance", "hidepid", "subset", "nsdelegate", "memory_recursiveprot", "favordynmods", "memory_localevents"};
    if (fuse_type(type)) return true; /* (what is wanting is seen when it is mounted) */
    for (unsigned i = 0; i < countof(mine); i++)
        if (!strcmp(mine[i], name)) return !mount_volume(type);
    return mount_volume(type); /* (ext4 has many, which change nothing here) */
}
/* mount(2), with what it is given looked up and read. source: what was named, a Place too if it is to be one. */
long mount_do(Proc *p, const char *source, Place from, Place to, const char *type, uint32_t flags, const char *opts)
{
    long r = 0;
    if ((flags & 0xffff0000) == 0xc0ed0000) flags &= 0xffff; /* (very old programs) */
    uint32_t change = flags & (MS_SHARED | MS_PRIVATE | MS_SLAVE | MS_UNBINDABLE);
    if (flags & ~(uint32_t)(ANY | MS_REMOUNT | MS_BIND | MS_MOVE | MS_REC | change)) return -EINVAL;
    if (change & (change - 1)) return -EINVAL;
    const bool fuse = !(flags & (MS_REMOUNT | MS_BIND | MS_MOVE | change)) && fuse_type(type);
    const char *called = type;
    char *said = nullptr;
    Super *never = nullptr;
    Node *served = fuse ? fuse_mount(type, opts ? opts : "", &called, &said, &r) : nullptr;
    if (r) return r;
    mutex_lock(&tree);
    to = mount_down(to);
    if (!to.m || !to.m->ns || (to.m->ns != p->ns && !to.m->ns->loose)) r = -EINVAL;
    else if (!to.n->nlink) r = -ENOENT;
    else if (flags & MS_REMOUNT) r = remount(to, flags, opts);
    else if (flags & MS_BIND) r = bind(mount_down(from), to, flags & MS_REC, to.m->ns);
    else if (change) {
        if (to.n != to.m->root) r = -EINVAL;
        else {
            uint32_t s = mark(to.m);
            for (Mount *m = to.m; m; m = flags & MS_REC ? m->next : nullptr)
                if (m->mark == s) propagate(m, change);
            atomic_fetch_add(&to.m->ns->events, 1);
        }
    } else if (flags & MS_MOVE)
        r = move_to(mount_down(from), to);
    else if (TYPE(to.n) != S_IFDIR)
        r = -ENOTDIR;
    else {
        bool memory = !strcmp(type, "tmpfs") || !strcmp(type, "ramfs"), proc = !strcmp(type, "proc") && p->pids != &pids0, pts = !strcmp(type, "devpts");
        UserNs *u = p->cred.user;
        Node *root = fuse ? served : memory ? node_new(S_IFDIR | 01777, nullptr) : proc && can_in(p->pids->ns.user, CAP_SYS_ADMIN) ? proc_make() :
                     pts ? pts_make(id_in(u, 1, option(opts, "gid", 10, ~0u)), option(opts, "mode", 8, 0600), option(opts, "ptmxmode", 8, 0)) : nullptr;
        Node *part = nullptr;
        memory |= proc | pts | fuse; /* one of its own each time */
        Super *s = memory ? root ? super_new(fuse ? called : proc ? "proc" : pts ? "devpts" : *type == 't' ? "tmpfs" : "ramfs", root, *source ? source : type, nullptr) : nullptr : super_of(type);
        if (memory && s && u != &user0) s->user = (UserNs *)ns_ref(&u->ns);
        if (fuse && s) s->fuse = fuse_of(served), s->opts = said, said = nullptr;
        if (fuse) served = nullptr; /* (s has it) */
        if (memory && !proc && !pts && !fuse && s) options(s, opts ? opts : "", true);
        if (s && !strcmp(s->type, "cgroup2")) part = cgroup_dir(nses()->cg->root);
        if (s && !strcmp(s->type, "cgroup2") && !part) r = -ENOENT; /* (it has been removed) */
        else if (!s) r = proc && !root && !can_in(p->pids->ns.user, CAP_SYS_ADMIN) ? -EPERM : memory ? -ENOMEM : -ENODEV;
        else if (!memory && (!strcmp(s->type, "devtmpfs") || !strcmp(s->type, "nsfs")) && !can(CAP_SYS_ADMIN)) r = -EPERM;
        else if (!memory && to.n == s->root) r = -EBUSY; /* it is there */
        else {
            if (memory) s->ro = flags & MS_RDONLY;
            Mount *m = mount_new(s, part ? part : s->root, flags & KEPT & ~(memory ? MS_RDONLY : 0u), to.m->ns);
            r = m ? attach(m, to) : -ENOMEM;
            if ((!m || r) && fuse) never = s;
            else if (!m && memory) kfree(s->opts), node_put(s->root), room_back(s->room, 1), ns_put(s->user ? &s->user->ns : nullptr), kfree(s);
        }
    }
    mutex_unlock(&tree);
    if (never) super_free(never);
    else if (served) { /* it did not get that far */
        void *c = fuse_of(served);
        node_put(served), fuse_unmount(c);
    }
    kfree(said);
    return r;
}
long mount_attrs(Place at, uint32_t set, uint32_t clear, uint32_t how, bool deep) /* mount_setattr: MS_ flags; all of it or none */
{
    long r = 0;
    mutex_lock(&tree);
    at = mount_down(at);
    if (!at.m || !at.m->ns || at.n != at.m->root) r = -EINVAL;
    else {
        const uint32_t s = mark(at.m);
        for (Mount *m = at.m; m && !r; m = deep ? m->next : nullptr)
            if (m->mark == s && (m->bound & clear)) r = -EPERM;
        for (Mount *m = at.m; m && !r; m = deep ? m->next : nullptr) {
            if (m->mark != s) continue;
            m->flags = ((m->flags & ~clear) | set) & KEPT;
            if (how) propagate(m, how);
        }
        if (!r) atomic_fetch_add(&at.m->ns->events, 1);
    }
    mutex_unlock(&tree);
    return r;
}
/* (tree) Does anybody have anything of it, but who asks? */
static bool busy(Mount *m)
{
    return atomic_load(&m->refs) != 2; /* the view's reference and the asking one's; what is mounted in it has one, too */
}
bool mount_away(Mount *m) /* for vol_unmount: false, it is in use */
{
    if (busy(m)) return false;
    remove(m), forsake(m);
    return true;
}
long mount_undo(Proc *p, Place at /* the reference is taken */, uint64_t flags) /* umount2 */
{
    enum { FORCE = 1, DETACH = 2, EXPIRE = 4 };
    long r = 0;
    if ((flags & EXPIRE) && (flags & (FORCE | DETACH))) return place_put(at), -EINVAL;
    mutex_lock(&tree);
    Place top = place_ref(mount_down(at));
    place_put(at);
    Mount *m = top.m;
    node_put(top.n);
    if (!m || top.n != m->root || !m->ns || m->ns != p->ns || !m->parent || m->stays) r = -EINVAL;
    else if ((flags & FORCE) && m->sb->fuse) fuse_cut(m->sb->fuse);
    if (r) {}
    else if ((flags & EXPIRE) && busy(m)) r = -EBUSY;
    else if ((flags & EXPIRE) && !m->expires) m->expires = true, r = -EAGAIN; /* it goes if nobody has been there when it is asked for again */
    else if (!(flags & DETACH) && m->sb->vol && m->sb->mounts == 1) {
        Vol *v = m->sb->vol;
        mutex_unlock(&tree);
        r = vol_unmount(v, m);
        mount_put(m), mounts_reap();
        return r;
    } else if (!(flags & DETACH) && busy(m)) r = -EBUSY;
    else remove(m);
    mutex_unlock(&tree);
    if (m) mount_put(m);
    if (!r) mounts_reap();
    return r;
}
long mount_pivot(Proc *p, Place new, Place old) /* pivot_root */
{
    mutex_lock(&tree);
    new = mount_down(new);
    Place was = p->root;
    View *ns = p->ns;
    long r = 0;
    old = mount_down(old);
    if (TYPE(new.n) != S_IFDIR || TYPE(old.n) != S_IFDIR) r = -ENOTDIR;
    else if (new.m == was.m || old.m == was.m) r = -EBUSY;
    else if (new.n != new.m->root || was.n != was.m->root || !new.m->parent || !was.m->parent || new.m->ns != ns || was.m->ns != ns || old.m->ns != ns || new.m->stays) r = -EINVAL;
    else if (new.m->parent->group || was.m->parent->group || old.m->group) r = -EINVAL;
    else {
        mark(new.m);
        if (old.m->mark != stamp || (old.m == new.m && !under(old.n, new.n))) r = -EINVAL; /* it is to be below the new one */
    }
    if (!r) {
        Mount *top = mount_ref(was.m->parent);
        Node *at = node_ref(was.m->at);
        Mount *nm = new.m, *om = was.m;
        displace(nm), displace(om);
        nm->stays = om->stays, om->stays = false; /* (the new one covers now what the old one did) */
        place(nm, top, at), place(om, old.m, old.n), in_order(ns);
        procs_new_root(ns, was, (Place){nm, nm->root}); /* (`was` is as good as before: it is mounted) */
        mount_put(top), node_put(at);
    }
    mutex_unlock(&tree);
    return r;
}

/* ---- /proc ---- */

static void escaped(Text *x, const char *s)
{
    for (; *s; s++)
        if (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\\') say(x, "\\0%c%c", '0' + (*s >> 3 & 7), '0' + (*s & 7));
        else say(x, "%c", *s);
}
static void flags_of(Text *x, uint32_t f, bool ro)
{
    say(x, "%s%s%s%s%s", ro ? "ro" : "rw", f & MS_NOSUID ? ",nosuid" : "", f & MS_NODEV ? ",nodev" : "", f & MS_NOEXEC ? ",noexec" : "", f & MS_NOATIME ? ",noatime" : f & MOUNT_STRICTATIME ? "" : ",relatime");
    say(x, "%s%s", f & MS_NODIRATIME ? ",nodiratime" : "", f & MS_NOSYMFOLLOW ? ",nosymfollow" : "");
}
void mounts_text(Text *x, View *ns, Place root, bool info)
{
    char *b = kmalloc(PATH_MAX), *end = b + PATH_MAX - 1, *s;
    long err;
    if (!b) {
        x->bad = true;
        return;
    }
    *end = 0;
    mutex_lock(&tree);
    for (Mount *m = ns->list; m; m = m->next) {
        if (!(s = place_path((Place){m, m->root}, root, end, &err))) continue; /* not where this process could get to */
        Super *sb = m->sb;
        bool ro = sb->ro || (sb->vol && atomic_load(&sb->vol->failed));
        uint64_t dev = sb->vol ? sb->vol->dev : sb->dev;
        char *where = s == end ? "/" : s;
        if (info) {
            say(x, "%d %d %lu:%lu ", m->id, m->parent ? m->parent->id : m->id, dev >> 8 & 0xfff, (dev & 0xff) | (dev >> 12 & ~0xfful));
            if (m->root == sb->root) say(x, "/");
            else if (m->root->made == NS_FILE) say(x, "%s:[%lu]", ns_kind(m->root->ns->kind), m->root->ino);
            else { /* the part of the file system that it shows */
                char *p = kmalloc(PATH_MAX), *pe = p + PATH_MAX - 1, *ps = pe;
                if (p) {
                    *pe = 0;
                    for (Node *n = m->root; n && n != sb->root; n = n->parent) {
                        Ent *e = n->parent ? n->parent->ents : nullptr;
                        while (e && e->node != n) e = e->next;
                        if (!e || ps - p < e->len + 1) break;
                        ps -= e->len, memcpy(ps, e->name, e->len), *--ps = '/';
                    }
                    escaped(x, ps == pe ? "/" : ps), kfree(p);
                } else x->bad = true;
            }
            say(x, " "), escaped(x, where), say(x, " "), flags_of(x, m->flags, m->flags & MS_RDONLY);
            if (m->group) say(x, " shared:%d", m->group);
            if (m->master) say(x, " master:%d", m->master);
            say(x, " - %s ", sb->type), escaped(x, sb->source), say(x, " %s%s%s\n", ro ? "ro" : "rw", sb->opts && *sb->opts ? "," : "", sb->opts ? sb->opts : "");
        } else {
            escaped(x, sb->source), say(x, " "), escaped(x, where), say(x, " %s ", sb->type);
            flags_of(x, m->flags, ro || (m->flags & MS_RDONLY)), say(x, "%s%s 0 0\n", sb->opts && *sb->opts ? "," : "", sb->opts ? sb->opts : "");
        }
    }
    mutex_unlock(&tree);
    kfree(b);
}
uint32_t mount_magic(const Mount *m, uint64_t *size)
{
    static const struct {
        const char *type;
        uint32_t magic;
    } known[] = {{"proc", 0x9fa0}, {"sysfs", 0x62656572}, {"devpts", 0x1cd1}, {"cgroup2", 0x63677270}, {"ramfs", 0x858458f6}, {"nsfs", 0x6e736673}, {"mqueue", 0x19800202}};
    *size = m ? m->sb->size : 0;
    if (m && m->sb->fuse) return 0x65735546;
    for (unsigned i = 0; m && i < countof(known); i++)
        if (!strcmp(m->sb->type, known[i].type)) return known[i].magic;
    return 0x01021994; /* tmpfs, and devtmpfs is one */
}
