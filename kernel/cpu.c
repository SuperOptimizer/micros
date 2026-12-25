/* Per-processor state: its Cpu, segments, task state segment and control registers. */
#include "k.h"

Cpu *cpus[MAX_CPUS];
int ncpu;
uint32_t cpu_features;
uint32_t xsave_size, mxcsr_mask;
uint64_t xsave_features;
void syscall_entry(void);

#define IST_SIZE (16 * KiB)
static Cpu cpu0; /* the boot processor's: needed before there is an allocator */
alignas(16) static uint8_t ist0[4][IST_SIZE];

typedef struct [[gnu::packed]] {
    uint16_t limit;
    uint64_t base;
} Dtr;

/* The boot processor's is made first, before any memory allocator: its interrupt stacks are static. */
Cpu *cpu_alloc(uint32_t apic_id)
{
    Cpu *c = ncpu ? kzalloc(sizeof *c) : &cpu0;
    if (!c || ncpu == MAX_CPUS) return nullptr;
    c->self = c, c->id = (uint32_t)ncpu, c->apic_id = apic_id;
    for (int i = 0; i < 4; i++) /* NMI, double fault, machine check, debug: stacks of their own, whatever state the thread's is in */
        c->tss.ist[i] = (uint64_t)(ncpu ? vm_alloc_stack(IST_SIZE) : ist0[i]) + IST_SIZE;
    cpus[ncpu++] = c;
    return c;
}

void cpu_init(Cpu *c)
{
    uint32_t r[4];
    uint64_t tss = (uint64_t)&c->tss;
    c->gdt[1] = 0x00af9a000000ffff; /* 0x08 kernel code */
    c->gdt[2] = 0x00cf92000000ffff; /* 0x10 kernel data */
    c->gdt[3] = 0x00cff2000000ffff; /* 0x18 user data: this order is what syscall/sysret want */
    c->gdt[4] = 0x00affa000000ffff; /* 0x20 user code */
    c->gdt[5] = 0x0000890000000067 | (tss & 0xffffff) << 16 | (tss >> 24 & 0xff) << 56; /* 0x28 the TSS, two slots */
    c->gdt[6] = tss >> 32;
    c->tss.iomap = sizeof(Tss);
    Dtr g = {sizeof c->gdt - 1, (uint64_t)c->gdt};
    __asm__ volatile("lgdt %0\n\t"
                     "mov $0x10, %%eax\n\t"
                     "mov %%eax, %%ds\n\t"
                     "mov %%eax, %%es\n\t"
                     "mov %%eax, %%ss\n\t"
                     "xor %%eax, %%eax\n\t"
                     "mov %%eax, %%fs\n\t"
                     "mov %%eax, %%gs\n\t"
                     "pushq $0x08\n\t"
                     "lea 1f(%%rip), %%rax\n\t"
                     "pushq %%rax\n\t"
                     "lretq\n"
                     "1:\tmov $0x28, %%eax\n\t"
                     "ltr %%ax"
                     : : "m"(g) : "rax", "memory");
    wrmsr(MSR_GS_BASE, (uint64_t)c); /* after gs is loaded: loading it clears the base */
    wrmsr(MSR_KERNEL_GS_BASE, 0);
    trap_load();

    if (c->id == 0) {
        cpuid(1, 0, r);
        if (r[2] >> 21 & 1) cpu_features |= CPU_X2APIC;
        if (r[2] >> 24 & 1) cpu_features |= CPU_TSC_DEADLINE;
        if (r[2] >> 30 & 1) cpu_features |= CPU_RDRAND;
        if (r[2] >> 31 & 1) cpu_features |= CPU_HYPERVISOR;
        cpuid(0x80000007, 0, r);
        if (r[3] >> 8 & 1) cpu_features |= CPU_INVTSC;
    }
    wrcr0((rdcr0() & ~(1ull << 2 | 1ull << 3 | 1ull << 29 | 1ull << 30)) | 1 << 1 | 1 << 5 | 1 << 16); /* FPU on, caches on, WP */
    uint64_t cr4 = rdcr4() | 1 << 7 /* PGE */ | 1 << 9 | 1 << 10 /* SSE */ | 1 << 18 /* XSAVE */;
    cpuid(1, 0, r);
    if (r[3] >> 7 & 1) cr4 |= 1 << 6; /* machine checks as exceptions: a report (trap.c), where without it the machine just resets */
    cpuid(7, 0, r);
    /* The TSC as the hardware counts it, on every processor: firmware that set one processor's counter left it apart
       from the others, and this register holds by how much. */
    if ((r[1] >> 1 & 1) && rdmsr(MSR_TSC_ADJUST)) {
        kprintf("cpu%u: firmware had moved its TSC by %ld; put back\n", c->id, (int64_t)rdmsr(MSR_TSC_ADJUST));
        wrmsr(MSR_TSC_ADJUST, 0);
        if (c->id == 0) tsc_boot = rdtsc();
    }
    if (r[1] & 1) cr4 |= 1 << 16;      /* FSGSBASE */
    if (r[1] >> 7 & 1) cr4 |= 1 << 20; /* SMEP */
    if (r[2] >> 2 & 1) cr4 |= 1 << 11; /* UMIP */
    wrmsr(MSR_EFER, rdmsr(MSR_EFER) | 1 << 11 /* NX */ | 1 /* syscall */);
    wrmsr(MSR_PAT, 0x0007040600070106); /* the default, with entry 1 write-combining in place of write-through */
    wrcr4(cr4 & ~(1ull << 7));          /* PGE off and on: every TLB entry gone, so the new PAT holds */
    wrcr4(cr4);
    cpuid(0xd, 0, r);
    xsave_features = (r[0] | (uint64_t)r[3] << 32) & 0xe7; /* x87, SSE, AVX and AVX-512 state, where the processor has them */
    xsetbv(0, xsave_features);
    cpuid(0xd, 0, r);
    xsave_size = r[1]; /* for what is enabled now */
    if (c->id == 0) {
        static uint8_t fx[512] __attribute__((aligned(16)));
        __asm__ volatile("fxsave64 %0" : "=m"(fx));
        memcpy(&mxcsr_mask, fx + 28, 4);
        if (!mxcsr_mask) mxcsr_mask = 0xffbf;
    }
    /* system calls: `syscall` to syscall_entry with our segments; `sysret`'s are 0x18 and 0x20, the user ones above */
    wrmsr(MSR_STAR, (uint64_t)0x10 << 48 | (uint64_t)0x08 << 32);
    wrmsr(MSR_LSTAR, (uint64_t)syscall_entry);
    wrmsr(MSR_FMASK, 0x47700); /* on entry: interrupts, direction, trap, nested task, alignment check and IOPL off */
}
