/* Off, and again: what ACPI lets a kernel do without an interpreter for its byte code. The registers are in the FADT.
   The one value that is not, the number that means "off" to this board, is a constant in the byte code under the name
   _S5_, and is read out of it by looking for that name. The power button sets a bit that is looked at four times a
   second: on a machine with no keyboard it is the one thing a person can press. */
#include "fs.h"

static uint16_t pm1a_evt, pm1a_en, pm1a_cnt, pm1b_cnt, slp_a, slp_b; /* pm1a_evt: the status half; pm1a_en: the enable half */
static bool can_off, reset_reg;
static uint8_t reset_space, reset_value;
static uint64_t reset_addr;
#define SCI_EN  1u
#define SLP_EN  (1u << 13)
#define SLP_TYP (7u << 10)
#define PWRBTN  (1u << 8)

/* Name(_S5_, Package() {a, b, ...}): a and b go to the two control registers. */
static bool s5(Sdt *t)
{
    const uint8_t *p = (const uint8_t *)t, *end = p + t->len;
    for (const uint8_t *q = p + sizeof *t + 1; q + 6 <= end; q++) { /* (a table may end with it, and hold little else) */
        if (memcmp(q, "_S5_", 4) || q[4] != 0x12) continue;                /* the name, then a package */
        if (q[-1] != 0x08 && !(q[-1] == '\\' && q[-2] == 0x08)) continue;  /* in a Name(), not a mention of it */
        const uint8_t *e = q + 5;
        e += (*e >> 6) + 1; /* the package's length, itself one to four bytes */
        if (e >= end || *e++ < 2) continue;
        uint16_t v[2];
        bool ok = true;
        for (int i = 0; i < 2 && ok; i++) {
            if (e + 1 < end && *e == 0x0a)
                v[i] = e[1], e += 2; /* a byte */
            else if (e < end && *e <= 1)
                v[i] = *e++; /* Zero, One */
            else
                ok = false;
        }
        if (!ok) continue;
        slp_a = v[0] & 7, slp_b = v[1] & 7;
        return true;
    }
    return false;
}

static void stop_the_rest(void)
{
    usb_shutdown();
    nvme_shutdown();
    net_shutdown();
    irq_off();
    if (ncpu > 1) lapic_ipi_others(VEC_HALT);
}
void poweroff(void)
{
    vt_turn(0), fs_sync(), vols_trim(), vols_rest();
    kprintf("power: off\n");
    stop_the_rest();
    if (can_off) {
        outw(pm1a_cnt, (uint16_t)((inw(pm1a_cnt) & ~(SLP_TYP | SLP_EN)) | slp_a << 10 | SLP_EN));
        if (pm1b_cnt) outw(pm1b_cnt, (uint16_t)((inw(pm1b_cnt) & ~(SLP_TYP | SLP_EN)) | slp_b << 10 | SLP_EN));
        udelay(3000000);
    }
    kprintf("power: still on. Nothing is running and no disk is being written: it can be switched off by hand.\n");
    for (;;) cpu_halt();
}
void reboot(void)
{
    vt_turn(0), fs_sync(), vols_trim(), vols_rest();
    kprintf("power: starting again\n");
    stop_the_rest();
    if (reset_reg) { /* the way the board names */
        if (reset_space == 1)
            outb((uint16_t)reset_addr, reset_value);
        else
            *(volatile uint8_t *)phys_ptr(reset_addr, 1) = reset_value;
        udelay(1000000);
    }
    outb(0xcf9, 2), udelay(50), outb(0xcf9, 6); /* the chipset's reset register, where most have one */
    udelay(1000000);
    outb(0x64, 0xfe); /* the keyboard controller's reset line */
    udelay(1000000);
    struct [[gnu::packed]] {
        uint16_t limit;
        uint64_t base;
    } none = {0, 0};
    __asm__ volatile("lidt %0\n\tint3" : : "m"(none)); /* a fault with no way to report it: the processor resets */
    for (;;) cpu_halt();
}

static void button(void *)
{
    outw(pm1a_evt, PWRBTN); /* a press from before we looked, the one that turned the machine on for one, is not ours */
    /* Enabled as an event too: hardware sets the status bit either way, but an emulator may only when asked to
       interrupt. The interrupt itself (the SCI) stays masked at the I/O APIC, as everything there is. */
    outw(pm1a_en, (uint16_t)(inw(pm1a_en) | PWRBTN));
    for (;;) {
        thread_sleep(250000000);
        if (!(inw(pm1a_evt) & PWRBTN)) continue;
        outw(pm1a_evt, PWRBTN);
        kprintf("power: the power button\n");
        poweroff();
    }
}

void power_init(void)
{
    Sdt *f = acpi_find("FACP");
    if (!f || f->len < 116) return;
    const uint8_t *p = (const uint8_t *)f;
    uint32_t smi_cmd, flags, dsdt32;
    uint64_t dsdt = 0;
    uint16_t b16;
    memcpy(&smi_cmd, p + 48, 4), memcpy(&flags, p + 112, 4), memcpy(&dsdt32, p + 40, 4);
    memcpy(&b16, p + 56, 2), pm1a_evt = b16, pm1a_en = (uint16_t)(b16 + p[88] / 2);
    memcpy(&b16, p + 64, 2), pm1a_cnt = b16;
    memcpy(&b16, p + 68, 2), pm1b_cnt = b16;
    if (f->len >= 148) memcpy(&dsdt, p + 140, 8);
    if (!dsdt) dsdt = dsdt32;
    if (f->len >= 129 && (flags >> 10 & 1) && p[116] <= 1) { /* a reset register, in memory or at a port */
        reset_space = p[116], reset_value = p[128];
        memcpy(&reset_addr, p + 120, 8);
        reset_reg = reset_addr;
    }
    /* ACPI mode, if firmware left the machine in its own: until then the button and the sleep registers are its. */
    bool was = !pm1a_cnt || (inw(pm1a_cnt) & SCI_EN);
    if (!was && smi_cmd && p[52]) {
        outb((uint16_t)smi_cmd, p[52]);
        for (uint64_t end = now_ns() + 3000000000; !(inw(pm1a_cnt) & SCI_EN) && now_ns() < end;) cpu_relax();
    }
    if (pm1a_cnt && dsdt) {
        can_off = s5(acpi_table(dsdt));
        for (int i = 0; !can_off && acpi_nth(i); i++)
            if (!memcmp(acpi_nth(i)->sig, "SSDT", 4)) can_off = s5(acpi_nth(i));
    }
    bool btn = pm1a_evt && p[88] >= 4 && !(flags >> 4 & 1) && (inw(pm1a_cnt) & SCI_EN); /* a power button of the fixed kind */
    if (btn) thread_spawn(button, nullptr, "power", -1);
    kprintf("power: %s%s%s%s\n", can_off ? "can turn the machine off" : "no way to turn the machine off found",
            btn ? ", the power button does" : "", reset_reg ? ", reset register" : "", was ? "" : ", ACPI mode turned on");
}
