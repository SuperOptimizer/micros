/* PCI Express: every function found through the memory-mapped configuration space ACPI's MCFG describes, as firmware
   left it (buses numbered, BARs assigned). All buses are scanned rather than walked from the root: a workstation's
   extra root bridges are only announced in AML, which we do not read. */
#include "k.h"

PciDev *pci_devs;
static PciDev **tail = &pci_devs;

uint32_t pci_r32(PciDev *d, unsigned off) { return *(volatile uint32_t *)(d->cfg + off); }
uint16_t pci_r16(PciDev *d, unsigned off) { return *(volatile uint16_t *)(d->cfg + off); }
uint8_t pci_r8(PciDev *d, unsigned off) { return d->cfg[off]; }
void pci_w32(PciDev *d, unsigned off, uint32_t v) { *(volatile uint32_t *)(d->cfg + off) = v; }
void pci_w16(PciDev *d, unsigned off, uint16_t v) { *(volatile uint16_t *)(d->cfg + off) = v; }

/* A BAR's size is what stays zero when it is written with ones. Decoding is off meanwhile, except on bridges, which
   may be carrying the console. */
static void bars(PciDev *d)
{
    int n = d->header == 0 ? 6 : d->header == 1 ? 2 : 0;
    uint16_t cmd = pci_r16(d, 4);
    if (d->class != 6) pci_w16(d, 4, cmd & ~3);
    for (int i = 0; i < n; i++) {
        unsigned off = 0x10 + 4 * (unsigned)i;
        uint32_t lo = pci_r32(d, off);
        pci_w32(d, off, ~0u);
        uint32_t m = pci_r32(d, off);
        pci_w32(d, off, lo);
        PciBar *b = &d->bar[i];
        if (lo & 1) {
            b->io = true, b->base = lo & ~3u, b->size = (~(m & ~3u) + 1) & 0xffff;
            continue;
        }
        uint64_t mask = (m & ~0xfull) | 0xffffffff00000000;
        b->base = lo & ~0xfu, b->prefetch = lo >> 3 & 1, b->is64 = (lo >> 1 & 3) == 2;
        if (b->is64) {
            uint32_t hi = pci_r32(d, off + 4);
            pci_w32(d, off + 4, ~0u);
            mask = (mask & 0xffffffff) | (uint64_t)pci_r32(d, off + 4) << 32;
            pci_w32(d, off + 4, hi);
            b->base |= (uint64_t)hi << 32;
            i++;
        }
        b->size = (m & ~0xfu) || b->is64 ? ~mask + 1 : 0;
    }
    pci_w16(d, 4, cmd);
}

static void probe(volatile uint8_t *cfg, uint16_t seg, uint8_t bus, uint8_t dev, uint8_t fn)
{
    PciDev *d = kzalloc(sizeof *d);
    if (!d) panic("out of memory");
    d->cfg = cfg, d->seg = seg, d->bus = bus, d->dev = dev, d->fn = fn;
    d->vendor = pci_r16(d, 0), d->device = pci_r16(d, 2);
    d->rev = pci_r8(d, 8), d->progif = pci_r8(d, 9), d->subclass = pci_r8(d, 0xa), d->class = pci_r8(d, 0xb);
    d->header = pci_r8(d, 0xe) & 0x7f;
    if (pci_r16(d, 6) & 0x10) /* a capability list */
        for (unsigned p = pci_r8(d, 0x34) & 0xfc, i = 0; p && i < 48; p = pci_r8(d, p + 1) & 0xfc, i++) {
            uint8_t id = pci_r8(d, p);
            if (id == 0x05) d->cap_msi = (uint8_t)p;
            if (id == 0x11) d->cap_msix = (uint8_t)p;
            if (id == 0x10) d->cap_pcie = (uint8_t)p;
        }
    bars(d);
    *tail = d, tail = &d->next;
    kprintf("pci: %02x:%02x.%u %04x:%04x class %02x.%02x.%02x%s", bus, dev, fn, d->vendor, d->device, d->class, d->subclass, d->progif,
            d->cap_msix ? " msix" : d->cap_msi ? " msi" : "");
    for (int i = 0; i < 6; i++)
        if (d->bar[i].size && !d->bar[i].io) kprintf(" bar%d %lx+%lx", i, d->bar[i].base, d->bar[i].size);
    kprintf("\n");
}

void pci_init(void)
{
    for (int s = 0; s < acpi_necam; s++) {
        AcpiEcam *e = &acpi_ecam[s];
        uint64_t nbus = (uint64_t)e->bus1 - e->bus0 + 1;
        volatile uint8_t *base = vm_map_mmio(e->base, nbus << 20, PTE_UC);
        for (uint64_t bus = 0; bus < nbus; bus++)
            for (unsigned dev = 0; dev < 32; dev++) {
                volatile uint8_t *cfg = base + (bus << 20 | dev << 15);
                if (*(volatile uint16_t *)cfg == 0xffff) continue;
                unsigned nfn = cfg[0xe] & 0x80 ? 8 : 1;
                for (unsigned fn = 0; fn < nfn; fn++)
                    if (*(volatile uint16_t *)(cfg + (fn << 12)) != 0xffff)
                        probe(cfg + (fn << 12), e->seg, (uint8_t)(e->bus0 + bus), (uint8_t)dev, (uint8_t)fn);
            }
    }
}

PciDev *pci_find_class(uint8_t class, uint8_t subclass, int progif, PciDev *after)
{
    for (PciDev *d = after ? after->next : pci_devs; d; d = d->next)
        if (d->class == class && d->subclass == subclass && (progif < 0 || d->progif == progif) && !d->left) return d;
    return nullptr;
}

void pci_enable(PciDev *d) { d->used = true, pci_w16(d, 4, (uint16_t)(pci_r16(d, 4) | 2 | 4 | 0x400)); }

/* MSI-X: the device's table of (address, data) pairs, one an interrupt. Writing the pair to the local APIC's address
   range is the interrupt, so the pair is just "this vector, on that processor". */
int pci_msix_enable(PciDev *d)
{
    if (!d->cap_msix) return -1;
    uint16_t mc = pci_r16(d, d->cap_msix + 2u);
    uint32_t t = pci_r32(d, d->cap_msix + 4u);
    int n = (mc & 0x7ff) + 1;
    PciBar *b = &d->bar[t & 7];
    if (!b->size || b->io) return -1;
    if (!d->msix) d->msix = vm_map_mmio(b->base + (t & ~7u), (uint64_t)n * 16, PTE_UC);
    for (int i = 0; i < n; i++) d->msix[4 * i + 3] = 1; /* all masked */
    pci_w16(d, d->cap_msix + 2u, (uint16_t)((mc | 0x8000) & ~0x4000));
    return d->msix_n = n;
}
void pci_msix_set(PciDev *d, int i, int vec, uint32_t apic_id)
{
    if (apic_id >= 255) apic_id = cpus[0]->apic_id; /* the pair holds 8 bits of id; higher ones need interrupt remapping */
    assert(i < d->msix_n && apic_id < 255);
    volatile uint32_t *e = d->msix + 4 * i;
    e[3] = 1;
    e[0] = 0xfee00000 | apic_id << 12, e[1] = 0, e[2] = (uint32_t)vec;
    e[3] = 0;
}
void pci_msix_off(PciDev *d)
{
    pci_w16(d, d->cap_msix + 2u, pci_r16(d, d->cap_msix + 2u) & 0x7fff);
}
void pci_msi_set(PciDev *d, int vec, uint32_t apic_id)
{
    unsigned c = d->cap_msi;
    uint16_t mc = pci_r16(d, c + 2) & ~0x71; /* off, and one message when on */
    pci_w16(d, c + 2, mc);
    if (!vec) return;
    if (apic_id >= 255) apic_id = cpus[0]->apic_id;
    pci_w32(d, c + 4, 0xfee00000 | apic_id << 12);
    if (mc & 0x80) pci_w32(d, c + 8, 0);
    pci_w16(d, c + (mc & 0x80 ? 12 : 8), (uint16_t)vec);
    if (mc & 0x100) pci_w32(d, c + (mc & 0x80 ? 16 : 12), 0); /* none masked */
    pci_w16(d, c + 2, mc | 1);
}

/* ---- as after power-on ---- */

void pci_quiet(PciDev *d)
{
    pci_w16(d, 4, pci_r16(d, 4) & ~4);
    for (int i = 0; i < 100 && d->cap_pcie && (pci_r16(d, d->cap_pcie + 10u) & 0x20); i++) udelay(1000); /* until what it had begun is over */
}
static PciDev *bridge_to(PciDev *d)
{
    for (PciDev *b = pci_devs; b; b = b->next)
        if (b->header == 1 && b->seg == d->seg && b->bus != d->bus && pci_r8(b, 0x19) == d->bus) return b;
    return nullptr;
}
static bool can_flr(PciDev *d) { return d->cap_pcie && (pci_r32(d, d->cap_pcie + 4u) >> 28 & 1); }
bool pci_can_reset(PciDev *d, bool (*busy)(PciDev *))
{
    if (can_flr(d)) return true;
    if (!bridge_to(d)) return false;
    for (PciDev *o = pci_devs; o; o = o->next)
        if (o != d && o->seg == d->seg && o->bus == d->bus && (o->header || o->used || busy(o))) return false;
    return true;
}
/* What firmware set and a reset forgets: where the device is and how large its BARs are (they can have a choice), how it talks on its link. */
typedef struct {
    PciDev *d;
    uint32_t head[16], size[6];
    uint16_t link[4];
} Saved;
static const uint8_t ctl[4] = {0x08, 0x10, 0x28, 0x30}; /* in the PCI Express capability: device control, link control, and the second of each */
static unsigned bar_sizes(PciDev *d) /* the capability with them, or 0 */
{
    for (unsigned at = d->cap_pcie ? 0x100 : 0, i = 0; at >= 0x100 && i < 64; i++) {
        uint32_t h = pci_r32(d, at);
        if (!h || h == ~0u) break;
        if ((h & 0xffff) == 0x15) return at;
        at = h >> 20 & 0xffc;
    }
    return 0;
}
static void save(PciDev *d, Saved *s)
{
    s->d = d;
    for (unsigned i = 0; i < 16; i++) s->head[i] = pci_r32(d, 4 * i);
    for (unsigned i = 0; d->cap_pcie && i < 4; i++) s->link[i] = pci_r16(d, d->cap_pcie + ctl[i]);
    unsigned at = bar_sizes(d);
    for (unsigned i = 0, n = at ? pci_r32(d, at + 8) >> 5 & 7 : 0; i < n && i < 6; i++) s->size[i] = pci_r32(d, at + 8 + 8 * i);
}
static bool restore(const Saved *s)
{
    PciDev *d = s->d;
    for (int i = 0; pci_r32(d, 0) != s->head[0]; i++) { /* it may say for a while that it is not ready, or nothing at all */
        if (i == 1000) return false;
        thread_sleep(10000000);
    }
    for (unsigned i = 0; d->cap_pcie && i < 4; i++)
        if (ctl[i] < 0x28 || (pci_r16(d, d->cap_pcie + 2u) & 15) >= 2) pci_w16(d, d->cap_pcie + ctl[i], s->link[i] & (i ? 0xffff : 0x7fff));
    unsigned at = bar_sizes(d);
    for (unsigned i = 0, n = at ? pci_r32(d, at + 8) >> 5 & 7 : 0; i < n && i < 6; i++) pci_w32(d, at + 8 + 8 * i, s->size[i]);
    for (unsigned i = 15; i > 1; i--) pci_w32(d, 4 * i, s->head[i]);
    pci_w16(d, 4, (uint16_t)s->head[1] & ~4);
    return true;
}
bool pci_reset(PciDev *d, bool (*busy)(PciDev *))
{
    Saved s[8] = {0};
    unsigned n = 0;
    bool ok = true;
    if (!pci_can_reset(d, busy)) return false;
    pci_quiet(d);
    if (can_flr(d)) { /* the one function */
        save(d, &s[n++]);
        pci_w16(d, d->cap_pcie + 8u, pci_r16(d, d->cap_pcie + 8u) | 0x8000);
        thread_sleep(100000000);
    } else { /* all there is on its bus, by the bridge above */
        PciDev *b = bridge_to(d);
        for (PciDev *o = pci_devs; o; o = o->next)
            if (o->seg == d->seg && o->bus == d->bus && n < countof(s)) pci_quiet(o), save(o, &s[n++]);
        uint16_t bc = pci_r16(b, 0x3e);
        pci_w16(b, 0x3e, bc | 0x40);
        thread_sleep(2000000);
        pci_w16(b, 0x3e, bc);
        thread_sleep(200000000); /* for the link to come up, and 100 ms from then on */
    }
    while (n--) ok &= restore(&s[n]);
    return ok;
}
