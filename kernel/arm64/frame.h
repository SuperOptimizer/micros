/* What an exception leaves on the stack (entry.S). The names the kernel above uses are x86-64's: a system call's arguments are
   in the first registers under those, `rax` is its number, in x86-64's counting, and then its answer; vec, err, cs and rflags say what they
   would there. x0_set: x0 is as the program is to find it; else that gets rax on the way out. */
typedef struct {
    union {
        uint64_t x[31];
        struct {
            uint64_t rdi, rsi, rdx, r10, r8, r9;
        };
    };
    uint64_t rsp, rip, pstate;
    uint64_t vec, err, cs, rflags, rax, x0_set;
    uint64_t ss, pad;
} Frame;
static_assert(sizeof(Frame) == 336); /* entry.S has these numbers too */
