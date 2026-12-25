/* Namespaces: what a process sees of what there is one of. Of eight kinds there may be several, each process being in one of each: names of the machine (Uts),
   numbers of processes (PidNs; proc.c), what is mounted where (View; mount.c), users (UserNs), control groups (CgNs), what programs share by a key (IpcNs; ipc.c), networks (NetSpace; ifaces.c), and what time it is since boot (TimeNs; for who moves a program to another machine).
   The kernel itself knows everybody by one number, and users by one, too; what a program says or is told is translated on the way (pid_real, pid_said; id_in, id_out).
   A user namespace is what the others belong to: who has a capability has it over what belongs to his own, or to one below that. So anybody may have a new one, be root there,
   and then have others of the other kinds, without a right to anything outside. */
#include "fs.h"

enum : uint64_t { NEWNS = 0x20000, NEWCGROUP = 0x2000000, NEWUTS = 0x4000000, NEWIPC = 0x8000000, NEWUSER = 0x10000000, NEWPID = 0x20000000, NEWNET = 0x40000000, NEWTIME = 0x80 };
#define NONE 0xffffffffu
#define RUNS 340 /* a map has no more of them */

UserNs user0 = {.ns = {.refs = 1, .kind = NS_USER, .ino = 0xeffffffd}};
PidNs pids0 = {.ns = {.refs = 1, .kind = NS_PID, .ino = 0xeffffffc, .user = &user0}, .next = 1};
static Uts uts0 = {.ns = {.refs = 1, .kind = NS_UTS, .ino = 0xeffffffe, .user = &user0}, .host = "micros", .domain = "(none)"};
static CgNs cg0 = {.ns = {.refs = 1, .kind = NS_CGROUP, .ino = 0xeffffffb, .user = &user0}};
NetSpace netspace0 = {.ns = {.refs = 1, .kind = NS_NET, .ino = 0xeffffff9, .user = &user0}, .net = {.ns = &netspace0.ns}};
TimeNs time0 = {.ns = {.refs = 1, .kind = NS_TIME, .ino = 0xeffffffa, .user = &user0}, .used = true};
Nses nses0 = {.refs = 1, .uts = &uts0, .kids = &pids0, .cg = &cg0, .ipc = &ipc0, .net = &netspace0, .time = &time0, .later = &time0};
static Spin lock; /* maps while they are set, and names */

uint64_t ns_number(void)
{
    static atomic_ulong next = 0xf0000001;
    return atomic_fetch_add(&next, 1);
}
Ns *ns_ref(Ns *s)
{
    atomic_fetch_add(&s->refs, 1);
    return s;
}
/* What is much to take away, or needs the tree: a thread does that, as whoever lets go of the last may hold anything. */
static Spin over_lock;
static WaitQ over_wait;
static Ns *over;
static void undertaker(void *)
{
    for (;;) {
        uint64_t f = spin_lock(&over_lock);
        while (!over) wq_sleep(&over_wait, &over_lock);
        Ns *s = over;
        over = s->later;
        spin_unlock(&over_lock, f);
        UserNs *u = s->user;
        s->kind == NS_NET ? net_gone(&((NetSpace *)s)->net) : ipc_gone((IpcNs *)s);
        kfree(s), ns_put(&u->ns);
    }
}
void nses_init(void) { ipc_new(&ipc0), thread_spawn(undertaker, nullptr, "spaces", -1); }
void ns_put(Ns *s) /* or null */
{
    while (s && atomic_fetch_sub(&s->refs, 1) == 1) {
        UserNs *u = s->user;
        if (s->kind == NS_MNT) return view_free((View *)s); /* (later: whoever lets go may have the tree) */
        if (s->kind == NS_IPC || s->kind == NS_NET) {
            uint64_t f = spin_lock(&over_lock);
            s->later = over, over = s, wq_wake(&over_wait, 1);
            spin_unlock(&over_lock, f);
            return;
        }
        if (s->kind == NS_TIME && ((TimeNs *)s)->root) vdso_gone(((TimeNs *)s)->root);
        if (s->kind == NS_PID) ns_put(&((PidNs *)s)->parent->ns);
        if (s->kind == NS_CGROUP) cgroup_put(((CgNs *)s)->root);
        if (s->kind == NS_USER) kfree(((UserNs *)s)->map[0]), kfree(((UserNs *)s)->map[1]);
        kfree(s), s = &u->ns;
    }
}
static void *ns_new(size_t size, int kind, UserNs *u)
{
    Ns *s = kzalloc(size);
    if (s) s->refs = 1, s->kind = (uint8_t)kind, s->ino = ns_number(), s->user = u, ns_ref(&u->ns);
    return s;
}
Nses *nses(void)
{
    Thread *t = this_thread();
    return t && t->nses ? t->nses : &nses0;
}
Nses *nses_ref(Nses *s)
{
    if (s) atomic_fetch_add(&s->refs, 1);
    return s;
}
void nses_put(Nses *s)
{
    if (!s || atomic_fetch_sub(&s->refs, 1) != 1) return;
    ns_put(&s->uts->ns), ns_put(&s->kids->ns), ns_put(&s->cg->ns), ns_put((Ns *)s->ipc), ns_put(&s->net->ns), ns_put(&s->time->ns), ns_put(&s->later->ns), kfree(s);
}
static Nses *nses_copy(const Nses *s)
{
    Nses *n = kmalloc(sizeof *n);
    if (n) *n = (Nses){1, s->uts, s->kids, s->cg, s->ipc, s->net, s->time, s->later}, ns_ref(&n->time->ns), ns_ref(&n->later->ns), ns_ref((Ns *)n->ipc), ns_ref(&n->net->ns), ns_ref(&n->uts->ns), ns_ref(&n->kids->ns), ns_ref(&n->cg->ns);
    return n;
}

/* ---- the time since boot ---- */

static uint64_t number(const char **s, bool *ok)
{
    uint64_t v = 0;
    while (**s == ' ' || **s == '\t') ++*s;
    if (**s < '0' || **s > '9') *ok = false;
    while (**s >= '0' && **s <= '9' && v < 1ull << 32) v = v * 10 + (uint64_t)(*(*s)++ - '0');
    return v;
}

int64_t clock_ahead(uint64_t clock)
{
    const TimeNs *t = nses()->time;
    return clock == 1 || clock == 4 || clock == 6 ? t->mono : clock == 7 || clock == 9 ? t->boot : 0;
}
long nses_ready(Nses *s)
{
    TimeNs *t = s ? s->later : nullptr;
    if (!t || t->root || (!t->mono && !t->boot)) return 0;
    atomic_store(&t->used, true);
    return (t->root = vdso_new(t->mono, t->boot)) ? 0 : -ENOMEM; /* (nobody else is in it yet) */
}
long nses_now(Nses **s, Space *space)
{
    Nses *n = *s, *was = n;
    if (!n || n->time == n->later) return 0;
    TimeNs *t = n->later;
    if (nses_ready(n) || !(n = nses_copy(was))) return -ENOMEM;
    atomic_store(&t->used, true);
    if (space && !vdso_map(space, t, true)) return nses_put(n), -ENOMEM;
    ns_put(&n->time->ns), n->time = (TimeNs *)ns_ref(&t->ns);
    Proc *p = this_thread()->proc;
    uint64_t f = p ? spin_lock(&p->sig) : 0; /* (others look: proc_ns) */
    *s = n;
    if (p) spin_unlock(&p->sig, f);
    return nses_put(was), 0;
}
void time_text(Text *x, const TimeNs *t)
{
    for (int i = 0; i < 2; i++) {
        const int64_t v = i ? t->boot : t->mono, s = v >= 0 ? v / 1000000000 : -((-v + 999999999) / 1000000000);
        say(x, "%s %10ld %9ld\n", i ? "boottime  " : "monotonic ", s, v - s * 1000000000);
    }
}
long time_set(TimeNs *t, const char *s) /* lines: a clock, and by how many seconds and nanoseconds */
{
    int64_t v[2] = {t->mono, t->boot};
    if (!can_in(t->ns.user, CAP_SYS_TIME)) return -EPERM;
    for (int lines = 0; *s; lines++) {
        const int which = !strncmp(s, "monotonic ", 10) || !strncmp(s, "1 ", 2) ? 0 : !strncmp(s, "boottime ", 9) || !strncmp(s, "7 ", 2) ? 1 : 2;
        bool ok = which < 2 && lines < 2;
        while (*s > ' ') s++;
        while (*s == ' ') s++;
        const bool back = *s == '-';
        s += back;
        const int64_t sec = (int64_t)number(&s, &ok), ns = (int64_t)number(&s, &ok);
        while (*s == ' ' || *s == '\t') s++;
        if (!ok || (*s && *s != '\n') || ns > 999999999) return -EINVAL;
        if (sec > 1ll << 32) return -ERANGE;
        v[which] = (back ? -sec : sec) * 1000000000 + ns;
        if ((int64_t)now_ns() + v[which] < 0) return -ERANGE;
        s += *s == '\n';
    }
    if (atomic_load(&t->used)) return -EACCES;
    return t->mono = v[0], t->boot = v[1], 0;
}

/* ---- users ---- */

uint32_t id_in(const UserNs *u, int group, uint32_t id) /* as the kernel knows it; ~0: nobody is called that there */
{
    if (u == &user0) return id;
    const IdMap *m = atomic_load(&u->map[group]);
    for (uint32_t i = 0; m && i < m->n; i++)
        if (id - m->v[i].in < m->v[i].n) return id - m->v[i].in + m->v[i].out;
    return NONE;
}
uint32_t id_out(const UserNs *u, int group, uint32_t id) /* what the kernel knows by that number is called there; ~0: it has no name there */
{
    if (u == &user0) return id;
    const IdMap *m = atomic_load(&u->map[group]);
    for (uint32_t i = 0; m && i < m->n; i++)
        if (id - m->v[i].out < m->v[i].n) return id - m->v[i].out + m->v[i].in;
    return NONE;
}
static uint32_t said(const UserNs *u, int group, uint32_t id)
{
    uint32_t r = id_out(u, group, id);
    return r == NONE && id != NONE ? 65534 : r;
}
UserNs *user_here(void)
{
    Thread *t = this_thread();
    return t && t->proc ? t->proc->cred.user : &user0;
}
uint32_t uid_said(uint32_t id) { return said(user_here(), 0, id); }
uint32_t gid_said(uint32_t id) { return said(user_here(), 1, id); }
uint32_t uid_said_to(const Proc *p, uint32_t id) { return said(p->cred.user, 0, id); }
bool user_below(const UserNs *u, const UserNs *top) /* or it itself */
{
    while (u->level > top->level) u = u->ns.user;
    return u == top;
}
static long user_new(const Cred *c, UserNs **new)
{
    if (c->user->level > 31) return -ENOSPC;
    if (id_out(c->user, 0, c->euid) == NONE || id_out(c->user, 1, c->egid) == NONE) return -EPERM;
    UserNs *u = *new = ns_new(sizeof *u, NS_USER, c->user);
    if (!u) return -ENOMEM;
    u->level = c->user->level + 1, u->owner = c->euid, u->group = c->egid, u->no_groups = c->user->no_groups;
    return 0;
}
enum { MAY_SET = 1, MAY_ADMIN = 2 };
uint64_t user_opened(UserNs *u, int group) /* what who opens a file with a map may do; it counts when he writes, whoever that then is */
{
    const Cred *c = &this_thread()->proc->cred;
    return (u != &user0 && can_in(u->ns.user, group ? CAP_SETGID : CAP_SETUID) ? MAY_SET : 0) | (can_in(u, CAP_SYS_ADMIN) ? MAY_ADMIN : 0) | (uint64_t)c->euid << 32;
}
long user_map(UserNs *u, int group, const char *t, uint64_t opened)
{
    const Cred *c = &this_thread()->proc->cred;
    if (u == &user0 || !(opened & MAY_ADMIN) || (c->user != u && c->user != u->ns.user)) return -EPERM;
    if (atomic_load(&u->map[group])) return -EPERM;
    IdMap *m = kmalloc(sizeof *m + RUNS * sizeof m->v[0]);
    if (!m) return -ENOMEM;
    m->n = 0;
    long r = 0;
    while (*t && !r) { /* lines: from here on, that there, so many */
        bool ok = true;
        uint64_t in = number(&t, &ok), out = number(&t, &ok), n = number(&t, &ok);
        while (*t == ' ' || *t == '\t') t++;
        if (!ok || (*t && *t != '\n') || m->n == RUNS || !n || in + n > NONE || out + n > NONE) r = -EINVAL;
        for (uint32_t i = 0; !r && i < m->n; i++)
            if ((in < (uint64_t)m->v[i].in + m->v[i].n && m->v[i].in < in + n) || (out < (uint64_t)m->v[i].out + m->v[i].n && m->v[i].out < out + n)) r = -EINVAL;
        if (!r) m->v[m->n++] = (IdRun){(uint32_t)in, (uint32_t)out, (uint32_t)n};
        t += *t == '\n';
    }
    if (!r && !m->n) r = -EINVAL;
    bool mine = !r && m->n == 1 && m->v[0].n == 1 && c->euid == (uint32_t)(opened >> 32) && c->euid == u->owner &&
                id_in(u->ns.user, group, m->v[0].out) == (group ? c->egid : c->euid) && (!group || u->no_groups); /* only himself: anybody may */
    if (!r && !mine && !((opened & MAY_SET) && can_in(u->ns.user, group ? CAP_SETGID : CAP_SETUID))) r = -EPERM;
    for (uint32_t i = 0; !r && i < m->n; i++) {
        uint32_t first = id_in(u->ns.user, group, m->v[i].out), last = id_in(u->ns.user, group, m->v[i].out + m->v[i].n - 1);
        if (first == NONE || last - first != m->v[i].n - 1) r = -EPERM;
        m->v[i].out = first;
    }
    uint64_t f = spin_lock(&lock);
    if (!r && atomic_load(&u->map[group])) r = -EPERM;
    if (!r) atomic_store(&u->map[group], m);
    spin_unlock(&lock, f);
    if (r) kfree(m);
    return r;
}
void user_map_text(Text *x, const UserNs *u, int group)
{
    const UserNs *to = user_here();
    if (to == u && u != &user0) to = u->ns.user;
    if (u == &user0) say(x, "%10u %10u %10u\n", 0, 0, NONE);
    const IdMap *m = atomic_load(&u->map[group]);
    for (uint32_t i = 0; m && i < m->n; i++) say(x, "%10u %10u %10u\n", m->v[i].in, id_out(to, group, m->v[i].out), m->v[i].n);
}
long user_groups(UserNs *u, const char *t, uint64_t opened) /* "deny": nobody in it may leave a group for good, and so get at what that is kept from */
{
    bool deny = !strncmp(t, "deny", 4);
    if (!deny && strncmp(t, "allow", 5)) return -EINVAL;
    if (!(opened & MAY_ADMIN)) return -EPERM;
    uint64_t f = spin_lock(&lock);
    long r = deny ? (u == &user0 || (atomic_load(&u->map[1]) && !u->no_groups) ? -EPERM : 0) : u->no_groups ? -EPERM : 0;
    if (!r && deny) u->no_groups = true;
    spin_unlock(&lock, f);
    return r;
}

/* ---- the machine's names ---- */

void uts_name(bool domain, char s[65])
{
    uint64_t f = spin_lock(&lock);
    memcpy(s, domain ? nses()->uts->domain : nses()->uts->host, 65);
    spin_unlock(&lock, f);
}
long uts_set(bool domain, const char *t, size_t n)
{
    char s[65] = "";
    Uts *u = nses()->uts;
    if (!can_in(u->ns.user, CAP_SYS_ADMIN)) return -EPERM;
    if (n > 64) return -EINVAL;
    memcpy(s, t, n);
    uint64_t f = spin_lock(&lock);
    memcpy(domain ? u->domain : u->host, s, sizeof s);
    spin_unlock(&lock, f);
    return 0;
}

/* ---- new ones, and into others ---- */

#define OTHERS (NEWCGROUP | NEWUTS | NEWPID | NEWIPC | NEWNET | NEWTIME)
/* Of what `flags` ask for p gets its own: a process that is just being made, or the caller. *s: what its thread sees besides. */
long spaces_own(Proc *p, uint64_t flags, Nses **s)
{
    if (!(flags & (OTHERS | NEWUSER | NEWNS))) return 0;
    Cred c = cred_of(p);
    long r = 0;
    Nses *n = nullptr;
    if (flags & NEWUSER) {
        UserNs *u;
        if (!(r = view_chrooted(p) ? -EPERM : user_new(&c, &u))) ns_put(&c.user->ns), cred_enter(&c, u);
    }
    if (!r && (flags & (OTHERS | NEWNS)) && !(c.eff >> CAP_SYS_ADMIN & 1)) r = -EPERM;
    if (!r && (flags & OTHERS) && !(n = nses_copy(*s))) r = -ENOMEM;
    if (!r && (flags & NEWUTS)) {
        Uts *u = ns_new(sizeof *u, NS_UTS, c.user), *was = n->uts;
        uint64_t f = spin_lock(&lock);
        if (u) memcpy(u->host, was->host, sizeof u->host), memcpy(u->domain, was->domain, sizeof u->domain), n->uts = u;
        spin_unlock(&lock, f);
        u ? ns_put(&was->ns) : (void)(r = -ENOMEM);
    }
    if (!r && (flags & NEWCGROUP)) {
        CgNs *g = ns_new(sizeof *g, NS_CGROUP, c.user);
        if (g) g->root = cgroup_of(this_thread()->proc), ns_put(&n->cg->ns), n->cg = g;
        else r = -ENOMEM;
    }
    if (!r && (flags & NEWIPC)) {
        IpcNs *i = ns_new(ipc_size, NS_IPC, c.user);
        if (i) ipc_new(i), ns_put((Ns *)n->ipc), n->ipc = i;
        else r = -ENOMEM;
    }
    if (!r && (flags & NEWNET)) {
        NetSpace *w = ns_new(sizeof *w, NS_NET, c.user);
        if (w) w->net.ns = &w->ns, net_begin(&w->net), ns_put(&n->net->ns), n->net = w;
        else r = -ENOMEM;
    }
    if (!r && (flags & NEWTIME)) {
        TimeNs *w = ns_new(sizeof *w, NS_TIME, c.user);
        if (w) w->mono = n->time->mono, w->boot = n->time->boot, ns_put(&n->later->ns), n->later = w;
        else r = -ENOMEM;
    }
    if (!r && (flags & NEWPID)) {
        PidNs *k = n->kids, *g = k->level + 1 == PID_DEEP ? nullptr : ns_new(sizeof *g, NS_PID, c.user);
        if (g) g->level = k->level + 1, g->parent = k /* with the reference */, g->next = 1, n->kids = g;
        else r = k->level + 1 == PID_DEEP ? -ENOSPC : -ENOMEM;
    }
    if (!r && (flags & NEWNS)) r = view_own(p, c.user);
    if (!r && (flags & NEWUSER)) {
        uint64_t f = spin_lock(&p->sig);
        Cred was = p->cred;
        p->cred = c, c = was;
        spin_unlock(&p->sig, f);
    }
    cred_put(&c);
    if (!r && n) {
        Nses *was = *s;
        uint64_t f = spin_lock(&p->sig); /* (others look: proc_ns) */
        *s = n;
        spin_unlock(&p->sig, f);
        nses_put(was);
    } else
        nses_put(n);
    return r;
}
static const uint64_t flag_of[NS_KINDS] = {[NS_MNT] = NEWNS, [NS_UTS] = NEWUTS, [NS_USER] = NEWUSER, [NS_PID] = NEWPID, [NS_CGROUP] = NEWCGROUP, [NS_IPC] = NEWIPC, [NS_NET] = NEWNET, [NS_TIME] = NEWTIME};
long sys_unshare(Proc *p, uint64_t flags)
{
    enum { VM = 0x100, FS = 0x200, FILES = 0x400, SIGHAND = 0x800, THREAD = 0x10000, SYSVSEM = 0x40000 };
    if (flags & ~(uint64_t)(VM | FS | FILES | SIGHAND | THREAD | SYSVSEM | NEWNS | NEWUSER | OTHERS)) return -EINVAL;
    if ((flags & (VM | SIGHAND | THREAD | NEWNS | NEWUSER)) && p->nthreads > 1) return -EINVAL;
    long r = flags & FILES ? files_own(p) : 0;
    if (flags & (SYSVSEM | NEWIPC)) sem_exit(p);
    return r ? r : spaces_own(p, flags, &this_thread()->nses);
}
static long enter(Proc *p, Ns *s)
{
    Thread *t = this_thread();
    Nses *n;
    if (s->kind == NS_USER) {
        UserNs *u = (UserNs *)s;
        if (u == p->cred.user || p->nthreads > 1) return -EINVAL;
        if (!can_in(u, CAP_SYS_ADMIN)) return -EPERM;
        Cred c = cred_of(p);
        ns_put(&c.user->ns), cred_enter(&c, (UserNs *)ns_ref(s));
        uint64_t f = spin_lock(&p->sig);
        Cred was = p->cred;
        p->cred = c;
        spin_unlock(&p->sig, f);
        return cred_put(&was), 0;
    }
    if (!can_in(s->user, CAP_SYS_ADMIN) || !can_in(p->cred.user, CAP_SYS_ADMIN)) return -EPERM;
    if (s->kind == NS_MNT) return p->nthreads > 1 ? -EINVAL : !can_in(p->cred.user, CAP_SYS_CHROOT) ? -EPERM : view_enter(p, (View *)s);
    if (s->kind == NS_PID) { /* for its children; only further down */
        const PidNs *k = (PidNs *)s;
        while (k->level > p->pids->level) k = k->parent;
        if (k != p->pids) return -EINVAL;
    }
    if (s->kind == NS_TIME && (p->nthreads > 1 || atomic_load(&p->space->refs) > 1)) return -87; /* EUSERS */
    if (!(n = nses_copy(t->nses))) return -ENOMEM;
    Ns *was = nullptr;
    ns_ref(s);
    if (s->kind == NS_UTS) was = &n->uts->ns, n->uts = (Uts *)s;
    if (s->kind == NS_PID) was = &n->kids->ns, n->kids = (PidNs *)s;
    if (s->kind == NS_CGROUP) was = &n->cg->ns, n->cg = (CgNs *)s;
    if (s->kind == NS_NET) was = &n->net->ns, n->net = (NetSpace *)s;
    if (s->kind == NS_IPC) was = (Ns *)n->ipc, n->ipc = (IpcNs *)s, sem_exit(p);
    if (s->kind == NS_TIME) { /* at once */
        was = &n->later->ns, n->later = (TimeNs *)s;
        const long r = nses_now(&n, p->space);
        if (r) return ns_put(was), nses_put(n), r;
    }
    ns_put(was);
    Nses *old = t->nses;
    uint64_t f = spin_lock(&p->sig);
    t->nses = n;
    spin_unlock(&p->sig, f);
    return nses_put(old), 0;
}
long sys_setns(Proc *p, uint64_t fd, uint64_t flags) /* a namespace's file; or a process, and the kinds of its namespaces */
{
    static const uint8_t order[] = {NS_USER, NS_UTS, NS_IPC, NS_NET, NS_PID, NS_CGROUP, NS_TIME, NS_MNT};
    File *f = fd_get(p, fd);
    if (!f) return -EBADF;
    long r = -EINVAL;
    if (f->node && f->node->made == NS_FILE) {
        if (!flags || flags == flag_of[f->node->ns->kind]) r = enter(p, f->node->ns);
    } else if (pidfd_pid(f) > 0 && flags) {
        uint64_t left = flags;
        r = proc_sees(pidfd_pid(f)) ? 0 : proc_there(pidfd_pid(f)) ? -EPERM : -ESRCH;
        for (unsigned i = 0; i < countof(order); i++) left &= ~flag_of[order[i]];
        if (!r && left) r = -EINVAL;
        for (unsigned i = 0; !r && i < countof(order); i++) {
            if (!(flags & flag_of[order[i]])) continue;
            Ns *s = proc_ns(pidfd_pid(f), 0, order[i]);
            r = s ? enter(p, s) : -ESRCH;
            ns_put(s);
        }
    }
    file_put(f);
    return r;
}
Node *ns_node(Ns *s /* the reference is taken; or null */) /* it as a file */
{
    Node *x = s ? node_new(S_IFREG | 0444, nullptr) : nullptr;
    if (x) x->ns = s, x->ino = s->ino, x->dev = 4, x->made = NS_FILE, x->unnamed = true, x->uid = x->gid = 0;
    else ns_put(s);
    return x;
}
const char *ns_kind(int kind) { return ((const char *[]){"mnt", "uts", "ipc", "user", "pid", "net", "cgroup", "time"})[kind]; }
long ns_fd(Ns *s)
{
    Node *n = ns_node(s);
    return n ? node_open(this_thread()->proc, n, 0x80000 /* O_CLOEXEC */, true) : -ENOMEM;
}
long ns_ioctl(File *f, uint64_t cmd, uint64_t arg)
{
    Ns *s = f->node->ns, *to = nullptr;
    const UserNs *me = user_here();
    switch (cmd) {
    case 0xb701: /* NS_GET_USERNS */
        if (s == &user0.ns || !user_below(s->user, me)) return -EPERM;
        to = &s->user->ns;
        break;
    case 0xb702: /* NS_GET_PARENT */
        if (s->kind != NS_USER && s->kind != NS_PID) return -EINVAL;
        to = s->kind == NS_USER ? (s->user ? &s->user->ns : nullptr) : ((PidNs *)s)->parent ? &((PidNs *)s)->parent->ns : nullptr;
        if (!to || (s->kind == NS_USER ? !user_below((UserNs *)to, me) : ((PidNs *)to)->level < this_thread()->proc->pids->level)) return -EPERM;
        break;
    case 0xb703: return (long)flag_of[s->kind];                                                                                     /* NS_GET_NSTYPE */
    case 0xb704: return s->kind != NS_USER ? -EINVAL : copy_out(arg, &(uint32_t){uid_said(((UserNs *)s)->owner)}, 4) ? -EFAULT : 0; /* NS_GET_OWNER_UID */
    default: return -ENOTTY;
    }
    return ns_fd(ns_ref(to));
}
