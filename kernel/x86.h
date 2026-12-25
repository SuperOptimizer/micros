/* x86-64: the instructions C cannot say. All the kernel's inline assembly is here (and in cpu.c's segment reload). */
#ifndef X86_H
#define X86_H

#define MSR_APIC_BASE      0x1b
#define MSR_TSC_ADJUST     0x3b
#define MSR_MCG_CAP        0x179
#define MSR_MCG_STATUS     0x17a
#define MSR_MC0_STATUS     0x401 /* a bank's four registers are 4 apart */
#define MSR_PAT            0x277
#define MSR_TSC_DEADLINE   0x6e0
#define MSR_X2APIC         0x800
#define MSR_EFER           0xc0000080
#define MSR_STAR           0xc0000081
#define MSR_LSTAR          0xc0000082
#define MSR_FMASK          0xc0000084
#define MSR_FS_BASE        0xc0000100
#define MSR_GS_BASE        0xc0000101
#define MSR_KERNEL_GS_BASE 0xc0000102

#define RFLAGS_IF 0x200ull

static inline void outb(uint16_t p, uint8_t v) { __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(p)); }
static inline void outw(uint16_t p, uint16_t v) { __asm__ volatile("outw %0, %1" : : "a"(v), "Nd"(p)); }
static inline void outl(uint16_t p, uint32_t v) { __asm__ volatile("outl %0, %1" : : "a"(v), "Nd"(p)); }
static inline uint8_t inb(uint16_t p)
{
    uint8_t v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(p));
    return v;
}
static inline uint16_t inw(uint16_t p)
{
    uint16_t v;
    __asm__ volatile("inw %1, %0" : "=a"(v) : "Nd"(p));
    return v;
}
static inline uint32_t inl(uint16_t p)
{
    uint32_t v;
    __asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"(p));
    return v;
}

static inline uint64_t rdmsr(uint32_t m)
{
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(m));
    return (uint64_t)hi << 32 | lo;
}
static inline void wrmsr(uint32_t m, uint64_t v)
{
    __asm__ volatile("wrmsr" : : "c"(m), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
}
static inline void cpuid(uint32_t leaf, uint32_t sub, uint32_t r[4])
{
    __asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(sub));
}
static inline uint64_t rdtsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return (uint64_t)hi << 32 | lo;
}
static inline void xsetbv(uint32_t i, uint64_t v)
{
    __asm__ volatile("xsetbv" : : "c"(i), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
}
/* All the vector and floating-point state XCR0 enables, to and from a 64-aligned area. The kernel itself never uses it. */
static inline void xsave(void *area) { __asm__ volatile("xsave64 (%0)" : : "r"(area), "a"(~0u), "d"(~0u) : "memory"); }
static inline void xrstor(const void *area) { __asm__ volatile("xrstor64 (%0)" : : "r"(area), "a"(~0u), "d"(~0u) : "memory"); }
#define DR_RW(n)                                                                                                       \
    static inline void wrdr##n(uint64_t v) { __asm__ volatile("mov %0, %%dr" #n : : "r"(v)); }                         \
    static inline uint64_t rddr##n(void)                                                                               \
    {                                                                                                                  \
        uint64_t v;                                                                                                    \
        __asm__ volatile("mov %%dr" #n ", %0" : "=r"(v));                                                              \
        return v;                                                                                                      \
    }
DR_RW(0) DR_RW(1) DR_RW(2) DR_RW(3) DR_RW(6) DR_RW(7)
static inline bool rdrand(uint64_t *v) /* only where CPUID says so */
{
    bool ok;
    __asm__ volatile(".byte 0x48, 0x0f, 0xc7, 0xf0" /* rdrand %rax */ : "=a"(*v), "=@ccc"(ok));
    return ok;
}

#define CR_RW(n)                                                                                                       \
    static inline uint64_t rdcr##n(void)                                                                               \
    {                                                                                                                  \
        uint64_t v;                                                                                                    \
        __asm__ volatile("mov %%cr" #n ", %0" : "=r"(v));                                                              \
        return v;                                                                                                      \
    }                                                                                                                  \
    static inline void wrcr##n(uint64_t v) { __asm__ volatile("mov %0, %%cr" #n : : "r"(v) : "memory"); }
CR_RW(0)
CR_RW(2)
CR_RW(3)
CR_RW(4)

static inline void tlb_all(void) /* the kernel's too */
{
    uint64_t cr4 = rdcr4();
    wrcr4(cr4 & ~(1ull << 7));
    wrcr4(cr4);
}
static inline void tlb_user(void) { wrcr3(rdcr3()); }
static inline bool large_1g(void) /* there are pages of 1 GiB */
{
    uint32_t r[4];
    cpuid(0x80000001, 0, r);
    return r[3] >> 26 & 1;
}
/* A new program's registers, in an area of zeroes: that is each one's initial state, but MXCSR is always taken from here. */
static inline void fp_fresh(void *area) { *(uint32_t *)((char *)area + 24) = 0x1f80; }
static inline void code_sync(const void *, uint64_t) {}
/* the system call that was cut short, made again */
static inline void call_again(Frame *f, long nr) { f->rax = (uint64_t)nr, f->rip -= 2; }
/* out of QEMU, by its isa-debug-exit device: with 2 * code + 1 */
static inline void emu_leave(int code) { outl(0xf4, (uint32_t)code); }

static inline void invlpg(uint64_t va) { __asm__ volatile("invlpg (%0)" : : "r"(va) : "memory"); }
static inline void cpu_relax(void) { __asm__ volatile("pause"); }
static inline void cpu_halt(void) { __asm__ volatile("hlt"); }
static inline void irq_off(void) { __asm__ volatile("cli"); }
static inline void irq_on(void) { __asm__ volatile("sti"); }
static inline void irq_on_halt(void) { __asm__ volatile("sti; hlt"); } /* no interrupt can come in between the two */
static inline uint64_t rdflags(void)
{
    uint64_t f;
    __asm__ volatile("pushfq; popq %0" : "=r"(f));
    return f;
}
static inline uint64_t irq_save(void)
{
    uint64_t f = rdflags();
    irq_off();
    return f;
}
static inline void irq_restore(uint64_t f)
{
    if (f & RFLAGS_IF) irq_on();
}

/* the Cpu of the processor we are on: gs points at it, and its first field at itself. Asked anew every time (volatile): on the far
   side of a switch it may be another. */
static inline struct Cpu *this_cpu(void)
{
    struct Cpu *c;
    __asm__ volatile("movq %%gs:0, %0" : "=r"(c));
    return c;
}

#endif
