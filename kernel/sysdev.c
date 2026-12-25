/* What devices there are, for programs: a directory for each in /sys/devices, by where it hangs, with files that say what it is, and links to it by its
   kind (/sys/class, /sys/bus), and its number (/sys/dev). It is laid out as Linux does it, as far as udev and those who ask it look: disks and
   partitions, network cards, terminals, the small ones in memory, and the processors.

   When something comes, goes or gets another name, whoever listens hears so ("uevents", netlink.c); and who writes a word to a device's file
   `uevent` has it said again, which is how udev learns of what was there before it. */
#include "fs.h"
#include "input.h"

enum { DIR = S_IFDIR | 0755, SAID = 512, WHERE = 160 };
typedef struct Dev {
    struct Dev *next;
    int id;
    uint64_t rdev; /* its file's number, or 0 */
    bool blk;
    char path[WHERE] /* from /sys on */, sub[16], env[SAID]; /* what its file says: lines */
} Dev;
static Dev *devs;
static Mutex listed; /* them. After `tree` */
static Node *root;
static atomic_ulong seqnum;

/* ---- the tree (`tree` held, but at the start) ---- */

static Node *has(Node *dir, const char *name)
{
    Ent *e = dir ? ent_find(dir, name, strlen(name)) : nullptr;
    return e ? e->node : nullptr;
}
static Node *put(Node *dir, const char *name, uint32_t mode) /* or what is there; null: no memory */
{
    Node *n = has(dir, name);
    if (n || !dir) return n;
    n = node_new(mode, nullptr);
    Ent *e = n ? ent_new(name, strlen(name)) : nullptr;
    if (e) n->uid = n->gid = 0, ent_attach(dir, e, n);
    if (n) node_put(n); /* (the tree has its own reference) */
    return e ? n : nullptr;
}
static Node *walk(const char *path, bool make) /* from /sys on */
{
    Node *n = root;
    char name[NAME_MAX + 1];
    while (n && *path) {
        size_t l = 0;
        while (*path == '/') path++;
        while (path[l] && path[l] != '/' && l < sizeof name - 1) name[l] = path[l], l++;
        name[l] = 0, path += l;
        if (l) n = make ? put(n, name, DIR) : has(n, name);
    }
    return n;
}
static void drop(Node *dir, const char *name) /* and all that is under it */
{
    Ent *e = dir ? ent_find(dir, name, strlen(name)) : nullptr;
    if (!e) return;
    if (TYPE(e->node) == S_IFDIR)
        while (e->node->ents) {
            char below[NAME_MAX + 1];
            memcpy(below, e->node->ents->name, e->node->ents->len), below[e->node->ents->len] = 0;
            drop(e->node, below);
        }
    ent_remove(dir, e);
}
static char *copy(const char *s)
{
    char *t = kmalloc(strlen(s) + 1);
    return t ? memcpy(t, s, strlen(s) + 1) : nullptr;
}
static void text(Node *dir, const char *name, const char *t)
{
    Node *n = put(dir, name, S_IFREG | 0444);
    if (!n) return;
    kfree(n->link);
    n->made = SYS_TEXT, n->link = copy(t), n->size = PAGE;
}
[[gnu::format(printf, 3, 4)]] static void textf(Node *dir, const char *name, const char *fmt, ...)
{
    char t[192];
    va_list ap;
    va_start(ap, fmt);
    kvsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    text(dir, name, t);
}
static void link(const char *in, const char *name, const char *to) /* both from /sys on; it leads there from where it is, by its steps up */
{
    char t[2 * WHERE];
    size_t n = 0;
    Node *l = put(walk(in, true), name, S_IFLNK | 0777);
    if (!l) return;
    for (const char *s = in; *s; s++)
        if (*s == '/') n += (size_t)ksnprintf(t + n, sizeof t - n, "../");
    ksnprintf(t + n, sizeof t - n, "%s", to + 1);
    kfree(l->link), l->link = copy(t), l->size = l->link ? strlen(t) : 0;
}
static const char *last(const char *path) /* its last name */
{
    const char *at = path;
    for (; *path; path++)
        if (*path == '/') at = path + 1;
    return at;
}

/* ---- a device ---- */

static void number(char *to, size_t cap, uint64_t rdev) { ksnprintf(to, cap, "%u:%u", (unsigned)(rdev >> 8 & 0xfff), (unsigned)((rdev & 0xff) | (rdev >> 12 & 0xfff00))); }
static bool a_bus(const char *sub) { return !strcmp(sub, "pci") || !strcmp(sub, "platform"); } /* not a class */
static void links(const Dev *d, bool gone) /* the ways to it from elsewhere */
{
    char n[24], in[64];
    const char *name = last(d->path);
    bool bus = a_bus(d->sub);
    ksnprintf(in, sizeof in, bus ? "/bus/%s/devices" : "/class/%s", d->sub);
    gone ? drop(walk(in, false), name) : link(in, name, d->path);
    if (d->blk && gone) drop(walk("/block", false), name);
    else if (d->blk && !has(walk(d->path, false), "partition")) link("/block", name, d->path); /* disks only */
    if (!d->rdev) return;
    number(n, sizeof n, d->rdev);
    const char *by = d->blk ? "/dev/block" : "/dev/char";
    gone ? drop(walk(by, false), n) : link(by, n, d->path);
}
[[gnu::format(printf, 5, 6)]] static Node *device(const char *path, const char *sub, uint64_t rdev, bool blk, const char *env, ...)
{
    static int id;
    char n[24], up[WHERE];
    Dev *d = kzalloc(sizeof *d);
    Node *dir = d ? walk(path, true) : nullptr, *u;
    if (!dir) return kfree(d), nullptr;
    ksnprintf(d->path, sizeof d->path, "%s", path), ksnprintf(d->sub, sizeof d->sub, "%s", sub);
    d->rdev = rdev, d->blk = blk, d->id = ++id;
    size_t at = 0;
    if (rdev) {
        at = (size_t)ksnprintf(d->env, sizeof d->env, "MAJOR=%u\nMINOR=%u\nDEVNAME=%s%s\n", (unsigned)(rdev >> 8 & 0xfff), (unsigned)((rdev & 0xff) | (rdev >> 12 & 0xfff00)), rdev == RENDER_RDEV ? "dri/" : rdev >> 8 == INPUT_MAJOR ? "input/" : "", last(path));
        number(n, sizeof n, rdev), textf(dir, "dev", "%s\n", n);
    }
    va_list ap;
    va_start(ap, env);
    kvsnprintf(d->env + at, sizeof d->env - at, env, ap);
    va_end(ap);
    if ((u = put(dir, "uevent", S_IFREG | 0644))) u->made = SYS_UEVENT, u->rdev = (uint64_t)d->id, u->size = PAGE;
    if (*sub) {
        ksnprintf(up, sizeof up, a_bus(sub) ? "/bus/%s" : "/class/%s", sub);
        walk(up, true), link(path, "subsystem", up), links(d, false);
    }
    /* What it is a part of: the next directory up that is a device itself. */
    ksnprintf(up, sizeof up, "%s", path);
    for (char *s; (s = (char *)last(up)) > up + 1;) {
        s[-1] = 0;
        if (has(walk(up, false), "uevent")) {
            if (*sub && !a_bus(sub) && !blk) link(path, "device", up);
            else if (blk && !has(walk(up, false), "queue")) link(path, "device", up); /* (not from a partition to its disk) */
            break;
        }
    }
    mutex_lock(&listed);
    Dev **p = &devs;
    while (*p) p = &(*p)->next;
    *p = d;
    mutex_unlock(&listed);
    return dir;
}
static Dev *find(int id, const char *path) /* (listed) */
{
    Dev *d = devs;
    while (d && !(path ? !strcmp(d->path, path) : d->id == id)) d = d->next;
    return d;
}
/* It is said to have come, gone, changed: to everybody who listens. more: other lines. */
static void event(const Dev *d, const char *what, const char *more)
{
    char *t = kmalloc(2048);
    if (!t) return;
    size_t n = (size_t)ksnprintf(t, 2048, "%s@%s\nACTION=%s\nDEVPATH=%s\nSUBSYSTEM=%s\n%s%sSEQNUM=%lu\n", what, d->path, what, d->path, d->sub, more, d->env, atomic_fetch_add(&seqnum, 1) + 1);
    for (size_t i = 0; i < n; i++)
        if (t[i] == '\n') t[i] = 0;
    netlink_uevent(t, n);
    kfree(t);
}
long sys_write(const Node *n, const char *t) /* "add", or "add UUID KEY=VALUE...": as it is said, and by whom */
{
    static const char *const words[] = {"add", "remove", "change", "move", "online", "offline", "bind", "unbind"};
    char word[16], more[256];
    size_t l = 0, at;
    while (t[l] >= 'a' && t[l] <= 'z' && l < sizeof word - 1) word[l] = t[l], l++;
    word[l] = 0;
    bool known = false;
    for (unsigned i = 0; i < countof(words); i++) known |= !strcmp(word, words[i]);
    if (!known || n->made != SYS_UEVENT) return -EINVAL;
    while (t[l] == ' ') l++;
    at = (size_t)ksnprintf(more, sizeof more, "SYNTH_UUID=");
    if (!t[l] || t[l] == '\n') more[at++] = '0';
    for (; t[l] && t[l] != '\n' && at < sizeof more - 16; l++)
        if (t[l] != ' ') more[at++] = t[l];
        else at += (size_t)ksnprintf(more + at, sizeof more - at, "\nSYNTH_ARG_");
    more[at++] = '\n', more[at] = 0;
    Dev *d = kmalloc(sizeof *d), *is;
    if (!d) return -ENOMEM;
    mutex_lock(&listed);
    if ((is = find((int)n->rdev, nullptr))) *d = *is;
    mutex_unlock(&listed);
    if (is) event(d, word, more);
    kfree(d);
    return is ? 0 : -ENODEV;
}

/* ---- PCI ---- */

const char *pci_path(PciDev *d, char *to, size_t cap) /* from /sys on: behind which bridge, and that behind which */
{
    char up[WHERE];
    PciDev *b = pci_devs;
    while (b && !(b->seg == d->seg && b->header == 1 && b != d && b->bus < d->bus && pci_r8(b, 0x19) == d->bus)) b = b->next;
    if (b) pci_path(b, up, sizeof up);
    else ksnprintf(up, sizeof up, "/devices/pci%04x:%02x", d->seg, d->bus);
    ksnprintf(to, cap, "%s/%04x:%02x:%02x.%x", up, d->seg, d->bus, d->dev, d->fn);
    return to;
}
static void pci_one(PciDev *d)
{
    char path[WHERE], t[WHERE];
    uint32_t class = (uint32_t)d->class << 16 | (uint32_t)d->subclass << 8 | d->progif, sv = d->header ? 0 : pci_r16(d, 0x2c), sd = d->header ? 0 : pci_r16(d, 0x2e);
    const char *driver = d->driver;
    char kind[96];
    pci_path(d, path, sizeof path);
    ksnprintf(kind, sizeof kind, "pci:v%08Xd%08Xsv%08Xsd%08Xbc%02Xsc%02Xi%02X", d->vendor, d->device, sv, sd, d->class, d->subclass, d->progif);
    ksnprintf(t, sizeof t, "/devices/pci%04x:%02x", d->seg, d->bus);
    if (!strncmp(path, t, strlen(t)) && !has(walk(t, false), "uevent")) device(t, "", 0, false, "%s", "");
    Node *dir = device(path, "pci", 0, false, "%s%s%sPCI_CLASS=%X\nPCI_ID=%04X:%04X\nPCI_SUBSYS_ID=%04X:%04X\nPCI_SLOT_NAME=%s\nMODALIAS=%s\n", driver ? "DRIVER=" : "", driver ? driver : "", driver ? "\n" : "", class,
                       d->vendor, d->device, sv, sd, last(path), kind);
    if (!dir) return;
    textf(dir, "vendor", "0x%04x\n", d->vendor), textf(dir, "device", "0x%04x\n", d->device), textf(dir, "class", "0x%06x\n", class), textf(dir, "revision", "0x%02x\n", d->rev);
    textf(dir, "subsystem_vendor", "0x%04x\n", sv), textf(dir, "subsystem_device", "0x%04x\n", sd), textf(dir, "modalias", "%s\n", kind);
    textf(dir, "enable", "%d\n", driver != nullptr), textf(dir, "irq", "0\n"), textf(dir, "numa_node", "-1\n");
    Node *c = put(dir, "config", S_IFREG | 0644);
    if (c) c->made = SYS_PCI, c->rdev = (uint64_t)d, c->size = d->cap_pcie ? 4096 : 256;
    char r[512];
    size_t l = 0;
    for (int i = 0; i < 6; i++) { /* where each BAR is, its last byte, and what it is: Linux's flags */
        PciBar *b = &d->bar[i];
        uint32_t f = !b->size ? 0 : b->io ? 0x40101 : 0x40200 | (b->is64 ? 0x100000 : 0) | (b->prefetch ? 0x2000 : 0);
        l += (size_t)ksnprintf(r + l, sizeof r - l, "0x%016lx 0x%016lx 0x%016lx\n", b->size ? b->base : 0, b->size ? b->base + b->size - 1 : 0, (uint64_t)f);
    }
    text(dir, "resource", r);
    if (!driver) return;
    ksnprintf(t, sizeof t, "/bus/pci/drivers/%s", driver);
    link(path, "driver", t), link(t, last(path), path);
}
Node *sys_pci(PciDev *d) /* its directory */
{
    char path[WHERE];
    return walk(pci_path(d, path, sizeof path), false);
}
void sys_pci_link(PciDev *d, const char *name, const char *to) /* in there */
{
    char path[WHERE];
    link(pci_path(d, path, sizeof path), name, to);
}

/* ---- disks ---- */

static const char *disk_path(const Blk *b, char *to, size_t cap, int *index, uint64_t *start)
{
    char pci[WHERE], whole[16];
    const Blk *of = part_whole(b, index, start);
    const BlkFrom *f = b->from;
    ksnprintf(whole, sizeof whole, "%s", of->name);
    if (f) ksnprintf(to, cap, "%s/nvme/nvme%d/%s", pci_path(f->pci, pci, sizeof pci), f->index, whole);
    else ksnprintf(to, cap, "/devices/virtual/block/%s", whole);
    if (*index) ksnprintf(to + strlen(to), cap - strlen(to), "/%s", b->name);
    return to;
}
static void disk_add(const Blk *b, uint64_t rdev)
{
    char path[WHERE], up[WHERE];
    int index;
    uint64_t start;
    const BlkFrom *f = b->from;
    disk_path(b, path, sizeof path, &index, &start);
    if (f && !index) {
        ksnprintf(up, sizeof up, "%s", path), *((char *)last(up) - 1) = 0;
        if (!has(walk(up, false), "uevent")) { /* the controller */
            Node *c = device(up, "nvme", 0, false, "NVME_TRTYPE=pcie\n");
            textf(c, "model", "%s\n", f->model), textf(c, "serial", "%s\n", f->serial), textf(c, "firmware_rev", "%s\n", f->rev), textf(c, "state", "live\n"), textf(c, "transport", "pcie\n");
            textf(c, "address", "%s\n", last(pci_path(f->pci, up, sizeof up))), textf(c, "cntlid", "0\n");
        }
    }
    if (index) { /* (what tells a partition from a disk has to be there before the links are) */
        Node *p = walk(path, true);
        textf(p, "partition", "%d\n", index), textf(p, "start", "%lu\n", start * b->block_size / 512);
    }
    Node *d = index ? device(path, "block", rdev, true, "DEVTYPE=partition\nPARTN=%d\n", index) : device(path, "block", rdev, true, "DEVTYPE=disk\nDISKSEQ=%d\n", (int)part_seq(b));
    if (!d) return;
    textf(d, "size", "%lu\n", b->nblocks * b->block_size / 512), textf(d, "ro", "%d\n", b->ro), textf(d, "alignment_offset", "0\n"), textf(d, "discard_alignment", "0\n");
    textf(d, "stat", "0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n"), textf(d, "inflight", "0 0\n");
    put(d, "holders", DIR);
    if (index) return;
    textf(d, "removable", "0\n"), textf(d, "hidden", "0\n"), textf(d, "range", "0\n"), textf(d, "ext_range", "256\n"), textf(d, "capability", "0\n"), textf(d, "diskseq", "%d\n", (int)part_seq(b));
    put(d, "slaves", DIR);
    Node *q = put(d, "queue", DIR);
    unsigned bs = b->block_size, unit = b->trim ? MAX(b->trim_unit, 1) * bs : 0;
    textf(q, "logical_block_size", "%u\n", bs), textf(q, "physical_block_size", "%u\n", bs), textf(q, "hw_sector_size", "%u\n", bs), textf(q, "minimum_io_size", "%u\n", bs), textf(q, "optimal_io_size", "0\n");
    textf(q, "rotational", "0\n"), textf(q, "discard_granularity", "%u\n", unit), textf(q, "discard_max_bytes", "%s\n", unit ? "2199023255040" : "0"), textf(q, "discard_zeroes_data", "0\n");
    textf(q, "read_ahead_kb", "128\n"), textf(q, "nr_requests", "64\n"), textf(q, "scheduler", "[none]\n"), textf(q, "max_sectors_kb", "512\n"), textf(q, "write_cache", "write back\n"), textf(q, "zoned", "none\n");
    textf(q, "dma_alignment", "3\n"), textf(q, "write_same_max_bytes", "0\n"), textf(q, "dax", "0\n"), textf(q, "fua", "0\n");
    if (!f) return;
    char hex[2 * (40 + 20) + 2];
    size_t n = 0;
    for (const char *s = f->serial; *s; s++) n += (size_t)ksnprintf(hex + n, sizeof hex - n, "%02x", (uint8_t)*s);
    hex[n++] = '-';
    for (const char *s = f->model; *s; s++) n += (size_t)ksnprintf(hex + n, sizeof hex - n, "%02x", (uint8_t)*s);
    textf(d, "nsid", "%u\n", f->ns), textf(d, "wwid", "nvme.%04x-%s-%08x\n", f->pci->vendor, hex, f->ns);
}
void sys_disk(const Blk *b, uint64_t rdev, bool gone, const char *more) /* one has come, or is gone: its file has already */
{
    char path[WHERE];
    int index;
    uint64_t start;
    if (!root) return;
    mutex_lock(&tree);
    disk_path(b, path, sizeof path, &index, &start);
    if (!gone && !has(walk(path, false), "uevent")) disk_add(b, rdev);
    mutex_lock(&listed);
    Dev *d = find(0, path);
    if (d && gone)
        for (Dev **p = &devs; *p; p = &(*p)->next)
            if (*p == d) {
                *p = d->next;
                break;
            }
    mutex_unlock(&listed);
    if (d && gone) {
        links(d, true);
        char up[WHERE];
        ksnprintf(up, sizeof up, "%s", path), *((char *)last(up) - 1) = 0;
        drop(walk(up, false), last(path));
    }
    mutex_unlock(&tree);
    if (d) event(d, gone ? "remove" : "add", more); /* (only who has `taking` takes any away: part.c) */
    if (gone) kfree(d);
}

/* Buttons, sticks and the like: what one is, by which udev, SDL and others tell a joypad from a keyboard. */
static const char *bits(char *to, size_t cap, const uint64_t *m, int words) /* as Linux writes them: the highest first, without those that are 0 before it */
{
    size_t n = 0;
    while (words > 1 && !m[words - 1]) words--;
    while (words--) n += (size_t)ksnprintf(to + n, cap - n, words ? "%lx " : "%lx", m[words]);
    return to;
}
static void one_gone(const char *path) /* (tree) */
{
    mutex_lock(&listed);
    Dev *d = find(0, path);
    for (Dev **p = &devs; d && *p; p = &(*p)->next)
        if (*p == d) {
            *p = d->next;
            break;
        }
    mutex_unlock(&listed);
    if (!d) return;
    links(d, true);
    char up[WHERE];
    ksnprintf(up, sizeof up, "%s", path), *((char *)last(up) - 1) = 0;
    drop(walk(up, false), last(path));
    event(d, "remove", "");
    kfree(d);
}
void sys_input(const Input *d, bool gone)
{
    enum { KEYS = INPUT_KEYS / 64 };
    char path[WHERE], node[WHERE], key[KEYS * 17 + 1], b[24];
    if (!root) return;
    ksnprintf(path, sizeof path, "/devices/virtual/input/input%d", d->n), ksnprintf(node, sizeof node, "%s/event%d", path, d->n);
    mutex_lock(&tree);
    if (gone) one_gone(node), one_gone(path);
    else if (!has(walk(path, false), "uevent")) {
        bits(key, sizeof key, d->can[EV_KEY], KEYS);
        Node *n = device(path, "input", 0, false, "PRODUCT=%x/%x/%x/%x\nNAME=\"%s\"\nPHYS=\"%s\"\nPROP=%lx\nEV=%lx\nKEY=%s\nABS=%lx\nMODALIAS=input:b%04Xv%04Xp%04Xe%04X-\n", d->id[0], d->id[1], d->id[2], d->id[3], d->name, d->phys, d->props,
                         d->can[0][0], key, d->can[EV_ABS][0], d->id[0], d->id[1], d->id[2], d->id[3]);
        if (n) {
            static const char *const ids[] = {"bustype", "vendor", "product", "version"}, *const kinds[] = {"ev", "key", "rel", "abs", "msc", "sw"}, *const none[] = {"led", "snd", "ff"};
            textf(n, "name", "%s\n", d->name), textf(n, "phys", "%s\n", d->phys), text(n, "uniq", "\n"), textf(n, "properties", "%lx\n", d->props);
            Node *id = put(n, "id", DIR), *can = put(n, "capabilities", DIR);
            for (unsigned i = 0; i < countof(ids); i++) textf(id, ids[i], "%04x\n", d->id[i]);
            for (unsigned i = 0; i < countof(kinds); i++) textf(can, kinds[i], "%s\n", i == EV_KEY ? key : bits(b, sizeof b, d->can[i], 1));
            for (unsigned i = 0; i < countof(none); i++) text(can, none[i], "0\n");
        }
        device(node, "input", DEV(INPUT_MAJOR, INPUT_MINOR + d->n), false, "%s", "");
        mutex_lock(&listed);
        const Dev *one = find(0, path), *two = find(0, node);
        mutex_unlock(&listed);
        if (one) event(one, "add", "");
        if (two) event(two, "add", "");
    }
    mutex_unlock(&tree);
}

static Node *disk_dir(const Blk *b) /* (tree) */
{
    char path[WHERE];
    int index;
    uint64_t start;
    return root ? walk(disk_path(b, path, sizeof path, &index, &start), false) : nullptr;
}
void sys_disk_text(const Blk *b, const char *dir, const char *name, const char *t)
{
    mutex_lock(&tree);
    Node *d = disk_dir(b), *in = d && dir[0] ? t ? put(d, dir, DIR) : has(d, dir) : d;
    if (in && t) text(in, name, t);
    else if (in) {
        if (has(in, name)) drop(in, name);
        if (in != d && !in->ents) drop(d, dir);
    }
    mutex_unlock(&tree);
}
void sys_disk_holds(const Blk *top, const Blk *under, bool on)
{
    char path[2][WHERE], in[WHERE + 16];
    int index;
    uint64_t start;
    if (!root) return;
    mutex_lock(&tree);
    disk_path(top, path[0], WHERE, &index, &start), disk_path(under, path[1], WHERE, &index, &start);
    for (int i = 0; i < 2; i++) { /* slaves/THIS there, holders/THAT here */
        ksnprintf(in, sizeof in, "%s/%s", path[i], i ? "holders" : "slaves");
        Node *d = walk(in, false);
        const char *name = last(path[!i]);
        if (d && on) link(in, name, path[!i]);
        else if (d && has(d, name)) drop(d, name);
    }
    mutex_unlock(&tree);
}
void sys_disk_env(const Blk *b, const char *more)
{
    char path[WHERE];
    int index;
    uint64_t start;
    disk_path(b, path, sizeof path, &index, &start);
    mutex_lock(&listed);
    Dev *d = find(0, path);
    if (d) strlcpy(d->env + strlen(d->env), more, sizeof d->env - strlen(d->env));
    mutex_unlock(&listed);
}
void sys_disk_event(const Blk *b, const char *more)
{
    char path[WHERE];
    int index;
    uint64_t start;
    mutex_lock(&tree);
    Node *d = disk_dir(b);
    if (d) textf(d, "size", "%lu\n", b->nblocks * b->block_size / 512), textf(d, "ro", "%d\n", b->ro), textf(d, "diskseq", "%d\n", (int)part_seq(b));
    Node *q = d ? has(d, "queue") : nullptr;
    if (q) textf(q, "logical_block_size", "%u\n", b->block_size), textf(q, "physical_block_size", "%u\n", b->block_size), textf(q, "hw_sector_size", "%u\n", b->block_size);
    mutex_unlock(&tree);
    if (!d) return;
    mutex_lock(&listed);
    Dev *v = find(0, disk_path(b, path, sizeof path, &index, &start));
    if (v) {
        char *s = v->env;
        while (*s && strncmp(s, "DISKSEQ=", 8)) s++;
        char rest[SAID] = "", *r = s;
        while (*r && *r++ != '\n') {}
        strlcpy(rest, r, sizeof rest);
        if (*s) ksnprintf(s, sizeof v->env - (size_t)(s - v->env), "DISKSEQ=%d\n%s", (int)part_seq(b), rest);
    }
    mutex_unlock(&listed);
    if (v) event(v, "change", more); /* (it cannot go: who tells of it has it) */
}

/* ---- the network ---- */

static const char *net_path(const NetIf *i, const char *name, char *to, size_t cap)
{
    char pci[WHERE];
    ksnprintf(to, cap, "%s/net/%s", i->nic && i->nic->pci ? pci_path(i->nic->pci, pci, sizeof pci) : "/devices/virtual", name);
    return to;
}
enum { N_MTU, N_STATE, N_CARRIER, N_FLAGS, N_SPEED, N_DUPLEX, N_COUNT };
static void net_one(const NetIf *i)
{
    static const char *const moving[] = {"mtu", "operstate", "carrier", "flags", "speed", "duplex"};
    static const char *const counts[] = {"rx_bytes", "rx_packets", "tx_bytes", "tx_packets" /* in the order of Nic's `count` */, "rx_errors", "rx_dropped", "tx_errors", "tx_dropped", "collisions", "multicast"};
    char path[WHERE];
    const uint8_t *m = i->mac;
    Node *d = device(net_path(i, i->name, path, sizeof path), "net", 0, false, "INTERFACE=%s\nIFINDEX=%d\n", i->name, i->index), *s = put(d, "statistics", DIR), *n;
    textf(d, "address", "%02x:%02x:%02x:%02x:%02x:%02x\n", m[0], m[1], m[2], m[3], m[4], m[5]), textf(d, "broadcast", i->loop ? "00:00:00:00:00:00\n" : "ff:ff:ff:ff:ff:ff\n");
    textf(d, "addr_len", "6\n"), textf(d, "addr_assign_type", "0\n"), textf(d, "ifindex", "%d\n", i->index), textf(d, "iflink", "%d\n", i->index), textf(d, "type", "%d\n", net_if_type(i));
    textf(d, "dev_id", "0x0\n"), textf(d, "dev_port", "0\n"), textf(d, "name_assign_type", "%d\n", i->loop ? 2 : i->nic && i->nic->made ? 3 : 1), textf(d, "link_mode", "0\n"), textf(d, "tx_queue_len", "1000\n"), textf(d, "ifalias", "\n"), textf(d, "netdev_group", "0\n");
    for (unsigned k = 0; k < countof(moving); k++)
        if ((n = put(d, moving[k], S_IFREG | 0444))) n->made = SYS_NET, n->rdev = (uint64_t)i->index << 8 | k, n->size = PAGE;
    for (unsigned k = 0; k < countof(counts); k++) if (k >= 4) text(s, counts[k], "0\n"); /* (nobody counts those) */
        else if ((n = put(s, counts[k], S_IFREG | 0444))) n->made = SYS_NET, n->rdev = (uint64_t)i->index << 8 | (N_COUNT + k), n->size = PAGE;
    Node *q = put(d, "queues", DIR);
    put(q, "rx-0", DIR), put(q, "tx-0", DIR);
}
void sys_net(const NetIf *i, bool gone) /* one that is made of nothing has come, or is no more */
{
    char path[WHERE];
    if (!root) return;
    net_path(i, i->name, path, sizeof path);
    mutex_lock(&tree);
    if (!gone && !has(walk(path, false), "uevent")) net_one(i);
    mutex_lock(&listed);
    Dev *d = find(0, path);
    for (Dev **p = &devs; d && gone && *p; p = &(*p)->next)
        if (*p == d) {
            *p = d->next;
            break;
        }
    mutex_unlock(&listed);
    if (d && gone) links(d, true), drop(walk("/devices/virtual/net", false), i->name);
    mutex_unlock(&tree);
    if (d) event(d, gone ? "remove" : "add", ""); /* (they come and go one at a time: ifaces.c) */
    if (gone) kfree(d);
}
void sys_net_text(const char *card, const char *name, const char *t) /* what else is to be known of such a one */
{
    char path[WHERE];
    ksnprintf(path, sizeof path, "/devices/virtual/net/%s", card);
    mutex_lock(&tree);
    Node *d = root ? walk(path, false) : nullptr;
    if (d) text(d, name, t);
    mutex_unlock(&tree);
}
void sys_net_named(int index, const char *was) /* it has another name from now on */
{
    char old[WHERE], new[WHERE], up[WHERE], more[WHERE + 32];
    NetIf i;
    Ent *e, *fresh;
    if (!net_if(index, &i) || !root) return;
    net_path(&i, was, old, sizeof old), net_path(&i, i.name, new, sizeof new);
    ksnprintf(up, sizeof up, "%s", old), *((char *)last(up) - 1) = 0;
    mutex_lock(&tree);
    Node *dir = walk(up, false);
    mutex_lock(&listed);
    Dev *d = find(0, old);
    if (d && dir && (e = ent_find(dir, was, strlen(was))) && (fresh = ent_new(i.name, strlen(i.name)))) {
        links(d, true);
        ent_attach(dir, fresh, e->node), ent_remove(dir, e), fresh->node->parent = dir;
        ksnprintf(d->path, sizeof d->path, "%s", new), ksnprintf(d->env, sizeof d->env, "INTERFACE=%s\nIFINDEX=%d\n", i.name, index);
        links(d, false);
    } else d = nullptr;
    mutex_unlock(&listed);
    if (proc_conf6 && (e = ent_find(proc_conf6, was, strlen(was))) && (fresh = ent_new(i.name, strlen(i.name)))) ent_attach(proc_conf6, fresh, e->node), ent_remove(proc_conf6, e), fresh->node->parent = proc_conf6;
    mutex_unlock(&tree);
    ksnprintf(more, sizeof more, "DEVPATH_OLD=%s\n", old);
    if (d) event(d, "move", more); /* (names change one at a time: ifaces.c) */
}

/* ---- what the files say ---- */

void sys_text(Text *x, const Node *n)
{
    NetIf i;
    Dev *d;
    if (n->made == SYS_TEXT) say(x, "%s", n->link ? n->link : "");
    else if (n->made == SYS_VT) say(x, "tty%d\n", vt_active(&(uint32_t){0}));
    else if (n->made == SYS_SEQNUM) say(x, "%lu\n", atomic_load(&seqnum));
    else if (n->made == SYS_UEVENT) {
        mutex_lock(&listed);
        if ((d = find((int)n->rdev, nullptr))) say(x, "%s", d->env);
        mutex_unlock(&listed);
    } else if (n->made == SYS_NET && net_if((int)(n->rdev >> 8), &i)) {
        bool goes = i.on && i.link;
        switch (n->rdev & 0xff) {
        case N_MTU: say(x, "%u\n", i.mtu); break;
        case N_STATE: say(x, "%s\n", i.loop ? "unknown" : goes ? "up" : "down"); break;
        case N_CARRIER: say(x, "%d\n", goes); break;
        case N_FLAGS: say(x, "0x%x\n", net_if_flags(&i) & 0xffff); break;
        case N_SPEED: say(x, "%d\n", goes && i.mbps ? (int)i.mbps : -1); break;
        case N_DUPLEX: say(x, "%s\n", goes && i.mbps ? "full" : "unknown"); break;
        default: say(x, "%lu\n", i.count[(n->rdev & 0xff) - N_COUNT]); break;
        }
    }
}
long sys_pci_read(const Node *n, uint64_t buf, uint64_t len, uint64_t off) /* its configuration space */
{
    PciDev *d = (PciDev *)n->rdev;
    uint64_t size = can(CAP_SYS_ADMIN) ? n->size : 64;
    uint8_t t[256];
    if (off >= size) return 0;
    len = MIN(MIN(len, size - off), sizeof t);
    for (uint64_t i = 0; i < len; i++) t[i] = pci_r8(d, (unsigned)(off + i));
    return copy_out(buf, t, len) ? -EFAULT : (long)len;
}

/* ---- the start ---- */

static void disk_one(Blk *b, uint64_t rdev, void *) { disk_add(b, rdev); }
static void sys_small(const char *name, uint64_t rdev);
void sys_init(Node *sys, void (*each)(void (*f)(const char *name, uint64_t rdev))) /* each: of the other files in /dev */
{
    root = sys;
    walk("/class", true), walk("/bus/pci/devices", true), walk("/bus/pci/drivers", true), walk("/block", true), walk("/dev/char", true), walk("/dev/block", true), walk("/module", true), walk("/firmware", true), walk("/fs/cgroup", true);
    Node *k = walk("/kernel", true), *n = put(k, "uevent_seqnum", S_IFREG | 0444);
    if (n) n->made = SYS_SEQNUM, n->size = PAGE;
    for (PciDev *d = pci_devs; d; d = d->next)
        if (d->header == 1) pci_one(d); /* bridges first: what hangs on them comes to lie in their directories */
    for (PciDev *d = pci_devs; d; d = d->next)
        if (d->header != 1) pci_one(d);
    each(sys_small);
    parts_each(disk_one, nullptr);
    NetIf i;
    for (int c = 1; net_from(&c, &i); c++) net_one(&i);

    Node *cpu = walk("/devices/system/cpu", true);
    char all[16];
    ksnprintf(all, sizeof all, ncpu > 1 ? "0-%d\n" : "%d\n", ncpu - 1);
    text(cpu, "online", all), text(cpu, "possible", all), text(cpu, "present", all), text(cpu, "offline", "\n"), text(cpu, "isolated", "\n"), textf(cpu, "kernel_max", "%d\n", ncpu - 1);
    link("/bus/cpu", "devices", "/devices/system/cpu"); /* (as far as anybody looks) */
    for (int c = 0; c < ncpu; c++) {
        char name[16];
        ksnprintf(name, sizeof name, "cpu%d", c);
        Node *one = put(cpu, name, DIR), *t = put(one, "topology", DIR);
        textf(t, "core_id", "%d\n", c), textf(t, "physical_package_id", "0\n"), textf(t, "thread_siblings_list", "%d\n", c), text(t, "core_siblings_list", all), text(t, "package_cpus_list", all);
    }
}
static void sys_small(const char *name, uint64_t rdev)
{
    char path[WHERE];
    unsigned major = (unsigned)(rdev >> 8);
    if (rdev == RENDER_RDEV) { /* libdrm looks for it by these names */
        device("/devices/platform/gpu", "platform", 0, false, "DRIVER=panfrost\nOF_NAME=gpu\nOF_FULLNAME=/gpu\nOF_COMPATIBLE_0=arm,mali-valhall-jm\nOF_COMPATIBLE_N=1\nMODALIAS=of:NgpuT(null)Carm,mali-valhall-jm\n");
        device("/devices/platform/gpu/drm/renderD128", "drm", rdev, false, "DEVTYPE=drm_minor\nDEVMODE=0666\n");
        return;
    }
    const char *sub = major == 1 ? "mem" : major == 4 || major == 5 ? "tty" : rdev == FB_RDEV ? "graphics" : "misc";
    ksnprintf(path, sizeof path, major == 4 && rdev >= TTYS0 ? "/devices/platform/serial8250/%s/%s" : "/devices/virtual/%s/%s", sub, name);
    Node *d = device(path, sub, rdev, false, "%s", major == 1 && strcmp(name, "kmsg") ? "DEVMODE=0666\n" : !strcmp(name, "tty") || !strcmp(name, "ptmx") ? "DEVMODE=0666\n" : "");
    if (rdev == 0x501) text(d, "active", uart_present() ? fbcon_rows() ? "tty0 ttyS0\n" : "ttyS0\n" : fbcon_rows() ? "tty0\n" : "\n");
    if (rdev == 0x400) {
        Node *n = put(d, "active", S_IFREG | 0444);
        if (n) n->made = SYS_VT, n->size = PAGE;
    }
    if (rdev == FB_RDEV) text(d, "name", "firmware\n"), text(d, "bits_per_pixel", "32\n"), textf(d, "stride", "%u\n", boot->fb_pitch), textf(d, "virtual_size", "%u,%u\n", boot->fb_width, boot->fb_height);
    if (rdev == TTYS0) textf(d, "type", "4\n");
}
