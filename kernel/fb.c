/* /dev/fb0: the screen's dots, for programs, as Linux's framebuffer devices have them (linux/fb.h): what it is like, its memory by mmap, or by read and write. There
   is one way it can be, the firmware's, and one picture; how the panel is mounted ("turn=90") is the program's business, as there. So that the text of a terminal
   does not come over it, the program says to that that it draws (KDSETMODE, tty.c). */
#include "fs.h"

static uint64_t bytes(void) { return (uint64_t)boot->fb_pitch * boot->fb_height; }
bool fb_there(void) { return boot->fb_format != FB_NONE && boot->fb_width && boot->fb_phys; }
static uint64_t fb_size(const File *) { return bytes(); }
static uint8_t *dots(void) { return (uint8_t *)(FB_BASE + boot->fb_phys % FB_ALIGN); }
static long fb_read(File *, uint64_t buf, uint64_t n, uint64_t off)
{
    if (off >= bytes()) return 0;
    n = MIN(n, bytes() - off);
    return copy_out(buf, dots() + off, n) ? -EFAULT : (long)n;
}
static long fb_write(File *, uint64_t buf, uint64_t n, uint64_t off)
{
    if (off >= bytes()) return n ? -ENOSPC : 0;
    n = MIN(n, bytes() - off);
    return copy_in(dots() + off, buf, n) ? -EFAULT : (long)n;
}
static long fb_map(File *, uint64_t off, uint64_t len, bool, uint64_t *pa) /* (from the start of the page that it begins in, as Linux does it) */
{
    const uint64_t in = boot->fb_phys % PAGE, all = UP(in + bytes(), PAGE);
    if (off >= all || len > all - off) return -EINVAL;
    return *pa = boot->fb_phys - in + off, 0;
}
typedef struct {
    uint32_t w, h, vw, vh, x, y, bits, grey, colour[4][3] /* red, green, blue, and how much: from which bit, how many, the highest last */, odd, activate, mm_h, mm_w, accel, times[9], rotate, space, none[4];
} Var;
static_assert(sizeof(Var) == 160);
typedef struct {
    char id[16];
    uint64_t start;
    uint32_t len, type, aux, visual;
    uint16_t steps[3];
    uint32_t line;
    uint64_t regs;
    uint32_t regs_len, accel;
    uint16_t can, none[2];
} Fix;
static_assert(sizeof(Fix) == 80);
static long fb_ioctl(File *, uint64_t cmd, uint64_t arg)
{
    const uint32_t blue = boot->fb_format == FB_BGRX ? 0 : 16;
    const Var is = {.w = boot->fb_width, .h = boot->fb_height, .vw = boot->fb_width, .vh = boot->fb_height, .bits = 32, .colour = {{16 - blue, 8}, {8, 8}, {blue, 8}}, .mm_h = ~0u, .mm_w = ~0u};
    Var v;
    switch (cmd) {
    case 0x4600: return copy_out(arg, &is, sizeof is) ? -EFAULT : 0; /* FBIOGET_VSCREENINFO */
    case 0x4601:                                                     /* FBIOPUT_VSCREENINFO: only what it is */
        if (copy_in(&v, arg, sizeof v)) return -EFAULT;
        if (v.w != is.w || v.h != is.h || v.vw > is.vw || v.vh > is.vh || v.bits != is.bits || v.x || v.y || v.grey) return -EINVAL;
        return copy_out(arg, &is, sizeof is) ? -EFAULT : 0;
    case 0x4602: { /* FBIOGET_FSCREENINFO */
        const Fix f = {.id = "firmware", .start = boot->fb_phys, .len = (uint32_t)bytes(), .visual = 2 /* true colour */, .line = boot->fb_pitch};
        return copy_out(arg, &f, sizeof f) ? -EFAULT : 0;
    }
    case 0x4606: return copy_in(&v, arg, sizeof v) ? -EFAULT : v.x || v.y ? -EINVAL : 0; /* FBIOPAN_DISPLAY: there is but the one picture */
    case 0x4611: return arg ? -EINVAL : 0; /* FBIOBLANK: it stays on */
    default: return -ENOTTY;
    }
}
const FileOps fb_ops = {.name = "fb0", .seek = true, .read = fb_read, .write = fb_write, .ioctl = fb_ioctl, .map = fb_map, .combine = true, .size = fb_size};
