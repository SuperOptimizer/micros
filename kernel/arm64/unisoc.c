/* What is Unisoc's in a T820 (UMS9620) and its power chip (UMP9620), as the Anbernic RG Cube has it: the light behind the screen, the buttons, and the
   watchdog, which its boot loader starts and which has to hear from us. Where things are, the device tree says (boot.c). What the registers are and in what
   order they want to be written is known from Linux's drivers (pwm-sprd, gpio-sprd, gpio-pmic-eic-sprd, spi-sprd-adi, and the watchdog's of the Cube's port).
   Nothing here touches voltages, the charger or fuses: three supplies can be switched on, as they are. The GPU's rail is another file's (unisoc_gpu.c). */
#include "../fs.h"
#include "../input.h"
#include "pads.h"
#include "heat.h"
#include "dwc3.h"

static volatile uint32_t *gates, *pwm, *pins, *adi;

/* ---- the power chip, over a serial bus of its own: 16 bits at a time ---- */

static Spin bus;
enum { READ = 0x28 / 4, GOT, QUEUE, CHIP = 0x20000 / 4 };
int chip_read(uint32_t reg) /* -1: no answer */
{
    if (!adi) return -1;
    const uint64_t f = spin_lock(&bus);
    uint32_t v = 1u << 31;
    adi[READ] = reg;
    for (int i = 0; i < 1000 && (v = adi[GOT]) >> 31; i++) udelay(1);
    spin_unlock(&bus, f);
    return v >> 31 ? -1 : (int)(v & 0xffff);
}
bool chip_write(uint32_t reg, uint32_t v)
{
    if (!adi) return false;
    const uint64_t f = spin_lock(&bus);
    int i = 0;
    while (i < 1000 && !(adi[QUEUE] & 1 << 10 /* empty */)) udelay(1), i++;
    if (i < 1000) adi[CHIP + reg / 4] = v;
    spin_unlock(&bus, f);
    return i < 1000;
}

/* ---- supplies of others: on, if the voltage that the chip has for it is the one we know (Linux has the same on the Cube). None is ever given a voltage ---- */

static const Feed feeds[] = {{"vddusb33", 0x21e8, 0x21ec, 0, 3300}, {"vddsim0", 0x217c, 0x2180, 0, 3000}, {"vdd28", 0x201c, 0x21c8, 1, 2800}};
static uint8_t fed; /* by us */
const Feed *feed_known(const char *name, int volts) /* null: it is not to be switched on. (volts: what its register says; -1: nothing) */
{
    for (const Feed *f = feeds; f < feeds + countof(feeds); f++)
        if (!strcmp(f->name, name)) return volts >= 0 && 1200 + 10 * (volts & 0xff) == f->mv ? f : nullptr;
    return nullptr;
}
bool feed_on(const char *whose, const char *name) /* false: it is not, or not at its voltage */
{
    const Feed *f = feeds;
    while (f < feeds + countof(feeds) && strcmp(f->name, name)) f++;
    if (f == feeds + countof(feeds)) return kprintf("%s: what feeds it (%s) is not known: left alone\n", whose, name), false;
    const int was = chip_read(f->off), volts = chip_read(f->volts), bit = 1 << f->bit, mv = 1200 + 10 * (volts & 0xff);
    if (was < 0 || volts < 0) return kprintf("%s: the power chip does not answer\n", whose), false;
    kprintf("%s: %s is %s (%x), at %d.%02d V\n", whose, name, was & bit ? "off" : "on", was, mv / 1000, mv / 10 % 100);
    if (!feed_known(name, volts)) return kprintf("%s: that is not the voltage we know: left alone\n", whose), false;
    if (!(was & bit)) return true;
    chip_write(f->off, (uint32_t)(was & ~bit));
    udelay(2000);
    const int is = chip_read(f->off), now = chip_read(f->volts);
    if (is != (was & ~bit) || now != volts) {
        chip_write(f->off, (uint32_t)was);
        return kprintf("%s: %s became %x, at %x: WRONG, off again\n", whose, name, is, now), false;
    }
    fed |= (uint8_t)(1 << (f - feeds));
    return kprintf("%s: %s is on now (%x)\n", whose, name, is), true;
}
void feed_off(const char *name) /* if it was us */
{
    for (const Feed *f = feeds; f < feeds + countof(feeds); f++) {
        if (strcmp(f->name, name) || !(fed >> (f - feeds) & 1)) continue;
        const int v = chip_read(f->off);
        if (v >= 0) chip_write(f->off, (uint32_t)v | 1u << f->bit), kprintf("%s is off again\n", name);
        fed &= (uint8_t)~(1 << (f - feeds));
    }
}
int feed_test(void) /* without touching any */
{
    int wrong = 0;
    for (int v = 0; v < 0x100; v++) wrong += (feed_known("vddusb33", v) != nullptr) != (v == 0xd2), wrong += (feed_known("vddsim0", v) != nullptr) != (v == 0xb4), wrong += (feed_known("vdd28", v) != nullptr) != (v == 0xa0);
    return wrong + (feed_known("vddgpu", 0xa0) != nullptr) + (feed_known("", 0xa0) != nullptr) + (feed_known("vdd28", -1) != nullptr);
}

/* ---- the watchdog: it goes on as it is, and is told every now and then that we do too ---- */

enum { LOAD_LOW = 0, LOAD_HIGH = 4, CONTROL = 8, STATE = 0x10, LOCK = 0x20, KEY = 0xe551, DOG_SECONDS = 60 };
static bool dog;
static void dog_feed(void)
{
    const uint32_t n = DOG_SECONDS * 32768, at = board.chip_dog;
    if (!chip_write(at + LOCK, KEY) || !chip_write(at + LOAD_HIGH, n >> 16) || !chip_write(at + LOAD_LOW, n & 0xffff) || !chip_write(at + LOCK, ~KEY & 0xffff)) kprintf("watchdog: it cannot be told\n");
}
static void dog_find(void)
{
    const int v = board.chip_dog ? chip_read(board.chip_dog + CONTROL) : -1;
    if (v < 0) return;
    if ((dog = v & 2)) dog_feed();
    kprintf("watchdog: %s (%x)%s\n", dog ? "it runs" : "it does not run", (uint32_t)v, dog ? ", and hears from us" : "");
}

/* ---- its clock and what it knows of the battery: only read ---- */

uint64_t unisoc_date(void)
{
    enum { SECOND = 0, MINUTE = 4, HOUR = 8, DAY = 12, STATE_ = 0x5c, LOST = 0x96 };
    const uint32_t at = board.chip_clock;
    if (!at || !adi || (chip_read(at + STATE_) & 0xff) == LOST) return 0; /* it has been without power */
    for (int i = 0; i < 5; i++) {
        const int s = chip_read(at + SECOND), m = chip_read(at + MINUTE), h = chip_read(at + HOUR), d = chip_read(at + DAY);
        if (s < 0 || m < 0 || h < 0 || d < 0) return 0;
        if (s == chip_read(at + SECOND)) return (((uint64_t)d * 24 + (h & 31)) * 60 + (m & 63)) * 60 + (s & 63); /* (it did not go on in between) */
    }
    return 0;
}
/* The percentage is what Android, or our Linux, last wrote into a register that the battery keeps; from then on the charge that has gone through is counted by
   the chip, but since when is known to nobody else, so we count from our start. The voltage is about right: how far this very chip is off is in its fuses,
   which we leave alone. */
static int64_t counted;
static int percent = -1;
static int64_t charge(void)
{
    const int low = chip_read(board.chip_gauge + 0x6c), high = chip_read(board.chip_gauge + 0x68);
    return low < 0 || high < 0 ? 0 : (int32_t)((uint32_t)high << 16 | (uint32_t)low);
}
static void battery(void)
{
    enum { VOLTAGE = 0x20, CURRENT = 0x2c, KEPT = 0xa8, PER_4200MV = 2867 /* give or take 256 */, MIDDLE = 8192 };
    const uint32_t at = board.chip_gauge;
    if (!at || !adi) return;
    const int kept = chip_read(at + KEPT), v = chip_read(at + VOLTAGE), c = chip_read(at + CURRENT);
    if (kept < 0 || v < 0 || c < 0) return;
    if ((kept & 0xff) <= 100) percent = kept & 0xff, counted = charge();
    const int64_t per_amp = (int64_t)PER_4200MV * 10 / 42 * 4 * board.gauge_uohm / 20000;
    kprintf("battery: %d%% when it was last written down; about %d mV, %ld mA (%x, %x, %x)\n", percent, v * 4200 / PER_4200MV, per_amp ? (long)((c - MIDDLE) * 1000 / per_amp) : 0, (uint32_t)kept, (uint32_t)v, (uint32_t)c);
}
static int battery_now(void) /* in percent; -1: not known */
{
    const int64_t per_amp = (int64_t)2867 * 10 / 42 * 4 * board.gauge_uohm / 20000;
    if (percent < 0 || !per_amp || !board.battery_uah) return percent;
    const int64_t uah = (charge() - counted) * 1000000 / per_amp / (3600 * 2); /* twice a second it adds what flows */
    return (int)MIN(MAX(percent + uah * 100 / board.battery_uah, 0), 100);
}

/* Whether the GPU could be spoken to (mali.md). These registers are always there; its own are not, and are left alone. */
static void gpu_look(void)
{
    if (!board.power || !board.volts || !adi) return;
    const volatile uint32_t *p = vm_map_mmio(board.power, 0x3000, PTE_UC), *v = vm_map_mmio(board.volts, 0x3000, PTE_UC);
    const int rail = chip_read(0x201c);
    if (rail < 0) return;
    kprintf("gpu: its rail is %s (%x, %x), its domain %s (%x), force %x, pll %x; volts %x %x, by %x %x\n", (rail & 8) || (p[0x201c / 4] & 8) ? "off" : "on", (uint32_t)rail, p[0x201c / 4],
            p[0x500 / 4] & 0x1f0000 ? "off" : "on", p[0x500 / 4], p[0x2c4 / 4], p[0xa20 / 4], v[0x4ec / 4], v[0x4f0 / 4], v[0x4b8 / 4], v[0xd84 / 4]);
}

/* ---- off, and once more. The firmware's own calls for that do not come back and do nothing (the watchdog ended it, a minute later) ---- */

static void chip_bit(uint32_t reg, uint32_t clear, uint32_t set)
{
    const int v = chip_read(reg);
    if (v >= 0) chip_write(reg, ((uint32_t)v & ~clear) | set);
}
void unisoc_off(void)
{
    if (!adi) return;
    if (dog) dog_feed(); /* it goes on: if this does not work, the machine starts again */
    chip_bit(0x2248, 1 << 2 | 1 << 0, 0); /* what sleep would switch off stays out of the way */
    chip_write(0x2020, 1);
    udelay(1000000);
}
void unisoc_restart(void)
{
    if (!adi) return;
    if (dog) dog_feed();
    chip_bit(0x23ac, 0xff, 0x40); /* for the boot loader: nothing special */
    chip_bit(0x23f8, 0, 1 << 4);
    chip_bit(0x2024, 0, 1 << 0);
    udelay(1000000);
}

/* ---- the light: channel 0 of the pulse generator ---- */

static void light(uint32_t of255)
{
    enum { DIVIDE, PERIOD, ON, ENABLE = 0x18 / 4 };
    if (!pwm || !gates) return;
    gates[0x1008 / 4] = 1u << 25; /* its clock; what is written here only sets */
    dsb();
    const uint32_t was[4] = {pwm[DIVIDE], pwm[PERIOD], pwm[ON], pwm[ENABLE]};
    pwm[DIVIDE] = 3, pwm[PERIOD] = 255, pwm[ON] = of255, pwm[ENABLE] = 1; /* 26 MHz / 4 / 255 */
    dsb();
    kprintf("light: %u of 255; before us: %x of %x, divided by %x, %s\n", of255, was[2] & 0xffff, was[1], was[0] + 1, was[3] & 1 ? "on" : "off");
}

/* ---- the buttons ---- */

static volatile uint32_t *bank(uint32_t n) { return pins + n / 16 * 0x80 / 4; }
static void buttons_ready(void)
{
    enum { MASK = 1, OUTPUT, INPUT = 0x28 / 4 };
    for (int i = 0; i < board.nbuttons; i++) {
        const Button *b = &board.button[i];
        const uint32_t bit = 1u << b->pin % 16;
        if (b->chip) {
            const int v = chip_read(board.chip_pins + 4);
            if (v >= 0 && !(v & bit)) chip_write(board.chip_pins + 4, (uint32_t)v | bit);
        } else if (pins)
            bank(b->pin)[OUTPUT] &= ~bit, bank(b->pin)[INPUT] |= bit, bank(b->pin)[MASK] |= bit;
    }
}
static const char *stands_for(const Button *b) /* on the console: what a keyboard would have sent */
{
    static const struct {
        const char *label, *keys;
    } all[] = {{"DPAD-UP", "\33[A"}, {"DPAD-DOWN", "\33[B"}, {"DPAD-RIGHT", "\33[C"}, {"DPAD-LEFT", "\33[D"}, {"BTN-A", "\r"}, {"BTN-B", "\x7f"}, {"BTN-X", " "}, {"BTN-Y", "\33"},
               {"BTN_START", "\r"}, {"BTN_SELECT", "\t"}, {"BTN_TL", "\33[5~"}, {"BTN_TR", "\33[6~"}};
    for (size_t i = 0; i < countof(all); i++)
        if (!strcmp(all[i].label, b->label)) return all[i].keys;
    return nullptr;
}
/* For programs they are two devices, as in Linux: those at the side, and the joypad, which says what the maker's says, so that who knows that one knows ours. The
   cross is two axes and four buttons at once. */
static Input *keys, *pad;
Input *joypad(void) { return pad; } /* (from when pads_start is called) */
static void inputs_make(void)
{
    enum { HOST = 0x19, MAKER = 0x484b, BTN_C = 0x132, BTN_Z = 0x135, BTN_MODE = 0x13c };
    int n[2] = {0};
    for (int i = 0; i < board.nbuttons; i++) n[board.button[i].pad]++;
    if (n[0]) keys = input_new("gpio-keys", "gpio-keys/input0", HOST, 1, 1, 0x100);
    if (n[1]) pad = input_new(board.pad_name, "joypad/input0", HOST, MAKER, board.pad_product, board.pad_version);
    for (int i = 0; i < board.nbuttons; i++) {
        const Button *b = &board.button[i];
        Input *d = b->pad ? pad : keys;
        if (!d || !b->code) continue;
        if (b->type == EV_ABS) input_axis(d, b->code, -1, 1, 0, 0);
        else input_can(d, EV_KEY, b->code);
    }
    for (int i = 0; i < 4 && pad; i++) input_can(pad, EV_KEY, (uint16_t)(BTN_UP + i));
    if (pad) input_can(pad, EV_KEY, BTN_C), input_can(pad, EV_KEY, BTN_Z), input_can(pad, EV_KEY, BTN_MODE); /* there are none; the maker's says so, and programs count them */
    if (pad && board.pads.spi) { /* the sticks: up and left are less than 0; the two that are pulled begin at 0 (unisoc_pads.c) */
        static const uint16_t sticks[] = {ABS_X, ABS_Y, ABS_RX, ABS_RY};
        for (unsigned i = 0; i < countof(sticks); i++) input_axis(pad, sticks[i], -STICK_FAR, STICK_FAR - 1, 64, 512);
        input_axis(pad, ABS_Z, 0, PULL_FAR, 64, 64), input_axis(pad, ABS_RZ, 0, PULL_FAR, 64, 64);
    }
    if (keys && !input_there(keys)) keys = nullptr;
    if (pad && !input_there(pad)) pad = nullptr;
}
static bool pressed(const Button *b, bool down) /* true: a program has it for itself */
{
    Input *d = b->pad ? pad : keys;
    if (b->type == EV_ABS) {
        input_say(d, EV_ABS, b->code, down ? b->way : 0);
        input_say(d, EV_KEY, (uint16_t)(b->code == ABS_HAT_X ? b->way < 0 ? BTN_LEFT : BTN_RIGHT : b->way < 0 ? BTN_UP : BTN_DOWN), down);
    } else
        input_say(d, EV_KEY, b->code, down);
    input_end(d);
    return input_taken(d);
}
static void watch(void *)
{
    static struct {
        bool known, down; /* known: it has been seen up. (The Cube's L2 and R2 are said to be down always.) */
        uint8_t same;
    } is[countof(board.button)];
    const bool say = cmdline_get("buttons");
    uint64_t fed = now_ns(), asked = fed;
    int said = percent;
    buttons_ready(), inputs_make();
    pads_start(pins); /* (now that nobody else changes the pins any more) */
    heat_start();
    kprintf("buttons: %d\n", board.nbuttons);
    for (uint32_t round = 0;; round++) {
        const int chip = board.chip_pins ? chip_read(board.chip_pins) : -1;
        for (int i = 0; i < board.nbuttons; i++) {
            const Button *b = &board.button[i];
            if (b->chip ? chip < 0 : !pins) continue;
            const bool down = ((b->chip ? (uint32_t)chip : bank(b->pin)[0]) >> b->pin % 16 & 1) != b->low;
            if (!round && say) kprintf("button: %s, %s %u: %s\n", b->label, b->chip ? "the power chip's" : "pin", b->pin, down ? "down" : "up");
            if (down == is[i].down && is[i].known) {
                is[i].same = 0;
                continue;
            }
            if (++is[i].same < 2) continue; /* twice the same, 10 ms apart: it does not bounce any more */
            is[i].same = 0;
            if (!is[i].known) {
                is[i].known = !down;
                continue;
            }
            is[i].down = down;
            if (say) kprintf("button: %s %s\n", b->label, down ? "down" : "up");
            const bool taken = pressed(b, down);
            const char *k = down && !taken ? stands_for(b) : nullptr;
            if (k) tty_key(k, strlen(k));
        }
        if (dog && now_ns() - fed > 15 * 1000000000ull) fed = now_ns(), dog_feed();
        if (percent >= 0 && now_ns() - asked > 60 * 1000000000ull) {
            const int b = battery_now();
            asked = now_ns();
            if (b != said) said = b, kprintf("battery: %d%%\n", b);
        }
        thread_sleep(10 * 1000000ull);
    }
}

/* Whether the display controller has taken what boot.c told it, and sends pictures to the panel. Its interrupt goes nowhere: we only look. */
static void screen_look(void)
{
    enum { CONTROL = 2, LAYERS = 0x2c / 4, BASE = 0x30 / 4, LAYER = 0x40 / 4, WANTED = 0x250 / 4, CLEAR, EVENTS, PICTURE = 1 << 4, TAKEN = 1 << 18 };
    volatile uint32_t *r = (volatile uint32_t *)DPU_VA;
    const uint32_t was = r[WANTED];
    r[CLEAR] = PICTURE | TAKEN, r[WANTED] = was | PICTURE | TAKEN;
    r[CONTROL] |= 1 << 4;
    int pictures = 0;
    bool taken = false;
    const uint64_t from = now_ns();
    while (now_ns() - from < 500 * 1000000ull) {
        const uint32_t e = r[EVENTS] & (PICTURE | TAKEN);
        if (e) r[CLEAR] = e, pictures += (e & PICTURE) != 0, taken |= (e & TAKEN) != 0;
        thread_sleep(1000000);
    }
    r[WANTED] = was, r[CLEAR] = PICTURE | TAKEN;
    kprintf("screen: %d pictures a second; what we set was %staken; layers %x, the first at %x, %x\n", pictures * 2, taken ? "" : "not ", r[LAYERS], r[BASE], r[LAYER]);
}

void unisoc_init(void) /* no threads yet */
{
    if (board.gates) gates = vm_map_mmio(board.gates, 0x3000, PTE_UC);
    if (board.pwm) pwm = vm_map_mmio(board.pwm, PAGE, PTE_UC);
    if (board.pins) pins = vm_map_mmio(board.pins, PAGE, PTE_UC);
    if (board.adi) adi = vm_map_mmio(board.adi, 0x30000, PTE_UC);
    if (board.dpu) light(144);
}
void unisoc_start(void)
{
    dog_find(), battery(), gpu_look();
    if (board.dpu) screen_look();
    if (dog || board.nbuttons || percent >= 0) thread_spawn(watch, nullptr, "buttons", -1);
    usb_console();
    gpu_try();
}
