/* For programs that drive a PCI device: Linux's VFIO without an I/O MMU, as kernel/vfio.c has it. The numbers and layouts are those of linux/vfio.h,
   which not every C library comes with. */
#ifndef VFIO_H
#define VFIO_H
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

enum {
    VFIO_API = 0x3b64, VFIO_CHECK, VFIO_SET_IOMMU, VFIO_GROUP_STATUS, VFIO_GROUP_SET, VFIO_GROUP_UNSET, VFIO_GROUP_DEVICE, VFIO_INFO, VFIO_REGION, VFIO_IRQ, VFIO_SET_IRQS, VFIO_RESET,
    VFIO_NOIOMMU = 8, VFIO_CONFIG = 7 /* the region; 0 to 5: the BARs */, VFIO_MSI = 1, VFIO_MSIX = 2,
    VFIO_CAN_MMAP = 4 /* a region's flag */, VFIO_CAN_RESET = 1 /* the device's */
};
typedef struct {
    uint32_t argsz, flags, regions, irqs;
} VfioInfo;
typedef struct {
    uint32_t argsz, flags, index, cap;
    uint64_t size, offset;
} VfioRegion;
typedef struct {
    uint32_t argsz, flags, index, count;
} VfioIrq;
typedef struct {
    uint32_t argsz, flags, index, start, count;
    int fd[1];
} VfioIrqSet; /* flags 0x24: these eventfds are to be signalled */

static inline uint32_t vfio_sys(const char *addr, const char *name) /* a number that /sys has about the device */
{
    char path[128], t[32] = "";
    unsigned v = ~0u;
    snprintf(path, sizeof path, "/sys/bus/pci/devices/%.16s/%.32s", addr, name);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return v;
    if (read(fd, t, sizeof t - 1) > 0) sscanf(t, "%x", &v);
    close(fd);
    return v;
}
/* The device at addr ("0000:01:00.0"), open; its container and group are closed again with the device alone left, or -1, errno and in *what, what failed. */
static inline int vfio_device(const char *addr, const char **what)
{
    char path[128], to[128];
    snprintf(path, sizeof path, "/sys/bus/pci/devices/%.16s/iommu_group", addr);
    long n = readlink(path, to, sizeof to - 1);
    *what = "the kernel drives it, or `vfio` is not on its command line";
    if (n < 0) return -1;
    to[n] = 0;
    snprintf(path, sizeof path, "/dev/vfio/noiommu-%.16s", strrchr(to, '/') + 1);
    int box = open("/dev/vfio/vfio", O_RDWR), group = open(path, O_RDWR), dev = -1;
    *what = box < 0 ? "/dev/vfio/vfio" : path;
    if (box >= 0 && group >= 0) {
        *what = "it cannot be had";
        if (!ioctl(group, VFIO_GROUP_SET, &box) && !ioctl(box, VFIO_SET_IOMMU, VFIO_NOIOMMU)) dev = ioctl(group, VFIO_GROUP_DEVICE, addr);
    } else if (group < 0)
        *what = "/dev/vfio/noiommu-N";
    int e = errno;
    if (box >= 0) close(box);
    if (group >= 0) close(group);
    errno = e;
    return dev;
}
static inline volatile void *vfio_map(int dev, int bar, uint64_t *size) /* all of a BAR, or null */
{
    VfioRegion r = {.argsz = sizeof r, .index = (uint32_t)bar};
    if (ioctl(dev, VFIO_REGION, &r) || !(r.flags & VFIO_CAN_MMAP)) return 0;
    void *p = mmap(0, r.size, PROT_READ | PROT_WRITE, MAP_SHARED, dev, (off_t)r.offset);
    if (size) *size = r.size;
    return p == MAP_FAILED ? 0 : p;
}
static inline int vfio_config(int dev, unsigned at, unsigned n, uint32_t *v, int write) /* 0, or -1 */
{
    off_t off = ((off_t)VFIO_CONFIG << 40) + at;
    return (write ? pwrite(dev, v, n, off) : (*v = 0, pread(dev, v, n, off))) == (ssize_t)n ? 0 : -1;
}
static inline int vfio_master(int dev) /* it may reach memory */
{
    uint32_t v;
    return vfio_config(dev, 4, 2, &v, 0) || (v |= 6, vfio_config(dev, 4, 2, &v, 1));
}
static inline uint64_t vfio_phys(const void *p) /* where a page that is there (touched, or mlock) is, for the device; 0: nowhere. It stays
   there if it is written to after a fork only if it is MADV_DONTFORK, as on Linux */
{
    uint64_t v = 0;
    int fd = open("/proc/self/pagemap", O_RDONLY);
    if (fd < 0) return 0;
    if (pread(fd, &v, 8, (off_t)((uintptr_t)p / 4096 * 8)) != 8) v = 0;
    close(fd);
    return v >> 63 ? (v & ((1ull << 55) - 1)) * 4096 + (uintptr_t)p % 4096 : 0;
}
#endif
