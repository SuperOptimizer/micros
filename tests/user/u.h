/* What the test programs stand on: no C library, Linux's system calls by number. One source file each. */
#include <stddef.h>
#include <stdint.h>

enum { SYS_read = 0, SYS_write = 1, SYS_mmap = 9, SYS_mprotect = 10, SYS_munmap = 11, SYS_brk = 12, SYS_sched_yield = 24,
       SYS_madvise = 28, SYS_nanosleep = 35, SYS_getpid = 39, SYS_kill = 62, SYS_uname = 63, SYS_arch_prctl = 158,
       SYS_clock_gettime = 228, SYS_exit_group = 231, SYS_getrandom = 318 };
enum { PROT_NONE = 0, PROT_READ = 1, PROT_WRITE = 2, PROT_EXEC = 4, MAP_PRIVATE = 2, MAP_FIXED = 0x10, MAP_ANONYMOUS = 0x20 };
#define KiB 1024ul
#define MiB (1024 * KiB)
#define GiB (1024 * MiB)

static inline long sys6(long n, long a, long b, long c, long d, long e, long f)
{
    register long r10 __asm__("r10") = d, r8 __asm__("r8") = e, r9 __asm__("r9") = f;
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
    return r;
}
#define SYS_(n, a, b, c, d, e, f, ...) sys6(n, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))
#define sys(n, ...) SYS_(n __VA_OPT__(, ) __VA_ARGS__, 0, 0, 0, 0, 0, 0)

/* the compiler calls these on its own */
void *memset(void *d, int c, size_t n)
{
    void *r = d;
    __asm__ volatile("rep stosb" : "+D"(d), "+c"(n) : "a"(c) : "memory");
    return r;
}
void *memcpy(void *d, const void *s, size_t n)
{
    void *r = d;
    __asm__ volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n) : : "memory");
    return r;
}
static inline size_t strlen(const char *s)
{
    size_t n = 0;
    while (s[n]) n++;
    return n;
}
static inline int strcmp(const char *a, const char *b)
{
    for (; *a && *a == *b; a++, b++) {}
    return (unsigned char)*a - (unsigned char)*b;
}
static inline void print(const char *s) { sys(SYS_write, 1, s, strlen(s)); }
static inline void *mmap(void *addr, size_t len, int prot, int flags)
{
    return (void *)sys(SYS_mmap, addr, len, prot, flags | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}
#define STR_(x) #x
#define STR(x)  STR_(x)
#define CHECK(x)                                                                                                       \
    do {                                                                                                               \
        if (!(x)) {                                                                                                    \
            print("FAILED " #x " (" __FILE__ ":" STR(__LINE__) ")\n");                                                 \
            sys(SYS_exit_group, 1);                                                                                    \
        }                                                                                                              \
    } while (0)

/* A process starts with its stack pointer at argc; after it argv, a null, the environment, a null, the auxiliary vector. */
int main(int argc, char **argv);
__asm__(".globl _start\n"
        "_start:\n"
        "    xor %ebp, %ebp\n"
        "    mov (%rsp), %rdi\n"
        "    lea 8(%rsp), %rsi\n"
        "    call main\n"
        "    mov %eax, %edi\n"
        "    mov $231, %eax\n"
        "    syscall\n"
        "    ud2\n");
