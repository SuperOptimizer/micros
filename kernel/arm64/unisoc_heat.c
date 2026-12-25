/* How warm the processors of a T820 are, and what is done about it, as the Anbernic RG Cube has it: a fan, less work, and at last off. Where things are, the
   device tree says (boot.c): eleven sensors near the processors, the GPU and what is beside it, of which the hottest counts, and the fan, which has a pin that
   feeds it and a channel of the pulse generator for its speed. What their registers are is known from Linux's drivers (sprd_thermal_r5p0, pwm-sprd).
   The processors' clocks and voltages are left alone: they rest, all at the same moments, for a part of the time (cpus_rest). */
#include "../k.h"
#include "pads.h"
#include "heat.h"

enum { UNKNOWN = -1000000, MARGIN = 9000 }; /* thousandths of a degree. What a sensor is off by is in the chip's fuses, which we do not ask: beside Linux, which
                                               does, the GPU's said 7 to 9 degrees too little on the one Cube there was to try. The others are taken to be like it */
enum { FAN_LOW = 110, FAN_MORE = 180, FAN_ALL = 255 };
enum { HOT = 85000, COOLER = 82000, TOO_HOT = 105000 }; /* the maker's own limits are 85 and 110 */

/* ---- what is to be done ---- */

typedef struct {
    int fan;  /* of 255 */
    int rest; /* of 100: how much of the time the processors do nothing */
    bool off;
} Measures;
static Measures wanted(int t, Measures was)
{
    if (t == UNKNOWN) return (Measures){FAN_ALL, was.rest, false}; /* nothing says how warm it is: all the wind there is */
    Measures m = {.off = t >= TOO_HOT};
    /* the fan: on from 55 degrees and off under 48; between its speeds there are four degrees in which it stays as it is */
    if (t >= 75000 || (t >= 71000 && was.fan == FAN_ALL))
        m.fan = FAN_ALL;
    else if (t >= 65000 || (t >= 61000 && was.fan >= FAN_MORE))
        m.fan = FAN_MORE;
    else if (t >= 55000 || (t >= 48000 && was.fan))
        m.fan = FAN_LOW;
    /* a fifth of the time at first, a twentieth more for each degree, and never more than four fifths: something has to go on, if only to switch it off */
    if (t >= HOT || (t >= COOLER && was.rest)) m.rest = MIN(80, 20 + MAX(0, t - HOT) / 1000 * 5);
    return m;
}
int heat_test(void) /* how many answers are wrong */
{
    static const struct {
        int t, fan, rest; /* from one to the next, as if it got warm and cool again */
        bool off;
    } way[] = {{40000, 0, 0, false},    {54999, 0, 0, false},    {55000, 110, 0, false},  {64999, 110, 0, false},  {65000, 180, 0, false},  {61000, 180, 0, false},
               {60999, 110, 0, false},  {48000, 110, 0, false},  {47999, 0, 0, false},    {54000, 0, 0, false},    {75000, 255, 0, false},  {84999, 255, 0, false},
               {85000, 255, 20, false}, {90000, 255, 45, false}, {97000, 255, 80, false}, {104999, 255, 80, false}, {105000, 255, 80, true}, {UNKNOWN, 255, 80, false},
               {86000, 255, 25, false}, {82000, 255, 20, false}, {81999, 255, 0, false},  {84000, 255, 0, false},  {71000, 255, 0, false},  {70999, 180, 0, false},
               {47000, 0, 0, false},    {UNKNOWN, 255, 0, false}};
    Measures m = {0};
    int wrong = 0;
    for (unsigned i = 0; i < countof(way); i++) m = wanted(way[i].t, m), wrong += m.fan != way[i].fan || m.rest != way[i].rest || m.off != way[i].off;
    return wrong;
}

/* ---- the sensors ---- */

static volatile uint32_t *gates, *from[4], *pwm, *source;
static int warmth(int i)
{
    const uint32_t n = board.heat[i].sensor, gate = board.heat[i].gate;
    if (!gates || !(gates[8 / 4] >> gate & 1)) return UNKNOWN; /* without its clock it would not answer, and that ends us */
    if (!from[gate] && !(from[gate] = vm_map_mmio(board.heat[i].at, PAGE, PTE_UC))) return UNKNOWN;
    if (~from[gate][0] & (1 | 1u << (2 + n))) return UNKNOWN; /* nobody has started it: Linux has, if we come from there */
    const int t = (int)(from[gate][(0x6c + 4 * n) / 4] & 0x3ff) * 247 - 66870 + MARGIN;
    return t > -40000 && t < 150000 ? t : UNKNOWN; /* (it is made for no more) */
}
static int hottest(int *which)
{
    int most = UNKNOWN;
    for (int i = 0; i < board.nheat; i++) {
        const int t = warmth(i);
        if (t > most) most = t, *which = i;
    }
    return most;
}

/* ---- the fan ---- */

static void fan(int of255)
{
    enum { DIVIDE, PERIOD, ON, ENABLE = 0x18 / 4 };
    if (!pwm || !gates) return;
    volatile uint32_t *c = pwm + board.fan_channel * 0x20 / 4;
    gates[0x1008 / 4] = 1u << (25 + board.fan_channel); /* its clock; what is written here only sets */
    dsb();
    if (of255 && (!source || (*source & 7) != 1)) of255 = 255; /* not from the crystal: how long a pulse would be, we do not know, but all of the time is all of the time */
    c[DIVIDE] = 3, c[PERIOD] = 255, c[ON] = (uint32_t)of255, c[ENABLE] = 1; /* 26 MHz / 4 / 255: 39 us */
    dsb();
    pin_put(board.fan_pin, of255 != 0);
}

/* ---- all of it, once a second ---- */

static void heat(void *)
{
    thread_rank(this_thread(), 1, 100); /* before any program */
    /* To see it at work without heating anything: heat=30 pretends 30 degrees more, heat=wave one more each second until it seems to be 100, and then back. */
    const char *s = cmdline_get("heat");
    const bool wave = s && !strncmp(s, "wave", 4);
    int more = 0, step = wave, too_hot = 0;
    for (; s && !wave && *s >= '0' && *s <= '9' && more < 100; s++) more = more * 10 + *s - '0';
    more *= 1000;
    Measures is = {0};
    for (bool first = true;; first = false) {
        int which = 0, t = hottest(&which);
        if (t != UNKNOWN) t += more;
        if (step) {
            if (t >= 100000) step = -1;
            more += step * 1000;
            if (more <= 0) more = step = 0, kprintf("heat: nothing is pretended any more\n");
        }
        const Measures m = wanted(t, is);
        if (first || m.fan != is.fan || m.rest / 20 != is.rest / 20) {
            char is_at[64] = "no sensor answers";
            if (t != UNKNOWN) ksnprintf(is_at, sizeof is_at, "%d degrees%s (%s)", t / 1000, more ? ", some of them pretended" : "", board.heat[which].name);
            kprintf("heat: %s; the fan at %d of 255, the processors rest %d of 100\n", is_at, m.fan, m.rest);
        }
        if (m.rest != is.rest) cpus_rest(m.rest);
        if (first || m.fan != is.fan) {
            if (m.fan && !is.fan) fan(FAN_ALL), thread_sleep(1000000000ull); /* so that it starts at all */
            fan(m.fan);
        }
        is = m;
        too_hot = m.off ? too_hot + 1 : 0;
        if (too_hot == 2) { /* not for one odd answer */
            kprintf("heat: %d degrees are too many\n", t / 1000);
            poweroff();
        }
        thread_sleep(1000000000ull);
    }
}
void heat_start(void)
{
    if (!board.nheat && !board.fan_pin) return;
    if (board.gates) gates = vm_map_mmio(board.gates, 0x3000, PTE_UC);
    if (board.fan_pin && board.pwm) pwm = vm_map_mmio(board.pwm, PAGE, PTE_UC);
    if (board.fan_pin && board.clocks) source = vm_map_mmio(board.clocks, PAGE, PTE_UC);
    if (source) source += (0x40 + 12 * board.fan_channel) / 4;
    int answer = 0;
    for (int i = 0; i < board.nheat; i++) answer += warmth(i) != UNKNOWN;
    kprintf("heat: %d of %d sensors answer; %s\n", answer, board.nheat, !pwm ? "no fan" : source && (*source & 7) == 1 ? "a fan" : "a fan, all or nothing: its clock is another than we know");
    thread_spawn(heat, nullptr, "heat", -1);
}
