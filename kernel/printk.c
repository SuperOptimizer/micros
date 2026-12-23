/* The console: formatted output to the serial port and the framebuffer, and what a panic prints. */
#include "k.h"

static Spin print_lock;
atomic_int panicking;
/* Everything the console has shown, from the first line: the screen keeps a page of it and a serial port may not be
   there. When it is full the oldest half goes. */
static char klog[512 * KiB];
static size_t klog_n;
static uint64_t klog_gone; /* how much has left it from the front */
size_t klog_read(size_t off, char *buf, size_t n)
{
    uint64_t f = spin_lock(&print_lock);
    n = off < klog_n ? MIN(n, klog_n - off) : 0;
    memcpy(buf, klog + off, n);
    spin_unlock(&print_lock, f);
    return n;
}
/* The same for a reader that follows the log: from *pos, counted from boot, which moves past what was copied (and
   past what was lost, if the reader fell that far behind). */
size_t klog_since(uint64_t *pos, char *buf, size_t n)
{
    uint64_t f = spin_lock(&print_lock);
    if (*pos < klog_gone) *pos = klog_gone;
    size_t at = (size_t)(*pos - klog_gone);
    n = at < klog_n ? MIN(n, klog_n - at) : 0;
    memcpy(buf, klog + at, n);
    *pos += n;
    spin_unlock(&print_lock, f);
    return n;
}
uint64_t klog_end(void) { return klog_gone + klog_n; } /* (read without the lock: a reader that is a line late looks again) */
static void klog_putc(char c)
{
    if (klog_n == sizeof klog) memmove(klog, klog + sizeof klog / 2, klog_n -= sizeof klog / 2), klog_gone += sizeof klog / 2;
    klog[klog_n++] = c;
}

typedef struct {
    char *buf; /* null: the console */
    size_t n, cap;
} Out;

static void console_putc(char c, bool ours)
{
    static bool mid; /* inside a line: each of the kernel's own starts with the time since boot */
    if (ours && !mid && c != '\n') {
        char t[24];
        uint64_t us = now_ns() / 1000;
        int n = ksnprintf(t, sizeof t, "[%4lu.%06lu] ", us / 1000000, us % 1000000);
        for (int i = 0; i < n; i++) uart_putc(t[i]), fbcon_putc(t[i]), klog_putc(t[i]);
    }
    mid = c != '\n';
    if (ours) kmsg_putc(c);
    uart_putc(c);
    fbcon_putc(c);
    klog_putc(c);
}
static void put(Out *o, char c)
{
    if (!o->buf)
        console_putc(c, true);
    else if (o->n + 1 < o->cap)
        o->buf[o->n] = c;
    o->n++;
}
static void put_num(Out *o, uint64_t v, unsigned base, bool neg, int width, bool zero, bool left, bool upper)
{
    char t[24];
    int n = 0;
    do t[n++] = (upper ? "0123456789ABCDEF" : "0123456789abcdef")[v % base];
    while (v /= base);
    int pad = width - n - neg;
    if (!left && !zero)
        for (; pad > 0; pad--) put(o, ' ');
    if (neg) put(o, '-');
    if (!left)
        for (; pad > 0; pad--) put(o, '0');
    while (n) put(o, t[--n]);
    for (; pad > 0; pad--) put(o, ' ');
}
/* %[-][0][width][.precision, for s][l|ll|z] d i u x X o p s c % */
static void vfmt(Out *o, const char *f, va_list ap)
{
    for (; *f; f++) {
        if (*f != '%') {
            put(o, *f);
            continue;
        }
        bool left = false, zero = false;
        int width = 0, lng = 0;
        for (f++; *f == '-' || *f == '0'; f++) *f == '-' ? (left = true) : (zero = true);
        for (; *f >= '0' && *f <= '9'; f++) width = width * 10 + *f - '0';
        int prec = -1; /* %.4s: at most that much of the string, which then need not end */
        if (*f == '.')
            for (prec = 0, f++; *f >= '0' && *f <= '9'; f++) prec = prec * 10 + *f - '0';
        for (; *f == 'l' || *f == 'z'; f++) lng++;
        switch (*f) {
        case 'd': case 'i': {
            int64_t v = lng ? va_arg(ap, int64_t) : va_arg(ap, int);
            put_num(o, v < 0 ? -(uint64_t)v : (uint64_t)v, 10, v < 0, width, zero, left, false);
            break;
        }
        case 'u': put_num(o, lng ? va_arg(ap, uint64_t) : va_arg(ap, unsigned), 10, false, width, zero, left, false); break;
        case 'x': case 'X':
            put_num(o, lng ? va_arg(ap, uint64_t) : va_arg(ap, unsigned), 16, false, width, zero, left, *f == 'X');
            break;
        case 'o': put_num(o, lng ? va_arg(ap, uint64_t) : va_arg(ap, unsigned), 8, false, width, zero, left, false); break;
        case 'p': put_num(o, (uint64_t)va_arg(ap, void *), 16, false, 16, true, false, false); break;
        case 's': {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            int n = 0;
            while ((prec < 0 || n < prec) && s[n]) n++;
            int pad = width - n;
            if (!left)
                for (; pad > 0; pad--) put(o, ' ');
            while (n--) put(o, *s++);
            for (; pad > 0; pad--) put(o, ' ');
            break;
        }
        case 'c': put(o, (char)va_arg(ap, int)); break;
        case '%': put(o, '%'); break;
        case 0: return;
        default: put(o, '%'), put(o, *f);
        }
    }
}

void console_write(const char *s, size_t n)
{
    uint64_t f = spin_lock(&print_lock);
    for (size_t i = 0; i < n; i++) console_putc(s[i], false); /* as the program wrote it */
    spin_unlock(&print_lock, f);
}
void kvprintf(const char *fmt, va_list ap)
{
    Out o = {0};
    uint64_t f = spin_lock(&print_lock);
    vfmt(&o, fmt, ap);
    spin_unlock(&print_lock, f);
}
void kprintf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    kvprintf(fmt, ap);
    va_end(ap);
}
int kvsnprintf(char *buf, size_t n, const char *fmt, va_list ap)
{
    char none;
    Out o = {n ? buf : &none, 0, n};
    vfmt(&o, fmt, ap);
    if (n) buf[o.n < n ? o.n : n - 1] = 0;
    return (int)o.n;
}
int ksnprintf(char *buf, size_t n, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int l = kvsnprintf(buf, n, fmt, ap);
    va_end(ap);
    return l;
}

/* The return addresses up the frame-pointer chain; `llvm-addr2line -f -p -e build/kernel.elf ADDR...` turns them into functions and lines. */
void backtrace(uint64_t rbp)
{
    kprintf("backtrace:");
    for (int i = 0; i < 24 && rbp >= DMAP_BASE && !(rbp & 7); i++) {
        uint64_t *fp = (uint64_t *)rbp;
        if (fp[1] < KERNEL_BASE) break;
        kprintf(" %lx", fp[1]);
        rbp = fp[0];
    }
    kprintf("\n");
}

/* The first processor to get here stops the others and owns the console; any other one, or a fault inside the panic
   itself, just stops. */
void panic_enter(void)
{
    irq_off();
    if (atomic_fetch_add(&panicking, 1))
        for (;;) cpu_halt();
    atomic_store(&print_lock.v, 0); /* whoever held it is not coming back */
    fbcon_hold(false);
    if (ncpu > 1) lapic_ipi_others(VEC_HALT);
}
void panic_exit(void)
{
    netcon_flush(); /* whoever reads the console over the network reads this too */
    if (testing) emu_exit(1);
    for (;;) cpu_halt();
}
void panic(const char *fmt, ...)
{
    panic_enter();
    va_list ap;
    va_start(ap, fmt);
    kprintf("\npanic: ");
    kvprintf(fmt, ap);
    kprintf("\n");
    va_end(ap);
    backtrace((uint64_t)__builtin_frame_address(0));
    panic_exit();
}
