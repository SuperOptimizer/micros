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
    printf("threads: ok (%d threads on %d processors)\n", N, __builtin_popcountl(atomic_load(&cpus_seen)));
    return 0; /* with the napping thread still there */
}
