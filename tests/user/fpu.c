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

#ifdef __aarch64__ /* all 32 of them, whole, and the rounding mode */
int main(int argc, char **argv)
{
    uint64_t seed = argc > 1 ? (uint64_t)argv[1][0] : 1, in[64], out[64], mode = (seed & 3) << 22, got;
    for (int i = 0; i < 64; i++) in[i] = mix(seed << 8 | (uint64_t)i);
#define ALL(op, at) op " q0, q1, [" at "]\n" op " q2, q3, [" at ", #32]\n" op " q4, q5, [" at ", #64]\n" op " q6, q7, [" at ", #96]\n" \
    op " q8, q9, [" at ", #128]\n" op " q10, q11, [" at ", #160]\n" op " q12, q13, [" at ", #192]\n" op " q14, q15, [" at ", #224]\n" \
    op " q16, q17, [" at ", #256]\n" op " q18, q19, [" at ", #288]\n" op " q20, q21, [" at ", #320]\n" op " q22, q23, [" at ", #352]\n" \
    op " q24, q25, [" at ", #384]\n" op " q26, q27, [" at ", #416]\n" op " q28, q29, [" at ", #448]\n" op " q30, q31, [" at ", #480]\n"
    __asm__ volatile("msr fpcr, %[mode]\n" ALL("ldp", "%[in]")
                     "mov w9, #300\n"
                     "1: mov x8, #124\n" /* sched_yield */
                     "svc #0\n"
                     "mov w10, #0x8000\n lsl w10, w10, #2\n"
                     "2: subs w10, w10, #1\n b.ne 2b\n"
                     "subs w9, w9, #1\n b.ne 1b\n" ALL("stp", "%[out]")
                     "mrs %[got], fpcr\n msr fpcr, xzr\n"
                     : [got] "=&r"(got) : [in] "r"(in), [out] "r"(out), [mode] "r"(mode)
                     : "x0", "x8", "x9", "x10", "cc", "memory", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8", "v9", "v10", "v11", "v12", "v13", "v14", "v15",
                       "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23", "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31");
    for (int i = 0; i < 64; i++) CHECK(out[i] == in[i]);
    CHECK(got == mode);
    return 0;
}
#else
#ifdef SELF /* its assembler has no AVX: the lower halves, then */
#define MOV  "movdqu"
#define REG  "xmm"
#define LAST ""
enum { WORDS = 2 };
#else
#define MOV  "vmovdqu"
#define REG  "ymm"
#define LAST "vzeroupper\n"
enum { WORDS = 4 };
#endif

int main(int argc, char **argv)
{
    uint64_t seed = argc > 1 ? (uint64_t)argv[1][0] : 1, in[16][4], out[16][4];
    double x = (double)seed * 1.25, y = 0;
    uint32_t mxcsr = 0x1f80 | (uint32_t)(seed & 3) << 13 /* a rounding mode of our own */, got = 0;
    for (int i = 0; i < 16; i++)
        for (int j = 0; j < 4; j++) in[i][j] = mix(seed << 8 | (uint64_t)(i * 4 + j));
    __asm__ volatile("ldmxcsr %[mx]\n"
                     "lea %[x], %%rax\n .byte 0xdd, 0x00\n" /* fldl (%rax), which mcc's assembler does not know */
                     MOV " 0x000(%[in]), %%" REG "0\n " MOV " 0x020(%[in]), %%" REG "1\n " MOV " 0x040(%[in]), %%" REG "2\n " MOV " 0x060(%[in]), %%" REG "3\n"
                     MOV " 0x080(%[in]), %%" REG "4\n " MOV " 0x0a0(%[in]), %%" REG "5\n " MOV " 0x0c0(%[in]), %%" REG "6\n " MOV " 0x0e0(%[in]), %%" REG "7\n"
                     MOV " 0x100(%[in]), %%" REG "8\n " MOV " 0x120(%[in]), %%" REG "9\n " MOV " 0x140(%[in]), %%" REG "10\n " MOV " 0x160(%[in]), %%" REG "11\n"
                     MOV " 0x180(%[in]), %%" REG "12\n " MOV " 0x1a0(%[in]), %%" REG "13\n " MOV " 0x1c0(%[in]), %%" REG "14\n " MOV " 0x1e0(%[in]), %%" REG "15\n"
                     "mov $300, %%r8d\n"
                     "1: mov $24, %%eax\n" /* sched_yield */
                     "syscall\n"
                     "mov $100000, %%r9d\n" /* and long enough on our own for the timer to take the processor away too */
                     "2: dec %%r9d\n"
                     "jnz 2b\n"
                     "dec %%r8d\n"
                     "jnz 1b\n"
                     MOV " %%" REG "0, 0x000(%[out])\n " MOV " %%" REG "1, 0x020(%[out])\n " MOV " %%" REG "2, 0x040(%[out])\n " MOV " %%" REG "3, 0x060(%[out])\n"
                     MOV " %%" REG "4, 0x080(%[out])\n " MOV " %%" REG "5, 0x0a0(%[out])\n " MOV " %%" REG "6, 0x0c0(%[out])\n " MOV " %%" REG "7, 0x0e0(%[out])\n"
                     MOV " %%" REG "8, 0x100(%[out])\n " MOV " %%" REG "9, 0x120(%[out])\n " MOV " %%" REG "10, 0x140(%[out])\n " MOV " %%" REG "11, 0x160(%[out])\n"
                     MOV " %%" REG "12, 0x180(%[out])\n " MOV " %%" REG "13, 0x1a0(%[out])\n " MOV " %%" REG "14, 0x1c0(%[out])\n " MOV " %%" REG "15, 0x1e0(%[out])\n"
                     "lea %[y], %%rax\n .byte 0xdd, 0x18\n" /* fstpl (%rax) */
                     "stmxcsr %[got]\n"
                     LAST
                     : [y] "=m"(y), [got] "=m"(got)
                     : [in] "r"(in), [out] "r"(out), [x] "m"(x), [mx] "m"(mxcsr)
                     : "rax", "rcx", "r8", "r9", "r11", "cc", "memory", REG "0", REG "1", REG "2", REG "3", REG "4", REG "5", REG "6", REG "7", REG "8",
                       REG "9", REG "10", REG "11", REG "12", REG "13", REG "14", REG "15", "st");
    for (int i = 0; i < 16; i++)
        for (int j = 0; j < WORDS; j++) CHECK(out[i][j] == in[i][j]);
    CHECK(y == x && (got & 0xffc0) == mxcsr);
    return 0;
}
#endif
