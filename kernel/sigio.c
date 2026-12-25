/* A signal when something can be read or written: O_ASYNC, with fcntl's F_SETOWN and F_SETSIG (SIGIO, if nothing else was said). Whatever has changed in
   something that poll can ask about says so (poll_notify): here a thread listens too, once there is anything it is to look at. */
#include "fs.h"

enum { O_ASYNC = 0x2000, SIGIO = 29 };
static struct Owned { /* what has been said about a file */
    struct Owned *next;
    File *f;     /* no reference: it goes with the file */
    int who, tid; /* a process, or -group; or one of its threads */
    int sig;     /* 0: SIGIO, without saying what it is about */
    int fd;
    bool on;
    uint32_t stamp[2], had;
} *list;
static Spin lock;

static struct Owned *of(const File *f) /* lock held */
{
    struct Owned *o = list;
    while (o && o->f != f) o = o->next;
    return o;
}
static void watcher(void *)
{
    enum { MOST = 32 };
    for (uint64_t gen;;) {
        gen = poll_begin();
        struct {
            int who, tid, sig, fd;
            uint32_t m;
        } say[MOST];
        int n = 0;
        uint64_t f = spin_lock(&lock);
        for (struct Owned *o = list; o && n < MOST; o = o->next) {
            if (!o->on || !o->who) continue;
            uint32_t stamp[2], m = poll_bits(o->f, stamp) & (POLLIN | POLLOUT | POLLERR | POLLHUP | POLLPRI);
            const bool news = m && (stamp[0] != o->stamp[0] || stamp[1] != o->stamp[1] || (m & ~o->had));
            o->stamp[0] = stamp[0], o->stamp[1] = stamp[1], o->had = m;
            if (news) say[n].who = o->who, say[n].tid = o->tid, say[n].sig = o->sig, say[n].fd = o->fd, say[n++].m = m;
        }
        spin_unlock(&lock, f);
        for (int i = 0; i < n; i++) {
            const SigInfo with = {.code = say[i].m & POLLIN ? 1 : say[i].m & POLLOUT ? 2 : say[i].m & POLLPRI ? 5 : 6 /* POLL_IN, _OUT, _PRI, _HUP */, .pid = (int)say[i].m, .val = (uint64_t)say[i].fd};
            proc_kill_with(nullptr, say[i].who, say[i].tid, say[i].sig ? say[i].sig : SIGIO, say[i].sig ? &with : &(SigInfo){.code = 0x80});
        }
        if (n < MOST) poll_sleep(gen, 0);
    }
}
static struct Owned *note(File *f, uint64_t *fl) /* with the lock held, if there is memory */
{
    struct Owned *new = kzalloc(sizeof *new), *o;
    *fl = spin_lock(&lock);
    if ((o = of(f))) kfree(new);
    else if ((o = new)) o->f = f, o->next = list, list = o, f->owned = true;
    if (!o) spin_unlock(&lock, *fl);
    return o;
}
long sigio_on(File *f, int fd, bool on)
{
    static atomic_bool started;
    uint64_t fl;
    if (!f->ops->poll || f->ops->seek) return 0; /* (a file on a disk is always ready) */
    struct Owned *o = on || f->owned ? note(f, &fl) : nullptr;
    if (!o) return on ? -ENOMEM : 0;
    o->on = on, o->fd = fd;
    o->had = poll_bits(f, o->stamp) & (POLLIN | POLLOUT | POLLERR | POLLHUP | POLLPRI); /* (what there is now is no news) */
    spin_unlock(&lock, fl);
    f->flags = (f->flags & ~(uint32_t)O_ASYNC) | (on ? O_ASYNC : 0);
    if (on && !atomic_exchange(&started, true)) thread_spawn(watcher, nullptr, "sigio", 0);
    poll_notify();
    return 0;
}
long sigio_mine(File *f, int fd)
{
    uint64_t fl;
    struct Owned *o = note(f, &fl);
    if (!o) return -ENOMEM;
    if (!o->who) o->who = this_thread()->proc->pid;
    o->fd = fd;
    spin_unlock(&lock, fl);
    return 0;
}
void sigio_tell(File *f, int code)
{
    uint64_t fl = spin_lock(&lock);
    const struct Owned *at = of(f), o = at ? *at : (struct Owned){0};
    spin_unlock(&lock, fl);
    const SigInfo with = {.code = code, .val = (uint64_t)o.fd};
    if (o.who) proc_kill_with(nullptr, o.who, o.tid, o.sig ? o.sig : SIGIO, o.sig ? &with : &(SigInfo){.code = 0x80});
}
void sigio_gone(File *f)
{
    uint64_t fl = spin_lock(&lock);
    for (struct Owned **pp = &list, *o; (o = *pp); pp = &o->next)
        if (o->f == f) {
            *pp = o->next, kfree(o);
            break;
        }
    spin_unlock(&lock, fl);
}
long sigio_fcntl(File *f, int fd, uint64_t cmd, uint64_t arg)
{
    enum { SETOWN = 8, GETOWN, SETSIG, GETSIG, SETOWN_EX = 15, GETOWN_EX };
    enum { TID, PID, PGRP };
    int v[2] = {PID, (int)arg};
    struct Owned o = {0}, *at;
    uint64_t fl;
    if (cmd == SETOWN_EX && copy_in(v, arg, 8)) return -EFAULT;
    if (cmd == SETOWN && v[1] < 0) v[0] = PGRP, v[1] = v[1] == -0x80000000l ? 0x7fffffff : -v[1];
    if (cmd == SETSIG && arg > 64) return -EINVAL;
    if (cmd == SETOWN || cmd == SETOWN_EX) {
        if (v[0] < TID || v[0] > PGRP || v[1] < 0) return -EINVAL;
        o.tid = v[0] == TID && v[1] ? pid_real(v[1]) : 0;
        o.who = !v[1] ? 0 : v[0] == PGRP ? -group_real(v[1]) : v[0] == TID ? proc_with_tid(o.tid) : pid_real(v[1]);
        if (v[1] && (v[0] == PGRP ? proc_pgid(this_thread()->proc, 0, -1) != -o.who && !proc_group_there(-o.who) : !proc_there(o.who))) return -ESRCH;
    }
    if (cmd != SETOWN && cmd != SETOWN_EX && cmd != SETSIG) {
        fl = spin_lock(&lock);
        if ((at = of(f))) o = *at;
        spin_unlock(&lock, fl);
        if (cmd == GETSIG) return o.sig;
        v[0] = o.tid ? TID : o.who < 0 ? PGRP : PID, v[1] = o.tid ? pid_said(o.tid) : o.who < 0 ? group_said(-o.who) : o.who ? pid_said(o.who) : 0;
        return cmd == GETOWN ? (v[0] == PGRP ? -v[1] : v[1]) : copy_out(arg, v, 8);
    }
    if (!(at = note(f, &fl))) return -ENOMEM;
    if (cmd == SETSIG) at->sig = (int)arg;
    else at->who = o.who, at->tid = o.tid;
    at->fd = fd;
    spin_unlock(&lock, fl);
    return 0;
}
