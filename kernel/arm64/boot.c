/* From what a boot loader for Linux leaves (the image somewhere in memory, a device tree) to what kmain wants (include/bootinfo.h): the
   memory map, and tables with all of memory, the kernel and the screen where they belong. Runs at the kernel's own addresses already, on entry.S's
   first tables. Memory that the tree says is not to be mapped is not: the processor may read ahead anywhere it has a mapping, and some of it is
   guarded by firmware, which takes that for an attack. */
#include "../k.h"
#include "fdt.h"

extern uint64_t boot_tables[5][512];
extern char __kernel_start[], __rodata_start[], __data_start[], __kernel_end[];
void tables_set(uint64_t root);

Machine board;
bool pte_marks;
static BootInfo info;
static BootMem mem[256];
static uint32_t nmem;
static char cmdline[2048];
alignas(4096) static uint64_t pool[128][512];
static uint32_t npool;
static uint64_t kphys;
static uint64_t phys(const void *p) { return (uint64_t)p - KERNEL_BASE + kphys; }
[[noreturn]] static void stuck(void)
{
    for (;;) __asm__ volatile("wfi");
}

static uint64_t *table(void)
{
    if (npool == countof(pool)) stuck();
    return pool[npool++];
}
static void map(uint64_t *root, uint64_t va, uint64_t pa, uint64_t len, uint64_t flags)
{
    while (len) {
        int level = !((va | pa) & (GiB - 1)) && len >= GiB ? 2 : !((va | pa) & (2 * MiB - 1)) && len >= 2 * MiB ? 1 : 0;
        uint64_t *t = root, size = PAGE << 9 * level;
        for (int l = 3; l > level; l--) {
            uint64_t *e = &t[va >> (12 + 9 * l) & 511];
            if (!(*e & 1)) *e = pte_hw(phys(table()) | PTE_P | PTE_W);
            t = (uint64_t *)((*e & 0xfffffffff000) - kphys + KERNEL_BASE);
        }
        t[va >> (12 + 9 * level) & 511] = pte_hw(pa | flags | PTE_P | (level ? PTE_PS : 0));
        va += size, pa += size, len -= size;
    }
}

/* ---- the memory map ---- */

static void put(uint32_t at, BootMem m)
{
    if (nmem == countof(mem)) stuck();
    memmove(mem + at + 1, mem + at, (nmem++ - at) * sizeof *mem);
    mem[at] = m;
}
static void add(uint64_t base, uint64_t size)
{
    uint64_t a = UP(base, PAGE), b = DOWN(base + size, PAGE);
    uint32_t i = 0;
    while (i < nmem && mem[i].base < a) i++;
    if (a < b) put(i, (BootMem){a, b - a, MEM_FREE, 0});
}
static void take(uint64_t base, uint64_t size, uint32_t type, bool hidden) /* what there is of that is no more free */
{
    const uint64_t a = DOWN(base, PAGE), b = UP(base + size, PAGE);
    for (uint32_t i = 0; i < nmem; i++) {
        const BootMem m = mem[i];
        const uint64_t e = m.base + m.len, x = MAX(a, m.base), y = MIN(b, e);
        if (x >= y || (m.type != MEM_FREE && !hidden)) continue;
        mem[i] = (BootMem){x, y - x, type, hidden || m.pad};
        if (y < e) put(i + 1, (BootMem){y, e - y, m.type, m.pad});
        if (m.base < x) put(i, (BootMem){m.base, x - m.base, m.type, m.pad}), i++;
    }
}

static void memory(uint64_t dtb)
{
    uint64_t base, size;
    for (int root = fdt_node("/"), n = -1; (n = fdt_child(root, n)) >= 0;) {
        const char *is = fdt_prop(n, "device_type", nullptr);
        for (uint32_t i = 0; is && !strcmp(is, "memory") && fdt_reg(n, i, &base, &size); i++) add(base, size);
    }
    for (int r = fdt_node("/reserved-memory"), n = -1; r >= 0 && (n = fdt_child(r, n)) >= 0;)
        for (uint32_t i = 0; fdt_reg(n, i, &base, &size); i++) take(base, size, MEM_RESERVED, fdt_prop(n, "no-map", nullptr));
    for (uint32_t i = 0; fdt_reserved(i, &base, &size); i++) take(base, size, MEM_RESERVED, false);
    take(kphys, (uint64_t)(__kernel_end - __kernel_start), MEM_KERNEL, false);
    take(dtb, fdt_size(), MEM_LOADER, false);
    if (info.initrd) take(info.initrd, info.initrd_size, MEM_LOADER, false);
}

/* ---- the machine ---- */

static uint32_t interrupt(int node) /* the first of a device's, as the interrupt controller numbers them */
{
    uint32_t n;
    const char *p = fdt_prop(node, "interrupts", &n);
    return p && n >= 12 ? fdt_be32(p + 4) + (fdt_be32(p) ? 16 : 32) : 0;
}
static void look(void)
{
    static const struct {
        const char *is;
        uint32_t kind;
    } uarts[] = {{"arm,pl011", UART_PL011}, {"sprd,ums9620-uart", UART_SPRD}, {"sprd,sc9836-uart", UART_SPRD}};
    uint64_t size;
    int n = fdt_node("/");
    const char *s = fdt_prop(n, "model", nullptr);
    if (s) strlcpy(board.model, s, sizeof board.model);
    board.emulated = (n = fdt_find("linux,dummy-virt", -1)) >= 0;
    if ((n = fdt_find("arm,gic-v3", -1)) >= 0) fdt_reg(n, 0, &board.gicd, &size), fdt_reg(n, 1, &board.gicr, &board.gicr_size);
    if ((n = fdt_node("/psci")) >= 0 && (s = fdt_prop(n, "method", nullptr))) board.psci_smc = !strcmp(s, "smc");
    if ((n = fdt_find("arm,pl031", -1)) >= 0) fdt_reg(n, 0, &board.rtc, &size);
    for (unsigned i = 0; i < countof(uarts) && !board.uart; i++)
        if ((n = fdt_find(uarts[i].is, -1)) >= 0 && fdt_reg(n, 0, &board.uart, &size)) board.uart_kind = uarts[i].kind, board.uart_irq = interrupt(n);
    for (int cpus = fdt_node("/cpus"), c = -1; cpus >= 0 && (c = fdt_child(cpus, c)) >= 0;) {
        const char *is = fdt_prop(c, "device_type", nullptr);
        uint32_t len;
        const char *reg = fdt_prop(c, "reg", &len);
        if (is && reg && !strcmp(is, "cpu") && acpi_ncpu < MAX_CPUS) acpi_apic_ids[acpi_ncpu++] = fdt_be32(reg + len - 4) & 0xffffff;
    }
}
static uint64_t number(int node, const char *name)
{
    uint32_t n;
    const char *p = fdt_prop(node, name, &n);
    return !p ? 0 : n == 8 ? (uint64_t)fdt_be32(p) << 32 | fdt_be32(p + 4) : fdt_be32(p);
}

uint64_t arm_boot(uint64_t dtb, uint64_t at)
{
    kphys = at;
    pte_marks = SYSREG_RD("id_aa64mmfr1_el1") & 0xf;
    for (uint64_t off = 0; off < 6 * MiB; off += 2 * MiB) { /* the tree, for now where it is: 2 MiB at most, wherever it begins */
        const uint64_t pa = DOWN(dtb, 2 * MiB) + off;
        if (pa + 2 * MiB <= at || pa >= UP(at + (uint64_t)(__kernel_end - __kernel_start), 2 * MiB)) map(boot_tables[0], pa, pa, 2 * MiB, PTE_W | PTE_NX);
    }
    dsb(), isb();
    if ((dtb & 7) || !fdt_open((const void *)dtb)) stuck();

    const int chosen = fdt_node("/chosen");
    const char *words = fdt_prop(chosen, "bootargs", nullptr);
    if (words) strlcpy(cmdline, words, sizeof cmdline);
    info.initrd = number(chosen, "linux,initrd-start");
    if (info.initrd) info.initrd_size = number(chosen, "linux,initrd-end") - info.initrd;
    memory(dtb), look();

    uint64_t *root = table(), top = 0;
    for (uint32_t i = 0; i < nmem;) { /* as few and as large pages as that makes */
        uint32_t k = i + 1;
        uint64_t end = mem[i].base + mem[i].len;
        while (k < nmem && !mem[i].pad && !mem[k].pad && mem[k].base == end) end += mem[k++].len;
        if (!mem[i].pad) map(root, DMAP_BASE + mem[i].base, mem[i].base, end - mem[i].base, PTE_W | PTE_NX | PTE_G);
        top = MAX(top, end), i = k;
    }
    const uint64_t text = (uint64_t)__kernel_start, ro = (uint64_t)__rodata_start, data = (uint64_t)__data_start, last = (uint64_t)__kernel_end;
    map(root, text, kphys, ro - text, PTE_G);
    map(root, ro, phys(__rodata_start), data - ro, PTE_G | PTE_NX);
    map(root, data, phys(__data_start), last - data, PTE_G | PTE_NX | PTE_W);
    map(root, kphys, kphys, UP(last - text, 2 * MiB), 0); /* where it is: other processors start there (smp_init), then it goes (vm_drop_low) */
    if (board.uart) map(root, UART_VA, DOWN(board.uart, PAGE), PAGE, PTE_W | PTE_NX | PTE_G | PTE_UC);
    dsb(), isb();
    ((void (*)(uint64_t))phys((const void *)tables_set))(phys(root));
    fdt_open(P2V(dtb));

    info.magic = BOOT_MAGIC, info.version = BOOT_VERSION, info.nmem = nmem, info.mem = phys(mem), info.dmap_size = top;
    info.kernel_phys = kphys, info.kernel_size = last - text;
    info.cmdline = phys(cmdline);
    return phys(&info);
}
