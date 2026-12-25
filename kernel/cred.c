/* Who a process is, and what it may do: user and group ids, capabilities, and the calls that change them, as on Linux. A process has one set of
   them for all its threads (the C library makes them agree on Linux). Root's powers are its capabilities; where they are asked for, can() says. */
#include "fs.h"

enum { NOROOT = 1, NO_FIXUP = 4, KEEP_CAPS = 16, KEEP_CAPS_LOCKED = 32, NO_AMBIENT_RAISE = 64 }; /* securebits */
#define CAP(c)   (1ull << (c))
#define FS_CAPS  (CAP(CAP_CHOWN) | CAP(CAP_DAC_OVERRIDE) | CAP(CAP_DAC_READ_SEARCH) | CAP(CAP_FOWNER) | CAP(CAP_FSETID) | CAP(CAP_MKNOD) | CAP(9) | CAP(32))
#define SAME     0xffffffffu /* an id that is to stay as it is */

void cred_root(Cred *c) { *c = (Cred){.user = (UserNs *)ns_ref(&user0.ns), .eff = ALL_CAPS, .perm = ALL_CAPS, .bound = ALL_CAPS}; }
static Groups *groups_ref(Groups *g)
{
    if (g) atomic_fetch_add(&g->refs, 1);
    return g;
}
static void groups_put(Groups *g)
{
    if (g && atomic_fetch_sub(&g->refs, 1) == 1) kfree(g);
}
Cred cred_of(Proc *p) /* a copy, with a reference to its groups */
{
    uint64_t f = spin_lock(&p->sig);
    Cred c = p->cred;
    groups_ref(c.groups), ns_ref(&c.user->ns);
    spin_unlock(&p->sig, f);
    return c;
}
void cred_put(Cred *c) { groups_put(c->groups), ns_put(&c->user->ns), c->groups = nullptr, c->user = nullptr; }
void cred_enter(Cred *c, UserNs *u) { c->user = u, c->secure = 0, c->inh = c->amb = 0, c->eff = c->perm = c->bound = ALL_CAPS; }

/* What the running thread may do. access(2) asks as the real user. */
static uint64_t caps(const Thread *t)
{
    const Cred *c = &t->proc->cred;
    return t->as_real && !(c->secure & NO_FIXUP) ? (c->uid ? 0 : c->perm) : c->eff;
}
static bool may(const Cred *c, uint64_t eff, const UserNs *u, int cap) /* over what is u's: who has it there or above, or made one on the way down to it */
{
    for (;; u = u->ns.user) {
        if (u == c->user) return eff & CAP(cap);
        if (u->level <= c->user->level) return false;
        if (u->ns.user == c->user && u->owner == c->euid) return true;
    }
}
bool cred_can(const Cred *c, const UserNs *u, int cap) { return may(c, c->eff, u, cap); }
bool can_in(const UserNs *u, int cap)
{
    Thread *t = this_thread();
    return !t->proc || may(&t->proc->cred, caps(t), u, cap);
}
bool can(int cap) { return can_in(&user0, cap); }
bool can_here(int cap) { return can_in(user_here(), cap); }
bool can_over(const Node *n, int cap)
{
    const UserNs *u = user_here();
    if (!can_in(u, cap)) return false;
    if (u == &user0) return true;
    uint32_t uid, gid;
    node_owner(n, &uid, &gid);
    return id_out(u, 0, uid) != SAME && id_out(u, 1, gid) != SAME;
}
uint32_t my_uid(void)
{
    Thread *t = this_thread();
    return !t->proc ? 0 : t->as_real ? t->proc->cred.uid : t->proc->cred.fsuid;
}
static bool in(const Groups *g, uint32_t gid) /* (they are in order) */
{
    uint32_t a = 0, b = g ? g->n : 0;
    while (a < b) {
        uint32_t m = (a + b) / 2;
        if (g->id[m] == gid) return true;
        *(g->id[m] < gid ? &a : &b) = g->id[m] < gid ? m + 1 : m;
    }
    return false;
}
bool in_group(uint32_t gid)
{
    Thread *t = this_thread();
    if (!t->proc) return !gid;
    uint64_t f = spin_lock(&t->proc->sig);
    const Cred *c = &t->proc->cred;
    bool r = gid == (t->as_real ? c->gid : c->fsgid) || in(c->groups, gid);
    spin_unlock(&t->proc->sig, f);
    return r;
}
void made_owner(const Node *n, uint32_t *uid, uint32_t *gid) { proc_owner(n->pid, n->made == PROC_PID || n->made == PID_TASK, uid, gid); }
long node_asked(const Node *n, uint32_t want)
{
    Thread *t = this_thread();
    uint32_t mode = n->mode, uid, gid;
    if (!t->proc) return 0;
    if (n->fuse) {
        const long r = fuse_may(n, want);
        if (r <= 0) return r;
    }
    bool dir = TYPE(n) == S_IFDIR;
    uint64_t c = caps(t);
    if (t->proc->cred.user != &user0 && (c & (CAP(CAP_DAC_OVERRIDE) | CAP(CAP_DAC_READ_SEARCH))) && !can_over(n, c & CAP(CAP_DAC_OVERRIDE) ? CAP_DAC_OVERRIDE : CAP_DAC_READ_SEARCH)) c &= CAP(CAP_NET_ADMIN);
    if (n->made == NET_KNOB6 && (c & CAP(CAP_NET_ADMIN))) return 0; /* (as Linux has it: who may set up the network) */
    if ((c & CAP(CAP_DAC_OVERRIDE)) && (dir || !(want & 1) || (mode & 0111))) return 0;
    if ((c & CAP(CAP_DAC_READ_SEARCH)) && (dir ? !(want & 2) : want == 4)) return 0;
    if ((n->made == PID_FDS || n->made == PID_FDINFOS) && n->pid == t->proc->pid) return 0; /* one's own, whoever one has become */
    node_owner(n, &uid, &gid);
    if (n->listed && !n->fuse && my_uid() != uid) return acl_may(n, gid, want);
    mode >>= my_uid() == uid ? 6 : in_group(gid) ? 3 : 0;
    return (mode & want) == want ? 0 : -EACCES;
}
bool node_mine(const Node *n) /* the running thread may do what a file's owner may */
{
    uint32_t uid, gid;
    node_owner(n, &uid, &gid);
    return my_uid() == uid || can_over(n, CAP_FOWNER);
}
/* May the running thread look into that process: its memory, its files? */
bool cred_sees(const Proc *p)
{
    const Proc *me = this_thread()->proc;
    if (!me || me == p || can_in(p->cred.user, CAP_SYS_PTRACE)) return true;
    const Cred *a = &me->cred, *b = &p->cred;
    return !p->cred.hidden && a->user == b->user && !(b->perm & ~a->eff) && a->fsuid == b->uid && a->fsuid == b->euid && a->fsuid == b->suid && a->fsgid == b->gid && a->fsgid == b->egid && a->fsgid == b->sgid;
}
bool cred_signals(const Proc *from, const Proc *to, int sig)
{
    const Cred *a = &from->cred, *b = &to->cred;
    return from == to || a->euid == b->suid || a->euid == b->uid || a->uid == b->suid || a->uid == b->uid || cred_can(a, b->user, CAP_KILL) || (sig == 18 /* SIGCONT */ && from->sid == to->sid);
}

static uint32_t root_of(const Cred *c) { return id_in(c->user, 0, 0); } /* (~0, whom nobody is: there is none in its namespace yet) */

/* c, of a process that starts the program in n, as it is afterwards. -EPERM: the program is to have powers that this process can never get. c->raised:
   it has some that whoever started it need not have. */
long cred_exec(Cred *c, const Node *n, bool bare /* on a mount from which nobody gets any */)
{
    Powers w = {0};
    uint32_t euid = c->euid, egid = c->egid;
    uint64_t was = c->perm;
    bool own = !bare && attr_powers(n, c->user, &w); /* the program's own (setcap) */
    const uint32_t root = root_of(c);
    bare |= c->user != &user0 && (id_out(c->user, 0, n->uid) == SAME || id_out(c->user, 1, n->gid) == SAME);
    if (!bare && !c->no_new && (n->mode & 04000)) c->euid = n->uid;
    if (!bare && !c->no_new && (n->mode & 02010) == 02010) c->egid = n->gid;
    bool other = c->euid != euid || c->egid != egid;
    c->perm = (c->bound & w.perm) | (c->inh & w.inh);
    if (w.eff && (w.perm & ~c->perm)) return -EPERM;
    if (!(c->secure & NOROOT) && !(own && c->euid == root && c->uid != root)) {
        if (c->uid == root || c->euid == root) c->perm = c->bound | c->inh;
        if (c->euid == root) w.eff = true;
    }
    if (c->no_new) c->perm &= was;
    if (own || other) c->amb = 0;
    c->perm |= c->amb, c->eff = w.eff ? c->perm : c->amb;
    c->suid = c->fsuid = c->euid, c->sgid = c->fsgid = c->egid;
    c->secure &= (uint8_t)~KEEP_CAPS;
    c->raised = c->euid != c->uid || c->egid != c->gid || (c->uid != root && (c->perm & ~c->amb));
    c->hidden = c->raised || node_may(n, 4);
    return 0;
}

/* ---- changes ---- */

static void changed(Proc *p, const Cred *was) /* p->sig held */
{
    const Cred *c = &p->cred;
    if (c->euid != was->euid || c->egid != was->egid || c->fsuid != was->fsuid || c->fsgid != was->fsgid || (c->perm & ~was->perm)) p->cred.hidden = true, p->pdeath = 0;
}
static void after_uids(Cred *c, const Cred *was) /* root's powers go with the last of its ids, and come back with the effective one */
{
    const uint32_t root = root_of(c);
    if (c->secure & NO_FIXUP) return;
    if ((was->uid == root || was->euid == root || was->suid == root) && c->uid != root && c->euid != root && c->suid != root) {
        if (!(c->secure & KEEP_CAPS)) c->perm = c->eff = 0;
        c->amb = 0;
    }
    if (was->euid == root && c->euid != root) c->eff = 0;
    if (was->euid != root && c->euid == root) c->eff = c->perm;
}
static bool one_of(uint32_t id, const uint32_t v[3]) { return id == SAME || id == v[0] || id == v[1] || id == v[2]; }
/* The six that set ids; v: the real, effective and saved one, of users and of groups alike. */
static long set_ids(Proc *p, int how, bool group, uint32_t r, uint32_t e, uint32_t s)
{
    enum { ONE, TWO, THREE };
    for (int i = 0; i < 3; i++) {
        uint32_t *x = i == 0 ? &r : i == 1 ? &e : &s;
        if (*x != SAME && (*x = id_in(p->cred.user, group, *x)) == SAME) return -EINVAL;
    }
    uint64_t f = spin_lock(&p->sig);
    Cred was = p->cred, *c = &p->cred;
    uint32_t old[3] = {group ? c->gid : c->uid, group ? c->egid : c->euid, group ? c->sgid : c->suid}, v[3] = {old[0], old[1], old[2]};
    bool any = c->eff & CAP(group ? CAP_SETGID : CAP_SETUID), ok = true;
    if (how == ONE) {
        ok = r != SAME && (any || r == old[0] || r == old[2]);
        v[1] = r;
        if (any) v[0] = v[2] = r;
    } else if (how == TWO) {
        ok = any || ((r == SAME || r == old[0] || r == old[1]) && one_of(e, old));
        if (r != SAME) v[0] = r;
        if (e != SAME) v[1] = e;
        if (r != SAME || (e != SAME && e != old[0])) v[2] = v[1];
    } else {
        ok = any || (one_of(r, old) && one_of(e, old) && one_of(s, old));
        if (r != SAME) v[0] = r;
        if (e != SAME) v[1] = e;
        if (s != SAME) v[2] = s;
    }
    if (ok && group) c->gid = v[0], c->egid = c->fsgid = v[1], c->sgid = v[2];
    if (ok && !group) c->uid = v[0], c->euid = c->fsuid = v[1], c->suid = v[2], after_uids(c, &was);
    if (ok) changed(p, &was);
    spin_unlock(&p->sig, f);
    return ok ? 0 : how == ONE && r == SAME ? -EINVAL : -EPERM;
}
static long set_fs_id(Proc *p, bool group, uint32_t id) /* what it was, whether or not it is another now */
{
    uint64_t f = spin_lock(&p->sig);
    Cred was = p->cred, *c = &p->cred;
    uint32_t *at = group ? &c->fsgid : &c->fsuid, old = *at, v[3] = {group ? c->gid : c->uid, group ? c->egid : c->euid, group ? c->sgid : c->suid};
    const uint32_t root = root_of(c);
    id = id_in(c->user, group, id);
    if (id != SAME && (id == old || one_of(id, v) || (c->eff & CAP(group ? CAP_SETGID : CAP_SETUID)))) {
        *at = id;
        if (!group && !(c->secure & NO_FIXUP)) c->eff = old == root && id != root ? c->eff & ~FS_CAPS : old != root && id == root ? c->eff | (c->perm & FS_CAPS) : c->eff;
        changed(p, &was);
    }
    spin_unlock(&p->sig, f);
    return group ? gid_said(old) : uid_said(old);
}
static long set_groups(Proc *p, uint64_t n, uint64_t ulist)
{
    const UserNs *u = p->cred.user;
    if (!can_here(CAP_SETGID) || (u != &user0 && (u->no_groups || !atomic_load(&u->map[1])))) return -EPERM;
    if (n > 65536) return -EINVAL;
    Groups *g = n ? kmalloc(sizeof *g + n * 4) : nullptr;
    if (n && !g) return -ENOMEM;
    if (g) {
        g->refs = 1, g->n = (uint32_t)n;
        if (copy_in(g->id, ulist, n * 4)) return kfree(g), -EFAULT;
        for (uint64_t i = 0; i < n; i++)
            if ((g->id[i] = id_in(u, 1, g->id[i])) == SAME && u != &user0) return kfree(g), -EINVAL;
        for (uint64_t gap = n / 2; gap; gap /= 2)
            for (uint64_t i = gap; i < n; i++)
                for (uint64_t j = i; j >= gap && g->id[j - gap] > g->id[j]; j -= gap) {
                    uint32_t t = g->id[j];
                    g->id[j] = g->id[j - gap], g->id[j - gap] = t;
                }
    }
    uint64_t f = spin_lock(&p->sig);
    Groups *old = p->cred.groups;
    p->cred.groups = g;
    spin_unlock(&p->sig, f);
    groups_put(old);
    return 0;
}
static long get_groups(Proc *p, int size, uint64_t ulist)
{
    Cred c = cred_of(p);
    long n = c.groups ? c.groups->n : 0, r = size < 0 || (size && size < n) ? -EINVAL : n;
    for (long i = 0; r > 0 && size && i < n; i++)
        if (copy_out(ulist + 4 * (uint64_t)i, &(uint32_t){gid_said(c.groups->id[i])}, 4)) r = -EFAULT;
    cred_put(&c);
    return r;
}
static long cap_call(Proc *p, uint64_t uhead, uint64_t udata, bool set)
{
    struct {
        uint32_t version;
        int32_t pid;
    } h;
    struct {
        uint32_t eff, perm, inh;
    } d[2] = {0};
    if (copy_in(&h, uhead, sizeof h)) return -EFAULT;
    uint64_t n = h.version == 0x20080522 || h.version == 0x20071026 ? 2 : h.version == 0x19980330 ? 1 : 0;
    if (!n) return copy_out(uhead, &(uint32_t){0x20080522}, 4) ? -EFAULT : !set && !udata ? 0 : -EINVAL;
    if (h.pid < 0) return -EINVAL;
    if (!set) {
        Cred c;
        if (!h.pid || (h.pid = pid_real(h.pid)) == p->pid) c = cred_of(p);
        else if (!proc_cred(h.pid, &c)) return -ESRCH;
        for (int i = 0; i < 2; i++) d[i].eff = (uint32_t)(c.eff >> 32 * i), d[i].perm = (uint32_t)(c.perm >> 32 * i), d[i].inh = (uint32_t)(c.inh >> 32 * i);
        cred_put(&c);
        return udata && copy_out(udata, d, n * sizeof *d) ? -EFAULT : 0;
    }
    h.pid = pid_real(h.pid);
    if (h.pid && h.pid != p->pid && h.pid != this_thread()->tid) return -EPERM;
    if (copy_in(d, udata, n * sizeof *d)) return -EFAULT;
    uint64_t eff = (d[0].eff | (uint64_t)d[1].eff << 32) & ALL_CAPS, perm = (d[0].perm | (uint64_t)d[1].perm << 32) & ALL_CAPS, inh = (d[0].inh | (uint64_t)d[1].inh << 32) & ALL_CAPS;
    uint64_t f = spin_lock(&p->sig);
    Cred *c = &p->cred;
    bool ok = !(perm & ~c->perm) && !(eff & ~perm) && !(inh & ~(c->inh | c->bound)) && ((c->eff & CAP(CAP_SETPCAP)) || !(inh & ~(c->inh | c->perm)));
    if (ok) c->eff = eff, c->perm = perm, c->inh = inh, c->amb &= perm & inh;
    spin_unlock(&p->sig, f);
    return ok ? 0 : -EPERM;
}
long cred_prctl(Proc *p, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
    enum { GET_KEEPCAPS = 7, SET_KEEPCAPS, CAPBSET_READ = 23, CAPBSET_DROP, GET_SECUREBITS = 27, SET_SECUREBITS, SET_NO_NEW_PRIVS = 38, GET_NO_NEW_PRIVS, AMBIENT = 47, IS_SET = 1, RAISE, LOWER, CLEAR };
    Cred *w = &p->cred;
    long r = 0;
    uint64_t f;
    if ((a == CAPBSET_READ || a == CAPBSET_DROP) && b > 40) return -EINVAL;
    if ((a == SET_KEEPCAPS && b > 1) || (a == SET_NO_NEW_PRIVS && (b != 1 || c || d || e)) || (a == GET_NO_NEW_PRIVS && (b || c || d || e))) return -EINVAL;
    if (a == AMBIENT && (b < IS_SET || b > CLEAR || (b == CLEAR ? c : c > 40) || d || e)) return -EINVAL;
    f = spin_lock(&p->sig);
    switch (a) {
    case GET_KEEPCAPS: r = (w->secure & KEEP_CAPS) != 0; break;
    case SET_KEEPCAPS:
        if (w->secure & KEEP_CAPS_LOCKED) r = -EPERM;
        else w->secure = (uint8_t)((w->secure & ~KEEP_CAPS) | (b ? KEEP_CAPS : 0));
        break;
    case CAPBSET_READ: r = w->bound >> b & 1; break;
    case CAPBSET_DROP:
        if (!(w->eff & CAP(CAP_SETPCAP))) r = -EPERM;
        else w->bound &= ~CAP(b);
        break;
    case GET_SECUREBITS: r = w->secure; break;
    case SET_SECUREBITS: { /* the odd ones lock the even ones before them, and themselves */
        uint8_t locked = w->secure & 0xaa, fast = (uint8_t)(locked | locked >> 1);
        if (b > 0xff || ((b ^ w->secure) & fast) || !(w->eff & CAP(CAP_SETPCAP))) r = -EPERM;
        else w->secure = (uint8_t)b;
        break;
    }
    case SET_NO_NEW_PRIVS: w->no_new = true; break;
    case GET_NO_NEW_PRIVS: r = w->no_new; break;
    case AMBIENT:
        if (b == CLEAR) w->amb = 0;
        else if (b == IS_SET) r = w->amb >> c & 1;
        else if (b == LOWER) w->amb &= ~CAP(c);
        else if (!(w->perm & w->inh & CAP(c)) || (w->secure & NO_AMBIENT_RAISE)) r = -EPERM;
        else w->amb |= CAP(c);
        break;
    default: r = -EINVAL;
    }
    spin_unlock(&p->sig, f);
    return r;
}
long cred_syscall(Proc *p, uint64_t nr, const uint64_t a[6])
{
    uint32_t x = (uint32_t)a[0], y = (uint32_t)a[1], z = (uint32_t)a[2];
    const Cred *c = &p->cred;
    switch (nr) {
    case 102: return uid_said(c->uid);
    case 104: return gid_said(c->gid);
    case 107: return uid_said(c->euid);
    case 108: return gid_said(c->egid);
    case 105: case 106: return set_ids(p, 0, nr == 106, x, 0, 0);       /* setuid, setgid */
    case 113: case 114: return set_ids(p, 1, nr == 114, x, y, 0);       /* setreuid, setregid */
    case 117: case 119: return set_ids(p, 2, nr == 119, x, y, z);       /* setresuid, setresgid */
    case 118: return copy_out(a[0], &(uint32_t){uid_said(c->uid)}, 4) || copy_out(a[1], &(uint32_t){uid_said(c->euid)}, 4) || copy_out(a[2], &(uint32_t){uid_said(c->suid)}, 4) ? -EFAULT : 0; /* getresuid */
    case 120: return copy_out(a[0], &(uint32_t){gid_said(c->gid)}, 4) || copy_out(a[1], &(uint32_t){gid_said(c->egid)}, 4) || copy_out(a[2], &(uint32_t){gid_said(c->sgid)}, 4) ? -EFAULT : 0;
    case 122: case 123: return set_fs_id(p, nr == 123, x);
    case 115: return get_groups(p, (int)a[0], a[1]);
    case 116: return set_groups(p, a[0] & 0xffffffff, a[1]);
    case 125: case 126: return cap_call(p, a[0], a[1], nr == 126);
    }
    return -ENOSYS;
}
