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
#define UP(x, a)   (((x) + (a) - 1) & ~((typeof((x) + (a)))(a) - 1)) /* (a, a power of two, may be of a smaller type than x) */
#define DOWN(x, a) ((x) & ~((typeof((x) + (a)))(a) - 1))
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
typedef struct Trace Trace;
typedef struct Proc Proc;
/* what an interrupt, an exception or a system call leaves on the stack (entry.S) */
#ifdef __aarch64__
#include "arm64/frame.h"
#include "arm64/arch.h"
#define ELF_MACHINE 183
#define ELF_NAME "aarch64"
#else
#define ELF_MACHINE 62
#define ELF_NAME "x86_64"
typedef struct {
    uint64_t rax, rbx, rcx, rdx, rsi, rdi, rbp, r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t vec, err, rip, cs, rflags, rsp, ss;
} Frame;
#include "x86.h"
#endif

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
const char *cmdline_text(void); /* all of it, as a line */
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
uint32_t crc32c(uint32_t crc, const void *p, size_t n); /* Castagnoli's, as ext4 has it: ~0 to start with, and nothing is turned round at the end */
uint32_t crc32(uint32_t crc, const void *p, size_t n); /* zip's: 0 to start with, or what the bytes before gave */

/* printk.c: the console (serial and framebuffer) */
[[gnu::format(printf, 1, 2)]] void kprintf(const char *fmt, ...);
void kvprintf(const char *fmt, va_list ap);
[[gnu::format(printf, 3, 4)]] int ksnprintf(char *buf, size_t n, const char *fmt, ...);
int kvsnprintf(char *buf, size_t n, const char *fmt, va_list ap);
[[noreturn, gnu::format(printf, 1, 2)]] void panic(const char *fmt, ...);
void panic_enter(void); /* for a panic that prints its own report: stops the other processors, takes the console */
[[noreturn]] void panic_exit(void);
void backtrace(uint64_t rbp);
#define assert(x) ((x) ? (void)0 : panic("assert: %s (%s:%d)", #x, __FILE__, __LINE__))
extern atomic_int panicking;

/* uart.c, fbcon.c, fwcfg.c */
void uart_init(void);
bool uart_present(void);
void uart_putc(char c);
void uart_listen(void (*fn)(char c)); /* what is typed at the serial port goes to fn, in an interrupt */
void fbcon_init(void);
void fbcon_scale(uint32_t s); /* letters of s screen dots to a font dot (0: by the screen's size); clears the screen */
void fbcon_putc(char c);
uint32_t fbcon_cols(void); /* 0: no screen */
uint32_t fbcon_rows(void);
void fbcon_lose(void);     /* the screen's memory is about to be somebody else's: nothing is ever written there again */
void fbcon_cursor(void);   /* somebody types: where they are is to be seen */
void fbcon_hold(bool on);  /* on: the console's output no longer goes to the screen (it still goes to the log) */
void fbcon_page(const char *s, size_t n, const char *foot, size_t fn);
void fbcon_panic(void);    /* the console is to be seen, whoever held what */
typedef struct Screen Screen; /* others than the console's: a terminal's each (tty.c) */
Screen *screen_new(void);  /* or null */
void screen_write(Screen *s, const char *t, size_t n); /* as a terminal of the kind `linux` */
size_t screen_said(Screen *s, char *t, size_t n);      /* its answers, if that asked something */
bool screen_arrows(const Screen *s);                   /* the arrows are to be sent as an editor asked for */
void screen_draws(Screen *s, bool on);                /* a program draws on the glass while it is seen: its letters are not painted */
void screen_show(Screen *s);                           /* this one is seen from now on; null: the console's */
size_t klog_read(size_t off, char *buf, size_t n); /* the console's output since boot, from off: how much was copied */
size_t klog_since(uint64_t *pos, char *buf, size_t n); /* ... for a reader that follows it: *pos moves on */
uint64_t klog_end(void);                               /* where such a reader has read everything */
void kmsg_putc(char c);         /* kmsg.c: one of the kernel's own */
extern atomic_bool kmsg_news; /* there is something for who reads those: poll_notify is due */
long sys_syslog(int what, uint64_t buf, int64_t len);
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
    _Atomic uint64_t user_root; /* the process address space in CR3 (its top-level table), or 0: whose translations may be cached here */
    atomic_bool online, call_pending;
    bool need_resched, dr_on; /* dr_on: the debug registers watch something for the thread that runs */
    uint64_t gdt[7];
    Tss tss;
    /* sched.c: this processor's run queue; `lock` guards all of it and the state of every thread that lives here */
    Spin lock;
    Thread *rq_head, *rq_tail, *sleepers /* by wake time */, *prev /* who ran before cur, until the switch is finished */;
    atomic_uint spare;  /* how many on the run queue any other processor may take: processes' threads */
    atomic_uint bound;  /* how many on others' may be taken by this one and not by all */
    atomic_bool poked;  /* somebody has told it, idle, that there are some */
    uint64_t timer_ns; /* when the timer is set for; 0: not set */
    uint64_t switches, irqs, taken /* threads, from others' queues */;
};
static_assert(offsetof(Cpu, kstack) == 8 && offsetof(Cpu, user_rsp) == 16 && offsetof(Cpu, cur) == 32);
static inline Thread *this_thread(void) /* in one load: between two of them a process's thread may move to another processor */
{
    Thread *t;
#ifdef __aarch64__
    __asm__ volatile("mrs %0, sp_el0" : "=r"(t)); /* (entry.S puts it there) */
#else
    __asm__ volatile("movq %%gs:32, %0" : "=r"(t));
#endif
    return t;
}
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
void trap_common_init(void);
void trap(Frame *f);
void exception(Frame *f); /* nobody's: a panic, with all there is to say */
void syscall(Frame *f);
bool gic_take(Frame *f); /* arm64: which interrupt it is; false: none */
void irq_set(int vec, IrqFn fn, void *arg);
int irq_alloc(IrqFn fn, void *arg); /* a free vector with this handler, or -1; the lock on what arg is must not be held across irq_free */
void irq_free(int vec);              /* its handler runs nowhere any more, on return */

/* pmm.c: physical pages, a buddy allocator; a block of order n is 4 KiB << n, aligned to its size */
#define ORDER_2M  9
#define ORDER_1G  18
#define MAX_ORDER ORDER_1G
void pmm_init(void);
uint64_t page_alloc_for(unsigned order, bool file); /* the same, on the account of the running process's control group, if that has one: 0 as well if that may have no more; file: one in memory */
uint64_t page_alloc(unsigned order); /* a physical address, or 0; not zeroed */
uint64_t page_zalloc(unsigned order);
void page_free(uint64_t pa, unsigned order);
uint64_t pmm_free_bytes(void);
uint64_t pmm_total_bytes(void);
uint64_t pmm_top(void); /* all of it is below */
#define RESERVE (32 * MiB) /* free memory that processes and their files cannot take: the kernel's own needs */

/* vm.c: address spaces: the kernel's, and each process's lower half */
#define PTE_P    0x1ull
#define PTE_W    0x2ull
#define PTE_U    0x4ull
#define PTE_PWT  0x8ull
#define PTE_PCD  0x10ull
#define PTE_A    0x20ull /* the processor's: it has been used */
#define PTE_PS   0x80ull
#define PTE_G    0x100ull
#define PTE_SHARED 0x200ull        /* a process's page that is not its own: an image's (image.c), never written, never freed with the process */
#define PTE_COMMON 0x400ull        /* memory that processes share, to write to as well (MAP_SHARED): fork maps it again, and the last to have it frees it */
#define PTE_DEVICE 0x800ull        /* a device's registers or memory (always with PTE_SHARED): a child does not get it */
#define PTE_PROMISE (1ull << 52)   /* not present: memory that is there as soon as it is touched, with the entry's U, W and NX */
#define PTE_LOOK (1ull << 53)      /* a page of a file that the process may only read: mprotect does not let it write there either */
#define PTE_FORK (1ull << 54)      /* a process's own memory that a fork left with others too, as it is: counted like PTE_COMMON's, and never with PTE_W */
#define PTE_COW  (1ull << 55)      /* and that this one may write to: then it gets a copy, or the page itself if nobody else has it any more */
#define PTE_NEW  (1ull << 56)      /* with PTE_COW: that copy, while a processor may still read the old page: not to be written to yet */
#define PTE_FILE (1ull << 57)      /* a page of a file on a volume, as the cache has it (share.c): the promise of one, or one that may be written to only once the file knows (PTE_COW), or one that may be */
#define PTE_SWAP (1ull << 58)      /* with PTE_PROMISE: what is there is in a slot (swap.c), whose number is where an address would be */
#define PTE_NX   (1ull << 63)
#define PTE_ADDR 0x000ffffffffff000ull
/* An entry is as above wherever it is reckoned with; in the tables it is as the processor wants it, which only here is the same. */
#ifndef __aarch64__
#define PTE_RD(e)    (*(e))
#define PTE_WR(e, v) ((void)(*(e) = (v)))
#else
#include "arm64/pte.h"
#endif
#define PTE_WC   PTE_PWT           /* PAT entry 1, write-combining (cpu.c) */
#define PTE_UC   PTE_PCD           /* uncached: device registers */
void vm_init(void);
void vm_map(uint64_t va, uint64_t pa, uint64_t len, uint64_t flags); /* with the largest pages that fit */
void vm_unmap(uint64_t va, uint64_t len);                              /* gone from every processor's TLB on return */
uint64_t vm_resolve(uint64_t va);                                      /* the physical address behind va, or 0 */
void *vm_map_mmio(uint64_t pa, uint64_t len, uint64_t cache);          /* device memory: PTE_UC or PTE_WC */
const volatile void *vm_map_look(uint64_t pa, uint64_t len); /* registers that are not to be written, whatever happens: a store there is a fault */
void *vm_alloc_stack(uint64_t size);                                   /* its lowest address; an unmapped page below it */
void vm_free_stack(void *base, uint64_t size);
void *phys_ptr(uint64_t pa, uint64_t len); /* firmware data: through the direct map when it reaches, else mapped */
void vm_drop_low(void);                    /* the lower half (the loader's identity mapping) out of the kernel's tables */
extern uint64_t kernel_cr3;
/* A process's address space is the physical address of its top-level table. Its memory is promised when it is mapped,
   and there when it is touched; what it shares with others, or comes from a file, is there at once. */
uint64_t space_new(void);                                               /* or 0 */
void space_free(uint64_t root);                                         /* and all its memory; not while a processor uses it */
int uvm_alloc(uint64_t root, uint64_t va, uint64_t len, uint64_t flags); /* zeroed memory where there is none yet; 0 or -1 */
int uvm_promise(uint64_t root, uint64_t va, uint64_t len, uint64_t flags); /* the same, but only when it is touched; 0, or -1: no memory for the tables */
int uvm_touch(uint64_t root, uint64_t va, uint64_t want, bool run); /* the memory at va, promised or a fork's, ready for `want`, if it may be used for that: 1; 0: it may not, or (interrupts being off) other processors would have to hear of it; -1: no memory */
int uvm_populate(uint64_t root, uint64_t va, uint64_t len); /* all that is promised in there; 0 or -1 */
void uvm_free(uint64_t root, uint64_t va, uint64_t len);
int uvm_protect(uint64_t root, uint64_t va, uint64_t len, uint64_t flags); /* shared pages that are to be written become the process's own: 0, or -1 without memory for that */
bool uvm_looks(uint64_t root, uint64_t va, uint64_t len); /* there is some of PTE_LOOK */
int uvm_forget(uint64_t root, uint64_t va, uint64_t len); /* the process's own pages are given back, and zeroes promised in their place; 0, or -1: not all, for want of memory */
int uvm_read(uint64_t root, uint64_t va, void *dst, uint64_t n); /* what is there within one page; zeroes for a promise; 0, or -1: nothing is */
int uvm_write(uint64_t root, uint64_t va, const void *src, uint64_t n); /* into a space that need not be the current one */
uint64_t uvm_resolve(uint64_t root, uint64_t va);
int uvm_move(uint64_t root, uint64_t from, uint64_t to, uint64_t len); /* pages to addresses where there are none; 0, or -1 and nothing moved */
uint32_t uvm_pages(uint64_t root, uint64_t va, uint32_t n, bool into, uint64_t *pa); /* where up to n pages from va on are, as far as they are the program's own and it may read them (into: write to them): how many */
uint64_t uvm_common(uint64_t root, uint64_t va);                        /* where va is, if that is memory shared with other processes; or 0 */
int uvm_common_map(uint64_t root, uint64_t va, uint64_t pa, uint64_t flags); /* the page at pa, which the caller has, at va, where there is nothing yet: it is shared from now on. 0 or -1 */
bool page_alone(uint64_t pa);
void page_put(uint64_t pa);                                             /* the caller has that page no more: it is free once nobody has it mapped, either */
uint64_t uvm_flags(uint64_t root, uint64_t va);                         /* what the page at va may be used for, or 0: there is none */
int uvm_device(uint64_t root, uint64_t va, uint64_t pa, uint64_t len, uint64_t flags); /* a device's memory, where there is nothing yet; 0 or -1 */
int uvm_lend(uint64_t root, uint64_t va, uint64_t from, uint64_t at, uint64_t len, uint64_t flags); /* pages that are all there at `at` in `from`, with PTE_FORK, also at va in `root`, where there is nothing: as if left by a fork; 0 or -1 */
int uvm_file_map(uint64_t root, uint64_t va, uint64_t pa, bool write); /* the promise of a file's page is kept with the one at pa. 1; 0: it was already (it can be written to now, too, if it may and `write`); -1: no memory */
void uvm_file_still(uint64_t root, uint64_t va); /* it may be written to no more, and once uvm_flush has been called no processor thinks otherwise */
void uvm_flush(uint64_t root, uint64_t va, uint64_t len);
bool uvm_alone(uint64_t root); /* nobody else has any of its pages */
int uvm_share(uint64_t to, uint64_t from); /* an image's pages, mapped in `to` as well, shared; 0 or -1 */
struct Vma;
int uvm_copy(uint64_t to, uint64_t from, const struct Vma *but); /* everything in the caller's space `from`, but for those ranges, again in the empty `to`; 0 or -1 */
typedef struct {
    uint64_t end, flags, there, away; /* where it ends, uvm_flags of all of it, how many of its pages have memory, and how many are in swap */
} UvmRun;
/* swap.c */
uint32_t uvm_evict(uint64_t root, uint64_t *hand, uint64_t end, bool now, const struct Vma *but, uint32_t n, uint64_t *va, uint64_t *pa, uint64_t *slot); /* up to n pages that have not been used for a while are its no more: its entries say slots. From *hand on, which is 0 once all has been looked at, up to end; now: also if they have been used just now */
bool uvm_back(uint64_t root, uint64_t va, uint64_t slot, uint64_t pa); /* that page is there again, if the entry still says that slot */
uint32_t uvm_away(uint64_t root, uint64_t va, uint64_t *slot, uint32_t n); /* the slots, following each other, of up to n pages from va on: held */
uint64_t uvm_away_next(uint64_t root, uint64_t va, uint64_t area); /* the next page that is there; or USER_END */
uint64_t swap_slot(void), swap_bytes(bool left);
bool swap_tight(void), swap_hold(uint64_t slot), swap_more(void), swap_says(int i, char *line, size_t cap);
void swap_drop(uint64_t slot), swap_stir(void), swap_ready(uint64_t bytes), swap_totals(uint64_t *total, uint64_t *left, uint64_t *in, uint64_t *out);
uint32_t swap_out(uint32_t want);
int swap_in(uint64_t root, uint64_t va);
UvmRun uvm_run(uint64_t root, uint64_t va); /* what is mapped from va on that may be used for the same */
uint64_t uvm_next(uint64_t root, uint64_t va, uint64_t end, bool there); /* the first address from va on that has a page, or that has none; or end */
extern uint64_t xsave_features;           /* the register sets a thread's saved state holds (XCR0) */
extern uint32_t mxcsr_mask;               /* the bits of MXCSR this processor has */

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
Sdt *acpi_nth(int i);          /* every table in turn; null after the last */
Sdt *acpi_table(uint64_t pa);  /* one that another points to */

/* iommu.c, power.c, report.c */
void iommu_init(void);    /* the I/O MMUs firmware left on are turned off */
void power_init(void);
[[noreturn]] void poweroff(void);
[[noreturn]] void reboot(void);
void report(void);        /* what the machine is, in a screenful */
void pager_stop(void);    /* somebody types: the screen is theirs */
void pager_start(void);   /* cmdline pager=SECONDS: the boot log on the screen, page after page */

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
void time_rate(void); /* tsc_hz is known */
uint64_t now_ns(void); /* monotonic, since boot (0 until time_init) */
uint64_t ns_to_tsc(uint64_t ns); /* the counter's value at that time */
uint64_t wall_ns(void); /* since 1970, by the machine's clock; since boot, if that says nothing */
extern uint64_t wall_base; /* when the machine started, by that clock */
void wall_set(uint64_t base);
void time_tell(uint64_t *page);
void time_more(uint64_t *page, int64_t mono, int64_t boot), time_less(uint64_t *page); /* another such, for whom those clocks are ahead by so much; and it goes */
void udelay(uint64_t us);
extern uint64_t tsc_hz, tsc_boot;

/* smp.c */
void smp_start(void); /* arm64: all the others, each into ap_main */
void smp_init(void);
void smp_call(void (*fn)(void *), void *arg); /* fn on every other running processor, in interrupt context; returns when
                                                 all are done. Not with a spinlock held: its other takers could not answer. */

/* sched.c: threads. A kernel thread lives on one processor; a process's moves when another has nothing to do. */
typedef struct {
    Thread *head, *tail; /* guarded by the lock of whatever is being waited for */
} WaitQ;
typedef struct { /* what comes with a signal: siginfo's si_code, the sender or the child, and a status or an address. SIGSYS: pid the call's number, uid what kind of processor */
    int32_t code, pid, uid;
    uint64_t val;
    int32_t err;
} SigInfo;
typedef struct { /* bpf.c */
    uint16_t code;
    uint8_t yes, no;
    uint32_t k;
} BpfOp;
typedef struct {
    int n;
    BpfOp op[];
} Filter;
typedef struct { /* what it looks at */
    const uint8_t *p;
    size_t len;
    uint16_t proto;
    int card;
    uint8_t whose;
    bool native; /* numbers are as the processor has them, not as on the wire */
} Seen;
bool bpf_sound(const Filter *f);
uint32_t bpf_run(const Filter *f, const Seen *s); /* so much of it is wanted; 0: none */
typedef struct Rules Rules; /* seccomp.c: which calls a thread may make, and what becomes of the others */
bool rules_stop(Frame *f, long *r); /* the running thread, which has some: true: the call is not made, and r is what it returns */
long rules_set(uint64_t op, uint64_t flags, uint64_t args);
Rules *rules_ref(Rules *r);
void rules_put(Rules *r);
uint32_t rules_count(const Rules *r);
enum { PID_DEEP = 8 }; /* so many levels of numbers there may be */
struct Thread {
    uint64_t sp; /* its stack pointer while it is not running (entry.S, ctx_switch) */
    void *stack;
    Cpu *_Atomic cpu; /* where it runs, waits its turn or sleeps; changes under the locks of both (sched.c) */
    /* under cpu->lock */
    int state;
    bool on_cpu;  /* its stack is in use; cleared once the processor has left it */
    bool timed;   /* it is among the processor's sleepers */
    uint8_t intr; /* what may end the sleep it is in besides a wake-up or the time: ATT_ bits */
    uint8_t why;  /* how that sleep ended */
    uint64_t wake_ns;
    Thread *next; /* on the run queue or among the sleepers */
    /* under the lock of what it waits for */
    WaitQ *wq;
    Thread *wnext;
    void (*fn)(void *);
    void *arg;
    Spin join_lock;
    WaitQ joiners;
    bool done;
    char name[16];
    /* a process's thread: what the processor holds for it besides the general registers, and what Linux keeps a thread */
    Proc *proc;
    void *xsave;
    uint64_t fsbase, gsbase;
    atomic_ulong spent[2], since; /* time it has run: in its program, and in the kernel for it; up to `since` */
    atomic_uint counting;         /* odd: they are just being changed */
    bool in_kernel;               /* for a system call: whose time it is */
    int tid;
    int nice; /* -20 to 19: how long its turns are */
    uint8_t prio, policy; /* prio: 1 to 99: it goes before all that have less (0: none), policy 1 FIFO, 2 RR; else 0, 3 BATCH, 5 IDLE, which are only names here */
    bool plain; /* what it makes is not to have that (SCHED_RESET_ON_FORK) */
    uint16_t ioprio; /* only kept */
    uint32_t share; /* its control group's part in that, in 1024ths; 0: all of it (proc->sig) */
    uint32_t cap;   /* so many ns of its time at once until its group's account is looked at (cgroup.c); 0: that has no bounds */
    bool tight, squeezed; /* its group may have no more memory: it was refused some; it has more than it should */
    bool bound; /* only to run on these processors (cpu->lock): */
    uint64_t may[MAX_CPUS / 64];
    atomic_uint attention; /* ATT_ bits: something to see to before it goes back to its program, or sleeps on */
    Thread *pnext;         /* the process's threads (proc->sig) */
    int nr[PID_DEEP];      /* tid, and what it is in the namespaces below, down to its own */
    struct Nses *nses;
    struct NetNs *net; /* the network it is just doing something for, or null (net_enter) */     /* (its own to read; proc->sig) or null: the first ones */
    uint64_t robust;       /* a list of the locks it holds, in its memory (futex.c); or 0 */
    uint64_t tid_addr;     /* where its end is announced to the others: zeroed, and a futex wake */
    /* signals (proc->sig, but for the three the thread alone touches) */
    SigInfo *sent;                          /* what came with a signal to this thread alone, by its number; null: none has come, or there was no memory */
    uint64_t sigwaits;                      /* what sigtimedwait waits for: wanted, even if it would do nothing */
    uint64_t sigmask, sigpending, sigsaved; /* blocked; sent to this thread; the mask to go back to after sigsuspend and its like */
    bool restore_mask;
    bool helper;       /* one of the kernel's own among a process's: it never runs any of its code (uring.c) */
    bool nowait;       /* what would wait and can be cut short does not begin to */
    struct File *lent; /* a file that has a number for this thread only */
    bool kbuf;         /* what it now hands to a file's read or write is the kernel's own memory */
    int still;         /* it has a file locked: a fault may not wait for one (share.c) */
    bool as_real;      /* access: what the real user may is asked for */
    bool no_links; /* the program that it starts is not to be named by a link (execveat) */
    struct Secret *keyring; /* its own (keys.c), or null */
    struct Node *fuse_dir, *fuse_new; /* fuse.c: where a walk has to know a name first, which is; when it began. And a file that it has just made, which is open already: */
    char *fuse_name;
    uint64_t fuse_since, fuse_fh;
    uint32_t fuse_how;
    uint32_t walk_how; /* openat2: what the way to the file may not be (fs.c, walk) */
    /* ptrace (trace.c; procs) */
    struct Trace *trace; /* what it is traced with */
    bool traced;         /* somebody does (or trace is only left for it to clear away) */
    bool stepping;       /* the trap flag it has in its program is the tracer's */
    bool poked;          /* it is to stop, and say so */
    uint32_t passed;     /* its process has stopped so many times when it was let go on nevertheless; 0: it was not */
    WaitQ halt;          /* it, stopped */
    Frame *uf;           /* its registers in its program */
    uint64_t *dr;        /* the debug registers it is to have, 0 to 7; or null: none */
    uint64_t due;        /* when the call is to end that it was in, if it is made again (due_nr); 0: nothing is known of that */
    long due_nr;
    uint64_t slack, slack0; /* slack0: what it was made with */ /* prctl's: only kept; sleeps are as exact as they can be */
    Rules *rules;  /* (its own to read; proc->sig) or null: it may make any call */
    SigInfo fault; /* what goes with the signal an instruction of its own raised */
    uint64_t alt_sp, alt_size; /* sigaltstack */
    uint32_t alt_flags;
};
#define ATT_SIG  1u /* a signal it does not block is pending */
#define ATT_STOP 4u /* its process is to stand still (SIGSTOP) */
#define ATT_CPU  8u /* its control group has used up its time for now */
#define ATT_KILL 2u /* its process is ending, or another thread's exec is taking it over */
enum { WOKEN, TIMEDOUT, INTERRUPTED }; /* how a sleep ended */
typedef struct {
    Spin lock;
    bool held;
    WaitQ wait;
} Mutex; /* a lock that can be held across a sleep or a long copy; not for interrupt handlers */
typedef struct {
    Spin lock;
    int held, writers; /* readers that have it, or -1: a writer; writers that wait, which go before new readers */
    WaitQ wait;
} RwLock; /* the same, for one writer or any number of readers */
void sched_init(void);
void sched_init_cpu(Cpu *c); /* on c: what is running becomes its idle thread */
Thread *thread_spawn(void (*fn)(void *), void *arg, const char *name, int cpu); /* cpu -1: the next one round */
Thread *thread_create(void (*fn)(void *), void *arg, const char *name, int cpu, Proc *p); /* not running until thread_start;
                                                                                             p: the process it is the thread of */
void thread_start(Thread *t);
bool thread_bind(Thread *t, const uint64_t mask[MAX_CPUS / 64]); /* it runs on these from now on; false: there is none of them */
void thread_rank(Thread *t, int policy, int prio); /* its process's lock held */
void thread_may(Thread *t, uint64_t mask[MAX_CPUS / 64]);         /* on which it does */
void thread_as(Thread *new, Thread *t);                           /* on the same as t; not started yet */
void thread_drop(Thread *t); /* one that thread_create made and nobody started */
bool mutex_try(Mutex *m);
void mutex_lock(Mutex *m);
void mutex_unlock(Mutex *m);
bool rw_try(RwLock *l, bool write);
void rw_lock(RwLock *l, bool write);
void rw_unlock(RwLock *l);
void rw_again(RwLock *l); /* whoever holds it as a reader holds it once more, for somebody else to let go of */
void thread_leave_user(void); /* the running thread is done with its process: a kernel thread again, on the kernel's tables */
void thread_join(Thread *t); /* waits for it and frees it: every thread is joined exactly once */
[[noreturn]] void thread_exit(void);
void thread_yield(void);
void thread_sleep(uint64_t ns);
void thread_charge(Thread *t, uint64_t now); /* the calling thread: its time up to now is counted */
bool thread_waits(const Thread *t); /* it sleeps, for something or for a time */
void thread_times(Thread *t, uint64_t ns[2]); /* anyone's, added to ns */
extern uint32_t load_avg[3]; /* times 2048 */
uint32_t threads_running(void); /* the processes', now */
void load_start(void);
void cpus_rest(int of100); /* so much of the time every processor does nothing but answer interrupts, all at the same moments; 0: none. For one thread to call */
int thread_sleep_until(uint64_t deadline_ns, unsigned intr); /* TIMEDOUT, or INTERRUPTED by one of the ATT_ bits in intr */
void thread_cap(Thread *t, uint32_t cap);
void thread_attention(Thread *t, unsigned bits); /* sets t's ATT_ bits: a sleep that allows one ends, a thread in its program comes in */
void user_root_set(uint64_t root); /* interrupts off: this processor onto that address space (0: the kernel's alone) */
void sched(void);                /* interrupts off, no lock held: the next thread runs, and this returns when we do again */
void wq_sleep(WaitQ *q, Spin *l); /* l held: sleeps on q with l released, and holds l again when it returns */
int wq_wait(WaitQ *q, Spin *l, uint64_t deadline_ns /* 0: none */, unsigned intr /* ATT_ bits that end it too */);
void wq_wake(WaitQ *q, int n);    /* l held: up to n of q's sleepers made runnable */
#define ALL (1 << 30)             /* wq_wake: everybody */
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
    bool used; /* the kernel drives it */
    const char *driver; /* what Linux calls who drives it, or null */
    bool left; /* ... and is not to: the command line says it is a program's */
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
void pci_msix_off(PciDev *d);
void pci_msi_set(PciDev *d, int vec, uint32_t apic_id); /* one interrupt, for a device without MSI-X; vec 0: none any more */
bool pci_can_reset(PciDev *d, bool (*busy)(PciDev *)); /* busy: another of its bus that must not be reset with it */
bool pci_reset(PciDev *d, bool (*busy)(PciDev *)); /* as after power-on, but where firmware put it; it no longer reaches memory. Takes a while. False: there is no way to, or it did not come back */
void pci_quiet(PciDev *d); /* it reaches no memory any more, on return */

/* vfio.c: devices for programs */
void vfio_init(void);      /* what the command line leaves to programs (after pci_init) */
struct Space_;
void vfio_gone(struct Space_ *s); /* its memory is about to be given back: no device it had may write there any more */

/* nvme.c */
typedef struct BlkIo { /* a request under way */
    void (*done)(struct BlkIo *); /* called when it is, once, from an interrupt or with one's locks held: it may not sleep, nor ask a disk for anything */
    uint32_t left, result;
    uint16_t status; /* 0: it went well */
    WaitQ wait;      /* the driver's */
} BlkIo;
typedef struct {
    uint64_t start, count;
} BlkRun;
enum { BLK_RUNS = 256 };
typedef struct { /* what a disk is */
    PciDev *pci;
    int index; /* the controller's */
    uint32_t ns;
    char model[41], serial[21], rev[9];
} BlkFrom;
struct File;
typedef struct Blk {
    char name[16];
    const BlkFrom *from; /* or null */
    uint64_t nblocks;
    uint32_t block_size;
    int (*rw)(struct Blk *b, uint64_t lba, uint32_t n, void *buf, bool write); /* buf: direct-map memory; 0 or -1 */
    int (*pages)(struct Blk *b, uint64_t lba, const uint64_t *pa, uint32_t n, bool write); /* n whole pages of memory, wherever each is; the list lies inside one page */
    bool (*begin)(struct Blk *b, uint64_t lba, const uint64_t *pa, uint32_t n, bool write, BlkIo *io); /* the same without waiting: io->done is told. false: not now, and nothing was begun */
    int (*flush)(struct Blk *b); /* what has been written stays written if the power goes */
    int (*trim)(struct Blk *b, const BlkRun *r, uint32_t n); /* what is in these runs of blocks, BLK_RUNS at most, is wanted by nobody, and what is read there
                                    from now on may be anything. 0; -1: the disk would not; -2: it has not answered, and may do it yet. null: it knows nothing of this */
    bool ro;         /* nobody may write to it */
    long (*ioctl)(struct Blk *b, struct File *f, uint64_t what, uint64_t arg); /* or null: what else it can be asked; -ENOTTY: not that */
    void (*idle)(struct Blk *b); /* or null: nobody has it open or mounted any more */
    atomic_ulong writes; /* (part.c, of a whole disk) so many times something of it may have changed; */
    _Atomic uint32_t nmounted; /* and so many of its volumes are mounted */
    uint32_t ahead; /* what BLKRASET said, or 0: it changes nothing */
    uint32_t trim_unit; /* what it can forget is so many blocks at a time (a power of two), from a multiple of that on; less has no effect */
    void *dev;
    struct Blk *next;
} Blk;
extern Blk *blks;
/* part.c: every disk, each followed by its partitions if it has a table of them (GPT), as a list of their own; they are what /dev has */
void parts_find(void);
Blk *parts_first(void); /* the list itself: at the start only, when nobody changes it */
void parts_each(void (*f)(Blk *b, uint64_t rdev, void *arg), void *arg);
bool part_parted(const Blk *b); /* a disk that has a table */
enum { TAKE_WRITE /* open to write: always; but as long as a volume is mounted from it nothing is written */, TAKE_CLAIM /* for oneself, for as long as it is open; other programs may still write to it */, TAKE_UNDER /* to make another disk of, others too may be */, TAKE_MOUNT };
bool part_take(Blk *b, int how); /* false: something else has a part of it */
void part_leave(Blk *b, int how);
enum { BLK_MAJOR = 259 }; /* Linux's for such disks. No minor number is ever used again, so what an old one names is gone, and not another */
Blk *part_get(uint64_t rdev); /* or null. It stays until part_put, or as long as it is taken */
void part_put(Blk *b);
Blk *disk_new(Blk *of, uint64_t rdev);        /* a disk that comes while we run: its files, in /dev and /sys, come too. Null: no memory */
bool disk_gone(Blk *b, const char *more);     /* and goes, by what disk_new gave. False: somebody has it. more: what else is said of it */
void disk_size(Blk *b);                       /* `of` has another size now, or blocks of another */
int part_users(const Blk *b);                 /* how many have it, for whatever */
uint64_t part_rdev(const Blk *b);
long part_rescan(Blk *b); /* what partitions has it now? */
uint64_t part_seq(const Blk *b);              /* the disk's number, which no other gets */
void nvme_init(void);
/* usb.c: keyboards */
void usb_init(void);
void usb_shutdown(void);

void nvme_shutdown(void); /* the controllers told that the power is about to go */

/* An address: IPv6's 128 bits as a number, the first byte highest; IPv4's as IPv6 writes them (::ffff:a.b.c.d), which nobody sends as IPv6. 0: none, or
   any; ip4(0): any of IPv4's. One that means something only at one card (link-local: fe80::/10, ff02::/16) has the card's number in its second 16 bits,
   which are 0 on the wire and for programs. So one number is all that is asked of whom it is, whoever asks. */
typedef unsigned __int128 Ip;
static inline Ip ip4(uint32_t a) { return (Ip)0xffff << 32 | a; }
static inline Ip ip_mask4(uint32_t m) { return ~(Ip)0 << 32 | m; }
static inline bool is4(Ip a) { return a >> 32 == 0xffff; }
static inline bool ip_any(Ip a) { return !a || a == ip4(0); }
static inline bool ip_local(Ip a)
{
    uint32_t top = (uint32_t)(a >> 112);
    return (top & 0xffc0) == 0xfe80 || (top & 0xff0f) == 0xff02 || (top & 0xff0f) == 0xff01;
}
static inline int ip_card(Ip a) { return ip_local(a) ? (int)(a >> 96 & 0xffff) : 0; }
static inline Ip ip_bare(Ip a) { return ip_local(a) ? a & ~((Ip)0xffff << 96) : a; }
static inline Ip ip_on(Ip a, int card) { return ip_local(a) ? ip_bare(a) | (Ip)(uint16_t)card << 96 : a; }
static inline bool ip_wide(Ip a) { return is4(a) ? (uint32_t)a >> 28 == 14 : a >> 120 == 0xff; } /* to many: multicast */
static inline bool ip_self(Ip a) { return is4(a) ? (uint32_t)a >> 24 == 127 : a == 1; }          /* this machine, with or without a card */
static inline bool ip_takes(Ip bound, bool six /* only IPv6 */, Ip at) { return bound == at || (is4(at) ? bound == ip4(0) || (!bound && !six) : !bound); } /* one bound there has what comes to `at` */
static inline bool ip_clash(Ip a, bool asix, Ip b, bool bsix) /* they cannot both be bound to one port */
{
    int fa = a ? is4(a) ? 1 : 2 : asix ? 2 : 3, fb = b ? is4(b) ? 1 : 2 : bsix ? 2 : 3;
    return (fa & fb) && (a == b || ip_any(a) || ip_any(b));
}
static inline Ip ip_load(const uint8_t *p) /* as on the wire */
{
    uint64_t v[2];
    memcpy(v, p, 16);
    return (Ip)__builtin_bswap64(v[0]) << 64 | __builtin_bswap64(v[1]);
}
static inline void ip_store(uint8_t *p, Ip a)
{
    uint64_t v[2] = {__builtin_bswap64((uint64_t)(a >> 64)), __builtin_bswap64((uint64_t)a)};
    memcpy(p, v, 16);
}
enum { IP_TEXT = 48 };
const char *ip_text(char to[IP_TEXT], Ip a);

/* net.c: the network, and the cards driven so far: rtl8126.c; virtio.c, a virtual machine's */
typedef struct {
    const void *p;
    size_t n;
} Piece; /* of what goes out, which its driver puts together */
enum { NET_PIECES = 5 };
typedef struct { /* what is left to the card of a frame with TCP in it */
    uint16_t at, sum; /* the checksum of all from byte `at` on, to be put `sum` after that, where there is the sum of what it covers besides */
    uint16_t head, mss; /* mss not 0: to be cut up, into frames of so much data, each with the first `head` bytes, put right for it, before that */
} Rest;
typedef struct Nic {
    char name[8];
    uint8_t mac[6];
    bool up;       /* the link */
    uint32_t mbps;
    bool sums;     /* it does TCP's checksums, for frames of 60 bytes and more */
    bool six;      /* that, and what follows, for IPv6 as well */
    uint32_t most; /* ... and cuts up as much data as this at a time; 0: it does not */
    int (*send)(struct Nic *n, const Piece *p, int np, const Rest *rest, bool more); /* a whole frame without its check sequence, from anywhere: 0, or -1 if it could not go.
                                                                  rest: null if the frame is done;
                                                                  more: others follow at once, and then push(), before which the card need not hear of it */
    void (*push)(struct Nic *n);
    void (*stop)(struct Nic *n);                               /* nothing more in or out */
    void (*drain)(struct Nic *n);                              /* until what was sent has left our memory, but not for long; null: nothing to wait for */
    void *dev;
    PciDev *pci;
    const char *driver; /* what Linux calls it */
    /* ifaces.c: */
    char ifname[16]; /* what programs call it */
    int index;
    bool on; /* it is to be used */
    uint32_t mtu, mtu6; /* mtu6: what a router said, for IPv6; 0: nothing */
    struct NetNs *net;   /* the network it is in (nses.c); null: in none any more */
    struct Nic *peer;    /* the other end, of one that is made of nothing (veth.c) */
    const char *made;    /* what that is called; null: a card that one can touch */
    void (*gone)(struct Nic *n); /* or null: it is no more */
    bool bare;           /* what goes by it has no head of Ethernet's, though it is given one here: nobody has an address there (tun.c) */
    bool was_up;         /* what has been told of its link */
    _Atomic uint64_t older; /* igmp.c: until then its network's routers ask as they did once */
    int ask_left;        /* ndp.c: how often a router is still to be asked for, and when next */
    uint64_t ask_at, gone_at;
    uint64_t count[4]; /* bytes and frames that came and went, with their heads: NET_IN... Each is changed by one processor at a time */
} Nic;
typedef void (*UdpFn)(void *arg, Ip src, uint16_t sport, const uint8_t *data, size_t len, Ip dst, unsigned how /* ttl | tos << 8 | how much of it was checked << 16, 0: all */); /* in an interrupt. data null: what was sent there was refused */
/* ifaces.c: the cards by number (1: the machine itself), addresses and routes */
enum { NET_MOST = 32 /* cards, in one network */, NET_ADDRS = 64, NET_ROUTES = 256, NET_GROUPS = 64, ADDR_NOROUTE = 0x200, NET_IN = 0, NET_INS, NET_OUT, NET_OUTS };
static inline void net_went(Nic *n, size_t bytes, const Rest *r) /* a frame has gone, or many that the card makes of one (its driver's lock held) */
{
    size_t most = r && r->mss ? r->mss : bytes, more = r && r->mss ? (bytes - r->head + most - 1) / most : 1;
    n->count[NET_OUTS] += more, n->count[NET_OUT] += bytes + (more - 1) * (r ? r->head : 0u);
}
typedef struct {
    char name[16];
    uint8_t mac[6];
    bool loop, on, link;
    int index;
    uint32_t mbps, mtu;
    uint64_t count[4];
    Nic *nic;
} NetIf;
enum { ADDR_NODAD = 2, ADDR_TAKEN = 8, ADDR_TENTATIVE = 0x40, ADDR_FOREVER = 0x80 };
typedef struct {
    Ip ip, mask, bcast /* or 0 */;
    uint32_t metric, flags /* Linux's IFA_F_ */, valid, preferred /* seconds; ~0: for ever */;
    uint64_t since, asked; /* asked: tentative: when the others were asked whether it is theirs; 0: not yet */
    int card;
    uint8_t scope, proto;
    char label[16];
} NetAddr;
typedef struct {
    Ip dst, mask, gw, src;
    uint32_t metric, table;
    uint64_t until; /* 0: for ever */
    int card;
    uint8_t proto, scope, type, flags, pref /* among equals: 1 before 0 before 3 */;
} NetRoute;
typedef struct {
    Nic *nic; /* null: it stays here */
    Ip hop, src; /* whom to give it to; from which address of ours, 0 if there is none */
    int card;
    bool all; /* to everybody there */
} NetWay;
bool net_way_by(int card, Ip dst, NetWay *w); /* for a group of IPv4's: by that card */
uint32_t net_card_ip4(int card); /* its first address, or 0 */
bool net_way(Ip dst, NetWay *w); /* false: none leads there. From anywhere, as are the next five */
int net_to(Ip dst);
uint32_t net_primary(void); /* of IPv4's */
uint32_t net_mtu(Ip dst);
void net_too_big(Ip dst, uint32_t mtu); /* a router on the way there said so */
bool net_if(int index, NetIf *i);
bool net_from(int *index, NetIf *i); /* the same, or, if there is none, the next that there is */
void net_stir(void);
int net_named(const char *name);
uint32_t net_if_flags(const NetIf *i);
uint16_t net_if_type(const NetIf *i);
bool net_addr(int i, NetAddr *a);
bool net_route(int i, NetRoute *r);
long net_addr_set(const NetAddr *a, uint32_t how); /* how: netlink's words, CREATE 0x400, EXCL 0x200, REPLACE 0x100. A thread; so are the rest */
long net_addr_drop(int index, Ip ip, Ip mask);
bool net_addr_taken(Ip ip); /* somebody else has it, a tentative one of ours; false: none is so. From anywhere */
enum { ROUTE_SAME = 0x10000 }; /* net_route_set's how: another is replaced only if it leads the same way */
long net_route_set(NetRoute r, uint32_t how);
long net_route_drop(const NetRoute *r);
long net_if_set(int index, const char *name, int on, uint32_t mtu);
bool net_if_new(Nic *n);
long net_join(Ip group, int card, bool in); /* what is sent to that group is for us, too, as often as it was said and not taken back */
bool net_group(int i, Ip *group, int *card); /* the i-th; card: where it was said, for one that is not local */
enum { K6_DISABLE, K6_ACCEPT_RA, K6_AUTOCONF, K6_GEN, K6_DAD, K6_ACCEPT_DAD, K6_MTU, K6_FORWARD, K6_DEFRTR, K6_PINFO, K6_RA_MTU, K6_ONLY /* bindv6only: of all */, K6_INERT /* and more */, K6_COUNT = K6_INERT + 12, K6_ALL = 0, K6_DEFAULT = NET_MOST + 2 };
/* A network: cards, addresses, ways and sockets that have nothing to do with those of others. Whoever does something for one of them (a socket's, a card's that
   has got a frame) is in it for so long: that is what net_now() says, and else it is the one of the running process. */
typedef struct NetNs {
    struct NetNs *next; /* (ifaces.c) all of them */
    bool lo;            /* its loopback address is in use */
    atomic_ulong looped[2]; /* bytes and datagrams that went to itself */
    Nic *nics[NET_MOST];    /* by index, from 2 on; null: a gap */
    atomic_int nnics;       /* so far there are some */
    struct {
        NetAddr addr[NET_ADDRS];
        NetRoute route[NET_ROUTES];
        struct {
            Ip ip;
            int card, times;
        } group[NET_GROUPS]; /* times 0: a free place */
        int naddr, nroute;
    } now;
    int knob6[NET_MOST + 3][K6_COUNT];
    struct Ns *ns; /* what it is as a namespace: refs, user */
} NetNs;
NetNs *net_now(void);
NetNs *net_enter(NetNs *n); /* what it was before, for the same call to go back to; null: the process's */
#define IN_NET(n, call) ({ NetNs *was_ = net_enter(n); __typeof__(call) r_ = (call); net_enter(was_); r_; })
NetNs *net_ref(NetNs *n);
void net_put(NetNs *n);
NetNs *net_of(Nic *n); /* with a reference; null: in none any more */
bool net_can(int cap); /* the running thread may do that to the network it is in */
void net_begin(NetNs *n); /* a new one */
void net_gone(NetNs *n); /* a thread: nobody has it any more */
long net_if_put(Nic *n, NetNs *to, const char *name /* or null: the one it has, or "NAME%d" */); /* a thread: into another network, or into its first */
long net_if_away(Nic *n); /* a thread: it is no more, nor is its peer */
void arp_forget(const Nic *n);
long veth_new(const char *kind, const char *name, NetNs *there, const char *other, uint32_t mtu); /* veth.c: a card made of nothing, or a pair */
void veth_free(Nic *n);
Nic *veth_card(const char *kind); /* one of nobody's, to make something of; null: no memory */
int net_queue(Nic *to, const Piece *p, int np); /* net.c: a frame for a card, that a thread brings in as an interrupt would */
int net_knob6(int card /* or K6_ALL, K6_DEFAULT */, int which); /* /proc/sys/net/ipv6 */
long net_knob6_set(int card, int which, int to);
void net_ifs_init(void);
void sys_net(const NetIf *i, bool gone), sys_net_text(const char *card, const char *name, const char *t);
void sys_net_named(int index, const char *was); /* sysdev.c: a card has another name */
long net_ioctl(uint64_t cmd, uint64_t arg);
/* netlink.c: who listens is told */
void netlink_link(int index);
void netlink_unlink(const NetIf *i);
void netlink_addr(bool gone, const NetAddr *a);
void netlink_route(bool gone, const NetRoute *r);
size_t arp_list(int i, Ip *ip, uint8_t mac[6], int *card); /* the i-th address that a card is known for; false: there is no more */
/* packet.c: programs that see frames, or whole datagrams, themselves */
extern atomic_int packet_taps, packet_raws;
void packet_frame(Nic *n, const uint8_t *f, size_t len, bool good, bool out); /* one has come, or is about to go */
void packet_loop(const uint8_t *ip, size_t len);
void packet_ip(Ip src, Ip dst, uint8_t proto, uint8_t ttl, const uint8_t *ip, size_t skip, size_t len); /* a datagram for us; its data after `skip` */
int net_frame(Nic *n, const uint8_t *f, size_t len); /* a program's frame goes out: 0, or -1 */
int net_proto(Ip src, Ip dst, uint8_t proto, uint8_t ttl, const void *data, size_t len); /* a program's datagram of another protocol: 0, or -1 */
/* ndp.c: what IPv6 has in place of ARP and DHCP, and its ICMP */
void icmp6_in(Ip src, Ip dst, uint8_t ttl, Nic *n, const uint8_t *mac, const uint8_t *m, size_t len, bool one); /* n, mac: where it came from, or null; one: it is to us alone */
void ndp_ask(Nic *n, Ip src, Ip whose, const uint8_t *mac); /* whose address that is; mac: only to this one; src 0: whether anybody has it */
void ndp_ready(int card); /* it has an address there: routers can be asked for */
void ndp_heard(void); /* what routers have said meanwhile */
uint64_t ndp_work(uint64_t now);
void ndp_heard(void); /* what waits for a thread, or its time; when there is more, or 0 */
void ndp_member(int card, Ip group, bool in);
Ip ndp_own(const Nic *n, Ip net); /* our address in a network of 64 bits */
int net_via(Nic *n /* null: by the routes */, const uint8_t *mac, Ip src, Ip dst, uint8_t proto, uint8_t ttl, const uint8_t *data, size_t len); /* from anywhere */
void net_learn(Nic *n, Ip ip, const uint8_t *mac, bool add);
void net_refused(Ip src, uint16_t sport, Ip dst, uint16_t dport); /* UDP we sent from src found nobody */
void net_dns6(const Ip *who, int n, uint64_t until);
uint32_t net_pseudo(Ip src, Ip dst, uint8_t proto, size_t len); /* what a checksum covers besides: summed */
extern int net_ncards;
void net_init(void);
size_t net_names(char *t, size_t cap);                  /* a process: who knows names, as /etc/resolv.conf says it; its length */
void net_shutdown(void);                                /* before the power goes, or the machine starts again */
void net_attach(Nic *n);                                /* a driver has a card ready */
void net_rx(Nic *n, const uint8_t *frame, size_t len, bool good); /* ... and a frame from it, in its interrupt; good: it says that TCP's or UDP's checksum is right */
void net_rx_end(void);                                  /* ... and that was the last for now: on the same processor, no interrupts in between */
size_t net_gather(uint8_t *to, size_t cap, const Piece *p, int np); /* the pieces, one after the other; how much it is, or 0 if it is more than cap */
void net_link(Nic *n);                                  /* ... and its link went up or down */
int udp_listen(Ip ip, uint16_t port, UdpFn fn, void *arg, bool share, bool six, bool lite /* UDP-Lite's */); /* datagrams to that port (0: one we choose) at that address (0: any of ours; six: of IPv6's) go to fn; the port, or -1. share: others may have it too, who say the same */
void udp_unlisten(void *arg, uint16_t port); /* fn is not running any more on return */
extern uint32_t net_loop_bad;                           /* n: of TCP's segments to ourselves one in n is lost, and one in n overtakes those waiting */
Ip net_src(Ip dst);                                     /* the address we would speak to dst from; 0: we have none */
bool net_reach(Ip dst);                                 /* a thread: true once it is known where datagrams to dst go */
int ip_send(Ip src, Ip dst, const uint8_t *hdr, size_t hlen, const Piece *p, int np, uint32_t mss, bool more); /* a segment of TCP's, whose
                                                           checksum is seen to, from anywhere, without waiting: 0, or -1. np: at most 2; more
                                                           data than mss, if net_most() allows it, goes as several; more: as a card's send, and ip_push() at the end */
uint32_t net_most(Ip dst);                              /* so much data goes there in one ip_send, for the card to cut up; 0: a segment at a time */
void ip_push(void);
uint32_t net_sum(const uint8_t *p, size_t n, uint32_t s); /* the Internet checksum: summed, */
uint16_t net_fold(uint32_t s);                          /* ... and folded and inverted */
enum { NET_WAIT = 1, NET_MORE = 2, NET_QUIET = 4 /* what goes to a group is not heard here */, NET_CARD = 8 /* times the card's number: what goes to a group of IPv4's goes there */, NET_TOS = 1 << 23 /* times the byte that says what kind of service it wants */ };
#define NET_CARD_OF(how) (((how) & (NET_TOS - 1)) / NET_CARD)
int udp_send(Ip src /* any: the one we would use */, Ip dst, uint16_t sport, uint16_t dport, const void *data, size_t len, uint8_t ttl, int how, int cover /* -1; or UDP-Lite's */); /* WAIT: a thread, which may sleep
                                                           until it is known whose the address is; 0, or -1 */
void netcon_flush(void);                                /* the rest of the log to the network console, now */
void rtl8126_init(void);
void virtio_init(void);

/* tcp.c: connections; sock.c: sockets, as Linux's calls see both them and UDP */
typedef struct Tcp Tcp;
typedef struct {
    uint64_t sent, again, silences, ahead; /* segments with data: sent, sent again; times the clock had to ask for that; kept until their turn */
} TcpCounts;
TcpCounts tcp_counts(void);
void tcp_init(void);
void tcp_in(Ip src, Ip dst, const uint8_t *seg, size_t len, bool good); /* a segment for us, in an interrupt; good: its checksum was looked at */
void tcp_in_end(void);                                            /* ... and no more for now, as net_rx_end */
void tcp_too_big(Ip lip, Ip rip, const uint8_t *seg, uint32_t mtu); /* a router on the way: the segment that begins so (8 bytes) did not go through */
Tcp *tcp_new(bool six);
bool tcp_bound(const Tcp *c);
void tcp_only(Tcp *c, bool six); /* what listens at any address does so only for IPv6 */
/* what there is to say of a socket */
typedef struct {
    int type, state; /* state: Linux's number, a TCP connection's; 1: connected, 7: not, 10: it listens */
    Ip lip, rip;
    bool six, only; /* of IPv6's; and only for that */
    uint32_t in, out, uid; /* in, out: what waits to be read, and has not gone; of one that listens, connections: that wait, that may */
    uint16_t lport, rport;
    uint64_t ino; /* its file's number; 0: no program has it any more */
    char path[110]; /* "@..." for one that is in no tree */
} SockInfo;
size_t tcp_list(SockInfo *to, size_t room), udp_list(SockInfo *to, size_t room), local_list(SockInfo *to, size_t room); /* all of them: how many there are, of which `room` are told */
void tcp_owned(Tcp *c, uint64_t ino, uint32_t uid); /* whose it is; before anybody can hear of it, or it can go */
long tcp_bind(Tcp *c, Ip ip, uint16_t port, bool early);
long tcp_listen(Tcp *c, int backlog);
long tcp_connect(Tcp *c, Ip ip, uint16_t port, bool nonblock);
Tcp *tcp_accept(Tcp *c, bool nonblock, long *err);
enum { READ_NOWAIT = 1, READ_ALL = 2, READ_PEEK = 4 }; /* all: it waits for n bytes, not just for some; peek: what is read stays there */
long tcp_read(Tcp *c, uint64_t ubuf, uint64_t n, unsigned how, uint64_t before); /* into the calling process's memory. before: how much the same call
                                                                     has read already; a peek goes on after that, and an error is left for the next call */
long tcp_write(Tcp *c, uint64_t ubuf, uint64_t n, bool nonblock, bool more);
typedef enum { TCP_SMOST, TCP_RMOST, TCP_RPATIENCE, TCP_WPATIENCE, TCP_HARD, TCP_ALIVE, TCP_CORK, TCP_IDLE, TCP_GAP, TCP_MOST } TcpWant;
void tcp_want(Tcp *c, TcpWant what, uint64_t v); /* what a socket's options say of it; times in ns */
bool tcp_listens(const Tcp *c), tcp_over(const Tcp *c);
uint32_t tcp_left(Tcp *c, bool out);
void tcp_disconnect(Tcp *c);
long tcp_shutdown(Tcp *c, bool rd, bool wr);                      /* nothing more will be read, or written; a listener does not listen any more */
void tcp_gone(NetNs *net);
void tcp_close(Tcp *c);                                           /* the process is done with it; it ends by itself */
uint32_t tcp_poll(Tcp *c, uint32_t stamp[2]);
int tcp_error(Tcp *c);                                            /* what went wrong, once */
void tcp_names(Tcp *c, Ip *lip, uint16_t *lport, Ip *rip, uint16_t *rport);
/* pieces.c: a piece of a datagram, of which `more` follow it, has come. The whole, if that was the last of it, with the head that was before the first: to be freed */
uint8_t *pieces_add(Ip src, Ip dst, uint32_t id, uint8_t proto, const uint8_t *head, size_t hn, const uint8_t *data, size_t off, size_t n, bool more, size_t *len);
void pieces_init(void);
/* igmp.c: the groups of IPv4's, as routers and switches hear of them */
void igmp_member(int card, Ip group, bool in);
void igmp_in(Nic *n, const uint8_t *m, size_t len);
typedef struct { /* the groups a socket is in: sock.c */
    int n, card[20];
    Ip ip[20];
} Joined;
long joined_one(Joined *j, bool in, Ip ip, int card);
long joined_set(Joined *j, uint64_t opt, uint64_t uval, uint64_t ulen, int card);
void joined_end(Joined *j);
long inet_in(int family, int card, uint64_t uaddr, uint64_t len, Ip *ip, uint16_t *port), inet_out(int family, uint64_t uaddr, uint64_t ulen, Ip ip, uint16_t port); /* struct sockaddr_in, sockaddr_in6 */
bool sock_syscall(Proc *p, uint64_t nr, const uint64_t a[6], long *r); /* false: not a call about sockets */

/* initrd.c: the files the loader brought, a tar archive in memory */
typedef struct {
    char name[260];
    const char *link; /* a symbolic link's target (not NUL-terminated past 100 bytes) */
    char type;        /* '0' a file, '5' a directory, '2' a symbolic link */
    uint32_t mode;
    const void *data;
    uint64_t size;
} InitrdFile;
bool initrd_next(uint64_t *pos, InitrdFile *f); /* the file at *pos (0 at first), and *pos moved past it; false at the end */

/* What Linux's system calls answer when they fail, negated. ERESTART, ENOHAND and EREST never reach a program, but who traces it sees them, by Linux's numbers: a call
   that a signal interrupted before it did anything, to be made again or to fail with EINTR (sig.c). */
enum { EPERM = 1, ENOENT = 2, ESRCH = 3, EINTR = 4, EIO = 5, ENXIO = 6, E2BIG = 7, ENOEXEC = 8, EBADR = 53, EBADF = 9, ECHILD = 10, EAGAIN = 11, ENOMEM = 12,
       EACCES = 13, EFAULT = 14, ENOTBLK = 15, EBUSY = 16, EEXIST = 17, EXDEV = 18, EROFS = 30, ENODEV = 19, ENOTDIR = 20, EISDIR = 21, EINVAL = 22, ENFILE = 23,
       EMFILE = 24, ENOTTY = 25, ETXTBSY = 26, EFBIG = 27, ENOSPC = 28, ESPIPE = 29, EPIPE = 32, ESTALE = 116, EDOM = 33, ERANGE = 34, EDEADLK = 35, ENAMETOOLONG = 36, ENOLCK = 37, ENOSYS = 38, ENODATA = 61,
       ENOTEMPTY = 39, ELOOP = 40, EOVERFLOW = 75, ENOTSOCK = 88, EDESTADDRREQ = 89, EMSGSIZE = 90, EPROTOTYPE = 91, EPROTONOSUPPORT = 93, EOPNOTSUPP = 95,
       EAFNOSUPPORT = 97, ENOPROTOOPT = 92, ESOCKTNOSUPPORT = 94, ECANCELED = 125, EADDRINUSE = 98, EADDRNOTAVAIL = 99, ENETDOWN = 100, ENETUNREACH = 101, ECONNABORTED = 103, ECONNRESET = 104, ENOBUFS = 105,
       EISCONN = 106, ENOTCONN = 107, ETIMEDOUT = 110, ECONNREFUSED = 111, EHOSTUNREACH = 113, EALREADY = 114, EBADFD = 77, EINPROGRESS = 115,
       ERESTART = 512, ENOHAND = 514 /* the same, but if a handler has run it fails with EINTR whatever that one says */, EREST = 516 /* and it goes on for the time that was left */, EIDRM = 43, ENOMSG = 42 };

/* fs.c: files. One tree, in memory, that starts as the initrd's contents; pipes; what each process has open. */
typedef struct Node Node; /* a file, directory, symbolic link or device in the tree */
typedef struct Mount Mount; /* mount.c */
typedef struct Cgroup Cgroup; /* cgroup.c */
typedef struct UserNs UserNs;   /* nses.c */
typedef struct View View;       /* what a process sees mounted where */
typedef struct {
    Mount *m; /* null: it is of no mount (a pipe) */
    Node *n;
} Place;
typedef struct Image Image; /* image.c */
typedef struct File File;
typedef struct Files Files; /* a process's open files, by number */
typedef struct {
    bool seek; /* it has a position (a file, not a stream): reads and writes go one at a time, each from where the last ended */
    long (*read)(File *f, uint64_t buf, uint64_t n, uint64_t off); /* buf: the calling process's memory */
    long (*write)(File *f, uint64_t buf, uint64_t n, uint64_t off);
    long (*ioctl)(File *f, uint64_t cmd, uint64_t arg);
    long (*map)(File *f, uint64_t off, uint64_t len, bool write, uint64_t *pa); /* a device's: where its memory is, for mmap to map as it is, or an error; more than 0: only so much of it is in one piece, and it is asked for the rest */
    bool combine; /* that is mapped so that writes go there a line at a time */
    uint64_t (*size)(const File *f); /* where its end is, if it is not in the tree */
    uint32_t (*poll)(File *f, uint32_t stamp[2]); /* what it is ready for now, poll(2)'s bits; none: always for reading and writing. The stamp,
                               for epoll, is another whenever there has been, since the last, [0] more to read, [1] no room to write */
    const char *name; /* what /proc calls one that is not in the tree */
    void (*close)(File *f); /* the last reference to f went */
    long (*many)(File *f, void *where /* fs.h's Where */, uint64_t total, bool write); /* readv and writev, where the pieces belong together: a message. -ENOSYS, or null: they are done one after the other */
} FileOps;
struct File {
    const FileOps *ops;
    atomic_int refs; /* numbers in processes' tables, system calls under way */
    uint32_t flags;  /* open(2)'s */
    Mutex lock;      /* off */
    uint64_t off;
    Node *node;      /* null: a socket and the like */
    Node *_Atomic held; /* such a one's locks, once there have been any (locks.c) */
    Mount *mount;    /* the one it was reached by, or null */
    void *priv;
    bool only;       /* a disk that nobody else may have for himself (part.c) */
    bool given;      /* its owner has sent it to another program (vfio.c) */
    struct View *loose; /* what goes with it (mountfd.c) */
    bool owned;      /* sigio.c knows something of it */
    struct Watch *watch; /* the epolls that ask about it (epoll.c) */
};
#define FD_MAX 65536 /* no process has more open files */
#define PATH_MAX 4096 /* a path's length, with its NUL */
void fs_init(void);
void vols_rest(void); /* mfs.c: after that: every ext4 is as if it had been unmounted */
void fs_sync(void); /* before the machine stops: what the disks do not have yet */
Node *fs_exec(Proc *p, const char *path, char **real, bool *bare /* it gives nobody rights */, Mount **m /* where, with a reference */, long *err); /* the program a path names, for p; or null and why not. *real: its path with no
                                                                     links in it, to be freed; null if there was no memory for it */
long node_read(Node *n, void *buf, uint64_t len, uint64_t off); /* a regular file's contents into kernel memory */
void node_put(Node *n);
Node *node_ref(Node *n);
void place_put(Place p);
void mount_put(Mount *m);
Place fs_root(View **ns); /* "/" as the kernel has it, and that view, with references */
long view_own(Proc *p, struct UserNs *u); /* p gets a view of its own, u's, a copy of the one it has */
long view_enter(Proc *p, View *v);
void view_free(View *v);
bool view_chrooted(Proc *p); /* its root is not that of its view */

Files *files_new(void);          /* with the console as 0, 1 and 2 */
Files *files_copy(Files *fs);    /* fork: the same open files under the same numbers */
Files *files_ref(Files *fs);
long files_own(Proc *p); /* what it shares with another process becomes its own */
void files_put(Files *fs);
void files_exec(Files *fs);      /* exec: those marked close-on-exec go */
File *fd_get(Proc *p, uint64_t fd); /* with a reference, for file_put; or null */
void file_put(File *f);
Place file_place(File *f); /* (no reference) */
bool file_zeroes(File *f); /* /dev/zero */
bool file_only_place(File *f); /* it was opened with O_PATH */
bool file_sealed(File *f); /* against being written to */
bool node_shares(File *f, bool write); /* does mmap with MAP_SHARED give the file itself? */
long file_kept(File *f, bool write), file_copied(File *f, uint64_t buf, uint64_t n, uint64_t off); /* one that is to be mapped: what a program is the server of is fetched, or cannot be; and then its contents, into the running program */
struct Node *node_private(File *f); /* the file whose contents mmap may share out copies of (library.c), or null */
long node_map(File *f, uint64_t root, uint64_t va, uint64_t len, uint64_t off, uint64_t flags); /* then: so */
File *file_new(const FileOps *ops, uint32_t flags, Node *n); /* an open file that is not of the tree, with one reference */
long fd_install(Proc *p, File *f, bool cloexec);             /* ... under the lowest free number, or an error */
long fd_make(Proc *p, const FileOps *ops, void *priv, uint32_t flags); /* a new one, open for both: its number. flags: O_NONBLOCK, O_CLOEXEC; priv: from kmalloc, gone if this fails */
long fd_install2(Proc *p, File *f[2], bool cloexec, uint64_t ufds); /* two, whose numbers the program gets at ufds; the references are taken, whatever comes of it */
void fd_drop(Proc *p, uint64_t fd);                          /* close(2) */
bool fs_syscall(Proc *p, uint64_t nr, const uint64_t a[6], long *r); /* false: not a call about files */
void poll_notify(void); /* something poll(2) could be waiting for has changed */
enum { POLLIN = 1, POLLPRI = 2, POLLOUT = 4, POLLERR = 8, POLLHUP = 0x10, POLLNVAL = 0x20, POLLRDHUP = 0x2000 };
uint32_t poll_bits(File *f, uint32_t stamp[2]); /* f's poll, whatever kind it is */
uint64_t poll_begin(void);                      /* before looking at what may be ready: what poll_sleep then has to be told */
int poll_sleep(uint64_t gen, uint64_t deadline /* 0: for ever */); /* nothing was: until something has changed since (WOKEN), or as wq_wait */
uint64_t poll_deadline(uint64_t ns);            /* that long from now; 1, which is not to wait at all, for no time */

/* epoll.c: epoll and eventfd */
bool epoll_syscall(Proc *p, uint64_t nr, const uint64_t a[6], long *r); /* false: another call */
void epoll_gone(File *f);
File *eventfd_get(Proc *p, uint64_t fd); /* with a reference; null: no such file, or another kind */
void eventfd_signal(File *f);            /* one more; from an interrupt, too */

/* tty.c: the terminal, which is the console and what is typed at the serial port */
extern const FileOps tty_ops;
typedef struct Tty Tty; /* a terminal */
extern const FileOps ptm_ops; /* the other end of a pseudo-terminal */
long tty_open(File *f);          /* f->node says which: /dev/tty, /dev/console, /dev/ptmx, /dev/pts/N */
void tty_put(Tty *y);
Tty *tty_inherit(Proc *p);       /* p's controlling terminal, with a reference, or null */
void tty_console(Proc *p);       /* p's is the console */
void tty_leave(Proc *p, bool end); /* p is without one: it begins a session, or ends */
void tty_info(Proc *p, int *dev, int *pgrp); /* (sig) for /proc: device number and foreground group, or 0 and -1 */
int dev_pts(Node *pts, uint64_t rdev); /* fs.c: /dev/pts/N comes: N, or -1; pts: that directory */
void dev_pts_gone(Node *pts, int number);
Node *dev_pts_of(File *ptmx); /* with a reference */ /* fs.c: /dev/pts/N comes or goes */
long pts_open(Proc *p, Node *pts, int number, uint64_t flags); /* fs.c: open(2) of /dev/pts/N, wherever that is */
void tty_init(void);
void tty_key(const char *s, size_t n); /* the same, a keyboard's: for the terminal that is seen */
bool vt_turn(int n);           /* /dev/ttyN is seen, or, 0, the console */
int vt_active(uint32_t *stamp); /* which one is; another stamp when that has changed */
long tty_hangup(Proc *p);      /* vhangup(2) */
void tty_input(char c);        /* something was typed at the console from afar; from an interrupt */
void tty_screen(void); /* the screen is the terminal, if there is no serial port: its size */

/* proc.c: processes and their threads; sys.c: Linux's system calls, so that a static Linux binary runs unchanged */
typedef struct Vma {
    uint64_t start, end;
    struct Vma *next;
} Vma;
typedef struct DevMap { /* a device's memory in a program's */
    uint64_t start, end;
    File *f; /* it stays open as long */
    struct DevMap *next;
} DevMap;
typedef struct Space_ { /* an address space and what is where in it: shared by a process's threads, lent to a vfork child */
    atomic_int refs;
    uint64_t root;      /* the top-level page table (vm.c) */
    Mutex lock;         /* what is below; held by whoever maps, unmaps or copies */
    uint64_t brk0, brk; /* the heap after the image: where it began, where it ends */
    uint64_t aux[20][2]; /* what else its program was told there (auxv) */
    uint64_t args[3];   /* on its stack: where the arguments begin, where they end and the environment begins, and where that ends */
    uint32_t nareas;    /* how many of them */
    struct MapArea *areas; /* what the process asked for, and may do, where (areas.c): only to be told */
    Vma *vmas;          /* the ranges mmap gave out, highest first, neighbours merged */
    Vma *undumped;      /* those that are not to be in a core file (MADV_DONTDUMP) */
    Vma *unforked;      /* the ranges, of all that is mapped, that a child is not to have (MADV_DONTFORK), in the same order */
    Vma *locked;        /* and those that mlock has been asked for: nothing of them goes to swap */
    Vma *wiped;         /* and those that a child has without their contents (MADV_WIPEONFORK) */
    struct Aio *aios;   /* aio.c */
    struct ShmAt *shms; /* where System V's shared memory is (ipc.c) */
    DevMap *devs;       /* of them, those that are a device's */
    Image *image[2];    /* the pages it shares with others that run the same program, and the same dynamic linker, or null */
    RwLock lent;        /* held for reading while a disk writes straight into its pages or reads from them: none is given back meanwhile (after `lock`, and after a file's) */
    bool upfront; /* memory is there when it is mapped (mlockall) */
    bool looks;   /* some of it is PTE_LOOK, or was */
    bool pinned;  /* somebody knows where its pages are: none goes to swap */
    uint64_t hand; /* (lock) as far as swap.c has looked at it */
    struct Space_ *later;
    struct Share *shares; /* the files on volumes that it has mapped shared (share.c) */
} Space;
typedef struct { /* what a process does about a signal: sigaction(2)'s structure, as the kernel gets it */
    uint64_t handler, flags, restorer, mask;
} SigAct;
typedef struct { /* supplementary groups, in order; never changed */
    atomic_int refs;
    uint32_t n, id[];
} Groups;
/* nses.c: namespaces. Each begins with an Ns */
enum { NS_MNT, NS_UTS, NS_IPC, NS_USER, NS_PID, NS_NET, NS_CGROUP, NS_TIME, NS_KINDS, NS_KIDS = NS_KINDS, NS_LATER /* not kinds: the numbers and the time that its children get */ };
typedef struct Ns {
    atomic_int refs;
    uint8_t kind;
    uint64_t ino;
    UserNs *user; /* whose it is; of a user namespace the one it was made in, null for the first */
    struct Ns *later; /* nses.c: waits to be taken away */
} Ns;
typedef struct {
    uint32_t in, out, n; /* out: as the kernel knows them */
} IdRun;
typedef struct {
    uint32_t n;
    IdRun v[];
} IdMap;
struct UserNs {
    Ns ns;
    int level;
    uint32_t owner, group; /* who made it */
    bool no_groups;        /* setgroups is not to be had in it */
    _Atomic(IdMap *) map[2]; /* users, groups; null: nobody has a name there yet */
};
typedef struct PidNs {
    Ns ns;
    int level;
    struct PidNs *parent;
    atomic_int next;
    Proc *first; /* its number 1: with it all of them end */
    bool over;
    WaitQ gone; /* (all these but `next`: proc.c's lock) */
} PidNs;
typedef struct {
    Ns ns;
    char host[65], domain[65];
} Uts;
typedef struct {
    Ns ns;
    Cgroup *root; /* what "/" is to it */
} CgNs;
typedef struct IpcNs IpcNs;
typedef struct {
    Ns ns;
    NetNs net;
} NetSpace;
long ns_fd(Ns *s /* the reference is taken */); /* nses.c: a number for it, in the running process */
typedef struct TimeNs { /* the clocks that count from boot, except that there they are ahead of it, or behind */
    Ns ns;
    int64_t mono, boot; /* by so many ns */
    atomic_bool used;   /* there is a process in it: they stay as they are */
    uint64_t root;      /* its clock's page, as programs are to have it (vdso.c); 0: as everybody has it */
} TimeNs;
extern TimeNs time0;
int64_t clock_ahead(uint64_t clock); /* that, for the running thread */
typedef struct Nses { /* what a thread sees; many have the same */
    atomic_int refs;
    Uts *uts;
    PidNs *kids; /* where its children go */
    CgNs *cg;
    IpcNs *ipc;
    NetSpace *net;
    TimeNs *time, *later; /* later: from its next program on, and its children's */
} Nses;
extern NetSpace netspace0;
#define net0 (netspace0.net) /* the machine's own: where its cards are to begin with */
/* ipc.c: System V's shared memory, semaphores and messages, and POSIX's queues */
extern IpcNs ipc0;
extern const size_t ipc_size;
void ipc_new(IpcNs *ns);
void ipc_gone(IpcNs *ns);
void nses_init(void);
bool ipc_syscall(Proc *p, uint64_t nr, const uint64_t a[6], long *r); /* false: not a call about these */
void sem_exit(Proc *p);
void shm_drop(Space *s, uint64_t start, uint64_t end);
bool shm_fork(Space *to, const Space *from);
void shm_mapped(Space *s, void *at, void *m, uint64_t addr, uint64_t len);
long mem_unmap(Space *s, uint64_t addr, uint64_t len);
long aio_syscall(Proc *p, uint64_t nr, const uint64_t a[6]);
void aio_drop(Space *s);
long mem_advise(Space *s, uint64_t addr, uint64_t len, uint64_t how); /* madvise */
int sock_error(File *f); /* what a connection ended with, once */
typedef struct Uring Uring;
bool uring_is(const File *f);
#ifdef __aarch64__
bool render_is(const File *f); /* arm64/render.c: a GPU for programs */
File *render_memory(File *f, uint64_t *off); /* what is mapped there of it, and where in that; or null */
#else
static inline bool render_is(const File *) { return false; }
static inline File *render_memory(File *, uint64_t *) { return nullptr; }
#endif
File *uring_memory(File *f, uint64_t *off, uint64_t len);
long uring_files(Uring *r, uint64_t ufds, uint32_t at, uint32_t n);
long uring_syscall(Proc *p, uint64_t nr, const uint64_t a[6]);
bool packet_is(File *f); /* packet.c */
File *packet_ring(File *f, uint64_t len);
long file_mmap(Proc *p, uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags, File *file, uint64_t off, void *at, void *m); /* sys.c */
extern UserNs user0;
extern PidNs pids0;
extern Nses nses0;
uint64_t ns_number(void);
Ns *ns_ref(Ns *s);
void ns_put(Ns *s); /* or null */
Nses *nses(void);   /* the running thread's */
Nses *nses_ref(Nses *s);
void nses_put(Nses *s);
uint32_t id_in(const UserNs *u, int group, uint32_t id);  /* as the kernel knows it; ~0: nobody is called that there */
uint32_t id_out(const UserNs *u, int group, uint32_t id); /* and back */
UserNs *user_here(void);
uint32_t uid_said(uint32_t id), gid_said(uint32_t id); /* to the running thread: 65534 for one that has no name there */
uint32_t uid_said_to(const Proc *p, uint32_t id);
bool user_below(const UserNs *u, const UserNs *top);
long spaces_own(Proc *p, uint64_t flags, Nses **s);
long sys_unshare(Proc *p, uint64_t flags);
long sys_setns(Proc *p, uint64_t fd, uint64_t flags);
void uts_name(bool domain, char s[65]);
long uts_set(bool domain, const char *t, size_t n);
typedef struct { /* who a process is and what it may do (cred.c) */
    UserNs *user; /* (with a reference) the capabilities are over what is his */
    uint32_t uid, euid, suid, fsuid, gid, egid, sgid, fsgid;
    uint64_t eff, perm, inh, bound, amb; /* capabilities */
    uint8_t secure; /* its securebits */
    bool no_new;    /* no program it starts gives it more */
    bool hidden;    /* it had other rights before, or its program is not for all to read: only root looks into it */
    bool raised;    /* its program has given it rights that whoever started it need not have */
    Groups *groups; /* or null: none */
} Cred;
typedef struct Secret Secret;
long keys_syscall(uint64_t nr, const uint64_t a[6]); /* keys.c: add_key, request_key, keyctl */
void keys_fork(Proc *child, Proc *of), keys_gone(Secret **k /* a thread's or a process's, or null */);
long proc_parent_session(Proc *p, Secret *k, Secret **was); /* p's parent has that as its session's ring from now on, if it is whom p is; and what it had */
struct Proc {
    int pid, pgid, sid; /* as the kernel knows them */
    PidNs *pids;        /* where it has its number */
    int nr[PID_DEEP], gr[PID_DEEP], se[PID_DEEP]; /* pid, pgid and sid as each level of namespaces knows them, down to its own; 0: it does not */
    Cred cred; /* (sig) */
    char name[16];
    Space *space;
    Files *files;
    View *ns; /* (sig, tree) */
    Cgroup *_Atomic cg; /* (cgroup.c's lock) null once it has ended */
    uint64_t billed[2]; /* (the same) of its time, what its group has been told of */
    Place cwd, root; /* (sig, tree) the directory it is in, and what "/" is for it */
    char *exe; /* (sig) the path of its program (/proc/self/exe), or null */
    struct Undone *undo; /* (ipc.c) */
    uint64_t born; /* when it was made (now_ns) */
    uint32_t corebits; /* (coredump_filter) what goes into a core file */
    Secret *session, *keyring; /* keys.c */
    uint32_t loginuid; /* only kept, as */
    int adj;       /* oom_score_adj: only kept */
    int pdeath;    /* the signal it wants when its parent ends (prctl) */
    Tty *tty;      /* (sig) the terminal its session had when it was made or found one; it is still that if the terminal says so (tty.c) */
    bool stopped;  /* (sig) it stands still until SIGCONT */
    uint8_t news;  /* (procs) what its parent has not been told by wait: it has STOPPED, or CONTINUED */
    int stopsig;
    int parting;    /* the signal its end is to its parent: SIGCHLD, unless clone says another, or none */
    uint32_t halts; /* (sig) how many times it has been */
    uint8_t barriers; /* membarrier: what it has registered for */
    bool ran;       /* it has started a program: its parent leaves its group alone */
    bool killed;    /* SIGKILL has come */
    int execing;    /* (sig) threads of it that are just starting a program: whom it may be traced by is settled then */
    struct Dump *dump; /* (sig) a thread is writing what is left of it (core.c) */
    struct Trace *trace, *tracees; /* (procs) its first thread's; those that its threads trace */
    WaitQ stop_wait; /* its threads, meanwhile */
    bool heir;     /* what its descendants leave behind becomes its children (PR_SET_CHILD_SUBREAPER) */
    uint64_t lim[16][2]; /* setrlimit's, soft and hard; of them only the number of open files is held to (sig) */
    uint32_t umask, persona; /* personality's: only kept (nothing here is at random addresses anyway) */
    /* its threads and its signals: under `sig` */
    Spin sig;
    Thread *threads;
    int nhelpers;            /* of its threads those that are the kernel's: when there are only these it ends */
    int nthreads, unreaped;  /* unreaped: ended, and not yet freed by the reaper */
    bool exiting;            /* every thread but `survivor` is to end: the process is ending (no survivor), or one thread's exec takes it over */
    Thread *survivor;
    WaitQ thread_wait;       /* for nthreads and unreaped to go down */
    uint64_t sigpending;     /* sent to the process: any thread that does not block it takes it */
    uint32_t sigcame;        /* how many have been, to it or a thread */
    SigAct act[64];
    SigInfo info[64];        /* what came with each pending one */
    /* its alarm (sig.c's own lock) */
    struct Alarm *alarm[4], *timers; /* setitimer's; timer_create's */
    struct Queued *queued; /* (sig) real-time signals that have come more than once */
    uint32_t nqueued;
    uint64_t spent[2]; /* by threads that have ended (sig) */
    uint64_t peak[2];  /* bytes of memory that it had at most, when somebody looked, and the most that a child had that was waited for */
    uint64_t kids[2];  /* by children that have been waited for, and theirs (proc.c's lock) */
    /* its place among the others and its end: all under proc.c's lock */
    Proc *parent, *children, *sibling, *next; /* next: in the list of all processes */
    WaitQ child_wait;        /* its threads, in wait4 */
    WaitQ event;             /* others, for it: a vfork parent until it has let go of the parent's memory, the kernel until it ends */
    bool exec_done, exited, detached; /* detached: nobody will wait for it, the kernel buries it */
    int status;
    Thread *last;            /* the thread that ended it */
};
#define USER_MIN   (64 * KiB)            /* nothing is mapped below: a null pointer faults */
#define PIE_BASE   0x0000555555400000ull /* where a position-independent executable goes */
#define INTERP_BASE 0x00005ff000000000ull /* where its dynamic linker goes */
#define MMAP_BASE  0x0000600000000000ull /* mmap hands out addresses from MMAP_TOP down to here */
#define MMAP_TOP   0x00007f0000000000ull
#define STACK_TOP  0x00007fffffe00000ull
#define VDSO       0x00007ffffffe0000ull /* vdso.c: and the page before */
#define STACK_MAX  (8 * MiB)
void proc_init(void);
Proc *proc_spawn(const char *path, const char *const argv[], int cpu); /* a program of the tree, with the console; or null */
int proc_wait(Proc *p);       /* its end, as wait(2) tells it: exit code << 8, or the signal that killed it; frees p */
[[noreturn]] void proc_exit(int status);   /* the whole process, every thread */
bool proc_helper(Proc *p, void (*fn)(void *), void *arg, const char *name); /* a thread of p's, the running process, that only does kernel work, and ends with thread_die once p->exiting; false: there is none */
[[noreturn]] void thread_die(int status);  /* the calling thread; with it the process, if it is the last */
void proc_kill_threads(Proc *p, Thread *survivor, int status); /* p->sig held: all but survivor are to end */
bool proc_trap(Frame *f);     /* an exception in a process or in a copy on its behalf: true if the instruction can go on */
typedef struct {
    uint64_t flags, pidfd, ctid, ptid, signal, stack, size, tls, set, nset, cgroup;
} Clone; /* clone3's */
long proc_clone(Frame *f, const Clone *a); /* clone(2): fork, vfork, a thread */
long sys_clone3(Frame *f, uint64_t uargs, uint64_t size);
long proc_exec(Frame *f, int dirfd, uint64_t upath, uint64_t uargv, uint64_t uenvp, uint64_t flags);
long proc_clock(int clock, uint64_t *ns);
long proc_wait4(Proc *p, long pid, uint64_t status, uint64_t options, uint64_t rusage);
void proc_times(Proc *p, uint64_t t[4]); /* ns: by the program, by the kernel for it, and both by the children it has waited for */
void swap_push(Space *s, uint64_t va, uint64_t end); /* what is there goes at once, as far as it can (madvise's PAGEOUT) */
uint64_t space_there(const Space *s); /* bytes of it that are in memory */
long put_rusage(uint64_t to, const uint64_t t[2], uint64_t peak); /* as getrusage says it, with nothing else counted */
long proc_pgid(Proc *p, int pid, int set);
long proc_setsid(Proc *p);
long proc_getsid(Proc *p, int pid);
long proc_group_in(int pgid, int sid); /* 0: there is such a group in that session */
bool proc_orphans(int pgid); /* nobody in the group has a parent who could continue it: outside of it, in the same session */ /* getpgid, or with set >= 0 setpgid, of p itself (pid 0) or one of its children */
long proc_affinity(int tid, bool set, uint64_t mask[MAX_CPUS / 64]);
int proc_ppid(Proc *p);
/* cred.c */
#define ALL_CAPS ((1ul << 41) - 1)
enum { CAP_LINUX_IMMUTABLE = 9, CAP_CHOWN = 0, CAP_DAC_OVERRIDE, CAP_DAC_READ_SEARCH, CAP_FOWNER, CAP_FSETID, CAP_KILL, CAP_SETGID, CAP_SETUID, CAP_SETPCAP, CAP_NET_BIND_SERVICE = 10, CAP_IPC_LOCK = 14, CAP_NET_ADMIN = 12, CAP_NET_RAW, CAP_SYS_CHROOT = 18, CAP_SYS_PTRACE,
       CAP_SYS_ADMIN = 21, CAP_SYS_BOOT, CAP_SYS_NICE = 23, CAP_SYS_RESOURCE, CAP_SYS_TIME, CAP_MKNOD = 27, CAP_SETFCAP = 31, CAP_SYSLOG = 34 };
bool can(int cap); /* the running thread, whatever it is that this is done to; the kernel may everything */
bool can_in(const UserNs *u, int cap); /* to what is u's */
bool can_here(int cap);                /* to what is its own namespace's */
bool cred_can(const Cred *c, const UserNs *u, int cap);
void cred_enter(Cred *c, UserNs *u); /* it is in that one now (the reference is taken), and may everything there */
uint32_t my_uid(void); /* as whom it uses files */
bool in_group(uint32_t gid);
void cred_root(Cred *c);
Cred cred_of(Proc *p); /* a copy, for cred_put */
void cred_put(Cred *c);
long cred_exec(Cred *c, const Node *n, bool bare); /* 0, or -EPERM: it cannot have what it needs */
bool cred_sees(const Proc *p);
bool cred_signals(const Proc *from, const Proc *to, int sig);
long cred_prctl(Proc *p, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e);
long cred_syscall(Proc *p, uint64_t nr, const uint64_t a[6]);
bool proc_cred(int pid, Cred *c); /* cred_of another; false: it is no more */
bool proc_sees(int pid); /* the running thread may look into it */
void proc_owner(int pid, bool always, uint32_t *uid, uint32_t *gid); /* whose its files in /proc are; always: hidden or not */
typedef struct { /* what /proc tells of one, or of its thread `tid` */
    int pid, tid, ppid, pgid, sid, nthreads, nice, adj, tty, fg, rules; /* all but pid as `ns` has them */
    int num;                                                            /* and that */
    int nr[PID_DEEP], nrs;                                              /* the thread's in all of them, from ns on */
    char state, name[16];
    int tracer;
    uint32_t umask, cpu;
    uint64_t born, spent[2], kids[2], blocked, mine, pending, ignored, caught; /* signals; mine: sent to the thread */
    uint32_t loginuid, corebits;
    uint64_t may[MAX_CPUS / 64]; /* the processors it may run on */
} ProcInfo;
bool proc_info(int pid, int tid /* 0: the process */, const PidNs *ns, ProcInfo *i); /* false: it is no more */
enum { PART_SPACE, PART_CGROUP, PART_EXE /* a copy, to be freed */ };
void *proc_part(int pid, int which); /* with a reference; null: it is no more */
bool proc_with(int pid, void (*fn)(Proc *p, void *arg), void *arg); /* with p->sig held and p not yet at its end; false: it is */
void proc_spent(Proc *p, uint64_t t[2]);
bool proc_there(int pid);
bool proc_group_there(int pgid);
int proc_with_tid(int tid); /* whose thread that is; or a number that no process has */
int proc_called(const PidNs *ns, int n); /* the process that is called that there; 0: there is none */
size_t proc_pids(const PidNs *ns, int *v, size_t cap);          /* how many there are, and the numbers there of as many of them as fit */
size_t proc_tids(int pid, const PidNs *ns, int *v, size_t cap); /* the same for a process's threads */
int proc_last(void);                                            /* the last number given out */
int num_in(const PidNs *its, const int *nr, const PidNs *ns);   /* what one of the namespace `its`, with those numbers, is called in ns; 0: it is not known there */
int pid_find(const PidNs *ns, int n);                           /* the process or thread that is called that there; -1: there is none */
int pid_real(int n), group_real(int n);                         /* the caller's names; -1. What is not above 0 stays */
int pid_said(int pid), group_said(int pgid);                    /* and back; 0. (Or a session) */
struct Ns *proc_ns(int pid, int tid, int kind);                 /* with a reference; or null */
Space *proc_space_after(int *pid);                              /* that of the next process by number, with a reference; or null */
bool proc_limits(int pid, uint64_t v[16][2]);
long proc_adj(int pid, int v);
long proc_rename(int pid, int tid, const char *name);
long proc_prctl(Proc *p, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e);
long proc_waitid(Proc *p, int which, long id, uint64_t uinfo, uint64_t options, uint64_t rusage);
int pidfd_pid(File *f); /* or -1 */
int pidfd_or_dir(File *f); /* or that of a directory /proc/PID */
long proc_rank(int tid, bool policy, int how /* -1: tell; -2: as it is */, int prio, bool plain);
void cpu_limit(Proc *p); /* RLIMIT_CPU is another now */
long space_write(Space *s, uint64_t va, const void *buf, uint64_t n); /* into it, even where the process itself may only read (it gets a page of its own): 0 or -EFAULT */
uint64_t space_locked(Space *s); /* how much of it mlock has been asked for */
long space_read_as(Space *s, uint64_t va, void *buf, uint64_t n), space_write_as(Space *s, uint64_t va, const void *buf, uint64_t n); /* the same, where it could do it itself */
long space_read(Space *s, uint64_t va, void *buf, uint64_t n); /* what is in another's memory: 0 or -EFAULT */
void clock_was_set(void); /* sig.c: who asked to hear of it does */
long proc_nice(Proc *p, int which, int who, const int *set); /* getpriority, as the system call gives it (20 - nice), or setpriority */
long pidfd_open(Proc *p, uint64_t pid, uint64_t flags);
long proc_kill_with(Proc *from, long pid, int tid, int sig, const SigInfo *with /* what the sender says comes with it; null: what kill says */);
long sig_queue(Proc *from, long pid, int tid, int sig, uint64_t uinfo, bool whole); /* sigqueue and its like */
long proc_kill(Proc *from /* or null: the kernel */, long pid, int tid, int sig); /* kill(2)'s pid; tid: that thread alone (tgkill) */
size_t procs_in(const Cgroup *g, int *v, size_t cap, bool threads); /* the processes in it */
void procs_kill(const Cgroup *g);                                   /* and in the groups below: all of them */
Cgroup *cgroup_ref(Cgroup *g);
void cgroup_put(Cgroup *g); /* or null */
Cgroup *cgroup_named(Proc *p, uint64_t fd, long *err);
Cgroup *cgroup_of(Proc *p); /* with a reference */
void cgroup_join(Proc *p, Cgroup *g /* or null: the first */);
void cgroup_leave(Proc *p);
bool cgroup_tasks(Cgroup *g, int by, bool force); /* so many threads more or fewer in it; false: it may have no more */
void cgroup_settle(Proc *p); /* (sig) its threads run as its group is allowed to */
void cgroup_spend(Thread *t, uint64_t ns); /* interrupts off: a thread with a `cap` has run for so long */
void cgroup_rest(Thread *t); /* the running thread: until there is time for its group again, or it is wanted for something else */
uint32_t cgroup_charge(uint32_t pages, bool file); /* an account's number, 0: nobody's; ~0: it may have no more */
void cgroup_uncharge(uint32_t account, uint32_t pages);
bool cgroup_tight(void); /* a thread was refused memory: somebody of its group ends for that. True: it may try again; false: it is itself the one */
void cgroup_squeeze(void); /* a thread about to return to its program, whose group has more than it should: it waits */
bool memory_out(void); /* who has most ends, as there is no memory left: may the caller try again? */
bool cgroup_has(Proc *p, const Cgroup *g, bool deep); /* is it in that, or, deep, in one below? */
Place proc_cwd(Proc *p);      /* its working directory, with references */
bool proc_place(int pid, bool root, Place *at); /* or another's, or its root */
void procs_new_root(View *ns, Place was, Place is); /* whoever has that for its root or its working directory in that view has the other now */
void space_put(Space *s);
bool vma_add(Vma **list, uint64_t start, uint64_t end);    /* (sys.c) the same */
bool vma_remove(Vma **list, uint64_t start, uint64_t end); /* (sys.c) false: no memory to cut a range in two */

/* library.c: files that processes map privately */
bool library_map(struct Node *n, uint64_t root, uint64_t va, uint64_t len, uint64_t off, uint64_t flags); /* the file from `off` on, at va, where there is nothing yet: each
   page is copied when it is written to. false: it is to be read in instead; there may be something there already */
void library_trim(void); /* after a process may have given some back */

/* areas.c: the space's lock held. shared, at, off: as mmap was told */
void area_add(Space *s, uint64_t start, uint64_t end, uint32_t prot, bool shared, Place at, uint64_t off);
enum { AREA_GROWS = 16 /* a stack of the program's own: what is touched below it becomes part of it (MAP_GROWSDOWN) */, AREA_READ = 8 /* with prot: it may never be written to: a file that was opened only to be read, mapped shared */, MOST_AREAS = 65530 };
long node_punch(struct File *f, struct Node *n, uint64_t off, uint64_t end); /* fs.c: nothing is there any more: a hole */
bool area_file(Space *s, uint64_t at, Place *file, uint64_t *off, uint64_t *end); /* what is mapped there, with references, and where in it, up to `end`; or false */
bool area_read(const Space *s, uint64_t start, uint64_t end), area_shared(const Space *s, uint64_t start, uint64_t end); /* is some of it so? */
void area_remove(Space *s, uint64_t start, uint64_t end), area_protect(Space *s, uint64_t start, uint64_t end, uint32_t prot);
void area_move(Space *s, uint64_t start, uint64_t old, uint64_t to, uint64_t len);
void areas_copy(Space *to, const Space *s, const Vma *but), areas_drop(Space *s);

/* image.c: executables */
#define PHDR_SIZE 56 /* a program header's, as a program is told */
typedef struct {
    uint64_t entry, phdr, phnum;
    uint64_t base, start; /* where its dynamic linker is, or 0; and where the process begins: in that, or at entry */
    char *interp;         /* the linker's path, the caller's to free; or null */
} Loaded;
void vdso_init(void);
bool stack_grow(Space *s, uint64_t va);
bool vdso_map(Space *s, const TimeNs *t, bool again /* it has one already */); /* false: no memory */
void vdso_gone(uint64_t root);
uint64_t vdso_new(int64_t mono, int64_t boot); /* one with that; 0: no memory */
long nses_ready(Nses *s); /* that nothing is wanting for that */
long nses_now(Nses **s, Space *space /* that has the clock's page of before; or null */); /* what was for later is so now */
uint64_t area_below(const Space *s, uint64_t va, uint64_t most, uint32_t *prot); /* where the area starts that is to grow down to va; or 0 */
bool image_runs(Node *n);
bool image_load(Space *s, Place at, const char *path, Loaded *l);       /* the program; false: it is none, or there is no memory */
bool image_load_linker(Space *s, Place at, const char *path, Loaded *l); /* and what it names as its interpreter, once l->interp is found */
Image *image_ref(Image *m);
void image_put(Image *m);

/* sig.c: signals */
long sig_send(Proc *p, int tid /* 0: the process */, int sig, const SigInfo *info); /* 0, or -ESRCH: no such thread */
bool sig_unasked(Proc *p, int sig); /* it has not said what is to happen then */
bool sig_stops(int sig); /* it is one of those that stop a process */
int sig_halt(Proc *p, int sig, bool orphans); /* p->sig held: such a one has come; 1: p stands still now; 0: it is dropped; -1: p has something else to do about it */
bool sig_go(Proc *p); /* p->sig held: SIGCONT has come; true: p had been standing still */
void sig_news(Proc *parent, Proc *child, int num /* the child's, as the parent calls it */, int code, int status); /* SIGCHLD for that */
bool sig_child(Proc *parent, Proc *child); /* SIGCHLD for a child's end; true: the parent wants no zombie of it */
bool sig_fault_with(int sig, SigInfo with);
bool sig_fault(int sig, int code, uint64_t addr); /* the running thread's own fault: true if a handler of its will take it */
void sig_retarget(Proc *p);                /* p->sig held: the process's pending signals offered to its threads again */
void sig_unqueue(Proc *p, int tid); /* p->sig held: what has come for that thread again and again, or (0) for all of it, is dropped */
void sig_exec(Proc *p, Thread *t);         /* handlers do not survive an exec */
bool cut_short(const Frame *f); /* the call that f comes back from was, by a signal, before it did anything */
void sig_deliver(Frame *f, long nr);       /* on the way back into a program, with something needing attention; nr: the call
                                              being returned from, or -1. Returns with interrupts off. */
long sig_syscall(Thread *t, Frame *f, uint64_t nr, const uint64_t a[6]); /* the calls about signals and alarms */
long sig_mask_swap(Thread *t, uint64_t umask, uint64_t size); /* ppoll's and pselect's temporary mask; umask 0: none */
void proc_halt(Proc *p, int sig); /* the caller's process stands still, for that */
void sig_mask_back(Thread *t, bool interrupted);
void alarm_cancel(Proc *p, bool all); /* its timers go; all: and its alarm */

/* trace.c: ptrace. `procs` (proc.c) is over all of it: who is whose child, who traces whom, how each one ended */
extern Spin procs;
#define FLAGS_USER 0x50dd5ull /* the flags a program may set: the arithmetic ones, trap, direction, resume, alignment check */
Thread *thread_of(int tid, Proc **p); /* procs held; null: there is none */
void proc_announce(Proc *p);          /* procs held: its parent hears of its end; p is the parent's from here, or gone */
void fp_sanitize(uint8_t *x);
void sig_mask_set(Thread *t, uint64_t mask);
void sig_info_out(int32_t v[32], int sig, const SigInfo *info); /* siginfo_t, and back */
void sig_info_in(const int32_t v[32], int sig, SigInfo *info);
uint64_t call_due(uint64_t until); /* when a call that waits until then is to end (sys.c) */
long sys_ptrace(Proc *p, uint64_t req, int tid, uint64_t addr, uint64_t data);
long sys_process_vm(int pid, uint64_t lv, uint64_t ln, uint64_t rv, uint64_t rn, uint64_t flags, bool write);
void trace_switch(Cpu *c, Thread *next); /* the debug registers as next is to have them */
/* the traced thread itself, on its way: */
bool trace_enter(Frame *f, long *nr);
void trace_leave(long *nr);
int trace_signal(long *nr, int sig, SigInfo *info);
void trace_look(long *nr);
void trace_handler(void);
bool trace_seccomp(Frame *f, uint32_t data, long *result);
bool core_wait(long nr);
bool core_dump(long nr, int sig, const SigInfo *info); /* true: the end by that signal left a file */
void trace_exec(void);
bool trace_weak(const Proc *p);
Trace *trace_room(void); /* or null */
void trace_drop(Trace *room);
int trace_born(Thread *n, Proc *of, uint64_t flags, uint64_t signal, Trace *room); /* procs held, and of's sig */
void trace_made(int ev /* trace_born's; 0: the child of a vfork has let go of the memory */, const PidNs *ns, const int nr[PID_DEEP]);
void trace_exit(int status);
/* all these with procs held: */
void trace_ended(Thread *t, Proc *p, int status);
bool trace_over(Proc *p);
int trace_wait(Proc *p, long pid, bool stay, int *status, int *code, uint64_t t[2], bool *any);
int trace_find(const Proc *p, int num);
bool trace_told(const Proc *c, const Proc *p);
int trace_who(const Thread *t, const PidNs *ns, bool *stopped);
void trace_goes(Proc *p);

/* share.c: files on volumes, mapped shared. The space is locked, but for share_touch, share_file and share_place */
enum { SHARE_BUS = -2, TOUCH_FILE = 2 /* uvm_touch's: ask share_touch */ };
bool share_wants(File *f); /* it is one of those (or in memory: node_map) */
long share_map(Space *s, File *f, uint64_t va, uint64_t len, uint64_t off, uint64_t flags);
bool share_split(Space *s, uint64_t at);
void share_unmap(Space *s, uint64_t start, uint64_t end);
bool share_copy(Space *to, Space *from, const Vma *but);
long share_move(Space *s, uint64_t addr, uint64_t old, uint64_t to, uint64_t len, uint64_t flags);
bool share_covers(Space *s, uint64_t start, uint64_t end, bool *any);
File *share_file(Space *s, uint64_t *va, uint64_t end);
bool share_place(Space *s, uint64_t va, void **n, uint64_t *off);
int share_touch(Space *s, uint64_t va, bool write); /* 1: it is there; 0: it may not be, or not now; -1: no memory; SHARE_BUS: the file ends before it, or the disk failed or is full */
long file_sync(File *f); /* fs.c: fsync */
void cache_left(uint64_t pa); /* cache.c: a page of the cache's is not mapped any more in one of the places where it was */

/* futex.c */
long futex(Thread *t, uint64_t addr, uint64_t op, uint64_t val, uint64_t arg, uint64_t addr2, uint64_t val3);
void futex_robust(Thread *t); /* the running thread goes, and says so to who waits for a lock it still has */
void futex_wake(Space *s, uint64_t addr, int n);

void syscall(Frame *f);       /* sys.c; from entry.S */
void user_enter(Frame *f);    /* entry.S: into user mode with these registers; interrupts off */
long ucopy(void *dst, const void *src, size_t n); /* entry.S: a copy that may fault; 0, or -1 if it did */
static inline bool urange(uint64_t a, uint64_t n) { return a < USER_END && n <= USER_END - a; }
long kbuf_in(void *dst, uint64_t src, uint64_t n); /* it was not the program's memory: Thread.kbuf, or -EFAULT */
static inline long copy_in(void *dst, uint64_t src, uint64_t n) { return urange(src, n) && !ucopy(dst, (void *)src, n) ? 0 : kbuf_in(dst, src, n); }
/* (With a spin lock held this can fail because a fork left the page to several processes: then let go of the lock, and if ureach() can do something about it, try again.) */
long kbuf_out(uint64_t dst, const void *src, uint64_t n);
static inline long copy_out(uint64_t dst, const void *src, uint64_t n) { return urange(dst, n) && !ucopy((void *)dst, src, n) ? 0 : kbuf_out(dst, src, n); }
bool uread(uint64_t src, uint64_t n);  /* the same, to read it */
bool ureach(uint64_t dst, uint64_t n); /* proc.c: may the running program write there? Its memory is ready for that then. No lock held */
long copy_str(char *dst, uint64_t src, uint64_t max); /* a string of the process's, NUL included, into max bytes: its length or an error */
uint64_t rand64(void);

/* test.c */
void run_tests(void); /* does not return under an emulator: it exits with the result */
void emu_exit(int code); /* does not return under an emulator; on a real machine it does nothing */

#endif
