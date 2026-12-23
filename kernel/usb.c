/* What hangs on the USB controllers, as far as there is a use for it here: keyboards, and the hubs on the way to them. A keyboard is one that speaks the
   protocol made for firmware (reports of eight bytes: shift and its like, and up to six keys that are down), as nearly all do. All other devices are asked
   what they are and then left alone. Neither kind is a USB 3 device, and a USB 3 hub is a USB 2 hub besides: so the ports for USB 3 are not looked at.

   Each controller has a thread, which finds devices, notices what comes and goes, and repeats a key that stays down. Keys come by interrupt. */
#include "usb.h"

enum { CONNECTED = 1, ENABLED = 2, RESETTING = 0x10, POWER = 1 << 9, CHANGES = 0x7f << 17, MS = 1000000 };
typedef struct Keyboard {
    Pipe pipe;
    int interface;
    uint8_t mods, down[6]; /* the last report */
    uint8_t key;           /* to be repeated (lock, as these) */
    uint64_t again;        /* when */
    bool caps, num, light; /* light: the lamps are to be told */
} Keyboard;
static Hc *hcs[16];
static int nhcs;

/* ---- keys ---- */

static const char plain[] = "\r\x1b\x7f\t -=[]\\\\;'`,./", shifted[] = "\r\x1b\x7f\t _+{}||:\"~<>?"; /* from 40 */
static const char *const special[] = { /* from 58: F1 to F12, print, scroll lock, pause, insert, home, page up, delete, end, page down, and the arrows */
    "[[A", "[[B", "[[C", "[[D", "[[E", "[17~", "[18~", "[19~", "[20~", "[21~", "[23~", "[24~", nullptr, nullptr, nullptr, "[2~", "[1~", "[5~", "[3~", "[4~", "[6~", "[C", "[D", "[B", "[A"};
static const uint8_t pad[] = {77, 81, 78, 80, 0, 79, 74, 82, 75, 73, 76}; /* the number pad's 1 to 9, 0 and . without num lock */
static void type(Keyboard *k, uint8_t c)
{
    bool ctrl = k->mods & 0x11, shift = k->mods & 0x22, alt = k->mods & 0x44;
    int ch = -1;
    if (c >= 89 && c <= 99) {
        if (k->num != shift) ch = "1234567890."[c - 89], ctrl = false;
        else c = pad[c - 89];
    }
    if (ch >= 0) {
    } else if (c >= 4 && c < 30) {
        ch = c - 4 + (shift != k->caps ? 'A' : 'a');
    } else if (c >= 30 && c < 40) {
        ch = (shift ? "!@#$%^&*()" : "1234567890")[c - 30];
    } else if (c >= 40 && c < 57) {
        ch = (shift ? shifted : plain)[c - 40];
    } else if (c >= 84 && c < 89) {
        ch = "/*-+\r"[c - 84];
    } else if (c == 100) {
        ch = shift ? '|' : '\\';
    } else if (alt && c >= 58 && c < 70) { /* Alt and F1 to F11: that terminal; F12: the console */
        vt_turn(c == 69 ? 0 : c - 57);
        return;
    } else if (c >= 58 && c < 83 && special[c - 58]) {
        char s[8];
        tty_key(s, (size_t)ksnprintf(s, sizeof s, "\33%s", special[c - 58]));
        return;
    }
    if (ch < 0) return;
    if (ctrl && ch == ' ') ch = 0;
    else if (ctrl && ch == '?') ch = 0x7f;
    else if (ctrl && ch >= '@' && ch < 0x7f) ch &= 0x1f;
    else if (ctrl && ch == '-') ch = 0x1f;
    tty_key((char[]){0x1b, (char)ch} + !alt, 1u + alt);
}
static bool has(const uint8_t *keys, uint8_t c)
{
    for (int i = 0; i < 6; i++)
        if (keys[i] == c) return true;
    return false;
}
static void pressed(Pipe *p, uint32_t n)
{
    Keyboard *k = (Keyboard *)p;
    const uint8_t *r = p->buf;
    if (n < 8 || has(r + 2, 1)) return; /* more keys than it can tell apart */
    k->mods = r[0];
    if (!k->key || !has(r + 2, k->key)) k->key = 0;
    for (int i = 0; i < 6; i++) {
        uint8_t c = r[2 + i];
        if (c < 4 || has(k->down, c)) continue;
        if (c == 57) k->caps = !k->caps, k->light = true;
        else if (c == 83) k->num = !k->num, k->light = true;
        else pager_stop(), type(k, c), k->key = c, k->again = now_ns() + 400ull * MS;
        p->dev->hc->work = true, wq_wake(&p->dev->hc->wait, ALL);
    }
    memcpy(k->down, r + 2, 6);
}
static uint64_t repeat(Keyboard *k) /* (lock) when next */
{
    if (!k->key) return ~0ull;
    if (now_ns() >= k->again) type(k, k->key), k->again = now_ns() + 33ull * MS;
    return k->again;
}

/* ---- devices ---- */

static void hub_said(Pipe *p, uint32_t)
{
    p->dev->hub->changed = p->dev->hc->work = true, wq_wake(&p->dev->hc->wait, ALL);
}
static void gone(Usb *u, bool say)
{
    for (int i = 1; u->hub && i <= u->hub->nports; i++)
        if (u->hub->port[i]) gone(u->hub->port[i], say);
    if (say && u->npipes) kprintf("usb%d: %s: gone\n", u->hc->number, u->name);
    usb_forget(u);
    if (u->hc->dead) return;
    kfree(u->keyboard), kfree(u->hub), kfree(u);
}
static bool pipe_of(Usb *u, Pipe *p, const uint8_t *e, void (*said)(Pipe *, uint32_t))
{
    if (u->npipes == countof(u->pipe)) return false;
    *p = (Pipe){.dev = u, .address = e[2], .size = (e[4] | e[5] << 8) & 0x7ff, .interval = e[6], .said = said};
    if (!p->size) return false;
    u->pipe[u->npipes++] = p;
    return true;
}
static bool look(Usb *u, int *config) /* what it is, and what of it is of use: false: nothing */
{
    Hc *hc = u->hc;
    const uint8_t *b = hc->buf, *want = nullptr;
    if (usb_control(u, 0x80, 6, 0x100, 0, 8) != 8) return false;
    int packet = b[7];
    if (u->speed == FULL && packet != 8 && ((packet != 16 && packet != 32 && packet != 64) || !usb_packet(u, (uint32_t)packet))) return false;
    if (usb_control(u, 0x80, 6, 0x100, 0, 18) != 18) return false;
    bool hub = b[4] == 9;
    uint32_t id = (uint32_t)(b[8] | b[9] << 8) << 16 | (uint32_t)(b[10] | b[11] << 8);
    if (hub) {
        if (u->depth == 5 || usb_control(u, 0xa0, 6, 0x2900, 0, 15) < 7) return false;
        if (!(u->hub = kzalloc(sizeof *u->hub))) return false;
        u->hub->nports = MIN(b[2], countof(u->hub->port) - 1), u->hub->think = b[3] >> 5 & 3;
    }
    if (usb_control(u, 0x80, 6, 0x200, 0, 9) != 9) return false;
    int n = MIN(b[2] | b[3] << 8, (int)PAGE), interface = 0;
    if (usb_control(u, 0x80, 6, 0x200, 0, (uint16_t)n) != n) return false;
    *config = b[5];
    for (int i = 0; i + 2 <= n && b[i] >= 2 && i + b[i] <= n; i += b[i]) {
        const uint8_t *d = b + i;
        if (d[1] == 4 && d[0] >= 9) { /* an interface, one way of it */
            want = !d[3] && (hub || (d[5] == 3 && d[6] == 1 && d[7] == 1 && !u->keyboard)) ? d : nullptr;
            interface = d[2];
        } else if (d[1] == 5 && d[0] >= 7 && want && d[2] & 0x80 && (d[3] & 3) == 3) { /* where it speaks up */
            want = nullptr;
            if (hub) {
                if (!u->npipes && !pipe_of(u, &u->hub->pipe, d, hub_said)) return false;
            } else {
                if (!(u->keyboard = kzalloc(sizeof *u->keyboard)) || !pipe_of(u, &u->keyboard->pipe, d, pressed)) return false;
                u->keyboard->interface = interface;
            }
        }
    }
    if (u->npipes) kprintf("usb%d: %s: %s %04x:%04x\n", hc->number, u->name, hub ? "hub" : "keyboard", id >> 16, id & 0xffff);
    return u->npipes;
}
static bool start(Usb *u, int config)
{
    Hc *hc = u->hc;
    if (!usb_configure(u) || usb_control(u, 0, 9, (uint16_t)config, 0, 0) < 0) return false;
    if (u->hub) {
        for (int i = 1; i <= u->hub->nports; i++) usb_control(u, 0x23, 3, 8 /* power */, (uint16_t)i, 0);
        thread_sleep(200 * MS); /* they have it, and what hangs on them has noticed */
        u->hub->changed = true;
    } else {
        uint16_t i = (uint16_t)u->keyboard->interface;
        if (usb_control(u, 0x21, 11, 0 /* firmware's protocol */, i, 0) < 0) return false;
        usb_control(u, 0x21, 10, 0 /* not a word unless something has changed */, i, 0); /* (not all can) */
        u->keyboard->num = u->keyboard->light = true;
        fbcon_cursor();
        tty_screen();
    }
    uint64_t f = spin_lock(&hc->lock);
    hc->work = true;
    for (int i = 0; i < u->npipes; i++) usb_listen(u->pipe[i]);
    spin_unlock(&hc->lock, f);
    return true;
}
/* A device has been found at this port, and reset. Null: there is nothing to do with it; then *failed says whether it would not talk. */
static Usb *found(Hc *hc, Usb *hub, int port, int speed, bool *failed)
{
    Usb *u = kzalloc(sizeof *u);
    int config = 0;
    *failed = true;
    if (!u) return nullptr;
    *u = (Usb){.hc = hc, .speed = speed, .port = port, .root = hub ? hub->root : port, .parent = hub, .depth = hub ? hub->depth + 1 : 0};
    if (hub) {
        u->route = hub->route | (uint32_t)MIN(port, 15) << 4 * hub->depth;
        if (speed != HIGH && hub->speed == HIGH) u->tt = hub, u->tt_port = port;
        else if (speed != HIGH) u->tt = hub->tt, u->tt_port = hub->tt_port;
        ksnprintf(u->name, sizeof u->name, "%s.%d", hub->name, port);
    } else {
        ksnprintf(u->name, sizeof u->name, "%d", port);
    }
    bool ok = usb_address(u, speed == HIGH ? 64 : 8);
    if (ok) {
        thread_sleep(10 * MS);
        long r = usb_control(u, 0x80, 0, 0, 0, 2); /* how it is: does it talk? */
        *failed = r != 2;
        ok = r == 2 && look(u, &config);
        if (ok && !start(u, config)) ok = false, *failed = true;
    }
    if (ok) return u;
    gone(u, false);
    return nullptr;
}

/* ---- ports ---- */

/* The same for a controller's ports and a hub's: how it is, in a hub's words, where bit 16 and on are what has changed; and the two things done to it. */
static uint32_t port_is(Hc *hc, Usb *hub, int port)
{
    if (hub) return usb_control(hub, 0xa3, 0, 0, (uint16_t)port, 4) == 4 ? *(uint32_t *)hc->buf : 0;
    uint32_t v = hc_port(hc, port), speed = v >> 10 & 15;
    if (v == ~0u) return 0;
    return (v & (CONNECTED | ENABLED)) | (v & RESETTING) | (speed == LOW ? 1 << 9 : speed == HIGH ? 1 << 10 : 0) | (v >> 17 & 1) << 16 | (v >> 21 & 1) << 20 | (v & CHANGES ? 1 << 17 : 0) /* any is to be taken note of, or there is no word of the next */;
}
static void port_noted(Hc *hc, Usb *hub, int port, uint32_t is)
{
    if (!hub) hc_port_set(hc, port, POWER | (hc_port(hc, port) & CHANGES));
    for (int i = 0; hub && i < 5; i++)
        if (is >> (16 + i) & 1) usb_control(hub, 0x23, 1, (uint16_t)(16 + i), (uint16_t)port, 0);
}
static uint32_t port_reset(Hc *hc, Usb *hub, int port)
{
    uint32_t is = 0;
    if (hub) usb_control(hub, 0x23, 3, 4, (uint16_t)port, 0);
    else hc_port_set(hc, port, POWER | RESETTING);
    for (int i = 0; i < 50 && !hc->dead; i++) {
        thread_sleep(10 * MS);
        is = port_is(hc, hub, port);
        if (!(is & RESETTING) && is >> 20 & 1) break;
    }
    port_noted(hc, hub, port, is);
    thread_sleep(20 * MS); /* its rest */
    return is;
}
static void port(Hc *hc, Usb *hub, int i, Usb **at, bool *failed)
{
    uint32_t is = port_is(hc, hub, i);
    if (is >> 16) port_noted(hc, hub, i, is);
    if ((is >> 16 & 1) || !(is & CONNECTED)) { /* also if it is there: it was away */
        if (*at) gone(*at, true);
        *at = nullptr, *failed = false;
    }
    if (*at && !(is & ENABLED)) gone(*at, true), *at = nullptr; /* it was cut off: from the start */
    if (*at || *failed || !(is & CONNECTED)) return;
    thread_sleep(100 * MS); /* until the plug is all the way in */
    bool mute = true;
    for (int k = 0; k < 3 && mute && !hc->dead; k++) {
        is = port_reset(hc, hub, i);
        if (!(is & CONNECTED)) return; /* out again */
        if (is & ENABLED) *at = found(hc, hub, i, is >> 9 & 1 ? LOW : is >> 10 & 1 ? HIGH : FULL, &mute);
    }
    if (mute && !hc->dead) kprintf("usb%d: %s%sport %d: a device that does not answer\n", hc->number, hub ? hub->name : "", hub ? ", " : "", i);
    *failed = !*at;
}
static void drop(Usb *u) /* it no longer speaks sense */
{
    if (u->parent) u->parent->hub->port[u->port] = nullptr, u->parent->hub->failed[u->port] = true;
    else u->hc->port[u->port] = nullptr, u->hc->failed[u->port] = true;
    gone(u, true);
}
static void keeper(void *arg)
{
    Hc *hc = arg;
    if (!hc_start(hc)) return hc_stop(hc);
    for (int i = 1; i <= hc->nports; i++)
        if (!hc->fast[i]) hc_port_set(hc, i, POWER);
    thread_sleep(100 * MS);
    while (!hc->dead) {
        for (int i = 1; i <= hc->nports; i++)
            if (!hc->fast[i]) port(hc, nullptr, i, &hc->port[i], &hc->failed[i]);
        for (int s = 1; s <= hc->nslots; s++) { /* (a hub's devices may get earlier numbers, but then there is work again) */
            Usb *u = hc->slots[s];
            for (int i = 0; u && i < u->npipes; i++)
                if (u->pipe[i]->halted && !usb_revive(u->pipe[i])) drop(u), u = nullptr;
            if (u && u->hub && u->hub->changed) {
                u->hub->changed = false;
                for (int i = 1; i <= u->hub->nports && hc->slots[s] == u; i++) port(hc, u, i, &u->hub->port[i], &u->hub->failed[i]);
            }
            Keyboard *k = u ? u->keyboard : nullptr;
            if (k && k->light) {
                k->light = false;
                hc->buf[0] = (uint8_t)(k->num | k->caps << 1);
                usb_control(u, 0x21, 9, 0x200, (uint16_t)k->interface, 1);
            }
        }
        uint64_t f = spin_lock(&hc->lock), next = now_ns() + 1000ull * MS;
        for (int s = 1; s <= hc->nslots; s++)
            if (hc->slots[s] && hc->slots[s]->keyboard) next = MIN(next, repeat(hc->slots[s]->keyboard));
        hc_wait(hc, &hc->work, next);
        hc->work = false;
        spin_unlock(&hc->lock, f);
    }
    hc_stop(hc);
}

void usb_init(void)
{
    for (PciDev *d = nullptr; (d = pci_find_class(0xc, 3, 0x30, d)) && nhcs < (int)countof(hcs);) {
        if (d->bar[0].io || !d->bar[0].base || d->bar[0].size < PAGE) continue; /* firmware has not given it a place */
        Hc *hc = kzalloc(sizeof *hc);
        if (!hc) return;
        hc->number = nhcs, hc->pci = d, d->used = true;
        hcs[nhcs++] = hc;
        thread_spawn(keeper, hc, "usb", -1);
    }
}
void usb_shutdown(void)
{
    for (int i = 0; i < nhcs; i++) hc_stop(hcs[i]);
}
