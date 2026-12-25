/* Files as a C program uses them, through the build machine's C library: the initrd's, new ones that grow, shrink and
   have holes, directories, links, descriptors, pipes, devices, a file mapped into memory. Everything it makes it
   removes. Says "files: ok" and exits with 0, or says what failed. files DIR: in DIR instead of /tmp. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __aarch64__
#define FEATURES !strncmp((char *)buf, "Features\t", 9) && strstr((char *)buf, " asimd ") && strstr((char *)buf, " atomics ")
#else
#define FEATURES !strncmp((char *)buf, "flags\t", 6) && strstr((char *)buf, " fpu ") && strstr((char *)buf, " avx2 ")
#endif
static int failed;
#define CHECK(x) \
    do { \
        if (!(x)) printf("files: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno), failed++; \
    } while (0)
static unsigned char pat(uint64_t off) { return (unsigned char)(off * 2654435761u >> 13); }
static int same(const unsigned char *p, uint64_t off, size_t n) /* the pattern, or zeroes if off is -1 */
{
    for (size_t i = 0; i < n; i++)
        if (p[i] != (off == (uint64_t)-1 ? 0 : pat(off + i))) return 0;
    return 1;
}

int main(int argc, char **argv)
{
    const char *top = argc > 1 && argv[1][0] == '/' ? argv[1] : "/tmp"; /* everything is made in top/t */
    char t[64], tl[64], big[80];
    snprintf(t, sizeof t, "%s/t", top), snprintf(tl, sizeof tl, "%s/tl", top), snprintf(big, sizeof big, "%s/big", tl);
    enum { CHUNK = 65536, BIG = 3 << 20, FAR = 16 << 20, NFILES = 200 };
    static unsigned char buf[CHUNK];
    struct stat st;
    char name[64];
    int fd, fd2, p[2];

    /* what came with the initrd */
    CHECK(!stat("/etc/hostname", &st) && S_ISREG(st.st_mode) && st.st_size == 7);
    CHECK((fd = open("/etc/hostname", O_RDONLY)) >= 0 && read(fd, buf, sizeof buf) == 7 && !memcmp(buf, "micros\n", 7) && read(fd, buf, 1) == 0);
    CHECK(lseek(fd, 2, SEEK_SET) == 2 && read(fd, buf, 3) == 3 && !memcmp(buf, "cro", 3) && lseek(fd, 0, SEEK_CUR) == 5);
    CHECK(pread(fd, buf, 4, 1) == 4 && !memcmp(buf, "icro", 4) && lseek(fd, -1, SEEK_END) == 6);
    CHECK(write(fd, "x", 1) == -1 && errno == EBADF);
    CHECK(!close(fd) && close(fd) == -1 && errno == EBADF);
    CHECK(open("/no/such", O_RDONLY) == -1 && errno == ENOENT);
    CHECK(open("/etc/hostname/x", O_RDONLY) == -1 && errno == ENOTDIR);
    CHECK(open("/etc", O_WRONLY) == -1 && errno == EISDIR);
    CHECK(!access("/bin/files", X_OK) && access("/etc/hostname", X_OK) == -1 && errno == EACCES && !access("/etc/hostname", R_OK));

    /* /proc: what programs ask of it. A name with links in it is not what it says of us. */
    char who[200]; /* who knows names: in the tests, where there is no card, nobody */
    CHECK(readlink("/etc/resolv.conf", who, sizeof who) == 13 && !memcmp(who, "/proc/net/pnp", 13) && (fd = open("/etc/resolv.conf", O_RDONLY)) >= 0);
    ssize_t got = read(fd, who, sizeof who);
    CHECK((got == 0 || (got > 11 && !memcmp(who, "nameserver ", 11))) && !close(fd));
    CHECK(readlink("/proc/self/exe", name, sizeof name) == 10 && !memcmp(name, "/bin/files", 10));
    CHECK(!stat("/proc/self/exe", &st) && S_ISREG(st.st_mode) && st.st_size > 0 && !lstat("/proc/self/exe", &st) && S_ISLNK(st.st_mode));
    if (argc > 1 && !strcmp(argv[1], "exe")) return failed != 0; /* ourselves again, by another name (below) */
    FILE *pf = fopen("/proc/cpuinfo", "r");
    long cpus = 0, flags = 0, kb = 0, left = 0;
    while (pf && fgets((char *)buf, sizeof buf, pf)) cpus += !strncmp((char *)buf, "processor\t: ", 12), flags += FEATURES;
    CHECK(pf && !fclose(pf) && cpus == sysconf(_SC_NPROCESSORS_ONLN) && flags == cpus);
    CHECK((pf = fopen("/proc/meminfo", "r")) && fscanf(pf, "MemTotal: %ld kB MemFree: %ld kB", &kb, &left) == 2 && left > 0 && kb > left && !fclose(pf));
    CHECK(open("/proc/cpuinfo", O_WRONLY | O_TRUNC) == -1 && errno == EINVAL);
    CHECK(!symlink("/bin/../bin/files", "/tmp/again"));
    if (!(fd = fork())) execl("/tmp/again", "again", "exe", (char *)0), _exit(9);
    CHECK(waitpid(fd, &fd2, 0) == fd && fd2 == 0 && !unlink("/tmp/again"));

    /* stdio in a new directory */
    CHECK(!mkdir(t, 0755) && mkdir(t, 0755) == -1 && errno == EEXIST);
    CHECK(!chdir(t) && getcwd((char *)buf, sizeof buf) && !strcmp((char *)buf, t));
    FILE *f = fopen("a.txt", "w");
    CHECK(f);
    for (int i = 0; f && i < 1000; i++) fprintf(f, "line %d\n", i);
    CHECK(f && !fclose(f));
    int n = 0, v;
    if ((f = fopen("a.txt", "r"))) {
        while (fscanf(f, "line %d\n", &v) == 1 && v == n) n++;
        fclose(f);
    }
    CHECK(n == 1000);
    CHECK((f = fopen("a.txt", "a")) && fputs("last\n", f) >= 0 && !fclose(f) && !stat("a.txt", &st) && st.st_size == 8890 + 5);
    CHECK((fd = open("a.txt", O_WRONLY | O_TRUNC)) >= 0 && !fstat(fd, &st) && st.st_size == 0 && !close(fd));

    /* a file of many pages, with a hole, cut short and grown again */
    CHECK((fd = open("big", O_RDWR | O_CREAT | O_EXCL, 0644)) >= 0);
    CHECK(open("big", O_RDWR | O_CREAT | O_EXCL, 0644) == -1 && errno == EEXIST);
    for (uint64_t off = 0; off < BIG; off += CHUNK) {
        for (int i = 0; i < CHUNK; i++) buf[i] = pat(off + (uint64_t)i);
        CHECK(write(fd, buf, CHUNK) == CHUNK);
    }
    CHECK(pwrite(fd, "end", 3, FAR) == 3 && !fstat(fd, &st) && st.st_size == FAR + 3);
    CHECK(pread(fd, buf, 5000, 123457) == 5000 && same(buf, 123457, 5000));
    CHECK(pread(fd, buf, CHUNK, BIG - 100) == CHUNK && same(buf, BIG - 100, 100) && same(buf + 100, (uint64_t)-1, CHUNK - 100));
    CHECK(pread(fd, buf, 10, FAR - 2) == 5 && !memcmp(buf, "\0\0end", 5));
    struct iovec iov[2] = {{buf, 10}, {buf + 100, 20}};
    CHECK(preadv(fd, iov, 2, 4090) == 30 && same(buf, 4090, 10) && same(buf + 100, 4100, 20));
    unsigned char *m = mmap(NULL, CHUNK, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 8192);
    CHECK(m != MAP_FAILED && same(m, 8192, CHUNK));
    if (m != MAP_FAILED) {
        m[0] ^= 0xff; /* private: the file does not see it */
        CHECK(pread(fd, buf, 1, 8192) == 1 && buf[0] == pat(8192) && !munmap(m, CHUNK));
    }
    CHECK(!ftruncate(fd, 100000) && !fstat(fd, &st) && st.st_size == 100000 && pread(fd, buf, 10, 100000) == 0);
    CHECK(!ftruncate(fd, 200000) && pread(fd, buf, CHUNK, 99990) == CHUNK && same(buf, 99990, 10) && same(buf + 10, (uint64_t)-1, CHUNK - 10));
    CHECK(!close(fd));

    /* names: rename, links of both kinds, a link that goes nowhere */
    CHECK(!rename("a.txt", "b.txt") && stat("a.txt", &st) == -1 && errno == ENOENT && !stat("b.txt", &st));
    CHECK(!symlink("b.txt", "s") && !lstat("s", &st) && S_ISLNK(st.st_mode) && readlink("s", (char *)buf, sizeof buf) == 5 && !memcmp(buf, "b.txt", 5));
    CHECK(!stat("s", &st) && S_ISREG(st.st_mode));
    CHECK(!link("b.txt", "h") && !stat("h", &st) && st.st_nlink == 2 && !unlink("b.txt") && !stat("h", &st) && st.st_nlink == 1);
    CHECK(stat("s", &st) == -1 && errno == ENOENT && !lstat("s", &st));
    CHECK(!symlink(t, tl) && !stat(big, &st) && st.st_size == 200000 && !stat("../tl/../t/./big", &st));
    CHECK(!symlink("loop", "loop") && open("loop", O_RDONLY) == -1 && errno == ELOOP);
    CHECK(!rename("big", "h") && !stat("h", &st) && st.st_size == 200000 && stat("big", &st) == -1); /* onto an existing name */
    CHECK(!unlink("s") && !unlink("loop") && !unlink(tl) && !unlink("h"));

    /* a directory of many files, listed, then emptied while it is being listed */
    CHECK(!mkdir("d", 0700) && !stat("d", &st) && S_ISDIR(st.st_mode));
    for (int i = 0; i < NFILES; i++) {
        snprintf(name, sizeof name, "d/f%d", i);
        CHECK((fd = open(name, O_WRONLY | O_CREAT, 0600)) >= 0 && write(fd, name, strlen(name)) > 0 && !close(fd));
    }
    DIR *d = opendir("d");
    struct dirent *e;
    static char seen[NFILES];
    int dotted = 0, count = 0;
    CHECK(d);
    while (d && (e = readdir(d))) {
        if (e->d_name[0] == '.')
            dotted++;
        else if (e->d_name[0] == 'f' && atoi(e->d_name + 1) < NFILES && e->d_type == DT_REG)
            seen[atoi(e->d_name + 1)]++, count++;
    }
    CHECK(dotted == 2 && count == NFILES);
    for (int i = 0; i < NFILES; i++) CHECK(seen[i] == 1);
    CHECK(rmdir("d") == -1 && errno == ENOTEMPTY && unlink("d") == -1 && errno == EISDIR);
    if (d) rewinddir(d);
    while (d && (e = readdir(d)))
        if (e->d_name[0] != '.') CHECK(!unlinkat(dirfd(d), e->d_name, 0));
    CHECK(d && !closedir(d) && !rename("d", "d2") && !mkdir("d2/in", 0755) && rename("d2", "d2/in/x") == -1 && errno == EINVAL);
    CHECK(!rmdir("d2/in") && !rmdir("d2") && rmdir("d2") == -1 && errno == ENOENT);

    /* a file with no name left lives as long as it is open */
    CHECK((fd = open("gone", O_RDWR | O_CREAT, 0600)) >= 0 && write(fd, "still here", 10) == 10 && !unlink("gone") && stat("gone", &st) == -1);
    CHECK(lseek(fd, 0, SEEK_SET) == 0 && read(fd, buf, 20) == 10 && !memcmp(buf, "still here", 10) && !fstat(fd, &st) && st.st_nlink == 0);

    /* descriptors */
    CHECK((fd2 = dup(fd)) > fd && lseek(fd2, 0, SEEK_CUR) == 10 && lseek(fd2, 6, SEEK_SET) == 6 && lseek(fd, 0, SEEK_CUR) == 6); /* one position */
    CHECK(dup2(fd, 100) == 100 && !close(fd) && !close(fd2) && read(100, buf, 4) == 4 && !memcmp(buf, "here", 4));
    CHECK(fcntl(100, F_GETFD) == 0 && !fcntl(100, F_SETFD, FD_CLOEXEC) && fcntl(100, F_GETFD) == FD_CLOEXEC);
    CHECK((fd = fcntl(100, F_DUPFD_CLOEXEC, 50)) == 50 && fcntl(50, F_GETFD) == FD_CLOEXEC && (fcntl(50, F_GETFL) & O_ACCMODE) == O_RDWR);
    CHECK(!close(50) && !close(100) && dup2(200, 5) == -1 && errno == EBADF);
    CHECK((fd = open("app", O_WRONLY | O_CREAT | O_APPEND, 0600)) >= 0 && write(fd, "one", 3) == 3 && !lseek(fd, 0, SEEK_SET) && write(fd, "two", 3) == 3);
    CHECK(!fstat(fd, &st) && st.st_size == 6 && !close(fd) && !unlink("app"));

    /* a pipe: what goes in comes out in order, it fills, and it ends when its writers have gone */
    CHECK(!pipe2(p, O_NONBLOCK) && read(p[0], buf, 1) == -1 && errno == EAGAIN);
    uint64_t in = 0, out = 0;
    for (;; in += 1000) {
        for (int i = 0; i < 1000; i++) buf[i] = pat(in + (uint64_t)i);
        if (write(p[1], buf, 1000) != 1000) break;
    }
    CHECK(errno == EAGAIN && in >= 4096 && !fstat(p[0], &st) && S_ISFIFO(st.st_mode));
    for (ssize_t r; (r = read(p[0], buf, 777)) > 0; out += (uint64_t)r) CHECK(same(buf, out, (size_t)r));
    CHECK(out == in && errno == EAGAIN && !close(p[1]) && read(p[0], buf, 1) == 0 && !close(p[0]));

    /* a pipe with a name: each end waits for the other, two processes meet in it, and what is in it goes with the last that has it open */
    struct pollfd pl = {.events = POLLIN};
    CHECK(!mkfifo("pipe", 0644) && mkfifo("pipe", 0644) == -1 && errno == EEXIST && !stat("pipe", &st) && st.st_mode == (S_IFIFO | 0644) && !st.st_size);
    CHECK(open("pipe", O_WRONLY | O_NONBLOCK) == -1 && errno == ENXIO && (p[0] = open("pipe", O_RDONLY | O_NONBLOCK)) >= 0);
    pl.fd = p[0];
    CHECK(read(p[0], buf, 9) == 0 && poll(&pl, 1, 0) == 0 && (p[1] = open("pipe", O_WRONLY)) >= 0 && read(p[0], buf, 9) == -1 && errno == EAGAIN);
    CHECK(write(p[1], "abc", 3) == 3 && poll(&pl, 1, 0) == 1 && pl.revents == POLLIN && lseek(p[0], 0, SEEK_CUR) == -1 && errno == ESPIPE);
    CHECK(!close(p[1]) && poll(&pl, 1, 0) == 1 && pl.revents == (POLLIN | POLLHUP) && read(p[0], buf, 9) == 3 && !memcmp(buf, "abc", 3) && read(p[0], buf, 9) == 0);
    CHECK((p[1] = open("pipe", O_WRONLY)) >= 0 && write(p[1], "lost", 4) == 4 && !close(p[0]) && !close(p[1]));
    CHECK((fd = open("pipe", O_RDWR | O_NONBLOCK)) >= 0 && read(fd, buf, 9) == -1 && errno == EAGAIN && write(fd, "x", 1) == 1 && read(fd, buf, 9) == 1 && !close(fd));
    fflush(stdout);
    for (int way = 0; way < 2; way++) { /* the reader first, then the writer */
        pid_t pid = fork();
        if (!pid) {
            if (way) usleep(20000);
            if ((fd = open("pipe", O_WRONLY)) < 0) _exit(1);
            for (int i = 0; i < 100000; i++) buf[i % 1000] = pat((uint64_t)i), i % 1000 == 999 && write(fd, buf, 1000) != 1000 ? _exit(2) : (void)0;
            _exit(3);
        }
        if (!way) usleep(20000);
        CHECK((fd = open("pipe", O_RDONLY)) >= 0);
        out = 0;
        for (ssize_t r; (r = read(fd, buf, 777)) > 0; out += (uint64_t)r) CHECK(same(buf, out, (size_t)r));
        int status;
        CHECK(out == 100000 && !close(fd) && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 3);
    }
    pid_t stuck = fork(); /* one that waits for ever can still be ended */
    if (!stuck) _exit(open("pipe", O_RDONLY) < 0);
    int status;
    usleep(20000);
    CHECK(!kill(stuck, SIGTERM) && waitpid(stuck, &status, 0) == stuck && WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
    CHECK(open("pipe", O_WRONLY | O_NONBLOCK) == -1 && errno == ENXIO && !rename("pipe", "pipe2") && !unlink("pipe2"));
    CHECK(!mknod("plain", S_IFREG | 0600, 0) && !stat("plain", &st) && S_ISREG(st.st_mode) && !unlink("plain"));

    /* devices */
    CHECK((fd = open("/dev/null", O_RDWR)) >= 0 && write(fd, buf, 1000) == 1000 && read(fd, buf, 10) == 0 && !close(fd));
    memset(buf, 1, 5000);
    CHECK((fd = open("/dev/zero", O_RDONLY)) >= 0 && read(fd, buf, 5000) == 5000 && same(buf, (uint64_t)-1, 5000) && !close(fd));
    uint64_t r1 = 0, r2 = 0;
    CHECK((fd = open("/dev/urandom", O_RDONLY)) >= 0 && read(fd, &r1, 8) == 8 && read(fd, &r2, 8) == 8 && r1 != r2 && !close(fd));
    CHECK(isatty(1) && !isatty(open("/dev/null", O_RDONLY)) && !fstat(1, &st) && S_ISCHR(st.st_mode));

    CHECK(!chdir("/") && !rmdir(t) && chdir(t) == -1 && errno == ENOENT);
    if (!failed) printf("files: ok%s%s\n", argc > 1 && argv[1][0] == '/' ? " in " : "", argc > 1 && argv[1][0] == '/' ? top : "");
    return failed ? 1 : 0;
}
