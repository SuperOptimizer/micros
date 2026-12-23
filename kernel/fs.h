/* What the file tree (fs.c), file contents on a disk (cache.c) and the volumes (mfs.c) know of each other. */
#ifndef FS_H
#define FS_H
#include "k.h"

enum { S_IFMT = 0170000, S_IFIFO = 0010000, S_IFCHR = 0020000, S_IFDIR = 0040000, S_IFBLK = 0060000, S_IFREG = 0100000, S_IFLNK = 0120000, S_IFSOCK = 0140000, NAME_MAX = 255 };
#define FILE_MAX (1ull << 40)
#define TYPE(n) ((n)->mode & S_IFMT)
#define DEV(major, minor) ((uint64_t)(major) << 8 | ((minor) & 0xff) | ((uint64_t)(minor) & ~0xffull) << 12) /* as stat(2) has it */

typedef struct Vol Vol;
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
struct Node {
    uint32_t uid, gid;    /* whose it is (of a process's in /proc: node_owner) */
    uint32_t mode, nlink; /* stat(2)'s; a directory's nlink is 0 once it has been removed */
    uint64_t ino, size, mtime, rdev;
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
    int pid;                 /* ... from that process */
    bool unnamed;            /* a pipe or a memory file that never had a name; what that file was to be called is in `link` */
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
    uint64_t nmapped, dsize; /* blocks in all of them; the size the disk has been told, which counts only what has been written there */
    _Atomic uint32_t over;   /* cache.c: programs' memory is being written straight over some of it: nothing of it that is not in the cache may come there */
    uint32_t dirty, ndirty;  /* cache.c: its pages that the disk does not have yet */
    Node *dnext, *dprev;
};

/* cred.c: may the running thread? */
long node_asked(const Node *n, uint32_t want);
static inline long node_may(const Node *n, uint32_t want) /* 4 read, 2 write, 1 run it or go through it: 0 or -EACCES */
{
    return (n->mode & want * 0111) == want * 0111 ? 0 : node_asked(n, want); /* mostly everybody may */
}
bool node_mine(const Node *n);
void made_owner(const Node *n, uint32_t *uid, uint32_t *gid);
static inline void node_owner(const Node *n, uint32_t *uid, uint32_t *gid)
{
    *uid = n->uid, *gid = n->gid;
    if (n->made && n->pid) made_owner(n, uid, gid);
}

/* fs.c */
extern Mutex tree; /* every directory's entries, and nlink and parent of every node */
Node *node_new(uint32_t mode, Vol *v);
Ent *ent_new(const char *name, size_t len);
Ent *ent_find(Node *dir, const char *name, size_t len);
void ent_attach(Node *dir, Ent *e, Node *n);
void ent_remove(Node *dir, Ent *e);
bool fs_mount(Vol *v, const char *name, const char *other); /* a volume into "/", under the first of the names that is free. It gets a reference to its root */
long fs_mount_at(Vol *v, Node *over); /* or in the place of a directory, which is there again once the volume has gone */
void fs_unmount(Vol *v);              /* (tree) nobody is in it */
size_t fs_mounts(char *t, size_t cap, bool info); /* what is mounted where, for /proc: as in mounts, or as in mountinfo */

void fs_disk(const Blk *b, uint64_t rdev, bool gone); /* a disk or a partition has come, or is gone: so in /dev */

/* part.c: a disk or a partition as a file */
extern const FileOps blk_ops;
long blk_open(File *f);
long blk_sync(const Node *n);

/* vfio.c */
extern const FileOps vfio_ops, vfio_group_ops, vfio_bar_ops;
enum { PTS_MAJOR = 136 };
enum { VFIO_RDEV = DEV(10, 196), VFIO_GROUP_MAJOR = 240 };
long vfio_open(File *f);
void vfio_files(Node *(*make)(Node *dir, const char *name, uint32_t mode), Node *root); /* the files for them, and /sys */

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
long file_truncate(Node *n, uint64_t size);
void file_drop(Node *n); /* n is going: so do its pages */
long file_read(Node *n, uint64_t buf, uint64_t len, uint64_t off, bool user);
long file_direct(Node *n, uint64_t buf, uint64_t len, uint64_t off); /* the same into the running program's memory, and not into the cache */
long file_direct_write(Node *n, uint64_t buf, uint64_t len, uint64_t off); /* and from there */
long file_write(Node *n, uint64_t buf, uint64_t len, uint64_t off, bool user);
uint64_t cache_bytes(void); /* the memory it has taken */
void disks_sync(void); /* everything on every volume, for good */
void disks_hold(bool on); /* on: from now until off nobody writes a file back, or has a reference to one for that */
void disk_stir(bool now); /* there is something to write: in a few seconds, or now */

/* procfs.c */
enum { /* Node.made */
    PROC_CPUINFO = 1, PROC_MEMINFO, PROC_PNP, PROC_PARTITIONS, PROC_STAT, PROC_VMSTAT, PROC_UPTIME, PROC_LOADAVG, PROC_BOOT_ID, PROC_UUID, PROC_HOSTNAME, /* text about the machine */
    PID_STAT, PID_STATM, PID_STATUS, PID_COMM, PID_CMDLINE, PID_ENVIRON, PID_MAPS, PID_LIMITS, PID_CGROUP, PID_MOUNTS, PID_MOUNTINFO, PID_OOM, PID_LOGINUID, /* and about process `pid`, or its thread `rdev` */
    PID_PAGEMAP, SYS_BAR /* a device's memory: vfio.c */,
    PROC_SELF, PROC_THREAD_SELF, PID_EXE, PID_CWD, PID_ROOT, PID_FD /* number `rdev` */, /* links */
    PROC_TOP, PROC_PID, PID_FDS, PID_TASKS, PID_TASK, /* directories */
};
char *proc_text(const Node *n, size_t *len);
long proc_write(const Node *n, const char *t);
void proc_fresh(Node *dir, const char *name, size_t len); /* (tree) a made directory has what it should have now: under that name, or, if that is null, all of it */
void proc_files_init(Node *(*make)(Node *dir, const char *name, uint32_t mode), Node *root);
size_t files_list(int pid, int *v, size_t cap); /* (fs.c) the numbers a process has files under: how many, and as many of them as fit */

/* mfs.c */
struct Vol {
    Vol *next;
    Blk *b;
    char name[48], label[NAME_MAX + 1]; /* its disk's; and what the directory is called that it is */
    Ent *at;       /* that directory's name (tree) */
    Node *covered; /* and what had it before, or null */
    uint64_t dev, nblocks;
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
long vol_mount(Blk *b, Node *over);
long vol_unmount(Node *root); /* the reference is taken */
long vol_commit(Vol *v); /* all that was logged is on the disk when it returns, with the data it speaks of */
bool vol_check(Vol *v);  /* everything written; does what is free add up to all that is nobody's? */
void vols_trim(void);     /* the disks are told now of what has become free */
long vol_trim(Vol *v, uint64_t start, uint64_t *len, uint64_t least); /* and of all that is free in *len bytes from start on, in runs of `least` or more: how many */
bool vol_frees(Vol *v);  /* blocks are about to become free: vol_commit would do it */
uint64_t vol_alloc(Vol *v, uint64_t goal, uint64_t want, uint64_t *got); /* lock held: a run of up to `want` free blocks, at goal if it can be; 0: none */
void vol_unalloc(Vol *v, uint64_t at, uint64_t count); /* lock held: vol_alloc's, and no file was given them */
void vol_node(Vol *v, Node *n);      /* a new one of v's */
void vol_node_gone(Node *n);         /* its last reference went */
uint64_t map_find(Node *n, uint64_t at, uint64_t *run); /* where block `at` is, or 0 for nowhere, and for how many blocks that goes on */
bool map_put(Node *n, uint64_t at, uint64_t disk, uint64_t count); /* lock held, as for the rest: logged as well */
void map_cut(Node *n, uint64_t at);
void log_inode(Node *n);
void log_target(Node *n);
void log_name(Node *dir, Ent *e, bool gone); /* takes the lock itself, being called with `tree` */
#endif
