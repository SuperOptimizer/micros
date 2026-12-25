/* What the test programs stand on: no C library, Linux's system calls by number. One source file each. */
#include <stddef.h>
#include <stdint.h>

#ifdef __aarch64__
enum { SYS_read = 63, SYS_write = 64, SYS_mmap = 222, SYS_mprotect = 226, SYS_munmap = 215, SYS_brk = 214, SYS_sched_yield = 124,
       SYS_madvise = 233, SYS_nanosleep = 101, SYS_getpid = 172, SYS_kill = 129, SYS_uname = 160, SYS_clock_gettime = 113,
       SYS_exit_group = 94, SYS_getrandom = 278 };
#else
enum { SYS_read = 0, SYS_write = 1, SYS_mmap = 9, SYS_mprotect = 10, SYS_munmap = 11, SYS_brk = 12, SYS_sched_yield = 24,
       SYS_madvise = 28, SYS_nanosleep = 35, SYS_getpid = 39, SYS_kill = 62, SYS_uname = 63, SYS_arch_prctl = 158,
       SYS_clock_gettime = 228, SYS_exit_group = 231, SYS_getrandom = 318 };
#endif
enum { PROT_NONE = 0, PROT_READ = 1, PROT_WRITE = 2, PROT_EXEC = 4, MAP_PRIVATE = 2, MAP_FIXED = 0x10, MAP_ANONYMOUS = 0x20 };
#define KiB 1024ul
#define MiB (1024 * KiB)
#define GiB (1024 * MiB)

#ifdef __aarch64__
static inline long sys6(long n, long a, long b, long c, long d, long e, long f)
{
    register long x8 __asm__("x8") = n, x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c, x3 __asm__("x3") = d, x4 __asm__("x4") = e, x5 __asm__("x5") = f;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    return x0;
}
#else
static inline long sys6(long n, long a, long b, long c, long d, long e, long f)
{
    register long r10 __asm__("r10") = d, r8 __asm__("r8") = e, r9 __asm__("r9") = f;
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
    return r;
}
#endif
#define SYS_(n, a, b, c, d, e, f, ...) sys6(n, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))
#define sys(...) SYS_(__VA_ARGS__, 0, 0, 0, 0, 0, 0, 0)

/* the compiler calls these on its own */
#ifdef __aarch64__
void *memset(void *d, int c, size_t n)
{
    for (volatile char *p = d; n; n--) *p++ = (char)c;
    return d;
}
void *memcpy(void *d, const void *s, size_t n)
{
    volatile char *p = d;
    for (const char *q = s; n; n--) *p++ = *q++;
    return d;
}
#else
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
#endif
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
#ifdef __aarch64__
__asm__(".globl _start\n"
        "_start:\n"
        "    mov x29, xzr\n"
        "    ldr x0, [sp]\n"
        "    add x1, sp, #8\n"
        "    bl main\n"
        "    mov x8, #94\n"
        "    svc #0\n"
        "    udf #0\n");
#else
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
#endif
