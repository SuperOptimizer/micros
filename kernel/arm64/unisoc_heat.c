/* How warm the processors of a T820 are, and what is done about it, as the Anbernic RG Cube has it: a fan, less work, and at last off. Where things are, the
   device tree says (boot.c): eleven sensors near the processors, the GPU and what is beside it, of which the hottest counts, and the fan, which has a pin that
   feeds it and a channel of the pulse generator for its speed. What their registers are is known from Linux's drivers (sprd_thermal_r5p0, sprd-efuse, pwm-sprd).
   The processors' clocks and voltages are left alone: they rest, all at the same moments, for a part of the time (cpus_rest). */
#include "../k.h"
#include "pads.h"
#include "heat.h"

enum { UNKNOWN = -1000000, UNSEEN = 30 }; /* thousandths of a degree; and how much of the time the processors rest if nobody can say how warm they are */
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
    if (t == UNKNOWN) return (Measures){FAN_ALL, MAX(UNSEEN, was.rest), false}; /* nothing says how warm it is: all the wind there is, and not all the work */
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
/* What a sensor says is not a temperature yet: that is so many times slope, less offset. The fuses have how far the two are from what they should be. */
typedef struct {
    int slope, offset;
} Line;
static Line line_of(uint8_t slope, uint8_t offset) { return (Line){247 * ((int8_t)slope + 1000) / 1000, 66870 + (int8_t)offset * 250}; }
static uint32_t threshold(Line l, int t) { return (uint32_t)MIN((t + l.offset) / l.slope, 999); }
int heat_test(void) /* how many answers are wrong */
{
    static const struct {
        int t, fan, rest; /* from one to the next, as if it got warm and cool again */
        bool off;
    } way[] = {{40000, 0, 0, false},    {54999, 0, 0, false},    {55000, 110, 0, false},  {64999, 110, 0, false},  {65000, 180, 0, false},  {61000, 180, 0, false},
               {60999, 110, 0, false},  {48000, 110, 0, false},  {47999, 0, 0, false},    {54000, 0, 0, false},    {75000, 255, 0, false},  {84999, 255, 0, false},
               {85000, 255, 20, false}, {90000, 255, 45, false}, {97000, 255, 80, false}, {104999, 255, 80, false}, {105000, 255, 80, true}, {UNKNOWN, 255, 80, false},
               {86000, 255, 25, false}, {82000, 255, 20, false}, {81999, 255, 0, false},  {84000, 255, 0, false},  {71000, 255, 0, false},  {70999, 180, 0, false},
               {47000, 0, 0, false},    {UNKNOWN, 255, 30, false}, {50000, 110, 0, false}};
    Measures m = {0};
    int wrong = 0;
    for (unsigned i = 0; i < countof(way); i++) m = wanted(way[i].t, m), wrong += m.fan != way[i].fan || m.rest != way[i].rest || m.off != way[i].off;
    /* what the fuses can say: nothing at all, and the least and the most */
    const Line none = line_of(0, 0), least = line_of(0x80, 0x80), most = line_of(0x7f, 0x7f);
    wrong += none.slope != 247 || none.offset != 66870 || least.slope != 215 || least.offset != 34870 || most.slope != 278 || most.offset != 98620;
    return wrong + (threshold(none, 75000) != 574) + (threshold(none, 1000000) != 999);
}

/* ---- the fuses, in which is what each sensor is off by. They are only read ---- */

static volatile uint32_t *gates;
static bool fuses_read(uint32_t *words, uint32_t first, int n)
{
    enum { SWITCHES = 0x20 / 4, ERRORS, FORGET, MAGIC, POWER = 0x54 / 4, FED = 1, TWICE = 4 /* each is there two times */, LOCKING = 16, BURNS = 4, FREE = 0x55aa10c5 };
    enum { EFUSE = 1, LOCKS = 1 << 10 }; /* the clocks */
    if (!board.fuses || !gates) return false;
    volatile uint32_t *r = vm_map_mmio(board.fuses, PAGE, PTE_UC), *lock = vm_map_mmio(board.fuses_lock, 4, PTE_UC);
    const volatile uint32_t *fuse = vm_map_look(board.fuses + 0x1000 + 4 * (53 + first), 4 * (uint64_t)n); /* what is stored there is burnt in, for good */
    if (!r || !lock || !fuse) return false;
    const uint32_t off = (EFUSE | LOCKS) & ~gates[4 / 4];
    gates[0x1004 / 4] = EFUSE | LOCKS;
    dsb(), udelay(10);
    if (~gates[4 / 4] & (EFUSE | LOCKS)) return false; /* what has no clock does not answer, and that ends us */
    bool ok = false;
    for (int i = 0; i < 100 && !(ok = !*lock); i++) thread_sleep(1000000); /* (whoever reads a 0 has it: the modem's processors come here too) */
    if (ok) {
        const uint32_t was = r[SWITCHES] & ~(uint32_t)(FED | TWICE);
        if ((ok = !(was & LOCKING) && !(r[POWER] & BURNS) && !r[MAGIC])) { /* nobody is just burning some */
            r[SWITCHES] = was | FED;
            dsb(), thread_sleep(1200000);
            r[SWITCHES] = was | FED | TWICE;
            dsb();
            for (int i = 0; i < n; i++) words[i] = fuse[i];
            r[SWITCHES] = was | FED;
            r[SWITCHES] = was;
            dsb(), thread_sleep(1200000);
            if (r[ERRORS]) r[FORGET] = 0x3fff, ok = false;
        }
        *lock = FREE;
        dsb();
    }
    if (off) gates[0x2004 / 4] = off, dsb();
    return ok;
}

/* ---- the sensors ---- */

static volatile uint32_t *from[4], *pwm, *source;
static Line line[countof(board.heat)];
static void lines_find(void)
{
    enum { FIRST = 0x94 / 4, WORDS = 6 };
    uint32_t w[WORDS] = {0};
    const bool can = fuses_read(w, FIRST, WORDS);
    int known = 0;
    for (int i = 0; i < board.nheat; i++) {
        const uint32_t a = board.heat[i].slope, b = board.heat[i].offset;
        line[i] = (Line){247, 66870 - 9000}; /* nobody burnt it in, or it cannot be read: good to a few degrees on the one Cube there was to try */
        if (!can || a / 4 - FIRST >= WORDS || b / 4 - FIRST >= WORDS) continue;
        const uint32_t x = w[a / 4 - FIRST], y = w[b / 4 - FIRST];
        if (!x || !~x || !y || !~y) continue;
        line[i] = line_of((uint8_t)(x >> a % 4 * 8), (uint8_t)(y >> b % 4 * 8)), known++;
    }
    kprintf("heat: the fuses %s; what they are off by is known of %d of %d sensors\n", can ? "were read" : "cannot be read", known, board.nheat);
}
/* They run if Linux was here before us. If nobody has started them, we do, as it does. */
static uint32_t used(uint32_t gate) /* which of its eight */
{
    uint32_t m = 0;
    for (int i = 0; i < board.nheat; i++)
        if (board.heat[i].gate == gate) m |= 1u << board.heat[i].sensor;
    return m;
}
static void change(volatile uint32_t *r, uint32_t mask, uint32_t to) { *r = (*r & ~mask) | to, dsb(); }
static void sensors_start(uint32_t gate)
{
    enum { CONTROL, ALARMS, TELLS, EVERY = 0x1c / 4, SEEN, LIMIT = 0x3c / 4, AGAIN = 0x5c / 4, MODE, STATE, ON = 1, WATCHES = 2, TAKE = 1 << 12, TAKING = 1 << 13 };
    volatile uint32_t *r = from[gate];
    if (!(gates[8 / 4] >> gate & 1)) gates[0x1008 / 4] = 1u << gate, dsb(), udelay(10);
    if (!(gates[8 / 4] >> gate & 1)) return;
    if (!(~r[CONTROL] & (ON | used(gate) << 2))) return;
    change(&r[EVERY], 0xfffff, 0x800), change(&r[MODE], 0xf, 7), change(&r[AGAIN], 0xffff, 0x10);
    for (int i = 0; i < board.nheat; i++) {
        const uint32_t n = board.heat[i].sensor;
        if (board.heat[i].gate != gate) continue;
        change(&r[ALARMS], 0, 1u << n); /* (its interrupt goes nowhere here) */
        change(&r[LIMIT + n], 0xfffff, threshold(line[i], 120000) << 10 | threshold(line[i], 75000));
        change(&r[CONTROL], 0, 1u << (2 + n));
    }
    int us = 0;
    while (r[CONTROL] & TAKING && us < 700) udelay(10), us += 10;
    if (us < 700) {
        change(&r[CONTROL], 0, WATCHES), change(&r[CONTROL], 0, TAKE);
        change(&r[TELLS], 0, 4);
        r[SEEN] = 0x1ffffff;
        change(&r[CONTROL], 0, ON);
        for (int i = 0; i < 60 && (r[STATE] & 1); i++) thread_sleep(10000000); /* until it has measured once */
    }
    kprintf("heat: sensors %x at %lx %s\n", used(gate), vm_resolve((uint64_t)r), us < 700 && !(r[STATE] & 1) ? "started" : "do not start");
}
static int warmth(int i)
{
    const uint32_t n = board.heat[i].sensor, gate = board.heat[i].gate;
    if (!gates || !(gates[8 / 4] >> gate & 1)) return UNKNOWN; /* without its clock it would not answer, and that ends us */
    if (!from[gate] || (~from[gate][0] & (1 | 1u << (2 + n)))) return UNKNOWN;
    const int t = (int)(from[gate][(0x6c + 4 * n) / 4] & 0x3ff) * line[i].slope - line[i].offset;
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
    for (const char *c = s; c && !wave && *c >= '0' && *c <= '9' && more < 100; c++) more = more * 10 + *c - '0';
    more *= 1000;
    lines_find();
    for (int i = 0; i < board.nheat; i++) {
        const uint32_t gate = board.heat[i].gate;
        if (!gates || from[gate] || !(from[gate] = vm_map_mmio(board.heat[i].at, PAGE, PTE_UC))) continue;
        sensors_start(gate);
    }
    int answer = 0;
    for (int i = 0; i < board.nheat; i++) {
        const int t = warmth(i);
        answer += t != UNKNOWN;
        if (s) kprintf("heat: %s: slope %d, offset %d; at %d degrees%s\n", board.heat[i].name, line[i].slope, line[i].offset, t == UNKNOWN ? 0 : t / 1000, t == UNKNOWN ? ", or rather: no answer" : "");
    }
    kprintf("heat: %d of %d sensors answer; %s\n", answer, board.nheat, !pwm ? "no fan" : source && (*source & 7) == 1 ? "a fan" : "a fan, all or nothing: its clock is another than we know");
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
    thread_spawn(heat, nullptr, "heat", -1);
}
