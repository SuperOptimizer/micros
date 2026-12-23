/* Devices driven by a program (kernel/vfio.c), in the machine that tests/vfio.sh makes: QEMU's teaching device, which counts factorials and
   copies memory; two sources of random numbers, of which only one knows how to reset itself; some memory on a card; and a card with 16 GiB. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include "../../include/vfio.h"
#include "lacks.h"

#define CHECK(x) ((x) ? (void)0 : (printf("vfio: line %d: %s (errno %d)\n", __LINE__, #x, errno), exit(1)))
#define FAILS(x, e) CHECK((errno = 0, (long)(x) == -1 && errno == (e)))

static int find(uint32_t vendor, uint32_t device, char (*at)[24], int max)
{
    DIR *d = opendir("/sys/bus/pci/devices");
    int n = 0;
    for (struct dirent *e; d && (e = readdir(d));)
        if (e->d_name[0] != '.' && vfio_sys(e->d_name, "vendor") == vendor && vfio_sys(e->d_name, "device") == device && n < max) snprintf(at[n++], 24, "%.20s", e->d_name);
    if (d) closedir(d);
    return n;
}
static int get(const char *at)
{
    const char *what;
    int fd = vfio_device(at, &what);
    if (fd < 0) printf("vfio: %s: %s\n", at, what);
    CHECK(fd >= 0);
    return fd;
}
static int irq(int dev, uint32_t kind, uint32_t which, int ev)
{
    VfioIrqSet s = {24, 0x24, kind, which, 1, {ev}};
    return ioctl(dev, VFIO_SET_IRQS, &s);
}
static uint64_t came(int ev, int ms)
{
    uint64_t n = 0;
    struct pollfd p = {.fd = ev, .events = POLLIN};
    if (poll(&p, 1, ms) == 1) CHECK(read(ev, &n, 8) == 8);
    return n;
}
static unsigned char *page(size_t n)
{
    unsigned char *p = mmap(0, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | 0x8000 /* MAP_POPULATE: there at once, for the device */, -1, 0);
    CHECK(p != MAP_FAILED);
    return p;
}

/* ---- edu: docs/specs/edu.rst ---- */

enum { ID = 0, NOT = 4 / 4, FACT = 8 / 4, STATUS = 0x20 / 4, CAUSE = 0x24 / 4, ACK = 0x64 / 4, SRC = 0x80 / 8, DST = 0x88 / 8, COUNT = 0x90 / 8, CMD = 0x98 / 8 };
static void copy(volatile uint32_t *r, uint64_t from, uint64_t to, uint64_t n, uint64_t how)
{
    volatile uint64_t *q = (volatile uint64_t *)r;
    q[SRC] = from, q[DST] = to, q[COUNT] = n, q[CMD] = how | 1;
}
static void refusals(const char *at)
{
    char path[64], to[64], name[32];
    snprintf(path, sizeof path, "/sys/bus/pci/devices/%s/iommu_group", at);
    long n = readlink(path, to, sizeof to - 1);
    CHECK(n > 0);
    to[n] = 0;
    snprintf(path, sizeof path, "/dev/vfio/noiommu-%.8s", strrchr(to, '/') + 1);
    int box = open("/dev/vfio/vfio", O_RDWR), group = open(path, O_RDWR);
    CHECK(box >= 0 && group >= 0);
    CHECK(ioctl(box, VFIO_API) == 0 && ioctl(box, VFIO_CHECK, 8) == 1 && ioctl(box, VFIO_CHECK, 1) == 0);
    FAILS(open(path, O_RDWR), EBUSY);
    FAILS(ioctl(box, VFIO_SET_IOMMU, 8), EINVAL); /* nothing in it */
    FAILS(ioctl(group, VFIO_GROUP_DEVICE, at), EINVAL);
    FAILS(ioctl(group, VFIO_GROUP_SET, &group), EINVAL);
    uint32_t st[2] = {8, 0};
    CHECK(!ioctl(group, VFIO_GROUP_STATUS, st) && st[1] == 1);
    CHECK(!ioctl(group, VFIO_GROUP_SET, &box) && !ioctl(group, VFIO_GROUP_STATUS, st) && st[1] == 3);
    FAILS(ioctl(box, VFIO_SET_IOMMU, 1), EINVAL); /* there is no I/O MMU */
    FAILS(ioctl(group, VFIO_GROUP_DEVICE, at), EINVAL);
    CHECK(!ioctl(box, VFIO_SET_IOMMU, 8));
    snprintf(name, sizeof name, "%s", at), name[strlen(name) - 1] ^= 1;
    FAILS(ioctl(group, VFIO_GROUP_DEVICE, name), ENODEV);
    int dev = ioctl(group, VFIO_GROUP_DEVICE, at);
    CHECK(dev >= 0);
    FAILS(ioctl(group, VFIO_GROUP_UNSET), EBUSY);
    close(box), close(group);
    FAILS(open(path, O_RDWR), EBUSY); /* the device keeps both */
    close(dev);
    CHECK((group = open(path, O_RDWR)) >= 0);
    close(group);
}
static void edu(const char *at)
{
    uint64_t size;
    int dev = get(at), ev = eventfd(0, 0);
    VfioInfo info = {.argsz = sizeof info};
    CHECK(!ioctl(dev, VFIO_INFO, &info) && (info.flags & 3) == 2 && info.regions == 9 && info.irqs == 5); /* a PCI device that nothing resets */
    FAILS(ioctl(dev, VFIO_RESET), EINVAL);
    volatile uint32_t *r = vfio_map(dev, 0, &size);
    CHECK(r && size == 1 << 20 && (r[ID] & 0xffff) == 0xed);
    r[NOT] = 0x12345678;
    CHECK(r[NOT] == ~0x12345678u);
    uint32_t v = 0;
    CHECK(pread(dev, &v, 4, 4) == 4 && v == ~0x12345678u); /* the same without a mapping */
    v = 5;
    CHECK(pwrite(dev, &v, 4, 4) == 4 && r[NOT] == ~5u);
    CHECK(pread(dev, &v, 4, 1 << 20) == 0);
    FAILS(pread(dev, &v, 4, (1 << 20) + 4), EINVAL);
    FAILS(pread(dev, &v, 4, 1ll << 40), EINVAL); /* there is no BAR1 */

    /* what of its configuration a program can change */
    CHECK(!vfio_config(dev, 0, 4, &v, 0) && v == 0x11e81234);
    uint32_t bar, w;
    CHECK(!vfio_config(dev, 0x10, 4, &bar, 0) && bar);
    w = 0xffffffff;
    CHECK(!vfio_config(dev, 0x10, 4, &w, 1) && !vfio_config(dev, 0x10, 4, &w, 0) && w == bar && (r[ID] & 0xffff) == 0xed);
    CHECK(!vfio_config(dev, 4, 2, &w, 0) && (w & 6) == 2); /* it answers, and does not reach memory yet */

    /* a mapping goes as it came */
    char *p = (char *)r;
    FAILS(munmap(p, 4096), EINVAL);
    FAILS(munmap(p + 4096, size), EINVAL);
    FAILS(mprotect(p, size, PROT_READ), EINVAL);
    FAILS(mmap(p + 4096, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0), EINVAL);
    FAILS(mremap(p, size, 2 * size, MREMAP_MAYMOVE), EINVAL);
    FAILS(mmap(0, 4096, PROT_READ, MAP_PRIVATE, dev, 0), EINVAL);
    FAILS(mmap(0, 4096, PROT_READ | PROT_EXEC, MAP_SHARED, dev, 0), EINVAL);
    FAILS(mmap(0, 2 * size, PROT_READ, MAP_SHARED, dev, 0), EINVAL);
    CHECK((r[ID] & 0xffff) == 0xed);
    unsigned char *anon = page(3 * 4096); /* in place of other memory, and other memory in place of it */
    volatile uint32_t *r2 = mmap(anon + 4096, 4096, PROT_READ, MAP_SHARED | MAP_FIXED, dev, 0);
    CHECK((void *)r2 == anon + 4096 && (r2[ID] & 0xffff) == 0xed);
    CHECK(mmap(anon + 4096, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == anon + 4096 && !anon[4096] && !munmap(anon, 3 * 4096));

    /* an interrupt when the factorial is there */
    CHECK(ev >= 0);
    VfioIrq q = {.argsz = sizeof q, .index = VFIO_MSI};
    CHECK(!ioctl(dev, VFIO_IRQ, &q) && q.count == 1);
    FAILS(irq(dev, VFIO_MSIX, 0, ev), EINVAL);
    FAILS(irq(dev, VFIO_MSI, 1, ev), EINVAL);
    FAILS(irq(dev, VFIO_MSI, 0, dev), EBADF);
    CHECK(!irq(dev, VFIO_MSI, 0, ev) && !vfio_master(dev)); /* (an interrupt is a write to memory, as far as the device knows) */
    r[STATUS] = 0x80, r[FACT] = 10;
    CHECK(came(ev, 5000) == 1 && r[FACT] == 3628800 && r[CAUSE] == 1);
    r[ACK] = 1, r[STATUS] = 0;

    /* memory to the device, and back to another place */
    unsigned char *m = page(2 << 20);
    for (int i = 0; i < 4096; i++) m[i] = (unsigned char)(i * 7 + (i >> 8)), m[i + 8192] = 0;
    CHECK(vfio_phys(m) && vfio_phys(m + 100) == vfio_phys(m) + 100 && !vfio_phys((char *)16));
    copy(r, vfio_phys(m), 0x40000, 4096, 4);
    CHECK(came(ev, 5000) == 1 && r[CAUSE] == 0x100);
    r[ACK] = 0x100;
    CHECK(!m[8192 + 1]);
    copy(r, 0x40000, vfio_phys(m + 8192), 4096, 6);
    CHECK(came(ev, 5000) == 1 && !memcmp(m, m + 8192, 4096));
    r[ACK] = 0x100;
    CHECK(!irq(dev, VFIO_MSI, 0, -1));
    r[STATUS] = 0x80, r[FACT] = 3;
    CHECK(!came(ev, 300) && r[FACT] == 6);
    r[ACK] = 1;

    /* a child has the open file, but neither the mapping nor the device */
    pid_t c = fork();
    if (!c) {
        CHECK(vfio_config(dev, 0, 4, &v, 0) && errno == EPERM);
        CHECK(vfio_config(dev, 4, 2, &v, 1) && errno == EPERM);
        FAILS(mmap(0, 4096, PROT_READ, MAP_SHARED, dev, 0), EPERM);
        FAILS(ioctl(dev, VFIO_RESET), EPERM);
        signal(SIGSEGV, SIG_DFL);
        _exit((int)r[ID] & 1);
    }
    int st;
    CHECK(waitpid(c, &st, 0) == c && WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV);
    CHECK((r[ID] & 0xffff) == 0xed);
    close(dev), close(ev);
    CHECK((r[ID] & 0xffff) == 0xed); /* a mapping is as good as an open file */
    CHECK(!munmap((void *)r, size));
    printf("vfio: edu: registers, a factorial, memory both ways, by interrupt\n");
}
/* A program is killed right after it told the device to write to its memory, and another still has the device open. The write is due when that memory is
   somebody else's already. */
static void orphan(const char *at)
{
    enum { MARK = 0x5a };
    int fds[2], hold[2], st;
    CHECK(!pipe(fds) && !pipe(hold));
    pid_t c = fork();
    if (!c) {
        int dev = get(at);
        volatile uint32_t *r = vfio_map(dev, 0, 0);
        unsigned char *m = page(64 << 12);
        memset(m, MARK, 64 << 12);
        CHECK(!madvise(m, 64 << 12, 10 /* MADV_DONTFORK */)); /* what a device knows the place of is not to be shared by a fork */
        CHECK(r && !vfio_master(dev));
        copy(r, vfio_phys(m), 0x40000, 4096, 0);
        while (((volatile uint64_t *)r)[CMD] & 1) usleep(1000);
        pid_t g = fork();
        if (!g) {
            char x;
            close(fds[0]), close(fds[1]), close(hold[1]);
            _exit((int)read(hold[0], &x, 1)); /* has it open until the first of us is done with this */
        }
        uint64_t to = vfio_phys(m);
        copy(r, 0x40000, to, 4096, 2);
        CHECK(write(fds[1], &to, 8) == 8);
        kill(getpid(), SIGKILL);
    }
    /* the page it is to write to, found again in our own memory well before that is due (it takes a tenth of a second) */
    uint64_t was, map[256];
    unsigned char *m = 0;
    int pm = open("/proc/self/pagemap", O_RDONLY);
    CHECK(read(fds[0], &was, 8) == 8 && waitpid(c, &st, 0) == c && WTERMSIG(st) == SIGKILL);
    for (int i = 0; i < 512 && !m; i++) {
        unsigned char *a = mmap(0, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        CHECK(a != MAP_FAILED);
        for (int k = 0; k < 256; k++) syscall(149 /* mlock */, a + 4096 * k, 4096l); /* a page at a time: it may lie by itself */
        CHECK(pread(pm, map, sizeof map, (off_t)((uintptr_t)a / 4096 * 8)) == sizeof map);
        for (int k = 0; k < 256; k++)
            if ((map[k] & ((1ull << 55) - 1)) == was / 4096) m = a + 4096 * k;
    }
    CHECK(m && !m[0]);
    usleep(500000);
    if (m[0]) printf("vfio: a device wrote to memory that is not its owner's any more\n"), exit(1);
    close(pm);
    const char *what;
    CHECK(vfio_device(at, &what) == -1 && errno == EBUSY);
    close(hold[0]), close(hold[1]), close(fds[0]), close(fds[1]);
    for (int i = 0; (st = vfio_device(at, &what)) < 0; i++) CHECK(i < 500 && !usleep(10000));
    close(st);
    printf("vfio: edu: its owner died, and it reached no memory after that\n");
}

/* ---- virtio-rng, by the book (virtio 1.2: 4.1, 5.4) ---- */

typedef volatile struct {
    uint32_t feature_sel, feature, driver_sel, driver;
    uint16_t msix, queues;
    uint8_t status, generation;
    uint16_t sel, size, vector, enable, off;
    uint64_t desc, avail, used;
} Common;
static void rng(const char *at, int resets_itself)
{
    int dev = get(at), ev[2] = {eventfd(0, 0), eventfd(0, 0)};
    uint32_t v, bar = 0, common = 0, notify = 0, times = 0, pcie = 0;
    uint64_t size;
    VfioInfo info = {.argsz = sizeof info};
    CHECK(!ioctl(dev, VFIO_INFO, &info) && (info.flags & 3) == 3);
    CHECK(!vfio_config(dev, 0x34, 1, &v, 0));
    for (uint32_t p = v, k; p; p = k >> 8 & 0xff) {
        uint32_t off, b;
        CHECK(!vfio_config(dev, p, 4, &k, 0));
        if ((k & 0xff) == 0x10) pcie = p;
        if ((k & 0xff) != 9) continue;
        CHECK(!vfio_config(dev, p + 4, 4, &b, 0) && !vfio_config(dev, p + 8, 4, &off, 0));
        if (k >> 24 == 1) bar = b & 0xff, common = off;
        if (k >> 24 == 2) notify = off, vfio_config(dev, p + 16, 4, &times, 0);
    }
    CHECK(pcie && notify && !vfio_config(dev, pcie + 4, 4, &v, 0) && (v >> 28 & 1) == (uint32_t)resets_itself);
    volatile char *b = vfio_map(dev, (int)bar, &size);
    CHECK(b);
    Common *c = (Common *)(b + common);
    unsigned char *m = page(1 << 20);
    for (int round = 0; round < 3; round++) { /* the second after a reset; the third after one while its interrupts are set up */
        CHECK(c->status == 0);
        if (round < 2) CHECK(!irq(dev, VFIO_MSIX, 0, ev[0]) && !irq(dev, VFIO_MSIX, 1, ev[1]));
        CHECK(!vfio_master(dev));
        memset(m, 0, 1 << 20);
        c->status = 1, c->status = 3;
        c->driver_sel = 0, c->driver = 0, c->driver_sel = 1, c->driver = 1; /* version 1, and nothing else */
        c->status = 11;
        CHECK(c->status == 11);
        c->sel = 0, c->size = 8, c->vector = 1, c->desc = vfio_phys(m), c->avail = vfio_phys(m + 4096), c->used = vfio_phys(m + 8192);
        CHECK(c->vector == 1);
        c->enable = 1, c->status = 15;
        volatile uint64_t *d = (volatile uint64_t *)m;
        volatile uint16_t *avail = (volatile uint16_t *)(m + 4096);
        volatile uint32_t *used = (volatile uint32_t *)(m + 8192);
        d[0] = vfio_phys(m + 65536), d[1] = 4096 | 2ull << 32; /* 4096 bytes that it writes */
        avail[2] = 0;
        __sync_synchronize();
        avail[1] = 1;
        __sync_synchronize();
        *(volatile uint16_t *)(b + notify + c->off * times) = 0;
        CHECK(came(ev[1], 5000) == 1 && used[0] >> 16 == 1 && used[2] > 0 && used[2] <= 4096 && !came(ev[0], 0));
        int some = 0;
        for (uint32_t i = 0; i < used[2]; i++) some += m[65536 + i] != 0;
        CHECK(some > (int)used[2] / 2 && !m[65536 + 4096]);
        if (round == 0) CHECK(!irq(dev, VFIO_MSIX, 0, -1) && !ioctl(dev, VFIO_SET_IRQS, &(VfioIrqSet){20, 0x21, VFIO_MSIX, 0, 0, {0}}));
        CHECK(!ioctl(dev, VFIO_RESET));
    }
    close(dev);
    CHECK(!munmap((void *)b, size));
    munmap(m, 1 << 20), close(ev[0]), close(ev[1]);
    printf("vfio: random numbers from %s, which %s\n", at, resets_itself ? "resets itself" : "the bridge above it resets");
}

/* A server has the device, and gives its files to a program that it did not start: that one can map a card's memory, and nothing else, while the server lives. */
static void lent(const char *at)
{
    int s[2], fd[2], st;
    char wc[80], b = 0;
    snprintf(wc, sizeof wc, "/sys/bus/pci/devices/%s/resource2_wc", at);
    struct iovec v = {&b, 1};
    union { struct cmsghdr h; char room[CMSG_SPACE(sizeof fd)]; } c = {.h = {CMSG_LEN(sizeof fd), SOL_SOCKET, SCM_RIGHTS}};
    struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = &c, .msg_controllen = sizeof c};
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, s));
    pid_t server = fork();
    if (!server) {
        fd[0] = get(at), fd[1] = open(wc, O_RDWR);
        volatile uint32_t *p = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd[1], 1 << 20);
        CHECK(p != MAP_FAILED);
        p[7] = 123, __sync_synchronize();
        memcpy(CMSG_DATA(&c.h), fd, sizeof fd);
        close(s[0]);
        CHECK(sendmsg(s[1], &m, 0) == 1 && read(s[1], &b, 1) == 1 && p[8] == 456);
        _exit(0);
    }
    close(s[1]);
    CHECK(recvmsg(s[0], &m, 0) == 1);
    memcpy(fd, CMSG_DATA(&c.h), sizeof fd);
    volatile uint32_t *p = mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd[1], 1 << 20);
    uint32_t w;
    CHECK(p != MAP_FAILED && p[7] == 123);
    p[8] = 456, __sync_synchronize();
    FAILS(mmap(0, 4096, PROT_READ, MAP_SHARED, fd[0], 2ll << 40), EBUSY); /* (it is mapped the other way) */
    CHECK(vfio_config(fd[0], 0, 4, &w, 0) && errno == EPERM);
    FAILS(ioctl(fd[0], VFIO_RESET), EPERM);
    FAILS(open(wc, O_RDWR), EPERM);
    CHECK(write(s[0], &b, 1) == 1 && waitpid(server, &st, 0) == server && !st);
    FAILS(mmap(0, 4096, PROT_READ, MAP_SHARED, fd[1], 0), EPERM);
    const char *what;
    CHECK(vfio_device(at, &what) < 0); /* nobody else gets it before all of this has gone */
    close(fd[0]), close(fd[1]), close(s[0]);
    CHECK(vfio_device(at, &what) < 0 && !munmap((void *)p, 8192));
    close(get(at));
}

int main(void)
{
    char at[4][24];
    if (access("/dev/vfio/vfio", F_OK)) return printf("vfio: programs have no devices here\n"), 0;
    CHECK(find(0x1234, 0x11e8, at, 4) == 1);
    refusals(at[0]);
    edu(at[0]);
    orphan(at[0]);
    edu(at[0]);
    int n = find(0x1af4, 0x1044, at, 4);
    CHECK(n == 2);
    rng(at[0], 1), rng(at[1], 0), rng(at[0], 1);

    /* memory on a card, some of it from the middle of a large page; and it is the same after everything was unmapped */
    uint64_t size;
    CHECK(find(0x1af4, 0x1110, at, 4) == 1);
    int dev = get(at[0]);
    volatile uint32_t *p = vfio_map(dev, 2, &size), *q;
    CHECK(p && size == 64 << 20);
    for (size_t i = 0; i < size / 4; i += 1024) p[i] = (uint32_t)i * 2654435761u;
    q = mmap(0, 5 << 20, PROT_READ, MAP_SHARED, dev, (2ll << 40) + (3 << 20) + 4096);
    CHECK(q != MAP_FAILED && q[0] == ((3 << 20) + 4096) / 4 * 2654435761u && q[(4 << 20) / 4] == ((7 << 20) + 4096) / 4 * 2654435761u);
    CHECK(!munmap((void *)p, size) && (p = vfio_map(dev, 2, 0)));
    for (size_t i = 0; i < size / 4; i += 1024) CHECK(p[i] == (uint32_t)i * 2654435761u);
    CHECK(write(open("/tmp/card", O_CREAT | O_RDWR, 0600), (void *)(p + 1024), 4096) == 4096); /* as any memory, for a system call */
    uint32_t w;
    CHECK(pread(open("/tmp/card", O_RDONLY), &w, 4, 0) == 4 && w == p[1024]);
    /* the same memory with writes combined: only for the one that has the device, and not both ways at a time */
    char wc[80], b0[80];
    snprintf(wc, sizeof wc, "/sys/bus/pci/devices/%s/resource2_wc", at[0]), snprintf(b0, sizeof b0, "/sys/bus/pci/devices/%s/resource0_wc", at[0]);
    int f = open(wc, O_RDWR), child;
    CHECK(f >= 0 && access(b0, F_OK)); /* (registers have no such file) */
    FAILS(mmap(0, 4096, PROT_READ, MAP_SHARED, f, 0), EBUSY);
    close(f), close(dev);
    CHECK(!munmap((void *)p, size) && !munmap((void *)q, 5 << 20));
    FAILS(open(wc, O_RDWR), EPERM);
    dev = get(at[0]), f = open(wc, O_RDWR);
    CHECK(f >= 0 && (p = mmap(0, size, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0)) != MAP_FAILED);
    FAILS(mmap(0, 4096, PROT_READ, MAP_SHARED, dev, 2ll << 40), EBUSY);
    FAILS(pread(dev, &w, 4, 2ll << 40), EBUSY);
    FAILS(mmap(0, 4096, PROT_READ, MAP_SHARED, f, (off_t)size), EINVAL);
    FAILS(mmap(0, 8192, PROT_READ, MAP_SHARED, f, (off_t)size - 4096), EINVAL);
    FAILS(mmap(0, 4096, PROT_READ, MAP_PRIVATE, f, 0), EINVAL);
    FAILS(read(f, &w, 4), EINVAL);
    q = mmap((void *)0x2000000000, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED_NOREPLACE, f, 5 << 20); /* a part of it once more, where it is wanted */
    CHECK(q == (void *)0x2000000000);
    for (size_t i = 0; i < size / 4; i += 1021) CHECK(i % 1024 || p[i] == (uint32_t)i * 2654435761u), p[i] = (uint32_t)i * 40503u;
    __sync_synchronize();
    for (size_t i = 0; i < size / 4; i += 1021) CHECK(p[i] == (uint32_t)i * 40503u);
    q[3] = 77, __sync_synchronize();
    CHECK(p[(5 << 20) / 4 + 3] == 77);
    if (!(child = fork())) _exit(open(wc, O_RDWR) >= 0 || errno != EPERM || mmap(0, 4096, PROT_READ, MAP_SHARED, f, 0) != MAP_FAILED || errno != EPERM);
    int st = -1;
    CHECK(waitpid(child, &st, 0) == child && !st);
    close(dev), close(f); /* and the mappings, and with them the device, go with the program */

    CHECK(find(0x1af4, 0x1110, at, 4) == 1);
    CHECK(!munmap((void *)p, size) && !munmap((void *)q, 4096));
    lent(at[0]);

    CHECK(find(0x1b36, 5, at, 4) == 1); /* 16 GiB, more than the machine has memory; nothing is behind them */
    dev = get(at[0]);
    CHECK((p = vfio_map(dev, 2, &size)) && size == 16ull << 30 && p[size / 4 - 1] == p[0]);
    CHECK(!munmap((void *)p, size));
    printf("vfio: a card's memory, 64 MiB and 16 GiB\nvfio: ok\n");
    return 0;
}
