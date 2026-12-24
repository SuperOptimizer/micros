/* Attributes with names, access lists and the powers of programs: attrs DIR, with its files there, as root. Says "attrs: ok" and exits with 0, or says what failed. The same on Linux.
   DIR/attrs-kept is left there, and looked at and removed the next time ("attrs: ok, found again"), which may be after a restart; DIR/attrs-given, if there is one, came with the volume (ext4.sh). */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int failed;
#define CHECK(x) \
    do { \
        if (!(x)) printf("attrs: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno), failed++; \
    } while (0)
#define ACCESS  "system.posix_acl_access"
#define DEFAULT "system.posix_acl_default"
#define POWERS  "security.capability"
static int fails(long r, int why) { return r == -1 && errno == why; }
static long set(const char *f, const char *name, const void *v, size_t n, int flags) { return syscall(188, f, name, v, n, (long)flags); }
static long get(const char *f, const char *name, void *v, size_t n) { return syscall(191, f, name, v, n); }
static long list(const char *f, char *v, size_t n) { return syscall(194, f, v, n); }
static long gone(const char *f, const char *name) { return syscall(197, f, name); }
static int has(const char *f, const char *name, const void *v, size_t n)
{
    static char b[70000];
    return get(f, name, b, sizeof b) == (long)n && !memcmp(b, v, n);
}
static int listed(const char *f, const char *name)
{
    char b[4096];
    long n = list(f, b, sizeof b);
    for (char *p = b; n > 0 && p < b + n; p += strlen(p) + 1)
        if (!strcmp(p, name)) return 1;
    return 0;
}
static mode_t mode(const char *f)
{
    struct stat st;
    return stat(f, &st) ? 0 : st.st_mode & 07777;
}
static long touch(const char *f, mode_t m)
{
    int fd = open(f, O_CREAT | O_EXCL | O_WRONLY, m);
    return fd < 0 ? -1 : close(fd);
}
typedef struct {
    uint32_t version;
    struct {
        uint16_t tag, perm;
        uint32_t id;
    } a[12];
} List;
enum { U = 1, UN = 2, G = 4, GN = 8, M = 16, O = 32 };
static size_t made(List *l, const char *s) /* "u7 u1000:6 g5 g50:4 m7 o0" */
{
    int n = 0;
    for (l->version = 2; *s; n++) {
        char k = *s++;
        unsigned long id = strtoul(s, (char **)&s, 10);
        int named = *s == ':';
        if (named) l->a[n].id = (uint32_t)id, id = strtoul(s + 1, (char **)&s, 10);
        else l->a[n].id = ~0u;
        l->a[n].tag = k == 'u' ? (named ? UN : U) : k == 'g' ? (named ? GN : G) : k == 'm' ? M : O, l->a[n].perm = (uint16_t)id;
        while (*s == ' ') s++;
    }
    return 4 + 8 * (size_t)n;
}
static long allow(const char *f, const char *which, const char *s)
{
    List l;
    size_t n = made(&l, s);
    return set(f, which, &l, n, 0);
}
static int says(const char *f, const char *which, const char *s)
{
    List l;
    size_t n = made(&l, s);
    return has(f, which, &l, n);
}
/* What user uid, in group gid and more, may do with f: the bits of access(2). */
static int may(const char *f, unsigned uid, unsigned gid, unsigned more)
{
    int st;
    pid_t p = fork();
    if (!p) {
        int r = 0;
        if (syscall(116, 1l, &more) || syscall(119, (long)gid, (long)gid, (long)gid) || syscall(117, (long)uid, (long)uid, (long)uid)) _exit(99);
        for (int b = 1; b < 8; b *= 2) r |= !access(f, b) ? b : 0;
        _exit(r);
    }
    return waitpid(p, &st, 0) == p && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
static int as(unsigned uid, void (*f)(void))
{
    int st;
    fflush(stdout);
    pid_t p = fork();
    if (!p) {
        if (syscall(116, 0l, 0l) || syscall(119, (long)uid, (long)uid, (long)uid) || syscall(117, (long)uid, (long)uid, (long)uid)) _exit(99);
        failed = 0, f(), fflush(stdout);
        _exit(failed);
    }
    return waitpid(p, &st, 0) == p && st == 0;
}

static void names(void)
{
    char v[300], big[66000], name[300];
    memset(big, 'b', sizeof big);
    CHECK(!touch("f", 0644) && !mkdir("d", 0755) && !symlink("f", "l"));
    CHECK(list("f", v, sizeof v) == 0 && fails(get("f", "user.a", v, sizeof v), ENODATA));
    CHECK(!set("f", "user.a", "one", 3, 0) && has("f", "user.a", "one", 3) && has("l", "user.a", "one", 3) && listed("f", "user.a"));
    CHECK(get("f", "user.a", 0, 0) == 3 && fails(get("f", "user.a", v, 2), ERANGE) && list("f", 0, 0) == 7 && fails(list("f", v, 6), ERANGE));
    CHECK(fails(set("f", "user.a", "two", 3, 1), EEXIST) && fails(set("f", "user.b", "two", 3, 2), ENODATA) && fails(set("f", "user.a", "x", 1, 4), EINVAL));
    CHECK(!set("f", "user.a", "", 0, 2) && get("f", "user.a", v, 9) == 0 && !set("f", "user.b", "two", 3, 1) && listed("f", "user.a") && listed("f", "user.b"));
    CHECK(!gone("f", "user.a") && fails(gone("f", "user.a"), ENODATA) && !listed("f", "user.a") && has("f", "user.b", "two", 3));
    CHECK(fails(set("f", "user.", "x", 1, 0), EINVAL) && fails(set("f", "nobody.x", "x", 1, 0), EOPNOTSUPP) && fails(set("f", "", "x", 1, 0), ERANGE) && fails(set("f", "user.big", big, 65537, 0), E2BIG));
    memset(name, 'n', sizeof name), memcpy(name, "user.", 5), name[256] = 0;
    CHECK(fails(set("f", name, "x", 1, 0), ERANGE) && (name[255] = 0, !set("f", name, "x", 1, 0)) && has("f", name, "x", 1) && !gone("f", name));
    CHECK(fails(set("none", "user.a", "x", 1, 0), ENOENT) && fails(set("l/x", "user.a", "x", 1, 0), ENOTDIR));
    /* a link of its own: root may, but nothing that is the user's */
    CHECK(fails(syscall(189, "l", "user.a", "x", 1l, 0l), EPERM) && !syscall(189, "l", "trusted.a", "x", 1l, 0l) && syscall(192, "l", "trusted.a", v, 9l) == 1 && !listed("f", "trusted.a"));
    CHECK(!set("d", "user.dir", "yes", 3, 0) && !set("d", "trusted.t", "tt", 2, 0) && !set("d", "security.s", "ss", 2, 0) && has("d", "trusted.t", "tt", 2));
    int fd = open("f", O_RDONLY);
    CHECK(!syscall(190, (long)fd, "user.fd", "by", 2l, 0l) && syscall(193, (long)fd, "user.fd", v, 9l) == 2 && !memcmp(v, "by", 2) && syscall(196, (long)fd, v, 300l) == 7 + 8 && !syscall(199, (long)fd, "user.fd"));
    close(fd);
    CHECK(fails(syscall(193, 999l, "user.fd", v, 9l), EBADF));
    /* they stay with the file, whatever it is called, and are not another's */
    CHECK(!rename("f", "g") && has("g", "user.b", "two", 3) && !link("g", "h") && has("h", "user.b", "two", 3) && !unlink("g") && has("h", "user.b", "two", 3) && !rename("h", "f"));
    /* many, of all sizes, changed and removed in another order */
    int ok = 1, n = 0;
    for (int i = 0; ok && i < 40; i++) snprintf(name, sizeof name, "user.%.*s%d", i % 9, "xxxxxxxxx", i), ok = !set("f", name, big, (size_t)(i * 7 % 50), 0);
    for (int i = 0; ok && i < 40; i += 3) snprintf(name, sizeof name, "user.%.*s%d", i % 9, "xxxxxxxxx", i), ok = !set("f", name, big, 60, 2);
    for (int i = 1; ok && i < 40; i += 3) snprintf(name, sizeof name, "user.%.*s%d", i % 9, "xxxxxxxxx", i), ok = !gone("f", name);
    for (int i = 0; ok && i < 40; i++) snprintf(name, sizeof name, "user.%.*s%d", i % 9, "xxxxxxxxx", i), n += has("f", name, big, i % 3 ? (size_t)(i * 7 % 50) : 60);
    CHECK(ok && n == 27);
}
static void others(void) /* not root */
{
    char v[99];
    CHECK(has("d", "user.dir", "yes", 3) && fails(get("d", "trusted.t", v, 9), ENODATA) && has("d", "security.s", "ss", 2) && !listed("d", "trusted.t") && listed("d", "security.s"));
    CHECK(fails(set("d", "user.dir", "no", 2, 0), EACCES) && fails(set("d", "trusted.t", "x", 1, 0), EPERM) && fails(set("d", "security.s", "x", 1, 0), EPERM) && fails(gone("d", "user.dir"), EACCES));
    CHECK(fails(get("secret", "user.s", v, 9), EACCES) && fails(allow("d", ACCESS, "u7 g7 o7"), EPERM));
    CHECK(!touch("sticky/mine", 0600) && !set("sticky/mine", "user.m", "me", 2, 0) && fails(set("sticky", "user.m", "me", 2, 0), EPERM));
    CHECK(fails(set("sticky/mine", POWERS, "\0\0\0\2\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 20, 0), EPERM) && !unlink("sticky/mine"));
}
static void lists(void)
{
    List l;
    CHECK(!touch("a", 0640) && fails(get("a", ACCESS, &l, sizeof l), ENODATA));
    CHECK(!allow("a", ACCESS, "u6 u1000:7 u1001:4 g4 g50:6 m6 o0") && says("a", ACCESS, "u6 u1000:7 u1001:4 g4 g50:6 m6 o0") && listed("a", ACCESS) && mode("a") == 0660);
    CHECK(may("a", 1000, 1000, 1000) == 6 && may("a", 1001, 1001, 1001) == 4 && may("a", 1002, 1002, 1002) == 0 && may("a", 1002, 50, 1002) == 6 && may("a", 1002, 1002, 0) == 4 && may("a", 1001, 50, 50) == 4 && may("a", 1002, 50, 0) == 6);
    CHECK(!chmod("a", 0444) && says("a", ACCESS, "u4 u1000:7 u1001:4 g4 g50:6 m4 o4") && may("a", 1000, 1000, 1000) == 4 && may("a", 1002, 50, 50) == 4 && mode("a") == 0444);
    /* nobody in particular, though all others may */
    CHECK(!allow("a", ACCESS, "u7 u1000:0 g7 g60:0 m7 o7") && mode("a") == 0777 && may("a", 1000, 1000, 1000) == 0 && may("a", 1001, 60, 60) == 0 && may("a", 1001, 1001, 1001) == 7);
    CHECK(!chown("a", 1000, 1000) && may("a", 1000, 60, 60) == 7 && !chown("a", 0, 0));
    /* one that says no more than a mode is one */
    CHECK(!allow("a", ACCESS, "u6 g4 o1") && mode("a") == 0641 && fails(get("a", ACCESS, &l, sizeof l), ENODATA) && !listed("a", ACCESS));
    CHECK(!allow("a", ACCESS, "u6 g5 m4 o0") && mode("a") == 0640 && !gone("a", ACCESS) && mode("a") == 0640 && !gone("a", ACCESS));
    CHECK(fails(allow("a", ACCESS, "u6 u5:7 g4 o1"), EINVAL) && fails(allow("a", ACCESS, "u6 o1"), EINVAL) && fails(allow("a", ACCESS, "g4 u6 o1"), EINVAL) && fails(allow("a", ACCESS, "u8 g4 o1"), EINVAL) &&
          fails(set("a", ACCESS, "x", 1, 0), EINVAL) && fails(allow("a", DEFAULT, "u6 g4 o1"), EACCES));
    /* what is made in a directory */
    umask(077);
    CHECK(!mkdir("in", 0755) && !chmod("in", 0755) && !allow("in", DEFAULT, "u7 u1000:7 g5 m7 o5") && mode("in") == 0755 && says("in", DEFAULT, "u7 u1000:7 g5 m7 o5"));
    CHECK(!touch("in/f", 0664) && mode("in/f") == 0664 && says("in/f", ACCESS, "u6 u1000:7 g5 m6 o4") && fails(get("in/f", DEFAULT, &l, sizeof l), ENODATA) && may("in/f", 1000, 1000, 1000) == 6);
    CHECK(!mkdir("in/d", 0750) && mode("in/d") == 0750 && says("in/d", ACCESS, "u7 u1000:7 g5 m5 o0") && says("in/d", DEFAULT, "u7 u1000:7 g5 m7 o5") && !mkdir("in/d/e", 0777) && says("in/d/e", DEFAULT, "u7 u1000:7 g5 m7 o5"));
    CHECK(!allow("in", DEFAULT, "u7 g5 o1") && !touch("in/g", 0666) && mode("in/g") == 0640 && fails(get("in/g", ACCESS, &l, sizeof l), ENODATA) && !symlink("x", "in/l"));
    CHECK(!gone("in", DEFAULT) && !touch("in/h", 0666) && mode("in/h") == 0600);
    umask(022);
    CHECK(!unlink("in/f") && !unlink("in/g") && !unlink("in/h") && !unlink("in/l") && !rmdir("in/d/e") && !rmdir("in/d") && !rmdir("in") && !unlink("a"));
}
static uint64_t effective(char **env) /* what the running process has, and in the top bit whether it is watched for it (AT_SECURE) */
{
    uint32_t h[2] = {0x20080522, 0}, d[6] = {0};
    syscall(125, h, d);
    uint64_t secure = 0;
    while (*env) env++;
    while (!*env) env++; /* (more than one where the linker took names out that such a program is not to see) */
    for (uint64_t *v = (uint64_t *)env; *v; v += 2) /* (what comes after the environment; /proc/self/auxv is not for such a program to read) */
        if (v[0] == 23) secure = v[1];
    return d[0] | (uint64_t)d[3] << 32 | secure << 63;
}
static const char *prog;
static int run(const char *what, uint64_t *got) /* as user 1000: what has it? Or -errno */
{
    int p[2], st, r = 0;
    pid_t c = pipe(p) ? -1 : fork();
    if (!c) {
        char fd[12];
        snprintf(fd, sizeof fd, "%d", p[1]);
        if (*what == 'n') syscall(157, 38l /* PR_SET_NO_NEW_PRIVS */, 1l, 0l, 0l, 0l);
        if (*what != 'r' && (syscall(119, 1000l, 1000l, 1000l) || syscall(117, 1000l, 1000l, 1000l))) _exit(99);
        execl(prog, prog, "powers", fd, (char *)0);
        r = -errno;
        _exit(write(p[1], &r, 4) != 4);
    }
    close(p[1]);
    long n = read(p[0], got, 8);
    close(p[0]);
    if (n == 4) memcpy(&r, got, 4);
    return waitpid(c, &st, 0) != c || st || (n != 8 && n != 4) ? -999 : r;
}
static void powers(void)
{
    static char b[1 << 16];
    enum { RAW = 1 << 13, BIND = 1 << 10 };
    uint32_t v[5] = {0x02000001, RAW, 0, 0, 0}, w[5];
    uint64_t got = 0;
    int in = open("/proc/self/exe", O_RDONLY), out = open("prog", O_CREAT | O_WRONLY, 0755);
    for (long n; (n = read(in, b, sizeof b)) > 0;) CHECK(write(out, b, (size_t)n) == n);
    close(in), close(out);
    prog = "./prog";
    CHECK(run("user", &got) == 0 && got == 0);
    CHECK(!set("prog", POWERS, v, 20, 0) && has("prog", POWERS, v, 20) && listed("prog", POWERS));
    CHECK(run("user", &got) == 0 && got == (RAW | 1ull << 63));
    CHECK(run("no new ones", &got) == 0 && (got & ~(1ull << 63)) == 0);
    CHECK(run("root", &got) == 0 && (got & (RAW | BIND)) == (RAW | BIND));
    v[0] = 0x02000000, v[1] = RAW | BIND; /* it may take them, but has to do so itself */
    CHECK(!set("prog", POWERS, v, 20, 0) && run("user", &got) == 0 && got == 1ull << 63);
    CHECK(fails(set("prog", POWERS, v, 19, 0), EINVAL) && fails(set("prog", POWERS, "xxxxxxxxxxxxxxxxxxxx", 20, 0), EINVAL));
    /* another's now, or other contents: no more */
    CHECK(!chown("prog", 0, 0) && fails(get("prog", POWERS, w, 20), ENODATA));
    CHECK(!set("prog", POWERS, v, 20, 0) && !set("prog", "user.x", "x", 1, 0) && (out = open("prog", O_WRONLY | O_APPEND)) >= 0 && write(out, "", 1) == 1 && !close(out) && fails(get("prog", POWERS, w, 20), ENODATA) && has("prog", "user.x", "x", 1));
    CHECK(!unlink("prog"));
}
static void kept(void)
{
    static char long_[3000];
    memset(long_, 'k', sizeof long_);
    uint32_t v[5] = {0x02000001, 1 << 13, 0, 0, 0};
    if (mkdir("../attrs-kept", 0700) && errno == EEXIST) {
        CHECK(!chdir("../attrs-kept"));
        CHECK(has("f", "user.small", "s", 1) && has("f", "user.long", long_, sizeof long_) && has("f", POWERS, v, 20) && !listed("f", "user.gone"));
        CHECK(says("f", ACCESS, "u6 u1000:7 g4 g50:6 m6 o0") && mode("f") == 0660 && may("f", 1000, 1000, 1000) == 0 /* (the directory) */);
        CHECK(says(".", DEFAULT, "u7 u1000:7 g5 m7 o5") && has(".", "trusted.dir", "", 0) && says("g", ACCESS, "u6 u1000:7 g5 m6 o0") && fails(get("h", "user.long", long_, sizeof long_), ENODATA) && has("h", "user.b", "2", 1));
        CHECK(!unlink("f") && !unlink("g") && !unlink("h") && !chdir("../attrs-dir") && !rmdir("../attrs-kept"));
        puts(failed ? "attrs: not as it was left" : "attrs: ok, found again");
        return;
    }
    CHECK(!chdir("../attrs-kept") && !touch("f", 0600) && !touch("h", 0600));
    CHECK(!set("f", "user.gone", "g", 1, 0) && !set("f", "user.small", "s", 1, 0) && !set("f", "user.long", "short", 5, 0) && !set("f", "user.long", long_, sizeof long_, 0) && !set("f", POWERS, v, 20, 0) && !gone("f", "user.gone"));
    CHECK(!allow("f", ACCESS, "u6 u1000:7 g4 g50:6 m6 o0") && !allow(".", DEFAULT, "u7 u1000:7 g5 m7 o5") && !set(".", "trusted.dir", "", 0, 0) && !touch("g", 0660));
    CHECK(!set("h", "user.long", long_, sizeof long_, 0) && !set("h", "user.b", "2", 1, 0) && !gone("h", "user.long") && !chdir("../attrs-dir"));
}
int main(int argc, char **argv, char **env)
{
    if (argc > 2) {
        uint64_t e = effective(env);
        return write(atoi(argv[2]), &e, 8) != 8;
    }
    char at[300], v[99];
    snprintf(at, sizeof at, "%s/attrs-dir", argc > 1 && argv[1][0] == '/' ? argv[1] : "/tmp");
    umask(022);
    if (mkdir(at, 0755) || chdir(at)) return printf("attrs: FAILED: %s\n", at), 1;
    if (!access("../attrs-given", F_OK)) {
        CHECK(has("../attrs-given/f", "user.given", "from Linux", 10) && has("../attrs-given/f", "security.capability", "\1\0\0\2\0\x20\0\0\0\0\0\0\0\0\0\0\0\0\0", 20) && says("../attrs-given/f", ACCESS, "u6 u1000:6 g4 m6 o4"));
        CHECK(!set("../attrs-given/f", "user.more", "from here", 9, 0) && !gone("../attrs-given/g", "user.given") && get("../attrs-given/g", "user.long", 0, 0) == 2000 && !unlink("../attrs-given/h"));
    }
    names();
    CHECK(!touch("secret", 0600) && !set("secret", "user.s", "s", 1, 0) && !mkdir("sticky", 01777) && !chmod("sticky", 01777));
    CHECK(as(1000, others));
    lists();
    powers();
    CHECK(fails(set("/proc/self/status", "user.a", "x", 1, 0), EOPNOTSUPP) || errno == EPERM || errno == EACCES);
    CHECK(fails(get("/proc/self/status", "user.a", v, 9), EOPNOTSUPP));
    kept();
    CHECK(!unlink("f") && !unlink("l") && !unlink("secret") && !rmdir("d") && !rmdir("sticky") && !chdir("..") && !rmdir("attrs-dir"));
    puts(failed ? "attrs: FAILED" : "attrs: ok");
    return failed != 0;
}
