/* PCI devices for programs: a driver that is a program and not part of the kernel, which is how a GPU is to be driven. It is Linux's
   interface for that (VFIO, linux/vfio.h), so the same program can be tried there: a container (/dev/vfio/vfio), a group for every device
   (/dev/vfio/noiommu-N; /sys/bus/pci/devices says which), and out of that the device, an open file whose regions are its BARs and its
   configuration space, to be read and written, or mapped, and whose interrupts are eventfds. A BAR that is memory ("prefetchable") can also be mapped as
   Linux's resourceN_wc in the device's directory, by the one that has the device: writes to it are combined, which is how a card's memory is filled fast.

   This is the kind without an I/O MMU: a device is told where memory is (/proc/self/pagemap) and reaches all of it. In a virtual machine that is
   as far as the machine's own memory, for the host sees to that; on a real one it is everything, and a mistake in the program can
   do anything. So it has to be asked for: `vfio` on the command line, for the devices the kernel does not drive; or `vfio=1af4:1005,1b36:0010`,
   which leaves those to programs too.

   What does not depend on the program: a device has one owner; it starts from a reset, if there is a way to, and unable to reach memory; and
   before the owner's memory is anybody else's, however the owner ended, it can reach none again. */
#include "fs.h"

enum {
    REGIONS = 9, ROM = 6, CONFIG = 7, SHIFT = 40, /* a region begins at its number << 40 in the device's file */
    IRQS = 5, MSI = 1, MSIX = 2, VECTORS = 64,
    READ = 1, WRITE = 2, MMAP = 4, /* what can be done with a region */
    NOIOMMU = 8,
    COMMAND = 4, MEMORY = 2, MASTER = 4, NO_INTX = 0x400,
    BASE = ';' << 8 | 100,
};
typedef struct {
    int refs; /* its file, and the groups in it */
    bool ready;
} Box; /* a container */
typedef struct Dev {
    PciDev *pci;
    int number;
    bool open; /* its group is */
    Box *box;
    int users;     /* open files that are the device */
    Space *space;  /* whose it is; null once that is gone */
    uint16_t was;  /* its command register before */
    volatile uint8_t *bar[6]; /* for reads and writes, once there has been one */
    uint8_t how[6]; /* each BAR is mapped, for as long as the device is open: 0 not yet, 1 a write at a time, 2 combined. The CPU must not have it both ways */
    int kind;      /* of interrupt in use, or 0 */
    Spin lock;     /* the files in here */
    struct Slot {
        struct Dev *d;
        File *ev;
        int vec;
    } slot[VECTORS];
} Dev;
static Dev *devs;
static int ndevs;
static bool on;
static Mutex lock; /* everything but the slots' files. Not held while a program's memory is touched: that may take the lock on its address space, under which a device's file is closed */
static atomic_int inuse;

static uint32_t hex(const char **s)
{
    uint32_t v = 0;
    for (; (**s >= '0' && **s <= '9') || (**s >= 'a' && **s <= 'f'); ++*s) v = v << 4 | (uint32_t)(**s <= '9' ? **s - '0' : **s - 'a' + 10);
    return v;
}
void vfio_init(void)
{
    const char *s = cmdline_get("vfio");
    if (!(on = s)) return;
    while (*s) {
        uint32_t vendor = hex(&s), device = *s == ':' ? s++, hex(&s) : 0x10000;
        for (PciDev *d = pci_devs; d; d = d->next)
            if (d->vendor == vendor && d->device == device) d->left = true;
        while (*s && *s++ != ',') {}
    }
}
static bool free_for(PciDev *d) { return !d->used && !d->header && d->class != 6; } /* programs: not a bridge */
static Node *text(Node *(*make)(Node *, const char *, uint32_t), Node *dir, const char *name, const char *t)
{
    Node *n = make(dir, name, S_IFREG | 0444);
    char *c = kmalloc(strlen(t) + 1);
    if (c) memcpy(c, t, strlen(t)), n->ro = (uint8_t *)c, n->size = strlen(t);
    return n;
}
void vfio_files(Node *(*make)(Node *dir, const char *name, uint32_t mode), Node *root)
{
    enum { DIR = S_IFDIR | 0755 };
    Node *sys = make(root, "sys", DIR), *all = make(make(make(sys, "bus", DIR), "pci", DIR), "devices", DIR), *groups = make(make(sys, "kernel", DIR), "iommu_groups", DIR), *dev = nullptr;
    int n = 0;
    for (PciDev *d = pci_devs; d; d = d->next) n += free_for(d);
    if (on && (devs = kzalloc((size_t)MAX(n, 1) * sizeof *devs))) {
        dev = make(make(root, "dev", DIR), "vfio", DIR);
        make(dev, "vfio", S_IFCHR | 0666)->rdev = VFIO_RDEV;
    }
    for (PciDev *d = pci_devs; d; d = d->next) {
        char t[512], name[24];
        ksnprintf(name, sizeof name, "%04x:%02x:%02x.%x", d->seg, d->bus, d->dev, d->fn);
        Node *dir = make(all, name, DIR);
        const struct {
            const char *name;
            const char *how;
            uint32_t v;
        } what[] = {{"vendor", "0x%04x\n", d->vendor}, {"device", "0x%04x\n", d->device}, {"class", "0x%06x\n", (uint32_t)d->class << 16 | (uint32_t)d->subclass << 8 | d->progif}, {"revision", "0x%02x\n", d->rev},
                    {"subsystem_vendor", "0x%04x\n", d->header ? 0 : pci_r16(d, 0x2c)}, {"subsystem_device", "0x%04x\n", d->header ? 0 : pci_r16(d, 0x2e)}};
        for (unsigned i = 0; i < countof(what); i++) ksnprintf(t, sizeof t, what[i].how, what[i].v), text(make, dir, what[i].name, t);
        size_t l = 0;
        for (int i = 0; i < 6; i++) { /* where each BAR is, its last byte, and what it is: Linux's flags */
            PciBar *b = &d->bar[i];
            uint32_t f = !b->size ? 0 : b->io ? 0x40101 : 0x40200 | (b->is64 ? 0x100000 : 0) | (b->prefetch ? 0x2000 : 0);
            l += (size_t)ksnprintf(t + l, sizeof t - l, "0x%016lx 0x%016lx 0x%016lx\n", b->size ? b->base : 0, b->size ? b->base + b->size - 1 : 0, (uint64_t)f);
        }
        text(make, dir, "resource", t);
        if (!dev || !free_for(d)) continue;
        Dev *v = &devs[ndevs];
        v->pci = d, v->number = ndevs++;
        for (int i = 0; i < VECTORS; i++) v->slot[i].d = v;
        for (unsigned i = 0; i < 6; i++) {
            if (d->bar[i].io || !d->bar[i].prefetch || !d->bar[i].base || d->bar[i].size < PAGE) continue;
            ksnprintf(name, sizeof name, "resource%u_wc", i);
            Node *m = make(dir, name, S_IFREG | 0600);
            m->made = SYS_BAR, m->rdev = (uint64_t)v->number << 3 | i, m->size = d->bar[i].size;
        }
        ksnprintf(name, sizeof name, "noiommu-%d", v->number);
        Node *g = make(dev, name, S_IFCHR | 0600);
        g->rdev = DEV(VFIO_GROUP_MAJOR, v->number);
        ksnprintf(name, sizeof name, "%d", v->number);
        make(groups, name, DIR);
        ksnprintf(t, sizeof t, "../../../../kernel/iommu_groups/%d", v->number);
        Node *link = make(dir, "iommu_group", S_IFLNK | 0777);
        if ((link->link = kzalloc(strlen(t) + 1))) memcpy(link->link, t, strlen(t)), link->size = strlen(t);
    }
    if (dev) kprintf("vfio: programs can have %d PCI devices, and there is no I/O MMU: such a device reaches all memory\n", ndevs);
}

/* ---- interrupts ---- */

static void came(Frame *, void *arg)
{
    struct Slot *s = arg;
    spin_acquire(&s->d->lock);
    if (s->ev) eventfd_signal(s->ev);
    spin_release(&s->d->lock);
}
static void put_file(Dev *d, struct Slot *s, File *f)
{
    uint64_t fl = spin_lock(&d->lock);
    File *old = s->ev;
    s->ev = f;
    spin_unlock(&d->lock, fl);
    if (old) file_put(old);
}
static void arm(Dev *d, struct Slot *s) /* or, with no vector, not any more */
{
    uint32_t cpu = this_cpu()->apic_id;
    if (d->kind == MSI) pci_msi_set(d->pci, s->vec, cpu);
    else if (s->vec) pci_msix_set(d->pci, (int)(s - d->slot), s->vec, cpu);
    else d->pci->msix[4 * (s - d->slot) + 3] = 1;
}
static void irqs_off(Dev *d)
{
    if (d->kind == MSI) pci_msi_set(d->pci, 0, 0);
    if (d->kind == MSIX) pci_msix_off(d->pci);
    (void)pci_r16(d->pci, COMMAND); /* what it sent before that is here now */
    for (int i = 0; i < VECTORS; i++) {
        if (d->slot[i].vec) irq_free(d->slot[i].vec);
        d->slot[i].vec = 0;
        put_file(d, &d->slot[i], nullptr);
    }
    d->kind = 0;
}
static uint32_t irq_count(Dev *d, uint32_t index)
{
    PciDev *p = d->pci;
    if (index == MSI) return p->cap_msi != 0;
    return index == MSIX && p->cap_msix ? MIN((pci_r16(p, p->cap_msix + 2u) & 0x7ffu) + 1, VECTORS) : 0;
}
typedef struct {
    uint32_t argsz, flags, index, start, count;
} IrqSet;
static long irqs_set(Dev *d, Proc *p, const IrqSet *q, uint64_t data)
{
    enum { NONE = 1, BOOL = 2, EVENTFD = 4, TRIGGER = 0x20 };
    uint32_t kind = q->flags & 7, n = irq_count(d, q->index);
    int fd[VECTORS];
    uint8_t yes[VECTORS];
    File *f[VECTORS] = {0};
    long r = 0;
    if ((q->flags & ~7u) != TRIGGER || !n || q->start > n || q->count > n - q->start || (kind != NONE && kind != BOOL && kind != EVENTFD)) return -EINVAL;
    if (!q->count && (kind != NONE || q->start)) return -EINVAL;
    if (kind == EVENTFD && copy_in(fd, data, q->count * sizeof *fd)) return -EFAULT;
    if (kind == BOOL && copy_in(yes, data, q->count)) return -EFAULT;
    for (uint32_t i = 0; kind == EVENTFD && i < q->count && !r; i++)
        if (fd[i] != -1 && !(f[i] = eventfd_get(p, (uint64_t)fd[i]))) r = -EBADF;
    mutex_lock(&lock);
    if (!r && d->kind && d->kind != (int)q->index) r = -EINVAL; /* one kind or the other */
    if (!r && kind == EVENTFD && !(pci_r16(d->pci, COMMAND) & MEMORY)) r = -EIO;
    if (!r && kind == NONE && !q->count) irqs_off(d);
    for (uint32_t i = 0; !r && kind != EVENTFD && i < q->count; i++) { /* as if they had come */
        struct Slot *s = &d->slot[q->start + i];
        uint64_t fl = spin_lock(&d->lock);
        if (s->ev && (kind == NONE || yes[i])) eventfd_signal(s->ev);
        spin_unlock(&d->lock, fl);
    }
    if (!r && kind == EVENTFD && !d->kind) {
        if (q->index == MSIX && pci_msix_enable(d->pci) < 0) r = -EIO;
        else d->kind = (int)q->index;
    }
    for (uint32_t i = 0; !r && kind == EVENTFD && i < q->count; i++) {
        struct Slot *s = &d->slot[q->start + i];
        int vec = s->vec;
        if (f[i] && !vec && (vec = irq_alloc(came, s)) < 0) {
            r = -ENOSPC;
            break;
        }
        put_file(d, s, f[i]);
        if (f[i] && !s->vec) s->vec = vec, arm(d, s);
        if (!f[i] && s->vec) s->vec = 0, arm(d, s), irq_free(vec);
        f[i] = nullptr;
    }
    mutex_unlock(&lock);
    for (int i = 0; i < VECTORS; i++)
        if (f[i]) file_put(f[i]);
    return r;
}

/* ---- the device ---- */

static bool taken(PciDev *p)
{
    for (int i = 0; i < ndevs; i++)
        if (devs[i].pci == p) return devs[i].users;
    return false;
}
static bool reset(Dev *d) /* true also if there is no way to */
{
    return !pci_can_reset(d->pci, taken) || pci_reset(d->pci, taken);
}
static long start(Dev *d)
{
    PciDev *p = d->pci;
    for (int i = 0; i < 6; i++)
        if (!p->bar[i].io && p->bar[i].size && boot->fb_format != FB_NONE && boot->fb_phys >= p->bar[i].base && boot->fb_phys - p->bar[i].base < p->bar[i].size) {
            kprintf("vfio: the screen is on %02x:%02x.%u, which is a program's from here on: nothing more comes there\n", p->bus, p->dev, p->fn);
            fbcon_lose(), udelay(1000);
        }
    d->was = pci_r16(p, COMMAND);
    pci_quiet(p);
    if (!reset(d)) {
        kprintf("vfio: %02x:%02x.%u did not come back from a reset\n", p->bus, p->dev, p->fn);
        return -EIO;
    }
    pci_w16(p, COMMAND, (uint16_t)((d->was & ~MASTER) | MEMORY | NO_INTX));
    return 0;
}
static void let_go(Dev *d) /* (lock) */
{
    if (d->users || d->open || !d->box) return;
    if (!--d->box->refs) kfree(d->box);
    d->box = nullptr;
}
static void dev_close(File *f)
{
    Dev *d = f->priv;
    if (!d) return;
    mutex_lock(&lock);
    if (!--d->users) {
        pci_quiet(d->pci);
        irqs_off(d);
        if (!reset(d)) kprintf("vfio: %02x:%02x.%u did not come back from a reset\n", d->pci->bus, d->pci->dev, d->pci->fn);
        pci_w16(d->pci, COMMAND, d->was & ~MASTER);
        d->space = nullptr, atomic_fetch_sub(&inuse, 1);
        memset(d->how, 0, sizeof d->how);
        let_go(d);
    }
    mutex_unlock(&lock);
}
void vfio_gone(Space *s)
{
    if (!atomic_load(&inuse)) return;
    mutex_lock(&lock);
    for (int i = 0; i < ndevs; i++)
        if (devs[i].space == s) pci_quiet(devs[i].pci), devs[i].space = nullptr;
    mutex_unlock(&lock);
}

/* The device is its owner's, and an open file of it is no more than that in other hands, a child's for example: a device can do
   what a program can, and it knows the owner's memory. But an owner may want just that, a server that lets others work with the device: if it sends
   the file to a program through a socket, that one can map from it what the owner could, for as long as there is the owner. */
static bool mine(Dev *d) { return d->space == this_cpu()->cur->proc->space; }
static bool lent(File *f)
{
    Dev *d = f->priv;
    return mine(d) || (f->given && d->space);
}
static uint64_t region(Dev *d, uint64_t i, uint32_t *flags) /* its size */
{
    PciBar *b = i < 6 ? &d->pci->bar[i] : nullptr;
    uint64_t n = i == CONFIG ? d->pci->cap_pcie ? PAGE : 256 : b && !b->io && b->base ? b->size : 0; /* (firmware that has no room for it leaves it at 0) */
    if (flags) *flags = !n ? 0 : READ | WRITE | (b && n >= PAGE ? MMAP : 0);
    return n;
}
static bool as(Dev *d, uint64_t i, uint8_t how) /* it can be mapped so */
{
    mutex_lock(&lock);
    if (!d->how[i]) d->how[i] = how;
    bool yes = d->how[i] == how;
    mutex_unlock(&lock);
    return yes;
}
/* Of configuration space a program may change what does not concern where the device is and how it interrupts: whether it answers and reaches
   memory, and how it does the latter. The rest it can write to, and nothing comes of it. */
static void config_put(Dev *d, unsigned at, unsigned n, uint32_t v)
{
    PciDev *p = d->pci;
    unsigned c = p->cap_pcie;
    for (unsigned k = 0; k < n; k++, v >>= 8) {
        unsigned reg = (at + k) & ~1u, shift = (at + k & 1) * 8;
        uint16_t may = reg == COMMAND ? 0x147 : c && reg == c + 8 ? 0x7f1f : c && reg == c + 0x28 ? 0xffff : 0, bits = (uint16_t)(may & 0xff << shift);
        if (!bits) continue;
        uint16_t old = pci_r16(p, reg);
        if (reg == c + 8) old &= 0x7fff;
        pci_w16(p, reg, (uint16_t)((old & ~bits) | ((v & 0xff) << shift & bits)));
    }
}
static long dev_rw(File *f, uint64_t buf, uint64_t n, uint64_t off, bool write)
{
    Dev *d = f->priv;
    uint64_t i = off >> SHIFT, at = off & ((1ull << SHIFT) - 1), size = region(d, i, nullptr), done = 0;
    if (!mine(d)) return -EPERM;
    if (!size || at > size) return -EINVAL;
    n = MIN(n, size - at);
    if (i != CONFIG && !as(d, i, 1)) return -EBUSY;
    if (i != CONFIG && !d->bar[i]) {
        mutex_lock(&lock);
        if (!d->bar[i]) d->bar[i] = vm_map_mmio(d->pci->bar[i].base, size, PTE_UC);
        mutex_unlock(&lock);
    }
    volatile uint8_t *r = i == CONFIG ? d->pci->cfg : d->bar[i];
    while (done < n) { /* registers: each access as large as it can be, up to four bytes, and once */
        uint32_t v = 0, k = !(at & 3) && n - done >= 4 ? 4 : !(at & 1) && n - done >= 2 ? 2 : 1;
        if (write && copy_in(&v, buf + done, k)) return done ? (long)done : -EFAULT;
        if (write && i == CONFIG) mutex_lock(&lock), config_put(d, (unsigned)at, k, v), mutex_unlock(&lock);
        else if (write) k == 4 ? (void)(*(volatile uint32_t *)(r + at) = v) : k == 2 ? (void)(*(volatile uint16_t *)(r + at) = (uint16_t)v) : (void)(r[at] = (uint8_t)v);
        else v = k == 4 ? *(volatile uint32_t *)(r + at) : k == 2 ? *(volatile uint16_t *)(r + at) : r[at];
        if (!write && copy_out(buf + done, &v, k)) return done ? (long)done : -EFAULT;
        done += k, at += k;
    }
    return (long)done;
}
static long dev_read(File *f, uint64_t buf, uint64_t n, uint64_t off) { return dev_rw(f, buf, n, off, false); }
static long dev_write(File *f, uint64_t buf, uint64_t n, uint64_t off) { return dev_rw(f, buf, n, off, true); }
static long dev_map(File *f, uint64_t off, uint64_t len, bool, uint64_t *pa)
{
    Dev *d = f->priv;
    uint64_t i = off >> SHIFT, at = off & ((1ull << SHIFT) - 1);
    uint32_t flags;
    uint64_t size = region(d, i, &flags);
    if (!lent(f)) return -EPERM;
    if (!(flags & MMAP) || at >= size || len > size - at) return -EINVAL;
    if (!as(d, i, 1)) return -EBUSY;
    return *pa = d->pci->bar[i].base + at, 0;
}
static long bar_map(File *f, uint64_t off, uint64_t len, bool, uint64_t *pa)
{
    Dev *d = f->priv;
    uint64_t i = f->node->rdev & 7, size = d->pci->bar[i].size;
    if (!lent(f)) return -EPERM;
    if (off >= size || len > size - off) return -EINVAL;
    if (!as(d, i, 2)) return -EBUSY;
    return *pa = d->pci->bar[i].base + off, 0;
}
static long dev_ioctl(File *f, uint64_t cmd, uint64_t arg)
{
    Dev *d = f->priv;
    uint32_t a[8];
    long r = 0;
    switch ((uint32_t)cmd - BASE) {
    case 7: /* what it is */
        if (copy_in(a, arg, 16)) return -EFAULT;
        if (a[0] < 16) return -EINVAL;
        a[1] = 2 | pci_can_reset(d->pci, taken), a[2] = REGIONS, a[3] = IRQS;
        return copy_out(arg, a, 16);
    case 8: /* a region */
        if (copy_in(a, arg, 32)) return -EFAULT;
        if (a[0] < 32 || a[2] >= REGIONS) return -EINVAL;
        uint64_t v[2] = {region(d, a[2], &a[1]), (uint64_t)a[2] << SHIFT};
        a[3] = 0, memcpy(a + 4, v, 16);
        return copy_out(arg, a, 32);
    case 9: /* a kind of interrupt */
        if (copy_in(a, arg, 16)) return -EFAULT;
        if (a[0] < 16 || a[2] >= IRQS) return -EINVAL;
        a[3] = irq_count(d, a[2]), a[1] = a[3] ? 1 | 8 * (a[2] == MSI) : 0;
        return copy_out(arg, a, 16);
    case 10:
        if (copy_in(a, arg, 20)) return -EFAULT;
        if (a[0] < 20) return -EINVAL;
        if (!mine(d)) return -EPERM;
        return irqs_set(d, this_cpu()->cur->proc, &(IrqSet){a[0], a[1], a[2], a[3], a[4]}, arg + 20);
    case 11: /* reset: its interrupts and its command register are as before, and all else is as after power-on */
        if (!mine(d)) return -EPERM;
        mutex_lock(&lock);
        uint16_t was = pci_r16(d->pci, COMMAND);
        if (!pci_can_reset(d->pci, taken)) r = -EINVAL;
        else if (!pci_reset(d->pci, taken)) r = -EIO;
        else {
            pci_w16(d->pci, COMMAND, (was & ~MASTER) | MEMORY);
            if (d->kind == MSIX) pci_msix_enable(d->pci);
            for (int i = 0; d->kind && i < VECTORS; i++)
                if (d->slot[i].vec) arm(d, &d->slot[i]);
            pci_w16(d->pci, COMMAND, was);
        }
        mutex_unlock(&lock);
        return r;
    }
    return -ENOTTY;
}
static const FileOps dev_ops = {.seek = true, .read = dev_read, .write = dev_write, .ioctl = dev_ioctl, .map = dev_map, .close = dev_close};
const FileOps vfio_bar_ops = {.map = bar_map, .combine = true, .close = dev_close}; /* (it is one more file of the device) */

void vfio_given(File *f)
{
    if ((f->ops == &dev_ops || f->ops == &vfio_bar_ops) && mine(f->priv)) f->given = true;
}

/* ---- the container and the group ---- */

static long box_ioctl(File *f, uint64_t cmd, uint64_t arg)
{
    Box *b = f->priv;
    long r = -EINVAL;
    switch ((uint32_t)cmd - BASE) {
    case 0: return 0; /* the interface's version */
    case 1: return arg == NOIOMMU;
    case 2:
        mutex_lock(&lock);
        if (arg == NOIOMMU && b->refs > 1 && !b->ready) b->ready = true, r = 0;
        mutex_unlock(&lock);
        return r;
    }
    return -ENOTTY;
}
static void box_close(File *f)
{
    Box *b = f->priv;
    mutex_lock(&lock);
    if (b && !--b->refs) kfree(b);
    mutex_unlock(&lock);
}
const FileOps vfio_ops = {.ioctl = box_ioctl, .close = box_close};

static long device_file(Dev *d, uint64_t uname)
{
    Proc *p = this_cpu()->cur->proc;
    PciDev *c = d->pci;
    char name[24], want[24];
    long r = copy_str(want, uname, sizeof want);
    if (r < 0) return r;
    ksnprintf(name, sizeof name, "%04x:%02x:%02x.%x", c->seg, c->bus, c->dev, c->fn);
    if (strcmp(name, want)) return -ENODEV;
    File *f = file_new(&dev_ops, 2, nullptr);
    if (!f) return -ENOMEM;
    mutex_lock(&lock);
    r = !d->box || !d->box->ready ? -EINVAL : d->users && d->space != p->space ? -EBUSY : d->users ? 0 : start(d);
    if (!r) {
        if (!d->users++) d->space = p->space, atomic_fetch_add(&inuse, 1);
        f->priv = d;
    }
    mutex_unlock(&lock);
    if (r || (r = fd_install(p, f, true)) < 0) file_put(f);
    return r;
}
static long group_ioctl(File *f, uint64_t cmd, uint64_t arg)
{
    Dev *d = f->priv;
    uint32_t a[2];
    int fd;
    long r = 0;
    switch ((uint32_t)cmd - BASE) {
    case 3:
        if (copy_in(a, arg, 8)) return -EFAULT;
        if (a[0] < 8) return -EINVAL;
        a[1] = 1 | (d->box ? 2 : 0);
        return copy_out(arg, a, 8);
    case 4:
        if (copy_in(&fd, arg, 4)) return -EFAULT;
        File *b = fd_get(this_cpu()->cur->proc, (uint64_t)fd);
        if (!b) return -EBADF;
        mutex_lock(&lock);
        if (b->ops != &vfio_ops || d->box) r = -EINVAL;
        else d->box = b->priv, d->box->refs++;
        mutex_unlock(&lock);
        file_put(b);
        return r;
    case 5:
        mutex_lock(&lock);
        if (!d->box || d->users) r = d->box ? -EBUSY : -EINVAL;
        else {
            if (--d->box->refs == 1) d->box->ready = false; /* the last one takes the kind along */
            if (!d->box->refs) kfree(d->box);
            d->box = nullptr;
        }
        mutex_unlock(&lock);
        return r;
    case 6: return device_file(d, arg);
    }
    return -ENOTTY;
}
static void group_close(File *f)
{
    Dev *d = f->priv;
    if (!d) return;
    mutex_lock(&lock);
    d->open = false, let_go(d);
    mutex_unlock(&lock);
}
const FileOps vfio_group_ops = {.ioctl = group_ioctl, .close = group_close};

long vfio_open(File *f)
{
    if (f->ops == &vfio_ops) {
        if (!on) return -ENODEV;
        Box *b = kzalloc(sizeof *b);
        if (!b) return -ENOMEM;
        return b->refs = 1, f->priv = b, 0;
    }
    if (f->ops == &vfio_bar_ops) {
        Dev *d = &devs[f->node->rdev >> 3];
        mutex_lock(&lock);
        bool its = d->users && mine(d);
        if (its) d->users++, f->priv = d;
        mutex_unlock(&lock);
        return its ? 0 : -EPERM;
    }
    uint64_t i = (f->node->rdev & 0xff) | (f->node->rdev >> 12 & ~0xffull);
    if (i >= (uint64_t)ndevs) return -ENXIO;
    mutex_lock(&lock);
    bool free = !devs[i].open && !devs[i].box;
    if (free) devs[i].open = true, f->priv = &devs[i];
    mutex_unlock(&lock);
    return free ? 0 : -EBUSY;
}
