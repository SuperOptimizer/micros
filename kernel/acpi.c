/* ACPI's static tables: which processors and interrupt controllers there are, where PCI configuration space is, which
   timers. There is no AML interpreter, so nothing here can ask a device to do anything. */
#include "k.h"

uint32_t acpi_apic_ids[MAX_CPUS];
int acpi_ncpu, acpi_nioapic, acpi_niso, acpi_necam;
static int acpi_ncpu_over;
AcpiIoapic acpi_ioapic[8];
AcpiIso acpi_iso[24];
AcpiEcam acpi_ecam[16];
uint64_t acpi_hpet;
uint32_t acpi_pmtmr;
bool acpi_pmtmr32;

static Sdt *tables[128];
static int ntables;

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return rd16(p) | (uint32_t)rd16(p + 2) << 16; }
static uint64_t rd64(const uint8_t *p) { return rd32(p) | (uint64_t)rd32(p + 4) << 32; }

Sdt *acpi_table(uint64_t pa)
{
    Sdt *h = phys_ptr(pa, sizeof *h);
    return phys_ptr(pa, h->len);
}
Sdt *acpi_nth(int i) { return i < ntables ? tables[i] : nullptr; }
Sdt *acpi_find(const char *sig)
{
    for (int i = 0; i < ntables; i++)
        if (!memcmp(tables[i]->sig, sig, 4)) return tables[i];
    return nullptr;
}

static void cpu_add(uint32_t id) /* once: firmware may list a processor both ways */
{
    for (int i = 0; i < acpi_ncpu; i++)
        if (acpi_apic_ids[i] == id) return;
    if (acpi_ncpu < MAX_CPUS)
        acpi_apic_ids[acpi_ncpu++] = id;
    else
        acpi_ncpu_over++;
}
static void madt(Sdt *t)
{
    const uint8_t *p = (const uint8_t *)t + 44, *end = (const uint8_t *)t + t->len;
    for (; p + 2 <= end && p[1] >= 2; p += p[1]) {
        switch (p[0]) {
        case 0: /* a processor that is there now (flag bit 0), by 8-bit APIC id; 0xff is an empty slot */
            if ((rd32(p + 4) & 1) && p[3] != 0xff) cpu_add(p[3]);
            break;
        case 9: /* a processor, by x2APIC id */
            if ((rd32(p + 8) & 1) && rd32(p + 4) != 0xffffffff) cpu_add(rd32(p + 4));
            break;
        case 1:
            if (acpi_nioapic < (int)countof(acpi_ioapic)) acpi_ioapic[acpi_nioapic++] = (AcpiIoapic){p[2], rd32(p + 8), rd32(p + 4)};
            break;
        case 2: /* an ISA interrupt that is wired to another input, or with another polarity or trigger */
            if (acpi_niso < (int)countof(acpi_iso)) acpi_iso[acpi_niso++] = (AcpiIso){p[3], rd32(p + 4), rd16(p + 8)};
            break;
        }
    }
}

void acpi_init(void)
{
    if (!boot->rsdp) panic("no ACPI");
    const uint8_t *rsdp = phys_ptr(boot->rsdp, 36);
    if (memcmp(rsdp, "RSD PTR ", 8)) panic("bad ACPI root pointer");
    bool x = rsdp[15] >= 2 && rd64(rsdp + 24); /* revision 2: the XSDT, 64-bit pointers */
    Sdt *root = acpi_table(x ? rd64(rsdp + 24) : rd32(rsdp + 16));
    unsigned esz = x ? 8 : 4, n = (root->len - (unsigned)sizeof *root) / esz;
    for (unsigned i = 0; i < n && ntables < (int)countof(tables); i++) {
        const uint8_t *e = (const uint8_t *)(root + 1) + i * esz;
        tables[ntables++] = acpi_table(x ? rd64(e) : rd32(e));
    }
    Sdt *t;
    if ((t = acpi_find("APIC"))) madt(t);
    if ((t = acpi_find("MCFG")))
        for (const uint8_t *p = (const uint8_t *)t + 44; p + 16 <= (const uint8_t *)t + t->len && acpi_necam < (int)countof(acpi_ecam); p += 16)
            acpi_ecam[acpi_necam++] = (AcpiEcam){rd64(p), rd16(p + 8), p[10], p[11]};
    if ((t = acpi_find("HPET")) && t->len >= 52) acpi_hpet = rd64((const uint8_t *)t + 44);
    if ((t = acpi_find("FACP")) && t->len >= 116) {
        acpi_pmtmr = rd32((const uint8_t *)t + 76);
        acpi_pmtmr32 = rd32((const uint8_t *)t + 112) >> 8 & 1;
    }
    kprintf("acpi: %d tables, %d processors, %d I/O APICs, %d PCI segments\n", ntables, acpi_ncpu, acpi_nioapic, acpi_necam);
    if (acpi_ncpu_over) kprintf("acpi: %d more processors than this kernel is built for (MAX_CPUS %d) are left alone\n", acpi_ncpu_over, MAX_CPUS);
    if (cmdline_get("tables")) {
        for (int i = 0; i < ntables; i++) kprintf("%s%.4s", i % 16 ? " " : i ? "\nacpi: " : "acpi: ", tables[i]->sig);
        kprintf("\n");
    }
}
