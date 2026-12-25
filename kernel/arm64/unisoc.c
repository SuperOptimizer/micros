/* What is Unisoc's in a T820 (UMS9620) and its power chip (UMP9620), as the Anbernic RG Cube has it: the light behind the screen, the buttons, and the
   watchdog, which its boot loader starts and which has to hear from us. Where things are, the device tree says (boot.c). What the registers are and in what
   order they want to be written is known from Linux's drivers (pwm-sprd, gpio-sprd, gpio-pmic-eic-sprd, spi-sprd-adi, and the watchdog's of the Cube's port).
   Nothing here touches voltages, the charger or fuses. */
#include "../fs.h"

static volatile uint32_t *gates, *pwm, *pins, *adi;

/* ---- the power chip, over a serial bus of its own: 16 bits at a time ---- */

static Spin bus;
enum { READ = 0x28 / 4, GOT, QUEUE, CHIP = 0x20000 / 4 };
static int chip_read(uint32_t reg) /* -1: no answer */
{
    if (!adi) return -1;
    const uint64_t f = spin_lock(&bus);
    uint32_t v = 1u << 31;
    adi[READ] = reg;
    for (int i = 0; i < 1000 && (v = adi[GOT]) >> 31; i++) udelay(1);
    spin_unlock(&bus, f);
    return v >> 31 ? -1 : (int)(v & 0xffff);
}
static bool chip_write(uint32_t reg, uint32_t v)
{
    if (!adi) return false;
    const uint64_t f = spin_lock(&bus);
    int i = 0;
    while (i < 1000 && !(adi[QUEUE] & 1 << 10 /* empty */)) udelay(1), i++;
    if (i < 1000) adi[CHIP + reg / 4] = v;
    spin_unlock(&bus, f);
    return i < 1000;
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
static void watch(void *)
{
    static struct {
        bool known, down; /* known: it has been seen up. (The Cube's L2 and R2 are said to be down always.) */
        uint8_t same;
    } is[countof(board.button)];
    const bool say = cmdline_get("buttons");
    uint64_t fed = now_ns();
    buttons_ready();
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
            const char *k = down ? stands_for(b) : nullptr;
            if (k) tty_key(k, strlen(k));
        }
        if (dog && now_ns() - fed > 15 * 1000000000ull) fed = now_ns(), dog_feed();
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
    dog_find();
    if (board.dpu) screen_look();
    if (dog || board.nbuttons) thread_spawn(watch, nullptr, "buttons", -1);
}
