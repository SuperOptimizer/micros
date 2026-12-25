/* Futexes: what a C library builds its locks, condition variables and thread joins from. A thread sleeps here on an
   address of its process's memory, provided the word there still holds the value it saw, until another thread wakes
   that address. In memory that processes share it is the place in the machine's memory that counts, wherever each of
   them has it mapped; elsewhere, and if the program says that it is private, the address and whose it is. One lock for
   all of them; a program only comes here when its lock is contended. */
#include "k.h"

typedef struct {
    void *space; /* null: addr is a physical one; or a file, and the place in it */
    uint64_t addr;
} Key;
typedef struct Waiter {
    struct Waiter *next;
    Key key;
    uint32_t bits; /* FUTEX_WAIT_BITSET's: a wake with none of them in common passes it by */
    bool woken;
    WaitQ q;
} Waiter;
static Spin lock;
static Waiter *buckets[256]; /* each in the order they came */

static Key key(Space *s, uint64_t addr, bool private)
{
    uint64_t pa = private ? 0 : uvm_common(s->root, addr), off;
    void *file;
    if (!private && !pa && share_place(s, addr, &file, &off)) return (Key){file, off}; /* (a file on a volume, whose pages come and go) */
    return pa ? (Key){nullptr, pa} : (Key){s, addr};
}
static Waiter **bucket(Key k) { return &buckets[((uint64_t)k.space ^ k.addr >> 2) * 0x9e3779b97f4a7c15ull >> 56]; }
static void take(Waiter *w)
{
    Waiter **pp = bucket(w->key);
    while (*pp != w) pp = &(*pp)->next;
    *pp = w->next;
}
static void put(Waiter *w)
{
    Waiter **pp = bucket(w->key);
    while (*pp) pp = &(*pp)->next;
    w->next = nullptr, *pp = w;
}
/* lock held: up to n of k's sleepers woken, then up to `move` more made sleepers of `to`. How many of both. */
static long wake(Key k, long n, uint32_t bits, long move, Key to)
{
    long done = 0;
    for (Waiter *w = *bucket(k), *next; w && n + move > 0; w = next) {
        next = w->next;
        if (w->key.space != k.space || w->key.addr != k.addr || !(w->bits & bits)) continue;
        take(w);
        if (n > 0) {
            n--, w->woken = true;
            wq_wake(&w->q, 1);
        } else {
            move--, w->key = to;
            put(w);
        }
        done++;
    }
    return done;
}
void futex_wake(Space *s, uint64_t addr, int n)
{
    Key k = key(s, addr, false);
    uint64_t f = spin_lock(&lock);
    wake(k, n, ~0u, 0, k);
    spin_unlock(&lock, f);
}
/* set_robust_list: a ring of the locks held, each that far from its place in the ring, and one that is just being taken or given back. */
static void left(Thread *t, uint64_t at)
{
    enum : uint32_t { WAITERS = 1u << 31, DIED = 1u << 30, WHO = DIED - 1 };
    Space *s = t->proc->space;
    uint64_t pa = 0;
    if (at & 3) return;
    while (!pa) {
        if (!ureach(at, 4)) return;
        mutex_lock(&s->lock); /* the page stays */
        if (!(pa = uvm_resolve(s->root, at))) mutex_unlock(&s->lock); /* (it has just gone to swap) */
    }
    _Atomic uint32_t *w = P2V(pa);
    uint32_t v = atomic_load(w);
    const uint32_t me = (uint32_t)t->nr[t->proc->pids->level];
    while ((v & WHO) == me && !atomic_compare_exchange_weak(w, &v, (v & WAITERS) | DIED)) {}
    mutex_unlock(&s->lock);
    if ((v & WHO) == me && (v & WAITERS)) futex_wake(s, at, 1);
}
void futex_robust(Thread *t)
{
    uint64_t head[3], at, next, pending;
    const uint64_t ring = t->robust;
    t->robust = 0;
    if (copy_in(head, ring, sizeof head)) return;
    pending = head[2] & ~1ull;
    at = head[0] & ~1ull;
    for (int i = 0; i < 2048 && at != ring; i++, at = next & ~1ull) {
        bool more = !copy_in(&next, at, 8);
        if (at != pending) left(t, at + head[1]);
        if (!more) break;
    }
    if (pending) left(t, pending + head[1]);
}
long futex(Thread *t, uint64_t addr, uint64_t op, uint64_t val, uint64_t arg, uint64_t addr2, uint64_t val3)
{
    enum { WAIT = 0, WAKE = 1, REQUEUE = 3, CMP_REQUEUE = 4, WAIT_BITSET = 9, WAKE_BITSET = 10 };
    Space *s = t->proc->space;
    unsigned cmd = op & 0x7f; /* without "private" and the choice of clock */
    uint64_t ts[2], deadline = 0, f;
    uint32_t now;
    long r;
    if ((addr & 3) || !urange(addr, 4)) return -EINVAL;
    Key k = key(s, addr, op & 0x80), to;
    switch (cmd) {
    case WAIT:
    case WAIT_BITSET: {
        if (cmd == WAIT) val3 = ~0u;
        if (!(uint32_t)val3) return -EINVAL;
        if (arg && copy_in(ts, arg, 16)) return -EFAULT;
        if (arg) { /* WAIT's is from now, the other's a time by one clock or the other */
            uint64_t ns = ts[0] * 1000000000 + ts[1], base = op & 0x100 ? wall_base : (uint64_t)clock_ahead(1);
            deadline = MAX(cmd == WAIT ? call_due(ns + now_ns()) : (int64_t)(ns - base) > 0 ? ns - base : 0, 1);
        }
        Waiter w = {.key = k, .bits = (uint32_t)val3};
    again:
        f = spin_lock(&lock);
        r = copy_in(&now, addr, 4); /* read under the lock a waker takes after it has changed the word */
        if (r || now != (uint32_t)val) {
            spin_unlock(&lock, f);
            if (r && uread(addr, 4)) goto again;
            return r ? r : -EAGAIN;
        }
        put(&w);
        int why = wq_wait(&w.q, &lock, deadline, ATT_SIG | ATT_KILL);
        if (!w.woken) take(&w);
        spin_unlock(&lock, f);
        if (why == INTERRUPTED && cmd == WAIT) t->due = deadline;
        /* Interrupted: one without a time, or with a time on the clock, can simply be made again. */
        return w.woken ? 0 : why == TIMEDOUT ? -ETIMEDOUT : arg && cmd == WAIT ? -EINTR : -ERESTART;
    }
    case WAKE:
    case WAKE_BITSET:
        if (cmd == WAKE) val3 = ~0u;
        if (!(uint32_t)val3) return -EINVAL;
        f = spin_lock(&lock);
        r = wake(k, (int)val < 0 ? 0 : (int)val, (uint32_t)val3, 0, k);
        spin_unlock(&lock, f);
        return r;
    case REQUEUE:
    case CMP_REQUEUE:
        if ((addr2 & 3) || !urange(addr2, 4) || (int)val < 0 || (int)arg < 0) return -EINVAL;
        to = key(s, addr2, op & 0x80);
    once_more:
        f = spin_lock(&lock);
        r = cmd == CMP_REQUEUE ? copy_in(&now, addr, 4) : 0;
        if (!r) r = cmd == CMP_REQUEUE && now != (uint32_t)val3 ? -EAGAIN : wake(k, (int)val, ~0u, (int)arg, to);
        spin_unlock(&lock, f);
        if (r == -EFAULT && uread(addr, 4)) goto once_more;
        return r;
    }
    return -ENOSYS; /* priority inheritance and the rest: nothing we run asks */
}
