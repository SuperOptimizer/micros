/* Processes: an address space, open files, a working directory, and threads that share them; made by fork, turned into
   another program by exec, ended by exit, a signal or a fault, and waited for by their parent. What a process asks for
   it gets at once: memory is there when mmap or brk returns, and fork copies all that a process can write there and then,
   which is why a program that only wants to start another should use vfork or posix_spawn (which borrow the parent's
   memory until the exec). The exception is the stack, which starts small and grows when touched.
   A thread is the scheduler's Thread with a user half; each stays on the processor it was started on. */
#include "fs.h"

#define ARG_MAX (1 * MiB) /* argv's and envp's strings together */
Spin procs; /* who is whose child, and how each one ended */
static Proc *all;
static Proc *dead; /* ended and nobody's to wait for: the reaper's */
static Thread *dead_threads; /* threads that ended before their process: the reaper's too, linked by pnext */
static WaitQ dead_wait;
#ifdef __aarch64__
extern char ucopy_end[], ucopy_fixup[];
#define IN_UCOPY(pc) ((pc) >= (uint64_t)ucopy && (pc) < (uint64_t)ucopy_end)
#else
extern char ucopy_faultq[], ucopy_fault[], ucopy_fixup[];
#define IN_UCOPY(pc) ((pc) == (uint64_t)ucopy_fault || (pc) == (uint64_t)ucopy_faultq)
#endif

static Proc *of(int pid) /* procs held */
{
    Proc *p = all;
    while (p && p->pid != pid) p = p->next;
    return p;
}
Thread *thread_of(int tid, Proc **at)
{
    for (Proc *p = all; p; p = p->next) {
        Thread *t;
        spin_acquire(&p->sig);
        for (t = p->threads; t && t->tid != tid;) t = t->pnext;
        spin_release(&p->sig);
        if (t) return *at = p, t; /* (it is not freed before its end has come by here) */
    }
    return nullptr;
}
static Thread *me(void) { return this_thread(); }

/* ---- numbers ---- */

int num_in(const PidNs *its, const int *nr, const PidNs *ns)
{
    const int l = ns->level;
    while (its && its->level > l) its = its->parent;
    return its == ns ? nr[l] : 0;
}
static int called(const Proc *p, const PidNs *ns) { return num_in(p->pids, p->nr, ns); }
static const PidNs *here(void) { return this_thread()->proc ? this_thread()->proc->pids : &pids0; }
static int find(const PidNs *ns, int n) /* procs held */
{
    if (!ns->level) return n;
    for (Proc *p = all; p; p = p->next)
        if (called(p, ns) == n) return p->pid;
    for (Proc *p = all; p; p = p->next) {
        if (!called(p, ns)) continue;
        int r = 0;
        spin_acquire(&p->sig);
        for (Thread *t = p->threads; t; t = t->pnext)
            if (t->nr[ns->level] == n) r = t->tid;
        spin_release(&p->sig);
        if (r) return r;
    }
    return this_thread()->proc ? trace_find(this_thread()->proc, n) : -1;
}
int pid_find(const PidNs *ns, int n)
{
    uint64_t f = spin_lock(&procs);
    int r = find(ns, n);
    spin_unlock(&procs, f);
    return r;
}
int pid_real(int n) { return n <= 0 || !here()->level ? n : pid_find(here(), n); }
int group_real(int n)
{
    const PidNs *ns = here();
    int r = -1;
    if (n <= 0 || !ns->level) return n;
    uint64_t f = spin_lock(&procs);
    for (Proc *p = all; p && r < 0; p = p->next)
        if (called(p, ns)) r = p->gr[ns->level] == n ? p->pgid : p->se[ns->level] == n ? p->sid : -1;
    spin_unlock(&procs, f);
    return r;
}
int pid_said(int pid)
{
    const PidNs *ns = here();
    int r = 0;
    if (!ns->level) return pid;
    uint64_t f = spin_lock(&procs);
    for (Proc *p = all; p && !r; p = p->next) {
        if (p->pid == pid) r = called(p, ns);
        spin_acquire(&p->sig);
        for (Thread *t = p->threads; t; t = t->pnext)
            if (t->tid == pid) r = num_in(p->pids, t->nr, ns);
        spin_release(&p->sig);
    }
    spin_unlock(&procs, f);
    return r;
}
static int group_called(int pgid, const PidNs *ns) /* procs held */
{
    if (!ns->level || pgid <= 0) return pgid;
    for (Proc *p = all; p; p = p->next)
        if ((p->pgid == pgid || p->sid == pgid) && called(p, ns)) return p->pgid == pgid ? p->gr[ns->level] : p->se[ns->level];
    return 0;
}
int group_said(int pgid)
{
    if (!here()->level) return pgid;
    uint64_t f = spin_lock(&procs);
    int r = group_called(pgid, here());
    spin_unlock(&procs, f);
    return r;
}
static void numbered(int nr[PID_DEEP], PidNs *ns) /* the next ones, in it and all above */
{
    memset(nr, 0, PID_DEEP * sizeof *nr);
    for (; ns; ns = ns->parent) nr[ns->level] = atomic_fetch_add(&ns->next, 1);
}
static Proc *cur(void) { return this_thread()->proc; }

uint64_t rand64(void)
{
    static atomic_ulong n;
    uint64_t v;
    if (cpu_features & CPU_RDRAND)
        for (int i = 0; i < 16; i++)
            if (rdrand(&v)) return v;
    v = atomic_fetch_add(&n, 0x9e3779b97f4a7c15) ^ rdtsc(); /* no hardware source: unpredictable enough for nothing important */
    v = (v ^ v >> 30) * 0xbf58476d1ce4e5b9;
    v = (v ^ v >> 27) * 0x94d049bb133111eb;
    return v ^ v >> 31;
}
long kbuf_in(void *dst, uint64_t src, uint64_t n)
{
    if (!this_thread()->kbuf || src < DMAP_BASE) return -EFAULT;
    memcpy(dst, (void *)src, n);
    return 0;
}
long kbuf_out(uint64_t dst, const void *src, uint64_t n)
{
    if (!this_thread()->kbuf || dst < DMAP_BASE) return -EFAULT;
    memcpy((void *)dst, src, n);
    return 0;
}
long copy_str(char *dst, uint64_t src, uint64_t max)
{
    for (uint64_t i = 0, c; i < max; i += c) { /* a page of the process's at a time, so nothing past the string's own pages is touched */
        c = MIN(max - i, PAGE - ((src + i) & (PAGE - 1)));
        if (copy_in(dst + i, src + i, c)) return -EFAULT;
        for (uint64_t j = i; j < i + c; j++)
            if (!dst[j]) return (long)j;
    }
    return -ENAMETOOLONG;
}

/* ---- address spaces ---- */

static Space *space_create(void)
{
    Space *s = kzalloc(sizeof *s);
    if (s && !(s->root = space_new())) kfree(s), s = nullptr;
    if (s) s->refs = 1;
    return s;
}
void space_put(Space *s) /* not the one this processor is on, if it is the last reference */
{
    if (atomic_fetch_sub(&s->refs, 1) != 1) return;
    vfio_gone(s);
    share_unmap(s, 0, USER_END);
    if (s->shms) shm_drop(s, 0, USER_END);
    areas_drop(s);
    space_free(s->root), library_trim();
    for (DevMap *m = s->devs, *n; m; m = n) n = m->next, file_put(m->f), kfree(m);
    for (int i = 0; i < 2; i++)
        if (s->image[i]) image_put(s->image[i]);
    for (Vma *v = s->vmas, *n; v; v = n) n = v->next, kfree(v);
    for (Vma *v = s->unforked, *n; v; v = n) n = v->next, kfree(v);
    aio_drop(s);
    for (Vma *v = s->undumped, *n; v; v = n) n = v->next, kfree(v);
    for (Vma *v = s->wiped, *n; v; v = n) n = v->next, kfree(v);
    for (Vma *v = s->locked, *n; v; v = n) n = v->next, kfree(v);
    kfree(s);
}
static Space *space_clone(Space *from) /* the caller's own, copied: fork */
{
    Space *s = space_create();
    Vma **pp = s ? &s->vmas : nullptr, *c = nullptr;
    if (!s) return nullptr;
    for (int i = 0; i < 2; i++)
        if (from->image[i]) s->image[i] = image_ref(from->image[i]);
    s->brk0 = from->brk0, s->brk = from->brk, s->looks = from->looks, memcpy(s->args, from->args, sizeof s->args), memcpy(s->aux, from->aux, sizeof s->aux);
    for (Vma *v = from->vmas; v && (c = kmalloc(sizeof *c)); v = v->next, pp = &c->next) *c = (Vma){v->start, v->end, nullptr}, *pp = c;
    bool ok = c || !from->vmas;
    for (const Vma *v = from->unforked; ok && v; v = v->next) ok = vma_remove(&s->vmas, v->start, v->end);
    if (ok) { /* no disk is writing to what is to be left to both: who writes to that gets another page */
        rw_lock(&from->lent, true);
        swap_ready(0); /* (if there is little left: a fork takes some for its tables, and cannot wait half way) */
        ok = !uvm_copy(s->root, from->root, from->unforked);
        rw_unlock(&from->lent);
    }
    for (const Vma *v = from->wiped; ok && v; v = v->next) ok = vma_add(&s->wiped, v->start, v->end) && !uvm_forget(s->root, v->start, v->end - v->start);
    for (const Vma *v = from->unforked; ok && v; v = v->next) ok = vma_remove(&s->wiped, v->start, v->end);
    for (const Vma *v = from->undumped; ok && v; v = v->next) ok = vma_add(&s->undumped, v->start, v->end);
    if (ok) areas_copy(s, from, from->unforked);
    ok = ok && share_copy(s, from, from->unforked) && shm_fork(s, from);
    if (!ok) space_put(s), s = nullptr;
    return s;
}

/* ---- the end of one ---- */

static void list(Proc *p) { p->next = all, all = p; } /* procs held */
static void unlist(Proc *p)
{
    Proc **pp = &all;
    while (*pp != p) pp = &(*pp)->next;
    *pp = p->next;
}
static void bury(Proc *p) /* procs held; p has ended, or is about to with no more use of itself */
{
    unlist(p);
    p->sibling = dead, dead = p;
    wq_wake(&dead_wait, 1);
}
static void reap(Proc *p) /* off every list */
{
    thread_join(p->last);
    cred_put(&p->cred), ns_put(&p->pids->ns);
    kfree(p);
}
static void reaper(void *)
{
    for (;;) {
        uint64_t f = spin_lock(&procs);
        while (!dead && !dead_threads) wq_sleep(&dead_wait, &procs);
        Proc *p = dead;
        Thread *t = p ? nullptr : dead_threads;
        if (p)
            dead = p->sibling;
        else
            dead_threads = t->pnext;
        spin_unlock(&procs, f);
        if (p) {
            reap(p);
            continue;
        }
        p = t->arg; /* a thread whose process lives on, or waits for just this before it ends */
        thread_join(t);
        f = spin_lock(&p->sig);
        p->unreaped--;
        wq_wake(&p->thread_wait, ALL);
        spin_unlock(&p->sig, f);
    }
}
void proc_init(void) { thread_spawn(reaper, nullptr, "reaper", 0), cgroup_start(), nses_init(); }

void proc_kill_threads(Proc *p, Thread *survivor, int status)
{
    if (!survivor && status == 9) p->killed = true;
    if (p->exiting && !p->survivor) { /* ending already: the first reason stands */
        for (Thread *o = p->threads; o && p->killed; o = o->pnext) thread_attention(o, ATT_KILL); /* (one may be stopped by who traces it) */
        return;
    }
    p->exiting = true, p->survivor = survivor;
    if (!survivor) p->status = status;
    for (Thread *o = p->threads; o; o = o->pnext)
        if (o != survivor) thread_attention(o, ATT_KILL);
}
void proc_exit(int status)
{
    Proc *p = cur();
    uint64_t f = spin_lock(&p->sig);
    proc_kill_threads(p, nullptr, status);
    spin_unlock(&p->sig, f);
    thread_die(status);
}
/* The calling thread ends. If others remain, that is all; the last one out ends the process with the status the
   process was ended with, or else its own. */
void thread_die(int status)
{
    Thread *t = me();
    Proc *p = t->proc;
    if (t->traced) trace_exit(status);
    keys_gone(&t->keyring);
    if (t->robust) futex_robust(t);
    if (t->tid_addr) { /* pthread_join waits for this */
        uint32_t zero = 0;
        if (!copy_out(t->tid_addr, &zero, 4)) futex_wake(p->space, t->tid_addr, 1);
    }
    uint64_t f = spin_lock(&p->sig);
    Thread **pp = &p->threads;
    while (*pp != t) pp = &(*pp)->pnext;
    *pp = t->pnext;
    bool last = !--p->nthreads;
    p->nhelpers -= t->helper;
    if (!last && p->nthreads == p->nhelpers && !p->exiting) proc_kill_threads(p, nullptr, status); /* only the kernel's own are left */
    if (p->exiting && p->survivor != t) status = p->survivor ? 0 : p->status;
    cgroup_tasks(p->cg, -1, true);
    thread_charge(t, now_ns());
    if (!last) p->spent[0] += t->spent[0], p->spent[1] += t->spent[1];
    wq_wake(&p->thread_wait, ALL);
    if (!last) {
        p->unreaped++;
        sig_unqueue(p, t->tid);
        sig_retarget(p); /* what this thread was going to take is another's now */
        spin_unlock(&p->sig, f);
        thread_leave_user();
        t->arg = p;
        f = spin_lock(&procs);
        trace_ended(t, p, status);
        t->pnext = dead_threads, dead_threads = t;
        wq_wake(&dead_wait, 1);
        spin_unlock(&procs, f);
        thread_exit();
    }
    if (!p->exiting || p->survivor) p->status = status;
    p->exiting = true, p->survivor = nullptr;
    while (p->unreaped) wq_sleep(&p->thread_wait, &p->sig); /* so that whoever waits for the process finds all of it gone */
    spin_unlock(&p->sig, f);
    alarm_cancel(p, true);
    f = spin_lock(&p->sig), sig_unqueue(p, 0), spin_unlock(&p->sig, f);
    tty_leave(p, true);
    sem_exit(p);
    keys_gone(&p->keyring), keys_gone(&p->session);
    if (p->space->shms && atomic_load(&p->space->refs) == 1) shm_drop(p->space, 0, USER_END); /* (while it is known who that is) */
    p->peak[0] = MAX(p->peak[0], space_there(p->space));
    thread_leave_user();
    space_put(p->space), files_put(p->files), place_put(p->cwd), place_put(p->root), ns_put((Ns *)p->ns), kfree(p->exe);
    nses_put(t->nses), t->nses = nullptr;
    thread_charge(t, now_ns()); /* giving everything back was its work too */
    p->spent[0] += t->spent[0], p->spent[1] += t->spent[1];
    cgroup_leave(p);
    f = spin_lock(&procs);
    PidNs *ns = p->pids;
    if (ns->first == p) { /* the first of a namespace: nobody in it outlives it */
        ns->over = true, ns->first = nullptr;
        for (bool any = true; any; any ? wq_sleep(&ns->gone, &procs) : (void)0) {
            any = false;
            for (Proc *o = all; o; o = o->next)
                if (o != p && !o->exited && called(o, ns)) any = true, sig_send(o, 0, 9, nullptr);
        }
    }
    Proc *heir = p->parent; /* its children are the next's who said it wants such, or the first process's; without one they are nobody's */
    while (heir && !(heir->heir && heir->pids == ns)) heir = heir->parent;
    if (!heir) heir = ns->level ? ns->first : of(1);
    if (heir && (heir == p || heir->exited)) heir = nullptr;
    for (Proc *c = p->children, *n; c; c = n) {
        n = c->sibling;
        if (c->pdeath && !c->exited) sig_send(c, 0, c->pdeath, &(SigInfo){.pid = called(p, c->pids)});
        c->parent = heir;
        if (heir && (!c->exited || c->trace /* who traces it hears of it first */ || !sig_child(heir, c))) {
            c->sibling = heir->children, heir->children = c;
            if (c->exited) wq_wake(&heir->child_wait, ALL);
            continue;
        }
        c->parent = nullptr, c->detached = true;
        if (c->exited && !c->trace) bury(c);
    }
    p->children = nullptr;
    p->exited = true, p->last = t;
    wq_wake(&p->event, ALL);
    for (PidNs *n = ns; n->level; n = n->parent) wq_wake(&n->gone, ALL);
    trace_ended(t, p, p->status);
    if (!trace_over(p)) proc_announce(p);
    spin_unlock(&procs, f); /* whoever waits for p owns it from here */
    poll_notify();
    thread_exit();
}
void proc_announce(Proc *p)
{
    if (p->parent && sig_child(p->parent, p)) { /* a parent that has said it will not wait */
        Proc **cp = &p->parent->children;
        while (*cp != p) cp = &(*cp)->sibling;
        *cp = p->sibling;
        p->parent = nullptr, p->detached = true;
    }
    if (p->parent)
        wq_wake(&p->parent->child_wait, ALL);
    else if (p->detached)
        bury(p);
}
/* A process as an open file (pidfd_open), to wait for its end with poll. Numbers are used once, so the number is enough. */
static bool lives(int pid)
{
    uint64_t f = spin_lock(&procs);
    Proc *p = of(pid);
    bool yes = p && !p->exited;
    spin_unlock(&procs, f);
    return yes;
}
static uint32_t pidfd_poll(File *f, uint32_t *stamp)
{
    stamp[0] = !lives((int)f->off), stamp[1] = 0;
    return stamp[0] ? POLLIN : 0;
}
static long pidfd_rw(File *, uint64_t, uint64_t, uint64_t) { return -EINVAL; }
static const FileOps pidfd_ops = {.name = "[pidfd]", .read = pidfd_rw, .write = pidfd_rw, .poll = pidfd_poll};
int pidfd_pid(File *f) { return f->ops == &pidfd_ops ? (int)f->off : -1; }
int pidfd_or_dir(File *f)
{
    const int pid = pidfd_pid(f);
    return pid > 0 || !f->node || f->node->made != PROC_PID ? pid : f->node->pid;
}
static long pidfd_of(Proc *p, int pid, uint32_t flags)
{
    File *f = file_new(&pidfd_ops, 2 | flags, nullptr);
    if (!f) return -ENOMEM;
    f->off = (uint64_t)pid;
    long r = fd_install(p, f, true);
    if (r < 0) file_put(f);
    return r;
}
long pidfd_open(Proc *p, uint64_t pid, uint64_t flags)
{
    enum { NONBLOCK = 0x800 };
    if ((int)pid <= 0 || (flags & ~(uint64_t)NONBLOCK)) return -EINVAL;
    uint64_t f = spin_lock(&procs);
    bool is = of((int)pid);
    spin_unlock(&procs, f);
    return is ? pidfd_of(p, (int)pid, (uint32_t)flags) : -ESRCH;
}
int proc_wait(Proc *p)
{
    uint64_t f = spin_lock(&procs);
    while (!p->exited) wq_sleep(&p->event, &procs);
    unlist(p);
    spin_unlock(&procs, f);
    int status = p->status;
    reap(p);
    return status;
}
void proc_times(Proc *p, uint64_t t[4])
{
    uint64_t f = spin_lock(&p->sig);
    t[0] = p->spent[0], t[1] = p->spent[1];
    for (Thread *o = p->threads; o; o = o->pnext) thread_times(o, t);
    spin_unlock(&p->sig, f);
    f = spin_lock(&procs);
    t[2] = p->kids[0], t[3] = p->kids[1];
    spin_unlock(&procs, f);
}
uint64_t space_there(const Space *s)
{
    uint64_t n = 0;
    for (uint64_t va = 0; (va = uvm_next(s->root, va, USER_END, true)) < USER_END;) {
        const UvmRun r = uvm_run(s->root, va);
        n += r.there, va = r.end;
    }
    return n * PAGE;
}
long put_rusage(uint64_t to, const uint64_t t[2], uint64_t peak)
{
    uint64_t r[18] = {t[0] / 1000000000, t[0] % 1000000000 / 1000, t[1] / 1000000000, t[1] % 1000000000 / 1000, peak / KiB};
    return copy_out(to, r, sizeof r);
}
/* A child's end, or that it stopped or goes on: its number and *status, and its time; 0: not yet, and nobody was to wait; or an error. KEEP: it stays
   to be asked about again. */
enum { NOHANG = 1, STOPPED = 2, ENDED = 4, CONTINUED = 8, KEEP = 0x1000000, WALL = 0x40000000, ANY_WAIT = 0xe0000000 /* WNOTHREAD, WALL, WCLONE */ }; /* waitid(2)'s, and wait4's but for ENDED, which it always means */
static long wait_for(Proc *p, long pid, uint32_t how, int *status, uint64_t t[3] /* and its peak */, int *code /* siginfo's */)
{
    uint64_t f = spin_lock(&procs);
    for (;;) {
        Proc **pp = &p->children, *c;
        bool any = false;
        t[0] = t[1] = t[2] = 0;
        int id = trace_wait(p, pid, how & KEEP, status, code, t, &any);
        if (id) {
            spin_unlock(&procs, f);
            return id;
        }
        for (; (c = *pp); pp = &c->sibling) { /* pid: that child; -1: any; 0 or -group: any in the group */
            if (pid > 0 ? c->pid != pid : pid != -1 && c->pgid != (pid ? -pid : p->pgid)) continue;
            if (!(how & WALL) && (c->parting != 17) != (how >> 31)) continue; /* (clone's other children are asked for by themselves) */
            any = true;
            if (c->exited ? (how & ENDED) && !c->trace : (c->news & how) && !(c->news == STOPPED && trace_told(c, p))) break;
        }
        if (c && !c->exited) {
            id = called(c, p->pids), *code = c->news == STOPPED ? 5 : 6;
            *status = c->news == STOPPED ? c->stopsig << 8 | 0x7f : 0xffff;
            spin_acquire(&c->sig), proc_spent(c, t), spin_release(&c->sig);
            if (!(how & KEEP)) c->news = 0;
            spin_unlock(&procs, f);
            return id;
        }
        if (c) {
            bool keep = how & KEEP;
            id = called(c, p->pids), *code = c->status & 0x80 ? 3 : c->status & 0x7f ? 2 : 1;
            *status = c->status;
            t[0] = c->spent[0] + c->kids[0], t[1] = c->spent[1] + c->kids[1], t[2] = MAX(c->peak[0], c->peak[1]);
            if (!keep) *pp = c->sibling, unlist(c), p->kids[0] += t[0], p->kids[1] += t[1], p->peak[1] = MAX(p->peak[1], t[2]);
            spin_unlock(&procs, f);
            if (!keep) reap(c);
            return id;
        }
        if (!any || (how & NOHANG)) {
            spin_unlock(&procs, f);
            return any ? 0 : -ECHILD;
        }
        if (wq_wait(&p->child_wait, &procs, 0, ATT_SIG | ATT_KILL) == INTERRUPTED) {
            spin_unlock(&procs, f);
            return -ERESTART;
        }
    }
}
long proc_wait4(Proc *p, long pid, uint64_t ustatus, uint64_t options, uint64_t rusage)
{
    int status, code;
    uint64_t t[3];
    if (options & ~(uint64_t)(NOHANG | STOPPED | CONTINUED | ANY_WAIT)) return -EINVAL;
    if (pid == -0x80000000l) return -ESRCH;
    long r = wait_for(p, pid, (options & (NOHANG | STOPPED | CONTINUED | ANY_WAIT)) | ENDED, &status, t, &code);
    return r > 0 && ((ustatus && copy_out(ustatus, &status, 4)) || (rusage && put_rusage(rusage, t, t[2]))) ? -EFAULT : r;
}
long proc_waitid(Proc *p, int which, long id, uint64_t uinfo, uint64_t options, uint64_t rusage)
{
    enum { P_ALL, P_PID, P_PGID, P_PIDFD };
    int32_t info[32] = {0}, status, code = 0;
    uint64_t t[3];
    bool nowait = false;
    if (which == P_PIDFD) {
        File *f = fd_get(p, (uint64_t)id);
        id = f ? pidfd_pid(f) : -1, nowait = f && (f->flags & 0x800) && !(options & NOHANG);
        if (f) file_put(f);
        if (id < 0) return -EBADF;
    }
    if (which < 0 || which > P_PIDFD || (which == P_PID && id <= 0) || id < 0 || !(options & (ENDED | STOPPED | CONTINUED))) return -EINVAL;
    long r = wait_for(p, which == P_ALL ? -1 : which != P_PGID ? id : id ? -id : 0, (uint32_t)options | (nowait ? NOHANG : 0), &status, t, &code);
    if (r < 0) return r;
    if (!r && nowait) return -EAGAIN;
    if (r) {
        info[0] = 17, info[4] = (int)r, info[2] = code; /* 1 it ended, 2 was killed, 4 is stopped by us who trace it, 5 stopped, 6 goes on */
        info[6] = code == 6 ? 18 : code == 2 || code == 3 ? status & 0x7f : status >> 8;
    }
    return (uinfo && copy_out(uinfo, info, sizeof info)) || (r && rusage && put_rusage(rusage, t, t[2])) ? -EFAULT : 0;
}
bool proc_info(int pid, int tid, const PidNs *ns, ProcInfo *i)
{
    uint64_t f = spin_lock(&procs);
    Proc *p = of(pid);
    bool ok = p;
    if (p) {
        const int l = called(p, ns) ? ns->level : 0, *nr = p->nr;
        *i = (ProcInfo){.pid = pid, .tid = tid ? tid : p->nr[l], .num = p->nr[l], .ppid = p->parent ? called(p->parent, ns) : 0, .pgid = p->gr[l], .sid = p->se[l], .adj = p->adj, .loginuid = p->loginuid, .corebits = p->corebits, .umask = p->umask, .state = 'Z', .born = p->born,
                        .kids = {p->kids[0], p->kids[1]}, };
        spin_acquire(&p->sig);
        tty_info(p, &i->tty, &i->fg);
        memcpy(i->name, p->name, sizeof i->name);
        i->nthreads = p->nthreads, i->pending = p->sigpending;
        for (int s = 0; s < 64; s++) i->ignored |= (uint64_t)(p->act[s].handler == 1) << s, i->caught |= (uint64_t)(p->act[s].handler > 1) << s;
        if (!tid) i->spent[0] = p->spent[0], i->spent[1] = p->spent[1];
        for (Thread *t = p->threads; t; t = t->pnext) {
            if (tid && t->tid != tid) continue;
            thread_times(t, i->spent);
            bool halted = false;
            if (t->tid == (tid ? tid : pid)) i->tracer = trace_who(t, ns, &halted), i->state = halted ? 't' : thread_waits(t) ? 'S' : 'R'; /* (the process's is its first thread's) */
            thread_may(t, i->may);
            i->rules = (int)rules_count(t->rules), i->nice = t->nice, i->cpu = atomic_load(&t->cpu)->id, i->blocked = t->sigmask, i->mine = t->sigpending;
            if (tid) memcpy(i->name, t->name, sizeof i->name), i->tid = t->nr[l], nr = t->nr;
        }
        for (int k = l; k <= p->pids->level; k++) i->nr[i->nrs++] = nr[k];
        i->fg = group_called(i->fg, ns);
        if (p->stopped && i->state != 'Z' && i->state != 't') i->state = 'T';
        ok = !tid || i->state != 'Z';
        spin_release(&p->sig);
    }
    spin_unlock(&procs, f);
    return ok;
}
void *proc_part(int pid, int which)
{
    void *r = nullptr;
    uint64_t f = spin_lock(&procs);
    Proc *p = of(pid);
    if (p) {
        spin_acquire(&p->sig);
        if (!p->nthreads) {} /* it is giving them back */
        else if (which == PART_SPACE) atomic_fetch_add(&p->space->refs, 1), r = p->space;
        else if (which == PART_CGROUP) r = p->cg ? cgroup_ref(p->cg) : nullptr;
        else if (p->exe && (r = kmalloc(strlen(p->exe) + 1))) memcpy(r, p->exe, strlen(p->exe) + 1);
        spin_release(&p->sig);
    }
    spin_unlock(&procs, f);
    return r;
}
Space *proc_space_after(int *pid) /* that of the next process by number, with a reference; null: there is none */
{
    for (int at = *pid;;) {
        int next = 0;
        uint64_t f = spin_lock(&procs);
        for (Proc *p = all; p; p = p->next)
            if (p->pid > at && (!next || p->pid < next) && !p->exited && p->nthreads) next = p->pid;
        spin_unlock(&procs, f);
        if (!next) return nullptr;
        Space *s = proc_part(next, PART_SPACE);
        *pid = at = next;
        if (s) return s;
    }
}
Ns *proc_ns(int pid, int tid, int kind)
{
    Ns *r = nullptr;
    uint64_t f = spin_lock(&procs);
    Proc *p = of(pid);
    if (p) {
        spin_acquire(&p->sig);
        Thread *t = p->threads;
        while (tid && t && t->tid != tid) t = t->pnext;
        const Nses *s = t ? t->nses : nullptr;
        if (s) r = kind == NS_MNT ? (Ns *)p->ns : kind == NS_USER ? &p->cred.user->ns : kind == NS_PID ? &p->pids->ns : kind == NS_KIDS ? &s->kids->ns : kind == NS_UTS ? &s->uts->ns : kind == NS_CGROUP ? &s->cg->ns : kind == NS_IPC ? (Ns *)s->ipc : kind == NS_NET ? &s->net->ns : kind == NS_TIME ? &s->time->ns : kind == NS_LATER ? &s->later->ns : nullptr;
        if (r) ns_ref(r);
        spin_release(&p->sig);
    }
    spin_unlock(&procs, f);
    return r;
}
bool proc_with(int pid, void (*fn)(Proc *p, void *arg), void *arg)
{
    bool ok = false;
    uint64_t f = spin_lock(&procs);
    Proc *p = of(pid);
    if (p) {
        spin_acquire(&p->sig);
        ok = p->nthreads;
        if (ok) fn(p, arg);
        spin_release(&p->sig);
    }
    spin_unlock(&procs, f);
    return ok;
}
bool proc_cred(int pid, Cred *c)
{
    uint64_t f = spin_lock(&procs);
    Proc *p = of(pid);
    if (p) *c = cred_of(p);
    spin_unlock(&procs, f);
    return p;
}
bool proc_sees(int pid)
{
    uint64_t f = spin_lock(&procs);
    Proc *p = of(pid);
    bool yes = p && cred_sees(p);
    spin_unlock(&procs, f);
    return yes;
}
void proc_owner(int pid, bool always, uint32_t *uid, uint32_t *gid)
{
    uint64_t f = spin_lock(&procs);
    Proc *p = of(pid);
    bool root = !p || (p->cred.hidden && !always);
    *uid = root ? 0 : p->cred.euid, *gid = root ? 0 : p->cred.egid;
    if (p && root) { /* (its own namespace's root) */
        uint32_t u = id_in(p->cred.user, 0, 0), g = id_in(p->cred.user, 1, 0);
        if (u != ~0u && g != ~0u) *uid = u, *gid = g;
    }
    spin_unlock(&procs, f);
}
int proc_called(const PidNs *ns, int n)
{
    uint64_t f = spin_lock(&procs);
    Proc *p = all;
    while (p && called(p, ns) != n) p = p->next;
    int r = p ? p->pid : 0;
    spin_unlock(&procs, f);
    return r;
}
bool proc_group_there(int pgid)
{
    uint64_t f = spin_lock(&procs);
    const Proc *p = all;
    while (p && p->pgid != pgid) p = p->next;
    spin_unlock(&procs, f);
    return p;
}
int proc_with_tid(int tid)
{
    Proc *p;
    uint64_t f = spin_lock(&procs);
    int pid = thread_of(tid, &p) ? p->pid : 0x7fffffff;
    spin_unlock(&procs, f);
    return pid;
}
bool proc_there(int pid)
{
    uint64_t f = spin_lock(&procs);
    bool yes = of(pid);
    spin_unlock(&procs, f);
    return yes;
}
size_t proc_pids(const PidNs *ns, int *v, size_t cap)
{
    size_t n = 0;
    uint64_t f = spin_lock(&procs);
    for (Proc *p = all; p; p = p->next) {
        int k = called(p, ns);
        if (k && n < cap) v[n] = k;
        n += k != 0;
    }
    spin_unlock(&procs, f);
    return n;
}
size_t procs_in(const Cgroup *g, int *v, size_t cap, bool threads)
{
    size_t n = 0;
    const PidNs *ns = here();
    uint64_t f = spin_lock(&procs);
    for (Proc *p = all; p; p = p->next) {
        if (!cgroup_has(p, g, false)) continue;
        spin_acquire(&p->sig);
        for (Thread *t = p->threads; t; t = threads ? t->pnext : nullptr, n++)
            if (n < cap) v[n] = threads ? num_in(p->pids, t->nr, ns) : called(p, ns);
        spin_release(&p->sig);
    }
    spin_unlock(&procs, f);
    return n;
}
void procs_each(const Cgroup *g, void (*fn)(Proc *p, void *arg), void *arg) /* all in it and below, each with its lock held */
{
    uint64_t f = spin_lock(&procs);
    for (Proc *p = all; p; p = p->next) {
        if (!cgroup_has(p, g, true)) continue;
        spin_acquire(&p->sig);
        fn(p, arg);
        spin_release(&p->sig);
    }
    spin_unlock(&procs, f);
}
void proc_spent(Proc *p, uint64_t t[2]) /* (sig) */
{
    t[0] = p->spent[0], t[1] = p->spent[1];
    for (Thread *o = p->threads; o; o = o->pnext) thread_times(o, t);
}
/* Whose end gives most memory back, of those in g: by what it has of `all` pages in thousandths, and what it was said to be worth (oom_score_adj). 0: nobody's */
int proc_heaviest(const Cgroup *g, uint64_t all_pages)
{
    size_t n = 0, cap = 0;
    int *v = nullptr, who = 0;
    long most = -1;
    do {
        kfree(v);
        if (!(v = kmalloc((cap = n + 16) * sizeof *v))) return 0;
        n = 0;
        uint64_t f = spin_lock(&procs);
        for (Proc *p = all; p; p = p->next)
            if (!p->exited && p->nthreads && !p->exiting && p->adj > -1000 && (g || p->pid != 1) && cgroup_has(p, g, true) && n++ < cap) v[n - 1] = p->pid;
        spin_unlock(&procs, f);
    } while (n > cap);
    for (size_t i = 0; i < n; i++) {
        uint64_t there = 0, f = spin_lock(&procs);
        Proc *p = of(v[i]);
        const int adj = p ? p->adj : 0;
        spin_unlock(&procs, f);
        Space *s = proc_part(v[i], PART_SPACE);
        if (!s) continue;
        for (uint64_t va = 0; (va = uvm_next(s->root, va, USER_END, true)) < USER_END;) {
            UvmRun r = uvm_run(s->root, va);
            if (!(r.flags & PTE_FILE)) there += r.there + (g ? 0 : r.away);
            va = r.end;
        }
        space_put(s);
        long worth = (long)(there * 1000 / MAX(all_pages, 1ul)) + adj;
        if (worth >= most) most = worth, who = v[i];
    }
    kfree(v);
    return who;
}
bool proc_going(const Cgroup *g)
{
    bool any = false;
    uint64_t f = spin_lock(&procs);
    for (Proc *p = all; p && !any; p = p->next) any = p != cur() && p->exiting && !p->survivor && !p->exited && cgroup_has(p, g, true);
    spin_unlock(&procs, f);
    return any;
}
void procs_kill(const Cgroup *g)
{
    uint64_t f = spin_lock(&procs);
    for (Proc *p = all; p; p = p->next)
        if (!p->exited && cgroup_has(p, g, true)) sig_send(p, 0, 9, nullptr);
    spin_unlock(&procs, f);
}
size_t proc_tids(int pid, const PidNs *ns, int *v, size_t cap)
{
    size_t n = 0;
    uint64_t f = spin_lock(&procs);
    Proc *p = of(pid);
    if (p) {
        spin_acquire(&p->sig);
        for (Thread *t = p->threads; t; t = t->pnext, n++)
            if (n < cap) v[n] = num_in(p->pids, t->nr, ns);
        spin_release(&p->sig);
    }
    spin_unlock(&procs, f);
    return n;
}
int proc_last(void) { return atomic_load(&this_thread()->proc->pids->next) - 1; }
bool proc_limits(int pid, uint64_t v[16][2])
{
    uint64_t f = spin_lock(&procs);
    Proc *p = of(pid);
    if (p) memcpy(v, p->lim, sizeof p->lim);
    spin_unlock(&procs, f);
    return p;
}
long proc_adj(int pid, int v)
{
    uint64_t f = spin_lock(&procs);
    Proc *p = of(pid);
    if (p) p->adj = v;
    spin_unlock(&procs, f);
    return p ? 0 : -ESRCH;
}
static void renamed(Proc *p, Thread *t, const char *name) /* p->sig held */
{
    strlcpy(t->name, name, sizeof t->name);
    if (t->tid == p->pid) strlcpy(p->name, name, sizeof p->name); /* the first thread's is the process's */
}
long proc_rename(int pid, int tid, const char *name)
{
    char s[16];
    long r = -ESRCH;
    strlcpy(s, name, sizeof s);
    for (char *c = s; *c; c++)
        if (*c == '\n') *c-- = 0;
    uint64_t f = spin_lock(&procs);
    Proc *p = of(pid);
    if (p) {
        spin_acquire(&p->sig);
        for (Thread *t = p->threads; t; t = t->pnext)
            if (t->tid == (tid ? tid : pid)) renamed(p, t, s), r = 0;
        spin_release(&p->sig);
    }
    spin_unlock(&procs, f);
    return r;
}
long proc_prctl(Proc *p, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
    enum { SET_PDEATHSIG = 1, GET_PDEATHSIG, GET_DUMPABLE, SET_DUMPABLE, SET_NAME = 15, GET_NAME, GET_SECCOMP = 21, SET_SECCOMP, SET_TIMERSLACK = 29, GET_TIMERSLACK, SET_SUBREAPER = 36, GET_SUBREAPER,
           SET_THP = 41, GET_THP };
    Thread *t = me();
    char name[16] = "";
    uint64_t f;
    long r;
    switch (a) {
    case SET_PDEATHSIG: return b > 64 ? -EINVAL : (p->pdeath = (int)b, 0);
    case GET_PDEATHSIG: return copy_out(b, &p->pdeath, 4);
    case GET_DUMPABLE: return !p->cred.hidden;
    case SET_DUMPABLE: return b > 1 ? -EINVAL : (p->cred.hidden = !b, 0);
    case SET_NAME:
        if ((r = copy_str(name, b, sizeof name)) == -EFAULT) return r;
        name[15] = 0;
        f = spin_lock(&p->sig), renamed(p, t, name), spin_unlock(&p->sig, f);
        return 0;
    case GET_NAME: return copy_out(b, t->name, sizeof t->name);
    case SET_TIMERSLACK: return t->slack = b ? b : t->slack0, 0;
    case SET_THP: return c || d || e ? -EINVAL : 0;
    case GET_SECCOMP: return t->rules ? 2 : 0; /* (who may make but four calls does not get here) */
    case SET_SECCOMP: return b == 1 ? rules_set(0, 0, 0) : b == 2 ? rules_set(1, 0, c) : -EINVAL;
    case GET_TIMERSLACK: return (long)MIN(t->slack, 0x7ffffffful);
    case 25: return copy_out(b, &(int){1}, 4); /* GET_TSC: it may be read */
    case 26: return b == 1 ? 0 : -EINVAL;
    case GET_THP: return b || c || d || e ? -EINVAL : 0;
    case 13: return 0; /* GET_TIMING, SET_TIMING: STATISTICAL is all there is */
    case 14: return b ? -EINVAL : 0;
    case SET_SUBREAPER: return p->heir = b != 0, 0;
    case GET_SUBREAPER: return copy_out(b, &(int){p->heir}, 4);
    }
    return cred_prctl(p, a, b, c, d, e);
}
static long space_copy(Space *s, uint64_t va, char *buf, uint64_t n, bool into, bool force)
{
    const uint64_t all = PTE_U | PTE_W | PTE_NX;
    if (!urange(va, n)) return -EFAULT;
    mutex_lock(&s->lock); /* nothing goes from under us */
    for (uint64_t c; n; va += c, buf += c, n -= c) {
        const uint64_t may = uvm_flags(s->root, va), page = DOWN(va, PAGE);
        c = MIN(n, PAGE - va % PAGE);
        if (!may || (may & PTE_DEVICE) || (!force && (!(may & PTE_U) || (into && !(may & PTE_W))))) break;
        const bool lift = into && !(may & PTE_W);
        if (lift && (may & (PTE_COMMON | PTE_FILE | PTE_LOOK))) break; /* others have it too */
        if ((may & PTE_FILE) && share_touch(s, va, into) <= 0) break;
        if (lift && uvm_protect(s->root, page, PAGE, (may & all) | PTE_U | PTE_W)) break;
        const int bad = into ? uvm_write(s->root, va, buf, c) : uvm_read(s->root, va, buf, c);
        if (lift) uvm_protect(s->root, page, PAGE, may & all);
        if (bad) break;
    }
    mutex_unlock(&s->lock);
    return n ? -EFAULT : 0;
}
long space_read(Space *s, uint64_t va, void *buf, uint64_t n) { return space_copy(s, va, buf, n, false, true); }
long space_write(Space *s, uint64_t va, const void *buf, uint64_t n) { return space_copy(s, va, (char *)(uintptr_t)buf, n, true, true); }
long space_read_as(Space *s, uint64_t va, void *buf, uint64_t n) { return space_copy(s, va, buf, n, false, false); }
long space_write_as(Space *s, uint64_t va, const void *buf, uint64_t n) { return space_copy(s, va, (char *)(uintptr_t)buf, n, true, false); }
long proc_pgid(Proc *p, int pid, int set)
{
    uint64_t f = spin_lock(&procs);
    Proc *t = !pid || pid == p->pid ? p : p->children;
    while (t != p && t && t->pid != pid) t = t->sibling;
    if (!t && set < 0) /* reading: anyone's */
        for (t = all; t && t->pid != pid; t = t->next) {}
    long r = t ? t->pgid : -ESRCH;
    if (t && set >= 0) {
        int g = set ? set : t->pid;
        Proc *in = all;
        while (in && (in->pgid != g || in->sid != p->sid)) in = in->next;
        r = t != p && t->ran ? -EACCES : t->sid == t->pid || t->sid != p->sid || (g != t->pid && !in) ? -EPERM : 0; /* who began a session leads its first group for good */
        if (!r) t->pgid = g, memmove(t->gr, g == t->pid ? t->nr : in->gr, sizeof t->gr);
    }
    spin_unlock(&procs, f);
    return r;
}
long proc_setsid(Proc *p)
{
    uint64_t f = spin_lock(&procs);
    Proc *o = all;
    while (o && o->pgid != p->pid) o = o->next; /* a group of its own cannot be in two sessions */
    spin_unlock(&procs, f);
    if (o) return -EPERM;
    tty_leave(p, false);
    f = spin_lock(&procs), p->sid = p->pgid = p->pid, memcpy(p->gr, p->nr, sizeof p->gr), memcpy(p->se, p->nr, sizeof p->se), spin_unlock(&procs, f);
    return called(p, p->pids);
}
long proc_getsid(Proc *p, int pid)
{
    uint64_t f = spin_lock(&procs);
    Proc *t = pid ? of(pid) : p;
    long r = t ? t->sid : -ESRCH;
    spin_unlock(&procs, f);
    return r;
}
long proc_group_in(int pgid, int sid)
{
    uint64_t f = spin_lock(&procs);
    Proc *p = all;
    while (p && p->pgid != pgid) p = p->next;
    long r = !p ? -ESRCH : p->sid != sid ? -EPERM : 0;
    spin_unlock(&procs, f);
    return r;
}
static bool orphans(int pgid) /* procs held */
{
    for (Proc *p = all; p; p = p->next)
        if (p->pgid == pgid && !p->exited && p->parent && p->parent->pgid != pgid && p->parent->sid == p->sid) return false;
    return true;
}
bool proc_orphans(int pgid)
{
    uint64_t f = spin_lock(&procs);
    bool r = orphans(pgid);
    spin_unlock(&procs, f);
    return r;
}
static void tell(Proc *p, int news) /* procs held: p has stopped, or goes on */
{
    p->news = (uint8_t)news;
    if (!p->parent || (news == STOPPED && trace_told(p, p->parent))) return;
    sig_news(p->parent, p, called(p, p->parent->pids), news == STOPPED ? 5 : 6, news == STOPPED ? p->stopsig : 18);
    wq_wake(&p->parent->child_wait, ALL);
}
long proc_nice(Proc *self, int which, int who, const int *set) /* which: 0 a thread, 1 a process group, 2 a user */
{
    if (which < 0 || which > 2) return -EINVAL;
    int tid = which || who ? who : this_thread()->tid, best = 0;
    uint32_t uid = which == 2 && who ? id_in(self->cred.user, 0, (uint32_t)who) : self->cred.uid, me = self->cred.euid;
    long bad = 0;
    uint64_t f = spin_lock(&procs);
    for (Proc *p = all; p; p = p->next) {
        if ((which == 1 && p->pgid != (who ? who : self->pgid)) || (which == 2 && p->cred.uid != uid)) continue;
        spin_acquire(&p->sig);
        bool any = can_in(p->cred.user, CAP_SYS_NICE);
        for (Thread *t = p->threads; t; t = t->pnext) {
            if (!which && t->tid != tid) continue;
            int to = set ? MIN(MAX(*set, -20), 19) : 0;
            if (set && !any && p->cred.uid != me && p->cred.euid != me) bad = -EPERM;
            else if (set && !any && to < t->nice) bad = -EACCES;
            else if (set) t->nice = to;
            best = MAX(best, 20 - t->nice);
        }
        spin_release(&p->sig);
    }
    spin_unlock(&procs, f);
    return !best ? -ESRCH : set ? bad : best;
}
long proc_affinity(int tid, bool set, uint64_t mask[MAX_CPUS / 64]) /* the processors that a thread may run on; 0: the caller's */
{
    const Cred *me = &this_thread()->proc->cred;
    long r = -ESRCH;
    if (!tid) tid = this_thread()->tid;
    uint64_t f = spin_lock(&procs);
    for (Proc *p = all; p && r == -ESRCH; p = p->next) {
        spin_acquire(&p->sig);
        for (Thread *t = p->threads; t; t = t->pnext) {
            if (t->tid != tid) continue;
            if (set) r = me->euid != p->cred.uid && me->euid != p->cred.euid && !can_in(p->cred.user, CAP_SYS_NICE) ? -EPERM : thread_bind(t, mask) ? 0 : -EINVAL;
            else thread_may(t, mask), r = 0;
        }
        spin_release(&p->sig);
    }
    spin_unlock(&procs, f);
    if (set && !r) thread_yield(); /* (if it is about the caller, he goes there now) */
    return r;
}
long proc_clock(int clock, uint64_t *ns) /* a clock of the time that a process or thread took, by its number: ~pid << 3 | 4, if it is one thread's | which kind */
{
    long r = -EINVAL;
    const int id = ~(clock >> 3), tid = id > 0 ? pid_real(id) : 0;
    uint64_t v[4] = {0};
    if ((clock & 3) == 3 || id < 0) return r;
    Proc *q = nullptr;
    uint64_t f = spin_lock(&procs);
    Thread *t = tid ? thread_of(tid, &q) : id ? nullptr : this_thread();
    if (t && !tid) q = t->proc;
    if (t && clock & 4) {
        if (q == this_thread()->proc) thread_times(t, v), r = 0;
    } else if (t && (!tid || q->pid == tid)) {
        spin_acquire(&q->sig);
        v[0] = q->spent[0], v[1] = q->spent[1];
        for (Thread *o = q->threads; o; o = o->pnext) thread_times(o, v);
        spin_release(&q->sig);
        r = 0;
    }
    spin_unlock(&procs, f);
    *ns = v[0] + v[1];
    return r;
}
long proc_rank(int tid, bool policy, int how, int prio, bool plain)
{
    long r = -ESRCH;
    Proc *q = nullptr;
    const Proc *me = this_thread()->proc;
    uint64_t f = spin_lock(&procs);
    Thread *t = tid ? thread_of(tid, &q) : this_thread();
    if (t && !tid) q = t->proc;
    if (t && how == -1) r = policy ? t->policy | (t->plain ? 0x40000000 : 0) : t->prio;
    else if (t) {
        spin_acquire(&q->sig);
        if (how == -2) how = t->policy, plain = t->plain;
        const bool first = how == 1 || how == 2;
        if (first ? prio < 1 || prio > 99 : prio != 0) r = -EINVAL;
        else if (!can_in(q->cred.user, CAP_SYS_NICE) && ((first && prio > t->prio && (uint64_t)prio > q->lim[14][0]) || (me->cred.euid != q->cred.uid && me->cred.euid != q->cred.euid))) r = -EPERM;
        else thread_rank(t, how, prio), t->plain = plain, r = 0;
        spin_release(&q->sig);
    }
    spin_unlock(&procs, f);
    return r;
}
int proc_ppid(Proc *p)
{
    uint64_t f = spin_lock(&procs);
    int pid = p->parent ? called(p->parent, p->pids) : 0;
    spin_unlock(&procs, f);
    return pid;
}
Place proc_cwd(Proc *p)
{
    uint64_t f = spin_lock(&p->sig);
    Place at = place_ref(p->cwd);
    spin_unlock(&p->sig, f);
    return at;
}
bool proc_place(int pid, bool root, Place *at)
{
    bool ok = false;
    uint64_t f = spin_lock(&procs);
    Proc *p = of(pid);
    if (p) {
        spin_acquire(&p->sig);
        ok = p->nthreads; /* or it is giving them back */
        if (ok) *at = place_ref(root ? p->root : p->cwd);
        spin_release(&p->sig);
    }
    spin_unlock(&procs, f);
    return ok;
}
void procs_new_root(View *ns, Place was, Place is)
{
    uint64_t f = spin_lock(&procs);
    for (Proc *p = all; p; p = p->next) {
        spin_acquire(&p->sig);
        for (int i = 0; i < 2 && p->nthreads && p->ns == ns; i++) {
            Place *at = i ? &p->root : &p->cwd;
            if (same_place(*at, was)) *at = place_ref(is), place_put(was);
        }
        spin_release(&p->sig);
    }
    spin_unlock(&procs, f);
}
/* kill(2): pid > 0 that process, 0 the sender's group, -1 everyone but the sender and process 1, below -1 that group.
   Signal 0 only asks whether there is anyone. */
void proc_halt(Proc *p, int sig)
{
    uint64_t f = spin_lock(&procs);
    bool lone = orphans(p->pgid);
    spin_acquire(&p->sig);
    int halt = sig_halt(p, sig, lone);
    spin_release(&p->sig);
    if (halt > 0) tell(p, STOPPED);
    spin_unlock(&procs, f);
}
long proc_kill(Proc *from, long pid, int tid, int sig) { return proc_kill_with(from, pid, tid, sig, nullptr); }
long proc_kill_with(Proc *from, long pid, int tid, int sig, const SigInfo *with)
{
    SigInfo info = with ? *with : (SigInfo){.code = tid ? -6 /* SI_TKILL */ : 0, .pid = from ? from->pid : 0, .uid = from ? (int32_t)from->cred.uid : 0};
    long r = -ESRCH;
    bool refused = false;
    if (sig < 0 || sig > 64) return -EINVAL;
    uint64_t f = spin_lock(&procs);
    Proc *owner;
    if (pid > 0 && !of((int)pid) && thread_of((int)pid, &owner)) pid = owner->pid; /* (any of its threads' numbers will do) */
    for (Proc *p = all; p; p = p->next) {
        const int is = from ? called(p, from->pids) : 1;
        if (pid > 0 ? p->pid != pid : pid == -1 && from /* else it is the terminal, and the group is 1 */ ? p == from || is <= 1 : p->pgid != (pid ? -pid : from ? from->pgid : 0)) continue;
        if (from && !cred_signals(from, p, sig)) {
            refused = true;
            continue;
        }
        if (p->exited) { /* a zombie is there to be asked about, and takes nothing */
            if (r == -ESRCH && !tid) r = 0;
            continue;
        }
        if (sig && p->pids->first == p && (from && from->pids == p->pids ? true : sig != 9 && sig != 19 /* KILL, STOP */) && sig_unasked(p, sig)) { /* the first of a namespace takes from those in it what it has a handler for */
            r = 0;
            continue;
        }
        if (from && !with) info.pid = called(from, p->pids), info.uid = (int32_t)uid_said_to(p, from->cred.uid);
        long one = 0;
        int halt = -1;
        bool watched = false;
        spin_acquire(&p->sig);
        for (const Thread *t = p->threads; t; t = t->pnext) watched |= t->traced && (!tid || t->tid == tid);
        spin_release(&p->sig);
        if (sig_stops(sig) && !watched) { /* (who traces it is asked first) */
            bool lone = orphans(p->pgid);
            spin_acquire(&p->sig), halt = sig_halt(p, sig, lone), spin_release(&p->sig);
            if (halt > 0) tell(p, STOPPED);
        } else if (sig == 18 /* SIGCONT */) {
            spin_acquire(&p->sig);
            bool was = sig_go(p);
            trace_goes(p);
            spin_release(&p->sig);
            if (was) tell(p, CONTINUED);
        }
        if (sig && halt < 0) one = sig_send(p, tid, sig, &info);
        if (r) r = one;
    }
    spin_unlock(&procs, f);
    return r == -ESRCH && refused ? -EPERM : r;
}

static int touch(Space *s, uint64_t va, uint64_t want, bool run) /* uvm_touch, and SHARE_BUS */
{
    int r;
    while ((r = uvm_touch(s->root, va, want, run)) == -1 && rdflags() & 0x200 && swap_more()) {}
    return r == TOUCH_FILE ? share_touch(s, va, want & PTE_W) : r;
}
static bool reach(uint64_t at, uint64_t n, uint64_t want)
{
    if (!urange(at, n)) return false;
    for (uint64_t va = DOWN(at, PAGE); va < at + n; va += PAGE)
        if (touch(cur()->space, va, want, false) <= 0) return false;
    return true;
}
bool ureach(uint64_t dst, uint64_t n) { return reach(dst, n, PTE_W); }
bool uread(uint64_t src, uint64_t n) { return reach(src, n, 0); }
bool proc_trap(Frame *f)
{
    static const uint8_t sigs[32] = {[0] = 8, [1] = 5, [3] = 5, [6] = 4, [16] = 8, [17] = 7, [19] = 8}; /* FPE TRAP ILL BUS; else SEGV */
    static const char *const what[32] = {[0] = "division by zero", [6] = "invalid instruction", [13] = "protection fault", [14] = "page fault"};
    if (!sched_up || f->vec == 2 || f->vec == 8 || f->vec == 18) return false; /* NMI, double fault, machine check: the machine's */
    Proc *p = cur();
    uint64_t addr = f->vec == 14 ? rdcr2() : 0;
    int there = 0;
    if (f->vec == 14 && p) {
        Space *s = p->space;
        bool copying = !(f->cs & 3) && IN_UCOPY(f->rip); /* the kernel, for it */
        if ((!(f->err & 1) || (f->err & 0xb) == 3) && addr < USER_END && ((f->cs & 3) || copying)) { /* nothing there, or not to be written to: is something promised, or a fork's? */
            if (f->rflags & 0x200) irq_on(); /* (off if the kernel copies with a lock held) */
            there = touch(s, addr, f->err & 2 ? PTE_W : 0, f->err & 16);
            Thread *t = me();
            while (there == -1 && t->tight && (f->rflags & 0x200) && cgroup_tight()) there = touch(s, addr, f->err & 2 ? PTE_W : 0, f->err & 16);
            for (int i = 0; there == -1 && !t->tight && (f->rflags & 0x200) && i < 100 && !p->exiting && !(atomic_load(&t->attention) & ATT_KILL) && memory_out(); i++) there = touch(s, addr, f->err & 2 ? PTE_W : 0, f->err & 16);
            if (!there && !(f->err & 1) && (f->rflags & 0x200) && s->areas && !uvm_flags(s->root, addr) && stack_grow(s, addr)) there = touch(s, addr, f->err & 2 ? PTE_W : 0, f->err & 16);
            t->tight = false;
            if (t->squeezed && (f->cs & 3)) cgroup_squeeze();
            irq_off();
            if (there > 0) return true;
            if (there == -1 && (f->cs & 3) && (atomic_load(&t->attention) & ATT_KILL)) return true; /* it ends anyway */
            if (there == -1 && (f->rflags & 0x200) && !p->exiting) { /* (a copy with a lock held just fails) */
                kprintf("proc %d (%s): out of memory at %lx: killed\n", p->pid, p->name, addr);
                SigInfo info = {.code = 0x80};
                sig_send(p, 0, 9, &info);
                if (f->cs & 3) return true; /* it ends on its way back */
            }
        }
        if (copying) { /* the system call fails instead */
            f->rip = (uint64_t)ucopy_fixup;
            return true;
        }
    }
    if (!(f->cs & 3)) return false;
    int code = f->vec == 14 ? (f->err & 1 || uvm_flags(p->space->root, addr) ? 2 : 1) : 0x80 /* SI_KERNEL */;
    if (f->vec == 1) { /* one step, or something that the debug registers watch */
        Thread *t = me();
        const uint64_t why = rddr6();
        wrdr6(0xffff0ff0);
        if (t->dr) t->dr[6] = (t->dr[6] & ~0xe00full) | (why & 0xe00f);
        for (int i = 0; i < 4 && t->dr; i++)
            if ((why >> i & 1) && !(t->dr[7] >> (16 + 4 * i) & 3)) f->rflags |= 0x10000; /* an instruction: that comes before it runs, and it is to run once we are back */
        if (t->trace && !t->traced) return true; /* he who wanted to know has let go of it just now */
        code = why & 1 << 14 ? 2 : why & 15 ? 4 : 1;
        addr = why & 15 && t->dr ? t->dr[__builtin_ctzll(why & 15)] : f->rip;
    }
    int sig = there == SHARE_BUS ? 7 : sigs[f->vec] ? sigs[f->vec] : 11;
    if (sig_fault(sig, code, addr)) return true; /* its own handler's to deal with */
    kprintf("proc %d (%s): %s at %lx", p->pid, p->name, there == SHARE_BUS ? "past the end of a file, or its disk failed or is full," : what[f->vec] ? what[f->vec] : "exception", f->rip);
    if (f->vec == 14) kprintf(", address %lx", addr);
    kprintf(": killed, signal %d\n", sig);
    if (f->rip < USER_MIN) { /* it went where no program is: what it came from may be on its stack still */
        uint64_t w[8] = {0};
        copy_in(w, f->rsp - 16, sizeof w);
#ifndef __aarch64__
        kprintf(" from? sp %lx, before it %lx %lx, on it %lx %lx %lx %lx %lx %lx; ax %lx bx %lx cx %lx dx %lx si %lx di %lx bp %lx r11 %lx\n", f->rsp, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], f->rax, f->rbx, f->rcx, f->rdx, f->rsi, f->rdi, f->rbp, f->r11);
#else
        kprintf(" from? lr %lx sp %lx, on it %lx %lx %lx %lx\n", f->x[30], f->rsp, w[2], w[3], w[4], w[5]);
#endif
    }
    irq_on();
    proc_exit(core_dump(-1, sig, &(SigInfo){.code = code, .val = addr}) ? sig | 0x80 : sig);
}

/* ---- a program into an address space ---- */

typedef struct {
    char *buf; /* argv's strings one after another, then envp's */
    uint64_t len, cap;
    int argc, envc;
} Args;
static long args_grow(Args *a) /* (mostly there is little, and so much in one piece is not always there) */
{
    char *more = a->cap < ARG_MAX ? kmalloc(2 * a->cap) : nullptr;
    if (!more) return a->cap < ARG_MAX ? -ENOMEM : -E2BIG;
    return memcpy(more, a->buf, a->len), kfree(a->buf), a->buf = more, a->cap *= 2, 0;
}

/* What a program finds on its stack: argc, argv, envp, the auxiliary vector, and above them the strings they point to.
   Returns the stack pointer, or 0. */
static uint64_t stack_build(Space *s, const char *path, const Args *a, const Loaded *l, const Cred *c)
{
    uint32_t id[4], id7[4];
    cpuid(1, 0, id);
    cpuid(7, 0, id7);
#ifdef __aarch64__
    id[3] = arm_hwcap();
#endif
    uint64_t plen = strlen(path) + 1, strings = UP(a->len + plen + sizeof ELF_NAME + 16, 16), rnd[2] = {rand64(), rand64()};
    uint64_t aux[][2] = {{3, l->phdr}, {4, PHDR_SIZE}, {5, l->phnum}, {6, PAGE}, {7, l->base}, {8, 0}, {9, l->entry}, {11, uid_said(c->uid)}, {12, uid_said(c->euid)}, {13, gid_said(c->gid)},
                         {14, gid_said(c->egid)}, {16, id[3]},   {17, 100},  {23, c->raised},   {25, 0},   {26, id7[1] & 1 ? 2 : 0 /* fs and gs bases can be set in user mode */},
                         {15, 0},   {31, 0},   {33, VDSO},        {0, 0}};
    uint64_t nvec = 1 + (uint64_t)a->argc + 1 + (uint64_t)a->envc + 1 + 2 * countof(aux), total = strings + UP(nvec, 2) * 8;
    uint64_t base = STACK_TOP - total, at = base + total - strings;
    char *img = total <= STACK_MAX / 2 ? kzalloc(total) : nullptr, *str = a->buf;
    if (!img) return 0;
    uint64_t *w = (uint64_t *)img;
    memcpy(img + (at - base), a->buf, a->len);
    *w++ = (uint64_t)a->argc;
    s->args[0] = s->args[1] = at;
    for (int i = 0; i < a->argc + a->envc; i++) {
        if (i == a->argc) *w++ = 0, s->args[1] = at;
        size_t n = strlen(str) + 1;
        *w++ = at, at += n, str += n;
    }
    if (!a->envc) s->args[1] = at;
    s->args[2] = at;
    w += a->envc ? 1 : 2; /* the vectors' ends: zeroes already */
    for (unsigned i = 0; i < countof(aux); i++) { /* the three that point at strings: the file's name, the platform's, random bytes */
        const void *src = aux[i][0] == 31 ? (const void *)path : aux[i][0] == 15 ? (const void *)ELF_NAME : aux[i][0] == 25 ? (const void *)rnd : nullptr;
        size_t n = aux[i][0] == 31 ? plen : aux[i][0] == 15 ? sizeof ELF_NAME : 16;
        if (src) memcpy(img + (at - base), src, n), aux[i][1] = at, at += n;
    }
    static_assert(sizeof aux <= sizeof s->aux);
    memcpy(w, aux, sizeof aux), memcpy(s->aux, aux, sizeof aux);
    bool ok = !uvm_promise(s->root, STACK_TOP - STACK_MAX, STACK_MAX, PTE_U | PTE_W | PTE_NX) && !uvm_write(s->root, base, img, total);
    kfree(img);
    return ok ? base : 0; /* 16-aligned, as a program expects at its start */
}

/* A script's first line, "#!interpreter [argument]", in front of the arguments: the interpreter replaces argv[0], and
   the script's own path follows it. The path becomes the interpreter's. */
static long shebang(char *line, char *path, Args *a)
{
    char *in = line + 2, *arg, *e;
    while (*in == ' ' || *in == '\t') in++;
    for (e = in; *e && *e != '\n'; e++) {}
    while (e > in && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) e--;
    *e = 0;
    for (arg = in; *arg && *arg != ' ' && *arg != '\t'; arg++) {}
    if (*arg) *arg++ = 0;
    while (*arg == ' ' || *arg == '\t') arg++;
    if (!*in) return -ENOEXEC;
    size_t il = strlen(in) + 1, al = *arg ? strlen(arg) + 1 : 0, pl = strlen(path) + 1, old = a->argc ? strlen(a->buf) + 1 : 0;
    for (long r; a->len - old + il + al + pl > a->cap;)
        if ((r = args_grow(a))) return r;
    memmove(a->buf + il + al + pl, a->buf + old, a->len - old);
    memcpy(a->buf, in, il), memcpy(a->buf + il, arg, al), memcpy(a->buf + il + al, path, pl);
    a->len += il + al + pl - old, a->argc += 1 + (al != 0) + !old;
    memcpy(path, in, il);
    return 0;
}
/* The program a path names, loaded into a new address space with its stack built: what a process starts in. */
static long image(Proc *p, bool weak /* it gets no powers from the program: who traces it has not got them */, char *path /* PATH_MAX bytes */, Args *a, Space **space, Frame *start, char name[16], char **exe, Cred *c /* its rights, and then those it has with this program */)
{
    for (int depth = 0;; depth++) {
        char head[256];
        long err, got;
        uint64_t sp = 0;
        Loaded l = {0};
        bool bare;
        Mount *m;
        Node *n = fs_exec(p, path, exe, &bare, &m, &err);
        if (!n) return err;
        if ((got = node_read(n, head, sizeof head - 1, 0)) > 2 && head[0] == '#' && head[1] == '!') {
            node_put(n), mount_put(m);
            kfree(*exe), *exe = nullptr; /* what runs is the interpreter */
            head[got] = 0;
            if ((err = depth < 4 ? shebang(head, path, a) : -ELOOP)) return err;
            continue;
        }
        Space *s = space_create();
        bool ok = s && image_load(s, (Place){m, n}, *exe, &l);
        err = cred_exec(c, n, bare || weak), ok = ok && !err;
        node_put(n), mount_put(m);
        if (ok && l.interp) {
            char *real;
            ok = (n = fs_exec(p, l.interp, &real, &bare, &m, &err)) && image_load_linker(s, (Place){m, n}, real, &l);
            if (n) node_put(n), mount_put(m), kfree(real);
        }
        kfree(l.interp);
        ok = ok && vdso_map(s, nses()->later, false) && (sp = stack_build(s, path, a, &l, c));
        if (!ok) {
            if (s) space_put(s);
            if (err) return kfree(*exe), *exe = nullptr, err;
            kfree(*exe), *exe = nullptr;
            return s && !sp && pmm_free_bytes() > 2 * RESERVE ? -ENOEXEC : -ENOMEM;
        }
        const char *base = path;
        for (const char *b = path; *b; b++)
            if (*b == '/') base = b + 1;
        strlcpy(name, base, 16);
        *space = s, *start = (Frame){.rip = l.start, .cs = 0x23, .rflags = 0x202, .rsp = sp, .ss = 0x1b};
        return 0;
    }
}

static void user_start(void *arg) /* a new thread's kernel half: into its program with the registers it was made with */
{
    Frame f = *(Frame *)arg;
    kfree(arg);
    irq_off();
    Frame *at = me()->uf;
    me()->uf = &f;
    if (atomic_load(&me()->attention)) sig_deliver(&f, -1); /* killed, signalled or traced before it ever ran */
    me()->uf = at;
    user_enter(&f);
}
static Thread *user_thread(Proc *p, const Frame *start, const char *name, int cpu) /* not started, and not yet among p's threads */
{
    Frame *f = kmalloc(sizeof *f);
    Thread *t = f ? thread_create(user_start, f, name, cpu, p) : nullptr;
    if (!t) kfree(f);
    if (t) *f = *start, t->nses = nses_ref(me()->proc ? me()->nses : &nses0);
    return t;
}
static void user_thread_drop(Thread *t)
{
    kfree(t->arg);
    thread_drop(t);
}
Proc *proc_spawn(const char *path, const char *const argv[], int cpu)
{
    static const char *const envp[] = {"PATH=/bin:/usr/bin", "HOME=/", "TERM=vt100", nullptr};
    Proc *p = kzalloc(sizeof *p);
    char *full = kmalloc(PATH_MAX);
    Args a = {.buf = kmalloc(16 * KiB), .cap = 16 * KiB};
    Thread *t = nullptr;
    Frame start;
    bool ok = p && full && a.buf && strlen(path) < PATH_MAX - 8;
    for (int e = 0; ok && e < 2; e++)
        for (const char *const *v = e ? envp : argv; ok && *v; v++, e ? a.envc++ : a.argc++)
            if ((ok = a.len + strlen(*v) < a.cap)) memcpy(a.buf + a.len, *v, strlen(*v) + 1), a.len += strlen(*v) + 1;
    if (ok) {
        bool bare = true; /* a bare name is a program of /bin */
        for (const char *c = path; *c; c++) bare &= *c != '/';
        ksnprintf(full, PATH_MAX, "%s%s", bare ? "/bin/" : "", path);
        numbered(p->nr, p->pids = (PidNs *)ns_ref(&pids0.ns)), memcpy(p->gr, p->nr, sizeof p->gr), memcpy(p->se, p->nr, sizeof p->se);
        p->pid = p->pgid = p->sid = p->nr[0], p->umask = 022;
        p->cwd = fs_root(&p->ns), p->root = fs_root(nullptr), p->born = now_ns(), cred_root(&p->cred);
        for (int i = 0; i < 16; i++) p->lim[i][0] = p->lim[i][1] = ~0ull;
        p->parting = 17, p->lim[11][0] = p->lim[11][1] = 8192 /* signals waiting */, p->lim[8][0] = p->lim[8][1] = 8 * MiB /* locked */;
        p->lim[13][0] = p->lim[13][1] = p->lim[14][0] = p->lim[14][1] = 0 /* how far anybody may raise what he runs with */, p->lim[12][0] = p->lim[12][1] = 819200;
        p->lim[3][0] = STACK_MAX, p->lim[4][0] = 0 /* core files */, p->lim[7][0] = 1024, p->lim[7][1] = FD_MAX;
        ok = (p->files = files_new()) && !image(p, false, full, &a, &p->space, &start, p->name, &p->exe, &p->cred) && (t = user_thread(p, &start, p->name, cpu));
        if (!ok) {
            if (p->space) space_put(p->space);
            if (p->files) files_put(p->files);
            place_put(p->cwd), place_put(p->root), ns_put((Ns *)p->ns), kfree(p->exe), cred_put(&p->cred), ns_put(&pids0.ns);
        }
    }
    kfree(full), kfree(a.buf);
    if (!ok) {
        kfree(p);
        return nullptr;
    }
    t->tid = p->pid, t->slack = t->slack0 = 50000, memcpy(t->nr, p->nr, sizeof t->nr), p->threads = t, p->nthreads = 1;
    cgroup_join(p, nullptr), cgroup_tasks(p->cg, 1, true), p->loginuid = ~0u, p->corebits = 0x33;
    tty_console(p); /* what the kernel starts has the console */
    uint64_t f = spin_lock(&procs);
    list(p);
    spin_unlock(&procs, f);
    thread_start(t);
    return p;
}

long proc_parent_session(Proc *p, Secret *k, Secret **was) /* (keys.c's lock: nobody else changes these) */
{
    uint64_t f = spin_lock(&procs);
    Proc *up = p->parent;
    const Cred *a = &p->cred, *b = up ? &up->cred : nullptr;
    const bool ok = up && up->pid != 1 && !up->exiting && a->uid == b->uid && a->euid == b->euid && a->suid == b->suid && a->gid == b->gid && a->egid == b->egid && a->sgid == b->sgid;
    if (ok) *was = up->session, up->session = k;
    spin_unlock(&procs, f);
    return ok ? 0 : -EPERM;
}
/* clone(2). With CLONE_THREAD, another thread of the caller's process, on the next processor round. Without, a new
   process: a copy of everything (fork), or one that runs in the caller's memory while the caller waits for it to exec
   or exit (vfork); in namespaces of its own, if it is to have such. */
static void clone_drop(Proc *c, Nses *s) /* one that never ran */
{
    if (c->files) files_put(c->files);
    if (c->space) space_put(c->space);
    place_put(c->cwd), place_put(c->root), ns_put((Ns *)c->ns), nses_put(s);
    if (c->cg) cgroup_put(c->cg);
    cred_put(&c->cred), kfree(c->exe), kfree(c);
}
bool proc_helper(Proc *p, void (*fn)(void *), void *arg, const char *name)
{
    Thread *t = me(), *n = thread_create(fn, arg, name, -1, p);
    if (!n) return false;
    n->nses = nses_ref(t->nses);
    numbered(n->nr, p->pids), n->tid = n->nr[0];
    thread_as(n, t);
    n->helper = true, n->sigmask = ~0ull, n->nice = t->nice, n->slack = n->slack0 = t->slack, n->ioprio = t->ioprio;
    uint64_t fl = spin_lock(&procs);
    spin_acquire(&p->sig);
    const bool dying = p->exiting || !cgroup_tasks(p->cg, 1, false);
    if (!dying) n->pnext = p->threads->pnext, p->threads->pnext = n, p->nthreads++, p->nhelpers++, n->share = t->share, n->cap = t->cap;
    spin_release(&p->sig), spin_unlock(&procs, fl);
    if (dying) return nses_put(n->nses), thread_drop(n), false;
    thread_start(n);
    return true;
}
long proc_clone(Frame *f, const Clone *a)
{
    enum : uint64_t { VM = 0x100, FS = 0x200, FILES = 0x400, SIGHAND = 0x800, PIDFD = 0x1000, VFORK = 0x4000, PARENT = 0x8000, NEWTIME = 0x80, NEWNS = 0x20000, THREAD = 0x10000, SETTLS = 0x80000, PARENT_SETTID = 0x100000,
           CHILD_CLEARTID = 0x200000, CHILD_SETTID = 0x1000000, NEWUSER = 0x10000000, NEWPID = 0x20000000, CLEAR_SIGHAND = 1ull << 32, INTO_CGROUP = 1ull << 33 };
    Thread *t = me(), *n;
    Proc *p = t->proc, *c = nullptr;
    Frame start = *f;
    uint64_t fl, flags = a->flags;
    Nses *s = nullptr;
    int ev = 0, nr[PID_DEEP];
    start.rax = 0; /* what the call returns in the new thread */
    if (a->stack) start.rsp = a->stack;
    if ((flags & THREAD) && (flags & (VM | SIGHAND)) != (VM | SIGHAND)) return -EINVAL;
    if ((flags & THREAD) && ((flags & (NEWUSER | NEWPID | NEWNS | PIDFD)) || t->nses->kids != p->pids)) return -EINVAL;
    if ((flags & VM) && !(flags & VFORK) && (t->nses->later != t->nses->time || flags & NEWTIME)) return -EINVAL; /* (its clocks are in memory that both have) */
    if ((flags & (NEWUSER | NEWNS)) && (flags & FS)) return -EINVAL;
    if ((flags & SIGHAND) && (!(flags & VM) || (flags & CLEAR_SIGHAND))) return -EINVAL;
    if ((flags & PARENT) && p->pids->first == p) return -EINVAL;
    if ((flags & PIDFD) && !ureach(a->pidfd, 4)) return -EFAULT;
    if (flags & THREAD) {
        if (!(n = user_thread(p, &start, t->name, -1))) return -ENOMEM;
        numbered(n->nr, p->pids);
    } else {
        if (!(c = kzalloc(sizeof *c))) return -ENOMEM;
        c->born = now_ns(), c->adj = p->adj, c->loginuid = p->loginuid, c->corebits = p->corebits, memcpy(c->lim, p->lim, sizeof c->lim);
        c->pgid = p->pgid, c->sid = p->sid, c->umask = p->umask, c->persona = p->persona;
        keys_fork(c, p);
        for (int i = 0; i <= p->pids->level; i++) c->gr[i] = p->gr[i], c->se[i] = p->se[i];
        memcpy(c->name, p->name, sizeof c->name), c->cred = cred_of(p);
        if (flags & VM)
            atomic_fetch_add(&p->space->refs, 1), c->space = p->space;
        else {
            mutex_lock(&p->space->lock); /* nothing is mapped or unmapped under the copy */
            c->space = space_clone(p->space);
            mutex_unlock(&p->space->lock);
        }
        if (c->space) c->files = flags & FILES ? files_ref(p->files) : files_copy(p->files);
        fl = spin_lock(&p->sig), c->cwd = place_ref(p->cwd), c->root = place_ref(p->root), c->ns = (View *)ns_ref((Ns *)p->ns), spin_unlock(&p->sig, fl);
        s = nses_ref(t->nses);
        long err = c->files ? spaces_own(c, flags, &s) : -ENOMEM;
        if (!err && !(flags & VM)) err = nses_now(&s, c->space);
        if (!err) c->cg = flags & INTO_CGROUP ? cgroup_named(p, a->cgroup, &err) : cgroup_of(p);
        if (!err && s->kids->over) err = -ENOMEM; /* nobody is born there any more */
        if (!err && !cgroup_tasks(c->cg, 1, false)) err = -EAGAIN;
        /* A child that borrows our memory while we sleep starts where the memory's translations already are. */
        n = !err ? user_thread(c, &start, c->name, flags & VFORK ? (int)this_cpu()->id : -1) : nullptr;
        if (!n && !err) cgroup_tasks(c->cg, -1, true);
        if (!n) return clone_drop(c, s), err ? err : -ENOMEM;
        nses_put(n->nses), n->nses = s;
        c->pids = (PidNs *)ns_ref(&s->kids->ns), numbered(c->nr, c->pids), c->pid = c->nr[0], memcpy(n->nr, c->nr, sizeof n->nr);
        if (p->exe && (c->exe = kmalloc(strlen(p->exe) + 1))) memcpy(c->exe, p->exe, strlen(p->exe) + 1);
        c->tty = tty_inherit(p);
        c->threads = n, c->nthreads = 1, c->parting = flags & PARENT ? p->parting : (int)(a->signal);
        fl = spin_lock(&p->sig);
        memcpy(c->act, p->act, sizeof c->act);
        spin_unlock(&p->sig, fl);
        for (int i = 0; (flags & CLEAR_SIGHAND) && i < 64; i++)
            if (c->act[i].handler > 1) c->act[i] = (SigAct){0};
    }
    Trace *room = t->traced ? trace_room() : nullptr;
    int id = num_in(c ? c->pids : p->pids, n->nr, p->pids), its = n->nr[c ? c->pids->level : p->pids->level];
    n->tid = n->nr[0], n->tid_addr = flags & CHILD_CLEARTID ? a->ctid : 0;
    thread_as(n, t);
    n->sigmask = t->sigmask, n->nice = t->nice, n->slack = n->slack0 = t->slack, n->ioprio = t->ioprio, n->rules = rules_ref(t->rules);
    if (!(flags & VM) || (flags & VFORK)) n->alt_sp = t->alt_sp, n->alt_size = t->alt_size, n->alt_flags = t->alt_flags;
    n->fsbase = flags & SETTLS ? a->tls : rdmsr(MSR_FS_BASE), n->gsbase = rdmsr(MSR_KERNEL_GS_BASE);
    fl = irq_save();
    xsave(n->xsave); /* the vector and floating-point registers as they are now */
    irq_restore(fl);
    if (flags & PARENT_SETTID) copy_out(a->ptid, &id, 4);
    if (flags & CHILD_SETTID) flags & VM ? (void)copy_out(a->ctid, &its, 4) : (void)uvm_write(c->space->root, a->ctid, &its, 4);
    if (!c) {
        fl = spin_lock(&procs), spin_acquire(&p->sig);
        bool dying = p->exiting;
        if (p->stopped) atomic_fetch_or(&n->attention, ATT_STOP);
        Rules *was = n->rules;
        n->rules = rules_ref(t->rules), rules_put(was); /* (another may have given all threads more of them meanwhile) */
        if (!dying) dying = !cgroup_tasks(p->cg, 1, false); /* (or there may be no more) */
        if (!dying) n->pnext = p->threads, p->threads = n, p->nthreads++, n->share = t->share, n->cap = t->cap, ev = trace_born(n, p, flags, a->signal, room);
        spin_release(&p->sig), spin_unlock(&procs, fl);
        if (dying) { /* the process is ending under us: no new thread, and we are about to find out why */
            user_thread_drop(n);
            trace_drop(room);
            return -EAGAIN;
        }
        memcpy(nr, n->nr, sizeof nr);
        thread_start(n);
        if (ev) trace_made(ev, p->pids, nr);
        return id;
    }
    cgroup_join(c, c->cg);
    if (c->lim[0][0] != ~0ull) cpu_limit(c);
    long fd = 0;
    fl = spin_lock(&procs);
    c->parent = flags & PARENT ? p->parent : p;
    if (c->parent) c->sibling = c->parent->children, c->parent->children = c;
    else c->detached = true;
    list(c);
    if (c->pids->level && !c->pids->first && c->nr[c->pids->level] == 1) c->pids->first = c;
    spin_acquire(&c->sig), cgroup_settle(c), ev = trace_born(n, c, flags, a->signal, room), spin_release(&c->sig);
    memcpy(nr, c->nr, sizeof nr);
    PidNs *its_ns = (PidNs *)ns_ref(&c->pids->ns);
    bool late = c->pids->over; /* its namespace has just ended */
    spin_unlock(&procs, fl);
    if (late) sig_send(c, 0, 9, nullptr);
    if (flags & PIDFD) { /* (if there is no room for that, it lives, and nobody waits for it by it) */
        fd = pidfd_of(p, c->pid, 0);
        int k = (int)fd;
        if (fd >= 0) copy_out(a->pidfd, &k, 4);
    }
    thread_start(n);
    if (ev) trace_made(ev, its_ns, nr);
    if (flags & VFORK) {
        fl = spin_lock(&procs); /* c stays ours to look at: only our process can wait for it */
        while (!c->exec_done && !c->exited && wq_wait(&c->event, &procs, 0, ATT_KILL) != INTERRUPTED) {}
        spin_unlock(&procs, fl);
        if (t->traced) trace_made(0, its_ns, nr);
    }
    ns_put(&its_ns->ns);
    return id;
}
long sys_clone3(Frame *f, uint64_t uargs, uint64_t size)
{
    Clone a = {0};
    if (size < 64) return -EINVAL;
    if (size > PAGE) return -E2BIG;
    if (copy_in(&a, uargs, MIN(size, sizeof a))) return -EFAULT;
    for (uint64_t at = sizeof a; at < size; at++) {
        char c;
        if (copy_in(&c, uargs + at, 1)) return -EFAULT;
        if (c) return -E2BIG;
    }
    if (a.nset || a.set) return a.nset && a.set ? -EPERM : -EINVAL; /* nobody chooses his number */
    if ((a.flags & (0x7f | 1ull << 13 /* DETACHED */)) || a.flags >> 34 || a.signal > 64 || !a.stack != !a.size) return -EINVAL;
    if (a.stack) a.stack += a.size;
    return proc_clone(f, &a);
}

static long args_in(Args *a, uint64_t uvec, int *count) /* a vector of strings in the process's memory */
{
    for (uint64_t ptr; uvec; uvec += 8, (*count)++) {
        if (copy_in(&ptr, uvec, 8)) return -EFAULT;
        if (!ptr) break;
        long l;
        while ((l = copy_str(a->buf + a->len, ptr, a->cap - a->len)) == -ENAMETOOLONG)
            if ((l = args_grow(a))) return l;
        if (l < 0) return l;
        a->len += (uint64_t)l + 1;
    }
    return 0;
}
/* execveat's: what the file is called that is meant, from here. */
static long exec_name(char *path /* PATH_MAX */, int dirfd, uint64_t flags)
{
    enum { CWD = -100, NOFOLLOW = 0x100, EMPTY = 0x1000 };
    char at[24];
    if (!*path && !(flags & EMPTY)) return -ENOENT;
    if (flags & ~(uint64_t)(NOFOLLOW | EMPTY)) return -EINVAL;
    if (*path == '/' || (dirfd == CWD && *path)) return 0;
    File *f = fd_get(cur(), (uint64_t)dirfd);
    if (!f) return -EBADF;
    file_put(f);
    size_t n = (size_t)ksnprintf(at, sizeof at, "/proc/self/fd/%d%s", dirfd, *path ? "/" : ""), l = strlen(path) + 1;
    if (n + l > PATH_MAX) return -ENAMETOOLONG;
    return memmove(path + n, path, l), memcpy(path, at, n), 0;
}
long proc_exec(Frame *f, int dirfd, uint64_t upath, uint64_t uargv, uint64_t uenvp, uint64_t flags)
{
    Thread *t = me();
    Proc *p = t->proc;
    char *path = kmalloc(PATH_MAX), name[16], *exe = nullptr;
    Args a = {.buf = kmalloc(64 * KiB), .cap = 64 * KiB};
    Space *s = nullptr, *old = p->space;
    Frame start;
    Cred cred = p->cred;
    long r = path && a.buf ? copy_str(path, upath, PATH_MAX) : -ENOMEM;
    if (r >= 0) r = exec_name(path, dirfd, flags);
    if (r >= 0) r = args_in(&a, uargv, &a.argc);
    if (!r && !a.argc) a.buf[a.len++] = 0, a.argc = 1; /* (a program counts on having a name) */
    if (!r) r = args_in(&a, uenvp, &a.envc);
    swap_ready(4 * MiB);
    uint64_t fl = spin_lock(&p->sig);
    p->execing++; /* nobody begins to trace it now */
    spin_unlock(&p->sig, fl);
    t->no_links = flags & 0x100;
    if (!r) r = nses_ready(t->nses);
    if (!r) r = image(p, trace_weak(p), path, &a, &s, &start, name, &exe, &cred);
    if (!r && (r = nses_now(&t->nses, nullptr))) space_put(s), kfree(exe);
    t->no_links = false;
    kfree(path), kfree(a.buf);
    if (r) fl = spin_lock(&p->sig), p->execing--, spin_unlock(&p->sig, fl);
    if (r) return r;
    /* From here there is no old program to return an error to. Its other threads go first. */
    fl = spin_lock(&p->sig);
    if (!p->exiting) proc_kill_threads(p, t, 0);
    while (p->survivor == t && (p->nthreads > 1 || p->unreaped)) wq_sleep(&p->thread_wait, &p->sig);
    bool ours = p->survivor == t || !p->exiting;
    if (ours) p->exiting = false, p->survivor = nullptr;
    spin_unlock(&p->sig, fl);
    if (!ours) { /* the process was ended, or another thread's exec got there first */
        space_put(s), kfree(exe);
        thread_die(0);
    }
    alarm_cancel(p, false);
    if (t->robust) futex_robust(t);
    char *was = p->exe;
    const uint64_t there = space_there(old);
    fl = spin_lock(&p->sig); /* (others look: proc_part) */
    p->execing--, p->ran = true, p->barriers = 0;
    p->peak[0] = MAX(p->peak[0], there);
    p->space = s, p->exe = exe, cred.groups = p->cred.groups, p->cred = cred;
    if (cred.raised) p->pdeath = 0;
    user_root_set(s->root);
    memset(t->xsave, 0, xsave_size), fp_fresh(t->xsave); /* registers as a new program finds them */
    xrstor(t->xsave), this_cpu()->fpu = t;
    wrmsr(MSR_FS_BASE, 0), wrmsr(MSR_KERNEL_GS_BASE, 0);
    spin_unlock(&p->sig, fl);
    space_put(old), kfree(was);
    files_exec(p->files);
    keys_gone(&t->keyring), keys_gone(&p->keyring);
    memcpy(p->name, name, sizeof name), memcpy(t->name, name, sizeof name);
    fl = spin_lock(&p->sig), t->tid = p->pid, memcpy(t->nr, p->nr, sizeof t->nr), t->tid_addr = 0, spin_unlock(&p->sig, fl); /* whichever thread it was, it is the process now */
    sig_exec(p, t);
    fl = spin_lock(&procs);
    p->parting = 17;
    p->exec_done = true; /* a vfork parent has its memory to itself again */
    wq_wake(&p->event, ALL);
    spin_unlock(&procs, fl);
    *f = start;
    if (t->trace || p->trace || t->dr) trace_exec();
    return 0;
}
