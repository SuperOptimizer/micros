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
extern const char first_files[], first_files_end[]; /* files.S: an archive inside the image, or nothing */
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
    while (i < nmem && mem[i].base + mem[i].len < a) i++;
    while (i < nmem && mem[i].base <= b) { /* said twice, or next to it: one piece */
        a = MIN(a, mem[i].base), b = MAX(b, mem[i].base + mem[i].len);
        memmove(mem + i, mem + i + 1, (--nmem - i) * sizeof *mem);
    }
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
    if (info.fb_phys) take(info.fb_phys, info.fb_size, MEM_RESERVED, true); /* (mapped in another way) */
    if (board.ramlog) take(board.ramlog, board.ramlog_size, MEM_RESERVED, true);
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
    } uarts[] = {{"arm,pl011", UART_PL011}};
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
    /* Of Unisoc's there are several, and one whose clock is off does not answer, ever: only the one that the command line names. */
    const char *early = fdt_prop(fdt_node("/chosen"), "bootargs", nullptr), *is = "earlycon=sprd_serial,0x";
    for (; early && *early && strncmp(early, is, strlen(is)); early++) {}
    if (early && *early && !board.uart) {
        for (early += strlen(is); (*early >= '0' && *early <= '9') || (*early >= 'a' && *early <= 'f'); early++) board.uart = board.uart << 4 | (uint64_t)(*early <= '9' ? *early - '0' : *early - 'a' + 10);
        board.uart_kind = UART_SPRD;
    }
    for (int cpus = fdt_node("/cpus"), c = -1; cpus >= 0 && (c = fdt_child(cpus, c)) >= 0;) {
        const char *is = fdt_prop(c, "device_type", nullptr);
        uint32_t len;
        const char *reg = fdt_prop(c, "reg", &len);
        if (is && reg && !strcmp(is, "cpu") && acpi_ncpu < MAX_CPUS) acpi_apic_ids[acpi_ncpu++] = fdt_be32(reg + len - 4) & 0xffffff;
    }
}
static bool pin_of(int node, const char *name, uint8_t *pin) /* the processor's, not the power chip's */
{
    uint32_t len;
    const char *p = fdt_prop(node, name, &len);
    if (!p || len < 12 || fdt_handle(fdt_be32(p)) != fdt_find("sprd,qogirn6pro-gpio", -1) || fdt_be32(p + 4) > 255) return false;
    return *pin = (uint8_t)fdt_be32(p + 4), true;
}
static bool wired(int bus, uint32_t gate, uint32_t clock, uint64_t *gates, uint64_t *from) /* its clocks have the numbers that unisoc_pads.c knows the bits of */
{
    uint64_t size;
    uint32_t len;
    const char *p = fdt_prop(bus, "clocks", &len);
    return p && len >= 16 && fdt_be32(p + 4) == gate && fdt_be32(p + 12) == clock && fdt_reg(fdt_handle(fdt_u32(fdt_handle(fdt_be32(p)), "sprd,syscon", 0)), 0, gates, &size) && fdt_reg(fdt_handle(fdt_be32(p + 8)), 0, from, &size);
}
static int bus_of(const char *kind, int device)
{
    for (int n = -1; device >= 0 && (n = fdt_find(kind, n)) >= 0;)
        for (int c = -1; (c = fdt_child(n, c)) >= 0;)
            if (c == device) return n;
    return -1;
}
static void pads(void)
{
    typeof(board.pads) *p = &board.pads;
    uint64_t size, at;
    int n = fdt_find("sprd,spi-mcu-joy", -1), bus = bus_of("sprd,ums9620-spi", n);
    const int more = fdt_find("singleadc-joypad", -1);
    const char *s;
    if (bus >= 0 && wired(bus, 3, 44, &p->spi_gates, &p->spi_clock) && pin_of(n, "mcu-pwr-gpios", &p->stick_power) && pin_of(n, "reset-gpios", &p->stick_reset) && pin_of(n, "wakeup-gpios", &p->stick_wake) && fdt_reg(bus, 0, &at, &size)) {
        if ((s = fdt_prop(fdt_handle(fdt_u32(n, "sim-vdd-supply", 0)), "regulator-name", nullptr))) strlcpy(p->stick_supply, s, sizeof p->stick_supply);
        pin_of(more, "adc-power-ctl1", &p->stick_more[0]), pin_of(more, "adc-power-ctl3", &p->stick_more[1]), pin_of(more, "amux-en-gpios", &p->stick_more[2]);
        p->spi = at, p->spi_clock += 0x2bc;
    }
    n = fdt_find("goodix,gt9xx", -1), bus = bus_of("sprd,qogirn6pro-i2c", n);
    if (bus >= 0 && wired(bus, 12, 10, &p->i2c_gates, &p->i2c_clock) && pin_of(n, "reset-gpios", &p->touch_reset) && pin_of(n, "irq-gpios", &p->touch_irq) && fdt_reg(bus, 0, &at, &size)) {
        if ((s = fdt_prop(fdt_handle(fdt_u32(n, "vdd-supply", 0)), "regulator-name", nullptr))) strlcpy(p->touch_supply, s, sizeof p->touch_supply);
        p->touch_at = (uint8_t)fdt_u32(n, "reg", 0x14), p->wide = (uint16_t)fdt_u32(n, "touchscreen-size-x", 0), p->high = (uint16_t)fdt_u32(n, "touchscreen-size-y", 0);
        p->i2c = at, p->i2c_clock += 0xa0;
    }
}
static uint8_t fuse_of(int node) /* the byte of the fuses that it names */
{
    const int cell = fdt_handle(fdt_u32(node, "nvmem-cells", 0));
    const uint32_t at = cell >= 0 && bus_of("sprd,qogirn6pro-efuse", cell) >= 0 ? fdt_u32(cell, "reg", 0) : 0;
    return at < 204 ? (uint8_t)at : 0;
}
static void heat(void)
{
    uint64_t size;
    uint32_t len = 0, n;
    const char *of = fdt_prop(fdt_find("virtual-thermal", -1), "thmzone-cells", &len); /* the maker's own list of what counts */
    for (uint32_t i = 0; of && i + 4 <= len && board.nheat < (int)countof(board.heat); i += 4) {
        typeof(board.heat[0]) *h = &board.heat[board.nheat];
        const int zone = fdt_handle(fdt_be32(of + i));
        const char *s = zone >= 0 ? fdt_prop(zone, "thermal-sensors", &n) : nullptr;
        const int at = s && n >= 8 && fdt_be32(s + 4) < 8 ? fdt_handle(fdt_be32(s)) : -1;
        const char *gate = at >= 0 ? fdt_prop(at, "clocks", &n) : nullptr;
        if (!gate || n < 8 || fdt_be32(gate + 4) - 39 >= 4 || !fdt_reg(at, 0, &h->at, &size)) continue; /* the clocks 39 to 42 are the sensors' */
        h->sensor = (uint8_t)fdt_be32(s + 4), h->gate = (uint8_t)(fdt_be32(gate + 4) - 39);
        h->slope = fuse_of(at);
        for (int c = -1; (c = fdt_child(at, c)) >= 0;)
            if (fdt_u32(c, "reg", 8) == h->sensor) h->offset = fuse_of(c);
        strlcpy(h->name, fdt_name(zone), sizeof h->name);
        for (unsigned c = 0; c < sizeof h->name; c++)
            if (h->name[c] == '-') h->name[c] = 0; /* lit0-thmzone */
        board.nheat++;
    }
    const int fuses = fdt_find("sprd,qogirn6pro-efuse", -1);
    const char *lock = fuses >= 0 ? fdt_prop(fuses, "hwlocks", &n) : nullptr;
    if (lock && n >= 8 && fdt_be32(lock + 4) < 32 && fdt_handle(fdt_be32(lock)) == fdt_find("sprd,hwspinlock-r3p0", -1) && fdt_reg(fdt_handle(fdt_be32(lock)), 0, &board.fuses_lock, &size) && fdt_reg(fuses, 0, &board.fuses, &size))
        board.fuses_lock += 0x800 + 4 * fdt_be32(lock + 4);
    const int fan = fdt_find("pwm-fan", -1);
    const char *by = fan >= 0 ? fdt_prop(fan, "pwms", &n) : nullptr;
    if (by && n >= 12 && fdt_be32(by + 4) < 4 && fdt_be32(by + 8) == 40000 && fdt_handle(fdt_be32(by)) == fdt_find("sprd,qogirn6pro-pwm", -1) && pin_of(fan, "enable-gpios", &board.fan_pin))
        board.fan_channel = (uint8_t)fdt_be32(by + 4);
    const int clocks = fdt_find("sprd,ums9620-aonapb-clk", -1);
    if (clocks >= 0) fdt_reg(clocks, 0, &board.clocks, &size);
}
static void usb(void)
{
    uint64_t size;
    const int core = fdt_find("sprd,qogirn6pro-dwc3", -1), phy = fdt_find("sprd,qogirn6pro-ssphy", -1), sleep = fdt_find("sprd,qogirn6pro-ipa-sys-power-domain", -1), clocks = fdt_find("sprd,ums9620-ipa-clk", -1);
    if (core < 0 || phy < 0 || sleep < 0 || clocks < 0) return;
    const struct {
        int node;
        const char *by;
    } of[] = {{core, nullptr}, {phy, "sprd,syscon-aon-apb"}, {sleep, "ipa-sys-state"}, {phy, "sprd,syscon-ana-g0l"}, {phy, "sprd,syscon-ipa-apb"}, {phy, "sprd,syscon-ipa-dispc1-glb-apb"},
              {phy, "sprd,syscon-ipa-usb31-dp"}, {phy, "sprd,syscon-ipa-usb31-dptx"}, {sleep, "sprd,syscon-anlg-phy"}, {phy, nullptr}, {clocks, nullptr}};
    for (unsigned i = 0; i < countof(of); i++) fdt_reg(of[i].by ? fdt_handle(fdt_u32(of[i].node, of[i].by, 0)) : of[i].node, 0, &board.usb[i], &size);
}
static void unisoc(void) /* for unisoc.c */
{
    uint64_t size;
    int n;
    if ((n = fdt_find("sprd,ums9620-aon-gate", -1)) >= 0 && (n = fdt_handle(fdt_u32(n, "sprd,syscon", 0))) >= 0) fdt_reg(n, 0, &board.gates, &size);
    if ((n = fdt_find("sprd,qogirn6pro-pwm", -1)) >= 0) fdt_reg(n, 0, &board.pwm, &size);
    if ((n = fdt_find("sprd,qogirn6pro-adi", -1)) >= 0) fdt_reg(n, 0, &board.adi, &size);
    if ((n = fdt_find("sprd,ump9620-wdt", -1)) >= 0) board.chip_dog = fdt_u32(n, "reg", 0);
    if ((n = fdt_find("sprd,ump96xx-rtc", -1)) >= 0) board.chip_clock = fdt_u32(n, "reg", 0);
    if ((n = fdt_find("sprd,ump9620-fgu", -1)) >= 0) {
        board.chip_gauge = fdt_u32(n, "reg", 0), board.gauge_uohm = fdt_u32(n, "sprd,calib-resistance-micro-ohms", 0);
        board.battery_uah = fdt_u32(fdt_handle(fdt_u32(n, "monitored-battery", 0)), "charge-full-design-microamp-hours", 0);
    }
    if ((n = fdt_find("sprd,mali-natt", -1)) >= 0) {
        fdt_reg(fdt_handle(fdt_u32(n, "gpu_top_state", 0)), 0, &board.power, &size);
        fdt_reg(fdt_handle(fdt_u32(n, "dcdc_gpu_voltage0", 0)), 0, &board.volts, &size);
        fdt_reg(fdt_handle(fdt_u32(n, "clk_core_gpu_eb", 0)), 0, &board.gpu_wrap, &size), fdt_reg(fdt_handle(fdt_u32(n, "sprd,gpu-dvfs-apb-syscon", 0)), 0, &board.gpu_speed, &size);
        fdt_reg(n, 0, &board.gpu, &size);
        uint32_t len;
        const char *i = fdt_prop(n, "interrupts", &len);
        if (i && len >= 12 && !fdt_be32(i)) board.gpu_irq = 32 + fdt_be32(i + 4); /* one line for all it has to say */
        const int zone = fdt_node("/thermal-zones/gpu-thmzone");
        const char *of = zone >= 0 ? fdt_prop(zone, "thermal-sensors", &len) : nullptr;
        const int heat = of && len >= 8 ? fdt_handle(fdt_be32(of)) : -1;
        const char *gate = heat >= 0 ? fdt_prop(heat, "clocks", &len) : nullptr;
        if (gate && len >= 8 && fdt_be32(of + 4) < 8 && fdt_be32(gate + 4) - 39 < 4) /* the clocks 39 to 42 are the sensors' */
            fdt_reg(heat, 0, &board.gpu_heat, &size), board.gpu_heat_sensor = fdt_be32(of + 4), board.gpu_heat_gate = fdt_be32(gate + 4) - 39;
    }
    const int pins = fdt_find("sprd,qogirn6pro-gpio", -1), chip = fdt_find("sprd,ump96xx-eic", -1);
    if (pins >= 0) fdt_reg(pins, 0, &board.pins, &size);
    if (chip >= 0) board.chip_pins = fdt_u32(chip, "reg", 0);
    static const char *const of[] = {"gpio-keys", "singleadc-joypad"};
    if ((n = fdt_find(of[1], -1)) >= 0) {
        const char *s = fdt_prop(n, "joypad-name", nullptr);
        strlcpy(board.pad_name, s ? s : "joypad", sizeof board.pad_name);
        board.pad_product = (uint16_t)fdt_u32(n, "joypad-product", 1), board.pad_version = (uint16_t)fdt_u32(n, "joypad-revision", 1);
    }
    for (unsigned i = 0; i < countof(of); i++)
        for (int all = fdt_find(of[i], -1), c = -1; all >= 0 && (c = fdt_child(all, c)) >= 0;) {
            uint32_t len;
            const char *g = fdt_prop(c, "gpios", &len), *s = fdt_prop(c, "label", nullptr);
            if (!g || len < 12 || !s || board.nbuttons == countof(board.button)) continue;
            const int whose = fdt_handle(fdt_be32(g));
            if (whose < 0 || (whose != pins && whose != chip) || fdt_be32(g + 4) > (whose == chip ? 15 : 255)) continue;
            Button *b = &board.button[board.nbuttons++];
            strlcpy(b->label, strncmp(s, "GPIO ", 5) ? s : s + 5, sizeof b->label);
            b->pin = (uint8_t)fdt_be32(g + 4), b->chip = whose == chip, b->low = fdt_be32(g + 8) & 1, b->pad = i;
            b->type = (uint16_t)fdt_u32(c, "linux,input-type", 1), b->code = (uint16_t)fdt_u32(c, "linux,code", 0), b->way = fdt_u32(c, "linux,abs-value", 0) == 2 ? -1 : 1;
        }
    pads(), usb(), heat();
}
static uint64_t number(int node, const char *name)
{
    uint32_t n;
    const char *p = fdt_prop(node, name, &n);
    return !p ? 0 : n == 8 ? (uint64_t)fdt_be32(p) << 32 | fdt_be32(p + 4) : fdt_be32(p);
}

/* ---- the screen, and a log that outlives us ---- */

static uint32_t colour_order(const char *s) { return !s ? FB_NONE : !strcmp(s, "a8r8g8b8") || !strcmp(s, "x8r8g8b8") ? FB_BGRX : !strcmp(s, "a8b8g8r8") || !strcmp(s, "x8b8g8r8") ? FB_RGBX : FB_NONE; }
static void screen_find(void)
{
    uint64_t base, size;
    int n = fdt_find("simple-framebuffer", -1);
    if (n >= 0 && fdt_reg(n, 0, &base, &size)) { /* somebody has set one up and says so */
        info.fb_phys = base, info.fb_size = size, info.fb_width = fdt_u32(n, "width", 0), info.fb_height = fdt_u32(n, "height", 0), info.fb_pitch = fdt_u32(n, "stride", 0);
        info.fb_format = colour_order(fdt_prop(n, "format", nullptr));
    } else if ((n = fdt_find("sprd,qogirn6pro-dpu", -1)) >= 0 && fdt_reg(n, 0, &board.dpu, &size)) { /* Unisoc's: with the boot loader's picture, in this memory */
        const int logo = fdt_node("/reserved-memory/logobuffer");
        if (logo >= 0 && fdt_reg(logo, 0, &base, &size)) info.fb_phys = base, info.fb_size = size, info.fb_format = FB_BGRX;
        else board.dpu = 0;
    }
    if (info.fb_format == FB_NONE) info.fb_phys = 0;
}
/* The display controller goes on as it was set up, for whatever panel that is; only what it reads is ours: layer 0, the size of the panel, 32 bits a dot.
   (Its registers as in Linux's drivers/gpu/drm/sprd, version r6p0. A layer's size is that of the picture which was there.) */
static void screen_take(void)
{
    enum { CTRL = 2, ENABLED = 0x2c / 4, BASE = 0x30 / 4, LAYER = 0x40 / 4, SIZE, SHOWN, PITCH, POS, ALPHA, CROP = 0x60 / 4, H = 0x264 / 4 };
    volatile uint32_t *r = (volatile uint32_t *)DPU_VA;
    const uint32_t was[8] = {r[CTRL], r[ENABLED], r[LAYER], r[SIZE], r[SHOWN], r[PITCH], r[BASE], r[H]};
    memcpy(board.dpu_was, was, sizeof was);
    uint32_t w = info.fb_width, h = info.fb_height;
    if (!w || !h) w = was[4] & 0xffff, h = was[4] >> 16; /* as large as what was shown last, then */
    if (!w || !h || w > 4096 || h > 4096 || (uint64_t)w * h * 4 > info.fb_size) return;
    info.fb_width = w, info.fb_height = h;
    info.fb_pitch = w * 4;
    memset((void *)(FB_BASE + info.fb_phys % FB_ALIGN), 0, (uint64_t)info.fb_pitch * h);
    dsb();
    r[BASE] = (uint32_t)info.fb_phys, r[BASE + 1] = 0, r[BASE + 2] = 0;
    r[POS] = 0, r[SIZE] = r[SHOWN] = h << 16 | w, r[CROP] = 0, r[ALPHA] = 0xff, r[PITCH] = w;
    r[LAYER] = 1 /* on */ | 1 << 2 /* its alpha for all of it */ | 3 << 4 /* 32 bits: blue first */;
    r[ENABLED] = 1;
    dsb();
    r[CTRL] |= 1 << 4; /* from the next picture on */
    dsb();
}
static void size_from(const char *s) /* lcd_size=720x720, as Unisoc's boot loader says it */
{
    for (; s && *s && strncmp(s, "lcd_size=", 9); s++) {}
    if (!s || !*s) return;
    uint32_t v[2] = {0};
    s += 9;
    for (int i = 0; i < 2; i++, s++)
        for (; *s >= '0' && *s <= '9'; s++) v[i] = v[i] * 10 + (uint32_t)(*s - '0');
    if (v[0] && v[1] && v[0] <= 4096 && v[1] <= 4096 && (uint64_t)v[0] * v[1] * 4 <= info.fb_size) info.fb_width = v[0], info.fb_height = v[1];
}
static void ramlog_find(void) /* where Linux's ramoops has its console: what is written there, Linux finds after a restart (/sys/fs/pstore) */
{
    uint64_t base, size;
    const int n = fdt_find("ramoops", -1);
    const uint32_t con = fdt_u32(n, "console-size", 0), rest = con + fdt_u32(n, "ftrace-size", 0) + fdt_u32(n, "pmsg-size", 0);
    if (n < 0 || !fdt_reg(n, 0, &base, &size) || con < PAGE || con > 0x40000 || rest > size || ((base + size - rest) & (PAGE - 1))) return;
    board.ramlog = base + size - rest, board.ramlog_size = con;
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
    const char *android = words;
    while (android && *android && strncmp(android, "androidboot.", 12)) android++;
    if (android && *android) words = "scale=2 turn=90 init=/bin/stay restart"; /* that is said to Android, which we are not */
    if (words) strlcpy(cmdline, words, sizeof cmdline);
    info.initrd = number(chosen, "linux,initrd-start");
    if (info.initrd) info.initrd_size = number(chosen, "linux,initrd-end") - info.initrd;
    look(), unisoc(), screen_find(), ramlog_find(), memory(dtb);
    if (board.dpu) size_from(fdt_prop(chosen, "bootargs", nullptr));
    if (!info.fb_width) info.fb_width = info.fb_height = 0, info.fb_format = board.dpu ? info.fb_format : FB_NONE;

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
    if (board.dpu) map(root, DPU_VA, board.dpu, PAGE, PTE_W | PTE_NX | PTE_G | PTE_UC);
    if (board.ramlog) map(root, RAMLOG_VA, board.ramlog, UP(board.ramlog_size, PAGE), PTE_W | PTE_NX | PTE_G | PTE_WC);
    if (info.fb_format) map(root, FB_BASE + DOWN(info.fb_phys, PAGE) % FB_ALIGN, DOWN(info.fb_phys, PAGE), UP(info.fb_size + info.fb_phys % PAGE, PAGE), PTE_W | PTE_NX | PTE_G | PTE_WC);
    dsb(), isb();
    ((void (*)(uint64_t))phys((const void *)tables_set))(phys(root));
    fdt_open(P2V(dtb));
    if (board.dpu) screen_take();
    if (!info.fb_width) info.fb_format = FB_NONE;
    /* The first files: ours, if what came along is not an archive (Android's boot loader brings Android's). */
    if (!info.initrd_size || info.initrd_size < 512 || memcmp((const char *)P2V(info.initrd) + 257, "ustar", 5)) info.initrd = phys(first_files), info.initrd_size = (uint64_t)(first_files_end - first_files);

    info.magic = BOOT_MAGIC, info.version = BOOT_VERSION, info.nmem = nmem, info.mem = phys(mem), info.dmap_size = top;
    info.kernel_phys = kphys, info.kernel_size = last - text;
    info.cmdline = phys(cmdline);
    return phys(&info);
}
