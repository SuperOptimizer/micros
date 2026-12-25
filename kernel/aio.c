/* Linux's first calls for reading and writing without waiting (io_setup, io_submit, io_getevents; libaio). Here each is done at once, where it is submitted, and what
   came of it waits to be asked for: programs that want them get what they count on, but for the time. */
#include "fs.h"

typedef struct {
    uint64_t data, obj;
    int64_t res, res2;
} Event;
typedef struct Aio Aio;
struct Aio {
    Aio *next;
    uint64_t id; /* the address of a page of the program's, which is what its library expects */
    uint32_t most, n, first;
    int users;
    bool gone;
    WaitQ wait;
    Event v[];
};
static Spin lock;

static Aio *get(Space *s, uint64_t id) /* to be put */
{
    uint64_t f = spin_lock(&lock);
    Aio *a = s->aios;
    while (a && a->id != id) a = a->next;
    if (a) a->users++;
    spin_unlock(&lock, f);
    return a;
}
static void put(Aio *a)
{
    uint64_t f = spin_lock(&lock);
    const bool last = !--a->users;
    spin_unlock(&lock, f);
    if (last) kfree(a);
}
static long setup(Space *s, uint64_t most, uint64_t uid)
{
    uint64_t was;
    if (copy_in(&was, uid, 8)) return -EFAULT;
    if (was || !most || most > 1 << 23) return -EINVAL;
    if (most > 65536) return -EAGAIN;
    Aio *a = kzalloc(sizeof *a + most * sizeof(Event));
    if (!a) return -ENOMEM;
    const long at = file_mmap(this_thread()->proc, 0, PAGE, 1, 0x22, nullptr, 0, nullptr, nullptr);
    if (at < 0) return kfree(a), at;
    a->id = (uint64_t)at, a->most = (uint32_t)most, a->users = 1;
    if (copy_out(uid, &a->id, 8)) return mem_unmap(s, a->id, PAGE), kfree(a), -EFAULT;
    uint64_t f = spin_lock(&lock);
    a->next = s->aios, s->aios = a;
    spin_unlock(&lock, f);
    return 0;
}
static long destroy(Space *s, uint64_t id)
{
    uint64_t f = spin_lock(&lock);
    Aio **pp = &s->aios, *a;
    while (*pp && (*pp)->id != id) pp = &(*pp)->next;
    if ((a = *pp)) *pp = a->next, a->gone = true, wq_wake(&a->wait, ALL);
    spin_unlock(&lock, f);
    if (!a) return -EINVAL;
    mem_unmap(s, id, PAGE), put(a);
    return 0;
}
static long submit(Proc *p, uint64_t id, long n, uint64_t ulist)
{
    enum { PREAD, PWRITE, FSYNC, FDSYNC, PREADV = 7, PWRITEV };
    struct {
        uint64_t data;
        uint32_t key, how;
        uint16_t op;
        int16_t prio;
        uint32_t fd;
        uint64_t buf, len, off, none;
        uint32_t flags, resfd;
    } c;
    static_assert(sizeof c == 64);
    Aio *a = get(p->space, id);
    if (!a) return -EINVAL;
    long r = n < 0 ? -EINVAL : 0, i = 0;
    for (; i < n && !r; i++) {
        uint64_t at;
        if (copy_in(&at, ulist + 8 * (uint64_t)i, 8) || copy_in(&c, at, sizeof c)) r = -EFAULT;
        else if (c.none || (int64_t)c.len < 0 || (c.flags & ~3u)) r = -EINVAL;
        if (r) break;
        File *f = fd_get(p, c.fd), *tell = nullptr;
        if (!f) r = -EBADF;
        else if ((c.flags & 1) && !(tell = eventfd_get(p, c.resfd))) r = -EINVAL;
        else if ((c.op == PREAD || c.op == PREADV) && (f->flags & 3) == 1) r = -EBADF;
        else if ((c.op == PWRITE || c.op == PWRITEV) && !(f->flags & 3)) r = -EBADF;
        else if (c.op > PWRITEV || (c.op > FDSYNC && c.op < PREADV)) r = -EINVAL;
        else if ((c.op == FSYNC || c.op == FDSYNC) && !f->node) r = -EINVAL;
        uint64_t fl = spin_lock(&lock);
        if (!r && a->n == a->most) r = -EAGAIN;
        spin_unlock(&lock, fl);
        if (!r) {
            long got = c.op == FSYNC || c.op == FDSYNC ? file_sync(f) : fs_rw(p, c.fd, c.buf, c.len, c.op == PWRITE || c.op == PWRITEV, c.off, c.op >= PREADV);
            if (got == -ERESTART) got = -EINTR;
            fl = spin_lock(&lock);
            if (a->n < a->most) a->v[(a->first + a->n++) % a->most] = (Event){c.data, at, got, 0};
            wq_wake(&a->wait, ALL);
            spin_unlock(&lock, fl);
            if (tell) eventfd_signal(tell);
        }
        if (tell) file_put(tell);
        if (f) file_put(f);
        if (r) break;
    }
    put(a);
    return i ? i : r;
}
static long events(Proc *p, uint64_t id, long least, long most, uint64_t to, uint64_t utime)
{
    uint64_t t[2], until = 0;
    if (utime) {
        if (copy_in(t, utime, 16)) return -EFAULT;
        if ((int64_t)t[0] < 0 || t[1] >= 1000000000) return -EINVAL;
        until = poll_deadline(t[0] * 1000000000 + t[1]);
    }
    Aio *a = get(p->space, id);
    if (!a) return -EINVAL;
    long done = 0, r = least < 0 || most < 0 || least > most ? -EINVAL : 0;
    while (!r && done < most) {
        Event e;
        uint64_t f = spin_lock(&lock);
        while (!a->n && !r && done < least) {
            const int why = a->gone ? TIMEDOUT : wq_wait(&a->wait, &lock, until, ATT_SIG | ATT_KILL);
            if (why != WOKEN) r = why == TIMEDOUT ? 1 : -EINTR;
        }
        const bool any = a->n;
        if (any) e = a->v[a->first], a->first = (a->first + 1) % a->most, a->n--;
        spin_unlock(&lock, f);
        if (!any) break;
        if (copy_out(to + 32 * (uint64_t)done, &e, sizeof e)) r = -EFAULT;
        else done++, r = 0;
    }
    put(a);
    return done ? done : r == 1 ? 0 : r;
}
void aio_drop(Space *s) /* it goes */
{
    for (Aio *a; (a = s->aios);) s->aios = a->next, kfree(a);
}
long aio_syscall(Proc *p, uint64_t nr, const uint64_t a[6])
{
    switch (nr) {
    case 206: return setup(p->space, (uint32_t)a[0], a[1]);
    case 207: return destroy(p->space, a[0]);
    case 209: return submit(p, a[0], (long)a[1], a[2]);
    case 210: { /* io_cancel: it is over already */
        Aio *x = get(p->space, a[0]);
        uint32_t key;
        if (copy_in(&key, a[1] + 8, 4)) return x ? put(x) : (void)0, -EFAULT;
        return x ? put(x), -EAGAIN : -EINVAL;
    }
    }
    if (nr == 333 && a[5]) { /* io_pgetevents: with a mask of signals */
        uint64_t m[2];
        Thread *t = this_thread();
        if (copy_in(m, a[5], 16)) return -EFAULT;
        long r = sig_mask_swap(t, m[0], m[1]);
        if (!r) r = events(p, a[0], (long)a[1], (long)a[2], a[3], a[4]), sig_mask_back(t, r == -EINTR);
        return r;
    }
    return events(p, a[0], (long)a[1], (long)a[2], a[3], a[4]);
}
