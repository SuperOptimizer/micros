/* Synopsys' DWC3 as a USB device. It has endpoints, each with one transfer at a time here: a descriptor of 16 bytes (a TRB) says where the bytes are and how many, a
   command starts it, and in a list in memory it is written what has happened. What the registers are and in what order they want to be written is known from Linux's
   dwc3. High speed (USB 2) at most; no interrupts, dwc3_look() looks.
   What we are is a serial port, by the rules for such (CDC ACM), which Linux and Windows know without a driver of its own: /dev/ttyACM0, or a COM port. */
#include "../fs.h"
#include "dwc3.h"
#include "mali.h"

/* ---- what the host asks, and what it hears: nothing here knows of the controller ---- */

enum { NOTE = 1, DATA = 2, NOTE_MAX = 10 }; /* the endpoints */
#define W(x) (uint8_t)(x), (uint8_t)((x) >> 8)
static const uint8_t device[] = {18, 1, W(0x200), 0xef, 2, 1, 64, W(0x1209), W(0x0001) /* pid.codes' number for private tests, which is nobody's: not for anything that is given away */, W(0x100), 1, 2, 0, 1};
static const uint8_t other[] = {10, 6, W(0x200), 0xef, 2, 1, 64, 1, 0};
static const uint8_t config[] = {
    9, 2, W(75), 2, 1, 0, 0x80, 250,                                              /* two interfaces; 500 mA */
    8, 11, 0, 2, 2, 2, 1, 0,                                                      /* which belong together */
    9, 4, 0, 0, 1, 2, 2, 1, 0, 5, 36, 0, W(0x110), 5, 36, 1, 0, 1, 4, 36, 2, 2, 5, 36, 6, 0, 1, /* a modem, as far as it goes: speed and open can be told */
    7, 5, 0x80 | NOTE, 3, W(NOTE_MAX), 9,                                         /* where it would say that it rings */
    9, 4, 1, 0, 2, 10, 0, 0, 0, 7, 5, DATA, 2, W(512), 0, 7, 5, 0x80 | DATA, 2, W(512), 0,
};
static_assert(sizeof config == 75);
static int words(const char *s, uint8_t *to)
{
    int n = 2;
    for (; *s; s++) to[n++] = (uint8_t)*s, to[n++] = 0;
    return to[0] = (uint8_t)n, to[1] = 3, n;
}
static int describe(const SerialUsb *s, uint8_t kind, uint8_t which, uint8_t *to)
{
    switch (kind) {
    case 1: return memcpy(to, device, sizeof device), (int)sizeof device;
    case 6: return memcpy(to, other, sizeof other), (int)sizeof other;
    case 2:
    case 7: /* as it would be at the other speed */
        memcpy(to, config, sizeof config), to[1] = kind;
        if (s->slow == (kind == 2)) to[65] = to[72] = 64, to[66] = to[73] = 0; /* the packets of the two pipes */
        return sizeof config;
    case 3:
        if (!which) return to[0] = 4, to[1] = 3, to[2] = 9, to[3] = 4, 4; /* English */
        return which == 1 ? words("micros", to) : which == 2 ? words("micros console", to) : -1;
    }
    return -1;
}
int serial_answer(SerialUsb *s, const Ask *a, uint8_t *to)
{
    int n = -1;
    switch (a->type << 8 | a->request) {
    case 0x8000: case 0x8100: case 0x8200: to[0] = to[1] = 0, n = 2; break; /* its state: nothing of note */
    case 0x0001: case 0x0201: case 0x0003: n = 0; break;                    /* what we have no use for */
    case 0x0005: if (a->value < 128) s->address = (uint8_t)a->value, n = 0; break;
    case 0x8006: n = describe(s, (uint8_t)(a->value >> 8), (uint8_t)a->value, to); break;
    case 0x8008: to[0] = s->config, n = 1; break;
    case 0x0009: if (a->value < 2) s->config = (uint8_t)a->value, s->open = false, n = 0; break;
    case 0x810a: to[0] = 0, n = 1; break;
    case 0x010b: if (!a->value) n = 0; break;
    case 0x2120: if (a->length == sizeof s->line) n = sizeof s->line; break;
    case 0xa121: memcpy(to, s->line, sizeof s->line), n = sizeof s->line; break;
    case 0x2122: s->open = a->value & 1, n = 0; break;
    case 0x2123: n = 0; break;
    }
    return n < 0 ? -1 : (int)MIN((uint32_t)n, (uint32_t)a->length);
}
void serial_took(SerialUsb *s, const Ask *a, const uint8_t *from)
{
    if (a->type == 0x21 && a->request == 0x20) memcpy(s->line, from, sizeof s->line);
}

/* ---- the controller ---- */

enum { CONTROL = 0xc110, ID = 0xc120, PHY2 = 0xc200, PHY3 = 0xc2c0, EVENTS_AT = 0xc400, EVENTS_HIGH = 0xc404, EVENTS_SIZE = 0xc408, EVENTS_N = 0xc40c };
enum { DEVICE = 0xc700, RUN = 0xc704, TELL = 0xc708, STATE = 0xc70c, USED = 0xc720, ENDPOINT = 0xc800 /* three numbers, from the last to the first, and a command */ };
enum { CONFIGURE = 1, RESOURCE, STALL = 4, UNSTALL, START, END = 8, AGAIN, ACTIVE = 1 << 10, FORCE = 1 << 11 };
enum { NORMAL = 1, SETUP, STATUS2, STATUS3, CONTROL_DATA, OURS_NOT = 1, LAST = 2, SHORT_TOO = 1 << 10, SAY = 1 << 11 };
enum { NOTE_IN = 2 * NOTE + 1, DATA_OUT = 2 * DATA, DATA_IN, ENDPOINTS };
typedef struct {
    uint32_t low, high, size, what;
} Trb;
typedef struct {
    uint32_t events[1024];
    Trb trb[ENDPOINTS];
    uint8_t ask[64], control[256], typed[512], said[4096];
} Shared;
static volatile uint32_t *regs;
static volatile Shared *sh; /* not in our caches */
static uint64_t sh_pa;
#ifndef MODEL
static uint32_t rd(uint32_t at) { return regs[at / 4]; }
static void wr(uint32_t at, uint32_t v) { dsb(), regs[at / 4] = v; }
#endif
static uint32_t seen;      /* where in the list we are */
static uint8_t runs[ENDPOINTS]; /* the number of the transfer there, and 0x80; 0: none */
static enum { ASKED, MOVES, ENDS, ENDED } stage; /* of the one conversation on endpoint 0 */
static Ask ask;
static SerialUsb us = {.line = {0, 0xc2, 1, 0, 0, 0, 8}}; /* 115200, 8 bits */
static uint32_t sending;

static bool until(uint32_t at, uint32_t bits, bool set, uint32_t us_)
{
    for (uint32_t i = 0; i <= us_ / 10; i++) {
        if (!(rd(at) & bits) == !set) return true;
        udelay(10);
    }
    return false;
}
static int command(int ep, uint32_t what, uint32_t a, uint32_t b, uint32_t c) /* what it says to that, or -1 */
{
    const uint32_t at = ENDPOINT + 16 * (uint32_t)ep;
    wr(at, c), wr(at + 4, b), wr(at + 8, a), wr(at + 12, what | ACTIVE);
    if (!until(at + 12, ACTIVE, false, 5000)) return -1;
    const uint32_t v = rd(at + 12);
    return v >> 12 & 0xf ? -1 : (int)(v >> 16 & 0x7f);
}
static bool start(int ep, uint32_t kind, const volatile void *p, uint32_t n)
{
    const uint64_t at = sh_pa + (uint64_t)((const volatile uint8_t *)p - (const volatile uint8_t *)sh), trb = sh_pa + offsetof(Shared, trb) + sizeof(Trb) * (uint32_t)ep;
    volatile Trb *t = &sh->trb[ep];
    t->low = (uint32_t)at, t->high = (uint32_t)(at >> 32), t->size = n;
    dsb();
    t->what = kind << 4 | SAY | SHORT_TOO | LAST | OURS_NOT;
    const int r = command(ep, START, (uint32_t)(trb >> 32), (uint32_t)trb, 0);
    if (r < 0) return kprintf("usb: endpoint %d does not start\n", ep), false;
    return runs[ep] = (uint8_t)(0x80 | r), true;
}
static void end(int ep)
{
    if (!runs[ep]) return;
    command(ep, END | FORCE | (uint32_t)(runs[ep] & 0x7f) << 16, 0, 0, 0);
    udelay(100);
    runs[ep] = 0;
}
static bool endpoint(int ep, uint32_t type, uint32_t packet, uint32_t every)
{
    const uint32_t queue = ep & 1 ? (uint32_t)ep / 2 : 0;
    const bool ok = command(ep, CONFIGURE, type << 1 | packet << 3 | queue << 17, 1 << 8 | (ep < 2 ? 1 << 10 : 0) | every << 16 | (uint32_t)ep << 25, 0) >= 0 && command(ep, RESOURCE, 1, 0, 0) >= 0;
    if (ok) wr(USED, rd(USED) | 1u << ep);
    return ok;
}

static void hear(void) { stage = ASKED, start(0, SETUP, sh->ask, 8); }
static void refuse(void) { command(0, STALL, 0, 0, 0), hear(); }
static void type(void) { start(DATA_OUT, NORMAL, sh->typed, sizeof sh->typed); }
static void close(void)
{
    for (int ep = NOTE_IN; ep < ENDPOINTS; ep++) end(ep);
    wr(USED, 3);
    sending = 0;
}
static void configured(void)
{
    close();
    if (!us.config) return;
    const uint32_t packet = us.slow ? 64 : 512;
    if (command(0, AGAIN | 2 << 16, 0, 0, 0) < 0 || !endpoint(NOTE_IN, 3, NOTE_MAX, us.slow ? 0 : 8) || !endpoint(DATA_OUT, 2, packet, 0) || !endpoint(DATA_IN, 2, packet, 0)) {
        kprintf("usb: its endpoints are refused\n");
        return;
    }
    type();
}
static void asked(void)
{
    uint8_t to[sizeof sh->control];
    for (uint32_t i = 0; i < sizeof ask; i++) ((uint8_t *)&ask)[i] = sh->ask[i];
    const uint8_t was = us.config;
    const bool open = us.open;
    const int n = serial_answer(&us, &ask, to);
    if (n < 0) return refuse();
    if (us.open != open) kprintf("usb: the port is %s\n", us.open ? "open" : "closed");
    if (ask.type == 0 && ask.request == 5) wr(DEVICE, (rd(DEVICE) & ~(0x7fu << 3)) | (uint32_t)us.address << 3); /* (it knows that it is only true after the end of this) */
    if (ask.type == 0 && ask.request == 9 && (was || us.config)) configured();
    if (!ask.length) {
        stage = ENDS;
        return;
    }
    stage = MOVES;
    if (ask.type & 0x80) {
        for (int i = 0; i < n; i++) sh->control[i] = to[i];
        start(1, CONTROL_DATA, sh->control, (uint32_t)n);
    } else
        start(0, CONTROL_DATA, sh->control, 64);
}
static void on_endpoint(uint32_t e)
{
    const int ep = e >> 1 & 0x1f, what = e >> 6 & 0xf;
    enum { DONE = 1, WANTS = 3, THE_END = 2 };
    if (ep >= ENDPOINTS) return;
    if (what == DONE) {
        runs[ep] = 0;
        const uint32_t left = sh->trb[ep].size & 0xffffff;
        if (ep == DATA_IN) sending = 0;
        else if (ep == DATA_OUT) {
            for (uint32_t i = 0; left <= sizeof sh->typed && i < sizeof sh->typed - left; i++) serial_typed((char)sh->typed[i]);
            type();
        } else if (ep > 1) return;
        else if (stage == ASKED) asked();
        else if (stage == MOVES) {
            if (!ep) {
                uint8_t from[64];
                for (uint32_t i = 0; i < sizeof from; i++) from[i] = sh->control[i];
                serial_took(&us, &ask, from);
            }
            stage = ENDS;
        } else
            hear();
    } else if (what == WANTS && ep < 2 && (e >> 12 & 3) == THE_END && stage == ENDS)
        stage = ENDED, start(ep, ask.length ? STATUS3 : STATUS2, sh->control, 0);
}
static void on_bus(uint32_t what)
{
    enum { GONE, RESET, CONNECTED };
    if (what == CONNECTED) us.slow = (rd(STATE) & 7) != 0, kprintf("usb: a host, at %s speed\n", us.slow ? "full" : "high");
    if (what != GONE && what != RESET) return;
    close();
    us.address = us.config = 0, us.open = false;
    wr(DEVICE, rd(DEVICE) & ~(0x7fu << 3));
    if (stage != ASKED) end(0), end(1), refuse();
}

/* ---- the console: the last that was said waits until somebody opens the port ---- */

static char ring[64 << 10];
static uint64_t put, got;
static Spin l;
void serial_putc(char c)
{
    const uint64_t f = spin_lock(&l);
    ring[put++ % sizeof ring] = c;
    if (put - got > sizeof ring) got = put - sizeof ring;
    spin_unlock(&l, f);
}
static void tell(void)
{
    if (!us.config || !us.open || sending) return;
    const uint64_t f = spin_lock(&l);
    uint32_t n = (uint32_t)MIN(put - got, sizeof sh->said);
    if (n && !(n % 64)) n--; /* a packet that is not full is the end of it for the host: without one it would wait for more */
    for (uint32_t i = 0; i < n; i++) sh->said[i] = (uint8_t)ring[(got + i) % sizeof ring];
    got += n;
    spin_unlock(&l, f);
    if (n && start(DATA_IN, NORMAL, sh->said, n)) sending = n;
}

void dwc3_look(void)
{
    enum { ROOM = sizeof sh->events };
    for (uint32_t n = rd(EVENTS_N) & 0xfffc; n >= 4; n -= 4) {
        const uint32_t e = sh->events[seen / 4];
        seen = (seen + 4) % ROOM;
        wr(EVENTS_N, 4);
        if (!(e & 1)) on_endpoint(e);
        else if (!(e >> 1 & 0x7f)) on_bus(e >> 8 & 0xf);
    }
    tell();
}
void dwc3_stop(void)
{
    if (!sh) return;
    wr(RUN, rd(RUN) & ~(1u << 31));
    until(STATE, 1 << 22, true, 20000);
}
bool dwc3_start(uint64_t at)
{
    enum { HALTED = 1 << 22, RESET_ = 1 << 30 };
    if (!regs && !(regs = vm_map_mmio(at, 0xd000, PTE_UC))) return false;
    const uint32_t id = rd(ID);
    if (id >> 16 != 0x5533 && id >> 16 != 0x3331) return kprintf("usb: %x is not a controller that we know\n", id), false;
    if (!sh) {
        const uint64_t pa = page_alloc(2);
        if (!pa) return false;
        memset(P2V(pa), 0, 4 * PAGE), gpu_out(P2V(pa), 4 * PAGE);
        if (!(sh = vm_map_mmio(pa, 4 * PAGE, PTE_WC))) return page_free(pa, 2), false;
        sh_pa = pa;
    }
    wr(RUN, rd(RUN) & ~(1u << 31));
    until(STATE, HALTED, true, 20000);
    wr(RUN, (rd(RUN) & ~(1u << 31)) | RESET_);
    if (!until(RUN, RESET_, false, 200000)) return kprintf("usb: it does not come out of its reset\n"), false;
    thread_sleep(50 * 1000000ull); /* (some of them need that before the wires are to be used) */
    wr(CONTROL, (rd(CONTROL) & ~(3u << 12 | 3 << 4 | 1 << 3 | 1)) | 2 << 12);
    wr(PHY2, (rd(PHY2) & ~(1u << 31 | 1 << 8 | 1 << 6 | 1 << 3 | 0xf << 10)) | 9 << 10); /* 8 bits at a time, and it does not sleep */
    wr(PHY3, rd(PHY3) & ~(1u << 31 | 1 << 17));
    seen = 0, stage = ASKED, memset(runs, 0, sizeof runs), sending = 0;
    us.address = us.config = 0, us.open = false;
    wr(EVENTS_AT, (uint32_t)sh_pa), wr(EVENTS_HIGH, (uint32_t)(sh_pa >> 32)), wr(EVENTS_SIZE, 1u << 31 /* no interrupts */ | sizeof sh->events), wr(EVENTS_N, rd(EVENTS_N) & 0xfffc);
    wr(DEVICE, rd(DEVICE) & ~(7u | 0x7f << 3 | 1 << 22)); /* high speed; no address yet */
    wr(USED, 0);
    if (command(0, AGAIN, 0, 0, 0) < 0 || !endpoint(0, 0, 64, 0) || !endpoint(1, 0, 64, 0)) return kprintf("usb: endpoint 0 is refused\n"), false;
    wr(TELL, 7);
    hear();
    wr(RUN, (rd(RUN) & ~(0xfu << 17 /* link */ | 1 << 19)) | 1u << 31);
    const bool ok = until(STATE, HALTED, false, 20000);
    kprintf("usb: controller %x (%x, %x) %s; its memory is at %lx\n", id, rd(0xc1a0), rd(0xc140), ok ? "waits for a host" : "does not run", sh_pa);
    return ok;
}
