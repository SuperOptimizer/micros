/* The rest of what a PC has and this has not, or has in another way: the serial port, power, the other processors, the clock's date. */
#include "../fs.h"
#include "dwc3.h"

/* acpi.c's: from the device tree (boot.c), or nothing */
uint32_t acpi_apic_ids[MAX_CPUS];
int acpi_ncpu, acpi_necam;
AcpiEcam acpi_ecam[16];
void acpi_init(void)
{
    const uint32_t *d = board.dpu_was;
    kprintf("machine: %s, %d processors\n", board.model, acpi_ncpu);
    if (board.dpu) kprintf("screen: %ux%u at %lx; before us: control %x, layers %x, layer %x of size %x shown %x pitch %x at %x, lines %x\n", boot->fb_width, boot->fb_height, boot->fb_phys, d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
    if (board.ramlog) kprintf("log: also at %lx, for after a restart\n", board.ramlog);
    unisoc_init();
}
Sdt *acpi_find(const char *) { return nullptr; }
Sdt *acpi_nth(int) { return nullptr; }
void iommu_init(void) {}
int fwcfg_read(const char *, void *, int) { return -1; }

/* ---- the serial port ---- */

static bool present;
static void (*listener)(char);
/* Linux's persistent_ram_buffer: what it is, where the next byte goes, how many there are */
static void ramlog_putc(char c)
{
    static Spin l;
    if (!board.ramlog) return;
    volatile uint32_t *h = (volatile uint32_t *)RAMLOG_VA;
    const uint64_t f = spin_lock(&l);
    const uint32_t room = board.ramlog_size - 12, at = h[1] < room ? h[1] : 0;
    ((volatile char *)(h + 3))[at] = c;
    if (h[2] < room) h[2] = MAX(h[2], at + 1);
    h[1] = at + 1 < room ? at + 1 : 0;
    spin_unlock(&l, f);
}
#define UART(off) (*(volatile uint32_t *)(UART_VA + (board.uart & (PAGE - 1)) + (off)))
void uart_init(void)
{
    if (board.ramlog) {
        volatile uint32_t *h = (volatile uint32_t *)RAMLOG_VA;
        h[1] = h[2] = 0, h[0] = 0x43474244;
    }
    present = board.uart;
    if (board.uart_kind == UART_PL011) UART(0x38) = 0, UART(0x30) = 0x301; /* no interrupts; on, both ways. Its speed is what firmware set */
}
bool uart_present(void) { return present; }
static void put(char c)
{
    if (board.uart_kind == UART_PL011) {
        for (int i = 0; i < 1000000 && (UART(0x18) & 0x20); i++) cpu_relax();
        UART(0) = (uint8_t)c;
    } else {
        for (int i = 0; i < 1000000 && (UART(0xc) >> 8 & 0xff) >= 64; i++) cpu_relax(); /* so many wait to go */
        UART(0) = (uint8_t)c;
    }
}
void uart_putc(char c)
{
    ramlog_putc(c), serial_putc(c);
    if (!present) return;
    if (c == '\n') put('\r');
    put(c);
}
static void rx_irq(Frame *, void *)
{
    if (board.uart_kind != UART_PL011) return;
    while (!(UART(0x18) & 0x10)) listener((char)UART(0));
    UART(0x44) = 0x50;
}
void uart_listen(void (*fn)(char))
{
    int vec = present && board.uart_irq && board.uart_kind == UART_PL011 ? irq_alloc(rx_irq, nullptr) : -1;
    if (vec < 0) return;
    listener = fn;
    gic_route(board.uart_irq, vec, this_cpu()->apic_id, false);
    UART(0x2c) |= 0x10; /* FIFOs */
    UART(0x38) = 0x50;  /* when something has come, or has waited there */
}

/* ---- power ---- */

static void stop_the_rest(void)
{
    usb_console_end(), usb_shutdown(), nvme_shutdown(), net_shutdown();
    irq_off();
    if (ncpu > 1) lapic_ipi_others(VEC_HALT);
}
void poweroff(void)
{
    vt_turn(0), fs_sync(), vols_trim(), vols_rest();
    kprintf("power: off\n");
    stop_the_rest();
    unisoc_off();
    psci(0x84000008, 0, 0, 0);
    kprintf("power: still on. Nothing is running and no disk is being written: it can be switched off by hand.\n");
    for (;;) cpu_halt();
}
void reboot(void)
{
    vt_turn(0), fs_sync(), vols_trim(), vols_rest();
    kprintf("power: starting again\n");
    stop_the_rest();
    unisoc_restart();
    psci(0x84000009, 0, 0, 0);
    for (;;) cpu_halt();
}
void power_init(void)
{
    const uint64_t v = psci(0x84000000, 0, 0, 0);
    kprintf("power: PSCI %lu.%lu\n", v >> 16 & 0x7fff, v & 0xffff);
    unisoc_start();
}

/* ---- the other processors ---- */

#define AP_STACK (64 * KiB)
extern char ap_start[];
alignas(64) static struct { /* entry.S */
    uint64_t root;
    void *stack;
    Cpu *cpu;
    void (*go)(Cpu *);
} start;
static uint64_t image_phys(const void *p) { return (uint64_t)p - KERNEL_BASE + boot->kernel_phys; }
void ap_main(Cpu *c);
void smp_start(void)
{
    Cpu *me = this_cpu();
    int up = 1;
    for (int i = 0; i < acpi_ncpu; i++) {
        const uint32_t id = acpi_apic_ids[i];
        if (id == me->apic_id) continue;
        Cpu *c = cpu_alloc(id);
        if (!c) break;
        start.root = kernel_cr3, start.stack = (char *)vm_alloc_stack(AP_STACK) + AP_STACK, start.cpu = c, start.go = ap_main;
        __asm__ volatile("dsb sy; dc civac, %0; dsb sy" : : "r"(&start) : "memory"); /* it looks without caches */
        const int64_t r = (int64_t)psci(0xc4000003, id, image_phys(ap_start), image_phys(&start));
        for (int w = 0; !r && w < 5000 && !atomic_load(&c->online); w++) udelay(200);
        if (atomic_load(&c->online)) up++;
        else kprintf("smp: processor %x did not start (%ld)\n", id, r);
    }
    kprintf("smp: %d of %d processors\n", up, acpi_ncpu);
}

/* ---- time ---- */

void time_init(void)
{
    tsc_hz = SYSREG_RD("cntfrq_el0");
    if (!tsc_hz) panic("the counter's rate is not known");
    time_rate();
    kprintf("time: counter %lu.%03lu MHz\n", tsc_hz / 1000000, tsc_hz / 1000 % 1000);
    if (!board.rtc) {
        const uint64_t date = unisoc_date();
        if (date) wall_base = date * 1000000000 - now_ns();
        if (date) kprintf("time: the power chip's clock says %lu seconds since 1970\n", date);
        return;
    }
    const volatile uint32_t *r = vm_map_mmio(board.rtc, PAGE, PTE_UC);
    wall_base = (uint64_t)r[0] * 1000000000 - now_ns();
}
