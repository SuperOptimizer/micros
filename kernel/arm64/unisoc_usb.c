/* What the USB controller of the Anbernic RG Cube needs before it answers: a supply of the power chip, a power domain ("IPA"), clocks, and the part that drives the
   wires (the phy). Where it all is, the device tree says (boot.c); what the bits are and their order is known from Linux's drivers for it (ums9620-ipa-sys,
   phy-sprd-ums9620-ssphy). Only USB 2 is made to work; the part for USB 3 has to be awake nevertheless, or the controller does not come out of its reset.

   usb=look on the command line says how it all is, and changes nothing. usb=on makes the serial port (dwc3.c). Everything
   that is written is in the lists below; it is read back, and if it is not what it should be, all goes off again. Of the voltages none is changed, and of the
   register with the two wires only their two bits: the others are the charger detector's. */
#include "../fs.h"
#include "dwc3.h"

enum { CHIP, AON, PMU, ANA, IPA, DISPC, DP, DPTX, PLL, TCA, CLOCKS, PLACES }; /* as in board.usb, where the power chip has none */
static_assert(PLACES <= countof(board.usb));
enum { SET_TO, SAY_TO /* what it says then is something else */, PUSH /* the highest of the bits is a button: it comes out again when the others are taken */, WAIT_FOR, SEE, REST };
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
    {DPTX, SET_TO, 0xc08, 1, 1}, {TCA, SET_TO, 0x10, 0xffffffd1, 0x11}, {TCA, SET_TO, 0x20, 6, 6}, {TCA, SET_TO, 0x24, WHOLE, 0x3d090}, {TCA, SAY_TO, 8, WHOLE, 0xffff}, {TCA, SET_TO, 4, 3, 3},
    {TCA, PUSH, 0x14, 0x1f, 0x17}, {TCA, SET_TO, 0x18, 1 << 2, 1 << 2}, {0, REST, 20, 0, 0}, {TCA, SEE, 8, 3, 1 /* 2: it took too long; Linux goes on then, too */}, {TCA, SAY_TO, 8, WHOLE, 0xffff},
    {AON, SET_TO, 0x208, 1 << 3, 1 << 3}, {ANA, SET_TO, 0x20, 0xc, 0xc}, {ANA, SET_TO, 0xc, 0x18, 0}, {ANA, SET_TO, 4, 0xffff, 0},
};
/* off again, in Linux's order: isolated, "there is no host", no power, no clocks */
static const Step steps_off[] = {
    {ANA, SET_TO, 0x1c, 1, 1}, {AON, SET_TO, 0x204, 1 << 24, 0}, {AON, SET_TO, 0x190, 1 << 4, 1 << 4}, {AON, SET_TO, 0x350, 3, 3}, {AON, SET_TO, 0x138, 0x1400, 0}, {AON, SET_TO, 4, 0x300, 0},
    {AON, SET_TO, 0xd14, 1 << 2, 0}, {DISPC, SET_TO, 4, 1 << 4, 1 << 4}, {AON, SET_TO, 0xd14, 1 << 1, 1 << 1},
};
static const Step domain_off[] = {
    {DISPC, SET_TO, 0, 1 << 4, 1 << 4}, {PLL, SET_TO, 0x28, 1 << 8, 1 << 8}, {PLL, SET_TO, 0, 1u << 30, 1u << 30}, {DISPC, SET_TO, 0, 1 << 4, 0}, {CLOCKS, SET_TO, 0x28, 3, 0}, {DISPC, SET_TO, 0, 1 << 5, 0},
    {PMU, SET_TO, 0x780, 1, 1}, {AON, SET_TO, 0xcd8, 1, 0},
};
static const char *const names[PLACES] = {"chip", "aon", "pmu", "wires", "ipa", "around", "usb3", "usb3 too", "pll", "plug", "clocks"};
static volatile uint32_t *at[PLACES];
static int64_t get(uint8_t place, uint32_t reg) { return at[place][reg / 4]; }

static bool take(const Step *s, size_t n, bool all /* and not only up to what goes wrong */)
{
    bool good = true;
    for (size_t i = 0; i < n; i++, s++) {
        if (s->how == REST) {
            thread_sleep(s->reg * 1000000ull);
            continue;
        }
        const uint32_t was = (uint32_t)get(s->place, s->reg);
        if (s->how == SEE) {
            kprintf("usb: %s %x: %x, %s\n", names[s->place], s->reg, was, (was & s->bits) == s->value ? "as hoped" : "not as hoped");
            continue;
        }
        if (s->how != WAIT_FOR) dsb(), at[s->place][s->reg / 4] = (was & ~s->bits) | s->value, dsb();
        uint32_t is = (uint32_t)get(s->place, s->reg);
        for (int k = 0; k < 500 && s->how == WAIT_FOR && (is & s->bits) != s->value; k++) thread_sleep(1000000), is = (uint32_t)get(s->place, s->reg);
        const uint32_t button = s->how == PUSH ? 1u << (31 - __builtin_clz(s->bits)) : 0;
        const bool right = s->how == SAY_TO || (is & s->bits & ~button) == (s->value & ~button);
        kprintf("usb: %s %x: %x, %s%x%s\n", names[s->place], s->reg, was, s->how == WAIT_FOR || (was & s->bits) != s->value ? "now " : "as it was, ", is, right ? "" : ": WRONG");
        good &= right;
        if (!good && !all) return false;
    }
    return good;
}
/* The two wires of the plug: the charger detector's, which looks there what it is that charges us, or the phy's. */
enum { WIRES = 0x23a0, BOTH = 0x4001 };
static bool wires(uint32_t to, uint32_t *were) /* only these two bits */
{
    const int was = chip_read(WIRES);
    if (was < 0 || (to & ~(uint32_t)BOTH)) return false;
    if (were) *were = (uint32_t)was & BOTH;
    const uint32_t v = ((uint32_t)was & ~(uint32_t)BOTH) | to;
    if (v != (uint32_t)was) chip_write(WIRES, v), udelay(500);
    const int is = chip_read(WIRES);
    kprintf("usb: wires %x, now %x%s\n", was, is, is == (int)v ? "" : ": WRONG");
    if (is != (int)v) chip_write(WIRES, (uint32_t)was);
    return is == (int)v;
}
static enum { NOTHING, FED, DOMAIN, PHY, WIRED } done; /* how far it has come: only that is taken back */
static uint32_t wires_were;
static void off(void)
{
    if (done == NOTHING) return;
    bool good = true;
    if (done >= WIRED) good &= wires(wires_were, nullptr);
    if (done >= PHY) good &= take(steps_off, countof(steps_off), true);
    if (done >= DOMAIN) good &= take(domain_off, countof(domain_off), true);
    feed_off("vddusb33");
    done = NOTHING;
    kprintf("usb: off again%s\n", good ? "" : ", or not all of it");
}
static bool on(void)
{
    if (!feed_on("usb", "vddusb33")) return false;
    done = FED;
    if (get(PMU, 0x548) & 0x1f00) kprintf("usb: its domain is off\n");
    done = DOMAIN;
    if (!take(domain, countof(domain), false)) {
        /* what is inside may not be touched then: only the switch goes back */
        at[PMU][0x780 / 4] |= 1, at[AON][0xcd8 / 4] &= ~1u, done = FED;
        return false;
    }
    done = PHY;
    if (!take(steps, countof(steps), false)) return false;
    done = WIRED;
    return wires(BOTH, &wires_were);
}
static void look(void)
{
    const int feed = chip_read(0x21e8), volts = chip_read(0x21ec), w = chip_read(WIRES), mv = 1200 + 10 * (volts & 0xff);
    if (feed < 0 || volts < 0 || w < 0) kprintf("usb: the power chip does not answer\n");
    else kprintf("usb: vddusb33 is %s, at %d.%02d V; the wires are %s (%x)\n", feed & 1 ? "off" : "on", mv / 1000, mv / 10 % 100, (w & BOTH) == BOTH ? "the phy's" : "the charger detector's", w);
    kprintf("usb: its domain %lx (sleep %lx, by itself %lx, ours %lx); phy: mux %lx, clocks %lx %lx, power %lx, resets %lx, host %lx %lx\n", get(PMU, 0x548), get(PMU, 0x780), get(PMU, 0x3e0), get(AON, 0xcd8), get(AON, 0x190),
            get(AON, 0x138), get(AON, 4), get(AON, 0x350), get(AON, 0x10), get(AON, 0x204), get(AON, 0xd14));
}
void serial_typed(char c)
{
    const uint64_t f = irq_save();
    tty_input(c);
    irq_restore(f);
}
static _Atomic(int) running; /* 1: the thread is at it; 2: it is to end */
static void begin(void *)
{
    const char *s = cmdline_get("usb");
    look();
    if (!s || strcmp(s, "on")) return;
    atomic_store(&running, 1);
    if (on() && dwc3_start(board.usb[CHIP]))
        for (; atomic_load(&running) == 1; thread_sleep(1000000)) dwc3_look();
    else kprintf("usb: no serial port\n");
    if (done >= PHY) dwc3_stop();
    off();
    atomic_store(&running, 0);
}
void usb_console_end(void) /* the machine goes off, or begins again: all as it was */
{
    int is = 1;
    if (!atomic_compare_exchange_strong(&running, &is, 2)) return;
    for (int i = 0; i < 2000 && atomic_load(&running); i++) thread_sleep(1000000);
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
