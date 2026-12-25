/* A signal's frame as Linux has it on AArch64: part of sig.c. */
extern const uint8_t vdso_image[], vdso_sigreturn[]; /* vdso_image.S */
typedef struct {
    uint64_t fault, x[31], sp, pc, pstate, pad;
    struct { /* what the vector registers are in; then an empty one, which ends them */
        uint32_t magic, size, fpsr, fpcr;
        uint8_t v[512];
        uint64_t end[2];
    } fp;
    uint8_t more[4096 - 528 - 16];
} SigContext;
typedef struct {
    int32_t info[32];
    uint64_t flags, link, ss_sp;
    int32_t ss_flags, pad;
    uint64_t ss_size, mask, pad2[15], pad3;
    SigContext mc;
    uint64_t record[2]; /* a frame of the ordinary kind, for who walks them */
} SigFrame;
static_assert(offsetof(SigFrame, flags) == 128 && offsetof(SigFrame, mask) == 168 && offsetof(SigFrame, mc) == 304 && offsetof(SigContext, fp) == 288);

static bool on_altstack(Thread *t, uint64_t sp) { return t->alt_size && sp - t->alt_sp - 1 < t->alt_size; }
void fp_sanitize(uint8_t *) {} /* every value is one that can be loaded */
static void fp_reset(Thread *t)
{
    uint64_t f = irq_save();
    memset(t->xsave, 0, xsave_size);
    xrstor(t->xsave), this_cpu()->fpu = t;
    irq_restore(f);
}
