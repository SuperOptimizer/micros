/* What the USB controller of the Anbernic RG Cube needs before it answers: a supply of the power chip, a power domain ("IPA"), clocks, and the part that drives the
   wires (the phy). Where it all is, the device tree says (boot.c); what the bits are and their order is known from Linux's drivers for it (ums9620-ipa-sys,
   phy-sprd-ums9620-ssphy). Only USB 2 is made to work; the part for USB 3 has to be awake nevertheless, or the controller does not come out of its reset.

   usb=look on the command line says how it all is, and changes nothing. usb=on makes the serial port (dwc3.c). The supply is not switched on here: if it is off,
   that is said, and it ends there. */
#include "../fs.h"
#include "dwc3.h"

enum { CHIP, AON, PMU, ANA, IPA, DISPC, DP, DPTX, PLL, TCA, CLOCKS, PLACES }; /* as in board.usb, where the power chip has none */
static_assert(PLACES <= countof(board.usb));
enum { SET_TO, WAIT_FOR, REST };
typedef struct {
    uint8_t place, how;
    uint16_t reg; /* REST: ms */
    uint32_t bits, value;
} Step;
enum : uint32_t { WHOLE = ~0u };
static const Step domain[] = {
    {PMU, SET_TO, 0x780, 1, 0}, {PMU, SET_TO, 0x3e0, 1 << 24, 1 << 24}, {PMU, WAIT_FOR, 0x548, 0x1f00, 0}, {AON, SET_TO, 0xcd8, 1, 1}, /* it does not sleep; it is there; we may touch it */
};
static const Step steps[] = {
    /* its bus at 192 MHz (with the 26 to begin with it would be too slow), the PLL of the USB 3 part */
    {DISPC, SET_TO, 0, 1 << 5, 1 << 5}, {CLOCKS, SET_TO, 0x28, 3, 1}, {DISPC, SET_TO, 0, 1 << 4, 1 << 4}, {PLL, SET_TO, 0x28, 1 << 8, 1 << 8}, {PLL, SET_TO, 0, 1u << 30, 0},
    /* clocks: the controller's, and what is around it */
    {IPA, SET_TO, 4, 7, 7}, {DISPC, SET_TO, 0, 0x1b, 0x1b},
    /* the wires are this controller's and not the other one's; the phy's clocks, its power, and out of its isolation */
    {AON, SET_TO, 0x190, 1 << 3, 1 << 3}, {AON, SET_TO, 0x138, 0x401400, 0x401400}, {AON, SET_TO, 4, 0x1300, 0x1300}, {AON, SET_TO, 0xd14, 1 << 2, 1 << 2},
    {AON, SET_TO, 0x350, 3, 0}, {ANA, SET_TO, 0x1c, 1, 0}, {AON, SET_TO, 0x190, 1 << 4, 0}, {AON, SET_TO, 0xd14, 1 << 1, 0},
    /* "there is a host": nobody looks at the 5 V */
    {AON, SET_TO, 0x204, 1 << 24, 1 << 24}, {ANA, SET_TO, 4, 1 << 16, 1 << 16}, {ANA, SET_TO, 0x10, WHOLE, 0x067bd1c0 /* how strong it sends, as in the device tree */},
    /* into the reset, all of it, and out again */
    {IPA, SET_TO, 0, 3, 3}, {AON, SET_TO, 0x10, 0x300, 0x300}, {DISPC, SET_TO, 4, 1 << 4, 1 << 4}, {0, REST, 25, 0, 0},
    {IPA, SET_TO, 0, 3, 0}, {AON, SET_TO, 0x10, 0x300, 0}, {DISPC, SET_TO, 4, 1 << 4, 0}, {DP, WAIT_FOR, 0x74, 1 << 2, 1 << 2},
    /* what decides about the plug's two sides: we are a device */
    {DPTX, SET_TO, 0xc08, 1, 1}, {TCA, SET_TO, 0x10, 0xffffffd1, 0x11}, {TCA, SET_TO, 0x20, 6, 6}, {TCA, SET_TO, 0x24, WHOLE, 0x3d090}, {TCA, SET_TO, 8, WHOLE, 0xffff}, {TCA, SET_TO, 4, 3, 3},
    {TCA, SET_TO, 0x14, 0x1f, 0x17}, {TCA, SET_TO, 0x18, 1 << 2, 1 << 2}, {0, REST, 20, 0, 0},
    {AON, SET_TO, 0x208, 1 << 3, 1 << 3}, {ANA, SET_TO, 0x20, 0xc, 0xc}, {ANA, SET_TO, 0xc, 0x18, 0}, {ANA, SET_TO, 4, 0xffff, 0},
    /* the power chip lets go of the two wires, on which it looks what kind of charger there is */
    {CHIP, SET_TO, 0x23a0, 0x4001, 0x4001},
};
static volatile uint32_t *at[PLACES];
static int64_t get(uint8_t place, uint32_t reg) { return place == CHIP ? chip_read(reg) : at[place][reg / 4]; }

static bool take(const Step *s, size_t n)
{
    for (size_t i = 0; i < n; i++, s++) {
        if (s->how == REST) {
            thread_sleep(s->reg * 1000000ull);
            continue;
        }
        int64_t v = get(s->place, s->reg);
        if (s->how == WAIT_FOR) {
            for (int k = 0; k < 500 && (v & s->bits) != s->value; k++) thread_sleep(1000000), v = get(s->place, s->reg);
            if ((v & s->bits) != s->value) return kprintf("usb: %d, %x stays %lx\n", s->place, s->reg, v), false;
            continue;
        }
        if (v < 0) return kprintf("usb: the power chip does not answer\n"), false;
        const uint32_t to = ((uint32_t)v & ~s->bits) | s->value;
        if (s->place == CHIP) chip_write(s->reg, to);
        else dsb(), at[s->place][s->reg / 4] = to, dsb();
    }
    return true;
}
static bool look(void) /* false: it cannot go on */
{
    const int off = chip_read(0x21e8), volts = chip_read(0x21ec), wires = chip_read(0x23a0);
    if (off < 0 || volts < 0 || wires < 0) return kprintf("usb: the power chip does not answer\n"), false;
    const int mv = 1200 + 10 * (volts & 0xff);
    kprintf("usb: vddusb33 is %s, at %d.%02d V; the wires are %s (%x)\n", off & 1 ? "off" : "on", mv / 1000, mv / 10 % 100, (wires & 0x4001) == 0x4001 ? "the phy's" : "the charger detector's", wires);
    kprintf("usb: its domain %lx (sleep %lx, by itself %lx, ours %lx); phy: mux %lx, clocks %lx %lx, power %lx, resets %lx, host %lx %lx\n", get(PMU, 0x548), get(PMU, 0x780), get(PMU, 0x3e0), get(AON, 0xcd8), get(AON, 0x190),
            get(AON, 0x138), get(AON, 4), get(AON, 0x350), get(AON, 0x10), get(AON, 0x204), get(AON, 0xd14));
    if (off & 1) return kprintf("usb: it is without its supply, and stays so\n"), false;
    return true;
}
void serial_typed(char c)
{
    const uint64_t f = irq_save();
    tty_input(c);
    irq_restore(f);
}
static void begin(void *)
{
    const char *s = cmdline_get("usb");
    if (!look() || !s || strcmp(s, "on")) return;
    if (take(domain, countof(domain)) && take(steps, countof(steps)) && dwc3_start(board.usb[CHIP]))
        for (;; thread_sleep(1000000)) dwc3_look();
    kprintf("usb: no serial port\n");
}
void usb_console(void)
{
    const char *s = cmdline_get("usb");
    if (!s || (strcmp(s, "on") && strcmp(s, "look"))) return;
    for (int i = AON; i < PLACES; i++)
        if (!board.usb[i] || !(at[i] = vm_map_mmio(board.usb[i], 0x3000, PTE_UC))) {
            kprintf("usb: the device tree does not say where %d is\n", i);
            return;
        }
    if (board.usb[CHIP]) thread_spawn(begin, nullptr, "usb", -1);
}
