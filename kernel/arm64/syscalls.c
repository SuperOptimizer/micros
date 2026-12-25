/* AArch64's system calls are x86-64's with other numbers and, here and there, another order or other bits: they are put right on the way in, and
   everything after that is the same code (sys.c, call). */
#include "../k.h"

const uint16_t arm_calls[] = {
#include "calls.h"
};
const uint32_t arm_ncalls = countof(arm_calls);

/* open's flags that differ: O_DIRECTORY, O_NOFOLLOW, O_DIRECT, O_LARGEFILE. It is the same exchange both ways round. */
static uint64_t turn(uint64_t v, const uint32_t from[4], const uint32_t to[4])
{
    uint64_t r = v & ~(uint64_t)0740000;
    for (int i = 0; i < 4; i++)
        if (v & from[i]) r |= to[i];
    return r;
}
static const uint32_t here[4] = {040000, 0100000, 0200000, 0400000}, there[4] = {0200000, 0400000, 040000, 0100000};
uint64_t arm_open_flags(uint64_t v) { return turn(v, here, there); }
uint64_t arm_open_said(uint64_t v) { return turn(v, there, here); }
void arm_call(uint64_t nr, uint64_t a[6])
{
    uint64_t t;
    switch (nr) {
    case 56: t = a[3], a[3] = a[4], a[4] = t; break; /* clone: the thread pointer comes before the child's word */
    case 257: a[2] = arm_open_flags(a[2]); break;    /* openat */
    case 72:                                         /* fcntl, F_SETFL */
        if (a[1] == 4) a[2] = arm_open_flags(a[2]);
        break;
    case 293: a[1] = arm_open_flags(a[1]); break;    /* pipe2 */
    }
}
long arm_said(uint64_t nr, const uint64_t a[6], long r) { return nr == 72 && a[1] == 3 && r >= 0 ? (long)arm_open_said((uint64_t)r) : r; } /* F_GETFL */
