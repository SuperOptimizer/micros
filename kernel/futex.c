/* Futexes: what a C library builds its locks, condition variables and thread joins from. A thread sleeps here on an
   address of its process's memory, provided the word there still holds the value it saw, until another thread wakes
   that address. The addresses are a process's own: memory shared between processes that do not share an address space
   does not exist here yet. One lock for all of them; a program only comes here when its lock is contended. */
#include "k.h"

typedef struct Waiter {
    struct Waiter *next;
    Space *space;
    uint64_t addr;
    uint32_t bits; /* FUTEX_WAIT_BITSET's: a wake with none of them in common passes it by */
    bool woken;
    WaitQ q;
} Waiter;
static Spin lock;
static Waiter *buckets[256]; /* each in the order they came */

static Waiter **bucket(Space *s, uint64_t addr) { return &buckets[((uint64_t)s ^ addr >> 2) * 0x9e3779b97f4a7c15ull >> 56]; }
static void take(Waiter *w)
{
    Waiter **pp = bucket(w->space, w->addr);
    while (*pp != w) pp = &(*pp)->next;
    *pp = w->next;
}
static void put(Waiter *w)
{
    Waiter **pp = bucket(w->space, w->addr);
    while (*pp) pp = &(*pp)->next;
    w->next = nullptr, *pp = w;
}
/* lock held: up to n of addr's sleepers woken, then up to `move` more made sleepers of addr2. How many of both. */
static long wake(Space *s, uint64_t addr, long n, uint32_t bits, long move, uint64_t addr2)
{
    long done = 0;
    for (Waiter *w = *bucket(s, addr), *next; w && n + move > 0; w = next) {
        next = w->next;
        if (w->space != s || w->addr != addr || !(w->bits & bits)) continue;
        take(w);
        if (n > 0) {
            n--, w->woken = true;
            wq_wake(&w->q, 1);
        } else {
            move--, w->addr = addr2;
            put(w);
        }
        done++;
    }
    return done;
}
void futex_wake(Space *s, uint64_t addr, int n)
{
    uint64_t f = spin_lock(&lock);
    wake(s, addr, n, ~0u, 0, 0);
    spin_unlock(&lock, f);
}
long futex(Thread *t, uint64_t addr, uint64_t op, uint64_t val, uint64_t arg, uint64_t addr2, uint64_t val3)
{
    enum { WAIT = 0, WAKE = 1, REQUEUE = 3, CMP_REQUEUE = 4, WAIT_BITSET = 9, WAKE_BITSET = 10 };
    Space *s = t->proc->space;
    unsigned cmd = op & 0x7f; /* without "private", which they all are, and the choice of clock */
    uint64_t ts[2], deadline = 0, f;
    uint32_t now;
    long r;
    if ((addr & 3) || !urange(addr, 4)) return -EINVAL;
    switch (cmd) {
    case WAIT:
    case WAIT_BITSET: {
        if (cmd == WAIT) val3 = ~0u;
        if (!(uint32_t)val3) return -EINVAL;
        if (arg && copy_in(ts, arg, 16)) return -EFAULT;
        if (arg) { /* WAIT's is from now, the other's a time by one clock or the other */
            uint64_t ns = ts[0] * 1000000000 + ts[1], base = op & 0x100 ? wall_base : 0;
            deadline = MAX(cmd == WAIT ? ns + now_ns() : ns > base ? ns - base : 0, 1);
        }
        Waiter w = {.space = s, .addr = addr, .bits = (uint32_t)val3};
        f = spin_lock(&lock);
        r = copy_in(&now, addr, 4); /* read under the lock a waker takes after it has changed the word */
        if (r || now != (uint32_t)val) {
            spin_unlock(&lock, f);
            return r ? r : -EAGAIN;
        }
        put(&w);
        int why = wq_wait(&w.q, &lock, deadline, ATT_SIG | ATT_KILL);
        if (!w.woken) take(&w);
        spin_unlock(&lock, f);
        /* Interrupted: one without a time, or with a time on the clock, can simply be made again. */
        return w.woken ? 0 : why == TIMEDOUT ? -ETIMEDOUT : arg && cmd == WAIT ? -EINTR : -ERESTART;
    }
    case WAKE:
    case WAKE_BITSET:
        if (cmd == WAKE) val3 = ~0u;
        if (!(uint32_t)val3) return -EINVAL;
        f = spin_lock(&lock);
        r = wake(s, addr, (int)val < 0 ? 0 : (int)val, (uint32_t)val3, 0, 0);
        spin_unlock(&lock, f);
        return r;
    case REQUEUE:
    case CMP_REQUEUE:
        if ((addr2 & 3) || !urange(addr2, 4) || (int)val < 0 || (int)arg < 0) return -EINVAL;
        f = spin_lock(&lock);
        r = cmd == CMP_REQUEUE ? copy_in(&now, addr, 4) : 0;
        if (!r) r = cmd == CMP_REQUEUE && now != (uint32_t)val3 ? -EAGAIN : wake(s, addr, (int)val, ~0u, (int)arg, addr2);
        spin_unlock(&lock, f);
        return r;
    }
    return -ENOSYS; /* priority inheritance and the rest: nothing we run asks */
}
