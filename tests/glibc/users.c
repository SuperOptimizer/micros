/* Users and groups: what each may do with files and processes, how one becomes another, capabilities, programs that run as their owner. Run as root;
   says "users: ok" and exits with 0, or says what failed. The same on Linux. users DIR: with its files there. */
#define _GNU_SOURCE
#include "lacks.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>

static int failed;
#define CHECK(x) \
    do { \
        if (!(x)) printf("users: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno), failed++; \
    } while (0)
static int fails(long r, int why) { return r == -1 && errno == why; }
/* calls the way the kernel has them: a C library would go round all threads */
static long setresuid_(unsigned r, unsigned e, unsigned s) { return syscall(117, (long)r, (long)e, (long)s); }
static long setresgid_(unsigned r, unsigned e, unsigned s) { return syscall(119, (long)r, (long)e, (long)s); }
static long setprio(int nice) { return syscall(141, 0l, 0l, (long)nice); }
static long ctl(long a, long b, long c) { return syscall(157 /* prctl */, a, b, c, 0l, 0l); }
static long groups(long n, const unsigned *v) { return syscall(116, n, v); }
static long mkdirm(const char *p, mode_t m) { return mkdir(p, m) || chmod(p, m) ? -1 : 0; }
static int is(const char *p, unsigned uid, unsigned gid, unsigned mode)
{
    struct stat st;
    return !lstat(p, &st) && st.st_uid == uid && st.st_gid == gid && (st.st_mode & 07777) == mode;
}
static long touch(const char *p, mode_t m)
{
    int fd = open(p, O_CREAT | O_EXCL | O_WRONLY, m);
    return fd < 0 ? -1 : (long)write(fd, "x", 1) - 1 + close(fd);
}
static int opens(const char *p, int how)
{
    int fd = open(p, how);
    return fd < 0 ? 0 : !close(fd);
}
static void become(unsigned uid, unsigned gid)
{
    CHECK(!groups(0, 0) && !setresgid_(gid, gid, gid) && !setresuid_(uid, uid, uid));
}
/* fn in a process of its own, whose failures count */
static void apart(void (*fn)(void))
{
    int st;
    fflush(stdout);
    pid_t pid = fork();
    if (!pid) failed = 0, fn(), fflush(stdout), _exit(failed != 0);
    CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st));
    if (st) failed++;
}
struct caps {
    unsigned eff, perm, inh;
};
static struct caps caps(void)
{
    unsigned h[2] = {0x20080522, 0};
    struct caps c[2] = {{0}};
    CHECK(!syscall(125, h, c));
    return c[0];
}
static const char *status(int pid, const char *what) /* a line of /proc's */
{
    static char b[4096];
    char name[32];
    snprintf(name, sizeof name, "/proc/%d/status", pid);
    int fd = open(name, O_RDONLY);
    ssize_t n = fd < 0 ? 0 : read(fd, b, sizeof b - 1);
    if (fd >= 0) close(fd);
    b[n > 0 ? n : 0] = 0;
    char *s = strstr(b, what), *e = s ? strchr(s, '\n') : 0;
    if (e) *e = 0;
    return s ? s + strlen(what) : "";
}

static void other(void) /* somebody who is nobody in particular */
{
    become(1000, 1000);
    CHECK(getuid() == 1000 && geteuid() == 1000 && getgid() == 1000 && getegid() == 1000 && !strcmp(status(getpid(), "Uid:"), "\t1000\t1000\t1000\t1000"));
    CHECK(!opens("secret", O_RDONLY) && errno == EACCES && opens("public", O_RDONLY) && !opens("public", O_WRONLY) && errno == EACCES && !opens("public", O_RDONLY | O_TRUNC) && errno == EACCES);
    CHECK(fails(access("secret", R_OK), EACCES) && !access("public", R_OK) && fails(access("public", W_OK), EACCES) && !access("secret", F_OK));
    CHECK(fails(touch("closed/a", 0644), EACCES) && fails(mkdir("a", 0755), EACCES) && fails(mkdir("public", 0755), EEXIST) && fails(unlink("public"), EACCES) && fails(unlink("nothing"), ENOENT) &&
          fails(rename("public", "b"), EACCES) && fails(symlink("x", "c"), EACCES));
    struct stat st;
    CHECK(fails(stat("closed/f", &st), EACCES) && fails(chdir("closed"), EACCES) && !stat("through/f", &st) && fails(open("through", O_RDONLY), EACCES) && !stat("closed", &st));
    CHECK(fails(chmod("public", 0777), EPERM) && fails(chown("public", 1000, 1000), EPERM) && fails(truncate("public", 0), EACCES) && fails(link("public", "all/l"), EPERM));
    CHECK(fails(utimensat(AT_FDCWD, "public", 0, 0), EACCES) && fails(utimensat(AT_FDCWD, "public", (struct timespec[2]){{1, 0}, {1, 0}}, 0), EPERM));
    /* its own */
    CHECK(!touch("all/mine", 0600) && is("all/mine", 1000, 1000, 0600) && !chmod("all/mine", 0400) && !opens("all/mine", O_WRONLY) && opens("all/mine", O_RDONLY) && !chmod("all/mine", 0644));
    CHECK(fails(chown("all/mine", 1001, (gid_t)-1), EPERM) && fails(chown("all/mine", (uid_t)-1, 1001), EPERM) && !chown("all/mine", 1000, 1000));
    int fd = open("all/mine", O_RDONLY | O_CREAT, 0);
    CHECK(fd >= 0 && fails(write(fd, "y", 1), EBADF) && !close(fd));
    CHECK((fd = open("all/none", O_CREAT | O_RDWR, 0)) >= 0 && write(fd, "z", 1) == 1 && !close(fd) && !opens("all/none", O_RDONLY) && errno == EACCES); /* the open that makes it is not refused */
    /* in a directory where everybody may write, but only take away what is theirs */
    CHECK(fails(unlink("sticky/root's"), EPERM) && fails(rename("sticky/root's", "sticky/mine"), EPERM) && !touch("sticky/own", 0644) && !rename("sticky/own", "sticky/own2") && fails(rename("sticky/own2", "sticky/root's"), EPERM) && !unlink("sticky/own2"));
    CHECK(!mkdir("sticky/dir", 0755) && !mkdir("all/to", 0755) && !rename("sticky/dir", "all/to/dir") && !rmdir("all/to/dir") && !rmdir("all/to"));
    /* a group's directory */
    CHECK(!mkdir("group/dir", 0755) && is("group/dir", 1000, 77, 02755) && !touch("group/f", 0644) && is("group/f", 1000, 77, 0644) && !chmod("group/f", 02755) && is("group/f", 1000, 77, 0755));
    /* the rest */
    CHECK(fails(setresuid_(0, 0, 0), EPERM) && fails(groups(0, 0), EPERM) && fails(chroot("."), EPERM) && fails(syscall(133, "all/null", S_IFCHR | 0666, 0x103l), EPERM) && fails(sethostname("x", 1), EPERM));
    CHECK(fails(kill(getppid(), SIGKILL), EPERM) && !kill(getpid(), 0));
    CHECK(caps().eff == 0 && caps().perm == 0 && fails(setprio(-5), EACCES) && !setprio(5) && fails(setprio(4), EACCES));
    char name[40];
    snprintf(name, sizeof name, "/proc/%d/environ", getppid());
    CHECK(!opens(name, O_RDONLY) && errno == EACCES);
    snprintf(name, sizeof name, "/proc/%d/cwd", getppid());
    CHECK(fails(readlink(name, (char[8]){0}, 8), EACCES) && strstr(status(getppid(), "Uid:"), "\t0\t0"));
    /* a file that may only be read is not written by way of memory */
    fd = open("public", O_RDONLY);
    char *p = mmap(0, 4096, PROT_READ, MAP_SHARED, fd, 0), *q = mmap(0, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK(p != MAP_FAILED && *p == 'x' && fails(mprotect(p, 4096, PROT_READ | PROT_WRITE), EACCES) && !mprotect(p, 4096, PROT_NONE) && !mprotect(p, 4096, PROT_READ) && fails(mprotect(p, 4096, PROT_WRITE), EACCES));
    CHECK(q != MAP_FAILED && !mprotect(q, 4096, PROT_READ | PROT_WRITE) && (*q = 'y') && *p == 'x' && mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED && errno == EACCES && !close(fd));
    fd = open("all/mine", O_WRONLY);
    CHECK(fd >= 0 && mmap(0, 4096, PROT_READ, MAP_PRIVATE, fd, 0) == MAP_FAILED && errno == EACCES && !close(fd));
    int s = socket(AF_INET, SOCK_STREAM, 0);
    unsigned char low[16] = {2, 0, 0, 81, 127, 0, 0, 1};
    CHECK(s >= 0 && fails(bind(s, (struct sockaddr *)low, 16), EACCES) && !close(s));
}
static void member(void) /* by way of a group, its own or another */
{
    CHECK(!groups(3, (unsigned[]){500, 77, 200}) && !setresgid_(1000, 1000, 1000) && !setresuid_(1001, 1001, 1001));
    unsigned g[8];
    CHECK(syscall(115, 0l, 0l) == 3 && fails(syscall(115, 2l, g), EINVAL) && syscall(115, 8l, g) == 3 && g[0] == 77 && g[1] == 200 && g[2] == 500 && !strncmp(status(getpid(), "Groups:"), "\t77 200 500", 11));
    CHECK(opens("group's", O_RDWR) && fails(chmod("group's", 0777), EPERM) && !opens("notgroup's", O_RDONLY) && errno == EACCES); /* the group's bits count, not those for all others */
    CHECK(!touch("all/given", 02755) && !chown("all/given", (uid_t)-1, 200) && is("all/given", 1001, 200, 0755) && fails(chown("all/given", (uid_t)-1, 201), EPERM));
}
static void ids(void)
{
    unsigned r, e, s;
    CHECK(!setresuid_(-1, 1000, -1) && geteuid() == 1000 && getuid() == 0 && caps().eff == 0 && caps().perm != 0 && !opens("secret", O_RDONLY));
    CHECK(!access("secret", R_OK) && fails(syscall(439, AT_FDCWD, "secret", R_OK, 0x200), EACCES)); /* access asks for the real user */
    CHECK(!syscall(105, 0l) && geteuid() == 0 && caps().eff != 0 && opens("secret", O_RDONLY));
    CHECK(syscall(122, 1000l) == 0 && syscall(122, -1l) == 1000 && !opens("secret", O_RDONLY) && !touch("all/fs", 0644) && is("all/fs", 1000, 0, 0644) && syscall(122, 0l) == 1000 && opens("secret", O_RDONLY));
    CHECK(!syscall(113, 5l, 6l) && !syscall(118, &r, &e, &s) && r == 5 && e == 6 && s == 6 && caps().perm == 0);
    CHECK(fails(syscall(113, 7l, -1l), EPERM) && !syscall(113, 6l, 5l) && !syscall(118, &r, &e, &s) && r == 6 && e == 5 && s == 5);
    CHECK(!syscall(105, 6l) && !syscall(118, &r, &e, &s) && r == 6 && e == 6 && s == 5 && !setresuid_(5, 5, 5) && fails(syscall(105, 6l), EPERM));
}
static void some_powers(void) /* a daemon's way: a user, but with a capability kept */
{
    CHECK(!ctl(8 /* SET_KEEPCAPS */, 1l, 0) && ctl(7, 0l, 0) == 1 && !setresuid_(1000, 1000, 1000) && caps().eff == 0 && caps().perm != 0);
    unsigned h[2] = {0x20080522, 0};
    struct caps c[2] = {{1u << 10, 1u << 10, 0}, {0}};
    CHECK(!syscall(126, h, c) && caps().eff == 1u << 10 && caps().perm == 1u << 10);
    int s = socket(AF_INET, SOCK_STREAM, 0);
    unsigned char low[16] = {2, 0, 0, 81, 127, 0, 0, 1};
    CHECK(s >= 0 && !bind(s, (struct sockaddr *)low, 16) && !close(s));
    c[0].perm |= 1;
    CHECK(fails(syscall(126, h, c), EPERM) && !opens("secret", O_RDONLY));
    c[0].perm = c[0].eff = 0;
    CHECK(!syscall(126, h, c) && caps().perm == 0);
    CHECK(!ctl(38 /* SET_NO_NEW_PRIVS */, 1l, 0) && ctl(39, 0l, 0) == 1);
    char *argv[] = {"users", "who", "1000", "1000", 0}; /* so that the program does not run as its owner */
    CHECK(execv("./asowner", argv) && 0);
}
static void bounds(void)
{
    CHECK(ctl(23 /* CAPBSET_READ */, 21l, 0) == 1 && !ctl(24, 21l, 0) && ctl(23, 21l, 0) == 0 && fails(ctl(23, 99l, 0), EINVAL) && (caps().perm >> 21 & 1));
    char *argv[] = {"users", "nocap", "21", 0};
    CHECK(execv("./plain", argv) && 0);
}
static void as_owner(void)
{
    become(1000, 1000);
    char *argv[] = {"users", "who", "1000", "77", 0};
    CHECK(execv("./asowner", argv) && 0);
}
static void as_group(void)
{
    become(1000, 1000);
    char *argv[] = {"users", "whog", "1000", "88", 0};
    CHECK(execv("./asgroup", argv) && 0);
}
static void unreadable(void)
{
    become(1000, 1000);
    CHECK(!opens("runonly", O_RDONLY));
    char *argv[] = {"users", "who", "1000", "1000", 0};
    CHECK(execv("./runonly", argv) && 0);
}
static void no_run(void)
{
    become(1000, 1000);
    char *argv[] = {"users", "who", "1000", "1000", 0};
    CHECK(fails(execv("./rootonly", argv), EACCES));
}
static void writes_over(void) /* a program that runs as its owner does not once somebody else has written it */
{
    become(1000, 1000);
    CHECK(!touch("all/prog", 0755) && !chmod("all/prog", 06777) && is("all/prog", 1000, 1000, 06777));
    int fd = open("all/prog", O_WRONLY);
    CHECK(fd >= 0 && write(fd, "abc", 3) == 3 && !close(fd) && is("all/prog", 1000, 1000, 0777));
}
static void talks(void) /* who is at the other end */
{
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    int l = socket(AF_UNIX, SOCK_STREAM, 0), st;
    struct {
        int pid;
        unsigned uid, gid;
    } who = {0};
    socklen_t n = sizeof who;
    strcpy(a.sun_path, "all/sock");
    CHECK(!bind(l, (struct sockaddr *)&a, sizeof a) && !listen(l, 5) && !chmod("all/sock", 0600));
    fflush(stdout);
    pid_t pid = fork();
    if (!pid) {
        become(1000, 1001);
        int s = socket(AF_UNIX, SOCK_STREAM, 0);
        if (!fails(connect(s, (struct sockaddr *)&a, sizeof a), EACCES)) _exit(1);
        while (connect(s, (struct sockaddr *)&a, sizeof a)) usleep(5000);
        _exit(getsockopt(s, SOL_SOCKET, 17 /* PEERCRED */, &who, &n) || who.uid || who.gid || who.pid != getppid() || read(s, &st, 1) != 1);
    }
    usleep(50000);
    CHECK(!chmod("all/sock", 0666));
    int c = accept(l, 0, 0);
    CHECK(c >= 0 && !getsockopt(c, SOL_SOCKET, 17, &who, &n) && who.pid == pid && who.uid == 1000 && who.gid == 1001 && write(c, "x", 1) == 1 && waitpid(pid, &st, 0) == pid && st == 0);
    close(c), close(l);
}
static void signalled(void) /* what a signal says of its sender; and it reaches one's own */
{
    int st;
    unsigned info[32] = {0};
    unsigned long set = 1ul << (SIGUSR1 - 1);
    CHECK(!syscall(14, 0, &set, 0l, 8l));
    fflush(stdout);
    pid_t pid = fork();
    if (!pid) {
        setresuid_(1000, 0, 0);
        _exit(kill(getppid(), SIGUSR1) ? 1 : 0);
    }
    CHECK(syscall(128, &set, info, 0l, 8l) == SIGUSR1 && info[4] == (unsigned)pid && info[5] == 1000 && waitpid(pid, &st, 0) == pid && st == 0);
}
static int copy(const char *from, const char *to, unsigned uid, unsigned gid, mode_t m)
{
    static char b[65536];
    int i = open(from, O_RDONLY), o = open(to, O_CREAT | O_EXCL | O_WRONLY, 0700);
    ssize_t n;
    while ((n = read(i, b, sizeof b)) > 0)
        if (write(o, b, (size_t)n) != n) return 0;
    return !close(i) && !close(o) && !chown(to, uid, gid) && !chmod(to, m) && is(to, uid, gid, m);
}

int main(int argc, char **argv)
{
    unsigned r, e, s;
    if (argc == 4 && !strncmp(argv[1], "who", 3)) { /* started below: the real and the effective user (or group) are to be these, and the C library to have been told so */
        int g = argv[1][3] == 'g';
        syscall(g ? 120 : 118, &r, &e, &s);
        return r != (unsigned)atoi(argv[2]) || e != (unsigned)atoi(argv[3]) || s != e || (g ? getegid() : geteuid()) != e;
    }
    if (argc == 3 && !strcmp(argv[1], "nocap")) return caps().perm >> atoi(argv[2]) & 1;
    char dir[128], self[4096];
    ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
    self[n > 0 ? n : 0] = 0;
    snprintf(dir, sizeof dir, "%s/users.%d", argc > 1 && *argv[1] == '/' ? argv[1] : "/tmp", getpid());
    umask(0);
    CHECK(!mkdir(dir, 0755) && !chdir(dir) && getuid() == 0);
    CHECK(!touch("secret", 0600) && !touch("public", 0644) && !mkdir("closed", 0700) && !touch("closed/f", 0644) && !mkdir("through", 0711) && !touch("through/f", 0644) && !mkdirm("all", 0777) && !mkdirm("sticky", 01777) && !touch("sticky/root's", 0666));
    CHECK(!mkdir("group", 0755) && !chown("group", 1000, 77) && !chmod("group", 02775) && is("group", 1000, 77, 02775));
    CHECK(!touch("group's", 0660) && !chown("group's", 1005, 77) && !touch("notgroup's", 0604) && !chown("notgroup's", 1005, 77));
    CHECK(!touch("set", 0755) && !chmod("set", 06755) && !chown("set", 5, (gid_t)-1) && is("set", 5, 0, 0755));
    CHECK(!symlink("public", "link") && !lchown("link", 9, 9) && is("link", 9, 9, 0777) && is("public", 0, 0, 0644));
    CHECK(!syscall(133, "null", S_IFCHR | 0666, 0x103l) && opens("null", O_RDWR));
    struct stat st;
    CHECK(!stat("null", &st) && S_ISCHR(st.st_mode) && st.st_rdev == 0x103);
    CHECK(copy(self, "plain", 0, 0, 0755) && copy(self, "asowner", 77, 78, 04755) && copy(self, "asgroup", 77, 88, 02755) && copy(self, "runonly", 0, 0, 0711) && copy(self, "rootonly", 0, 0, 0700));
    apart(other), apart(member), apart(ids), apart(some_powers), apart(bounds), apart(as_owner), apart(as_group), apart(unreadable), apart(no_run), apart(writes_over), apart(talks), apart(signalled);
    if (argc > 2) return failed != 0; /* its files stay */
    const char *const files[] = {"secret", "public", "closed/f", "through/f", "sticky/root's", "group/f", "group's", "notgroup's", "set", "link", "null", "plain", "asowner", "asgroup", "runonly", "rootonly", "all/mine", "all/none", "all/given", "all/fs", "all/prog", "all/sock"},
                             *const dirs[] = {"closed", "through", "group/dir", "group", "sticky", "all", dir};
    for (unsigned i = 0; i < sizeof files / sizeof *files; i++) CHECK(!unlink(files[i]));
    CHECK(!chdir("/"));
    for (unsigned i = 0; i < sizeof dirs / sizeof *dirs; i++) {
        char p[256];
        snprintf(p, sizeof p, *dirs[i] == '/' ? "%s" : "%s/%s", *dirs[i] == '/' ? dirs[i] : dir, dirs[i]);
        CHECK(!rmdir(p));
    }
    if (!failed) printf("users: ok\n");
    return failed != 0;
}
