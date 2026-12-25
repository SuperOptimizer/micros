/* What the kernel itself has said, a record a line, for programs to read: /dev/kmsg (which they can also write to), /proc/kmsg and syslog(2). The console's
   own log (printk.c) has programs' output in it as well. A record here is as /dev/kmsg gives it: "priority,number,microseconds,-;text\n". */
#include "fs.h"

enum { LINE = 1000, O_NONBLOCK = 0x800 };
static Spin lock; /* nothing else is taken with it held: kprintf comes here from anywhere */
static char ring[256 * KiB];
static size_t n;
static uint64_t gone, seq, cleared, taken; /* gone: how much has left it from the front; cleared, taken: syslog's readers' places */
static bool open_line;
static atomic_int readers;
atomic_bool kmsg_news;

static void room(void) /* lock held: for a line; the oldest go */
{
    if (n + LINE + 64 <= sizeof ring) return;
    size_t cut = sizeof ring / 4;
    while (ring[cut - 1] != '\n') cut++;
    memmove(ring, ring + cut, n -= cut), gone += cut;
}
static void begin(int prio)
{
    room();
    n += (size_t)ksnprintf(ring + n, 64, "%d,%lu,%lu,-;", prio, seq++, now_ns() / 1000);
    open_line = true;
}
static void end(void)
{
    ring[n++] = '\n', open_line = false;
    if (atomic_load(&readers)) atomic_store(&kmsg_news, true); /* (sched.c wakes them: here it may not be done) */
}
void kmsg_putc(char c) /* the console's own lock is held: lines do not mix */
{
    static size_t len;
    uint64_t f = spin_lock(&lock);
    if (!open_line && c != '\n') begin(6), len = 0;
    if (open_line && (c == '\n' || len == LINE)) end();
    else if (c != '\n') ring[n++] = c, len++;
    spin_unlock(&lock, f);
}
static size_t next(uint64_t *pos, char *buf, size_t cap, bool *lost) /* the record at *pos, which moves on; 0: there is none yet, or it is longer than cap (then *pos stays) */
{
    size_t len = 0;
    uint64_t f = spin_lock(&lock);
    if (*pos < gone) *pos = gone, *lost = true;
    size_t at = (size_t)(*pos - gone);
    while (at + len < n && ring[at + len] != '\n') len++;
    len = at + len < n ? len + 1 : 0;
    if (len && len <= cap) memcpy(buf, ring + at, len), *pos += len;
    spin_unlock(&lock, f);
    return len;
}
static size_t as_text(char *to, size_t cap, const char *rec, size_t len) /* "<priority>[seconds] text\n" */
{
    uint64_t v[3] = {0};
    size_t i = 0;
    for (int k = 0; k < 3; k++, i++)
        for (; rec[i] >= '0' && rec[i] <= '9'; i++) v[k] = v[k] * 10 + (uint64_t)(rec[i] - '0');
    while (i < len && rec[i] != ';') i++;
    int head = ksnprintf(to, cap, "<%lu>[%5lu.%06lu] ", v[0], v[2] / 1000000, v[2] % 1000000);
    size_t body = len - ++i;
    memcpy(to + head, rec + i, body);
    return (size_t)head + body;
}

static long kread(File *f, uint64_t buf, uint64_t cap, uint64_t)
{
    char *t = kmalloc(LINE + 64);
    long r = 0;
    if (!t) return -ENOMEM;
    while (!r) {
        uint64_t gen = poll_begin(), pos = (uint64_t)f->priv;
        bool lost = false;
        size_t len = next(&pos, t, LINE + 64, &lost);
        if (lost && f->ops == &kmsg_ops) r = -EPIPE, f->priv = (void *)gone; /* (that some are missed is said once) */
        else if (len > cap && f->ops == &kmsg_ops) r = -EINVAL;
        else if (len && f->ops == &kmsg_ops) r = copy_out(buf, t, len) ? -EFAULT : (f->priv = (void *)pos, (long)len);
        else if (len) {
            char *u = kmalloc(LINE + 96);
            size_t m = u ? as_text(u, LINE + 96, t, len) : 0;
            r = !u ? -ENOMEM : m > cap ? -EINVAL : copy_out(buf, u, m) ? -EFAULT : (f->priv = (void *)pos, (long)m);
            kfree(u);
        } else if (f->flags & O_NONBLOCK) r = -EAGAIN;
        else if (poll_sleep(gen, 0) == INTERRUPTED) r = -ERESTART;
    }
    kfree(t);
    return r;
}
static long kmany(File *f, void *w, uint64_t len, bool write) /* "<priority>text": a record */
{
    char t[LINE + 1];
    size_t m = MIN(len, LINE), i = 0;
    int prio = 12; /* a user's, a warning */
    if (!write) return -ENOSYS;
    if (f->ops != &kmsg_ops) return -EINVAL;
    if (where_move(w, (uint8_t *)t, m, false)) return -EFAULT;
    t[m] = 0;
    if (t[0] == '<') {
        int v = 0;
        for (i = 1; t[i] >= '0' && t[i] <= '9' && i < 5; i++) v = v * 10 + t[i] - '0';
        if (t[i] == '>') prio = v >> 3 ? v : v | 8, i++;
        else i = 0;
    }
    while (m > i && t[m - 1] == '\n') m--;
    uint64_t fl = spin_lock(&lock);
    if (open_line) end(); /* the kernel's own, that is not finished: the rest gets a line of its own */
    begin(prio);
    for (; i < m; i++) ring[n++] = t[i] == '\n' ? ' ' : t[i];
    end();
    spin_unlock(&lock, fl);
    poll_notify();
    return (long)len;
}
static uint32_t kpoll(File *f, uint32_t *stamp)
{
    uint64_t fl = spin_lock(&lock), at = MAX((uint64_t)f->priv, gone), whole = n;
    while (whole && ring[whole - 1] != '\n') whole--;
    uint32_t m = at < gone + whole ? POLLIN : 0;
    stamp[0] = (uint32_t)seq, stamp[1] = 0;
    spin_unlock(&lock, fl);
    return m | POLLOUT;
}
static long kwrite(File *f, uint64_t buf, uint64_t len, uint64_t) { return kmany(f, &(Where){.at = buf, .left = len}, len, true); }
static void kclose(File *) { atomic_fetch_sub(&readers, 1); }
const FileOps kmsg_ops = {.seek = true, .read = kread, .write = kwrite, .poll = kpoll, .close = kclose, .many = kmany}, kmsg_text_ops = {.read = kread, .write = kwrite, .poll = kpoll, .close = kclose};
void kmsg_open(void) { atomic_fetch_add(&readers, 1); }
long kmsg_seek(File *f, uint64_t off, uint64_t whence)
{
    if (off) return -ESPIPE;
    if (whence != 0 && whence != 2 && whence != 3) return -EINVAL;
    uint64_t fl = spin_lock(&lock);
    f->priv = (void *)(whence == 0 ? gone : whence == 2 ? gone + n : MAX(gone, cleared)); /* the first, the end, the first since SYSLOG_ACTION_CLEAR */
    spin_unlock(&lock, fl);
    return 0;
}

long sys_syslog(int what, uint64_t buf, int64_t len)
{
    enum { CLOSE, OPEN, READ, READ_ALL, READ_CLEAR, CLEAR, OFF, ON, LEVEL, UNREAD, SIZE };
    if (what < CLOSE || what > SIZE) return -EINVAL;
    if (what == SIZE) return sizeof ring;
    if (what == LEVEL && (len < 1 || len > 8)) return -EINVAL;
    if (what != READ_ALL && !can(CAP_SYS_ADMIN) && !can(CAP_SYSLOG)) return -EPERM;
    if (what == READ || what == READ_ALL || what == READ_CLEAR) {
        if (!buf || len < 0) return -EINVAL;
        if (!len) return 0;
        char *t = kmalloc(LINE + 64), *u = kmalloc(LINE + 96);
        uint64_t pos = what == READ ? taken : cleared, all = 0;
        long r = t && u ? 0 : -ENOMEM;
        bool lost = false;
        size_t m, had;
        for (uint64_t at = pos; !r && what != READ && (m = next(&at, t, LINE + 64, &lost));) all += as_text(u, LINE + 96, t, m); /* the last that fit */
        for (; !r && what != READ && all > (uint64_t)len && (m = next(&pos, t, LINE + 64, &lost));) all -= as_text(u, LINE + 96, t, m);
        for (had = 0; !r; had += m) {
            uint64_t gen = poll_begin(), was = pos;
            if (!(m = next(&pos, t, LINE + 64, &lost))) {
                if (what != READ || had) break;
                atomic_fetch_add(&readers, 1);
                int why = poll_sleep(gen, 0);
                atomic_fetch_sub(&readers, 1);
                if (why == INTERRUPTED) r = -ERESTART;
                continue;
            }
            m = as_text(u, LINE + 96, t, m);
            if (had + m > (uint64_t)len) {
                pos = was;
                break;
            }
            if (copy_out(buf + had, u, m)) r = -EFAULT;
        }
        if (!r && what == READ) taken = pos;
        if (!r && what == READ_CLEAR) cleared = pos;
        kfree(t), kfree(u);
        return r ? r : (long)had;
    }
    uint64_t fl = spin_lock(&lock);
    if (what == CLEAR) cleared = gone + n;
    long r = what == UNREAD ? (long)(gone + n - MAX(taken, gone)) : 0; /* (how much of it goes to the console is not to be chosen) */
    spin_unlock(&lock, fl);
    return r;
}
