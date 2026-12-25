/* fb: /dev/fb0 as Linux has it (linux/fb.h): what the screen is like, its dots by mmap, read and write; and a terminal that is told that a program draws (KDSETMODE).
   What it changes on the screen it puts back. */
#if !__has_include(<linux/fb.h>)
int main(void) { return 0; } /* (mcc's library has no such file) */
#else
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/kd.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static int bad;
#define CHECK(x) ((x) ? (void)0 : (void)(bad++, printf("fb: not so: %s (line %d, errno %d)\n", #x, __LINE__, errno)))
#define FAILS(x, e) (errno = 0, (x) == -1 && errno == (e))
int main(void)
{
    enum { N = 64 };
    struct fb_var_screeninfo v, w;
    struct fb_fix_screeninfo f;
    struct stat s;
    unsigned char was[N], now[N], line[128] = "";
    setbuf(stdout, 0);
    const int fd = open("/dev/fb0", O_RDWR);
    CHECK(fd >= 0);
    if (fd < 0) return 1;
    CHECK(!fstat(fd, &s) && S_ISCHR(s.st_mode) && s.st_rdev == (29 << 8) && (s.st_mode & 0777) == 0660);
    CHECK(!ioctl(fd, FBIOGET_VSCREENINFO, &v) && !ioctl(fd, FBIOGET_FSCREENINFO, &f));
    CHECK(v.xres && v.yres && v.bits_per_pixel == 32 && v.green.offset == 8 && v.red.offset + v.blue.offset == 16 && v.red.length == 8 && f.visual == FB_VISUAL_TRUECOLOR && f.line_length >= 4 * v.xres && f.smem_len == f.line_length * v.yres);
    w = v, CHECK(!ioctl(fd, FBIOPUT_VSCREENINFO, &w)), w.xres++, CHECK(FAILS(ioctl(fd, FBIOPUT_VSCREENINFO, &w), EINVAL));
    w = v, CHECK(!ioctl(fd, FBIOPAN_DISPLAY, &w)), w.yoffset = 1, CHECK(FAILS(ioctl(fd, FBIOPAN_DISPLAY, &w), EINVAL)), CHECK(FAILS(ioctl(fd, 0x46ff, 0), ENOTTY));
    const size_t in = f.smem_start % 4096, all = (in + f.smem_len + 4095) & ~(size_t)4095;
    unsigned char *m = mmap(0, all, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(m != MAP_FAILED && FAILS((long)mmap(0, all + 4096, PROT_READ, MAP_SHARED, fd, 0), EINVAL) && FAILS((long)mmap(0, 4096, PROT_READ, MAP_PRIVATE, fd, 0), EINVAL));
    if (m != MAP_FAILED) {
        const off_t at = f.smem_len - f.line_length + 4 * v.xres - N; /* the last dots there are to be seen */
        volatile unsigned char *p = m + in + at;
        CHECK(pread(fd, was, N, at) == N);
        for (int i = 0; i < N; i++) p[i] = (unsigned char)(3 * i + 1);
        __sync_synchronize();
        CHECK(pread(fd, now, N, at) == N);
        for (int i = 0; i < N; i++)
            if ((i & 3) != 3 && now[i] != (unsigned char)(3 * i + 1)) { CHECK(!"what is written there is there"); break; }
        CHECK(pwrite(fd, was, N, at) == N && !memcmp((const void *)p, was, 3));
        munmap(m, all);
    }
    CHECK(pread(fd, now, N, f.smem_len) == 0 && FAILS(pwrite(fd, now, N, f.smem_len), ENOSPC) && pread(fd, now, N, f.smem_len - 8) == 8);
    const int t = open("/dev/tty9", O_RDWR | O_NOCTTY);
    int mode = -1;
    CHECK(t >= 0 && !ioctl(t, KDGETMODE, &mode) && mode == KD_TEXT && !ioctl(t, KDSETMODE, KD_GRAPHICS) && !ioctl(t, KDGETMODE, &mode) && mode == KD_GRAPHICS);
    CHECK(write(t, "kept\n", 5) == 5 && FAILS(ioctl(t, KDSETMODE, 4), EINVAL) && !ioctl(t, KDSETMODE, KD_TEXT) && !ioctl(t, KDGETMODE, &mode) && mode == KD_TEXT);
    const int c = open("/sys/class/graphics/fb0/dev", O_RDONLY);
    CHECK(c >= 0 && read(c, line, sizeof line - 1) == 5 && !memcmp(line, "29:0\n", 5));
    printf(bad ? "fb: %d not so\n" : "fb: ok\n", bad);
    return bad != 0;
}
#endif
