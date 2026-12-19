/* QEMU's fw_cfg: named blobs from the emulator's command line (-fw_cfg name=opt/...,string=...). Probed only under a
   hypervisor: on a real machine the two ports belong to nobody we know. */
#include "k.h"

#define FW_SEL  0x510
#define FW_DATA 0x511

static uint32_t be32(void)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) v = v << 8 | inb(FW_DATA);
    return v;
}
static uint16_t be16(void)
{
    uint16_t hi = inb(FW_DATA);
    return (uint16_t)(hi << 8 | inb(FW_DATA));
}

int fwcfg_read(const char *name, void *buf, int cap)
{
    if (!(cpu_features & CPU_HYPERVISOR)) return -1;
    char sig[4];
    outw(FW_SEL, 0); /* the signature */
    for (int i = 0; i < 4; i++) sig[i] = (char)inb(FW_DATA);
    if (memcmp(sig, "QEMU", 4)) return -1;
    outw(FW_SEL, 0x19); /* the file directory */
    uint32_t n = be32();
    for (uint32_t i = 0; i < n; i++) {
        uint32_t size = be32();
        uint16_t sel = be16();
        char fname[56];
        be16();
        for (int j = 0; j < 56; j++) fname[j] = (char)inb(FW_DATA);
        if (strncmp(fname, name, 56)) continue;
        outw(FW_SEL, sel);
        int got = MIN((int)size, cap);
        for (int j = 0; j < got; j++) ((uint8_t *)buf)[j] = inb(FW_DATA);
        return got;
    }
    return -1;
}
