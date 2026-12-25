/* ptrace: one process looks after another's threads, as debuggers and strace do. What a thread is traced with is a Trace, which its tracer has in a
   list. The thread itself stops at the places where there is something to tell (trace_stop): a signal has come to it, it makes a system call or comes
   back from one, it starts a program or another thread, or ends. It then stands in the kernel, its registers in the Frame on its stack, until the
   tracer, who hears of it from wait4, has read and changed what it likes and lets it go on. The vector registers and the fs and gs bases are the
   processor's while a thread runs: a stopped one has copies of them in its Trace, and takes back what was changed there as it goes on.
   All of this is under `procs`. The thread alone frees its Trace, once it finds that nobody traces it any more; or its end does. */
#include "k.h"

enum { TRACEME = 0, PEEKTEXT, PEEKDATA, PEEKUSER, POKETEXT, POKEDATA, POKEUSER, CONT, KILL, SINGLESTEP, GETREGS = 12, SETREGS, GETFPREGS, SETFPREGS, ATTACH, DETACH, SYSCALL = 24, SYSEMU = 31,
       SETOPTIONS = 0x4200, GETEVENTMSG, GETSIGINFO, SETSIGINFO, GETREGSET, SETREGSET, SEIZE, INTERRUPT, LISTEN, GETSIGMASK = 0x420a, SETSIGMASK, GET_SYSCALL_INFO = 0x420e };
enum : uint32_t { SYSGOOD = 1, ON_FORK = 2, ON_VFORK = 4, ON_CLONE = 8, ON_EXEC = 16, ON_VFORKDONE = 32, ON_EXIT = 64, ON_SECCOMP = 128, EXITKILL = 1 << 20, OPTIONS = 0x1000ff };
enum { EV_FORK = 1, EV_VFORK, EV_CLONE, EV_EXEC, EV_VFORKDONE, EV_EXIT, EV_SECCOMP, EV_STOP = 128 };
enum { SIGTRAP = 5, SIGKILL = 9, SIGSTOP = 19, TF = 0x100, NREGS = 27, DEBUGREG = 848 /* where user.h's struct has them */, USER_SIZE = 912 };

struct Trace {
    Proc *by;     /* who traces it; null: nobody any more */
    Trace *next;  /* the next of his */
    Thread *t;    /* null: it has ended, */
    Proc *of;     /* its process: null once a thread of one has ended that lives on */
    int tid, num, pgid; /* num: tid, as `by` calls it */
    uint32_t opts;
    bool seized, power; /* power: `by` may trace anybody there */
    int how;            /* it was let go with: CONT, SYSCALL, SYSEMU, SINGLESTEP */
    bool stopped, told, listens; /* told: wait has said so */
    bool ended;
    int status; /* of its end */
    int code;   /* why it stands: the signal, and an EV_ << 8 */
    uint64_t msg;
    int sig;    /* what it is to go on with */
    bool has_info;
    int32_t info[32]; /* siginfo */
    long nr;          /* orig_rax: the system call it is in, or -1 */
    bool fp_new, bases_new, dr_new;
    uint64_t fsbase, gsbase;
    uint8_t op; /* of what it stands at, for GET_SYSCALL_INFO: 1 the way into a call, 2 out, 3 seccomp */
    uint32_t data;
    void *fp;
};

static int own(const Proc *p) { return p->nr[p->pids->level]; }
static Frame *frame(Trace *r) { return r->t->uf; }
static void unlink(Trace *r)
{
    if (!r->by) return;
    Trace **pp = &r->by->tracees;
    while (*pp != r) pp = &(*pp)->next;
    *pp = r->next, r->by = nullptr;
    if (r->t) r->t->traced = false;
}
static void gone(Trace *r) /* and nothing points at it */
{
    unlink(r);
    if (r->t) r->t->trace = nullptr;
    if (r->of && r->of->trace == r) r->of->trace = nullptr;
    kfree(r->fp), kfree(r);
}
static void link(Trace *r, Proc *by, Thread *t, Proc *of)
{
    r->by = by, r->next = by->tracees, by->tracees = r;
    r->t = t, r->of = of, r->tid = t->tid, r->num = num_in(of->pids, t->nr, by->pids);
    r->power = cred_can(&by->cred, of->cred.user, CAP_SYS_PTRACE);
    r->how = CONT, r->listens = false;
    t->trace = r, t->traced = true, t->passed = 0;
    if (t->tid == of->pid) of->trace = r;
}
static Trace *new(void)
{
    Trace *r = kzalloc(sizeof *r);
    if (r && !(r->fp = kzalloc(xsave_size))) kfree(r), r = nullptr;
    if (r) r->nr = -1;
    return r;
}
static void let_go(Trace *r) /* nobody traces it any more */
{
    Thread *t = r->t;
    Proc *p = r->of;
    unlink(r);
    if (!t) {
        bool over = r->ended && p;
        gone(r);
        if (over) proc_announce(p); /* its parent hears of its end only now */
        return;
    }
    r->opts = 0, r->how = CONT, r->listens = false;
    if (r->stopped) r->stopped = false, wq_wake(&t->halt, ALL);
    else thread_attention(t, ATT_STOP); /* it cleans up by itself */
}

/* ---- the thread's side ---- */

static void dr_load(Cpu *c, const uint64_t *dr)
{
    wrdr7(0);
    if ((c->dr_on = dr && dr[7])) wrdr0(dr[0]), wrdr1(dr[1]), wrdr2(dr[2]), wrdr3(dr[3]), wrdr7(dr[7]);
}
void trace_switch(Cpu *c, Thread *next) { dr_load(c, next->dr); }

/* The running thread stops, for code, unless it is to end. False: it did not. */
static bool stop(Trace *r, int code, uint64_t msg, const int32_t *info, bool last)
{
    Thread *t = this_thread();
    Proc *p = t->proc;
    if (t->proc->killed || (p->exiting && p->survivor != t && !last)) return false;
    if (t->stepping) t->uf->rflags &= ~(uint64_t)TF, t->stepping = false;
    xsave(r->fp);
    r->fsbase = rdmsr(MSR_FS_BASE), r->gsbase = rdmsr(MSR_KERNEL_GS_BASE);
    r->code = code, r->msg = msg, r->sig = 0, r->told = r->fp_new = r->bases_new = r->dr_new = r->listens = false, r->stopped = true;
    if ((r->has_info = info)) memcpy(r->info, info, sizeof r->info);
    sig_news(r->by, p, r->num, 4 /* CLD_TRAPPED */, code);
    wq_wake(&r->by->child_wait, ALL);
    while (r->stopped && wq_wait(&t->halt, &procs, 0, ATT_KILL) != INTERRUPTED) {}
    r->stopped = r->listens = false, r->op = 0;
    if (r->fp_new) memcpy(t->xsave, r->fp, xsave_size), fp_sanitize(t->xsave), xrstor(t->xsave), this_cpu()->fpu = t;
    if (r->bases_new) wrmsr(MSR_FS_BASE, r->fsbase), wrmsr(MSR_KERNEL_GS_BASE, r->gsbase);
    if (r->dr_new) dr_load(this_cpu(), t->dr);
    if (r->how == SINGLESTEP && r->by) t->uf->rflags |= TF, t->stepping = true;
    return true;
}
static bool event(Trace *r, int sig, int ev, uint64_t msg, bool last)
{
    int code = sig | ev << 8;
    return stop(r, code, msg, (int32_t[32]){SIGTRAP, 0, code, 0, own(r->of), (int32_t)uid_said_to(r->of, r->of->cred.uid)}, last);
}
/* A signal for sig_deliver: what is to be done with it, which may be another, or none (0). */
int trace_signal(long *nr, int sig, SigInfo *info)
{
    Thread *t = this_thread();
    int32_t v[32] = {0};
    sig_info_out(v, sig, info);
    uint64_t f = spin_lock(&procs);
    Trace *r = t->trace;
    if (r && r->by) {
        Proc *by = r->by;
        r->nr = *nr;
        int pid = num_in(by->pids, by->nr, t->proc->pids), uid = (int)uid_said_to(t->proc, by->cred.uid);
        if (stop(r, sig, 0, v, false)) {
            *nr = r->nr;
            if (r->sig == sig) sig_info_in(r->info, sig, info);
            else *info = (SigInfo){.pid = pid, .uid = uid}; /* (as if he had sent it) */
            sig = r->sig;
        } else
            sig = 0; /* it ends */
    }
    spin_unlock(&procs, f);
    return sig;
}
/* Something to tell that is no signal: it stands still with its process; or was asked to stop, or its process goes on (a seized one). Or it is traced no more. */
void trace_look(long *nr)
{
    Thread *t = this_thread();
    Proc *p = t->proc;
    uint64_t f = spin_lock(&procs);
    Trace *r = t->trace;
    if (r && !r->by) {
        if (t->stepping) t->uf->rflags &= ~(uint64_t)TF, t->stepping = false;
        gone(r);
        t->passed = 0, t->poked = false;
        if (p->stopped) atomic_fetch_or(&t->attention, ATT_STOP);
    } else if (r) {
        bool still = p->stopped;
        r->nr = *nr, t->poked = false;
        if (still) t->passed = p->halts;
        if (r->seized) event(r, still ? p->stopsig : SIGTRAP, EV_STOP, 0, false);
        else if (still) stop(r, p->stopsig, 0, nullptr, false);
        *nr = r->nr;
    }
    spin_unlock(&procs, f);
}
static void raise(Proc *p, int sig) /* as if the tracer had sent it */
{
    if (sig) sig_send(p, this_thread()->tid, sig, &(SigInfo){.code = 0, .pid = own(p), .uid = (int32_t)uid_said_to(p, p->cred.uid)});
}
/* Into a system call, whose number is in f->rax, and out of it: f->rax is what it returns. In: whether to make it. */
bool trace_enter(Frame *f, long *nr)
{
    Thread *t = this_thread();
    bool go = true;
    uint64_t fl = spin_lock(&procs);
    Trace *r = t->trace;
    if (r && r->by) {
        r->nr = *nr;
        if (r->how == SYSCALL || r->how == SYSEMU) {
            f->rax = (uint64_t)-ENOSYS, r->op = 1;
            bool emu = r->how == SYSEMU;
            int code = SIGTRAP | (r->opts & SYSGOOD ? 0x80 : 0);
            bool did = stop(r, code, 1, (int32_t[32]){SIGTRAP, 0, code, 0, own(r->of), (int32_t)uid_said_to(r->of, r->of->cred.uid)}, false);
            *nr = r->nr;
            if (did) raise(t->proc, r->sig);
            if (!did || emu || *nr < 0) go = false;
            else f->rax = (uint64_t)*nr;
        }
    }
    spin_unlock(&procs, fl);
    return go;
}
void trace_leave(long *nr)
{
    Thread *t = this_thread();
    uint64_t f = spin_lock(&procs);
    Trace *r = t->trace;
    if (r && r->by) {
        r->nr = *nr;
        if (t->stepping) { /* the trap would come only after the next instruction */
            spin_unlock(&procs, f);
            sig_fault(SIGTRAP, 1, t->uf->rip);
            return;
        }
        if (r->how == SYSCALL) {
            r->op = 2;
            int code = SIGTRAP | (r->opts & SYSGOOD ? 0x80 : 0);
            if (stop(r, code, 2, (int32_t[32]){SIGTRAP, 0, code, 0, own(r->of), (int32_t)uid_said_to(r->of, r->of->cred.uid)}, false)) raise(t->proc, r->sig);
            *nr = r->nr;
        }
    }
    spin_unlock(&procs, f);
}
/* A handler has just been called: who goes step by step sees its first instruction. */
void trace_handler(void)
{
    uint64_t f = spin_lock(&procs);
    Trace *r = this_thread()->trace;
    if (r && r->by && r->how == SINGLESTEP) event(r, SIGTRAP, 0, 0, false);
    spin_unlock(&procs, f);
}
/* The rules a thread has for its calls (seccomp.c) say that the tracer is to decide. False: there is none who wants to. f->rax: the call's number, as he leaves
   it, or -1 for none, *result then. */
bool trace_seccomp(Frame *f, uint32_t data, long *result)
{
    bool asked = false;
    uint64_t fl = spin_lock(&procs);
    Trace *r = this_thread()->trace;
    if (r && r->by && (r->opts & ON_SECCOMP)) {
        r->nr = (long)f->rax, f->rax = (uint64_t)-ENOSYS, r->op = 3, r->data = data;
        asked = event(r, SIGTRAP, EV_SECCOMP, data, false);
        *result = (long)f->rax, f->rax = (uint64_t)(int64_t)(int)r->nr;
    }
    spin_unlock(&procs, fl);
    return asked;
}
void trace_exec(void) /* the running thread has started a program and is its process now */
{
    Thread *t = this_thread();
    Proc *p = t->proc;
    uint64_t f = spin_lock(&procs);
    Trace *r = t->trace;
    if (p->trace && p->trace != r) gone(p->trace); /* the first thread that was */
    kfree(t->dr), t->dr = nullptr;
    if (this_cpu()->dr_on) dr_load(this_cpu(), nullptr);
    if (r && r->by) {
        int before = r->num;
        r->tid = p->pid, r->num = num_in(p->pids, t->nr, r->by->pids), p->trace = r, r->nr = 59;
        if (r->opts & ON_EXEC) event(r, SIGTRAP, EV_EXEC, (uint64_t)before, false);
        else if (!r->seized) raise(p, SIGTRAP);
    }
    spin_unlock(&procs, f);
}
bool trace_weak(const Proc *p) /* it is traced by one who may not see what a program with powers does */
{
    bool weak = false;
    uint64_t f = spin_lock(&procs);
    for (const Thread *t = p->threads; t; t = t->pnext) weak |= t->traced && !t->trace->power;
    spin_unlock(&procs, f);
    return weak;
}
/* The running thread, which its process calls by, has made another: traced as well, if the tracer has asked for that. room: a Trace for it, or it is freed.
   Returns what trace_made is to say, or 0. */
int trace_born(Thread *n, Proc *of, uint64_t flags, uint64_t signal, Trace *room)
{
    enum { VFORK = 0x4000, PTRACE = 0x2000, UNTRACED = 0x800000 };
    Trace *r = this_thread()->trace;
    int ev = flags & VFORK ? EV_VFORK : signal != 17 ? EV_CLONE : EV_FORK;
    if (!r || !r->by || !room || (flags & UNTRACED) || (!(r->opts & 1u << ev) && !(flags & PTRACE))) {
        trace_drop(room);
        return 0;
    }
    room->opts = r->opts, room->seized = r->seized;
    if (!n->trace) {
        link(room, r->by, n, of), room->power = r->power;
        if (r->seized) n->poked = true, atomic_fetch_or(&n->attention, ATT_STOP);
        else n->sigpending |= 1ull << (SIGSTOP - 1), atomic_fetch_or(&n->attention, ATT_SIG);
    } else
        trace_drop(room);
    return r->opts & 1u << ev ? ev : 0;
}
void trace_made(int ev, const PidNs *ns, const int nr[PID_DEEP])
{
    uint64_t f = spin_lock(&procs);
    Trace *r = this_thread()->trace;
    if (r && r->by && (ev || (r->opts & ON_VFORKDONE))) event(r, SIGTRAP, ev ? ev : EV_VFORKDONE, (uint64_t)num_in(ns, nr, r->by->pids), false);
    spin_unlock(&procs, f);
}
Trace *trace_room(void) { return new(); }
void trace_drop(Trace *room)
{
    if (room) kfree(room->fp), kfree(room);
}

void trace_exit(int status) /* the running thread is about to end, with nothing given back yet */
{
    Thread *t = this_thread();
    Proc *p = t->proc;
    uint64_t f = spin_lock(&procs);
    Trace *r = t->trace;
    if (r && r->by && (r->opts & ON_EXIT)) {
        atomic_fetch_and(&t->attention, ~ATT_KILL);
        event(r, SIGTRAP, EV_EXIT, (uint64_t)(uint32_t)(p->exiting && !p->survivor ? p->status : status), true);
    }
    spin_unlock(&procs, f);
}
void trace_ended(Thread *t, Proc *p, int status) /* procs held: t is no more of p's threads */
{
    Trace *r = t->trace;
    if (!r) return;
    if (r->by && t->tid == p->pid) { /* the first thread's end is told of with the process's */
        r->t->traced = false, r->t = nullptr, t->trace = nullptr;
        return;
    }
    if (!r->by) return gone(r);
    r->pgid = p->pgid, r->status = status;
    t->traced = false, t->trace = nullptr, r->t = nullptr, r->of = nullptr, r->ended = true;
    sig_news(r->by, p, r->num, status & 0x80 ? 3 : status & 0x7f ? 2 : 1, status & 0x7f ? status & 0x7f : status >> 8);
    wq_wake(&r->by->child_wait, ALL);
}
/* procs held: the process has ended. Whom it traces it traces no longer. True: another than its parent traces it, and hears of it before that one. */
bool trace_over(Proc *p)
{
    while (p->tracees) {
        Trace *r = p->tracees;
        if ((r->opts & EXITKILL) && r->of && !r->ended) sig_send(r->of, 0, SIGKILL, nullptr);
        let_go(r);
    }
    Trace *r = p->trace;
    if (!r) return false;
    if (!r->by || r->by == p->parent) return gone(r), false;
    r->pgid = p->pgid, r->status = p->status, r->ended = true;
    int low = p->status & 0x7f;
    sig_news(r->by, p, r->num, p->status & 0x80 ? 3 : low ? 2 : 1, low ? low : p->status >> 8);
    wq_wake(&r->by->child_wait, ALL);
    return true;
}

/* ---- the tracer's side ---- */

/* For wait4: has one of those that p traces stopped or ended? As wait_for; *code: siginfo's. */
int trace_wait(Proc *p, long pid, bool stay, int *status, int *code, uint64_t t[2], bool *any) /* procs held */
{
    for (Trace *r = p->tracees; r; r = r->next) {
        int group = r->of ? r->of->pgid : r->pgid, num = r->num;
        if (pid > 0 ? r->tid != pid : pid != -1 && group != (pid ? -pid : p->pgid)) continue;
        *any = true;
        if (r->ended) {
            *status = r->status, *code = r->status & 0x80 ? 3 : r->status & 0x7f ? 2 : 1;
            if (!stay) let_go(r);
            return num;
        }
        if (r->stopped && !r->told) {
            *status = r->code << 8 | 0x7f, *code = 4;
            r->told = !stay;
            spin_acquire(&r->of->sig), proc_spent(r->of, t), spin_release(&r->of->sig);
            return num;
        }
    }
    return 0;
}
int trace_find(const Proc *p, int num) /* procs held: a thread p traces that is no more, and p has not heard of it yet */
{
    for (const Trace *r = p->tracees; r; r = r->next)
        if (r->num == num) return r->tid;
    return -1;
}
bool trace_told(const Proc *c, const Proc *p) { return c->trace && c->trace->by == p; } /* its stops are p's to hear of as its tracer, not as its parent */
int trace_who(const Thread *t, const PidNs *ns, bool *stopped) /* procs held: who traces it, as ns calls him, or 0 */
{
    if (!t->traced) return 0;
    *stopped = t->trace->stopped;
    return num_in(t->trace->by->pids, t->trace->by->nr, ns);
}
void trace_goes(Proc *p) /* procs, p->sig held: SIGCONT has come: who listens is to hear of it */
{
    for (Thread *t = p->threads; t; t = t->pnext) {
        if (!t->traced || !t->trace->seized) continue;
        t->poked = true;
        if (t->trace->listens) t->trace->listens = t->trace->stopped = false, t->trace->how = CONT, wq_wake(&t->halt, ALL);
        thread_attention(t, ATT_STOP);
    }
}
static Trace *mine(const Proc *p, int tid, bool still);
static long attach(Proc *p, int tid, bool seize, uint64_t addr, uint64_t opts)
{
    if (seize && (addr || (opts & ~(uint64_t)OPTIONS))) return -EIO;
    Trace *r = new();
    if (!r) return -ENOMEM;
    for (bool still = false;;) {
        Proc *q;
        uint64_t f = spin_lock(&procs);
        Thread *t = thread_of(tid, &q);
        long e = !t || q->exiting ? -ESRCH : q == p || !cred_sees(q) || t->traced || t->helper ? -EPERM : 0;
        if (!e && q->execing) e = -EAGAIN;
        if (!e) {
            if (t->trace) kfree(r->fp), kfree(r), r = t->trace; /* (someone has just let go of it) */
            r->seized = seize, r->opts = seize ? (uint32_t)opts : 0;
            link(r, p, t, q);
            if (!seize) sig_send(q, tid, SIGSTOP, &(SigInfo){.pid = num_in(p->pids, p->nr, q->pids), .uid = (int32_t)uid_said_to(q, p->cred.uid)});
            spin_acquire(&q->sig);
            if ((still = q->stopped)) thread_attention(t, ATT_STOP), wq_wake(&q->stop_wait, ALL);
            spin_release(&q->sig);
        }
        spin_unlock(&procs, f);
        if (e == -EAGAIN) {
            thread_sleep(1000000);
            if (!(atomic_load(&this_thread()->attention) & (ATT_SIG | ATT_KILL))) continue;
            e = -EINTR;
        }
        if (e) kfree(r->fp), kfree(r);
        for (int i = 0; !e && still && i < 2000; i++) { /* it stood still with its process: now it does so for its tracer, and that is not long in coming */
            f = spin_lock(&procs);
            const bool there = !mine(p, tid, false) || mine(p, tid, true);
            spin_unlock(&procs, f);
            if (there || thread_sleep_until(now_ns() + 100000, ATT_SIG | ATT_KILL) == INTERRUPTED) break;
        }
        return e;
    }
}
static long traceme(Proc *p)
{
    Trace *r = new();
    Thread *t = this_thread();
    if (!r) return -ENOMEM;
    uint64_t f = spin_lock(&procs);
    bool ok = !t->trace && p->parent;
    if (ok) link(r, p->parent, t, p);
    spin_unlock(&procs, f);
    if (!ok) kfree(r->fp), kfree(r);
    return ok ? 0 : -EPERM;
}
static const uint8_t reg_at[NREGS] = {14, 13, 12, 11, 6, 1, 10, 9, 8, 7, 0, 2, 3, 4, 5, 255 /* orig_rax */, 17, 18 /* cs */, 19, 20, 21 /* ss */, 255 /* fs_base */, 255, 255, 255, 255, 255}; /* user_regs_struct's, in a Frame */
enum { R_ORIG = 15, R_RIP, R_CS, R_FLAGS, R_SS = 20, R_FS, R_GS };
static uint64_t reg_get(Trace *r, int i)
{
    switch (i) {
    case R_ORIG: return (uint64_t)r->nr;
    case R_CS: return 0x33; /* what Linux has there, and debuggers know a 64-bit program by */
    case R_SS: return 0x2b;
    case R_FS: return r->fsbase;
    case R_GS: return r->gsbase;
    }
    return reg_at[i] == 255 ? 0 : ((uint64_t *)frame(r))[reg_at[i]];
}
static bool reg_set(Trace *r, int i, uint64_t v)
{
    if ((i == R_RIP || i == R_FS || i == R_GS) && v >= USER_END) return false;
    if (i == R_ORIG) r->nr = (int)v;
    else if (i == R_FS) r->fsbase = v, r->bases_new = true;
    else if (i == R_GS) r->gsbase = v, r->bases_new = true;
    else if (i == R_FLAGS) frame(r)->rflags = (v & FLAGS_USER) | 0x202;
    else if (i != R_CS && i != R_SS && reg_at[i] != 255) ((uint64_t *)frame(r))[reg_at[i]] = v;
    return true;
}
static bool regs_set(Trace *r, const uint64_t *v, int n)
{
    for (int i = 0; i < n; i++)
        if ((i == R_RIP || i == R_FS || i == R_GS) && v[i] >= USER_END) return false;
    for (int i = 0; i < n; i++) reg_set(r, i, v[i]);
    return true;
}
static long dr_set(Trace *r, int i, uint64_t v, uint64_t **room)
{
    Thread *t = r->t;
    if (i == 4 || i == 5) return -EIO;
    if (!t->dr) t->dr = *room, *room = nullptr;
    if (!t->dr) return -ENOMEM;
    if (i < 4 && v >= USER_END - 8) return -EINVAL;
    if (i == 7) {
        v &= 0xffff03ff; /* (none of the bits that would trap elsewhere) */
        for (int k = 0; k < 4; k++) {
            unsigned on = v >> 2 * k & 3, rw = v >> (16 + 4 * k) & 3, len = v >> (18 + 4 * k) & 3;
            if (on && (rw == 2 || (!rw && len))) return -EINVAL;
        }
        if (v & 0xff) v |= 0x400;
    }
    t->dr[i] = v, r->dr_new = true;
    return 0;
}
static Trace *mine(const Proc *p, int tid, bool still) /* procs held */
{
    Trace *r = p->tracees;
    while (r && (r->tid != tid || r->ended || !r->t)) r = r->next;
    return r && still && (!r->stopped || r->listens) ? nullptr : r;
}
/* What the kernel says of the system call at which a thread stands */
static uint32_t call_info(Trace *r, uint8_t b[88])
{
    const Frame *f = frame(r);
    uint64_t v[7] = {(uint64_t)r->nr, f->rdi, f->rsi, f->rdx, f->r10, f->r8, f->r9};
    memset(b, 0, 88);
    b[0] = r->op, memcpy(b + 4, &(uint32_t){0xc000003e}, 4), memcpy(b + 8, &f->rip, 8), memcpy(b + 16, &f->rsp, 8);
    if (r->op == 2) memcpy(b + 24, &f->rax, 8), b[32] = f->rax >= -4095ull;
    else if (r->op) memcpy(b + 24, v, 56), memcpy(b + 80, &r->data, 4);
    return r->op == 0 ? 24 : r->op == 1 ? 80 : r->op == 2 ? 33 : 84;
}
static Space *space_of(Proc *p, int tid) /* of a stopped thread, with a reference; or null */
{
    uint64_t f = spin_lock(&procs);
    Trace *r = mine(p, tid, true);
    Space *s = r ? r->of->space : nullptr;
    if (s) atomic_fetch_add(&s->refs, 1);
    spin_unlock(&procs, f);
    return s;
}
long sys_ptrace(Proc *p, uint64_t req, int tid, uint64_t addr, uint64_t data)
{
    uint64_t f, v = 0, iov[2] = {0}, n = 0, regs = NREGS * 8, *room = nullptr;
    uint8_t *b = nullptr;
    long e = 0;
    bool into = false, out = false; /* `data` is where n bytes of b come from, or go to */
    if (req == TRACEME) return traceme(p);
    if (req == ATTACH || req == SEIZE) return attach(p, tid, req == SEIZE, addr, data);
    /* what goes in: nothing of the program's memory can be touched under the lock */
    switch (req) {
    case PEEKTEXT: case PEEKDATA: case POKETEXT: case POKEDATA: {
        Space *s = space_of(p, tid);
        if (!s) return -ESRCH;
        if (req >= POKETEXT) e = space_write(s, addr, &data, 8);
        else if (!(e = space_read(s, addr, &v, 8)) && copy_out(data, &v, 8)) e = -EFAULT;
        space_put(s);
        return e == -EFAULT ? -EIO : e;
    }
    case GETREGS: n = regs, out = true; break;
    case SETREGS: n = regs, into = true; break;
    case GETFPREGS: n = 512, out = true; break;
    case SETFPREGS: n = 512, into = true; break;
    case GETSIGINFO: n = 128, out = true; break;
    case SETSIGINFO: n = 128, into = true; break;
    case GETEVENTMSG: n = 8, out = true; break;
    case GETSIGMASK: case SETSIGMASK:
        if (addr != 8) return -EINVAL;
        n = 8, out = req == GETSIGMASK, into = !out;
        break;
    case PEEKUSER: case POKEUSER:
        if ((addr & 7) || addr >= USER_SIZE) return -EIO;
        n = req == PEEKUSER ? 8 : 0, out = n;
        break;
    case GETREGSET: case SETREGSET: {
        uint64_t whole = addr == 1 ? regs : addr == 2 ? 512 : addr == 0x202 ? xsave_size : 0;
        if (!whole) return -EINVAL;
        if (copy_in(iov, data, 16)) return -EFAULT;
        n = MIN(iov[1], whole);
        if ((n & 7) || (addr == 0x202 && req == SETREGSET && n != whole)) return -EINVAL;
        if (copy_out(data + 8, &n, 8)) return -EFAULT;
        data = iov[0], out = req == GETREGSET, into = !out;
        break;
    }
    case GET_SYSCALL_INFO: n = 88, out = true; break;
    case CONT: case SYSCALL: case SYSEMU: case SINGLESTEP: case DETACH:
        if (data > 64) return -EIO;
        break;
    case SETOPTIONS:
        if (data & ~(uint64_t)OPTIONS) return -EINVAL;
        break;
    case KILL: case INTERRUPT: case LISTEN: break;
    default: return -EIO;
    }
    if (n && !(b = kzalloc(MAX(n, 512ul)))) return -ENOMEM;
    if (into && copy_in(b, data, n)) return kfree(b), -EFAULT;
    if (req == POKEUSER && addr >= DEBUGREG) room = kzalloc(8 * 8);
    f = spin_lock(&procs);
    Trace *r = mine(p, tid, req != KILL && req != INTERRUPT);
    Thread *t = r ? r->t : nullptr;
    if (!r) e = -ESRCH;
    else switch (req) {
    case GETREGSET: case GETREGS: case GETFPREGS:
        if (req == GETREGS || (req == GETREGSET && addr == 1))
            for (uint64_t i = 0; i < n / 8; i++) ((uint64_t *)(void *)b)[i] = reg_get(r, (int)i);
        else {
            memcpy(b, r->fp, n);
            uint64_t sw[6] = {xsave_features};
            if (n >= 464) memset(b + 464, 0, MIN(n - 464, 48)); /* the 48 bytes left to software: there Linux says what the processor has */
            if (addr == 0x202 && req == GETREGSET && n >= 512) memcpy(b + 464, sw, 48);
        }
        break;
    case SETREGSET: case SETREGS: case SETFPREGS:
        if (req == SETREGS || (req == SETREGSET && addr == 1)) e = regs_set(r, (uint64_t *)(void *)b, (int)(n / 8)) ? 0 : -EIO;
        else {
            uint64_t have;
            memcpy(r->fp, b, n), r->fp_new = true;
            if (n <= 512) memcpy(&have, (char *)r->fp + 512, 8), have |= 3, memcpy((char *)r->fp + 512, &have, 8);
        }
        break;
    case PEEKUSER:
        v = addr < regs ? reg_get(r, (int)(addr / 8)) : addr >= DEBUGREG && t->dr ? t->dr[(addr - DEBUGREG) / 8] : 0;
        memcpy(b, &v, 8);
        break;
    case POKEUSER: e = addr < regs ? (reg_set(r, (int)(addr / 8), data) ? 0 : -EIO) : addr < DEBUGREG ? -EIO : dr_set(r, (int)((addr - DEBUGREG) / 8), data, &room); break;
    case GETSIGINFO: r->has_info ? (void)memcpy(b, r->info, n) : (void)(e = -EINVAL); break;
    case SETSIGINFO: r->has_info ? (void)memcpy(r->info, b, n) : (void)(e = -EINVAL); break;
    case GETEVENTMSG: memcpy(b, &r->msg, 8); break;
    case GETSIGMASK: v = t->restore_mask ? t->sigsaved : t->sigmask, memcpy(b, &v, 8); break;
    case SETSIGMASK: memcpy(&v, b, 8), sig_mask_set(t, v); break;
    case GET_SYSCALL_INFO: e = (long)call_info(r, b), n = MIN(addr, (uint64_t)e); break;
    case SETOPTIONS: r->opts = (uint32_t)data; break;
    case CONT: case SYSCALL: case SYSEMU: case SINGLESTEP:
        r->how = (int)req, r->sig = (int)data, r->stopped = false;
        wq_wake(&t->halt, ALL);
        break;
    case DETACH: r->sig = (int)data, let_go(r); break;
    case KILL:
        if (r->stopped) sig_send(r->of, 0, SIGKILL, nullptr);
        break;
    case INTERRUPT:
        if (!r->seized) e = -EIO;
        else if (r->stopped && !r->listens) t->poked = true;
        else {
            t->poked = true;
            if (r->listens) r->listens = r->stopped = false, r->how = CONT, wq_wake(&t->halt, ALL);
            thread_attention(t, ATT_SIG | ATT_STOP); /* out of a sleep as well */
        }
        break;
    case LISTEN:
        if (!r->seized || r->code >> 8 != EV_STOP) e = -EIO;
        else {
            r->listens = true;
            if (t->poked) r->listens = r->stopped = false, r->how = CONT, wq_wake(&t->halt, ALL);
        }
        break;
    }
    spin_unlock(&procs, f);
    if (e >= 0 && out && copy_out(data, b, n)) e = -EFAULT;
    kfree(b), kfree(room);
    return e;
}

/* process_vm_readv and _writev: between the caller's memory (l) and another's (r) */
long sys_process_vm(int pid, uint64_t lv, uint64_t ln, uint64_t rv, uint64_t rn, uint64_t flags, bool write)
{
    if (flags || ln > 1024 || rn > 1024) return -EINVAL;
    uint64_t *v = kmalloc((ln + rn) * 16 + 8), done = 0, li = 0, lo = 0;
    char *b = kmalloc(PAGE);
    long e = !v || !b ? -ENOMEM : copy_in(v, lv, ln * 16) || copy_in(v + 2 * ln, rv, rn * 16) ? -EFAULT : 0;
    Space *s = nullptr;
    if (!e) {
        Proc *q;
        uint64_t f = spin_lock(&procs);
        Thread *t = thread_of(pid, &q);
        if (!t) e = -ESRCH;
        else if (!cred_sees(q)) e = -EPERM;
        else s = q->space, atomic_fetch_add(&s->refs, 1);
        spin_unlock(&procs, f);
    }
    for (uint64_t i = 0; !e && i < ln + rn; i++)
        if (v[2 * i + 1] >> 63) e = -EINVAL;
    for (uint64_t i = 0; !e && i < rn; i++)
        for (uint64_t at = v[2 * (ln + i)], left = v[2 * (ln + i) + 1], c; !e && left; at += c, left -= c, lo += c, done += c) {
            while (li < ln && lo == v[2 * li + 1]) li++, lo = 0;
            if (li == ln) goto out;
            c = MIN(MIN(left, v[2 * li + 1] - lo), PAGE - at % PAGE);
            const uint64_t own = v[2 * li] + lo;
            if (write ? copy_in(b, own, c) || space_write_as(s, at, b, c) : space_read_as(s, at, b, c) || copy_out(own, b, c)) e = -EFAULT, c = 0;
        }
out:
    if (s) space_put(s);
    kfree(v), kfree(b);
    return done ? (long)done : e;
}
