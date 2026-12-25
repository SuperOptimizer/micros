/* Exceptions and interrupts: the IDT, and the C side of entry.S's isr_common. */
#include "k.h"

#ifndef __aarch64__
extern char isr_stubs[], isr_debug[];
typedef struct [[gnu::packed]] {
    uint16_t off0, sel;
    uint8_t ist, attr;
    uint16_t off1;
    uint32_t off2, rsv;
} Gate;
typedef struct [[gnu::packed]] {
    uint16_t limit;
    uint64_t base;
} Dtr;
static Gate idt[256]; /* one for all processors */
#endif
static struct {
    IrqFn fn;
    void *arg;
} handlers[256];
static Spin lock;

static void halt_ipi(Frame *, void *)
{
    for (;;) cpu_halt();
}

void trap_common_init(void) { irq_set(VEC_HALT, halt_ipi, nullptr); }
#ifndef __aarch64__
void trap_init(void)
{
    for (int i = 0; i < 256; i++) {
        uint64_t a = (uint64_t)isr_stubs + 16 * (uint64_t)i;
        idt[i] = (Gate){(uint16_t)a, 0x08, 0, 0x8e, (uint16_t)(a >> 16), (uint32_t)(a >> 32), 0}; /* interrupt gates: IF off on entry */
    }
    const uint64_t db = (uint64_t)isr_debug;
    idt[1] = (Gate){(uint16_t)db, 0x08, 4, 0x8e, (uint16_t)(db >> 16), (uint32_t)(db >> 32), 0};
    idt[3].attr = 0xee; /* a program may have its own breakpoints */
    idt[2].ist = 1, idt[8].ist = 2, idt[18].ist = 3; /* cpu.c's stacks */
    trap_common_init();
}
void trap_load(void)
{
    Dtr d = {sizeof idt - 1, (uint64_t)idt};
    __asm__ volatile("lidt %0" : : "m"(d));
}
#endif

void irq_set(int vec, IrqFn fn, void *arg)
{
    uint64_t f = spin_lock(&lock);
    handlers[vec].arg = arg, handlers[vec].fn = fn;
    spin_unlock(&lock, f);
}
int irq_alloc(IrqFn fn, void *arg)
{
    uint64_t f = spin_lock(&lock);
    int v = VEC_DYN;
    while (v <= VEC_DYN_END && handlers[v].fn) v++;
    if (v <= VEC_DYN_END) handlers[v].arg = arg, handlers[v].fn = fn;
    spin_unlock(&lock, f);
    return v <= VEC_DYN_END ? v : -1;
}

static void gone_by(void *) {}
void irq_free(int vec)
{
    uint64_t f = spin_lock(&lock);
    handlers[vec].fn = nullptr; /* (not the argument: a processor may be between the two) */
    spin_unlock(&lock, f);
    smp_call(gone_by, nullptr); /* every other has left what it was handling when it answers this */
}

#ifndef __aarch64__
static const char *const names[32] = {
    "divide error", "debug", "NMI", "breakpoint", "overflow", "bound range", "invalid opcode", "device not available",
    "double fault", "", "invalid TSS", "segment not present", "stack fault", "general protection", "page fault", "",
    "x87 floating point", "alignment check", "machine check", "SIMD floating point", "virtualization", "control protection",
};

void exception(Frame *f)
{
    panic_enter();
    kprintf("\npanic: %s (vector %lu, error %lx) at %lx on cpu%u", names[f->vec] ? names[f->vec] : "", f->vec, f->err, f->rip,
            rdmsr(MSR_GS_BASE) ? this_cpu()->id : 0);
    if (f->vec == 14) kprintf(", address %lx", rdcr2());
    if (f->vec == 18) { /* what the hardware says went wrong: each bank that holds something */
        kprintf("\n machine check status %lx", rdmsr(MSR_MCG_STATUS));
        for (uint32_t i = 0, n = rdmsr(MSR_MCG_CAP) & 0xff; i < n && i < 32; i++) {
            uint64_t st = rdmsr(MSR_MC0_STATUS + 4 * i);
            if (!(st >> 63)) continue;
            kprintf("\n bank %u: status %lx", i, st);
            if (st >> 58 & 1) kprintf(" address %lx", rdmsr(MSR_MC0_STATUS + 4 * i + 1)); /* only where the status says they hold something: */
            if (st >> 59 & 1) kprintf(" misc %lx", rdmsr(MSR_MC0_STATUS + 4 * i + 2));    /* a register that is not there faults */
        }
    }
    kprintf("\n rax %016lx rbx %016lx rcx %016lx rdx %016lx\n rsi %016lx rdi %016lx rbp %016lx rsp %016lx\n", f->rax, f->rbx, f->rcx,
            f->rdx, f->rsi, f->rdi, f->rbp, f->rsp);
    kprintf(" r8  %016lx r9  %016lx r10 %016lx r11 %016lx\n r12 %016lx r13 %016lx r14 %016lx r15 %016lx\n", f->r8, f->r9, f->r10,
            f->r11, f->r12, f->r13, f->r14, f->r15);
    kprintf(" rflags %lx cs %lx cr3 %lx\n", f->rflags, f->cs, rdcr3());
    backtrace(f->rbp);
    panic_exit();
}

#endif

/* An interrupt or a fault that came out of a process ends here, about to go back in: the place where the thread sees
   to what has come up for it meanwhile, a signal or the end of its process. */
static void back_to_user(Frame *f)
{
    if ((f->cs & 3) && atomic_load(&this_thread()->attention)) sig_deliver(f, -1);
}
void trap(Frame *f)
{
    if (f->vec < 32) {
        if (!proc_trap(f)) exception(f);
        back_to_user(f);
        return;
    }
    Cpu *c = this_cpu();
    bool ours = f->vec >= VEC_DYN && f->vec != VEC_SPURIOUS; /* the rest are spurious: no handler, and no EOI is owed */
    c->irqs++;
    IrqFn fn = *(IrqFn volatile *)&handlers[f->vec].fn;
    if (fn)
        fn(f, handlers[f->vec].arg);
    else if (ours)
        kprintf("cpu%u: interrupt %lu has no handler\n", c->id, f->vec);
    if (ours) lapic_eoi();
    /* Interrupts only arrive where they are on, and every lock turns them off: so this is a safe place to leave a thread. */
    if (c->need_resched && sched_up) sched();
    back_to_user(f);
}
