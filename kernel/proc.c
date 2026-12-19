/* Processes: an address space, open files, a working directory and one thread; made by fork, turned into another
   program by exec, ended by exit or by a fault, and waited for by their parent. What a process asks for it gets at
   once: memory is there when mmap or brk returns, and fork copies all of a process's memory there and then, which is
   why a program that only wants to start another should use vfork or posix_spawn (which borrow the parent's memory
   until the exec). The exception is the stack, which starts small and grows when touched.
   Not here yet: more than one thread in a process, signals other than the fatal ones. */
#include "k.h"

#define ARG_MAX (1 * MiB) /* argv's and envp's strings together */
#define ALL (1 << 30)
static Spin procs; /* who is whose child, and how each one ended */
static Proc *all;
static Proc *dead; /* ended and nobody's to wait for: the reaper's */
static WaitQ dead_wait;
static atomic_int next_pid = 1;
extern char ucopy_fault[], ucopy_fixup[];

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
long copy_str(char *dst, uint64_t src, uint64_t max)
{
    for (uint64_t i = 0, c; i < max; i += c) { /* a page of the process's at a time, so nothing past the string's own pages is touched */
        c = MIN(max - i, PAGE - ((src + i) & (PAGE - 1)));
        if (copy_in(dst + i, src + i, c)) return -EFAULT;
        for (uint64_t j = i; j < i + c; j++)
            if (!dst[j]) return (long)j;
    }
    return -ENAMETOOLONG;
}

/* ---- address spaces ---- */

static Space *space_create(void)
{
    Space *s = kzalloc(sizeof *s);
    if (s && !(s->root = space_new())) kfree(s), s = nullptr;
    if (s) s->refs = 1;
    return s;
}
void space_put(Space *s) /* not the one this processor is on, if it is the last reference */
{
    if (atomic_fetch_sub(&s->refs, 1) != 1) return;
    space_free(s->root);
    for (Vma *v = s->vmas, *n; v; v = n) n = v->next, kfree(v);
    kfree(s);
}
static Space *space_clone(Space *from) /* the caller's own, copied: fork */
{
    Space *s = space_create();
    Vma **pp = s ? &s->vmas : nullptr, *c = nullptr;
    if (!s) return nullptr;
    s->brk0 = from->brk0, s->brk = from->brk, s->stack_lo = from->stack_lo;
    for (Vma *v = from->vmas; v && (c = kmalloc(sizeof *c)); v = v->next, pp = &c->next) *c = (Vma){v->start, v->end, nullptr}, *pp = c;
    if ((from->vmas && !c) || uvm_copy(s->root, from->root)) space_put(s), s = nullptr;
    return s;
}

/* ---- the end of one ---- */

static void list(Proc *p) { p->next = all, all = p; } /* procs held */
static void unlist(Proc *p)
{
    Proc **pp = &all;
    while (*pp != p) pp = &(*pp)->next;
    *pp = p->next;
}
static void bury(Proc *p) /* procs held; p has ended, or is about to with no more use of itself */
{
    unlist(p);
    p->sibling = dead, dead = p;
    wq_wake(&dead_wait, 1);
}
static void reap(Proc *p) /* off every list */
{
    thread_join(p->thread);
    kfree(p);
}
static void reaper(void *)
{
    for (;;) {
        uint64_t f = spin_lock(&procs);
        while (!dead) wq_sleep(&dead_wait, &procs);
        Proc *p = dead;
        dead = p->sibling;
        spin_unlock(&procs, f);
        reap(p);
    }
}
void proc_init(void) { thread_spawn(reaper, nullptr, "reaper", 0); }

void proc_exit(int status)
{
    Proc *p = cur();
    thread_leave_user();
    space_put(p->space), files_put(p->files), node_put(p->cwd);
    uint64_t f = spin_lock(&procs);
    for (Proc *c = p->children, *n; c; c = n) { /* its children are nobody's now */
        n = c->sibling;
        c->parent = nullptr, c->detached = true;
        if (c->exited) bury(c);
    }
    p->children = nullptr;
    p->exited = true, p->status = status;
    wq_wake(&p->event, ALL);
    if (p->parent)
        wq_wake(&p->parent->child_wait, ALL);
    else if (p->detached)
        bury(p);
    spin_unlock(&procs, f); /* whoever waits for p owns it from here */
    thread_exit();
}
int proc_wait(Proc *p)
{
    uint64_t f = spin_lock(&procs);
    while (!p->exited) wq_sleep(&p->event, &procs);
    unlist(p);
    spin_unlock(&procs, f);
    int status = p->status;
    reap(p);
    return status;
}
long proc_wait4(Proc *p, long pid, uint64_t ustatus, uint64_t options)
{
    uint64_t f = spin_lock(&procs);
    for (;;) {
        Proc **pp = &p->children, *c;
        bool any = false;
        for (; (c = *pp); pp = &c->sibling) { /* pid: that child; -1: any; 0 or -group: any in the group */
            if (pid > 0 ? c->pid != pid : pid != -1 && c->pgid != (pid ? -pid : p->pgid)) continue;
            any = true;
            if (c->exited) break;
        }
        if (c) {
            *pp = c->sibling;
            unlist(c);
            spin_unlock(&procs, f);
            int status = c->status, id = c->pid;
            reap(c);
            return ustatus && copy_out(ustatus, &status, 4) ? -EFAULT : id;
        }
        if (!any || (options & 1)) { /* no such child; or WNOHANG, and none has ended */
            spin_unlock(&procs, f);
            return any ? 0 : -ECHILD;
        }
        wq_sleep(&p->child_wait, &procs);
    }
}
long proc_pgid(Proc *p, int pid, int set)
{
    uint64_t f = spin_lock(&procs);
    Proc *t = !pid || pid == p->pid ? p : p->children;
    while (t != p && t && t->pid != pid) t = t->sibling;
    if (!t && set < 0) /* reading: anyone's */
        for (t = all; t && t->pid != pid; t = t->next) {}
    long r = t ? t->pgid : -ESRCH;
    if (t && set >= 0) t->pgid = set ? set : t->pid, r = 0;
    spin_unlock(&procs, f);
    return r;
}

bool proc_trap(Frame *f)
{
    static const uint8_t sigs[32] = {[0] = 8, [1] = 5, [3] = 5, [6] = 4, [16] = 8, [17] = 7, [19] = 8}; /* FPE TRAP ILL BUS; else SEGV */
    static const char *const what[32] = {[0] = "division by zero", [6] = "invalid instruction", [13] = "protection fault", [14] = "page fault"};
    if (!sched_up || f->vec == 2 || f->vec == 8 || f->vec == 18) return false; /* NMI, double fault, machine check: the machine's */
    Proc *p = cur();
    uint64_t addr = f->vec == 14 ? rdcr2() : 0;
    if (f->vec == 14 && p) {
        Space *s = p->space;
        if (!(f->err & 1) && addr < s->stack_lo && addr >= STACK_TOP - STACK_MAX) { /* nothing there, just below its stack: more stack */
            uint64_t lo = DOWN(addr, STACK_STEP);
            if (!uvm_alloc(s->root, lo, s->stack_lo - lo, PTE_U | PTE_W | PTE_NX)) {
                s->stack_lo = lo;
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

/* ---- a program into an address space ---- */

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
typedef struct {
    char *buf; /* argv's strings one after another, then envp's */
    uint64_t len, cap;
    int argc, envc;
} Args;

/* The file's segments into s. Static executables only: one with an interpreter (a dynamic linker) is refused. */
static bool load(Space *s, Node *n, uint64_t *entry, uint64_t *phdr, uint64_t *phnum)
{
    Ehdr eh;
    Phdr ph[32];
    if (node_read(n, &eh, sizeof eh, 0) != sizeof eh || memcmp(eh.ident, "\177ELF\2\1", 6) || eh.machine != 62 || (eh.type != 2 && eh.type != 3) ||
        eh.phentsize != sizeof(Phdr) || eh.phnum > countof(ph) || node_read(n, ph, eh.phnum * sizeof *ph, eh.phoff) != (long)(eh.phnum * sizeof *ph))
        return false;
    uint64_t bias = eh.type == 3 ? PIE_BASE : 0, top = 0;
    *phdr = 0, *phnum = eh.phnum;
    for (int i = 0; i < eh.phnum; i++) {
        if (ph[i].type == 3) return false;
        if (ph[i].type != 1) continue;
        if (ph[i].vaddr >= MMAP_BASE - bias || ph[i].memsz >= MMAP_BASE - bias - ph[i].vaddr || ph[i].filesz > ph[i].memsz) return false;
        uint64_t va = ph[i].vaddr + bias, lo = DOWN(va, PAGE), hi = UP(va + ph[i].memsz, PAGE);
        uint64_t flags = PTE_U | (ph[i].flags & 2 ? PTE_W : 0) | (ph[i].flags & 1 ? 0 : PTE_NX);
        if (lo < USER_MIN || uvm_alloc(s->root, lo, hi - lo, flags)) return false;
        for (uint64_t done = 0, c; done < ph[i].filesz; done += c) { /* straight from the file into the pages it will run from */
            c = MIN(ph[i].filesz - done, PAGE - ((va + done) & (PAGE - 1)));
            if (node_read(n, P2V(uvm_resolve(s->root, va + done)), c, ph[i].offset + done) != (long)c) return false;
        }
        if (ph[i].offset <= eh.phoff && eh.phoff - ph[i].offset < ph[i].filesz) *phdr = va + eh.phoff - ph[i].offset;
        top = MAX(top, hi);
    }
    *entry = eh.entry + bias, s->brk0 = s->brk = top;
    return top && *entry < top;
}

/* What a program finds on its stack: argc, argv, envp, the auxiliary vector, and above them the strings they point to.
   Returns the stack pointer, or 0. */
static uint64_t stack_build(Space *s, const char *path, const Args *a, uint64_t entry, uint64_t phdr, uint64_t phnum)
{
    uint32_t id[4], id7[4];
    cpuid(1, 0, id);
    cpuid(7, 0, id7);
    uint64_t plen = strlen(path) + 1, strings = UP(a->len + plen + 7 + 16, 16), rnd[2] = {rand64(), rand64()};
    uint64_t aux[][2] = {{3, phdr}, {4, sizeof(Phdr)}, {5, phnum}, {6, PAGE}, {7, 0},    {8, 0},  {9, entry}, {11, 0}, {12, 0}, {13, 0},
                         {14, 0},   {16, id[3]},       {17, 100},  {23, 0},   {25, 0},   {26, id7[1] & 1 ? 2 : 0 /* fs and gs bases can be set in user mode */},
                         {15, 0},   {31, 0},           {0, 0}};
    uint64_t nvec = 1 + (uint64_t)a->argc + 1 + (uint64_t)a->envc + 1 + 2 * countof(aux), total = strings + UP(nvec, 2) * 8;
    uint64_t size = UP(total + STACK_INIT, STACK_STEP), base = STACK_TOP - total, at = base + total - strings;
    char *img = total <= STACK_MAX / 2 ? kzalloc(total) : nullptr, *str = a->buf;
    if (!img) return 0;
    uint64_t *w = (uint64_t *)img;
    memcpy(img + (at - base), a->buf, a->len);
    *w++ = (uint64_t)a->argc;
    for (int i = 0; i < a->argc + a->envc; i++) {
        if (i == a->argc) *w++ = 0;
        size_t l = strlen(str) + 1;
        *w++ = at, at += l, str += l;
    }
    w += a->envc ? 1 : 2; /* the vectors' ends: zeroes already */
    for (unsigned i = 0; i < countof(aux); i++) { /* the three that point at strings: the file's name, the platform's, random bytes */
        const void *src = aux[i][0] == 31 ? (const void *)path : aux[i][0] == 15 ? (const void *)"x86_64" : aux[i][0] == 25 ? (const void *)rnd : nullptr;
        size_t l = aux[i][0] == 31 ? plen : aux[i][0] == 15 ? 7 : 16;
        if (src) memcpy(img + (at - base), src, l), aux[i][1] = at, at += l;
    }
    memcpy(w, aux, sizeof aux);
    s->stack_lo = STACK_TOP - size;
    bool ok = !uvm_alloc(s->root, s->stack_lo, size, PTE_U | PTE_W | PTE_NX) && !uvm_write(s->root, base, img, total);
    kfree(img);
    return ok ? base : 0; /* 16-aligned, as a program expects at its start */
}

/* A script's first line, "#!interpreter [argument]", in front of the arguments: the interpreter replaces argv[0], and
   the script's own path follows it. The path becomes the interpreter's. */
static long shebang(char *line, char *path, Args *a)
{
    char *in = line + 2, *arg, *e;
    while (*in == ' ' || *in == '\t') in++;
    for (e = in; *e && *e != '\n'; e++) {}
    while (e > in && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) e--;
    *e = 0;
    for (arg = in; *arg && *arg != ' ' && *arg != '\t'; arg++) {}
    if (*arg) *arg++ = 0;
    while (*arg == ' ' || *arg == '\t') arg++;
    if (!*in) return -ENOEXEC;
    size_t il = strlen(in) + 1, al = *arg ? strlen(arg) + 1 : 0, pl = strlen(path) + 1, old = a->argc ? strlen(a->buf) + 1 : 0;
    if (a->len - old + il + al + pl > a->cap) return -E2BIG;
    memmove(a->buf + il + al + pl, a->buf + old, a->len - old);
    memcpy(a->buf, in, il), memcpy(a->buf + il, arg, al), memcpy(a->buf + il + al, path, pl);
    a->len += il + al + pl - old, a->argc += 1 + (al != 0) + !old;
    memcpy(path, in, il);
    return 0;
}
/* The program a path names, loaded into a new address space with its stack built: what a process starts in. */
static long image(Proc *p, char *path /* PATH_MAX bytes */, Args *a, Space **space, Frame *start, char name[16])
{
    for (int depth = 0;; depth++) {
        char head[256];
        long err, got;
        uint64_t entry, phdr, phnum, sp = 0;
        Node *n = fs_exec(p, path, &err);
        if (!n) return err;
        if ((got = node_read(n, head, sizeof head - 1, 0)) > 2 && head[0] == '#' && head[1] == '!') {
            node_put(n);
            head[got] = 0;
            if ((err = depth < 4 ? shebang(head, path, a) : -ELOOP)) return err;
            continue;
        }
        Space *s = space_create();
        bool ok = s && load(s, n, &entry, &phdr, &phnum) && (sp = stack_build(s, path, a, entry, phdr, phnum));
        node_put(n);
        if (!ok) {
            if (s) space_put(s);
            return s && !sp && pmm_free_bytes() > 2 * RESERVE ? -ENOEXEC : -ENOMEM;
        }
        const char *base = path;
        for (const char *c = path; *c; c++)
            if (*c == '/') base = c + 1;
        strlcpy(name, base, 16);
        *space = s, *start = (Frame){.rip = entry, .cs = 0x23, .rflags = 0x202, .rsp = sp, .ss = 0x1b};
        return 0;
    }
}

static void user_start(void *arg)
{
    irq_off();
    user_enter(&((Proc *)arg)->start);
}
Proc *proc_spawn(const char *path, const char *const argv[], int cpu)
{
    static const char *const envp[] = {"PATH=/bin", "HOME=/", "TERM=vt100", nullptr};
    Proc *p = kzalloc(sizeof *p);
    char *full = kmalloc(PATH_MAX);
    Args a = {.buf = kmalloc(16 * KiB), .cap = 16 * KiB};
    bool ok = p && full && a.buf && strlen(path) < PATH_MAX - 8;
    for (int e = 0; ok && e < 2; e++)
        for (const char *const *v = e ? envp : argv; ok && *v; v++, e ? a.envc++ : a.argc++)
            if ((ok = a.len + strlen(*v) < a.cap)) memcpy(a.buf + a.len, *v, strlen(*v) + 1), a.len += strlen(*v) + 1;
    if (ok) {
        bool bare = true; /* a bare name is a program of /bin */
        for (const char *c = path; *c; c++) bare &= *c != '/';
        ksnprintf(full, PATH_MAX, "%s%s", bare ? "/bin/" : "", path);
        p->pid = p->pgid = p->sid = atomic_fetch_add(&next_pid, 1), p->umask = 022;
        p->cwd = fs_root();
        ok = (p->files = files_new()) && !image(p, full, &a, &p->space, &p->start, p->name) && (p->thread = thread_create(user_start, p, p->name, cpu, p));
        if (!ok) {
            if (p->space) space_put(p->space);
            if (p->files) files_put(p->files);
            node_put(p->cwd);
        }
    }
    kfree(full), kfree(a.buf);
    if (!ok) {
        kfree(p);
        return nullptr;
    }
    uint64_t f = spin_lock(&procs);
    list(p);
    spin_unlock(&procs, f);
    thread_start(p->thread);
    return p;
}

/* clone(2), as far as it makes a process: fork (the child gets a copy of everything) and vfork (it runs in the
   parent's memory, and the parent waits, until it execs or exits). */
long proc_fork(Proc *p, Frame *f, uint64_t flags, uint64_t stack, uint64_t ptid, uint64_t ctid, uint64_t tls)
{
    enum { VM = 0x100, FILES = 0x400, VFORK = 0x4000, THREAD = 0x10000, SETTLS = 0x80000, PARENT_SETTID = 0x100000,
           CHILD_CLEARTID = 0x200000, CHILD_SETTID = 0x1000000 };
    if ((flags & THREAD) || ((flags & VM) && !(flags & VFORK))) return -ENOSYS; /* threads: not yet */
    Proc *c = kzalloc(sizeof *c);
    if (!c) return -ENOMEM;
    *c = (Proc){.pid = atomic_fetch_add(&next_pid, 1), .pgid = p->pgid, .sid = p->sid, .umask = p->umask, .sigign = p->sigign, .start = *f, .parent = p};
    memcpy(c->name, p->name, sizeof c->name);
    c->start.rax = 0; /* what fork returns in the child */
    if (stack) c->start.rsp = stack;
    if (flags & VM)
        atomic_fetch_add(&p->space->refs, 1), c->space = p->space;
    else
        c->space = space_clone(p->space);
    if (c->space) c->files = flags & FILES ? files_ref(p->files) : files_copy(p->files);
    /* A child in the parent's memory stays on the parent's processor: that is where the memory's translations are kept right. */
    if (c->files) c->thread = thread_create(user_start, c, c->name, flags & VM ? (int)this_cpu()->id : -1, c);
    Thread *t = c->thread;
    if (!t) {
        if (c->files) files_put(c->files);
        if (c->space) space_put(c->space);
        kfree(c);
        return -ENOMEM;
    }
    c->cwd = node_ref(p->cwd);
    c->tid_addr = flags & CHILD_CLEARTID ? ctid : 0;
    t->fsbase = flags & SETTLS ? tls : rdmsr(MSR_FS_BASE), t->gsbase = rdmsr(MSR_KERNEL_GS_BASE);
    uint64_t fl = irq_save();
    xsave(t->xsave); /* the vector and floating-point registers as they are now */
    irq_restore(fl);
    int pid = c->pid;
    if (flags & PARENT_SETTID) copy_out(ptid, &pid, 4);
    if (flags & CHILD_SETTID) flags & VM ? (void)copy_out(ctid, &pid, 4) : (void)uvm_write(c->space->root, ctid, &pid, 4);
    fl = spin_lock(&procs);
    c->sibling = p->children, p->children = c;
    list(c);
    spin_unlock(&procs, fl);
    thread_start(t);
    if (flags & VFORK) {
        fl = spin_lock(&procs);
        while (!c->exec_done && !c->exited) wq_sleep(&c->event, &procs); /* c stays ours to look at: only we can wait for it */
        spin_unlock(&procs, fl);
    }
    return pid;
}

static long args_in(Args *a, uint64_t uvec, int *count) /* a vector of strings in the process's memory */
{
    for (uint64_t ptr; uvec; uvec += 8, (*count)++) {
        if (copy_in(&ptr, uvec, 8)) return -EFAULT;
        if (!ptr) break;
        long l = copy_str(a->buf + a->len, ptr, a->cap - a->len);
        if (l < 0) return l == -ENAMETOOLONG ? -E2BIG : l;
        a->len += (uint64_t)l + 1;
    }
    return 0;
}
long proc_exec(Proc *p, Frame *f, uint64_t upath, uint64_t uargv, uint64_t uenvp)
{
    char *path = kmalloc(PATH_MAX), name[16];
    Args a = {.buf = kmalloc(ARG_MAX), .cap = ARG_MAX};
    Space *s = nullptr, *old = p->space;
    Frame start;
    long r = path && a.buf ? copy_str(path, upath, PATH_MAX) : -ENOMEM;
    if (r >= 0) r = args_in(&a, uargv, &a.argc);
    if (!r) r = args_in(&a, uenvp, &a.envc);
    if (!r) r = image(p, path, &a, &s, &start, name);
    kfree(path), kfree(a.buf);
    if (r) return r;
    /* From here there is no old program to return an error to. */
    Thread *t = this_cpu()->cur;
    uint64_t fl = irq_save();
    p->space = s;
    wrcr3(s->root);
    memset(t->xsave, 0, xsave_size), *(uint32_t *)((char *)t->xsave + 24) = 0x1f80; /* registers as a new program finds them */
    xrstor(t->xsave), this_cpu()->fpu = t;
    wrmsr(MSR_FS_BASE, 0), wrmsr(MSR_KERNEL_GS_BASE, 0);
    irq_restore(fl);
    space_put(old);
    files_exec(p->files);
    memcpy(p->name, name, sizeof name), memcpy(t->name, name, sizeof name);
    p->tid_addr = 0;
    fl = spin_lock(&procs);
    p->exec_done = true; /* a vfork parent has its memory to itself again */
    wq_wake(&p->event, ALL);
    spin_unlock(&procs, fl);
    *f = start;
    return 0;
}
