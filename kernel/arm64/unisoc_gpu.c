/* Power for the T820's GPU: its rail, the voltages for its speeds, its clocks and its domain. What is written here can do harm, so all of it is in one table,
   and put() writes nothing that is not: a register, which bits, what they become. Before each the register is read, after it again, and if it does not say what
   it should, everything is taken back and the GPU stays off. The rail and these four voltages are all the owner has agreed to.

   Each address is known from two sources, the device tree and Linux (its glue for this chip, its regulator, clock and reset drivers), and was read under Linux while the
   GPU worked. In one the tree differs: "dcdc_gpu_pd" there is 0x201c of the SoC's power controller, which is where bits of 0x1c, about memories, are cleared; Linux switches the rail
   in 0x201c of the power chip, and the other stays 0. We never write the former. */
#include "../fs.h"
#include "mali.h"

enum { CHIP, POWER, VOLTS, GATES, WRAP, SPEED, PLACES };
static const char *const names[PLACES] = {"chip", "power", "volts", "gates", "gpu apb", "speed"};
static volatile uint32_t *at[PLACES]; /* all but the first */
typedef struct {
    uint8_t place;
    bool twice; /* others write there too: bits are set 0x1000 further on, and cleared 0x2000 */
    uint16_t reg;
    uint32_t bits, value;
} Put;
static const Put table[] = {
    /* the voltage of each step, in 3.125 mV: 0.65, 0.70, 0.75, 0.80 V */
    {VOLTS, false, 0x4ec, 0x1ff, 0xd0}, {VOLTS, false, 0x4ec, 0x1ff << 16, 0xe0 << 16}, {VOLTS, false, 0x4f0, 0x1ff, 0xf0}, {VOLTS, false, 0x4f0, 0x1ff << 16, 0x100 << 16},
    /* the hardware goes by them, not software */
    {VOLTS, false, 0xd84, 1 << 6, 0}, {VOLTS, false, 0x4b8, 1, 0},
    /* the rail DCDC_GPU: on, off */
    {CHIP, false, 0x201c, 1 << 3, 0}, {CHIP, false, 0x201c, 1 << 3, 1 << 3},
    /* its PLL: not forced off, forced on; and back */
    {POWER, false, 0xa20, 2, 0}, {POWER, false, 0xa20, 1, 1}, {POWER, false, 0xa20, 2, 2}, {POWER, false, 0xa20, 1, 0},
    /* its domain: not forced off; and back. Its reset */
    {POWER, false, 0x2c4, 1 << 25, 0}, {POWER, false, 0x2c4, 1 << 25, 1 << 25}, {POWER, true, 0xb98, 1 << 2, 1 << 2}, {POWER, true, 0xb98, 1 << 2, 0},
    /* its clocks: on, off */
    {GATES, true, 0, 1 << 11, 1 << 11}, {GATES, true, 0, 1 << 11, 0}, {WRAP, false, 0, 1 << 2, 1 << 2}, {WRAP, false, 0, 1 << 2, 0},
    /* its speed: number 3, 384 MHz, is to have the first voltage, 0.65 V (it has the second to begin with; Linux and the maker's driver both change that);
       changes are agreed with who sets the voltage; number 3, the most that the first voltage does for */
    {SPEED, false, 0x160, 0x3c0, 0}, {SPEED, false, 0x9ac, 3, 1}, {SPEED, false, 0x794, 7, 3},
};
static int64_t get(uint8_t place, uint32_t reg)
{
    if (place == CHIP) return chip_read(reg);
    return at[place] ? (int64_t)at[place][reg / 4] : -1;
}
static bool in_table(uint8_t place, uint32_t reg, uint32_t bits, uint32_t value, bool *twice)
{
    for (const Put *p = table; p < table + countof(table); p++)
        if (p->place == place && p->reg == reg && p->bits == bits && p->value == value) return *twice = p->twice, true;
    return false;
}
static bool quiet; /* it has gone well once: only what goes wrong is said */
static bool put(uint8_t place, uint32_t reg, uint32_t bits, uint32_t value)
{
    bool twice;
    if (!in_table(place, reg, bits, value, &twice)) return kprintf("gpu: %s %x is not to become %x: refused\n", names[place], reg, value), false;
    const int64_t was = get(place, reg);
    if (was < 0) return kprintf("gpu: %s %x cannot be read\n", names[place], reg), false;
    if (place == CHIP && (was & ~(int64_t)bits)) return kprintf("gpu: %s %x is %lx, with bits that are not ours: left alone\n", names[place], reg, was), false; /* other rails' */
    if ((was & bits) != value) {
        const uint32_t v = ((uint32_t)was & ~bits) | value;
        if (place == CHIP) {
            if (!chip_write(reg, v)) return kprintf("gpu: %s %x cannot be written\n", names[place], reg), false;
            udelay(500);
        } else if (twice)
            at[place][(reg + (value ? 0x1000 : 0x2000)) / 4] = bits;
        else
            at[place][reg / 4] = v;
        dsb();
    }
    const int64_t is = get(place, reg);
    const bool good = is >= 0 && (is & bits) == value && (twice || (is & ~(int64_t)bits) == (was & ~(int64_t)bits));
    if (!quiet || !good) kprintf("gpu: %s %x: %lx, %s%lx%s\n", names[place], reg, was, (was & bits) != value ? "now " : "as it was, ", is, good ? "" : ": WRONG");
    return good;
}
static bool volts(void) /* the rail's voltage is what we are for, as the power chip has it */
{
    const int v = chip_read(0x2054);
    if (v < 0) return kprintf("gpu: the chip does not say what its rail's voltage is\n"), false;
    if (!quiet || (v & 0x1ff) != 0xd0) kprintf("gpu: its rail is set to %u.%u mV\n", (v & 0x1ff) * 3125 / 1000, (v & 0x1ff) * 3125 % 1000 / 100);
    return (v & 0x1ff) == 0xd0;
}

static enum { NOTHING, RAIL, PLL, DOMAIN, CLOCK, ALL_OF_IT } done; /* how far it has come: only that is taken back */
void gpu_power_off(void)
{
    bool good = true;
    if (done == NOTHING) return;
    if (done >= ALL_OF_IT) good &= put(WRAP, 0, 1 << 2, 0);
    if (done >= CLOCK) good &= put(GATES, 0, 1 << 11, 0);
    if (done >= DOMAIN) good &= put(POWER, 0x2c4, 1 << 25, 1 << 25);
    udelay(50);
    if (done >= PLL) good &= put(POWER, 0xa20, 2, 2), good &= put(POWER, 0xa20, 1, 0);
    good &= put(CHIP, 0x201c, 1 << 3, 1 << 3);
    if (!quiet || !good) kprintf("gpu: power is off%s\n", good ? "" : ", or not all of it");
    quiet = good && done == ALL_OF_IT, done = NOTHING;
}
static bool speed(uint32_t most) /* as it is, that is a number whose entry says the first voltage, 0.65 V: which clock, and from bit 6 which voltage */
{
    const int64_t n = get(SPEED, 0x794) & 7, means = get(SPEED, 0x154 + 4 * (uint32_t)n);
    if (!quiet || n > most || means != n) kprintf("gpu: speed %lx, its clock and voltage %lx\n", n, means);
    return n <= most && means == n && volts();
}
static bool steps(bool fast)
{
    /* The voltages first, then the hardware goes by them: the other way round, as Linux has it, what the boot loader left there (0.55 V) would be asked for in between. */
    if (!volts() || !put(VOLTS, 0x4ec, 0x1ff, 0xd0) || !put(VOLTS, 0x4ec, 0x1ff << 16, 0xe0 << 16) || !put(VOLTS, 0x4f0, 0x1ff, 0xf0) || !put(VOLTS, 0x4f0, 0x1ff << 16, 0x100 << 16)) return false;
    if (!put(VOLTS, 0xd84, 1 << 6, 0) || !put(VOLTS, 0x4b8, 1, 0) || !volts()) return false;
    done = RAIL;
    if (!put(CHIP, 0x201c, 1 << 3, 0)) return false;
    thread_sleep(5000000);
    if (!volts()) return false;
    done = PLL;
    if (!put(POWER, 0xa20, 2, 0)) return false;
    udelay(100);
    if (!put(POWER, 0xa20, 1, 1)) return false;
    udelay(150);
    done = DOMAIN;
    if (!put(POWER, 0x2c4, 1 << 25, 0) || !put(POWER, 0xb98, 1 << 2, 1 << 2)) return false;
    udelay(10);
    if (!put(POWER, 0xb98, 1 << 2, 0)) return false;
    udelay(300);
    int i = 0;
    while (i < 200 && (get(POWER, 0x500) & 0x1f0000)) udelay(50), i++;
    if (!quiet || i == 200) kprintf("gpu: its domain says %lx after %d us\n", get(POWER, 0x500), i * 50);
    if (i == 200) return false; /* what is in it would not answer */
    done = CLOCK;
    if (!put(GATES, 0, 1 << 11, 1 << 11)) return false;
    udelay(10);
    done = ALL_OF_IT;
    if (!put(WRAP, 0, 1 << 2, 1 << 2)) return false;
    udelay(400);
    /* When the power comes it is number 1, 76.8 MHz, on the Cube. If more is wanted, 3: its entry is as it should be before it is used. */
    if (!speed(3)) return false;
    if (!fast) return true;
    if (!put(SPEED, 0x160, 0x3c0, 0)) return false;
    if (get(SPEED, 0x154 + 4 * 3) != 3) return kprintf("gpu: speed 3 is not what we know: %lx\n", get(SPEED, 0x154 + 4 * 3)), false;
    if (!put(SPEED, 0x9ac, 3, 1) || !put(SPEED, 0x794, 7, 3)) return false;
    udelay(200);
    return speed(3) && (get(SPEED, 0x794) & 7) == 3;
}
bool gpu_power_on(bool fast)
{
    const uint64_t where[PLACES] = {0, board.power, board.volts, board.gates, board.gpu_wrap, board.gpu_speed};
    for (int i = 1; i < PLACES; i++)
        if (!where[i] || (!at[i] && !(at[i] = vm_map_mmio(where[i], 0x3000, PTE_UC)))) return false;
    if (steps(fast)) return true;
    kprintf("gpu: that was not right: %s\n", done ? "off again" : "it stays off");
    return gpu_power_off(), false;
}
int gpu_heat(void) /* in thousandths of a degree. What this one chip's sensor is off by is in its fuses, which we do not ask: a few degrees */
{
    static volatile uint32_t *sensor;
    const uint32_t n = board.gpu_heat_sensor;
    if (!board.gpu_heat || !board.gates || (!at[GATES] && !(at[GATES] = vm_map_mmio(board.gates, 0x3000, PTE_UC)))) return GPU_NO_HEAT;
    if (!(at[GATES][8 / 4] >> board.gpu_heat_gate & 1)) return GPU_NO_HEAT; /* without its clock it would not answer, and that ends us */
    if (!sensor && !(sensor = vm_map_mmio(board.gpu_heat, 0x1000, PTE_UC))) return GPU_NO_HEAT;
    if (~sensor[0] & (1 | 1u << (2 + n))) return GPU_NO_HEAT; /* nobody has started it: Linux has, if we come from there */
    return (int)(sensor[(0x6c + 4 * n) / 4] & 0x3ff) * 247 - 66870;
}
int gpu_power_test(void) /* without touching anything: what is not in the table is refused */
{
    bool t;
    int wrong = 0;
    for (uint32_t v = 0; v < 0x200; v++) wrong += in_table(VOLTS, 0x4ec, 0x1ff, v, &t) != (v == 0xd0), wrong += in_table(VOLTS, 0x4f0, 0x1ff << 16, v << 16, &t) != (v == 0x100);
    for (uint32_t v = 0; v < 8; v++) wrong += (in_table(SPEED, 0x794, 7, v, &t) != (v == 3)) + (in_table(SPEED, 0x160, 0x3c0, v << 6, &t) != !v);
    wrong += in_table(CHIP, 0x2054, 0x1ff, 0xd0, &t) + in_table(CHIP, 0x201c, 1 << 4, 0, &t) + in_table(CHIP, 0x201c, 0xffff, 0, &t) + in_table(POWER, 0x201c, 1 << 3, 1 << 3, &t);
    wrong += put(VOLTS, 0x4ec, 0x1ff, 0xd1) + put(CHIP, 0x201c, 1 << 5, 1 << 5) + put(POWER, 0x201c, 1 << 3, 1 << 3);
    return wrong;
}
