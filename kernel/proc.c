/* Processes: an address space, one thread, and Linux's x86-64 system calls by their numbers, so that a static Linux
   binary runs here unchanged. What a process asks for it gets at once: memory is there when mmap or brk returns, in
   2 MiB pages where the request is large enough, and nothing is filled in later by faults. The exception is the stack,
   which starts small and grows when touched.
   Not here yet: files, more than one thread, fork and exec, signals other than the fatal ones. */
#include "k.h"

#define USER_MIN   (64 * KiB)            /* nothing is mapped below: a null pointer faults */
#define PIE_BASE   0x0000555555400000ull /* where a position-independent executable goes */
#define MMAP_BASE  0x0000600000000000ull /* mmap hands out addresses from MMAP_TOP down to here */
#define MMAP_TOP   0x00007f0000000000ull
#define STACK_TOP  0x00007fffffe00000ull
#define STACK_MAX  (8 * MiB)
#define STACK_INIT (128 * KiB)
#define STACK_STEP (64 * KiB)

enum { EPERM = 1, ENOENT = 2, ESRCH = 3, EBADF = 9, EAGAIN = 11, ENOMEM = 12, EFAULT = 14, EEXIST = 17, ENODEV = 19, EINVAL = 22,
       ENOTTY = 25, ESPIPE = 29, ERANGE = 34, ENOSYS = 38 };

typedef struct Vma {
    uint64_t start, end;
    struct Vma *next;
} Vma;
struct Proc {
    int pid;
    char name[16];
    uint64_t root;      /* its address space */
    uint64_t entry, sp; /* where it starts */
    uint64_t brk0, brk; /* the heap after its image: where it began, where it ends */
    uint64_t stack_lo;  /* the lowest address of its stack that has memory */
    Vma *vmas;          /* the ranges mmap gave out, highest first, neighbours merged */
    uint64_t tid_addr;
    Thread *thread;
    Spin lock;
    WaitQ waiters;
    bool exited;
    int status;
};
static atomic_int next_pid = 1;
extern char ucopy_fault[], ucopy_fixup[];

uint64_t proc_root(Proc *p) { return p->root; }
static Proc *cur(void) { return this_cpu()->cur->proc; }

uint64_t rand64(void)
{
    static atomic_ulong n;
    uint64_t v;
    if (cpu_features & CPU_RDRAND)
        for (int i = 0; i < 16; i++)
            if (rdrand(&v)) return v;
    v = atomic_fetch_add(&n, 0x9e3779b97f4a7c15) ^ rdtsc(); /* no hardware source: unpredictable enough for nothing important */
    v = (v ^ v >> 30) * 0xbf58476d1ce4e5b9;
    v = (v ^ v >> 27) * 0x94d049bb133111eb;
    return v ^ v >> 31;
}

/* ---- a process's memory, from the kernel ---- */

static bool urange(uint64_t a, uint64_t n) { return a < USER_END && n <= USER_END - a; }
static long copy_in(void *dst, uint64_t src, uint64_t n) { return urange(src, n) && !ucopy(dst, (void *)src, n) ? 0 : -EFAULT; }
static long copy_out(uint64_t dst, const void *src, uint64_t n) { return urange(dst, n) && !ucopy((void *)dst, src, n) ? 0 : -EFAULT; }

[[noreturn]] static void proc_exit(int status)
{
    Proc *p = cur();
    thread_leave_user();
    space_free(p->root);
    for (Vma *v = p->vmas, *n; v; v = n) n = v->next, kfree(v);
    uint64_t f = spin_lock(&p->lock);
    p->exited = true, p->status = status;
    wq_wake(&p->waiters, 1);
    spin_unlock(&p->lock, f); /* whoever waits owns p from here */
    thread_exit();
}
int proc_wait(Proc *p)
{
    uint64_t f = spin_lock(&p->lock);
    while (!p->exited) wq_sleep(&p->waiters, &p->lock);
    spin_unlock(&p->lock, f);
    int status = p->status;
    thread_join(p->thread);
    kfree(p);
    return status;
}

bool proc_trap(Frame *f)
{
    static const uint8_t sigs[32] = {[0] = 8, [1] = 5, [3] = 5, [6] = 4, [16] = 8, [17] = 7, [19] = 8}; /* FPE TRAP ILL BUS; else SEGV */
    static const char *const what[32] = {[0] = "division by zero", [6] = "invalid instruction", [13] = "protection fault", [14] = "page fault"};
    if (!sched_up || f->vec == 2 || f->vec == 8 || f->vec == 18) return false; /* NMI, double fault, machine check: the machine's */
    Proc *p = cur();
    uint64_t addr = f->vec == 14 ? rdcr2() : 0;
    if (f->vec == 14 && p) {
        if (!(f->err & 1) && addr < p->stack_lo && addr >= STACK_TOP - STACK_MAX) { /* nothing there, just below its stack: more stack */
            uint64_t lo = DOWN(addr, STACK_STEP);
            if (!uvm_alloc(p->root, lo, p->stack_lo - lo, PTE_U | PTE_W | PTE_NX)) {
                p->stack_lo = lo;
                return true;
            }
        }
        if (!(f->cs & 3) && f->rip == (uint64_t)ucopy_fault) { /* the kernel, copying for it: the system call fails instead */
            f->rip = (uint64_t)ucopy_fixup;
            return true;
        }
    }
    if (!(f->cs & 3)) return false;
    int sig = sigs[f->vec] ? sigs[f->vec] : 11;
    kprintf("proc %d (%s): %s at %lx", p->pid, p->name, what[f->vec] ? what[f->vec] : "exception", f->rip);
    if (f->vec == 14) kprintf(", address %lx", addr);
    kprintf(": killed, signal %d\n", sig);
    irq_on();
    proc_exit(sig);
}

/* ---- starting one ---- */

typedef struct {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} Ehdr;
typedef struct {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
} Phdr;

/* The image's segments into p's space. Static executables only: one with an interpreter (a dynamic linker) is refused. */
static bool load(Proc *p, const uint8_t *img, uint64_t size, uint64_t *phdr, uint64_t *phnum)
{
    const Ehdr *eh = (const Ehdr *)img;
    if (size < sizeof *eh || memcmp(eh->ident, "\177ELF\2\1", 6) || eh->machine != 62 || (eh->type != 2 && eh->type != 3) ||
        eh->phentsize != sizeof(Phdr) || eh->phoff > size || eh->phnum > (size - eh->phoff) / sizeof(Phdr))
        return false;
    const Phdr *ph = (const Phdr *)(img + eh->phoff);
    uint64_t bias = eh->type == 3 ? PIE_BASE : 0, top = 0;
    *phdr = 0, *phnum = eh->phnum;
    for (int i = 0; i < eh->phnum; i++) {
        if (ph[i].type == 3) return false;
        if (ph[i].type != 1) continue;
        if (ph[i].vaddr >= MMAP_BASE - bias || ph[i].memsz >= MMAP_BASE - bias - ph[i].vaddr || ph[i].filesz > ph[i].memsz ||
            ph[i].offset > size || ph[i].filesz > size - ph[i].offset)
            return false;
        uint64_t va = ph[i].vaddr + bias, lo = DOWN(va, PAGE), hi = UP(va + ph[i].memsz, PAGE);
        uint64_t flags = PTE_U | (ph[i].flags & 2 ? PTE_W : 0) | (ph[i].flags & 1 ? 0 : PTE_NX);
        if (lo < USER_MIN || uvm_alloc(p->root, lo, hi - lo, flags) || uvm_write(p->root, va, img + ph[i].offset, ph[i].filesz)) return false;
        if (ph[i].offset <= eh->phoff && eh->phoff - ph[i].offset < ph[i].filesz) *phdr = va + eh->phoff - ph[i].offset;
        top = MAX(top, hi);
    }
    p->entry = eh->entry + bias, p->brk0 = p->brk = top;
    return top && p->entry < top;
}

/* What a program finds on its stack: argc, argv, envp, the auxiliary vector, and above them the strings they point to.
   All of it fits the stack's top page for now. Returns the stack pointer, or 0. */
static uint64_t stack_build(Proc *p, const char *path, const char *const argv[], uint64_t phdr, uint64_t phnum)
{
    enum { MAXARG = 64 };
    static const char *const envp[] = {"PATH=/bin", "HOME=/", nullptr};
    uint64_t base = STACK_TOP - PAGE, top = PAGE, ua[MAXARG], ue[MAXARG], argc = 0, envc = 0, rnd[2] = {rand64(), rand64()};
    char *page = kzalloc(PAGE);
    if (!page) return 0;
#define PUSH(src, n) (top -= (n), memcpy(page + top, src, n), base + top)
    uint64_t urnd = PUSH(rnd, 16), uplat = PUSH("x86_64", 7), ufn = 0;
    bool ok = strlen(path) < 256;
    if (ok) ufn = PUSH(path, strlen(path) + 1);
    for (; ok && argv[argc]; argc++)
        if ((ok = argc < MAXARG && strlen(argv[argc]) < top - PAGE / 2)) ua[argc] = PUSH(argv[argc], strlen(argv[argc]) + 1);
    for (; ok && envp[envc]; envc++) ue[envc] = PUSH(envp[envc], strlen(envp[envc]) + 1);
    uint32_t id[4], id7[4];
    cpuid(1, 0, id);
    cpuid(7, 0, id7);
    uint64_t aux[][2] = {{3, phdr}, {4, sizeof(Phdr)}, {5, phnum}, {6, PAGE}, {7, 0}, {8, 0}, {9, p->entry}, {11, 0}, {12, 0}, {13, 0},
                         {14, 0}, {16, id[3]}, {17, 100}, {23, 0}, {25, urnd}, {26, id7[1] & 1 ? 2 : 0 /* fs and gs bases can be set in user mode */},
                         {15, uplat}, {31, ufn}, {0, 0}};
    uint64_t n = 1 + argc + 1 + envc + 1 + 2 * countof(aux), sp = 0;
    top = DOWN(top, 16) - UP(n, 2) * 8; /* the stack pointer is 16-aligned when a program starts */
    if (ok && top < PAGE) { /* the strings left at least half the page, the vectors are far smaller: it has not wrapped */
        uint64_t *w = (uint64_t *)(page + top);
        *w++ = argc;
        for (uint64_t i = 0; i < argc; i++) *w++ = ua[i];
        *w++ = 0;
        for (uint64_t i = 0; i < envc; i++) *w++ = ue[i];
        *w++ = 0;
        memcpy(w, aux, sizeof aux);
        if (!uvm_write(p->root, base, page, PAGE)) sp = base + top;
    }
    kfree(page);
    return sp;
}
static void user_start(void *arg)
{
    Proc *p = arg;
    Frame f = {.rip = p->entry, .cs = 0x23, .rflags = 0x202, .rsp = p->sp, .ss = 0x1b};
    irq_off();
    user_enter(&f);
}
Proc *proc_spawn(const char *path, const char *const argv[], int cpu)
{
    const void *img;
    uint64_t size, phdr, phnum;
    if (!initrd_find(path, &img, &size)) return nullptr;
    Proc *p = kzalloc(sizeof *p);
    if (!p) return nullptr;
    const char *name = path;
    for (const char *s = path; *s; s++)
        if (*s == '/') name = s + 1;
    strlcpy(p->name, name, sizeof p->name);
    p->pid = atomic_fetch_add(&next_pid, 1);
    p->stack_lo = STACK_TOP - STACK_INIT;
    if ((p->root = space_new())) {
        if (load(p, img, size, &phdr, &phnum) && !uvm_alloc(p->root, p->stack_lo, STACK_INIT, PTE_U | PTE_W | PTE_NX) &&
            (p->sp = stack_build(p, path, argv, phdr, phnum)) && (p->thread = thread_spawn_user(user_start, p, p->name, cpu, p)))
            return p;
        space_free(p->root);
    }
    kfree(p);
    return nullptr;
}

/* ---- mmap's ranges ---- */

static bool vma_overlap(Proc *p, uint64_t start, uint64_t end)
{
    for (Vma *v = p->vmas; v && v->end > start; v = v->next)
        if (v->start < end) return true;
    return false;
}
/* [start, end), which overlaps none, is mmap's. False: no memory to note it. */
static bool vma_add(Proc *p, uint64_t start, uint64_t end)
{
    Vma **pa = nullptr, **pp = &p->vmas; /* pa: the link to the range just above the new one; pp: to the one below */
    while (*pp && (*pp)->start > start) pa = pp, pp = &(*pp)->next;
    Vma *below = *pp, *above = pa ? *pa : nullptr;
    bool ja = above && above->start == end, jb = below && below->end == start;
    if (ja && jb) {
        above->start = below->start, above->next = below->next;
        kfree(below);
    } else if (ja)
        above->start = start;
    else if (jb)
        below->end = end;
    else {
        Vma *v = kmalloc(sizeof *v);
        if (!v) return false;
        *v = (Vma){start, end, below};
        *pp = v;
    }
    return true;
}
/* Nothing in [start, end) is mmap's any more. False: no memory to cut a range in two, and nothing has changed. */
static bool vma_remove(Proc *p, uint64_t start, uint64_t end)
{
    for (Vma **pp = &p->vmas, *v; (v = *pp) && v->end > start;) {
        if (v->start >= end)
            pp = &v->next;
        else if (v->start < start && v->end > end) {
            Vma *lo = kmalloc(sizeof *lo);
            if (!lo) return false;
            *lo = (Vma){v->start, start, v->next};
            v->start = end, v->next = lo;
            break;
        } else if (v->start < start)
            v->end = start, pp = &v->next;
        else if (v->end > end)
            v->start = end, pp = &v->next;
        else {
            *pp = v->next;
            kfree(v);
        }
    }
    return true;
}
/* The highest free range of len bytes, on a 2 MiB boundary if it is large enough for such pages; or 0. */
static uint64_t vma_gap(Proc *p, uint64_t len)
{
    uint64_t align = len >= 2 * MiB ? 2 * MiB : PAGE, hi = MMAP_TOP;
    for (Vma *v = p->vmas;; v = v->next) {
        uint64_t lo = v ? MAX(v->end, MMAP_BASE) : MMAP_BASE;
        if (hi > lo && hi - lo >= len && DOWN(hi - len, align) >= lo) return DOWN(hi - len, align);
        if (!v || v->start <= MMAP_BASE) return 0;
        hi = MIN(hi, v->start);
    }
}

/* ---- system calls ---- */

static uint64_t prot_flags(uint64_t prot) /* PROT_READ 1, WRITE 2, EXEC 4; none: memory the process cannot touch */
{
    return (prot & 7 ? PTE_U : 0) | (prot & 2 ? PTE_W : 0) | (prot & 4 ? 0 : PTE_NX);
}
static long sys_mmap(Proc *p, uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags)
{
    enum { FIXED = 0x10, ANON = 0x20, NOREPLACE = 0x100000 };
    if (!len || len > USER_END || (addr & (PAGE - 1))) return -EINVAL;
    len = UP(len, PAGE);
    if (!(flags & ANON)) return -ENODEV; /* files: when there are files */
    if ((prot & 7) && len > pmm_free_bytes()) return -ENOMEM;
    if (flags & (FIXED | NOREPLACE)) {
        if (addr < USER_MIN || !urange(addr, len)) return -ENOMEM;
        if (flags & NOREPLACE) {
            if (vma_overlap(p, addr, addr + len)) return -EEXIST;
        } else {
            if (!vma_remove(p, addr, addr + len)) return -ENOMEM;
            uvm_free(p->root, addr, len);
        }
    } else if (addr < MMAP_BASE || addr >= MMAP_TOP || len > MMAP_TOP - addr || vma_overlap(p, addr, addr + len)) { /* no hint we can follow */
        if (!(addr = vma_gap(p, len))) return -ENOMEM;
    }
    if (!vma_add(p, addr, addr + len)) return -ENOMEM;
    if ((prot & 7) && uvm_alloc(p->root, addr, len, prot_flags(prot))) {
        uvm_free(p->root, addr, len);
        vma_remove(p, addr, addr + len); /* if even that fails, the range stays reserved and empty */
        return -ENOMEM;
    }
    return (long)addr;
}
static long sys_munmap(Proc *p, uint64_t addr, uint64_t len)
{
    if ((addr & (PAGE - 1)) || !len || !urange(addr, len)) return -EINVAL;
    len = UP(len, PAGE);
    if (!vma_remove(p, addr, addr + len)) return -ENOMEM;
    uvm_free(p->root, addr, len);
    return 0;
}
static long sys_mprotect(Proc *p, uint64_t addr, uint64_t len, uint64_t prot)
{
    if ((addr & (PAGE - 1)) || !urange(addr, len)) return -EINVAL;
    len = UP(len, PAGE);
    if (prot & 7) /* what mmap reserved without access gets its memory now that it can be touched */
        for (Vma *v = p->vmas; v && v->end > addr; v = v->next) {
            uint64_t a = MAX(v->start, addr), b = MIN(v->end, addr + len);
            if (a < b && uvm_alloc(p->root, a, b - a, prot_flags(prot))) return -ENOMEM;
        }
    uvm_protect(p->root, addr, len, prot_flags(prot));
    return 0;
}
static long sys_brk(Proc *p, uint64_t addr)
{
    uint64_t old = UP(p->brk, PAGE), new = UP(addr, PAGE);
    if (addr < p->brk0 || addr > MMAP_BASE) return (long)p->brk;
    if (new > old && uvm_alloc(p->root, old, new - old, PTE_U | PTE_W | PTE_NX)) {
        uvm_free(p->root, old, new - old);
        return (long)p->brk;
    }
    if (new < old) uvm_free(p->root, new, old - new);
    return (long)(p->brk = addr);
}

static long sys_write(uint64_t fd, uint64_t buf, uint64_t n)
{
    char b[256];
    if (fd != 1 && fd != 2) return -EBADF;
    for (uint64_t done = 0, c; done < n; done += c) {
        c = MIN(n - done, sizeof b);
        if (copy_in(b, buf + done, c)) return done ? (long)done : -EFAULT;
        console_write(b, c);
    }
    return (long)n;
}
static long sys_writev(uint64_t fd, uint64_t iov, uint64_t n)
{
    long total = 0;
    if (n > 1024) return -EINVAL;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t v[2];
        if (copy_in(v, iov + 16 * i, 16)) return total ? total : -EFAULT;
        long r = sys_write(fd, v[0], v[1]);
        if (r < 0) return total ? total : r;
        total += r;
        if ((uint64_t)r < v[1]) break;
    }
    return total;
}
static long sys_fstat(uint64_t fd, uint64_t st)
{
    struct {
        uint64_t dev, ino, nlink;
        uint32_t mode, uid, gid, pad;
        uint64_t rdev, size, blksize, blocks, times[6], unused[3];
    } s = {.ino = fd + 1, .nlink = 1, .mode = 0020620 /* a character device */, .rdev = 0x8800 + fd, .blksize = 1024};
    static_assert(sizeof s == 144);
    return fd > 2 ? -EBADF : copy_out(st, &s, sizeof s);
}
static long put_time(uint64_t ts, uint64_t ns) { return copy_out(ts, (uint64_t[2]){ns / 1000000000, ns % 1000000000}, 16); }
static long sys_sleep(uint64_t req, bool absolute)
{
    uint64_t t[2];
    if (copy_in(t, req, 16)) return -EFAULT;
    if (t[1] >= 1000000000 || t[0] >> 33) return -EINVAL;
    uint64_t ns = t[0] * 1000000000 + t[1], now = now_ns();
    if (absolute) ns = ns > now ? ns - now : 0;
    if (ns) thread_sleep(ns);
    return 0;
}
static long sys_getrandom(uint64_t buf, uint64_t n)
{
    for (uint64_t done = 0; done < n; done += 8) {
        uint64_t v = rand64();
        if (copy_out(buf + done, &v, MIN(n - done, 8))) return -EFAULT;
    }
    return (long)n;
}
static long sys_uname(uint64_t buf)
{
    static const char names[6][65] = {"Linux" /* whose system calls these are */, "micros", "6.6.0-micros", "micros", "x86_64", ""};
    return copy_out(buf, names, sizeof names);
}
static long sys_arch_prctl(uint64_t code, uint64_t arg)
{
    uint64_t v;
    switch (code) {
    case 0x1001: /* the process's gs base waits in the other register while we use ours */
    case 0x1002:
        if (arg >= USER_END) return -EPERM;
        wrmsr(code == 0x1002 ? MSR_FS_BASE : MSR_KERNEL_GS_BASE, arg);
        return 0;
    case 0x1003:
    case 0x1004:
        v = rdmsr(code == 0x1003 ? MSR_FS_BASE : MSR_KERNEL_GS_BASE);
        return copy_out(arg, &v, 8);
    }
    return -EINVAL;
}
static long sys_prlimit(uint64_t resource, uint64_t old)
{
    uint64_t lim[2] = {~0ull, ~0ull};
    if (resource == 3) lim[0] = STACK_MAX;       /* stack */
    if (resource == 7) lim[0] = lim[1] = 1024;   /* open files */
    return old ? copy_out(old, lim, 16) : 0;
}
static long sys_kill(Proc *p, uint64_t pid, uint64_t sig)
{
    if (pid != (uint64_t)p->pid) return -ESRCH;
    if (sig > 64) return -EINVAL;
    if (sig && sig != 17 && sig != 18 && sig != 23 && sig != 28) proc_exit((int)sig); /* no handlers yet: what is not ignored kills */
    return 0;
}

void syscall(Frame *f)
{
    static atomic_ulong warned[8];
    Proc *p = cur();
    uint64_t a = f->rdi, b = f->rsi, c = f->rdx, d = f->r10, zero[4] = {0};
    long r;
    irq_on();
    switch (f->rax) {
    case 0: r = a ? -EBADF : 0; break;                                         /* read: nothing to read yet */
    case 1: r = sys_write(a, b, c); break;
    case 3: r = a > 2 ? -EBADF : 0; break;                                     /* close */
    case 5: r = sys_fstat(a, b); break;
    case 8: r = a > 2 ? -EBADF : -ESPIPE; break;                               /* lseek */
    case 9: r = sys_mmap(p, a, b, c, d); break;
    case 10: r = sys_mprotect(p, a, b, c); break;
    case 11: r = sys_munmap(p, a, b); break;
    case 12: r = sys_brk(p, a); break;
    case 13: r = c ? copy_out(c, zero, 32) : 0; break;                         /* rt_sigaction: noted nowhere, nothing is delivered */
    case 14: r = c ? copy_out(c, zero, MIN(d, 8)) : 0; break;                  /* rt_sigprocmask */
    case 16: r = a > 2 ? -EBADF : -ENOTTY; break;                              /* ioctl: no terminal */
    case 20: r = sys_writev(a, b, c); break;
    case 24: thread_yield(), r = 0; break;                                     /* sched_yield */
    case 28:                                                                   /* madvise: 4, "don't need", promises zeroes */
        r = (a & (PAGE - 1)) || !urange(a, b) ? -EINVAL : 0;
        if (!r && c == 4) uvm_zero(p->root, a, UP(b, PAGE));
        break;
    case 35: r = sys_sleep(a, false); break;                                   /* nanosleep */
    case 39: case 186: r = p->pid; break;                                      /* getpid, gettid */
    case 60: case 231: proc_exit((int)(a & 0xff) << 8);                        /* exit, exit_group */
    case 62: r = sys_kill(p, a, b); break;
    case 63: r = sys_uname(a); break;
    case 79: r = b < 2 ? -ERANGE : copy_out(a, "/", 2) ? -EFAULT : 2; break;   /* getcwd */
    case 102: case 104: case 107: case 108: case 110: r = 0; break;            /* get*id: one user, no parent */
    case 131: r = b ? copy_out(b, (uint64_t[3]){0, 2 /* disabled */, 0}, 24) : 0; break; /* sigaltstack */
    case 158: r = sys_arch_prctl(a, b); break;
    case 202: r = (b & 0x7f) == 1 ? 0 : -ENOSYS; break;                        /* futex: with one thread, a wake wakes nobody */
    case 218: p->tid_addr = a, r = p->pid; break;                              /* set_tid_address */
    case 228: r = a > 11 ? -EINVAL : put_time(b, now_ns()); break;             /* clock_gettime: every clock is time since boot */
    case 229: r = a > 11 ? -EINVAL : b ? put_time(b, 1) : 0; break;            /* clock_getres */
    case 230: r = a > 11 ? -EINVAL : sys_sleep(c, b & 1); break;               /* clock_nanosleep */
    case 234: r = sys_kill(p, b, c); break;                                    /* tgkill: the one thread */
    case 257: case 262: r = f->rax == 262 && (d & 0x1000) && a <= 2 ? sys_fstat(a, c) : -ENOENT; break; /* openat; newfstatat */
    case 267: r = -ENOENT; break;                                              /* readlinkat */
    case 273: r = 0; break;                                                    /* set_robust_list */
    case 302: r = a && a != (uint64_t)p->pid ? -ESRCH : sys_prlimit(b, d); break;
    case 318: r = sys_getrandom(a, b); break;
    default: /* said once a call: what a program wanted that is not here */
        if (f->rax != 334 /* rseq: every program asks, none needs it */ &&
            !(atomic_fetch_or(&warned[f->rax >> 6 & 7], 1ul << (f->rax & 63)) >> (f->rax & 63) & 1))
            kprintf("proc %d (%s): system call %lu is not here\n", p->pid, p->name, f->rax);
        r = -ENOSYS;
    }
    f->rax = (uint64_t)r;
}
