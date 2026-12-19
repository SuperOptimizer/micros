/* Threads. Each processor has a run queue and its threads stay on it: the work here is a few long-running workers a
   core, so there is no migration to pay for. Round-robin by time slice, and no timer tick at all while a processor has
   at most one thread that wants to run. A process's thread is a kernel thread that also has a user half (proc.c). */
#include "k.h"

#define STACK_SIZE (64 * KiB)
#define SLICE_NS   10000000ull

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
    return s ? s : vm_alloc_stack(STACK_SIZE);
}
static void stack_put(void *s)
{
    uint64_t f = spin_lock(&stacks_lock);
    *(void **)s = stacks, stacks = s;
    spin_unlock(&stacks_lock, f);
}
void ctx_switch(uint64_t *save_sp, uint64_t sp);
void thread_entry(void);

static void rq_push(Cpu *c, Thread *t)
{
    t->next = nullptr;
    if (c->rq_tail)
        c->rq_tail->next = t;
    else
        c->rq_head = t;
    c->rq_tail = t;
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
    if (c != this_cpu())
        lapic_ipi(c->apic_id, VEC_RESCHED);
    else if (c->cur == c->idle)
        c->need_resched = true; /* we are in an interrupt that woke it: the way out will switch */
    else if (!c->timer_ns || c->timer_ns > now_ns() + SLICE_NS)
        timer_set(c, now_ns() + SLICE_NS);
}

/* What the thread that has just been switched to owes the one before it: the lock sched() took, and its burial. */
static void switched(void)
{
    Cpu *c = this_cpu();
    Thread *p = c->prev;
    c->prev = nullptr;
    p->on_cpu = false;
    bool dead = p->state == DEAD;
    spin_release(&c->lock);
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
    if (prev->proc) {
        xsave(prev->xsave);
        prev->fsbase = rdmsr(MSR_FS_BASE), prev->gsbase = rdmsr(MSR_KERNEL_GS_BASE); /* the process can set them itself (FSGSBASE) */
    }
    if (next->proc) {
        if (c->fpu != next) xrstor(next->xsave), c->fpu = next;
        wrmsr(MSR_FS_BASE, next->fsbase), wrmsr(MSR_KERNEL_GS_BASE, next->gsbase);
        uint64_t root = next->proc->space->root;
        if ((rdcr3() & PTE_ADDR) != root) wrcr3(root);
    }
    if (next->stack) c->kstack = c->tss.rsp[0] = (uint64_t)next->stack + STACK_SIZE; /* where it enters the kernel from user mode */
}
void thread_leave_user(void)
{
    uint64_t f = irq_save();
    Cpu *c = this_cpu();
    c->cur->proc = nullptr;
    if (c->fpu == c->cur) c->fpu = nullptr; /* a later thread may get this one's memory, and must not pass for it */
    wrcr3(kernel_cr3);
    irq_restore(f);
}

void sched(void)
{
    Cpu *c = this_cpu();
    Thread *prev = c->cur;
    spin_acquire(&c->lock);
    uint64_t now = now_ns();
    c->need_resched = false;
    while (c->sleepers && c->sleepers->wake_ns <= now) {
        Thread *t = c->sleepers;
        c->sleepers = t->next;
        t->state = RUNNABLE;
        rq_push(c, t);
    }
    if (prev->state == RUNNABLE && prev != c->idle) rq_push(c, prev);
    Thread *next = c->rq_head;
    if (next) {
        c->rq_head = next->next;
        if (!c->rq_head) c->rq_tail = nullptr;
    } else
        next = c->idle;
    /* The timer: the next sleeper's wake-up, or sooner the end of this slice if another thread is waiting to run. */
    uint64_t t = c->sleepers ? c->sleepers->wake_ns : 0;
    if (c->rq_head && (!t || t > now + SLICE_NS)) t = now + SLICE_NS;
    if (t != c->timer_ns) timer_set(c, t);
    if (next == prev) {
        spin_release(&c->lock);
        return;
    }
    c->switches++;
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
        /* All zeroes restores as every register in its initial state; MXCSR alone is always taken from the image. */
        if (!(t->xsave = kzalloc(xsave_size))) {
            kfree(t);
            return nullptr;
        }
        *(uint32_t *)((char *)t->xsave + 24) = 0x1f80;
        t->proc = p;
    }
    if (cpu < 0) /* the next processor round */
        do cpu = (int)(atomic_fetch_add(&rr, 1) % (unsigned)ncpu);
        while (!atomic_load(&cpus[cpu]->online));
    t->cpu = cpus[cpu], t->fn = fn, t->arg = arg;
    strlcpy(t->name, name, sizeof t->name);
    t->stack = stack_get();
    /* A stack as ctx_switch leaves one: six saved registers (r12 = t), then where to "return" to. */
    uint64_t *sp = (uint64_t *)((char *)t->stack + STACK_SIZE) - 9;
    memset(sp, 0, 9 * 8);
    sp[3] = (uint64_t)t, sp[6] = (uint64_t)thread_entry;
    t->sp = (uint64_t)sp;
    return t;
}
void thread_start(Thread *t)
{
    uint64_t f = spin_lock(&t->cpu->lock);
    enqueue(t->cpu, t);
    spin_unlock(&t->cpu->lock, f);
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
    kfree(t->xsave);
    kfree(t);
}
void thread_yield(void)
{
    uint64_t f = irq_save();
    sched();
    irq_restore(f);
}
void thread_sleep(uint64_t ns)
{
    uint64_t f = irq_save();
    Cpu *c = this_cpu();
    Thread *t = c->cur, **p = &c->sleepers;
    spin_acquire(&c->lock);
    t->wake_ns = now_ns() + ns, t->state = BLOCKED;
    while (*p && (*p)->wake_ns <= t->wake_ns) p = &(*p)->next;
    t->next = *p, *p = t;
    spin_release(&c->lock);
    sched();
    irq_restore(f);
}

/* Waiting for something another thread or an interrupt handler will do. The waker may run between our release of l and
   our switch away: it then finds us BLOCKED but still on_cpu, marks us RUNNABLE without queueing us, and sched() sees
   that and keeps us. Both sides decide under our processor's lock, so a wake-up is never lost. */
void wq_sleep(WaitQ *q, Spin *l)
{
    Thread *t = this_cpu()->cur;
    spin_acquire(&t->cpu->lock);
    t->state = BLOCKED;
    spin_release(&t->cpu->lock);
    t->next = nullptr;
    if (q->tail)
        q->tail->next = t;
    else
        q->head = t;
    q->tail = t;
    spin_release(l);
    sched();
    spin_acquire(l);
}
void wq_wake(WaitQ *q, int n)
{
    for (Thread *t; n-- > 0 && (t = q->head);) {
        q->head = t->next;
        if (!q->head) q->tail = nullptr;
        Cpu *c = t->cpu;
        uint64_t f = spin_lock(&c->lock);
        if (t->on_cpu)
            t->state = RUNNABLE;
        else
            enqueue(c, t);
        spin_unlock(&c->lock, f);
    }
}

void mutex_lock(Mutex *m)
{
    uint64_t f = spin_lock(&m->lock);
    while (m->held) wq_sleep(&m->wait, &m->lock);
    m->held = true;
    spin_unlock(&m->lock, f);
}
void mutex_unlock(Mutex *m)
{
    uint64_t f = spin_lock(&m->lock);
    m->held = false;
    wq_wake(&m->wait, 1);
    spin_unlock(&m->lock, f);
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
        if (c->rq_head || c->need_resched) {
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
}
void sched_init(void)
{
    irq_set(VEC_TIMER, timer_irq, nullptr);
    irq_set(VEC_RESCHED, resched_irq, nullptr);
    sched_init_cpu(this_cpu());
    atomic_store(&this_cpu()->online, true);
    sched_up = true;
}
