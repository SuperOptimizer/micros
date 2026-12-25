/* What the file tree (fs.c), file contents on a disk (cache.c) and the volumes (mfs.c) know of each other. */
#ifndef FS_H
#define FS_H
#include "k.h"

enum { S_IFMT = 0170000, S_IFIFO = 0010000, S_IFCHR = 0020000, S_IFDIR = 0040000, S_IFBLK = 0060000, S_IFREG = 0100000, S_IFLNK = 0120000, S_IFSOCK = 0140000, NAME_MAX = 255 };
#define FILE_MAX (1ull << 40)
#define TYPE(n) ((n)->mode & S_IFMT)
#define DEV(major, minor) ((uint64_t)(major) << 8 | ((minor) & 0xff) | ((uint64_t)(minor) & ~0xffull) << 12) /* as stat(2) has it */

typedef struct Vol Vol;
enum { MARK_FIXED = 0x10 /* nothing of it may change */, MARK_LONGER = 0x20 /* it may only get longer; a directory: no name goes */, MARK_NODUMP = 0x40, MARK_NOATIME = 0x80, MARKS = 0xf0 };
typedef struct Ent {
    struct Ent *next, *prev, *hnext;
    Node *node;
    uint64_t seq; /* its place in the directory: a reader that comes back for more goes on after the last it saw */
    uint8_t len;
    char name[];
} Ent;
typedef struct {
    uint64_t at, disk, count; /* `count` blocks of the file from block `at` on are at `disk` */
} Ext;
typedef struct Attr { /* attr.c: an attribute with a name */
    struct Attr *next;
    atomic_int refs;
    uint32_t size; /* of the value, which comes after the name's NUL */
    uint8_t len;
    char name[];
} Attr;
struct Node {
    uint32_t uid, gid;    /* whose it is (of a process's in /proc: node_owner) */
    uint32_t mode, nlink; /* stat(2)'s; a directory's nlink is 0 once it has been removed */
    uint64_t ino, size, mtime, rdev;
    uint64_t atime, ctime; /* when it was last read (to about a day, as Linux does); and changed in what is not its contents. Not kept on a disk of our own format */
    bool linkable;        /* made without a name (O_TMPFILE), and may get one */
    atomic_int refs; /* names in the tree, open files, working directories */
    RwLock lock;     /* a file's contents and size */
    _Atomic(Image *) image; /* image.c: what programs started from it share, or null */
    _Atomic(struct Library *) library; /* library.c: what processes that map it share, or null */
    atomic_ulong changes;   /* times its contents have changed */
    /* a file in memory */
    const uint8_t *ro;       /* contents that are not ours to change (the initrd's), until the first write */
    uint64_t *pages, npages; /* ours otherwise: a physical page each, 0 where nothing has been written. Programs may have them mapped, too (node_map) */
    atomic_bool mapped;      /* some have had them so: its contents may be others at any time */
    char *link;              /* a symbolic link: where it points, `size` bytes */
    uint8_t made;            /* PROC_* and PID_*: made up when it is asked for */
    uint16_t dev;            /* the number of the file system it is in, in memory (mount.c) */
    uint16_t mounted;        /* (tree) how many mounts are on it, in whatever views */
    int pid;                 /* ... from that process */
    union {
        Ns *ns;              /* NS_FILE: the namespace that this is; PROC_TOP: whose numbers are in it */
        Cgroup *cg;          /* CG_*: the group that this is of; either with a reference */
    };
    Attr *attrs;             /* attr.c */
    bool listed;             /* and one of them is an access list */
    struct Heard *heard;     /* inotify.c: who wants to hear of it */
    struct Mq *mq;           /* ipc.c: a queue of messages, or null */
    bool memfd;              /* made by memfd_create: only such a one can be sealed, */
    uint32_t marks;          /* MARK_*: chattr's */
    uint8_t seals;           /* against (F_SEAL_) more seals 1, getting shorter 2, longer 4, being written to 8, or from now on 16 (lock) */
    bool overheard;          /* ... or may of the directory that it is in */
    bool unnamed;            /* a pipe or a memory file that never had a name; what that file was to be called is in `link` */
    struct Room *room;       /* in memory: of whose room its pages take some, or null */
    struct Pipe *pipe;       /* a pipe: what flows through it, while somebody has it open */
    _Atomic(struct Lock *) locks; /* locks.c */
    struct Local *local;     /* a socket with a name: whose it is, while that is open (local.c) */
    /* a directory (tree) */
    Node *parent; /* the one it is in; another file's: one it has a name in, the last it got, or null once that is gone */
    Ent *ents, *last, **hash; /* in the order they came; and, once there are many, by name */
    uint32_t nents, nhash;
    uint64_t seq;
    /* on a volume */
    Vol *vol;             /* or null: only in memory */
    Node *vnext, **vprev; /* everything on the volume (vol->lock) */
    Ext *ext;             /* where its blocks are, by `at`; changed with both `lock` and vol->lock held */
    uint32_t next, cext;
    uint64_t nmapped, dsize; /* blocks in all of them (or, in memory, pages it has); the size the disk has been told, which counts only what has been written there */
    _Atomic uint32_t over;   /* cache.c: programs' memory is being written straight over some of it: nothing of it that is not in the cache may come there */
    struct Share *shares;    /* share.c: who has it mapped (lock) */
    uint32_t nwriting;       /* and of them, how many may write to it */
    bool swapped;            /* swap.c has it: nobody writes to it, or makes it shorter */
    bool odd;                /* some of its blocks are FAT_ODD's */
    bool scribbled;          /* somebody could once: there may be anything in its last page after its end */
    uint32_t dirty, ndirty;  /* cache.c: its pages that the disk does not have yet */
    struct Lease *leases;
    struct Fuse *fuse;       /* fuse.c: a program is the server of what it is on; or null */
    _Atomic uint32_t readers; /* open files that do not */
    _Atomic uint32_t writers; /* open files that may write to it: it is not to be run meanwhile */
    _Atomic uint32_t nheld;  /* ... and those of them that have no place there yet */
    Node *dnext, *dprev;
};

/* sigio.c */
long sigio_on(File *f, int fd, bool on), sigio_fcntl(File *f, int fd, uint64_t cmd, uint64_t arg);
void sigio_gone(File *f);
long sigio_mine(File *f, int fd); /* it is told to the running process, if nobody else was named */
void sigio_tell(File *f, int code); /* ... now, with that code */
/* lease.c */
typedef struct Lease Lease;
long fs_open_for(Place at /* the references are taken */, File **f); /* fs.c: a file or a disk, for swap.c */
long swap_on(Place at, char *name, uint64_t flags), swap_off(const Node *n);
long lease_get(File *f), lease_set(File *f, int fd, uint64_t type);
void lease_gone(File *f);
long lease_break(Node *n, bool write, bool wait);
long dnotify(File *f, int fd, uint32_t what); /* inotify.c: fcntl's F_NOTIFY */
void dnotify_gone(File *f);
long fs_rw(Proc *p, uint64_t fd, uint64_t buf, uint64_t n, bool write, uint64_t off, bool many);
/* areas.c */
typedef struct { /* what a program is made of is known by its name only: the volume that it came from can go while it runs */
    atomic_int refs;
    uint64_t dev, ino;
    char path[];
} AreaName;
typedef struct {
    uint64_t start, end, off;
    Place at;
    uint8_t prot;
    bool shared;
    AreaName *name; /* ... or how it was called, for a program */
} AreaSeen;
AreaName *area_name(Place at, const char *path);
void area_name_put(AreaName *n);
void area_program(Space *s, uint64_t start, uint64_t end, uint32_t prot, AreaName *name, uint64_t off);
AreaSeen *areas_see(Space *s, size_t *n);
void areas_seen(AreaSeen *v, size_t n);
uint64_t node_dev(const Node *n); /* as stat says it */
char *place_said(Place at, uint64_t *dev, uint64_t *ino); /* fs.c: its path, to be freed, or null */
/* pipe.c */
extern const FileOps pipe_ops;
long pipe_open(File *f), pipe_size(File *f, uint64_t want /* 0: tell */);
int pipe_which(File *f);
long sys_pipe(Proc *p, uint64_t ufds, uint64_t flags);
long sys_vmsplice(Proc *p, uint64_t fd, uint64_t iov, uint64_t n, uint64_t flags); /* into a pipe: as much as there is room for */
long sys_splice(Proc *p, uint64_t ifd, uint64_t uiat, uint64_t ofd, uint64_t uoat, uint64_t n, uint64_t flags), sys_tee(Proc *p, uint64_t ifd, uint64_t ofd, uint64_t n, uint64_t flags);

/* cred.c: may the running thread? */
long node_asked(const Node *n, uint32_t want);
static inline long node_may(const Node *n, uint32_t want) /* 4 read, 2 write, 1 run it or go through it: 0 or -EACCES */
{
    return (n->mode & want * 0111) == want * 0111 && !n->listed ? 0 : node_asked(n, want); /* mostly everybody may */
}
bool node_mine(const Node *n);
void made_owner(const Node *n, uint32_t *uid, uint32_t *gid);
static inline void node_owner(const Node *n, uint32_t *uid, uint32_t *gid)
{
    *uid = n->uid, *gid = n->gid;
    if (n->made && n->pid) made_owner(n, uid, gid);
}

bool can_over(const Node *n, int cap); /* the running thread, to that file: its owner and its group have names in his namespace */

/* attr.c */
typedef struct {
    uint64_t perm, inh;
    bool eff;
} Powers;
void attr_put(Attr *a);
bool attr_load(Node *n, const char *name, size_t len, const void *v, size_t size); /* as a disk has it; size ~0: it is gone. False: no memory */
void attrs_free(Node *n);
long acl_may(const Node *n, uint32_t gid, uint32_t want);
void acl_chmod(Node *n);
uint32_t acl_new(const Node *dir, uint32_t mode, uint32_t umask, Attr **access, Attr **def);
bool acl_give(Node *n, Attr *access, Attr *def);
bool attr_powers(const Node *n, const UserNs *u, Powers *w);
void attr_powers_off(Node *n);
long attr_set(Node *n, uint64_t uname, uint64_t uvalue, uint64_t size, uint64_t flags);
long attr_remove(Node *n, uint64_t uname);
long attr_read(Node *n, uint64_t uname, uint64_t uvalue, uint64_t size);
long attr_list(Node *n, uint64_t ubuf, uint64_t size);

/* fs.c */
extern Mutex tree; /* every directory's entries, and nlink and parent of every node */
Node *node_new(uint32_t mode, Vol *v);
Ent *ent_new(const char *name, size_t len);
Ent *ent_find(Node *dir, const char *name, size_t len);
void ent_attach(Node *dir, Ent *e, Node *n);
void ent_remove(Node *dir, Ent *e);
char *file_path(File *f, char *end, long *err); /* the same, of what is open */
bool node_plain(File *f); /* a file that has its contents in memory or on a volume */
char *place_path(Place at, Place root, char *end, long *err); /* (tree) where it is, written so that it ends at `end`, in the PATH_MAX - 1 bytes before it ("" for the root): its start, or null and why */

/* fuse.c. (tree) says that it is held; else it may not be */
enum { WANTED = 600 /* negated, and only among ourselves: it has to be asked for first */ };
extern const FileOps fuse_ops;
void fuse_node_gone(Node *n);
long fuse_fresh(Node *dir, const char *name, size_t len) /* (tree) */, fuse_ask(void);
long fuse_attrs(Node *n), fuse_may(const Node *n, uint32_t want), fuse_access(Node *n, uint32_t want);
void fuse_stat(const Node *n, uint64_t *ino, uint64_t *nlink, uint64_t *blocks, uint64_t *blksize);
long fuse_statfs(Node *n, uint64_t v[15]);
long fuse_make(Place at, const char *name, uint32_t mode, const char *target, Node *existing, uint64_t rdev, Node **made /* or null: with a reference */);
long fuse_create(Place at, const char *name, uint32_t mode, uint64_t flags, Node **made);
long fuse_remove(Place at, const char *name, bool isdir), fuse_rename(Place from, const char *old, Place to, const char *name, uint32_t flags);
long fuse_change(Node *n, const uint32_t *mode, const uint32_t *own, const uint64_t t[4]), fuse_truncate(Node *n, uint64_t size), fuse_xattr(Node *n, int kind, const uint64_t a[6]);
long fuse_open(File *f), fuse_flush(File *f), fuse_sync(File *f, bool data), fuse_seek(File *f, uint64_t off, bool hole), fuse_allocate(File *f, uint32_t mode, uint64_t off, uint64_t len), fuse_list(File *f, uint64_t ubuf, uint64_t cap);
void fuse_close(File *f);
long fuse_read(File *f, uint64_t buf, uint64_t len, uint64_t off, bool user), fuse_write(File *f, uint64_t buf, uint64_t len, uint64_t off, bool user);
long fuse_fill(Node *n, File *f);
bool fuse_type(const char *type);
Node *fuse_mount(const char *type, const char *opts, const char **called, char **said, long *err);
void *fuse_of(const Node *root);
void fuse_cut(void *conn), fuse_leave(void *conn) /* (tree) */, fuse_unmount(void *conn);
long fs_may_remove(Node *dir, Node *n); /* (tree) fs.c: that name, from there */
void tree_clear(Node *dir); /* (tree) mount.c */

/* mount.c */
typedef struct Room { /* a tmpfs's size= */
    atomic_long used;       /* pages, and one more for the file system itself */
    _Atomic uint64_t most;  /* or 0: no limit */
} Room;
void room_back(Room *r, uint64_t n);
typedef struct Super { /* a file system */
    int mounts; /* of it (tree) */
    uint16_t dev;
    bool ro, gone;
    const char *type;
    char source[64], *opts;
    Node *root;
    Vol *vol;      /* or null: in memory */
    UserNs *user;  /* or null, for the first: who mounted it */
    uint64_t size; /* what it was told to hold at most, */
    Room *room;    /* and sees to, or null */
    void *fuse;    /* fuse.c's, or null */
} Super;
struct Mount {
    atomic_int refs; /* the view it is in, what is mounted in it, open files, working directories */
    int id, group, master;
    uint32_t flags, mark, round;
    bool unbindable, own_dir, expires;
    bool stays;     /* who has it only as a copy of somebody else's cannot take it away by itself, */
    uint32_t bound; /* nor these flags from it */
    Super *sb;
    Node *root, *at; /* the part of it that is shown, and what it is mounted on */
    Mount *parent, *next, *prev, *copy;
    View *ns; /* null: in none any more */
};
static inline Mount *mount_ref(Mount *m)
{
    if (m) atomic_fetch_add(&m->refs, 1);
    return m;
}
static inline Place place_ref(Place p) { return (Place){mount_ref(p.m), node_ref(p.n)}; }
static inline bool same_place(Place a, Place b) { return a.m == b.m && a.n == b.n; }
static inline long mount_ro(const Mount *m) { return m && ((m->flags & 1) || m->sb->ro) ? -EROFS : 0; }
enum { MOUNT_NOSUID = 2, MOUNT_NODEV = 4, MOUNT_NOEXEC = 8, MOUNT_NOATIME = 1024, MOUNT_NOLINKS = 256, MOUNT_NODIRATIME = 2048, MOUNT_STRICTATIME = 1 << 24 };
/* mountfd.c; and what it needs of fs.c and mount.c */
long mountfd_syscall(Proc *p, uint64_t nr, const uint64_t a[6]);
Place fs_place(Proc *p, uint64_t dirfd, uint64_t upath, uint64_t flags /* AT_ */, long *err), fs_down(Place at); /* with references */
long fs_open_loose(Proc *p, Place at /* the references are taken */, bool cloexec, View *v /* goes with it; or null */);
long fs_mount_at(Proc *p, const char *source, Place from, Place to, const char *type, uint32_t flags, const char *opts); /* a new file system, volumes too */
bool mount_knows(const char *type), mount_volume(const char *type), mount_hint(const char *name), mount_option(const char *type, const char *name);
long mount_again(const Blk *b, Place to); /* a disk that is mounted, at another place as well */
long mount_take(Place from, Place to, bool deep);
View *view_loose(UserNs *u, Place *at);
Place view_top(View *ns);
long mount_attrs(Place at, uint32_t set, uint32_t clear, uint32_t how, bool deep);
Place mount_down(Place p); /* (tree) what is to be seen there: what is mounted on it, if anything is. References stay what they are */
long mounts_off(Node *n);  /* (tree) it is about to go: -EBUSY if there is a mount on it where the caller can see it; those in other views go */
Node *super_only(const char *type, uint32_t mode); /* at boot: a file system that there is one of. Its root */
void mounts_init(Node *root, Node *(*make)(Node *dir, const char *name, uint32_t mode));
void mounts_reap(void); /* what nobody has any more is given back now */
long mount_vol(Vol *v, const char *dev, const Place *at, const char *name, const char *other); /* at a place; or at /name, or if there is such a thing /other; or, without any, over "/" */
bool mount_away(Mount *m); /* (tree) false: it is in use */
long mount_do(Proc *p, const char *source, Place from, Place to, const char *type, uint32_t flags, const char *opts);
long mount_undo(Proc *p, Place at, uint64_t flags); /* the reference is taken */
long mount_pivot(Proc *p, Place new, Place old);
uint32_t mount_magic(const Mount *m, uint64_t *size); /* for statfs, of what is in memory */
uint32_t view_events(const View *v);

/* local.c, for netlink.c as well: messages, that wait in a tray */
typedef struct Lot { /* one, or of a stream some of it */
    struct Lot *next;
    atomic_int refs;
    File **file; /* that go with it */
    uint32_t nfile, len, at, fromlen; /* at: how much of it has been read; fromlen: bytes of its sender's address, after the others */
    uint32_t who[3];                  /* who sent it: process, user, group */
    Ip to;                            /* packet.c: whom it was for */
    uint8_t data[];
} Lot;
typedef struct {
    Spin lock;
    Lot *first, **last;
    uint32_t n, most, came, full;
    bool shut;
    WaitQ more, room;
} Tray;
typedef struct { /* where a call's bytes are in the program's memory: in one piece, or in several that a list names */
    uint64_t at, left, iov, n;
} Where;
typedef struct { /* struct msghdr */
    uint64_t name;
    uint32_t namelen, pad;
    uint64_t iov, iovlen, control, controllen;
    uint32_t flags;
} Msg;
Lot *lot_new(uint32_t len, const void *from, uint32_t fromlen);
void lot_put(Lot *q);
long lot_out(Lot *q, Where *w, uint64_t total, uint64_t flags, uint32_t *said);
long where_move(Where *w, uint8_t *k, uint64_t n, bool out); /* between there and the kernel's memory */
void tray_init(Tray *b, uint32_t most);
long tray_put(Tray *b, Lot *q, bool wait, uint64_t until);
long tray_get(Tray *b, bool wait, uint64_t until, bool peek, Lot **q); /* 0 and *q null: it has been closed */
void tray_close(Tray *b);
uint32_t tray_poll(Tray *b, uint32_t *stamp, bool *full);
long msg_in(uint64_t umsg, Msg *m, Where *w, uint64_t *total);
long msg_done(uint64_t umsg, uint64_t control, uint32_t said);
uint64_t who_out(uint64_t at, uint64_t len, const uint32_t who[3], uint32_t *said);
/* kmsg.c */
extern const FileOps kmsg_ops, kmsg_text_ops; /* /dev/kmsg, /proc/kmsg */
void kmsg_open(void);
long kmsg_seek(File *f, uint64_t off, uint64_t whence);
/* packet.c */
long packet_open(Proc *p, uint64_t family, uint64_t type, uint64_t protocol);
long packet_call(Proc *p, File *f, uint64_t nr, const uint64_t a[6]);
File *packet_ring(File *f, uint64_t len);
bool packet_is(File *f);
/* netlink.c */
long netlink_open(Proc *p, uint64_t type, uint64_t protocol);
long netlink_call(Proc *p, File *f, uint64_t nr, const uint64_t a[6]);
void netlink_say(File *f, const void *t, size_t n);
bool netlink_is(File *f);
void netlink_uevent(const char *t, size_t n); /* the kernel says that to all who listen for devices */

/* inotify.c: what happens to files. Not with a spinlock held, unless nobody can listen */
enum { IN_ACCESS = 1, IN_MODIFY = 2, IN_ATTRIB = 4, IN_CLOSE_WRITE = 8, IN_CLOSE_NOWRITE = 0x10, IN_OPEN = 0x20, IN_MOVED_FROM = 0x40, IN_MOVED_TO = 0x80, IN_CREATE = 0x100, IN_DELETE = 0x200, IN_DELETE_SELF = 0x400,
       IN_MOVE_SELF = 0x800, IN_ALL = 0xfff, IN_Q_OVERFLOW = 0x4000, IN_IGNORED = 0x8000, IN_UNMOUNT = 0x2000, IN_MASK_CREATE = 1 << 28, IN_MASK_ADD = 1 << 29, IN_ISDIR = 1 << 30 };
#define IN_ONESHOT (1u << 31)
#define IN_RENAMED (1u << 12) /* only among ourselves: within one directory */
#define IN_EXCL_UNLINK (1u << 26)
void inotify_tell(Node *n, uint32_t mask, uint32_t cookie, const char *name, size_t len); /* to who listens to n */
bool ipc_text(int kind /* 0 shm, 1 sem, 2 msg */, int at, char *line, size_t cap); /* ipc.c: what /proc/sysvipc says of the one at that place; false: there is none from there on */
char *fd_more(int pid, int fd); /* fs.c: what else /proc/PID/fdinfo says of it, to be freed; or null */
size_t inotify_text(File *f, char *to, size_t cap);
void inotify_file(Node *n, uint32_t mask); /* to them, and to who listens to the directory it is in (not with `tree` held) */
static inline void inotify_did(Node *n, uint32_t mask)
{
    if (n->heard || n->overheard) inotify_file(n, mask);
}
void inotify_gone(Node *n);
long inotify_make(Proc *p, uint32_t flags);
long inotify_watch(File *f, Node *n, uint32_t mask);
long inotify_unwatch(File *f, int wd);

/* ipc.c, and what it is made of */
typedef struct Mq Mq;
void mq_free(Mq *q); /* or null */
extern const FileOps mq_ops;
Super *ipc_queues(void); /* the running process's, or null */
File *mem_file(Node *n, bool write);
long node_open(Proc *p, Node *n /* the reference is taken */, uint64_t flags, bool new);
Super *super_own(const char *type, uint32_t mode); /* (tree) one that is somebody's before it is mounted anywhere */
void super_let(Super *s);
/* cgroup.c */
void cgroup_init(void);
void cgroup_start(void); /* threads are there */
long cgroup_mkdir(Node *dir, const char *name, uint32_t mode);
long cgroup_rmdir(Node *n);

Node *cgroup_dir(const Cgroup *g); /* (tree) or null */

/* procfs.c: text that grows */
typedef struct {
    char *t;
    size_t n, cap;
    bool bad; /* there was no memory for all of it */
} Text;
[[gnu::format(printf, 2, 3)]] void say(Text *x, const char *fmt, ...);
bool file_info(const Node *n, uint64_t *pos, uint32_t *flags, int *mount, uint64_t *ino, int *pid); /* fs.c: one of a process's open files (PID_FDINFO); pid: that it is of, or 0 */
void keys_text(Text *x);
void time_text(Text *x, const TimeNs *t);
long time_set(TimeNs *t, const char *s);
void user_map_text(Text *x, const UserNs *u, int group); /* nses.c */
long user_map(UserNs *u, int group, const char *t, uint64_t opened);
long user_groups(UserNs *u, const char *t, uint64_t opened);
uint64_t user_opened(UserNs *u, int group);
Node *ns_node(Ns *s);
const char *ns_kind(int kind);
long ns_ioctl(File *f, uint64_t cmd, uint64_t arg);
void cgroup_text(Text *x, const Node *n);
void procs_each(const Cgroup *g, void (*fn)(Proc *p, void *arg), void *arg);
bool proc_going(const Cgroup *g); /* another than the caller's, in g or below, is ending and has not given its memory back yet */
int proc_heaviest(const Cgroup *g, uint64_t all);
void cgroup_path(Text *x, int pid);
long cgroup_write(const Node *n, const char *t);
void mounts_text(Text *x, View *ns, Place root, bool info); /* what is mounted where: as in mounts, or as in mountinfo */

void fs_disk(const Blk *b, uint64_t rdev, bool gone, const char *more); /* a disk or a partition has come, or is gone: so in /dev; more: what else is told of that */
void dev_link(const char *dir, const char *name, const char *to, bool on); /* /dev/DIR/NAME leads there, or not any more */
/* sysdev.c: what /sys says of a disk */
void sys_disk_text(const Blk *b, const char *dir /* or "" */, const char *name, const char *t /* null: it goes */);
void sys_disk_holds(const Blk *top, const Blk *under, bool on); /* one is made of the other */
void sys_disk_env(const Blk *b, const char *more /* a line */); /* so it is told from now on, whenever something is told of it */
void sys_disk_event(const Blk *b, const char *more /* lines */); /* it is not what it was, its size for one */
/* dm.c */
extern const FileOps dm_ops;
void dm_start(void), dm_told(void);
bool dm_called(const Blk *b, const char *name);
const char *dm_name(const Blk *b, char *to, size_t cap);
/* loop.c */
extern const FileOps loop_ops, tun_ops; /* and tun.c */
void loop_start(void);
enum { FUSE_RDEV = DEV(10, 229), DM_RDEV = DEV(10, 236), LOOP_RDEV = DEV(10, 237), TUN_RDEV = DEV(10, 200) };

/* arm64/render.c: a GPU for programs */
enum { RENDER_RDEV = DEV(226, 128), FB_RDEV = DEV(29, 0) };
extern const FileOps fb_ops; /* fb.c: the screen */
bool fb_there(void);
#ifdef __aarch64__
extern const FileOps render_ops;
bool render_there(void);
long render_open(File *f);
#else
static inline bool render_there(void) { return false; }
#endif

/* part.c: a disk or a partition as a file */
extern const FileOps blk_ops;
uint64_t blk_size(const File *f);
long blk_open(File *f, bool only);
long blk_sync(const Node *n);

/* netstat.c */
void net_text(Text *x, int what); /* NET_... below */
long net_diag(const uint8_t *body, size_t n, bool all, void (*put)(void *arg, const void *t, size_t n, const char *path, const SockInfo *s), void *arg);

/* sysdev.c: what devices there are, in /sys */
void sys_init(Node *sys, void (*each)(void (*f)(const char *name, uint64_t rdev)));
Node *sys_pci(PciDev *d);
void sys_pci_link(PciDev *d, const char *name, const char *to);
void sys_disk(const Blk *b, uint64_t rdev, bool gone, const char *more);
void sys_text(Text *x, const Node *n);
long sys_write(const Node *n, const char *t);
long sys_pci_read(const Node *n, uint64_t buf, uint64_t len, uint64_t off);
const Blk *part_whole(const Blk *b, int *index, uint64_t *start); /* part.c: the disk, and which part of it b is (0: all) */

/* vfio.c */
extern const FileOps vfio_ops, vfio_group_ops, vfio_bar_ops;
enum { PTMX_RDEV = 0x502, PTS_MAJOR = 136, TTYS = 11 /* /dev/tty1 to that */, TTYS0 = 0x440 /* the console by another name, if it is at a serial port */ };
enum { VFIO_RDEV = DEV(10, 196), VFIO_GROUP_MAJOR = 240 };
long vfio_open(File *f);
void vfio_files(Node *(*make)(Node *dir, const char *name, uint32_t mode), Node *sys, Node *dev); /* the files for them */

/* locks.c */
long sys_flock(Proc *p, uint64_t fd, uint64_t how);
long locks_fcntl(Proc *p, File *f, uint64_t fd, uint64_t cmd, uint64_t arg);
void locks_drop(File *f, const void *owner); /* f, or the numbers of a process: it has closed the file */

/* local.c */
bool sock_is(File *f); /* (sock.c) of either kind */
extern const FileOps local_ops;
long node_local(Proc *p, const char *path, bool make, Node **n); /* fs.c: a socket's name in the tree, new or there already; with a reference */
long local_open(Proc *p, uint64_t type);
long local_pair(Proc *p, uint64_t type, uint64_t ufds);
long local_call(Proc *p, File *f, uint64_t nr, const uint64_t a[6]);
void vfio_given(File *f); /* vfio.c: the program that has this file sends it to another */

/* image.c, library.c */
typedef struct Library Library;
void image_stale(Node *n); /* its contents have just changed, or it is going */
void library_stale(Node *n); /* (image_stale calls it) */

/* cache.c: files on volumes. The first three: n->lock held for writing. */
bool cache_init(void); /* false: no memory for it */
long file_flush(Node *n, bool attrs); /* what the disk does not have yet is written there; attrs: also what stat says, if that is all */
uint64_t file_seek(Node *n, uint64_t off, bool hole); /* where, from off on, there is one, or something that is none; the size, if nowhere */
long file_pages(Node *n, const uint64_t *pa, uint64_t at, uint64_t k, bool write);
long file_punch(Node *n, uint64_t off, uint64_t end); /* nothing is there any more, and what blocks it had are free */
long file_fill(Node *n, uint64_t off, uint64_t end, bool over); /* zeroes there, over what is there already or only where there is nothing */
long file_truncate(Node *n, uint64_t size);
void file_drop(Node *n); /* n is going: so do its pages */
long file_read(Node *n, uint64_t buf, uint64_t len, uint64_t off, bool user);
long file_direct(Node *n, uint64_t buf, uint64_t len, uint64_t off); /* the same into the running program's memory, and not into the cache */
long file_direct_write(Node *n, uint64_t buf, uint64_t len, uint64_t off); /* and from there */
long node_put_in(Node *n, const void *buf, uint64_t len, uint64_t off); /* the kernel's own bytes, into any file */
long core_file(Proc *p, char *path, Place *at); /* path: PATH_MAX bytes, that change; a file of p's, empty; 0 or why not */
void knob_said(const char *name, char *to, size_t cap); /* procfs.c: what /proc/sys/kernel has under that name */
long file_write(Node *n, uint64_t buf, uint64_t len, uint64_t off, bool user);
/* for share.c, which has the file locked: for writing if `write`. The first two: a page that is to be mapped, counted as such (cache_left) */
uint64_t file_page(Node *n, uint64_t at, bool write, long *err); /* write: it is dirty from now on. 0: *err; -EAGAIN: there is no page to be had just now */
uint64_t file_here(Node *n, uint64_t at); /* only if it is in the cache; or 0 */
bool cache_crowded(void); /* too much of it is mapped */
void cache_room(void); /* not too much of it waits to be written, from now on; no file locked */
void disk_stir(bool now);
bool more_room(Vol *v);
void shares_forget(Node *n, uint64_t from, uint64_t to), shares_flush(Node *n, uint64_t from, uint64_t to); /* share.c */
void shares_still(Node *n, uint64_t at);
uint64_t cache_bytes(void); /* the memory it has taken */
void disks_sync(void); /* everything on every volume, for good */
void disks_hold(bool on); /* on: from now until off nobody writes a file back, or has a reference to one for that */
void disk_stir(bool now); /* there is something to write: in a few seconds, or now */

/* procfs.c */
enum { /* Node.made */
    PROC_CPUINFO = 1, PROC_MEMINFO, PROC_PNP, PROC_PARTITIONS, PROC_STAT, PROC_VMSTAT, PROC_UPTIME, PROC_LOADAVG, PROC_BOOT_ID, PROC_UUID, PROC_HOSTNAME, PROC_DOMAINNAME, PROC_SWAPS, PROC_KEYS, PROC_KNOB, PROC_KMSG, PID_FDINFO /* of file `rdev` */, /* text about the machine */
    PID_STAT, PID_STATM, PID_STATUS, PID_COMM, PID_CMDLINE, PID_ENVIRON, PID_MAPS, PID_LIMITS, PID_CGROUP, PID_MOUNTS, PID_MOUNTINFO, PID_OOM, PID_LOGINUID, PID_COREBITS, PID_TIMES, PID_UIDS, PID_GIDS, PID_SETGROUPS, /* and about process `pid`, or its thread `rdev` */
    PID_PAGEMAP, PID_MEM, PID_AUXV, PID_SMAPS, IPC_SHM, IPC_SEM, IPC_MSG, SYS_BAR /* a device's memory: vfio.c */, NS_FILE,
    PROC_SELF, PROC_THREAD_SELF, PID_EXE, PID_CWD, PID_ROOT, PID_FD /* number `rdev` */, /* links */
    PID_NS, PID_NSS,
    NET_TCP, NET_UDP, NET_UNIX, NET_DEV, NET_ROUTE, NET_ARP, NET_SOCKSTAT, NET_TCP6, NET_UDP6, NET_ADDR6, NET_ROUTE6, NET_IGMP, NET_IGMP6, /* netstat.c */
    NET_KNOB6 /* `rdev`: the card and which */,
    SYS_TEXT /* `link` */, SYS_UEVENT, SYS_NET, SYS_SEQNUM, SYS_VT, SYS_PCI, /* sysdev.c */
    CG_DIR, CG_PROCS, CG_THREADS, CG_CONTROLLERS, CG_CONTROL, CG_STAT, CG_MAX, CG_EVENTS, CG_TYPE, CG_KNOB /* a controller's; rdev: which */, CG_KILL, /* cgroup.c */
    PROC_TOP, PROC_PID, PID_FDS, PID_FDINFOS, PID_TASKS, PID_TASK, /* directories */
};
char *proc_text(const Node *n, const PidNs *ns /* the one its /proc is of, or null: the first */, size_t *len);
long proc_write(const Node *n, const char *t, uint64_t opened /* (user_opened) */);
void proc_fresh(Node *dir, const char *name, size_t len); /* (tree) a made directory has what it should have now: under that name, or, if that is null, all of it */
extern Node *proc_conf6; /* /proc/sys/net/ipv6/conf, with a directory for every card (sysdev.c changes its name) */
Node *proc_files_init(Node *(*make)(Node *dir, const char *name, uint32_t mode), Node *root); /* where proc_conf6 is */
Node *pts_make(uint32_t gid, uint32_t mode, uint32_t ptmx); /* and another /dev/pts */
Node *proc_make(void); /* (tree) fs.c: another /proc; with a reference */
size_t files_list(int pid, int *v, size_t cap); /* (fs.c) the numbers a process has files under: how many, and as many of them as fit */

/* mfs.c */
typedef struct { uint32_t uid, gid, fmask, dmask; bool quiet; } FatOptions; /* whose all is on a FAT, and who may do what with it: the disk does not say */
struct Vol {
    Vol *next;
    Blk *b;
    char name[48], label[NAME_MAX + 1]; /* its disk's; and its own, or what the directory is called that it was found a place at */
    Super *sb;
    const char *type; /* "mfs", "ext4", "vfat", "exfat" or "squashfs" */
    uint64_t dev /* its disk's number */, nblocks;
    uint64_t lba0; /* where block 0 is, in the disk's blocks (or would be: it may be before the beginning) */
    uint32_t clu;  /* so many blocks belong together, from a multiple of that on, and to one file: 1, but on a FAT */
    bool still;    /* squash.c: nobody can change anything on it */
    bool fat;      /* fat.c: no holes, no owners, and "a" is "A" */
    uint64_t most; /* a FAT: bytes in a file; exFAT's may be longer */
    FatOptions says;
    Node *root;
    bool loading; /* or going: nothing that happens to it is a change */
    atomic_bool failed; /* the disk did not do as it was told: nothing more is written */
    atomic_bool wrote;  /* data has gone to the disk since it was last told to make everything last */
    atomic_long nfree, promised; /* blocks nobody has; of them, those that pages waiting to be written will need */
    uint64_t margin;             /* free blocks that files do not get: the log's */
    Mutex commit;                /* one at a time; before `tree` and `lock` */
    Mutex lock;                  /* the rest of this. The order: a node's lock, tree, this one, cache.c's */
    struct VolPrivate *p;
    Node *nodes;
    uint64_t next_ino;
};
extern Vol *vols;
extern RwLock vols_lock; /* the list: before all of a volume's locks, and `tree` */
void vols_mount(void);
long vol_mount(Blk *b, Place over, const char *type, const FatOptions *o);
static inline uint64_t vol_lba(const Vol *v, uint64_t block) { return v->lba0 + block * (PAGE / v->b->block_size); }
#define FAT_ODD (1ull << 40) /* a block with a number from there on is in pieces: fat.c */
bool fat_odd_read(Vol *v, uint64_t disk, uint64_t pa);
bool squash_read(Vol *v, uint64_t page, uint64_t pa); /* or, of a volume that is packed, all of them: squash.c. Their numbers, less FAT_ODD */
uint32_t fat_hash(const char *s, size_t len), fat_slots(const Vol *v, const char *s, size_t len);
bool fat_same(const char *a, size_t la, const char *b, size_t lb);
long fat_name_ok(const Node *dir, const char *s, size_t len);
long vol_unmount(Vol *v, Mount *m); /* m: the only mount of it, with the caller's reference */
void vol_close(Vol *v);             /* the last mount of it has gone already */
long vol_commit(Vol *v); /* all that was logged is on the disk when it returns, with the data it speaks of */
long vol_grow(Vol *v, uint64_t nblocks);
bool vol_check(Vol *v);  /* everything written; does what is free add up to all that is nobody's? */
void vols_trim(void);     /* the disks are told now of what has become free */
long vol_trim(Vol *v, uint64_t start, uint64_t *len, uint64_t least); /* and of all that is free in *len bytes from start on, in runs of `least` or more: how many */
bool vol_frees(Vol *v);  /* blocks are about to become free: vol_commit would do it */
uint64_t vol_room(Vol *v, uint64_t at, uint64_t before, uint64_t want, uint64_t *got); /* lock held: for a file's blocks from `at` on, of which the one before is there (or 0) */
uint64_t vol_alloc(Vol *v, uint64_t goal, uint64_t want, uint64_t *got); /* lock held: a run of up to `want` free blocks, at goal if it can be; 0: none */
void vol_unalloc(Vol *v, uint64_t at, uint64_t count); /* lock held: vol_alloc's, and no file was given them */
bool vol_node(Vol *v, Node *n);      /* a new one of v's */
void vol_node_gone(Node *n);         /* its last reference went */
uint64_t map_find(Node *n, uint64_t at, uint64_t *run); /* where block `at` is, or 0 for nowhere, and for how many blocks that goes on */
bool map_put(Node *n, uint64_t at, uint64_t disk, uint64_t count); /* lock held, as for the rest: logged as well */
void map_cut(Node *n, uint64_t at);
bool map_punch(Node *n, uint64_t at, uint64_t end); /* false: no memory, and only some of it is gone */
void log_inode(Node *n);
void log_marks(Node *n);
void log_target(Node *n);
void log_attr(Node *n, const char *name, size_t len, const void *v, size_t size); /* (lock) size ~0: it is gone */
bool vol_attr_fits(const Node *n, const char *name, const void *v, size_t size); /* there is room for it, beside its others but for one of that name */
void log_name(Node *dir, Ent *e, bool gone); /* takes the lock itself, being called with `tree` */
#endif
