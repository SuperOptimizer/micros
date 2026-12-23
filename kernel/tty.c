/* The terminal: one, which is the console for output and whatever is typed at the serial port or a keyboard, or sent to the network
   console, for input. It does what
   programs expect of a Unix terminal: by default a line at a time, echoed, with erase and end-of-file keys; or key by
   key when a program (an editor, a shell with line editing) turns that off through termios. */
#include "k.h"

enum { ICRNL = 0x100, ISIG = 1, ICANON = 2, ECHO = 8, NOFLSH = 0x80, VINTR = 0, VQUIT = 1, VERASE = 2, VKILL = 3, VEOF = 4, VMIN = 6, VSUSP = 10,
       O_NONBLOCK = 0x800 };
typedef struct {
    uint32_t iflag, oflag, cflag, lflag;
    uint8_t line, cc[19];
    uint32_t ispeed, ospeed; /* in the second, longer form of the structure only */
} Termios;
static struct {
    Spin lock;
    WaitQ wait;
    Termios t;
    char line[1024]; /* being typed, not yet a line */
    char buf[4096];  /* ready to be read */
    uint32_t nline, head, n;
    uint32_t came; /* for poll's stamp */
    int eof; /* ends of file typed and not yet read */
    int pgrp; /* whom ^C and its like signal: the foreground process group */
    uint16_t winsz[4]; /* rows, columns, and their size in pixels */
} tty = {.t = {.iflag = ICRNL, .oflag = 5 /* \n as \r\n, which the console does anyway */, .cflag = 0xbf /* 8 bits, 38400 */, .lflag = ISIG | ICANON | ECHO | 0x8a30,
               .cc = {3, 28, 127, 21, 4, 0, 1, 0, 17, 19, 26, 0, 18, 15, 23, 22}, .ispeed = 38400, .ospeed = 38400},
         .winsz = {24, 80}};

static void echo(const char *s, size_t n)
{
    if (tty.t.lflag & ECHO) console_write(s, n);
}
static void ready(const char *s, uint32_t n) /* lock held */
{
    for (uint32_t i = 0; i < n && tty.n < sizeof tty.buf; i++) tty.buf[(tty.head + tty.n++) % sizeof tty.buf] = s[i];
    tty.came++;
    wq_wake(&tty.wait, ALL);
    poll_notify();
}
void tty_input(char c) /* a key: from the serial port's interrupt, a keyboard's, or the network console's */
{
    uint64_t f = spin_lock(&tty.lock);
    if (c == '\r' && (tty.t.iflag & ICRNL)) c = '\n';
    /* the keys that are not input but signals for whoever has the terminal: ^C, ^\ and ^Z */
    int sig = !(tty.t.lflag & ISIG) || !c ? 0 : c == (char)tty.t.cc[VINTR] ? 2 : c == (char)tty.t.cc[VQUIT] ? 3 : c == (char)tty.t.cc[VSUSP] ? 20 : 0;
    if (sig) {
        int pgrp = tty.pgrp;
        echo((char[]){'^', (char)(c + 64), '\n'}, 3);
        if (!(tty.t.lflag & NOFLSH)) tty.n = tty.nline = 0, tty.eof = 0;
        spin_unlock(&tty.lock, f);
        if (pgrp) proc_kill(nullptr, -pgrp, 0, sig);
        return;
    }
    if (!(tty.t.lflag & ICANON)) {
        echo(&c, 1);
        ready(&c, 1);
    } else if (c == (char)tty.t.cc[VERASE] || c == '\b') {
        if (tty.nline) tty.nline--, echo("\b \b", 3);
    } else if (c == (char)tty.t.cc[VKILL]) {
        while (tty.nline) tty.nline--, echo("\b \b", 3);
    } else if (c == (char)tty.t.cc[VEOF]) { /* what is typed so far is read at once; nothing typed: the read returns 0 */
        if (!tty.nline) tty.eof++;
        ready(tty.line, tty.nline), tty.nline = 0;
    } else {
        if (tty.nline < sizeof tty.line - 1 || c == '\n') tty.line[tty.nline++] = c, echo(&c, 1);
        if (c == '\n') ready(tty.line, tty.nline), tty.nline = 0;
    }
    spin_unlock(&tty.lock, f);
}

static long tty_read(File *f, uint64_t buf, uint64_t n, uint64_t)
{
    char tmp[256];
    uint32_t c = 0;
    uint64_t fl = spin_lock(&tty.lock);
    bool wait = !(f->flags & O_NONBLOCK) && ((tty.t.lflag & ICANON) || tty.t.cc[VMIN]);
    while (!tty.n && !tty.eof && wait)
        if (wq_wait(&tty.wait, &tty.lock, 0, ATT_SIG | ATT_KILL) == INTERRUPTED) {
            spin_unlock(&tty.lock, fl);
            return -ERESTART;
        }
    if (!tty.n && tty.eof)
        tty.eof--;
    else
        for (; c < MIN(n, sizeof tmp) && tty.n; tty.head = (tty.head + 1) % sizeof tty.buf, tty.n--) {
            tmp[c++] = tty.buf[tty.head];
            if ((tty.t.lflag & ICANON) && tmp[c - 1] == '\n') { /* a line at a time */
                tty.head = (tty.head + 1) % sizeof tty.buf, tty.n--;
                break;
            }
        }
    bool none = !c && !tty.eof && n && !wait && (f->flags & O_NONBLOCK);
    spin_unlock(&tty.lock, fl);
    return none ? -EAGAIN : copy_out(buf, tmp, c) ? -EFAULT : (long)c;
}
static long tty_write(File *, uint64_t buf, uint64_t n, uint64_t)
{
    char b[256];
    for (uint64_t done = 0, c; done < n; done += c) {
        c = MIN(n - done, sizeof b);
        if (copy_in(b, buf + done, c)) return done ? (long)done : -EFAULT;
        console_write(b, c);
    }
    return (long)n;
}
static long tty_ioctl(File *, uint64_t cmd, uint64_t arg)
{
    Proc *p = this_thread()->proc;
    Termios t;
    uint64_t f;
    long r = 0;
    int v;
    switch (cmd) {
    case 0x5401: /* TCGETS */
    case 0x802c542a: /* TCGETS2 */
        f = spin_lock(&tty.lock), t = tty.t, spin_unlock(&tty.lock, f);
        return copy_out(arg, &t, cmd == 0x5401 ? 36 : 44);
    case 0x5402: case 0x5403: case 0x5404: /* TCSETS, and after output has drained, and with pending input dropped */
    case 0x402c542b: case 0x402c542c: case 0x402c542d:
        f = spin_lock(&tty.lock), t = tty.t, spin_unlock(&tty.lock, f);
        if (copy_in(&t, arg, cmd < 0x6000 ? 36 : 44)) return -EFAULT;
        f = spin_lock(&tty.lock);
        if ((tty.t.lflag & ICANON) && !(t.lflag & ICANON)) ready(tty.line, tty.nline), tty.nline = 0; /* half a line is input now */
        tty.t = t;
        if ((cmd & 0xff) == 0x04 || (cmd & 0xff) == 0x2d) tty.n = tty.nline = 0, tty.eof = 0;
        spin_unlock(&tty.lock, f);
        return 0;
    case 0x540b: /* TCFLSH */
        f = spin_lock(&tty.lock);
        if (arg != 1) tty.n = tty.nline = 0, tty.eof = 0;
        spin_unlock(&tty.lock, f);
        return 0;
    case 0x540e: case 0x5422: return 0; /* TIOCSCTTY, TIOCNOTTY: there is one terminal and it is everybody's */
    case 0x540f: v = tty.pgrp ? tty.pgrp : p->pgid; return copy_out(arg, &v, 4);                  /* TIOCGPGRP */
    case 0x5410: r = copy_in(&v, arg, 4); if (!r) tty.pgrp = v; return r;                          /* TIOCSPGRP */
    case 0x5429: return copy_out(arg, &p->sid, 4);                                                /* TIOCGSID */
    case 0x5413: return copy_out(arg, tty.winsz, 8);                                              /* TIOCGWINSZ */
    case 0x5414:                                                                                  /* TIOCSWINSZ */
        if ((r = copy_in(tty.winsz, arg, 8))) return r;
        if (tty.pgrp) proc_kill(nullptr, -tty.pgrp, 0, 28 /* SIGWINCH */);
        return 0;
    case 0x541b: v = (int)tty.n; return copy_out(arg, &v, 4);                                     /* FIONREAD */
    default: return -ENOTTY;
    }
}
static uint32_t tty_poll(File *, uint32_t *stamp)
{
    uint64_t f = spin_lock(&tty.lock);
    uint32_t m = POLLOUT | (tty.n || tty.eof ? POLLIN : 0);
    stamp[0] = tty.came, stamp[1] = 0;
    spin_unlock(&tty.lock, f);
    return m;
}
const FileOps tty_ops = {.read = tty_read, .write = tty_write, .ioctl = tty_ioctl, .poll = tty_poll};
void tty_init(void) { uart_listen(tty_input); }
void tty_screen(void)
{
    if (uart_present() || !fbcon_rows()) return;
    uint64_t f = spin_lock(&tty.lock);
    tty.winsz[0] = (uint16_t)fbcon_rows(), tty.winsz[1] = (uint16_t)fbcon_cols();
    int pgrp = tty.pgrp;
    spin_unlock(&tty.lock, f);
    if (pgrp) proc_kill(nullptr, -pgrp, 0, 28 /* SIGWINCH */);
}
void tty_foreground(int pgid)
{
    uint64_t f = spin_lock(&tty.lock);
    tty.pgrp = pgid;
    spin_unlock(&tty.lock, f);
}
int tty_group(void) { return *(volatile int *)&tty.pgrp; }
