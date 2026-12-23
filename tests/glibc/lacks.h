/* What a smaller C library than glibc may not have: mcc's, which these programs are compiled with where micros is built on
   micros. The numbers are Linux's; the calls go to the system by number. */
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#ifndef POLLRDHUP
#define POLLRDHUP 0x2000
#endif
#ifndef MREMAP_FIXED
#define MREMAP_FIXED     2
#define MREMAP_DONTUNMAP 4
#endif
#if !defined SI_USER && !defined __GLIBC__
#define SI_USER    0
#define CLD_EXITED 1
#define SS_DISABLE 2
static inline int sigaltstack(const stack_t *new, stack_t *old) { return (int)syscall(131, new, old); }
/* its own mremap drops the new address */
#define mremap(...) MREMAP_(__VA_ARGS__, 0, 0)
#define MREMAP_(p, was, is, flags, to, ...) (void *)syscall(25, p, was, is, (long)(flags), to)
#define accept4(s, a, n, flags) (int)syscall(288, (long)(s), a, n, (long)(flags))
#endif
#if __has_include(<sys/epoll.h>) && __has_include(<sys/eventfd.h>)
#include <sys/epoll.h>
#include <sys/eventfd.h>
#else
#include <stdint.h>
enum { EPOLLIN = 1, EPOLLOUT = 4, EPOLLERR = 8, EPOLLHUP = 16, EPOLLRDHUP = 0x2000 };
enum { EPOLL_CTL_ADD = 1, EPOLL_CTL_DEL, EPOLL_CTL_MOD };
#define EPOLLONESHOT  (1u << 30)
#define EPOLLET       (1u << 31)
#define EPOLL_CLOEXEC 02000000
#define EFD_CLOEXEC   02000000
#define EFD_NONBLOCK  04000
#define EFD_SEMAPHORE 1
typedef union {
    void *ptr;
    int fd;
    uint32_t u32;
    uint64_t u64;
} epoll_data_t;
struct __attribute__((packed)) epoll_event {
    uint32_t events;
    epoll_data_t data;
};
static inline int epoll_create1(int flags) { return (int)syscall(291, (long)flags); }
static inline int epoll_ctl(int ep, int op, int fd, struct epoll_event *e) { return (int)syscall(233, (long)ep, (long)op, (long)fd, e); }
static inline int epoll_wait(int ep, struct epoll_event *e, int n, int ms) { return (int)syscall(232, (long)ep, e, (long)n, (long)ms); }
static inline int epoll_pwait(int ep, struct epoll_event *e, int n, int ms, const sigset_t *mask)
{
    return (int)syscall(281, (long)ep, e, (long)n, (long)ms, mask, 8l);
}
static inline int eventfd(unsigned n, int flags) { return (int)syscall(290, (long)n, (long)flags); }
#endif
