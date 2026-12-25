/* Files. There is one tree. It starts as the contents of the initrd, in memory, and what is written there is gone at the
   next boot; the volumes found on the disks (mfs.c) are directories of it, and what is written in those stays. A file that
   came with the initrd is read where the loader left it; one that is written holds its contents a page at a time; one on a
   volume goes through cache.c. The names are in memory for all of them. Around the tree: the devices a program
   expects under /dev, pipes, each process's table of open files, and the system calls about all of them. Who may
   do what with a file is asked of cred.c. */
#include "fs.h"
#include "input.h"

enum {
    O_ACCMODE = 3, O_RDONLY = 0, O_WRONLY = 1, O_CREAT = 0x40, O_EXCL = 0x80, O_TRUNC = 0x200, O_APPEND = 0x400, O_NONBLOCK = 0x800, O_ASYNC = 0x2000, O_DSYNC = 0x1000 /* O_SYNC has it too */, O_DIRECT = 0x4000,
    O_NOCTTY = 0x100, O_DIRECTORY = 0x10000, O_NOFOLLOW = 0x20000, O_CLOEXEC = 0x80000,
    AT_FDCWD = -100, AT_SYMLINK_NOFOLLOW = 0x100, AT_REMOVEDIR = 0x200, AT_EMPTY_PATH = 0x1000, O_PATH = 0x200000, O_TMPFILE = 0x400000,
    FEW = 64,
};
struct Files {
    atomic_int refs;
    Spin lock;
    uint32_t n; /* how many there is room for; only ever more */
    File **fd;
    uint64_t *cloexec; /* a bit for each */
    File *fd0[FEW]; /* where they are to begin with */
    uint64_t cloexec0[FEW / 64];
};
Mutex tree;
static Node *dev_root, *pts_root; /* /dev, and /dev/pts */
static atomic_ulong next_ino = 1;
static void *zero; /* a page of them */

/* ---- nodes ---- */

Node *node_new(uint32_t mode, Vol *v)
{
    Node *n = kzalloc(sizeof *n);
    if (!n) return nullptr;
    Thread *t = this_thread();
    n->mode = mode, n->refs = 1, n->mtime = n->atime = n->ctime = wall_ns(), n->seq = 2;
    if (t && t->proc) n->uid = t->proc->cred.fsuid, n->gid = t->proc->cred.fsgid;
    if (v && !vol_node(v, n)) return kfree(n), nullptr;
    if (!v) n->ino = atomic_fetch_add(&next_ino, 1);
    return n;
}
Node *node_ref(Node *n)
{
    atomic_fetch_add(&n->refs, 1);
    return n;
}
void room_back(Room *r, uint64_t n)
{
    if (r && n && atomic_fetch_sub(&r->used, (long)n) == (long)n) kfree(r); /* (the file system has gone, and this was the last that somebody had of it) */
}
void node_put(Node *n)
{
    if (atomic_fetch_sub(&n->refs, 1) != 1) return;
    image_stale(n);
    if (n->vol) vol_node_gone(n);
    if (n->fuse) fuse_node_gone(n);
    if (n->heard) inotify_gone(n);
    if (n->mq) mq_free(n->mq);
    attrs_free(n);
    if (n->made == NS_FILE || n->made == PROC_TOP) ns_put(n->ns);
    else if (n->cg) cgroup_put(n->cg);
    for (uint64_t i = 0; i < n->npages; i++)
        if (n->pages[i]) page_put(n->pages[i]);
    if (!n->vol) room_back(n->room, n->nmapped);
    kfree(n->pages), kfree(n->link), kfree(n->hash), kfree(n);
}

/* A directory's names are a list, in the order they came, and once there are more than a few of them a hash as well. */
static uint32_t name_hash(const char *s, size_t len)
{
    uint32_t h = 2166136261;
    while (len--) h = (h ^ (uint8_t)*s++) * 16777619;
    return h ^ h >> 15;
}
static uint32_t hash_in(const Node *dir, const char *s, size_t len) { return dir->vol && dir->vol->fat ? fat_hash(s, len) : name_hash(s, len); }
static void hash_put(Node *dir, Ent *e)
{
    Ent **s = &dir->hash[hash_in(dir, e->name, e->len) & (dir->nhash - 1)];
    e->hnext = *s, *s = e;
}
Ent *ent_find(Node *dir, const char *name, size_t len)
{
    Ent *e = dir->hash ? dir->hash[hash_in(dir, name, len) & (dir->nhash - 1)] : dir->ents;
    if (dir->vol && dir->vol->fat) {
        while (e && !fat_same(e->name, e->len, name, len)) e = dir->hash ? e->hnext : e->next;
        return e;
    }
    while (e && (e->len != len || memcmp(e->name, name, len))) e = dir->hash ? e->hnext : e->next;
    return e;
}
static Node *find(Node *dir, const char *name)
{
    Ent *e = ent_find(dir, name, strlen(name));
    return e ? e->node : nullptr;
}
static bool dots(const char *s) { return s[0] == '.' && (!s[1] || (s[1] == '.' && !s[2])); }
/* A name, and then n under it in dir (tree held; the name is not there yet). Two steps, so that what must not fail
   half way (rename) can get the memory first. */
Ent *ent_new(const char *name, size_t len)
{
    Ent *e = kmalloc(sizeof *e + len);
    if (e) *e = (Ent){.len = (uint8_t)len}, memcpy(e->name, name, len);
    return e;
}
void ent_attach(Node *dir, Ent *e, Node *n)
{
    e->node = node_ref(n), e->seq = dir->seq++;
    e->next = nullptr, e->prev = dir->last;
    *(dir->last ? &dir->last->next : &dir->ents) = e, dir->last = e;
    if (++dir->nents > MAX(dir->nhash, 16)) { /* a hash, or a larger one: if there is no memory for it, the old one does too */
        uint32_t c = MAX(4 * dir->nhash, 64);
        Ent **h = kzalloc(c * sizeof *h);
        if (h) {
            kfree(dir->hash), dir->hash = h, dir->nhash = c;
            for (Ent *x = dir->ents; x != e; x = x->next) hash_put(dir, x);
        }
    }
    if (dir->hash) hash_put(dir, e);
    n->nlink++;
    n->parent = dir;
    if (!n->dev) n->dev = dir->dev;
    if (dir->heard) n->overheard = true;
    if (dir->vol && dir->vol->loading) return; /* (its time is known) */
    dir->mtime = wall_ns();
    if (dir->vol) log_name(dir, e, false);
}
static long name_may(const Node *dir, const char *name, uint32_t mode) /* not everything can be on every disk */
{
    if (!dir->vol || !dir->vol->fat) return 0;
    return (mode & S_IFMT) != S_IFREG && (mode & S_IFMT) != S_IFDIR ? -EPERM : fat_name_ok(dir, name, strlen(name));
}
static bool link(Node *dir, const char *name, Node *n)
{
    Ent *e = ent_new(name, strlen(name));
    if (e) ent_attach(dir, e, n);
    return e;
}
void ent_remove(Node *dir, Ent *e)
{
    *(e->prev ? &e->prev->next : &dir->ents) = e->next;
    *(e->next ? &e->next->prev : &dir->last) = e->prev;
    if (dir->hash) {
        Ent **s = &dir->hash[hash_in(dir, e->name, e->len) & (dir->nhash - 1)];
        while (*s != e) s = &(*s)->hnext;
        *s = e->hnext;
    }
    dir->nents--;
    e->node->nlink--;
    if (e->node->parent == dir) { /* unless it has another name here */
        Ent *o = e->node->nlink && TYPE(e->node) != S_IFDIR ? dir->last : nullptr;
        while (o && o->node != e->node) o = o->prev;
        if (!o) e->node->parent = nullptr;
    }
    dir->mtime = wall_ns();
    if (dir->vol && !dir->vol->loading) log_name(dir, e, true);
    node_put(e->node);
    kfree(e);
}
static long can_change(Place at)
{
    Node *dir = at.n;
    return dir->made || dir->marks & MARK_FIXED ? -EPERM : dir->vol && atomic_load(&dir->vol->failed) ? -EIO : mount_ro(at.m);
}

static void told(Node *n) /* the disk is, if it is on one: what stat says has changed */
{
    n->ctime = wall_ns();
    if (n->vol) mutex_lock(&n->vol->lock), log_inode(n), mutex_unlock(&n->vol->lock);
}
static Node *node_in(Node *dir, uint32_t mode /* umask or not is seen to here */, uint64_t rdev) /* a new one, that is to have a name in dir */
{
    Attr *access, *def;
    const uint32_t asked = mode;
    mode = acl_new(dir, mode, this_thread()->proc->umask, &access, &def);
    Node *n = node_new(mode, dir->vol);
    if (!n) return attr_put(access), attr_put(def), nullptr;
    n->dev = dir->dev, n->room = dir->room;
    if (n->vol && n->vol->fat) { /* whose it is, and who may do what, is said by who mounted it */
        const FatOptions *o = &n->vol->says;
        attr_put(access), attr_put(def);
        n->uid = o->uid, n->gid = o->gid, n->mode = (mode & S_IFMT) | (0777 & ~(TYPE(n) == S_IFDIR ? o->dmask : o->fmask));
        return told(n), n;
    }
    if ((access || def) && !acl_give(n, access, def)) return node_put(n), nullptr;
    if ( !(rdev || (dir->mode & 02000))) return n;
    n->rdev = rdev;
    if (dir->mode & 02000) { /* what is made there is the group's */
        n->gid = dir->gid;
        if (TYPE(n) == S_IFDIR) n->mode |= 02000;
        else if ((asked & 02010) == 02010 && !in_group(n->gid) && !can_over(n, CAP_FSETID)) n->mode &= ~02000u;
    }
    told(n);
    return n;
}
long fs_may_remove(Node *dir, Node *n) /* that name, from there */
{
    uint32_t uid = my_uid();
    return node_may(dir, 3) ? -EACCES : (dir->marks | n->marks) & (MARK_FIXED | MARK_LONGER) ? -EPERM : (dir->mode & 01000) && uid != n->uid && uid != dir->uid && !can_over(n, CAP_FOWNER) ? -EPERM : 0;
}
static void ids_off(Node *n) /* it is about to be other contents: they do not run as its owner unless root wrote them */
{
    uint32_t bits = (n->mode & 04000) | ((n->mode & 02010) == 02010 ? 02000 : 0);
    if (bits && TYPE(n) == S_IFREG && !can_over(n, CAP_FSETID)) n->fuse ? (void)fuse_change(n, &(uint32_t){n->mode & ~bits & 07777}, nullptr, nullptr) : (n->mode &= ~bits, told(n));
    if (n->attrs) attr_powers_off(n);
}

/* The place a path names, from the place `at`, with references; or none (n null) and *err. `follow`: if the path ends at a
   symbolic link, what the link names. With `leaf` the walk stops one name short: the result is the directory, and leaf
   gets the last name, which need not exist ("" if the path has none, as "/" has not). Tree held. */
static const Place nowhere;
static struct {
    Place dir;
    Ent *e;
} came; /* (tree) the last name walk() went by */
static Place top(void) /* what "/" is */
{
    return this_thread()->proc->root;
}
/* A file's path, to be freed: the one under this name, or, if that is null, of a directory or of what is mounted there. */
static char *spell(Place dir, Ent *e, long *err)
{
    char *b = kmalloc(PATH_MAX + NAME_MAX + 1), *end = b + PATH_MAX - 1, *s;
    *err = -ENOMEM;
    if (!b) return nullptr;
    if (!(s = place_path(dir, top(), end, err))) return kfree(b), nullptr;
    size_t l = (size_t)(end - s), el = e ? e->len : 0;
    if (!e && l) end[0] = 0;
    else end[0] = '/', end[1 + el] = 0, l += 1 + el;
    if (e) memcpy(end + 1, e->name, el);
    memmove(b, s, l + 1);
    return b;
}
static char *said_of(Place at, long *err) /* what /proc says an open file or a directory is: its path, or that it has none; to be freed */
{
    Ent *e = nullptr;
    Node *n = at.n;
    char *t;
    if (at.m && (TYPE(n) == S_IFDIR ? n->nlink != 0 : n == at.m->root)) {
        if ((t = spell(at, nullptr, err)) || *err != -ENOENT) return t;
    } else if (at.m && TYPE(n) != S_IFDIR && n->parent) {
        for (e = n->parent->last; e && e->node != n;) e = e->prev;
        if (e && ((t = spell((Place){at.m, n->parent}, e, err)) || *err != -ENOENT)) return t;
    }
    *err = -ENOMEM;
    if (!(t = kmalloc(NAME_MAX + 32))) return nullptr;
    if (TYPE(n) == S_IFIFO && n->unnamed) ksnprintf(t, NAME_MAX + 32, "pipe:[%lu]", n->ino);
    else if (n->made == NS_FILE) ksnprintf(t, NAME_MAX + 32, "%s:[%lu]", ns_kind(n->ns->kind), n->ino);
    else if (n->unnamed && n->link) ksnprintf(t, NAME_MAX + 32, "/memfd:%s (deleted)", n->link);
    else ksnprintf(t, NAME_MAX + 32, "(deleted)");
    return t;
}
/* A process's file number `fd`: its node with a reference if there is one, and what there is to say of it. Nothing else of the file is kept, since
   the last to let go of one closes it, which is not for whoever has the tree. */
typedef struct {
    uint64_t fd, ino;
    Place at;
    const char *name;
    bool open, sock;
} Look;
static void look(Proc *p, void *arg) /* (proc_with) */
{
    Look *l = arg;
    Files *fs = p->files;
    spin_acquire(&fs->lock);
    File *f = l->fd < fs->n ? fs->fd[l->fd] : nullptr;
    if (f) l->open = true, l->ino = (uint64_t)f >> 6, l->sock = sock_is(f), l->name = f->ops->name, l->at = f->node ? place_ref((Place){f->mount, f->node}) : nowhere;
    spin_release(&fs->lock);
}
typedef struct {
    Look l;
    uint64_t pos;
    uint32_t flags;
    int mount, pid;
} Info;
static void look_info(Proc *p, void *arg)
{
    Info *i = arg;
    Files *fs = p->files;
    spin_acquire(&fs->lock);
    File *f = i->l.fd < fs->n ? fs->fd[i->l.fd] : nullptr;
    if (f) i->l.open = true, i->l.ino = f->node ? f->node->ino : (uint64_t)f >> 6, i->pid = pidfd_pid(f), i->pos = i->pid > 0 ? 0 : f->off, i->flags = f->flags, i->mount = f->mount ? f->mount->id : 0;
    spin_release(&fs->lock);
}
bool file_info(const Node *n, uint64_t *pos, uint32_t *flags, int *mount, uint64_t *ino, int *pid)
{
    Info i = {.l = {.fd = n->rdev}};
    proc_with(n->pid, look_info, &i);
    *pos = i.pos, *flags = i.flags, *mount = i.mount, *ino = i.l.ino, *pid = MAX(i.pid, 0);
    return i.l.open;
}
typedef struct {
    int *v;
    size_t cap, n;
} Listed;
static void list_fds(Proc *p, void *arg)
{
    Listed *l = arg;
    Files *fs = p->files;
    spin_acquire(&fs->lock);
    for (uint32_t i = 0; i < fs->n; i++)
        if (fs->fd[i]) {
            if (l->n < l->cap) l->v[l->n] = (int)i;
            l->n++;
        }
    spin_release(&fs->lock);
}
size_t files_list(int pid, int *v, size_t cap)
{
    Listed l = {v, cap, 0};
    proc_with(pid, list_fds, &l);
    return l.n;
}
static void look_at(const Node *n, Look *l) /* where a link of a process's leads */
{
    *l = (Look){.fd = n->rdev};
    if (n->made == PID_FD) proc_with(n->pid, look, l);
    else if (n->made == PID_NS) {
        l->at.n = ns_node(proc_ns(n->pid, (int)(n->rdev >> 8), n->rdev & 0xff));
    } else
        proc_place(n->pid, n->made == PID_ROOT, &l->at);
}
/* What a symbolic link says, and whether that has to be freed; or null and why. */
static const char *points_to(Node *n, size_t *len, char **mine, long *err)
{
    Thread *t = this_thread();
    *mine = nullptr, *err = -ENOENT, *len = n->size;
    if (!n->made) return n->link;
    if (n->made == PROC_SELF || n->made == PROC_THREAD_SELF) {
        if (!t->proc || !n->parent || !n->parent->ns) return nullptr;
        const PidNs *ns = (const PidNs *)n->parent->ns;
        int num = num_in(t->proc->pids, t->proc->nr, ns), tid = num_in(t->proc->pids, t->nr, ns);
        if (!num) return nullptr;
        if ((*mine = kmalloc(40)))
            n->made == PROC_SELF ? ksnprintf(*mine, 40, "%d", num) : ksnprintf(*mine, 40, "%d/task/%d", num, tid);
        else *err = -ENOMEM;
    } else if (!proc_sees(n->pid)) {
        *err = proc_there(n->pid) ? -EACCES : -ENOENT;
    } else if (n->made == PID_EXE) {
        *mine = proc_part(n->pid, PART_EXE);
    } else {
        Look l;
        look_at(n, &l);
        if (l.at.n) {
            *mine = said_of(l.at, err);
            place_put(l.at);
        } else if (l.open && (*mine = kmalloc(64)))
            l.sock ? ksnprintf(*mine, 64, "socket:[%lu]", l.ino) : ksnprintf(*mine, 64, "anon_inode:%s", l.name ? l.name : "[file]");
    }
    *len = *mine ? strlen(*mine) : 0;
    return *mine;
}
static bool straight(Node *n) { return n->made == PID_FD || n->made == PID_CWD || n->made == PID_ROOT || n->made == PID_NS; } /* links to a file itself, whatever its name is now */
static Place leads_to(Node *n, long *err) /* where: with references */
{
    Look l;
    if (!proc_sees(n->pid)) return *err = proc_there(n->pid) ? -EACCES : -ENOENT, nowhere;
    look_at(n, &l);
    if (!l.at.n) *err = l.open ? -ENXIO : -ENOENT;
    return l.at;
}
static Place walk(Place at, const char *path, bool follow, char *leaf, long *err)
{
    enum { NO_XDEV = 1, NO_MAGIC = 2, NO_LINKS = 4, BENEATH = 8, IN_ROOT = 16 }; /* openat2(2)'s */
    uint32_t how = this_thread()->walk_how;
    char *spliced = nullptr; /* a link's target with the rest of the path after it */
    Place start = how & IN_ROOT ? at : top(), here = *path == '/' ? start : at, r = nowhere, held = nowhere;
    int links = 0;
    *err = !*path ? -ENOENT : (how & BENEATH) && *path == '/' ? -EXDEV : 0;
    if (leaf) leaf[0] = 0;
    came.dir = nowhere, came.e = nullptr;
    while (!*err) {
        Node *n = here.n;
        while (*path == '/') path++;
        if (!*path) break;
        size_t l = 0;
        while (path[l] && path[l] != '/') l++;
        const char *rest = path + l;
        while (*rest == '/') rest++;
        if (n->fuse && (*err = fuse_fresh(n, nullptr, 0))) break;
        if ((*err = TYPE(n) != S_IFDIR ? -ENOTDIR : l > NAME_MAX ? -ENAMETOOLONG : node_may(n, 1))) break;
        if (leaf && !*rest) {
            memcpy(leaf, path, l), leaf[l] = 0;
            break;
        }
        Place to = l == 1 && path[0] == '.' ? here : nowhere;
        if (l == 2 && path[0] == '.' && path[1] == '.') {
            if ((how & BENEATH) && same_place(here, at)) *err = -EXDEV;
            for (to = here; !same_place(to, start) && to.m && to.n == to.m->root && to.m->parent;) to = (Place){to.m->parent, to.m->at};
            if (!same_place(to, start) && to.n->parent && !(to.m && to.n == to.m->root)) to.n = to.n->parent;
            if (!same_place(to, start)) to = mount_down(to);
        }
        if (!to.n) {
            if (n->made) proc_fresh(n, path, l);
            if (n->fuse && (*err = fuse_fresh(n, path, l))) break;
            came.dir = here, came.e = ent_find(n, path, l);
            if (came.e) to = mount_down((Place){here.m, came.e->node});
        }
        Node *c = to.n;
        if (*err) break;
        if (!c)
            *err = -ENOENT;
        else if (TYPE(c) == S_IFLNK && (*rest || follow || path[l])) {
            if (to.m && (to.m->flags & MOUNT_NOLINKS)) *err = -ELOOP;
            else if ((how & NO_MAGIC) && c->made == PID_EXE) *err = -ELOOP;
            else if ((how & NO_LINKS) || ++links > 40) *err = -ELOOP;
            else if (straight(c)) {
                to = how & NO_MAGIC ? (*err = -ELOOP, nowhere) : how & (BENEATH | IN_ROOT) ? (*err = -EXDEV, nowhere) : leads_to(c, err);
                if (!to.n) break;
                place_put(held);
                here = held = to, came.dir = nowhere, came.e = nullptr;
                if (path[l] && TYPE(to.n) != S_IFDIR) *err = -ENOTDIR;
                path = rest;
            } else {
                size_t rl = strlen(rest), cl;
                char *mine;
                const char *said = points_to(c, &cl, &mine, err);
                if (!said) break;
                char *s = kmalloc(cl + rl + 2);
                *err = !s ? -ENOMEM : (how & BENEATH) && *said == '/' ? -EXDEV : 0;
                if (s) memcpy(s, said, cl), s[cl] = path[l], memcpy(s + cl + (path[l] != 0), rest, rl + 1); /* the slash only if one followed */
                kfree(mine), kfree(spliced), path = spliced = s;
                if (s && *path == '/') here = start;
            }
        } else if (!*rest && path[l] && TYPE(c) != S_IFDIR)
            *err = -ENOTDIR; /* "file/" */
        else if ((how & NO_XDEV) && to.m != here.m)
            *err = -EXDEV;
        else
            here = to, path = rest;
    }
    if (!*err) r = place_ref(here);
    place_put(held);
    kfree(spliced);
    return r;
}
/* The same, where a program that serves a file system may have to be asked first: the tree is let go of meanwhile, and nothing seen before is to be relied on. */
static Place walk_on(Place at, const char *path, bool follow, char *leaf, long *err)
{
    this_thread()->fuse_since = now_ns();
    for (;;) {
        const Place r = walk(at, path, follow, leaf, err);
        if (*err != -WANTED) return r;
        mutex_unlock(&tree);
        *err = fuse_ask();
        mutex_lock(&tree);
        if (*err) return came.dir = nowhere, came.e = nullptr, nowhere;
    }
}
/* For calls that take a file and an empty path as well as a directory and a path below it. */
static bool is_empty(uint64_t upath)
{
    char c;
    return !copy_in(&c, upath, 1) && !c;
}
static Place place_of(Proc *p, uint64_t fd) /* with references */
{
    File *f = (int)fd == AT_FDCWD ? nullptr : fd_get(p, fd);
    Place at = f ? (f->node ? place_ref((Place){f->mount, f->node}) : nowhere) : (int)fd == AT_FDCWD ? proc_cwd(p) : nowhere;
    if (f) file_put(f);
    return at;
}
/* The same for a path of a process's, relative to its working directory or to an open one; and for one in its memory. */
static Place resolve_here(Proc *p, uint64_t dirfd, const char *path, bool follow, char *leaf, long *err)
{
    Place at = place_of(p, *path == '/' ? (uint64_t)AT_FDCWD : dirfd);
    if (!at.n) return *err = -EBADF, nowhere;
    mutex_lock(&tree);
    Place r = walk_on(at, path, follow, leaf, err);
    mutex_unlock(&tree);
    place_put(at);
    return r;
}
static Place resolve(Proc *p, uint64_t dirfd, uint64_t upath, bool follow, char *leaf, long *err)
{
    char *path = kmalloc(PATH_MAX);
    Place r = nowhere;
    *err = path ? copy_str(path, upath, PATH_MAX) : -ENOMEM;
    if (*err >= 0) *err = 0, r = resolve_here(p, dirfd, path, follow, leaf, err);
    kfree(path);
    return r;
}
char *place_path(Place at, Place r, char *end, long *err)
{
    char *s = end;
    while (!same_place(at, r)) { /* each directory's name is in its parent */
        if (at.m && at.n == at.m->root) {
            if (!at.m->parent) return *err = -ENOENT, nullptr; /* it is not below r, or no longer mounted */
            at = (Place){at.m->parent, at.m->at};
            continue;
        }
        Ent *e = at.n->parent ? at.n->parent->ents : nullptr;
        while (e && e->node != at.n) e = e->next;
        if (!e || s - (end - (PATH_MAX - 1)) < e->len + 1) {
            *err = e ? -ENAMETOOLONG : -ENOENT;
            return nullptr;
        }
        s -= e->len, memcpy(s, e->name, e->len), *--s = '/';
        at.n = at.n->parent;
    }
    return s;
}
Node *fs_exec(Proc *p, const char *path, char **real, bool *bare, Mount **m, long *err)
{
    long why;
    Place at = proc_cwd(p);
    *real = nullptr;
    mutex_lock(&tree);
    Thread *t = this_thread();
    Proc *was = t->proc;
    if (!was) t->proc = p; /* the kernel starts one: as it would itself */
    Place f = walk_on(at, path, !t->no_links, nullptr, err);
    Node *n = f.n;
    if (n && TYPE(n) == S_IFLNK) *err = -ELOOP, node_put(n), n = nullptr;
    if (n && TYPE(n) == S_IFREG) *real = came.e && came.e->node == n ? spell(came.dir, came.e, &why) : said_of(f, &why);
    if (n && (TYPE(n) != S_IFREG || n->made || !(n->mode & 0111) || node_may(n, 1) || (f.m && (f.m->flags & MOUNT_NOEXEC)))) {
        *err = -EACCES;
        node_put(n), n = nullptr;
    } else if (n && atomic_load(&n->writers)) {
        *err = -ETXTBSY;
        node_put(n), n = nullptr;
    }
    t->proc = was;
    mutex_unlock(&tree);
    *bare = f.m && ((f.m->flags & MOUNT_NOSUID) || f.m->ns != p->ns || !user_below(p->cred.user, f.m->sb->user ? f.m->sb->user : &user0));
    place_put(at), *m = n ? f.m : nullptr;
    if (n && n->fuse && (*err = fuse_fill(n, nullptr))) node_put(n), n = nullptr;
    if (!n) mount_put(f.m), kfree(*real), *real = nullptr;
    return n;
}

/* ---- a file's contents ---- */

static long move(uint64_t buf, void *k, uint64_t n, bool write, bool user) /* between a buffer and a file's memory */
{
    if (user) return write ? copy_in(k, buf, n) : copy_out(buf, k, n);
    write ? memcpy(k, (void *)buf, n) : memcpy((void *)buf, k, n);
    return 0;
}
static long grow(Node *n, uint64_t npages) /* room in the page list */
{
    if (npages <= n->npages) return 0;
    uint64_t cap = MAX(npages, MAX(2 * n->npages, 16)), *a = kzalloc(cap * 8);
    if (!a) return -ENOSPC;
    if (n->npages) memcpy(a, n->pages, n->npages * 8);
    kfree(n->pages);
    n->pages = a, n->npages = cap;
    return 0;
}
static uint64_t fresh_page(void)
{
    swap_stir();
    uint64_t pa = pmm_free_bytes() < RESERVE && !(swap_more() && pmm_free_bytes() >= RESERVE) ? 0 : page_alloc_for(0, true);
    if (pa) memset(P2V(pa), 0, PAGE);
    return pa;
}
static bool own_page(Node *n, uint64_t *at)
{
    Room *r = n->room;
    const uint64_t most = r ? atomic_load(&r->most) : 0;
    if (r && (uint64_t)atomic_fetch_add(&r->used, 1) > most && most) return atomic_fetch_sub(&r->used, 1), false;
    if ((*at = fresh_page())) return ++n->nmapped;
    if (r) atomic_fetch_sub(&r->used, 1);
    return false;
}
static void lose_page(Node *n, uint64_t *at)
{
    page_put(*at), *at = 0, n->nmapped--;
    room_back(n->room, 1);
}
static long own(Node *n) /* the initrd's contents become pages of the file's own */
{
    if (!n->ro) return 0;
    uint64_t np = UP(n->size, PAGE) / PAGE, i = 0;
    if (grow(n, np)) return -ENOSPC;
    for (; i < np && (n->pages[i] = fresh_page()); i++) memcpy(P2V(n->pages[i]), n->ro + i * PAGE, MIN(PAGE, n->size - i * PAGE));
    if (i == np) {
        n->ro = nullptr, n->nmapped = np;
        return 0;
    }
    while (i--) page_free(n->pages[i], 0), n->pages[i] = 0;
    return -ENOSPC;
}
static long node_rw(Node *n, uint64_t buf, uint64_t len, uint64_t off, bool write, bool user)
{
    uint64_t done = 0;
    long err = 0;
    if (TYPE(n) != S_IFREG) return -EINVAL;
    if (n->vol && !write) return file_read(n, buf, len, off, user);
    if (write && n->marks & MARK_FIXED) return -EPERM;
    if (write && n->swapped) return -ETXTBSY;
    if (n->vol) {
        err = file_write(n, buf, len, off, user);
        image_stale(n);
        return err;
    }
    rw_lock(&n->lock, write);
    if (write) {
        err = off > FILE_MAX || len > FILE_MAX - off ? -EFBIG : !len ? 0 : own(n);
        if (!err) err = grow(n, UP(off + len, PAGE) / PAGE);
        while (!err && done < len) {
            uint64_t at = off + done, i = at / PAGE, o = at % PAGE, c = MIN(len - done, PAGE - o);
            if (!n->pages[i] && !own_page(n, &n->pages[i])) err = -ENOSPC;
            if (!err && !(err = move(buf + done, (char *)P2V(n->pages[i]) + o, c, true, user))) done += c;
        }
        if (done) n->size = MAX(n->size, off + done), n->mtime = wall_ns();
    } else {
        len = off < n->size ? MIN(len, n->size - off) : 0;
        while (!err && done < len) {
            uint64_t at = off + done, i = at / PAGE, o = at % PAGE, c = n->ro ? len - done : MIN(len - done, PAGE - o);
            void *src = n->ro ? (void *)(n->ro + at) : i < n->npages && n->pages[i] ? (char *)P2V(n->pages[i]) + o : zero;
            if (!(err = move(buf + done, src, c, false, user))) done += c;
        }
    }
    rw_unlock(&n->lock);
    if (write) image_stale(n);
    return done ? (long)done : err;
}
long node_read(Node *n, void *buf, uint64_t len, uint64_t off) { return node_rw(n, (uint64_t)buf, len, off, false, false); }
long node_put_in(Node *n, const void *buf, uint64_t len, uint64_t off) { return node_rw(n, (uint64_t)buf, len, off, true, false); }
static long node_truncate(Node *n, uint64_t size)
{
    if (TYPE(n) == S_IFREG && n->made && (n->mode & 0222)) return 0; /* what is written there takes the place of what was, in any case */
    if (TYPE(n) != S_IFREG || n->made) return TYPE(n) == S_IFDIR ? -EISDIR : -EINVAL;
    if (n->marks & (MARK_FIXED | MARK_LONGER)) return -EPERM;
    if (n->swapped) return -ETXTBSY;
    if (n->fuse) return size > FILE_MAX ? -EFBIG : fuse_truncate(n, size);
    if (size > (n->vol && n->vol->fat ? n->vol->most : FILE_MAX)) return -EFBIG;
    if (n->vol && n->vol->fat && size > n->size) { /* it has no holes: that much is written */
        long r = file_fill(n, n->size, size, false);
        return image_stale(n), r;
    }
    rw_lock(&n->lock, true);
    if (n->vol) {
        long r = file_truncate(n, size);
        rw_unlock(&n->lock);
        image_stale(n);
        return r;
    }
    long err = 0;
    if (n->ro && !size)
        n->ro = nullptr;
    else
        err = own(n);
    if (!err) {
        for (uint64_t i = UP(size, PAGE) / PAGE; i < n->npages; i++)
            if (n->pages[i]) lose_page(n, &n->pages[i]);
        if (size % PAGE && size / PAGE < n->npages && n->pages[size / PAGE]) /* what is cut off must not come back if the file grows again */
            memset((char *)P2V(n->pages[size / PAGE]) + size % PAGE, 0, PAGE - size % PAGE);
        n->size = size, n->mtime = wall_ns();
    }
    rw_unlock(&n->lock);
    image_stale(n);
    return err;
}
static long node_sync(Node *n) /* fsync: a file's contents, a directory's names */
{
    if (TYPE(n) == S_IFBLK) return blk_sync(n);
    if (!n->vol) return 0;
    long r = 0;
    if (TYPE(n) == S_IFREG) {
        rw_lock(&n->lock, true);
        r = file_flush(n, false);
        rw_unlock(&n->lock);
    }
    return r ? r : vol_commit(n->vol);
}
static long fitrim(Vol *v, uint64_t arg) /* ioctl(FITRIM), what fstrim calls */
{
    uint64_t a[3]; /* start, length, the shortest run */
    if (!can(CAP_SYS_ADMIN)) return -EPERM;
    if (copy_in(a, arg, sizeof a)) return -EFAULT;
    long r = vol_trim(v, a[0], &a[1], a[2]);
    return r ? r : copy_out(arg, a, sizeof a);
}
void fs_sync(void)
{
    if (vols) disks_sync();
}

/* ---- what can be open ---- */

/* RLIMIT_FSIZE: a file gets no longer than that by what this process does. *n is cut to what may be written from off on */
static long within(uint64_t off, uint64_t *n)
{
    Thread *t = this_thread();
    const uint64_t most = t->proc->lim[1][0];
    if (off + *n <= most || !*n) return 0;
    if (off < most) return *n = most - off, 0;
    sig_send(t->proc, t->tid, 25 /* SIGXFSZ */, nullptr);
    return -EFBIG;
}
static long sealed(const Node *n, uint64_t end /* of what is to be written */) { return n->seals & 24 || ((n->seals & 4) && end > n->size) ? -EPERM : 0; }
static long reg_read(File *f, uint64_t buf, uint64_t n, uint64_t off)
{
    if (f->node->fuse) return fuse_read(f, buf, n, off, true);
    return (f->flags & O_DIRECT) && f->node->vol ? file_direct(f->node, buf, n, off) : node_rw(f->node, buf, n, off, false, true);
}
static long reg_write(File *f, uint64_t buf, uint64_t n, uint64_t off)
{
    bool direct = (f->flags & O_DIRECT) && f->node->vol;
    long no = within(off, &n);
    if (!no && f->node->seals) no = sealed(f->node, off + n);
    if (no) return no;
    if (f->node->swapped) return -ETXTBSY;
    if ((f->node->mode & 06000) || f->node->attrs) ids_off(f->node);
    if (f->node->fuse) {
        const long w = fuse_write(f, buf, n, off, true), bad = w > 0 && (f->flags & O_DSYNC) ? fuse_sync(f, true) : 0;
        return bad ? bad : w;
    }
    long r = direct ? file_direct_write(f->node, buf, n, off) : node_rw(f->node, buf, n, off, true, true);
    if (direct) image_stale(f->node);
    long e = r > 0 && (f->flags & O_DSYNC) ? node_sync(f->node) : 0;
    return e ? e : r;
}
static long made_read(File *f, uint64_t buf, uint64_t n, uint64_t off)
{
    size_t len;
    char *t = proc_text(f->node, f->mount && f->mount->sb->root->made == PROC_TOP ? (const PidNs *)f->mount->sb->root->ns : nullptr, &len);
    if (!t) return len ? -ENOMEM : -ESRCH;
    n = off < len ? MIN(n, len - off) : 0;
    long r = copy_out(buf, t + off, n) ? -EFAULT : (long)n;
    kfree(t);
    return r;
}
static long made_write(File *f, uint64_t buf, uint64_t n, uint64_t)
{
    n = MIN(n, PAGE - 1);
    char *t = kzalloc(n + 1);
    if (!t) return -ENOMEM;
    long r = copy_in(t, buf, n) ? -EFAULT : proc_write(f->node, t, (uint64_t)f->priv);
    kfree(t);
    return r ? r : (long)n;
}
/* Where in the machine's memory a program's pages are, a number for each: what a driver in a program has to tell its device. They stay there until
   they are unmapped, once a process has asked that of itself: nothing here moves memory about, but for swap, and that leaves it alone from then on. */
static long pagemap_read(File *f, uint64_t buf, uint64_t n, uint64_t off)
{
    if ((off | n) & 7) return -EINVAL;
    Space *s = proc_part(f->node->pid, PART_SPACE);
    if (!s) return 0;
    uint64_t done = 0, va = off / 8 * PAGE, v[64];
    if (this_thread()->proc->space == s) s->pinned = true;
    bool bad = false;
    while (!bad && done < n && va < USER_END && off / 8 < USER_END / PAGE) {
        uint64_t k = 0;
        for (; k < countof(v) && done + 8 * k < n && va < USER_END; k++, va += PAGE) {
            uint64_t pa = uvm_resolve(s->root, va);
            v[k] = pa ? pa / PAGE | 1ull << 63 : 0;
        }
        if (!(bad = copy_out(buf + done, v, 8 * k))) done += 8 * k;
    }
    space_put(s);
    return bad && !done ? -EFAULT : (long)done;
}
/* Another's memory as a file: where it is there is where it is here. */
static long mem_rw(File *f, uint64_t buf, uint64_t n, uint64_t off, bool write)
{
    Space *s = proc_part(f->node->pid, PART_SPACE);
    if (!s) return 0;
    char *b = proc_sees(f->node->pid) ? kmalloc(PAGE) : nullptr;
    long done = 0, e = b ? 0 : -EACCES;
    for (uint64_t c; n && !e; n -= c, buf += c, off += c, done += (long)c) {
        c = MIN(n, PAGE - off % PAGE);
        if (off >= USER_END) e = -EIO;
        else if (write) e = copy_in(b, buf, c) ? -EFAULT : space_write(s, off, b, c) ? -EIO : 0;
        else e = space_read(s, off, b, c) ? -EIO : copy_out(buf, b, c) ? -EFAULT : 0;
        if (e) break;
    }
    kfree(b), space_put(s);
    return done ? done : e;
}
static long mem_read(File *f, uint64_t buf, uint64_t n, uint64_t off) { return mem_rw(f, buf, n, off, false); }
static long mem_write(File *f, uint64_t buf, uint64_t n, uint64_t off) { return mem_rw(f, buf, n, off, true); }
static void events_of(Proc *p, void *arg) { *(uint32_t *)arg = view_events(p->ns); }
static uint32_t mounts_poll(File *f, uint32_t *stamp) /* POLLERR and POLLPRI: something has been mounted or unmounted since it was last read from its start */
{
    uint32_t now = 0;
    proc_with(f->node->pid, events_of, &now);
    stamp[0] = now, stamp[1] = 0;
    return POLLIN | ((uint32_t)(uint64_t)f->priv != now ? POLLERR | POLLPRI : 0);
}
static long mounts_read(File *f, uint64_t buf, uint64_t n, uint64_t off)
{
    uint32_t now = 0;
    if (!off && proc_with(f->node->pid, events_of, &now)) f->priv = (void *)(uint64_t)now;
    return made_read(f, buf, n, off);
}
static uint32_t vt_poll(File *f, uint32_t *stamp) /* /sys/class/tty/tty0/active: the same, when another terminal is seen */
{
    vt_active(stamp), stamp[1] = 0;
    return POLLIN | ((uint32_t)(uint64_t)f->priv != stamp[0] ? POLLERR | POLLPRI : 0);
}
static long vt_read(File *f, uint64_t buf, uint64_t n, uint64_t off)
{
    uint32_t now;
    if (!off) vt_active(&now), f->priv = (void *)(uint64_t)now;
    return made_read(f, buf, n, off);
}
static long dir_read(File *, uint64_t, uint64_t, uint64_t) { return -EISDIR; }
static long null_read(File *, uint64_t, uint64_t, uint64_t) { return 0; }
static long null_write(File *, uint64_t, uint64_t n, uint64_t) { return (long)n; }
static long full_write(File *, uint64_t, uint64_t, uint64_t) { return -ENOSPC; }
static long zero_read(File *, uint64_t buf, uint64_t n, uint64_t)
{
    for (uint64_t done = 0; done < n; done += PAGE)
        if (copy_out(buf + done, zero, MIN(n - done, PAGE))) return done ? (long)done : -EFAULT;
    return (long)n;
}
static long random_read(File *, uint64_t buf, uint64_t n, uint64_t)
{
    uint64_t v[32];
    for (uint64_t done = 0; done < n; done += sizeof v) {
        for (unsigned i = 0; i < countof(v); i++) v[i] = rand64();
        if (copy_out(buf + done, v, MIN(n - done, sizeof v))) return done ? (long)done : -EFAULT;
    }
    return (long)n;
}
static long pci_read(File *f, uint64_t buf, uint64_t n, uint64_t off) { return sys_pci_read(f->node, buf, n, off); }
static const FileOps pci_ops = {.seek = true, .read = pci_read};
static const FileOps reg_ops = {.seek = true, .read = reg_read, .write = reg_write}, dir_ops = {.seek = true, .read = dir_read}, made_ops = {.seek = true, .read = made_read, .write = made_write}, path_ops = {0}, pagemap_ops = {.seek = true, .read = pagemap_read}, mem_ops = {.seek = true, .read = mem_read, .write = mem_write},
                     null_ops = {.read = null_read, .write = null_write}, zero_ops = {.read = zero_read, .write = null_write}, full_ops = {.read = zero_read, .write = full_write},
                     random_ops = {.read = random_read, .write = null_write}, ns_ops = {.ioctl = ns_ioctl}, mounts_ops = {.seek = true, .read = mounts_read, .write = made_write, .poll = mounts_poll}, vt_ops = {.seek = true, .read = vt_read, .write = made_write, .poll = vt_poll};
static const struct {
    const char *name;
    uint16_t rdev; /* major << 8 | minor, Linux's numbers */
    const FileOps *ops;
} devs[] = {{"null", 0x103, &null_ops},     {"zero", 0x105, &zero_ops}, {"full", 0x107, &full_ops}, {"random", 0x108, &random_ops}, {"urandom", 0x109, &random_ops}, {"kmsg", 0x10b, &kmsg_ops},
            {"tty", 0x500, &tty_ops},       {"console", 0x501, &tty_ops}, {"ptmx", 0x502, &ptm_ops}, {"ttyS0", TTYS0, &tty_ops},  {"vfio/vfio", VFIO_RDEV, &vfio_ops}, {"mapper/control", DM_RDEV, &dm_ops}, {"loop-control", LOOP_RDEV, &loop_ops}, {"net/tun", TUN_RDEV, &tun_ops}, {"fuse", FUSE_RDEV, &fuse_ops},
            {"fb0", FB_RDEV, &fb_ops},
#ifdef __aarch64__
            {"dri/renderD128", RENDER_RDEV, &render_ops},
#endif
};

/* mmap with MAP_SHARED: the file's own pages at va, where there is nothing yet, all of them from now on; there is nothing behind its
   end. Only a file in memory has such pages. What fails leaves some, for the caller to take away. */
bool file_zeroes(File *f) { return f->ops == &zero_ops; }
bool file_only_place(File *f) { return f->ops == &path_ops; }
Place file_place(File *f) { return (Place){f->mount, f->node}; }
bool file_sealed(File *f) { return f->node && (f->node->seals & 24); }
bool node_shares(File *f, bool write) { return f->ops == &reg_ops && !f->node->made && (f->node->vol || write || !f->node->ro); }
bool node_plain(File *f) { return f->ops == &reg_ops && !f->node->made && !f->node->fuse; }
long file_kept(File *f, bool write) /* it is to be mapped: what it has is in memory, or not to be had there */
{
    if (f->ops != &reg_ops || !f->node->fuse) return 0;
    return write ? -ENODEV : fuse_fill(f->node, f);
}
long file_copied(File *f, uint64_t buf, uint64_t n, uint64_t off) /* (after that) its contents, into the running program's memory */
{
    return f->ops == &reg_ops && f->node->fuse ? node_rw(f->node, buf, n, off, false, true) : f->ops->read(f, buf, n, off);
}
char *file_path(File *f, char *end, long *err)
{
    mutex_lock(&tree);
    char *s = place_path((Place){f->mount, f->node}, top(), end, err);
    mutex_unlock(&tree);
    return s;
}
long file_sync(File *f) { return f->node->fuse ? fuse_sync(f, false) : node_sync(f->node); }
Node *node_private(File *f) { return f->ops == &reg_ops && !f->node->made && !atomic_load(&f->node->mapped) ? f->node : nullptr; } /* (nobody tells of what is written to a mapped one) */
long node_map(File *f, uint64_t root, uint64_t va, uint64_t len, uint64_t off, uint64_t flags)
{
    Node *n = f->node;
    rw_lock(&n->lock, true);
    uint64_t end = off < n->size ? MIN(off + len, UP(n->size, PAGE)) : off;
    long err = own(n);
    if (!err) err = grow(n, UP(n->size, PAGE) / PAGE);
    for (uint64_t at = off; !err && at < end; at += PAGE) {
        uint64_t *pg = &n->pages[at / PAGE];
        if ((!*pg && !own_page(n, pg)) || uvm_common_map(root, va + (at - off), *pg, flags)) err = -ENOMEM;
    }
    if (!err) atomic_store(&n->mapped, true);
    rw_unlock(&n->lock);
    if (!err) image_stale(n);
    return err;
}

/* What poll(2) waits for is any change in anything it can ask about: whoever changes such a thing says so here, and
   every poller looks again. Crude, and never wrong. */
static atomic_ulong poll_gen;
static atomic_uint pollers; /* asleep, or about to be: they count themselves before they look at poll_gen */
static Spin poll_lock;
static WaitQ poll_wait;
void poll_notify(void)
{
    atomic_fetch_add(&poll_gen, 1);
    if (!atomic_load(&pollers)) return;
    uint64_t f = spin_lock(&poll_lock);
    wq_wake(&poll_wait, ALL);
    spin_unlock(&poll_lock, f);
}

uint64_t poll_begin(void) { return atomic_load(&poll_gen); }
int poll_sleep(uint64_t gen, uint64_t deadline)
{
    atomic_fetch_add(&pollers, 1);
    uint64_t f = spin_lock(&poll_lock);
    int why = atomic_load(&poll_gen) != gen ? WOKEN : wq_wait(&poll_wait, &poll_lock, deadline, ATT_SIG | ATT_KILL);
    spin_unlock(&poll_lock, f);
    atomic_fetch_sub(&pollers, 1);
    return why;
}
uint64_t poll_deadline(uint64_t ns) { return ns ? now_ns() + ns : 1; }
uint32_t poll_bits(File *f, uint32_t stamp[2])
{
    uint32_t m = f->ops->poll ? f->ops->poll(f, stamp) : POLLIN | POLLOUT;
    return m | (m & POLLIN ? 0x40 : 0) | (m & POLLOUT ? 0x100 : 0); /* and under the names for "normal" data, which is all there is */
}

File *file_new(const FileOps *ops, uint32_t flags, Node *n /* its reference becomes the file's */)
{
    File *f = kzalloc(sizeof *f);
    if (f) f->ops = ops, f->refs = 1, f->flags = flags, f->node = n;
    return f;
}
void file_put(File *f)
{
    if (atomic_fetch_sub(&f->refs, 1) != 1) return;
    if (f->watch) epoll_gone(f);
    if (f->owned) lease_gone(f), dnotify_gone(f), sigio_gone(f);
    if (f->ops->close) f->ops->close(f);
    locks_drop(f, f);
    if (f->node && f->node->fuse && (f->ops == &reg_ops || f->ops == &dir_ops)) fuse_close(f);
    if (f->ops == &reg_ops && f->node && f->mount) atomic_fetch_sub(f->flags & O_ACCMODE ? &f->node->writers : &f->node->readers, 1);
    if (f->node && f->ops != &path_ops) inotify_did(f->node, f->flags & O_ACCMODE ? IN_CLOSE_WRITE : IN_CLOSE_NOWRITE);
    place_put((Place){f->mount, f->node});
    if (f->held) node_put(f->held);
    if (f->loose) ns_put((Ns *)f->loose);
    kfree(f);
}

/* ---- a process's open files ---- */

File *fd_get(Proc *p, uint64_t fd)
{
    Files *fs = p->files;
    if (fd == 0x7ffffff0 && this_thread()->lent) return atomic_fetch_add(&this_thread()->lent->refs, 1), this_thread()->lent;
    uint64_t fl = spin_lock(&fs->lock);
    File *f = fd < fs->n ? fs->fd[fd] : nullptr;
    if (f) atomic_fetch_add(&f->refs, 1);
    spin_unlock(&fs->lock, fl);
    return f;
}
static bool files_grow(Files *fs, uint64_t want) /* room for that number, too */
{
    uint64_t cap = FEW;
    while (cap <= want) cap *= 2;
    File **t = kzalloc(cap * sizeof *t + cap / 8), **old = nullptr;
    uint64_t *c = (uint64_t *)(void *)(t + cap);
    if (!t) return false;
    uint64_t fl = spin_lock(&fs->lock);
    if (cap > fs->n) {
        memcpy(t, fs->fd, fs->n * sizeof *t), memcpy(c, fs->cloexec, fs->n / 8);
        old = fs->fd == fs->fd0 ? nullptr : fs->fd;
        fs->fd = t, fs->cloexec = c, fs->n = (uint32_t)cap, t = nullptr;
    }
    spin_unlock(&fs->lock, fl);
    kfree(t), kfree(old);
    return true;
}
static uint64_t fd_limit(void)
{
    Proc *p = this_thread()->proc;
    return MIN(p->lim[7][0], FD_MAX);
}
/* f, whose reference becomes the table's, under the lowest free number from min up; or under exactly `at`, in place
   of whatever was there. The number, or an error (and the reference is still the caller's). */
static long fd_flush(File *f) { return f->node && f->node->fuse && f->ops == &reg_ops ? fuse_flush(f) : 0; } /* one of its numbers goes */
static long fd_put(Files *fs, File *f, uint64_t min, long at, bool cloexec)
{
    uint64_t limit = fd_limit(), i, fl;
    if (at >= 0 && (uint64_t)at >= limit) return -EBADF;
    for (;;) {
        fl = spin_lock(&fs->lock), i = at >= 0 ? (uint64_t)at : min;
        while (at < 0 && i < fs->n && fs->fd[i]) i++;
        if (i < fs->n || i >= limit) break;
        spin_unlock(&fs->lock, fl);
        if (!files_grow(fs, i)) return -ENOMEM;
    }
    File *old = nullptr;
    bool ok = i < limit;
    if (ok) {
        old = fs->fd[i], fs->fd[i] = f;
        fs->cloexec[i / 64] = (fs->cloexec[i / 64] & ~(1ull << i % 64)) | (uint64_t)cloexec << i % 64;
    }
    spin_unlock(&fs->lock, fl);
    if (old) locks_drop(old, fs), fd_flush(old), file_put(old);
    return ok ? (long)i : -EMFILE;
}
long fd_install(Proc *p, File *f, bool cloexec) { return fd_put(p->files, f, 0, -1, cloexec); }
static long fd_close(Files *fs, uint64_t fd)
{
    uint64_t fl = spin_lock(&fs->lock);
    File *f = fd < fs->n ? fs->fd[fd] : nullptr;
    if (f) fs->fd[fd] = nullptr;
    spin_unlock(&fs->lock, fl);
    long r = f ? 0 : -EBADF;
    if (f) locks_drop(f, fs), r = fd_flush(f), file_put(f);
    return r;
}
void fd_drop(Proc *p, uint64_t fd) { fd_close(p->files, fd); }
long fd_install2(Proc *p, File *f[2], bool cloexec, uint64_t ufds)
{
    long a = fd_install(p, f[0], cloexec), b = a < 0 ? a : fd_install(p, f[1], cloexec);
    int fds[2] = {(int)a, (int)b};
    if (b >= 0 && !copy_out(ufds, fds, sizeof fds)) return 0;
    a < 0 ? file_put(f[0]) : fd_drop(p, (uint64_t)a);
    b < 0 ? file_put(f[1]) : fd_drop(p, (uint64_t)b);
    return b < 0 ? b : -EFAULT;
}
static Files *files_empty(void)
{
    Files *fs = kzalloc(sizeof *fs);
    if (fs) fs->refs = 1, fs->n = FEW, fs->fd = fs->fd0, fs->cloexec = fs->cloexec0;
    return fs;
}
Files *files_new(void)
{
    Files *fs = files_empty();
    Node *n = fs ? find(dev_root, "console") : nullptr;
    File *f = n ? file_new(&tty_ops, 2 /* read and write */ | O_NOCTTY, node_ref(n)) : nullptr;
    if (!f) {
        if (n) node_put(n);
        kfree(fs);
        return nullptr;
    }
    tty_open(f), f->refs = 3;
    fs->fd[0] = fs->fd[1] = fs->fd[2] = f;
    return fs;
}
Files *files_ref(Files *fs)
{
    atomic_fetch_add(&fs->refs, 1);
    return fs;
}
Files *files_copy(Files *from)
{
    Files *fs = files_empty();
    if (!fs) return nullptr;
    uint64_t fl;
    for (;;) {
        fl = spin_lock(&from->lock);
        uint32_t n = from->n;
        if (n <= fs->n) break;
        spin_unlock(&from->lock, fl);
        if (!files_grow(fs, n - 1)) return files_put(fs), nullptr;
    }
    for (uint32_t i = 0; i < from->n; i++)
        if ((fs->fd[i] = from->fd[i])) atomic_fetch_add(&fs->fd[i]->refs, 1);
    memcpy(fs->cloexec, from->cloexec, from->n / 8);
    spin_unlock(&from->lock, fl);
    return fs;
}
void files_put(Files *fs)
{
    if (atomic_fetch_sub(&fs->refs, 1) != 1) return;
    for (uint32_t i = 0; i < fs->n; i++)
        if (fs->fd[i]) locks_drop(fs->fd[i], fs), fd_flush(fs->fd[i]), file_put(fs->fd[i]);
    if (fs->fd != fs->fd0) kfree(fs->fd);
    kfree(fs);
}
void files_exec(Files *fs)
{
    for (uint32_t i = 0; i < fs->n; i++)
        if (fs->cloexec[i / 64] >> i % 64 & 1) fd_close(fs, i), fs->cloexec[i / 64] &= ~(1ull << i % 64);
}
long files_own(Proc *p)
{
    if (atomic_load(&p->files->refs) == 1) return 0;
    if (p->nthreads > 1) return -EINVAL; /* (its threads have them together, whatever they ask) */
    Files *fs = files_copy(p->files), *old = p->files;
    if (!fs) return -ENOMEM;
    uint64_t f = spin_lock(&p->sig);
    p->files = fs;
    spin_unlock(&p->sig, f);
    files_put(old);
    return 0;
}

/* ---- system calls ---- */

static long open_place(Proc *p, Place at /* the references are taken */, uint64_t flags, bool new /* it has just been made: it is not asked whether it may be opened */)
{
    uint32_t acc = flags & O_ACCMODE;
    Node *n = at.n;
    const FileOps *ops = TYPE(n) == S_IFREG ? (n->mq ? &mq_ops : n->made == NS_FILE ? &ns_ops : n->made == PID_PAGEMAP ? &pagemap_ops : n->made == PID_MEM ? &mem_ops : n->made == SYS_BAR ? &vfio_bar_ops : n->made == PROC_KMSG ? &kmsg_text_ops : n->made == SYS_PCI ? &pci_ops : n->made == SYS_VT ? &vt_ops : n->made == PID_MOUNTS || n->made == PID_MOUNTINFO || n->made == PROC_SWAPS ? &mounts_ops : n->made ? &made_ops : &reg_ops) : TYPE(n) == S_IFDIR ? &dir_ops : TYPE(n) == S_IFIFO ? &pipe_ops : TYPE(n) == S_IFBLK ? &blk_ops : nullptr;
    for (unsigned i = 0; TYPE(n) == S_IFCHR && i < countof(devs); i++)
        if (devs[i].rdev == n->rdev) ops = devs[i].ops;
    if (TYPE(n) == S_IFCHR && n->rdev >> 8 == VFIO_GROUP_MAJOR) ops = &vfio_group_ops;
    if (TYPE(n) == S_IFCHR && n->rdev >> 8 == INPUT_MAJOR && (n->rdev & 0xff) >= INPUT_MINOR) ops = &input_ops;
    if (TYPE(n) == S_IFCHR && ((n->rdev >> 8 & 0xfff) == PTS_MAJOR || (n->rdev >> 8 == 4 && n->rdev < TTYS0))) ops = &tty_ops;
    if (flags & O_PATH) ops = &path_ops, flags &= O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC, acc = 0; /* only the place, to start from or to ask about */
    long r = TYPE(n) == S_IFLNK && ops != &path_ops ? -ELOOP : (flags & O_DIRECTORY) && TYPE(n) != S_IFDIR ? -ENOTDIR : TYPE(n) == S_IFDIR && (acc || (flags & O_CREAT)) ? -EISDIR : TYPE(n) == S_IFSOCK && !ops ? -ENXIO : !ops ? -ENODEV : 0;
    if (!r && !new && ops != &path_ops && (flags & 0x40000) && !node_mine(n)) r = -EPERM; /* O_NOATIME */
    if (!r && !new && ops != &path_ops) r = node_may(n, (acc == O_RDONLY ? 4 : acc == O_WRONLY ? 2 : 6) | (flags & O_TRUNC ? 2 : 0));
    if (!r && TYPE(n) == S_IFREG && (acc || (flags & O_TRUNC)) && !new) r = mount_ro(at.m);
    if (!r && acc && ops != &path_ops && n->marks && (n->marks & MARK_FIXED || (n->marks & MARK_LONGER && (!(flags & O_APPEND) || flags & O_TRUNC)))) r = -EPERM;
    if (!r && ops == &reg_ops && (acc || (flags & O_TRUNC)) && image_runs(n)) r = -ETXTBSY;
    if (!r && ops == &reg_ops && n->leases) r = lease_break(n, acc || (flags & O_TRUNC), !(flags & O_NONBLOCK));
    if (!r && (TYPE(n) == S_IFCHR || TYPE(n) == S_IFBLK) && ops != &path_ops && at.m && (at.m->flags & MOUNT_NODEV)) r = -EACCES;
    if (!r && (n->made == PID_ENVIRON || n->made == PID_MAPS || n->made == PID_SMAPS || n->made == PID_PAGEMAP || n->made == PID_MEM || n->made == PID_AUXV) && ops != &path_ops && !proc_sees(n->pid)) r = -EACCES;
    if (!r && TYPE(n) == S_IFREG && (flags & O_TRUNC) && acc && !new) ids_off(n);
    if (!r && TYPE(n) == S_IFREG && (flags & O_TRUNC) && acc && !(n->made && (n->mode & 0200))) r = n->seals & 2 && n->size ? -EPERM : node_truncate(n, 0);
    File *f = r ? nullptr : file_new(ops, (uint32_t)flags & ~(O_CREAT | O_EXCL | O_TRUNC | O_CLOEXEC), n);
    if (!f) {
        place_put(at);
        return r ? r : -ENOMEM;
    }
    f->mount = at.m;
    if (at.m) at.m->expires = false;
    if (ops == &reg_ops) atomic_fetch_add(acc ? &n->writers : &n->readers, 1);
    if (n->made == PID_UIDS || n->made == PID_GIDS || n->made == PID_SETGROUPS) {
        Ns *u = proc_ns(n->pid, 0, NS_USER);
        if (u) f->priv = (void *)user_opened((UserNs *)u, n->made != PID_UIDS), ns_put(u);
    }
    if (n->fuse && (ops == &reg_ops || ops == &dir_ops)) r = fuse_open(f);
    if (ops == &pipe_ops) r = pipe_open(f);
    if (ops == &blk_ops) r = blk_open(f, flags & O_EXCL);
    if (ops == &mounts_ops) mounts_read(f, 0, 0, 0);
    if (ops == &kmsg_ops || ops == &kmsg_text_ops) kmsg_open();
    if (ops == &tty_ops || ops == &ptm_ops) r = tty_open(f);
    if (ops == &vfio_ops || ops == &vfio_group_ops || ops == &vfio_bar_ops) r = vfio_open(f);
    if (ops == &input_ops) r = input_open(f);
#ifdef __aarch64__
    if (ops == &render_ops) r = render_open(f);
#endif
    if (!r && ops != &path_ops) inotify_did(n, IN_OPEN);
    if (r || (r = fd_put(p->files, f, 0, -1, flags & O_CLOEXEC)) < 0) file_put(f);
    return r;
}
long fs_open_for(Place at, File **f)
{
    const bool disk = TYPE(at.n) == S_IFBLK;
    *f = nullptr;
    if ((!disk && TYPE(at.n) != S_IFREG) || at.n->made || at.n->fuse) return place_put(at), -EINVAL;
    if (!(*f = file_new(disk ? &blk_ops : &reg_ops, 2, at.n))) return place_put(at), -ENOMEM;
    (*f)->mount = at.m;
    if (!disk) return atomic_fetch_add(&at.n->writers, 1), 0;
    long r = blk_open(*f, true);
    if (r) file_put(*f), *f = nullptr;
    return r;
}
static long sys_swap(Proc *p, uint64_t upath, uint64_t flags, bool on)
{
    char *name = nullptr;
    long err;
    if (!can(CAP_SYS_ADMIN)) return -EPERM;
    Place at = resolve(p, (uint64_t)AT_FDCWD, upath, true, nullptr, &err);
    if (!at.n) return err;
    if (!on) return err = swap_off(at.n), place_put(at), err;
    mutex_lock(&tree);
    name = said_of(at, &err);
    mutex_unlock(&tree);
    return name ? swap_on(at, name, flags) : (place_put(at), err);
}
/* The directory a new name goes into and that name, or, if there is such a file, the file; through whatever links the path ends in. */
static long open_new(Proc *p, uint64_t dirfd, char *path /* PATH_MAX */, uint64_t flags, uint32_t mode, Place *got, bool *new)
{
    char leaf[NAME_MAX + 1], *mine;
    long err = 0;
    Place base = nowhere, dir;
    for (int links = 0;; links++) {
        if (!base.n) dir = resolve_here(p, dirfd, path, true, leaf, &err);
        else mutex_lock(&tree), dir = walk_on(base, path, true, leaf, &err), mutex_unlock(&tree), place_put(base);
        if (!dir.n) return err;
        const size_t end = strlen(path);
        if (end && path[end - 1] == '/') return place_put(dir), -EISDIR; /* no file is called so */
        mutex_lock(&tree);
        if (dots(leaf) || !leaf[0]) *got = place_ref(dir);
        else *got = walk_on(dir, leaf, false, nullptr, &err);
        if (got->n && TYPE(got->n) == S_IFLNK && !(flags & (O_NOFOLLOW | O_EXCL))) {
            Place was = *got;
            Node *l = was.n;
            size_t len;
            const char *to;
            if ((*got = walk_on(dir, leaf, true, nullptr, &err)).n || err != -ENOENT || l->made || links == 8) {
                if (!got->n && links == 8) err = -ELOOP;
                place_put(was);
                break;
            }
            to = points_to(l, &len, &mine, &err), err = to && len < PATH_MAX ? 0 : -ENAMETOOLONG;
            if (!err) memcpy(path, to, len), path[len] = 0;
            mutex_unlock(&tree);
            place_put(was);
            if (err) return place_put(dir), err;
            base = dir;
            continue; /* what the link says is to be made */
        }
        if (got->n || err != -ENOENT) {
            if (got->n && (flags & O_EXCL)) place_put(*got), *got = nowhere, err = -EEXIST;
            break;
        }
        Node *n = nullptr;
        if (dir.n->fuse) {
            mutex_unlock(&tree);
            err = fuse_create(dir, leaf, mode & 07777, flags, &n);
            if (err == -EEXIST && !(flags & O_EXCL)) /* somebody was quicker */
                mutex_lock(&tree), *got = walk_on(dir, leaf, !(flags & O_NOFOLLOW), nullptr, &err), mutex_unlock(&tree);
            else if (!err) *got = (Place){mount_ref(dir.m), n}, *new = true;
            return place_put(dir), err;
        }
        if (!dir.n->nlink) {
        } else if ((err = can_change(dir)) || (err = node_may(dir.n, 3)) || (err = name_may(dir.n, leaf, S_IFREG))) {
        } else if (!(n = node_in(dir.n, S_IFREG | (mode & 07777), 0)) || !link(dir.n, leaf, n)) {
            if (n) node_put(n);
            err = -ENOMEM;
        } else
            *got = (Place){mount_ref(dir.m), n}, *new = true, inotify_tell(dir.n, IN_CREATE, 0, leaf, strlen(leaf));
        break;
    }
    mutex_unlock(&tree);
    place_put(dir);
    return got->n ? 0 : err;
}
long core_file(Proc *p, char *path, Place *at)
{
    bool new = false;
    long err = open_new(p, (uint64_t)AT_FDCWD, path, O_CREAT | O_NOFOLLOW | O_WRONLY, 0600, at, &new);
    if (err || !at->n) return err ? err : -ENOENT;
    Node *n = at->n;
    if (TYPE(n) != S_IFREG || n->nlink != 1 || n->made || n->fuse || (!new && (!node_mine(n) || node_may(n, 2)))) err = -EACCES;
    if (!err && !(err = mount_ro(at->m))) err = node_truncate(n, 0);
    if (err) place_put(*at), *at = nowhere;
    return err;
}
static long sys_open(Proc *p, uint64_t dirfd, uint64_t upath, uint64_t flags, uint64_t mode)
{
    long err = 0;
    Place n = nowhere;
    bool new = false;
    if ((flags & (O_TMPFILE | O_DIRECTORY)) == (O_TMPFILE | O_DIRECTORY) && !(flags & O_PATH)) { /* a file without a name, in that directory's file system */
        if (!(flags & O_ACCMODE) || (flags & O_CREAT)) return -EINVAL;
        Place dir = resolve(p, dirfd, upath, true, nullptr, &err);
        if (!dir.n) return err;
        mutex_lock(&tree);
        err = TYPE(dir.n) != S_IFDIR ? -ENOTDIR : !dir.n->nlink ? -ENOENT : (dir.n->vol && dir.n->vol->fat) || dir.n->fuse ? -EOPNOTSUPP : (err = can_change(dir)) ? err : node_may(dir.n, 3);
        if (!err && !(n.n = node_in(dir.n, S_IFREG | (mode & 07777), 0))) err = -ENOMEM;
        if (n.n) n.m = mount_ref(dir.m), n.n->linkable = !(flags & O_EXCL);
        mutex_unlock(&tree);
        place_put(dir);
        return err ? err : open_place(p, n, flags & ~(uint64_t)(O_TMPFILE | O_DIRECTORY | O_EXCL), true);
    }
    if ((flags & O_CREAT) && !(flags & O_PATH)) {
        char *path = kmalloc(PATH_MAX);
        if (!path) return -ENOMEM;
        if ((err = copy_str(path, upath, PATH_MAX)) >= 0) err = open_new(p, dirfd, path, flags, (uint32_t)mode, &n, &new);
        kfree(path);
    } else
        n = resolve(p, dirfd, upath, !(flags & O_NOFOLLOW), nullptr, &err);
    return n.n ? open_place(p, n, flags, new) : err;
}
/* A file by a number instead of a name (name_to_handle_at, open_by_handle_at): on volumes only, whose files all have a node. */
typedef struct {
    uint32_t bytes;
    int32_t type;
    uint64_t ino, born;
} Handle;
static long sys_handle(Proc *p, uint64_t dirfd, uint64_t upath, uint64_t uh, uint64_t umount, uint64_t flags)
{
    enum { FID = 0x200 };
    long err = 0;
    Handle h;
    if (flags & ~(uint64_t)(0x400 /* FOLLOW */ | AT_EMPTY_PATH | FID)) return -EINVAL;
    Place at = (flags & AT_EMPTY_PATH) && is_empty(upath) ? place_of(p, dirfd) : resolve(p, dirfd, upath, flags & 0x400, nullptr, &err);
    if (!at.n) return err ? err : -EBADF;
    const uint32_t need = sizeof h - 8;
    if (!at.n->vol) err = -EOPNOTSUPP;
    else if (copy_in(&h, uh, 8)) err = -EFAULT;
    else if (h.bytes > 128) err = -EINVAL;
    else {
        err = h.bytes < need ? -EOVERFLOW : 0;
        h = (Handle){need, 0x81, at.n->ino, at.n->vol->dev};
        const int id = at.m ? at.m->id : 0;
        if (copy_out(uh, &h, err ? 8 : sizeof h) || copy_out(umount, &id, 4)) err = -EFAULT;
    }
    place_put(at);
    return err;
}
static long sys_by_handle(Proc *p, uint64_t mfd, uint64_t uh, uint64_t flags)
{
    Handle h;
    if (copy_in(&h, uh, 8)) return -EFAULT;
    if (!h.bytes || h.bytes > 128) return -EINVAL;
    if (!can(CAP_DAC_READ_SEARCH)) return -EPERM;
    Place at = place_of(p, mfd);
    if (!at.n) return -EBADF;
    Node *n = nullptr;
    if (h.bytes == sizeof h - 8 && copy_in(&h, uh, sizeof h)) return place_put(at), -EFAULT;
    if (h.bytes == sizeof h - 8 && h.type == 0x81 && at.n->vol && at.n->vol->dev == h.born) {
        mutex_lock(&tree);
        for (n = at.n->vol->nodes; n && (n->ino != h.ino || !(n->nlink || TYPE(n) == S_IFDIR)); n = n->vnext) {}
        if (n) node_ref(n);
        mutex_unlock(&tree);
    }
    Mount *m = mount_ref(at.m);
    place_put(at);
    return n ? open_place(p, (Place){m, n}, flags, false) : (mount_put(m), -ESTALE);
}
static long sys_openat2(Proc *p, uint64_t dirfd, uint64_t upath, uint64_t uhow, uint64_t size)
{
    uint64_t v[3]; /* flags, mode, what the way there may not be */
    if (size < sizeof v) return -EINVAL;
    if (size > PAGE) return -E2BIG;
    if (copy_in(v, uhow, sizeof v)) return -EFAULT;
    for (uint64_t i = sizeof v; i < size; i++) { /* of a later kernel's, and not to be asked for here */
        char c;
        if (copy_in(&c, uhow + i, 1)) return -EFAULT;
        if (c) return -E2BIG;
    }
    if (v[2] & 32 && !(v[2] & ~63ull)) return -EAGAIN; /* only what is in memory anyway: who asks for that asks again */
    if (v[2] & ~31ull || (v[1] & ~07777ull) || (v[2] & 24) == 24 || v[0] >> 32 || (v[1] && !(v[0] & (O_CREAT | 0x400000)))) return -EINVAL;
    Thread *t = this_thread();
    t->walk_how = (uint32_t)v[2];
    long r = sys_open(p, dirfd, upath, v[0], v[1]);
    t->walk_how = 0;
    return r;
}

File *mem_file(Node *n, bool write) { return file_new(&reg_ops, write ? 2 : 0, node_ref(n)); }
long node_open(Proc *p, Node *n, uint64_t flags, bool new) { return open_place(p, (Place){.n = n}, flags, new); }
static long sys_memfd(Proc *p, uint64_t uname, uint64_t flags) /* memfd_create: a file in memory, without a name in the tree */
{
    enum { CLOEXEC = 1, SEALING = 2, NOEXEC = 8, EXEC = 16 };
    char name[250];
    long r = copy_str(name, uname, sizeof name);
    if (r < 0 || (flags & ~(uint64_t)(CLOEXEC | SEALING | NOEXEC | EXEC))) return r == -EFAULT ? r : -EINVAL;
    Node *n = node_new(S_IFREG | (flags & NOEXEC ? 0666 : 0777), nullptr);
    if (n) n->memfd = true, n->seals = flags & (SEALING | NOEXEC) ? 0 : 1;
    if (n && (n->link = kmalloc((size_t)r + 1))) memcpy(n->link, name, (size_t)r), n->link[r] = 0;
    if (n) n->unnamed = true;
    return n ? open_place(p, (Place){.n = n}, 2 | (flags & CLOEXEC ? O_CLOEXEC : 0), true) : -ENOMEM;
}

static void been_read(const File *f) /* its time is only another if it would else be older than its contents, or by a day */
{
    enum { O_NOATIME = 0x40000 };
    Node *n = f->node;
    const uint32_t how = f->mount ? f->mount->flags : 0;
    if (n->fuse) return; /* (the server's to know) */
    if ((!(how & MOUNT_STRICTATIME) && n->atime > n->mtime && n->atime > n->ctime && wall_ns() - n->atime < 86400000000000ull) || n->made || n->marks & (MARK_NOATIME | MARK_FIXED) || (TYPE(n) == S_IFDIR && (how & MOUNT_NODIRATIME)) || (f->flags & O_NOATIME) || (f->mount && (f->mount->flags & (1 | MOUNT_NOATIME)))) return;
    n->atime = wall_ns();
}
static long rw(Proc *p, uint64_t fd, uint64_t buf, uint64_t n, bool write, const uint64_t *at /* pread, pwrite: where */)
{
    File *f = fd_get(p, fd);
    if (!f) return -EBADF;
    long (*op)(File *, uint64_t, uint64_t, uint64_t) = write ? f->ops->write : f->ops->read;
    uint32_t acc = f->flags & O_ACCMODE;
    long r;
    n = MIN(n, 0x7ffff000);
    if (at && (int64_t)*at < 0) return file_put(f), -EINVAL;
    if ((write ? !acc : acc == O_WRONLY) || f->ops == &path_ops)
        r = -EBADF;
    else if (!op)
        r = f->ops == &dir_ops && !write ? -EISDIR : -EINVAL;
    else if (!f->ops->seek)
        r = at ? -ESPIPE : op(f, buf, n, 0);
    else if (write && (f->flags & O_APPEND) && f->node && f->node->fuse && (r = fuse_attrs(f->node))) {} /* (where its end is) */
    else if (at)
        r = op(f, buf, n, write && (f->flags & O_APPEND) && f->node ? f->node->size : *at); /* (as on Linux: such a file is only ever added to) */
    else {
        mutex_lock(&f->lock);
        uint64_t off = write && (f->flags & O_APPEND) ? f->node->size : f->off;
        if ((r = op(f, buf, n, off)) > 0) f->off = off + (uint64_t)r;
        mutex_unlock(&f->lock);
    }
    if (r >= 0 && f->node && !write) been_read(f);
    if (r > 0 && f->node) inotify_did(f->node, write ? IN_MODIFY : IN_ACCESS);
    file_put(f);
    return r;
}
static long rwv(Proc *p, uint64_t fd, uint64_t iov, uint64_t n, bool write, const uint64_t *at)
{
    long total = 0;
    if (n > 1024 || (at && (int64_t)*at < 0)) return -EINVAL;
    File *f = fd_get(p, fd);
    if (!f) return -EBADF;
    if ((write ? !(f->flags & O_ACCMODE) : (f->flags & O_ACCMODE) == O_WRONLY) || f->ops == &path_ops) total = -EBADF;
    else if (at && !f->ops->seek) total = -ESPIPE;
    uint64_t v[2];
    for (uint64_t i = 0; i < n && !total; i++) total = copy_in(v, iov + 16 * i, 16) ? -EFAULT : v[1] >> 63 ? -EINVAL : 0;
    if (total || !n) return file_put(f), total;
    if (n == 1 || at) file_put(f), f = nullptr;
    if (f && f->ops->many && f->ops != &path_ops && (write ? f->flags & O_ACCMODE : (f->flags & O_ACCMODE) != O_WRONLY)) {
        uint64_t all = 0;
        for (uint64_t i = 0; i < n && !total; i++) total = copy_in(v, iov + 16 * i, 16), all += MIN(v[1], 0x7ffff000);
        if (!total) total = f->ops->many(f, &(Where){.iov = iov, .n = n}, all, write);
        if (total != -ENOSYS) return file_put(f), total;
        total = 0;
    }
    if (f) file_put(f);
    for (uint64_t i = 0; i < n; i++) {
        uint64_t pos = at ? *at + (uint64_t)total : 0;
        long r = copy_in(v, iov + 16 * i, 16);
        if (!r) r = v[1] ? rw(p, fd, v[0], v[1], write, at ? &pos : nullptr) : 0;
        if (r < 0) return total ? total : r;
        total += r;
        if ((uint64_t)r < v[1]) break;
    }
    return total;
}
static long rwv2(Proc *p, const uint64_t a[6], bool write) /* preadv2, pwritev2: with flags, and at -1 where the file is */
{
    enum { DSYNC = 2, SYNC = 4 };
    if (a[5] & ~7ull) return -EOPNOTSUPP;
    File *pipe = a[3] == ~0ull ? nullptr : fd_get(p, a[0]);
    const bool no = pipe && pipe->node && TYPE(pipe->node) == S_IFIFO;
    if (pipe) file_put(pipe);
    if (no) return -ESPIPE;
    long r = rwv(p, a[0], a[1], a[2], write, a[3] == ~0ull ? nullptr : &a[3]);
    File *f = r > 0 && write && (a[5] & (DSYNC | SYNC)) ? fd_get(p, a[0]) : nullptr;
    long e = f && f->node ? node_sync(f->node) : 0;
    if (f) file_put(f);
    return e ? e : r;
}
/* From one file to another without the program: sendfile, copy_file_range. A position is the file's own if there is none here. */
static long copy_between(File *in, uint64_t *iat, File *out, uint64_t *oat, uint64_t n)
{
    enum { ORDER = 4 };
    Thread *t = this_thread();
    bool reg = out->ops == &reg_ops;
    if ((in->flags & O_ACCMODE) == O_WRONLY || !(out->flags & O_ACCMODE)) return -EBADF;
    if (in->ops != &reg_ops || (!reg && (out->ops->seek || out->ops == &blk_ops || !out->ops->write))) return -EINVAL;
    uint64_t pa = page_alloc(ORDER), done = 0;
    long err = 0;
    if (!pa) return -ENOMEM;
    void *b = P2V(pa);
    if (!iat) mutex_lock(&in->lock);
    uint64_t from = iat ? *iat : in->off;
    n = MIN(n, 0x7ffff000);
    while (done < n && !err) {
        const uint64_t want = MIN(n - done, PAGE << ORDER);
        long c = in->node->fuse ? fuse_read(in, (uint64_t)b, want, from + done, false) : node_rw(in->node, (uint64_t)b, want, from + done, false, false), w;
        if (c <= 0) {
            err = c;
            break;
        }
        if (reg) {
            if (!oat) mutex_lock(&out->lock);
            uint64_t at = oat ? *oat + done : out->flags & O_APPEND ? out->node->size : out->off;
            uint64_t some = (uint64_t)c;
            w = within(at, &some);
            if (!w && out->node->seals) w = sealed(out->node, at + some);
            if (!w) w = out->node->fuse ? fuse_write(out, (uint64_t)b, some, at, false) : node_rw(out->node, (uint64_t)b, some, at, true, false);
            if (!oat && w > 0) out->off = at + (uint64_t)w;
            if (!oat) mutex_unlock(&out->lock);
        } else
            t->kbuf = true, w = out->ops->write(out, (uint64_t)b, (uint64_t)c, 0), t->kbuf = false;
        if (w < 0) err = w;
        else done += (uint64_t)w;
        if (w != c) break;
    }
    if (iat) *iat = from + done;
    else in->off = from + done, mutex_unlock(&in->lock);
    if (oat) *oat += done;
    page_free(pa, ORDER);
    return done ? (long)done : err;
}
static long sys_copy(Proc *p, uint64_t ifd, uint64_t uiat, uint64_t ofd, uint64_t uoat, uint64_t n, bool range)
{
    uint64_t iat, oat;
    if ((uiat && copy_in(&iat, uiat, 8)) || (uoat && copy_in(&oat, uoat, 8))) return -EFAULT;
    if ((uiat && (int64_t)iat < 0) || (uoat && (int64_t)oat < 0)) return -EINVAL;
    File *in = fd_get(p, ifd), *out = in ? fd_get(p, ofd) : nullptr;
    const bool fits = !range || (!out || !in ? false : in->ops == &reg_ops && out->ops == &reg_ops);
    uint64_t to = uoat ? oat : out ? out->off : 0;
    long r = !out ? -EBADF : range && ((in->node && TYPE(in->node) == S_IFDIR) || (out->node && TYPE(out->node) == S_IFDIR)) ? -EISDIR : !fits ? -EINVAL : !(out->flags & O_ACCMODE) || (in->flags & O_ACCMODE) == O_WRONLY ? -EBADF : range && (out->flags & O_APPEND) ? -EBADF : range && to + n < to ? -EOVERFLOW : range && to >= FILE_MAX && n ? -EFBIG : 0;
    if (!r && in->node == out->node) { /* not onto itself */
        uint64_t a = uiat ? iat : in->off, b = uoat ? oat : out->off;
        if (in == out && !uiat && !uoat) r = -EINVAL;
        else if (a < b + n && b < a + n) r = -EINVAL;
    }
    if (!r) r = copy_between(in, uiat ? &iat : nullptr, out, uoat ? &oat : nullptr, n);
    if (r >= 0 && ((uiat && copy_out(uiat, &iat, 8)) || (uoat && copy_out(uoat, &oat, 8)))) r = -EFAULT;
    if (in) file_put(in);
    if (out) file_put(out);
    return r;
}
static long node_seek(Node *n, uint64_t off, bool hole)
{
    if ((int64_t)off < 0 || off >= n->size) return -ENXIO;
    if (n->made) return hole ? (long)n->size : (long)off;
    if (n->vol) off = file_seek(n, off, hole);
    else {
        rw_lock(&n->lock, false);
        while (off < n->size && !(n->ro || (off / PAGE < n->npages && n->pages[off / PAGE])) != hole) off = DOWN(off, PAGE) + PAGE;
        off = MIN(off, n->size);
        rw_unlock(&n->lock);
    }
    return off == n->size && !hole ? -ENXIO : (long)off;
}
static long sys_lseek(Proc *p, uint64_t fd, uint64_t off, uint64_t whence)
{
    File *f = fd_get(p, fd);
    if (!f) return -EBADF;
    long r = -ESPIPE;
    if (f->ops == &kmsg_ops) r = kmsg_seek(f, off, whence);
    else if (f->ops->seek) {
        mutex_lock(&f->lock);
        if (whence == 3 || whence == 4) { /* SEEK_DATA, SEEK_HOLE */
            r = f->ops == &reg_ops && f->node->fuse ? fuse_seek(f, off, whence == 4) : f->ops == &reg_ops ? node_seek(f->node, off, whence == 4) : -EINVAL;
            if (r >= 0) f->off = (uint64_t)r;
            mutex_unlock(&f->lock), file_put(f);
            return r;
        }
        if (whence == 2 && f->node && f->node->fuse && (r = fuse_attrs(f->node))) return mutex_unlock(&f->lock), file_put(f), r;
        uint64_t base = whence == 0 ? 0 : whence == 1 ? f->off : whence == 2 ? f->ops == &blk_ops ? blk_size(f) : f->ops->size ? f->ops->size(f) : f->node ? f->node->size : ~0ull : ~0ull;
        if (base == ~0ull || (int64_t)(base + off) < 0)
            r = -EINVAL;
        else
            r = (long)(f->off = base + off);
        mutex_unlock(&f->lock);
    }
    file_put(f);
    return r;
}

#ifdef __aarch64__
typedef struct {
    uint64_t dev, ino;
    uint32_t mode, nlink, uid, gid;
    uint64_t rdev, pad, size;
    uint32_t blksize, pad2;
    uint64_t blocks, times[6], unused;
} Stat;
static_assert(sizeof(Stat) == 128);
#else
typedef struct {
    uint64_t dev, ino, nlink;
    uint32_t mode, uid, gid, pad;
    uint64_t rdev, size, blksize, blocks, times[6], unused[3];
} Stat;
static_assert(sizeof(Stat) == 144);
#endif
uint64_t node_dev(const Node *n) { return n->vol ? n->vol->dev : n->dev ? n->dev : 1; }
static void stat_node(Stat *s, Node *n)
{
    const uint64_t c = n->mtime > n->ctime && n->mtime <= wall_ns() ? n->mtime : n->ctime, a = n->atime ? n->atime : n->mtime; /* (being written to is a change, too) */
    uint32_t uid, gid;
    node_owner(n, &uid, &gid);
    *s = (Stat){.dev = node_dev(n), .ino = n->ino, .nlink = n->nlink + (TYPE(n) == S_IFDIR), .mode = n->mode, .uid = uid_said(uid), .gid = gid_said(gid), .rdev = n->made || TYPE(n) == S_IFDIR ? 0 : n->rdev, .size = TYPE(n) == S_IFBLK ? 0 : n->size,
                .blksize = PAGE, .blocks = n->fuse ? 0 : n->vol ? (n->nmapped + atomic_load(&n->nheld)) * (PAGE / 512) : TYPE(n) == S_IFBLK ? 0 : (n->ro ? UP(n->size, PAGE) / PAGE : TYPE(n) == S_IFREG ? n->nmapped : 0) * (PAGE / 512), .times = {a / 1000000000, a % 1000000000, n->mtime / 1000000000, n->mtime % 1000000000, c / 1000000000, c % 1000000000}};
}
static long stat_said(Stat *s, Node *n) /* the same, and what a server says is asked for if need be */
{
    const long r = n->fuse ? fuse_attrs(n) : 0;
    if (r) return r;
    stat_node(s, n);
    if (!n->fuse) return 0;
    uint64_t ino, nlink, blocks, blksize;
    fuse_stat(n, &ino, &nlink, &blocks, &blksize);
    s->ino = ino, s->nlink = (typeof(s->nlink))nlink, s->blocks = blocks, s->blksize = (typeof(s->blksize))blksize, s->times[4] = n->ctime / 1000000000, s->times[5] = n->ctime % 1000000000;
    return 0;
}
char *place_said(Place at, uint64_t *dev, uint64_t *ino)
{
    long err;
    Stat s;
    stat_node(&s, at.n), *dev = s.dev, *ino = s.ino;
    mutex_lock(&tree);
    char *t = said_of(at, &err);
    mutex_unlock(&tree);
    return t;
}
static long stat_out(uint64_t ust, Node *n, File *f)
{
    Stat s = {.dev = 2, .ino = (uint64_t)f >> 6, .nlink = 1, .mode = f && sock_is(f) ? S_IFSOCK | 0777 : S_IFIFO | 0600, .blksize = PAGE};
    const long r = n ? stat_said(&s, n) : 0;
    if (r) return r;
    if (!n && f && !sock_is(f)) s.mode = 0600; /* (what is of no kind) */
    return copy_out(ust, &s, sizeof s);
}
static long sys_fstat(Proc *p, uint64_t fd, uint64_t ust)
{
    File *f = fd_get(p, fd);
    if (!f) return -EBADF;
    long r = stat_out(ust, f->node, f);
    file_put(f);
    return r;
}
static long sys_stat(Proc *p, uint64_t dirfd, uint64_t upath, uint64_t ust, uint64_t flags)
{
    long err;
    char c;
    if (flags & ~(uint64_t)(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH | 0x800)) return -EINVAL;
    if ((flags & AT_EMPTY_PATH) && (!upath || (!copy_in(&c, upath, 1) && !c)) && (int)dirfd >= 0) return sys_fstat(p, dirfd, ust);
    Place n = resolve(p, dirfd, upath, !(flags & AT_SYMLINK_NOFOLLOW), nullptr, &err);
    if (!n.n) return err;
    err = stat_out(ust, n.n, nullptr);
    place_put(n);
    return err;
}
static long sys_statx(Proc *p, uint64_t dirfd, uint64_t upath, uint64_t flags, uint32_t want, uint64_t ubuf)
{
    if ((flags & ~(uint64_t)(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH | 0x800 | 0x6000)) || (flags & 0x6000) == 0x6000 || want >> 31) return -EINVAL;
    struct {
        uint32_t mask, blksize;
        uint64_t attributes;
        uint32_t nlink, uid, gid;
        uint16_t mode, pad;
        uint64_t ino, size, blocks, attributes_mask;
        struct {
            int64_t sec;
            uint32_t nsec, pad;
        } atime, btime, ctime, mtime;
        uint32_t rdev_major, rdev_minor, dev_major, dev_minor;
        uint64_t mount;
        uint32_t direct_memory, direct_offset;
        uint64_t spare[12];
    } x = {.mask = 0x7ff, .blksize = PAGE};
    static_assert(sizeof x == 256);
    Stat s;
    long err = 0;
    char c;
    File *f = (flags & AT_EMPTY_PATH) && (!upath || (!copy_in(&c, upath, 1) && !c)) ? fd_get(p, dirfd) : nullptr;
    Place at = f ? (f->node ? place_ref((Place){f->mount, f->node}) : nowhere) : resolve(p, dirfd, upath, !(flags & AT_SYMLINK_NOFOLLOW), nullptr, &err);
    Node *n = at.n;
    if (f && !n) s = (Stat){.dev = 2, .ino = (uint64_t)f >> 6, .nlink = 1, .mode = sock_is(f) ? S_IFSOCK | 0777 : 0600};
    if (f) file_put(f);
    if (!n && !f) return err ? err : -EBADF;
    if (n && (err = stat_said(&s, n))) return place_put(at), err;
    if (n && n->vol && TYPE(n) == S_IFREG) x.mask |= 0x2000, x.direct_memory = x.direct_offset = PAGE; /* what O_DIRECT has to be aligned to, to be that */
    if (at.m) x.mask |= 0x1000, x.mount = (uint64_t)at.m->id, x.attributes_mask = 0x2000, x.attributes = n == at.m->root ? 0x2000 : 0; /* the top of what is mounted */
    if (n) x.attributes |= n->marks & (MARK_FIXED | MARK_LONGER | MARK_NODUMP), x.attributes_mask |= MARK_FIXED | MARK_LONGER | MARK_NODUMP; /* (the same bits) */
    place_put(at);
    x.uid = s.uid, x.gid = s.gid, x.nlink = (uint32_t)s.nlink, x.mode = (uint16_t)s.mode, x.ino = s.ino, x.size = s.size, x.blocks = s.blocks;
    x.atime.sec = (int64_t)s.times[0], x.mtime.sec = (int64_t)s.times[2], x.ctime.sec = (int64_t)s.times[4];
    x.atime.nsec = (uint32_t)s.times[1], x.mtime.nsec = (uint32_t)s.times[3], x.ctime.nsec = (uint32_t)s.times[5];
    x.btime = x.mtime, x.mask &= ~0x800u; /* (when it was made nobody has noted) */
    x.rdev_major = (uint32_t)s.rdev >> 8 & 0xfff, x.rdev_minor = (uint32_t)((s.rdev & 0xff) | (s.rdev >> 12 & ~0xffull)), x.dev_minor = (uint32_t)s.dev;
    return copy_out(ubuf, &x, sizeof x);
}
static long sys_access(Proc *p, uint64_t dirfd, uint64_t upath, uint64_t mode, uint64_t flags)
{
    enum { EACCESS = 0x200 }; /* as the user it uses files as, not the real one */
    long err = -EBADF;
    if ((mode & ~7ull) || (flags & ~(uint64_t)(EACCESS | AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH))) return -EINVAL;
    Thread *t = this_thread();
    t->as_real = !(flags & EACCESS);
    Place n = (flags & AT_EMPTY_PATH) && is_empty(upath) ? place_of(p, dirfd) : resolve(p, dirfd, upath, !(flags & AT_SYMLINK_NOFOLLOW), nullptr, &err);
    if (n.n) {
        if (n.m) n.m->expires = false;
        err = (mode & 1) && TYPE(n.n) == S_IFREG && n.m && (n.m->flags & MOUNT_NOEXEC) ? -EACCES : n.n->fuse ? fuse_access(n.n, (uint32_t)mode) : node_may(n.n, (uint32_t)mode);
        if (!err && (mode & 2) && (TYPE(n.n) == S_IFREG || TYPE(n.n) == S_IFDIR)) err = mount_ro(n.m);
        place_put(n);
    }
    t->as_real = false;
    return err;
}
static long sys_getdents(Proc *p, uint64_t fd, uint64_t ubuf, uint64_t cap)
{
    struct [[gnu::packed]] {
        uint64_t ino, off;
        uint16_t reclen;
        uint8_t type;
        char name[NAME_MAX + 6];
    } d;
    File *f = fd_get(p, fd);
    if (!f) return -EBADF;
    Node *dir = f->node;
    long r = !dir || TYPE(dir) != S_IFDIR ? -ENOTDIR : !dir->nlink && dir->parent == nullptr && f->mount && f->mount->sb->root != dir ? -ENOENT : 0;
    uint64_t pos = 0;
    if (!r && dir->fuse) return r = f->ops == &path_ops ? -EBADF : fuse_list(f, ubuf, cap), file_put(f), r;
    mutex_lock(&f->lock);
    mutex_lock(&tree);
    if (!r && dir->made && !f->off) proc_fresh(dir, nullptr, 0);
    for (Ent *e = r ? nullptr : dir->ents; !r; f->off = d.off) { /* f->off: 0 and 1 are "." and "..", then the entries by their seq */
        Node *n = f->off == 0 ? dir : f->off == 1 ? (dir->parent ? dir->parent : dir) : nullptr;
        const char *name = "..";
        size_t len = f->off == 0 ? 1 : 2;
        if (!n) {
            while (e && e->seq < f->off) e = e->next;
            if (!e) break;
            n = e->node, name = e->name, len = e->len;
        }
        d.ino = n->ino, d.off = f->off < 2 ? f->off + 1 : e->seq + 1, d.reclen = (uint16_t)UP(19 + len + 1, 8), d.type = (uint8_t)(n->mode >> 12);
        memset(d.name, 0, sizeof d.name), memcpy(d.name, name, len);
        if (pos + d.reclen > cap) {
            if (!pos) r = -EINVAL;
            break;
        }
        if (copy_out(ubuf + pos, &d, d.reclen)) {
            r = -EFAULT;
            break;
        }
        pos += d.reclen;
    }
    mutex_unlock(&tree);
    mutex_unlock(&f->lock);
    if (!r && f->ops != &path_ops) been_read(f);
    file_put(f);
    return r ? r : (long)pos;
}

/* A new name in the tree for a new directory, pipe or empty file, a symbolic link (target non-null) or an existing node (hard link). */
static long make_in(Place at /* the references are taken */, const char *leaf, uint32_t mode, char *target, Node *existing, uint64_t rdev, Node **made /* or null: with a reference */)
{
    long err;
    Node *n = nullptr, *dir = at.n;
    if (dir->fuse) {
        if (!(err = fuse_make(at, leaf, mode, target, existing, rdev, made))) kfree(target);
        return place_put(at), err;
    }
    mutex_lock(&tree);
    if (!leaf[0] || dots(leaf) || find(dir, leaf))
        err = -EEXIST;
    else if (!dir->nlink)
        err = -ENOENT;
    else if (existing && !existing->nlink && !existing->linkable)
        err = -ENOENT; /* (it is open still, by a number in /proc) */
    else if (existing && (existing->vol != dir->vol || existing->dev != dir->dev))
        err = (err = can_change(at)) ? err : -EXDEV;
    else if (dir->made == CG_DIR && TYPE(&(Node){.mode = mode}) == S_IFDIR) {
        if (!(err = node_may(dir, 3)) && !(err = mount_ro(at.m)) && !(err = cgroup_mkdir(dir, leaf, mode & ~this_thread()->proc->umask))) inotify_tell(dir, IN_CREATE | IN_ISDIR, 0, leaf, strlen(leaf));
    } else if ((err = can_change(at)) || (err = node_may(dir, 3)) || (err = name_may(dir, leaf, existing ? 0 : mode))) {
    } else if (!(n = existing ? node_ref(existing) : node_in(dir, mode, rdev)))
        err = dir->vol ? -ENOSPC : -ENOMEM; /* (no number for it: ext4 has only so many) */
    else {
        if (target) {
            n->link = target, n->size = strlen(target);
            if (n->vol) mutex_lock(&n->vol->lock), log_target(n), mutex_unlock(&n->vol->lock);
        }
        if (!link(dir, leaf, n)) n->link = nullptr, err = -ENOMEM;
        else inotify_tell(dir, IN_CREATE | (TYPE(n) == S_IFDIR ? IN_ISDIR : 0), 0, leaf, strlen(leaf));
    }
    mutex_unlock(&tree);
    if (made && !err) *made = n;
    else if (n) node_put(n);
    place_put(at);
    return err;
}
static long sys_make(Proc *p, uint64_t dirfd, uint64_t upath, uint32_t mode, char *target, Node *existing, uint64_t rdev)
{
    char leaf[NAME_MAX + 1];
    long err;
    Place dir = resolve(p, dirfd, upath, true, leaf, &err);
    return dir.n ? make_in(dir, leaf, mode, target, existing, rdev, nullptr) : err;
}
long node_local(Proc *p, const char *path, bool make, Node **n)
{
    char leaf[NAME_MAX + 1];
    long err = 0;
    Place at = resolve_here(p, (uint64_t)AT_FDCWD, path, true, make ? leaf : nullptr, &err);
    if (!at.n) return err;
    if (make) return make_in(at, leaf, S_IFSOCK | 0777, nullptr, nullptr, 0, n);
    if ((err = node_may(at.n, 2))) return place_put(at), err;
    mount_put(at.m);
    return *n = at.n, 0;
}
static long sys_mknod(Proc *p, uint64_t dirfd, uint64_t upath, uint32_t mode, uint64_t rdev)
{
    if (!(mode & S_IFMT)) mode |= S_IFREG;
    uint32_t kind = mode & S_IFMT;
    bool dev = kind == S_IFCHR || kind == S_IFBLK;
    if (kind != S_IFREG && kind != S_IFIFO && kind != S_IFSOCK && !dev) return kind == S_IFDIR ? -EPERM : -EINVAL;
    if (dev && !can(CAP_MKNOD)) return -EPERM;
    return sys_make(p, dirfd, upath, kind | (mode & 07777), nullptr, nullptr, dev ? (uint32_t)rdev : 0);
}
static long sys_symlink(Proc *p, uint64_t utarget, uint64_t dirfd, uint64_t upath)
{
    char *path = kmalloc(PATH_MAX), *t = nullptr;
    long r = path ? copy_str(path, utarget, PATH_MAX) : -ENOMEM;
    if (r >= 0) r = !r ? -ENOENT : (t = kmalloc((size_t)r + 1)) ? 0 : -ENOMEM;
    if (!r) memcpy(t, path, strlen(path) + 1), r = sys_make(p, dirfd, upath, S_IFLNK | 0777, t, nullptr, 0);
    if (r) kfree(t);
    kfree(path);
    return r;
}
static long sys_link(Proc *p, uint64_t odirfd, uint64_t uold, uint64_t ndirfd, uint64_t unew, uint64_t flags)
{
    enum { FOLLOW = 0x400 };
    long err;
    if (flags & ~(uint64_t)(FOLLOW | AT_EMPTY_PATH)) return -EINVAL;
    Place at = (flags & AT_EMPTY_PATH) && is_empty(uold) ? (err = -EBADF, place_of(p, odirfd)) : resolve(p, odirfd, uold, flags & FOLLOW, nullptr, &err);
    Node *n = at.n;
    if (!n) return err;
    /* another's file gets no name from somebody who could not write it anyway, or who could run it as its owner for ever */
    bool ok = TYPE(n) != S_IFDIR && !(n->marks & (MARK_FIXED | MARK_LONGER)) && (node_mine(n) || (TYPE(n) == S_IFREG && !(n->mode & 04000) && (n->mode & 02010) != 02010 && !node_may(n, 6)));
    err = !ok ? -EPERM : sys_make(p, ndirfd, unew, 0, nullptr, n, 0);
    place_put(at);
    return err;
}
static long sys_unlink(Proc *p, uint64_t dirfd, uint64_t upath, uint64_t flags)
{
    char leaf[NAME_MAX + 1];
    long err;
    if (flags & ~(uint64_t)AT_REMOVEDIR) return -EINVAL;
    Place at = resolve(p, dirfd, upath, true, leaf, &err);
    Node *dir = at.n;
    if (!dir) return err;
    if (dir->fuse) return err = fuse_remove(at, leaf, flags & AT_REMOVEDIR), place_put(at), err;
    mutex_lock(&tree);
    Ent *e = ent_find(dir, leaf, strlen(leaf));
    Node *n = e ? e->node : nullptr;
    bool rmdir = flags & AT_REMOVEDIR, isdir = n && TYPE(n) == S_IFDIR;
    if (!leaf[0] || dots(leaf))
        err = rmdir ? -EINVAL : -EISDIR;
    else if (!n)
        err = -ENOENT;
    else if ((err = fs_may_remove(dir, n))) {
    } else if (rmdir != isdir)
        err = rmdir ? -ENOTDIR : -EISDIR;
    else if (n->made == CG_DIR) {
        if (!(err = mount_ro(at.m)) && !(err = mounts_off(n)) && !(err = cgroup_rmdir(n))) inotify_tell(dir, IN_DELETE | IN_ISDIR, 0, leaf, strlen(leaf)), ent_remove(dir, e);
    } else if (n->ents && !n->mounted)
        err = -ENOTEMPTY;
    else if (!(err = can_change(at)) && !(err = mounts_off(n)) && !(err = n->ents ? -ENOTEMPTY : 0)) {
        if (!isdir) inotify_tell(n, IN_ATTRIB, 0, nullptr, 0);
        ent_remove(dir, e), inotify_tell(dir, IN_DELETE | (isdir ? IN_ISDIR : 0), 0, leaf, strlen(leaf));
    }
    mutex_unlock(&tree);
    place_put(at);
    return err;
}
static long sys_rename(Proc *p, uint64_t odirfd, uint64_t uold, uint64_t ndirfd, uint64_t unew, uint64_t flags)
{
    char oleaf[NAME_MAX + 1], nleaf[NAME_MAX + 1];
    long err;
    if ((flags & ~3ull) || flags == 3) return -EINVAL;
    const bool swap = flags & 2; /* RENAME_EXCHANGE: each gets the other's name */
    Place oat = resolve(p, odirfd, uold, true, oleaf, &err), nat = oat.n ? resolve(p, ndirfd, unew, true, nleaf, &err) : nowhere;
    Node *od = oat.n, *nd = nat.n;
    if (!nd) return place_put(oat), err;
    if (od->fuse || nd->fuse) return err = fuse_rename(oat, oleaf, nat, nleaf, (uint32_t)flags), place_put(oat), place_put(nat), err;
    Ent *e = ent_new(nleaf, strlen(nleaf)), *back = swap ? ent_new(oleaf, strlen(oleaf)) : nullptr;
    mutex_lock(&tree);
    /* A file on a disk that takes another's place is how programs replace one safely, and many forget to sync it first:
       its contents go to the disk before the name does, so that a crash leaves the one or the other. */
    Node *first = nd->vol && find(nd, nleaf) ? find(od, oleaf) : nullptr;
    if (first && first->vol && TYPE(first) == S_IFREG) {
        node_ref(first);
        mutex_unlock(&tree);
        rw_lock(&first->lock, true);
        file_flush(first, false);
        rw_unlock(&first->lock);
        node_put(first);
        mutex_lock(&tree);
    }
    Ent *op = ent_find(od, oleaf, strlen(oleaf)), *np = ent_find(nd, nleaf, strlen(nleaf));
    if (np && np == op && od->vol && od->vol->fat && strcmp(oleaf, nleaf)) np = nullptr; /* "a" is to be "A" */
    Node *n = op ? op->node : nullptr, *over = np ? np->node : nullptr;
    bool ndir = n && TYPE(n) == S_IFDIR, odir = over && TYPE(over) == S_IFDIR;
    err = !e || (swap && !back) ? -ENOMEM : !oleaf[0] || !nleaf[0] || dots(oleaf) || dots(nleaf) ? -EINVAL : !n || !nd->nlink || (swap && !over) ? -ENOENT : 0;
    if (!err) err = fs_may_remove(od, n);
    if (!err) err = over ? fs_may_remove(nd, over) : node_may(nd, 3);
    if (!err && ndir && od != nd) err = node_may(n, 2); /* its ".." is another */
    if (!err) err = oat.m != nat.m ? -EXDEV : can_change(nat);
    if (!err && !np) err = name_may(nd, nleaf, S_IFREG);
    for (Node *a = nd; !err && a; a = a->parent)
        if (a == n) err = -EINVAL; /* a directory into itself */
    for (Node *a = od; swap && !err && a; a = a->parent)
        if (a == over) err = -EINVAL;
    if (!err && swap && odir && od != nd) err = node_may(over, 2);
    if (!err && over && over != n && !swap) err = flags & 1 ? -EEXIST : odir != ndir ? (odir ? -EISDIR : -ENOTDIR) : over->ents ? -ENOTEMPTY : 0;
    if (!err && over != n && !(err = mounts_off(n)) && over) err = mounts_off(over);
    if (!err && over != n) {
        node_ref(n);
        if (swap) node_ref(over);
        if (over) ent_remove(nd, np);
        ent_remove(od, op);
        ent_attach(nd, e, n), e = nullptr;
        if (swap) ent_attach(od, back, over), back = nullptr, node_put(over);
        static uint32_t cookie; /* (tree) */
        uint32_t dir = ndir ? IN_ISDIR : 0;
        cookie++;
        inotify_tell(od, IN_MOVED_FROM | dir | (od == nd ? IN_RENAMED : 0), cookie, oleaf, strlen(oleaf)), inotify_tell(nd, IN_MOVED_TO | dir, cookie, nleaf, strlen(nleaf)), inotify_tell(n, IN_MOVE_SELF, 0, nullptr, 0);
        node_put(n);
    }
    mutex_unlock(&tree);
    kfree(e), kfree(back);
    place_put(oat), place_put(nat);
    return err;
}
static long sys_readlink(Proc *p, uint64_t dirfd, uint64_t upath, uint64_t ubuf, uint64_t cap)
{
    long err = -ENOENT;
    Place at = is_empty(upath) && (int)dirfd != AT_FDCWD ? place_of(p, dirfd) : resolve(p, dirfd, upath, false, nullptr, &err);
    Node *n = at.n;
    if (!n) return err;
    if (TYPE(n) != S_IFLNK || !cap) return place_put(at), -EINVAL;
    size_t c = 0;
    char *mine;
    mutex_lock(&tree);
    const char *s = points_to(n, &c, &mine, &err);
    mutex_unlock(&tree);
    c = MIN(cap, c);
    if (s) err = copy_out(ubuf, s, c) ? -EFAULT : (long)c;
    kfree(mine), place_put(at);
    return err;
}
static long sys_chdir(Proc *p, Place n /* the references are taken */, bool root)
{
    long err = TYPE(n.n) != S_IFDIR ? -ENOTDIR : node_may(n.n, 1) ? -EACCES : root && !can_here(CAP_SYS_CHROOT) ? -EPERM : 0;
    if (err) return place_put(n), err;
    mutex_lock(&tree);
    uint64_t f = spin_lock(&p->sig);
    Place *at = root ? &p->root : &p->cwd, old = *at;
    *at = n;
    spin_unlock(&p->sig, f);
    mutex_unlock(&tree);
    place_put(old);
    return 0;
}
static long sys_getcwd(Proc *p, uint64_t ubuf, uint64_t cap)
{
    long r;
    Place cwd = proc_cwd(p);
    mutex_lock(&tree);
    char *s = spell(cwd, nullptr, &r);
    mutex_unlock(&tree);
    place_put(cwd);
    if (!s) return r;
    size_t l = strlen(s) + 1;
    r = l > cap ? -ERANGE : copy_out(ubuf, s, l) ? -EFAULT : (long)l;
    kfree(s);
    return r;
}
static long seal(Node *n, uint64_t add)
{
    if (add & ~31ull) return -EINVAL;
    rw_lock(&n->lock, true);
    long r = n->seals & 1 ? -EPERM : 0;
    if (!r && (add & 8) && atomic_load(&n->mapped)) /* somebody could write to it still */
        for (uint64_t i = 0; i < n->npages && !r; i++)
            if (n->pages[i] && !page_alone(n->pages[i])) r = -EBUSY;
    if (!r) n->seals |= (uint8_t)add;
    rw_unlock(&n->lock);
    return r;
}
long node_punch(File *, Node *n, uint64_t off, uint64_t end) /* nothing is there any more: a hole */
{
    long r = 0;
    end = MIN(end, UP(n->size, PAGE));
    if (off >= end) return 0;
    if (n->seals & 24) return -EPERM;
    if (n->vol) return r = file_punch(n, off, end), image_stale(n), r;
    rw_lock(&n->lock, true);
    r = own(n);
    for (uint64_t at = off, c; !r && at < end && at / PAGE < n->npages; at += c) {
        uint64_t *pg = &n->pages[at / PAGE];
        c = MIN(end - at, PAGE - at % PAGE);
        if (*pg && c == PAGE && page_alone(*pg)) lose_page(n, pg);
        else if (*pg) memset((char *)P2V(*pg) + at % PAGE, 0, c); /* (who has it mapped sees that) */
    }
    if (!r) n->mtime = wall_ns();
    rw_unlock(&n->lock);
    return r;
}
/* FIEMAP: where a file is on its disk, once all of it is */
static long fiemap(Node *n, uint64_t arg)
{
    struct { uint64_t start, length; uint32_t flags, mapped, count, zero; } h;
    typedef struct { uint64_t at, disk, length, zero[2]; uint32_t flags, more[3]; } Extent;
    static_assert(sizeof h == 32 && sizeof(Extent) == 56);
    enum { SYNC = 1, LAST = 1 };
    if (copy_in(&h, arg, sizeof h)) return -EFAULT;
    if (h.flags & ~(uint32_t)SYNC) return h.flags &= ~(uint32_t)SYNC, copy_out(arg, &h, sizeof h) ? -EFAULT : -EBADR;
    if (!h.length) return -EINVAL;
    h.mapped = 0;
    long r = 0;
    if (n->vol) {
        rw_lock(&n->lock, true), r = file_flush(n, false), rw_unlock(&n->lock);
        if (r) return r;
        const uint64_t end = h.length > ~0ull - h.start ? ~0ull : h.start + h.length;
        Extent e = {};
        for (uint64_t at = h.start / PAGE, run, disk, had = 0; !r; at += run) {
            rw_lock(&n->lock, false);
            const uint64_t size = UP(n->size, PAGE) / PAGE;
            while (at < size && !(disk = map_find(n, at, &run))) at += run;
            rw_unlock(&n->lock);
            const bool more = at < size;
            if (had && (h.mapped <= h.count || !h.count)) {
                e.flags = more ? 0 : LAST;
                if (h.count && copy_out(arg + sizeof h + (uint64_t)(h.mapped - 1) * sizeof e, &e, sizeof e)) r = -EFAULT;
            }
            if (!more || at * PAGE >= end || (h.count && h.mapped == h.count)) break;
            run = MIN(run, size - at), had = 1, h.mapped++;
            e = (Extent){.at = at * PAGE, .disk = disk * PAGE, .length = run * PAGE};
        }
    }
    return r ? r : copy_out(arg, &h, sizeof h) ? -EFAULT : 0;
}
static long marks_set(File *f, uint32_t want) /* chattr. The first two are for who may always (CAP_LINUX_IMMUTABLE) */
{
    Node *n = f->node;
    long r = !node_mine(n) ? -EPERM : want & ~(uint32_t)MARKS ? -EOPNOTSUPP : mount_ro(f->mount);
    if (!r && ((want ^ n->marks) & (MARK_FIXED | MARK_LONGER)) && !can(CAP_LINUX_IMMUTABLE)) r = -EPERM;
    if (r || want == n->marks) return r;
    if (n->vol) {
        rw_lock(&n->lock, true), r = TYPE(n) == S_IFREG ? file_flush(n, false) : 0, rw_unlock(&n->lock);
        if (!r) mutex_lock(&n->vol->lock), n->marks = want, log_marks(n), mutex_unlock(&n->vol->lock);
    } else
        n->marks = want;
    if (!r) told(n), inotify_did(n, IN_ATTRIB);
    return r;
}
static long node_ioctl(File *f, uint32_t what, uint64_t arg) /* of any file or directory; -ENOTTY: it is none of these */
{
    Node *n = f->node;
    const uint32_t always = n && n->vol && !strcmp(n->vol->type, "ext4") ? 0x80000 : 0; /* its blocks are told of in runs: what every file of an ext4 has here */
    uint32_t flags;
    struct { uint32_t flags, unit, count, project, more, zero[2]; } x = {};
    const bool disk = n && n->vol && !n->vol->fat && (TYPE(n) == S_IFREG || TYPE(n) == S_IFDIR);
    const bool plain = n && !n->made && !n->fuse && (TYPE(n) == S_IFREG || TYPE(n) == S_IFDIR) && !(n->vol && n->vol->fat) && f->ops != &path_ops;
    if (plain) switch (what) {
    case 0x80086601: return flags = n->marks | always, copy_out(arg, &flags, 4) ? -EFAULT : 0; /* FS_IOC_GETFLAGS */
    case 0x40086602: /* FS_IOC_SETFLAGS */
        return copy_in(&flags, arg, 4) ? -EFAULT : marks_set(f, flags & ~always);
    case 0x801c581f: /* FS_IOC_FSGETXATTR: the same with other bits */
        x.flags = (n->marks & MARK_FIXED ? 8 : 0) | (n->marks & MARK_LONGER ? 16 : 0) | (n->marks & MARK_NOATIME ? 64 : 0) | (n->marks & MARK_NODUMP ? 128 : 0);
        return copy_out(arg, &x, sizeof x) ? -EFAULT : 0;
    case 0x401c5820: /* FS_IOC_FSSETXATTR */
        if (copy_in(&x, arg, sizeof x)) return -EFAULT;
        if (x.unit || x.project || x.more) return -EINVAL;
        return marks_set(f, (x.flags & 8 ? MARK_FIXED : 0) | (x.flags & 16 ? MARK_LONGER : 0) | (x.flags & 64 ? MARK_NOATIME : 0) | (x.flags & 128 ? MARK_NODUMP : 0) | (x.flags & ~(8u | 16 | 64 | 128) ? ~0u : 0));
    }
    if (!disk || f->ops == &path_ops) return what == 0x40049409 && n && f->ops == &reg_ops ? -EOPNOTSUPP : -ENOTTY;
    switch (what) {
    case 0xc0185879: return fitrim(n->vol, arg);
    case 0x40086610: { /* EXT4_IOC_RESIZE_FS: resize2fs, of what is mounted */
        uint64_t to;
        if (!n->vol->p) return -ENOTTY;
        return !can(CAP_SYS_RESOURCE) ? -EPERM : mount_ro(f->mount) ? -EROFS : copy_in(&to, arg, 8) ? -EFAULT : vol_grow(n->vol, to);
    }
    case 0xc020660b: return TYPE(n) == S_IFREG ? fiemap(n, arg) : -EOPNOTSUPP;
    case 0x40049409: case 0x4020940d: return -EOPNOTSUPP; /* FICLONE, FICLONERANGE: no two files share blocks here */
    }
    return -ENOTTY;
}
/* fallocate: room for all of that, so that nothing written there fails for want of it; or zeroes there */
static long sys_fallocate(Proc *p, uint64_t fd, uint64_t mode, uint64_t off, uint64_t len)
{
    enum { KEEP = 1, PUNCH = 2, ZERO = 16 };
    if ((int64_t)off < 0 || (int64_t)len <= 0) return -EINVAL;
    if ((mode & ~(uint64_t)(KEEP | PUNCH | ZERO)) || (mode & (PUNCH | ZERO)) == (PUNCH | ZERO) || ((mode & PUNCH) && !(mode & KEEP))) return -EOPNOTSUPP;
    File *f = fd_get(p, fd);
    if (!f) return -EBADF;
    Node *n = f->node;
    uint64_t end = off + len, grown;
    long r = !(f->flags & O_ACCMODE) || f->ops == &path_ops ? -EBADF : !n ? -ESPIPE : TYPE(n) == S_IFIFO ? -ESPIPE : TYPE(n) == S_IFDIR ? -EISDIR : f->ops != &reg_ops || n->made ? -ENODEV : end > FILE_MAX ? -EFBIG : 0;
    const bool over = mode & (PUNCH | ZERO);
    if (!r && n->fuse) return r = !(mode & KEEP) && end > n->size && (r = within(end, &(uint64_t){1})) ? r : fuse_allocate(f, (uint32_t)mode, off, len), file_put(f), r;
    if (!r && n->vol && n->vol->fat) r = over ? -EOPNOTSUPP : end > n->vol->most ? -EFBIG : (off = MIN(off, n->size), 0); /* (no holes) */
    if (!r && (n->marks & MARK_FIXED || (n->marks & MARK_LONGER && over))) r = -EPERM;
    if (!r && n->swapped) r = -ETXTBSY;
    if (!r && (n->seals & 24) && over) r = -EPERM;
    if (!r && (n->seals & 4) && !(mode & KEEP) && end > n->size) r = -EPERM;
    if (!r && !(mode & KEEP) && end > n->size && !(r = within(off, &len)) && off + len < end) r = -EFBIG;
    if (!r && n->vol) {
        if ((mode & KEEP) && end > n->size && !(mode & PUNCH)) r = -EOPNOTSUPP; /* (no room is kept after a file's end) */
        if (!r && (mode & PUNCH)) r = node_punch(f, n, off, end);
        else if (!r) r = file_fill(n, off, end, over);
        image_stale(n);
    } else if (!r && (mode & PUNCH)) {
        r = node_punch(f, n, off, end);
    } else if (!r) {
        rw_lock(&n->lock, true);
        grown = mode & KEEP ? n->size : MAX(n->size, end);
        r = own(n);
        if (!r) r = grow(n, UP(end, PAGE) / PAGE);
        for (uint64_t at = off, c; !r && at < end && at / PAGE < n->npages; at += c) {
            uint64_t *pg = &n->pages[at / PAGE];
            c = MIN(end - at, PAGE - at % PAGE);
            if (*pg && over) memset((char *)P2V(*pg) + at % PAGE, 0, c);
            else if (!*pg && !own_page(n, pg)) r = -ENOSPC;
        }
        if (!r) n->size = grown;
        if (!r) n->mtime = wall_ns();
        rw_unlock(&n->lock);
    }
    if (!r) inotify_did(n, IN_MODIFY);
    file_put(f);
    return r;
}
static long sys_fcntl(Proc *p, uint64_t fd, uint64_t cmd, uint64_t arg)
{
    Files *fs = p->files;
    File *f = fd_get(p, fd);
    if (!f) return -EBADF;
    long r = 0;
    uint64_t fl;
    switch (cmd) {
    case 0:    /* F_DUPFD */
    case 1030: /* and with close-on-exec */
        if (arg >= fd_limit()) {
            r = -EINVAL;
            break;
        }
        if ((r = fd_put(fs, f, arg, -1, cmd == 1030)) >= 0) return r; /* the table has our reference now */
        break;
    case 1: /* F_GETFD */
    case 2: /* F_SETFD */
        fl = spin_lock(&fs->lock);
        if (cmd == 1)
            r = fs->cloexec[fd / 64] >> fd % 64 & 1;
        else
            fs->cloexec[fd / 64] = (fs->cloexec[fd / 64] & ~(1ull << fd % 64)) | (arg & 1) << fd % 64;
        spin_unlock(&fs->lock, fl);
        break;
    case 3: r = f->flags; break; /* F_GETFL */
    case 4:
        if ((f->flags & ~arg & O_APPEND) && f->node && f->node->marks & MARK_LONGER) {
            r = -EPERM;
            break;
        }
        f->flags = (f->flags & ~(uint32_t)(O_APPEND | O_NONBLOCK | O_DIRECT)) | (arg & (O_APPEND | O_NONBLOCK | O_DIRECT));
        if ((arg ^ f->flags) & O_ASYNC) r = sigio_on(f, (int)fd, arg & O_ASYNC);
        break;
    case 8: case 9: case 10: case 11: case 15: case 16: r = f->ops == &path_ops ? -EBADF : sigio_fcntl(f, (int)fd, cmd, arg); break;
    case 5: case 6: case 7: case 36: case 37: case 38: r = locks_fcntl(p, f, fd, cmd, arg); break;
    case 1024: r = f->ops == &path_ops ? -EBADF : lease_set(f, (int)fd, (uint32_t)arg); break;
    case 1025: r = f->ops == &path_ops ? -EBADF : lease_get(f); break;
    case 1026: r = f->ops == &path_ops ? -EBADF : dnotify(f, (int)fd, (uint32_t)arg); break;
    case 1031: r = pipe_size(f, MAX(arg, 1ul)); break;
    case 1032: r = pipe_size(f, 0); break;
    case 1033: r = !f->node || !f->node->memfd ? -EINVAL : !(f->flags & O_ACCMODE) ? -EPERM : seal(f->node, arg); break;
    case 1034: r = !f->node || !f->node->memfd ? -EINVAL : f->node->seals; break;
    default: r = -EINVAL;
    }
    file_put(f);
    return r;
}
static long sys_close_range(Proc *p, uint64_t from, uint64_t to, uint64_t flags)
{
    enum { UNSHARE = 2, CLOEXEC = 4 };
    from = (uint32_t)from, to = (uint32_t)to;
    if ((flags & ~(uint64_t)(UNSHARE | CLOEXEC)) || from > to) return -EINVAL;
    long r = flags & UNSHARE ? files_own(p) : 0;
    Files *fs = p->files;
    for (uint64_t i = from; !r && i <= to && i < fs->n; i++) {
        if (!(flags & CLOEXEC)) {
            fd_close(fs, i);
            continue;
        }
        uint64_t f = spin_lock(&fs->lock);
        fs->cloexec[i / 64] |= 1ull << i % 64;
        spin_unlock(&fs->lock, f);
    }
    return r;
}
static long sys_dup(Proc *p, uint64_t old, uint64_t new, uint64_t flags, bool dup3)
{
    if (dup3 && (old == new || (flags & ~(uint64_t)O_CLOEXEC))) return -EINVAL;
    File *f = fd_get(p, old);
    if (!f) return -EBADF;
    if (old == new) return file_put(f), (long)old;
    long r = fd_put(p->files, f, 0, (long)MIN(new, FD_MAX), flags & O_CLOEXEC);
    if (r < 0) file_put(f);
    return r;
}
static long sys_truncate(Proc *p, uint64_t fd, uint64_t upath, uint64_t size)
{
    long err = 0;
    File *f = upath ? nullptr : fd_get(p, fd);
    Place at = upath ? resolve(p, (uint64_t)AT_FDCWD, upath, true, nullptr, &err) : f && f->node ? place_ref((Place){f->mount, f->node}) : nowhere;
    Node *n = at.n;
    bool writable = !f || (f->flags & O_ACCMODE);
    if (f) file_put(f);
    if (!n) return err ? err : f ? -EINVAL : -EBADF;
    if (!writable) err = -EINVAL;
    else if ((int64_t)size < 0) err = -EINVAL;
    else if (size > n->size && size > p->lim[1][0]) err = within(size, &(uint64_t){1});
    else if (n->seals && (size < n->size ? n->seals & 2 : size > n->size && (n->seals & 4))) err = -EPERM;
    else if (!upath || (!(err = node_may(n, 2)) && !(err = mount_ro(at.m)))) err = lease_break(n, true, true), err = err ? err : (ids_off(n), node_truncate(n, size)), inotify_did(n, IN_MODIFY);
    place_put(at);
    return err;
}
static long new_owner(Node *n, uint32_t uid, uint32_t gid) /* ~0: as it is */
{
    const UserNs *u = user_here();
    bool mine = my_uid() == n->uid, any = can_over(n, CAP_CHOWN);
    if ((uid != ~0u && (uid = id_in(u, 0, uid)) == ~0u) || (gid != ~0u && (gid = id_in(u, 1, gid)) == ~0u)) return -EINVAL;
    if (n->made && !(n->made >= CG_DIR && n->made <= CG_KILL)) return -EPERM;
    if (uid != ~0u && !any && !(mine && uid == n->uid)) return -EPERM;
    if (gid != ~0u && !any && !(mine && (gid == n->gid || in_group(gid)))) return -EPERM;
    if (uid != ~0u) n->uid = uid;
    if (gid != ~0u) n->gid = gid;
    if (n->attrs && TYPE(n) != S_IFDIR) attr_powers_off(n);
    if (TYPE(n) != S_IFDIR) n->mode &= ~(04000 | (n->mode & 010 ? 02000u : 0u)); /* it does not run as somebody it was not made for */
    return 0;
}
/* What only changes a node's attributes: chmod, chown, utimensat. */
static long sys_attr(Proc *p, uint64_t fd, uint64_t dirfd, uint64_t upath, bool follow, const uint32_t *mode, const uint32_t *own, const uint64_t t[4] /* access and modification, or null: they are not to change */, bool empty /* the file may be only a place (O_PATH) */)
{
    long err = 0;
    File *f = upath ? nullptr : fd_get(p, fd);
    if (f && f->ops == &path_ops && !empty) return file_put(f), -EBADF;
    Place at = upath ? resolve(p, dirfd, upath, follow, nullptr, &err) : f && f->node ? place_ref((Place){f->mount, f->node}) : nowhere;
    Node *n = at.n;
    if (f) file_put(f);
    if (!n) return err ? err : f && !upath ? 0 /* a socket */ : -EBADF;
    if ((err = mount_ro(at.m))) {}
    else if (n->fuse) {
        if (!(err = fuse_change(n, mode, own, t))) inotify_did(n, IN_ATTRIB);
        return place_put(at), err;
    }
    else if (n->marks & MARK_FIXED || (n->marks & MARK_LONGER && (mode || own || !t || t[1] != 0x3fffffff || t[3] != 0x3fffffff))) err = -EPERM;
    else if (mode) err = TYPE(n) == S_IFLNK ? -EOPNOTSUPP /* a link has none of its own */ : (n->made && !(n->made >= CG_DIR && n->made <= CG_KILL)) || !node_mine(n) ? -EPERM : 0;
    else if (t && !node_mine(n)) err = t[1] != 0x3fffffff || t[3] != 0x3fffffff ? -EPERM : node_may(n, 2);
    const FatOptions *fat = n->vol && n->vol->fat ? &n->vol->says : nullptr;
    if (fat && mode && !err) { /* there is only "not to be written to", for all alike. What cannot be is not done, and that is no error, as on Linux */
        const uint32_t all = 0777 & ~(TYPE(n) == S_IFDIR ? fat->dmask : fat->fmask), is = *mode & all;
        if ((is & 0555) == (all & 0555) && ((is & 0222) == (all & 0222) || (TYPE(n) != S_IFDIR && !(is & 0222)))) n->mode = (n->mode & S_IFMT) | is;
    } else if (fat && own && !err) {
        if ((own[0] != ~0u && own[0] != fat->uid) || (own[1] != ~0u && own[1] != fat->gid)) err = fat->quiet ? 0 : -EPERM;
    } else if (mode && !err) n->mode = (n->mode & S_IFMT) | (*mode & (!(*mode & 02000) || in_group(n->gid) || can_over(n, CAP_FSETID) ? 07777 : 05777)), acl_chmod(n);
    if (own && !err && !fat) err = new_owner(n, own[0], own[1]);
    if (t && !err && t[1] != 0x3ffffffe) n->atime = t[1] == 0x3fffffff ? wall_ns() : t[0] * 1000000000 + t[1];
    if (t && !err && t[3] != 0x3ffffffe /* leave it */) n->mtime = t[3] == 0x3fffffff ? wall_ns() : t[2] * 1000000000 + t[3];
    if (!err) told(n), inotify_did(n, IN_ATTRIB);
    place_put(at);
    return err;
}
/* utimensat and those before it: 132 utime (seconds), 235 utimes and 261 futimesat (and microseconds) */
static long sys_utimes(Proc *p, uint64_t nr, uint64_t dirfd, uint64_t upath, uint64_t utimes, uint64_t flags)
{
    uint64_t t[4] = {0, 0x3fffffff, 0, 0x3fffffff}; /* now, if nothing is said */
    if ((flags & ~(uint64_t)(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) || (!upath && flags)) return -EINVAL;
    if (utimes && copy_in(t, utimes, nr == 132 ? 16 : 32)) return -EFAULT;
    if (utimes && nr == 132) t[2] = t[1], t[1] = t[3] = 0;
    for (int i = 1; utimes && i < 4; i += 2) {
        if (nr == 280 ? t[i] >= 1000000000 && t[i] != 0x3fffffff && t[i] != 0x3ffffffe : t[i] >= 1000000) return -EINVAL;
        if (nr != 280) t[i] *= 1000;
    }
    if (nr == 280 && t[1] == 0x3ffffffe && t[3] == 0x3ffffffe) return 0;
    if (upath && (flags & AT_EMPTY_PATH) && is_empty(upath)) upath = 0;
    if (!upath && (int)dirfd == AT_FDCWD) return -EFAULT;
    return sys_attr(p, dirfd, dirfd, upath, !(flags & AT_SYMLINK_NOFOLLOW), nullptr, nullptr, t, true);
}
static long sys_statfs(Place at /* n: null, or the references are taken */, uint64_t ubuf)
{
    Vol *v = at.n ? at.n->vol : nullptr;
    uint64_t size, how = 0x20 | (at.m ? (at.m->flags & 15) | (at.m->sb->ro ? 1 : 0) | (at.m->flags & (MOUNT_NOATIME | MOUNT_NODIRATIME)) | (at.m->flags & (MOUNT_NOATIME | MOUNT_STRICTATIME) ? 0 : 0x1000) | (at.m->flags & MOUNT_NOLINKS ? 0x2000 : 0) : 0), left = pmm_free_bytes() / PAGE;
    uint32_t magic = mount_magic(at.m, &size);
    if (at.n && at.n->fuse) {
        uint64_t s[15] = {[10] = how};
        const long r = fuse_statfs(at.n, s);
        return place_put(at), r ? r : copy_out(ubuf, s, 120);
    }
    const uint64_t used = at.m && at.m->sb->room ? (uint64_t)atomic_load(&at.m->sb->room->used) : 0;
    place_put(at);
    if (v) {
        long free = atomic_load(&v->nfree) - atomic_load(&v->promised), files = free - (long)v->margin;
        uint64_t f = (uint64_t)MAX(free, 0), av = (uint64_t)MAX(files, 0);
        return copy_out(ubuf, (uint64_t[15]){v->still ? 0x73717368 : v->fat ? (v->most == 0xffffffff ? 0x4d44 : 0x2011bab0) : strcmp(v->type, "ext4") ? 0x316c6f76 : 0xef53, PAGE, v->nblocks, f, av, 1 << 30, 1 << 30, v->dev, v->fat ? 6 * NAME_MAX : NAME_MAX /* as Linux says there */, PAGE, how}, 120);
    }
    if (magic != 0x01021994) return copy_out(ubuf, (uint64_t[15]){magic, PAGE, [8] = NAME_MAX, PAGE, how}, 120);
    size = size ? size / PAGE : pmm_total_bytes() / PAGE;
    if (used) left = MIN(left, size - MIN(used - 1, size));
    return copy_out(ubuf, (uint64_t[15]){magic, PAGE, size, MIN(left, size), MIN(left, size), 1 << 20, 1 << 20, 0, NAME_MAX, PAGE, how}, 120);
}

/* Attributes with names (attr.c). nr: 188 to 199, set, get, list and remove, each for a path, a link and a file. */
static long sys_xattr(Proc *p, uint64_t nr, const uint64_t a[6])
{
    long err = -EBADF;
    uint64_t kind = (nr - 188) / 3, by = (nr - 188) % 3;
    Place at = by == 2 ? place_of(p, a[0]) : resolve(p, (uint64_t)AT_FDCWD, a[0], by == 0, nullptr, &err);
    Node *n = at.n;
    if (!n) return err;
    bool change = kind == 0 || kind == 3;
    err = change ? mount_ro(at.m) : 0;
    if (!err && change && n->vol && atomic_load(&n->vol->failed)) err = -EIO;
    if (!err && kind != 2 && n->vol && n->vol->fat) err = -EOPNOTSUPP;
    if (!err && change && n->marks & (MARK_FIXED | MARK_LONGER)) err = -EPERM;
    if (!err) err = n->fuse ? fuse_xattr(n, (int)kind, a) : kind == 0 ? attr_set(n, a[1], a[2], a[3], a[4]) : kind == 1 ? attr_read(n, a[1], a[2], a[3]) : kind == 2 ? attr_list(n, a[1], a[2]) : attr_remove(n, a[1]);
    if (!err && change) inotify_did(n, IN_ATTRIB);
    place_put(at);
    return err;
}
/* What is only advice, or not to be had here. */
long fs_rw(Proc *p, uint64_t fd, uint64_t buf, uint64_t n, bool write, uint64_t off, bool many)
{
    File *f = fd_get(p, fd); /* (what has no place in it takes no notice of one) */
    const bool at = f && f->ops->seek;
    if (f) file_put(f);
    return many ? rwv(p, fd, buf, n, write, at ? &off : nullptr) : rw(p, fd, buf, n, write, at ? &off : nullptr);
}
static long sys_hint(Proc *p, uint64_t nr, uint64_t fd, uint64_t flags)
{
    File *f = fd_get(p, fd);
    if (!f) return -EBADF;
    long r = !f->node || TYPE(f->node) == S_IFIFO || (nr == 277 && TYPE(f->node) == S_IFCHR) ? -ESPIPE : f->ops == &path_ops ? -EBADF : nr == 187 && f->ops != &reg_ops ? -EINVAL : nr == 277 && flags ? node_sync(f->node) : 0;
    file_put(f);
    return r;
}

/* poll(2)'s loop over what the caller asked about: how many are ready, once any is or the time has come. */
typedef struct {
    int32_t fd;
    uint16_t events, revents;
} PollFd;
static long poll_wait_for(Proc *p, PollFd *fds, uint64_t n, uint64_t deadline /* 0: for ever; 1: not at all */)
{
    for (;;) {
        uint64_t gen = poll_begin();
        long ready = 0;
        for (uint64_t i = 0; i < n; i++) {
            File *f = fds[i].fd < 0 ? nullptr : fd_get(p, (uint64_t)fds[i].fd);
            uint32_t stamp[2], m = f ? poll_bits(f, stamp) : fds[i].fd < 0 ? 0 : POLLNVAL;
            if (f) file_put(f);
            ready += (fds[i].revents = (uint16_t)(m & (fds[i].events | POLLERR | POLLHUP | POLLNVAL))) != 0;
        }
        if (ready || deadline == 1) return ready;
        int why = poll_sleep(gen, deadline);
        if (why == INTERRUPTED) this_thread()->due = deadline;
        if (why != WOKEN) return why == TIMEDOUT ? 0 : -EINTR;
    }
}
/* poll and ppoll: uts a timespec or null (ms then counts, negative for ever); umask: signals blocked meanwhile */
static long sys_poll(Proc *p, uint64_t ufds, uint64_t n, long ms, uint64_t uts, uint64_t umask, uint64_t masksize)
{
    Thread *t = this_thread();
    uint64_t ts[2], deadline = ms < 0 ? 0 : poll_deadline((uint64_t)ms * 1000000);
    if (n > FD_MAX) return -EINVAL;
    if (uts && copy_in(ts, uts, 16)) return -EFAULT;
    if (uts && (ts[0] >> 63 || ts[1] >= 1000000000)) return -EINVAL;
    if (uts) deadline = poll_deadline(ts[0] * 1000000000 + ts[1]);
    if (deadline > 1) deadline = call_due(deadline);
    PollFd *fds = kmalloc(n * sizeof *fds + 8);
    long r = !fds ? -ENOMEM : copy_in(fds, ufds, n * sizeof *fds);
    if (!r) r = sig_mask_swap(t, umask, masksize);
    if (!r) {
        r = poll_wait_for(p, fds, n, deadline);
        sig_mask_back(t, r == -EINTR);
        if (r >= 0 && copy_out(ufds, fds, n * sizeof *fds)) r = -EFAULT;
    }
    kfree(fds);
    return r;
}
/* select and pselect6, by way of poll: three sets of bits in, the same three out with only the ready ones left */
static long sys_select(Proc *p, uint64_t n, const uint64_t uset[3], uint64_t deadline, uint64_t umask, uint64_t masksize)
{
    static const uint16_t want[3] = {POLLIN, POLLOUT, POLLPRI}, got[3] = {POLLIN | POLLHUP | POLLERR, POLLOUT | POLLERR, POLLPRI};
    Thread *t = this_thread();
    if ((int)n < 0) return -EINVAL;
    n = MIN((uint32_t)n, p->files->n); /* there are no others */
    uint64_t words = UP(n, 64) / 64, bytes = words * 8, nf = 0;
    uint64_t *set = kzalloc(3 * bytes + n * sizeof(PollFd) + 8);
    PollFd *fds = (PollFd *)(void *)(set + 3 * words);
    long r = !set ? -ENOMEM : 0;
    for (uint64_t s = 0; s < 3 && !r; s++)
        if (uset[s]) r = copy_in(set + s * words, uset[s], bytes);
    for (uint64_t fd = 0; fd < n && !r; fd++) {
        uint16_t ev = 0;
        for (uint64_t s = 0; s < 3; s++)
            if (set[s * words + fd / 64] >> fd % 64 & 1) ev |= want[s];
        if (ev) fds[nf++] = (PollFd){(int32_t)fd, ev, 0};
    }
    if (!r) r = sig_mask_swap(t, umask, masksize);
    if (!r) {
        r = poll_wait_for(p, fds, nf, deadline);
        sig_mask_back(t, r == -EINTR);
        memset(set, 0, 3 * bytes);
        if (r > 0) r = 0;
        for (uint64_t i = 0; i < nf && r >= 0; i++) {
            if (fds[i].revents & POLLNVAL) r = -EBADF;
            for (uint64_t s = 0; s < 3 && r >= 0; s++)
                if ((fds[i].events & want[s]) && (fds[i].revents & got[s])) set[s * words + (uint64_t)fds[i].fd / 64] |= 1ull << fds[i].fd % 64, r++;
        }
        for (uint64_t s = 0; s < 3 && r >= 0; s++)
            if (uset[s] && copy_out(uset[s], set + s * words, bytes)) r = -EFAULT;
    }
    kfree(set);
    return r;
}

/* ---- mounts (mount.c) ---- */

Place fs_place(Proc *p, uint64_t dirfd, uint64_t upath, uint64_t flags, long *err)
{
    Place at = (flags & AT_EMPTY_PATH) && is_empty(upath) ? place_of(p, dirfd) : resolve(p, dirfd, upath, !(flags & AT_SYMLINK_NOFOLLOW), nullptr, err);
    if (!at.n && !*err) *err = -EBADF;
    return at;
}
Place fs_down(Place at)
{
    mutex_lock(&tree);
    Place r = place_ref(mount_down(at));
    mutex_unlock(&tree);
    return place_put(at), r;
}
long fs_open_loose(Proc *p, Place at, bool cloexec, View *v)
{
    const long fd = open_place(p, at, O_PATH | (cloexec ? O_CLOEXEC : 0), true);
    File *f = fd >= 0 && v ? fd_get(p, (uint64_t)fd) : nullptr;
    if (f) f->loose = v, file_put(f);
    return fd;
}
static bool fat_options(const char *o, FatOptions *f) /* false: there is one that is not known */
{
    static const char *const others[] = {"defaults", "codepage", "iocharset", "shortname", "errors", "utf8", "nonumtail", "check", "tz", "time_offset", "flush", "discard", "showexec", "usefree", "dots", "nodots", "nfs", "debug", "allow_utime", "uni_xlate", "rw", "ro", "namecase", "keep_last_dots", "sys_tz", "zero_size_dir"}; /* which change nothing here */
    for (; *o; o += *o == ',') {
        size_t l = 0, i = 0;
        while (o[l] && o[l] != ',' && o[l] != '=') l++;
        uint32_t v = 0, base = l && (o[l - 1] == 'k') ? 8 : 10;
        const char *is = o + l + (o[l] == '='), *end = is;
        while (*end && *end != ',') v = v * base + (uint32_t)(*end++ - '0');
        if (l == 5 && !memcmp(o, "umask", 5)) f->fmask = f->dmask = v & 0777;
        else if (l == 5 && !memcmp(o, "fmask", 5)) f->fmask = v & 0777;
        else if (l == 5 && !memcmp(o, "dmask", 5)) f->dmask = v & 0777;
        else if (l == 3 && !memcmp(o, "uid", 3)) f->uid = v;
        else if (l == 3 && !memcmp(o, "gid", 3)) f->gid = v;
        else if (l == 5 && !memcmp(o, "quiet", 5)) f->quiet = true;
        else if (l) {
            while (i < countof(others) && (strncmp(others[i], o, l) || others[i][l])) i++;
            if (i == countof(others)) return false;
        }
        o = end;
    }
    return true;
}
static long mount_disk(const char *source, uint64_t usource, Place to, const char *type, uint64_t flags, const char *opts) /* a volume */
{
    long err = 0;
    Proc *p = this_thread()->proc;
    FatOptions fat = {.uid = my_uid(), .gid = p->cred.fsgid, .fmask = p->umask, .dmask = p->umask};
    if ((!strcmp(type, "vfat") || !strcmp(type, "exfat")) && !fat_options(opts, &fat)) return -EINVAL;
    if (!can(CAP_SYS_ADMIN)) return -EPERM;
    if (!source && !usource) return -EINVAL;
    Place from = source ? resolve_here(p, (uint64_t)AT_FDCWD, source, true, nullptr, &err) : resolve(p, (uint64_t)AT_FDCWD, usource, true, nullptr, &err);
    if (!from.n) return err;
    Blk *d = TYPE(from.n) == S_IFBLK ? part_get(from.n->rdev) : nullptr;
    mounts_reap(); /* (what the last one to have it let go of just now is gone, then) */
    err = TYPE(from.n) != S_IFBLK ? -ENOTBLK : !d ? -ENXIO : TYPE(to.n) != S_IFDIR ? -ENOTDIR : d->ro && !(flags & 1) ? -EACCES : vol_mount(d, to, type, &fat);
    if (err == -EBUSY && d) err = mount_again(d, to);
    if (d) part_put(d);
    if (!err) err = mount_attrs(to, (uint32_t)flags, 0, 0, false); /* (no volume is without its log being written: read-only is only that programs do not) */
    place_put(from);
    return err;
}
bool mount_volume(const char *type) { return !strcmp(type, "mfs") || !strcmp(type, "ext4") || !strcmp(type, "vfat") || !strcmp(type, "exfat") || !strcmp(type, "squashfs"); }
long fs_mount_at(Proc *p, const char *source, Place from, Place to, const char *type, uint32_t flags, const char *opts)
{
    if (mount_volume(type) && !(flags & 32)) return mount_disk(source, 0, to, type, flags, opts);
    return mount_do(p, source, from, to, type, flags, opts);
}
static long sys_mount(Proc *p, uint64_t usource, uint64_t utarget, uint64_t utype, uint64_t flags, uint64_t udata)
{
    enum { REMOUNT = 32, BIND = 4096, MOVE = 8192, CHANGE = 15 << 17 };
    char type[24] = "", *b = nullptr;
    long err = 0;
    Place from = nowhere, to;
    if (!can_in(((const Ns *)p->ns)->user, CAP_SYS_ADMIN)) return -EPERM;
    bool new = !(flags & (REMOUNT | BIND | MOVE | CHANGE));
    if (new && !utype) return -EINVAL;
    if (new && (err = copy_str(type, utype, sizeof type)) < 0) return err == -EFAULT ? err : -ENODEV;
    if (!(to = resolve(p, (uint64_t)AT_FDCWD, utarget, true, nullptr, &err)).n) return err;
    if (new && (!type[0] || mount_volume(type))) { /* a volume, on a disk */
        if (!can(CAP_SYS_ADMIN)) err = -EPERM;
        else if (flags & ~(uint64_t)(1 | 2 | 4 | 8 | 16 | 1024 | 2048 | 32768 | 1 << 21 | 1 << 24 | 1 << 25) && (flags & 0xffff0000) != 0xc0ed0000) err = -EINVAL;
        else if (!(b = kzalloc(PATH_MAX))) err = -ENOMEM;
        else if (udata && copy_str(b, udata, PATH_MAX) == -EFAULT) err = -EFAULT;
        else err = mount_disk(nullptr, usource, to, type, flags, b);
    } else if (!(b = kzalloc(2 * PATH_MAX)))
        err = -ENOMEM;
    else {
        if (usource && !(flags & (BIND | MOVE)) && copy_str(b, usource, PATH_MAX) == -EFAULT) err = -EFAULT;
        if (udata && !(flags & (BIND | MOVE | CHANGE)) && copy_str(b + PATH_MAX, udata, PATH_MAX) == -EFAULT) err = -EFAULT;
        if (!err && (flags & (BIND | MOVE)) && !(flags & REMOUNT)) from = resolve(p, (uint64_t)AT_FDCWD, usource, true, nullptr, &err);
        if (!err) err = mount_do(p, b, from, to, type, (uint32_t)flags, b + PATH_MAX);
    }
    kfree(b), place_put(from), place_put(to);
    return err;
}
static long sys_umount(Proc *p, uint64_t utarget, uint64_t flags)
{
    long err;
    if (!can_in(((const Ns *)p->ns)->user, CAP_SYS_ADMIN)) return -EPERM;
    if (flags & ~15ull) return -EINVAL; /* MNT_FORCE is nothing here; UMOUNT_NOFOLLOW */
    Place at = resolve(p, (uint64_t)AT_FDCWD, utarget, !(flags & 8), nullptr, &err);
    return at.n ? mount_undo(p, at, flags) : err;
}
static long sys_pivot_root(Proc *p, uint64_t unew, uint64_t uold)
{
    long err;
    if (!can_in(((const Ns *)p->ns)->user, CAP_SYS_ADMIN)) return -EPERM;
    Place new = resolve(p, (uint64_t)AT_FDCWD, unew, true, nullptr, &err), old = new.n ? resolve(p, (uint64_t)AT_FDCWD, uold, true, nullptr, &err) : nowhere;
    if (old.n) err = mount_pivot(p, new, old);
    place_put(new), place_put(old);
    return err;
}

static long sys_watch(Proc *p, uint64_t fd, uint64_t upath, uint32_t mask) /* inotify_add_watch */
{
    enum { ONLYDIR = 1 << 24, DONT_FOLLOW = 1 << 25 };
    File *f = fd_get(p, fd);
    long r;
    if (!f) return -EBADF;
    Place at = resolve(p, (uint64_t)AT_FDCWD, upath, !(mask & DONT_FOLLOW), nullptr, &r);
    if (at.n) r = (mask & ONLYDIR) && TYPE(at.n) != S_IFDIR ? -ENOTDIR : (r = node_may(at.n, 4)) ? r : inotify_watch(f, at.n, mask);
    place_put(at), file_put(f);
    return r;
}

typedef struct {
    int fd;
    File *f;
    bool may;
} Fetch;
static void fetch(Proc *q, void *arg) /* q->sig held */
{
    Fetch *x = arg;
    if ((x->may = cred_sees(q))) x->f = fd_get(q, (uint64_t)x->fd);
}
static void fetch_any(Proc *q, void *arg)
{
    Fetch *x = arg;
    x->f = fd_get(q, (uint64_t)x->fd);
}
char *fd_more(int pid, int fd)
{
    Fetch x = {.fd = fd};
    char *t = kmalloc(PAGE);
    if (t && proc_with(pid, fetch_any, &x) && x.f && inotify_text(x.f, t, PAGE)) return file_put(x.f), t;
    if (x.f) file_put(x.f);
    return kfree(t), nullptr;
}
static long sys_pidfd_getfd(Proc *p, uint64_t pidfd, int fd, uint64_t flags) /* another's open file */
{
    File *f = flags ? nullptr : fd_get(p, pidfd);
    int pid = f ? pidfd_pid(f) : -1;
    Fetch x = {.fd = fd, .may = true};
    if (f) file_put(f);
    if (flags) return -EINVAL;
    if (pid < 0) return -EBADF;
    if (!proc_with(pid, fetch, &x)) return -ESRCH;
    long r = !x.may ? -EPERM : !x.f ? -EBADF : fd_install(p, x.f, true);
    if (r < 0 && x.f) file_put(x.f);
    return r;
}
bool fs_syscall(Proc *p, uint64_t nr, const uint64_t a[6], long *r)
{
    const uint64_t cwd = (uint64_t)AT_FDCWD;
    uint64_t t[2] = {0}, m[2] = {0};
    uint32_t mode, own[2];
    long err;
    File *f;
    Place n;
    switch (nr) {
    case 40: *r = sys_copy(p, a[1], a[2], a[0], 0, a[3], false); break; /* sendfile */
    case 326: *r = a[5] ? -EINVAL : sys_copy(p, a[0], a[1], a[2], a[3], a[4], true); break; /* copy_file_range */
    case 275: *r = sys_splice(p, a[0], a[1], a[2], a[3], a[4], a[5]); break;
    case 276: *r = sys_tee(p, a[0], a[1], a[2], a[3]); break;
    case 278: { /* vmsplice: what is written to a pipe, or read from it, to and from the program's memory */
        int end = -1;
        if ((f = fd_get(p, a[0]))) end = pipe_which(f), file_put(f);
        *r = !f || end < 0 ? -EBADF : a[3] & ~15ull ? -EINVAL : end ? sys_vmsplice(p, a[0], a[1], a[2], a[3]) : rwv(p, a[0], a[1], a[2], false, nullptr);
        break;
    }
    case 161: *r = (n = resolve(p, cwd, a[0], true, nullptr, &err)).n ? sys_chdir(p, n, true) : err; break; /* chroot */
    case 155: *r = sys_pivot_root(p, a[0], a[1]); break;
    case 188: case 189: case 190: case 191: case 192: case 193: case 194: case 195: case 196: case 197: case 198: case 199: *r = sys_xattr(p, nr, a); break;
    case 221: *r = a[3] > 5 ? -EINVAL : sys_hint(p, nr, a[0], 0); break;    /* fadvise64 */
    case 277: *r = (int64_t)a[1] < 0 || (int64_t)a[2] < 0 || (int64_t)(a[1] + a[2]) < 0 || (a[3] & ~7ull) ? -EINVAL : sys_hint(p, nr, a[0], a[3]); break; /* sync_file_range */
    case 285: *r = sys_fallocate(p, a[0], a[1], a[2], a[3]); break;
    case 303: *r = sys_handle(p, a[0], a[1], a[2], a[3], a[4]); break; /* name_to_handle_at */
    case 304: *r = sys_by_handle(p, a[0], a[1], a[2]); break;          /* open_by_handle_at */
    case 327: case 328: *r = rwv2(p, a, nr == 328); break;
    case 436: *r = sys_close_range(p, a[0], a[1], a[2]); break;
    case 428: case 429: case 430: case 431: case 432: case 433: case 442: *r = mountfd_syscall(p, nr, a); break;
    case 437: *r = sys_openat2(p, a[0], a[1], a[2], a[3]); break;
    case 452: /* fchmodat2 */
        mode = (uint32_t)a[2];
        *r = a[3] & ~(uint64_t)(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH) ? -EINVAL : (a[3] & AT_EMPTY_PATH) && is_empty(a[1]) ? sys_attr(p, a[0], 0, 0, true, &mode, nullptr, nullptr, true) :
             sys_attr(p, 0, a[0], a[1], !(a[3] & AT_SYMLINK_NOFOLLOW), &mode, nullptr, nullptr, true);
        break;
    case 7: *r = sys_poll(p, a[0], a[1], (int)a[2], 0, 0, 0); break;
    case 271: *r = sys_poll(p, a[0], a[1], -1, a[2], a[3], a[4]); break; /* ppoll */
    case 23:  /* select: the time in seconds and microseconds */
    case 270: /* pselect6: in seconds and nanoseconds, and a pointer to a mask's address and size */
        *r = (a[4] && copy_in(t, a[4], 16)) || (nr == 270 && a[5] && copy_in(m, a[5], 16)) ? -EFAULT : a[4] && (t[0] >> 63 || t[1] >> 63 || (nr == 270 && t[1] >= 1000000000)) ? -EINVAL :
             sys_select(p, a[0], &a[1], !a[4] ? 0 : t[0] | t[1] ? call_due(poll_deadline(t[0] * 1000000000 + t[1] * (nr == 23 ? 1000 : 1))) : 1, m[0], m[1]);
        break;
    case 0: *r = rw(p, a[0], a[1], a[2], false, nullptr); break;
    case 1: *r = rw(p, a[0], a[1], a[2], true, nullptr); break;
    case 2: *r = sys_open(p, cwd, a[0], a[1], a[2]); break;
    case 3: *r = fd_close(p->files, a[0]); break;
    case 4: *r = sys_stat(p, cwd, a[0], a[1], 0); break;
    case 5: *r = sys_fstat(p, a[0], a[1]); break;
    case 6: *r = sys_stat(p, cwd, a[0], a[1], AT_SYMLINK_NOFOLLOW); break;
    case 8: *r = sys_lseek(p, a[0], a[1], a[2]); break;
    case 16: /* ioctl */
        if (!(f = fd_get(p, a[0]))) return *r = -EBADF, true;
        uint32_t what = (uint32_t)a[1]; /* (it is no more than that, and some C libraries send the sign with it) */
        int on;
        if (what == 0x5421 || what == 0x5452) { /* FIONBIO, FIOASYNC: the old way to say O_NONBLOCK and O_ASYNC */
            *r = copy_in(&on, a[2], 4) ? -EFAULT : f->ops == &path_ops ? -EBADF : what == 0x5452 ? sigio_on(f, (int)a[0], on) : (f->flags = (f->flags & ~(uint32_t)O_NONBLOCK) | (on ? O_NONBLOCK : 0), 0);
            file_put(f);
            break;
        }
        if (what == 0x5450 || what == 0x5451) { /* FIONCLEX, FIOCLEX */
            file_put(f), *r = sys_fcntl(p, a[0], 2, what & 1);
            break;
        }
        if (what == 0x541b && f->ops == &reg_ops) { /* FIONREAD: how much is left to read */
            on = (int)MIN(f->node->size - MIN(f->off, f->node->size), 0x7ffffffful), *r = copy_out(a[2], &on, 4), file_put(f);
            break;
        }
        if ((*r = node_ioctl(f, what, a[2])) == -ENOTTY && f->ops->ioctl) *r = f->ops->ioctl(f, what, a[2]);
        file_put(f);
        break;
    case 17: *r = rw(p, a[0], a[1], a[2], false, &a[3]); break; /* pread64 */
    case 18: *r = rw(p, a[0], a[1], a[2], true, &a[3]); break;  /* pwrite64 */
    case 19: *r = rwv(p, a[0], a[1], a[2], false, nullptr); break; /* readv */
    case 20: *r = rwv(p, a[0], a[1], a[2], true, nullptr); break;  /* writev */
    case 295: *r = rwv(p, a[0], a[1], a[2], false, &a[3]); break;  /* preadv */
    case 296: *r = rwv(p, a[0], a[1], a[2], true, &a[3]); break;   /* pwritev */
    case 21: *r = sys_access(p, cwd, a[0], a[1], 0); break;
    case 22: *r = sys_pipe(p, a[0], 0); break;
    case 32: *r = (f = fd_get(p, a[0])) ? fd_put(p->files, f, 0, -1, false) : -EBADF; /* dup */
        if (f && *r < 0) file_put(f);
        break;
    case 33: *r = sys_dup(p, a[0], a[1], 0, false); break;
    case 72: *r = sys_fcntl(p, a[0], a[1], a[2]); break;
    case 74: case 75: /* fsync, fdatasync */
        *r = (f = fd_get(p, a[0])) ? (f->ops == &path_ops ? -EBADF : f->node && TYPE(f->node) != S_IFIFO && TYPE(f->node) != S_IFCHR ? (f->node->fuse ? fuse_sync(f, nr == 75) : node_sync(f->node)) : -EINVAL) : -EBADF;
        if (f) file_put(f);
        break;
    case 162: fs_sync(), *r = 0; break; /* sync */
    case 165: *r = sys_mount(p, a[0], a[1], a[2], a[3], a[4]); break;
    case 166: *r = sys_umount(p, a[0], a[1]); break;
    case 167: *r = sys_swap(p, a[0], a[1], true); break;
    case 168: *r = sys_swap(p, a[0], 0, false); break;
    case 306: /* syncfs: the others with it */
        if ((f = fd_get(p, a[0]))) file_put(f), fs_sync();
        *r = f ? 0 : -EBADF;
        break;
    case 76: *r = sys_truncate(p, 0, a[0], a[1]); break;
    case 77: *r = sys_truncate(p, a[0], 0, a[1]); break;
    case 79: *r = sys_getcwd(p, a[0], a[1]); break;
    case 80: *r = (n = resolve(p, cwd, a[0], true, nullptr, &err)).n ? sys_chdir(p, n, false) : err; break;
    case 81: /* fchdir */
        n = (int)a[0] < 0 ? nowhere : place_of(p, a[0]);
        *r = n.n ? sys_chdir(p, n, false) : -EBADF;
        break;
    case 82: *r = sys_rename(p, cwd, a[0], cwd, a[1], 0); break;
    case 83: *r = sys_make(p, cwd, a[0], S_IFDIR | (a[1] & 01777), nullptr, nullptr, 0); break; /* mkdir */
    case 84: *r = sys_unlink(p, cwd, a[0], AT_REMOVEDIR); break;                                         /* rmdir */
    case 85: *r = sys_open(p, cwd, a[0], O_CREAT | O_WRONLY | O_TRUNC, a[1]); break;                      /* creat */
    case 86: *r = sys_link(p, cwd, a[0], cwd, a[1], 0); break;
    case 87: *r = sys_unlink(p, cwd, a[0], 0); break;
    case 88: *r = sys_symlink(p, a[0], cwd, a[1]); break;
    case 89: *r = sys_readlink(p, cwd, a[0], a[1], a[2]); break;
    case 90: mode = (uint32_t)a[1], *r = sys_attr(p, 0, cwd, a[0], true, &mode, nullptr, nullptr, false); break;        /* chmod */
    case 91: mode = (uint32_t)a[1], *r = sys_attr(p, a[0], 0, 0, true, &mode, nullptr, nullptr, false); break;          /* fchmod */
    case 92: case 94: own[0] = (uint32_t)a[1], own[1] = (uint32_t)a[2], *r = sys_attr(p, 0, cwd, a[0], nr == 92, nullptr, own, nullptr, false); break; /* chown, lchown */
    case 93: own[0] = (uint32_t)a[1], own[1] = (uint32_t)a[2], *r = sys_attr(p, a[0], 0, 0, true, nullptr, own, nullptr, false); break; /* fchown */
    case 73: *r = sys_flock(p, a[0], a[1]); break;
    case 95: *r = p->umask, p->umask = a[0] & 0777; break;
    case 133: *r = sys_mknod(p, cwd, a[0], (uint32_t)a[1], a[2]); break;
    case 137: *r = (n = resolve(p, cwd, a[0], true, nullptr, &err)).n ? sys_statfs(n, a[1]) : err; break;
    case 138: /* fstatfs */
        n = (f = fd_get(p, a[0])) && f->node ? place_ref((Place){f->mount, f->node}) : nowhere;
        *r = f ? sys_statfs(n, a[1]) : -EBADF;
        if (f) file_put(f);
        break;
    case 217: *r = sys_getdents(p, a[0], a[1], a[2]); break;
    case 257: *r = sys_open(p, a[0], a[1], a[2], a[3]); break;
    case 258: *r = sys_make(p, a[0], a[1], S_IFDIR | (a[2] & 01777), nullptr, nullptr, 0); break; /* mkdirat */
    case 259: *r = sys_mknod(p, a[0], a[1], (uint32_t)a[2], a[3]); break;                                      /* mknodat */
    case 260: /* fchownat */
        own[0] = (uint32_t)a[2], own[1] = (uint32_t)a[3];
        *r = a[4] & ~(uint64_t)(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH) ? -EINVAL : (a[4] & AT_EMPTY_PATH) && is_empty(a[1]) ? sys_attr(p, a[0], 0, 0, true, nullptr, own, nullptr, true) : sys_attr(p, 0, a[0], a[1], !(a[4] & AT_SYMLINK_NOFOLLOW), nullptr, own, nullptr, true);
        break;
    case 262: *r = sys_stat(p, a[0], a[1], a[2], a[3]); break;                                           /* newfstatat */
    case 263: *r = sys_unlink(p, a[0], a[1], a[2]); break;
    case 264: *r = sys_rename(p, a[0], a[1], a[2], a[3], 0); break;
    case 265: *r = sys_link(p, a[0], a[1], a[2], a[3], a[4]); break;
    case 266: *r = sys_symlink(p, a[0], a[1], a[2]); break;
    case 267: *r = sys_readlink(p, a[0], a[1], a[2], a[3]); break;
    case 268: mode = (uint32_t)a[2], *r = sys_attr(p, 0, a[0], a[1], true, &mode, nullptr, nullptr, false); break;      /* fchmodat */
    case 269: case 439: *r = sys_access(p, a[0], a[1], a[2], nr == 439 ? a[3] : 0); break;                                     /* faccessat, faccessat2 */
    case 280: *r = sys_utimes(p, nr, a[0], a[1], a[2], a[3]); break;
    case 132: case 235: *r = sys_utimes(p, nr, cwd, a[0], a[1], 0); break;
    case 261: *r = sys_utimes(p, nr, a[0], a[1], a[2], 0); break;
    case 187: *r = sys_hint(p, nr, a[0], 0), *r = *r == -ESPIPE ? -EINVAL : *r; break; /* readahead */
    case 438: *r = sys_pidfd_getfd(p, a[0], (int)a[1], a[2]); break;
    case 292: *r = sys_dup(p, a[0], a[1], a[2], true); break;
    case 293: *r = sys_pipe(p, a[0], a[1]); break;
    case 316: *r = sys_rename(p, a[0], a[1], a[2], a[3], a[4]); break;
    case 319: *r = sys_memfd(p, a[0], a[1]); break;
    case 253: *r = inotify_make(p, 0); break;
    case 294: *r = inotify_make(p, (uint32_t)a[0]); break;
    case 254: *r = sys_watch(p, a[0], a[1], (uint32_t)a[2]); break;
    case 255: /* inotify_rm_watch */
        *r = (f = fd_get(p, a[0])) ? inotify_unwatch(f, (int)a[1]) : -EBADF;
        if (f) file_put(f);
        break;
    case 332: *r = sys_statx(p, a[0], a[1], a[2], (uint32_t)a[3], a[4]); break;
    default: return false;
    }
    return true;
}

/* ---- the tree at boot ---- */

static Node *make(Node *dir, const char *name, uint32_t mode) /* tree not needed yet: nothing else runs */
{
    Node *n = find(dir, name);
    if (!n && (n = node_new(mode, nullptr))) {
        if (!link(dir, name, n)) panic("no memory for the first files");
        node_put(n); /* the tree's reference keeps it */
    }
    if (!n) panic("no memory for the first files");
    return n;
}
void fs_disk(const Blk *b, uint64_t rdev, bool gone, const char *more)
{
    Node *dev = dev_root, *n;
    mutex_lock(&tree);
    if (dev) {
        n = find(dev, b->name);
        if (gone && n && n->rdev == rdev) inotify_tell(dev, IN_DELETE, 0, b->name, strlen(b->name)), ent_remove(dev, ent_find(dev, b->name, strlen(b->name)));
        if (!gone && !n && (n = node_new(S_IFBLK | 0600, nullptr))) { /* (no memory for it, or a file of a program's in its place: it can be had after the next start) */
            n->rdev = rdev, n->size = b->nblocks * b->block_size, n->uid = n->gid = 0;
            link(dev, b->name, n), node_put(n), inotify_tell(dev, IN_CREATE, 0, b->name, strlen(b->name));
        }
    }
    mutex_unlock(&tree);
    sys_disk(b, rdev, gone, more);
}
static bool dev_ready; /* (tree) fs_init is done: until then nobody else puts anything there */
void fs_input(const Input *d, bool gone)
{
    char name[12];
    ksnprintf(name, sizeof name, "event%d", d->n);
    mutex_lock(&tree);
    const bool ready = dev_ready;
    Node *dir = ready ? find(dev_root, "input") : nullptr, *n;
    if (ready && !dir && !gone && (dir = node_new(S_IFDIR | 0755, nullptr))) link(dev_root, "input", dir), node_put(dir), dir = find(dev_root, "input");
    n = dir ? find(dir, name) : nullptr;
    if (n && gone) inotify_tell(dir, IN_DELETE, 0, name, strlen(name)), ent_remove(dir, ent_find(dir, name, strlen(name)));
    if (dir && !n && !gone && (n = node_new(S_IFCHR | 0660, nullptr))) n->rdev = DEV(INPUT_MAJOR, INPUT_MINOR + d->n), n->uid = n->gid = 0, link(dir, name, n), node_put(n), inotify_tell(dir, IN_CREATE, 0, name, strlen(name));
    mutex_unlock(&tree);
    if (ready) sys_input(d, gone);
}
void dev_link(const char *in, const char *name, const char *to, bool on)
{
    mutex_lock(&tree);
    Node *dir = dev_root ? find(dev_root, in) : nullptr, *n;
    if (!dir && on && dev_root && (dir = node_new(S_IFDIR | 0755, nullptr))) link(dev_root, in, dir), node_put(dir);
    n = dir ? find(dir, name) : nullptr;
    if (n && !on && n->link && !strcmp(n->link, to)) {
        ent_remove(dir, ent_find(dir, name, strlen(name)));
        if (!dir->ents) ent_remove(dev_root, ent_find(dev_root, in, strlen(in)));
    } else if (!n && on && dir && (n = node_new(S_IFLNK | 0777, nullptr))) {
        if ((n->link = kzalloc(strlen(to) + 1))) memcpy(n->link, to, strlen(to)), n->size = strlen(to);
        link(dir, name, n), node_put(n);
    }
    mutex_unlock(&tree);
}
int dev_pts(Node *dir, uint64_t rdev)
{
    char name[12];
    int number = 0;
    mutex_lock(&tree);
    while (ksnprintf(name, sizeof name, "%d", number), find(dir, name)) number++;
    Node *n = node_new(S_IFCHR | (dir->rdev & 0777), nullptr);
    if (n) {
        n->rdev = rdev;
        if (dir->rdev >> 32) n->gid = (uint32_t)(dir->rdev >> 32) - 1;
        if (!link(dir, name, n)) number = -1;
        node_put(n);
    }
    mutex_unlock(&tree);
    return n ? number : -1;
}
void dev_pts_gone(Node *dir, int number)
{
    char name[12];
    size_t l = (size_t)ksnprintf(name, sizeof name, "%d", number);
    mutex_lock(&tree);
    Ent *e = ent_find(dir, name, l);
    if (e) ent_remove(dir, e);
    mutex_unlock(&tree);
}
Node *pts_make(uint32_t gid, uint32_t mode, uint32_t ptmx) /* a /dev/pts; its rdev: the group of those in it, and their mode */
{
    Node *n = node_new(S_IFDIR | 0755, nullptr), *x = n ? node_new(S_IFCHR | (ptmx & 0777), nullptr) : nullptr;
    if (x) x->rdev = PTMX_RDEV, x->uid = n->uid = id_in(user_here(), 0, 0), x->gid = n->gid = id_in(user_here(), 1, 0), n->rdev = (uint64_t)(gid + 1) << 32 | (mode & 0777);
    if (x && !link(n, "ptmx", x)) node_put(n), n = nullptr;
    if (x) node_put(x);
    else if (n) node_put(n), n = nullptr;
    return n;
}
Node *dev_pts_of(File *f) /* the one a ptmx belongs to: that it is in, or that is beside it; else the first */
{
    mutex_lock(&tree);
    Node *dir = f->node->parent, *n = dir ? find(dir, "ptmx") : nullptr, *r = pts_root;
    if (n == f->node && dir->rdev) r = dir;
    else if (dir && f->mount && (n = find(dir, "pts"))) {
        Place p = mount_down((Place){f->mount, n});
        Node *x = p.m ? find(p.n, "ptmx") : nullptr;
        if (x && !strcmp(p.m->sb->type, "devpts") && x->rdev == PTMX_RDEV) r = p.n;
    }
    node_ref(r);
    mutex_unlock(&tree);
    return r;
}
long pts_open(Proc *p, Node *dir, int index, uint64_t flags) /* TIOCGPTPEER */
{
    char name[12];
    ksnprintf(name, sizeof name, "%d", index);
    mutex_lock(&tree);
    Node *n = find(dir, name);
    if (n) node_ref(n);
    mutex_unlock(&tree);
    return n ? open_place(p, (Place){.n = n}, flags, false) : -EIO;
}
Node *proc_make(void)
{
    Thread *t = this_thread();
    Proc *p = t->proc;
    if (pmm_free_bytes() < 16 * MiB) return nullptr; /* (make() does not take no for an answer) */
    Ns *ns = ns_ref(&p->pids->ns);
    t->proc = nullptr; /* its files are nobody's but the kernel's */
    Node *n = node_new(S_IFDIR | 0555, nullptr);
    if (n) proc_files_init(make, n), n->ns = ns;
    else ns_put(ns);
    t->proc = p;
    return n;
}
static bool apart(uint64_t rdev) { return rdev == VFIO_RDEV || rdev == DM_RDEV || rdev == TUN_RDEV || rdev == RENDER_RDEV || rdev == FB_RDEV || (rdev == TTYS0 && !uart_present()); } /* it is made by itself, or not there */
static void dev_each(void (*f)(const char *name, uint64_t rdev))
{
    for (unsigned i = 0; i < countof(devs); i++)
        if (!apart(devs[i].rdev)) f(devs[i].name, devs[i].rdev);
    if (render_there()) f("dri/renderD128", RENDER_RDEV);
    if (fb_there()) f("fb0", FB_RDEV);
    char name[8];
    for (int i = 0; fbcon_rows() && i <= TTYS; i++) ksnprintf(name, sizeof name, "tty%d", i), f(name, 0x400 | (uint64_t)i);
}
static void screen_node(const char *name, uint64_t rdev)
{
    if (rdev >> 8 == 4 && rdev < TTYS0) make(dev_root, name, S_IFCHR | 0620)->rdev = rdev;
}
static void disk_node(Blk *b, uint64_t rdev, void *) { fs_disk(b, rdev, false, ""); }
void fs_init(void)
{
    uint64_t pos = 0, files = 0, bytes = 0;
    InitrdFile f;
    zero = P2V(page_zalloc(0));
    Node *root = node_new(S_IFDIR | 0755, nullptr);
    if (!root) panic("no memory for the first files");
    root->nlink = 1;
    while (initrd_next(&pos, &f)) {
        Node *dir = root;
        char *name = f.name, *s;
        while (*name == '/' || (name[0] == '.' && (name[1] == '/' || !name[1]))) name++;
        for (;; name = s + 1) { /* the directories on the way, whether or not the archive lists them */
            for (s = name; *s && *s != '/';) s++;
            if (!*s || !s[1]) break;
            *s = 0;
            dir = make(dir, name, S_IFDIR | 0755);
        }
        *s = 0; /* a directory's own entry ends in a slash */
        if (!*name || TYPE(dir) != S_IFDIR) continue;
        if (f.type == '5')
            make(dir, name, S_IFDIR | (f.mode & 07777));
        else if (f.type == '2') {
            Node *n = make(dir, name, S_IFLNK | 0777);
            size_t l = 0;
            while (l < 100 && f.link[l]) l++;
            if (!n->link && (n->link = kzalloc(l + 1))) memcpy(n->link, f.link, l), n->size = l;
        } else if (f.type == '0') {
            Node *n = make(dir, name, S_IFREG | (f.mode & 07777));
            n->ro = f.data, n->size = f.size;
            files++, bytes += f.size;
        }
    }
    Node *proc = super_only("proc", 0555), *sys = super_only("sysfs", 0555), *dev = dev_root = super_only("devtmpfs", 0755);
    pts_root = super_only("devpts", 0755), pts_root->rdev = 6ull << 32 | 0620 /* the group "tty", who may write on them */;
    super_only("nsfs", 0555);
    cgroup_init();
    for (unsigned i = 0; i < countof(devs); i++)
        if (!apart(devs[i].rdev)) make(dev, devs[i].name, S_IFCHR | (devs[i].ops == &kmsg_ops ? 0644 : devs[i].ops == &loop_ops ? 0660 : 0666))->rdev = devs[i].rdev;
    make(make(dev, "mapper", S_IFDIR | 0755), "control", S_IFCHR | 0600)->rdev = DM_RDEV, make(make(dev, "net", S_IFDIR | 0755), "tun", S_IFCHR | 0666)->rdev = TUN_RDEV, make(dev, "fuse", S_IFCHR | 0666)->rdev = FUSE_RDEV;
    if (fb_there()) make(dev, "fb0", S_IFCHR | 0660)->rdev = FB_RDEV;
    if (render_there()) make(make(dev, "dri", S_IFDIR | 0755), "renderD128", S_IFCHR | 0666)->rdev = RENDER_RDEV;
    dev_each(screen_node);
    if (blks) parts_find();
    parts_each(disk_node, nullptr);
    dm_start();
    make(root, "tmp", S_IFDIR | 01777), make(root, "run", S_IFDIR | 0755);
    make(dev, "shm", S_IFDIR | 01777), proc_conf6 = proc_files_init(make, proc), proc->ns = ns_ref(&pids0.ns), make(pts_root, "ptmx", S_IFCHR | 0666)->rdev = PTMX_RDEV;
    static const char *const links[][2] = {{"fd", "/proc/self/fd"}, {"stdin", "/proc/self/fd/0"}, {"stdout", "/proc/self/fd/1"}, {"stderr", "/proc/self/fd/2"}};
    for (unsigned i = 0; i < countof(links); i++) {
        Node *n = make(dev, links[i][0], S_IFLNK | 0777);
        size_t l = strlen(links[i][1]);
        if (!n->link && (n->link = kzalloc(l + 1))) memcpy(n->link, links[i][1], l), n->size = l;
    }
    Node *etc = make(root, "etc", S_IFDIR | 0755), *names = find(etc, "resolv.conf") ? nullptr : make(etc, "resolv.conf", S_IFLNK | 0777);
    static const char pnp[] = "/proc/net/pnp"; /* who knows names, unless the initrd says */
    if (names && (names->link = kzalloc(sizeof pnp))) memcpy(names->link, pnp, sizeof pnp), names->size = sizeof pnp - 1;
    sys_init(sys, dev_each);
    dm_told();
    vfio_files(make, sys, dev);
    mounts_init(root, make);
    mutex_lock(&tree);
    dev_ready = true;
    mutex_unlock(&tree);
    for (int i = 0; input_nth(i); i++) fs_input(input_nth(i), false); /* drivers were faster */
    kprintf("fs: %lu files from the initrd, %lu KiB\n", files, bytes / KiB);
    vols_mount();
    loop_start();
}
