/* What is mounted where, and for whom: file systems in memory, the same directory in two places, views of one's own, what of them others get to
   see, pivot_root, what a mount forbids. Runs as root, in a view of its own, and leaves nothing behind; on Linux it says the same. Says "mounts: ok". */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int failed;
#define CHECK(x) \
    do { \
        errno = 0; \
        if (!(x)) printf("mounts: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno), failed++; \
    } while (0)
#define FAILS(x, e) CHECK((x) == -1 && errno == (e))

enum { NEWNS = 0x20000 };
static int into_view(int fd, int flags) { return (int)syscall(308 /* setns */, (long)fd, (long)flags); }
static int own_view(int flags) { return (int)syscall(272 /* unshare */, (long)flags); }
static int put(const char *path, const char *t)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    int ok = fd >= 0 && write(fd, t, strlen(t)) == (ssize_t)strlen(t);
    if (fd >= 0) close(fd);
    return ok;
}
static int is(const char *path, const char *t)
{
    char b[256];
    int fd = open(path, O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, b, sizeof b);
    if (fd >= 0) close(fd);
    return n == (ssize_t)strlen(t) && !memcmp(b, t, strlen(t));
}
static int there(const char *path) { return !access(path, F_OK); }
static int listed(const char *file, const char *what) /* on how many lines */
{
    static char line[8192];
    int n = 0;
    FILE *f = fopen(file, "r");
    while (f && fgets(line, sizeof line, f)) n += strstr(line, what) != 0;
    if (f) fclose(f);
    return n;
}
static dev_t dev_of(const char *path)
{
    struct stat st;
    return stat(path, &st) ? 0 : st.st_dev;
}
static int child(int (*fn)(void)) /* what it returns, in a process of its own */
{
    int st;
    fflush(stdout);
    pid_t p = fork();
    if (!p) {
        int r = fn();
        fflush(stdout);
        _exit(r || failed);
    }
    return waitpid(p, &st, 0) == p && WIFEXITED(st) ? WEXITSTATUS(st) : 99;
}

static void memory(void)
{
    char b[256];
    struct stat st;
    struct statvfs v;
    int fd;
    CHECK(put("a/below", "x") && !mount("some thing", "a", "tmpfs", MS_NOSUID, "size=1m,mode=750"));
    CHECK(!there("a/below") && !stat("a", &st) && (st.st_mode & 07777) == 0750 && st.st_dev != dev_of("."));
    CHECK(!statvfs("a", &v) && v.f_blocks * v.f_frsize == 1 << 20 && (v.f_flag & 2 /* ST_NOSUID */) && !(v.f_flag & 1 /* ST_RDONLY */));
    CHECK(listed("/proc/self/mounts", "some\\040thing /mounts/a tmpfs rw,nosuid") == 1 && listed("/proc/self/mountinfo", " / /mounts/a rw,nosuid") == 1);
    CHECK(put("a/f", "one") && !mkdir("a/d", 0755) && !chdir("a/d") && getcwd(b, sizeof b) && !strcmp(b, "/mounts/a/d"));
    CHECK(!chdir("../..") && getcwd(b, sizeof b) && !strcmp(b, "/mounts"));
    FAILS(rmdir("a"), EBUSY);
    FAILS(rename("a", "c"), EBUSY);
    FAILS(rename("a/f", "f"), EXDEV);
    FAILS(link("a/f", "f"), EXDEV);
    /* it is in use, and is let go of anyway */
    CHECK((fd = open("a/f", O_RDONLY)) >= 0);
    FAILS(umount("a"), EBUSY);
    FAILS(umount("a/d"), EINVAL);
    CHECK(!umount2("a", MNT_DETACH) && there("a/below") && !there("a/f") && read(fd, b, 9) == 3 && !close(fd));
    /* one over the other */
    CHECK(!mount("one", "a", "tmpfs", 0, 0) && put("a/1", "") && !mount("two", "a", "tmpfs", 0, 0) && !there("a/1") && listed("/proc/self/mounts", " /mounts/a ") == 2);
    CHECK(!umount("a") && there("a/1") && !umount("a") && there("a/below") && !unlink("a/below"));
    FAILS(umount("a"), EINVAL);
    FAILS(mount("x", "a", "nosuchfs", 0, 0), ENODEV);
    FAILS(mount("x", "nowhere", "tmpfs", 0, 0), ENOENT);
}
static void bound(void)
{
    int fd = -1;
    char b[256], l[64];
    CHECK(!mkdir("a/d", 0755) && !mkdir("a/d/e", 0755) && put("a/d/f", "one") && put("g", ""));
    CHECK(!mount("a/d", "b", 0, MS_BIND, 0) && is("b/f", "one") && put("b/f", "two") && is("a/d/f", "two") && dev_of("b") == dev_of("a"));
    CHECK(listed("/proc/self/mountinfo", "/a/d /mounts/b ") == 1 && !chdir("b/e") && getcwd(b, sizeof b) && !strcmp(b, "/mounts/b/e"));
    CHECK(!chdir("../..") && getcwd(b, sizeof b) && !strcmp(b, "/mounts"));
    FAILS(rename("b/f", "a/d/h"), EXDEV);
    /* only to be read, here and not there */
    CHECK(!mount(0, "b", 0, MS_REMOUNT | MS_BIND | MS_RDONLY, 0) && put("a/d/f", "three") && is("b/f", "three"));
    FAILS(open("b/f", O_WRONLY), EROFS);
    FAILS(open("b/new", O_WRONLY | O_CREAT, 0644), EROFS);
    FAILS(mkdir("b/new", 0755), EROFS);
    FAILS(mkdir("b/e", 0755), EEXIST);
    FAILS(unlink("b/f"), EROFS);
    FAILS(chmod("b/f", 0600), EROFS);
    FAILS(access("b/f", W_OK), EROFS);
    FAILS(truncate("b/f", 0), EROFS);
    /* a file over a file, and where an open one is */
    CHECK(!mount("a/d/f", "g", 0, MS_BIND, 0) && is("g", "three") && (fd = open("g", O_RDONLY)) >= 0);
    snprintf(l, sizeof l, "/proc/self/fd/%d", fd);
    ssize_t n = readlink(l, b, sizeof b);
    CHECK(n == 9 && !memcmp(b, "/mounts/g", 9) && !close(fd));
    FAILS(unlink("g"), EBUSY);
    FAILS(mount("a", "g", 0, MS_BIND, 0), ENOTDIR);
    CHECK(!umount("g") && is("g", ""));
    /* with what is mounted below, or without */
    CHECK(!umount("b") && !mount("t", "a/d/e", "tmpfs", 0, 0) && put("a/d/e/in", "") && !mount("a", "b", 0, MS_BIND, 0) && there("b/d/e") && !there("b/d/e/in") && !umount("b"));
    CHECK(!mount("a", "b", 0, MS_BIND | MS_REC, 0) && there("b/d/e/in"));
    FAILS(umount("b"), EBUSY);
    CHECK(!umount2("b", MNT_DETACH) && there("a/d/e/in"));
    /* and to another place */
    CHECK(!mount("a/d/e", "c", 0, MS_MOVE, 0) && there("c/in") && !there("a/d/e/in"));
    FAILS(mount("c", "c", 0, MS_MOVE, 0), ELOOP);
    FAILS(mount("a/d", "b", 0, MS_MOVE, 0), EINVAL);
    CHECK(!umount("c") && !there("c/in") && !unlink("a/d/f") && !rmdir("a/d/e") && !rmdir("a/d") && !unlink("g"));
}
static int go[2], back[2];
static void tell(int fd) { CHECK(write(fd, "x", 1) == 1); }
static void hear(int fd)
{
    char c;
    CHECK(read(fd, &c, 1) == 1);
}
static int other_view(void) /* in a view of its own, that first shares with the parent's and then only follows it */
{
    CHECK(!own_view(NEWNS) && listed("/proc/self/mountinfo", " /mounts/b ") == 1 && listed("/proc/self/mountinfo", "shared:") >= 1);
    CHECK(!mount("mine", "b/x", "tmpfs", 0, 0) && put("b/x/mine", ""));
    tell(back[1]), hear(go[0]); /* the parent sees that, and mounts one, too */
    CHECK(there("b/y/yours") && !mount(0, "/", 0, MS_REC | MS_SLAVE, 0) && listed("/proc/self/mountinfo", "master:") >= 1);
    CHECK(!mount("mine", "b/z", "tmpfs", 0, 0) && put("b/z/mine", ""));
    tell(back[1]), hear(go[0]); /* it does not see that, and takes its own away */
    CHECK(!there("b/y/yours") && there("b/z/mine") && !mount(0, "/", 0, MS_REC | MS_PRIVATE, 0));
    tell(back[1]), hear(go[0]);
    CHECK(!there("b/y/again") && there("b/x/mine"));
    tell(back[1]), hear(go[0]);
    CHECK(!there("b") && there("a")); /* the directory has gone, and what we had there */
    return 0;
}
static void views(void)
{
    int st;
    char l[64], m[64], path[64];
    CHECK(!mount("t", "b", "tmpfs", 0, 0) && !mkdir("b/x", 0755) && !mkdir("b/y", 0755) && !mkdir("b/z", 0755) && !mount(0, "b", 0, MS_SHARED, 0) && !pipe(go) && !pipe(back));
    fflush(stdout);
    pid_t p = fork();
    if (!p) _exit(other_view() || failed);
    hear(back[0]);
    CHECK(there("b/x/mine") && !mount("yours", "b/y", "tmpfs", 0, 0) && put("b/y/yours", ""));
    ssize_t a = readlink("/proc/self/ns/mnt", l, sizeof l), b = (snprintf(path, sizeof path, "/proc/%d/ns/mnt", p), readlink(path, m, sizeof m));
    CHECK(a > 5 && a == b && !memcmp(l, "mnt:[", 5) && memcmp(l, m, (size_t)a));
    tell(go[1]), hear(back[0]);
    CHECK(!there("b/z/mine") && !umount("b/y"));
    tell(go[1]), hear(back[0]);
    CHECK(!mount("yours", "b/y", "tmpfs", 0, 0) && put("b/y/again", ""));
    /* into its view, and back */
    int its = open(path, O_RDONLY), ours = open("/proc/self/ns/mnt", O_RDONLY);
    CHECK(its >= 0 && ours >= 0 && !into_view(its, NEWNS) && there("/mounts/b/z/mine") && !into_view(ours, 0) && !there("/mounts/b/z/mine") && !chdir("/mounts") && !close(its) && !close(ours));
    tell(go[1]), hear(back[0]);
    CHECK(!umount("b/y") && !umount("b/x") && !umount("b") && !rmdir("b")); /* though it is mounted on, elsewhere */
    tell(go[1]);
    CHECK(waitpid(p, &st, 0) == p && !st && !mkdir("b", 0755));
    CHECK(!close(go[0]) && !close(go[1]) && !close(back[0]) && !close(back[1]));
}
static int pivoted(void)
{
    CHECK(!own_view(NEWNS) && !mount(0, "/", 0, MS_REC | MS_PRIVATE, 0) && !mount("new", "a", "tmpfs", 0, 0) && !mkdir("a/old", 0755) && put("a/here", "") && !chdir("a"));
    if (syscall(155, ".", "old")) { /* the first of all roots cannot be: another in its place can */
        int why = errno;
        CHECK(why == EINVAL && !mount(".", "/", 0, MS_MOVE, 0) && !chroot(".") && there("/here") && !there("/mounts"));
        CHECK(!mkdir("/new", 0755) && !mount("newer", "/new", "tmpfs", 0, 0) && !mkdir("/new/old", 0755) && !chdir("/new") && !syscall(155, ".", "old"));
        CHECK(!there("/here") && there("/old/here") && !umount2("/old", MNT_DETACH) && !there("/old/here"));
    } else
        CHECK(there("/here") && there("/old/mounts/a") && !umount2("/old", MNT_DETACH) && !there("/old/mounts"));
    /* the way container programs do it: the old one over the new, and then away */
    CHECK(!mkdir("/n", 0755) && !mount("n", "/n", "tmpfs", 0, 0) && put("/n/last", "") && !chdir("/n") && !syscall(155, ".", ".") && !umount2(".", MNT_DETACH) && !chdir("/") && there("/last") && !there("/n"));
    char b[64];
    CHECK(getcwd(b, sizeof b) && !strcmp(b, "/") && !chdir("..") && getcwd(b, sizeof b) && !strcmp(b, "/"));
    return 0;
}
static int nobody(void)
{
    CHECK(!setgid(1000) && !setuid(1000));
    FAILS(mount("x", "/mounts/a", "tmpfs", 0, 0), EPERM);
    FAILS(umount("/mounts/a"), EPERM);
    FAILS(own_view(NEWNS), EPERM);
    execl("/mounts/a/who", "who", "euid", (char *)0);
    return 98;
}
static void forbidden(const char *self)
{
    static char b[8 << 20];
    int in = open(self, O_RDONLY), out;
    ssize_t n = read(in, b, sizeof b);
    CHECK(!mount("t", "a", "tmpfs", 0, "mode=755") && (out = open("a/who", O_WRONLY | O_CREAT, 0755)) >= 0 && n > 0 && write(out, b, (size_t)n) == n && !close(out) && !close(in) && !chmod("a/who", 04755));
    CHECK(child(nobody) == 0);
    CHECK(!mount(0, "a", 0, MS_REMOUNT | MS_BIND | MS_NOSUID, 0) && child(nobody) == 100);
    CHECK(!mount(0, "a", 0, MS_REMOUNT | MS_BIND | MS_NOEXEC, 0));
    FAILS(execl("a/who", "who", "euid", (char *)0), EACCES);
    CHECK(!mknod("a/null", S_IFCHR | 0666, 0x103) && (out = open("a/null", O_RDONLY)) >= 0 && !close(out) && !mount(0, "a", 0, MS_REMOUNT | MS_BIND | MS_NODEV, 0));
    FAILS(open("a/null", O_RDONLY), EACCES);
    CHECK(!umount("a"));
    CHECK(!mount("proc", "a", "proc", 0, 0) && there("a/self/stat") && listed("a/self/mounts", "proc /mounts/a proc") == 1 && !umount("a"));
}
int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "euid")) return geteuid() ? 100 : 0;
    setvbuf(stdout, 0, _IOLBF, 0);
    CHECK(!own_view(NEWNS) && !mount(0, "/", 0, MS_REC | MS_PRIVATE, 0) && !mkdir("/mounts", 0755));
    char self[256];
    ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
    self[n < 0 ? 0 : n] = 0;
    CHECK(!chdir("/mounts") && !mkdir("a", 0755) && !mkdir("b", 0755) && !mkdir("c", 0755));
    memory(), bound(), views();
    CHECK(child(pivoted) == 0);
    forbidden(self);
    CHECK(!rmdir("a") && !rmdir("b") && !rmdir("c") && !chdir("/") && !rmdir("/mounts"));
    if (!failed) printf("mounts: ok\n");
    return failed != 0;
}
