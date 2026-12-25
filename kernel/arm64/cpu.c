/* Per-processor state, exceptions, page-table entries: what cpu.c and the first half of trap.c are on x86-64. */
#include "../k.h"

Cpu *cpus[MAX_CPUS];
int ncpu;
uint32_t cpu_features;
uint32_t xsave_size = 32 * 16 + 16, mxcsr_mask;
uint64_t xsave_features;
static Cpu cpu0;
extern const uint16_t arm_calls[];
extern const uint32_t arm_ncalls;

Cpu *cpu_alloc(uint32_t id)
{
    Cpu *c = ncpu ? kzalloc(sizeof *c) : &cpu0;
    if (!c || ncpu == MAX_CPUS) return nullptr;
    c->self = c, c->id = (uint32_t)ncpu, c->apic_id = id;
    cpus[ncpu++] = c;
    return c;
}
uint32_t arm_midr[MAX_CPUS]; /* what each of them is */
void cpu_init(Cpu *c)
{
    arm_midr[c->id] = (uint32_t)SYSREG_RD("midr_el1");
    SYSREG_WR("tpidr_el1", c);
    SYSREG_WR("cpacr_el1", 3 << 20); /* the vector registers: for programs, and for our saving them */
    SYSREG_WR("cntkctl_el1", 2);     /* programs may read the virtual counter */
    SYSREG_WR("mdscr_el1", 0);
    SYSREG_WR("tpidr_el0", 0);
    SYSREG_WR("tpidrro_el0", 0);
    isb();
    if (c->id == 0 && board.emulated) cpu_features |= CPU_HYPERVISOR;
}
uint32_t arm_hwcap(void) /* what programs may look for, as Linux says it: fp asimd aes pmull sha1 sha2 crc32 atomics fphp asimdhp asimdrdm lrcpc asimddp */
{
    const uint64_t i = SYSREG_RD("id_aa64isar0_el1"), p = SYSREG_RD("id_aa64pfr0_el1"), i1 = SYSREG_RD("id_aa64isar1_el1");
#define HAS(r, at, n) (((r) >> (at) & 15) >= (n))
    return 3u | (HAS(i, 4, 1) ? 1u << 3 : 0) | (HAS(i, 4, 2) ? 1u << 4 : 0) | (HAS(i, 8, 1) ? 1u << 5 : 0) | (HAS(i, 12, 1) ? 1u << 6 : 0) |
           (HAS(i, 16, 1) ? 1u << 7 : 0) | (HAS(i, 20, 2) ? 1u << 8 : 0) | ((p >> 16 & 15) == 1 ? 1u << 9 : 0) | ((p >> 20 & 15) == 1 ? 1u << 10 : 0) |
           (HAS(i, 28, 1) ? 1u << 12 : 0) | (HAS(i1, 20, 1) ? 1u << 15 : 0) | (HAS(i, 44, 1) ? 1u << 20 : 0);
}
void trap_init(void) { trap_common_init(); }

void emu_leave(int code) /* semihosting: QEMU's -semihosting */
{
    const uint64_t why[2] = {0x20026, (uint64_t)code};
    register uint64_t x0 __asm__("x0") = 0x20, x1 __asm__("x1") = (uint64_t)why;
    __asm__ volatile("hlt #0xf000" : "+r"(x0) : "r"(x1) : "memory");
    for (;;) cpu_halt();
}
uint64_t psci(uint64_t fn, uint64_t a, uint64_t b, uint64_t c)
{
    register uint64_t x0 __asm__("x0") = fn, x1 __asm__("x1") = a, x2 __asm__("x2") = b, x3 __asm__("x3") = c;
#define GONE "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory"
    if (board.psci_smc) __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) : : GONE);
    else __asm__ volatile("hvc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) : : GONE);
    return x0;
}

/* ---- page tables ---- */

void code_sync(const void *p, uint64_t n)
{
    const uint64_t ctr = SYSREG_RD("ctr_el0"), d = 4ull << (ctr >> 16 & 15), i = 4ull << (ctr & 15), a = (uint64_t)p;
    if (!(ctr >> 28 & 1))
        for (uint64_t x = DOWN(a, d); x < a + n; x += d) __asm__ volatile("dc cvau, %0" : : "r"(x));
    __asm__ volatile("dsb ish");
    if (!(ctr >> 29 & 1)) {
        if (n > 64 * KiB) __asm__ volatile("ic ialluis");
        else
            for (uint64_t x = DOWN(a, i); x < a + n; x += i) __asm__ volatile("ic ivau, %0" : : "r"(x));
    }
    __asm__ volatile("dsb ish; isb");
}
/* An entry into the tables, which other processors may be reading. One that is there becomes another page, or a page of another size, only by way of none at
   all, known to all of them: with both in their caches they may do anything. (Who touches it in between faults, and waits for vm.c's lock.) */
void pte_put(uint64_t *e, uint64_t v)
{
    const uint64_t h = pte_hw(v), was = *(volatile uint64_t *)e, page = 0x0000fffffffff000ull;
    if ((was & 1) && (h & 1) && ((was ^ h) & (page | HW_TABLE | 0x1c))) {
        *(volatile uint64_t *)e = 0;
        __asm__ volatile("dsb ishst; tlbi vmalle1is; dsb ish; isb" : : : "memory");
    }
    if ((h & 1) && (h & HW_USER) && !(h & HW_UXN) && (!(was & 1) || (was & HW_UXN) || ((was ^ h) & page))) /* (a table looks the same here; it does no harm) */
        code_sync(P2V(h & page), h & HW_TABLE ? PAGE : 2 * MiB);
    *(volatile uint64_t *)e = h;
    __asm__ volatile("dsb ishst; isb" : : : "memory");
}

/* ---- exceptions ---- */

static const char *const names[32] = {[1] = "debug", [3] = "breakpoint", [6] = "invalid instruction", [14] = "page fault", [17] = "misaligned", [18] = "system error", [19] = "floating point"};
void exception(Frame *f)
{
    panic_enter();
    kprintf("\npanic: %s (syndrome %lx) at %lx on cpu%u", names[f->vec] ? names[f->vec] : "exception", SYSREG_RD("esr_el1"), f->rip, this_cpu() ? this_cpu()->id : 0);
    if (f->vec == 14 || f->vec == 17) kprintf(", address %lx", rdcr2());
    kprintf("\n");
    for (int i = 0; i < 31; i++) kprintf(" x%d%s %016lx%s", i, i < 10 ? " " : "", f->x[i], i % 4 == 3 ? "\n" : "");
    kprintf(" sp  %016lx\n pstate %lx ttbr0 %lx ttbr1 %lx lr %lx\n", f->rsp, f->pstate, SYSREG_RD("ttbr0_el1"), rdcr3(), f->x[30]);
    backtrace(f->x[29]);
    panic_exit();
}
/* What came, in x86-64's terms, which is how proc.c knows them */
static void sort(Frame *f)
{
    const uint64_t esr = SYSREG_RD("esr_el1"), ec = esr >> 26 & 63, st = esr & 63;
    f->err = 0;
    switch (ec) {
    case 0x20: case 0x21: case 0x24: case 0x25:
        if (st == 0x21) { f->vec = 17; break; }
        if (st >= 0x10) { f->vec = 18; break; } /* the memory itself did not answer */
        f->vec = 14;
        f->err = (st >= 0xc) | (ec >= 0x24 && (esr & 0x40) && !(esr & 0x100) ? 2 : 0) | (f->cs ? 4 : 0) | (ec < 0x24 ? 16 : 0);
        /* x86-64 forgets a translation that faulted; here one that has been given more rights since would be used, and fault, for ever */
        if (st >= 8) invlpg(rdcr2());
        break;
    case 0x22: case 0x26: f->vec = 17; break;
    case 0x2c: f->vec = 19; break;
    case 0x3c: f->vec = 3; break;
    case 0x30: case 0x31: case 0x32: case 0x33: case 0x34: case 0x35: f->vec = 1; break;
    default: f->vec = 6;
    }
}
static void enter(Frame *f, uint64_t kind, bool user)
{
    f->cs = user ? 3 : 0, f->rflags = f->pstate & 0x80 ? 0 : RFLAGS_IF, f->x0_set = true, f->ss = 0;
    switch (kind) {
    case 0: sort(f); break;
    case 1:
        if (!gic_take(f)) return;
        break;
    default: f->vec = 18, f->err = kind; exception(f);
    }
    trap(f);
}
void arm_trap_kernel(Frame *f, uint64_t kind) { enter(f, kind, false); }
void arm_trap_user(Frame *f, uint64_t kind)
{
    if (kind || (SYSREG_RD("esr_el1") >> 26 & 63) != 0x15) return enter(f, kind, true);
    f->cs = 3, f->rflags = RFLAGS_IF, f->vec = f->err = f->ss = 0;
    f->rax = f->x[8] < arm_ncalls ? arm_calls[f->x[8]] : 0xffff, f->x0_set = false; /* syscalls.c: the number it has on x86-64 */
    syscall(f);
    irq_off();
    if (!f->x0_set) f->x[0] = f->rax, f->x0_set = true;
}
[[noreturn]] void user_go(Frame *top);
void user_enter(Frame *f)
{
    Frame *top = this_thread()->uf;
    if (!f->x0_set) f->x[0] = f->rax, f->x0_set = true;
    *top = *f;
    user_go(top);
}
