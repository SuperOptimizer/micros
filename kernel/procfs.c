/* /proc: the machine and its processes as text, written anew at each read, and links to what a process has open. The files are
   nodes of the tree like all others, whose `made` says what they are of; those of a process come to be when somebody looks for them, and
   go when somebody looks and it has ended. */
#include "fs.h"

enum { KNOB = 128 }; /* so much of what was written to one is kept */
static Mutex knob;
static const char *const known[] = {"core_pattern", "core_uses_pid", "lease-break-time"};
static const Node *knobs_at[countof(known)]; /* those that the kernel wants to know */
void knob_said(const char *name, char *to, size_t cap)
{
    unsigned i = 0;
    while (strcmp(known[i], name)) i++;
    const Node *n = knobs_at[i];
    mutex_lock(&knob);
    strlcpy(to, n && n->link ? n->link : "", cap);
    mutex_unlock(&knob);
}

#ifndef __aarch64__
/* The features of cpuid under the names Linux gives them, which are what programs look for: a register's bits from 0 up,
   "-" where a bit has no name or is something that this kernel does not turn on for programs (AMX, protection keys). */
static const struct {
    uint32_t leaf, sub;
    uint8_t reg;
    const char *names;
} words[] = {
    {1, 0, 3, "fpu vme de pse tsc msr pae mce cx8 apic - sep mtrr pge mca cmov pat pse36 pn clflush - dts acpi mmx fxsr sse sse2 ss ht tm ia64 pbe"},
    {0x80000001, 0, 3, "- - - - - - - - - - - syscall - - - - - - - mp nx - mmxext - - fxsr_opt pdpe1gb rdtscp - lm 3dnowext 3dnow"},
    {1, 0, 2, "pni pclmulqdq dtes64 monitor ds_cpl vmx smx est tm2 ssse3 cid sdbg fma cx16 xtpr pdcm - pcid dca sse4_1 sse4_2 x2apic movbe popcnt "
              "tsc_deadline_timer aes xsave - avx f16c rdrand hypervisor"},
    {0x80000001, 0, 2, "lahf_lm cmp_legacy svm extapic cr8_legacy abm sse4a misalignsse 3dnowprefetch osvw ibs xop skinit wdt - lwp fma4 tce - nodeid_msr "
                       "- tbm topoext perfctr_core perfctr_nb - bpext ptsc perfctr_llc mwaitx"},
    {0xd, 1, 0, "xsaveopt xsavec xgetbv1 xsaves"},
    {7, 0, 1, "fsgsbase tsc_adjust sgx bmi1 hle avx2 - smep bmi2 erms invpcid rtm cqm - mpx rdt_a avx512f avx512dq rdseed adx smap avx512ifma - clflushopt "
              "clwb intel_pt avx512pf avx512er avx512cd sha_ni avx512bw avx512vl"},
    {7, 1, 0, "sha512 sm3 sm4 - avx_vnni avx512_bf16 - - - - - - - - - - - - - - - - - avx_ifma"},
    {7, 0, 2, "- avx512vbmi umip - - waitpkg avx512_vbmi2 - gfni vaes vpclmulqdq avx512_vnni avx512_bitalg - avx512_vpopcntdq - - - - - - - rdpid - "
              "bus_lock_detect cldemote - movdiri movdir64b"},
    {7, 0, 3, "- - avx512_4vnniw avx512_4fmaps fsrm - - - avx512_vp2intersect - md_clear - - - serialize - tsxldtrk - - - - - - avx512_fp16 - - - - flush_l1d "
              "arch_capabilities"},
};
static uint32_t cpu_reg(uint32_t leaf, uint32_t sub, uint8_t reg) /* 0 where the processor does not know the leaf */
{
    uint32_t r[4];
    cpuid(leaf & 0x80000000, 0, r);
    if (r[0] < leaf) return 0;
    if (leaf == 7 && sub) {
        cpuid(7, 0, r);
        if (r[0] < sub) return 0;
    }
    cpuid(leaf, sub, r);
    return r[reg];
}
static size_t cpu_text(char *t, size_t cap) /* all but its number, which is all that sets them apart */
{
    uint32_t r[4], v = cpu_reg(1, 0, 0), family = v >> 8 & 15, model = v >> 4 & 15;
    char vendor[13] = "", brand[49] = "", *b = brand;
    size_t n = 0;
    cpuid(0, 0, r), memcpy(vendor, &r[1], 4), memcpy(vendor + 4, &r[3], 4), memcpy(vendor + 8, &r[2], 4);
    for (uint32_t i = 0; i < 12; i++) memcpy(brand + 4 * i, &(uint32_t){cpu_reg(0x80000002 + i / 4, 0, i % 4)}, 4);
    while (*b == ' ') b++;
    if (family == 6 || family == 15) model |= v >> 12 & 0xf0;
    if (family == 15) family += v >> 20 & 0xff;
#define SAY(...) (n += (size_t)ksnprintf(t + n, cap - n, __VA_ARGS__))
    SAY("vendor_id\t: %s\ncpu family\t: %u\nmodel\t\t: %u\nmodel name\t: %s\nstepping\t: %u\ncpu MHz\t\t: %lu.%03lu\n", vendor, family, model, *b ? b : "unknown",
        v & 15, tsc_hz / 1000000, tsc_hz / 1000 % 1000);
    SAY("fpu\t\t: yes\ncpuid level\t: %u\nwp\t\t: yes\nflags\t\t:", r[0]);
    for (unsigned w = 0; w < countof(words); w++) {
        uint32_t bits = cpu_reg(words[w].leaf, words[w].sub, words[w].reg);
        for (const char *s = words[w].names; *s; bits >>= 1) {
            size_t l = 0;
            while (s[l] && s[l] != ' ') l++;
            if ((bits & 1) && *s != '-') t[n++] = ' ', memcpy(t + n, s, l), n += l;
            s += l + (s[l] != 0);
        }
    }
    if (cpu_features & CPU_INVTSC) SAY(" constant_tsc nonstop_tsc");
    SAY("\nclflush size\t: %u\n\n", (cpu_reg(1, 0, 1) >> 8 & 0xff) * 8);
#undef SAY
    return n;
}
#endif
void say(Text *x, const char *fmt, ...)
{
    for (;;) {
        va_list ap;
        va_start(ap, fmt);
        size_t room = x->cap - x->n, l = (size_t)kvsnprintf(x->t + x->n, room, fmt, ap);
        va_end(ap);
        if (l < room) {
            x->n += l;
            return;
        }
        size_t cap = MAX(2 * x->cap, x->n + l + 1024);
        char *t = x->bad ? nullptr : kmalloc(cap);
        if (!t) {
            x->bad = true;
            return;
        }
        if (x->n) memcpy(t, x->t, x->n);
        kfree(x->t), x->t = t, x->cap = cap;
    }
}

/* ---- the machine ---- */

static void cpuinfo(Text *x)
{
    enum { CPU = 4096 }; /* room for one processor: all the names above are under 2 KiB */
    char *one = kmalloc(CPU);
    if (!one) {
        x->bad = true;
        return;
    }
#ifdef __aarch64__ /* they need not all be of a kind */
    static const char *const names[] = {"fp", "asimd", "evtstrm", "aes", "pmull", "sha1", "sha2", "crc32", "atomics", "fphp", "asimdhp", "cpuid", "asimdrdm", "jscvt", "fcma", "lrcpc", "dcpop", "sha3", "sm3", "sm4", "asimddp"};
    size_t n = 0;
    for (unsigned i = 0; i < countof(names); i++)
        if (arm_hwcap() >> i & 1) n += (size_t)ksnprintf(one + n, CPU - n, " %s", names[i]);
    one[n] = 0;
    for (int i = 0; i < ncpu; i++)
        if (cpus[i] && atomic_load(&cpus[i]->online))
            say(x, "processor\t: %d\nBogoMIPS\t: %lu.%02lu\nFeatures\t:%s\nCPU implementer\t: 0x%02x\nCPU architecture: 8\nCPU variant\t: 0x%x\nCPU part\t: 0x%03x\nCPU revision\t: %u\n\n", i,
                tsc_hz / 500000, tsc_hz / 5000 % 100, one, arm_midr[i] >> 24, arm_midr[i] >> 20 & 15, arm_midr[i] >> 4 & 0xfff, arm_midr[i] & 15);
#else
    one[cpu_text(one, CPU)] = 0;
    for (int i = 0; i < ncpu; i++)
        if (cpus[i] && atomic_load(&cpus[i]->online)) say(x, "processor\t: %d\n%s", i, one);
#endif
    kfree(one);
}
static void part_line(Blk *b, uint64_t rdev, void *arg)
{
    if (b->nblocks) say(arg, "%4u %8lu %10lu %s\n", (unsigned)(rdev >> 8 & 0xfff), (rdev & 0xff) | (rdev >> 12 & ~0xfful), b->nblocks * b->block_size / KiB, b->name);
}
static void mounts(Text *x, int pid, bool info)
{
    Place root;
    View *ns = (View *)proc_ns(pid, 0, NS_MNT);
    if (ns && proc_place(pid, true, &root)) mounts_text(x, ns, root, info), place_put(root);
    ns_put((Ns *)ns);
}
static uint64_t ticks(uint64_t ns) { return ns / 10000000; } /* hundredths of a second, which is what times are told in */
static uint64_t idle_ns(int cpu)
{
    uint64_t v[2] = {0};
    thread_times(cpus[cpu]->idle, v);
    return v[0] + v[1];
}
static void stat(Text *x)
{
    uint64_t now = now_ns(), all = 0, irqs = 0;
    int n = 0;
    uint64_t switches = 0;
    for (int i = 0; i < ncpu; i++)
        if (atomic_load(&cpus[i]->online)) all += MIN(idle_ns(i), now), irqs += cpus[i]->irqs, switches += cpus[i]->switches, n++;
    say(x, "cpu  %lu 0 0 %lu 0 0 0 0 0 0\n", ticks((uint64_t)n * now - all), ticks(all));
    for (int i = 0; i < ncpu; i++)
        if (atomic_load(&cpus[i]->online)) say(x, "cpu%d %lu 0 0 %lu 0 0 0 0 0 0\n", i, ticks(now - MIN(idle_ns(i), now)), ticks(MIN(idle_ns(i), now)));
    say(x, "intr %lu\nctxt %lu\nbtime %lu\nprocesses %d\nprocs_running %u\nprocs_blocked 0\n", irqs, switches, (wall_base - (uint64_t)clock_ahead(7)) / 1000000000, proc_last(), MAX(threads_running(), 1u));
}
static void uptime(Text *x)
{
    uint64_t up = (now_ns() + (uint64_t)clock_ahead(7)) / 10000000, idle = 0;
    for (int i = 0; i < ncpu; i++)
        if (atomic_load(&cpus[i]->online)) idle += ticks(idle_ns(i));
    say(x, "%lu.%02lu %lu.%02lu\n", up / 100, up % 100, idle / 100, idle % 100);
}
static void uuid(Text *x, uint64_t a, uint64_t b)
{
    a = (a & ~0xf000ull) | 0x4000, b = (b & ~(3ull << 62)) | 2ull << 62;
    say(x, "%08lx-%04lx-%04lx-%04lx-%012lx\n", a >> 32, a >> 16 & 0xffff, a & 0xffff, b >> 48, b & 0xffffffffffff);
}
static void meminfo(Text *x)
{
    uint64_t total = pmm_total_bytes() / KiB, left = pmm_free_bytes() / KiB, cache = cache_bytes() / KiB; /* the cache keeps what it has: it is not available */
    say(x, "MemTotal:       %8lu kB\nMemFree:        %8lu kB\nMemAvailable:   %8lu kB\nBuffers:        %8u kB\nCached:         %8lu kB\nSwapCached:     %8u kB\n", total, left, left, 0, cache, 0);
    say(x, "SwapTotal:      %8lu kB\nSwapFree:       %8lu kB\nShmem:          %8u kB\nSReclaimable:   %8u kB\n", swap_bytes(false) / KiB, swap_bytes(true) / KiB, 0, 0);
}

/* ---- a process ---- */

static void copied(Text *x, int pid, bool env) /* its arguments or its environment, as they are in its memory now */
{
    Space *s = proc_part(pid, PART_SPACE);
    if (!s) return;
    uint64_t at = s->args[env], end = s->args[env + 1];
    char *b = kmalloc(PAGE);
    if (!b) x->bad = true;
    for (uint64_t c; b && at < end; at += c) {
        c = MIN(end - at, PAGE - 1);
        if (space_read(s, at, b, c)) break;
        for (size_t i = 0; i < c; i += strlen(b + i) + 1) { /* (with the zeroes that end them) */
            b[c] = 0;
            size_t l = strlen(b + i);
            say(x, "%s", b + i);
            if (i + l < c) say(x, "%c", 0);
        }
    }
    kfree(b);
    space_put(s);
}
static void map_line(Text *x, uint64_t start, uint64_t end, unsigned prot, bool shared, uint64_t off, uint64_t dev, uint64_t ino, const char *name)
{
    char line[128];
    int n = ksnprintf(line, sizeof line, "%lx-%lx %c%c%c%c %08lx %02x:%02x %lu ", start, end, prot & 1 ? 'r' : '-', prot & 2 ? 'w' : '-', prot & 4 ? 'x' : '-', shared ? 's' : 'p',
                      off, (uint32_t)(dev >> 8 & 0xfff), (uint32_t)(dev & 0xff), ino);
    while (*name && n < 73) line[n++] = ' ', line[n] = 0;
    say(x, "%s%s\n", line, name);
}
static void map_more(Text *x, Space *s, uint64_t start, uint64_t end, unsigned prot, bool shared) /* smaps: how much of it there is */
{
    uint64_t there = 0, own = 0, locked = 0, away = 0;
    mutex_lock(&s->lock);
    for (uint64_t va = start; (va = uvm_next(s->root, va, end, true)) < end;) {
        UvmRun r = uvm_run(s->root, va);
        const uint64_t to = MIN(r.end, end);
        uint64_t n = r.end <= end && va >= start ? r.there : 0;
        if (r.end > end)
            for (uint64_t at = va; at < to; at += PAGE) n += uvm_resolve(s->root, at) != 0;
        there += n, away += r.end <= end ? r.away : 0, va = to;
        if (!(r.flags & (PTE_SHARED | PTE_COMMON | PTE_FILE))) own += n;
    }
    for (const Vma *v = s->locked; v; v = v->next)
        if (v->start < end && v->end > start) locked += MIN(v->end, end) - MAX(v->start, start);
    mutex_unlock(&s->lock);
    const uint64_t k = PAGE / KiB, size = (end - start) / KiB;
    say(x, "Size:           %8lu kB\nKernelPageSize: %8lu kB\nMMUPageSize:    %8lu kB\nRss:            %8lu kB\nPss:            %8lu kB\n", size, k, k, there * k, there * k);
    say(x, "Shared_Clean:   %8lu kB\nShared_Dirty:   %8u kB\nPrivate_Clean:  %8u kB\nPrivate_Dirty:  %8lu kB\nReferenced:     %8lu kB\nAnonymous:      %8lu kB\n", (there - own) * k, 0, 0, own * k, there * k, own * k);
    say(x, "Swap:           %8lu kB\nLocked:         %8lu kB\nVmFlags:%s%s%s%s%s\n", away * k, MIN(locked / KiB, there * k), prot & 1 ? " rd" : "", prot & 2 ? " wr" : "", prot & 4 ? " ex" : "", shared ? " sh" : "", locked ? " lo" : "");
}
static void map_own(Text *x, Space *s, uint64_t heap /* 0: it was told */, uint64_t top, uint64_t stack /* its page's flags */, bool more) /* the heap, if nothing is above it, and the stack */
{
    if (heap) map_line(x, heap, top, 3, false, 0, 0, 0, "[heap]"), more ? map_more(x, s, heap, top, 3, false) : (void)0;
    map_line(x, STACK_TOP - STACK_MAX, STACK_TOP, stack & PTE_NX ? 3 : 7, false, 0, 0, 0, "[stack]");
    if (more) map_more(x, s, STACK_TOP - STACK_MAX, STACK_TOP, 3, false);
}
static void maps(Text *x, int pid, bool more)
{
    Space *s = proc_part(pid, PART_SPACE);
    if (!s) return;
    size_t n;
    AreaSeen *v = areas_see(s, &n);
    mutex_lock(&s->lock);
    const uint64_t heap = s->brk0, top = UP(s->brk, PAGE), stack = uvm_flags(s->root, STACK_TOP - PAGE);
    mutex_unlock(&s->lock);
    bool told = top <= heap, own = false;
    for (size_t i = 0; i < n && !x->bad; i++) {
        uint64_t dev = 0, ino = 0;
        if (!own && v[i].start >= STACK_TOP) map_own(x, s, told ? 0 : heap, top, stack, more), own = told = true;
        if (!told && v[i].start >= heap) told = true, map_line(x, heap, top, 3, false, 0, 0, 0, "[heap]"), more ? map_more(x, s, heap, top, 3, false) : (void)0;
        char *name = v[i].at.n ? place_said(v[i].at, &dev, &ino) : nullptr;
        const AreaName *const p = v[i].name;
        if (p) dev = p->dev, ino = p->ino;
        map_line(x, v[i].start, v[i].end, v[i].prot, v[i].shared, v[i].off, dev, ino, name ? name : p ? p->path : "");
        if (more) map_more(x, s, v[i].start, v[i].end, v[i].prot, v[i].shared);
        kfree(name);
    }
    if (!own) map_own(x, s, told ? 0 : heap, top, stack, more);
    if (v) areas_seen(v, n);
    space_put(s);
}
static uint64_t count(int pid, uint64_t *there, uint64_t *away) /* the pages it has mapped, those that are there, and those in swap */
{
    Space *s = proc_part(pid, PART_SPACE);
    uint64_t all = 0;
    *there = *away = 0;
    if (!s) return 0;
    mutex_lock(&s->lock);
    for (uint64_t va = 0; (va = uvm_next(s->root, va, USER_END, true)) < USER_END;) {
        UvmRun r = uvm_run(s->root, va);
        all += (r.end - va) / PAGE, *there += r.there, *away += r.away, va = r.end;
    }
    mutex_unlock(&s->lock);
    space_put(s);
    return all;
}
static void pid_stat(Text *x, const ProcInfo *i)
{
    uint64_t there, away, all = count(i->pid, &there, &away);
    say(x, "%d (%s) %c %d %d %d %d %d 4194304 0 0 0 0 %lu %lu %lu %lu %d %d %d 0 %lu %lu %lu ", i->tid, i->name, i->state, i->ppid, i->pgid, i->sid, i->tty, i->fg,
        ticks(i->spent[0]), ticks(i->spent[1]), ticks(i->kids[0]), ticks(i->kids[1]), 20 + i->nice, i->nice, i->nthreads, ticks(i->born + (uint64_t)clock_ahead(7)), all * PAGE, there);
    say(x, "18446744073709551615 0 0 0 0 0 %lu %lu %lu %lu 0 0 0 17 %u 0 0 0 0 0 0 0 0 0 0 0 0 0\n", i->pending & 0x7fffffff, i->blocked & 0x7fffffff, i->ignored & 0x7fffffff,
        i->caught & 0x7fffffff, i->cpu);
}
static void pid_status(Text *x, const ProcInfo *i)
{
    uint64_t there, away, all = count(i->pid, &there, &away) * PAGE / KiB;
    there = there * PAGE / KiB;
    Space *s = proc_part(i->pid, PART_SPACE);
    const uint64_t locked = s ? space_locked(s) : 0;
    if (s) space_put(s);
    say(x, "Name:\t%s\nUmask:\t%04o\nState:\t%c (%s)\nTgid:\t%d\nNgid:\t0\nPid:\t%d\nPPid:\t%d\nTracerPid:\t%d\n", i->name, i->umask, i->state,
        i->state == 'R' ? "running" : i->state == 'S' ? "sleeping" : i->state == 'T' ? "stopped" : i->state == 't' ? "tracing stop" : "zombie", i->num, i->tid, i->ppid, i->tracer);
    Cred c = {0};
    if (!proc_cred(i->pid, &c)) cred_root(&c);
    say(x, "Uid:\t%u\t%u\t%u\t%u\nGid:\t%u\t%u\t%u\t%u\nFDSize:\t64\nGroups:\t", uid_said(c.uid), uid_said(c.euid), uid_said(c.suid), uid_said(c.fsuid), gid_said(c.gid), gid_said(c.egid), gid_said(c.sgid), gid_said(c.fsgid));
    for (uint32_t k = 0; c.groups && k < c.groups->n; k++) say(x, "%u ", gid_said(c.groups->id[k]));
    say(x, "\nNSpid:");
    for (int k = 0; k < i->nrs; k++) say(x, "\t%d", i->nr[k]);
    say(x, "\n");
    if (i->state != 'Z') say(x, "VmPeak:\t%8lu kB\nVmSize:\t%8lu kB\nVmLck:\t%8lu kB\nVmHWM:\t%8lu kB\nVmRSS:\t%8lu kB\nVmSwap:\t%8lu kB\n", all, all, locked / KiB, there, there, away * PAGE / KiB);
    say(x, "Threads:\t%d\nSigQ:\t0/0\nSigPnd:\t%016lx\nShdPnd:\t%016lx\nSigBlk:\t%016lx\nSigIgn:\t%016lx\nSigCgt:\t%016lx\n", i->nthreads, i->mine, i->pending, i->blocked, i->ignored, i->caught);
    say(x, "CapInh:\t%016lx\nCapPrm:\t%016lx\nCapEff:\t%016lx\nCapBnd:\t%016lx\nCapAmb:\t%016lx\n", c.inh, c.perm, c.eff, c.bound, c.amb);
    say(x, "NoNewPrivs:\t%d\nSeccomp:\t%d\nSeccomp_filters:\t%d\n", c.no_new, i->rules ? 2 : 0, i->rules);
    say(x, "Cpus_allowed:\t");
    for (int k = (ncpu - 1) / 32; k >= 0; k--) say(x, k ? "%08x," : "%08x\n", (uint32_t)(i->may[k / 2] >> k % 2 * 32));
    say(x, "Cpus_allowed_list:\t");
    bool any = false;
#define MAY(c) ((c) < ncpu && (i->may[(c) / 64] >> (c) % 64 & 1))
    for (int a = 0, b; a < ncpu; a = b + 1) {
        for (b = a; MAY(b + 1) && MAY(a); b++) {}
        if (!MAY(a)) continue;
        say(x, a == b ? "%s%d" : "%s%d-%d", any ? "," : "", a, b), any = true;
    }
#undef MAY
    say(x, "\n");
    cred_put(&c);
}
static void limits(Text *x, int pid)
{
    static const struct {
        const char *name, *unit;
    } l[16] = {{"cpu time", "seconds"}, {"file size", "bytes"}, {"data size", "bytes"}, {"stack size", "bytes"}, {"core file size", "bytes"}, {"resident set", "bytes"},
               {"processes", "processes"}, {"open files", "files"}, {"locked memory", "bytes"}, {"address space", "bytes"}, {"file locks", "locks"}, {"pending signals", "signals"},
               {"msgqueue size", "bytes"}, {"nice priority", ""}, {"realtime priority", ""}, {"realtime timeout", "us"}};
    uint64_t v[16][2];
    if (!proc_limits(pid, v)) return;
    say(x, "%-26s%-21s%-21s%-10s\n", "Limit", "Soft Limit", "Hard Limit", "Units");
    for (int i = 0; i < 16; i++) {
        say(x, "Max %-22s", l[i].name);
        for (int k = 0; k < 2; k++) v[i][k] == ~0ull ? say(x, "%-21s", "unlimited") : say(x, "%-21lu", v[i][k]);
        say(x, "%-10s\n", l[i].unit);
    }
}

char *proc_text(const Node *n, const PidNs *ns, size_t *len) /* the caller's to free; null: no memory, or the process is no more (*len 0) */
{
    Text x = {0};
    ProcInfo i;
    uint64_t there, all;
    static uint64_t boot_id[2];
    char name[65];
    *len = 1;
    if (n->pid && !proc_info(n->pid, n->made == PID_FDINFO ? 0 : (int)n->rdev, ns ? ns : &pids0, &i)) return *len = 0, nullptr;
    say(&x, "%s", "");
    switch (n->made) {
    case PROC_CPUINFO: cpuinfo(&x); break;
    case PROC_MEMINFO: meminfo(&x); break;
    case PROC_PARTITIONS: say(&x, "major minor  #blocks  name\n\n"), parts_each(part_line, &x); break;
    case PID_FDINFO: {
        uint64_t pos, ino;
        uint32_t flags;
        int mount, of;
        if (!file_info(n, &pos, &flags, &mount, &ino, &of)) return *len = 0, kfree(x.t), nullptr;
        say(&x, "pos:\t%lu\nflags:\t0%o\nmnt_id:\t%d\nino:\t%lu\n", pos, flags, mount, ino);
        char *more = fd_more(n->pid, (int)n->rdev);
        if (more) say(&x, "%s", more), kfree(more);
        if (of) of = pid_said(of), say(&x, "Pid:\t%d\nNSpid:\t%d\n", of ? of : -1, of);
        break;
    }
    case PROC_PNP: {
        char *t = kmalloc(4096);
        if (t) t[net_names(t, 4096)] = 0, say(&x, "%s", t);
        x.bad |= !t, kfree(t);
        break;
    }
    case PROC_STAT: stat(&x); break;
    case PROC_VMSTAT: {
        uint64_t total, left, in, out;
        swap_totals(&total, &left, &in, &out);
        say(&x, "nr_free_pages %lu\nnr_mapped 0\npgpgin 0\npgpgout 0\npswpin %lu\npswpout %lu\npgfault 0\npgmajfault 0\n", pmm_free_bytes() / PAGE, in, out);
        break;
    }
    case PROC_UPTIME: uptime(&x); break;
    case PROC_LOADAVG:
        for (int i = 0; i < 3; i++) {
            const uint32_t v = load_avg[i] * 100 / 2048;
            say(&x, "%u.%02u ", v / 100, v % 100);
        }
        say(&x, "%u/%d %d\n", threads_running(), (int)proc_pids(this_thread()->proc->pids, nullptr, 0), proc_last());
        break;
    case PROC_BOOT_ID:
        if (!boot_id[0]) boot_id[0] = rand64(), boot_id[1] = rand64();
        uuid(&x, boot_id[0], boot_id[1]);
        break;
    case PROC_UUID: uuid(&x, rand64(), rand64()); break;
    case PROC_HOSTNAME: uts_name(false, name), say(&x, "%s\n", name); break;
    case PROC_DOMAINNAME: uts_name(true, name), say(&x, "%s\n", name); break;
    case PROC_KEYS: keys_text(&x); break;
    case PROC_SWAPS: {
        char line[256];
        say(&x, "Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n");
        for (int k = 0; swap_says(k, line, sizeof line); k++) say(&x, "%s", line);
        break;
    }
    case PROC_KNOB:
        mutex_lock(&knob);
        if (n->link) say(&x, "%s", n->link);
        mutex_unlock(&knob);
        break;
    case NET_KNOB6: say(&x, "%d\n", net_knob6((int)(n->rdev >> 8), (int)(n->rdev & 0xff))); break;
    case PID_STAT: pid_stat(&x, &i); break;
    case PID_STATM: all = count(i.pid, &there, &(uint64_t){0}), say(&x, "%lu %lu 0 0 0 %lu 0\n", all, there, all); break;
    case PID_STATUS: pid_status(&x, &i); break;
    case PID_COMM: say(&x, "%s\n", i.name); break;
    case PID_CMDLINE: copied(&x, i.pid, false); break;
    case PID_ENVIRON: copied(&x, i.pid, true); break;
    case PID_AUXV: {
        Space *s = proc_part(i.pid, PART_SPACE);
        for (unsigned k = 0; s && k < sizeof s->aux; k++) say(&x, "%c", ((const char *)s->aux)[k]);
        if (s) space_put(s);
        break;
    }
    case PID_MAPS: maps(&x, i.pid, false); break;
    case PID_SMAPS: maps(&x, i.pid, true); break;
    case IPC_SHM: case IPC_SEM: case IPC_MSG: {
        char line[256];
        for (int k = -1; ipc_text(n->made - IPC_SHM, k, line, sizeof line); k++) say(&x, "%s", line);
        break;
    }
    case PID_LIMITS: limits(&x, i.pid); break;
    case PID_CGROUP: cgroup_path(&x, i.pid); break;
    case PID_MOUNTS: mounts(&x, i.pid, false); break;
    case PID_MOUNTINFO: mounts(&x, i.pid, true); break;
    case PID_OOM: say(&x, "%d\n", i.adj); break;
    case PID_LOGINUID: say(&x, "%u", i.loginuid); break;
    case PID_TIMES: {
        TimeNs *t = (TimeNs *)proc_ns(n->pid, 0, NS_LATER);
        if (t) time_text(&x, t), ns_put(&t->ns);
        break;
    }
    case PID_COREBITS: say(&x, "%08x\n", i.corebits); break;
    case PID_UIDS: case PID_GIDS: case PID_SETGROUPS: {
        Ns *u = proc_ns(n->pid, 0, NS_USER);
        if (u && n->made == PID_SETGROUPS) say(&x, "%s\n", ((UserNs *)u)->no_groups ? "deny" : "allow");
        else if (u) user_map_text(&x, (UserNs *)u, n->made == PID_GIDS);
        ns_put(u);
        break;
    }
    case NET_TCP: case NET_UDP: case NET_UNIX: case NET_DEV: case NET_ROUTE: case NET_ARP: case NET_SOCKSTAT: case NET_TCP6: case NET_UDP6: case NET_ADDR6: case NET_ROUTE6: case NET_IGMP: case NET_IGMP6: net_text(&x, n->made); break;
    case SYS_TEXT: case SYS_UEVENT: case SYS_NET: case SYS_SEQNUM: case SYS_VT: sys_text(&x, n); break;
    default: cgroup_text(&x, n);
    }
    if (x.bad) return kfree(x.t), nullptr;
    *len = x.n;
    return x.t;
}
long proc_write(const Node *n, const char *t, uint64_t opened) /* what may be told to a file here */
{
    int v = 0, sign = 1;
    if (n->made >= CG_DIR && n->made <= CG_KILL) return cgroup_write(n, t);
    if (n->made >= SYS_TEXT && n->made <= SYS_PCI) return sys_write(n, t);
    if (n->made == PID_COMM && n->pid) return proc_rename(n->pid, (int)n->rdev, t);
    if (n->made == PROC_KNOB) {
        mutex_lock(&knob);
        if (n->link) memset(n->link, 0, KNOB), memcpy(n->link, t, MIN(strlen(t), KNOB - 1));
        mutex_unlock(&knob);
        return 0;
    }
    if (n->made == NET_KNOB6) {
        while (*t == ' ') t++;
        if (*t == '-') sign = -1, t++;
        if (*t < '0' || *t > '9') return -EINVAL;
        while (*t >= '0' && *t <= '9' && v < 100000000) v = v * 10 + *t++ - '0';
        return net_knob6_set((int)(n->rdev >> 8), (int)(n->rdev & 0xff), sign * v);
    }
    if (n->made == PROC_HOSTNAME || n->made == PROC_DOMAINNAME) {
        size_t len = 0;
        while (t[len] && t[len] != '\n') len++;
        return uts_set(n->made == PROC_DOMAINNAME, t, len);
    }
    if (n->made == PID_UIDS || n->made == PID_GIDS || n->made == PID_SETGROUPS) {
        UserNs *u = (UserNs *)proc_ns(n->pid, 0, NS_USER);
        long r = !u ? -ESRCH : n->made == PID_SETGROUPS ? user_groups(u, t, opened) : user_map(u, n->made == PID_GIDS, t, opened);
        return ns_put((Ns *)u), r;
    }
    if (n->made == PID_TIMES) {
        TimeNs *s = (TimeNs *)proc_ns(n->pid, 0, NS_LATER);
        const long r = s ? time_set(s, t) : -ESRCH;
        return s ? ns_put(&s->ns) : (void)0, r;
    }
    if (n->made == PID_COREBITS) { /* in any base, as a C program would have it */
        const uint32_t base = *t != '0' ? 10 : (t[1] | 32) == 'x' ? 16 : 8;
        uint32_t v = 0;
        if (*t < '0' || *t > '9') return -EINVAL;
        for (t += base == 16 ? 2 : 0;; t++) {
            const uint32_t d = *t >= '0' && *t <= '9' ? (uint32_t)(*t - '0') : (*t | 32) >= 'a' && (*t | 32) <= 'f' ? (uint32_t)(*t | 32) - 'a' + 10 : 99;
            if (d >= base) break;
            v = v * base + d;
        }
        return n->pid != this_thread()->proc->pid ? -EPERM : (this_thread()->proc->corebits = v & 0x1ff, 0);
    }
    if (n->made == PID_LOGINUID) { /* who it was that logged in: only kept */
        uint64_t id = 0;
        if (*t < '0' || *t > '9') return -EINVAL;
        while (*t >= '0' && *t <= '9' && id <= ~0u) id = id * 10 + (uint64_t)(*t++ - '0');
        return id > ~0u ? -EINVAL : n->pid != this_thread()->proc->pid ? -EPERM : (this_thread()->proc->loginuid = (uint32_t)id, 0);
    }
    if (n->made != PID_OOM) return -EINVAL;
    if (*t == '-') sign = -1, t++;
    if (*t < '0' || *t > '9') return -EINVAL;
    while (*t >= '0' && *t <= '9' && v < 10000) v = v * 10 + *t++ - '0';
    if (sign < 0 && !can(CAP_SYS_RESOURCE)) return -EACCES;
    return v > 1000 ? -EINVAL : proc_adj(n->pid, sign * v);
}

/* ---- the tree (all with `tree` held) ---- */

static Node *put(Node *dir, const char *name, uint32_t mode, int made, int pid, uint64_t rdev)
{
    Node *n = node_new(mode, nullptr);
    Ent *e = n ? ent_new(name, strlen(name)) : nullptr;
    if (e) n->made = (uint8_t)made, n->pid = pid, n->rdev = rdev, n->uid = n->gid = 0, ent_attach(dir, e, n);
    if (n) node_put(n); /* the name's reference keeps it */
    return e ? n : nullptr;
}
static Node *find_in(Node *dir, const char *name)
{
    Ent *e = ent_find(dir, name, strlen(name));
    return e ? e->node : nullptr;
}
static void drop(Node *dir, Ent *e) /* and all that is under it */
{
    if (TYPE(e->node) == S_IFDIR)
        while (e->node->ents) drop(e->node, e->node->ents);
    ent_remove(dir, e);
}
static int number(const char *s, size_t len)
{
    int v = 0;
    if (!len || len > 9 || (*s == '0' && len > 1)) return -1;
    for (; len; s++, len--) {
        if (*s < '0' || *s > '9') return -1;
        v = v * 10 + *s - '0';
    }
    return v;
}
static void sorted(int *v, size_t n)
{
    for (size_t gap = n / 2; gap; gap /= 2)
        for (size_t i = gap; i < n; i++)
            for (size_t j = i; j >= gap && v[j - gap] > v[j]; j -= gap) {
                int t = v[j];
                v[j] = v[j - gap], v[j - gap] = t;
            }
}
static void of_process(Node *dir, int pid, int tid) /* a process's directory, or, tid not 0, a thread's */
{
    static const struct {
        const char *name;
        uint32_t mode;
        uint8_t made, thread;
    } files[] = {{"stat", S_IFREG | 0444, PID_STAT, 1}, {"statm", S_IFREG | 0444, PID_STATM, 1}, {"status", S_IFREG | 0444, PID_STATUS, 1}, {"comm", S_IFREG | 0644, PID_COMM, 1},
                 {"cmdline", S_IFREG | 0444, PID_CMDLINE, 1}, {"environ", S_IFREG | 0400, PID_ENVIRON, 1}, {"maps", S_IFREG | 0444, PID_MAPS, 1}, {"smaps", S_IFREG | 0444, PID_SMAPS, 1}, {"limits", S_IFREG | 0444, PID_LIMITS, 1},
                 {"cgroup", S_IFREG | 0444, PID_CGROUP, 1}, {"mounts", S_IFREG | 0444, PID_MOUNTS, 1}, {"mountinfo", S_IFREG | 0444, PID_MOUNTINFO, 1}, {"oom_score_adj", S_IFREG | 0644, PID_OOM, 1},
                 {"loginuid", S_IFREG | 0644, PID_LOGINUID, 1}, {"coredump_filter", S_IFREG | 0644, PID_COREBITS, 0}, {"timens_offsets", S_IFREG | 0644, PID_TIMES, 0}, {"uid_map", S_IFREG | 0644, PID_UIDS, 1}, {"gid_map", S_IFREG | 0644, PID_GIDS, 1}, {"setgroups", S_IFREG | 0644, PID_SETGROUPS, 1}, {"pagemap", S_IFREG | 0400, PID_PAGEMAP, 0}, {"mem", S_IFREG | 0600, PID_MEM, 1}, {"auxv", S_IFREG | 0400, PID_AUXV, 1}, {"exe", S_IFLNK | 0777, PID_EXE, 1}, {"cwd", S_IFLNK | 0777, PID_CWD, 1},
                 {"root", S_IFLNK | 0777, PID_ROOT, 1}, {"fd", S_IFDIR | 0500, PID_FDS, 1}, {"fdinfo", S_IFDIR | 0555, PID_FDINFOS, 1}, {"ns", S_IFDIR | 0511, PID_NSS, 1}, {"task", S_IFDIR | 0555, PID_TASKS, 0}};
    if (dir->ents || !dir->nlink) return; /* (somebody is in it still, and it has gone) */
    for (unsigned i = 0; i < countof(files); i++)
        if (!tid || files[i].thread) put(dir, files[i].name, files[i].mode, files[i].made, pid, files[i].made == PID_FDS || files[i].made == PID_FDINFOS ? 0 : (uint64_t)tid);
    const char *to = tid ? "../../../net" : "../net"; /* (there is one network) */
    Node *net = put(dir, "net", S_IFLNK | 0777, 0, pid, (uint64_t)tid);
    if (net && !net->link && (net->link = kmalloc(strlen(to) + 1))) memcpy(net->link, to, strlen(to) + 1), net->size = strlen(to);
    if ((dir = find_in(dir, "ns")))
        for (int k = 0; k <= NS_LATER; k++) put(dir, k == NS_KIDS ? "pid_for_children" : k == NS_LATER ? "time_for_children" : ns_kind(k), S_IFLNK | 0777, PID_NS, pid, (uint64_t)tid << 8 | (uint64_t)k);
}
/* The numbers that are to be in dir now, and nothing else: those that are not there come, the others go. */
static const PidNs *numbered(const Node *dir) /* the namespace that this /proc has the numbers of */
{
    while (dir && dir->made != PROC_TOP) dir = dir->parent;
    return dir && dir->ns ? (const PidNs *)dir->ns : &pids0;
}
static void numbers(Node *dir, const int *v, size_t n, uint32_t mode, int made)
{
    char name[12];
    for (Ent *e = dir->ents, *next; e; e = next) {
        next = e->next;
        int k = number(e->name, e->len);
        size_t lo = 0, hi = n;
        while (lo < hi) v[(lo + hi) / 2] < k ? (lo = (lo + hi) / 2 + 1) : (hi = (lo + hi) / 2);
        if (k >= 0 && (lo == n || v[lo] != k)) drop(dir, e);
    }
    for (size_t i = 0; i < n; i++) {
        size_t l = (size_t)ksnprintf(name, sizeof name, "%d", v[i]);
        if (ent_find(dir, name, l)) continue;
        int pid = made == PROC_PID ? proc_called(numbered(dir), v[i]) : dir->pid, at = made == PID_TASK ? pid_find(numbered(dir), v[i]) : v[i];
        if (pid > 0 && at >= 0) put(dir, name, mode, made, pid, made == PROC_PID ? 0 : (uint64_t)at);
    }
}
void proc_fresh(Node *dir, const char *name, size_t len)
{
    int k = name ? number(name, len) : 0, one[1];
    if (dir->made == PROC_PID || dir->made == PID_TASK) {
        of_process(dir, dir->pid, (int)dir->rdev);
        return;
    }
    if (k < 0 || !dir->nlink || (dir->made != PROC_TOP && dir->made != PID_FDS && dir->made != PID_FDINFOS && dir->made != PID_TASKS)) return;
    if (dir->made == PROC_TOP && name) { /* one of them: is it there, and the process as well? */
        Ent *e = ent_find(dir, name, len);
        bool lives = proc_called(numbered(dir), k);
        if (e && !lives) drop(dir, e);
        if (!lives || e) return;
    }
    size_t cap = 0, n;
    int *v = nullptr;
    for (;;) { /* (more may come between the asking and the answer) */
        n = dir->made == PROC_TOP ? proc_pids(numbered(dir), v, cap) : dir->made == PID_TASKS ? proc_tids(dir->pid, numbered(dir), v, cap) : files_list(dir->pid, v, cap);
        if (n <= cap) break;
        kfree(v);
        if (!(v = kmalloc((cap = n + 16) * sizeof *v))) return;
    }
    sorted(v, n);
    numbers(dir, v ? v : one, n, dir->made == PID_FDS ? S_IFLNK | 0700 : dir->made == PID_FDINFOS ? S_IFREG | 0444 : S_IFDIR | 0555,
            dir->made == PROC_TOP ? PROC_PID : dir->made == PID_FDS ? PID_FD : dir->made == PID_FDINFOS ? PID_FDINFO : PID_TASK);
    kfree(v);
}
static Node *make_path(Node *(*make)(Node *dir, const char *name, uint32_t mode), Node *dir, const char *path) /* directories in one another */
{
    char name[32];
    for (size_t n; *path; path += n + (path[n] == '/')) {
        for (n = 0; path[n] && path[n] != '/' && n < sizeof name - 1; n++) name[n] = path[n];
        name[n] = 0, dir = make(dir, name, S_IFDIR | 0555);
    }
    return dir;
}
Node *proc_conf6;
Node *proc_files_init(Node *(*make)(Node *dir, const char *name, uint32_t mode), Node *proc)
{
    static const struct {
        const char *name;
        uint8_t made;
    } files[] = {{"cpuinfo", PROC_CPUINFO}, {"meminfo", PROC_MEMINFO}, {"partitions", PROC_PARTITIONS}, {"stat", PROC_STAT}, {"vmstat", PROC_VMSTAT}, {"uptime", PROC_UPTIME}, {"loadavg", PROC_LOADAVG}};
    static const struct {
        const char *dir, *name, *text;
    } fixed[] = {{nullptr, "cgroups", "#subsys_name\thierarchy\tnum_cgroups\tenabled\ncpu\t0\t1\t1\nmemory\t0\t1\t1\npids\t0\t1\t1\n"}, {nullptr, "version", "Linux version 6.6.0-micros (micros) #1 SMP\n"}, {nullptr, "filesystems", "nodev\tproc\nnodev\ttmpfs\nnodev\tdevtmpfs\nnodev\tdevpts\nnodev\tsysfs\nnodev\tcgroup2\nnodev\tmqueue\nnodev\tfuse\n\tfuseblk\n\tmfs\n\text4\n\tvfat\n\texfat\n\tsquashfs\n"}, {nullptr, "devices", "Character devices:\n  1 mem\n  4 tty\n  5 /dev/tty\n 10 misc\n136 pts\n\nBlock devices:\n  7 loop\n253 device-mapper\n259 blkext\n"}, {nullptr, "misc", "200 tun\n229 fuse\n236 device-mapper\n237 loop-control\n"},
                 {"kernel", "ostype", "Linux\n"}, {"kernel", "osrelease", "6.6.0-micros\n"}, {"kernel", "version", "micros\n"}, {"kernel", "ngroups_max", "65536\n"},
                 {"kernel", "cap_last_cap", "40\n"}, {"kernel", "overflowuid", "65534\n"}, {"kernel", "overflowgid", "65534\n"}, {"kernel", "threads-max", "65536\n"}, {"kernel", "shmmax", "18446744073692774399\n"}, {"kernel", "shmall", "18446744073692774399\n"}, {"kernel", "shmmni", "4096\n"}, {"kernel", "sem", "32000\t131072000\t500\t4096\n"}, {"kernel", "msgmax", "8192\n"}, {"kernel", "msgmnb", "16384\n"}, {"kernel", "msgmni", "4096\n"},
                 {"fs/mqueue", "msg_max", "10\n"}, {"fs/mqueue", "msgsize_max", "8192\n"}, {"fs/mqueue", "msg_default", "10\n"}, {"fs/mqueue", "msgsize_default", "8192\n"}, {"fs/mqueue", "queues_max", "256\n"}, {"vm", "overcommit_memory", "0\n"},
                 {"fs", "file-max", "9223372036854775807\n"}, {"fs", "nr_open", "65536\n"}, {"kernel", "tainted", "0\n"}, {"fs/inotify", "max_queued_events", "16384\n"}, {"net/unix", "max_dgram_qlen", "512\n"}, {"net/core", "somaxconn", "4096\n"}};
    /* These may be written, and then say what was written: it changes nothing. What they would ask for is so here already (links and files of others
       are not followed or opened by accident any more than there), or is about what is not here (a way to trace, keys for the console). */
    static const struct {
        const char *dir, *name, *text;
    } knobs[] = {{"kernel", "printk", "4\t4\t1\t7\n"}, {"kernel", "printk_devkmsg", "on\n"}, {"kernel", "sysrq", "0\n"}, {"kernel", "kptr_restrict", "1\n"}, {"kernel", "dmesg_restrict", "0\n"},
                 {"fs", "pipe-max-size", "1048576\n"}, {"kernel", "core_pattern", "core\n"}, {"kernel", "core_pipe_limit", "0\n"}, {"kernel", "core_uses_pid", "0\n"}, {"fs", "lease-break-time", "45\n"}, {"fs", "leases-enable", "1\n"}, {"fs", "aio-max-nr", "65536\n"}, {"fs", "aio-nr", "0\n"}, {"kernel/keys", "maxkeys", "200\n"}, {"kernel/keys", "maxbytes", "20000\n"}, {"kernel/keys", "root_maxkeys", "1000000\n"}, {"kernel/keys", "root_maxbytes", "25000000\n"}, {"kernel/keys", "gc_delay", "300\n"}, {"kernel/keys", "persistent_keyring_expiry", "259200\n"}, {"kernel", "panic", "0\n"}, {"kernel", "pid_max", "4194304\n"},
                 {"kernel/yama", "ptrace_scope", "1\n"}, {"user", "max_user_namespaces", "63000\n"}, {"vm", "max_map_count", "65530\n"}, {"vm", "mmap_min_addr", "65536\n"}, {"vm", "swappiness", "60\n"},
                 {"fs/inotify", "max_user_instances", "8192\n"}, {"fs/inotify", "max_user_watches", "1048576\n"}, {"fs", "pipe-user-pages-soft", "16384\n"}, {"fs", "pipe-user-pages-hard", "0\n"},
                 {"fs", "protected_fifos", "1\n"}, {"fs", "protected_hardlinks", "1\n"}, {"fs", "protected_regular", "2\n"}, {"fs", "protected_symlinks", "1\n"}, {"fs", "suid_dumpable", "0\n"}};
    static const struct {
        const char *name, *to;
    } links[] = {{"mounts", "self/mounts"}};
    Node *sys = make(proc, "sys", S_IFDIR | 0555), *k = make(sys, "kernel", S_IFDIR | 0555), *rnd = make(k, "random", S_IFDIR | 0555), *n;
    proc->made = PROC_TOP;
    for (unsigned i = 0; i < countof(files); i++) make(proc, files[i].name, S_IFREG | 0444)->made = files[i].made;
    for (unsigned i = 0; i < countof(fixed); i++) {
        n = make(fixed[i].dir ? make_path(make, sys, fixed[i].dir) : proc, fixed[i].name, S_IFREG | 0444);
        n->ro = (const uint8_t *)fixed[i].text, n->size = strlen(fixed[i].text);
    }
    for (unsigned i = 0; i < countof(knobs); i++) {
        n = make(make_path(make, sys, knobs[i].dir), knobs[i].name, S_IFREG | 0644), n->made = PROC_KNOB;
        if ((n->link = kzalloc(KNOB))) memcpy(n->link, knobs[i].text, strlen(knobs[i].text));
        for (unsigned c = 0; c < countof(known); c++)
            if (!knobs_at[c] && !strcmp(knobs[i].name, known[c])) knobs_at[c] = n; /* (the first /proc, which stays; others come and go) */
    }
    n = make(proc, "cmdline", S_IFREG | 0444), n->ro = (const uint8_t *)cmdline_text(), n->size = strlen((const char *)n->ro);
    for (unsigned i = 0; i < countof(links); i++) {
        n = make(proc, links[i].name, S_IFLNK | 0777), n->size = strlen(links[i].to);
        if ((n->link = kzalloc(n->size + 1))) memcpy(n->link, links[i].to, n->size);
    }
    make(k, "hostname", S_IFREG | 0644)->made = PROC_HOSTNAME, make(k, "domainname", S_IFREG | 0644)->made = PROC_DOMAINNAME;
    make(proc, "swaps", S_IFREG | 0444)->made = PROC_SWAPS, make(proc, "keys", S_IFREG | 0444)->made = PROC_KEYS, make(proc, "kmsg", S_IFREG | 0400)->made = PROC_KMSG;
    make(rnd, "boot_id", S_IFREG | 0444)->made = PROC_BOOT_ID, make(rnd, "uuid", S_IFREG | 0444)->made = PROC_UUID;
    Node *ipc = make(proc, "sysvipc", S_IFDIR | 0555);
    make(ipc, "shm", S_IFREG | 0444)->made = IPC_SHM, make(ipc, "sem", S_IFREG | 0444)->made = IPC_SEM, make(ipc, "msg", S_IFREG | 0444)->made = IPC_MSG;
    make(proc, "self", S_IFLNK | 0777)->made = PROC_SELF, make(proc, "thread-self", S_IFLNK | 0777)->made = PROC_THREAD_SELF;
    static const char *const nets[] = {"tcp", "udp", "unix", "dev", "route", "arp", "sockstat", "tcp6", "udp6", "if_inet6", "ipv6_route", "igmp", "igmp6"};
    Node *net = make(proc, "net", S_IFDIR | 0555);
    make(net, "pnp", S_IFREG | 0444)->made = PROC_PNP;
    for (unsigned i = 0; i < countof(nets); i++) make(net, nets[i], S_IFREG | 0444)->made = (uint8_t)(NET_TCP + i);
    static const char *const six[K6_COUNT] = {[K6_DISABLE] = "disable_ipv6", [K6_ACCEPT_RA] = "accept_ra", [K6_AUTOCONF] = "autoconf", [K6_GEN] = "addr_gen_mode", [K6_DAD] = "dad_transmits", [K6_ACCEPT_DAD] = "accept_dad",
        [K6_MTU] = "mtu", [K6_FORWARD] = "forwarding", [K6_DEFRTR] = "accept_ra_defrtr", [K6_PINFO] = "accept_ra_pinfo", [K6_RA_MTU] = "accept_ra_mtu", /* the rest is only kept: */
        [K6_INERT] = "use_tempaddr", "proxy_ndp", "accept_redirects", "accept_source_route", "hop_limit", "router_solicitations", "keep_addr_on_down", "accept_ra_rt_info_max_plen", "ndisc_notify", "optimistic_dad", "use_optimistic", "accept_ra_min_hop_limit"};
    Node *v6 = make_path(make, sys, "net/ipv6");
    Node *conf = make(v6, "conf", S_IFDIR | 0555);
    n = make(v6, "bindv6only", S_IFREG | 0644), n->made = NET_KNOB6, n->rdev = K6_ALL << 8 | K6_ONLY;
    for (int c = 0; c <= K6_DEFAULT; c++) {
        NetIf i;
        if (c != K6_ALL && c != K6_DEFAULT && !net_if(c, &i)) continue;
        Node *d = make(conf, c == K6_ALL ? "all" : c == K6_DEFAULT ? "default" : i.name, S_IFDIR | 0555);
        for (int k = 0; k < K6_COUNT; k++)
            if (six[k]) n = make(d, six[k], S_IFREG | 0644), n->made = NET_KNOB6, n->rdev = (uint64_t)c << 8 | (uint64_t)k;
    }
    return conf;
}
