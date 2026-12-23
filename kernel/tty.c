/* Terminals. The console: output goes to the serial port and the screen, and input is whatever is typed at that port or a keyboard, or
   sent to the network console. And pseudo-terminals: a program (a terminal window, sshd, script) opens /dev/ptmx, and has at that file what a
   person has at a terminal: it reads what is written to /dev/pts/N, and what it writes is typed there. Both do what programs expect of a
   Unix terminal: by default a line at a time, echoed, with keys to erase and to end a file; or key by key when a program (an editor,
   a shell with line editing) turns that off through termios. A session has at most one terminal and a terminal one session; the keys ^C, ^\ and ^Z
   signal the process group in the foreground, and a group in the background that reads is stopped. */
#include "fs.h"

enum { ISTRIP = 0x20, INLCR = 0x40, IGNCR = 0x80, ICRNL = 0x100, IXON = 0x400, IUTF8 = 0x4000, /* iflag */
       OPOST = 1, ONLCR = 4, OCRNL = 8, /* oflag */
       ISIG = 1, ICANON = 2, ECHO = 8, ECHOE = 0x10, ECHOK = 0x20, ECHONL = 0x40, NOFLSH = 0x80, TOSTOP = 0x100, ECHOCTL = 0x200, ECHOKE = 0x800, IEXTEN = 0x8000, /* lflag */
       VINTR = 0, VQUIT = 1, VERASE = 2, VKILL = 3, VEOF = 4, VTIME = 5, VMIN = 6, VSTART = 8, VSTOP = 9, VSUSP = 10, VEOL = 11, VWERASE = 14, VLNEXT = 15, VEOL2 = 16,
       O_NONBLOCK = 0x800, O_NOCTTY = 0x100, SIGHUP = 1, SIGCONT = 18, SIGTTIN = 21, SIGTTOU = 22, SIGWINCH = 28,
       OUT = 16384 /* bytes on their way to a master */, ORDER = 2, END = 0x100 /* in `buf`: here a file or a line without \n ends */, NPTS = 1024 };
typedef struct {
    uint32_t iflag, oflag, cflag, lflag;
    uint8_t line, cc[19];
    uint32_t ispeed, ospeed; /* in the second, longer form of the structure only */
} Termios;
struct Tty {
    atomic_int refs;
    int index; /* /dev/pts/N; -1: the console */
    Spin lock;
    WaitQ wait, room; /* for something to read; for room to write in, at either end */
    Termios t;
    char line[4096]; /* being typed, not yet a line */
    uint16_t buf[4096]; /* ready to be read; with ENDs between when it is by lines */
    uint32_t nline, head, n;
    uint32_t came, went; /* for poll's stamps */
    bool quote;   /* the next key is itself, whatever it is (^V) */
    bool stopped; /* ^S */
    int sid, pgrp; /* the session whose terminal it is, or 0; whom ^C and its like signal: the foreground process group */
    uint16_t winsz[4]; /* rows, columns, and their size in pixels */
    /* a pseudo-terminal's other end */
    char *out;
    uint32_t ohead, no;
    int slaves;   /* times the terminal itself is open */
    bool gone;    /* it was, and is no more */
    bool hung;    /* the master is closed: the end of it */
    bool locked;  /* nobody may open it yet */
    bool packets; /* each read says first of what kind it is (TIOCPKT) */
};
#define PLAIN {.iflag = ICRNL | IXON, .oflag = OPOST | ONLCR, .cflag = 0xbf /* 8 bits, 38400 */, .lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE | IEXTEN, \
               .cc = {3, 28, 127, 21, 4, 0, 1, 0, 17, 19, 26, 0, 18, 15, 23, 22, 0}, .ispeed = 38400, .ospeed = 38400}
static Tty console = {.refs = 1, .index = -1, .t = PLAIN, .winsz = {24, 80}};
static Spin ptys_lock;
static Tty *ptys[NPTS];

static Tty *tty_ref(Tty *y)
{
    atomic_fetch_add(&y->refs, 1);
    return y;
}
void tty_put(Tty *y)
{
    if (!y || atomic_fetch_sub(&y->refs, 1) != 1) return;
    uint64_t f = spin_lock(&ptys_lock);
    ptys[y->index] = nullptr;
    spin_unlock(&ptys_lock, f);
    page_free(V2P(y->out), ORDER), kfree(y);
}
static uint32_t oroom(const Tty *y) { return y->hung ? 0 : OUT - y->no; }
static void out(Tty *y, const char *s, size_t n) /* lock held; to the console, or as much as there is room for */
{
    if (y->index < 0) {
        console_write(s, n);
        return;
    }
    for (; n && oroom(y); n--) y->out[(y->ohead + y->no++) % OUT] = *s++;
    y->went++;
    wq_wake(&y->wait, ALL), poll_notify();
}
static size_t cooked(Tty *y, const char *s, size_t n) /* the same with what the terminal makes of it: how much of it there was room for */
{
    size_t i = 0;
    if (y->index < 0 || !(y->t.oflag & OPOST)) { /* (the console makes \r\n by itself) */
        i = y->index < 0 ? n : MIN(n, oroom(y));
        out(y, s, i);
        return i;
    }
    for (size_t from = 0; i < n || from < i;) { /* runs without a \n at once */
        while (i < n && s[i] != '\n' && s[i] != '\r' && i - from < oroom(y)) i++;
        if (i > from) {
            out(y, s + from, i - from), from = i;
            continue;
        }
        if (i == n || oroom(y) < 2) break;
        if (s[i] == '\n' && (y->t.oflag & ONLCR)) out(y, "\r\n", 2);
        else if (s[i] == '\r' && (y->t.oflag & OCRNL)) out(y, "\n", 1);
        else out(y, s + i, 1);
        from = ++i;
    }
    return i;
}
static void echo(Tty *y, char c)
{
    bool ctl = ((uint8_t)c < 32 || c == 127) && c != '\n' && c != '\t';
    if (!(y->t.lflag & ECHO) && !(c == '\n' && (y->t.lflag & ECHONL) && (y->t.lflag & ICANON))) return;
    if (ctl && (y->t.lflag & ECHOCTL)) out(y, (char[]){'^', (char)(c ^ 64)}, 2);
    else cooked(y, &c, 1);
}
static void ready(Tty *y, uint16_t v)
{
    if (y->n < countof(y->buf)) y->buf[(y->head + y->n++) % countof(y->buf)] = v;
}
static void told(Tty *y)
{
    y->came++;
    wq_wake(&y->wait, ALL), poll_notify();
}
static void line_done(Tty *y) /* what is typed is there to be read */
{
    for (uint32_t i = 0; i < y->nline; i++) ready(y, (uint8_t)y->line[i]);
    y->nline = 0;
    told(y);
}
static void drop_input(Tty *y)
{
    y->n = y->nline = 0, y->quote = false;
    wq_wake(&y->room, ALL);
}
static void rub_out(Tty *y) /* the last character that was typed */
{
    char c;
    do c = y->line[--y->nline];
    while (y->nline && (y->t.iflag & IUTF8) && (c & 0xc0) == 0x80);
    if (!(y->t.lflag & ECHO)) return;
    if (!(y->t.lflag & ECHOE)) {
        echo(y, (char)y->t.cc[VERASE]);
        return;
    }
    out(y, "\b \b", 3);
    if (((uint8_t)c < 32 || c == 127) && c != '\t' && (y->t.lflag & ECHOCTL)) out(y, "\b \b", 3);
}
/* A key; y's lock held. Returns the signal that it is, if it is one, for the caller to send once it has let go of the lock. */
static int key(Tty *y, char c)
{
    const Termios *t = &y->t;
#define IS(k) (c && c == (char)t->cc[k])
    if (y->hung) return 0;
    bool plain = y->quote;
    y->quote = false;
    if (t->iflag & ISTRIP) c &= 0x7f;
    if (!plain) {
        if (c == '\r') {
            if (t->iflag & IGNCR) return 0;
            if (t->iflag & ICRNL) c = '\n';
        } else if (c == '\n' && (t->iflag & INLCR))
            c = '\r';
        if ((t->iflag & IXON) && (IS(VSTOP) || IS(VSTART))) {
            y->stopped = IS(VSTOP) && !(y->stopped && IS(VSTART));
            wq_wake(&y->room, ALL), poll_notify();
            return 0;
        }
        int sig = !(t->lflag & ISIG) ? 0 : IS(VINTR) ? 2 : IS(VQUIT) ? 3 : IS(VSUSP) ? 20 : 0;
        if (sig) {
            if (!(t->lflag & NOFLSH)) drop_input(y);
            y->stopped = false, wq_wake(&y->room, ALL);
            echo(y, c);
            return sig;
        }
    }
    if (!(t->lflag & ICANON)) {
        echo(y, c), ready(y, (uint8_t)c), told(y);
        return 0;
    }
    if (!plain) {
        if (IS(VERASE) || c == '\b') {
            if (y->nline) rub_out(y);
            return 0;
        }
        if (IS(VWERASE) && (t->lflag & IEXTEN)) {
            while (y->nline && y->line[y->nline - 1] == ' ') rub_out(y);
            while (y->nline && y->line[y->nline - 1] != ' ') rub_out(y);
            return 0;
        }
        if (IS(VKILL)) {
            while (y->nline) rub_out(y);
            return 0;
        }
        if (IS(VLNEXT) && (t->lflag & IEXTEN)) {
            y->quote = true;
            if ((t->lflag & ECHO) && (t->lflag & ECHOCTL)) out(y, "^\b", 2);
            return 0;
        }
        if (IS(VEOF)) { /* what is typed so far is read at once; nothing typed: the read returns 0 */
            bool end = y->n < countof(y->buf);
            line_done(y);
            if (end) ready(y, END);
            return 0;
        }
    }
    bool eol = !plain && (c == '\n' || IS(VEOL) || (IS(VEOL2) && (t->lflag & IEXTEN)));
    if (y->nline >= sizeof y->line - 1 && !eol) return 0;
    y->line[y->nline++] = c;
    echo(y, c);
    if (eol) {
        line_done(y);
        if (c != '\n') ready(y, END);
    }
    return 0;
}
void tty_input(char c) /* from the serial port's interrupt, a keyboard's, or the network console's */
{
    uint64_t f = spin_lock(&console.lock);
    int sig = key(&console, c), pgrp = console.pgrp;
    spin_unlock(&console.lock, f);
    if (sig && pgrp) proc_kill(nullptr, -pgrp, 0, sig);
}

/* ---- sessions ---- */

static Tty *own_tty(Proc *p) /* its controlling terminal, with a reference; or null */
{
    uint64_t f = spin_lock(&p->sig);
    Tty *y = p->tty && p->tty->sid == p->sid ? tty_ref(p->tty) : nullptr;
    spin_unlock(&p->sig, f);
    return y;
}
Tty *tty_inherit(Proc *p) { return own_tty(p); }
static void own(Proc *p, Tty *y) /* y is p's session's from now on; or, null, nothing is p's */
{
    if (y) {
        uint64_t f = spin_lock(&y->lock);
        y->sid = p->sid, y->pgrp = p->pgid, tty_ref(y);
        spin_unlock(&y->lock, f);
    }
    uint64_t f = spin_lock(&p->sig);
    Tty *old = p->tty;
    p->tty = y;
    spin_unlock(&p->sig, f);
    tty_put(old);
}
void tty_console(Proc *p) { own(p, &console); }
void tty_leave(Proc *p, bool end) /* p has begun a session of its own; or it ends, and with it, if it began it, the session */
{
    Tty *y = own_tty(p);
    if (y && end && p->sid == p->pid) {
        uint64_t f = spin_lock(&y->lock);
        int pgrp = y->sid == p->sid ? y->pgrp : 0;
        if (y->sid == p->sid) y->sid = 0, y->pgrp = 0;
        spin_unlock(&y->lock, f);
        if (pgrp && y->index >= 0) proc_kill(nullptr, -pgrp, 0, SIGHUP), proc_kill(nullptr, -pgrp, 0, SIGCONT);
    }
    tty_put(y);
    own(p, nullptr);
}
void tty_info(Proc *p, int *dev, int *pgrp) /* p->sig held */
{
    Tty *y = p->tty && p->tty->sid == p->sid ? p->tty : nullptr;
    *dev = !y ? 0 : y->index < 0 ? 0x501 : (int)DEV(PTS_MAJOR, (unsigned)y->index);
    *pgrp = y ? y->pgrp : -1;
}
/* What a process of a background group gets for touching its terminal: 0, nothing; or an error, and the group perhaps the signal. */
static long behind(Tty *y, int sig)
{
    Thread *t = this_thread();
    Proc *p = t->proc;
    uint64_t f = spin_lock(&p->sig);
    bool mine = p->tty == y && y->sid == p->sid && y->pgrp && y->pgrp != p->pgid;
    bool deaf = p->act[sig - 1].handler == 1 || (t->sigmask >> (sig - 1) & 1);
    spin_unlock(&p->sig, f);
    if (!mine) return 0;
    if (deaf) return sig == SIGTTOU ? 0 : -EIO;
    if (proc_orphans(p->pgid)) return -EIO;
    proc_kill(nullptr, -p->pgid, 0, sig);
    return -ERESTART;
}

/* ---- the files ---- */

static long tty_read(File *f, uint64_t buf, uint64_t n, uint64_t)
{
    Tty *y = f->priv;
    char tmp[256];
    uint64_t done = 0;
    long r = behind(y, SIGTTIN);
    if (r || !n) return r;
    uint64_t fl = spin_lock(&y->lock), until = 0;
    bool lines = y->t.lflag & ICANON;
    uint32_t min = lines ? 1 : y->t.cc[VMIN], tenths = lines ? 0 : y->t.cc[VTIME], seen = y->n;
    if (!min && tenths) until = now_ns() + tenths * 100000000ull; /* the clock runs from the start; or from the first key */
    min = (uint32_t)MIN(min, n);
    while (y->n < MAX(min, 1u) && !y->hung) {
        if (f->flags & O_NONBLOCK) {
            if (!y->n) r = -EAGAIN;
            break;
        }
        if (!min && !tenths) break;
        if (min && tenths && y->n && (!until || y->n != seen)) until = now_ns() + tenths * 100000000ull;
        seen = y->n;
        int why = wq_wait(&y->wait, &y->lock, until, ATT_SIG | ATT_KILL);
        if (why == TIMEDOUT) break;
        if (why == INTERRUPTED) {
            if (!y->n) r = -ERESTART;
            break;
        }
    }
    bool stop = r;
    while (!stop && done < n && y->n) {
        uint32_t c = 0;
        while (!stop && c < MIN(n - done, sizeof tmp) && y->n) {
            uint16_t v = y->buf[y->head];
            y->head = (y->head + 1) % countof(y->buf), y->n--;
            if (v == END) stop = lines;
            else tmp[c++] = (char)v, stop = lines && v == '\n';
        }
        spin_unlock(&y->lock, fl);
        if (copy_out(buf + done, tmp, c)) r = -EFAULT, stop = true;
        else done += c;
        fl = spin_lock(&y->lock);
    }
    if (lines && !stop && done == n && y->n && y->buf[y->head] == END) y->head = (y->head + 1) % countof(y->buf), y->n--; /* it ended just there */
    if (y->index >= 0) wq_wake(&y->room, ALL), poll_notify();
    spin_unlock(&y->lock, fl);
    return done ? (long)done : r;
}
static long tty_write(File *f, uint64_t buf, uint64_t n, uint64_t)
{
    Tty *y = f->priv;
    char b[256];
    uint64_t done = 0;
    long r = y->t.lflag & TOSTOP ? behind(y, SIGTTOU) : 0;
    while (!r && done < n) {
        size_t c = MIN(n - done, sizeof b), w;
        if (copy_in(b, buf + done, c)) {
            r = -EFAULT;
            break;
        }
        if (y->index < 0 && !y->stopped) { /* (the console has a lock of its own, and is slow) */
            console_write(b, c), done += c;
            continue;
        }
        uint64_t fl = spin_lock(&y->lock);
        w = y->hung || y->stopped ? 0 : cooked(y, b, c);
        if (y->hung) r = -EIO;
        else if (!w && (f->flags & O_NONBLOCK)) r = -EAGAIN;
        else if (!w && wq_wait(&y->room, &y->lock, 0, ATT_SIG | ATT_KILL) == INTERRUPTED) r = -ERESTART;
        spin_unlock(&y->lock, fl);
        done += w;
    }
    return done ? (long)done : r;
}
static uint32_t tty_poll(File *f, uint32_t *stamp)
{
    Tty *y = f->priv;
    uint64_t fl = spin_lock(&y->lock);
    uint32_t m = (y->index < 0 || oroom(y) >= 256 ? POLLOUT : 0) | (y->n ? POLLIN : 0) | (y->hung ? POLLIN | POLLHUP | POLLERR : 0);
    if (y->stopped) m &= ~(uint32_t)POLLOUT;
    stamp[0] = y->came, stamp[1] = 0;
    spin_unlock(&y->lock, fl);
    return m;
}
static void tty_close(File *f)
{
    Tty *y = f->priv;
    if (!y) return;
    uint64_t fl = spin_lock(&y->lock);
    if (!--y->slaves) y->gone = true, y->went++, wq_wake(&y->wait, ALL);
    spin_unlock(&y->lock, fl);
    poll_notify(), tty_put(y);
}

static long ptm_read(File *f, uint64_t buf, uint64_t n, uint64_t)
{
    Tty *y = f->priv;
    long r = 0;
    if (!n) return 0;
again:;
    uint64_t fl = spin_lock(&y->lock);
    while (!y->no && !r)
        if (y->gone) r = -EIO;
        else if (f->flags & O_NONBLOCK) r = -EAGAIN;
        else if (wq_wait(&y->wait, &y->lock, 0, ATT_SIG | ATT_KILL) == INTERRUPTED) r = -ERESTART;
    if (!r) {
        uint32_t kind = y->packets, c, c1; /* a zero first: what comes is data */
        c = (uint32_t)MIN(n - kind, y->no), c1 = MIN(c, OUT - y->ohead);
        if ((kind && copy_out(buf, "", 1)) || copy_out(buf + kind, y->out + y->ohead, c1) || copy_out(buf + kind + c1, y->out, c - c1)) {
            spin_unlock(&y->lock, fl);
            if (ureach(buf, c + kind)) goto again;
            return -EFAULT;
        }
        y->ohead = (y->ohead + c) % OUT, y->no -= c, r = c + kind;
        wq_wake(&y->room, ALL), poll_notify();
    }
    spin_unlock(&y->lock, fl);
    return r;
}
static bool takes(const Tty *y) { return y->n + y->nline + 8 < countof(y->buf) || ((y->t.lflag & ICANON) && !y->n); } /* (a line that is too long loses its rest) */
static long ptm_write(File *f, uint64_t buf, uint64_t n, uint64_t)
{
    Tty *y = f->priv;
    uint64_t done = 0;
    long r = 0;
    while (!r && done < n) {
        char b[128];
        size_t c = MIN(n - done, sizeof b), i = 0;
        if (copy_in(b, buf + done, c)) {
            r = -EFAULT;
            break;
        }
        uint64_t fl = spin_lock(&y->lock);
        int sig = 0, pgrp;
        while (i < c && !sig && takes(y)) sig = key(y, b[i++]);
        pgrp = y->pgrp;
        if (!i && (f->flags & O_NONBLOCK)) r = -EAGAIN;
        else if (!i && wq_wait(&y->room, &y->lock, 0, ATT_SIG | ATT_KILL) == INTERRUPTED) r = -ERESTART;
        spin_unlock(&y->lock, fl);
        if (sig && pgrp) proc_kill(nullptr, -pgrp, 0, sig);
        done += i;
    }
    return done ? (long)done : r;
}
static uint32_t ptm_poll(File *f, uint32_t *stamp)
{
    Tty *y = f->priv;
    uint64_t fl = spin_lock(&y->lock);
    uint32_t m = (takes(y) ? POLLOUT : 0) | (y->no ? POLLIN : 0) | (y->gone ? POLLHUP : 0);
    stamp[0] = y->went, stamp[1] = 0;
    spin_unlock(&y->lock, fl);
    return m;
}
static void ptm_close(File *f)
{
    Tty *y = f->priv;
    if (!y) return;
    dev_pts(y->index, 0, true);
    uint64_t fl = spin_lock(&y->lock);
    int pgrp = y->pgrp, sid = y->sid;
    y->hung = true, y->came++;
    wq_wake(&y->wait, ALL), wq_wake(&y->room, ALL);
    spin_unlock(&y->lock, fl);
    poll_notify();
    if (sid) proc_kill(nullptr, sid, 0, SIGHUP), proc_kill(nullptr, sid, 0, SIGCONT); /* the line is dead */
    if (pgrp && pgrp != sid) proc_kill(nullptr, -pgrp, 0, SIGHUP), proc_kill(nullptr, -pgrp, 0, SIGCONT);
    tty_put(y);
}

static long set_size(Tty *y, const uint16_t w[4])
{
    uint64_t f = spin_lock(&y->lock);
    int pgrp = memcmp(y->winsz, w, sizeof y->winsz) ? y->pgrp : 0;
    memcpy(y->winsz, w, sizeof y->winsz);
    spin_unlock(&y->lock, f);
    if (pgrp) proc_kill(nullptr, -pgrp, 0, SIGWINCH);
    return 0;
}
static long tty_ioctl(File *file, uint64_t cmd, uint64_t arg)
{
    Tty *y = file->priv;
    Proc *p = this_thread()->proc;
    bool master = file->ops == &ptm_ops, mine;
    Termios t;
    uint16_t w[4];
    char path[24];
    uint64_t f = spin_lock(&p->sig);
    long r = 0;
    int v;
    mine = p->tty == y && y->sid == p->sid;
    spin_unlock(&p->sig, f);
    switch (cmd) {
    case 0x5401: /* TCGETS */
    case 0x802c542a: /* TCGETS2 */
        f = spin_lock(&y->lock), t = y->t, spin_unlock(&y->lock, f);
        return copy_out(arg, &t, cmd == 0x5401 ? 36 : 44);
    case 0x5402: case 0x5403: case 0x5404: /* TCSETS, and after output has drained, and with pending input dropped */
    case 0x402c542b: case 0x402c542c: case 0x402c542d:
        if (!master && (r = behind(y, SIGTTOU))) return r;
        f = spin_lock(&y->lock), t = y->t, spin_unlock(&y->lock, f);
        if (copy_in(&t, arg, cmd < 0x6000 ? 36 : 44)) return -EFAULT;
        f = spin_lock(&y->lock);
        if ((cmd & 0xff) == 0x04 || (cmd & 0xff) == 0x2d) drop_input(y);
        if ((y->t.lflag & ICANON) && !(t.lflag & ICANON)) line_done(y); /* half a line is input now */
        y->t = t;
        if (!(t.iflag & IXON)) y->stopped = false, wq_wake(&y->room, ALL);
        spin_unlock(&y->lock, f);
        return 0;
    case 0x5409: case 0x5425: return 0; /* TCSBRK, TCSBRKP: all is out already */
    case 0x540a: /* TCXONC */
        f = spin_lock(&y->lock);
        if (arg < 2) y->stopped = !arg, wq_wake(&y->room, ALL);
        spin_unlock(&y->lock, f);
        return arg > 3 ? -EINVAL : 0;
    case 0x540b: /* TCFLSH */
        f = spin_lock(&y->lock);
        if (arg != 1 && !master) drop_input(y);
        if (arg != 0 && y->index >= 0) y->no = 0, wq_wake(&y->room, ALL);
        spin_unlock(&y->lock, f);
        return arg > 2 ? -EINVAL : 0;
    case 0x540c: case 0x540d: return 0; /* TIOCEXCL, TIOCNXCL */
    case 0x540e: /* TIOCSCTTY */
        if (mine) return 0;
        if (master || p->sid != p->pid || (y->sid && arg != 1)) return -EPERM;
        Tty *has = own_tty(p);
        tty_put(has);
        if (has) return -EPERM;
        own(p, y);
        return 0;
    case 0x5422: /* TIOCNOTTY */
        if (!mine) return -ENOTTY;
        tty_leave(p, p->sid == p->pid);
        return 0;
    case 0x540f: /* TIOCGPGRP */
        if (!mine && !master) return -ENOTTY;
        return copy_out(arg, &y->pgrp, 4);
    case 0x5410: /* TIOCSPGRP */
        if (!mine) return -ENOTTY;
        if ((r = behind(y, SIGTTOU))) return r;
        if (copy_in(&v, arg, 4)) return -EFAULT;
        if (v <= 0) return -EINVAL;
        if ((r = proc_group_in(v, p->sid))) return r;
        f = spin_lock(&y->lock), y->pgrp = v, spin_unlock(&y->lock, f);
        return 0;
    case 0x5429: /* TIOCGSID */
        if ((!mine && !master) || !y->sid) return -ENOTTY;
        return copy_out(arg, &y->sid, 4);
    case 0x5411: return copy_out(arg, &(int){(int)y->no}, 4); /* TIOCOUTQ */
    case 0x5412: return -EIO;                                /* TIOCSTI: nobody types for another */
    case 0x5413: return copy_out(arg, y->winsz, 8);          /* TIOCGWINSZ */
    case 0x5414: return copy_in(w, arg, 8) ? -EFAULT : set_size(y, w);
    case 0x541b: /* FIONREAD */
        f = spin_lock(&y->lock), v = (int)(master ? y->no : y->n), spin_unlock(&y->lock, f);
        return copy_out(arg, &v, 4);
    case 0x5420: /* TIOCPKT */
        if (!master) return -ENOTTY;
        if (copy_in(&v, arg, 4)) return -EFAULT;
        y->packets = v;
        return 0;
    case 0x80045432: return copy_out(arg, &(uint32_t){y->index < 0 ? 0x501 : (uint32_t)DEV(PTS_MAJOR, (unsigned)y->index)}, 4); /* TIOCGDEV */
    }
    if (!master) return -ENOTTY;
    switch (cmd) {
    case 0x80045430: return copy_out(arg, &y->index, 4); /* TIOCGPTN */
    case 0x40045431:                                     /* TIOCSPTLCK */
        if (copy_in(&v, arg, 4)) return -EFAULT;
        y->locked = v;
        return 0;
    case 0x80045439: return copy_out(arg, &(int){y->locked}, 4); /* TIOCGPTLCK */
    case 0x5441:                                                 /* TIOCGPTPEER */
        ksnprintf(path, sizeof path, "/dev/pts/%d", y->index);
        return dev_open(p, path, arg);
    case 0x40045436: /* TIOCSIG */
        if (arg < 1 || arg > 64) return -EINVAL;
        if (y->pgrp) proc_kill(nullptr, -y->pgrp, 0, (int)arg);
        return 0;
    }
    return -ENOTTY;
}
const FileOps tty_ops = {.read = tty_read, .write = tty_write, .ioctl = tty_ioctl, .poll = tty_poll, .close = tty_close};
const FileOps ptm_ops = {.read = ptm_read, .write = ptm_write, .ioctl = tty_ioctl, .poll = ptm_poll, .close = ptm_close};

static long ptm_open(File *f)
{
    Tty *y = kzalloc(sizeof *y);
    uint64_t pa = y ? page_alloc(ORDER) : 0;
    if (!pa) return kfree(y), -ENOMEM;
    y->refs = 1, y->t = (Termios)PLAIN, y->out = P2V(pa), y->locked = true, y->index = 0;
    uint64_t fl = spin_lock(&ptys_lock);
    while (y->index < NPTS && ptys[y->index]) y->index++;
    if (y->index < NPTS) ptys[y->index] = y;
    spin_unlock(&ptys_lock, fl);
    if (y->index == NPTS || !dev_pts(y->index, DEV(PTS_MAJOR, (unsigned)y->index), false)) {
        long r = y->index == NPTS ? -ENOSPC : -ENOMEM;
        fl = spin_lock(&ptys_lock);
        if (y->index < NPTS) ptys[y->index] = nullptr;
        spin_unlock(&ptys_lock, fl);
        page_free(pa, ORDER), kfree(y);
        return r;
    }
    f->priv = y;
    return 0;
}
long tty_open(File *f)
{
    Proc *p = this_thread()->proc;
    uint64_t rdev = f->node->rdev, fl;
    unsigned index = (unsigned)((rdev & 0xff) | (rdev >> 12 & ~0xffull));
    Tty *y;
    if (f->ops == &ptm_ops) return ptm_open(f);
    if (rdev == 0x500) y = p ? own_tty(p) : nullptr;
    else if (rdev == 0x501) y = tty_ref(&console);
    else {
        fl = spin_lock(&ptys_lock), y = index < NPTS ? ptys[index] : nullptr;
        for (int n; y;) { /* one that is just going does not come back */
            if (!(n = atomic_load(&y->refs))) y = nullptr;
            else if (atomic_compare_exchange_weak(&y->refs, &n, n + 1)) break;
        }
        spin_unlock(&ptys_lock, fl);
        if (y && (y->locked || y->hung)) return tty_put(y), -EIO;
    }
    if (!y) return -ENXIO;
    fl = spin_lock(&y->lock);
    y->slaves++, y->gone = false;
    bool take = p && !(f->flags & O_NOCTTY) && y->index >= 0 && !y->sid && p->sid == p->pid;
    spin_unlock(&y->lock, fl);
    f->priv = y;
    if (take) { /* a session without a terminal that opens one that is nobody's has it */
        Tty *has = own_tty(p);
        tty_put(has);
        if (!has) own(p, y);
    }
    return 0;
}

void tty_init(void) { uart_listen(tty_input); }
void tty_screen(void)
{
    if (!uart_present() && fbcon_rows()) set_size(&console, (uint16_t[4]){(uint16_t)fbcon_rows(), (uint16_t)fbcon_cols()});
}
