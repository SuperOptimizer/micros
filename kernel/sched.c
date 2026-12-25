/* Threads. Each processor has a run queue. A thread stays on its processor as long as that has time for it: only one that
   has nothing to do takes a thread that waits its turn on another, and only a process's (a kernel thread stays where it
   was put). Round-robin by time slice, and no timer tick at all while a processor has at most one thread that wants to
   run. A process's thread is a kernel thread that also has a user half (proc.c). */
#include "k.h"

#define STACK_SIZE (64 * KiB)
#define SLICE_NS   10000000ull
#define SLICE_MAX  40000000ull

enum { RUNNABLE, BLOCKED, DEAD };
bool sched_up;
/* Dead threads' stacks, kept mapped for the next thread: making one is page-table work and unmaking one is a TLB
   flush on every processor. A free stack's first word links to the next. */
static Spin stacks_lock;
static void *stacks;
static void *stack_get(void)
{
    uint64_t f = spin_lock(&stacks_lock);
    void *s = stacks;
    if (s) stacks = *(void **)s;
    spin_unlock(&stacks_lock, f);
    if (!s && (s = vm_alloc_stack(STACK_SIZE))) memset(s, 0, STACK_SIZE); /* (an emulator that has seen code in a page watches every store there until
                                                                             all of it has been overwritten: a stack there made a thread 20 times slower) */
    return s;
}
static void stack_put(void *s)
{
    uint64_t f = spin_lock(&stacks_lock);
    *(void **)s = stacks, stacks = s;
    spin_unlock(&stacks_lock, f);
}
void ctx_switch(uint64_t *save_sp, uint64_t sp);
void thread_entry(void);

static bool allowed(const Thread *t, const Cpu *c) { return !t->bound || (t->may[c->id / 64] >> c->id % 64 & 1); }

/* t's processor, locked, with interrupts off already. It may have moved between our look and the lock: whoever moves a
   thread holds both processors' locks, so once we have the right one it stays. */
static Cpu *home(Thread *t)
{
    for (Cpu *c;;) {
        spin_acquire(&(c = atomic_load(&t->cpu))->lock);
        if (atomic_load(&t->cpu) == c) return c;
        spin_release(&c->lock);
    }
}
/* A turn. Each step of niceness is a quarter more or less of it, about what it means on Linux: threads that want all of a
   processor share it in the same proportions. */
static uint64_t slice(const Thread *t)
{
    uint64_t ns = SLICE_NS;
    for (int i = t->nice; i > 0; i--) ns = ns * 4 / 5;
    for (int i = t->nice; i < 0 && ns < SLICE_MAX; i++) ns = ns * 5 / 4;
    ns = MIN(ns, SLICE_MAX);
    return t->share ? MAX(ns * t->share / 1024, 200000ull) : ns;
}

/* A processor that has nothing to do has to know whether there is something for it before it looks for that. */
static void offer(Cpu *c, const Thread *t, bool on)
{
    if (!t->proc) return;
    if (!t->bound) {
        on ? atomic_fetch_add_explicit(&c->spare, 1, memory_order_relaxed) : atomic_fetch_sub_explicit(&c->spare, 1, memory_order_relaxed);
        return;
    }
    for (int i = 0; i < ncpu; i++)
        if (cpus[i] != c && allowed(t, cpus[i])) on ? atomic_fetch_add_explicit(&cpus[i]->bound, 1, memory_order_relaxed) : atomic_fetch_sub_explicit(&cpus[i]->bound, 1, memory_order_relaxed);
}
static void rq_push(Cpu *c, Thread *t)
{
    offer(c, t, true);
    t->next = nullptr;
    if (t->prio && c->rq_head) { /* before all that have less, behind its equals */
        Thread **p = &c->rq_head;
        while (*p && (*p)->prio >= t->prio) p = &(*p)->next;
        if ((t->next = *p)) {
            *p = t;
            return;
        }
    }
    if (c->rq_tail)
        c->rq_tail->next = t;
    else
        c->rq_head = t;
    c->rq_tail = t;
}
static Thread *rq_pop(Cpu *c, const Cpu *to, const Thread *one) /* the first that is for `to`; `one`: that one, if it is there */
{
    Thread **p = &c->rq_head, *t, *before = nullptr;
    while ((t = *p) && (one ? t != one : to != c && (!t->proc || !allowed(t, to)))) before = t, p = &t->next;
    if (!t) return nullptr;
    *p = t->next;
    if (c->rq_tail == t) c->rq_tail = before;
    offer(c, t, false);
    return t;
}
/* c has more to run than it can: another that has nothing to do is told, and will come and take one (steal). An idle
   processor says so first and looks at the queues after that (idle_loop), and we queue first and look for the idle after
   that: one of the two sees the other. */
static void poke(Cpu *c, const Thread *t /* that one may have; null: any */)
{
    atomic_thread_fence(memory_order_seq_cst);
    for (int i = 1; i < ncpu; i++) {
        Cpu *d = cpus[(c->id + (unsigned)i) % (unsigned)ncpu];
        if (*(Thread *volatile *)&d->cur != d->idle || (t && !allowed(t, d)) || !atomic_load(&d->online) || atomic_exchange(&d->poked, true)) continue;
        lapic_ipi(d->apic_id, VEC_RESCHED);
        return;
    }
}
static bool spare(Cpu *c) /* does another processor have a thread to give away? */
{
    atomic_thread_fence(memory_order_seq_cst);
    if (atomic_load_explicit(&c->bound, memory_order_relaxed)) return true;
    for (int i = 0; i < ncpu; i++)
        if (cpus[i] != c && atomic_load_explicit(&cpus[i]->spare, memory_order_relaxed)) return true;
    return false;
}
/* c (its lock held) has nothing to run: a thread off another's queue, or null. The other's lock is only tried, as it may be
   trying for ours; if that was all that stopped us, the idle loop is back here at once. */
static Thread *steal(Cpu *c)
{
    const bool bound = atomic_load_explicit(&c->bound, memory_order_relaxed);
    for (int i = 1; i < ncpu; i++) {
        Cpu *v = cpus[(c->id + (unsigned)i) % (unsigned)ncpu];
        if ((!bound && !atomic_load_explicit(&v->spare, memory_order_relaxed)) || !spin_try(&v->lock)) continue;
        Thread *t = rq_pop(v, c, nullptr);
        if (t) {
            if (v->fpu == t) v->fpu = nullptr; /* its registers there are old once it has run here */
            atomic_store(&t->cpu, c);
            c->taken++;
        }
        spin_release(&v->lock);
        if (!t) continue;
        if (atomic_load_explicit(&v->spare, memory_order_relaxed)) poke(c, nullptr); /* and there is more */
        return t;
    }
    return nullptr;
}
static void timer_set(Cpu *c, uint64_t ns)
{
    c->timer_ns = ns;
    lapic_timer_arm(ns);
}
/* t becomes runnable on its processor, c (c->lock held). If c is busy with another thread, that one's slice starts now. */
static void enqueue(Cpu *c, Thread *t)
{
    t->state = RUNNABLE;
    rq_push(c, t);
    if (c->cur != c->idle && t->proc) poke(c, t);
    if (c != this_cpu())
        lapic_ipi(c->apic_id, VEC_RESCHED);
    else if (t->prio > c->cur->prio && c->cur != c->idle)
        c->need_resched = true, timer_set(c, now_ns()); /* at once, wherever we are */
    else if (c->cur == c->idle)
        c->need_resched = true; /* we are in an interrupt that woke it: the way out will switch */
    else if (!c->timer_ns || c->timer_ns > now_ns() + slice(c->cur))
        timer_set(c, now_ns() + slice(c->cur));
}

static void sleepers_add(Cpu *c, Thread *t, uint64_t wake_ns);
static void sleepers_del(Cpu *c, Thread *t);
static Cpu *some_cpu(const Thread *t) /* one that it may run on: that has nothing to do, if there is such; else each in turn */
{
    static atomic_uint rr;
    Cpu *r = nullptr;
    unsigned from = atomic_fetch_add(&rr, 1);
    for (int i = 0; i < ncpu; i++) {
        Cpu *d = cpus[(from + (unsigned)i) % (unsigned)ncpu];
        if (!atomic_load(&d->online) || !allowed(t, d)) continue;
        if (*(Thread *volatile *)&d->cur == d->idle && !*(Thread *volatile *)&d->rq_head) return d;
        if (!r) r = d;
    }
    return r;
}
/* t, which may not be on c any more, goes to another processor, unless that has changed. left: c has just switched away from it, and nobody else touches it.
   Whoever holds two processors' locks took that with the lower number first, or only tried for the second. */
static void move(Cpu *c, Thread *t, bool left)
{
    for (bool again = true; again;) {
        Cpu *d = some_cpu(t);
        if (!d) d = c; /* (it is being changed) */
        Cpu *a = c->id < d->id ? c : d, *b = a == c ? d : c;
        spin_acquire(&a->lock);
        if (b != a) spin_acquire(&b->lock);
        again = false;
        if (atomic_load(&t->cpu) != c || (!left && t->on_cpu)) {} /* it has gone, or will when it stops */
        else if (allowed(t, c)) {
            if (left) t->on_cpu = false;
            if (left && t->state == RUNNABLE) enqueue(c, t);
        } else if (d == c || !allowed(t, d))
            again = true;
        else {
            const bool queued = !left && t->state == RUNNABLE && rq_pop(c, c, t), timed = t->timed;
            const uint64_t until = t->wake_ns;
            if (c->fpu == t) c->fpu = nullptr;
            if (timed) sleepers_del(c, t);
            atomic_store(&t->cpu, d);
            t->on_cpu = false;
            if (queued || t->state == RUNNABLE) enqueue(d, t);
            else if (timed) {
                sleepers_add(d, t, until);
                if (d != this_cpu()) lapic_ipi(d->apic_id, VEC_RESCHED); /* (it sets its timer) */
                else d->need_resched = true;
            }
        }
        spin_release(&a->lock);
        if (b != a) spin_release(&b->lock);
    }
}
/* What the thread that has just been switched to owes the one before it: the lock sched() took, and its burial. */
static void switched(void)
{
    Cpu *c = this_cpu();
    Thread *p = c->prev;
    c->prev = nullptr;
    bool dead = p->state == DEAD, away = !dead && p != c->idle && !allowed(p, c);
    if (!away) p->on_cpu = false;
    spin_release(&c->lock);
    if (away) move(c, p, true);
    if (atomic_load_explicit(&kmsg_news, memory_order_relaxed) && atomic_exchange(&kmsg_news, false)) poll_notify();
    if (dead) {
        stack_put(p->stack);
        uint64_t f = spin_lock(&p->join_lock);
        p->done = true;
        wq_wake(&p->joiners, 1);
        spin_unlock(&p->join_lock, f); /* the joiner frees p: not ours to touch after this */
    }
}

/* What the processor holds for a process's thread and no kernel thread cares about: its address space, its vector and
   floating-point registers, its fs and gs bases. A kernel thread runs on whatever was left there, so going from a
   process to a kernel thread and back costs none of this again. */
static void user_switch(Cpu *c, Thread *prev, Thread *next)
{
    if (prev->proc && prev->xsave) { /* (not a kernel thread that acts for a process as it starts one) */
        xsave(prev->xsave);
        prev->fsbase = rdmsr(MSR_FS_BASE), prev->gsbase = rdmsr(MSR_KERNEL_GS_BASE); /* the process can set them itself (FSGSBASE) */
    }
    if (next->proc && next->xsave) {
        if (c->fpu != next) xrstor(next->xsave), c->fpu = next;
        if (next->dr || c->dr_on) trace_switch(c, next);
        wrmsr(MSR_FS_BASE, next->fsbase), wrmsr(MSR_KERNEL_GS_BASE, next->gsbase);
        uint64_t root = next->proc->space->root;
        if (c->user_root != root) user_root_set(root);
    }
    if (next->stack) c->kstack = c->tss.rsp[0] = (uint64_t)next->stack + STACK_SIZE; /* where it enters the kernel from user mode */
}
/* A process's threads run on several processors, so a change to its address space has to reach every processor that
   may hold its translations: those whose user_root it is (vm.c). The order matters: the root is announced, with a
   store that nothing passes, before it is loaded, so whoever changed a mapping and then did not find us here changed
   it before we loaded anything. */
void user_root_set(uint64_t root)
{
    Cpu *c = this_cpu();
    atomic_store(&c->user_root, root);
    wrcr3(root ? root : kernel_cr3);
}
void thread_leave_user(void)
{
    uint64_t f = irq_save();
    Cpu *c = this_cpu();
    c->cur->proc = nullptr;
    if (c->fpu == c->cur) c->fpu = nullptr; /* a later thread may get this one's memory, and must not pass for it */
    user_root_set(0);
    irq_restore(f);
}

bool thread_waits(const Thread *t) { return *(volatile const int *)&t->state != RUNNABLE; }

/* Whose time it was. Only the thread itself, or its processor leaving it, writes these; others read them as they run. */
void thread_charge(Thread *t, uint64_t now)
{
    uint64_t since = atomic_load_explicit(&t->since, memory_order_relaxed);
    atomic_ulong *to = &t->spent[t->in_kernel];
    unsigned n = atomic_load_explicit(&t->counting, memory_order_relaxed);
    atomic_store_explicit(&t->counting, n + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    if (now > since) {
        if (t->cap) cgroup_spend(t, now - since);
        atomic_store_explicit(to, atomic_load_explicit(to, memory_order_relaxed) + now - since, memory_order_relaxed);
        atomic_store_explicit(&t->since, now, memory_order_relaxed);
    }
    atomic_store_explicit(&t->counting, n + 2, memory_order_release);
}
void thread_times(Thread *t, uint64_t ns[2])
{
    uint64_t v[2], since;
    bool running, k;
    for (unsigned n;;) {
        n = atomic_load_explicit(&t->counting, memory_order_acquire);
        v[0] = atomic_load_explicit(&t->spent[0], memory_order_relaxed), v[1] = atomic_load_explicit(&t->spent[1], memory_order_relaxed);
        since = atomic_load_explicit(&t->since, memory_order_relaxed);
        running = atomic_load(&t->cpu)->cur == t, k = t->in_kernel;
        atomic_thread_fence(memory_order_acquire);
        if (!(n & 1) && atomic_load_explicit(&t->counting, memory_order_relaxed) == n) break;
        cpu_relax();
    }
    uint64_t now = now_ns();
    if (running && now > since) v[k] += now - since; /* it may have been running for long without anyone looking */
    ns[0] += v[0], ns[1] += v[1];
}

void sched(void)
{
    Cpu *c = this_cpu();
    Thread *prev = c->cur;
    spin_acquire(&c->lock);
    uint64_t now = now_ns();
    c->need_resched = false;
    atomic_store_explicit(&c->poked, false, memory_order_relaxed);
    while (c->sleepers && c->sleepers->wake_ns <= now) {
        Thread *t = c->sleepers;
        c->sleepers = t->next;
        t->state = RUNNABLE, t->timed = false, t->why = TIMEDOUT;
        if (t != prev) rq_push(c, t); /* prev, whose time came before it had even left, is queued just below */
    }
    if (prev->state == RUNNABLE && prev != c->idle && allowed(prev, c)) rq_push(c, prev); /* (or it goes elsewhere: switched) */
    Thread *next = rq_pop(c, c, nullptr);
    if (!next) next = steal(c);
    if (!next) next = c->idle;
    /* The timer: the next sleeper's wake-up, or sooner the end of this slice if another thread is waiting to run. */
    uint64_t t = c->sleepers ? c->sleepers->wake_ns : 0;
    if (c->rq_head && (!t || t > now + slice(next))) t = now + slice(next);
    if (next->cap && next->xsave && (!t || t > now + next->cap)) t = now + next->cap;
    if (t != c->timer_ns) timer_set(c, t);
    if (next == prev) {
        if (prev->cap && prev->xsave) thread_charge(prev, now);
        spin_release(&c->lock);
        return;
    }
    if (atomic_load_explicit(&c->spare, memory_order_relaxed)) poke(c, nullptr);
    c->switches++;
    if (prev->xsave) thread_charge(prev, now); /* a process's, even if it has just left it */
    if (next->xsave) atomic_store_explicit(&next->since, now, memory_order_relaxed);
    c->cur = next, c->prev = prev;
    next->on_cpu = true;
    user_switch(c, prev, next);
    ctx_switch(&prev->sp, next->sp);
    switched(); /* we are prev again, some time later */
}

void thread_main(Thread *t) /* a new thread's first steps, from entry.S */
{
    switched();
    irq_on();
    t->fn(t->arg);
    thread_exit();
}
Thread *thread_create(void (*fn)(void *), void *arg, const char *name, int cpu, Proc *p)
{
    static atomic_uint rr;
    Thread *t = kzalloc(sizeof *t);
    if (!t) return nullptr;
    if (p) {
        if (!(t->xsave = kzalloc(xsave_size))) {
            kfree(t);
            return nullptr;
        }
        fp_fresh(t->xsave);
        t->proc = p;
    }
    if (cpu < 0) /* the next processor round */
        do cpu = (int)(atomic_fetch_add(&rr, 1) % (unsigned)ncpu);
        while (!atomic_load(&cpus[cpu]->online));
    t->cpu = cpus[cpu], t->fn = fn, t->arg = arg;
    strlcpy(t->name, name, sizeof t->name);
    t->stack = stack_get();
    t->uf = (Frame *)(void *)((char *)t->stack + STACK_SIZE) - 1;
#ifdef __aarch64__ /* the frame at the top is kept free: a program is entered through it. x29, x30, x19 and nine more */
    uint64_t *sp = (uint64_t *)t->uf - 12;
    memset(sp, 0, 12 * 8);
    sp[1] = (uint64_t)thread_entry, sp[2] = (uint64_t)t;
#else
    /* A stack as ctx_switch leaves one: six saved registers (r12 = t), then where to "return" to. */
    uint64_t *sp = (uint64_t *)((char *)t->stack + STACK_SIZE) - 9;
    memset(sp, 0, 9 * 8);
    sp[3] = (uint64_t)t, sp[6] = (uint64_t)thread_entry;
#endif
    t->sp = (uint64_t)sp;
    return t;
}
void thread_may(Thread *t, uint64_t mask[MAX_CPUS / 64])
{
    memset(mask, 0, MAX_CPUS / 8);
    for (int i = 0; i < ncpu; i++)
        if (atomic_load(&cpus[i]->online) && allowed(t, cpus[i])) mask[i / 64] |= 1ull << i % 64;
}
void thread_rank(Thread *t, int policy, int prio)
{
    uint64_t f = irq_save();
    Cpu *c = home(t);
    const bool queued = t->state == RUNNABLE && !t->on_cpu && rq_pop(c, c, t);
    t->policy = (uint8_t)policy, t->prio = (uint8_t)prio;
    if (queued) rq_push(c, t);
    spin_unlock(&c->lock, f);
}
bool thread_bind(Thread *t, const uint64_t mask[MAX_CPUS / 64]) /* (whoever has t's process holds its lock: t is not gone) */
{
    bool some = false, all = true;
    for (int i = 0; i < ncpu; i++) {
        bool on = atomic_load(&cpus[i]->online), in = mask[i / 64] >> i % 64 & 1;
        some |= on && in, all &= !on || in;
    }
    if (!some) return false;
    uint64_t f = irq_save();
    Cpu *c = home(t);
    bool queued = !t->on_cpu && t->state == RUNNABLE && rq_pop(c, c, t); /* (what it is offered to is another matter now) */
    t->bound = !all, memcpy(t->may, mask, sizeof t->may);
    if (queued) rq_push(c, t);
    bool away = !allowed(t, c), runs = t->on_cpu;
    if (away && runs && c != this_cpu()) lapic_ipi(c->apic_id, VEC_RESCHED);
    spin_release(&c->lock);
    if (away && !runs) move(c, t, false);
    irq_restore(f);
    return true;
}
void thread_as(Thread *new, Thread *t)
{
    uint64_t f = irq_save();
    Cpu *c = home(t);
    if (!t->plain) new->policy = t->policy, new->prio = t->prio;
    new->bound = t->bound, memcpy(new->may, t->may, sizeof t->may);
    spin_release(&c->lock);
    if (!allowed(new, new->cpu)) atomic_store(&new->cpu, some_cpu(new));
    irq_restore(f);
}
void thread_drop(Thread *t)
{
    stack_put(t->stack);
    kfree(t->xsave), kfree(t->sent), kfree(t->dr), rules_put(t->rules), nses_put(t->nses);
    kfree(t);
}
void thread_start(Thread *t)
{
    Cpu *c = t->cpu; /* nobody has moved what nobody has started */
    uint64_t f = spin_lock(&c->lock);
    enqueue(c, t);
    spin_unlock(&c->lock, f);
}
Thread *thread_spawn(void (*fn)(void *), void *arg, const char *name, int cpu)
{
    Thread *t = thread_create(fn, arg, name, cpu, nullptr);
    if (t) thread_start(t);
    return t;
}
void thread_exit(void)
{
    irq_off();
    Cpu *c = this_cpu();
    spin_acquire(&c->lock);
    c->cur->state = DEAD;
    spin_release(&c->lock);
    sched();
    panic("a dead thread ran");
}
void thread_join(Thread *t)
{
    uint64_t f = spin_lock(&t->join_lock);
    while (!t->done) wq_sleep(&t->joiners, &t->join_lock);
    spin_unlock(&t->join_lock, f);
    kfree(t->xsave), kfree(t->sent), kfree(t->dr), rules_put(t->rules), nses_put(t->nses);
    kfree(t);
}
void thread_yield(void)
{
    uint64_t f = irq_save();
    sched();
    irq_restore(f);
}
/* t, blocked on c, among c's sleepers by its wake time; and out again (c->lock held) */
static void sleepers_add(Cpu *c, Thread *t, uint64_t wake_ns)
{
    Thread **p = &c->sleepers;
    t->wake_ns = wake_ns, t->timed = true;
    while (*p && (*p)->wake_ns <= wake_ns) p = &(*p)->next;
    t->next = *p, *p = t;
}
static void sleepers_del(Cpu *c, Thread *t)
{
    Thread **p = &c->sleepers;
    while (*p != t) p = &(*p)->next;
    *p = t->next, t->timed = false;
}
/* a blocked thread goes on (c->lock held): at once if its processor has not left it yet, through the run queue if it has */
static void resume(Cpu *c, Thread *t, int why)
{
    if (t->timed) sleepers_del(c, t);
    t->why = (uint8_t)why;
    if (t->on_cpu)
        t->state = RUNNABLE;
    else
        enqueue(c, t);
}
void thread_sleep(uint64_t ns)
{
    uint64_t f = irq_save();
    Cpu *c = this_cpu();
    spin_acquire(&c->lock);
    c->cur->state = BLOCKED, c->cur->intr = 0;
    sleepers_add(c, c->cur, now_ns() + ns);
    spin_release(&c->lock);
    sched();
    irq_restore(f);
}
int thread_sleep_until(uint64_t deadline_ns, unsigned intr)
{
    Spin l = {0};
    WaitQ q = {0};
    uint64_t f = spin_lock(&l);
    int why = wq_wait(&q, &l, deadline_ns, intr);
    spin_unlock(&l, f);
    return why;
}

/* Waiting for something another thread or an interrupt handler will do, for a time to come, or for one of the things
   in `intr` to need the thread's attention (a signal, the end of its process), whichever is first. The waker may run
   between our release of l and our switch away: it then finds us BLOCKED but still on_cpu, marks us RUNNABLE without
   queueing us, and sched() sees that and keeps us. All sides decide under our processor's lock, so nothing is lost.
   A thread that the time or a signal brought back is still on q, and takes itself off; if a waker got to it first,
   it was woken, whatever else happened. */
int wq_wait(WaitQ *q, Spin *l, uint64_t deadline_ns, unsigned intr)
{
    Thread *t = this_thread();
    Cpu *c = t->cpu;
    spin_acquire(&c->lock);
    if ((intr & atomic_load(&t->attention)) || (t->nowait && (intr & ATT_SIG))) { /* looked at under the lock thread_attention takes after setting it */
        spin_release(&c->lock);
        return INTERRUPTED;
    }
    t->state = BLOCKED, t->why = WOKEN, t->intr = (uint8_t)intr;
    if (deadline_ns) sleepers_add(c, t, deadline_ns);
    spin_release(&c->lock);
    t->wnext = nullptr, t->wq = q;
    if (q->tail)
        q->tail->wnext = t;
    else
        q->head = t;
    q->tail = t;
    spin_release(l);
    sched();
    spin_acquire(l);
    if (!t->wq) return WOKEN;
    for (Thread **p = &q->head, *prev = nullptr; *p; prev = *p, p = &(*p)->wnext)
        if (*p == t) {
            *p = t->wnext;
            if (q->tail == t) q->tail = prev;
            break;
        }
    t->wq = nullptr;
    return t->why;
}
void wq_sleep(WaitQ *q, Spin *l) { wq_wait(q, l, 0, 0); }
void wq_wake(WaitQ *q, int n)
{
    for (Thread *t; n-- > 0 && (t = q->head);) {
        q->head = t->wnext;
        if (!q->head) q->tail = nullptr;
        t->wq = nullptr;
        uint64_t f = irq_save();
        Cpu *c = home(t);
        if (t->state == BLOCKED) resume(c, t, WOKEN); /* else the time or a signal has it running already */
        spin_unlock(&c->lock, f);
    }
}
void thread_cap(Thread *t, uint32_t cap) /* how long it may run until somebody looks at what it has used. If it runs now, it may be in its program and never come out by itself */
{
    uint64_t f = irq_save();
    Cpu *c = home(t);
    const bool now = cap && t->cap != cap && t->on_cpu;
    t->cap = cap;
    if (now && c == this_cpu()) c->need_resched = true, timer_set(c, now_ns());
    else if (now) lapic_ipi(c->apic_id, VEC_RESCHED);
    spin_unlock(&c->lock, f);
}
void thread_attention(Thread *t, unsigned bits)
{
    atomic_fetch_or(&t->attention, bits);
    uint64_t f = irq_save();
    Cpu *c = home(t);
    if (t->state == BLOCKED && (t->intr & bits))
        resume(c, t, INTERRUPTED);
    else if (t->on_cpu && c != this_cpu())
        lapic_ipi(c->apic_id, VEC_RESCHED); /* if it is in its program, this brings it through the kernel, which looks (trap.c) */
    spin_unlock(&c->lock, f);
}

void mutex_lock(Mutex *m)
{
    uint64_t f = spin_lock(&m->lock);
    while (m->held) wq_sleep(&m->wait, &m->lock);
    m->held = true;
    spin_unlock(&m->lock, f);
}
bool mutex_try(Mutex *m)
{
    uint64_t f = spin_lock(&m->lock);
    const bool ok = !m->held;
    m->held = true;
    spin_unlock(&m->lock, f);
    return ok;
}
void mutex_unlock(Mutex *m)
{
    uint64_t f = spin_lock(&m->lock);
    m->held = false;
    wq_wake(&m->wait, 1);
    spin_unlock(&m->lock, f);
}

void rw_lock(RwLock *l, bool write)
{
    uint64_t f = spin_lock(&l->lock);
    if (write) {
        l->writers++;
        while (l->held) wq_sleep(&l->wait, &l->lock);
        l->writers--, l->held = -1;
    } else {
        while (l->held < 0 || l->writers) wq_sleep(&l->wait, &l->lock);
        l->held++;
    }
    spin_unlock(&l->lock, f);
}
bool rw_try(RwLock *l, bool write)
{
    uint64_t f = spin_lock(&l->lock);
    const bool ok = write ? !l->held : l->held >= 0 && !l->writers;
    if (ok) l->held = write ? -1 : l->held + 1;
    spin_unlock(&l->lock, f);
    return ok;
}
void rw_unlock(RwLock *l)
{
    uint64_t f = spin_lock(&l->lock);
    l->held = l->held < 0 ? 0 : l->held - 1;
    if (!l->held) wq_wake(&l->wait, ALL);
    spin_unlock(&l->lock, f);
}

void rw_again(RwLock *l)
{
    uint64_t f = spin_lock(&l->lock);
    assert(l->held > 0);
    l->held++;
    spin_unlock(&l->lock, f);
}

static void timer_irq(Frame *, void *)
{
    Cpu *c = this_cpu();
    c->timer_ns = 0;
    c->need_resched = true;
}
static void resched_irq(Frame *, void *) { this_cpu()->need_resched = true; }

void idle_loop(void)
{
    for (;;) {
        irq_off();
        Cpu *c = this_cpu();
        if (c->rq_head || c->need_resched || spare(c)) {
            sched();
            irq_on();
        } else
            irq_on_halt(); /* an interrupt that makes a thread runnable switches to it on its own way out (trap.c) */
    }
}
void sched_init_cpu(Cpu *c)
{
    Thread *t = kzalloc(sizeof *t);
    if (!t) panic("out of memory");
    t->cpu = c, t->on_cpu = true;
    ksnprintf(t->name, sizeof t->name, "idle%u", c->id);
    c->cur = c->idle = t;
#ifdef __aarch64__
    SYSREG_WR("sp_el0", t); /* this_thread() */
#endif
}
void sched_init(void)
{
    irq_set(VEC_TIMER, timer_irq, nullptr);
    irq_set(VEC_RESCHED, resched_irq, nullptr);
    sched_init_cpu(this_cpu());
    atomic_store(&this_cpu()->online, true);
    sched_up = true;
}

/* The load: how many of the processes' threads run or could, averaged over some one, five and fifteen minutes, as Linux reckons it. Looked at every five seconds. */
uint32_t load_avg[3]; /* times 2048 */
uint32_t threads_running(void)
{
    uint32_t n = 0;
    for (int i = 0; i < ncpu; i++) {
        if (!atomic_load(&cpus[i]->online)) continue;
        uint64_t f = spin_lock(&cpus[i]->lock);
        n += cpus[i]->cur->proc != nullptr;
        for (const Thread *t = cpus[i]->rq_head; t; t = t->next) n += t->proc != nullptr;
        spin_unlock(&cpus[i]->lock, f);
    }
    return n;
}
static void load(void *)
{
    static const uint32_t stays[3] = {1884, 2014, 2037}; /* e to the -5/60, -5/300, -5/900 */
    for (uint64_t at = now_ns();;) {
        thread_sleep_until(at += 5000000000, 0);
        const uint32_t n = threads_running() * 2048;
        for (int i = 0; i < 3; i++) load_avg[i] = (load_avg[i] * stays[i] + n * (2048 - stays[i]) + (n > load_avg[i] ? 2047 : 0)) / 2048;
    }
}
void load_start(void) { thread_spawn(load, nullptr, "load", -1); }

/* Rest, against heat: at the start of every twentieth of a second all processors stop for a part of it, and only answer interrupts. All together, or what had to stop on
   one would just go on another. A thread on each does it that goes before all others: to the rest of us it is one that has much to do. */
#define REST_EVERY 50000000ull
static Spin rest_lock;
static WaitQ rest_wait;
static atomic_int rest_part;
static void halted(uint64_t until)
{
    for (;;) {
        irq_off();
        if (now_ns() >= until) break;
        Cpu *c = this_cpu();
        if (!c->timer_ns || c->timer_ns > until) timer_set(c, until);
        irq_on_halt();
    }
    irq_on();
}
static void rest(void *)
{
    thread_rank(this_thread(), 1, 100);
    for (;;) {
        uint64_t f = spin_lock(&rest_lock);
        while (!atomic_load(&rest_part)) wq_sleep(&rest_wait, &rest_lock);
        spin_unlock(&rest_lock, f);
        const uint64_t start = now_ns() / REST_EVERY * REST_EVERY;
        halted(start + REST_EVERY / 100 * (uint64_t)atomic_load(&rest_part));
        thread_sleep_until(start + REST_EVERY, 0);
    }
}
void cpus_rest(int of100)
{
    static bool made;
    for (int i = 0; of100 && !made && i < ncpu; i++)
        if (atomic_load(&cpus[i]->online)) thread_spawn(rest, nullptr, "rest", i);
    made |= of100 != 0;
    const uint64_t f = spin_lock(&rest_lock);
    atomic_store(&rest_part, of100);
    wq_wake(&rest_wait, ncpu);
    spin_unlock(&rest_lock, f);
}
