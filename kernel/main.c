#include "k.h"

BootInfo *boot;
bool testing;
static char whole[4096]; /* as it was given, with a line's end */
const char *cmdline_text(void) { return whole; }
static char cmdline[4096]; /* its words, each NUL-terminated, then an empty one */

const char *cmdline_get(const char *key)
{
    size_t n = strlen(key);
    for (const char *w = cmdline; *w; w += strlen(w) + 1) {
        if (strncmp(w, key, n)) continue;
        if (!w[n]) return w + n;
        if (w[n] == '=') return w + n + 1;
    }
    return nullptr;
}
/* The loader's command line, then the emulator's (QEMU: -fw_cfg name=opt/micros/cmdline,string=...). */
static void cmdline_init(void)
{
    size_t n = 0;
    if (boot->cmdline) n = strlcpy(cmdline, P2V(boot->cmdline), sizeof cmdline / 2);
    n = MIN(n, sizeof cmdline / 2 - 1);
    cmdline[n++] = ' ';
    int got = fwcfg_read("opt/micros/cmdline", cmdline + n, (int)(sizeof cmdline - n - 2));
    n += got > 0 ? (size_t)got : 0;
    cmdline[n] = cmdline[n + 1] = 0;
    kprintf("cmdline:");
    for (size_t i = 0; i < n; i++) /* into words, in place */
        if (cmdline[i] == ' ' || cmdline[i] == '\n') cmdline[i] = 0;
    size_t o = 0;
    for (size_t i = 0; i < n;) { /* and the empty words out */
        size_t l = strlen(cmdline + i);
        if (l) {
            kprintf(" %s", cmdline + i);
            ksnprintf(whole + strlen(whole), sizeof whole - strlen(whole), "%s%s", *whole ? " " : "", cmdline + i);
            memmove(cmdline + o, cmdline + i, l + 1);
            o += l + 1;
        }
        i += l + 1;
    }
    cmdline[o] = 0;
    if (strlen(whole) < sizeof whole - 1) whole[strlen(whole)] = '\n';
    kprintf("\n");
}

static void mem_report(void)
{
    static const char *const types[] = {"?", "free", "kernel", "loader", "ACPI", "NVS", "reserved", "MMIO", "bad", "persistent"};
    BootMem *m = P2V(boot->mem);
    if (cmdline_get("memmap"))
        for (uint32_t i = 0; i < boot->nmem; i++)
            kprintf("mem: %012lx-%012lx %s\n", m[i].base, m[i].base + m[i].len, types[m[i].type < countof(types) ? m[i].type : 0]);
    kprintf("mem: %lu MiB usable, direct map %lu GiB\n", pmm_total_bytes() / MiB, boot->dmap_size / GiB);
}

/* Everything after the scheduler is up runs as a thread: it can sleep, which the boot context (the first processor's
   idle thread from then on) cannot. */
static void init(void *)
{
    smp_init();
    vm_drop_low();
    pci_init();
    iommu_init();
    vfio_init();
    nvme_init();
    net_init();
    power_init();
    fs_init();
    tty_init();
    proc_init();
    vdso_init();
    load_start();
    if (testing) run_tests();
    usb_init(); /* (the tests count memory) */
    kprintf("micros: up, %lu MiB free\n", pmm_free_bytes() / MiB);
    report();
    const char *prog = cmdline_get("init"); /* init=PROGRAM: what to run, a path or a name in /bin; `exit`: leave the emulator when it ends */
    if (prog && *prog) {
        Proc *p = proc_spawn(prog, (const char *const[]){prog, nullptr}, -1);
        if (!p) {
            kprintf("init: cannot run %s\n", prog);
            if (cmdline_get("exit")) emu_exit(127); /* as a shell would report that */
        } else {
            int status = proc_wait(p);
            kprintf("init: %s ended, %s %d\n", prog, status & 0x7f ? "signal" : "exit status", status & 0x7f ? status & 0x7f : status >> 8);
            fs_sync();
            if (cmdline_get("exit")) emu_exit(status & 0x7f ? 128 + (status & 0x7f) : status >> 8); /* as a shell would report it */
        }
    }
    if (cmdline_get("poweroff")) poweroff();
    if (cmdline_get("restart")) reboot();
    pager_start();
}

void kmain(BootInfo *bi)
{
    tsc_boot = rdtsc();
    boot = P2V(bi);
    uart_init();
    fbcon_init();
    kprintf("micros\n");
    if (boot->magic != BOOT_MAGIC || boot->version != BOOT_VERSION) panic("not a boot info we know: %lx version %u", boot->magic, boot->version);
    trap_init();
    cpu_init(cpu_alloc(0));
    cmdline_init();
    testing = cmdline_get("test");
    const char *size = cmdline_get("scale");
    if (size || cmdline_get("turn")) fbcon_scale(size ? (uint32_t)(size[0] - '0') : 0), kprintf("micros (the lines before this one are in the log)\n");
    pmm_init();
    vm_init();
    mem_report();
    acpi_init();
    apic_init();
    time_init();
    lapic_timer_calibrate();
    sched_init();
    thread_spawn(init, nullptr, "init", 0);
    idle_loop();
}

/* Out of the emulator, with a status: QEMU's isa-debug-exit device (tools/qemu.sh's) exits with 2 * code + 1. On a real
   machine there is nothing at that port to write to, and this returns: the machine stays up to be read. */
void emu_exit(int code)
{
    if (!(cpu_features & CPU_HYPERVISOR)) return;
    emu_leave(code);
    for (;;) {
        irq_off();
        cpu_halt();
    }
}
