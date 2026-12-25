/* Mounting in steps, by open files (fsopen, fsconfig, fsmount, fspick, open_tree, move_mount) and changing what a mount allows (mount_setattr), as newer tools do it. What
   has been made or taken and not been put anywhere yet is in a view of its own (mount.c), which goes with the file. */
#include "fs.h"

enum { RDONLY = 1, NOSUID = 2, NODEV = 4, NOEXEC = 8, REMOUNT = 32, NOSYMFOLLOW = 256, NOATIME = 1024, NODIRATIME = 2048, BIND = 4096, MOVE = 8192, REC = 16384, RELATIME = 1 << 21, EMPTY = 0x1000, NOFOLLOW = 0x100, RECURSIVE = 0x8000, CLOEXEC = 0x80000 };
typedef struct {
    Mutex lock;
    char type[24], source[256], *opts; /* opts: PATH_MAX bytes, "name=value,name" */
    bool made, ro;
    Place at; /* fspick: what is to be changed */
} Made;
static void ctx_close(File *f)
{
    Made *m = f->priv;
    if (m->at.n) place_put(m->at);
    kfree(m->opts), kfree(m);
}
static long ctx_read(File *, uint64_t, uint64_t, uint64_t) { return -ENODATA; } /* (what it has to say about an error: the number is all) */
static const FileOps ctx_ops = {.name = "[fscontext]", .read = ctx_read, .close = ctx_close};

static bool allowed(const Proc *p) { return can_in(((const Ns *)p->ns)->user, CAP_SYS_ADMIN); }
static long ctx_fd(Proc *p, const char *type, Place at, bool cloexec)
{
    Made *m = kzalloc(sizeof *m);
    if (m) strlcpy(m->type, type, sizeof m->type), m->opts = kzalloc(PATH_MAX), m->at = at;
    if (!m || !m->opts) return kfree(m), -ENOMEM;
    return fd_make(p, &ctx_ops, m, cloexec ? CLOEXEC : 0);
}
static long open_type(Proc *p, uint64_t utype, uint64_t flags)
{
    char type[24];
    long r;
    if (!allowed(p)) return -EPERM;
    if (flags & ~1ull) return -EINVAL;
    if ((r = copy_str(type, utype, sizeof type)) < 0) return r == -EFAULT ? r : -ENODEV;
    if (!mount_knows(type)) return -ENODEV;
    return ctx_fd(p, type, (Place){0}, flags & 1);
}
static long pick(Proc *p, uint64_t dirfd, uint64_t upath, uint64_t flags)
{
    long err = 0;
    if (!allowed(p)) return -EPERM;
    if (flags & ~15ull) return -EINVAL; /* CLOEXEC, SYMLINK_NOFOLLOW, NO_AUTOMOUNT, EMPTY_PATH */
    Place at = fs_place(p, dirfd, upath, (flags & 2 ? NOFOLLOW : 0) | (flags & 8 ? EMPTY : 0), &err);
    if (!at.n) return err;
    at = fs_down(at);
    if (!at.m || at.n != at.m->root) return place_put(at), -EINVAL;
    const long r = ctx_fd(p, at.m->sb->type, at, flags & 1);
    if (r < 0) place_put(at);
    return r;
}
static long config(Proc *p, uint64_t fd, uint32_t cmd, uint64_t ukey, uint64_t uval, int aux)
{
    enum { FLAG, STRING, BINARY, PATH, PATH_EMPTY, FD, CREATE, RECONFIGURE, CREATE_EXCL };
    if ((int)fd < 0) return -EINVAL;
    if (cmd == FLAG ? !ukey || uval || aux : cmd == STRING ? !ukey || !uval || aux : cmd == BINARY ? !ukey || !uval || aux <= 0 || aux > 1024 * 1024 : cmd == PATH || cmd == PATH_EMPTY ? !ukey || !uval || (aux != -100 && aux < 0) :
        cmd == FD ? !ukey || uval || aux < 0 : cmd <= CREATE_EXCL ? ukey || uval || aux : false) return -EINVAL;
    if (cmd > CREATE_EXCL) return -EOPNOTSUPP;
    File *f = fd_get(p, fd);
    if (!f) return -EBADF;
    if (f->ops != &ctx_ops) return file_put(f), -EINVAL;
    Made *m = f->priv;
    char key[256] = "", *val = kzalloc(PATH_MAX);
    long r = !val ? -ENOMEM : 0;
    if (!r && ukey && (r = copy_str(key, ukey, sizeof key)) > 0) r = 0;
    if (!r && cmd != BINARY && uval && (r = copy_str(val, uval, cmd == STRING ? 256 : PATH_MAX)) > 0) r = 0;
    if (r == -ENAMETOOLONG) r = -EINVAL;
    mutex_lock(&m->lock);
    const bool ro = !strcmp(key, "ro");
    if (r) {}
    else if (cmd <= FD && m->made) r = -EBUSY;
    else if (ukey && !*key) r = -EINVAL;
    else if (cmd <= FD && mount_hint(key)) {} /* (whether it is written at once: as it is anyway) */
    else if (cmd == FLAG && (ro || !strcmp(key, "rw"))) m->ro = ro;
    else if ((cmd == STRING || cmd == PATH) && !strcmp(key, "source")) m->source[0] ? (r = -EINVAL) : (long)strlcpy(m->source, val, sizeof m->source);
    else if (cmd == FLAG || cmd == STRING) {
        const size_t n = strlen(m->opts), l = strlen(key) + strlen(val) + 3;
        if (!mount_option(m->type, key)) r = -EINVAL;
        else if (n + l > PATH_MAX) r = -ENOMEM;
        else ksnprintf(m->opts + n, PATH_MAX - n, "%s%s%s%s", n ? "," : "", key, cmd == STRING ? "=" : "", val);
    } else if (cmd < CREATE) r = -EINVAL; /* (nothing here is told in such a way) */
    else if (cmd == RECONFIGURE) r = !m->at.n ? -EBUSY : fs_mount_at(p, "", (Place){0}, m->at, m->type, REMOUNT | (m->ro ? RDONLY : 0) | m->at.m->flags, m->opts);
    else if (m->made || m->at.n) r = -EBUSY;
    else if (cmd == CREATE_EXCL && mount_volume(m->type)) r = -EOPNOTSUPP;
    else if (mount_volume(m->type) && !m->source[0]) r = -EINVAL;
    else m->made = true; /* (it is mounted, and if it cannot be that is said, by fsmount) */
    mutex_unlock(&m->lock);
    kfree(val), file_put(f);
    return r;
}
static long flags_of(uint64_t attrs, uint32_t *out) /* MOUNT_ATTR_ to MS_ */
{
    if (attrs & ~0x2000bfull || (attrs & 0x70) == 0x70 || (attrs & 0x70) == 0x40) return -EINVAL;
    *out = (uint32_t)(attrs & 15) | ((attrs & 0x70) == 0x10 ? NOATIME : 0) | (attrs & 0x80 ? NODIRATIME : 0) | ((attrs & 0x70) == 0x20 ? 1 << 24 : 0) | (attrs & 0x200000 ? NOSYMFOLLOW : 0);
    return 0;
}
static long loose_fd(Proc *p, View *v, bool cloexec) /* a file for what is in v, which goes with it */
{
    Place at = view_top(v);
    if (!at.n) return ns_put((Ns *)v), -EINVAL;
    const long r = fs_open_loose(p, at, cloexec, v);
    if (r < 0) ns_put((Ns *)v);
    return r;
}
static long make(Proc *p, uint64_t fd, uint64_t flags, uint64_t attrs)
{
    uint32_t how;
    if (!allowed(p)) return -EPERM;
    if (flags & ~1ull) return -EINVAL;
    if (flags_of(attrs, &how)) return -EINVAL;
    File *f = fd_get(p, fd);
    if (!f) return -EBADF;
    if (f->ops != &ctx_ops) return file_put(f), -EINVAL;
    Made *m = f->priv;
    mutex_lock(&m->lock);
    long r = m->at.n ? -EBUSY : !m->made ? -EINVAL : 0;
    Place to;
    View *v = r ? nullptr : view_loose(((const Ns *)p->ns)->user, &to);
    if (!r && !v) r = -ENOMEM;
    if (!r) {
        r = fs_mount_at(p, m->source, (Place){0}, to, m->type, how | (m->ro ? RDONLY : 0), m->opts);
        place_put(to);
        if (r) ns_put((Ns *)v);
        else m->made = false, m->source[0] = 0, r = loose_fd(p, v, flags & 1);
    }
    mutex_unlock(&m->lock);
    file_put(f);
    return r;
}
static long take(Proc *p, uint64_t dirfd, uint64_t upath, uint64_t flags) /* open_tree */
{
    long err = 0;
    if (flags & ~(uint64_t)(1 | CLOEXEC | EMPTY | 0x800 | RECURSIVE | NOFOLLOW)) return -EINVAL;
    if ((flags & (RECURSIVE | 1)) == RECURSIVE) return -EINVAL;
    if ((flags & 1) && !allowed(p)) return -EPERM;
    Place from = fs_place(p, dirfd, upath, flags & (EMPTY | NOFOLLOW), &err);
    if (!from.n) return err;
    if (!(flags & 1)) return fs_open_loose(p, from, flags & CLOEXEC, nullptr); /* only the place */
    from = fs_down(from);
    Place to;
    View *v = view_loose(((const Ns *)p->ns)->user, &to);
    long r = v ? 0 : -ENOMEM;
    if (v) {
        r = mount_take(from, to, flags & RECURSIVE);
        place_put(to);
        if (r) ns_put((Ns *)v);
        else r = loose_fd(p, v, flags & CLOEXEC);
    }
    place_put(from);
    return r;
}
static long put(Proc *p, uint64_t from_fd, uint64_t ufrom, uint64_t to_fd, uint64_t uto, uint64_t flags) /* move_mount */
{
    long err = 0;
    if (!allowed(p)) return -EPERM;
    if (flags & ~0x377ull) return -EINVAL;
    if (flags & 0x300) return -EINVAL; /* SET_GROUP, BENEATH */
    Place from = fs_place(p, from_fd, ufrom, (flags & 1 ? 0 : NOFOLLOW) | (flags & 4 ? EMPTY : 0), &err);
    if (!from.n) return err;
    Place to = fs_place(p, to_fd, uto, (flags & 0x10 ? 0 : NOFOLLOW) | (flags & 0x40 ? EMPTY : 0), &err);
    long r = to.n ? mount_do(p, "", from, to, "", MOVE, "") : err;
    place_put(from);
    if (to.n) place_put(to);
    return r;
}
static long attrs(Proc *p, uint64_t dirfd, uint64_t upath, uint64_t flags, uint64_t uattr, uint64_t size)
{
    enum { IDMAP = 0x100000, SHARED = 1 << 20, PRIVATE = 1 << 18, SLAVE = 1 << 19, UNBINDABLE = 1 << 17 };
    uint64_t v[4]; /* set, cleared, propagation, a user namespace */
    uint32_t set, clear;
    long err = 0;
    if (flags & ~(uint64_t)(EMPTY | RECURSIVE | NOFOLLOW | 0x800)) return -EINVAL;
    if (size > PAGE) return -E2BIG;
    if (size < sizeof v) return -EINVAL;
    if (!allowed(p)) return -EPERM;
    if (copy_in(v, uattr, sizeof v)) return -EFAULT;
    for (uint64_t i = sizeof v; i < size; i++) {
        char c;
        if (copy_in(&c, uattr + i, 1)) return -EFAULT;
        if (c) return -E2BIG;
    }
    if (!v[0] && !v[1] && !v[2]) return 0;
    if (v[2] & ~(uint64_t)(SHARED | PRIVATE | SLAVE | UNBINDABLE) || (v[2] & (v[2] - 1))) return -EINVAL;
    if ((v[0] | v[1]) & IDMAP) return -EINVAL; /* (no file system here can show other owners) */
    if ((v[1] & 0x70) && (v[1] & 0x70) != 0x70) return -EINVAL; /* the times are one setting */
    if ((v[0] & 0x70) && !(v[1] & 0x70)) return -EINVAL;
    if (flags_of(v[0], &set) || flags_of(v[1] & ~0x70ull, &clear)) return -EINVAL;
    if (v[1] & 0x70) clear |= NOATIME | RELATIME | 1 << 24;
    Place at = fs_place(p, dirfd, upath, flags & (EMPTY | NOFOLLOW), &err);
    if (!at.n) return err;
    const long r = mount_attrs(at, set, clear, (uint32_t)v[2], flags & RECURSIVE);
    place_put(at);
    return r;
}
long mountfd_syscall(Proc *p, uint64_t nr, const uint64_t a[6])
{
    switch (nr) {
    case 428: return take(p, a[0], a[1], (uint32_t)a[2]);
    case 429: return put(p, a[0], a[1], a[2], a[3], (uint32_t)a[4]);
    case 430: return open_type(p, a[0], (uint32_t)a[1]);
    case 431: return config(p, a[0], (uint32_t)a[1], a[2], a[3], (int)a[4]);
    case 432: return make(p, a[0], (uint32_t)a[1], (uint32_t)a[2]);
    case 433: return pick(p, a[0], a[1], (uint32_t)a[2]);
    }
    return attrs(p, a[0], a[1], (uint32_t)a[2], a[3], a[4]); /* 442 */
}
