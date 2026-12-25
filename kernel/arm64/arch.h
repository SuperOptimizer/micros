/* AArch64: what x86.h is for x86-64, under the names that has. The kernel above says rdtsc, wrcr3 or xsave where it means the counter, a process's
   tables or the vector registers; those are here with that meaning. All the inline assembly for this processor is here and in this directory. */
#ifndef ARCH_H
#define ARCH_H

#define RFLAGS_IF 0x200ull /* as rdflags and Frame.rflags say it: interrupts are on */
#define MSR_FS_BASE        0 /* a program's thread pointer (TPIDR_EL0) */
#define MSR_KERNEL_GS_BASE 1 /* there is no second one */

#define SYSREG_RD(r) ({ uint64_t v_; __asm__ volatile("mrs %0, " r : "=r"(v_)); v_; })
#define SYSREG_WR(r, v) ({ __asm__ volatile("msr " r ", %x0" : : "rZ"((uint64_t)(v))); })
static inline void isb(void) { __asm__ volatile("isb" : : : "memory"); }
static inline void dsb(void) { __asm__ volatile("dsb sy" : : : "memory"); }

static inline uint64_t rdmsr(uint32_t m) { return m == MSR_FS_BASE ? SYSREG_RD("tpidr_el0") : 0; }
static inline void wrmsr(uint32_t m, uint64_t v)
{
    if (m == MSR_FS_BASE) SYSREG_WR("tpidr_el0", v);
}
static inline void cpuid(uint32_t, uint32_t, uint32_t r[4]) { r[0] = r[1] = r[2] = r[3] = 0; }
static inline uint64_t rdtsc(void)
{
    isb(); /* not read ahead of what comes before */
    return SYSREG_RD("cntvct_el0");
}
static inline bool rdrand(uint64_t *v) { return *v = 0, false; }
/* The vector registers, FPSR and FPCR: 32 * 16 + 8 bytes, 16-aligned (entry.S). The kernel itself never uses them. */
void xsave(void *area);
void xrstor(const void *area);
static inline void fp_fresh(void *) {} /* all zeroes is how a new program finds them */
static inline uint64_t rddr6(void) { return 0; }
static inline void wrdr0(uint64_t) {}
static inline void wrdr1(uint64_t) {}
static inline void wrdr2(uint64_t) {}
static inline void wrdr3(uint64_t) {}
static inline void wrdr6(uint64_t) {}
static inline void wrdr7(uint64_t) {}

static inline uint64_t rdcr2(void) { return SYSREG_RD("far_el1"); }
/* Translations. All a process's are of ASID 0 and go when another's tables are loaded, as with CR3; the kernel's are global and stay. */
static inline void tlb_all(void) { __asm__ volatile("dsb ishst; tlbi vmalle1; dsb nsh; isb" : : : "memory"); }
static inline void tlb_user(void) { __asm__ volatile("dsb ishst; tlbi aside1, xzr; dsb nsh; isb" : : : "memory"); }
static inline void invlpg(uint64_t va)
{
    __asm__ volatile("dsb ishst; tlbi vaae1, %0; dsb nsh; isb" : : "r"(va >> 12 & 0xfffffffffff) : "memory");
}
static inline uint64_t rdcr3(void) { return SYSREG_RD("ttbr1_el1"); } /* the kernel's own */
static inline void wrcr3(uint64_t root) /* the lower half */
{
    SYSREG_WR("ttbr0_el1", root);
    isb();
    tlb_user();
}
static inline bool large_1g(void) { return true; }

static inline void cpu_relax(void) { __asm__ volatile("yield"); }
static inline void cpu_halt(void) { __asm__ volatile("dsb sy; wfi"); }
static inline void irq_off(void) { __asm__ volatile("msr daifset, #2" : : : "memory"); }
static inline void irq_on(void) { __asm__ volatile("msr daifclr, #2" : : : "memory"); }
static inline void irq_on_halt(void) { __asm__ volatile("dsb sy; wfi; msr daifclr, #2; isb" : : : "memory"); } /* wfi ends for one that is masked, which then comes */
static inline uint64_t rdflags(void) { return SYSREG_RD("daif") & 0x80 ? 0 : RFLAGS_IF; }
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

static inline struct Cpu *this_cpu(void)
{
    struct Cpu *c;
    __asm__ volatile("mrs %0, tpidr_el1" : "=r"(c));
    return c;
}
/* What the kernel writes and then runs, or lets a program run: the instruction cache does not see stores by itself. */
void code_sync(const void *p, uint64_t n);
[[noreturn]] void emu_leave(int code);
uint32_t arm_hwcap(void);
extern uint32_t arm_midr[];
void arm_call(uint64_t nr, uint64_t a[6]);
long arm_said(uint64_t nr, const uint64_t a[6], long r);

/* the system call that was cut short, made again: x0 still has its first argument, as nothing has answered yet */
static inline void call_again(Frame *f, long) { f->rip -= 4, f->x0_set = true; }

/* the machine, from its device tree (boot.c) */
typedef struct {
    char label[16];
    uint8_t pin;
    bool chip; /* the power chip's, not the processor's */
    bool low;  /* down is 0 */
    bool pad;  /* the joypad's, and not one at the side */
    uint16_t type, code; /* for programs, linux/input-event-codes.h */
    int8_t way; /* of the cross: -1, 1 */
} Button;
typedef struct {
    uint64_t gicd, gicr, gicr_size, uart, rtc, dpu, ramlog;
    uint32_t dpu_was[8]; /* what the boot loader, or a kernel before us, had there */
    uint64_t gates, pwm, pins, adi; /* unisoc.c */
    uint64_t power, volts;          /* what turns the GPU on, and has the voltages for its speeds */
    uint64_t gpu, gpu_wrap, gpu_speed; /* the GPU, and what is around it */
    uint32_t gpu_irq;
    uint64_t gpu_heat;              /* what says how warm it is: which sensor there, and the bit of its clock */
    uint32_t gpu_heat_sensor, gpu_heat_gate;
    struct {
        uint64_t at;
        uint8_t sensor, gate;
        uint8_t slope, offset; /* its calibration: which bytes of the fuses; 0: none */
        char name[8];
    } heat[12]; /* what says how warm the processors and their neighbours are: unisoc_heat.c */
    int nheat;
    uint64_t fuses, fuses_lock;     /* and the lock that all who read them take */
    uint64_t clocks;                /* from what others are made */
    uint8_t fan_pin, fan_channel;   /* 0: no fan */
    uint32_t chip_pins, chip_dog, chip_clock, chip_gauge; /* in the power chip */
    uint32_t battery_uah, gauge_uohm;                      /* what the battery holds when it is new, and what its current is measured across */
    struct {
        uint64_t spi, spi_gates, spi_clock, i2c, i2c_gates, i2c_clock; /* the clock: the register that says from where */
        uint8_t stick_power, stick_reset, stick_wake, stick_more[3], touch_reset, touch_irq; /* pins; the three are said to be about power too */
        uint8_t touch_at;
        uint16_t wide, high;
        char stick_supply[12], touch_supply[12];
    } pads; /* the sticks and the touch screen: unisoc_pads.c */
    uint64_t usb[12]; /* the controller, then what is around it: unisoc_usb.c */
    int nbuttons;
    char pad_name[32];
    uint16_t pad_product, pad_version;
    Button button[32];
    uint32_t ramlog_size;
    uint32_t uart_irq, uart_kind;
    bool psci_smc, emulated;
    char model[64];
} Machine;
enum { UART_NONE, UART_PL011, UART_SPRD };
extern Machine board;
#define UART_VA 0xfffffd0000000000ull /* where boot.c maps its registers */
#define DPU_VA    (UART_VA + 0x10000)
#define RAMLOG_VA (UART_VA + 0x20000)
void unisoc_init(void), unisoc_start(void); /* the second as a thread */
int chip_read(uint32_t reg);                     /* the power chip; -1: no answer */
bool chip_write(uint32_t reg, uint32_t v);
typedef struct {
    char name[9];
    uint16_t off, volts; /* registers */
    uint8_t bit;
    uint16_t mv;
} Feed; /* a supply */
const Feed *feed_known(const char *name, int volts);
bool feed_on(const char *whose, const char *name);
void feed_off(const char *name);
int feed_test(void);
void gpu_try(void);                              /* gpu.c */
uint64_t unisoc_date(void);                      /* seconds since 1970, or 0 */
void unisoc_off(void), unisoc_restart(void);     /* they return if they cannot */
void gic_route(uint32_t intid, int vec, uint32_t cpu, bool edge); /* that interrupt comes as vec */
void gic_unroute(uint32_t intid);
uint64_t psci(uint64_t fn, uint64_t a, uint64_t b, uint64_t c);

#endif
