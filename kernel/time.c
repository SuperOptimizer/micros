/* Time is the TSC: read in a few cycles, the same on every core of a modern processor. Its rate comes from CPUID where
   the processor or hypervisor says it, and otherwise is measured once against the HPET or the ACPI PM timer. */
#include "k.h"

uint64_t tsc_hz, tsc_boot;
static uint64_t ns_per_tick, ticks_per_ns; /* 32.32 fixed point */

static uint64_t ratio32(uint64_t a, uint64_t b) /* a / b in 32.32 fixed point, by long division: no 128-bit divide */
{
    uint64_t q = a / b << 32, rem = a % b;
    for (int i = 31; i >= 0; i--) {
        rem <<= 1;
        if (rem >= b) rem -= b, q |= 1ull << i;
    }
    return q;
}

static uint64_t measure_hpet(void)
{
    volatile uint64_t *h = vm_map_mmio(acpi_hpet, PAGE, PTE_UC);
    uint64_t fs = h[0] >> 32; /* femtoseconds a tick */
    if (!fs || fs > 100000000) return 0;
    h[2] |= 1; /* run */
    uint32_t want = (uint32_t)(20000000000000ull / fs), c0 = (uint32_t)h[30], c1; /* 20 ms; 32 bits of counter always exist */
    uint64_t t0 = rdtsc(), t1;
    do c1 = (uint32_t)h[30], t1 = rdtsc();
    while (c1 - c0 < want);
    return (t1 - t0) * 1000000000 / ((uint64_t)(c1 - c0) * fs / 1000000);
}
static uint64_t measure_pmtmr(void)
{
    uint32_t mask = acpi_pmtmr32 ? 0xffffffff : 0xffffff, c0 = inl((uint16_t)acpi_pmtmr), c1;
    uint64_t t0 = rdtsc(), t1;
    do c1 = inl((uint16_t)acpi_pmtmr), t1 = rdtsc();
    while (((c1 - c0) & mask) < 3579545 / 50);
    return (t1 - t0) * 3579545 / ((c1 - c0) & mask);
}

void time_init(void)
{
    uint32_t r[4];
    const char *how = "CPUID";
    cpuid(0, 0, r);
    uint32_t max = r[0];
    if (max >= 0x15) {
        cpuid(0x15, 0, r);
        if (r[0] && r[1] && r[2]) tsc_hz = (uint64_t)r[2] * r[1] / r[0];
    }
    if (!tsc_hz && (cpu_features & CPU_HYPERVISOR)) { /* the leaf KVM and VMware give the rate in, in kHz */
        cpuid(0x40000000, 0, r);
        if (r[0] >= 0x40000010) {
            cpuid(0x40000010, 0, r);
            tsc_hz = (uint64_t)r[0] * 1000;
        }
    }
    if (!tsc_hz && acpi_hpet) tsc_hz = measure_hpet(), how = "HPET";
    if (!tsc_hz && acpi_pmtmr) tsc_hz = measure_pmtmr(), how = "PM timer";
    if (!tsc_hz) panic("no way to learn the TSC's rate");
    ns_per_tick = ratio32(1000000000, tsc_hz), ticks_per_ns = ratio32(tsc_hz, 1000000000);
    kprintf("time: TSC %lu.%03lu MHz (%s)%s\n", tsc_hz / 1000000, tsc_hz / 1000 % 1000, how,
            cpu_features & CPU_INVTSC ? "" : ", not marked invariant");
}

uint64_t now_ns(void) { return (uint64_t)((unsigned __int128)(rdtsc() - tsc_boot) * ns_per_tick >> 32); }
uint64_t ns_to_tsc(uint64_t ns) { return tsc_boot + (uint64_t)((unsigned __int128)ns * ticks_per_ns >> 32); }
void udelay(uint64_t us)
{
    uint64_t end = rdtsc() + us * tsc_hz / 1000000;
    while (rdtsc() < end) cpu_relax();
}
