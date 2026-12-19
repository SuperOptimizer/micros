/* A process doing what it must not, named by its argument. Each must end the process, and only the process, with the
   signal Linux would send; reaching the end (exit 0) is the failure. */
#include "u.h"

static volatile int on = 1;
[[gnu::noinline]] static int forever(int n)
{
    volatile char pad[4096];
    pad[0] = (char)n;
    return on ? forever(n + 1) + pad[0] : 0;
}

int main(int argc, char **argv)
{
    const char *what = argc > 1 ? argv[1] : "";
    volatile int zero = 0;
    char *m = mmap(0, 4096, PROT_READ | PROT_WRITE, 0);
    m[0] = (char)0xc3; /* ret */
    if (!strcmp(what, "null")) *(volatile int *)8 = 1;
    if (!strcmp(what, "kernel")) zero = *(volatile int *)0xffffffff80000000;
    if (!strcmp(what, "readonly")) {
        sys(SYS_mprotect, m, 4096, PROT_READ);
        m[1] = 1;
    }
    if (!strcmp(what, "none")) {
        sys(SYS_mprotect, m, 4096, PROT_NONE);
        zero = m[0];
    }
    if (!strcmp(what, "noexec")) ((void (*)(void))m)();
    if (!strcmp(what, "unmapped")) {
        sys(SYS_munmap, m, 4096);
        zero = m[0];
    }
    if (!strcmp(what, "wild")) ((void (*)(void))0x0000800000000000)(); /* an address no processor can be at */
    if (!strcmp(what, "hlt")) __asm__ volatile("hlt");
    if (!strcmp(what, "cli")) __asm__ volatile("cli");
    if (!strcmp(what, "port")) __asm__ volatile("outb %%al, $0x80" : : "a"(0));
    if (!strcmp(what, "cr3")) __asm__ volatile("mov %%cr3, %%rax" : : : "rax");
    if (!strcmp(what, "int")) __asm__ volatile("int $0xf0"); /* the kernel's timer vector */
    if (!strcmp(what, "ud")) __asm__ volatile("ud2");
    if (!strcmp(what, "div")) __asm__ volatile("xor %%edx, %%edx\n div %%ecx" : : "a"(1), "c"(0) : "rdx", "cc"); /* C's own would be optimized away */
    if (!strcmp(what, "abort")) sys(SYS_kill, sys(SYS_getpid), 6);
    if (!strcmp(what, "stack")) zero = forever(0);
    return zero & 0;
}
