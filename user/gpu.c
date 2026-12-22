/* gpu: is there an NVIDIA GPU, and does it answer? The first thing to try on a machine, or in a virtual one that was given a card.

     gpu                    every GPU of theirs: what /sys has about it, and what it says of itself
     gpu 0000:01:00.0       that one

   It takes the card as any driver in a program would (include/vfio.h), so `vfio` has to be on the kernel's command line. That resets it, if it can be. Then it
   reads registers and nothing more: which chip it is (the names of registers are NVIDIA's, in its open-gpu-kernel-modules, dev_boot.h). */
#include <errno.h>
#include <stdlib.h>
#include "../include/vfio.h"

static const char *chip(uint32_t id, char *t) /* NV_PMC_BOOT_42: bits 29:24 the architecture, 23:20 which of it */
{
    static const char *const arch[] = {"TU1", "GA1", "GH1", "AD1", "GB1", "GB2"};
    unsigned a = id >> 24 & 63, n = id >> 20 & 15;
    if (a < 0x16 || a > 0x1b) snprintf(t, 16, "?");
    else if (a == 0x16 && n >= 7) snprintf(t, 16, "TU11%u", n == 8 ? 6 : n);
    else snprintf(t, 16, "%s0%x", arch[a - 0x16], n);
    return t;
}
static int look(const char *addr)
{
    const char *what;
    char name[16];
    printf("%s: %04x:%04x, revision %02x\n", addr, vfio_sys(addr, "vendor"), vfio_sys(addr, "device"), vfio_sys(addr, "revision"));
    int dev = vfio_device(addr, &what);
    if (dev < 0) return printf("  not to be had: %s (%s)\n", what, strerror(errno)), 1;
    VfioInfo info = {.argsz = sizeof info};
    ioctl(dev, VFIO_INFO, &info);
    for (uint32_t i = 0; i < 6; i++) {
        VfioRegion r = {.argsz = sizeof r, .index = i};
        if (!ioctl(dev, VFIO_REGION, &r) && r.size)
            printf("  BAR%u: %llu %s\n", i, (unsigned long long)(r.size >> 20 ? r.size >> 20 : r.size >> 10), r.size >> 20 ? "MiB" : "KiB");
    }
    VfioIrq msi = {.argsz = sizeof msi, .index = VFIO_MSI}, msix = {.argsz = sizeof msix, .index = VFIO_MSIX};
    ioctl(dev, VFIO_IRQ, &msi), ioctl(dev, VFIO_IRQ, &msix);
    printf("  interrupts: %u MSI, %u MSI-X; reset: %s\n", msi.count, msix.count, info.flags & VFIO_CAN_RESET ? "yes" : "there is no way to");
    volatile uint32_t *r = vfio_map(dev, 0, 0);
    if (!r) return printf("  its registers (BAR0) cannot be mapped: %s\n", strerror(errno)), close(dev), 1;
    uint32_t v0 = r[0], v42 = r[0xa00 / 4], again = 0;
    printf("  BOOT_0 %08x, BOOT_42 %08x\n", v0, v42);
    if (pread(dev, &again, 4, 0) != 4 || again != v0) return printf("  read another way, BOOT_0 is %08x\n", again), close(dev), 1;
    int dead = v0 == ~0u || !v0 || (v0 & 0xffff0000) == 0xbadf0000; /* all ones: nobody answers; badf....: a register that it refuses */
    if (dead) printf("  it does not answer\n");
    else printf("  it is a %s, revision %x%x, and it answers\n", chip(v42, name), v42 >> 16 & 15, v42 >> 12 & 15);
    close(dev);
    return dead;
}
int main(int argc, char **argv)
{
    int n = 0, bad = 0;
    if (argc > 1) return look(argv[1]);
    DIR *d = opendir("/sys/bus/pci/devices");
    for (struct dirent *e; d && (e = readdir(d));)
        if (e->d_name[0] != '.' && vfio_sys(e->d_name, "vendor") == 0x10de && vfio_sys(e->d_name, "class") >> 16 == 3) n++, bad |= look(e->d_name);
    if (d) closedir(d);
    if (!n) printf("no NVIDIA GPU here\n");
    return bad || !n;
}
