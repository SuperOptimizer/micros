/* micros: one header for the kernel. */
#ifndef K_H
#define K_H
#include <stdarg.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include "bootinfo.h"

#define KiB ((uint64_t)1024) /* uint64_t, not unsigned long long: what %lu prints */
#define MiB (1024 * KiB)
#define GiB (1024 * MiB)
#define PAGE ((uint64_t)4096)
#define UP(x, a)   (((x) + (a) - 1) & ~((a) - 1))
#define DOWN(x, a) ((x) & ~((a) - 1))
#define MIN(a, b)  ((a) < (b) ? (a) : (b))
#define MAX(a, b)  ((a) > (b) ? (a) : (b))
#define countof(a) (sizeof(a) / sizeof((a)[0]))
#define P2V(pa) ((void *)((uint64_t)(pa) + DMAP_BASE)) /* physical memory through the direct map */
#define V2P(va) ((uint64_t)(va) - DMAP_BASE)
#define MAX_CPUS 256
/* A process's memory is below this. The last page of the lower half is nobody's: a `syscall` at its very end would
   leave a return address that no processor can return to. */
#define USER_END 0x00007ffffffff000ull

typedef struct Cpu Cpu;
typedef struct Thread Thread;
typedef struct Proc Proc;
/* what an interrupt, an exception or a system call leaves on the stack (entry.S) */
typedef struct {
    uint64_t rax, rbx, rcx, rdx, rsi, rdi, rbp, r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t vec, err, rip, cs, rflags, rsp, ss;
} Frame;

#include "x86.h"

/* Spinlocks turn interrupts off, so nothing that holds one is ever preempted or interrupted. */
typedef struct {
    atomic_uint v;
} Spin;
static inline void spin_acquire(Spin *l) /* with interrupts off already */
{
    while (atomic_exchange_explicit(&l->v, 1, memory_order_acquire))
        while (atomic_load_explicit(&l->v, memory_order_relaxed)) cpu_relax();
}
static inline bool spin_try(Spin *l) { return !atomic_exchange_explicit(&l->v, 1, memory_order_acquire); }
static inline void spin_release(Spin *l) { atomic_store_explicit(&l->v, 0, memory_order_release); }
static inline uint64_t spin_lock(Spin *l)
{
    uint64_t f = irq_save();
    spin_acquire(l);
    return f;
}
static inline void spin_unlock(Spin *l, uint64_t f)
{
    spin_release(l);
    irq_restore(f);
}

/* main.c */
extern BootInfo *boot;
extern bool testing;                  /* cmdline `test`: run the self tests, then leave the emulator */
const char *cmdline_get(const char *key); /* `key` or `key=value` on the command line: the value ("" for a bare key), or null */

/* lib.c */
void *memset(void *d, int c, size_t n);
void *memcpy(void *d, const void *s, size_t n);
void *memmove(void *d, const void *s, size_t n);
int memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
int strcmp(const char *a, const char *b);
int strncmp(const char *a, const char *b, size_t n);
size_t strlcpy(char *d, const char *s, size_t n);

/* printk.c: the console (serial and framebuffer) */
[[gnu::format(printf, 1, 2)]] void kprintf(const char *fmt, ...);
void kvprintf(const char *fmt, va_list ap);
[[gnu::format(printf, 3, 4)]] int ksnprintf(char *buf, size_t n, const char *fmt, ...);
[[noreturn, gnu::format(printf, 1, 2)]] void panic(const char *fmt, ...);
void panic_enter(void); /* for a panic that prints its own report: stops the other processors, takes the console */
[[noreturn]] void panic_exit(void);
void backtrace(uint64_t rbp);
#define assert(x) ((x) ? (void)0 : panic("assert: %s (%s:%d)", #x, __FILE__, __LINE__))
extern atomic_int panicking;

/* uart.c, fbcon.c, fwcfg.c */
void uart_init(void);
void uart_putc(char c);
void fbcon_init(void);
void fbcon_putc(char c);
void console_write(const char *s, size_t n); /* a process's output: whole, not cut into by another's line */
int fwcfg_read(const char *name, void *buf, int cap); /* a QEMU fw_cfg file: its length, or -1 */

/* cpu.c: per-processor state */
typedef struct [[gnu::packed]] {
    uint32_t rsv0;
    uint64_t rsp[3], rsv1, ist[7], rsv2;
    uint16_t rsv3, iomap;
} Tss;
struct Cpu {
    Cpu *self;         /* gs:0 */
    uint64_t kstack;   /* gs:8: the top of the running thread's kernel stack, where a system call starts (entry.S) */
    uint64_t user_rsp; /* gs:16: the process's stack pointer, for the few instructions until it is in the Frame */
    uint32_t id, apic_id;
    Thread *cur, *idle;
    Thread *fpu; /* whose vector and floating-point registers the processor holds: the last process thread to run here */
    atomic_bool online, call_pending;
    bool need_resched;
    uint64_t gdt[7];
    Tss tss;
    /* sched.c: this processor's run queue; `lock` guards all of it and the state of every thread that lives here */
    Spin lock;
    Thread *rq_head, *rq_tail, *sleepers /* by wake time */, *prev /* who ran before cur, until the switch is finished */;
    uint64_t timer_ns; /* when the timer is set for; 0: not set */
    uint64_t switches, irqs;
};
static_assert(offsetof(Cpu, kstack) == 8 && offsetof(Cpu, user_rsp) == 16);
extern Cpu *cpus[MAX_CPUS];
extern int ncpu;
extern uint32_t xsave_size; /* of a thread's saved vector and floating-point state */
void cpu_init(Cpu *c);  /* on the processor itself: segments, traps, control registers */
Cpu *cpu_alloc(uint32_t apic_id);
enum { CPU_X2APIC = 1, CPU_TSC_DEADLINE = 2, CPU_INVTSC = 4, CPU_HYPERVISOR = 8, CPU_RDRAND = 16 };
extern uint32_t cpu_features;

/* trap.c */
#define VEC_PIC      0x20 /* the 8259's sixteen, masked: only its spurious ones can come */
#define VEC_DYN      0x30 /* handed out by irq_alloc */
#define VEC_DYN_END  0xef
#define VEC_TIMER    0xf0
#define VEC_RESCHED  0xf1
#define VEC_CALL     0xf2
#define VEC_HALT     0xfe
#define VEC_SPURIOUS 0xff
typedef void (*IrqFn)(Frame *f, void *arg);
void trap_init(void);
void trap_load(void); /* this processor's IDT register */
void irq_set(int vec, IrqFn fn, void *arg);
int irq_alloc(IrqFn fn, void *arg); /* a free vector with this handler, or -1 */

/* pmm.c: physical pages, a buddy allocator; a block of order n is 4 KiB << n, aligned to its size */
#define ORDER_2M  9
#define ORDER_1G  18
#define MAX_ORDER ORDER_1G
void pmm_init(void);
uint64_t page_alloc(unsigned order); /* a physical address, or 0; not zeroed */
uint64_t page_zalloc(unsigned order);
void page_free(uint64_t pa, unsigned order);
uint64_t pmm_free_bytes(void);
uint64_t pmm_total_bytes(void);

/* vm.c: address spaces: the kernel's, and each process's lower half */
#define PTE_P    0x1ull
#define PTE_W    0x2ull
#define PTE_U    0x4ull
#define PTE_PWT  0x8ull
#define PTE_PCD  0x10ull
#define PTE_PS   0x80ull
#define PTE_G    0x100ull
#define PTE_NX   (1ull << 63)
#define PTE_ADDR 0x000ffffffffff000ull
#define PTE_WC   PTE_PWT           /* PAT entry 1, write-combining (cpu.c) */
#define PTE_UC   PTE_PCD           /* uncached: device registers */
void vm_init(void);
void vm_map(uint64_t va, uint64_t pa, uint64_t len, uint64_t flags); /* with the largest pages that fit */
void vm_unmap(uint64_t va, uint64_t len);                              /* gone from every processor's TLB on return */
uint64_t vm_resolve(uint64_t va);                                      /* the physical address behind va, or 0 */
void *vm_map_mmio(uint64_t pa, uint64_t len, uint64_t cache);          /* device memory: PTE_UC or PTE_WC */
void *vm_alloc_stack(uint64_t size);                                   /* its lowest address; an unmapped page below it */
void vm_free_stack(void *base, uint64_t size);
void *phys_ptr(uint64_t pa, uint64_t len); /* firmware data: through the direct map when it reaches, else mapped */
void vm_drop_low(void);                    /* the lower half (the loader's identity mapping) out of the kernel's tables */
extern uint64_t kernel_cr3;
/* A process's address space is the physical address of its top-level table. Its memory is there from the moment it is
   mapped: nothing is filled in by page faults. */
uint64_t space_new(void);                                               /* or 0 */
void space_free(uint64_t root);                                         /* and all its memory; not while a processor uses it */
int uvm_alloc(uint64_t root, uint64_t va, uint64_t len, uint64_t flags); /* zeroed memory where there is none yet; 0 or -1 */
void uvm_free(uint64_t root, uint64_t va, uint64_t len);
void uvm_protect(uint64_t root, uint64_t va, uint64_t len, uint64_t flags);
void uvm_zero(uint64_t root, uint64_t va, uint64_t len);
int uvm_write(uint64_t root, uint64_t va, const void *src, uint64_t n); /* into a space that need not be the current one */
uint64_t uvm_resolve(uint64_t root, uint64_t va);

/* kmalloc.c */
void *kmalloc(size_t n); /* 16-aligned (64 for 64 bytes and up); null when out of memory */
void *kzalloc(size_t n);
void kfree(void *p);

/* acpi.c: the static tables only, no AML */
typedef struct [[gnu::packed]] {
    char sig[4];
    uint32_t len;
    uint8_t rev, sum;
    char oem[6], oemtab[8];
    uint32_t oemrev, creator, creatorrev;
} Sdt;
typedef struct {
    uint32_t id, gsi_base;
    uint64_t addr;
} AcpiIoapic;
typedef struct {
    uint8_t irq;
    uint32_t gsi;
    uint16_t flags;
} AcpiIso;
typedef struct {
    uint64_t base;
    uint16_t seg;
    uint8_t bus0, bus1;
} AcpiEcam;
extern uint32_t acpi_apic_ids[MAX_CPUS];
extern int acpi_ncpu, acpi_nioapic, acpi_niso, acpi_necam;
extern AcpiIoapic acpi_ioapic[8];
extern AcpiIso acpi_iso[24];
extern AcpiEcam acpi_ecam[16];
extern uint64_t acpi_hpet;    /* the HPET's physical address, or 0 */
extern uint32_t acpi_pmtmr;   /* the PM timer's I/O port, or 0 */
extern bool acpi_pmtmr32;
void acpi_init(void);
Sdt *acpi_find(const char *sig);

/* apic.c */
void apic_init(void);     /* the boot processor: the 8259 off, the I/O APICs masked, then apic_init_cpu */
void apic_init_cpu(void); /* each processor's local APIC */
uint32_t lapic_id(void);
void lapic_eoi(void);
void lapic_ipi(uint32_t apic_id, uint32_t icr_lo);
void lapic_ipi_others(uint32_t icr_lo);
void lapic_timer_calibrate(void);
void lapic_timer_arm(uint64_t deadline_ns); /* one interrupt at now_ns() >= deadline; 0 disarms */
void ioapic_route(uint8_t isa_irq, int vec, uint32_t apic_id);

/* time.c */
void time_init(void);
uint64_t now_ns(void); /* monotonic, since boot (0 until time_init) */
uint64_t ns_to_tsc(uint64_t ns); /* the counter's value at that time */
void udelay(uint64_t us);
extern uint64_t tsc_hz, tsc_boot;

/* smp.c */
void smp_init(void);
void smp_call(void (*fn)(void *), void *arg); /* fn on every other running processor, in interrupt context; returns when
                                                 all are done. Not with a spinlock held: its other takers could not answer. */

/* sched.c: threads. A thread lives on one processor (pinned workers are the common case here). */
typedef struct {
    Thread *head, *tail; /* guarded by the lock of whatever is being waited for */
} WaitQ;
struct Thread {
    uint64_t sp; /* its stack pointer while it is not running (entry.S, ctx_switch) */
    void *stack;
    Cpu *cpu;
    int state;   /* under cpu->lock */
    bool on_cpu; /* its stack is in use; cleared under cpu->lock once the processor has left it */
    uint64_t wake_ns;
    Thread *next; /* in the one list it is on: run queue, sleepers or a WaitQ */
    void (*fn)(void *);
    void *arg;
    Spin join_lock;
    WaitQ joiners;
    bool done;
    char name[16];
    /* a process's thread: what the processor holds for it besides the general registers */
    Proc *proc;
    void *xsave;
    uint64_t fsbase, gsbase;
};
void sched_init(void);
void sched_init_cpu(Cpu *c); /* on c: what is running becomes its idle thread */
Thread *thread_spawn(void (*fn)(void *), void *arg, const char *name, int cpu); /* cpu -1: the next one round */
Thread *thread_spawn_user(void (*fn)(void *), void *arg, const char *name, int cpu, Proc *p); /* p's address space under it */
void thread_leave_user(void); /* the running thread is done with its process: a kernel thread again, on the kernel's tables */
void thread_join(Thread *t); /* waits for it and frees it: every thread is joined exactly once */
[[noreturn]] void thread_exit(void);
void thread_yield(void);
void thread_sleep(uint64_t ns);
void sched(void);                /* interrupts off, no lock held: the next thread runs, and this returns when we do again */
void wq_sleep(WaitQ *q, Spin *l); /* l held: sleeps on q with l released, and holds l again when it returns */
void wq_wake(WaitQ *q, int n);    /* l held: up to n of q's sleepers made runnable */
[[noreturn]] void idle_loop(void);
extern bool sched_up;

/* pci.c */
typedef struct {
    uint64_t base, size; /* size 0: not there */
    bool io, is64, prefetch;
} PciBar;
typedef struct PciDev {
    uint16_t seg;
    uint8_t bus, dev, fn;
    uint16_t vendor, device;
    uint8_t class, subclass, progif, rev, header;
    uint8_t cap_msi, cap_msix, cap_pcie; /* config-space offsets, 0 when absent */
    volatile uint8_t *cfg;               /* its 4 KiB of configuration space */
    PciBar bar[6];
    volatile uint32_t *msix; /* its MSI-X table, once pci_msix_enable has mapped it */
    int msix_n;
    struct PciDev *next;
} PciDev;
extern PciDev *pci_devs;
void pci_init(void);
PciDev *pci_find_class(uint8_t class, uint8_t subclass, int progif /* -1: any */, PciDev *after);
uint32_t pci_r32(PciDev *d, unsigned off);
uint16_t pci_r16(PciDev *d, unsigned off);
uint8_t pci_r8(PciDev *d, unsigned off);
void pci_w32(PciDev *d, unsigned off, uint32_t v);
void pci_w16(PciDev *d, unsigned off, uint16_t v);
void pci_enable(PciDev *d);                /* memory decoding and bus mastering on, the legacy interrupt line off */
int pci_msix_enable(PciDev *d);            /* the number of vectors the device has, or -1 */
void pci_msix_set(PciDev *d, int i, int vec, uint32_t apic_id);

/* nvme.c */
typedef struct Blk {
    char name[16];
    uint64_t nblocks;
    uint32_t block_size;
    int (*rw)(struct Blk *b, uint64_t lba, uint32_t n, void *buf, bool write); /* buf: direct-map memory; 0 or -1 */
    void *dev;
    struct Blk *next;
} Blk;
extern Blk *blks;
void nvme_init(void);

/* initrd.c: the files the loader brought, a tar archive in memory */
bool initrd_find(const char *path, const void **data, uint64_t *size);

/* proc.c: processes. One thread each for now, and Linux's system calls, so that a static Linux binary runs unchanged. */
uint64_t proc_root(Proc *p);  /* its address space */
Proc *proc_spawn(const char *path, const char *const argv[], int cpu); /* a file of the initrd; null if it cannot run */
int proc_wait(Proc *p);       /* its end, as wait(2) tells it: exit code << 8, or the signal that killed it; frees p */
bool proc_trap(Frame *f);     /* an exception in a process or in a copy on its behalf: true if the instruction can go on */
void syscall(Frame *f);       /* from entry.S */
void user_enter(Frame *f);    /* entry.S: into user mode with these registers; interrupts off */
long ucopy(void *dst, const void *src, size_t n); /* entry.S: a copy that may fault; 0, or -1 if it did */
uint64_t rand64(void);

/* test.c */
void run_tests(void); /* does not return under an emulator: it exits with the result */
[[noreturn]] void emu_exit(int code);

#endif
