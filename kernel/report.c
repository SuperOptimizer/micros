/* What the machine is, said once at the end of boot in a few lines that fit a screen: on a machine nobody has run
   micros on, a photograph of them says which drivers are missing. And the pager, which shows the whole boot log on the
   screen a page at a time, for a machine whose screen is all there is to read it from. */
#include "k.h"

/* SMBIOS: the names the maker gave the machine. A structure is a formatted part, then its strings, then an empty one. */
static const uint8_t *sm_next(const uint8_t *s, const uint8_t *end)
{
    const uint8_t *p = s + s[1];
    while (p + 1 < end && (p[0] || p[1])) p++;
    return p + 2;
}
static void sm_str(const uint8_t *s, const uint8_t *end, unsigned at, char *out, size_t cap)
{
    const uint8_t *p = s + s[1];
    out[0] = 0;
    if (at >= s[1] || !s[at]) return;
    for (unsigned i = 1; i < s[at] && p < end; i++) /* strings are numbered from 1 */
        while (p < end && *p++) {}
    size_t n = 0;
    for (; p < end && *p && n + 1 < cap; p++) out[n++] = *p >= 32 && *p < 127 ? (char)*p : '?';
    while (n && out[n - 1] == ' ') n--;
    out[n] = 0;
    if (!strcmp(out, "Default string") || !strcmp(out, "To Be Filled By O.E.M.") || !strcmp(out, "System Product Name")) out[0] = 0;
}
static void machine(void)
{
    if (!boot->smbios) return;
    const uint8_t *e = phys_ptr(boot->smbios, 24);
    if (memcmp(e, "_SM3_", 5)) return;
    uint32_t size;
    uint64_t addr;
    memcpy(&size, e + 12, 4), memcpy(&addr, e + 16, 8);
    if (!addr || !size || size > 16 * MiB) return;
    const uint8_t *s = phys_ptr(addr, size), *end = s + size;
    char maker[48] = "", product[64] = "", fw[3][48] = {"", "", ""};
    for (; s + 4 <= end && s[1] >= 4 && s + s[1] <= end && s[0] != 127; s = sm_next(s, end)) {
        if (s[0] == 0) sm_str(s, end, 4, fw[0], sizeof fw[0]), sm_str(s, end, 5, fw[1], sizeof fw[1]), sm_str(s, end, 8, fw[2], sizeof fw[2]);
        if ((s[0] == 1 && !product[0]) || s[0] == 2) { /* the board's name is the truer one where both are given */
            char m[48], p[64];
            sm_str(s, end, 4, m, sizeof m), sm_str(s, end, 5, p, sizeof p);
            if (p[0]) strlcpy(maker, m, sizeof maker), strlcpy(product, p, sizeof product);
        }
    }
    kprintf("machine: %s %s; firmware %s %s %s\n", maker, product[0] ? product : "(unnamed)", fw[0], fw[1], fw[2]);
}

static void processor(void)
{
    uint32_t r[4], max;
    char brand[49] = "", *b = brand;
    cpuid(0x80000000, 0, r);
    max = r[0];
    if (max >= 0x80000004)
        for (uint32_t i = 0; i < 3; i++) cpuid(0x80000002 + i, 0, r), memcpy(brand + 16 * i, r, 16);
    while (*b == ' ') b++;
    int up = 0;
    for (int i = 0; i < ncpu; i++) up += atomic_load(&cpus[i]->online) || cpus[i] == this_cpu();
    kprintf("processor: %s; %d of %d running;", *b ? b : "(unnamed)", up, acpi_ncpu);
    uint32_t l1[4], l7[4], x1[4] = {0};
    cpuid(1, 0, l1), cpuid(7, 0, l7);
    if (max >= 0x80000001) cpuid(0x80000001, 0, x1);
    const struct {
        bool has;
        const char *name;
    } f[] = {{l7[1] >> 16 & 1, "avx512"},  {l1[2] >> 21 & 1, "x2apic"}, {l1[2] >> 24 & 1, "tsc-deadline"},
             {cpu_features & CPU_INVTSC, "invariant-tsc"}, {x1[3] >> 26 & 1, "1g-pages"}, {l7[2] >> 16 & 1, "la57"},
             {l1[2] >> 5 & 1, "vmx"},      {x1[2] >> 2 & 1, "svm"},     {cpu_features & CPU_HYPERVISOR, "(under a hypervisor)"}};
    for (unsigned i = 0; i < countof(f); i++)
        if (f[i].has) kprintf(" %s", f[i].name);
    kprintf("\n");
}

/* PCI devices by what they are. The kinds a kernel needs a driver for are listed one by one, with the numbers a driver
   is chosen by; the rest are counted. */
static const struct {
    uint8_t class, sub;
    const char *name;
    bool list;
} kinds[] = {
    {1, 8, "NVMe", true},   {1, 6, "SATA", true},      {1, 4, "RAID", true},   {1, 7, "SAS", true},        {1, 0xff, "storage", true},
    {2, 0, "Ethernet", true}, {2, 0xff, "network", true}, {3, 0xff, "display", true}, {0xc, 3, "USB", true},  {0xc, 0xff, "serial bus", false},
    {4, 0xff, "audio", false}, {6, 4, "PCI bridge", false}, {6, 0xff, "bridge", false}, {8, 6, "IOMMU", false}, {0xff, 0xff, "other", false},
};
static unsigned kind(PciDev *d)
{
    unsigned k = 0;
    while (!((kinds[k].class == d->class || kinds[k].class == 0xff) && (kinds[k].sub == d->subclass || kinds[k].sub == 0xff))) k++;
    return k;
}
static void devices(void)
{
    unsigned count[countof(kinds)] = {0};
    for (PciDev *d = pci_devs; d; d = d->next) count[kind(d)]++;
    for (unsigned k = 0; k < countof(kinds); k++) {
        if (!count[k] || !kinds[k].list) continue;
        kprintf("%s:", kinds[k].name);
        for (PciDev *d = pci_devs; d; d = d->next) {
            if (kind(d) != k) continue;
            kprintf(" %02x:%02x.%u %04x:%04x", d->bus, d->dev, d->fn, d->vendor, d->device);
            if (d->class != 0xc) continue;
            kprintf(d->progif == 0x30 ? " xHCI" : d->progif == 0x40 ? " USB4" : d->progif == 0x20 ? " EHCI" : " (%02x)", d->progif);
        }
        kprintf("\n");
    }
    kprintf("and");
    for (unsigned k = 0; k < countof(kinds); k++)
        if (count[k] && !kinds[k].list) kprintf(" %u %s,", count[k], kinds[k].name);
    kprintf(" which need nothing from us yet\n");
}

void report(void)
{
    kprintf("---- this machine ----\n");
    machine();
    processor();
    kprintf("memory: %lu MiB usable, %lu MiB free now; screen %ux%u; serial port %s\n", pmm_total_bytes() / MiB, pmm_free_bytes() / MiB,
            boot->fb_format ? boot->fb_width : 0, boot->fb_format ? boot->fb_height : 0, uart_present() ? "yes" : "no");
    devices();
    int ndisk = 0;
    for (Blk *b = blks; b; b = b->next) ndisk++;
    kprintf("driven so far: %d NVMe disk%s, %d network card%s; of USB, keyboards; not yet: wireless, displays beyond firmware's picture, SATA\n", ndisk,
            ndisk == 1 ? "" : "s", net_ncards, net_ncards == 1 ? "" : "s");
}

/* ---- the pager ---- */

/* The text of one page: from `at`, as many characters as fill `lines` lines of `cols`. Returns where the next begins. */
static size_t page_end(const char *log, size_t n, size_t at, uint32_t cols, uint32_t lines)
{
    uint32_t col = 0, line = 0;
    for (; at < n && line < lines; at++) {
        if (log[at] == '\n' || ++col == cols) col = 0, line++;
    }
    return at;
}
static _Atomic bool stop;
void pager_stop(void) { stop = true; }
static bool shown(uint64_t ns) /* for so long, unless somebody types */
{
    for (uint64_t end = now_ns() + ns; !stop && now_ns() < end;) thread_sleep(50000000);
    return !stop;
}
static void pager(void *arg)
{
    uint64_t ns = (uint64_t)arg * 1000000000;
    uint32_t cols = fbcon_cols(), rows = fbcon_rows();
    size_t cap = 512 * KiB;
    char *log = kmalloc(cap), foot[128];
    if (!log || rows < 8 || cols < 20) return;
    uint32_t lines = rows - 1 - (64 + cols - 1) / cols; /* under them, the line that says which page this is, however it folds */
    for (;;) {
        shown(ns); /* what is on the screen now first: the end of the boot, or the last page */
        size_t n = klog_read(0, log, cap);
        unsigned pages = 0, p = 0;
        for (size_t at = 0; at < n; at = page_end(log, n, at, cols, lines)) pages++;
        for (size_t at = 0, to; at < n; at = to) {
            to = page_end(log, n, at, cols, lines);
            int fl = ksnprintf(foot, sizeof foot, "%s-- the boot log, page %u of %u; the next in %lu seconds --",
                               to > at && log[to - 1] == '\n' ? "" : "\n", ++p, pages, (uint64_t)arg);
            if (stop) { /* the last page, and from there on it is a terminal */
                if (to < n) continue;
                fbcon_page(log + at, to - at, "", 0);
                return fbcon_hold(false);
            }
            fbcon_page(log + at, to - at, foot, (size_t)fl);
            if (to < n) shown(ns);
        }
    }
}

void pager_start(void)
{
    const char *s = cmdline_get("pager");
    if (!s || !fbcon_rows()) return;
    uint64_t secs = 0;
    for (; *s >= '0' && *s <= '9'; s++) secs = secs * 10 + (uint64_t)(*s - '0');
    if (!secs) secs = 20;
    kprintf("pager: the whole boot log on the screen, a page every %lu seconds, from now on\n", secs);
    thread_spawn(pager, (void *)secs, "pager", -1);
}
