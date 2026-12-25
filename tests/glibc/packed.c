/* Volumes that are packed and only read (squashfs), against what they were made of (tests/squash.sh). `packed sum DIR`: a number for all that is in DIR: names, owners,
   modes, dates, attributes, contents. Without a word, on micros: each image N.sqsh in /test is mounted, and that number has to be the one in N.sum; and each N.bad,
   which has something wrong with it, is mounted if it can be, and read as far as it goes: nobody is to come to harm by it. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

typedef unsigned long long u64;
static u64 h;
static int files, troubles;
static void mix(const void *p, size_t n) { for (const unsigned char *b = p; n--; b++) h = (h ^ *b) * 0x100000001b3ull; }
static void number(u64 v) { mix(&v, sizeof v); }
static int by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static void walk(const char *path, int from)
{
    static char b[200000];
    struct stat s;
    if (lstat(path, &s)) { troubles++; return; }
    files++, mix(path + from, strlen(path + from) + 1), number(s.st_mode), number(s.st_uid), number(s.st_gid), number((u64)s.st_mtime);
    ssize_t n = syscall(192 /* lgetxattr */, path, "user.big", b, sizeof b);
    if (n > 0) mix(b, (size_t)n);
    n = syscall(192 /* lgetxattr */, path, "user.x", b, sizeof b);
    if (n > 0) mix(b, (size_t)n);
    if (!S_ISDIR(s.st_mode)) number(s.st_nlink), number((u64)s.st_size);
    if (S_ISCHR(s.st_mode) || S_ISBLK(s.st_mode)) number(s.st_rdev);
    if (S_ISLNK(s.st_mode)) (n = readlink(path, b, sizeof b)) < 0 ? (void)troubles++ : mix(b, (size_t)n);
    if (S_ISREG(s.st_mode)) {
        const int f = open(path, O_RDONLY);
        while (f >= 0 && (n = read(f, b, sizeof b)) > 0) mix(b, (size_t)n);
        if (f < 0 || n < 0) troubles++;
        if (f >= 0 && s.st_size > 5000 && pread(f, b, 3000, s.st_size - 4000) == 3000) mix(b, 3000);
        if (f >= 0) close(f);
    }
    if (!S_ISDIR(s.st_mode)) return;
    DIR *d = opendir(path);
    char **names = NULL;
    size_t many = 0;
    for (struct dirent *e; d && (e = readdir(d));) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (many % 64 == 0) names = realloc(names, (many + 64) * sizeof *names);
        names[many++] = strdup(e->d_name);
    }
    if (d) closedir(d);
    else troubles++;
    if (many) qsort(names, many, sizeof *names, by_name);
    for (size_t i = 0; i < many; i++) {
        char *to = malloc(strlen(path) + strlen(names[i]) + 2);
        sprintf(to, "%s/%s", path, names[i]), walk(to, from), free(to), free(names[i]);
    }
    free(names);
}
static u64 sum(const char *dir) { return h = 0xcbf29ce484222325ull, files = troubles = 0, walk(dir, (int)strlen(dir)), h; }

struct info { u64 dev, ino, rdev, off, limit; unsigned number, crypt, keylen, flags; char name[64], cryptname[64], key[32]; u64 init[2]; };
struct config { unsigned fd, bs; struct info i; u64 rest[8]; };
static int put(const char *image, const char *at) /* mounted, by a disk that goes away with it */
{
    char name[32];
    const int c = open("/dev/loop-control", O_RDWR), n = ioctl(c, 0x4c82), f = open(image, O_RDONLY);
    struct config k = {.fd = (unsigned)f, .i = {.flags = 1 | 4}};
    sprintf(name, "/dev/loop%d", n);
    const int d = open(name, O_RDONLY);
    int r = f < 0 || d < 0 || ioctl(d, 0x4c0a, &k) ? -2 : mount(name, at, "squashfs", MS_RDONLY, NULL);
    const int e = errno;
    close(d), close(f), close(c);
    return errno = e, r;
}

int main(int argc, char **argv)
{
    int good = 0, bad = 0, failed = 0, went = 0;
    if (argc > 2) return printf("%llx\n", sum(argv[2])), troubles != 0;
    char name[300], want[40];
    mkdir("/tmp/at", 0700);
    for (int i = 0;; i++) {
        sprintf(name, "/test/%d.sqsh", i);
        int damaged = access(name, F_OK) != 0;
        if (damaged) sprintf(name, "/test/%d.bad", i);
        if (access(name, F_OK)) break;
        const int r = put(name, "/tmp/at");
        if (r == -2) { printf("packed: %s: no disk for it (errno %d)\n", name, errno), failed++; continue; }
        if (r) {
            if (!damaged) printf("packed: FAILED: %s is not mounted (errno %d)\n", name, errno), failed++;
            bad += damaged;
            continue;
        }
        const u64 is = sum("/tmp/at");
        if (!damaged) {
            sprintf(name, "/test/%d.sum", i), memset(want, 0, sizeof want);
            const int f = open(name, O_RDONLY);
            if (f < 0 || read(f, want, 39) < 1 || strtoull(want, NULL, 16) != is || troubles) printf("packed: FAILED: %s: %llx, %d files, %d troubles\n", name, is, files, troubles), failed++;
            close(f), good++;
        } else bad++, went++;
        if (umount("/tmp/at")) printf("packed: FAILED: %s stays (errno %d)\n", name, errno), failed++;
    }
    if (!good) failed++;
    printf("packed: %s, %d of them, and %d that are damaged, of which %d could be mounted\n", failed ? "FAILED" : "ok", good, bad, went);
    return failed != 0;
}
