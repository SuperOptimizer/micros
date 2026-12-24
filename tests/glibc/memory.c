/* mremap: a mapping made shorter and longer, where it is and elsewhere, with small and large pages, and what is refused; and realloc,
   which uses it. What a fork leaves to both. Then memory that is shared with children, and locks and semaphores in it; and files in memory, mapped. Says "memory: ok" and exits with 0, or says what failed. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>
#include "lacks.h"

static int failed;
#define CHECK(x) \
    do { \
        if (!(x)) printf("memory: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno), failed++; \
    } while (0)
#define P 4096ul
#define M (1ul << 20)
static char *map(void *at, size_t n, int prot, int flags)
{
    char *p = mmap(at, n, prot, MAP_PRIVATE | MAP_ANONYMOUS | flags, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
static void fill(char *p, size_t from, size_t to)
{
    for (size_t i = from; i < to; i += P) *(uint64_t *)(p + i) = i * 0x9e3779b97f4a7c15 + 1;
}
static int is(const char *p, size_t n, size_t phase) /* filled, from `phase` on */
{
    for (size_t i = 0; i < n; i += P)
        if (*(const uint64_t *)(p + i) != (i + phase) * 0x9e3779b97f4a7c15 + 1) return 0;
    return 1;
}
static int zero(const char *p, size_t n)
{
    for (size_t i = 0; i < n; i += 8)
        if (*(const uint64_t *)(p + i)) return 0;
    return 1;
}
static int gone(const char *p) /* touching it is fatal */
{
    int st;
    pid_t pid = fork();
    if (!pid) (void)*(const volatile char *)p, _exit(0);
    return waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV;
}

static int ended(pid_t pid)
{
    int st;
    return waitpid(pid, &st, 0) == pid && WIFEXITED(st) && !WEXITSTATUS(st);
}
/* fork: each has what was there, and nobody sees what another writes, on pages small and large, whatever is done to them before that. */
#define THREADS 3
static volatile int over;
static uint64_t *counts; /* six pages, in each of which every thread has a word */
static uint64_t *told;   /* how far each has come, in memory that no fork makes two of */
static void *counting(void *x) /* none of what is written is ever lost, though another thread writes to the same page; and who has been told of it sees it */
{
    uintptr_t me = (uintptr_t)x, other = (me + 1) % THREADS;
    for (uint64_t i = 0; !over; i++) {
        uint64_t n = __atomic_load_n(&told[other], __ATOMIC_ACQUIRE);
        for (int k = 0; k < 6; k++) {
            volatile uint64_t *a = counts + (size_t)k * P / 8;
            if (a[other] < n) return "not seen";
            if (a[me] != i) return "lost";
            a[me] = i + 1;
        }
        __atomic_store_n(&told[me], i + 1, __ATOMIC_RELEASE);
    }
    return NULL;
}
static void *watching(void *) /* the same, by one that writes nothing, and so never gets another page by itself */
{
    while (!over)
        for (int t = 0; t < THREADS; t++) {
            uint64_t n = __atomic_load_n(&told[t], __ATOMIC_ACQUIRE);
            for (int k = 0; k < 6; k++)
                if (((volatile uint64_t *)counts)[(size_t)k * P / 8 + (size_t)t] < n) return "not seen by who only reads";
        }
    return NULL;
}
static void forked(void)
{
    enum { RW = PROT_READ | PROT_WRITE, N = 5 * M + 3 * P };
    char *a = map(NULL, N, RW, 0), *b, *ro = map(NULL, 3 * P, RW, 0);
    int st, p[2];
    pid_t pid, more = 0;
    CHECK(a && ro);
    fill(a, 0, N), fill(ro, 0, 3 * P);
    CHECK(!mprotect(ro, 3 * P, PROT_READ));
    for (int round = 0; round < 3; round++) { /* the child writes first; the parent does; both, while a grandchild looks on */
        CHECK(!pipe(p));
        if (!(pid = fork())) {
            char c;
            int ok = is(a, N, 0);
            close(p[1]);
            if (round) ok = ok && read(p[0], &c, 1) == 0 && is(a, N, 0); /* the parent has written */
            if (round == 2 && !(more = fork())) {
                usleep(20000);
                _exit(!(is(a, N, 0) && !munmap(a, M) && is(a + M, N - M, M)));
            }
            for (size_t i = 0; i < N; i += P) *(uint64_t *)(a + i) = i;
            for (size_t i = 0; i < N; i += P) ok = ok && *(uint64_t *)(a + i) == i;
            ok = ok && !mprotect(ro, P, RW) && (ro[8] = 5) && is(ro, 3 * P, 0);
            ok = ok && !madvise(a, 3 * M, MADV_DONTNEED) && zero(a, 3 * M) && (round != 2 || ended(more));
            _exit(!ok);
        }
        close(p[0]);
        if (round)
            for (size_t i = round == 1 ? 0 : N - P;; i = round == 1 ? i + P : i - P) { /* upwards, downwards */
                *(uint64_t *)(a + i) = ~i;
                if (i == (round == 1 ? N - P : 0)) break;
            }
        close(p[1]);
        CHECK(ended(pid) && !ro[8]);
        if (round) {
            int ok = 1;
            for (size_t i = 0; i < N; i += P) ok = ok && *(uint64_t *)(a + i) == ~i;
            CHECK(ok);
        }
        fill(a, 0, N);
    }
    /* what the parent does to them while the child has them: protection, moving, giving back; and what the kernel writes there */
    CHECK(!pipe(p));
    if (!(pid = fork())) {
        char c;
        close(p[1]);
        _exit(!(read(p[0], &c, 1) == 0 && is(a, N, 0) && is(ro, 3 * P, 0) && !ro[8]));
    }
    close(p[0]);
    CHECK(!mprotect(a, M, PROT_READ) && !mprotect(a + P, P, RW) && (a[P] = 1));
    CHECK(!mprotect(ro, 2 * P, RW) && (ro[8] = 1));
    b = mremap(a + 2 * M, 2 * M + P, 2 * M + P, MREMAP_MAYMOVE | MREMAP_FIXED, map(NULL, 2 * M + P, PROT_NONE, 0));
    CHECK(b != MAP_FAILED && is(b, 2 * M + P, 2 * M) && (b[P] = 9) && !munmap(b, M) && !madvise(b + M, M, MADV_DONTNEED) && zero(b + M, M));
    int q[2], fd = open("/dev/zero", O_RDONLY);
    CHECK(!pipe(q) && write(q[1], "from a pipe", 12) == 12 && read(q[0], a + M + P - 5, 12) == 12 && !strcmp(a + M + P - 5, "from a pipe") && read(fd, a + M + 4 * P, 2 * P) == 2 * P && zero(a + M + 4 * P, 2 * P));
    CHECK(fcntl(q[0], F_SETFL, O_NONBLOCK) != -1 && read(q[0], a, 1) == -1 && write(q[1], "x", 1) == 1 && read(q[0], ro + 2 * P, 1) == -1 && errno == EFAULT && read(q[0], a + M, 5) == 1 && a[M] == 'x');
    CHECK(gone(a + 2 * M) && !close(p[1]) && ended(pid) && !munmap(a, N) && !munmap(ro, 3 * P) && !munmap(b + M, M + P));
    close(q[0]), close(q[1]), close(fd);
    for (int kind = 0; kind < 4; kind++) { /* sockets, into pages that a child has, in pieces; and a look before that */
        char *to = map(NULL, 4 * P, RW, 0), text[3 * P];
        fill(to, 0, 4 * P);
        for (int i = 0; i < 3 * P; i++) text[i] = (char)(i * 7 + kind);
        CHECK(!pipe(p) && !socketpair(AF_UNIX, kind % 2 ? SOCK_SEQPACKET : SOCK_STREAM, 0, q));
        if (!(pid = fork())) {
            char c;
            close(p[1]);
            _exit(!(read(p[0], &c, 1) == 0 && is(to, 4 * P, 0)));
        }
        struct iovec v[2] = {{to + 9, P}, {to + 9 + P + 8, 2 * P}};
        struct msghdr m = {.msg_iov = v, .msg_iovlen = 2};
        CHECK(write(q[1], text, P) == P && (kind % 2 || write(q[1], text + P, 2 * P) == 2 * P));
        ssize_t n = recvmsg(q[0], &m, kind / 2 ? MSG_PEEK : 0), want = kind % 2 ? P : 3 * P;
        CHECK(n == want && !memcmp(to + 9, text, P) && (kind % 2 || !memcmp(to + 9 + P + 8, text + P, 2 * P)));
        if (kind / 2) CHECK(recvmsg(q[0], &m, 0) == want && !memcmp(to + 9, text, P));
        CHECK(!close(p[0]) && !close(p[1]) && ended(pid) && !munmap(to, 4 * P) && !close(q[0]) && !close(q[1]));
    }

    /* nothing is copied that nobody writes to: more children than there would be memory for (32 of 128 MiB) */
    if ((a = map(NULL, 128 * M, RW, 0))) {
        pid_t kid[32];
        fill(a, 0, 128 * M);
        CHECK(!pipe(p));
        for (int i = 0; i < 32; i++)
            if (!(kid[i] = fork())) {
                char c;
                close(p[1]);
                a[(size_t)i * 4 * M] = 3;
                _exit(!(read(p[0], &c, 1) == 0 && a[(size_t)i * 4 * M] == 3 && *(uint64_t *)(a + (size_t)i * 4 * M + P) == ((size_t)i * 4 * M + P) * 0x9e3779b97f4a7c15 + 1));
            }
        close(p[0]), close(p[1]);
        for (int i = 0; i < 32; i++) CHECK(kid[i] > 0 && ended(kid[i]));
        CHECK(is(a, 128 * M, 0) && !munmap(a, 128 * M));
    }

    /* threads that write while the process is forked, time and again: nothing they write is lost, and no child sees it change */
    pthread_t t[THREADS + 1];
    counts = (uint64_t *)map(NULL, 2 * M, RW, 0), told = mmap(NULL, P, RW, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    for (uintptr_t i = 0; i < THREADS; i++) CHECK(!pthread_create(&t[i], NULL, counting, (void *)i));
    CHECK(!pthread_create(&t[THREADS], NULL, watching, NULL));
    for (int i = 0; i < 200; i++) {
        if (!(pid = fork())) {
            uint64_t was[6], bad = 0;
            for (int k = 0; k < 6; k++) was[k] = counts[k * P / 8];
            for (int j = 0; j < 20; j++)
                for (int k = 0; k < 6; k++) bad |= was[k] ^ ((volatile uint64_t *)counts)[k * P / 8];
            for (int k = 0; k < 6; k++) counts[k * P / 8 + 100] = 7;
            _exit(bad != 0);
        }
        if (waitpid(pid, &st, 0) != pid || st) {
            CHECK(!"what a child of a process with threads sees");
            break;
        }
    }
    over = 1;
    for (int i = 0; i <= THREADS; i++) {
        void *r = NULL;
        CHECK(!pthread_join(t[i], &r));
        if (r) printf("memory: of what threads write during a fork, some is %s\n", (char *)r), failed++;
    }
    CHECK(!counts[100] && !munmap(counts, 2 * M) && !munmap(told, P));
}

/* Memory that a process and its children all write to, on pages small and large, beside some that each has for itself. */
static void shared(void)
{
    enum { RW = PROT_READ | PROT_WRITE, N = 5 * M + 3 * P, KIDS = 6, TIMES = 3000 };
    char *a = mmap(NULL, N, RW, MAP_SHARED | MAP_ANONYMOUS, -1, 0), *own = map(NULL, P, RW, 0), *b = a;
    CHECK(a != MAP_FAILED && own && zero(a, N));
    fill(a, 0, N);
    *own = 1;
    pid_t pid = fork();
    if (!pid) { /* what is there is seen, what is written is seen by the parent and by a child's child, and giving it back is one's own affair */
        int ok = is(a, N, 0) && ++*own == 2;
        a[N - 1] = 77, a[3 * M + 5] = 78;
        pid_t p2 = fork();
        if (!p2) {
            a[P + 9] = a[N - 1] + 1;
            _exit(munmap(a + M, 3 * M) || gone(a) || !gone(a + 2 * M));
        }
        ok = ok && ended(p2) && a[P + 9] == 78 && a[3 * M + 5] == 78;
        _exit(!ok);
    }
    CHECK(ended(pid) && a[N - 1] == 77 && a[3 * M + 5] == 78 && a[P + 9] == 78 && *own == 1);

    /* the parent gives back a part, cut out of a large page, moves another and protects a third: the child keeps what it had */
    int *go = mmap(NULL, P, RW, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    fill(a, 0, N);
    pid = fork();
    if (!pid) {
        while (!__atomic_load_n(go, __ATOMIC_ACQUIRE)) usleep(1000);
        int ok = is(a, N, 0);
        *(uint64_t *)(a + 4 * M) = 5;
        _exit(!ok);
    }
    CHECK(!munmap(a + 2 * M + 7 * P, M) && (b = mremap(a + 4 * M, 9 * P, 9 * P, MREMAP_MAYMOVE | MREMAP_FIXED, a + 2 * M + 7 * P)) == a + 2 * M + 7 * P);
    CHECK(!mprotect(a, M, PROT_READ) && !madvise(a, 2 * M, MADV_DONTNEED) && is(a, 2 * M, 0)); /* (shared memory is not given up by one of those that have it) */
    char *other = map(NULL, 8 * M, RW, 0); /* what was given back is not anybody else's yet */
    CHECK(other && memset(other, 0xee, 8 * M));
    __atomic_store_n(go, 1, __ATOMIC_RELEASE);
    CHECK(ended(pid) && *(uint64_t *)b == 5 && !munmap(other, 8 * M));
    CHECK(!munmap(a, N) && gone(a + P));

    /* without access at first; it is the same memory once it has some */
    CHECK((a = mmap(NULL, 2 * P, PROT_NONE, MAP_SHARED | MAP_ANONYMOUS, -1, 0)) != MAP_FAILED && gone(a));
    pid = fork();
    if (!pid) {
        if (!mprotect(a, 2 * P, RW)) a[P] = 9;
        _exit(0);
    }
    CHECK(ended(pid) && !mprotect(a, 2 * P, PROT_READ) && a[P] == 9 && !munmap(a, 2 * P));

    /* a child, which has it at another address, and its parent wake each other, by the system's own means (futex: 0 waits, 1 wakes) */
    int *turn = go, *at = (int *)map(NULL, P, PROT_NONE, 0);
    *turn = 0;
    pid = fork();
    for (int me = !pid, i = 0; i < 300; i++) {
        if (me && !i && (turn = mremap(turn, P, P, MREMAP_MAYMOVE | MREMAP_FIXED, at)) != at) _exit(1);
        for (int now; (now = __atomic_load_n(turn, __ATOMIC_SEQ_CST)) % 2 != me;) syscall(SYS_futex, turn, 0, now, NULL, NULL, 0);
        __atomic_fetch_add(turn, 1, __ATOMIC_SEQ_CST);
        syscall(SYS_futex, turn, 1, 1, NULL, NULL, 0);
    }
    if (!pid) _exit(0);
    CHECK(ended(pid) && *turn == 600 && !munmap(go, P) && !munmap(own, P) && !munmap(at, P));

    /* a lock, a condition and semaphores between processes, one of which has it all at another address; if the C library has such */
    struct {
        pthread_mutex_t m;
        pthread_cond_t c;
        sem_t ping, pong;
        long count, there;
    } *s = mmap(NULL, P, RW, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    pthread_mutexattr_t ma;
    pthread_condattr_t ca;
    CHECK(s != MAP_FAILED && !pthread_mutexattr_init(&ma));
    if (pthread_mutexattr_setpshared(&ma, PTHREAD_PROCESS_SHARED) == ENOTSUP) return;
    CHECK(!pthread_mutex_init(&s->m, &ma));
    CHECK(!pthread_condattr_init(&ca) && !pthread_condattr_setpshared(&ca, PTHREAD_PROCESS_SHARED) && !pthread_cond_init(&s->c, &ca));
    CHECK(!sem_init(&s->ping, 1, 0) && !sem_init(&s->pong, 1, 0));
    pid_t kids[KIDS];
    for (int k = 0; k < KIDS; k++)
        if (!(kids[k] = fork())) {
            if (k == 0) {
                char *at = map(NULL, P, PROT_NONE, 0);
                if (!at || (s = mremap(s, P, P, MREMAP_MAYMOVE | MREMAP_FIXED, at)) != (void *)at) _exit(1);
            }
            pthread_mutex_lock(&s->m);
            s->there++;
            pthread_cond_broadcast(&s->c);
            while (s->there < KIDS) pthread_cond_wait(&s->c, &s->m);
            pthread_mutex_unlock(&s->m);
            for (int i = 0; i < TIMES; i++) {
                pthread_mutex_lock(&s->m);
                long v = s->count;
                if (!(i % 64)) sched_yield();
                *(volatile long *)&s->count = v + 1;
                pthread_mutex_unlock(&s->m);
            }
            for (int i = 0; !k && i < 300; i++) sem_wait(&s->ping), sem_post(&s->pong);
            _exit(0);
        }
    for (int i = 0; i < 300; i++) sem_post(&s->ping), sem_wait(&s->pong);
    for (int k = 0; k < KIDS; k++) CHECK(ended(kids[k]));
    CHECK(s->count == (long)KIDS * TIMES && !munmap(s, P));
}

/* A file in memory, mapped shared: the file itself, for whoever has it mapped, reads it or writes it. */
static void files(void)
{
    enum { RW = PROT_READ | PROT_WRITE, N = 3 * M };
    int fd = (int)syscall(319, "ours", 1l /* closed by exec */), ro = -1;
    char *a, *b, *c, t[P];
    CHECK(fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC && !ftruncate(fd, N + 9));
    a = mmap(NULL, N + 2 * P, RW, MAP_SHARED, fd, 0);
    CHECK(a != MAP_FAILED && zero(a, N));
    fill(a, 0, N);
    a[N + 8] = 5;
    CHECK(pread(fd, t, P, 7 * P) == P && is(t, P, 7 * P) && pread(fd, t, P, N) == 9 && t[8] == 5);
    CHECK(pwrite(fd, "abc", 3, 5 * P + 100) == 3 && !memcmp(a + 5 * P + 100, "abc", 3));
    /* part of it, elsewhere, and only to be read; a copy; a child, which has it all */
    CHECK((b = mmap(NULL, 2 * P, PROT_READ, MAP_SHARED, fd, 5 * P)) != MAP_FAILED && !memcmp(b + 100, "abc", 3));
    CHECK((c = mmap(NULL, 2 * P, RW, MAP_PRIVATE, fd, 5 * P)) != MAP_FAILED && !memcmp(c + 100, "abc", 3));
    c[100] = 'x';
    pid_t pid = fork();
    if (!pid) {
        a[5 * P + 101] = 'B';
        _exit(b[101] != 'B' || c[101] != 'b' || pwrite(fd, "C", 1, 5 * P + 102) != 1);
    }
    CHECK(ended(pid) && !memcmp(b + 100, "aBC", 3) && !memcmp(c + 100, "xbc", 3));
    /* it stays while somebody has it mapped; what is cut off comes back as zeroes, and not to those who have the old pages */
    CHECK(!munmap(a, N + 2 * P) && !memcmp(b + 100, "aBC", 3) && pread(fd, t, 3, 5 * P + 100) == 3 && !memcmp(t, "aBC", 3));
    CHECK(!ftruncate(fd, P) && !ftruncate(fd, N) && (a = mmap(NULL, N, RW, MAP_SHARED, fd, 0)) != MAP_FAILED && zero(a + P, N - P) && !munmap(a, N));
    CHECK((a = map(NULL, 4 * P, PROT_NONE, 0)) && !munmap(a, 4 * P));
    CHECK(mmap(a, P, RW, MAP_SHARED | 0x100000 /* and nowhere else */, fd, 2 * P) == a && mmap(a, P, RW, MAP_SHARED | 0x100000, fd, 0) == MAP_FAILED && errno == EEXIST);
    CHECK(!close(fd) && zero(a, P) && (a[3] = 1) && !munmap(a, P) && !munmap(b, 2 * P) && !munmap(c, 2 * P));
    CHECK((int)syscall(319, "ours", 1l << 20) == -1 && errno == EINVAL && (int)syscall(319, 0l, 0l) == -1 && errno == EFAULT);
    /* what is there, says mincore (27) */
    unsigned char in[3] = {9, 9, 9};
    CHECK((a = map(NULL, 3 * P, RW, 0)) && memset(a, 1, 3 * P) && !syscall(27, a, 3 * P, in) && (in[0] & in[1] & in[2] & 1));
    CHECK(!munmap(a + P, P) && syscall(27, a, 3 * P, in) == -1 && errno == ENOMEM && !syscall(27, a + 2 * P, 1l, in) && syscall(27, a + 1, P, in) == -1 && errno == EINVAL);
    CHECK(syscall(27, a, P, 0l) == -1 && errno == EFAULT && !munmap(a, 3 * P));
    /* one with a name; to write to it, it has to be open for that */
    CHECK((fd = open("/tmp-shared", O_CREAT | O_RDWR, 0600)) >= 0 && write(fd, "0123456789", 10) == 10 && (ro = open("/tmp-shared", O_RDONLY)) >= 0);
    CHECK(mmap(NULL, P, RW, MAP_SHARED, ro, 0) == MAP_FAILED && errno == EACCES);
    CHECK((a = mmap(NULL, P, PROT_READ, MAP_SHARED, ro, 0)) != MAP_FAILED && (b = mmap(NULL, P, RW, MAP_SHARED, fd, 0)) != MAP_FAILED);
    CHECK((b[3] = 'x') && !memcmp(a, "012x456789", 11) && !unlink("/tmp-shared") && !close(fd) && !close(ro) && (b[4] = 'y') && a[4] == 'y');
    CHECK(!munmap(a, P) && !munmap(b, P));
}

/* Memory that a child has without what is in it (MADV_WIPEONFORK, 18; 19: with it again), and its own children as well. */
static void wiped(void)
{
    enum { RW = PROT_READ | PROT_WRITE, WIPE = 18, KEEP = 19 };
    char *a = map(NULL, 8 * P, RW, 0), *b, *c;
    int st;
    CHECK(a && (b = mmap(NULL, 2 * P, RW, MAP_SHARED | MAP_ANONYMOUS, -1, 0)) != MAP_FAILED && madvise(b, P, WIPE) == -1 && errno == EINVAL && !madvise(b, P, KEEP));
    for (int i = 0; i < 8; i++) a[i * P] = 1, a[i * P + P - 1] = 2;
    CHECK(!madvise(a + P, 4 * P, WIPE) && !madvise(a + 2 * P, P, KEEP) && !madvise(a + 6 * P, P, WIPE));
    CHECK(!munmap(a + 4 * P, P) && map(a + 4 * P, P, RW, MAP_FIXED) == a + 4 * P); /* (what comes in its place is not) */
    a[4 * P] = 1;
    CHECK((c = mremap(a + 6 * P, P, 2 * P, MREMAP_MAYMOVE)) != MAP_FAILED); /* it goes along */
    c[0] = c[P] = 5;
    pid_t p = fork();
    if (!p) {
        int bad = a[0] != 1 || a[P] || a[2 * P - 1] || a[2 * P] != 1 || a[3 * P] || a[4 * P] != 1 || a[5 * P] != 1 || c[0] || c[P];
        a[P] = 7, a[2 * P] = 7;
        if (!(p = fork())) _exit(a[P] || a[2 * P] != 7);
        waitpid(p, &st, 0);
        _exit(bad | st);
    }
    CHECK(waitpid(p, &st, 0) == p && st == 0 && a[P] == 1 && a[2 * P - 1] == 2 && c[0] == 5 && c[P] == 5);
    munmap(a, 6 * P), munmap(c, 2 * P), munmap(b, 2 * P);
}
static char *heap_end(char *to) { return (char *)syscall(12, to); } /* brk: the new end, or the old one (0: asks) */
static int unmapped(const char *p) { return msync((void *)p, P, MS_ASYNC) == -1 && errno == ENOMEM; }
/* What msync says of what is there and what is not; and memory that a child is not to have (MADV_DONTFORK, 10; 11: again to have). */
static void synced(void)
{
    enum { RW = PROT_READ | PROT_WRITE, NO = 10, YES = 11 };
    char *a = map(NULL, 8 * P, RW, 0), *b, *c, *top;
    static char data[3 * P];
    char stack[P], *mid = (char *)(((uintptr_t)data + P) & ~(P - 1));
    CHECK(a && !msync(a, 8 * P, MS_SYNC) && !msync(a, 1, MS_ASYNC) && !msync(a, 8 * P, MS_SYNC | MS_INVALIDATE) && !msync(a, 0, MS_SYNC) && !msync(a, 8 * P, 0));
    CHECK(msync(a + 1, P, MS_SYNC) == -1 && errno == EINVAL && msync(a, P, MS_SYNC | MS_ASYNC) == -1 && errno == EINVAL && msync(a, P, 8) == -1 && errno == EINVAL);
    CHECK(msync(a, ~0ul - P, MS_SYNC) == -1 && errno == ENOMEM);
    CHECK(!munmap(a + 3 * P, P) && msync(a, 8 * P, MS_SYNC) == -1 && errno == ENOMEM && !msync(a, 3 * P, MS_SYNC) && unmapped(a + 3 * P) && !msync(a + 4 * P, 4 * P, MS_SYNC));
    CHECK(!mprotect(a, P, PROT_NONE) && !msync(a, 3 * P, MS_SYNC) && !msync((void *)((uintptr_t)stack & ~(P - 1)), P, MS_SYNC) && !msync(mid, P, MS_SYNC));
    CHECK(!msync((void *)((uintptr_t)synced & ~(P - 1)), P, MS_SYNC)); /* (the program itself) */
    CHECK((b = map(NULL, P, PROT_NONE, 0)) && !msync(b, P, MS_SYNC) && !munmap(b, P) && unmapped(b) && !munmap(a, 8 * P));

    /* pages small and large, cut out of the middle of a large one; shared ones; the heap and the program's data; and one that has no access */
    CHECK((b = map(NULL, 10 * M, RW, 0)));
    a = (char *)(((uintptr_t)b + 2 * M - 1) & ~(2 * M - 1));
    fill(a, 0, 8 * M);
    CHECK(!madvise(a + 2 * M + 5 * P, 3 * P, NO) && !madvise(a + 5 * M, 2 * M + P, NO) && !madvise(a + 7 * M + 9 * P, P, NO));
    CHECK((c = mmap(NULL, 3 * P, RW, MAP_SHARED | MAP_ANONYMOUS, -1, 0)) != MAP_FAILED && !madvise(c + P, P, NO) && !madvise(mid, P, NO));
    CHECK((top = heap_end(0)));
    char *was = top;
    top += -(uintptr_t)top & (P - 1);
    CHECK(heap_end(top + 6 * P) == top + 6 * P && !madvise(top + P, 2 * P, NO) && !madvise(top + 4 * P, 2 * P, NO));
    CHECK(heap_end(top + 5 * P) == top + 5 * P && heap_end(top + 6 * P) == top + 6 * P); /* (the last page is a new one) */
    top[0] = top[3 * P] = top[5 * P] = 1, c[0] = c[2 * P] = 2, mid[0] = 3;
    pid_t pid = fork();
    if (!pid) {
        int bad = 0;
#define MUST(x) (bad || (x) ? 0 : (bad = __LINE__))
        MUST(is(a, 2 * M + 5 * P, 0) && unmapped(a + 2 * M + 5 * P) && unmapped(a + 2 * M + 7 * P) && is(a + 2 * M + 8 * P, 3 * M - 8 * P, 2 * M + 8 * P));
        MUST(unmapped(a + 5 * M) && unmapped(a + 6 * M) && unmapped(a + 7 * M) && is(a + 7 * M + P, 8 * P, 7 * M + P) && unmapped(a + 7 * M + 9 * P) && is(a + 7 * M + 10 * P, M - 10 * P, 7 * M + 10 * P));
        MUST(gone(a + 2 * M + 6 * P) && gone(a + 6 * M) && !gone(a + 2 * M + 8 * P));
        MUST(c[0] == 2 && c[2 * P] == 2 && unmapped(c + P) && unmapped(mid));
        MUST(top[0] == 1 && unmapped(top + P) && unmapped(top + 2 * P) && top[3 * P] == 1 && unmapped(top + 4 * P) && top[5 * P] == 1);
        /* the room is free for others, and what the child maps there its own child has */
        char *n = mmap(a + 5 * M, 2 * M, RW, MAP_PRIVATE | MAP_ANONYMOUS | 0x100000 /* and nowhere else */, -1, 0);
        MUST(n == a + 5 * M && zero(n, 2 * M) && !gone(n));
        if (bad) printf("memory: FAILED in a child (line %d, errno %d)\n", bad, errno), fflush(stdout);
        _exit(!!bad);
    }
    CHECK(ended(pid) && is(a, 8 * M, 0) && mid[0] == 3);
    /* given back to children: part of it, then all */
    CHECK(!madvise(a + 5 * M + P, M, YES) && gone(a + 5 * M) && !gone(a + 5 * M + P) && !gone(a + 6 * M) && gone(a + 6 * M + P));
    CHECK(!madvise(a, 8 * M, YES) && !madvise(mid, P, YES) && !madvise(c, 3 * P, YES) && heap_end(was) == was);
    pid = fork();
    if (!pid) _exit(!is(a, 8 * M, 0) || mid[0] != 3 || msync(c, 3 * P, MS_SYNC));
    CHECK(ended(pid));
    /* what is mapped anew is a child's; what is moved or grows stays as it was, and a range that is partly so cannot be moved */
    CHECK(!madvise(a, 4 * P, NO) && !munmap(a + P, P) && mmap(a + P, P, RW, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == a + P && gone(a) && !gone(a + P) && gone(a + 2 * P));
    CHECK(mremap(a, 3 * P, 4 * P, MREMAP_MAYMOVE | MREMAP_FIXED, a + 4 * M) == MAP_FAILED && errno == EFAULT);
    CHECK(mremap(a + 2 * P, 2 * P, 3 * P, MREMAP_MAYMOVE | MREMAP_FIXED, a + 4 * M) == a + 4 * M && gone(a + 4 * M) && gone(a + 4 * M + 2 * P) && !gone(a + 4 * M + 3 * P));
    CHECK(mmap(a + 2 * P, 2 * P, RW, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == a + 2 * P && !gone(a + 2 * P) && !gone(a + 3 * P));
    CHECK(!munmap(a + 4 * M + 3 * P, P) && mremap(a + 4 * M, 3 * P, 4 * P, 0) == a + 4 * M && gone(a + 4 * M + 3 * P) && mremap(a + 4 * M, 4 * P, 2 * P, 0) == a + 4 * M && gone(a + 4 * M + P));
    CHECK(mmap(a + 4 * M + 2 * P, 2 * P, RW, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == a + 4 * M + 2 * P && !gone(a + 4 * M + 2 * P));
    /* holes: the rest is done, and it is said; and what is refused */
    CHECK(!munmap(a + 9 * P, 2 * P) && madvise(a + 8 * P, 5 * P, NO) == -1 && errno == ENOMEM && gone(a + 8 * P) && gone(a + 11 * P) && gone(a + 12 * P) && !gone(a + 13 * P));
    CHECK(!munmap(a + 20 * P, 4 * P) && mmap(a + 22 * P, P, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == a + 22 * P); /* (behind a hole, without access) */
    CHECK(madvise(a + 19 * P, 6 * P, NO) == -1 && errno == ENOMEM && !mprotect(a + 22 * P, P, RW) && !(a[22 * P] = 0) && gone(a + 19 * P) && gone(a + 22 * P) && gone(a + 24 * P));
    CHECK(madvise(a + 1, P, NO) == -1 && errno == EINVAL && !madvise(a, 0, NO) && !munmap(b, 10 * M) && !munmap(c, 3 * P));
}

static size_t resident(char *p, size_t n) /* pages */
{
    static unsigned char in[256 * 64];
    size_t k = 0;
    if (syscall(27, p, n, in)) return ~0ul;
    for (size_t i = 0; i < n / P; i++) k += in[i] & 1;
    return k;
}
static long unused(void) /* KiB */
{
    long all, left = 0;
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f || fscanf(f, "MemTotal: %ld kB MemFree: %ld kB", &all, &left) != 2) left = 0;
    if (f) fclose(f);
    return left;
}
#include "library.h"
static char *arena;
static pthread_barrier_t gate;
static void *toucher(void *arg) /* all of them the same pages at the same time, each its own word */
{
    long me = (long)arg;
    for (int round = 0; round < 20; round++) {
        pthread_barrier_wait(&gate);
        for (size_t i = 0; i < 4 * M; i += P) ((volatile long *)(arena + (me % 2 ? 4 * M - P - i : i)))[me] += me + 1;
        pthread_barrier_wait(&gate);
        pthread_barrier_wait(&gate);
    }
    return NULL;
}
/* Memory is there when it is touched, by the program or by the system for it, and not before. */
static void promised(void)
{
    enum { RW = PROT_READ | PROT_WRITE };
    char *a = map(NULL, 64 * M, RW, 0), *b, t[64];
    int fd[2], st;
    CHECK(a && !resident(a, 64 * M) && !a[33 * M] && resident(a, 64 * M) > 0 && resident(a, 64 * M) <= 16);
    fill(a, 0, 8 * M);
    CHECK(resident(a, 8 * M) == 8 * M / P && resident(a + 8 * M, 24 * M) <= 512 && is(a, 8 * M, 0) && zero(a + 8 * M, M));
    for (size_t i = 0; i < 4 * M; i += P) *(uint64_t *)(a + 48 * M - P - i) = i; /* downwards, as a stack does */
    CHECK(resident(a + 44 * M, 4 * M) == 4 * M / P && *(uint64_t *)(a + 44 * M) == 4 * M - P);

    /* given back: part of a large page, small ones, all; there is as much memory as before */
    long before = unused();
    CHECK(!madvise(a + M, 3 * P, MADV_DONTNEED) && zero(a + M, 3 * P) && is(a, M, 0) && is(a + M + 3 * P, 7 * M - 3 * P, M + 3 * P));
    CHECK(!madvise(a, 64 * M, MADV_DONTNEED) && !resident(a, 64 * M) && unused() >= before + 11 * 1024 && zero(a, 3 * M));
    CHECK(!munmap(a, 64 * M));

    /* far more than there is; parts of it change what they may be used for, move, and go */
    CHECK(mmap(NULL, 1ul << 45, RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == MAP_FAILED && errno == ENOMEM);
    size_t big = 1ul << 40;
    before = unused();
    CHECK((a = map(NULL, big, RW, MAP_NORESERVE)) && (a[0] = 1) && (a[big - 1] = 2) && (a[big / 2 + 5 * P] = 3) && unused() > before - 1024);
    CHECK(!mprotect(a + big / 4, P, PROT_READ) && !a[big / 4] && gone(a + big / 4) == 0 && !mprotect(a + big / 4 + P, P, PROT_NONE) && gone(a + big / 4 + P));
    pid_t pid = fork();
    if (!pid) a[big / 4] = 1, _exit(0);
    CHECK(waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV);
    CHECK((b = mremap(a + big / 2 + P, 3 * M, 5 * M, MREMAP_MAYMOVE)) != MAP_FAILED && b[4 * P] == 3 && zero(b + 5 * P, 4 * M) && gone(a + big / 2 + P) && !gone(a + big / 2));
    pid = fork();
    if (!pid) _exit(a[0] != 1 || a[big - 1] != 2 || b[4 * P] != 3 || a[big / 8] || !(a[big / 8] = 7) || munmap(a, big));
    CHECK(ended(pid) && !a[big / 8] && !munmap(a, big) && gone(a) && gone(a + big - 1) && b[4 * P] == 3 && !munmap(b, 5 * M));

    /* the system touches it first: reads into it, writes from it, waits on it */
    CHECK((a = map(NULL, 4 * M, RW, 0)) && !pipe(fd) && write(fd[1], a + M, 64) == 64 && write(fd[1], "abcd", 4) == 4);
    CHECK(read(fd[0], t, 64) == 64 && zero(t, 64) && read(fd[0], a + 2 * M - 2, 4) == 4 && !memcmp(a + 2 * M - 2, "abcd", 4));
    struct timespec soon = {0, 1000000};
    CHECK(syscall(SYS_futex, a + 3 * M, 0, 1, &soon, NULL, 0) == -1 && errno == EAGAIN && syscall(SYS_futex, a + 3 * M + P, 0, 0, &soon, NULL, 0) == -1 && errno == ETIMEDOUT);
    CHECK(!mprotect(a, M, PROT_READ) && write(fd[1], "x", 1) == 1 && read(fd[0], a + 9 * P, 1) == -1 && errno == EFAULT && !a[9 * P] && !munmap(a, 4 * M) && !close(fd[0]) && !close(fd[1]));

    /* at once, for who wants it so (149 to 152: mlock, munlock, mlockall, munlockall) */
    CHECK((a = map(NULL, 3 * M, RW, MAP_POPULATE)) && resident(a, 3 * M) == 3 * M / P && !munmap(a, 3 * M));
    CHECK((a = map(NULL, 3 * M, RW, 0)) && !syscall(149, a + P + 1, M) && resident(a, 3 * M) == M / P + 1 && !syscall(150, a + P, M) && !madvise(a, 3 * M, 23 /* POPULATE_WRITE */) && resident(a, 3 * M) == 3 * M / P);
    CHECK(!munmap(a + M, P) && syscall(149, a, 2 * M) == -1 && errno == ENOMEM && !munmap(a, 3 * M));
    CHECK(!syscall(151, 2 /* what is to come */) && (a = map(NULL, 3 * M, RW, 0)) && resident(a, 3 * M) == 3 * M / P && !syscall(152) && !munmap(a, 3 * M));

    /* threads that touch the same at the same time, while it is given back, moved about and copied by fork */
    enum { N = 4 };
    pthread_t th[N];
    char *room = map(NULL, 12 * M, PROT_NONE, 0), *to = (char *)(((uintptr_t)room + 2 * M - 1) & ~(2 * M - 1));
    CHECK((arena = map(NULL, 4 * M, RW, 0)) && !pthread_barrier_init(&gate, NULL, N + 1));
    for (long i = 0; i < N; i++) pthread_create(&th[i], NULL, toucher, (void *)i);
    for (int round = 0, bad = 0; round < 20; round++) {
        pthread_barrier_wait(&gate);
        pid = round % 4 ? 0 : fork(); /* (while they are at it) */
        if (!pid && !(round % 4)) {
            for (size_t i = 0; i < 4 * M; i += P)
                for (long k = 0; k < N; k++) bad |= ((long *)(arena + i))[k] != 0 && ((long *)(arena + i))[k] != k + 1;
            _exit(bad);
        }
        pthread_barrier_wait(&gate);
        for (size_t i = 0; i < 4 * M; i += P)
            for (long k = 0; k < N; k++) bad |= ((long *)(arena + i))[k] != k + 1;
        CHECK(!bad && (!pid || ended(pid)));
        if (round % 3 == 1) {
            char *next = to + (round % 2 ? 0 : 4 * M + P);
            if (next != arena) CHECK((arena = mremap(arena, 4 * M, 4 * M, MREMAP_MAYMOVE | MREMAP_FIXED, next)) == next);
        }
        CHECK(!madvise(arena, 4 * M, MADV_DONTNEED) && !resident(arena, 4 * M));
        pthread_barrier_wait(&gate);
    }
    for (int i = 0; i < N; i++) pthread_join(th[i], NULL);
    CHECK(!munmap(room, 12 * M));
    munmap(arena, 4 * M);
}

int main(int argc, char **argv)
{
    enum { RW = PROT_READ | PROT_WRITE };
    if (argc > 1 && !strcmp(argv[1], "hog")) { /* more than there is: this process ends, no other */
        int st;
        pid_t pid = fork();
        if (!pid)
            for (char *p; (p = map(NULL, 1024 * M, RW, MAP_NORESERVE));) memset(p, 1, 1024 * M);
        CHECK(waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL && unused() > 64 * 1024);
        printf("memory: hog %s\n", failed ? "FAILED" : "ok");
        return failed;
    }
    promised();
    synced();
    wiped(); /* (first: where small pages have been, there are no large ones) */
    /* room of our own, in which everything is where we say */
    char *room = map(NULL, 64 * M, PROT_NONE, MAP_NORESERVE), *big = (char *)(((uintptr_t)room + 2 * M - 1) & ~(2 * M - 1)), *a, *b;
    CHECK(room);

    /* in place: shorter, longer again (what comes back is new), and longer than there is room */
    CHECK((a = map(big, 8 * P, RW, MAP_FIXED)) == big && !munmap(big + 8 * P, 16 * P));
    fill(a, 0, 8 * P);
    CHECK(mremap(a, 8 * P, 3 * P, 0) == a && is(a, 3 * P, 0) && gone(a + 3 * P));
    CHECK(mremap(a, 3 * P, 10 * P, 0) == a && is(a, 3 * P, 0) && zero(a + 3 * P, 7 * P));
    CHECK(mremap(a, 10 * P, 10 * P, 0) == a);
    CHECK(mremap(a, 10 * P, 40 * P, 0) == MAP_FAILED && errno == ENOMEM && is(a, 3 * P, 0));
    fill(a, 0, 10 * P);
    CHECK((b = mremap(a, 10 * P, 40 * P, MREMAP_MAYMOVE)) != MAP_FAILED && b != a && is(b, 10 * P, 0) && zero(b + 10 * P, 30 * P) && gone(a) && gone(a + 9 * P));
    fill(b, 0, 40 * P);

    /* to a place of our choosing, over what is there; and a part of a mapping by itself */
    CHECK(map(big + 4 * M, 40 * P, RW, MAP_FIXED) && (big[4 * M] = 1));
    CHECK(mremap(b, 40 * P, 20 * P, MREMAP_MAYMOVE | MREMAP_FIXED, big + 4 * M) == big + 4 * M && is(big + 4 * M, 20 * P, 0) && gone(b) && gone(b + 30 * P));
    a = big + 4 * M;
    CHECK(mremap(a + 5 * P, 5 * P, 5 * P, MREMAP_MAYMOVE | MREMAP_FIXED, big) == big && is(big, 5 * P, 5 * P) && gone(a + 5 * P) && gone(a + 9 * P) &&
          is(a, 5 * P, 0) && is(a + 10 * P, 10 * P, 10 * P));

    /* large pages: to an address that they fit, to one that they do not, cut in the middle, and back */
    CHECK((a = map(big + 8 * M, 6 * M, RW, MAP_FIXED)));
    fill(a, 0, 6 * M);
    CHECK((b = mremap(a, 6 * M, 6 * M, MREMAP_MAYMOVE | MREMAP_FIXED, big + 16 * M)) == big + 16 * M && is(b, 6 * M, 0) && gone(a) && gone(a + 5 * M));
    CHECK((a = mremap(b, 6 * M, 6 * M, MREMAP_MAYMOVE | MREMAP_FIXED, big + 24 * M + 3 * P)) == big + 24 * M + 3 * P && is(a, 6 * M, 0) && gone(b + 3 * M));
    CHECK((b = mremap(a, 6 * M, 7 * M, MREMAP_MAYMOVE | MREMAP_FIXED, big + 32 * M)) == big + 32 * M && is(b, 6 * M, 0) && zero(b + 6 * M, M));
    CHECK((a = map(big + 40 * M, 4 * M, RW, MAP_FIXED)));
    fill(a, 0, 4 * M);
    CHECK((b = mremap(a + M, 2 * M, 2 * M, MREMAP_MAYMOVE | MREMAP_FIXED, big + 48 * M + P)) == big + 48 * M + P && is(b, 2 * M, M) && is(a, M, 0) &&
          is(a + 3 * M, M, 3 * M) && gone(a + M) && gone(a + 3 * M - P));

    /* what may not be written stays so, also where it grew; what fork copies is the moved one */
    CHECK((a = map(NULL, 2 * P, RW, 0)));
    fill(a, 0, 2 * P);
    CHECK(!mprotect(a, 2 * P, PROT_READ) && (a = mremap(a, 2 * P, 300 * P, MREMAP_MAYMOVE)) != MAP_FAILED && is(a, 2 * P, 0) && zero(a + 2 * P, 298 * P));
    int st;
    pid_t pid = fork();
    if (!pid) {
        if (is(a, 2 * P, 0)) a[200 * P] = 1;
        _exit(0);
    }
    CHECK(waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV && !munmap(a, 300 * P));

    /* refused */
    CHECK((a = map(NULL, 4 * P, RW, 0)));
    CHECK(mremap(a + 1, P, 2 * P, MREMAP_MAYMOVE) == MAP_FAILED && errno == EINVAL);
    CHECK(mremap(a, P, 0, MREMAP_MAYMOVE) == MAP_FAILED && errno == EINVAL);
    CHECK(mremap(a, P, P, MREMAP_FIXED, a + 2 * P) == MAP_FAILED && errno == EINVAL);
    CHECK(mremap(a, 2 * P, 2 * P, MREMAP_MAYMOVE | MREMAP_FIXED, a + P) == MAP_FAILED && errno == EINVAL);
    CHECK(mremap(big + 60 * M + 1, P, P, 0) == MAP_FAILED && errno == EINVAL);
    CHECK(!munmap(room, 64 * M) && mremap(big + 8 * M, P, 2 * P, MREMAP_MAYMOVE) == MAP_FAILED && errno == EFAULT);

    /* the C library's: a block that grows from a page to 48 MiB and shrinks again, with another beside it */
    size_t n = 64 * P;
    char *r = malloc(n), *other = malloc(n);
    CHECK(r && other);
    fill(r, 0, n), fill(other, 0, n);
    for (; n < 48 * M; n = n * 3 / 2 & ~(P - 1)) {
        size_t more = n * 3 / 2 & ~(P - 1);
        CHECK((r = realloc(r, more)) && is(r, n, 0));
        fill(r, n, more);
    }
    CHECK(is(r, n, 0) && (r = realloc(r, 40 * P)) && is(r, 40 * P, 0) && is(other, 64 * P, 0));
    free(r), free(other);

    alarm(60); /* (whoever waits for ever has failed) */
    forked(), library("/library"), shared();
    files();

    if (!failed) printf("memory: ok\n");
    return failed ? 1 : 0;
}
