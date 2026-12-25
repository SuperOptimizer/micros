/* Time is the TSC: read in a few cycles, the same on every core of a modern processor. Its rate comes from CPUID where
   the processor or hypervisor says it, and otherwise is measured once against the HPET, the ACPI PM timer or the PIT. */
#include "k.h"

uint64_t tsc_hz, tsc_boot;
static uint64_t ns_per_tick, ticks_per_ns; /* 32.32 fixed point */
uint64_t wall_base;

static uint64_t ratio32(uint64_t a, uint64_t b) /* a / b in 32.32 fixed point, by long division: no 128-bit divide */
{
    uint64_t q = a / b << 32, rem = a % b;
    for (int i = 31; i >= 0; i--) {
        rem <<= 1;
        if (rem >= b) rem -= b, q |= 1ull << i;
    }
    return q;
}

#ifndef __aarch64__
/* A measurement gives up after this many ticks: a counter firmware describes but that does not count must not hang
   the boot. Even at 8 GHz it is two seconds; each measurement wants 20 ms. */
#define GIVE_UP (1ull << 34)

static uint64_t measure_hpet(void)
{
    volatile uint64_t *h = vm_map_mmio(acpi_hpet, PAGE, PTE_UC);
    uint64_t fs = h[0] >> 32; /* femtoseconds a tick */
    if (!fs || fs > 100000000) return 0;
    h[2] |= 1; /* run */
    uint32_t want = (uint32_t)(20000000000000ull / fs), c0 = (uint32_t)h[30], c1; /* 20 ms; 32 bits of counter always exist */
    uint64_t t0 = rdtsc(), t1;
    do c1 = (uint32_t)h[30], t1 = rdtsc();
    while (c1 - c0 < want && t1 - t0 < GIVE_UP);
    if (c1 - c0 < want) return 0;
    return (t1 - t0) * 1000000000 / ((uint64_t)(c1 - c0) * fs / 1000000);
}
static uint64_t measure_pmtmr(void)
{
    uint32_t mask = acpi_pmtmr32 ? 0xffffffff : 0xffffff, c0 = inl((uint16_t)acpi_pmtmr), c1;
    uint64_t t0 = rdtsc(), t1;
    do c1 = inl((uint16_t)acpi_pmtmr), t1 = rdtsc();
    while (((c1 - c0) & mask) < 3579545 / 50 && t1 - t0 < GIVE_UP);
    if (((c1 - c0) & mask) < 3579545 / 50) return 0;
    return (t1 - t0) * 3579545 / ((c1 - c0) & mask);
}
/* The PC's oldest timer, 1193182 Hz: its third counter, which drives nothing but the speaker we keep off. It counts
   down from 0xffff once (55 ms), and is read as the others are, beside the TSC. */
static uint16_t pit_read(void)
{
    outb(0x43, 0x80); /* latch counter 2 */
    uint8_t lo = inb(0x42);
    return (uint16_t)(lo | inb(0x42) << 8);
}
static uint64_t measure_pit(void)
{
    enum { WANT = 23864 }; /* 20 ms */
    outb(0x61, (uint8_t)((inb(0x61) & ~3u) | 1)); /* gate on, speaker off */
    outb(0x43, 0xb0);                          /* counter 2, both bytes, mode 0: down once from what is written next */
    outb(0x42, 0xff), outb(0x42, 0xff);
    uint16_t c0 = pit_read(), c1 = c0;
    uint64_t t0 = rdtsc(), t1 = t0;
    for (uint64_t start = t0; c0 > 0xff00 && t0 - start < GIVE_UP;) c0 = c1 = pit_read(), t0 = t1 = rdtsc(); /* until what we wrote is what counts */
    while (c1 <= c0 && c0 - c1 < WANT && t1 - t0 < GIVE_UP) c1 = pit_read(), t1 = rdtsc();
    outb(0x61, (uint8_t)(inb(0x61) & ~3u));
    return c1 < c0 && c0 - c1 >= WANT ? (t1 - t0) * 1193182 / (c0 - c1) : 0;
}

/* The date, from the clock that runs on the board's battery: taken once, as UTC. A machine without one answers all ones. */
static uint8_t cmos(uint8_t i)
{
    outb(0x70, i);
    return inb(0x71);
}
static void date_init(void)
{
    static const uint8_t regs[6] = {0, 2, 4, 7, 8, 9}; /* second, minute, hour, day, month, year */
    uint32_t v[6], was[6] = {0};
    bool same = false;
    for (int tries = 0; tries < 10 && !same; tries++) { /* read until twice the same, and never while it is being set forward */
        for (uint64_t end = now_ns() + 10000000; (cmos(0x0a) & 0x80) && now_ns() < end;) cpu_relax();
        for (int i = 0; i < 6; i++) v[i] = cmos(regs[i]);
        same = !memcmp(v, was, sizeof v);
        memcpy(was, v, sizeof v);
    }
    uint8_t how = cmos(0x0b);
    bool pm = !(how & 2) && (v[2] & 0x80);
    v[2] &= 0x7f;
    for (int i = 0; i < 6 && !(how & 4); i++) v[i] = (v[i] >> 4) * 10 + (v[i] & 15);
    if (!(how & 2)) v[2] = v[2] % 12 + (pm ? 12 : 0);
    if (!same || v[0] > 59 || v[1] > 59 || v[2] > 23 || !v[3] || v[3] > 31 || !v[4] || v[4] > 12 || v[5] > 99 || v[5] < 25) {
        kprintf("time: no date\n");
        return;
    }
    uint32_t y = 2000 + v[5] - (v[4] < 3), m = (v[4] + 9) % 12; /* the year from March on: a leap day is its last */
    uint64_t days = 365ull * y + y / 4 - y / 100 + y / 400 + (153 * m + 2) / 5 + v[3] - 1 - 719468;
    wall_base = (days * 86400 + v[2] * 3600 + v[1] * 60 + v[0]) * 1000000000 - now_ns();
    kprintf("time: %u-%02u-%02u %02u:%02u:%02u UTC\n", 2000 + v[5], v[4], v[3], v[2], v[1], v[0]);
}

/* The rate by the first way that gives one; clock=cpuid|hpet|pmtmr|pit on the command line asks for one way only. The
   processor's own word is exact where it gives it whole (leaf 0x15). Its nominal frequency (leaf 0x16) is a label, good
   to a percent or so, and comes last. */
void time_init(void)
{
    uint32_t r[4];
    const char *how = "CPUID", *only = cmdline_get("clock");
#define TRY(name) (!tsc_hz && (!only || !strcmp(only, name)))
    cpuid(0, 0, r);
    uint32_t max = r[0];
    if (TRY("cpuid") && max >= 0x15) {
        cpuid(0x15, 0, r);
        if (r[0] && r[1] && r[2]) tsc_hz = (uint64_t)r[2] * r[1] / r[0];
    }
    if (TRY("cpuid") && (cpu_features & CPU_HYPERVISOR)) { /* the leaf KVM and VMware give the rate in, in kHz */
        cpuid(0x40000000, 0, r);
        if (r[0] >= 0x40000010) {
            cpuid(0x40000010, 0, r);
            tsc_hz = (uint64_t)r[0] * 1000;
        }
    }
    if (TRY("hpet") && acpi_hpet && (tsc_hz = measure_hpet())) how = "HPET";
    if (TRY("pmtmr") && acpi_pmtmr && (tsc_hz = measure_pmtmr())) how = "PM timer";
    if (TRY("pit") && (tsc_hz = measure_pit())) how = "PIT";
    if (TRY("cpuid") && max >= 0x16) {
        cpuid(0x16, 0, r);
        tsc_hz = (uint64_t)(r[0] & 0xffff) * 1000000, how = "the processor's nominal frequency";
    }
    if (!tsc_hz) panic("no way to learn the TSC's rate%s", only ? " (clock= names a way this machine does not have)" : "");
    time_rate();
    kprintf("time: TSC %lu.%03lu MHz (%s)%s\n", tsc_hz / 1000000, tsc_hz / 1000 % 1000, how,
            cpu_features & CPU_INVTSC ? "" : ", not marked invariant");
    date_init();
}
#endif
void time_rate(void) { ns_per_tick = ratio32(1000000000, tsc_hz), ticks_per_ns = ratio32(tsc_hz, 1000000000); }

uint64_t now_ns(void) { return (uint64_t)((unsigned __int128)(rdtsc() - tsc_boot) * ns_per_tick >> 32); }
uint64_t wall_ns(void) { return wall_base + now_ns(); }
static uint64_t *told; /* the page that programs read the clock's numbers from (vdso_image.S) */
static Spin tellers;
void time_tell(uint64_t *page) { page[0] = wall_base, page[1] = tsc_boot, page[2] = ns_per_tick, told = page; }
void time_more(uint64_t *page, int64_t mono, int64_t boot) /* (page[511]: the next such) */
{
    uint64_t f = spin_lock(&tellers);
    memcpy(page, told, 3 * sizeof *page), page[3] = (uint64_t)mono, page[4] = (uint64_t)boot;
    page[511] = told[511], told[511] = (uint64_t)page;
    spin_unlock(&tellers, f);
}
void time_less(uint64_t *page)
{
    uint64_t f = spin_lock(&tellers), *at = told;
    while (at[511] != (uint64_t)page) at = (uint64_t *)at[511];
    at[511] = page[511];
    spin_unlock(&tellers, f);
}
void wall_set(uint64_t base)
{
    uint64_t f = spin_lock(&tellers);
    wall_base = base;
    for (uint64_t *at = told; at; at = (uint64_t *)at[511]) *(volatile uint64_t *)at = base;
    spin_unlock(&tellers, f);
}
uint64_t ns_to_tsc(uint64_t ns) { return tsc_boot + (uint64_t)((unsigned __int128)ns * ticks_per_ns >> 32); }
void udelay(uint64_t us)
{
    uint64_t end = rdtsc() + us * tsc_hz / 1000000;
    while (rdtsc() < end) cpu_relax();
}
