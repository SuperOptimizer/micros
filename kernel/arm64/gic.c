/* The interrupt controller (Arm's GICv3), each processor's timer, and one processor's word to another: apic.c for AArch64, under its names. An interrupt is
   answered for as soon as it is taken: until its handler is through none comes, and one that is still wanted then comes again. */
#include "../k.h"

enum { SGI_RESCHED = 1, SGI_CALL, SGI_HALT, TIMER = 27 /* the virtual one's */, LINES = 1020 };
static volatile uint32_t *gicd;
static volatile uint8_t *gicr; /* all processors' */
static uint8_t vec_of[LINES];
static Spin lock;

static void d_wait(void)
{
    while (gicd[0] >> 31) cpu_relax();
}
uint32_t lapic_id(void) { return SYSREG_RD("mpidr_el1") & 0xffffff; }
void lapic_eoi(void) {}
static uint64_t sgi(uint32_t vec) { return (uint64_t)(vec == VEC_RESCHED ? SGI_RESCHED : vec == VEC_CALL ? SGI_CALL : SGI_HALT) << 24; }
void lapic_ipi(uint32_t id, uint32_t vec)
{
    dsb(); /* what it is to see is there */
    SYSREG_WR("S3_0_C12_C11_5", sgi(vec) | (uint64_t)(id >> 16 & 0xff) << 32 | (uint64_t)(id >> 8 & 0xff) << 16 | 1ull << (id & 15)); /* ICC_SGI1R_EL1 */
    isb();
}
void lapic_ipi_others(uint32_t vec)
{
    dsb();
    SYSREG_WR("S3_0_C12_C11_5", sgi(vec) | 1ull << 40);
    isb();
}

void apic_init_cpu(void)
{
    const uint32_t me = lapic_id();
    volatile uint8_t *r = gicr;
    for (uint64_t off = 0;; ) { /* this processor's part, among all of them */
        const uint64_t type = *(volatile uint64_t *)(gicr + off + 8);
        if ((type >> 32 & 0xffffff) == me) { r = gicr + off; break; }
        off += type & 2 ? 0x40000 : 0x20000;
        if ((type >> 4 & 1) || off >= board.gicr_size) panic("gic: nothing there for processor %x", me);
    }
    volatile uint32_t *w = (volatile uint32_t *)(r + 0x14), *s = (volatile uint32_t *)(r + 0x10000);
    *w &= ~2u; /* awake */
    while (*w & 4) cpu_relax();
    s[0x180 / 4] = ~0u;              /* none of its own 32 on */
    s[0x80 / 4] = ~0u;               /* all of the kind that comes to us */
    for (int i = 0; i < 8; i++) s[0x400 / 4 + i] = 0xa0a0a0a0;
    while (*(volatile uint32_t *)r >> 3 & 1) cpu_relax();
    s[0x100 / 4] = 1u << TIMER | 1u << SGI_RESCHED | 1u << SGI_CALL | 1u << SGI_HALT;
    SYSREG_WR("S3_0_C12_C12_5", SYSREG_RD("S3_0_C12_C12_5") | 1); /* ICC_SRE_EL1: by registers */
    isb();
    SYSREG_WR("S3_0_C4_C6_0", 0xf0);  /* ICC_PMR_EL1: all priorities */
    SYSREG_WR("S3_0_C12_C12_3", 0);   /* ICC_BPR1_EL1 */
    SYSREG_WR("S3_0_C12_C12_4", 0);   /* ICC_CTLR_EL1: answered in one step */
    SYSREG_WR("S3_0_C12_C12_7", 1);   /* ICC_IGRPEN1_EL1 */
    SYSREG_WR("cntv_ctl_el0", 0);
    isb();
    this_cpu()->apic_id = me;
}
void apic_init(void)
{
    if (!board.gicd) panic("no interrupt controller that we know");
    gicd = vm_map_mmio(board.gicd, 0x10000, PTE_UC), gicr = vm_map_mmio(board.gicr, board.gicr_size, PTE_UC);
    gicd[0] = 0;
    d_wait();
    const uint32_t n = MIN(((gicd[1] & 31) + 1) * 32, (uint32_t)LINES);
    for (uint32_t i = 32; i < n; i += 32) gicd[0x180 / 4 + i / 32] = ~0u, gicd[0x80 / 4 + i / 32] = ~0u;
    for (uint32_t i = 32; i < n; i += 4) gicd[0x400 / 4 + i / 4] = 0xa0a0a0a0;
    d_wait();
    gicd[0] = 0x13; /* on, by processors' numbers */
    d_wait();
    vec_of[TIMER] = VEC_TIMER, vec_of[SGI_RESCHED] = VEC_RESCHED, vec_of[SGI_CALL] = VEC_CALL, vec_of[SGI_HALT] = VEC_HALT;
    apic_init_cpu();
    kprintf("gic: version 3, %u lines, processor %x\n", n, this_cpu()->apic_id);
}
void gic_route(uint32_t id, int vec, uint32_t cpu, bool edge)
{
    uint64_t f = spin_lock(&lock);
    vec_of[id] = (uint8_t)vec;
    const uint32_t shift = id % 16 * 2;
    gicd[0xc00 / 4 + id / 16] = (gicd[0xc00 / 4 + id / 16] & ~(3u << shift)) | (edge ? 2u : 0) << shift;
    *(volatile uint64_t *)((volatile uint8_t *)gicd + 0x6000 + 8 * id) = cpu;
    gicd[0x100 / 4 + id / 32] = 1u << id % 32;
    d_wait();
    spin_unlock(&lock, f);
}
void gic_unroute(uint32_t id)
{
    gicd[0x180 / 4 + id / 32] = 1u << id % 32;
    d_wait();
    vec_of[id] = 0;
}
bool gic_take(Frame *f)
{
    const uint32_t id = SYSREG_RD("S3_0_C12_C12_0") & 0xffffff; /* ICC_IAR1_EL1 */
    dsb();
    if (id >= LINES) return false;
    if (id == TIMER) SYSREG_WR("cntv_ctl_el0", 0); /* it has said it, and would go on */
    SYSREG_WR("S3_0_C12_C12_1", id); /* ICC_EOIR1_EL1 */
    isb();
    f->vec = vec_of[id], f->err = id;
    if (f->vec) return true;
    kprintf("gic: interrupt %u is nobody's: off\n", id);
    if (id >= 32) gic_unroute(id);
    return false;
}

void lapic_timer_calibrate(void) {}
void lapic_timer_arm(uint64_t deadline_ns)
{
    if (deadline_ns) SYSREG_WR("cntv_cval_el0", ns_to_tsc(deadline_ns));
    SYSREG_WR("cntv_ctl_el0", deadline_ns ? 1 : 0);
    isb();
}
