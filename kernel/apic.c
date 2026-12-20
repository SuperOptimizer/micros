/* Interrupt controllers. The local APIC, x2APIC (registers in MSRs) where the processor has it and xAPIC (memory-mapped)
   where it does not, with its timer; the I/O APICs, for the few ISA interrupts left; and the 8259, only to silence it.
   Devices proper interrupt by MSI-X, which needs none of the last two. */
#include "k.h"

#define ID     0x20
#define VER    0x30
#define TPR    0x80
#define EOI    0xb0
#define SVR    0xf0
#define ICR    0x300
#define ICR2   0x310
#define LVT_CMCI  0x2f0
#define LVT_TIMER 0x320
#define LVT_THERM 0x330
#define LVT_PERF  0x340
#define LVT_LINT0 0x350
#define LVT_LINT1 0x360
#define LVT_ERR   0x370
#define TICR   0x380
#define TCCR   0x390
#define TDCR   0x3e0
#define MASKED (1u << 16)

static bool x2;
static volatile uint32_t *lapic; /* xAPIC only */
static uint64_t timer_hz;        /* the xAPIC timer's count rate; unused with a TSC deadline */
static volatile uint32_t *ioapic[8];

static uint32_t rd(uint32_t reg) { return x2 ? (uint32_t)rdmsr(MSR_X2APIC + (reg >> 4)) : lapic[reg / 4]; }
static void wr(uint32_t reg, uint32_t v)
{
    if (x2)
        wrmsr(MSR_X2APIC + (reg >> 4), v);
    else
        lapic[reg / 4] = v;
}

uint32_t lapic_id(void) { return x2 ? rd(ID) : rd(ID) >> 24; }
void lapic_eoi(void) { wr(EOI, 0); }
void lapic_ipi(uint32_t apic_id, uint32_t icr_lo)
{
    uint64_t f = irq_save(); /* an interrupt between the two xAPIC writes could send one of its own */
    if (x2)
        wrmsr(MSR_X2APIC + (ICR >> 4), (uint64_t)apic_id << 32 | icr_lo);
    else {
        wr(ICR2, apic_id << 24);
        wr(ICR, icr_lo);
        while (rd(ICR) & 1 << 12) cpu_relax();
    }
    irq_restore(f);
}
void lapic_ipi_others(uint32_t icr_lo) { lapic_ipi(0, icr_lo | 3 << 18); }

void apic_init_cpu(void)
{
    uint64_t base = rdmsr(MSR_APIC_BASE);
    wrmsr(MSR_APIC_BASE, base | 1 << 11 | (x2 ? 1 << 10 : 0));
    wr(TPR, 0);
    wr(SVR, 1 << 8 | VEC_SPURIOUS); /* on, and first: until it is, the entries below stay masked whatever is written to them */
    wr(LVT_LINT0, MASKED), wr(LVT_ERR, MASKED), wr(LVT_THERM, MASKED), wr(LVT_PERF, MASKED);
    if ((rd(VER) >> 16 & 0xff) >= 6) wr(LVT_CMCI, MASKED); /* corrected machine checks: nobody here would take the interrupt */
    wr(LVT_LINT1, 4 << 8); /* NMI */
    if (cpu_features & CPU_TSC_DEADLINE)
        wr(LVT_TIMER, VEC_TIMER | 2 << 17);
    else
        wr(TDCR, 0xb), wr(LVT_TIMER, VEC_TIMER); /* one-shot, counting bus clocks undivided */
    this_cpu()->apic_id = lapic_id();
}

static uint32_t io_rd(int i, uint32_t reg)
{
    ioapic[i][0] = reg;
    return ioapic[i][4];
}
static void io_wr(int i, uint32_t reg, uint32_t v)
{
    ioapic[i][0] = reg;
    ioapic[i][4] = v;
}
void ioapic_route(uint8_t isa_irq, int vec, uint32_t apic_id)
{
    uint32_t gsi = isa_irq, lo = (uint32_t)vec;
    if (apic_id >= 255) apic_id = cpus[0]->apic_id; /* an entry holds 8 bits of id */
    for (int i = 0; i < acpi_niso; i++) {
        if (acpi_iso[i].irq != isa_irq) continue;
        gsi = acpi_iso[i].gsi;
        if ((acpi_iso[i].flags & 3) == 3) lo |= 1 << 13;      /* active low */
        if ((acpi_iso[i].flags >> 2 & 3) == 3) lo |= 1 << 15; /* level-triggered */
    }
    for (int i = 0; i < acpi_nioapic; i++) {
        uint32_t n = (io_rd(i, 1) >> 16 & 0xff) + 1;
        if (gsi < acpi_ioapic[i].gsi_base || gsi >= acpi_ioapic[i].gsi_base + n) continue;
        uint32_t pin = gsi - acpi_ioapic[i].gsi_base;
        io_wr(i, 0x11 + 2 * pin, apic_id << 24);
        io_wr(i, 0x10 + 2 * pin, lo);
    }
}

void apic_init(void)
{
    /* x2APIC where firmware left it on (it does when APIC ids pass 255) and under a hypervisor, where it saves exits.
       On a real machine that came up in xAPIC mode it stays so: firmware's own code (system management mode) may use
       the memory-mapped registers, which x2APIC mode takes away. x2apic=on or =off on the command line overrides. */
    const char *want = cmdline_get("x2apic");
    bool was = rdmsr(MSR_APIC_BASE) >> 10 & 1;
    x2 = was || ((cpu_features & CPU_X2APIC) && ((cpu_features & CPU_HYPERVISOR) || (want && !strcmp(want, "on"))));
    if (x2 && !was && want && !strcmp(want, "off")) x2 = false;
    if (!x2) lapic = vm_map_mmio(rdmsr(MSR_APIC_BASE) & PTE_ADDR, PAGE, PTE_UC);
    /* The 8259 pair: moved to vectors of its own (firmware may have left it on the exception vectors) and fully masked. */
    outb(0x20, 0x11), outb(0xa0, 0x11);
    outb(0x21, VEC_PIC), outb(0xa1, VEC_PIC + 8);
    outb(0x21, 4), outb(0xa1, 2);
    outb(0x21, 1), outb(0xa1, 1);
    outb(0x21, 0xff), outb(0xa1, 0xff);
    for (int i = 0; i < acpi_nioapic; i++) {
        ioapic[i] = vm_map_mmio(acpi_ioapic[i].addr, PAGE, PTE_UC);
        uint32_t n = (io_rd(i, 1) >> 16 & 0xff) + 1;
        for (uint32_t pin = 0; pin < n; pin++) io_wr(i, 0x10 + 2 * pin, MASKED);
    }
    apic_init_cpu();
    kprintf("apic: %s, id %u%s\n", x2 ? "x2APIC" : "xAPIC", this_cpu()->apic_id,
            cpu_features & CPU_TSC_DEADLINE ? ", TSC-deadline timer" : "");
}

void lapic_timer_calibrate(void)
{
    if (cpu_features & CPU_TSC_DEADLINE) return;
    wr(LVT_TIMER, MASKED);
    wr(TICR, 0xffffffff);
    udelay(10000);
    timer_hz = (uint64_t)(0xffffffff - rd(TCCR)) * 100;
    wr(TICR, 0);
    wr(LVT_TIMER, VEC_TIMER);
}
void lapic_timer_arm(uint64_t deadline_ns)
{
    if (cpu_features & CPU_TSC_DEADLINE) {
        wrmsr(MSR_TSC_DEADLINE, deadline_ns ? ns_to_tsc(deadline_ns) : 0); /* one in the past fires at once */
        return;
    }
    uint64_t now = now_ns(), ticks = 0;
    if (deadline_ns) {
        ticks = MIN(deadline_ns > now ? deadline_ns - now : 0, 1000000000ull) * timer_hz / 1000000000; /* a second at most: early is harmless */
        ticks = MIN(MAX(ticks, 1), 0xffffffffull);
    }
    wr(TICR, (uint32_t)ticks);
}
