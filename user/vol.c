/* vol: micros's volumes from within: what disks there are, a new volume on one, and volumes coming and going.

     vol                                every disk and partition, and what is on it
     vol make DEVICE LABEL [--force]    an empty volume on all of it. --force: whatever is there now
     vol mount DEVICE [DIRECTORY]       at /LABEL, or in place of a directory in memory
     vol unmount DEVICE|DIRECTORY       everything of it is on the disk when this returns; refused while anybody uses it

   DEVICE: /dev/nvme0n1p4, or nvme0n1p4. It speaks to the kernel as any program would (mount(2), files in /dev), and
   writes the format as include/mfs.h has it; tools/mfs.py does the same from Linux. */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "../include/mfs.h"

static int fail(const char *what, const char *why)
{
    fprintf(stderr, "vol: %s: %s\n", what, why);
    return 1;
}
static uint32_t crc32(const void *p, size_t n)
{
    const uint8_t *b = p;
    uint32_t c = ~0u;
    while (n--) {
        c ^= *b++;
        for (int i = 0; i < 8; i++) c = c >> 1 ^ (c & 1 ? 0xedb88320u : 0);
    }
    return ~c;
}
static const char *device(const char *s) /* its path */
{
    static char t[128];
    if (strchr(s, '/')) return s;
    snprintf(t, sizeof t, "/dev/%s", s);
    return t;
}
static int all(int fd, void *p, size_t n, off_t at, int write) /* 0: all of it went */
{
    for (size_t done = 0; done < n;) {
        ssize_t r = write ? pwrite(fd, (char *)p + done, n - done, at + (off_t)done) : pread(fd, (char *)p + done, n - done, at + (off_t)done);
        if (r <= 0) {
            if (!r) errno = EIO;
            return -1;
        }
        done += (size_t)r;
    }
    return 0;
}
static int super(int fd, MfsSuper *s) /* the one that counts; 0: there is one */
{
    MfsSuper two[2];
    int found = -1;
    if (all(fd, two, sizeof two, 0, 0)) return -1;
    for (int i = 0; i < 2; i++) {
        uint32_t crc = two[i].crc;
        two[i].crc = 0;
        if (two[i].magic == MFS_MAGIC && crc32(&two[i], sizeof two[i]) == crc && (found || two[i].gen > s->gen)) *s = two[i], s->label[sizeof s->label - 1] = 0, found = 0;
    }
    return found;
}
static int good_label(const char *l) { return *l && strlen(l) < 32 && !strchr(l, '/') && strcmp(l, ".") && strcmp(l, ".."); }
static void unescape(char *s) /* as /proc/mounts has it: \040 for a space */
{
    char *d = s;
    for (; *s; d++)
        if (*s == '\\' && s[1] && s[2] && s[3]) *d = (char)((s[1] - '0') * 64 + (s[2] - '0') * 8 + s[3] - '0'), s += 4;
        else *d = *s++;
    *d = 0;
}
static char *mounted(const char *dev, const char *dir, char *of) /* where dev is, or, if that is null, whatever is at dir; null: nowhere. To be freed. of: its device */
{
    FILE *f = fopen("/proc/mounts", "r");
    char *line = NULL, *r = NULL;
    size_t cap = 0;
    while (f && !r && getline(&line, &cap, f) > 0) {
        char *at = strchr(line, ' '), *end = at ? strchr(at + 1, ' ') : NULL;
        if (!end) continue;
        *at++ = *end = 0;
        unescape(at);
        if (dev ? !strcmp(line, dev) : !strcmp(at, dir)) r = strdup(at), snprintf(of, 128, "%s", line);
    }
    free(line);
    if (f) fclose(f);
    return r;
}
static int nothing(const char *p, size_t n)
{
    while (n && !*p) p++, n--;
    return !n;
}
/* Is there anything? Whatever a system or a table of partitions leaves on a disk has a part of it at its start or its end. 1: yes; -1: it cannot be read */
static int taken(int fd, uint64_t size)
{
    enum { SOME = 1 << 20 };
    char *b = malloc(SOME);
    size_t n = size < SOME ? (size_t)size : SOME;
    int r = !b || all(fd, b, n, 0, 0) ? -1 : !nothing(b, n) ? 1 : all(fd, b, n, (off_t)(size - n), 0) ? -1 : !nothing(b, n);
    free(b);
    return r;
}

static int list(void)
{
    FILE *f = fopen("/proc/partitions", "r");
    char line[256], name[64], dev[80], of[128];
    unsigned long kib;
    int n = 0;
    if (!f) return fail("/proc/partitions", strerror(errno));
    while (fgets(line, sizeof line, f)) {
        MfsSuper s;
        if (sscanf(line, "%*u %*u %lu %63s", &kib, name) != 2) continue;
        snprintf(dev, sizeof dev, "/dev/%s", name);
        int fd = open(dev, O_RDONLY), is = fd >= 0 && !super(fd, &s), some = fd < 0 ? -1 : is ? 1 : taken(fd, kib * 1024);
        char *at = is ? mounted(dev, NULL, of) : NULL;
        printf("%-20s %10lu MiB  ", dev, kib / 1024), n++;
        if (is) printf("volume \"%s\"%s%s\n", s.label, at ? ", mounted at " : ", not mounted", at ? at : "");
        else printf("%s\n", some < 0 ? "cannot be read" : some ? "something else, or partitions" : "nothing");
        free(at);
        if (fd >= 0) close(fd);
    }
    fclose(f);
    if (!n) printf("no disks\n");
    return 0;
}
static int make(const char *dev, const char *label, int force)
{
    static union { MfsSuper s; struct { MfsChunk c; MfsRec r; } l; char b[MFS_BLOCK]; } u;
    char none[2 * MFS_BLOCK] = {0};
    MfsSuper s = {.magic = MFS_MAGIC, .version = MFS_VERSION, .gen = 1, .log_start = 2};
    struct stat st;
    struct timespec now;
    if (!good_label(label)) return fail(label, "a label is a directory's name of at most 31 bytes");
    int fd = open(dev, O_RDWR | O_EXCL);
    if (fd < 0) return fail(dev, errno == EBUSY ? "a volume on it is mounted" : strerror(errno));
    off_t size = lseek(fd, 0, SEEK_END);
    if (fstat(fd, &st) || !S_ISBLK(st.st_mode)) return fail(dev, "not a disk");
    if ((s.nblocks = (uint64_t)size / MFS_BLOCK) < 1024) return fail(dev, "too small: 4 MiB at least");
    int some = force ? 0 : taken(fd, (uint64_t)size);
    if (some) return fail(dev, some < 0 ? strerror(errno) : "there is something there already; --force if it can go");
    s.log_blocks = s.nblocks / 64 < 256 ? s.nblocks / 64 : 256;
    if (getrandom(&s.log_id, 8, 0) != 8 || getrandom(s.uuid, 16, 0) != 16) return fail("random numbers", strerror(errno));
    strcpy(s.label, label);
    clock_gettime(CLOCK_REALTIME, &now);
    /* Nothing old may count: neither super block, nor the copy of a partition table that is a disk's last block. */
    if (all(fd, none, sizeof none, 0, 1) || all(fd, none, MFS_BLOCK, size - MFS_BLOCK, 1) || fsync(fd)) return fail(dev, strerror(errno));
    /* A log that has one file, the root directory; and once that is there, who names it. */
    u.l.r = (MfsRec){.type = MFS_INODE, .size = 32, .arg = 040755, .ino = 1};
    u.l.r.u.inode.mtime = (uint64_t)now.tv_sec * 1000000000 + (uint64_t)now.tv_nsec;
    static_assert(offsetof(MfsRec, u) + 16 == 32, "");
    u.l.c = (MfsChunk){.magic = MFS_CHUNK, .id = s.log_id, .len = u.l.r.size};
    u.l.c.crc = crc32(&u, sizeof u.l.c + u.l.c.len);
    if (all(fd, &u, MFS_BLOCK, 2 * MFS_BLOCK, 1) || fsync(fd)) return fail(dev, strerror(errno));
    s.crc = crc32(&s, sizeof s);
    u.s = s;
    for (int i = 0; i < 2; i++)
        if (all(fd, &u, MFS_BLOCK, i * MFS_BLOCK, 1) || fsync(fd)) return fail(dev, strerror(errno));
    if (close(fd)) return fail(dev, strerror(errno));
    printf("%s: an empty volume, %s, of %lu MiB\n", dev, label, (unsigned long)size >> 20);
    return 0;
}
static int label_of(const char *dev, char *dir) /* "/LABEL" */
{
    MfsSuper s;
    int fd = open(dev, O_RDONLY), r = fd < 0 || super(fd, &s) || !good_label(s.label);
    if (fd >= 0) close(fd);
    if (!r) dir[0] = '/', strcpy(dir + 1, s.label);
    return r;
}
static int mount_it(const char *dev, const char *dir)
{
    char own[40];
    int made = 0;
    if (!dir) {
        if (label_of(dev, own)) return fail(dev, "there is no volume there, or it has no name to go by");
        dir = own, made = !mkdir(dir, 0755);
        if (!made && rmdir(dir)) return fail(dir, errno == EBUSY ? "a volume is mounted there" : errno == ENOTEMPTY ? "there is a directory of that name with something in it" : strerror(errno));
        if (!made) made = !mkdir(dir, 0755);
    }
    if (!mount(dev, dir, "mfs", 0, NULL)) return 0;
    int e = errno;
    if (made) rmdir(dir);
    return fail(dev, e == EBUSY ? "it is in use, or something is mounted there already" : e == EINVAL ? "there is no volume there, or the directory is on one itself" :
                     e == EIO ? "it cannot be read, or does not add up" : strerror(e));
}
static int unmount(const char *what)
{
    struct stat st;
    char own[40] = "", of[128], full[PATH_MAX];
    const char *dev = device(what);
    int is = !stat(dev, &st) && S_ISBLK(st.st_mode);
    if (!is && !realpath(what, full)) return fail(what, strerror(errno));
    char *at = mounted(is ? dev : NULL, full, of);
    if (!at) return fail(what, "not mounted");
    label_of(of, own);
    int r = umount2(at, 0), e = errno;
    if (r) fail(at, e == EBUSY ? "somebody has a file of it open, or is in it" : e == EINVAL ? "nothing is mounted there" :
                      e != EIO ? strerror(e) : access(at, F_OK) || !mounted(of, NULL, full) ? "unmounted, but the disk failed: what was written last is not on it" :
                      "the disk failed: what was written last is not on it. It is still there, to be read; once more, and it goes as it is");
    else if (!strcmp(at, own)) rmdir(at); /* what "vol mount" made for it; a volume that was there from the start leaves none */
    free(at);
    return r != 0;
}
int main(int argc, char **argv)
{
    int force = argc > 2 && !strcmp(argv[argc - 1], "--force");
    argc -= force;
    if (argc == 1 && !force) return list();
    if (argc == 4 && !strcmp(argv[1], "make")) return make(device(argv[2]), argv[3], force);
    if ((argc == 3 || argc == 4) && !force && !strcmp(argv[1], "mount")) return mount_it(device(argv[2]), argc == 4 ? argv[3] : NULL);
    if (argc == 3 && !force && !strcmp(argv[1], "unmount")) return unmount(argv[2]);
    fprintf(stderr, "vol                              every disk, and what is on it\nvol make DEVICE LABEL [--force]  an empty volume on it\n"
                    "vol mount DEVICE [DIRECTORY]     ... comes: at /LABEL\nvol unmount DEVICE|DIRECTORY     ... and goes\n");
    return 2;
}
