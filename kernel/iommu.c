/* The I/O memory management units, for now only to make sure they are off. Firmware that protects itself from devices
   before boot may hand the machine over with translation still on, and then a device we give a physical address to
   reads and writes nowhere. So: each unit ACPI names is looked at, said, and turned off if it was on. Using them
   (a device's memory access kept to what its driver owns; a GPU given to one process) comes later. */
#include "k.h"

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint64_t rd64(const uint8_t *p)
{
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}

void iommu_init(void)
{
    Sdt *t;
    uint64_t seen[8];
    unsigned nseen = 0;
    if ((t = acpi_find("IVRS"))) { /* AMD: a block per unit and kind of description; a unit may have several */
        const uint8_t *p = (const uint8_t *)t + 48, *end = (const uint8_t *)t + t->len;
        for (; p + 16 <= end && rd16(p + 2) >= 16; p += rd16(p + 2)) {
            if (p[0] != 0x10 && p[0] != 0x11 && p[0] != 0x40) continue;
            uint64_t base = rd64(p + 8);
            bool dup = !base;
            for (unsigned i = 0; i < nseen; i++) dup |= seen[i] == base;
            if (dup || nseen == countof(seen)) continue;
            seen[nseen++] = base;
            volatile uint64_t *r = vm_map_mmio(base, PAGE, PTE_UC);
            uint64_t ctl = r[3]; /* the control register, at 0x18: bit 0 is the unit as a whole */
            if (ctl & 1) r[3] = ctl & ~1ull;
            kprintf("iommu: AMD-Vi at %lx, %s\n", base, ctl & 1 ? "left on by firmware: turned off" : "off");
        }
    }
    if ((t = acpi_find("DMAR"))) { /* Intel: translation and interrupt remapping are switched one at a time; each says when it is done */
        const uint8_t *p = (const uint8_t *)t + 48, *end = (const uint8_t *)t + t->len;
        for (; p + 4 <= end && rd16(p + 2) >= 4; p += rd16(p + 2)) {
            if (rd16(p) != 0 || rd16(p + 2) < 16 || !rd64(p + 8)) continue;
            uint64_t base = rd64(p + 8);
            volatile uint32_t *r = vm_map_mmio(base, PAGE, PTE_UC);
            uint32_t st = r[0x1c / 4], was = st;
            for (unsigned bit = 31; bit >= 25; bit -= 6) { /* 31: translation; 25: interrupt remapping */
                if (!(st >> bit & 1)) continue;
                r[0x18 / 4] = (st & 0x96ffffff) & ~(1u << bit); /* the command register: the state, less the bits that are one-time orders */
                for (uint64_t stop = now_ns() + 1000000000; (r[0x1c / 4] >> bit & 1) && now_ns() < stop;) cpu_relax();
                st = r[0x1c / 4];
            }
            uint32_t on = 1u << 31 | 1 << 25;
            kprintf("iommu: VT-d at %lx, %s\n", base,
                    !(was & on) ? "off" : st & on ? "left on by firmware, and would not turn off" : "left on by firmware: turned off");
        }
    }
}
