/* Leases (fcntl's F_SETLEASE): who holds one on a file is told, by a signal, before somebody else opens it in a way that the lease is against, and has some time to
   write back what it has kept; meanwhile the other waits. That is what file servers use. */
#include "fs.h"

enum { RD, WR, NONE, SIGIO_ = 29, O_NONBLOCK_ = 0x800, CAP_LEASE = 28 };
struct Lease {
    Lease *next;
    File *f;        /* no reference: it goes with the file */
    int type, want; /* want: what is left of it once it is given up as asked; type, if nobody asks */
    uint64_t until; /* 0: nobody asks */
};
static Spin lock;
static WaitQ gave;

static bool against(const Lease *l, bool write) { return l->want == WR || (write && l->want == RD); }
static Lease **of(File *f)
{
    Lease **pp = &f->node->leases;
    while (*pp && (*pp)->f != f) pp = &(*pp)->next;
    return pp;
}
long lease_get(File *f)
{
    if (!f->node || TYPE(f->node) != S_IFREG) return -EINVAL;
    uint64_t fl = spin_lock(&lock);
    const Lease *l = *of(f);
    const long r = l ? l->want : NONE;
    spin_unlock(&lock, fl);
    return r;
}
long lease_set(File *f, int fd, uint64_t type)
{
    Node *n = f->node;
    if (type > NONE) return -EINVAL;
    if (!n || TYPE(n) != S_IFREG || !f->mount) return -EINVAL;
    if (n->uid != my_uid() && !can(CAP_LEASE)) return -EACCES;
    Lease *new = type == NONE ? nullptr : kzalloc(sizeof *new), *gone = nullptr;
    if (type != NONE && !new) return -ENOMEM;
    if (new && sigio_mine(f, fd)) return kfree(new), -ENOMEM;
    long r = 0;
    uint64_t fl = spin_lock(&lock);
    Lease **pp = of(f), *l = *pp;
    if (type == NONE) {
        if (l) *pp = l->next, gone = l;
        else r = -EAGAIN;
    } else {
        const uint32_t open = atomic_load(&n->writers) + atomic_load(&n->readers);
        if (type == RD ? atomic_load(&n->writers) != 0 : open > 1) r = -EAGAIN;
        for (const Lease *o = n->leases; o; o = o->next)
            if (o != l && (type == WR || o->type == WR)) r = -EAGAIN;
        if (l && l->until && (int)type > l->want) r = -EAGAIN;
        if (l && l->until && l->want == NONE) r = -EAGAIN;
        if (!r && l) l->type = l->want = (int)type, l->until = 0;
        else if (!r) new->f = f, new->type = new->want = (int)type, new->next = n->leases, n->leases = new, new = nullptr;
    }
    wq_wake(&gave, ALL);
    spin_unlock(&lock, fl);
    kfree(new), kfree(gone);
    return r;
}
void lease_gone(File *f)
{
    if (!f->node || !f->node->leases) return;
    uint64_t fl = spin_lock(&lock);
    Lease **pp = of(f), *l = *pp;
    if (l) *pp = l->next, wq_wake(&gave, ALL);
    spin_unlock(&lock, fl);
    kfree(l);
}
long lease_break(Node *n, bool write, bool wait) /* somebody is to open n, or cut it: 0 once no lease is against it */
{
    if (!n->leases) return 0;
    char t[24];
    knob_said("lease-break-time", t, sizeof t);
    uint64_t secs = 0;
    for (const char *c = t; *c >= '0' && *c <= '9'; c++) secs = MIN(secs * 10 + (uint64_t)(*c - '0'), 100000ull);
    long r = 0;
    for (;;) {
        File *tell[8];
        int k = 0;
        bool any = false;
        uint64_t first = ~0ull, now = now_ns();
        uint64_t fl = spin_lock(&lock);
        for (Lease **pp = &n->leases, *l; (l = *pp);) {
            const bool was = l->until;
            if (was && now >= l->until) { /* it had its time */
                if (l->want == NONE) {
                    *pp = l->next, kfree(l);
                    continue;
                }
                l->type = l->want, l->until = 0;
            }
            if (against(l, write) || (l->until && (l->type == WR || write))) {
                any = true;
                const int want = write ? NONE : RD;
                if (!was || want > l->want) l->want = MAX(want, l->until ? l->want : want);
                if (!l->until) {
                    l->until = now + secs * 1000000000 + 1;
                    if (k < (int)countof(tell)) atomic_fetch_add(&l->f->refs, 1), tell[k++] = l->f;
                }
                first = MIN(first, l->until);
            }
            pp = &l->next;
        }
        spin_unlock(&lock, fl);
        for (int i = 0; i < k; i++) sigio_tell(tell[i], 3 /* POLL_MSG */), file_put(tell[i]);
        if (!any) return 0;
        if (!wait) return -EAGAIN;
        fl = spin_lock(&lock);
        if (n->leases && wq_wait(&gave, &lock, first, ATT_SIG | ATT_KILL) == INTERRUPTED) r = -ERESTART;
        spin_unlock(&lock, fl);
        if (r) return r;
    }
}
