/* Signals, alarms and waiting for several things at once, as a C program has them: handlers and what they are told,
   masks, the registers a handler must not disturb, system calls a signal cuts short or that go on by themselves,
   children ending and being ended, a handler on its own stack, coming back from a fault, timers, poll and select.
   With the argument "tty" it also waits to be interrupted from the keyboard, and tests/run.sh types the ^C. Says
   "signals: ok" and exits with 0, or says which check failed. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <fcntl.h>
#include <poll.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "lacks.h"

static int failed;
#define CHECK(x) ((x) ? (void)0 : (void)(failed++, printf("signals: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno)))

static volatile sig_atomic_t hits, depth, deepest, last_sig, last_code, last_pid, last_status;
static void *volatile last_addr;
static volatile double scratch;
static void handler(int sig, siginfo_t *si, void *)
{
    double x = 1.5; /* arithmetic of our own: what was interrupted must not notice */
    for (int i = 0; i < 100; i++) x = x * 1.0001 + sig;
    scratch = x;
    hits++, last_sig = sig, last_code = si->si_code, last_pid = si->si_pid, last_status = si->si_status, last_addr = si->si_addr;
}
static void nesting(int sig)
{
    if (++depth > deepest) deepest = depth;
    if (hits++ < 2) raise(sig);
    depth--;
}
static void catch(int sig, void (*fn)(int, siginfo_t *, void *), int flags)
{
    struct sigaction sa = {.sa_sigaction = fn, .sa_flags = SA_SIGINFO | flags};
    CHECK(!sigaction(sig, &sa, NULL));
}
static long ms_since(const struct timespec *t0)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (t.tv_sec - t0->tv_sec) * 1000 + (t.tv_nsec - t0->tv_nsec) / 1000000;
}
static pid_t signal_later(int sig, int ms, int write_fd) /* a child that signals us after a while, then writes a byte if asked */
{
    pid_t pid = fork();
    if (!pid) {
        usleep(ms * 1000);
        kill(getppid(), sig);
        if (write_fd >= 0) usleep(ms * 1000), (void)!write(write_fd, "x", 1);
        _exit(0);
    }
    return pid;
}
static char altstack[65536];
static volatile int on_alt;
static void where(int)
{
    char here;
    on_alt = &here >= altstack && &here < altstack + sizeof altstack;
}
static sigjmp_buf back;
static void recover(int, siginfo_t *si, void *)
{
    last_addr = si->si_addr;
    siglongjmp(back, 1);
}

static volatile int whose_tid;
static void whose(int sig, siginfo_t *si, void *uc) { (void)sig, (void)si, (void)uc, whose_tid = (int)syscall(SYS_gettid); }
static int reading;
static void *reads(void *fd)
{
    char c;
    __atomic_add_fetch(&reading, 1, __ATOMIC_SEQ_CST);
    while (read(*(int *)fd, &c, 1) != 1) {}
    return NULL;
}

int main(int argc, char **argv)
{
    sigset_t set, old, pend;
    struct timespec t0, ts;
    int st, p[2];
    pid_t pid;
    char c;

    /* a handler runs, is told what and from whom, and leaves the floating-point registers as they were */
    catch(SIGUSR1, handler, 0);
    double a = 1.25, b = 3.0;
    for (int i = 0; i < 1000; i++) {
        a = a * 1.000001 + b / 7;
        if (i == 500) CHECK(!kill(getpid(), SIGUSR1));
    }
    double want = 1.25;
    for (int i = 0; i < 1000; i++) want = want * 1.000001 + 3.0 / 7;
    CHECK(hits == 1 && last_sig == SIGUSR1 && last_code == SI_USER && last_pid == getpid() && a == want);

    /* blocked, it waits; unblocked, it comes */
    sigemptyset(&set), sigaddset(&set, SIGUSR1);
    CHECK(!sigprocmask(SIG_BLOCK, &set, &old) && !sigismember(&old, SIGUSR1) && !raise(SIGUSR1) && hits == 1);
    CHECK(!sigpending(&pend) && sigismember(&pend, SIGUSR1));
    CHECK(!sigprocmask(SIG_SETMASK, &old, NULL) && hits == 2 && !sigpending(&pend) && !sigismember(&pend, SIGUSR1));

    /* a handler is not interrupted by its own signal unless it asks to be */
    hits = 0, CHECK(signal(SIGUSR2, nesting) != SIG_ERR && !raise(SIGUSR2) && hits == 3 && deepest == 1);
    struct sigaction sa = {.sa_handler = nesting, .sa_flags = SA_NODEFER};
    hits = deepest = 0, CHECK(!sigaction(SIGUSR2, &sa, NULL) && !raise(SIGUSR2) && hits == 3 && deepest == 3);
    sa.sa_flags = (int)SA_RESETHAND; /* once only: the second would be the end of us, so it is not sent */
    hits = 2, CHECK(!sigaction(SIGUSR2, &sa, NULL) && !raise(SIGUSR2) && !sigaction(SIGUSR2, NULL, &sa) && sa.sa_handler == SIG_DFL);
    CHECK(signal(SIGUSR2, SIG_IGN) != SIG_ERR && !raise(SIGUSR2));

    /* a child's end is announced, with its status */
    hits = 0, catch(SIGCHLD, handler, 0);
    sigemptyset(&set), sigaddset(&set, SIGCHLD);
    CHECK(!sigprocmask(SIG_BLOCK, &set, &old));
    if (!(pid = fork())) _exit(3);
    while (!hits) sigsuspend(&old); /* only here can it arrive */
    CHECK(!sigprocmask(SIG_SETMASK, &old, NULL));
    CHECK(last_sig == SIGCHLD && last_code == CLD_EXITED && last_pid == pid && last_status == 3);
    CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 3);
    signal(SIGCHLD, SIG_DFL);

    /* children ended from outside: asleep, and in the middle of a loop with everything blocked */
    if (!(pid = fork()))
        for (;;) pause();
    usleep(5000);
    CHECK(!kill(pid, 0) && !kill(pid, SIGTERM) && waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM);
    int ready[2]; /* (it says when it is) */
    CHECK(!pipe(ready));
    if (!(pid = fork())) {
        sigfillset(&set), sigprocmask(SIG_SETMASK, &set, NULL);
        CHECK(write(ready[1], "", 1) == 1);
        for (volatile unsigned long i = 0;; i++) {}
    }
    CHECK(read(ready[0], &c, 1) == 1);
    CHECK(!kill(pid, SIGTERM) && !kill(pid, SIGKILL) && waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
    CHECK(kill(pid, 0) == -1 && errno == ESRCH);
    if (!(pid = fork())) { /* a handler that ends the process properly */
        signal(SIGTERM, exit);
        CHECK(write(ready[1], "", 1) == 1);
        for (;;) pause();
    }
    CHECK(read(ready[0], &c, 1) == 1 && !close(ready[0]) && !close(ready[1]));
    CHECK(!kill(pid, SIGTERM) && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == SIGTERM);
    if (!(pid = fork())) { /* a parent that will not wait leaves no zombies */
        signal(SIGCHLD, SIG_IGN);
        if (!fork()) _exit(0);
        usleep(20000);
        _exit(wait(&st) == -1 && errno == ECHILD ? 4 : 1);
    }
    CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 4);

    /* a read with nothing to read, and a signal: the read fails with EINTR, or, if the handler says so, goes on */
    CHECK(!pipe(p));
    hits = 0, catch(SIGUSR1, handler, 0);
    pid = signal_later(SIGUSR1, 20, -1);
    CHECK(read(p[0], &c, 1) == -1 && errno == EINTR && hits == 1 && waitpid(pid, &st, 0) == pid);
    catch(SIGUSR1, handler, SA_RESTART);
    pid = signal_later(SIGUSR1, 20, p[1]);
    CHECK(read(p[0], &c, 1) == 1 && c == 'x' && hits == 2 && waitpid(pid, &st, 0) == pid);
    /* and a sleep is cut short, and says how much of it was left */
    struct timespec req = {5, 0}, rem = {0, 0};
    pid = signal_later(SIGUSR1, 20, -1);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    CHECK(nanosleep(&req, &rem) == -1 && errno == EINTR && rem.tv_sec == 4 && ms_since(&t0) < 2000 && waitpid(pid, &st, 0) == pid);

    /* a timer: once, then three times at an interval */
    hits = 0, catch(SIGALRM, handler, 0);
    struct itimerval it = {{0, 0}, {0, 30000}}, was;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    CHECK(!setitimer(ITIMER_REAL, &it, NULL) && pause() == -1 && errno == EINTR && hits == 1 && last_sig == SIGALRM && ms_since(&t0) >= 30);
    it = (struct itimerval){{0, 10000}, {0, 10000}};
    CHECK(!setitimer(ITIMER_REAL, &it, NULL));
    while (hits < 4) pause();
    it = (struct itimerval){{0, 0}, {0, 0}};
    CHECK(!setitimer(ITIMER_REAL, &it, &was) && was.it_interval.tv_usec == 10000 && alarm(100) == 0 && alarm(0) == 100);

    /* a signal waited for and taken without a handler */
    sigemptyset(&set), sigaddset(&set, SIGUSR2);
    signal(SIGUSR2, SIG_DFL);
    CHECK(!sigprocmask(SIG_BLOCK, &set, NULL));
    siginfo_t si;
    ts = (struct timespec){0, 20000000};
    CHECK(sigtimedwait(&set, &si, &ts) == -1 && errno == EAGAIN);
    pid = signal_later(SIGUSR2, 20, -1);
    ts = (struct timespec){10, 0};
    CHECK(sigtimedwait(&set, &si, &ts) == SIGUSR2 && si.si_signo == SIGUSR2 && si.si_pid == pid && waitpid(pid, &st, 0) == pid);
    CHECK(!sigprocmask(SIG_UNBLOCK, &set, NULL));
    CHECK(!sigprocmask(SIG_BLOCK, &set, NULL)); /* who sent it is told, for one thread too, and what sigqueue sends along */
    CHECK(!syscall(234 /* tgkill */, getpid(), getpid(), SIGUSR2) && sigtimedwait(&set, &si, &ts) == SIGUSR2 && (si.si_code == -6 || !si.si_code /* glibc makes it that */) && si.si_pid == getpid() && si.si_uid == getuid());
    memset(&si, 0, sizeof si), si.si_code = -1, si.si_pid = getpid(), si.si_uid = getuid(), *(void **)((char *)&si + 24) = (void *)0x123456789abcl; /* si_value, which not every C library has a name for */
    CHECK(!syscall(129 /* rt_sigqueueinfo */, getpid(), SIGUSR2, &si) && (memset(&si, 0, sizeof si), sigtimedwait(&set, &si, &ts)) == SIGUSR2 && si.si_code == -1 && *(void **)((char *)&si + 24) == (void *)0x123456789abcl);
    CHECK(syscall(129 /* rt_sigqueueinfo */, getppid(), SIGUSR2, &(siginfo_t){0}) == -1 && errno == EPERM);
    CHECK(!sigprocmask(SIG_UNBLOCK, &set, NULL));
    sigset_t chld; /* one that would do nothing, and comes while it is waited for */
    sigemptyset(&chld), sigaddset(&chld, SIGCHLD);
    CHECK(!sigprocmask(SIG_BLOCK, &chld, NULL));
    while (sigtimedwait(&chld, NULL, &(struct timespec){0, 0}) == SIGCHLD) {}
    if (!(pid = fork())) usleep(30000), _exit(7);
    CHECK(sigtimedwait(&chld, &si, &ts) == SIGCHLD && si.si_pid == pid && waitpid(pid, &st, 0) == pid);
    CHECK(!sigprocmask(SIG_UNBLOCK, &chld, NULL));

    /* a handler on a stack of its own */
    stack_t ss = {.ss_sp = altstack, .ss_size = sizeof altstack}, oss;
    sa = (struct sigaction){.sa_handler = where, .sa_flags = SA_ONSTACK};
    CHECK(!sigaltstack(&ss, NULL) && !sigaction(SIGUSR2, &sa, NULL) && !raise(SIGUSR2) && on_alt);
    CHECK(!sigaltstack(NULL, &oss) && oss.ss_sp == altstack && oss.ss_flags == 0);
    ss.ss_flags = SS_DISABLE;
    CHECK(!sigaltstack(&ss, NULL) && !raise(SIGUSR2) && !on_alt);

    /* a fault caught, and the program gone on from where it chose */
    catch(SIGSEGV, recover, 0);
    volatile int tries = 0, *volatile nowhere = (int *)24;
    if (!sigsetjmp(back, 1)) tries++, *nowhere = 1;
    CHECK(tries == 1 && last_addr == (void *)24);
    if (!sigsetjmp(back, 1)) tries++, *nowhere = 1; /* and again: the mask came back with the jump */
    CHECK(tries == 2);
    signal(SIGSEGV, SIG_DFL);

    /* poll and select: nothing yet, then something, then the other end gone; and a wait that runs out */
    struct pollfd pf[2] = {{p[0], POLLIN, 0}, {p[1], POLLOUT, 0}};
    CHECK(poll(pf, 2, 0) == 1 && pf[0].revents == 0 && pf[1].revents == POLLOUT);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    CHECK(poll(pf, 1, 30) == 0 && ms_since(&t0) >= 30);
    pid = signal_later(SIGCHLD /* which does nothing */, 20, p[1]);
    CHECK(poll(pf, 1, 10000) == 1 && pf[0].revents == POLLIN);
    fd_set rd, wr;
    struct timeval tv = {0, 0};
    FD_ZERO(&rd);
    FD_ZERO(&wr);
    FD_SET(p[0], &rd);
    FD_SET(p[1], &wr);
    CHECK(select(p[1] + 1, &rd, &wr, NULL, &tv) == 2 && FD_ISSET(p[0], &rd) && FD_ISSET(p[1], &wr));
    CHECK(read(p[0], &c, 1) == 1 && waitpid(pid, &st, 0) == pid);
    FD_ZERO(&rd);
    FD_SET(p[0], &rd);
    tv = (struct timeval){0, 20000};
    CHECK(select(p[0] + 1, &rd, NULL, NULL, &tv) == 0 && !FD_ISSET(p[0], &rd));
    hits = 0, catch(SIGUSR1, handler, 0); /* a signal ends the wait */
    pid = signal_later(SIGUSR1, 20, -1);
    CHECK(poll(pf, 1, 10000) == -1 && errno == EINTR && hits == 1 && waitpid(pid, &st, 0) == pid);
    CHECK(!close(p[1]) && poll(pf, 1, 0) == 1 && (pf[0].revents & POLLHUP));
    pf[1].fd = 1, pf[1].events = POLLOUT;
    CHECK(poll(pf + 1, 1, 0) == 1 && !close(p[0]));
    /* writing to a pipe nobody reads is a signal first, and an error only for those who ignore it */
    CHECK(!pipe(p) && !close(p[0]));
    hits = 0, catch(SIGPIPE, handler, 0);
    CHECK(write(p[1], "x", 1) == -1 && errno == EPIPE && hits == 1 && last_sig == SIGPIPE && !close(p[1]));
    signal(SIGPIPE, SIG_DFL);

    /* one for the whole process is for its first thread, if that takes it: before kill returns, when it was that thread's call */
    pthread_t others[3];
    int bad = 0;
    CHECK(!pipe(p));
    for (int i = 0; i < 3; i++) bad |= pthread_create(&others[i], NULL, reads, &p[0]);
    while (__atomic_load_n(&reading, __ATOMIC_SEQ_CST) < 3) usleep(100); /* (one that is being made looks at its signals once, and may take it: on Linux as well) */
    catch(SIGUSR2, whose, 0);
    for (int i = 0; i < 200; i++) whose_tid = 0, kill(getpid(), SIGUSR2), bad |= whose_tid != getpid();
    CHECK(!bad && write(p[1], "abc", 3) == 3);
    for (int i = 0; i < 3; i++) CHECK(!pthread_join(others[i], NULL));
    CHECK(!close(p[0]) && !close(p[1]));
    signal(SIGUSR2, SIG_DFL);

    /* ^C at the terminal ends whoever is reading it, unless they have said otherwise: we have, our child has not */
    if (argc > 1 && !strcmp(argv[1], "tty")) {
        signal(SIGINT, SIG_IGN);
        if (!(pid = fork())) {
            signal(SIGINT, SIG_DFL);
            printf("signals: type ^C\n");
            fflush(stdout);
            (void)!read(0, &c, 1);
            _exit(0);
        }
        CHECK(waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGINT);
        signal(SIGINT, SIG_DFL);
    }

    if (failed) return 1;
    printf("signals: ok\n");
    return 0;
}
