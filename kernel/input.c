/* What is pressed, moved and touched, for programs: /dev/input/event0 and on, as Linux has it (evdev, linux/input.h). A driver makes a device, says what it can,
   and then what happens (input_say) and that this was all of it for that moment (input_end); each program that has the device open gets it, from when it opened it.
   What does not change anything is not told. Fingers go by slots: a slot is a finger as long as it is there. */
#include "fs.h"
#include "input.h"

enum { MOST = 16, QUEUE = 256 /* a power of two */, FRAME = 64 };
typedef struct {
    uint64_t at; /* since boot */
    uint16_t type, code;
    int32_t value;
} Said;
typedef struct Reader {
    struct Reader *next;
    Input *of; /* null: that is gone */
    uint32_t clock, came;
    uint32_t in, whole, out; /* where the next goes; up to where it is complete; where it is read */
    Said q[QUEUE];
} Reader;
static Input *all[MOST];
static Mutex devices; /* all, and what is there of them */
static Spin l;        /* what they say, and who hears it: drivers may be interrupts */

static bool bit(const uint64_t *m, uint32_t n) { return m[n / 64] >> n % 64 & 1; }
static void set(uint64_t *m, uint32_t n, bool on) { m[n / 64] = (m[n / 64] & ~(1ull << n % 64)) | (uint64_t)on << n % 64; }

/* ---- drivers ---- */

Input *input_new(const char *name, const char *phys, uint16_t bus, uint16_t vendor, uint16_t product, uint16_t version)
{
    Input *d = kzalloc(sizeof *d);
    if (!d) return nullptr;
    strlcpy(d->name, name, sizeof d->name), strlcpy(d->phys, phys, sizeof d->phys);
    d->id[0] = bus, d->id[1] = vendor, d->id[2] = product, d->id[3] = version;
    set(d->can[0], EV_SYN, true);
    return d;
}
void input_can(Input *d, uint16_t type, uint16_t code)
{
    if (type >= INPUT_TYPES || code >= INPUT_KEYS || (type != EV_KEY && code >= 64)) return;
    set(d->can[0], type, true);
    if (type) set(d->can[type], code, true);
}
void input_axis(Input *d, uint16_t code, int32_t min, int32_t max, int32_t fuzz, int32_t flat)
{
    if (code >= INPUT_AXES) return;
    input_can(d, EV_ABS, code);
    d->axis[code] = (Axis){.value = MAX(min, MIN(max, 0)), .min = min, .max = max, .fuzz = fuzz, .flat = flat};
}
void input_fingers(Input *d, int n, int32_t x, int32_t y) /* a screen for as many, with so many dots */
{
    set(&d->props, 1 /* what is touched is what is seen */, true);
    d->slots = MIN(n, INPUT_SLOTS);
    for (int i = 0; i < d->slots; i++) d->finger[i][MT_ID] = -1;
    input_axis(d, ABS_MT_SLOT, 0, d->slots - 1, 0, 0), input_axis(d, ABS_MT_ID, 0, 65535, 0, 0);
    input_axis(d, ABS_MT_X, 0, x - 1, 0, 0), input_axis(d, ABS_MT_Y, 0, y - 1, 0, 0);
    input_axis(d, ABS_X, 0, x - 1, 0, 0), input_axis(d, ABS_Y, 0, y - 1, 0, 0), input_can(d, EV_KEY, BTN_TOUCH);
}
bool input_there(Input *d) /* from now on programs can have it */
{
    mutex_lock(&devices);
    int n = 0;
    while (n < MOST && all[n]) n++;
    if (n < MOST) all[d->n = n] = d;
    mutex_unlock(&devices);
    if (n == MOST) return kfree(d), false;
    fs_input(d, false);
    kprintf("input: event%d: %s\n", n, d->name);
    return true;
}
void input_gone(Input *d) /* and nobody says anything about it any more */
{
    fs_input(d, true);
    mutex_lock(&devices);
    const uint64_t f = spin_lock(&l);
    for (Reader *r = d->readers; r; r = r->next) r->of = nullptr, r->came++;
    all[d->n] = nullptr;
    spin_unlock(&l, f);
    mutex_unlock(&devices);
    poll_notify();
    kfree(d);
}
Input *input_nth(int n) { return n < MOST ? all[n] : nullptr; }
bool input_taken(const Input *d) { return d && atomic_load(&d->only); }

static void tell(Input *d, uint64_t at, uint16_t type, uint16_t code, int32_t value) /* (l) */
{
    Reader *only = atomic_load(&d->only);
    for (Reader *r = d->readers; r; r = r->next) {
        if (only && r != only) continue;
        r->q[r->in++ % QUEUE] = (Said){at, type, code, value};
        if (r->in - r->out == QUEUE) { /* it does not read: all is lost but this, and it hears that, up to the end of which it has to ask how things are */
            const Said s = r->q[(r->in - 1) % QUEUE];
            r->out = r->in, r->q[r->in++ % QUEUE] = (Said){at, EV_SYN, SYN_DROPPED, 0}, r->q[r->in++ % QUEUE] = s, r->whole = r->out;
        }
        if (type == EV_SYN && code == SYN_REPORT) r->whole = r->in, r->came++;
    }
    d->open_frame = type != EV_SYN;
}
static int32_t settled(int32_t v, int32_t was, int32_t fuzz) /* what only trembles is held */
{
    if (!fuzz) return v;
    if (v > was - fuzz / 2 && v < was + fuzz / 2) return was;
    if (v > was - fuzz && v < was + fuzz) return (int32_t)(((int64_t)was * 3 + v) / 4);
    if (v > was - 2 * fuzz && v < was + 2 * fuzz) return (int32_t)(((int64_t)was + v) / 2);
    return v;
}
static void said(Input *d, uint16_t type, uint16_t code, int32_t value) /* (l) */
{
    const uint64_t at = now_ns();
    if (type == EV_SYN) {
        if (code == SYN_REPORT && d->open_frame) tell(d, at, EV_SYN, SYN_REPORT, 0);
        return;
    }
    if (type >= INPUT_TYPES || code >= INPUT_KEYS || (type != EV_KEY && code >= 64) || !bit(d->can[type], code)) return;
    if (type == EV_KEY) {
        if (value != 2 && !value == !bit(d->down, code)) return;
        if (value == 2 && !bit(d->down, code)) return;
        if (value != 2) set(d->down, code, value), value = value != 0;
    } else if (type == EV_ABS) {
        if (code == ABS_MT_SLOT) {
            if (value >= 0 && value < d->slots) d->slot = value;
            return; /* it is told when there is something of it */
        }
        Axis *a = &d->axis[code];
        int32_t *is = &a->value;
        if (code >= ABS_MT_FIRST && d->slots) is = &d->finger[d->slot][code - ABS_MT_FIRST];
        if (code != ABS_MT_ID) value = settled(value, *is, a->fuzz);
        if (value == *is) return;
        *is = value;
        if (code >= ABS_MT_FIRST && d->slots && d->axis[ABS_MT_SLOT].value != d->slot) tell(d, at, EV_ABS, ABS_MT_SLOT, d->axis[ABS_MT_SLOT].value = d->slot);
    } else if (type == EV_REL && !value)
        return;
    tell(d, at, type, code, value);
}
void input_say(Input *d, uint16_t type, uint16_t code, int32_t value)
{
    if (!d) return;
    const uint64_t f = spin_lock(&l);
    said(d, type, code, value);
    spin_unlock(&l, f);
}
void input_end(Input *d)
{
    if (!d) return;
    const uint64_t f = spin_lock(&l);
    const bool any = d->open_frame;
    said(d, EV_SYN, SYN_REPORT, 0);
    const bool heard = any && d->readers;
    spin_unlock(&l, f);
    if (heard) poll_notify();
}
void input_finger(Input *d, int slot, bool down, int32_t x, int32_t y)
{
    if (!d || slot < 0 || slot >= d->slots) return;
    const uint64_t f = spin_lock(&l);
    const bool was = d->finger[slot][MT_ID] >= 0;
    said(d, EV_ABS, ABS_MT_SLOT, slot);
    if (down != was) said(d, EV_ABS, ABS_MT_ID, down ? (int32_t)(d->fingers++ & 0xffff) : -1);
    if (down) said(d, EV_ABS, ABS_MT_X, x), said(d, EV_ABS, ABS_MT_Y, y);
    int one = 0; /* for who only knows of one: the first there is */
    while (one < d->slots && d->finger[one][MT_ID] < 0) one++;
    said(d, EV_KEY, BTN_TOUCH, one < d->slots);
    if (one == slot && down) said(d, EV_ABS, ABS_X, x), said(d, EV_ABS, ABS_Y, y);
    spin_unlock(&l, f);
}

/* ---- programs ---- */

long input_open(File *f)
{
    const int n = (int)(f->node->rdev & 0xff) - INPUT_MINOR;
    Reader *r = kzalloc(sizeof *r);
    if (!r) return -ENOMEM;
    mutex_lock(&devices);
    Input *d = n >= 0 ? input_nth(n) : nullptr;
    if (d) {
        const uint64_t fl = spin_lock(&l);
        r->of = d, r->next = d->readers, d->readers = r;
        spin_unlock(&l, fl);
    }
    mutex_unlock(&devices);
    if (!d) return kfree(r), -ENODEV;
    f->priv = r;
    return 0;
}
static void input_close(File *f)
{
    Reader *r = f->priv;
    if (!r) return;
    const uint64_t fl = spin_lock(&l);
    if (r->of) {
        Reader **at = &r->of->readers;
        while (*at != r) at = &(*at)->next;
        *at = r->next;
        if (atomic_load(&r->of->only) == r) atomic_store(&r->of->only, nullptr);
    }
    spin_unlock(&l, fl);
    kfree(r);
}
typedef struct {
    int64_t s, us;
    uint16_t type, code;
    int32_t value;
} Event;
static_assert(sizeof(Event) == 24);
static long input_read(File *f, uint64_t buf, uint64_t n, uint64_t)
{
    Reader *r = f->priv;
    if (n && n < sizeof(Event)) return -EINVAL;
    for (;;) {
        const uint64_t gen = poll_begin();
        Said s[16];
        uint64_t done = 0;
        for (bool more = true; more && done + sizeof(Event) <= n;) {
            uint32_t k = 0;
            const uint64_t fl = spin_lock(&l), off = r->clock ? 0 : wall_ns() - now_ns();
            const bool gone = !r->of;
            for (; !gone && k < countof(s) && r->out != r->whole && done + (k + 1) * sizeof(Event) <= n; k++) s[k] = r->q[r->out++ % QUEUE];
            more = r->out != r->whole;
            spin_unlock(&l, fl);
            if (gone) return -ENODEV;
            Event e[countof(s)];
            for (uint32_t i = 0; i < k; i++) e[i] = (Event){(int64_t)((s[i].at + off) / 1000000000), (int64_t)((s[i].at + off) / 1000 % 1000000), s[i].type, s[i].code, s[i].value};
            if (copy_out(buf + done, e, k * sizeof(Event))) return -EFAULT;
            done += k * sizeof(Event);
            if (!k) break;
        }
        if (done || !n) return (long)done;
        if (f->flags & 04000 /* O_NONBLOCK */) return -EAGAIN;
        if (poll_sleep(gen, 0) == INTERRUPTED) return -ERESTART;
    }
}
static long input_write(File *f, uint64_t buf, uint64_t n, uint64_t) /* as if the device had said it */
{
    Reader *r = f->priv;
    if (n && n < sizeof(Event)) return -EINVAL;
    uint64_t done = 0;
    bool any = false;
    for (; done + sizeof(Event) <= n; done += sizeof(Event)) {
        Event e;
        if (copy_in(&e, buf + done, sizeof e)) return -EFAULT;
        const uint64_t fl = spin_lock(&l);
        Input *d = r->of;
        const Reader *only = d ? atomic_load(&d->only) : nullptr;
        if (d && (!only || only == r)) said(d, e.type, e.code, e.value), any |= e.type == EV_SYN;
        spin_unlock(&l, fl);
        if (!d) return -ENODEV;
    }
    if (any) poll_notify();
    return (long)done;
}
static uint32_t input_poll(File *f, uint32_t *stamp)
{
    Reader *r = f->priv;
    const uint64_t fl = spin_lock(&l);
    const uint32_t m = !r->of ? POLLHUP | POLLERR : r->out != r->whole ? POLLIN | POLLOUT : POLLOUT;
    stamp[0] = r->came, stamp[1] = 0;
    spin_unlock(&l, fl);
    return m;
}
static long give(uint64_t to, uint64_t room, const void *p, uint64_t n) { return n = MIN(n, room), copy_out(to, p, n) ? -EFAULT : (long)n; }
static void forget(Reader *r, uint16_t type) /* (l) what is asked for now is not told once more: that of this kind which still waits goes, and what is left of a moment with it */
{
    uint32_t to = r->out, any = 0;
    for (uint32_t i = r->out; i != r->in; i++) {
        const Said s = r->q[i % QUEUE];
        const bool end = s.type == EV_SYN && s.code == SYN_REPORT;
        if (s.type == type || (end && !any)) {
            if (i + 1 == r->whole) r->whole = to;
            continue;
        }
        r->q[to++ % QUEUE] = s, any = end ? 0 : any + 1;
        if (i + 1 == r->whole) r->whole = to;
    }
    r->in = to;
}
static long input_ioctl(File *f, uint64_t cmd, uint64_t arg)
{
    enum { WRITE = 1, READ, E = 'E' };
    const uint32_t nr = cmd & 0xff, way = cmd >> 30 & 3, size = cmd >> 16 & 0x3fff;
    Reader *r = f->priv;
    if ((cmd >> 8 & 0xff) != E) return -ENOTTY;
    mutex_lock(&devices); /* so that it stays */
    Input *d = r->of;
    long ret = -EINVAL;
    if (!d) ret = -ENODEV;
    else if (way == READ && nr == 1 && size == 4) ret = copy_out(arg, &(int){0x10001}, 4) ? -EFAULT : 0;
    else if (way == READ && nr == 2 && size == 8) ret = copy_out(arg, d->id, 8) ? -EFAULT : 0;
    else if (nr == 3 && size == 8) ret = -ENOSYS; /* nothing here repeats by itself */
    else if (way == READ && nr == 6) ret = give(arg, size, d->name, strlen(d->name) + 1);
    else if (way == READ && nr == 7) ret = *d->phys ? give(arg, size, d->phys, strlen(d->phys) + 1) : -ENOENT;
    else if (way == READ && nr == 8) ret = -ENOENT; /* it has no number of its own */
    else if (way == READ && nr == 9) ret = give(arg, size, &d->props, 8);
    else if (nr == 0xa && way == READ) { /* one thing of all fingers */
        uint32_t code;
        int32_t v[INPUT_SLOTS];
        if (copy_in(&code, arg, 4)) ret = -EFAULT;
        else if (d->slots && code >= ABS_MT_FIRST && code < INPUT_AXES && bit(d->can[EV_ABS], code)) {
            const uint64_t fl = spin_lock(&l);
            for (int i = 0; i < d->slots; i++) v[i] = d->finger[i][code - ABS_MT_FIRST];
            spin_unlock(&l, fl);
            ret = size < 4 || give(arg + 4, size - 4, v, 4 * (uint64_t)d->slots) < 0 ? -EFAULT : 0;
        }
    } else if (way == READ && nr >= 0x18 && nr <= 0x1b) { /* what is down; lights, sounds and switches there are none */
        uint64_t down[INPUT_KEYS / 64] = {0};
        const uint64_t fl = spin_lock(&l);
        if (nr == 0x18) memcpy(down, d->down, sizeof down), forget(r, EV_KEY);
        spin_unlock(&l, fl);
        ret = give(arg, size, down, nr == 0x18 ? sizeof down : 8);
    } else if (way == READ && nr >= 0x20 && nr < 0x40) {
        const uint32_t type = nr - 0x20;
        static const uint64_t none[2];
        ret = give(arg, size, type < INPUT_TYPES ? d->can[type] : none, type == EV_KEY ? INPUT_KEYS / 8 : type == 0x15 ? 16 : 8);
    } else if (way == READ && nr >= 0x40 && nr < 0x40 + INPUT_AXES) {
        if (bit(d->can[EV_ABS], nr - 0x40)) {
            const uint64_t fl = spin_lock(&l);
            const Axis a = d->axis[nr - 0x40];
            spin_unlock(&l, fl);
            ret = copy_out(arg, &a, MIN(size, sizeof a)) ? -EFAULT : 0;
        }
    } else if (way == WRITE && nr >= 0xc0 && nr < 0xc0 + INPUT_AXES) {
        Axis a = {0};
        if (nr - 0xc0 == ABS_MT_SLOT || !bit(d->can[EV_ABS], nr - 0xc0)) ret = -EINVAL;
        else if (copy_in(&a, arg, MIN(size, sizeof a))) ret = -EFAULT;
        else {
            const uint64_t fl = spin_lock(&l);
            d->axis[nr - 0xc0] = a, ret = 0;
            spin_unlock(&l, fl);
        }
    } else if (way == WRITE && nr == 0x84) ret = -EINVAL;
    else if (way == READ && nr == 0x84 && size == 4) ret = copy_out(arg, &(int){0}, 4) ? -EFAULT : 0; /* it cannot shake */
    else if (way == WRITE && nr == 0x90) { /* only for us; arg is the number itself */
        const uint64_t fl = spin_lock(&l);
        Reader *is = atomic_load(&d->only);
        ret = arg ? is ? -EBUSY : 0 : is == r ? 0 : -EINVAL;
        if (!ret) atomic_store(&d->only, arg ? r : nullptr);
        spin_unlock(&l, fl);
    } else if (way == WRITE && nr == 0x91 && !arg) { /* who has it from us shall have no more of it */
        const uint64_t fl = spin_lock(&l);
        Reader **at = &d->readers;
        while (*at != r) at = &(*at)->next;
        *at = r->next, r->of = nullptr, r->came++;
        if (atomic_load(&d->only) == r) atomic_store(&d->only, nullptr);
        spin_unlock(&l, fl);
        ret = 0;
    } else if (way == WRITE && nr == 0xa0 && size == 4) {
        uint32_t c;
        ret = copy_in(&c, arg, 4) ? -EFAULT : c == 0 || c == 1 || c == 7 ? 0 : -EINVAL;
        if (!ret && c != r->clock) {
            const uint64_t fl = spin_lock(&l);
            r->clock = c, r->in = r->out = r->whole = 0; /* what waits has the other clock's time */
            spin_unlock(&l, fl);
        }
    }
    mutex_unlock(&devices);
    if (!ret && nr == 0x91) poll_notify();
    return ret;
}
const FileOps input_ops = {.name = "input", .read = input_read, .write = input_write, .poll = input_poll, .ioctl = input_ioctl, .close = input_close};
