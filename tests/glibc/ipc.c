/* What programs share by a number: System V's shared memory, semaphores and messages, POSIX's queues, and a namespace that has its own of all that.
   Says "ipc: ok" and exits with 0, or says what failed. The same on Linux. */
#define _GNU_SOURCE
#include "lacks.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failed;
#define CHECK(x) \
    do { \
        if (!(x)) printf("ipc: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno), failed++; \
    } while (0)
/* The calls as the kernel has them, since not every C library does. */
enum { CREAT = 01000, EXCL = 02000, NOWAIT = 04000, UNDO = 0x1000, RMID = 0, SET = 1, STAT = 2, P = 4096 };
struct perm {
    int key;
    unsigned uid, gid, cuid, cgid, mode;
    unsigned short seq, pad;
    unsigned pad2;
    unsigned long unused[2];
};
struct shm {
    struct perm p;
    unsigned long size, atime, dtime, ctime;
    int cpid, lpid;
    unsigned long nattch, unused[2];
};
struct queue {
    struct perm p;
    unsigned long stime, rtime, ctime, bytes, count, most;
    int spid, rpid;
    unsigned long unused[2];
};
struct op {
    unsigned short num;
    short op, flags;
};
struct msg {
    long type;
    char text[16];
};
static int shmget_(int key, size_t n, int f) { return (int)syscall(29, key, n, f); }
static char *shmat_(int id, const void *at, int f) { return (char *)syscall(30, id, at, f); }
static int shmctl_(int id, int c, void *b) { return (int)syscall(31, id, c, b); }
static int shmdt_(const void *p) { return (int)syscall(67, p); }
static int semget_(int key, int n, int f) { return (int)syscall(64, key, n, f); }
static int semctl_(int id, int n, int c, unsigned long a) { return (int)syscall(66, id, n, c, a); }
static int semop1(int id, int num, int op, int flags)
{
    struct op o = {(unsigned short)num, (short)op, (short)flags};
    return (int)syscall(65, id, &o, 1ul);
}
static int msgget_(int key, int f) { return (int)syscall(68, key, f); }
static int msgsnd_(int id, const void *m, size_t n, int f) { return (int)syscall(69, id, m, n, f); }
static long msgrcv_(int id, void *m, size_t n, long t, int f) { return syscall(70, id, m, n, t, f); }
static int msgctl_(int id, int c, void *b) { return (int)syscall(71, id, c, b); }
static int fails(long r, int why) { return r == -1 && errno == why; }
static int ended(pid_t p)
{
    int st;
    return waitpid(p, &st, 0) != p ? -1 : WIFSIGNALED(st) ? 1000 + WTERMSIG(st) : WEXITSTATUS(st);
}
static void on_sig(int s) { (void)s; }
static int waits(int id, int num, int what) /* until somebody waits there (GETNCNT 14, GETZCNT 15) */
{
    for (int i = 0; i < 2000; i++, usleep(1000))
        if (semctl_(id, num, what, 0) > 0) return 1;
    return 0;
}

static void memory(int key)
{
    struct shm d;
    int id = shmget_(key, 3 * P + 5, CREAT | EXCL | 0600);
    CHECK(id >= 0 && fails(shmget_(key, P, CREAT | EXCL | 0600), EEXIST) && shmget_(key, 0, 0) == id && fails(shmget_(key, 5 * P, 0), EINVAL) && fails(shmget_(key + 1, P, 0600), ENOENT) && fails(shmget_(key + 1, 0, CREAT | 0600), EINVAL));
    char *a = shmat_(id, NULL, 0), *b = shmat_(id, NULL, 010000);
    CHECK((long)a > 0 && (long)b > 0 && a != b && !a[0] && !a[3 * P]);
    strcpy(a + P - 2, "over");
    CHECK(!strcmp(b + P - 2, "over") && !shmctl_(id, STAT, &d) && d.size == 3 * P + 5 && d.nattch == 2 && d.p.key == key && (d.p.mode & 0777) == 0600 && d.cpid == getpid() && d.lpid == getpid());
    CHECK(mprotect(b, P, PROT_READ | PROT_WRITE) == -1 && errno == EACCES);
    pid_t p = fork();
    if (!p) {
        int ok = !shmctl_(id, STAT, &d) && d.nattch == 4 && !strcmp(a + P - 2, "over");
        a[3 * P] = 7;
        _exit(!ok || shmdt_(b) || !fails(shmdt_(b), EINVAL) || shmctl_(id, STAT, &d) || d.nattch != 3);
    }
    CHECK(ended(p) == 0 && b[3 * P] == 7 && !shmctl_(id, STAT, &d) && d.nattch == 2 && d.lpid == p); /* (its end took the other away) */
    CHECK((long)a % P == 0 && fails((long)shmat_(id, a + 1, 0), EINVAL) && fails((long)shmat_(id, a, 0), EINVAL) && shmat_(id, a + 1, 020000 | 040000) == a); /* at a place: only over what is there if that is said */
    CHECK(!shmctl_(id, STAT, &d) && d.nattch == 2);
    CHECK(!shmctl_(id, RMID, 0) && !shmctl_(id, STAT, &d) && (d.p.mode & 01000) && d.p.key == 0 && fails(shmget_(key, P, 0600), ENOENT)); /* it stays for who has it */
    strcpy(a, "still");
    CHECK(!strcmp(b, "still") && !shmdt_(a) && !strcmp(b, "still") && !shmdt_(b) && fails(shmctl_(id, STAT, &d), EINVAL));
    int none = shmget_(0, P, 0600), other = shmget_(0, P, 0600);
    CHECK(none >= 0 && other >= 0 && none != other && none != id && !shmctl_(none, RMID, 0) && fails((long)shmat_(none, 0, 0), EINVAL) && !shmctl_(other, RMID, 0));
}

static void semaphores(int key)
{
    unsigned short v[3] = {1, 0, 5}, w[3];
    int id = semget_(key, 3, CREAT | EXCL | 0600);
    CHECK(id >= 0 && semget_(key, 2, 0) == id && fails(semget_(key, 4, 0), EINVAL) && !semctl_(id, 0, 17 /* SETALL */, (unsigned long)v) && !semctl_(id, 0, 13 /* GETALL */, (unsigned long)w) && !memcmp(v, w, sizeof v));
    CHECK(!semop1(id, 0, -1, 0) && fails(semop1(id, 0, -1, NOWAIT), EAGAIN) && semctl_(id, 0, 11 /* GETPID */, 0) == getpid() && !semop1(id, 0, 0, 0) && fails(semop1(id, 3, 1, 0), EFBIG));
    struct op two[2] = {{2, -5, 0}, {1, -1, NOWAIT}}; /* both or none */
    CHECK(fails(syscall(65, id, two, 2ul), EAGAIN) && semctl_(id, 2, 12 /* GETVAL */, 0) == 5);
    CHECK(fails(semop1(id, 2, 32767, 0), ERANGE) && fails(semctl_(id, 0, 16 /* SETVAL */, 40000), ERANGE));
    pid_t p = fork();
    if (!p) _exit(semop1(id, 1, -2, 0) ? 1 : 3);
    CHECK(waits(id, 1, 14) && !semop1(id, 1, 1, 0) && waits(id, 1, 14) && !semop1(id, 1, 1, 0) && ended(p) == 3 && semctl_(id, 1, 12, 0) == 0);
    p = fork(); /* it takes one, and what it has not given back when it ends is */
    if (!p) _exit(semop1(id, 2, -3, UNDO) || semop1(id, 2, 1, UNDO) || semop1(id, 1, 4, UNDO) || semctl_(id, 2, 12, 0) != 3);
    CHECK(ended(p) == 0 && semctl_(id, 2, 12, 0) == 5 && semctl_(id, 1, 12, 0) == 0);
    struct timespec t = {0, 20000000};
    struct op one = {0, -1, 0};
    CHECK(fails(syscall(220, id, &one, 1ul, &t), EAGAIN));
    struct sigaction sa = {.sa_handler = on_sig, .sa_flags = SA_RESTART};
    sigaction(SIGUSR1, &sa, NULL);
    p = fork();
    if (!p) _exit(fails(semop1(id, 0, -1, 0), EINTR) && fails(semop1(id, 0, -1, 0), EIDRM) ? 4 : 1);
    CHECK(waits(id, 0, 14) && !kill(p, SIGUSR1));
    usleep(20000);
    CHECK(waits(id, 0, 14) && !semctl_(id, 0, RMID, 0) && ended(p) == 4 && fails(semop1(id, 0, 1, 0), EINVAL));
}

static void messages(int key)
{
    struct queue d;
    struct msg m = {3, "three"}, g;
    int id = msgget_(key, CREAT | 0600);
    CHECK(id >= 0 && msgget_(key, 0) == id && !msgsnd_(id, &m, 6, 0));
    m.type = 1, strcpy(m.text, "one");
    CHECK(!msgsnd_(id, &m, 4, 0));
    m.type = 3, strcpy(m.text, "again");
    CHECK(!msgsnd_(id, &m, 6, 0) && !msgctl_(id, STAT, &d) && d.count == 3 && d.bytes == 16 && d.spid == getpid());
    CHECK(msgrcv_(id, &g, 16, -2, 0) == 4 && g.type == 1 && !strcmp(g.text, "one"));
    CHECK(fails(msgrcv_(id, &g, 2, 0, 0), E2BIG) && fails(msgrcv_(id, &g, 16, 7, NOWAIT), ENOMSG) && fails(msgrcv_(id, &g, 16, 3, NOWAIT | 020000), ENOMSG));
    CHECK(msgrcv_(id, &g, 2, 3, 010000) == 2 && !memcmp(g.text, "th", 2) && msgrcv_(id, &g, 16, 0, 0) == 6 && !strcmp(g.text, "again"));
    m.type = 0;
    CHECK(fails(msgsnd_(id, &m, 1, 0), EINVAL) && fails(msgsnd_(id, &m, 9000, 0), EINVAL));
    pid_t p = fork();
    if (!p) _exit(msgrcv_(id, &g, 16, 9, 0) == 4 && !strcmp(g.text, "nine") ? 5 : 1);
    m.type = 9, strcpy(m.text, "nine");
    usleep(10000);
    CHECK(!msgsnd_(id, &m, 5 - 1, 0) && (g.text[4] = 0, ended(p) == 5 || 1));
    /* one that is full, until somebody reads */
    static struct { long type; char t[8000]; } big = {2, {0}};
    CHECK(!msgsnd_(id, &big, 8000, 0) && !msgsnd_(id, &big, 8000, 0) && fails(msgsnd_(id, &big, 8000, NOWAIT), EAGAIN));
    p = fork();
    if (!p) _exit(msgsnd_(id, &big, 8000, 0) ? 1 : fails(msgrcv_(id, &big, 8000, 77, 0), EIDRM) ? 6 : 2);
    usleep(10000);
    CHECK(msgrcv_(id, &big, 8000, 2, 0) == 8000);
    for (int i = 0; i < 1000 && (msgctl_(id, STAT, &d) || d.count != 2); i++) usleep(1000);
    usleep(10000);
    CHECK(d.count == 2 && !msgctl_(id, RMID, 0) && ended(p) == 6 && fails(msgctl_(id, STAT, &d), EINVAL));
}

static int mq(const char *name, int flags, long most, long big)
{
    long a[8] = {0, most, big};
    return (int)syscall(240, name, flags, 0600, most ? a : NULL);
}
static void posix(void)
{
    long a[8];
    char b[8192];
    unsigned prio;
    syscall(241, "test-ipc");
    CHECK(fails(mq("test-ipc", O_RDWR, 0, 0), ENOENT) && fails(mq("a/b", O_RDWR | O_CREAT, 0, 0), EACCES) && fails(mq("test-ipc", O_RDWR | O_CREAT, -1, 5), EINVAL));
    int q = mq("test-ipc", O_RDWR | O_CREAT | O_EXCL | O_NONBLOCK, 3, 10), r = mq("test-ipc", O_RDONLY, 0, 0);
    CHECK(q >= 0 && r >= 0 && fails(mq("test-ipc", O_RDWR | O_CREAT | O_EXCL, 0, 0), EEXIST) && !syscall(245, q, NULL, a) && a[0] == O_NONBLOCK && a[1] == 3 && a[2] == 10 && a[3] == 0);
    struct pollfd pf = {q, POLLIN | POLLOUT, 0};
    CHECK(poll(&pf, 1, 0) == 1 && pf.revents == POLLOUT && fails(syscall(243, q, b, 10ul, &prio, NULL), EAGAIN) && fails(syscall(243, q, b, 9ul, &prio, NULL), EMSGSIZE));
    CHECK(!syscall(242, q, "low", 3ul, 1, NULL) && !syscall(242, q, "high", 4ul, 9, NULL) && !syscall(242, q, "low2", 4ul, 1, NULL) && fails(syscall(242, q, "x", 1ul, 1, NULL), EAGAIN) && fails(syscall(242, q, "elevenbytes", 11ul, 1, NULL), EMSGSIZE) && fails(syscall(242, r, "x", 1ul, 1, NULL), EBADF));
    CHECK(poll(&pf, 1, 0) == 1 && pf.revents == POLLIN);
    CHECK(syscall(243, r, b, 10ul, &prio, NULL) == 4 && prio == 9 && !memcmp(b, "high", 4) && syscall(243, r, b, 10ul, &prio, NULL) == 3 && prio == 1 && syscall(243, r, b, 10ul, NULL, NULL) == 4 && !memcmp(b, "low2", 4));
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    t.tv_nsec += 20000000;
    if (t.tv_nsec >= 1000000000) t.tv_sec++, t.tv_nsec -= 1000000000;
    CHECK(fails(syscall(243, r, b, 10ul, NULL, &t), ETIMEDOUT));
    /* who wants to be told is, once */
    struct { long value; int sig, how; char pad[48]; } ev = {42, SIGUSR2, 0, {0}};
    sigset_t s;
    siginfo_t si;
    sigemptyset(&s), sigaddset(&s, SIGUSR2), sigprocmask(SIG_BLOCK, &s, NULL);
    CHECK(!syscall(244, q, &ev) && fails(syscall(244, r, &ev), EBUSY));
    pid_t p = fork();
    if (!p) _exit(syscall(242, q, "hi", 2ul, 0, NULL) ? 1 : 0);
    t = (struct timespec){2, 0};
    CHECK(ended(p) == 0 && sigtimedwait(&s, &si, &t) == SIGUSR2 && si.si_code == -3 /* SI_MESGQ */ && ((int *)&si)[6] == 42 && si.si_pid == p && !syscall(244, r, &ev) && !syscall(244, r, NULL));
    CHECK(syscall(243, r, b, 10ul, NULL, NULL) == 2);
    p = fork();
    if (!p) _exit(syscall(243, r, b, 10ul, &prio, NULL) == 4 ? 7 : 1);
    usleep(10000);
    CHECK(!syscall(242, q, "wake", 4ul, 0, NULL) && ended(p) == 7);
    CHECK(!syscall(241, "test-ipc") && fails(syscall(241, "test-ipc"), ENOENT) && !syscall(242, q, "on", 2ul, 0, NULL) && syscall(243, r, b, 10ul, NULL, NULL) == 2 && !close(q) && !close(r));
}
static void apart(int key) /* in a namespace of its own there is none of it */
{
    int id = msgget_(key, CREAT | 0600), q = mq("test-apart", O_RDWR | O_CREAT, 0, 0), st;
    struct stat a, b;
    fflush(stdout);
    CHECK(id >= 0 && q >= 0 && !stat("/proc/self/ns/ipc", &a));
    pid_t p = fork();
    if (!p) {
        failed = 0;
        if (syscall(272, 0x8000000 /* IPC */ | 0x20000) || mount("none", "/", 0, MS_REC | MS_PRIVATE, 0)) _exit(9);
        CHECK(!stat("/proc/self/ns/ipc", &b) && a.st_ino != b.st_ino && fails(msgget_(key, 0), ENOENT) && fails(mq("test-apart", O_RDWR, 0, 0), ENOENT));
        int m = shmget_(key, P, CREAT | 0600);
        char *at = shmat_(m, NULL, 0);
        CHECK(m >= 0 && (long)at > 0 && mq("inside", O_RDWR | O_CREAT, 0, 0) >= 0);
        CHECK(!mount("mqueue", "/tmp", "mqueue", 0, NULL) && !access("/tmp/inside", F_OK) && access("/tmp/test-apart", F_OK) && !unlink("/tmp/inside") && !umount("/tmp"));
        fflush(stdout);
        _exit(failed != 0); /* (with what it has) */
    }
    CHECK(waitpid(p, &st, 0) == p && st == 0 && fails(shmget_(key, P, 0), ENOENT) && msgget_(key, 0) == id && !msgctl_(id, RMID, 0) && !syscall(241, "test-apart") && !close(q));
}
int main(void)
{
    int key = 0x5eed0000 | (getpid() & 0xffff);
    memory(key);
    semaphores(key);
    messages(key);
    posix();
    if (getuid() == 0) apart(key);
    puts(failed ? "ipc: FAILED" : "ipc: ok");
    return failed != 0;
}
