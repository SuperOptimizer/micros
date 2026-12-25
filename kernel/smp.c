/* The other processors. Each is sent INIT and a start-up IPI, comes up through tramp.S, and becomes its own idle
   thread. One at a time: it is a few milliseconds a processor, once. */
#include "k.h"

#ifndef __aarch64__
extern uint8_t ap_tramp[], ap_tramp_end[], tr_gdt[], tr_gdtr[], tr_far32[], tr_far64[], tr_32[], tr_64[], tr_cr3[], tr_stack[], tr_cpu[],
    tr_entry[];
#endif
#define AP_STACK (64 * KiB)

void ap_main(Cpu *c);
void ap_main(Cpu *c)
{
    cpu_init(c);
    apic_init_cpu();
    sched_init_cpu(c);
    atomic_store(&c->online, true);
    idle_loop();
}

/* Cross calls: one at a time, a function for every other processor to run. A processor waiting its turn to send one
   has interrupts off, so it answers the current one by hand: otherwise two senders would wait on each other for ever. */
static Spin call_lock;
static void (*call_fn)(void *);
static void *call_arg;
static atomic_int call_waiting;
static void call_run(Cpu *c)
{
    if (!atomic_exchange(&c->call_pending, false)) return;
    call_fn(call_arg);
    atomic_fetch_sub(&call_waiting, 1);
}
static void call_irq(Frame *, void *) { call_run(this_cpu()); }
void smp_call(void (*fn)(void *), void *arg)
{
    uint64_t f = irq_save();
    Cpu *me = this_cpu();
    int n = 0;
    while (!spin_try(&call_lock)) call_run(me), cpu_relax();
    call_fn = fn, call_arg = arg;
    for (int i = 0; i < ncpu; i++)
        if (cpus[i] != me && atomic_load(&cpus[i]->online)) n++;
    atomic_store(&call_waiting, n);
    for (int i = 0; i < ncpu; i++)
        if (cpus[i] != me && atomic_load(&cpus[i]->online)) {
            atomic_store(&cpus[i]->call_pending, true);
            lapic_ipi(cpus[i]->apic_id, VEC_CALL);
        }
    while (atomic_load(&call_waiting)) cpu_relax();
    spin_release(&call_lock);
    irq_restore(f);
}

#ifdef __aarch64__
void smp_init(void)
{
    irq_set(VEC_CALL, call_irq, nullptr);
    smp_start();
}
#else
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

void smp_init(void)
{
    Cpu *me = this_cpu();
    irq_set(VEC_CALL, call_irq, nullptr);
    /* a free page below 1 MiB for the trampoline (pmm.c keeps that megabyte out of the allocator) */
    BootMem *m = P2V(boot->mem);
    uint64_t page = 0;
    for (uint32_t i = 0; i < boot->nmem && !page; i++) {
        uint64_t a = MAX(m[i].base, 0x8000), b = MIN(m[i].base + m[i].len, 0xa0000);
        if (m[i].type == MEM_FREE && a + PAGE <= b) page = a;
    }
    if (acpi_ncpu > 1 && !page) {
        kprintf("smp: no free low memory to start processors from\n");
        return;
    }
    uint8_t *t = P2V(page);
#define AT(sym) (t + ((sym) - ap_tramp))
    if (page) {
        vm_map(page, page, PAGE, PTE_W); /* at its own address too: it turns paging on while running there */
        memcpy(t, ap_tramp, (size_t)(ap_tramp_end - ap_tramp));
        put32(AT(tr_gdtr) + 2, (uint32_t)(page + (uint64_t)(tr_gdt - ap_tramp)));
        put32(AT(tr_far32), (uint32_t)(page + (uint64_t)(tr_32 - ap_tramp)));
        put32(AT(tr_far64), (uint32_t)(page + (uint64_t)(tr_64 - ap_tramp)));
        put64(AT(tr_cr3), rdcr3());
        put64(AT(tr_entry), (uint64_t)ap_main);
    }
    int up = 1;
    for (int i = 0; i < acpi_ncpu; i++) {
        uint32_t id = acpi_apic_ids[i];
        if (id == me->apic_id) continue;
        Cpu *c = cpu_alloc(id);
        if (!c) break;
        put64(AT(tr_stack), (uint64_t)vm_alloc_stack(AP_STACK) + AP_STACK);
        put64(AT(tr_cpu), (uint64_t)c);
        lapic_ipi(id, 0x4500); /* INIT */
        udelay(10000);
        for (int try = 0; try < 2 && !atomic_load(&c->online); try++) {
            lapic_ipi(id, 0x4600 | (uint32_t)(page >> 12)); /* start-up, at that page */
            for (int w = 0; w < 5000 && !atomic_load(&c->online); w++) udelay(200);
        }
        if (atomic_load(&c->online))
            up++;
        else
            kprintf("smp: processor with APIC id %u did not start\n", id);
    }
    if (page) vm_unmap(page, PAGE);
    kprintf("smp: %d of %d processors\n", up, acpi_ncpu);
}
#endif
