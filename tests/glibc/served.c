/* served: a file system whose server is a program, by /dev/fuse and without libfuse: this program is both. Names, contents, what is mapped and run, what the server
   refuses, delays and never answers; and that it is told what is closed and forgotten. As root; the same on Linux. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failed;
#define CHECK(x) ((x) ? (void)0 : (void)(printf("served: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno), fflush(stdout), failed++))
#define FAILS(x, e) CHECK((errno = 0, (x) == -1 && errno == (e)))
typedef unsigned long u64;
typedef unsigned u32;

/* ---- the server ---- */

enum { MOST = 300, NAMES = 64 };
typedef struct {
    int used, mode, nlink, open;
    u64 gen, lookups, size, mtime;
    u32 uid, gid;
    char *data;
    struct { char name[40]; int to; } in[NAMES]; /* a directory's */
    char attr[40], value[40];
} File;
static File *f; /* [1] is the root. The rest: as they come */
static int dev, valid /* for so many seconds is what is said so */, forgot, asleep;
static u64 waiting; /* a question about "slow" */
typedef struct { u32 len, op; u64 unique, node; u32 uid, gid, pid, pad; } In;
typedef struct { u64 ino, size, blocks, atime, mtime, ctime; u32 ansec, mnsec, cnsec, mode, nlink, uid, gid, rdev, blksize, flags; } Attr;
typedef struct { u64 node, gen, valid, avalid; u32 nsec, ansec; Attr a; } Entry;
typedef struct { u64 valid, pad; Attr a; } Got;

static void say(u64 unique, int err, const void *p, size_t n)
{
    struct { u32 len; int err; u64 unique; } h = {(u32)(16 + n), err, unique};
    struct iovec v[2] = {{&h, 16}, {(void *)p, n}};
    if (writev(dev, v, n ? 2 : 1) != (long)(16 + n) && errno != ENOENT && errno != ENODEV) printf("served: FAILED: an answer of %zu bytes: errno %d\n", n, errno);
}
static Attr attr(int i)
{
    File *x = &f[i];
    return (Attr){.ino = (u64)i, .size = x->size, .blocks = (x->size + 511) / 512, .mtime = x->mtime, .atime = x->mtime, .ctime = x->mtime, .mode = (u32)x->mode, .nlink = (u32)x->nlink, .uid = x->uid, .gid = x->gid, .blksize = 4096};
}
static Entry entry(int i)
{
    f[i].lookups++;
    return (Entry){(u64)i, f[i].gen, (u64)valid, (u64)valid, 0, 0, attr(i)};
}
static int *place(File *d, const char *name)
{
    for (int i = 0; i < NAMES; i++)
        if (d->in[i].to && !strcmp(d->in[i].name, name)) return &d->in[i].to;
    return NULL;
}
static int put(File *d, const char *name, int to)
{
    for (int i = 0; i < NAMES; i++)
        if (!d->in[i].to) return strcpy(d->in[i].name, name), d->in[i].to = to, f[to].nlink++, 0;
    return -ENOSPC;
}
static void gone(int i) /* perhaps */
{
    if (i > 1 && !f[i].nlink && !f[i].lookups && !f[i].open) {
        const u64 gen = f[i].gen;
        free(f[i].data), memset(&f[i], 0, sizeof f[i]), f[i].gen = gen + 1;
    }
}
static int fresh(const In *q, int mode)
{
    for (int i = 2; i < MOST; i++)
        if (!f[i].used) return f[i].used = 1, f[i].mode = mode, f[i].uid = q->uid, f[i].gid = q->gid, f[i].mtime = 1000000000, i;
    return 0;
}
static int empty(const File *d)
{
    for (int i = 0; i < NAMES; i++)
        if (d->in[i].to) return 0;
    return 1;
}
static void sized(File *x, u64 n)
{
    x->data = realloc(x->data, n + 1);
    if (n > x->size) memset(x->data + x->size, 0, n - x->size);
    x->size = n;
}
static void answer(const In *q, char *a /* what comes after it */)
{
    enum { LOOKUP = 1, FORGET, GETATTR, SETATTR, READLINK, SYMLINK, MKDIR = 9, UNLINK, RMDIR, RENAME, LINK, OPEN, READ, WRITE, STATFS, RELEASE, SETXATTR = 21, GETXATTR, LISTXATTR, REMOVEXATTR, FLUSH, INIT, READDIR = 28, RELEASEDIR, CREATE = 35, INTERRUPT, RENAME2 = 45 };
    static char buf[1 << 17];
    const u64 *l = (u64 *)a;
    const u32 *w = (u32 *)a;
    const int id = (int)q->node;
    File *x = &f[id];
    int *p, i, r = 0;
    Entry e;
    if (q->op != INIT && q->op != INTERRUPT && q->op != STATFS && (id < 1 || id >= MOST || !x->used)) return printf("served: FAILED: asked for %d, by %u\n", id, q->op), say(q->unique, -ESTALE, NULL, 0);
    switch (q->op) {
    case INIT: {
        u32 v[16] = {7, 31, w[2], w[3] & (1 | 32), 0, 1 << 16, 1, 16 << 16};
        return say(q->unique, 0, v, 64);
    }
    case LOOKUP: return (p = place(x, a)) ? e = entry(*p), say(q->unique, 0, &e, sizeof e) : say(q->unique, -ENOENT, NULL, 0);
    case FORGET: x->lookups -= l[0], forgot++; return gone(id);
    case INTERRUPT:
        if (l[0] == waiting) say(waiting, -EINTR, NULL, 0), waiting = 0;
        return;
    case SETATTR:
        if (w[0] & 1) x->mode = (x->mode & S_IFMT) | (int)(w[17] & 07777);
        if (w[0] & 2) x->uid = w[19];
        if (w[0] & 4) x->gid = w[20];
        if (w[0] & 8) sized(x, l[2]);
        if (w[0] & 32) x->mtime = l[5]; /* fall through */
    case GETATTR: {
        Got g = {(u64)valid, 0, attr(id)};
        return say(q->unique, 0, &g, sizeof g);
    }
    case READLINK: return say(q->unique, 0, x->data, x->size);
    case SYMLINK: case MKDIR: case CREATE: {
        const char *name = a + (q->op == MKDIR ? 8 : q->op == CREATE ? 16 : 0);
        if (place(x, name)) return say(q->unique, -EEXIST, NULL, 0);
        if (!strcmp(name, "refused")) return say(q->unique, -EDQUOT, NULL, 0);
        i = fresh(q, q->op == MKDIR ? S_IFDIR | (int)w[0] : q->op == CREATE ? S_IFREG | (int)(w[1] & 07777) : S_IFLNK | 0777);
        if (!i || put(x, name, i)) return say(q->unique, -ENOSPC, NULL, 0);
        if (q->op == SYMLINK) sized(&f[i], strlen(name + strlen(name) + 1)), memcpy(f[i].data, name + strlen(name) + 1, f[i].size);
        struct { Entry e; u64 fh; u32 flags, pad; } both = {entry(i), (u64)i, 0, 0};
        if (q->op == CREATE) f[i].open++;
        return say(q->unique, 0, &both, q->op == CREATE ? sizeof both : sizeof both.e);
    }
    case LINK:
        i = (int)l[0];
        if (place(x, a + 8)) return say(q->unique, -EEXIST, NULL, 0);
        put(x, a + 8, i), e = entry(i);
        return say(q->unique, 0, &e, sizeof e);
    case UNLINK: case RMDIR:
        if (!(p = place(x, a))) return say(q->unique, -ENOENT, NULL, 0);
        if (q->op == RMDIR && !empty(&f[*p])) return say(q->unique, -ENOTEMPTY, NULL, 0);
        i = *p, *p = 0, f[i].nlink--, gone(i);
        return say(q->unique, 0, NULL, 0);
    case RENAME: case RENAME2: {
        const char *old = a + (q->op == RENAME ? 8 : 16), *new = old + strlen(old) + 1;
        File *to = &f[l[0]];
        int *o = place(to, new);
        if (!(p = place(x, old))) return say(q->unique, -ENOENT, NULL, 0);
        if (o && f[*o].mode & S_IFDIR && !empty(&f[*o]) && !(f[*o].mode & S_IFREG)) return say(q->unique, -ENOTEMPTY, NULL, 0);
        if (q->op == RENAME2 && w[2] == 2) i = *p, *p = *o, *o = i;
        else {
            if (o) i = *o, *o = 0, f[i].nlink--, gone(i);
            i = *p, *p = 0, f[i].nlink--, put(to, new, i);
        }
        return say(q->unique, 0, NULL, 0);
    }
    case OPEN: {
        struct { u64 fh; u32 flags, pad; } o = {(u64)id, 0, 0};
        if (x->mode == (S_IFREG | 0444) && x->size == 3) o.flags = 1; /* "counts", "slow" and "never" are not to be kept by anybody (DIRECT_IO) */
        x->open++;
        return say(q->unique, 0, &o, sizeof o);
    }
    case RELEASE: x->open--, say(q->unique, 0, NULL, 0); return gone(id);
    case READ: {
        u32 n = w[4];
        if (x->size == 3 && !memcmp(x->data, "slo", 3)) {
            waiting = q->unique, asleep++;
            return;
        }
        if (x->size == 3 && !memcmp(x->data, "nev", 3)) return (void)asleep++;
        if (x->size == 3 && !memcmp(x->data, "cou", 3)) {
            int used = 0, open = 0;
            for (i = 2; i < MOST; i++) used += f[i].used, open += f[i].open;
            n = l[1] ? 0 : (u32)sprintf(buf, "%d %d %d %d\n", used, open, forgot, asleep);
            return say(q->unique, 0, buf, n);
        }
        if (l[0] != q->node) printf("served: FAILED: read with another's number, %lu of %lu\n", l[0], q->node);
        n = l[1] >= x->size ? 0 : x->size - l[1] < n ? (u32)(x->size - l[1]) : n;
        return say(q->unique, 0, x->data + l[1], n);
    }
    case WRITE:
        if (l[1] + w[4] > x->size) sized(x, l[1] + w[4]);
        memcpy(x->data + l[1], a + 40, w[4]), x->mtime++;
        return say(q->unique, 0, (u32[2]){w[4], 0}, 8);
    case STATFS: {
        u64 v[10] = {1000, 500, 400, 77, 66, 4096ul | 99ul << 32, 4096};
        return say(q->unique, 0, v, 80);
    }
    case SETXATTR:
        if (strlen(a + 8) > 39 || w[0] > 39) return say(q->unique, -ENOSPC, NULL, 0);
        strcpy(x->attr, a + 8), memset(x->value, 0, 40), memcpy(x->value, a + 8 + strlen(a + 8) + 1, w[0]);
        return say(q->unique, 0, NULL, 0);
    case GETXATTR: case LISTXATTR: {
        const char *v = q->op == GETXATTR ? x->value : x->attr;
        const u32 n = q->op == GETXATTR ? (u32)strlen(v) : *v ? (u32)strlen(v) + 1 : 0, says[2] = {n, 0};
        if (q->op == GETXATTR && (!x->attr[0] || strcmp(a + 8, x->attr))) return say(q->unique, -ENODATA, NULL, 0);
        return !w[0] ? say(q->unique, 0, says, 8) : w[0] < n ? say(q->unique, -ERANGE, NULL, 0) : say(q->unique, 0, v, n);
    }
    case REMOVEXATTR: r = x->attr[0] ? 0 : -ENODATA, x->attr[0] = 0; return say(q->unique, r, NULL, 0);
    case FLUSH: return say(q->unique, 0, NULL, 0);
    case READDIR: { /* the offset: how many of the names have been told */
        u32 n = 0, most = w[4];
        for (i = (int)l[1]; i < NAMES; i++) {
            if (!x->in[i].to) continue;
            const u32 len = (u32)strlen(x->in[i].name), room = (24 + len + 7) & ~7u;
            if (n + room > most) break;
            const u64 at[2] = {(u64)x->in[i].to, (u64)i + 1};
            const u32 more[2] = {len, (u32)f[x->in[i].to].mode >> 12};
            memset(buf + n, 0, room), memcpy(buf + n, at, 16), memcpy(buf + n + 16, more, 8), memcpy(buf + n + 24, x->in[i].name, len), n += room;
        }
        return say(q->unique, 0, buf, n);
    }
    default: return say(q->unique, -ENOSYS, NULL, 0); /* opendir too */
    }
}
static void special(const char *name)
{
    const In q = {0};
    const int i = fresh(&q, S_IFREG | 0444);
    sized(&f[i], 3), memcpy(f[i].data, name, 3), put(&f[1], name, i);
}
static int serve(void)
{
    static char b[1 << 18];
    f = calloc(MOST, sizeof *f);
    f[1].used = 1, f[1].mode = S_IFDIR | 0755, f[1].nlink = 2;
    special("counts"), special("slow"), special("never");
    for (;;) {
        const long n = read(dev, b, sizeof b);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return fflush(stdout), errno == ENODEV ? 0 : 1;
        if (n < 40 || (u32)n != ((In *)b)->len) return printf("served: FAILED: a question of %ld bytes\n", n), fflush(stdout), 1;
        answer((In *)b, b + 40);
    }
}

/* ---- who uses it ---- */

static char at[64];
static const char *in(const char *name)
{
    static char b[4][300];
    static int k;
    char *to = b[k++ % 4];
    return snprintf(to, 300, "%.63s/%.200s", at, name), to;
}
static pid_t begin(int secs)
{
    char o[200];
    strcpy(at, "/tmp/servedXXXXXX"), valid = secs;
    CHECK(mkdtemp(at) != NULL);
    if ((dev = open("/dev/fuse", O_RDWR | O_CLOEXEC)) < 0) return rmdir(at), 0;
    snprintf(o, sizeof o, "fd=%d,rootmode=40000,user_id=0,group_id=0,default_permissions,allow_other", dev);
    const int r = mount("server", at, "fuse.served", MS_NOSUID | MS_NODEV, o);
    if (r) return printf("served: no mount (errno %d)\n", errno), close(dev), rmdir(at), 0;
    pid_t p = fork();
    if (!p) _exit(serve());
    close(dev);
    return p;
}
static int counts(int which)
{
    char b[100] = "";
    int v[4] = {-1, -1, -1, -1}, g = open(in("counts"), O_RDONLY);
    CHECK(g >= 0 && read(g, b, 99) > 0 && !close(g) && sscanf(b, "%d %d %d %d", &v[0], &v[1], &v[2], &v[3]) == 4);
    return v[which];
}
static int holds(const char *name, const char *what)
{
    char b[200] = "";
    const int g = open(in(name), O_RDONLY);
    const long n = read(g, b, 199);
    close(g);
    return n == (long)strlen(what) && !strcmp(b, what);
}
static int makes(const char *name, const char *what)
{
    const int g = open(in(name), O_WRONLY | O_CREAT | O_EXCL, 0644);
    return g >= 0 && write(g, what, strlen(what)) == (long)strlen(what) && !close(g);
}
static void names(void)
{
    struct stat s, t;
    char b[300];
    CHECK(!stat(at, &s) && S_ISDIR(s.st_mode) && s.st_ino == 1);
    FAILS(stat(in("none"), &s), ENOENT);
    umask(022);
    CHECK(makes("a", "first") && holds("a", "first") && !stat(in("a"), &s) && s.st_size == 5 && s.st_mode == (S_IFREG | 0644) && s.st_nlink == 1 && !s.st_uid);
    FAILS(open(in("a"), O_WRONLY | O_CREAT | O_EXCL, 0600), EEXIST);
    FAILS(open(in("refused"), O_WRONLY | O_CREAT, 0600), EDQUOT); /* whatever the server says */
    CHECK(!mkdir(in("d"), 0777) && !stat(in("d"), &s) && s.st_mode == (S_IFDIR | 0755) && !mkdir(in("d/e"), 0700));
    FAILS(mkdir(in("d"), 0700), EEXIST);
    FAILS(rmdir(in("d")), ENOTEMPTY);
    FAILS(unlink(in("d")), EISDIR);
    FAILS(rmdir(in("a")), ENOTDIR);
    CHECK(!link(in("a"), in("d/e/h")) && !stat(in("d/e/h"), &s) && s.st_nlink == 2 && !stat(in("a"), &t) && s.st_ino == t.st_ino);
    FAILS(link("/dev/null", in("x")), EXDEV);
    CHECK(!symlink("d/e/h", in("s")) && !lstat(in("s"), &s) && S_ISLNK(s.st_mode) && s.st_size == 5 && readlink(in("s"), b, 300) == 5 && !memcmp(b, "d/e/h", 5) && holds("s", "first"));
    CHECK(!rename(in("a"), in("d/b")) && holds("d/b", "first"));
    FAILS(stat(in("a"), &s), ENOENT);
    FAILS(rename(in("d"), in("d/e/d")), EINVAL);
    FAILS(rename(in("a"), in("d/c")), ENOENT);
    CHECK(makes("n", "new") && !rename(in("n"), in("d/b")) && holds("d/b", "new") && holds("d/e/h", "first") && !stat(in("d/e/h"), &s) && s.st_nlink == 1);
    CHECK(makes("n", "x"));
    FAILS(syscall(316, -100, in("n"), -100, in("d/b"), 1), EEXIST); /* renameat2: not over another; and the one for the other */
    CHECK(!syscall(316, -100, in("n"), -100, in("d/b"), 2) && holds("n", "new") && holds("d/b", "x"));
    const int was = open(".", O_RDONLY);
    CHECK(!chdir(in("d/e")) && getcwd(b, 300) && !strcmp(b, in("d/e")) && !stat("../b", &s) && s.st_size == 1 && !fchdir(was) && !close(was));
    for (int i = 0; i < 50; i++) snprintf(b, sizeof b, "d/a name of some length, %d", i), CHECK(makes(b, "."));
    DIR *d = opendir(in("d"));
    int n = 0, e = 0;
    for (struct dirent *x; d && (x = readdir(d)); n++) e += !strcmp(x->d_name, "e") && x->d_type == DT_DIR;
    CHECK(n == 52 && e == 1);
    rewinddir(d);
    for (n = 0; d && readdir(d);) n++;
    CHECK(n == 52 && !closedir(d));
    for (int i = 0; i < 50; i++) snprintf(b, sizeof b, "d/a name of some length, %d", i), CHECK(!unlink(in(b)));
    CHECK(!unlink(in("d/e/h")) && !unlink(in("d/b")) && !unlink(in("s")) && !unlink(in("n")) && !rmdir(in("d/e")) && !rmdir(in("d")));
    FAILS(open(in("d/e/h"), O_RDONLY), ENOENT);
}
static void contents(void)
{
    enum { N = 300000 };
    static char b[N], c[N];
    struct stat s;
    for (int i = 0; i < N; i++) b[i] = (char)(i * 7 + i / 251);
    int g = open(in("big"), O_RDWR | O_CREAT, 0600), h;
    CHECK(g >= 0 && write(g, b, N) == N && !fstat(g, &s) && s.st_size == N && pread(g, c, N, 0) == N && !memcmp(b, c, N));
    CHECK((h = open(in("big"), O_RDONLY)) >= 0);
    for (int i = 0, k = 1; i < N; i += k, k = k * 3 % 7919) { /* in all sizes, one after the other */
        const int most = N - i < k ? N - i : k;
        memset(c, 0, (size_t)most);
        if (read(h, c, (size_t)k) != most || memcmp(b + i, c, (size_t)most)) CHECK(!"read in pieces");
    }
    CHECK(read(h, c, 1) == 0 && pwrite(g, "new", 3, 0) == 3 && pread(h, c, 5, 0) == 5 && !memcmp(c, "new", 3) && c[3] == b[3]);
    CHECK(!ftruncate(g, 100) && lseek(g, 0, SEEK_END) == 100 && pread(h, c, N, 0) == 100 && !ftruncate(g, 200) && pread(h, c, N, 0) == 200 && !c[150]);
    CHECK(!close(h) && (h = open(in("big"), O_WRONLY | O_APPEND)) >= 0 && write(h, "end", 3) == 3 && pread(g, c, 9, 200) == 3 && !memcmp(c, "end", 3) && !close(h));
    CHECK((h = open(in("big"), O_WRONLY | O_TRUNC)) >= 0 && !fstat(g, &s) && !s.st_size && pwrite(h, b, 9000, 0) == 9000 && !close(h));
    char *m = mmap(NULL, 9000, PROT_READ, MAP_PRIVATE, g, 0), *w = mmap(NULL, 9000, PROT_READ | PROT_WRITE, MAP_PRIVATE, g, 0), *t = mmap(NULL, 9000, PROT_READ, MAP_SHARED, g, 0);
    CHECK(m != MAP_FAILED && w != MAP_FAILED && t != MAP_FAILED && !memcmp(m, b, 9000) && !memcmp(t, b, 9000) && (w[5000] = 1) && !munmap(w, 9000) && pread(g, c, 9000, 0) == 9000 && !memcmp(c, b, 9000));
    CHECK(!munmap(m, 9000) && !munmap(t, 9000));
    struct iovec v[2] = {{c, 10}, {c + 50, 20}};
    CHECK(preadv(g, v, 2, 5) == 30 && !memcmp(c, b + 5, 10) && !memcmp(c + 50, b + 15, 20) && !fsync(g));
    CHECK(!unlink(in("big")) && pread(g, c, 9000, 0) == 9000 && !memcmp(c, b, 9000) && !close(g)); /* it is open still */
    /* a program */
    g = open("/proc/self/exe", O_RDONLY), h = open(in("prog"), O_WRONLY | O_CREAT, 0755);
    for (long n; (n = read(g, c, N)) > 0;) CHECK(write(h, c, (size_t)n) == n);
    CHECK(!close(g) && !close(h));
    int st = -1;
    pid_t p = fork();
    if (!p) execl(in("prog"), "prog", "seven", NULL), _exit(1);
    CHECK(waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 7 && !unlink(in("prog")));
}
static void rights(void)
{
    struct stat s;
    char b[64];
    CHECK(makes("mine", "m") && !chmod(in("mine"), 0600) && !stat(in("mine"), &s) && s.st_mode == (S_IFREG | 0600));
    int st;
    pid_t p = fork();
    if (!p) {
        if (setgid(1234) || setuid(1234)) _exit(9);
        int bad = open(in("mine"), O_RDONLY) >= 0 || errno != EACCES;
        bad += open(in("other"), O_WRONLY | O_CREAT, 0600) >= 0 || errno != EACCES;
        bad += unlink(in("mine")) != -1 || errno != EACCES;
        bad += chmod(in("mine"), 0666) != -1 || errno != EPERM;
        _exit(bad);
    }
    CHECK(waitpid(p, &st, 0) == p && !st);
    CHECK(!chown(in("mine"), 1234, 5) && !stat(in("mine"), &s) && s.st_uid == 1234 && s.st_gid == 5);
    const struct timespec t[2] = {{5, 0}, {777, 0}};
    CHECK(!utimensat(-100, in("mine"), t, 0) && !stat(in("mine"), &s) && s.st_mtim.tv_sec == 777);
    const char *m = in("mine");
    CHECK(!syscall(188, m, "user.x", "value", 5L, 0L) && syscall(191, m, "user.x", b, 64L) == 5 && !memcmp(b, "value", 5) && syscall(191, m, "user.x", NULL, 0L) == 5 && syscall(194, m, b, 64L) == 7 && !strcmp(b, "user.x"));
    FAILS(syscall(191, m, "user.x", b, 2L), ERANGE);
    FAILS(syscall(191, m, "user.y", b, 64L), ENODATA);
    CHECK(!syscall(197, m, "user.x") && !syscall(194, m, b, 64L) && !unlink(m));
}
static void nothing(int s) { (void)s; }
static void *stats(void *k)
{
    struct stat s;
    char b[100];
    long bad = 0;
    for (int i = 0; i < 100; i++) {
        snprintf(b, sizeof b, "%.63s/t%d", at, (int)(long)k);
        const int g = open(b, O_CREAT | O_RDWR, 0600);
        bad += g < 0 || write(g, &i, 4) != 4 || fstat(g, &s) || s.st_size != 4 || close(g) || stat(b, &s) || unlink(b) || !stat(b, &s);
    }
    return (void *)bad;
}
static void waits(pid_t server)
{
    struct sigaction a;
    char b[9];
    int st;
    struct utsname u;
    const int micros = !uname(&u) && strstr(u.release, "micros");
    memset(&a, 0, sizeof a), a.sa_handler = nothing, sigaction(SIGUSR1, &a, NULL);
    pid_t p = fork();
    if (!p) { /* a signal: the server is told, and says EINTR */
        const int g = open(in("slow"), O_RDONLY);
        _exit(read(g, b, 9) == -1 && errno == EINTR ? 0 : 1);
    }
    for (int i = 0; i < 200 && counts(3) < 1; i++) usleep(10000);
    CHECK(!kill(p, SIGUSR1) && waitpid(p, &st, 0) == p && !st);
    if (!(p = fork())) _exit((int)read(open(in(micros ? "never" : "slow"), O_RDONLY), b, 9)); /* it is killed, and ends; without an answer, too, but on Linux only with one */
    for (int i = 0; i < 200 && counts(3) < 2; i++) usleep(10000);
    CHECK(!kill(p, SIGKILL) && waitpid(p, &st, 0) == p && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
    pthread_t t[8];
    for (long i = 0; i < 8; i++) pthread_create(&t[i], NULL, stats, (void *)i);
    for (int i = 0; i < 8; i++) {
        void *bad;
        pthread_join(t[i], &bad);
        CHECK(!bad);
    }
    long v[15] = {0};
    CHECK(!syscall(137, at, v) && v[0] == 0x65735546 && v[2] == 1000 && v[3] == 500 && v[4] == 400 && v[5] == 77);
    int used = 9, open_ = 9;
    for (int i = 0; i < 200 && ((open_ = counts(1)) > 2 || ((used = counts(0)) != 3 && micros)) /* "counts" itself, and "slow"'s or "never"'s, whose end may be on its way */; i++) usleep(10000);
    CHECK(open_ >= 1 && open_ <= 2 && (used == 3 || !micros) && counts(2) > 50); /* all that was made is closed and forgotten (Linux takes its time over that), */
    /* and nobody answers any more */
    const int g = open(in("counts"), O_RDONLY);
    struct stat s;
    CHECK(g >= 0 && !kill(server, SIGKILL) && waitpid(server, &st, 0) == server);
    FAILS(read(g, b, 9), ENOTCONN);
    FAILS(open(in("more"), O_RDONLY | O_CREAT, 0600), ENOTCONN);
    (void)s, close(g);
}
int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "seven")) return 7;
    alarm(60);
    for (int secs = 0; secs < 2; secs++) {
        const pid_t p = begin(secs);
        if (!p) return printf("served: ok, nothing: no /dev/fuse here\n"), failed != 0;
        names(), contents(), rights(), waits(p);
        CHECK(!umount(at) && !rmdir(at));
        if (secs) break;
        int st;
        const pid_t q = begin(9); /* one that is unmounted: its server finds out */
        CHECK(q > 0 && makes("a", "b"));
        pid_t w = fork(); /* somebody waits for it, for ever, until it is cut off */
        if (!w) {
            char b[9];
            _exit(read(open(in("never"), O_RDONLY), b, 9) == -1 && (errno == ECONNABORTED || errno == ENOTCONN) ? 0 : 1);
        }
        for (int i = 0; i < 200 && counts(3) < 1; i++) usleep(10000);
        CHECK((!umount2(at, 1 /* MNT_FORCE */) || errno == EBUSY) && waitpid(w, &st, 0) == w && !st);
        umount(at);
        CHECK(waitpid(q, &st, 0) == q && !st && !rmdir(at));
    }
    if (!failed) printf("served: ok\n");
    return failed != 0;
}
