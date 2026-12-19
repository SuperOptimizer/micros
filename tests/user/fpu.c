/* Vector and floating-point registers across context switches. Sixteen ymm registers, the x87 stack and MXCSR are
   loaded with values made from the argument, the process yields and spins three hundred times, and they must come back
   as they were. Two of these on one processor, with different arguments, hand it to each other at every yield. */
#include "u.h"

static uint64_t mix(uint64_t x)
{
    x += 0x9e3779b97f4a7c15;
    x = (x ^ x >> 30) * 0xbf58476d1ce4e5b9;
    x = (x ^ x >> 27) * 0x94d049bb133111eb;
    return x ^ x >> 31;
}

int main(int argc, char **argv)
{
    uint64_t seed = argc > 1 ? (uint64_t)argv[1][0] : 1, in[16][4], out[16][4];
    double x = (double)seed * 1.25, y = 0;
    uint32_t mxcsr = 0x1f80 | (uint32_t)(seed & 3) << 13 /* a rounding mode of our own */, got = 0;
    for (int i = 0; i < 16; i++)
        for (int j = 0; j < 4; j++) in[i][j] = mix(seed << 8 | (uint64_t)(i * 4 + j));
    __asm__ volatile("ldmxcsr %[mx]\n"
                     "fldl %[x]\n"
                     "vmovdqu 0x000(%[in]), %%ymm0\n vmovdqu 0x020(%[in]), %%ymm1\n vmovdqu 0x040(%[in]), %%ymm2\n vmovdqu 0x060(%[in]), %%ymm3\n"
                     "vmovdqu 0x080(%[in]), %%ymm4\n vmovdqu 0x0a0(%[in]), %%ymm5\n vmovdqu 0x0c0(%[in]), %%ymm6\n vmovdqu 0x0e0(%[in]), %%ymm7\n"
                     "vmovdqu 0x100(%[in]), %%ymm8\n vmovdqu 0x120(%[in]), %%ymm9\n vmovdqu 0x140(%[in]), %%ymm10\n vmovdqu 0x160(%[in]), %%ymm11\n"
                     "vmovdqu 0x180(%[in]), %%ymm12\n vmovdqu 0x1a0(%[in]), %%ymm13\n vmovdqu 0x1c0(%[in]), %%ymm14\n vmovdqu 0x1e0(%[in]), %%ymm15\n"
                     "mov $300, %%r8d\n"
                     "1: mov $24, %%eax\n" /* sched_yield */
                     "syscall\n"
                     "mov $100000, %%r9d\n" /* and long enough on our own for the timer to take the processor away too */
                     "2: dec %%r9d\n"
                     "jnz 2b\n"
                     "dec %%r8d\n"
                     "jnz 1b\n"
                     "vmovdqu %%ymm0, 0x000(%[out])\n vmovdqu %%ymm1, 0x020(%[out])\n vmovdqu %%ymm2, 0x040(%[out])\n vmovdqu %%ymm3, 0x060(%[out])\n"
                     "vmovdqu %%ymm4, 0x080(%[out])\n vmovdqu %%ymm5, 0x0a0(%[out])\n vmovdqu %%ymm6, 0x0c0(%[out])\n vmovdqu %%ymm7, 0x0e0(%[out])\n"
                     "vmovdqu %%ymm8, 0x100(%[out])\n vmovdqu %%ymm9, 0x120(%[out])\n vmovdqu %%ymm10, 0x140(%[out])\n vmovdqu %%ymm11, 0x160(%[out])\n"
                     "vmovdqu %%ymm12, 0x180(%[out])\n vmovdqu %%ymm13, 0x1a0(%[out])\n vmovdqu %%ymm14, 0x1c0(%[out])\n vmovdqu %%ymm15, 0x1e0(%[out])\n"
                     "fstpl %[y]\n"
                     "stmxcsr %[got]\n"
                     "vzeroupper\n"
                     : [y] "=m"(y), [got] "=m"(got)
                     : [in] "r"(in), [out] "r"(out), [x] "m"(x), [mx] "m"(mxcsr)
                     : "rax", "rcx", "r8", "r9", "r11", "cc", "memory", "ymm0", "ymm1", "ymm2", "ymm3", "ymm4", "ymm5", "ymm6", "ymm7", "ymm8",
                       "ymm9", "ymm10", "ymm11", "ymm12", "ymm13", "ymm14", "ymm15", "st");
    for (int i = 0; i < 16; i++)
        for (int j = 0; j < 4; j++) CHECK(out[i][j] == in[i][j]);
    CHECK(y == x && (got & 0xffc0) == mxcsr);
    return 0;
}
