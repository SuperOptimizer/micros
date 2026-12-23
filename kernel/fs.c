/* Files. There is one tree. It starts as the contents of the initrd, in memory, and what is written there is gone at the
   next boot; the volumes found on the disks (mfs.c) are directories of it, and what is written in those stays. A file that
   came with the initrd is read where the loader left it; one that is written holds its contents a page at a time; one on a
   volume goes through cache.c. The names are in memory for all of them. Around the tree: the devices a program
   expects under /dev, pipes, each process's table of open files, and the system calls about all of them. Who may
   do what with a file is asked of cred.c. */
#include "fs.h"

enum {
    O_ACCMODE = 3, O_RDONLY = 0, O_WRONLY = 1, O_CREAT = 0x40, O_EXCL = 0x80, O_TRUNC = 0x200, O_APPEND = 0x400, O_NONBLOCK = 0x800, O_DSYNC = 0x1000 /* O_SYNC has it too */, O_DIRECT = 0x4000,
    O_NOCTTY = 0x100, O_DIRECTORY = 0x10000, O_NOFOLLOW = 0x20000, O_CLOEXEC = 0x80000,
    AT_FDCWD = -100, AT_SYMLINK_NOFOLLOW = 0x100, AT_REMOVEDIR = 0x200, AT_EMPTY_PATH = 0x1000, O_PATH = 0x200000,
    FEW = 64, PIPE_SIZE = 65536,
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
static Node *root;
static atomic_ulong next_ino = 1;
static void *zero; /* a page of them */

/* ---- nodes ---- */

Node *node_new(uint32_t mode, Vol *v)
{
    Node *n = kzalloc(sizeof *n);
    if (!n) return nullptr;
    Thread *t = this_thread();
    n->mode = mode, n->refs = 1, n->mtime = wall_ns(), n->seq = 2;
    if (t && t->proc) n->uid = t->proc->cred.fsuid, n->gid = t->proc->cred.fsgid;
    if (v) vol_node(v, n);
    else n->ino = atomic_fetch_add(&next_ino, 1);
    return n;
}
Node *node_ref(Node *n)
{
    atomic_fetch_add(&n->refs, 1);
    return n;
}
void node_put(Node *n)
{
    if (atomic_fetch_sub(&n->refs, 1) != 1) return;
    image_stale(n);
    if (n->vol) vol_node_gone(n);
    for (uint64_t i = 0; i < n->npages; i++)
        if (n->pages[i]) page_put(n->pages[i]);
    kfree(n->pages), kfree(n->link), kfree(n->hash), kfree(n);
}
Node *fs_root(void) { return node_ref(root); }

/* A directory's names are a list, in the order they came, and once there are more than a few of them a hash as well. */
static uint32_t name_hash(const char *s, size_t len)
{
    uint32_t h = 2166136261;
    while (len--) h = (h ^ (uint8_t)*s++) * 16777619;
    return h ^ h >> 15;
}
static void hash_put(Node *dir, Ent *e)
{
    Ent **s = &dir->hash[name_hash(e->name, e->len) & (dir->nhash - 1)];
    e->hnext = *s, *s = e;
}
Ent *ent_find(Node *dir, const char *name, size_t len)
{
    Ent *e = dir->hash ? dir->hash[name_hash(name, len) & (dir->nhash - 1)] : dir->ents;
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
    if (dir->vol && dir->vol->loading) return; /* (its time is known) */
    dir->mtime = wall_ns();
    if (dir->vol) log_name(dir, e, false);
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
        Ent **s = &dir->hash[name_hash(e->name, e->len) & (dir->nhash - 1)];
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
static bool fixed(Node *n) { return n->vol && n == n->vol->root; } /* a volume's top: it stays where it is */
static long can_change(Node *dir) { return dir->made ? -EPERM : dir->vol && atomic_load(&dir->vol->failed) ? -EIO : 0; }

static void told(Node *n) /* the disk is, if it is on one: what stat says has changed */
{
    if (n->vol) mutex_lock(&n->vol->lock), log_inode(n), mutex_unlock(&n->vol->lock);
}
static Node *node_in(Node *dir, uint32_t mode, uint64_t rdev) /* a new one, that is to have a name in dir */
{
    Node *n = node_new(mode, dir->vol);
    if (!n || !(rdev || (dir->mode & 02000))) return n;
    n->rdev = rdev;
    if (dir->mode & 02000) { /* what is made there is the group's */
        n->gid = dir->gid;
        if (TYPE(n) == S_IFDIR) n->mode |= 02000;
        else if ((mode & 02010) == 02010 && !in_group(n->gid) && !can(CAP_FSETID)) n->mode &= ~02000u;
    }
    told(n);
    return n;
}
static long may_remove(Node *dir, Node *n) /* that name, from there */
{
    uint32_t uid = my_uid();
    return node_may(dir, 3) ? -EACCES : (dir->mode & 01000) && uid != n->uid && uid != dir->uid && !can(CAP_FOWNER) ? -EPERM : 0;
}
static void ids_off(Node *n) /* it is about to be other contents: they do not run as its owner unless root wrote them */
{
    uint32_t bits = (n->mode & 04000) | ((n->mode & 02010) == 02010 ? 02000 : 0);
    if (bits && TYPE(n) == S_IFREG && !can(CAP_FSETID)) n->mode &= ~bits, told(n);
}

/* The node a path names, from the directory `at`, with a reference; or null and *err. `follow`: if the path ends at a
   symbolic link, what the link names. With `leaf` the walk stops one name short: the result is the directory, and leaf
   gets the last name, which need not exist ("" if the path has none, as "/" has not). Tree held. */
static struct {
    Node *dir;
    Ent *e;
} came; /* (tree) the last name walk() went by */
static char *path_to(Node *n, char *end, long *err);
static Node *top(void) /* what "/" is */
{
    Proc *p = this_thread()->proc;
    return p && p->root ? p->root : root;
}
/* A file's path, to be freed: the one under this name, or, if that is null, of a directory. */
static char *spell(Node *dir, Ent *e, long *err)
{
    char *b = kmalloc(PATH_MAX + NAME_MAX + 1), *end = b + PATH_MAX - 1, *s;
    *err = -ENOMEM;
    if (!b) return nullptr;
    if (!(s = path_to(dir, end, err))) return kfree(b), nullptr;
    size_t l = (size_t)(end - s), el = e ? e->len : 0;
    if (!e && l) end[0] = 0;
    else end[0] = '/', end[1 + el] = 0, l += 1 + el;
    if (e) memcpy(end + 1, e->name, el);
    memmove(b, s, l + 1);
    return b;
}
static char *said_of(Node *n, long *err) /* what /proc says an open file or a directory is: its path, or that it has none; to be freed */
{
    Ent *e = nullptr;
    char *t;
    if (TYPE(n) == S_IFDIR && (n == root || n->parent)) return spell(n, nullptr, err);
    if (TYPE(n) != S_IFDIR && n->parent) {
        for (e = n->parent->last; e && e->node != n;) e = e->prev;
        if (e) return spell(n->parent, e, err);
    }
    *err = -ENOMEM;
    if (!(t = kmalloc(NAME_MAX + 32))) return nullptr;
    if (TYPE(n) == S_IFIFO && n->unnamed) ksnprintf(t, NAME_MAX + 32, "pipe:[%lu]", n->ino);
    else if (n->unnamed && n->link) ksnprintf(t, NAME_MAX + 32, "/memfd:%s (deleted)", n->link);
    else ksnprintf(t, NAME_MAX + 32, "(deleted)");
    return t;
}
/* A process's file number `fd`: its node with a reference if there is one, and what there is to say of it. Nothing else of the file is kept, since
   the last to let go of one closes it, which is not for whoever has the tree. */
typedef struct {
    uint64_t fd, ino;
    Node *node;
    const char *name;
    bool open, sock;
} Look;
static void look(Proc *p, void *arg) /* (proc_with) */
{
    Look *l = arg;
    Files *fs = p->files;
    spin_acquire(&fs->lock);
    File *f = l->fd < fs->n ? fs->fd[l->fd] : nullptr;
    if (f) l->open = true, l->ino = (uint64_t)f >> 6, l->sock = sock_is(f), l->name = f->ops->name, l->node = f->node ? node_ref(f->node) : nullptr;
    spin_release(&fs->lock);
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
/* What a symbolic link says, and whether that has to be freed; or null and why. */
static const char *points_to(Node *n, size_t *len, char **mine, long *err)
{
    Thread *t = this_thread();
    *mine = nullptr, *err = -ENOENT, *len = n->size;
    if (!n->made) return n->link;
    if (n->made == PROC_SELF || n->made == PROC_THREAD_SELF) {
        if (!t->proc) return nullptr;
        if ((*mine = kmalloc(40)))
            n->made == PROC_SELF ? ksnprintf(*mine, 40, "%d", t->proc->pid) : ksnprintf(*mine, 40, "%d/task/%d", t->proc->pid, t->tid);
        else *err = -ENOMEM;
    } else if (!proc_sees(n->pid)) {
        *err = proc_there(n->pid) ? -EACCES : -ENOENT;
    } else if (n->made == PID_EXE) {
        *mine = proc_part(n->pid, PART_EXE);
    } else {
        Look l = {.fd = n->rdev};
        if (n->made == PID_FD) proc_with(n->pid, look, &l);
        else l.node = proc_part(n->pid, n->made == PID_CWD ? PART_CWD : PART_ROOT);
        if (l.node) {
            *mine = said_of(l.node, err);
            node_put(l.node);
        } else if (l.open && (*mine = kmalloc(64)))
            l.sock ? ksnprintf(*mine, 64, "socket:[%lu]", l.ino) : ksnprintf(*mine, 64, "anon_inode:%s", l.name ? l.name : "[file]");
    }
    *len = *mine ? strlen(*mine) : 0;
    return *mine;
}
static bool straight(Node *n) { return n->made == PID_FD || n->made == PID_CWD || n->made == PID_ROOT; } /* links to a file itself, whatever its name is now */
static Node *leads_to(Node *n, long *err) /* where: with a reference */
{
    Look l = {.fd = n->rdev};
    if (!proc_sees(n->pid)) return *err = proc_there(n->pid) ? -EACCES : -ENOENT, nullptr;
    if (n->made == PID_FD) proc_with(n->pid, look, &l);
    else l.node = proc_part(n->pid, n->made == PID_CWD ? PART_CWD : PART_ROOT);
    if (!l.node) *err = l.open ? -ENXIO : -ENOENT;
    return l.node;
}
static Node *walk(Node *at, const char *path, bool follow, char *leaf, long *err)
{
    enum { NO_XDEV = 1, NO_MAGIC = 2, NO_LINKS = 4, BENEATH = 8, IN_ROOT = 16 }; /* openat2(2)'s */
    uint32_t how = this_thread()->walk_how;
    char *spliced = nullptr; /* a link's target with the rest of the path after it */
    Node *start = how & IN_ROOT ? at : top(), *n = *path == '/' ? start : at, *r = nullptr, *held = nullptr;
    int links = 0;
    *err = !*path ? -ENOENT : (how & BENEATH) && *path == '/' ? -EXDEV : 0;
    if (leaf) leaf[0] = 0;
    came.dir = nullptr, came.e = nullptr;
    while (!*err) {
        while (*path == '/') path++;
        if (!*path) break;
        size_t l = 0;
        while (path[l] && path[l] != '/') l++;
        const char *rest = path + l;
        while (*rest == '/') rest++;
        if ((*err = TYPE(n) != S_IFDIR ? -ENOTDIR : l > NAME_MAX ? -ENAMETOOLONG : node_may(n, 1))) break;
        if (leaf && !*rest) {
            memcpy(leaf, path, l), leaf[l] = 0;
            break;
        }
        Node *c = l == 1 && path[0] == '.' ? n : nullptr;
        if (l == 2 && path[0] == '.' && path[1] == '.') {
            if ((how & BENEATH) && n == at) *err = -EXDEV;
            c = n != start && n->parent ? n->parent : n;
        }
        if (!c) {
            if (n->made) proc_fresh(n, path, l);
            came.dir = n, came.e = ent_find(n, path, l);
            c = came.e ? came.e->node : nullptr;
        }
        if (*err) break;
        if (!c)
            *err = -ENOENT;
        else if (TYPE(c) == S_IFLNK && (*rest || follow || path[l])) {
            if ((how & NO_LINKS) || ++links > 40) *err = -ELOOP;
            else if (straight(c)) {
                Node *to = how & NO_MAGIC ? (*err = -ELOOP, nullptr) : how & (BENEATH | IN_ROOT) ? (*err = -EXDEV, nullptr) : leads_to(c, err);
                if (!to) break;
                if (held) node_put(held);
                n = held = to, came.dir = nullptr, came.e = nullptr;
                if (path[l] && TYPE(n) != S_IFDIR) *err = -ENOTDIR;
                path = rest;
            } else {
                size_t rl = strlen(rest), cl;
                char *mine;
                const char *to = points_to(c, &cl, &mine, err);
                if (!to) break;
                char *s = kmalloc(cl + rl + 2);
                *err = !s ? -ENOMEM : (how & BENEATH) && *to == '/' ? -EXDEV : 0;
                if (s) memcpy(s, to, cl), s[cl] = path[l], memcpy(s + cl + (path[l] != 0), rest, rl + 1); /* the slash only if one followed */
                kfree(mine), kfree(spliced), path = spliced = s;
                if (s && *path == '/') n = start;
            }
        } else if (!*rest && path[l] && TYPE(c) != S_IFDIR)
            *err = -ENOTDIR; /* "file/" */
        else if ((how & NO_XDEV) && c->vol != n->vol)
            *err = -EXDEV;
        else
            n = c, path = rest;
    }
    if (!*err) r = node_ref(n);
    if (held) node_put(held);
    kfree(spliced);
    return r;
}
static Node *kwalk(const char *path, long *err)
{
    mutex_lock(&tree);
    Node *n = walk(root, path, true, nullptr, err);
    mutex_unlock(&tree);
    return n;
}
/* For calls that take a file and an empty path as well as a directory and a path below it. */
static bool is_empty(uint64_t upath)
{
    char c;
    return !copy_in(&c, upath, 1) && !c;
}
static Node *node_of(Proc *p, uint64_t fd) /* with a reference */
{
    File *f = (int)fd == AT_FDCWD ? nullptr : fd_get(p, fd);
    Node *n = f ? (f->node ? node_ref(f->node) : nullptr) : (int)fd == AT_FDCWD ? proc_cwd(p) : nullptr;
    if (f) file_put(f);
    return n;
}
/* The same for a path of a process's, relative to its working directory or to an open one; and for one in its memory. */
static Node *resolve_here(Proc *p, uint64_t dirfd, const char *path, bool follow, char *leaf, long *err)
{
    File *f = *path == '/' || (int)dirfd == AT_FDCWD ? nullptr : fd_get(p, dirfd);
    Node *at = *path == '/' || (int)dirfd == AT_FDCWD ? proc_cwd(p) : f && f->node ? node_ref(f->node) : nullptr;
    if (f) file_put(f);
    if (!at) return *err = -EBADF, nullptr;
    mutex_lock(&tree);
    Node *n = walk(at, path, follow, leaf, err);
    mutex_unlock(&tree);
    node_put(at);
    return n;
}
static Node *resolve(Proc *p, uint64_t dirfd, uint64_t upath, bool follow, char *leaf, long *err)
{
    char *path = kmalloc(PATH_MAX);
    Node *n = nullptr;
    *err = path ? copy_str(path, upath, PATH_MAX) : -ENOMEM;
    if (*err >= 0) *err = 0, n = resolve_here(p, dirfd, path, follow, leaf, err);
    kfree(path);
    return n;
}
/* Where directory n is, written so that it ends at `end`, in the PATH_MAX - 1 bytes before it ("" for the root): its start, or null and why. */
static char *path_to(Node *n, char *end, long *err)
{
    char *s = end;
    for (Node *r = top(); n != root && n != r; n = n->parent) { /* each directory's name is in its parent */
        Ent *e = n->parent ? n->parent->ents : nullptr;
        while (e && e->node != n) e = e->next;
        if (!e || s - (end - (PATH_MAX - 1)) < e->len + 1) {
            *err = e ? -ENAMETOOLONG : -ENOENT;
            return nullptr;
        }
        s -= e->len, memcpy(s, e->name, e->len), *--s = '/';
    }
    return s;
}
Node *fs_exec(Proc *p, const char *path, char **real, long *err)
{
    long why;
    Node *at = p ? proc_cwd(p) : node_ref(root);
    *real = nullptr;
    mutex_lock(&tree);
    Node *n = walk(at, path, true, nullptr, err);
    if (n && TYPE(n) == S_IFREG) *real = came.e && came.e->node == n ? spell(came.dir, came.e, &why) : said_of(n, &why);
    mutex_unlock(&tree);
    node_put(at);
    if (n && (TYPE(n) != S_IFREG || n->made || !(n->mode & 0111) || node_may(n, 1))) {
        *err = -EACCES;
        node_put(n), n = nullptr;
    }
    if (!n) kfree(*real), *real = nullptr;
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
static uint64_t fresh_page(void) { return pmm_free_bytes() < RESERVE ? 0 : page_zalloc(0); }
static long own(Node *n) /* the initrd's contents become pages of the file's own */
{
    if (!n->ro) return 0;
    uint64_t np = UP(n->size, PAGE) / PAGE, i = 0;
    if (grow(n, np)) return -ENOSPC;
    for (; i < np && (n->pages[i] = fresh_page()); i++) memcpy(P2V(n->pages[i]), n->ro + i * PAGE, MIN(PAGE, n->size - i * PAGE));
    if (i == np) {
        n->ro = nullptr;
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
            if (!n->pages[i] && !(n->pages[i] = fresh_page())) err = -ENOSPC;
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
static long node_truncate(Node *n, uint64_t size)
{
    if (TYPE(n) != S_IFREG || n->made) return TYPE(n) == S_IFDIR ? -EISDIR : -EINVAL;
    if (size > FILE_MAX) return -EFBIG;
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
            if (n->pages[i]) page_put(n->pages[i]), n->pages[i] = 0;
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

static long reg_read(File *f, uint64_t buf, uint64_t n, uint64_t off)
{
    return (f->flags & O_DIRECT) && f->node->vol ? file_direct(f->node, buf, n, off) : node_rw(f->node, buf, n, off, false, true);
}
static long reg_write(File *f, uint64_t buf, uint64_t n, uint64_t off)
{
    bool direct = (f->flags & O_DIRECT) && f->node->vol;
    if (f->node->mode & 06000) ids_off(f->node);
    long r = direct ? file_direct_write(f->node, buf, n, off) : node_rw(f->node, buf, n, off, true, true);
    if (direct) image_stale(f->node);
    long e = r > 0 && (f->flags & O_DSYNC) ? node_sync(f->node) : 0;
    return e ? e : r;
}
static long made_read(File *f, uint64_t buf, uint64_t n, uint64_t off)
{
    size_t len;
    char *t = proc_text(f->node, &len);
    if (!t) return len ? -ENOMEM : -ESRCH;
    n = off < len ? MIN(n, len - off) : 0;
    long r = copy_out(buf, t + off, n) ? -EFAULT : (long)n;
    kfree(t);
    return r;
}
static long made_write(File *f, uint64_t buf, uint64_t n, uint64_t)
{
    char t[32] = "";
    if (copy_in(t, buf, MIN(n, sizeof t - 1))) return -EFAULT;
    long r = proc_write(f->node, t);
    return r ? r : (long)n;
}
/* Where in the machine's memory a program's pages are, a number for each: what a driver in a program has to tell its device. They stay there until
   they are unmapped: nothing here moves memory about. */
static long pagemap_read(File *f, uint64_t buf, uint64_t n, uint64_t off)
{
    if ((off | n) & 7) return -EINVAL;
    Space *s = proc_part(f->node->pid, PART_SPACE);
    if (!s) return 0;
    uint64_t done = 0, va = off / 8 * PAGE, v[64];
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
static const FileOps reg_ops = {.seek = true, .read = reg_read, .write = reg_write}, dir_ops = {.seek = true, .read = dir_read}, made_ops = {.seek = true, .read = made_read, .write = made_write}, path_ops = {0}, pagemap_ops = {.seek = true, .read = pagemap_read},
                     null_ops = {.read = null_read, .write = null_write}, zero_ops = {.read = zero_read, .write = null_write}, full_ops = {.read = zero_read, .write = full_write},
                     random_ops = {.read = random_read, .write = null_write};
static const struct {
    const char *name;
    uint16_t rdev; /* major << 8 | minor, Linux's numbers */
    const FileOps *ops;
} devs[] = {{"null", 0x103, &null_ops},     {"zero", 0x105, &zero_ops}, {"full", 0x107, &full_ops}, {"random", 0x108, &random_ops}, {"urandom", 0x109, &random_ops},
            {"tty", 0x500, &tty_ops},       {"console", 0x501, &tty_ops}, {"ptmx", 0x502, &ptm_ops},  {"vfio/vfio", VFIO_RDEV, &vfio_ops}};

/* mmap with MAP_SHARED: the file's own pages at va, where there is nothing yet, all of them from now on; there is nothing behind its
   end. Only a file in memory has such pages. What fails leaves some, for the caller to take away. */
bool node_shares(File *f, bool write) { return f->ops == &reg_ops && !f->node->vol && (write || !f->node->ro); }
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
        if ((!*pg && !(*pg = fresh_page())) || uvm_common_map(root, va + (at - off), *pg, flags)) err = -ENOMEM;
    }
    if (!err) atomic_store(&n->mapped, true);
    rw_unlock(&n->lock);
    if (!err) image_stale(n);
    return err;
}

typedef struct Pipe {
    Spin lock;
    char *buf;
    uint32_t head, len;
    int files;            /* that have it (pipes_lock); the last takes it along */
    int readers, writers; /* open ends */
    uint32_t reads, writes; /* times each kind of end has been opened */
    uint32_t came, full; /* for poll's stamp */
    WaitQ rwait, wwait;
} Pipe;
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

static long pipe_read(File *f, uint64_t buf, uint64_t n, uint64_t)
{
    Pipe *p = f->priv;
    long r = 0;
    if (!n) return 0;
again:;
    uint64_t fl = spin_lock(&p->lock);
    while (!p->len && p->writers && !(f->flags & O_NONBLOCK))
        if (wq_wait(&p->rwait, &p->lock, 0, ATT_SIG | ATT_KILL) == INTERRUPTED) {
            spin_unlock(&p->lock, fl);
            return -ERESTART;
        }
    if (p->len) {
        /* Copied under the lock: a fault in the process's buffer is fixed up, or gets what is promised there, without sleeping. */
        uint32_t c = (uint32_t)MIN(n, p->len), c1 = MIN(c, PIPE_SIZE - p->head);
        if (copy_out(buf, p->buf + p->head, c1) || copy_out(buf + c1, p->buf, c - c1)) {
            spin_unlock(&p->lock, fl);
            if (ureach(buf, c)) goto again;
            return -EFAULT;
        } else {
            p->head = (p->head + c) % PIPE_SIZE, p->len -= c, r = c;
            wq_wake(&p->wwait, ALL);
            poll_notify();
        }
    } else if (p->writers)
        r = -EAGAIN;
    spin_unlock(&p->lock, fl);
    return r;
}
static long pipe_write(File *f, uint64_t buf, uint64_t n, uint64_t)
{
    Pipe *p = f->priv;
    uint64_t done = 0, fl = spin_lock(&p->lock);
    long err = 0;
    while (done < n && !err) {
        uint32_t room = PIPE_SIZE - p->len, want = (uint32_t)MIN(n - done, PIPE_SIZE);
        if (!p->readers)
            err = -EPIPE;
        else if (!room || (n <= PAGE && room < n)) { /* up to a page goes in whole or not at all */
            p->full++;
            if (f->flags & O_NONBLOCK)
                err = -EAGAIN;
            else if (wq_wait(&p->wwait, &p->lock, 0, ATT_SIG | ATT_KILL) == INTERRUPTED)
                err = -ERESTART;
        } else {
            uint32_t c = MIN(room, want), tail = (p->head + p->len) % PIPE_SIZE, c1 = MIN(c, PIPE_SIZE - tail);
            if (copy_in(p->buf + tail, buf + done, c1) || copy_in(p->buf, buf + done + c1, c - c1))
                err = -EFAULT;
            else {
                p->len += c, done += c, p->came++;
                wq_wake(&p->rwait, ALL);
                poll_notify();
            }
        }
    }
    spin_unlock(&p->lock, fl);
    Thread *t = this_thread();
    if (err == -EPIPE) sig_send(t->proc, t->tid, 13 /* SIGPIPE */, nullptr); /* acted on as the call returns, with the file let go */
    return done ? (long)done : err;
}
static uint32_t pipe_poll(File *f, uint32_t *stamp)
{
    Pipe *p = f->priv;
    uint64_t fl = spin_lock(&p->lock);
    uint32_t m = (f->flags & O_ACCMODE) == O_WRONLY ? (PIPE_SIZE - p->len >= PAGE ? POLLOUT : 0) | (p->readers ? 0 : POLLERR)
                                                    : (p->len ? POLLIN : 0) | (p->writers || p->writes == f->off ? 0 : POLLHUP);
    if ((f->flags & O_ACCMODE) == 2 && PIPE_SIZE - p->len >= PAGE) m |= POLLOUT; /* (one with a name, open for both) */
    stamp[0] = p->came, stamp[1] = p->full;
    spin_unlock(&p->lock, fl);
    return m;
}
static Spin pipes_lock; /* every Node's pipe, every Pipe's files */
static Pipe *pipe_new(int files)
{
    Pipe *p = kzalloc(sizeof *p);
    uint64_t pa = p ? page_alloc(4) : 0; /* PIPE_SIZE */
    if (!pa) return kfree(p), nullptr;
    p->buf = P2V(pa), p->files = files;
    return p;
}
static void pipe_free(Pipe *p)
{
    if (p) page_free(V2P(p->buf), 4), kfree(p);
}
static void pipe_put(File *f)
{
    Pipe *p = f->priv;
    uint64_t fl = spin_lock(&pipes_lock);
    bool last = !--p->files;
    if (last && f->node) f->node->pipe = nullptr;
    spin_unlock(&pipes_lock, fl);
    f->priv = nullptr;
    if (last) pipe_free(p);
}
static void pipe_close(File *f)
{
    Pipe *p = f->priv;
    if (!p) return; /* it never came to be open */
    uint32_t acc = f->flags & O_ACCMODE;
    uint64_t fl = spin_lock(&p->lock);
    p->readers -= acc != O_WRONLY, p->writers -= acc != O_RDONLY;
    wq_wake(&p->rwait, ALL), wq_wake(&p->wwait, ALL);
    spin_unlock(&p->lock, fl);
    poll_notify();
    pipe_put(f);
}
static const FileOps pipe_ops = {.read = pipe_read, .write = pipe_write, .close = pipe_close, .poll = pipe_poll};
/* A pipe with a name, being opened: each kind of end waits until there is the other, even if that has gone again by the time we
   look. With O_NONBLOCK reading goes ahead and writing is refused. On an error the caller lets go of f, which undoes the rest. */
static long pipe_open(File *f)
{
    uint32_t acc = f->flags & O_ACCMODE;
    long r = 0;
    Pipe *mine = pipe_new(0), *p;
    if (!mine) return -ENOMEM;
    uint64_t fl = spin_lock(&pipes_lock);
    if (!f->node->pipe) f->node->pipe = mine, mine = nullptr;
    p = f->priv = f->node->pipe, p->files++;
    spin_unlock(&pipes_lock, fl);
    pipe_free(mine);
    fl = spin_lock(&p->lock);
    bool wait = !f->node->unnamed; /* (one without a name has had both ends from the start) */
    if (wait && acc == O_WRONLY && (f->flags & O_NONBLOCK) && !p->readers) {
        spin_unlock(&p->lock, fl);
        pipe_put(f);
        return -ENXIO;
    }
    if (acc != O_WRONLY) p->readers++, p->reads++, wq_wake(&p->wwait, ALL);
    if (acc != O_RDONLY) p->writers++, p->writes++, wq_wake(&p->rwait, ALL);
    if (wait && acc == O_RDONLY && !p->writers) {
        uint32_t seen = p->writes;
        if (f->flags & O_NONBLOCK) f->off = seen; /* nobody has hung up on it yet (pipe_poll) */
        else
            while (!r && p->writes == seen) r = wq_wait(&p->rwait, &p->lock, 0, ATT_SIG | ATT_KILL) == INTERRUPTED ? -ERESTART : 0;
    } else if (wait && acc == O_WRONLY && !p->readers)
        for (uint32_t seen = p->reads; !r && p->reads == seen;) r = wq_wait(&p->wwait, &p->lock, 0, ATT_SIG | ATT_KILL) == INTERRUPTED ? -ERESTART : 0;
    spin_unlock(&p->lock, fl);
    poll_notify();
    return r;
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
    if (f->ops->close) f->ops->close(f);
    locks_drop(f, f);
    if (f->node) node_put(f->node);
    kfree(f);
}

/* ---- a process's open files ---- */

File *fd_get(Proc *p, uint64_t fd)
{
    Files *fs = p->files;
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
    if (old) locks_drop(old, fs), file_put(old);
    return ok ? (long)i : -EMFILE;
}
long fd_install(Proc *p, File *f, bool cloexec) { return fd_put(p->files, f, 0, -1, cloexec); }
static long fd_close(Files *fs, uint64_t fd)
{
    uint64_t fl = spin_lock(&fs->lock);
    File *f = fd < fs->n ? fs->fd[fd] : nullptr;
    if (f) fs->fd[fd] = nullptr;
    spin_unlock(&fs->lock, fl);
    if (f) locks_drop(f, fs), file_put(f);
    return f ? 0 : -EBADF;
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
    long err;
    Files *fs = files_empty();
    Node *n = fs ? kwalk("/dev/console", &err) : nullptr;
    File *f = n ? file_new(&tty_ops, 2 /* read and write */ | O_NOCTTY, n) : nullptr;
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
        if (fs->fd[i]) locks_drop(fs->fd[i], fs), file_put(fs->fd[i]);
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

static long open_node(Proc *p, Node *n /* its reference is taken */, uint64_t flags, bool new /* it has just been made: it is not asked whether it may be opened */)
{
    uint32_t acc = flags & O_ACCMODE;
    const FileOps *ops = TYPE(n) == S_IFREG ? (n->made == PID_PAGEMAP ? &pagemap_ops : n->made == SYS_BAR ? &vfio_bar_ops : n->made ? &made_ops : &reg_ops) : TYPE(n) == S_IFDIR ? &dir_ops : TYPE(n) == S_IFIFO ? &pipe_ops : TYPE(n) == S_IFBLK ? &blk_ops : nullptr;
    for (unsigned i = 0; TYPE(n) == S_IFCHR && i < countof(devs); i++)
        if (devs[i].rdev == n->rdev) ops = devs[i].ops;
    if (TYPE(n) == S_IFCHR && n->rdev >> 8 == VFIO_GROUP_MAJOR) ops = &vfio_group_ops;
    if (TYPE(n) == S_IFCHR && (n->rdev >> 8 & 0xfff) == PTS_MAJOR) ops = &tty_ops;
    if (flags & O_PATH) ops = &path_ops, flags &= O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC, acc = 0; /* only the place, to start from or to ask about */
    long r = TYPE(n) == S_IFLNK && ops != &path_ops ? -ELOOP : (flags & O_DIRECTORY) && TYPE(n) != S_IFDIR ? -ENOTDIR : TYPE(n) == S_IFDIR && (acc || (flags & O_CREAT)) ? -EISDIR : TYPE(n) == S_IFSOCK && !ops ? -ENXIO : !ops ? -ENODEV : 0;
    if (!r && !new && ops != &path_ops) r = node_may(n, (acc == O_RDONLY ? 4 : acc == O_WRONLY ? 2 : 6) | (flags & O_TRUNC ? 2 : 0));
    if (!r && (n->made == PID_ENVIRON || n->made == PID_MAPS || n->made == PID_PAGEMAP) && ops != &path_ops && !proc_sees(n->pid)) r = -EACCES;
    if (!r && TYPE(n) == S_IFREG && (flags & O_TRUNC) && acc) ids_off(n);
    if (!r && TYPE(n) == S_IFREG && (flags & O_TRUNC) && acc && !(n->made && (n->mode & 0200))) r = node_truncate(n, 0);
    File *f = r ? nullptr : file_new(ops, (uint32_t)flags & ~(O_CREAT | O_EXCL | O_TRUNC | O_CLOEXEC), n);
    if (!f) {
        node_put(n);
        return r ? r : -ENOMEM;
    }
    if (ops == &pipe_ops) r = pipe_open(f);
    if (ops == &blk_ops) r = blk_open(f);
    if (ops == &tty_ops || ops == &ptm_ops) r = tty_open(f);
    if (ops == &vfio_ops || ops == &vfio_group_ops || ops == &vfio_bar_ops) r = vfio_open(f);
    if (r || (r = fd_put(p->files, f, 0, -1, flags & O_CLOEXEC)) < 0) file_put(f);
    return r;
}
/* The directory a new name goes into and that name, or, if there is such a file, the file; through whatever links the path ends in. */
static long open_new(Proc *p, uint64_t dirfd, char *path /* PATH_MAX */, uint64_t flags, uint32_t mode, Node **n, bool *new)
{
    char leaf[NAME_MAX + 1], *mine;
    long err = 0;
    Node *base = nullptr, *dir;
    for (int links = 0;; links++) {
        if (!base) dir = resolve_here(p, dirfd, path, true, leaf, &err);
        else mutex_lock(&tree), dir = walk(base, path, true, leaf, &err), mutex_unlock(&tree), node_put(base);
        if (!dir) return err;
        mutex_lock(&tree);
        if (dots(leaf) || !leaf[0]) *n = node_ref(dir);
        else *n = walk(dir, leaf, false, nullptr, &err);
        if (*n && TYPE(*n) == S_IFLNK && !(flags & (O_NOFOLLOW | O_EXCL))) {
            Node *l = *n;
            size_t len;
            const char *to;
            if ((*n = walk(dir, leaf, true, nullptr, &err)) || err != -ENOENT || l->made || links == 8) {
                if (!*n && links == 8) err = -ELOOP;
                node_put(l);
                break;
            }
            to = points_to(l, &len, &mine, &err), err = to && len < PATH_MAX ? 0 : -ENAMETOOLONG;
            if (!err) memcpy(path, to, len), path[len] = 0;
            mutex_unlock(&tree);
            node_put(l);
            if (err) return node_put(dir), err;
            base = dir;
            continue; /* what the link says is to be made */
        }
        if (*n || err != -ENOENT) {
            if (*n && (flags & O_EXCL)) node_put(*n), *n = nullptr, err = -EEXIST;
            break;
        }
        if (!dir->nlink) {
        } else if ((err = can_change(dir)) || (err = node_may(dir, 3))) {
        } else if (!(*n = node_in(dir, S_IFREG | (mode & 07777 & ~p->umask), 0)) || !link(dir, leaf, *n)) {
            if (*n) node_put(*n), *n = nullptr;
            err = -ENOMEM;
        } else
            *new = true;
        break;
    }
    mutex_unlock(&tree);
    node_put(dir);
    return *n ? 0 : err;
}
static long sys_open(Proc *p, uint64_t dirfd, uint64_t upath, uint64_t flags, uint64_t mode)
{
    long err = 0;
    Node *n = nullptr;
    bool new = false;
    if ((flags & O_CREAT) && !(flags & O_PATH)) {
        char *path = kmalloc(PATH_MAX);
        if (!path) return -ENOMEM;
        if ((err = copy_str(path, upath, PATH_MAX)) >= 0) err = open_new(p, dirfd, path, flags, (uint32_t)mode, &n, &new);
        kfree(path);
    } else
        n = resolve(p, dirfd, upath, !(flags & O_NOFOLLOW), nullptr, &err);
    return n ? open_node(p, n, flags, new) : err;
}
static long sys_openat2(Proc *p, uint64_t dirfd, uint64_t upath, uint64_t uhow, uint64_t size)
{
    uint64_t v[3]; /* flags, mode, what the way there may not be */
    if (size < sizeof v) return -EINVAL;
    if (copy_in(v, uhow, sizeof v)) return -EFAULT;
    if (v[2] & 32 /* only what is in memory anyway */) return -EAGAIN;
    if (v[2] & ~31ull || (v[2] & 24) == 24 || v[0] >> 32 || (v[1] && !(v[0] & (O_CREAT | 0x400000)))) return -EINVAL;
    Thread *t = this_thread();
    t->walk_how = (uint32_t)v[2];
    long r = sys_open(p, dirfd, upath, v[0], v[1]);
    t->walk_how = 0;
    return r;
}

static long sys_memfd(Proc *p, uint64_t uname, uint64_t flags) /* memfd_create: a file in memory, without a name in the tree */
{
    enum { CLOEXEC = 1, SEALING = 2 /* (there are no seals: fcntl says so) */, EXEC = 16 };
    char name[250];
    long r = copy_str(name, uname, sizeof name);
    if (r < 0 || (flags & ~(uint64_t)(CLOEXEC | SEALING | EXEC))) return r == -EFAULT ? r : -EINVAL;
    Node *n = node_new(S_IFREG | 0777, nullptr);
    if (n && (n->link = kmalloc((size_t)r + 1))) memcpy(n->link, name, (size_t)r), n->link[r] = 0;
    if (n) n->unnamed = true;
    return n ? open_node(p, n, 2 | (flags & CLOEXEC ? O_CLOEXEC : 0), true) : -ENOMEM;
}

static long rw(Proc *p, uint64_t fd, uint64_t buf, uint64_t n, bool write, const uint64_t *at /* pread, pwrite: where */)
{
    File *f = fd_get(p, fd);
    if (!f) return -EBADF;
    long (*op)(File *, uint64_t, uint64_t, uint64_t) = write ? f->ops->write : f->ops->read;
    uint32_t acc = f->flags & O_ACCMODE;
    long r;
    n = MIN(n, 0x7ffff000);
    if ((write ? !acc : acc == O_WRONLY) || f->ops == &path_ops)
        r = -EBADF;
    else if (!op)
        r = f->ops == &dir_ops && !write ? -EISDIR : -EINVAL;
    else if (!f->ops->seek)
        r = at ? -ESPIPE : op(f, buf, n, 0);
    else if (at)
        r = op(f, buf, n, *at);
    else {
        mutex_lock(&f->lock);
        uint64_t off = write && (f->flags & O_APPEND) ? f->node->size : f->off;
        if ((r = op(f, buf, n, off)) > 0) f->off = off + (uint64_t)r;
        mutex_unlock(&f->lock);
    }
    file_put(f);
    return r;
}
static long rwv(Proc *p, uint64_t fd, uint64_t iov, uint64_t n, bool write, const uint64_t *at)
{
    long total = 0;
    if (n > 1024) return -EINVAL;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t v[2], pos = at ? *at + (uint64_t)total : 0;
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
        long c = node_rw(in->node, (uint64_t)b, MIN(n - done, PAGE << ORDER), from + done, false, false), w;
        if (c <= 0) {
            err = c;
            break;
        }
        if (reg) {
            if (!oat) mutex_lock(&out->lock);
            uint64_t at = oat ? *oat + done : out->flags & O_APPEND ? out->node->size : out->off;
            w = node_rw(out->node, (uint64_t)b, (uint64_t)c, at, true, false);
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
    File *in = fd_get(p, ifd), *out = in ? fd_get(p, ofd) : nullptr;
    long r = !out ? -EBADF : range && (out->flags & O_APPEND) ? -EBADF : range && (in->ops != &reg_ops || out->ops != &reg_ops) ? -EINVAL : 0;
    if (!r && in->node == out->node) { /* not onto itself */
        uint64_t a = uiat ? iat : in->off, b = uoat ? oat : out->off;
        if (in == out && !uiat && !uoat) r = -EINVAL;
        else if (a < b + n && b < a + n) r = -EINVAL;
    }
    if (!r) r = copy_between(in, uiat ? &iat : nullptr, out, uoat ? &oat : nullptr, n);
    if (r > 0 && ((uiat && copy_out(uiat, &iat, 8)) || (uoat && copy_out(uoat, &oat, 8)))) r = -EFAULT;
    if (in) file_put(in);
    if (out) file_put(out);
    return r;
}
static long sys_lseek(Proc *p, uint64_t fd, uint64_t off, uint64_t whence)
{
    File *f = fd_get(p, fd);
    if (!f) return -EBADF;
    long r = -ESPIPE;
    if (f->ops->seek) {
        mutex_lock(&f->lock);
        uint64_t base = whence == 0 ? 0 : whence == 1 ? f->off : whence == 2 ? f->node->size : ~0ull;
        if (base == ~0ull || (int64_t)(base + off) < 0)
            r = -EINVAL;
        else
            r = (long)(f->off = base + off);
        mutex_unlock(&f->lock);
    }
    file_put(f);
    return r;
}

typedef struct {
    uint64_t dev, ino, nlink;
    uint32_t mode, uid, gid, pad;
    uint64_t rdev, size, blksize, blocks, times[6], unused[3];
} Stat;
static_assert(sizeof(Stat) == 144);
static void stat_node(Stat *s, Node *n)
{
    uint64_t sec = n->mtime / 1000000000, ns = n->mtime % 1000000000;
    uint32_t uid, gid;
    node_owner(n, &uid, &gid);
    *s = (Stat){.dev = n->vol ? n->vol->dev : n->made ? 250 : 1, .ino = n->ino, .nlink = n->nlink + (TYPE(n) == S_IFDIR), .mode = n->mode, .uid = uid, .gid = gid, .rdev = n->made ? 0 : n->rdev, .size = TYPE(n) == S_IFBLK ? 0 : n->size,
                .blksize = PAGE, .blocks = n->vol ? n->nmapped * (PAGE / 512) : TYPE(n) == S_IFBLK ? 0 : UP(n->size, 512) / 512, .times = {sec, ns, sec, ns, sec, ns}};
}
static long stat_out(uint64_t ust, Node *n, File *f)
{
    Stat s = {.dev = 2, .ino = (uint64_t)f >> 6, .nlink = 1, .mode = f && sock_is(f) ? S_IFSOCK | 0777 : S_IFIFO | 0600, .blksize = PAGE};
    if (n) stat_node(&s, n);
    else if (f && !sock_is(f)) s.mode = 0600; /* (what is of no kind) */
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
    if ((flags & AT_EMPTY_PATH) && (!upath || (!copy_in(&c, upath, 1) && !c)) && (int)dirfd >= 0) return sys_fstat(p, dirfd, ust);
    Node *n = resolve(p, dirfd, upath, !(flags & AT_SYMLINK_NOFOLLOW), nullptr, &err);
    if (!n) return err;
    err = stat_out(ust, n, nullptr);
    node_put(n);
    return err;
}
static long sys_statx(Proc *p, uint64_t dirfd, uint64_t upath, uint64_t flags, uint64_t ubuf)
{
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
    Node *n = f ? (f->node ? node_ref(f->node) : nullptr) : resolve(p, dirfd, upath, !(flags & AT_SYMLINK_NOFOLLOW), nullptr, &err);
    if (f && !n) s = (Stat){.dev = 2, .ino = (uint64_t)f >> 6, .nlink = 1, .mode = sock_is(f) ? S_IFSOCK | 0777 : 0600};
    if (f) file_put(f);
    if (!n && !f) return err ? err : -EBADF;
    if (n) stat_node(&s, n);
    if (n && n->vol && TYPE(n) == S_IFREG) x.mask |= 0x2000, x.direct_memory = x.direct_offset = PAGE; /* what O_DIRECT has to be aligned to, to be that */
    if (n) node_put(n);
    x.uid = s.uid, x.gid = s.gid, x.nlink = (uint32_t)s.nlink, x.mode = (uint16_t)s.mode, x.ino = s.ino, x.size = s.size, x.blocks = s.blocks;
    x.atime.sec = x.btime.sec = x.ctime.sec = x.mtime.sec = (int64_t)s.times[0];
    x.atime.nsec = x.btime.nsec = x.ctime.nsec = x.mtime.nsec = (uint32_t)s.times[1];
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
    Node *n = (flags & AT_EMPTY_PATH) && is_empty(upath) ? node_of(p, dirfd) : resolve(p, dirfd, upath, !(flags & AT_SYMLINK_NOFOLLOW), nullptr, &err);
    if (n) err = node_may(n, (uint32_t)mode), node_put(n);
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
    long r = dir && TYPE(dir) == S_IFDIR ? 0 : -ENOTDIR;
    uint64_t pos = 0;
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
    file_put(f);
    return r ? r : (long)pos;
}

/* A new name in the tree for a new directory, pipe or empty file, a symbolic link (target non-null) or an existing node (hard link). */
static long make_in(Node *dir /* its reference is taken */, const char *leaf, uint32_t mode, char *target, Node *existing, uint64_t rdev, Node **made /* or null: with a reference */)
{
    long err;
    Node *n = nullptr;
    mutex_lock(&tree);
    if (!leaf[0] || dots(leaf) || find(dir, leaf))
        err = -EEXIST;
    else if (!dir->nlink)
        err = -ENOENT;
    else if (existing && existing->vol != dir->vol)
        err = -EXDEV;
    else if ((err = can_change(dir)) || (err = node_may(dir, 3))) {
    } else if (!(n = existing ? node_ref(existing) : node_in(dir, mode, rdev)))
        err = -ENOMEM;
    else {
        if (target) {
            n->link = target, n->size = strlen(target);
            if (n->vol) mutex_lock(&n->vol->lock), log_target(n), mutex_unlock(&n->vol->lock);
        }
        if (!link(dir, leaf, n)) n->link = nullptr, err = -ENOMEM;
    }
    mutex_unlock(&tree);
    if (made && !err) *made = n;
    else if (n) node_put(n);
    node_put(dir);
    return err;
}
static long sys_make(Proc *p, uint64_t dirfd, uint64_t upath, uint32_t mode, char *target, Node *existing, uint64_t rdev)
{
    char leaf[NAME_MAX + 1];
    long err;
    Node *dir = resolve(p, dirfd, upath, true, leaf, &err);
    return dir ? make_in(dir, leaf, mode, target, existing, rdev, nullptr) : err;
}
long node_local(Proc *p, const char *path, bool make, Node **n)
{
    char leaf[NAME_MAX + 1];
    long err = 0;
    Node *at = resolve_here(p, (uint64_t)AT_FDCWD, path, true, make ? leaf : nullptr, &err);
    if (!at) return err;
    if (make) return make_in(at, leaf, S_IFSOCK | (0777 & ~p->umask), nullptr, nullptr, 0, n);
    if ((err = node_may(at, 2))) return node_put(at), err;
    return *n = at, 0;
}
static long sys_mknod(Proc *p, uint64_t dirfd, uint64_t upath, uint32_t mode, uint64_t rdev)
{
    if (!(mode & S_IFMT)) mode |= S_IFREG;
    uint32_t kind = mode & S_IFMT;
    bool dev = kind == S_IFCHR || kind == S_IFBLK;
    if (kind != S_IFREG && kind != S_IFIFO && kind != S_IFSOCK && !dev) return kind == S_IFDIR ? -EPERM : -EINVAL;
    if (dev && !can(CAP_MKNOD)) return -EPERM;
    return sys_make(p, dirfd, upath, kind | (mode & 07777 & ~p->umask), nullptr, nullptr, dev ? (uint32_t)rdev : 0);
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
    Node *n = (flags & AT_EMPTY_PATH) && is_empty(uold) ? (err = -EBADF, node_of(p, odirfd)) : resolve(p, odirfd, uold, flags & FOLLOW, nullptr, &err);
    if (!n) return err;
    /* another's file gets no name from somebody who could not write it anyway, or who could run it as its owner for ever */
    bool ok = TYPE(n) != S_IFDIR && (node_mine(n) || (TYPE(n) == S_IFREG && !(n->mode & 04000) && (n->mode & 02010) != 02010 && !node_may(n, 6)));
    err = !ok ? -EPERM : sys_make(p, ndirfd, unew, 0, nullptr, n, 0);
    node_put(n);
    return err;
}
static long sys_unlink(Proc *p, uint64_t dirfd, uint64_t upath, uint64_t flags)
{
    char leaf[NAME_MAX + 1];
    long err;
    Node *dir = resolve(p, dirfd, upath, true, leaf, &err);
    if (!dir) return err;
    mutex_lock(&tree);
    Ent *e = ent_find(dir, leaf, strlen(leaf));
    Node *n = e ? e->node : nullptr;
    bool rmdir = flags & AT_REMOVEDIR, isdir = n && TYPE(n) == S_IFDIR;
    if (!leaf[0] || dots(leaf))
        err = rmdir ? -EINVAL : -EISDIR;
    else if (!n)
        err = -ENOENT;
    else if ((err = may_remove(dir, n))) {
    } else if (rmdir != isdir)
        err = rmdir ? -ENOTDIR : -EISDIR;
    else if (fixed(n))
        err = -EBUSY;
    else if (n->ents)
        err = -ENOTEMPTY;
    else if (!(err = can_change(dir)))
        ent_remove(dir, e);
    mutex_unlock(&tree);
    node_put(dir);
    return err;
}
static long sys_rename(Proc *p, uint64_t odirfd, uint64_t uold, uint64_t ndirfd, uint64_t unew, uint64_t flags)
{
    char oleaf[NAME_MAX + 1], nleaf[NAME_MAX + 1];
    long err;
    if (flags & ~1ull) return -EINVAL;
    Node *od = resolve(p, odirfd, uold, true, oleaf, &err), *nd = od ? resolve(p, ndirfd, unew, true, nleaf, &err) : nullptr;
    if (!nd) {
        if (od) node_put(od);
        return err;
    }
    Ent *e = ent_new(nleaf, strlen(nleaf));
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
    Node *n = op ? op->node : nullptr, *over = np ? np->node : nullptr;
    bool ndir = n && TYPE(n) == S_IFDIR, odir = over && TYPE(over) == S_IFDIR;
    err = !e ? -ENOMEM : !oleaf[0] || !nleaf[0] || dots(oleaf) || dots(nleaf) ? -EINVAL : !n || !nd->nlink ? -ENOENT : 0;
    if (!err) err = may_remove(od, n);
    if (!err) err = over ? may_remove(nd, over) : node_may(nd, 3);
    if (!err && ndir && od != nd) err = node_may(n, 2); /* its ".." is another */
    if (!err) err = fixed(n) || (over && fixed(over)) ? -EBUSY : n->vol != nd->vol ? -EXDEV : can_change(nd);
    for (Node *a = nd; !err && a; a = a->parent)
        if (a == n) err = -EINVAL; /* a directory into itself */
    if (!err && over && over != n) err = flags & 1 ? -EEXIST : odir != ndir ? (odir ? -EISDIR : -ENOTDIR) : over->ents ? -ENOTEMPTY : 0;
    if (!err && over != n) {
        node_ref(n);
        if (over) ent_remove(nd, np);
        ent_remove(od, op);
        ent_attach(nd, e, n), e = nullptr;
        node_put(n);
    }
    mutex_unlock(&tree);
    kfree(e);
    node_put(od), node_put(nd);
    return err;
}
static long sys_readlink(Proc *p, uint64_t dirfd, uint64_t upath, uint64_t ubuf, uint64_t cap)
{
    long err = -ENOENT;
    Node *n = is_empty(upath) ? node_of(p, dirfd) : resolve(p, dirfd, upath, false, nullptr, &err);
    if (!n) return err;
    if (TYPE(n) != S_IFLNK || !cap) return node_put(n), -EINVAL;
    size_t c = 0;
    char *mine;
    mutex_lock(&tree);
    const char *s = points_to(n, &c, &mine, &err);
    mutex_unlock(&tree);
    c = MIN(cap, c);
    if (s) err = copy_out(ubuf, s, c) ? -EFAULT : (long)c;
    kfree(mine), node_put(n);
    return err;
}
static long sys_chdir(Proc *p, Node *n /* its reference is taken */)
{
    long err = TYPE(n) != S_IFDIR ? -ENOTDIR : node_may(n, 1);
    if (err) return node_put(n), err;
    uint64_t f = spin_lock(&p->sig);
    Node *old = p->cwd;
    p->cwd = n;
    spin_unlock(&p->sig, f);
    node_put(old);
    return 0;
}
static long sys_chroot(Proc *p, uint64_t upath)
{
    long err;
    Node *n = resolve(p, (uint64_t)AT_FDCWD, upath, true, nullptr, &err);
    if (!n) return err;
    if ((err = TYPE(n) != S_IFDIR ? -ENOTDIR : node_may(n, 1) ? -EACCES : !can(CAP_SYS_CHROOT) ? -EPERM : 0)) return node_put(n), err;
    mutex_lock(&tree);
    uint64_t f = spin_lock(&p->sig);
    Node *old = p->root;
    p->root = n;
    spin_unlock(&p->sig, f);
    mutex_unlock(&tree);
    node_put(old);
    return 0;
}
static long sys_getcwd(Proc *p, uint64_t ubuf, uint64_t cap)
{
    long r;
    Node *cwd = proc_cwd(p);
    mutex_lock(&tree);
    char *s = spell(cwd, nullptr, &r);
    mutex_unlock(&tree);
    node_put(cwd);
    if (!s) return r;
    size_t l = strlen(s) + 1;
    r = l > cap ? -ERANGE : copy_out(ubuf, s, l) ? -EFAULT : (long)l;
    kfree(s);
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
    case 4: f->flags = (f->flags & ~(uint32_t)(O_APPEND | O_NONBLOCK | O_DIRECT)) | (arg & (O_APPEND | O_NONBLOCK | O_DIRECT)); break;
    case 5: case 6: case 7: case 36: case 37: case 38: r = locks_fcntl(p, f, fd, cmd, arg); break;
    case 1032: r = f->ops == &pipe_ops ? PIPE_SIZE : -EBADF; break;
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
    File *f = fd_get(p, old);
    if (!f) return -EBADF;
    if (old == new) return file_put(f), dup3 ? -EINVAL : (long)old;
    long r = fd_put(p->files, f, 0, (long)MIN(new, FD_MAX), flags & O_CLOEXEC);
    if (r < 0) file_put(f);
    return r;
}
static long sys_pipe(Proc *p, uint64_t ufds, uint64_t flags)
{
    Pipe *pi = pipe_new(2);
    Node *n = pi ? node_new(S_IFIFO | 0600, nullptr) : nullptr; /* it can be opened again, by way of /proc */
    File *r = n ? file_new(&pipe_ops, flags & O_NONBLOCK, n) : nullptr, *w = r ? file_new(&pipe_ops, O_WRONLY | (flags & O_NONBLOCK), n) : nullptr;
    if (!w) {
        pipe_free(pi), kfree(r);
        if (n) node_put(n);
        return -ENOMEM;
    }
    n->pipe = pi, n->unnamed = true, node_ref(n);
    pi->readers = pi->writers = pi->reads = pi->writes = 1;
    r->priv = w->priv = pi;
    return fd_install2(p, (File *[2]){r, w}, flags & O_CLOEXEC, ufds);
}
static long sys_truncate(Proc *p, uint64_t fd, uint64_t upath, uint64_t size)
{
    long err = 0;
    File *f = upath ? nullptr : fd_get(p, fd);
    Node *n = upath ? resolve(p, (uint64_t)AT_FDCWD, upath, true, nullptr, &err) : f && f->node ? node_ref(f->node) : nullptr;
    bool writable = !f || (f->flags & O_ACCMODE);
    if (f) file_put(f);
    if (!n) return err ? err : f ? -EINVAL : -EBADF;
    if (!writable) err = -EINVAL;
    else if (!upath || !(err = node_may(n, 2))) ids_off(n), err = node_truncate(n, size);
    node_put(n);
    return err;
}
static long new_owner(Node *n, uint32_t uid, uint32_t gid) /* ~0: as it is */
{
    bool mine = my_uid() == n->uid, any = can(CAP_CHOWN);
    if (n->made) return -EPERM;
    if (uid != ~0u && !any && !(mine && uid == n->uid)) return -EPERM;
    if (gid != ~0u && !any && !(mine && (gid == n->gid || in_group(gid)))) return -EPERM;
    if (uid != ~0u) n->uid = uid;
    if (gid != ~0u) n->gid = gid;
    if (TYPE(n) != S_IFDIR) n->mode &= ~(04000 | (n->mode & 010 ? 02000u : 0u)); /* it does not run as somebody it was not made for */
    return 0;
}
/* What only changes a node's attributes: chmod, chown, utimensat. */
static long sys_attr(Proc *p, uint64_t fd, uint64_t dirfd, uint64_t upath, bool follow, const uint32_t *mode, const uint32_t *own, uint64_t utimes, bool touch)
{
    long err = 0;
    uint64_t t[4] = {0, 0x3fffffff, 0, 0x3fffffff}; /* access and modification, each "now" */
    File *f = upath ? nullptr : fd_get(p, fd);
    Node *n = upath ? resolve(p, dirfd, upath, follow, nullptr, &err) : f && f->node ? node_ref(f->node) : nullptr;
    if (f) file_put(f);
    if (!n) return err ? err : f && !upath ? 0 /* a socket */ : -EBADF;
    if (touch && utimes && copy_in(t, utimes, sizeof t)) err = -EFAULT;
    else if (mode) err = TYPE(n) == S_IFLNK ? -EOPNOTSUPP /* a link has none of its own */ : n->made || !node_mine(n) ? -EPERM : 0;
    else if (touch && !node_mine(n)) err = t[1] != 0x3fffffff || t[3] != 0x3fffffff ? -EPERM : node_may(n, 2);
    if (mode && !err) n->mode = (n->mode & S_IFMT) | (*mode & (!(*mode & 02000) || in_group(n->gid) || can(CAP_FSETID) ? 07777 : 05777));
    if (own) err = new_owner(n, own[0], own[1]);
    if (touch && !err && t[3] != 0x3ffffffe /* leave it */) n->mtime = t[3] == 0x3fffffff ? wall_ns() : t[2] * 1000000000 + t[3];
    if (!err) told(n);
    node_put(n);
    return err;
}
static long sys_statfs(Node *n, uint64_t ubuf) /* n: null, or a reference to be taken */
{
    Vol *v = n ? n->vol : nullptr;
    bool made = n && n->made && n->made != SYS_BAR;
    if (n) node_put(n);
    if (v) {
        long left = atomic_load(&v->nfree) - atomic_load(&v->promised), files = left - (long)v->margin;
        uint64_t f = (uint64_t)MAX(left, 0), av = (uint64_t)MAX(files, 0);
        return copy_out(ubuf, (uint64_t[15]){0x316c6f76, PAGE, v->nblocks, f, av, 1 << 30, 1 << 30, v->dev, NAME_MAX, PAGE}, 120);
    }
    if (made) return copy_out(ubuf, (uint64_t[15]){0x9fa0 /* /proc */, PAGE, [8] = NAME_MAX, PAGE}, 120);
    uint64_t s[15] = {0x01021994 /* a file system in memory */, PAGE, pmm_total_bytes() / PAGE, pmm_free_bytes() / PAGE, pmm_free_bytes() / PAGE,
                      1 << 20, 1 << 20, 0, NAME_MAX, PAGE};
    return copy_out(ubuf, s, sizeof s);
}

/* Attributes with names (setfattr): no file has any, or can have. nr: 188 to 199, set, get, list and remove, each for a path, a link and a file. */
static long sys_xattr(Proc *p, uint64_t nr, uint64_t what)
{
    long err = -EBADF;
    uint64_t kind = (nr - 188) / 3, by = (nr - 188) % 3;
    Node *n = by == 2 ? node_of(p, what) : resolve(p, (uint64_t)AT_FDCWD, what, by == 0, nullptr, &err);
    if (!n) return err;
    node_put(n);
    return kind == 1 ? -ENODATA : kind == 2 ? 0 : -EOPNOTSUPP;
}
/* What is only advice, or not to be had here. */
static long sys_hint(Proc *p, uint64_t nr, uint64_t fd, uint64_t flags)
{
    File *f = fd_get(p, fd);
    if (!f) return -EBADF;
    long r = !f->node || TYPE(f->node) == S_IFIFO ? -ESPIPE : nr == 285 ? -EOPNOTSUPP /* fallocate: the C library then writes it all */ : nr == 277 && flags ? node_sync(f->node) : 0;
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
    if (uts) deadline = poll_deadline(ts[0] * 1000000000 + ts[1]);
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

/* ---- volumes in the tree ---- */

bool fs_mount(Vol *v, const char *name, const char *other)
{
    mutex_lock(&tree);
    if (find(root, name)) name = other;
    bool ok = !find(root, name) && link(root, name, v->root);
    if (ok) v->at = ent_find(root, name, strlen(name)), strlcpy(v->label, name, sizeof v->label);
    mutex_unlock(&tree);
    return ok;
}
long fs_mount_at(Vol *v, Node *over)
{
    mutex_lock(&tree);
    Ent *e = over->parent && over != root ? over->parent->ents : nullptr;
    while (e && e->node != over) e = e->next;
    long r = over->vol ? (fixed(over) ? -EBUSY : -EINVAL) /* (a volume's names are what its disk has) */ : over == root ? -EBUSY : !e ? -ENOENT : 0;
    if (!r) {
        v->at = e, v->covered = over, e->node = node_ref(v->root); /* the name's reference is v's now */
        v->root->nlink++, v->root->parent = over->parent;
        strlcpy(v->label, e->name, MIN(sizeof v->label, (size_t)e->len + 1));
    }
    mutex_unlock(&tree);
    return r;
}
void fs_unmount(Vol *v)
{
    if (!v->covered) {
        ent_remove(v->root->parent, v->at);
        return;
    }
    v->at->node = v->covered, v->covered = nullptr;
    v->root->nlink--, v->root->parent = nullptr;
    node_put(v->root);
}
size_t fs_mounts(char *t, size_t cap, bool info)
{
    char *path = kmalloc(PATH_MAX), *end = path + PATH_MAX - 1;
    long err;
    size_t n = (size_t)ksnprintf(t, cap, info ? "20 1 0:1 / / rw,relatime - tmpfs tmpfs rw\n21 20 0:250 / /proc rw,relatime - proc proc rw\n" : "tmpfs / tmpfs rw,relatime 0 0\nproc /proc proc rw,relatime 0 0\n");
    int id = 22;
    if (!path) return n;
    *end = 0;
    mutex_lock(&tree);
    for (Vol *v = vols; v; v = v->next) {
        const char *s = path_to(v->root, end, &err), *how = atomic_load(&v->failed) ? "ro" : "rw";
        if (!s) continue; /* something has been mounted over a directory that it is under */
        n += info ? (size_t)ksnprintf(t + n, cap - n, "%d 20 %lu:%lu / ", id++, v->dev >> 8 & 0xfff, (v->dev & 0xff) | (v->dev >> 12 & ~0xfful)) : (size_t)ksnprintf(t + n, cap - n, "/dev/%s ", v->b->name);
        for (; *s; s++)
            if (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\\') n += (size_t)ksnprintf(t + n, cap - n, "\\0%c%c", '0' + (*s >> 3 & 7), '0' + (*s & 7));
            else t[n++] = *s;
        n += info ? (size_t)ksnprintf(t + n, cap - n, " %s,relatime - mfs /dev/%s %s\n", how, v->b->name, how) : (size_t)ksnprintf(t + n, cap - n, " mfs %s,relatime 0 0\n", how);
    }
    mutex_unlock(&tree);
    kfree(path);
    return n;
}
static long sys_mount(Proc *p, uint64_t usource, uint64_t utarget, uint64_t utype, uint64_t flags)
{
    enum { ANY = 2 | 4 | 1024 | 2048 | 32768 | 1 << 21 | 1 << 24 | 1 << 25 }; /* nosuid, nodev, those about access times, silent: as it is anyway */
    char type[16];
    long err;
    if (!can(CAP_SYS_ADMIN)) return -EPERM;
    if ((flags & 0xffff0000) == 0xc0ed0000) flags &= 0xffff; /* (very old programs) */
    if (flags & ~(uint64_t)ANY) return -EINVAL;
    if (utype && ((err = copy_str(type, utype, sizeof type)) < 0 || strcmp(type, "mfs"))) return err == -EFAULT ? err : -ENODEV;
    Node *d = resolve(p, (uint64_t)AT_FDCWD, usource, true, nullptr, &err);
    if (!d) return err;
    Blk *b = TYPE(d) == S_IFBLK ? part_get(d->rdev) : nullptr;
    err = TYPE(d) != S_IFBLK ? -ENOTBLK : -ENXIO;
    node_put(d);
    if (!b) return err;
    Node *over = resolve(p, (uint64_t)AT_FDCWD, utarget, true, nullptr, &err);
    if (over) err = TYPE(over) != S_IFDIR ? -ENOTDIR : vol_mount(b, over), node_put(over);
    part_put(b);
    return err;
}
static long sys_umount(Proc *p, uint64_t utarget, uint64_t flags)
{
    long err;
    if (!can(CAP_SYS_ADMIN)) return -EPERM;
    if (flags & ~9ull) return -EINVAL; /* MNT_FORCE is nothing here; UMOUNT_NOFOLLOW. Not: once nobody uses it any more */
    Node *n = resolve(p, (uint64_t)AT_FDCWD, utarget, !(flags & 8), nullptr, &err);
    return n ? vol_unmount(n) : err;
}

bool fs_syscall(Proc *p, uint64_t nr, const uint64_t a[6], long *r)
{
    const uint64_t cwd = (uint64_t)AT_FDCWD;
    uint64_t t[2] = {0}, m[2] = {0};
    uint32_t mode, own[2];
    long err;
    File *f;
    Node *n;
    switch (nr) {
    case 40: *r = sys_copy(p, a[1], a[2], a[0], 0, a[3], false); break; /* sendfile */
    case 326: *r = a[5] ? -EINVAL : sys_copy(p, a[0], a[1], a[2], a[3], a[4], true); break; /* copy_file_range */
    case 275: case 276: case 278: *r = -EINVAL; break; /* splice, tee, vmsplice: not with these files; programs then read and write */
    case 161: *r = sys_chroot(p, a[0]); break;
    case 188: case 189: case 190: case 191: case 192: case 193: case 194: case 195: case 196: case 197: case 198: case 199: *r = sys_xattr(p, nr, a[0]); break;
    case 221: *r = sys_hint(p, nr, a[0], 0); break;    /* fadvise64 */
    case 277: *r = sys_hint(p, nr, a[0], a[3]); break; /* sync_file_range */
    case 285: *r = sys_hint(p, nr, a[0], a[1]); break; /* fallocate */
    case 303: case 304: *r = -EOPNOTSUPP; break;       /* name_to_handle_at, open_by_handle_at */
    case 327: case 328: *r = rwv2(p, a, nr == 328); break;
    case 436: *r = sys_close_range(p, a[0], a[1], a[2]); break;
    case 437: *r = sys_openat2(p, a[0], a[1], a[2], a[3]); break;
    case 452: /* fchmodat2 */
        mode = (uint32_t)a[2];
        *r = a[3] & ~(uint64_t)(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH) ? -EINVAL : (a[3] & AT_EMPTY_PATH) && is_empty(a[1]) ? sys_attr(p, a[0], 0, 0, true, &mode, nullptr, 0, false) :
             sys_attr(p, 0, a[0], a[1], !(a[3] & AT_SYMLINK_NOFOLLOW), &mode, nullptr, 0, false);
        break;
    case 7: *r = sys_poll(p, a[0], a[1], (int)a[2], 0, 0, 0); break;
    case 271: *r = sys_poll(p, a[0], a[1], -1, a[2], a[3], a[4]); break; /* ppoll */
    case 23:  /* select: the time in seconds and microseconds */
    case 270: /* pselect6: in seconds and nanoseconds, and a pointer to a mask's address and size */
        *r = (a[4] && copy_in(t, a[4], 16)) || (nr == 270 && a[5] && copy_in(m, a[5], 16)) ? -EFAULT :
             sys_select(p, a[0], &a[1], a[4] ? poll_deadline(t[0] * 1000000000 + t[1] * (nr == 23 ? 1000 : 1)) : 0, m[0], m[1]);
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
        *r = what == 0xc0185879 && f->node && f->node->vol ? fitrim(f->node->vol, a[2]) : f->ops->ioctl ? f->ops->ioctl(f, what, a[2]) : -ENOTTY;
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
        *r = (f = fd_get(p, a[0])) ? (f->node && TYPE(f->node) != S_IFIFO ? node_sync(f->node) : -EINVAL) : -EBADF;
        if (f) file_put(f);
        break;
    case 162: fs_sync(), *r = 0; break; /* sync */
    case 165: *r = sys_mount(p, a[0], a[1], a[2], a[3]); break;
    case 166: *r = sys_umount(p, a[0], a[1]); break;
    case 306: /* syncfs: the others with it */
        if ((f = fd_get(p, a[0]))) file_put(f), fs_sync();
        *r = f ? 0 : -EBADF;
        break;
    case 76: *r = sys_truncate(p, 0, a[0], a[1]); break;
    case 77: *r = sys_truncate(p, a[0], 0, a[1]); break;
    case 79: *r = sys_getcwd(p, a[0], a[1]); break;
    case 80: *r = (n = resolve(p, cwd, a[0], true, nullptr, &err)) ? sys_chdir(p, n) : err; break;
    case 81: /* fchdir */
        n = (f = fd_get(p, a[0])) && f->node ? node_ref(f->node) : nullptr;
        if (f) file_put(f);
        *r = n ? sys_chdir(p, n) : -EBADF;
        break;
    case 82: *r = sys_rename(p, cwd, a[0], cwd, a[1], 0); break;
    case 83: *r = sys_make(p, cwd, a[0], S_IFDIR | (a[1] & 01777 & ~p->umask), nullptr, nullptr, 0); break; /* mkdir */
    case 84: *r = sys_unlink(p, cwd, a[0], AT_REMOVEDIR); break;                                         /* rmdir */
    case 85: *r = sys_open(p, cwd, a[0], O_CREAT | O_WRONLY | O_TRUNC, a[1]); break;                      /* creat */
    case 86: *r = sys_link(p, cwd, a[0], cwd, a[1], 0); break;
    case 87: *r = sys_unlink(p, cwd, a[0], 0); break;
    case 88: *r = sys_symlink(p, a[0], cwd, a[1]); break;
    case 89: *r = sys_readlink(p, cwd, a[0], a[1], a[2]); break;
    case 90: mode = (uint32_t)a[1], *r = sys_attr(p, 0, cwd, a[0], true, &mode, nullptr, 0, false); break;        /* chmod */
    case 91: mode = (uint32_t)a[1], *r = sys_attr(p, a[0], 0, 0, true, &mode, nullptr, 0, false); break;          /* fchmod */
    case 92: case 94: own[0] = (uint32_t)a[1], own[1] = (uint32_t)a[2], *r = sys_attr(p, 0, cwd, a[0], nr == 92, nullptr, own, 0, false); break; /* chown, lchown */
    case 93: own[0] = (uint32_t)a[1], own[1] = (uint32_t)a[2], *r = sys_attr(p, a[0], 0, 0, true, nullptr, own, 0, false); break; /* fchown */
    case 73: *r = sys_flock(p, a[0], a[1]); break;
    case 95: *r = p->umask, p->umask = a[0] & 0777; break;
    case 133: *r = sys_mknod(p, cwd, a[0], (uint32_t)a[1], a[2]); break;
    case 137: *r = (n = resolve(p, cwd, a[0], true, nullptr, &err)) ? sys_statfs(n, a[1]) : err; break;
    case 138: /* fstatfs */
        n = (f = fd_get(p, a[0])) && f->node ? node_ref(f->node) : nullptr;
        *r = f ? sys_statfs(n, a[1]) : -EBADF;
        if (f) file_put(f);
        break;
    case 217: *r = sys_getdents(p, a[0], a[1], a[2]); break;
    case 257: *r = sys_open(p, a[0], a[1], a[2], a[3]); break;
    case 258: *r = sys_make(p, a[0], a[1], S_IFDIR | (a[2] & 01777 & ~p->umask), nullptr, nullptr, 0); break; /* mkdirat */
    case 259: *r = sys_mknod(p, a[0], a[1], (uint32_t)a[2], a[3]); break;                                      /* mknodat */
    case 260: /* fchownat */
        own[0] = (uint32_t)a[2], own[1] = (uint32_t)a[3];
        *r = (a[4] & AT_EMPTY_PATH) && is_empty(a[1]) ? sys_attr(p, a[0], 0, 0, true, nullptr, own, 0, false) : sys_attr(p, 0, a[0], a[1], !(a[4] & AT_SYMLINK_NOFOLLOW), nullptr, own, 0, false);
        break;
    case 262: *r = sys_stat(p, a[0], a[1], a[2], a[3]); break;                                           /* newfstatat */
    case 263: *r = sys_unlink(p, a[0], a[1], a[2]); break;
    case 264: *r = sys_rename(p, a[0], a[1], a[2], a[3], 0); break;
    case 265: *r = sys_link(p, a[0], a[1], a[2], a[3], a[4]); break;
    case 266: *r = sys_symlink(p, a[0], a[1], a[2]); break;
    case 267: *r = sys_readlink(p, a[0], a[1], a[2], a[3]); break;
    case 268: mode = (uint32_t)a[2], *r = sys_attr(p, 0, a[0], a[1], true, &mode, nullptr, 0, false); break;      /* fchmodat */
    case 269: case 439: *r = sys_access(p, a[0], a[1], a[2], nr == 439 ? a[3] : 0); break;                                     /* faccessat, faccessat2 */
    case 280: *r = sys_attr(p, a[0], a[0], a[1], !(a[3] & AT_SYMLINK_NOFOLLOW), nullptr, nullptr, a[2], true); break; /* utimensat */
    case 292: *r = sys_dup(p, a[0], a[1], a[2], true); break;
    case 293: *r = sys_pipe(p, a[0], a[1]); break;
    case 316: *r = sys_rename(p, a[0], a[1], a[2], a[3], a[4]); break;
    case 319: *r = sys_memfd(p, a[0], a[1]); break;
    case 332: *r = sys_statx(p, a[0], a[1], a[2], a[4]); break;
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
void fs_disk(const Blk *b, uint64_t rdev, bool gone)
{
    Node *dev, *n;
    mutex_lock(&tree);
    if ((dev = find(root, "dev")) && TYPE(dev) == S_IFDIR && !dev->vol) {
        n = find(dev, b->name);
        if (gone && n && n->rdev == rdev) ent_remove(dev, ent_find(dev, b->name, strlen(b->name)));
        if (!gone && !n && (n = node_new(S_IFBLK | 0600, nullptr))) { /* (no memory for it, or a file of a program's in its place: it can be had after the next start) */
            n->rdev = rdev, n->size = b->nblocks * b->block_size, n->uid = n->gid = 0;
            link(dev, b->name, n), node_put(n);
        }
    }
    mutex_unlock(&tree);
}
bool dev_pts(int index, uint64_t rdev, bool gone)
{
    char name[12];
    Node *dir = nullptr, *n = nullptr;
    size_t l = (size_t)ksnprintf(name, sizeof name, "%d", index);
    mutex_lock(&tree);
    Node *dev = find(root, "dev");
    if (dev && TYPE(dev) == S_IFDIR) dir = find(dev, "pts");
    Ent *e = dir && TYPE(dir) == S_IFDIR ? ent_find(dir, name, l) : nullptr;
    if (gone && e) ent_remove(dir, e);
    if (!gone && dir && !e && !dir->vol && (n = node_new(S_IFCHR | 0620, nullptr))) {
        n->rdev = rdev, n->gid = 5; /* the group "tty", who may write on it */
        bool ok = link(dir, name, n);
        node_put(n);
        if (!ok) n = nullptr;
    }
    mutex_unlock(&tree);
    return n;
}
long dev_open(Proc *p, const char *path, uint64_t flags)
{
    long err;
    Node *n = kwalk(path, &err);
    return n ? open_node(p, n, flags, false) : err;
}
static void disk_node(Blk *b, uint64_t rdev, void *) { fs_disk(b, rdev, false); }
void fs_init(void)
{
    uint64_t pos = 0, files = 0, bytes = 0;
    InitrdFile f;
    zero = P2V(page_zalloc(0));
    if (!(root = node_new(S_IFDIR | 0755, nullptr))) panic("no memory for the first files");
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
    Node *dev = make(root, "dev", S_IFDIR | 0755);
    for (unsigned i = 0; i < countof(devs); i++)
        if (devs[i].rdev != VFIO_RDEV) make(dev, devs[i].name, S_IFCHR | 0666)->rdev = devs[i].rdev;
    if (blks) parts_find();
    parts_each(disk_node, nullptr);
    make(root, "tmp", S_IFDIR | 01777), make(root, "run", S_IFDIR | 0755);
    make(dev, "shm", S_IFDIR | 01777), make(dev, "pts", S_IFDIR | 0755), proc_files_init(make, root);
    static const char *const links[][2] = {{"fd", "/proc/self/fd"}, {"stdin", "/proc/self/fd/0"}, {"stdout", "/proc/self/fd/1"}, {"stderr", "/proc/self/fd/2"}};
    for (unsigned i = 0; i < countof(links); i++) {
        Node *n = make(dev, links[i][0], S_IFLNK | 0777);
        size_t l = strlen(links[i][1]);
        if (!n->link && (n->link = kzalloc(l + 1))) memcpy(n->link, links[i][1], l), n->size = l;
    }
    Node *etc = make(root, "etc", S_IFDIR | 0755), *names = find(etc, "resolv.conf") ? nullptr : make(etc, "resolv.conf", S_IFLNK | 0777);
    static const char pnp[] = "/proc/net/pnp"; /* who knows names, unless the initrd says */
    if (names && (names->link = kzalloc(sizeof pnp))) memcpy(names->link, pnp, sizeof pnp), names->size = sizeof pnp - 1;
    vfio_files(make, root);
    kprintf("fs: %lu files from the initrd, %lu KiB\n", files, bytes / KiB);
    vols_mount();
}
