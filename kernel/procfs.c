/* What programs look up in /proc: this machine's processors and memory as text, written anew at each read. The tree
   (fs.c) has a file for each, and /proc/self/exe, a link to the program that asks. The rest of Linux's /proc is not here. */
#include "fs.h"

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
typedef struct {
    char *t; /* null: only how much it is */
    size_t cap, n;
} Text;
static void part_line(Blk *b, uint64_t rdev, void *arg)
{
    Text *x = arg;
    if (!x->t) x->cap += 64;
    else if (x->cap - x->n >= 64)
        x->n += (size_t)ksnprintf(x->t + x->n, 64, "%4d %8lu %10lu %s\n", BLK_MAJOR, (rdev & 0xff) | (rdev >> 12 & ~0xfful), b->nblocks * b->block_size / KiB, b->name);
}
static char *parts_text(size_t *len)
{
    Text x = {.cap = 512}; /* (and some more, should there be more by then) */
    parts_each(part_line, &x);
    if (!(x.t = kmalloc(x.cap))) return nullptr;
    x.n = (size_t)ksnprintf(x.t, x.cap, "major minor  #blocks  name\n\n");
    parts_each(part_line, &x);
    *len = x.n;
    return x.t;
}
char *proc_text(int which, size_t *len) /* the caller's to free; null: no memory */
{
    enum { CPU = 4096 }; /* room for one processor: all the names above are under 2 KiB */
    size_t cap = which == PROC_CPUINFO ? (size_t)(ncpu + 1) * CPU : CPU, n = 0;
    if (which == PROC_MOUNTS) rw_lock(&vols_lock, false);
    for (Vol *v = which == PROC_MOUNTS ? vols : nullptr; v; v = v->next) cap += 4 * PATH_MAX + 128;
    if (which == PROC_PARTITIONS) return parts_text(len);
    char *t = kmalloc(cap);
    if (which == PROC_MOUNTS && t) n = fs_mounts(t, cap);
    if (which == PROC_MOUNTS) rw_unlock(&vols_lock);
    if (!t) return nullptr;
    if (which == PROC_CPUINFO) {
        char *one = t + (size_t)ncpu * CPU; /* the last of it */
        size_t l = cpu_text(one, CPU);
        for (int i = 0; i < ncpu; i++)
            if (cpus[i] && atomic_load(&cpus[i]->online)) n += (size_t)ksnprintf(t + n, 32, "processor\t: %d\n", i), memmove(t + n, one, l), n += l;
    } else if (which == PROC_PNP) {
        n = net_names(t, cap);
    } else if (which == PROC_MOUNTS) {
    } else {
        uint64_t total = pmm_total_bytes() / KiB, left = pmm_free_bytes() / KiB; /* the cache keeps what it has: it is not available */
        n = (size_t)ksnprintf(t, cap, "MemTotal:       %8lu kB\nMemFree:        %8lu kB\nMemAvailable:   %8lu kB\nBuffers:        %8u kB\nCached:         %8lu kB\n"
                                      "SwapTotal:      %8u kB\nSwapFree:       %8u kB\n", total, left, left, 0, cache_bytes() / KiB, 0, 0);
    }
    *len = n;
    return t;
}
