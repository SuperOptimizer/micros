/* Signals, as Linux's programs expect them. A signal is sent to a process (any thread that does not block it takes
   it) or to one thread; it waits as a bit until a thread that may take it is on its way back into its program, and
   there it is acted on: ignored, the end of the process, or a call of the program's handler, for which the thread's
   registers are put on its own stack in the layout Linux uses (a handler may read and change them) and come back
   through rt_sigreturn. A sleep that a signal may end returns early for it; the system call then fails with EINTR, or
   is made again when the handler asked for that (SA_RESTART) or when there turned out to be nothing to run.
   A signal that stops a process (SIGSTOP, ^Z) is not even pending: whoever sends it marks the process, and each of its threads stands
   still before it goes back to its program; one that sleeps in a system call sleeps on. */
#include "k.h"

enum { SIG_DFL = 0, SIG_IGN = 1, O_NONBLOCK = 0x800, O_CLOEXEC = 0x80000 };
enum { SA_NOCLDSTOP = 1, SA_NOCLDWAIT = 2, SA_RESTORER = 0x04000000, SA_ONSTACK = 0x08000000, SA_RESTART = 0x10000000, SA_NODEFER = 0x40000000, SA_RESETHAND = 0x80000000 };
enum { SIGILL = 4, SIGTRAP = 5, SIGBUS = 7, SIGFPE = 8, SIGKILL = 9, SIGSEGV = 11, SIGALRM = 14, SIGCHLD = 17, SIGCONT = 18, SIGSTOP = 19,
       SIGTSTP = 20, SIGTTIN = 21, SIGTTOU = 22, SIGURG = 23, SIGWINCH = 28 };
#define BIT(sig)    (1ull << ((sig) - 1))
#define UNBLOCKABLE (BIT(SIGKILL) | BIT(SIGSTOP))
#define FAULTS      (BIT(SIGILL) | BIT(SIGTRAP) | BIT(SIGBUS) | BIT(SIGFPE) | BIT(SIGSEGV) | BIT(31) /* SIGSYS */)
/* what does nothing unless the program says otherwise */
#define DFL_IGNORE  (BIT(SIGCHLD) | BIT(SIGURG) | BIT(SIGWINCH) | BIT(SIGCONT) | BIT(SIGSTOP) | BIT(SIGTSTP) | BIT(SIGTTIN) | BIT(SIGTTOU))

#define STOPS (BIT(SIGSTOP) | BIT(SIGTSTP) | BIT(SIGTTIN) | BIT(SIGTTOU))

static bool ignored(Proc *p, int sig)
{
    uint64_t h = p->act[sig - 1].handler;
    return h == SIG_IGN || (h == SIG_DFL && (DFL_IGNORE & BIT(sig)));
}
/* p->sig held: t's attention is on a signal exactly when one it does not block is pending */
static void recalc(Proc *p, Thread *t)
{
    if (((t->sigpending | p->sigpending) & ~t->sigmask) || t->poked) {
        if (!(atomic_load(&t->attention) & ATT_SIG)) thread_attention(t, ATT_SIG);
    } else
        atomic_fetch_and(&t->attention, ~ATT_SIG);
}
void sig_retarget(Proc *p)
{
    for (Thread *t = p->threads; t; t = t->pnext) recalc(p, t);
}
/* p->sig held */
static void set_mask(Proc *p, Thread *t, uint64_t mask)
{
    uint64_t old = t->sigmask;
    t->sigmask = mask & ~UNBLOCKABLE;
    if (p->sigpending & t->sigmask & ~old)
        sig_retarget(p); /* what this thread now blocks, another may take */
    else
        recalc(p, t);
}

/* A real-time signal (32 and up) comes as often as it was sent, in that order: the first is pending like any other, the rest wait here (p->sig held). */
typedef struct Queued {
    struct Queued *next;
    int sig, tid; /* tid: to that thread alone; 0: to the process */
    SigInfo info;
} Queued;
static bool queue(Proc *p, int tid, int sig, const SigInfo *info)
{
    Queued **pp = &p->queued, *q;
    if (p->nqueued >= MIN(p->lim[11][0], 65536) || !(q = kmalloc(sizeof *q))) return false;
    while (*pp) pp = &(*pp)->next;
    return *q = (Queued){nullptr, sig, tid, info ? *info : (SigInfo){.code = 0x80}}, *pp = q, p->nqueued++, true;
}
static void next_of(Proc *p, Thread *t, int sig) /* one has just been taken that had been sent to t alone, or (null) to the process */
{
    if (sig < 32) return;
    for (Queued **pp = &p->queued, *q; (q = *pp); pp = &q->next) {
        if (q->sig != sig || q->tid != (t ? t->tid : 0)) continue;
        if (t) t->sigpending |= BIT(sig), t->sent ? (void)(t->sent[sig - 1] = q->info) : (void)0;
        else p->sigpending |= BIT(sig), p->info[sig - 1] = q->info;
        *pp = q->next, p->nqueued--, kfree(q);
        return;
    }
}
void sig_unqueue(Proc *p, int tid) /* of a thread that has ended; 0: all */
{
    for (Queued **pp = &p->queued, *q; (q = *pp);)
        if (!tid || q->tid == tid) *pp = q->next, p->nqueued--, kfree(q);
        else pp = &q->next;
}
static SigInfo own_info(Proc *p, Thread *t, int sig) { return t->sent ? t->sent[sig - 1] : (SigInfo){.code = -6 /* sent to this thread */, .pid = p->nr[p->pids->level], .uid = (int32_t)uid_said_to(p, p->cred.uid)}; }
static atomic_bool watched; /* somebody has used signalfd: a signal may be what a poll waits for */
long sig_send(Proc *p, int tid, int sig, const SigInfo *info)
{
    uint64_t bit = BIT(sig), f = spin_lock(&p->sig);
    Thread *t = p->threads;
    long r = 0;
    bool seen = false; /* by who traces it, whatever it does itself */
    p->sigcame++;
    if (sig >= 32 && !p->lim[11][0] && info && info->code) return spin_unlock(&p->sig, f), -EAGAIN; /* (as kill's, with nothing to say, it may come even so) */
    if (tid)
        while (t && t->tid != tid) t = t->pnext;
    if (!t)
        r = tid ? -ESRCH : 0; /* a process with no thread left is past signals */
    else if (sig == SIGKILL)
        proc_kill_threads(p, nullptr, SIGKILL);
    else if (tid) {
        if (t->traced || !ignored(p, sig) || ((t->sigmask | t->sigwaits) & bit)) {
            if (!t->sent) t->sent = kzalloc(64 * sizeof *t->sent);
            if (sig >= 32 && (t->sigpending & bit)) r = queue(p, tid, sig, info) ? 0 : -EAGAIN;
            else if (t->sent) t->sent[sig - 1] = info ? *info : (SigInfo){.code = 0x80 /* the kernel */};
            t->sigpending |= bit, recalc(p, t);
        } /* what is blocked may be wanted by the time it is not */
    } else {
        /* someone to take it now: the first thread, if it can, as on Linux (abort counts on it: kill has returned only after the handler); it is the last here */
        Thread *all = t;
        bool wanted = false;
        for (t = nullptr; all; seen |= all->traced, all = all->pnext)
            if (!(all->sigmask & bit)) t = all, wanted |= all->sigwaits & bit;
        if (!t || wanted || seen || !ignored(p, sig)) {
            if (sig >= 32 && (p->sigpending & bit)) r = queue(p, 0, sig, info) ? 0 : -EAGAIN;
            else p->sigpending |= bit, p->info[sig - 1] = info ? *info : (SigInfo){0};
            if (t) recalc(p, t);
        }
    }
    spin_unlock(&p->sig, f);
    if (atomic_load(&watched)) poll_notify();
    return r;
}
static void forget(Proc *p, uint64_t set) /* p->sig held */
{
    p->sigpending &= ~set;
    for (Thread *t = p->threads; t; t = t->pnext) t->sigpending &= ~set;
    sig_retarget(p);
}
bool sig_unasked(Proc *p, int sig) { return p->act[sig - 1].handler == SIG_DFL; }
bool sig_stops(int sig) { return sig && (STOPS & BIT(sig)); }
int sig_halt(Proc *p, int sig, bool orphans)
{
    bool open = sig == SIGSTOP;
    forget(p, BIT(SIGCONT));
    for (Thread *t = p->threads; t; t = t->pnext) open |= !(t->sigmask & BIT(sig));
    if (!open || p->act[sig - 1].handler != SIG_DFL) return -1;
    if (p->exiting || p->stopped || (orphans && sig != SIGSTOP)) return 0;
    p->stopped = true, p->stopsig = sig, p->halts += p->halts + 1 ? 1 : 2; /* (never 0) */
    for (Thread *t = p->threads; t; t = t->pnext) thread_attention(t, ATT_STOP);
    return 1;
}
bool sig_go(Proc *p)
{
    bool was = p->stopped;
    forget(p, STOPS);
    p->stopped = false;
    wq_wake(&p->stop_wait, ALL);
    return was;
}
void sig_news(Proc *parent, Proc *child, int num, int code, int status)
{
    uint64_t f = spin_lock(&parent->sig);
    SigAct a = parent->act[SIGCHLD - 1];
    spin_unlock(&parent->sig, f);
    if (a.handler != SIG_IGN && !(code > 3 && (a.flags & SA_NOCLDSTOP))) sig_send(parent, 0, SIGCHLD, &(SigInfo){.code = code, .pid = num, .uid = (int32_t)uid_said_to(parent, child->cred.uid), .val = (uint64_t)status});
}
bool sig_child(Proc *parent, Proc *child)
{
    uint64_t f = spin_lock(&parent->sig);
    SigAct a = parent->act[SIGCHLD - 1];
    spin_unlock(&parent->sig, f);
    bool killed = child->status & 0x7f;
    const int sig = child->parting;
    if (sig && !(sig == SIGCHLD && a.handler == SIG_IGN))
        sig_send(parent, 0, sig, &(SigInfo){.code = killed ? child->status & 0x80 ? 3 : 2 : 1, .pid = num_in(child->pids, child->nr, parent->pids), .uid = (int32_t)uid_said_to(parent, child->cred.uid), .val = (uint64_t)(killed ? child->status & 0x7f : child->status >> 8)});
    return sig == SIGCHLD && (a.handler == SIG_IGN || (a.flags & SA_NOCLDWAIT));
}
bool sig_fault(int sig, int code, uint64_t addr) { return sig_fault_with(sig, (SigInfo){.code = code, .val = addr}); }
bool sig_fault_with(int sig, SigInfo with)
{
    Thread *t = this_thread();
    Proc *p = t->proc;
    uint64_t f = spin_lock(&p->sig);
    bool caught = p->act[sig - 1].handler > SIG_IGN && !(t->sigmask & BIT(sig)); /* blocked or not caught: the fault is the end */
    if (t->traced && !caught) p->act[sig - 1] = (SigAct){0}, t->sigmask &= ~BIT(sig), caught = true; /* but who traces it is asked */
    if (caught) {
        t->sigpending |= BIT(sig), t->fault = with;
        atomic_fetch_or(&t->attention, ATT_SIG); /* seen on the way out of this very exception */
    }
    spin_unlock(&p->sig, f);
    return caught;
}
void sig_exec(Proc *p, Thread *t)
{
    uint64_t f = spin_lock(&p->sig);
    for (int i = 0; i < 64; i++)
        if (p->act[i].handler > SIG_IGN) p->act[i] = (SigAct){0};
    t->alt_sp = t->alt_size = 0, t->alt_flags = 0;
    spin_unlock(&p->sig, f);
}

/* ---- a handler's call and its return ---- */

#ifdef __aarch64__
#include "arm64/sigframe.h"
#else
typedef struct {
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15, rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip, rflags;
    uint16_t cs, gs, fs, ss;
    uint64_t err, trapno, oldmask, cr2, fpstate, reserved[8];
} SigContext;
typedef struct { /* Linux's rt_sigframe: where the handler returns to, a ucontext, a siginfo */
    uint64_t restorer;
    uint64_t flags, link, ss_sp;
    int32_t ss_flags, pad;
    uint64_t ss_size;
    SigContext mc;
    uint64_t mask;
    int32_t info[32];
} SigFrame;
static_assert(sizeof(SigContext) == 256 && sizeof(SigFrame) == 440 && offsetof(SigFrame, mc) == 48 && offsetof(SigFrame, info) == 312);

static bool on_altstack(Thread *t, uint64_t sp) { return t->alt_size && sp - t->alt_sp - 1 < t->alt_size; }
/* A saved register image that came back from a program made safe to load: a bit it must not have would fault here. */
void fp_sanitize(uint8_t *x)
{
    uint32_t mxcsr;
    uint64_t have;
    memcpy(&mxcsr, x + 24, 4), memcpy(&have, x + 512, 8);
    mxcsr &= mxcsr_mask, have &= xsave_features;
    memcpy(x + 24, &mxcsr, 4), memcpy(x + 512, &have, 8);
    memset(x + 520, 0, 56);
}
static void fp_reset(Thread *t) /* as a new program finds them */
{
    uint64_t f = irq_save();
    memset(t->xsave, 0, xsave_size), fp_fresh(t->xsave);
    xrstor(t->xsave), this_cpu()->fpu = t;
    irq_restore(f);
}
#endif
void sig_info_out(int32_t v[32], int sig, const SigInfo *info)
{
    memset(v, 0, 128);
    v[0] = sig, v[1] = info->err, v[2] = info->code;
    if (sig == SIGCHLD && info->code > 0)
        v[4] = info->pid, v[5] = info->uid, v[6] = (int32_t)info->val;
    else if ((FAULTS & BIT(sig)) && info->code > 0) {
        memcpy(&v[4], &info->val, 8);
        if (sig == 31) v[6] = info->pid, v[7] = info->uid;
    } else
        v[4] = info->pid, v[5] = info->uid, memcpy(&v[6], &info->val, 8);
}
void sig_info_in(const int32_t v[32], int sig, SigInfo *info)
{
    *info = (SigInfo){.err = v[1], .code = v[2], .pid = v[4], .uid = v[5]};
    if (sig == SIGCHLD && info->code > 0) info->val = (uint64_t)v[6];
    else if ((FAULTS & BIT(sig)) && info->code > 0) memcpy(&info->val, &v[4], 8), info->pid = v[6], info->uid = v[7];
    else memcpy(&info->val, &v[6], 8);
}
void sig_mask_set(Thread *t, uint64_t mask)
{
    uint64_t f = spin_lock(&t->proc->sig);
    if (t->restore_mask) t->sigsaved = mask & ~UNBLOCKABLE; /* it is to have that one once it goes on */
    else set_mask(t->proc, t, mask);
    spin_unlock(&t->proc->sig, f);
}
#ifdef __aarch64__
/* The thread's registers onto its stack, and the thread into the handler. False: there was no stack to put them on. */
static bool frame_push(Thread *t, Frame *f, int sig, const SigInfo *info, const SigAct *act)
{
    Proc *p = t->proc;
    const bool fault = (FAULTS & BIT(sig)) && info->code > 0;
    uint64_t sp = f->rsp, fl;
    if ((act->flags & SA_ONSTACK) && t->alt_size && !on_altstack(t, sp)) sp = t->alt_sp + t->alt_size;
    const uint64_t at = DOWN(sp - sizeof(SigFrame), 16);
    SigFrame *s = kzalloc(sizeof *s); /* (too much for our stack) */
    if (!s) return false;
    fl = spin_lock(&p->sig);
    const uint64_t mask = t->restore_mask ? t->sigsaved : t->sigmask;
    spin_unlock(&p->sig, fl);
    if (!f->x0_set) f->x[0] = f->rax, f->x0_set = true; /* what the call has said is the program's now */
    sig_info_out(s->info, sig, info);
    s->ss_sp = t->alt_sp, s->ss_flags = !t->alt_size ? 2 : on_altstack(t, f->rsp) ? 1 : 0, s->ss_size = t->alt_size, s->mask = mask;
    s->mc.fault = fault ? info->val : 0, memcpy(s->mc.x, f->x, sizeof s->mc.x), s->mc.sp = f->rsp, s->mc.pc = f->rip, s->mc.pstate = f->pstate;
    fl = irq_save();
    xsave(t->xsave);
    s->mc.fp.magic = 0x46508001, s->mc.fp.size = 528, memcpy(s->mc.fp.v, t->xsave, 512), memcpy(&s->mc.fp.fpsr, (char *)t->xsave + 512, 8);
    irq_restore(fl);
    s->record[0] = f->x[29], s->record[1] = f->x[30];
    const bool ok = act->handler < USER_END && !copy_out(at, s, sizeof *s);
    kfree(s);
    if (!ok) return false;
    fl = spin_lock(&p->sig);
    t->restore_mask = false;
    set_mask(p, t, mask | act->mask | (act->flags & SA_NODEFER ? 0 : BIT(sig)));
    spin_unlock(&p->sig, fl);
    f->x[0] = (uint64_t)sig, f->x[1] = at + offsetof(SigFrame, info), f->x[2] = at + offsetof(SigFrame, flags);
    f->x[29] = at + offsetof(SigFrame, record), f->x[30] = act->flags & SA_RESTORER ? act->restorer : VDSO + (uint64_t)(vdso_sigreturn - vdso_image);
    f->rsp = at, f->rip = act->handler, f->pstate = 0;
    fp_reset(t);
    return true;
}
static long sig_return(Thread *t, Frame *f)
{
    Proc *p = t->proc;
    SigFrame *s = kmalloc(sizeof *s);
    if (!s || (f->rsp & 15) || copy_in(s, f->rsp, sizeof *s) || s->mc.pc >= USER_END) {
        kfree(s);
        kprintf("proc %d (%s): no signal frame to return through at %lx: killed, signal %d\n", p->pid, p->name, f->rsp, SIGSEGV);
        proc_exit(SIGSEGV);
    }
    uint64_t fl;
    if (s->mc.fp.magic == 0x46508001) {
        fl = irq_save();
        memcpy(t->xsave, s->mc.fp.v, 512), memcpy((char *)t->xsave + 512, &s->mc.fp.fpsr, 8);
        xrstor(t->xsave), this_cpu()->fpu = t;
        irq_restore(fl);
    }
    memcpy(f->x, s->mc.x, sizeof f->x);
    f->rsp = s->mc.sp, f->rip = s->mc.pc, f->pstate = s->mc.pstate & 0xf0000000, f->x0_set = true;
    fl = spin_lock(&p->sig);
    t->restore_mask = false;
    set_mask(p, t, s->mask);
    spin_unlock(&p->sig, fl);
    kfree(s);
    return 0;
}
#else
/* The thread's registers onto its stack, and the thread into the handler. False: there was no stack to put them on. */
static bool frame_push(Thread *t, Frame *f, int sig, const SigInfo *info, const SigAct *act)
{
    Proc *p = t->proc;
    bool fault = (FAULTS & BIT(sig)) && info->code > 0;
    if (t->stepping) f->rflags &= ~0x100ull, t->stepping = false; /* (it is not the program's) */
    uint64_t sp = f->rsp - 128; /* past what the program may keep below its stack pointer */
    if ((act->flags & SA_ONSTACK) && t->alt_size && !on_altstack(t, f->rsp)) sp = t->alt_sp + t->alt_size;
    uint64_t fp = DOWN(sp - (xsave_size + 4), 64), at = DOWN(fp - sizeof(SigFrame), 16) - 8; /* as after a call instruction */
    uint32_t sw[12] = {0x46505853, xsave_size + 4, (uint32_t)xsave_features, (uint32_t)(xsave_features >> 32), xsave_size}, end = 0x46505845;
    uint64_t fl = spin_lock(&p->sig), mask = t->restore_mask ? t->sigsaved : t->sigmask;
    spin_unlock(&p->sig, fl);
    SigFrame fr = {
        .restorer = act->flags & SA_RESTORER ? act->restorer : 0,
        .flags = 3, /* the register image is there in full, and ss is in the context */
        .ss_sp = t->alt_sp, .ss_flags = !t->alt_size ? 2 : on_altstack(t, f->rsp) ? 1 : 0, .ss_size = t->alt_size,
        .mc = {f->r8, f->r9, f->r10, f->r11, f->r12, f->r13, f->r14, f->r15, f->rdi, f->rsi, f->rbp, f->rbx, f->rdx, f->rax, f->rcx, f->rsp, f->rip,
               f->rflags, (uint16_t)f->cs, 0, 0, (uint16_t)f->ss, fault ? f->err : 0, fault ? f->vec : 0, mask, fault ? info->val : 0, fp, {0}},
        .mask = mask,
    };
    sig_info_out(fr.info, sig, info);
    fl = irq_save();
    xsave(t->xsave); /* the vector and floating-point registers as the program left them; nothing in the kernel changes them */
    irq_restore(fl);
    if (act->handler >= USER_END || copy_out(fp, t->xsave, xsave_size) || copy_out(fp + 464, sw, sizeof sw) || copy_out(fp + xsave_size, &end, 4) ||
        copy_out(at, &fr, sizeof fr))
        return false;
    fl = spin_lock(&p->sig);
    t->restore_mask = false;
    set_mask(p, t, mask | act->mask | (act->flags & SA_NODEFER ? 0 : BIT(sig)));
    spin_unlock(&p->sig, fl);
    f->rdi = (uint64_t)sig, f->rsi = at + offsetof(SigFrame, info), f->rdx = at + offsetof(SigFrame, flags), f->rax = 0;
    f->rsp = at, f->rip = act->handler, f->cs = 0x23, f->ss = 0x1b;
    f->rflags &= ~0x40500ull; /* direction, trap, alignment check */
    fp_reset(t);
    return true;
}
static long sig_return(Thread *t, Frame *f)
{
    Proc *p = t->proc;
    SigFrame fr;
    bool ok = !copy_in(&fr, f->rsp - 8, sizeof fr) && fr.mc.rip < USER_END; /* the handler's `ret` took the first word */
    if (ok && fr.mc.fpstate) {
        uint64_t fl = irq_save(); /* no switch away between the copy and the load: a switch would save over the copy */
        if ((ok = !copy_in(t->xsave, fr.mc.fpstate, xsave_size))) fp_sanitize(t->xsave);
        if (ok) xrstor(t->xsave), this_cpu()->fpu = t;
        irq_restore(fl);
        if (!ok) fp_reset(t);
    }
    if (!ok) {
        kprintf("proc %d (%s): no signal frame to return through at %lx: killed, signal %d\n", p->pid, p->name, f->rsp, SIGSEGV);
        proc_exit(SIGSEGV);
    }
    const SigContext *m = &fr.mc;
    f->r8 = m->r8, f->r9 = m->r9, f->r10 = m->r10, f->r11 = m->r11, f->r12 = m->r12, f->r13 = m->r13, f->r14 = m->r14, f->r15 = m->r15;
    f->rdi = m->rdi, f->rsi = m->rsi, f->rbp = m->rbp, f->rbx = m->rbx, f->rdx = m->rdx, f->rax = m->rax, f->rcx = m->rcx;
    f->rsp = m->rsp, f->rip = m->rip, f->rflags = (m->rflags & FLAGS_USER) | 0x202, f->cs = 0x23, f->ss = 0x1b;
    uint64_t fl = spin_lock(&p->sig);
    t->restore_mask = false;
    set_mask(p, t, fr.mask);
    spin_unlock(&p->sig, fl);
    return 0;
}

#endif

bool cut_short(const Frame *f) { return (long)f->rax == -ERESTART || (long)f->rax == -ENOHAND || (long)f->rax == -EREST; }
void sig_deliver(Frame *f, long nr)
{
    Thread *t = this_thread();
    Proc *p = t->proc;
    for (;;) {
        irq_off(); /* from the last look until the thread is back in its program, where an interrupt brings it here again */
        if (!atomic_load(&t->attention)) break;
        irq_on();
        if (atomic_fetch_and(&t->attention, ~ATT_CPU) & ATT_CPU) cgroup_rest(t);
        if (p->dump && core_wait(nr)) continue;
        uint64_t fl = spin_lock(&p->sig);
        if (p->exiting && p->survivor != t) {
            spin_unlock(&p->sig, fl);
            thread_die(0);
        }
        atomic_fetch_and(&t->attention, ~(ATT_KILL | ATT_STOP));
        if (t->trace && (!t->traced || t->poked || (p->stopped && t->passed != p->halts))) {
            spin_unlock(&p->sig, fl);
            trace_look(&nr);
            continue;
        }
        if (p->stopped && !t->trace) {
            wq_wait(&p->stop_wait, &p->sig, 0, ATT_KILL);
            if (p->stopped) atomic_fetch_or(&t->attention, ATT_STOP); /* look again */
            if (p->exiting) atomic_fetch_or(&t->attention, ATT_KILL);
            spin_unlock(&p->sig, fl);
            continue;
        }
        uint64_t pend = (t->sigpending | p->sigpending) & ~t->sigmask, own = pend & t->sigpending & FAULTS;
        if (!pend) {
            if (t->restore_mask) /* sigsuspend and its like, and no handler ran: back to the mask it had, and look again */
                t->restore_mask = false, set_mask(p, t, t->sigsaved);
            else
                atomic_fetch_and(&t->attention, ~ATT_SIG);
            spin_unlock(&p->sig, fl);
            continue;
        }
        int sig = __builtin_ctzl(own ? own : pend) + 1; /* its own instruction's fault before anything else */
        SigInfo info;
        if (t->sigpending & BIT(sig)) {
            t->sigpending &= ~BIT(sig);
            info = own ? t->fault : own_info(p, t, sig);
            next_of(p, t, sig);
        } else
            p->sigpending &= ~BIT(sig), info = p->info[sig - 1], next_of(p, nullptr, sig);
        if (t->traced) { /* he who traces it is told, and says what is to become of it */
            spin_unlock(&p->sig, fl);
            if (!(sig = trace_signal(&nr, sig, &info))) continue;
            fl = spin_lock(&p->sig);
            if (t->sigmask & BIT(sig)) { /* another one, which has to wait */
                if (!t->sent) t->sent = kzalloc(64 * sizeof *t->sent);
                if (t->sent) t->sent[sig - 1] = info;
                t->sigpending |= BIT(sig);
                spin_unlock(&p->sig, fl);
                continue;
            }
        }
        SigAct act = p->act[sig - 1];
        bool skip = ignored(p, sig), stop = act.handler == SIG_DFL && (STOPS & BIT(sig)); /* (blocked until now) */
        if ((act.flags & SA_RESETHAND) && act.handler > SIG_IGN) p->act[sig - 1].handler = SIG_DFL;
        spin_unlock(&p->sig, fl);
        if (stop) proc_halt(p, sig);
        if (skip) continue;
        if (act.handler == SIG_DFL) proc_exit(core_dump(nr, sig, &info) ? sig | 0x80 : sig);
        t->due = 0;
        if (nr >= 0 && cut_short(f)) { /* the call the signal cut short: again after the handler, or failed */
            if ((act.flags & SA_RESTART) && (long)f->rax == -ERESTART)
                call_again(f, nr);
            else
                f->rax = (uint64_t)-EINTR;
        }
        nr = -1;
        if (!frame_push(t, f, sig, &info, &act)) {
            fl = spin_lock(&p->sig);
            const bool more = sig != SIGSEGV && p->act[SIGSEGV - 1].handler > SIG_IGN && !(t->sigmask & BIT(SIGSEGV)); /* that is a fault, which it may have something to do about */
            if (more) t->sigpending |= BIT(SIGSEGV), t->fault = (SigInfo){.code = 0x80}, recalc(p, t);
            spin_unlock(&p->sig, fl);
            if (more) continue;
            kprintf("proc %d (%s): no stack for the handler of signal %d at %lx: killed, signal %d\n", p->pid, p->name, sig, f->rsp, SIGSEGV);
            proc_exit(SIGSEGV);
        }
        if (t->traced) trace_handler();
    }
    if (nr >= 0 && cut_short(f)) call_again(f, nr); /* nothing ran: the call as if never interrupted */
}

/* ---- alarms and timers ---- */

typedef struct Alarm {
    struct Alarm *next; /* among those that are set */
    struct Alarm *more; /* of the same process */
    Proc *p;
    uint64_t ns, every; /* when (0: it is not set), and how often from then on */
    int id, sig, tid;
    int32_t over; /* times it should have gone off that nobody was told of */
    uint64_t val;
    bool wall;
    uint8_t busy;   /* it counts the time that processors have worked for the process (WORKED), for its program alone (RAN), or for one thread (ALONE), */
    uint64_t until; /* and goes off at that much; `ns` is then when it is looked at next: it cannot be so far before that */
    int whose;      /* ALONE: that thread */
    uint8_t clock;
    bool file;      /* a timerfd: nobody gets a signal, */
    uint64_t fired; /* and it is read how often it has gone off (alarms) */
    uint32_t came;
    bool told, set;     /* a timerfd that wants to know when the clock is set; and it has been */
    struct Alarm *tell; /* the next such */
} Alarm;
enum { WORKED = 1, RAN, ALONE };
static Alarm *tellers;
static Spin alarms;
static Alarm *alarm_list;
static WaitQ alarm_wait;
static uint64_t worked(const Alarm *a, int *n /* how many threads may be adding to it at once */)
{
    uint64_t t[2] = {0}, f = spin_lock(&a->p->sig);
    *n = 1;
    if (a->busy != ALONE) proc_spent(a->p, t), *n = MIN(MAX(a->p->nthreads, 1), ncpu);
    else
        for (Thread *o = a->p->threads; o; o = o->pnext)
            if (o->tid == a->whose) thread_times(o, t);
    spin_unlock(&a->p->sig, f);
    return a->busy == RAN ? t[0] : t[0] + t[1];
}
static void look_at(Alarm *a, uint64_t now) /* alarms held: when to, next */
{
    int n;
    uint64_t did = worked(a, &n);
    a->ns = now + MAX((a->until > did ? a->until - did : 0) / (uint64_t)n, 1000000);
}
static void alarmd(void *)
{
    irq_off();
    spin_acquire(&alarms);
    for (;;) {
        uint64_t now = now_ns(), next = 0;
        for (Alarm **pp = &alarm_list, *a; (a = *pp);) {
            int n;
            uint64_t did;
            if (a->ns <= now && a->busy && (did = worked(a, &n)) < a->until) look_at(a, now);
            else if (a->ns <= now) {
                if (a->busy && a->every) { /* (as if it were a clock's: that went off now) */
                    uint64_t late = (did - a->until) / a->every;
                    a->over = (int32_t)MIN(late, 0x7fffffff);
                    if (a->sig == 24 && a->p->lim[0][1] != ~0ull && did >= a->p->lim[0][1] * 1000000000) sig_send(a->p, 0, SIGKILL, nullptr);
                    if (a->sig) sig_send(a->p, a->tid, a->sig, a->id < 0 ? &(SigInfo){.code = 0x80} : &(SigInfo){.code = -2, .pid = a->id, .uid = a->over, .val = a->val});
                    a->until += (late + 1) * a->every, look_at(a, now);
                    if (!next || a->ns < next) next = a->ns;
                    pp = &a->next;
                    continue;
                }
                uint64_t late = a->every ? (now - a->ns) / a->every : 0;
                a->over = (int32_t)MIN(late, 0x7fffffff);
                if (a->file) a->fired += late + 1, a->came++, poll_notify();
                if (a->sig) sig_send(a->p, a->tid, a->sig, a->id < 0 ? &(SigInfo){.code = 0x80} : &(SigInfo){.code = -2 /* SI_TIMER */, .pid = a->id, .uid = a->over, .val = a->val});
                if (!a->every) {
                    *pp = a->next, a->ns = 0;
                    continue;
                }
                a->ns += (late + 1) * a->every;
            }
            if (!next || a->ns < next) next = a->ns;
            pp = &a->next;
        }
        wq_wait(&alarm_wait, &alarms, next, 0);
    }
}
static uint64_t alarm_left(const Alarm *a, uint64_t *every) /* alarms held */
{
    uint64_t now = now_ns();
    *every = a && a->ns ? a->every : 0;
    if (a && a->ns && a->busy) {
        int n;
        now = worked(a, &n);
        return MAX(a->until, now + 1) - now;
    }
    return a && a->ns ? MAX(a->ns, now + 1) - now : 0;
}
static void alarm_unset(Alarm *a) /* alarms held */
{
    for (Alarm **pp = &alarm_list; *pp; pp = &(*pp)->next)
        if (*pp == a) {
            *pp = a->next;
            break;
        }
    a->ns = 0;
}
/* a goes off at `at`, and every `every` ns after that; at 0: not at all. Returns how long it had left, and how often it was to. */
static uint64_t alarm_set(Alarm *a, uint64_t at, uint64_t every, uint64_t *was_every)
{
    static atomic_bool started;
    if (at && !atomic_exchange(&started, true)) thread_spawn(alarmd, nullptr, "alarm", 0);
    uint64_t f = spin_lock(&alarms), left = alarm_left(a, was_every);
    alarm_unset(a);
    if (at && a->busy) a->until = at, look_at(a, now_ns());
    else a->ns = at;
    if (at) a->every = every, a->next = alarm_list, alarm_list = a;
    wq_wake(&alarm_wait, 1);
    spin_unlock(&alarms, f);
    return left;
}
static Alarm *alarm_of(Proc *p, int which) /* the process's one for SIGALRM (0), SIGVTALRM, SIGPROF or (cpu_limit) SIGXCPU; null: no memory */
{
    if (p->alarm[which]) return p->alarm[which];
    Alarm *a = kzalloc(sizeof *a);
    if (!a) return nullptr;
    a->p = p, a->sig = (int[4]){SIGALRM, 26, 27, 24}[which], a->busy = (uint8_t[4]){0, RAN, WORKED, WORKED}[which], a->id = -1;
    uint64_t f = spin_lock(&alarms);
    if (!p->alarm[which]) p->alarm[which] = a, a = nullptr;
    spin_unlock(&alarms, f);
    kfree(a);
    return p->alarm[which];
}
void alarm_cancel(Proc *p, bool all)
{
    uint64_t f = spin_lock(&alarms);
    Alarm *a = p->timers, *own[4] = {0};
    for (Alarm *t = a; t; t = t->more) alarm_unset(t);
    for (int i = 0; i < 4 && all; i++)
        if ((own[i] = p->alarm[i])) alarm_unset(own[i]), p->alarm[i] = nullptr;
    p->timers = nullptr;
    spin_unlock(&alarms, f);
    for (int i = 0; i < 4; i++) kfree(own[i]);
    for (Alarm *n; a; a = n) n = a->more, kfree(a);
}
static bool is_wall(uint64_t clock) { return clock == 0 || clock == 5 || clock == 8 || clock == 11; }
static long timer_create(Proc *p, uint64_t clock, uint64_t uev, uint64_t uid)
{
    enum { SIGNAL, NONE, THREAD, THREAD_ID = 4 };
    struct {
        uint64_t val;
        int32_t sig, how, tid, pad[11];
    } ev = {.sig = SIGALRM, .how = SIGNAL};
    static_assert(sizeof ev == 64);
    if (!is_wall(clock) && clock != 1 && clock != 2 && clock != 3 && clock != 4 && clock != 6 && clock != 7 && clock != 9) return -EINVAL;
    if (uev && copy_in(&ev, uev, sizeof ev)) return -EFAULT;
    if ((ev.how != NONE && (ev.sig < 1 || ev.sig > 64)) || (ev.how != SIGNAL && ev.how != NONE && ev.how != THREAD && ev.how != THREAD_ID)) return -EINVAL;
    Alarm *a = kzalloc(sizeof *a);
    if (!a) return -EAGAIN;
    a->p = p, a->busy = clock == 2 ? WORKED : clock == 3 ? ALONE : 0, a->whose = this_thread()->tid, a->sig = ev.how == NONE ? 0 : ev.sig, a->tid = ev.how == THREAD_ID ? pid_real(ev.tid) : 0, a->wall = is_wall(clock), a->clock = (uint8_t)clock;
    uint64_t f = spin_lock(&alarms);
    a->id = p->timers ? p->timers->id + 1 : 0, a->val = uev ? ev.val : (uint64_t)a->id;
    a->more = p->timers, p->timers = a;
    int id = a->id;
    spin_unlock(&alarms, f);
    return copy_out(uid, &id, 4); /* (if that fails it is there and never set) */
}
static long put_times(uint64_t to, uint64_t every, uint64_t left)
{
    return copy_out(to, (uint64_t[4]){every / 1000000000, every % 1000000000, left / 1000000000, left % 1000000000}, 32);
}
static long timer_call(Proc *p, uint64_t nr, int id, uint64_t flags, uint64_t unew, uint64_t uold) /* settime, gettime, getoverrun, delete: 223 to 226 */
{
    uint64_t v[4] = {0}, every = 0, left = 0, f;
    if (nr == 223 && (!unew || copy_in(v, unew, sizeof v))) return unew ? -EFAULT : -EINVAL;
    if (v[1] >= 1000000000 || v[3] >= 1000000000 || (v[0] | v[2]) >> 63) return -EINVAL;
    f = spin_lock(&alarms);
    Alarm **pp = &p->timers, *a;
    while ((a = *pp) && a->id != id) pp = &a->more;
    int over = a ? a->over : 0;
    if (a && nr != 223) left = alarm_left(a, &every);
    if (a && nr == 226) alarm_unset(a), *pp = a->more;
    spin_unlock(&alarms, f);
    if (!a) return -EINVAL;
    if (nr == 225) return over;
    if (nr == 226) return kfree(a), 0;
    if (nr == 223) {
        uint64_t ns = MIN(v[2], 1ull << 32) * 1000000000 + v[3], base = a->wall ? wall_base : a->busy ? 0 : (uint64_t)clock_ahead(a->clock);
        int n;
        left = alarm_set(a, !ns ? 0 : flags & 1 ? ((int64_t)(ns - base) > 0 ? ns - base : 1) : (a->busy ? worked(a, &n) : now_ns()) + ns, MIN(v[0], 1ull << 32) * 1000000000 + v[1], &every);
    }
    return uold || nr == 224 ? put_times(uold, every, left) : 0;
}

static void untell(Alarm *a) /* alarms held */
{
    for (Alarm **at = &tellers; *at; at = &(*at)->tell)
        if (*at == a) {
            *at = a->tell;
            break;
        }
    a->told = a->set = false;
}
void clock_was_set(void)
{
    uint64_t fl = spin_lock(&alarms);
    for (Alarm *a = tellers; a; a = a->tell) a->set = true, a->came++;
    spin_unlock(&alarms, fl);
    poll_notify();
}
static long tfd_read(File *f, uint64_t buf, uint64_t len, uint64_t)
{
    Alarm *a = f->priv;
    if (len < 8) return -EINVAL;
    for (;;) {
        uint64_t gen = poll_begin(), fl = spin_lock(&alarms), n = a->fired;
        bool set = a->set;
        a->fired = 0, a->set = false;
        spin_unlock(&alarms, fl);
        if (set) return -ECANCELED;
        if (n) return copy_out(buf, &n, 8) ? -EFAULT : 8;
        if (f->flags & O_NONBLOCK) return -EAGAIN;
        if (poll_sleep(gen, 0) == INTERRUPTED) return -ERESTART;
    }
}
static uint32_t tfd_poll(File *f, uint32_t *stamp)
{
    Alarm *a = f->priv;
    uint64_t fl = spin_lock(&alarms);
    uint32_t m = a->fired || a->set ? POLLIN : 0;
    stamp[0] = a->came, stamp[1] = 0;
    spin_unlock(&alarms, fl);
    return m;
}
static void tfd_close(File *f)
{
    Alarm *a = f->priv;
    uint64_t fl = spin_lock(&alarms);
    alarm_unset(a), untell(a);
    spin_unlock(&alarms, fl);
    kfree(a);
}
static const FileOps tfd_ops = {.name = "[timerfd]", .read = tfd_read, .poll = tfd_poll, .close = tfd_close};
static long tfd_call(Proc *p, uint64_t nr, const uint64_t a[6]) /* timerfd_create, settime, gettime: 283, 286, 287 */
{
    uint64_t v[4], every = 0, left;
    if (nr == 283) {
        if ((!is_wall(a[0]) && a[0] != 1 && a[0] != 7 && a[0] != 9) || (a[1] & ~(uint64_t)(O_NONBLOCK | O_CLOEXEC))) return -EINVAL;
        Alarm *t = kzalloc(sizeof *t);
        if (t) t->file = true, t->wall = is_wall(a[0]), t->clock = (uint8_t)a[0];
        return fd_make(p, &tfd_ops, t, (uint32_t)a[1]);
    }
    if (nr == 286 && ((a[1] & ~3ull) || copy_in(v, a[2], sizeof v))) return a[1] & ~3ull ? -EINVAL : -EFAULT;
    if (nr == 286 && (v[1] >= 1000000000 || v[3] >= 1000000000 || (v[0] | v[2]) >> 63)) return -EINVAL;
    File *f = fd_get(p, a[0]);
    if (!f || f->ops != &tfd_ops) {
        if (f) file_put(f);
        return f ? -EINVAL : -EBADF;
    }
    Alarm *t = f->priv;
    if (nr == 286) {
        uint64_t ns = MIN(v[2], 1ull << 32) * 1000000000 + v[3], base = t->wall ? wall_base : (uint64_t)clock_ahead(t->clock), fl = spin_lock(&alarms);
        t->fired = 0, untell(t);
        if ((a[1] & 3) == 3 && t->wall) t->told = true, t->tell = tellers, tellers = t;
        spin_unlock(&alarms, fl);
        left = alarm_set(t, !ns ? 0 : a[1] & 1 ? ((int64_t)(ns - base) > 0 ? ns - base : 1) : now_ns() + ns, MIN(v[0], 1ull << 32) * 1000000000 + v[1], &every);
    } else {
        uint64_t fl = spin_lock(&alarms);
        left = alarm_left(t, &every);
        spin_unlock(&alarms, fl);
    }
    file_put(f);
    uint64_t to = nr == 286 ? a[3] : a[1];
    return to && put_times(to, every, left) ? -EFAULT : 0;
}

/* ---- system calls ---- */

long sig_mask_swap(Thread *t, uint64_t umask, uint64_t size)
{
    uint64_t m;
    if (!umask) return 0;
    if (size != 8) return -EINVAL;
    if (copy_in(&m, umask, 8)) return -EFAULT;
    uint64_t f = spin_lock(&t->proc->sig);
    t->sigsaved = t->sigmask, t->restore_mask = true;
    set_mask(t->proc, t, m);
    spin_unlock(&t->proc->sig, f);
    return 0;
}
void sig_mask_back(Thread *t, bool interrupted)
{
    if (!t->restore_mask || interrupted) return; /* interrupted: the handler runs under the temporary mask's signal, then sig_deliver puts it back */
    uint64_t f = spin_lock(&t->proc->sig);
    t->restore_mask = false;
    set_mask(t->proc, t, t->sigsaved);
    spin_unlock(&t->proc->sig, f);
}
static long sys_sigaction(Proc *p, uint64_t sig, uint64_t new, uint64_t old, uint64_t size)
{
    SigAct a, was;
    if (!sig || sig > 64 || size != 8) return -EINVAL;
    if (new && (sig == SIGKILL || sig == SIGSTOP)) return -EINVAL;
    if (new && copy_in(&a, new, sizeof a)) return -EFAULT;
    uint64_t f = spin_lock(&p->sig);
    was = p->act[sig - 1];
    if (new) {
        p->act[sig - 1] = a;
        if (ignored(p, (int)sig)) { /* what was waiting to be taken is dropped with it */
            p->sigpending &= ~BIT(sig);
            for (Thread *t = p->threads; t; t = t->pnext) t->sigpending &= ~BIT(sig);
            sig_retarget(p);
        }
    }
    spin_unlock(&p->sig, f);
    return old && copy_out(old, &was, sizeof was) ? -EFAULT : 0;
}
static long sys_sigprocmask(Thread *t, uint64_t how, uint64_t new, uint64_t old, uint64_t size)
{
    uint64_t was = t->sigmask, m;
    if (size != 8) return -EINVAL;
    if (new) {
        if (copy_in(&m, new, 8)) return -EFAULT;
        if (how > 2) return -EINVAL;
        uint64_t f = spin_lock(&t->proc->sig);
        set_mask(t->proc, t, how == 0 ? was | m : how == 1 ? was & ~m : m);
        spin_unlock(&t->proc->sig, f);
    }
    return old && copy_out(old, &was, 8) ? -EFAULT : 0;
}
static int take(Proc *p, Thread *t, uint64_t set, SigInfo *info) /* p->sig held: a pending one of them is not that any more; or 0 */
{
    uint64_t pend = (t->sigpending | p->sigpending) & set;
    int sig = pend ? __builtin_ctzl(pend) + 1 : 0;
    if (sig && (t->sigpending & BIT(sig)))
        t->sigpending &= ~BIT(sig), *info = own_info(p, t, sig), next_of(p, t, sig);
    else if (sig)
        p->sigpending &= ~BIT(sig), *info = p->info[sig - 1], next_of(p, nullptr, sig);
    if (sig) recalc(p, t);
    return sig;
}
/* signalfd: signals, which whoever reads has blocked, as something to read. */
static long sfd_read(File *f, uint64_t buf, uint64_t len, uint64_t)
{
    Thread *t = this_thread();
    Proc *p = t->proc;
    long done = 0;
    if (len < 128) return -EINVAL;
    while ((uint64_t)done + 128 <= len) {
        SigInfo i;
        uint64_t gen = poll_begin(), fl = spin_lock(&p->sig);
        int sig = take(p, t, *(uint64_t *)f->priv, &i);
        spin_unlock(&p->sig, fl);
        if (sig) {
            bool timer = i.code == -2;
            uint32_t out[32] = {(uint32_t)sig, 0, (uint32_t)i.code, timer ? 0 : (uint32_t)i.pid, timer ? 0 : (uint32_t)i.uid, 0, timer ? (uint32_t)i.pid : 0, 0, timer ? (uint32_t)i.uid : 0, 0,
                                sig == SIGCHLD ? (uint32_t)i.val : 0, (uint32_t)i.val, (uint32_t)i.val, (uint32_t)(i.val >> 32)};
            if (copy_out(buf + (uint64_t)done, out, 128)) return done ? done : -EFAULT;
            done += 128;
        } else if (done)
            break;
        else if (f->flags & O_NONBLOCK) return -EAGAIN;
        else if (poll_sleep(gen, 0) == INTERRUPTED) return -ERESTART;
    }
    return done;
}
static uint32_t sfd_poll(File *f, uint32_t *stamp)
{
    Thread *t = this_thread();
    uint64_t fl = spin_lock(&t->proc->sig);
    uint32_t m = (t->sigpending | t->proc->sigpending) & *(uint64_t *)f->priv ? POLLIN : 0;
    spin_unlock(&t->proc->sig, fl);
    stamp[0] = t->proc->sigcame, stamp[1] = 0;
    return m;
}
static void sfd_close(File *f) { kfree(f->priv); }
static const FileOps sfd_ops = {.name = "[signalfd]", .read = sfd_read, .poll = sfd_poll, .close = sfd_close};
static long sys_signalfd(Proc *p, int fd, uint64_t uset, uint64_t size, uint64_t flags)
{
    uint64_t set;
    if (size != 8 || (flags & ~(uint64_t)(O_NONBLOCK | O_CLOEXEC))) return -EINVAL;
    if (copy_in(&set, uset, 8)) return -EFAULT;
    set &= ~UNBLOCKABLE;
    if (fd != -1) { /* others from now on */
        File *f = fd_get(p, (uint64_t)fd);
        bool is = f && f->ops == &sfd_ops;
        if (is) *(uint64_t *)f->priv = set, poll_notify();
        if (f) file_put(f);
        return is ? fd : f ? -EINVAL : -EBADF;
    }
    uint64_t *v = kmalloc(8);
    if (v) *v = set;
    atomic_store(&watched, true);
    return fd_make(p, &sfd_ops, v, (uint32_t)flags);
}
long sig_queue(Proc *from, long pid, int tid, int sig, uint64_t uinfo, bool whole /* its first word has to be the signal, too */)
{
    int32_t v[8];
    if (copy_in(v, uinfo, sizeof v)) return -EFAULT;
    if (sig < 0 || sig > 64) return -EINVAL;
    if ((v[2] >= 0 || v[2] == -6) && pid != from->pid) return -EPERM; /* it would pass for the kernel's, or kill's */
    SigInfo i = {.code = v[2], .pid = v[4], .uid = v[5]};
    memcpy(&i.val, &v[6], 8);
    if (whole && v[0] != sig) return -EINVAL;
    if (pid <= 0) return -ESRCH; /* (one process: nobody else is meant by that) */
    return proc_kill_with(from, pid, tid, sig, &i);
}
/* sigtimedwait: one of `set`, which the caller has blocked, taken without any handler. */
static long sys_sigtimedwait(Thread *t, uint64_t uset, uint64_t uinfo, uint64_t uts, uint64_t size)
{
    Proc *p = t->proc;
    uint64_t set, ts[2], deadline = 0;
    int why = WOKEN;
    if (size != 8) return -EINVAL;
    if (copy_in(&set, uset, 8) || (uts && copy_in(ts, uts, 16))) return -EFAULT;
    if (uts) deadline = now_ns() + ts[0] * 1000000000 + ts[1];
    set &= ~UNBLOCKABLE;
    for (bool waited = false;; waited = true) {
        uint64_t f = spin_lock(&p->sig), mask = t->sigmask;
        SigInfo info;
        int sig = take(p, t, set, &info);
        bool wait = !sig && !waited && !(uts && deadline <= now_ns());
        if (wait) t->sigwaits = set, set_mask(p, t, mask & ~set); /* unblocked while we sleep, so that their arrival ends the sleep */
        spin_unlock(&p->sig, f);
        if (sig) {
            int32_t out[32] = {sig, 0, info.code, 0, info.pid, info.uid, (int32_t)info.val, (int32_t)(info.val >> 32)};
            return uinfo && copy_out(uinfo, out, sizeof out) ? -EFAULT : sig;
        }
        if (!wait) return why == INTERRUPTED ? -EINTR : -EAGAIN; /* a signal outside the set, which a handler is owed; or the time */
        why = thread_sleep_until(deadline, ATT_SIG | ATT_KILL);
        f = spin_lock(&p->sig);
        t->sigwaits = 0, set_mask(p, t, mask);
        spin_unlock(&p->sig, f);
    }
}
static long sys_sigaltstack(Thread *t, uint64_t new, uint64_t old, uint64_t sp)
{
    struct {
        uint64_t sp;
        int32_t flags, pad;
        uint64_t size;
    } s = {t->alt_sp, !t->alt_size ? 2 : on_altstack(t, sp) ? 1 : 0, 0, t->alt_size}, n;
    if (new) {
        if (copy_in(&n, new, sizeof n)) return -EFAULT;
        if (on_altstack(t, sp)) return -EPERM;
        if (n.flags & 0x7ffffffc || (n.flags & 3) == 3) return -EINVAL; /* (AUTODISARM is a flag by itself) */
        if (!(n.flags & 2) && n.size < 2048) return -ENOMEM;
        t->alt_sp = n.sp, t->alt_size = n.flags & 2 ? 0 : n.size, t->alt_flags = (uint32_t)n.flags;
    }
    return old && copy_out(old, &s, sizeof s) ? -EFAULT : 0;
}
void cpu_limit(Proc *p) /* RLIMIT_CPU: once it has worked so many seconds, SIGXCPU every second, and at the hard one it ends */
{
    const uint64_t soft = p->lim[0][0];
    uint64_t every;
    if (soft == ~0ull && !p->alarm[3]) return;
    Alarm *a = alarm_of(p, 3);
    if (a) alarm_set(a, soft == ~0ull ? 0 : MAX(MIN(soft, 1ull << 32) * 1000000000, 1), 1000000000, &every);
}
static long sys_itimer(Proc *p, uint64_t which, uint64_t new, uint64_t old)
{
    uint64_t v[4] = {0}, left, every; /* interval then value, each seconds and microseconds */
    if (which > 2) return -EINVAL;
    if (new && copy_in(v, new, sizeof v)) return -EFAULT;
    if (v[1] >= 1000000 || v[3] >= 1000000 || (v[0] | v[2]) >> 63) return -EINVAL;
    if (new) {
        Alarm *a = alarm_of(p, (int)which);
        uint64_t ns = MIN(v[2], 1ull << 32) * 1000000000 + v[3] * 1000;
        if (!a) return -ENOMEM;
        int n;
        left = alarm_set(a, !ns ? 0 : ns + (which ? worked(a, &n) : now_ns()), MIN(v[0], 1ull << 32) * 1000000000 + v[1] * 1000, &every);
    } else {
        uint64_t f = spin_lock(&alarms);
        left = alarm_left(p->alarm[which], &every);
        spin_unlock(&alarms, f);
    }
    uint64_t o[4] = {every / 1000000000, every % 1000000000 / 1000, left / 1000000000, left % 1000000000 / 1000};
    return old && copy_out(old, o, sizeof o) ? -EFAULT : 0;
}

long sig_syscall(Thread *t, Frame *f, uint64_t nr, const uint64_t a[6])
{
    Proc *p = t->proc;
    uint64_t v, fl;
    long r;
    switch (nr) {
    case 13: return sys_sigaction(p, a[0], a[1], a[2], a[3]);
    case 14: return sys_sigprocmask(t, a[0], a[1], a[2], a[3]);
    case 15: return sig_return(t, f);
    case 34: /* pause */
        thread_sleep_until(0, ATT_SIG | ATT_KILL);
        return -EINTR;
    case 36: return sys_itimer(p, a[0], 0, a[1]);
    case 37: /* alarm */
        if (!alarm_of(p, 0)) return 0;
        return (long)((alarm_set(p->alarm[0], a[0] ? now_ns() + (a[0] & 0xffffffff) * 1000000000 : 0, 0, &v) + 999999999) / 1000000000);
    case 222: return timer_create(p, a[0], a[1], a[2]);
    case 223: return timer_call(p, nr, (int)a[0], a[1], a[2], a[3]);
    case 224: return timer_call(p, nr, (int)a[0], 0, 0, a[1]);
    case 225: case 226: return timer_call(p, nr, (int)a[0], 0, 0, 0);
    case 38: return sys_itimer(p, a[0], a[1], a[2]);
    case 62: return proc_kill(p, (int)a[0], 0, (int)a[1]);
    case 127: /* rt_sigpending */
        fl = spin_lock(&p->sig), v = (t->sigpending | p->sigpending) & t->sigmask, spin_unlock(&p->sig, fl);
        return a[1] != 8 ? -EINVAL : copy_out(a[0], &v, 8);
    case 282: return sys_signalfd(p, (int)a[0], a[1], a[2], 0);
    case 289: return sys_signalfd(p, (int)a[0], a[1], a[2], a[3]);
    case 283: case 286: case 287: return tfd_call(p, nr, a);
    case 128: return sys_sigtimedwait(t, a[0], a[1], a[2], a[3]);
    case 130: /* rt_sigsuspend */
        if (!a[0]) return -EFAULT;
        if ((r = sig_mask_swap(t, a[0], a[1]))) return r;
        thread_sleep_until(0, ATT_SIG | ATT_KILL);
        return -EINTR;
    case 131: return sys_sigaltstack(t, a[0], a[1], f->rsp);
    case 129: return sig_queue(p, (int)a[0], 0, (int)a[1], a[2], false);                                                                                      /* rt_sigqueueinfo */
    case 297: return (int)a[0] <= 0 || (int)a[1] <= 0 ? -EINVAL : sig_queue(p, (int)a[0], (int)a[1], (int)a[2], a[3], false); /* rt_tgsigqueueinfo */
    case 200: return (int)a[0] <= 0 ? -EINVAL : proc_kill(p, proc_with_tid((int)a[0]), (int)a[0], (int)a[1]);  /* tkill */
    case 234: return (int)a[0] <= 0 || (int)a[1] <= 0 ? -EINVAL : proc_kill(p, (int)a[0], (int)a[1], (int)a[2]); /* tgkill */
    }
    return -ENOSYS;
}
