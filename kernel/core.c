/* What is left of a program that a signal ended: its memory and registers in a file, for a debugger ("core dumped"). Where and how it is called is said by
   /proc/sys/kernel/core_pattern, how long it may be by RLIMIT_CORE; a pattern that names a program to be given it ("|...") means none here. */
#include "fs.h"

typedef struct Regs {
    struct Regs *next;
    const Thread *t;
    long nr; /* the system call it was in, or -1 */
    Frame f;
    uint64_t fs, gs;
    uint8_t fp[];
} Regs;
struct Dump {
    Thread *by;
    Regs *list; /* the first is `by` */
    int n;
    WaitQ come;
};
typedef struct {
    uint64_t start, end, flags; /* flags: an ELF segment's */
    uint64_t kept, at;          /* bytes of it in the file, and where there */
} Seg;
typedef struct {
    uint8_t *p;
    size_t n, cap;
    bool bad;
} Buf;
enum { DUMPS = 1u << 2 | 1u << 3 | 1u << 4 | 1u << 5 | 1u << 6 | 1u << 7 | 1u << 10 | 1u << 23 | 1u << 24 | 1u << 30, SEGS = 65000 }; /* QUIT ILL TRAP ABRT BUS FPE SEGV XCPU XFSZ SYS */

static void add(Buf *b, const void *p, size_t n)
{
    if (b->bad) return;
    if (b->n + n > b->cap) {
        uint8_t *more = kmalloc(b->cap = MAX(2 * b->cap, b->n + n + 4096));
        if (!more) {
            b->bad = true;
            return;
        }
        if (b->n) memcpy(more, b->p, b->n);
        kfree(b->p), b->p = more;
    }
    if (p) memcpy(b->p + b->n, p, n);
    else memset(b->p + b->n, 0, n);
    b->n += n;
}
static void note(Buf *b, const char *who, uint32_t type, const void *p, size_t n)
{
    const uint32_t len = (uint32_t)strlen(who) + 1, h[3] = {len, (uint32_t)n, type};
    add(b, h, 12), add(b, who, len), add(b, nullptr, UP(len, 4) - len), add(b, p, n), add(b, nullptr, UP(n, 4) - n);
}
static Regs *see(long nr) /* the running thread as it is; or null */
{
    Thread *t = this_thread();
    Regs *s = kmalloc(sizeof *s + xsave_size);
    if (!s) return nullptr;
    *s = (Regs){.t = t, .nr = nr, .f = *t->uf, .fs = rdmsr(MSR_FS_BASE), .gs = rdmsr(MSR_KERNEL_GS_BASE)};
    uint64_t f = irq_save();
    xsave(t->xsave), memcpy(s->fp, t->xsave, xsave_size);
    irq_restore(f);
#ifndef __aarch64__
    uint32_t lo, hi;
    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    memset(s->fp + 464, 0, 48), memcpy(s->fp + 464, (uint64_t[1]){lo | (uint64_t)hi << 32}, 8); /* (where Linux says which parts there are) */
#endif
    return s;
}
bool core_wait(long nr) /* another thread writes what is left of the process: this one says how it is, and waits for the end */
{
    Thread *t = this_thread();
    Proc *p = t->proc;
    uint64_t f = spin_lock(&p->sig);
    const bool is = p->dump && p->dump->by != t;
    spin_unlock(&p->sig, f);
    if (!is) return false;
    Regs *s = see(nr);
    f = spin_lock(&p->sig);
    if (p->dump && s) {
        for (Regs *o = p->dump->list; o && s; o = o->next)
            if (o->t == t) kfree(s), s = nullptr;
        if (s) s->next = p->dump->list->next, p->dump->list->next = s, p->dump->n++;
    } else kfree(s);
    if (p->dump) wq_wake(&p->dump->come, ALL);
    while (p->dump && !p->exiting) wq_wait(&p->stop_wait, &p->sig, 0, ATT_KILL);
    spin_unlock(&p->sig, f);
    return true;
}
static void status_of(Buf *b, const Proc *p, const Regs *s, int sig)
{
    const Frame *f = &s->f;
    const PidNs *ns = p->pids;
    struct {
        int info[3];
        short sig, pad;
        uint64_t pending, blocked;
        int id[4];
        uint64_t times[8], regs[27];
        int has_fp, pad2;
    } st = {.info = {sig}, .sig = (short)sig, .pending = s->t->sigpending | p->sigpending, .blocked = s->t->sigmask, .id = {s->t->nr[ns->level], p->parent ? num_in(p->parent->pids, p->parent->nr, ns) : 0, p->gr[ns->level], p->se[ns->level]},
#ifdef __aarch64__
            .regs = {f->x[0]}, .has_fp = 1};
    memcpy(st.regs, f->x, MIN(sizeof st.regs, sizeof f->x)); /* (Linux's are 34: arm64/README) */
    (void)s;
#else
            .regs = {f->r15, f->r14, f->r13, f->r12, f->rbp, f->rbx, f->r11, f->r10, f->r9, f->r8, f->rax, f->rcx, f->rdx, f->rsi, f->rdi, (uint64_t)s->nr, f->rip, f->cs, f->rflags, f->rsp, f->ss, s->fs, s->gs, 0, 0, 0, 0}, .has_fp = 1};
#endif
    static_assert(sizeof st == 336);
    note(b, "CORE", 1, &st, sizeof st);
}
static void notes(Buf *b, Proc *p, const Regs *s, int sig, const int32_t *info, const AreaSeen *a, size_t na)
{
    Space *sp = p->space;
    status_of(b, p, s, sig);
    struct {
        char state, name, zombie, nice;
        int pad;
        uint64_t flags;
        uint32_t id[6];
        char file[16], args[80];
    } ps = {.name = 'R', .id = {p->cred.uid, p->cred.gid, (uint32_t)p->nr[p->pids->level], p->parent ? (uint32_t)num_in(p->parent->pids, p->parent->nr, p->pids) : 0, (uint32_t)p->gr[p->pids->level], (uint32_t)p->se[p->pids->level]}};
    static_assert(sizeof ps == 136);
    memcpy(ps.file, p->name, 16);
    const uint64_t from = sp->args[0], n = MIN(sp->args[1] - from, sizeof ps.args - 1);
    if (from && !copy_in(ps.args, from, n))
        for (uint64_t i = 0; i + 1 < n; i++) ps.args[i] = ps.args[i] ? ps.args[i] : ' ';
    note(b, "CORE", 3, &ps, sizeof ps);
    note(b, "CORE", 0x53494749, info, 128);
    note(b, "CORE", 6, sp->aux, sizeof sp->aux);
    Buf files = {0}, names = {0};
    uint64_t head[2] = {0, PAGE};
    add(&files, head, 16);
    for (size_t i = 0; i < na; i++) {
        uint64_t dev, ino, w[3] = {a[i].start, a[i].end, a[i].off / PAGE};
        char *mine = a[i].at.n ? place_said(a[i].at, &dev, &ino) : nullptr;
        const char *is = mine ? mine : a[i].name && *a[i].name->path == '/' ? a[i].name->path : nullptr;
        if (is) add(&files, w, 24), add(&names, is, strlen(is) + 1), head[0]++;
        kfree(mine);
    }
    if (!files.bad && !names.bad) memcpy(files.p, head, 16), add(&files, names.p, names.n), files.bad ? (void)0 : note(b, "CORE", 0x46494c45, files.p, files.n);
    kfree(files.p), kfree(names.p);
    for (const Regs *t = s; t; t = t->next) {
        if (t != s) status_of(b, p, t, sig);
        note(b, "CORE", 2, t->fp, 512);
        note(b, "LINUX", 0x202, t->fp, xsave_size);
    }
}
static size_t segments(const Space *s, const AreaSeen *a, size_t na, uint32_t bits /* coredump_filter: 1 memory of its own, 2 shared, 4 and 8 files' likewise, 16 their heads */, Seg *v)
{
    const uint64_t root = s->root;
    const Vma *not = s->undumped;
    size_t n = 0, k = 0;
    for (uint64_t va = 0; n < SEGS && (va = uvm_next(root, va, USER_END, true)) < USER_END;) {
        const UvmRun r = uvm_run(root, va);
        while (va < r.end && n < SEGS) { /* as far as it is of one file, or of none */
            while (k < na && a[k].end <= va) k++;
            const bool in = k < na && a[k].start <= va, file = in && (a[k].at.n || a[k].name) && !(r.flags & PTE_W) && a[k].end <= STACK_TOP;
            while (not && not->end <= va) not = not->next;
            uint64_t end = MIN(r.end, in ? a[k].end : k < na ? a[k].start : r.end);
            if (not) end = MIN(end, not->start > va ? not->start : not->end);
            if (not && not->start <= va) {
                va = end;
                continue;
            }
            uint32_t magic = 0;
            const bool common = in && a[k].shared, left = !(bits & (file ? common ? 8 : 4 : common ? 2 : 1));
            const bool there = file && left && (!(r.flags & PTE_NX) || end - va > 4 * MiB); /* the rest may have been written to before it was protected, as the linker does */
            if (file) uvm_read(root, va, &magic, 4);
            v[n++] = (Seg){va, end, 4 | (r.flags & PTE_W ? 2 : 0) | (r.flags & PTE_NX ? 0 : 1), !there ? !file && left ? 0 : end - va : magic == 0x464c457f && bits & 16 ? PAGE : 0, 0}; /* what is to be found in the file itself is left out, but for the head that says which it was */
            va = end;
        }
    }
    return n;
}
static bool blank(const uint64_t *p)
{
    for (size_t i = 0; i < PAGE / 8; i++)
        if (p[i]) return false;
    return true;
}
static char *named(const Proc *p, int sig) /* the file, from its pattern; to be freed */
{
    char pat[256], *s = kmalloc(PATH_MAX);
    if (!s) return nullptr;
    size_t n = 0;
    knob_said("core_pattern", pat, sizeof pat);
    bool pid = false;
    for (const char *c = pat; *c && *c != '\n' && n < PATH_MAX - 300; c++) {
        if (*c != '%') {
            s[n++] = *c;
            continue;
        }
        const char *e = p->exe ? p->exe : "";
        char host[65] = "";
        switch (*++c) {
        case 0: c--; break;
        case '%': s[n++] = '%'; break;
        case 'p': case 'i': pid = true, n += (size_t)ksnprintf(s + n, 16, "%d", p->nr[p->pids->level]); break;
        case 'P': case 'I': pid = true, n += (size_t)ksnprintf(s + n, 16, "%d", p->pid); break;
        case 'u': n += (size_t)ksnprintf(s + n, 16, "%u", p->cred.uid); break;
        case 'g': n += (size_t)ksnprintf(s + n, 16, "%u", p->cred.gid); break;
        case 'd': s[n++] = p->cred.hidden ? '0' : '1'; break;
        case 's': n += (size_t)ksnprintf(s + n, 16, "%d", sig); break;
        case 't': n += (size_t)ksnprintf(s + n, 24, "%lu", wall_ns() / 1000000000); break;
        case 'c': n += (size_t)ksnprintf(s + n, 24, "%lu", p->lim[4][0]); break;
        case 'h': uts_name(false, host), n += (size_t)ksnprintf(s + n, 66, "%s", host); break;
        case 'e': case 'f':
            for (const char *q = p->name; *q; q++) s[n++] = *q == '/' ? '!' : *q;
            break;
        case 'E':
            for (; *e && n < PATH_MAX - 300; e++) s[n++] = *e == '/' ? '!' : *e;
            break;
        }
    }
    s[n] = 0;
    knob_said("core_uses_pid", pat, sizeof pat);
    if (n && *pat == '1' && !pid) ksnprintf(s + n, 16, ".%d", p->nr[p->pids->level]);
    if (!n || *s == '|') kfree(s), s = nullptr;
    return s;
}
static bool out(Node *n, const void *p, uint64_t len, uint64_t at) { return node_put_in(n, p, len, at) == (long)len; }
bool core_dump(long nr, int sig, const SigInfo *how) /* the running process is about to end by that. true: it left a file */
{
    Thread *t = this_thread();
    Proc *p = t->proc;
    const uint64_t most = p->lim[4][0];
    if (sig < 1 || sig > 31 || !(DUMPS >> (sig - 1) & 1) || p->cred.hidden || !p->space) return false;
    if (most < PAGE && most) return false;
    struct Dump d = {.by = t, .list = most ? see(nr) : nullptr, .n = 1};
    if (!d.list) return false;
    d.list->next = nullptr;
    /* the others stand still, each having said how it is; one that cannot come soon is left out */
    uint64_t f = spin_lock(&p->sig);
    if (p->dump || p->exiting) {
        const bool wait = p->dump;
        spin_unlock(&p->sig, f), kfree(d.list);
        if (wait) core_wait(nr);
        return false;
    }
    p->dump = &d;
    for (Thread *o = p->threads; o; o = o->pnext)
        if (o != t) thread_attention(o, ATT_STOP | ATT_SIG); /* (out of any wait) */
    for (const uint64_t end = now_ns() + 2000000000; d.n < p->nthreads - p->nhelpers && !p->exiting;)
        if (wq_wait(&d.come, &p->sig, end, ATT_KILL) != WOKEN) break;
    spin_unlock(&p->sig, f);

    bool ok = false;
    size_t na = 0, ns = 0;
    char *path = named(p, sig);
    AreaSeen *a = areas_see(p->space, &na);
    Seg *v = kmalloc(SEGS * sizeof *v);
    uint8_t *page = kmalloc(PAGE);
    Place at = {0};
    Buf b = {0};
    int32_t info[32] = {0};
    sig_info_out(info, sig, how);
    if (path && v && page && !core_file(p, path, &at)) {
        const uint64_t root = p->space->root;
        ns = segments(p->space, a, na, p->corebits, v);
        notes(&b, p, d.list, sig, info, a, na);
        const uint64_t heads = 64 + 56 * (ns + 1), body = UP(heads + b.n, PAGE);
        uint64_t end = body;
        Buf h = {0};
        const uint8_t elf[16] = {0x7f, 'E', 'L', 'F', 2, 1, 1};
        struct {
            uint16_t type, machine;
            uint32_t version;
            uint64_t start, ph, sh;
            uint32_t flags;
            uint16_t size, phsize, phn, shsize, shn, shstr;
        } e = {4, 62, 1, 0, 64, 0, 0, 64, 56, (uint16_t)(ns + 1), 0, 0, 0};
        typedef struct {
            uint32_t type, flags;
            uint64_t off, va, pa, filesz, memsz, align;
        } Ph;
        add(&h, elf, 16), add(&h, &e, 48);
        add(&h, &(Ph){4, 0, heads, 0, 0, b.n, 0, 4}, 56);
        for (size_t i = 0; i < ns; i++) v[i].at = end, end += v[i].kept, add(&h, &(Ph){1, (uint32_t)v[i].flags, v[i].at, v[i].start, 0, v[i].kept, v[i].end - v[i].start, PAGE}, 56);
        ok = !b.bad && !h.bad && out(at.n, h.p, h.n, 0) && (heads + b.n > most || out(at.n, b.p, b.n, heads));
        for (size_t i = 0; ok && i < ns && !p->exiting; i++)
            for (uint64_t o = 0; ok && o < v[i].kept && v[i].at + o + PAGE <= most && !p->exiting; o += PAGE)
                if (!uvm_read(root, v[i].start + o, page, PAGE) && !blank((uint64_t *)page)) ok = out(at.n, page, PAGE, v[i].at + o);
        end = MIN(end, most);
        if (ok && at.n->size < end) ok = out(at.n, "", 1, end - 1); /* (what is all zeroes is a hole) */
        kfree(h.p);
    }
    if (at.n) place_put(at);
    if (a) areas_seen(a, na);
    kfree(b.p), kfree(v), kfree(page), kfree(path);
    f = spin_lock(&p->sig);
    p->dump = nullptr;
    wq_wake(&p->stop_wait, ALL);
    spin_unlock(&p->sig, f);
    for (Regs *s = d.list, *next; s; s = next) next = s->next, kfree(s);
    return ok;
}
