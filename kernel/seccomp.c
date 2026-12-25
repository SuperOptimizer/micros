/* Which calls a thread may make: seccomp(2). A thread that is to run what it does not trust, or is not trusted itself, gives up most of the kernel: every call of its
   goes past the programs (bpf.c) that it has set up, of which the strictest answer counts. They can never be taken off again, and all that it starts has them.
   Nobody is asked: SECCOMP_RET_USER_NOTIF and ..._TRACE answer that there is no such call, as they do on Linux where nobody listens. */
#include "k.h"

enum { STRICT, FILTER, AVAILABLE };
enum { TSYNC = 1, LOG = 2, SPEC_ALLOW = 4, TSYNC_ESRCH = 16, KNOWN = TSYNC | LOG | SPEC_ALLOW | TSYNC_ESRCH };
enum : uint32_t { KILL_PROCESS = 0x80000000, KILL_THREAD = 0, TRAP = 0x30000, ERRNO = 0x50000, USER_NOTIF = 0x7fc00000, TRACE = 0x7ff00000, LOGGED = 0x7ffc0000, ALLOW = 0x7fff0000 };
#ifdef __aarch64__
enum { MACHINE = (int)0xc00000b7 };
#define NUMBER(f) ((int32_t)(f)->x[8]) /* AArch64's own, which is what the programs know */
#define KEPT(f)   ((long)(f)->x[0])
#else
enum { MACHINE = (int)0xc000003e };
#define NUMBER(f) ((int32_t)(f)->rax)
#define KEPT(f)   ((long)(int32_t)(f)->rax)
#endif
enum { ALL_OPS = 32768, SIGSYS = 31, SIGKILL = 9 };
struct Rules {
    atomic_int refs;
    bool strict;
    uint32_t count, ops; /* with those before it */
    Rules *before;
    Filter *filter;
};
typedef struct { /* what a program sees of a call */
    int32_t nr;
    uint32_t arch;
    uint64_t at, arg[6];
} Call;

Rules *rules_ref(Rules *r)
{
    if (r) atomic_fetch_add(&r->refs, 1);
    return r;
}
void rules_put(Rules *r)
{
    for (Rules *next; r && atomic_fetch_sub(&r->refs, 1) == 1; r = next) next = r->before, kfree(r->filter), kfree(r);
}
uint32_t rules_count(const Rules *r) { return r ? r->count : 0; }

bool rules_stop(Frame *f, long *r)
{
    Thread *t = this_thread();
    const Call c = {NUMBER(f), (uint32_t)MACHINE, f->rip, {f->rdi, f->rsi, f->rdx, f->r10, f->r8, f->r9}};
    uint32_t what = ALLOW;
    for (const Rules *u = t->rules; u; u = u->before) {
        if (u->strict) {
            const int32_t nr = (int32_t)f->rax;
            if (nr != 0 && nr != 1 && nr != 15 && nr != 60) proc_exit(SIGKILL);
            continue;
        }
        uint32_t v = bpf_run(u->filter, &(Seen){.p = (const uint8_t *)&c, .len = sizeof c, .native = true});
        if ((int32_t)(v & 0xffff0000) < (int32_t)(what & 0xffff0000)) what = v; /* (the last one set up goes first, and wins if others say the same) */
    }
    int data = what & 0xffff;
    switch (what & 0xffff0000) {
    case ALLOW: case LOGGED: return false;
    case ERRNO: return *r = -MIN(data, 4095), true;
    case TRACE:
        if (trace_seccomp(f, (uint32_t)data, r)) return (int32_t)f->rax < 0;
        return *r = -ENOSYS, true;
    case USER_NOTIF: return *r = -ENOSYS, true;
    case TRAP:
        *r = KEPT(f); /* the handler finds the registers as they were, and says in them what the call returns */
        if (!sig_fault_with(SIGSYS, (SigInfo){.code = 1, .pid = c.nr, .uid = MACHINE, .val = c.at, .err = data})) proc_exit(SIGSYS);
        return true;
    case KILL_THREAD: thread_die(SIGSYS);
    default: proc_exit(SIGSYS);
    }
}

static bool may_read(const BpfOp *o) /* of all that a program may do that which makes sense here */
{
    switch (o->code) {
    case 0x20: return o->k < sizeof(Call) && !(o->k & 3);                                       /* a word of the call */
    case 0x00: case 0x01: case 0x60: case 0x61: case 0x80: case 0x81: case 0x02: case 0x03:     /* numbers, its own memory, the length */
    case 0x06: case 0x16: case 0x07: case 0x87: return true;
    }
    int what = o->code & 0xf0;
    return ((o->code & 7) == 4 && what != 0x90) || (o->code & 7) == 5;
}
static bool goes_back(const Rules *r, const Rules *to) /* these are what that thread has, and maybe more */
{
    while (r && r != to) r = r->before;
    return r == to;
}
static long add(Rules *n, bool all)
{
    Thread *t = this_thread();
    Proc *p = t->proc;
    long r = 0;
    n->refs = 1;
    uint64_t f = spin_lock(&p->sig);
    n->before = t->rules, n->count = rules_count(t->rules) + 1, n->ops = (t->rules ? t->rules->ops + 4 : 0) + (n->filter ? (uint32_t)n->filter->n : 0);
    if (n->ops > ALL_OPS) r = -ENOMEM;
    for (Thread *o = p->threads; all && !r && o; o = o->pnext)
        if (!goes_back(t->rules, o->rules)) r = o->tid;
    if (!r) { /* (n has the reference to what was there) */
        for (Thread *o = p->threads; all && o; o = o->pnext) {
            if (o == t) continue;
            Rules *was = o->rules;
            o->rules = rules_ref(n);
            if (was) atomic_fetch_sub(&was->refs, 1); /* (not the last: n goes back to it) */
        }
        t->rules = n;
    }
    spin_unlock(&p->sig, f);
    if (r) kfree(n->filter), kfree(n);
    return r;
}
long rules_set(uint64_t op, uint64_t flags, uint64_t args)
{
    struct {
        uint16_t n;
        uint64_t at;
    } h;
    uint32_t what;
    if (op == AVAILABLE) {
        static const uint32_t known[] = {KILL_PROCESS, KILL_THREAD, TRAP, ERRNO, LOGGED, ALLOW, TRACE};
        if (flags) return -EINVAL;
        if (copy_in(&what, args, 4)) return -EFAULT;
        for (size_t i = 0; i < countof(known); i++)
            if (known[i] == what) return 0;
        return -EOPNOTSUPP;
    }
    if (op > FILTER || (op == STRICT && (flags || args))) return -EINVAL;
    if (op == STRICT && this_thread()->rules) return -EINVAL;
    if (flags & ~(uint64_t)KNOWN) return -EINVAL;
    if (op == FILTER && copy_in(&h, args, sizeof h)) return -EFAULT;
    if (op == FILTER && (!h.n || h.n > 4096)) return -EINVAL;
    if (op == FILTER && !this_thread()->proc->cred.no_new && !can(CAP_SYS_ADMIN)) return -EACCES;
    Rules *n = kzalloc(sizeof *n);
    if (!n) return -ENOMEM;
    if (op == STRICT) return n->strict = true, add(n, false);
    n->filter = kmalloc(sizeof *n->filter + h.n * sizeof(BpfOp));
    long r = !n->filter ? -ENOMEM : (n->filter->n = h.n, copy_in(n->filter->op, h.at, h.n * sizeof(BpfOp))) ? -EFAULT : bpf_sound(n->filter) ? 0 : -EINVAL;
    for (int i = 0; !r && i < h.n; i++)
        if (!may_read(&n->filter->op[i])) r = -EINVAL;
    if (r) return kfree(n->filter), kfree(n), r;
    r = add(n, flags & TSYNC);
    return r > 0 && (flags & TSYNC_ESRCH) ? -ESRCH : r;
}
