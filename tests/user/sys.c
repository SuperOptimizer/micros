/* The system calls a process lives on, each checked from inside one. Exits with 42 when everything held. */
#include "u.h"

static char data[] = "initialized";
static char zeroes[5000];

/* 2 MiB of locals, touched from the far end: more than the stack a process starts with */
[[gnu::noinline]] static unsigned deep(unsigned seed)
{
    volatile unsigned char big[2 * MiB];
    big[0] = (unsigned char)seed, big[sizeof big / 2] = 7, big[sizeof big - 1] = 9;
    return big[0] + big[sizeof big / 2] + big[sizeof big - 1];
}

int main(int argc, char **argv)
{
    CHECK(argc == 2 && !strcmp(argv[0], "sys") && !strcmp(argv[1], "one") && !argv[2]);
    char **env = argv + argc + 1;
    while (*env) env++;
    unsigned long pagesz = 0, random = 0, phdr = 0;
    for (unsigned long *aux = (unsigned long *)(env + 1); aux[0]; aux += 2) {
        if (aux[0] == 6) pagesz = aux[1];
        if (aux[0] == 25) random = aux[1];
        if (aux[0] == 3) phdr = aux[1];
    }
    CHECK(pagesz == 4096 && random && phdr && *(unsigned *)(phdr - 64) == 0x464c457f); /* our own ELF header, 64 bytes before */

    CHECK(sys(SYS_write, 1, "sys: hello from user mode\n", 26) == 26);
    CHECK(sys(SYS_write, 1, 0xffffffff80000000, 16) == -14); /* the kernel's memory is not ours to hand it */
    CHECK(sys(SYS_write, 1, 0x1000, 16) == -14);             /* nor memory that is not there */
    CHECK(sys(SYS_write, 7, "x", 1) == -9);
    CHECK(sys(999) == -38);
    CHECK(sys(SYS_getpid) > 0);

    CHECK(!strcmp(data, "initialized"));
    for (unsigned i = 0; i < sizeof zeroes; i++) CHECK(!zeroes[i]);
    data[0] = 'I', zeroes[4999] = 1;

    char *b = (char *)sys(SYS_brk, 0); /* the heap: up 3 MiB, down again */
    CHECK(b && sys(SYS_brk, b + 3 * MiB) == (long)(b + 3 * MiB));
    for (unsigned long i = 0; i < 3 * MiB; i += 4096) CHECK(!b[i]);
    b[0] = 1, b[3 * MiB - 1] = 2;
    CHECK(sys(SYS_brk, b + 4096) == (long)(b + 4096) && b[0] == 1);
    CHECK(sys(SYS_brk, b + 8192) == (long)(b + 8192) && !b[4096]);
    CHECK(sys(SYS_brk, b) == (long)b);

    char *m = mmap(0, 8 * MiB, PROT_READ | PROT_WRITE, 0); /* large: on a 2 MiB boundary, for 2 MiB pages */
    CHECK((long)m > 0 && !((long)m & (2 * MiB - 1)));
    for (unsigned long i = 0; i < 8 * MiB; i += 4096) {
        CHECK(!m[i]);
        m[i] = (char)(i >> 12);
    }
    CHECK(!sys(SYS_munmap, m + 2 * MiB + 4096, 4 * MiB)); /* a hole through the middle of it, not on large-page boundaries */
    CHECK(m[2 * MiB] == (char)(2 * MiB >> 12) && m[6 * MiB + 4096] == (char)((6 * MiB + 4096) >> 12) && m[8 * MiB - 4096] == (char)((8 * MiB - 4096) >> 12));
    char *h = mmap(0, 64 * KiB, PROT_READ | PROT_WRITE, 0); /* the next small one goes into the hole */
    CHECK(h >= m + 2 * MiB + 4096 && h + 64 * KiB <= m + 6 * MiB + 4096 && !h[0]);
    h[0] = 5, h[4096] = 6;
    CHECK(mmap(h, 4096, PROT_READ | PROT_WRITE, MAP_FIXED) == h && !h[0] && h[4096] == 6); /* fixed: in place of what was there */
    h[0] = 5;
    CHECK(!sys(SYS_madvise, h, 4096, 4) && !h[0] && h[4096] == 6);
    CHECK(!sys(SYS_mprotect, h, 4096, PROT_READ) && !h[0]);
    CHECK(sys(SYS_write, 1, h, 0) == 0 && sys(SYS_getrandom, h, 8, 0) == -14); /* the kernel does not write where we may not */
    CHECK(!sys(SYS_munmap, m, 8 * MiB));

    char *r = mmap(0, 64 * GiB, PROT_NONE, 0); /* reserving addresses costs no memory; making part usable gives it some */
    CHECK((long)r > 0 && !sys(SYS_mprotect, r + GiB, 64 * KiB, PROT_READ | PROT_WRITE));
    r[GiB] = 1, r[GiB + 64 * KiB - 1] = 2;
    CHECK(!sys(SYS_munmap, r, 64 * GiB));
    CHECK((long)mmap(0, 1024 * GiB, PROT_READ | PROT_WRITE, 0) == -12); /* more than there is */

    long t0[2], t1[2], nap[2] = {0, 5000000};
    CHECK(!sys(SYS_clock_gettime, 1, t0) && !sys(SYS_nanosleep, nap, 0) && !sys(SYS_clock_gettime, 1, t1));
    long ns = (t1[0] - t0[0]) * 1000000000 + t1[1] - t0[1];
    CHECK(ns >= 5000000 && ns < 1000000000);

    unsigned long r0[2] = {0}, r1[2] = {0};
    CHECK(sys(SYS_getrandom, r0, 16, 0) == 16 && sys(SYS_getrandom, r1, 16, 0) == 16 && r0[0] != r1[0] && r0[1] != r1[1]);

#ifdef __aarch64__
    unsigned long tls = 0x1234, v;
    __asm__ volatile("msr tpidr_el0, %1\n mov x8, #124\n svc #0\n mrs %0, tpidr_el0" : "=r"(v) : "r"(tls) : "x0", "x8", "memory");
    CHECK(v == 0x1234);
#define MACHINE "aarch64"
#else
#define MACHINE "x86_64"
    static unsigned long tls[4] = {0, 0x1234};
    unsigned long fs = 0, v;
    CHECK(!sys(SYS_arch_prctl, 0x1002, tls) && !sys(SYS_arch_prctl, 0x1003, &fs) && fs == (unsigned long)tls);
    __asm__("mov %%fs:8, %0" : "=r"(v));
    CHECK(v == 0x1234);
    CHECK(sys(SYS_arch_prctl, 0x1002, 0xffff800000000000) < 0); /* a base in the kernel's half */
#endif

    char un[390];
    CHECK(!sys(SYS_uname, un) && !strcmp(un, "Linux") && !strcmp(un + 4 * 65, MACHINE));
    CHECK(deep(3) == 19);
    print("sys: ok\n");
    return 42;
}
