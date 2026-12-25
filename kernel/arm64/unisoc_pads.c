/* The sticks of the Anbernic RG Cube with its L2 and R2, which a small processor of its own measures and tells us over a serial bus (SPI), and its touch screen,
   a Goodix GT9xx on another one (I2C). Where all that is, the device tree says (boot.c). What the registers are and in what order they want to be written is known
   from Linux's drivers (spi-sprd, i2c-sprd, goodix), what the small processor says from watching the maker's.
   Both buses are asked every few milliseconds, and no interrupt is used: what is there to be moved fits into what they hold by themselves.
   What feeds them is switched on if it is off, as it is (feed_on); if they do not answer it goes off again. */
#include "../fs.h"
#include "pads.h"

static volatile uint32_t *spi, *i2c, *pins;

/* ---- what they need ---- */

enum { VALUE, SEEN, OUT, LISTENS = 0x28 / 4 }; /* a pin's, 16 of them to a bank */
static volatile uint32_t *bank(uint32_t n) { return pins + n / 16 * 0x80 / 4; }
static bool pin(uint32_t n) { return bank(n)[VALUE] >> n % 16 & 1; }
static bool pin_out(uint32_t n) { return bank(n)[OUT] >> n % 16 & 1; }
static Spin pins_lock; /* (sixteen share their registers) */
void pin_put(uint32_t n, bool high)
{
    const uint32_t bit = 1u << n % 16;
    const uint64_t f = spin_lock(&pins_lock);
    bank(n)[SEEN] |= bit;
    bank(n)[VALUE] = (bank(n)[VALUE] & ~bit) | (high ? bit : 0);
    bank(n)[OUT] |= bit;
    bank(n)[VALUE] = (bank(n)[VALUE] & ~bit) | (high ? bit : 0); /* (in case it only takes that from one that is an output) */
    dsb();
    spin_unlock(&pins_lock, f);
}
static void pin_hear(uint32_t n)
{
    const uint32_t bit = 1u << n % 16;
    const uint64_t f = spin_lock(&pins_lock);
    bank(n)[OUT] &= ~bit, bank(n)[LISTENS] |= bit, bank(n)[SEEN] |= bit;
    spin_unlock(&pins_lock, f);
}
static volatile uint32_t *awake(uint64_t gates, uint32_t bits, uint32_t reset, uint64_t clock, uint64_t at) /* its clock runs, with 26 MHz; its registers answer */
{
    volatile uint32_t *g = vm_map_mmio(gates, 0x3000, PTE_UC), *c = vm_map_mmio(clock & ~(PAGE - 1), PAGE, PTE_UC), *r = vm_map_mmio(at, PAGE, PTE_UC);
    if (!g || !c || !r) return nullptr;
    c += (clock & (PAGE - 1)) / 4;
    c[0] &= ~3u, c[-1] &= ~7u; /* from the crystal; not divided */
    g[0x1000 / 4] = bits; /* what is written here only sets, and 0x1000 further on only clears */
    dsb();
    udelay(10);
    if (reset) g[0x1004 / 4] = reset, dsb(), udelay(10), g[0x2004 / 4] = reset, dsb(), udelay(10);
    return r;
}
static bool until(volatile uint32_t *r, uint32_t bit, bool set, uint32_t us)
{
    for (uint32_t i = 0; i < us / 10; i++) {
        if (!(*r & bit) == !set) return true;
        udelay(10);
    }
    return false;
}

/* ---- the sticks ---- */

static bool swap64(const uint8_t *out, uint8_t *in) /* while one goes out the other comes in, 32 bytes at a time, as many as the controller holds */
{
    enum { DIVIDE = 1, SHAPE, WAY, GAP = 0x1c / 4, CLEAR = 0x24 / 4, EVENTS = 0x28 / 4, STATE = 0x34 / 4, EMPTY = 0x48 / 4, WIRES = 0x4c / 4, MANY = 0x54 / 4, FEW };
    enum { SENT = 1 << 8, BUSY = 1 << 8, SELECT = 0xf << 8, FIRST = 1 << 8, BOTH = 3 << 12 };
    const uint32_t shape = (spi[SHAPE] & ~(1u << 13 | 0x1f << 2 | 3)) | 8 << 2 /* bits */ | 2 /* they change when the clock falls */ | SELECT;
    spi[SHAPE] = shape;
    spi[GAP] = 1, spi[EMPTY] = 1, spi[EMPTY] = 0;
    spi[WIRES] &= ~(1u << 15 | 7 << 3);
    spi[DIVIDE] = 10; /* 26 MHz / 2 / 11: 1.18 MHz, of at most 1.2 */
    spi[WAY] = (spi[WAY] & ~(uint32_t)BOTH) | BOTH;
    spi[CLEAR] = SENT;
    spi[SHAPE] = shape & ~(uint32_t)FIRST;
    dsb();
    bool ok = true;
    for (int i = 0; i < 64 && ok; i += 32) {
        spi[MANY] &= ~0xfu, spi[FEW] = 32;
        for (int k = 0; k < 32; k++) *(volatile uint8_t *)spi = out[i + k];
        dsb();
        thread_sleep(240 * 1000ull); /* that is what it takes */
        ok = until(spi + EVENTS, SENT, true, 3000) && until(spi + STATE, BUSY, false, 1000);
        spi[CLEAR] = SENT;
        for (int k = 0; k < 32 && ok; k++) in[i + k] = *(volatile uint8_t *)spi;
    }
    spi[WAY] &= ~(uint32_t)BOTH, spi[SHAPE] = shape;
    return ok;
}
bool sticks_said(const uint8_t *in, uint16_t axis[AXES]) /* false: that is not what it says when all is well */
{
    static const uint8_t at[AXES] = {[LEFT_X] = 36, [LEFT_Y] = 34, [RIGHT_X] = 40, [RIGHT_Y] = 38, [L2] = 42, [R2] = 44};
    uint32_t sum = 0;
    for (int i = 34; i < 46; i++) sum += in[i];
    if (in[32] != 0x5a || in[33] != 0x3a || sum != (in[46] | (uint32_t)in[47] << 8)) return false;
    for (int i = 0; i < AXES; i++) axis[i] = (uint16_t)(in[at[i]] | in[at[i] + 1] << 8);
    return true;
}
static bool sticks_ask(uint16_t axis[AXES])
{
    static const uint8_t ask[64] = {0x5a, 0x3a, 0x66, 0x66, 0, 0xd, 0xa};
    uint8_t in[64] = {0};
    return swap64(ask, in) && sticks_said(in, axis);
}
static bool sticks_wake(uint16_t axis[AXES])
{
    const typeof(board.pads) *p = &board.pads;
    if (!pin(p->stick_power) || !pin_out(p->stick_power)) {
        pin_put(p->stick_power, true);
        if (!pin(p->stick_power) || !pin_out(p->stick_power)) return kprintf("sticks: their power does not come on\n"), false;
        kprintf("sticks: pin %u is high now\n", p->stick_power);
    }
    if (!(spi = awake(p->spi_gates, 1 << 5 | 1 << 18, 0, p->spi_clock, p->spi))) return false;
    for (int i = 0; i < 5; i++, thread_sleep(8 * 1000000ull))
        if (sticks_ask(axis)) return true; /* it runs already */
    pin_put(p->stick_wake, true), pin_put(p->stick_reset, false);
    thread_sleep(10 * 1000000ull);
    pin_put(p->stick_reset, true);
    for (int i = 0; i < 50; i++) {
        thread_sleep(10 * 1000000ull);
        if (sticks_ask(axis)) return kprintf("sticks: they answer %d ms after a reset\n", 10 * i + 10), true;
    }
    return kprintf("sticks: no answer\n"), false;
}
static bool sticks_find(uint16_t axis[AXES])
{
    const typeof(board.pads) *p = &board.pads;
    if (!p->spi) return false;
    kprintf("sticks: pin %u, their power, is %s%s; reset %d, wake %d; pins %u, %u, %u are %d, %d, %d\n", p->stick_power, pin(p->stick_power) ? "high" : "low", pin_out(p->stick_power) ? "" : " and not ours", pin(p->stick_reset),
            pin(p->stick_wake), p->stick_more[0], p->stick_more[1], p->stick_more[2], pin(p->stick_more[0]), pin(p->stick_more[1]), pin(p->stick_more[2]));
    const uint32_t bit = 1u << p->stick_power % 16;
    const bool was = pin(p->stick_power), was_out = pin_out(p->stick_power);
    if (!feed_on("sticks", p->stick_supply)) return false;
    if (sticks_wake(axis)) return true;
    pin_put(p->stick_power, was); /* as it was */
    const uint64_t f = spin_lock(&pins_lock);
    if (!was_out) bank(p->stick_power)[OUT] &= ~bit;
    spin_unlock(&pins_lock, f);
    return feed_off(p->stick_supply), false;
}

/* ---- the touch screen ---- */

enum { ONCE = 8 }; /* bytes: less than its queue holds, so that there is nothing to do in the middle */
static bool piece(bool in, uint8_t *p, uint32_t n, bool last) /* to or from it; if not the last, the bus stays ours */
{
    enum { CONTROL, WHO, COUNT, IN, OUT_, STATE, HIGH_LOW = 0x20 / 4, HIGH_LOW2, HOLD, EMPTY };
    enum { GO = 1, TELL = 2, ENABLE = 4, READ = 8, GOES_ON = 1 << 20, BASE = 15 << 16 | 4 << 12 | 1 << 8 | ENABLE | TELL };
    enum { REFUSED = 2, DONE = 4 };
    i2c[HIGH_LOW] = 12 << 16 | 18, i2c[HIGH_LOW2] = 0, i2c[HOLD] = 15; /* 26 MHz / 4 / 16: 400 kHz, two fifths of it high */
    i2c[EMPTY] = 1;
    i2c[STATE] &= ~(uint32_t)(DONE | REFUSED);
    i2c[WHO] = (uint32_t)board.pads.touch_at << 1, i2c[COUNT] = n;
    const uint32_t c = BASE | (in ? READ : 0) | (in || last ? 0 : GOES_ON);
    i2c[CONTROL] = c;
    for (uint32_t i = 0; i < n && !in; i++) *(volatile uint8_t *)(i2c + OUT_) = p[i];
    dsb();
    i2c[CONTROL] = c | GO;
    udelay(25 * (n + 1));
    const bool done = until(i2c + STATE, DONE, true, 5000), ok = done && !(i2c[STATE] & REFUSED);
    for (uint32_t i = 0; i < n && in && ok; i++) p[i] = *(volatile uint8_t *)(i2c + IN);
    i2c[CONTROL] = c, i2c[STATE] &= ~(uint32_t)(DONE | REFUSED);
    return ok;
}
static bool touch_read(uint32_t at, uint8_t *p, uint32_t n)
{
    for (uint32_t i = 0; i < n; i += ONCE) {
        uint8_t a[2] = {(uint8_t)((at + i) >> 8), (uint8_t)(at + i)};
        if (!piece(false, a, 2, false) || !piece(true, p + i, n - i < ONCE ? n - i : ONCE, true)) return false;
    }
    return true;
}
enum { NAME = 0x8140, READY = 0x814e, POINTS };
static bool touch_name(void)
{
    uint8_t s[7] = {0};
    if (!touch_read(NAME, s, 6) || s[0] != '9') return false;
    kprintf("touch: a GT%c%c%c%c, version %x%02x\n", s[0], s[1], s[2], s[3] ? s[3] : ' ', s[5], s[4]);
    return true;
}
static bool touch_wake(void)
{
    const typeof(board.pads) *p = &board.pads;
    if (!(i2c = awake(p->i2c_gates, 1 << 13, 1 << 19, p->i2c_clock, p->i2c))) return false;
    pin_hear(p->touch_irq);
    if (touch_name()) return true;
    /* Once more from the start. What its interrupt line is then says which of its two addresses it takes; low for a while after that: go. */
    pin_put(p->touch_reset, false);
    thread_sleep(20 * 1000000ull);
    pin_put(p->touch_irq, p->touch_at == 0x14);
    udelay(1000);
    pin_put(p->touch_reset, true);
    thread_sleep(10 * 1000000ull);
    pin_put(p->touch_irq, false);
    thread_sleep(50 * 1000000ull);
    pin_hear(p->touch_irq);
    for (int i = 0; i < 10; i++, thread_sleep(20 * 1000000ull))
        if (touch_name()) return true;
    return kprintf("touch: no answer\n"), false;
}
static bool touch_find(void)
{
    const typeof(board.pads) *p = &board.pads;
    if (!p->i2c) return false;
    kprintf("touch: reset %d, its interrupt %d\n", pin(p->touch_reset), pin(p->touch_irq));
    if (!feed_on("touch", p->touch_supply)) return false;
    return touch_wake() || (feed_off(p->touch_supply), false);
}
int touch_said(const uint8_t *in, int n, Finger f[FINGERS]) /* n: how many it says there are. Who is not among them has gone */
{
    uint32_t here = 0;
    for (int i = 0; i < n; i++, in += 8) {
        const uint32_t who = in[0] & 0xf, x = in[1] | (uint32_t)in[2] << 8, y = in[3] | (uint32_t)in[4] << 8;
        if (who >= FINGERS || x > board.pads.wide || y > board.pads.high) continue;
        f[who].x = (uint16_t)x, f[who].y = (uint16_t)y, here |= 1u << who;
    }
    for (int i = 0; i < FINGERS; i++) f[i].down = here >> i & 1;
    return __builtin_popcount(here);
}
static int touch_ask(Finger f[FINGERS]) /* 1: something new; 0: not; -1: no answer */
{
    uint8_t state, in[FINGERS * 8], none[3] = {READY >> 8, READY & 0xff, 0};
    if (!touch_read(READY, &state, 1)) return -1;
    if (!(state & 0x80)) return 0;
    const int n = state & 0xf;
    const bool ok = n <= FINGERS && touch_read(POINTS, in, 8 * (uint32_t)n);
    if (!piece(false, none, 3, true)) return -1; /* seen: it may go on */
    if (ok) touch_said(in, n, f);
    return ok;
}

/* ---- both ---- */

int32_t stick_value(int axis, uint16_t now, uint16_t rest) /* up is more here, and less for programs */
{
    const int32_t v = (now - rest) * 8;
    if (axis >= L2) return MIN(v < 0 ? -v : v, PULL_FAR); /* (which way it goes is not said) */
    return MAX(-STICK_FAR, MIN(axis == LEFT_Y || axis == RIGHT_Y ? -v : v, STICK_FAR - 1));
}
static Input *glass_make(void) /* the places are the picture's in memory, not those of who holds the machine: the panel, and what is touched, are mounted a quarter turn round */
{
    enum { I2C = 0x18, GOODIX = 0x416 };
    Input *d = input_new("Goodix Capacitive TouchScreen", "input/ts", I2C, GOODIX, 911, 0x1060);
    if (d) input_fingers(d, FINGERS, (int32_t)board.pads.high, (int32_t)board.pads.wide);
    return d && input_there(d) ? d : nullptr;
}
static int side(int v, int was, int far) { return v > far ? 1 : v < -far ? -1 : v < far / 2 && v > -far / 2 ? 0 : was; } /* (what is in between changes nothing) */
static void pads(void *)
{
    static const char *const names[AXES] = {"left, x", "left, y", "right, x", "right, y", "L2", "R2"};
    uint16_t rest[AXES], now[AXES];
    Finger f[FINGERS] = {0}, was[FINGERS] = {0};
    int is[AXES] = {0}, bad = 0, mute = 0;
    uint64_t again = 0;
    const bool say = cmdline_get("buttons");
    bool sticks = sticks_find(rest), touch = touch_find();
    Input *const pad = joypad(), *const glass = touch ? glass_make() : nullptr;
    if (sticks) kprintf("sticks: at rest %u %u, %u %u; L2 %u, R2 %u\n", rest[LEFT_X], rest[LEFT_Y], rest[RIGHT_X], rest[RIGHT_Y], rest[L2], rest[R2]);
    for (uint32_t round = 0; sticks || touch; round++, thread_sleep(8 * 1000000ull)) {
        if (sticks && sticks_ask(now)) {
            bad = 0;
            static const uint16_t codes[AXES] = {ABS_X, ABS_Y, ABS_RX, ABS_RY, ABS_Z, ABS_RZ};
            for (int i = 0; i < AXES; i++) input_say(pad, EV_ABS, codes[i], stick_value(i, now[i], rest[i]));
            input_end(pad);
            const bool taken = input_taken(pad);
            for (int i = 0; i < AXES; i++) {
                int v = now[i] - rest[i];
                if (i >= L2 && v < 0) v = -v; /* (which way it goes is not said) */
                const int s = side(v, is[i], i >= L2 ? 400 : 1000);
                if (s != is[i] && say) kprintf("sticks: %s: %d\n", names[i], v);
                const bool new = s && s != is[i];
                if (new || (s && i <= LEFT_Y && now_ns() > again)) { /* the left one is the arrows on the console, again and again */
                    const char *k = i == LEFT_X ? (s > 0 ? "\33[C" : "\33[D") : i == LEFT_Y ? (s > 0 ? "\33[A" : "\33[B") : i == L2 ? "\33[H" : i == R2 ? "\33[F" : nullptr;
                    if (k && !taken) tty_key(k, strlen(k));
                    if (i <= LEFT_Y) again = now_ns() + (new ? 400 : 100) * 1000000ull;
                }
                is[i] = s;
            }
        } else if (sticks && ++bad == 100)
            sticks = false, kprintf("sticks: they say nothing any more\n");
        if (!touch || round & 1) continue;
        const int t = touch_ask(f);
        if (t < 0 && ++mute == 100) touch = false, kprintf("touch: it says nothing any more\n");
        if (t >= 0) mute = 0;
        for (int i = 0; i < FINGERS && t > 0; i++) {
            if (say && f[i].down != was[i].down) kprintf("touch: finger %d %s at %u, %u\n", i, f[i].down ? "down" : "up", f[i].x, f[i].y);
            if (f[i].down || was[i].down) input_finger(glass, i, f[i].down, (int32_t)MIN(f[i].y, board.pads.high - 1), (int32_t)MIN(f[i].x, board.pads.wide - 1));
            was[i] = f[i];
        }
        if (t > 0) input_end(glass);
    }
}
void pads_start(volatile uint32_t *p)
{
    if ((pins = p) && (board.pads.spi || board.pads.i2c)) thread_spawn(pads, nullptr, "pads", -1);
}
static int values_test(void)
{
    int wrong = 0;
    static const struct { uint8_t axis; uint16_t now, rest; int32_t is; } a[] = {{LEFT_X, 0, 1971, -15768}, {LEFT_X, 4095, 1971, 16383}, {LEFT_Y, 4095, 1882, -16384}, {LEFT_Y, 100, 1882, 14256}, {RIGHT_Y, 2075, 2074, -8}, {L2, 1840, 1840, 0}, {L2, 100, 1840, 13920}, {R2, 3648, 1848, 14300}};
    for (unsigned i = 0; i < countof(a); i++) wrong += stick_value(a[i].axis, a[i].now, a[i].rest) != a[i].is;
    return wrong;
}
int pads_test(void) /* what they say, without them */
{
    uint8_t in[64] = {[32] = 0x5a, 0x3a, 0x34, 0x02, 0x00, 0x08, 0xff, 0x0f, 0x01, 0x00, 0x10, 0x01, 0x20, 0x02}, point[16] = {3, 0x2c, 1, 0xff, 1, 9, 0, 0, 0, 0xff, 0xff, 1, 0};
    uint16_t a[AXES];
    Finger f[FINGERS] = {[5] = {.down = true}};
    int wrong = 0;
    uint32_t sum = 0;
    for (int i = 34; i < 46; i++) sum += in[i];
    in[46] = (uint8_t)sum, in[47] = (uint8_t)(sum >> 8);
    wrong += !sticks_said(in, a) || a[LEFT_Y] != 0x234 || a[LEFT_X] != 0x800 || a[RIGHT_Y] != 0xfff || a[RIGHT_X] != 1 || a[L2] != 0x110 || a[R2] != 0x220;
    in[40]++, wrong += sticks_said(in, a);
    in[40]--, in[32]++, wrong += sticks_said(in, a);
    const typeof(board.pads) keep = board.pads;
    board.pads.wide = board.pads.high = 720;
    wrong += touch_said(point, 2, f) != 1 || !f[3].down || f[3].x != 300 || f[3].y != 511 || f[0].down || f[5].down;
    board.pads = keep;
    wrong += side(900, 0, 1000) != 0 || side(900, 1, 1000) != 1 || side(400, 1, 1000) != 0 || side(-1200, 1, 1000) != -1;
    return values_test() + wrong;
}
