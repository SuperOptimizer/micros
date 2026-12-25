/* Threads, as a C program has them: pthreads from the C library, which makes them with clone and builds its locks on
   futexes. Mutexes under contention, condition variables, a barrier, a semaphore with a time limit, thread-local
   storage, a signal to one thread, memory whose protection one thread changes under another, fork and exec and exit
   from a process with threads running. Says "threads: ok" and exits with 0, or says which check failed. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failed;
#define CHECK(x) ((x) ? (void)0 : (void)(failed++, printf("threads: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno)))
enum { N = 8, ROUNDS = 20000, ITEMS = 2000 };

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static long counter;
static __thread long mine; /* each thread's own */
static atomic_ulong cpus_seen;
static void *count(void *arg)
{
    int cpu = sched_getcpu();
    if (cpu >= 0 && cpu < 64) atomic_fetch_or(&cpus_seen, 1ul << cpu);
    for (int i = 0; i < ROUNDS; i++) {
        pthread_mutex_lock(&mu);
        counter++;
        pthread_mutex_unlock(&mu);
        mine += (long)arg;
    }
    return (void *)mine;
}

/* a queue of one: the producer waits while it is full, the consumer while it is empty */
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static int slot, full;
static void *produce(void *)
{
    for (int i = 1; i <= ITEMS; i++) {
        pthread_mutex_lock(&mu);
        while (full) pthread_cond_wait(&cv, &mu);
        slot = i, full = 1;
        pthread_cond_broadcast(&cv);
        pthread_mutex_unlock(&mu);
    }
    return NULL;
}
static void *consume(void *)
{
    long sum = 0;
    for (int i = 1; i <= ITEMS; i++) {
        pthread_mutex_lock(&mu);
        while (!full) pthread_cond_wait(&cv, &mu);
        sum += slot, full = 0;
        pthread_cond_broadcast(&cv);
        pthread_mutex_unlock(&mu);
    }
    return (void *)sum;
}

static pthread_barrier_t barrier;
static atomic_int through;
static void *meet(void *)
{
    int r = pthread_barrier_wait(&barrier);
    atomic_fetch_add(&through, 1);
    return (void *)(long)(r == PTHREAD_BARRIER_SERIAL_THREAD);
}

static sem_t sem;
static void *post_later(void *)
{
    usleep(30000);
    sem_post(&sem);
    return NULL;
}

static atomic_int got_usr1;
static pthread_t usr1_in;
static void on_usr1(int) { usr1_in = pthread_self(), atomic_store(&got_usr1, 1); }
static void *wait_usr1(void *)
{
    while (!atomic_load(&got_usr1)) usleep(1000);
    return NULL;
}

/* one thread writes to a page over and over; another takes the page's write permission away */
static volatile char *page;
static atomic_int writing, write_faulted;
static __thread sigjmp_buf out;
static void on_segv(int, siginfo_t *si, void *)
{
    if ((char *)si->si_addr == page) atomic_store(&write_faulted, 1);
    siglongjmp(out, 1);
}
static void *writer(void *)
{
    if (!sigsetjmp(out, 1))
        for (;;) {
            page[0]++;
            atomic_store(&writing, 1);
        }
    return NULL;
}

static volatile int forever = 1;
static void *spin(void *)
{
    for (volatile unsigned long i = 0; forever; i++) {}
    return NULL;
}
static void *nap(void *)
{
    while (forever) pause();
    return NULL;
}
static void *do_exec(void *)
{
    char *args[] = {"procs", "child", "exit", "9", NULL}, *env[] = {NULL};
    usleep(10000);
    execve("/bin/procs", args, env);
    _exit(1);
}
static void *nothing(void *arg) { return arg; }

/* ---- who runs where, and for how long ---- */

static double clock_ms(clockid_t c)
{
    struct timespec t;
    clock_gettime(c, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}
/* Processes that want a processor each, started where the ones that go round the processors by turns all start on the same: they
   must not have to share it while the others have nothing to do. */
static void spread(void)
{
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    int keep = (int)(ncpu < 4 ? ncpu : 4), go[2], st;
    if (keep < 2) return;
    CHECK(!pipe(go));
    for (int i = 0; i < keep * ncpu; i++) {
        pid_t pid = fork();
        CHECK(pid >= 0);
        if (pid) continue;
        char c;
        close(go[1]);
        if (read(go[0], &c, 1) || i % ncpu) _exit(0); /* all at once, when everyone is there */
        while (clock_ms(CLOCK_PROCESS_CPUTIME_ID) < 200) {}
        _exit(0);
    }
    close(go[0]);
    double t = clock_ms(CLOCK_MONOTONIC);
    close(go[1]);
    while (wait(&st) > 0) CHECK(!st);
    t = clock_ms(CLOCK_MONOTONIC) - t;
    CHECK(t < 200 * keep * .75);
    if (failed) printf("threads: %d times 200 ms on %ld processors took %.0f ms\n", keep, ncpu, t);
}
/* What a thread has in its registers is there again after every sleep and every turn, on whichever processor. The number is a new
   one each time: an old one is from the last time it was there. */
static atomic_int moves;
static void *carry(void *arg)
{
    long id = (long)arg, bad = 0;
    int was = sched_getcpu();
    for (long i = 1; i <= 300; i++) {
        long v = id << 32 | i, a, b;
        struct timespec ts = {0, (id * 7 + i) % 5 * 20000};
#ifdef __aarch64__
        register long r __asm__("x0") = (long)&ts, x1 __asm__("x1") = 0, x8 __asm__("x8") = SYS_nanosleep;
        __asm__ volatile("fmov d3, %3\n fmov d14, %3\n svc #0\n mov x9, %4\n1: subs x9, x9, #1\n b.ne 1b\n fmov %1, d3\n fmov %2, d14"
                         : "+r"(r), "=&r"(a), "=&r"(b) : "r"(v), "r"(2000 + (id + i) % 7 * 20000), "r"(x1), "r"(x8) : "x9", "v3", "v14", "cc", "memory");
#else
        long r = 35; /* nanosleep */
        __asm__ volatile("movq %3, %%xmm3\n movq %3, %%xmm14\n syscall\n mov %4, %%rcx\n1: dec %%rcx\n jnz 1b\n movq %%xmm3, %1\n movq %%xmm14, %2"
                         : "+a"(r), "=&r"(a), "=&r"(b) : "r"(v), "r"(2000 + (id + i) % 7 * 20000), "D"(&ts), "S"(0L) : "rcx", "r11", "xmm3", "xmm14", "memory");
#endif
        bad += a != v || b != v || r;
        int now = sched_getcpu();
        if (now != was) moves++;
        was = now;
    }
    return (void *)bad;
}
/* Niceness is each thread's own, handed on to what it starts. */
static void *nicer(void *)
{
    CHECK(!setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 10) && getpriority(PRIO_PROCESS, 0) == 10);
    return NULL;
}
static void turns(void)
{
    enum { MANY = 12 };
    pthread_t t[MANY];
    int st;
    for (long i = 0; i < MANY; i++) CHECK(!pthread_create(&t[i], NULL, carry, (void *)(i + 1)));
    for (long i = 0; i < MANY; i++) {
        void *bad;
        CHECK(!pthread_join(t[i], &bad) && !bad);
    }
    CHECK(!pthread_create(&t[0], NULL, nicer, NULL) && !pthread_join(t[0], NULL));
    CHECK(!getpriority(PRIO_PROCESS, 0));
    pid_t pid = fork();
    if (!pid) {
        CHECK(!setpriority(PRIO_PROCESS, 0, 100) && getpriority(PRIO_PROCESS, 0) == 19);
        if (!fork()) _exit(getpriority(PRIO_PROCESS, 0) != 19 || getpriority(PRIO_PROCESS, getppid()) != 19);
        CHECK(wait(&st) > 0 && !st);
        _exit(failed);
    }
    CHECK(waitpid(pid, &st, 0) == pid && !st);
    errno = 0;
    CHECK(getpriority(PRIO_PROCESS, 0x3ffffff0) == -1 && errno == ESRCH);
    errno = 0;
    CHECK(getpriority(7, 0) == -1 && errno == EINVAL);
}

#ifdef __GLIBC__
static void *read_on(void *fd)
{
    char c;
    return read(*(int *)fd, &c, 1) == 1 ? fd : NULL;
}
#endif
/* Which processors a thread may run on: it is there when the call returns, or soon, if it is about another; what it makes is, too. */
static long only(int tid, unsigned long mask) { return syscall(203, tid, sizeof mask, &mask); }
static unsigned on(void)
{
    unsigned c = 0;
    syscall(309, &c, 0, 0); /* getcpu */
    return c;
}
static atomic_int its_tid, its_cpu, enough;
static void *going(void *how) /* 0: it never sleeps; 1: it always does, by the clock */
{
    its_tid = (int)syscall(186);
    while (!enough) {
        its_cpu = (int)on();
        if (how) usleep(500);
    }
    return NULL;
}
static void *there(void *cpu) /* it began where who made it may be, and stays */
{
    for (int i = 0; i < 2000; i++) {
        if (on() != (unsigned)(long)cpu) return (void *)1;
        if (i % 100 == 0) usleep(100);
        if (i % 50 == 0) sched_yield();
    }
    return NULL;
}
static void bound(void)
{
    unsigned long all[16] = {0}, now[16] = {0};
    long n = syscall(204, 0, sizeof all, all);
    CHECK(n >= 8 && n % 8 == 0 && all[0] && syscall(204, 0, 4, now) == -1 && errno == EINVAL && syscall(204, 0, 9, now) == -1 && errno == EINVAL);
    CHECK(only(0, 0) == -1 && errno == EINVAL && only(0x7ffffff0, all[0]) == -1 && errno == ESRCH);
    pthread_t t[8];
    void *r;
    for (int i = 0; i < 64; i++) {
        if (!(all[0] >> i & 1)) continue;
        CHECK(!only(0, 1ul << i) && on() == (unsigned)i && syscall(204, 0, sizeof now, now) == n && now[0] == 1ul << i);
        for (int k = 0; k < 4; k++) CHECK(!pthread_create(&t[k], NULL, there, (void *)(long)i));
        for (int k = 0; k < 4; k++) CHECK(!pthread_join(t[k], &r) && !r);
        int st;
        pid_t p = fork();
        if (!p) _exit(on() != (unsigned)i || there((void *)(long)i) != NULL);
        CHECK(waitpid(p, &st, 0) == p && st == 0);
    }
    CHECK(!only(0, all[0]) && syscall(204, 0, sizeof now, now) == n && now[0] == all[0]);
    /* another, that runs or that sleeps, is sent about */
    for (long how = 0; how < 2; how++) {
        its_tid = 0, enough = 0;
        CHECK(!pthread_create(&t[0], NULL, going, (void *)how));
        while (!its_tid) usleep(100);
        for (int i = 0; i < 200; i++) {
            int c = i % 64;
            if (!(all[0] >> c & 1)) continue;
            CHECK(!only(its_tid, 1ul << c));
            int tries = 0;
            do usleep(1000);
            while (its_cpu != c && ++tries < 2000);
            CHECK(its_cpu == c);
        }
        enough = 1;
        CHECK(!pthread_join(t[0], NULL));
    }
    /* more that want to run than the two they may be on, and one of them is given back in the middle of it */
    unsigned long two = all[0] & -all[0];
    two |= (all[0] & ~two) & -(all[0] & ~two);
    enough = 0;
    for (int k = 0; k < 8; k++) CHECK(!only(0, two) && !pthread_create(&t[k], NULL, going, (void *)(long)(k & 1)));
    for (int i = 0; i < 100; i++) CHECK(two >> on() & 1), usleep(200);
    CHECK(!only(0, two & -two)), usleep(1000), CHECK(!only(0, all[0]));
    enough = 1;
    for (int k = 0; k < 8; k++) CHECK(!pthread_join(t[k], NULL));
}

int main(void)
{
    pthread_t t[N], a, b;
    void *ret;
    int st;
    pid_t pid;

    /* a counter under one lock, from N threads at once */
    for (long i = 0; i < N; i++) CHECK(!pthread_create(&t[i], NULL, count, (void *)(i + 1)));
    for (long i = 0; i < N; i++) CHECK(!pthread_join(t[i], &ret) && (long)ret == (i + 1) * ROUNDS);
    CHECK(counter == (long)N * ROUNDS && mine == 0);
    spread();
    turns();

    CHECK(!pthread_create(&a, NULL, produce, NULL) && !pthread_create(&b, NULL, consume, NULL));
    CHECK(!pthread_join(a, NULL) && !pthread_join(b, &ret) && (long)ret == (long)ITEMS * (ITEMS + 1) / 2);

    long serial = 0;
    CHECK(!pthread_barrier_init(&barrier, NULL, N));
    for (int i = 0; i < N; i++) CHECK(!pthread_create(&t[i], NULL, meet, NULL));
    for (int i = 0; i < N; i++) CHECK(!pthread_join(t[i], &ret)), serial += (long)ret;
    CHECK(serial == 1 && through == N);

    /* a semaphore nobody posts, for 30 ms; then one that is posted meanwhile */
    struct timespec ts, t0, t1;
    CHECK(!sem_init(&sem, 0, 0));
    clock_gettime(CLOCK_REALTIME, &ts), t0 = ts;
    ts.tv_nsec += 30000000, ts.tv_sec += ts.tv_nsec / 1000000000, ts.tv_nsec %= 1000000000;
    CHECK(sem_timedwait(&sem, &ts) == -1 && errno == ETIMEDOUT);
    clock_gettime(CLOCK_REALTIME, &t1);
    CHECK((t1.tv_sec - t0.tv_sec) * 1000000000 + t1.tv_nsec - t0.tv_nsec >= 30000000);
    CHECK(!pthread_create(&a, NULL, post_later, NULL));
    ts = t1, ts.tv_sec += 10;
    CHECK(!sem_timedwait(&sem, &ts) && !pthread_join(a, NULL));

    /* a signal for one thread is handled in that thread */
    CHECK(signal(SIGUSR1, on_usr1) != SIG_ERR);
    CHECK(!pthread_create(&a, NULL, wait_usr1, NULL));
#ifndef __GLIBC__
    usleep(50000); /* mcc's library: a thread does not know its own name in a handler that runs before it has begun */
#endif
    CHECK(!pthread_kill(a, SIGUSR1));
    CHECK(!pthread_join(a, NULL) && pthread_equal(usr1_in, a));

    /* a page made read-only is read-only at once for the thread that is writing to it, wherever that runs */
    struct sigaction sa = {.sa_sigaction = on_segv, .sa_flags = SA_SIGINFO};
    CHECK(!sigaction(SIGSEGV, &sa, NULL));
    page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(page != MAP_FAILED && !pthread_create(&a, NULL, writer, NULL));
    while (!atomic_load(&writing)) usleep(1000);
    CHECK(!mprotect((void *)page, 4096, PROT_READ));
    CHECK(!pthread_join(a, NULL) && write_faulted);
    char seen = page[0];
    usleep(5000);
    CHECK(page[0] == seen && !munmap((void *)page, 4096));
    signal(SIGSEGV, SIG_DFL);

    /* many short threads, one after another: nothing of them stays */
    for (long i = 0; i < 200; i++) CHECK(!pthread_create(&a, NULL, nothing, (void *)i) && !pthread_join(a, &ret) && (long)ret == i);

    /* a fork from here is one thread in a copy of everything */
    CHECK(!pthread_create(&a, NULL, nap, NULL));
    if (!(pid = fork())) {
        pthread_mutex_lock(&mu), counter = 5, pthread_mutex_unlock(&mu);
        _exit(counter == 5 ? 21 : 1);
    }
    CHECK(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 21);

#ifdef __GLIBC__ /* (mcc's C library cannot, on Linux either) */
    /* one that waits in a call, for ever, can be cancelled */
    int never[2];
    CHECK(!pipe(never) && !pthread_create(&a, NULL, read_on, &never[0]));
    usleep(10000);
    CHECK(!pthread_cancel(a) && !pthread_join(a, &ret) && ret == PTHREAD_CANCELED);
    close(never[0]), close(never[1]);
#endif

    bound();

    /* a process ends with all its threads, whatever they are doing; and an exec by one of them replaces them all */
    if (!(pid = fork())) {
        for (int i = 0; i < 3; i++) pthread_create(&t[i], NULL, i ? spin : nap, NULL);
        usleep(10000);
        exit(5);
    }
    CHECK(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 5);
    if (!(pid = fork())) {
        for (int i = 0; i < 3; i++) pthread_create(&t[i], NULL, i == 2 ? do_exec : i ? spin : nap, NULL);
        for (;;) pause();
    }
    CHECK(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 9);
    if (!(pid = fork())) { /* killed from outside while they run */
        for (int i = 0; i < 3; i++) pthread_create(&t[i], NULL, i ? spin : nap, NULL);
        for (;;) pause();
    }
    usleep(10000);
    CHECK(pid > 0 && !kill(pid, SIGTERM) && waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM);

    if (failed) return 1;
    printf("threads: ok (%d threads on %d processors, %d moves)\n", N, __builtin_popcountl(atomic_load(&cpus_seen)), atomic_load(&moves));
    return 0; /* with the napping thread still there */
}
