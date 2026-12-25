/* input: /dev/input/event* as Linux has it (evdev). The kernel's test makes a "test pad" and a "test screen"; what is written to one it says, as if it had happened.
     input all     everything
     input wait    reads until the device is gone
     input none    neither is there */
#if !__has_include(<linux/input.h>)
int main(void) { return 0; } /* (mcc's library has no such file) */
#else
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int bad;
#define CHECK(x) ((x) ? (void)0 : (void)(bad++, printf("input: not so: %s (line %d, errno %d)\n", #x, __LINE__, errno)))
#define FAILS(x, e) (errno = 0, (x) == -1 && errno == (e))
static char at[64];
static int find(const char *name, int flags)
{
    for (int i = 0; i < 32; i++) {
        char is[64] = "";
        snprintf(at, sizeof at, "/dev/input/event%d", i);
        const int fd = open(at, flags);
        if (fd < 0) continue;
        if (ioctl(fd, EVIOCGNAME(sizeof is), is) == (int)strlen(name) + 1 && !strcmp(is, name)) return fd;
        close(fd);
    }
    return -1;
}
static struct input_event e[600];
static int take(int fd) /* how many wait */
{
    const ssize_t n = read(fd, e, sizeof e);
    return n < 0 ? -errno : (int)(n / (ssize_t)sizeof *e);
}
static int is(int i, int type, int code, int value) { return e[i].type == type && e[i].code == code && e[i].value == value; }
static void put(int fd, int type, int code, int value)
{
    const struct input_event x = {.type = (uint16_t)type, .code = (uint16_t)code, .value = value};
    CHECK(write(fd, &x, sizeof x) == sizeof x);
}
static void end(int fd) { put(fd, EV_SYN, SYN_REPORT, 0); }
static int ready(int fd) { struct pollfd p = {fd, POLLIN, 0}; return poll(&p, 1, 0) == 1 ? p.revents : 0; }
static int has(const unsigned char *m, int bit) { return m[bit / 8] >> bit % 8 & 1; }
static void line(const char *path, const char *want)
{
    char s[256] = "", p[128];
    snprintf(p, sizeof p, "/sys/class/input/%s", path);
    FILE *f = fopen(p, "r");
    if (!f || !fgets(s, sizeof s, f) || strcmp(strtok(s, "\n"), want)) bad++, printf("input: %s is \"%s\", not \"%s\"\n", p, s, want);
    if (f) fclose(f);
}

static void facts(int a, int t)
{
    struct input_id id;
    struct input_absinfo x;
    unsigned char m[96] = {0};
    int v = 0;
    struct stat s;
    CHECK(!ioctl(a, EVIOCGVERSION, &v) && v == EV_VERSION);
    CHECK(!ioctl(a, EVIOCGID, &id) && id.bustype == BUS_HOST && id.vendor == 0x1234 && id.product == 2 && id.version == 3);
    CHECK(ioctl(a, EVIOCGPHYS(sizeof m), m) == 12 && !strcmp((char *)m, "test/input0")), CHECK(FAILS(ioctl(t, EVIOCGPHYS(sizeof m), m), ENOENT)), CHECK(FAILS(ioctl(a, EVIOCGUNIQ(sizeof m), m), ENOENT));
    CHECK(ioctl(a, EVIOCGNAME(4), m) == 4 && !memcmp(m, "test", 4));
    CHECK(ioctl(a, EVIOCGBIT(0, sizeof m), m) == 8 && m[0] == (1 << EV_SYN | 1 << EV_KEY | 1 << EV_ABS));
    CHECK(ioctl(a, EVIOCGBIT(EV_KEY, sizeof m), m) == 96 && has(m, BTN_SOUTH) && has(m, BTN_TR) && !has(m, BTN_TL2) && !has(m, KEY_A));
    CHECK(ioctl(a, EVIOCGBIT(EV_ABS, sizeof m), m) == 8 && m[0] == 3 && !m[1]), CHECK(ioctl(a, EVIOCGBIT(EV_FF, 16), m) >= 0 && !m[0]);
    CHECK(ioctl(t, EVIOCGPROP(8), m) == 8 && m[0] == 1 << INPUT_PROP_DIRECT), CHECK(ioctl(a, EVIOCGPROP(8), m) == 8 && !m[0]);
    CHECK(!ioctl(a, EVIOCGABS(ABS_X), &x) && x.minimum == -16384 && x.maximum == 16383 && x.fuzz == 64 && x.flat == 512 && !x.resolution), CHECK(FAILS(ioctl(a, EVIOCGABS(ABS_Z), &x), EINVAL));
    CHECK(!ioctl(t, EVIOCGABS(ABS_MT_POSITION_Y), &x) && x.maximum == 479), CHECK(!ioctl(t, EVIOCGABS(ABS_MT_SLOT), &x) && x.maximum == 4);
    CHECK(FAILS(ioctl(a, 0x1234, 0), ENOTTY)), CHECK(FAILS(ioctl(a, EVIOCGREP, m), ENOSYS)), CHECK(FAILS(read(a, m, 23), EINVAL)), CHECK(!read(a, m, 0));
    CHECK(!fstat(a, &s) && S_ISCHR(s.st_mode) && s.st_rdev >> 8 == 13 && (s.st_mode & 0777) == 0660);
}
static void events(int a, int b)
{
    struct timespec n;
    unsigned char m[96] = {0};
    CHECK(take(a) == -EAGAIN && !ready(a));
    put(a, EV_KEY, BTN_SOUTH, 1), CHECK(!ready(b) && take(b) == -EAGAIN); /* it is not over yet */
    put(a, EV_KEY, KEY_A, 1);                                              /* it has not got that */
    end(a);
    clock_gettime(CLOCK_REALTIME, &n);
    CHECK(ready(b) == POLLIN && take(b) == 2 && is(0, EV_KEY, BTN_SOUTH, 1) && is(1, EV_SYN, SYN_REPORT, 0));
    const double was = (double)e[0].input_event_sec + (double)e[0].input_event_usec / 1e6, now = (double)n.tv_sec + (double)n.tv_nsec / 1e9;
    CHECK(was <= now + 0.001 && was > now - 5), CHECK(take(b) == -EAGAIN), CHECK(take(a) == 2);
    CHECK(ioctl(a, EVIOCGKEY(sizeof m), m) == 96 && has(m, BTN_SOUTH) && !has(m, BTN_EAST));
    put(a, EV_KEY, BTN_SOUTH, 1), end(a), CHECK(take(b) == -EAGAIN); /* nothing new in that */
    put(a, EV_KEY, BTN_SOUTH, 2), end(a), CHECK(take(b) == 2 && is(0, EV_KEY, BTN_SOUTH, 2)), take(a);
    put(a, EV_KEY, BTN_SOUTH, 0), put(a, EV_ABS, ABS_Y, -5), put(a, EV_ABS, ABS_X, 1000), end(a);
    CHECK(take(b) == 4 && is(0, EV_KEY, BTN_SOUTH, 0) && is(1, EV_ABS, ABS_Y, -5) && is(2, EV_ABS, ABS_X, 1000)), take(a);
    put(a, EV_ABS, ABS_X, 1020), end(a), CHECK(take(b) == -EAGAIN); /* it trembles */
    put(a, EV_ABS, ABS_X, 2000), put(a, EV_ABS, ABS_Y, -6), end(a), CHECK(take(b) == 3 && is(0, EV_ABS, ABS_X, 2000) && is(1, EV_ABS, ABS_Y, -6)), take(a);
    struct input_absinfo x;
    CHECK(!ioctl(b, EVIOCGABS(ABS_X), &x) && x.value == 2000);
    /* what is asked for is not told again */
    put(a, EV_KEY, BTN_EAST, 1), end(a), put(a, EV_ABS, ABS_Y, 7), put(a, EV_KEY, BTN_EAST, 0), end(a), CHECK(ioctl(b, EVIOCGKEY(sizeof m), m) == 96 && !has(m, BTN_EAST)), CHECK(take(b) == 2 && is(0, EV_ABS, ABS_Y, 7)), CHECK(take(a) == 5);
    /* the other clock */
    int c = CLOCK_MONOTONIC;
    CHECK(!ioctl(b, EVIOCSCLOCKID, &c)), put(a, EV_ABS, ABS_Y, 8), end(a), clock_gettime(CLOCK_MONOTONIC, &n);
    CHECK(take(b) == 2 && e[0].input_event_sec <= n.tv_sec && e[0].input_event_sec >= n.tv_sec - 5), take(a), c = 99, CHECK(FAILS(ioctl(b, EVIOCSCLOCKID, &c), EINVAL));
    /* in small pieces */
    struct input_event one[2];
    put(a, EV_ABS, ABS_Y, 9), end(a), CHECK(read(b, one, 47) == 24 && one->value == 9 && ready(b)), CHECK(read(b, one, sizeof *one) == 24 && one->type == EV_SYN && !ready(b)), take(a);
}
static void alone(int a, int b)
{
    CHECK(!ioctl(b, EVIOCGRAB, 1) && FAILS(ioctl(a, EVIOCGRAB, 1), EBUSY) && FAILS(ioctl(a, EVIOCGRAB, 0), EINVAL));
    put(b, EV_ABS, ABS_Y, 20), end(b), CHECK(take(b) == 2 && take(a) == -EAGAIN);
    put(a, EV_ABS, ABS_Y, 21), end(a), CHECK(take(b) == -EAGAIN); /* (nor can others make it say anything) */
    CHECK(!ioctl(b, EVIOCGRAB, 0)), put(a, EV_ABS, ABS_Y, 22), end(a), CHECK(take(b) == 2 && take(a) == 2);
    const int c = open(at, O_RDWR | O_NONBLOCK); /* one that goes without giving it back */
    CHECK(c >= 0 && !ioctl(c, EVIOCGRAB, 1)), close(c), put(a, EV_ABS, ABS_Y, 23), end(a), CHECK(take(b) == 2 && take(a) == 2);
}
static void too_many(int a, int b)
{
    for (int i = 0; i < 400; i++) put(a, EV_ABS, ABS_Y, 100 + i), end(a), take(a);
    const int n = take(b);
    CHECK(n > 2 && n < 300 && is(0, EV_SYN, SYN_DROPPED, 0) && is(n - 2, EV_ABS, ABS_Y, 499) && is(n - 1, EV_SYN, SYN_REPORT, 0)), CHECK(take(b) == -EAGAIN);
}
static void fingers(int t)
{
    struct { uint32_t code; int32_t v[5]; } m = {ABS_MT_TRACKING_ID, {0}};
    CHECK(!ioctl(t, EVIOCGMTSLOTS(sizeof m), &m) && m.v[0] == -1 && m.v[4] == -1);
    put(t, EV_ABS, ABS_MT_SLOT, 0), put(t, EV_ABS, ABS_MT_TRACKING_ID, 7), put(t, EV_ABS, ABS_MT_POSITION_X, 100), put(t, EV_ABS, ABS_MT_SLOT, 3), put(t, EV_ABS, ABS_MT_TRACKING_ID, 8), put(t, EV_ABS, ABS_MT_POSITION_X, 300), end(t);
    CHECK(take(t) == 6 && is(0, EV_ABS, ABS_MT_TRACKING_ID, 7) && is(1, EV_ABS, ABS_MT_POSITION_X, 100) && is(2, EV_ABS, ABS_MT_SLOT, 3) && is(3, EV_ABS, ABS_MT_TRACKING_ID, 8) && is(4, EV_ABS, ABS_MT_POSITION_X, 300));
    put(t, EV_ABS, ABS_MT_SLOT, 0), put(t, EV_ABS, ABS_MT_POSITION_X, 100), end(t), CHECK(take(t) == -EAGAIN);
    put(t, EV_ABS, ABS_MT_POSITION_X, 101), end(t), CHECK(take(t) == 3 && is(0, EV_ABS, ABS_MT_SLOT, 0) && is(1, EV_ABS, ABS_MT_POSITION_X, 101));
    m.code = ABS_MT_POSITION_X, CHECK(!ioctl(t, EVIOCGMTSLOTS(sizeof m), &m) && m.v[0] == 101 && m.v[3] == 300 && !m.v[1]), m.code = ABS_X, CHECK(FAILS(ioctl(t, EVIOCGMTSLOTS(sizeof m), &m), EINVAL));
    put(t, EV_ABS, ABS_MT_TRACKING_ID, -1), put(t, EV_ABS, ABS_MT_SLOT, 3), put(t, EV_ABS, ABS_MT_TRACKING_ID, -1), put(t, EV_ABS, ABS_MT_SLOT, 9), end(t), CHECK(take(t) == 4);
    m.code = ABS_MT_TRACKING_ID, CHECK(!ioctl(t, EVIOCGMTSLOTS(sizeof m), &m) && m.v[0] == -1 && m.v[3] == -1);
}
static void waiting(int a)
{
    const int b = open(at, O_RDONLY), q = epoll_create1(0), c = open(at, O_RDWR | O_NONBLOCK);
    struct epoll_event x = {EPOLLIN | EPOLLET, {.u32 = 5}};
    int status;
    CHECK(b >= 0 && c >= 0 && !epoll_ctl(q, EPOLL_CTL_ADD, c, &x) && !epoll_wait(q, &x, 1, 0));
    const pid_t p = fork();
    if (!p) usleep(50000), put(a, EV_KEY, BTN_NORTH, 1), end(a), _exit(0);
    CHECK(take(b) == 2 && is(0, EV_KEY, BTN_NORTH, 1)), CHECK(epoll_wait(q, &x, 1, 2000) == 1 && x.data.u32 == 5);
    CHECK(waitpid(p, &status, 0) == p && !status), put(a, EV_KEY, BTN_NORTH, 0), end(a), CHECK(epoll_wait(q, &x, 1, 2000) == 1 && !epoll_wait(q, &x, 1, 0)), take(a);
    CHECK(!ioctl(c, EVIOCREVOKE, 0) && take(c) == -ENODEV && ready(c) & POLLHUP && FAILS(ioctl(c, EVIOCGVERSION, &status), ENODEV)); /* taken from it */
    close(b), close(c), close(q);
}
int main(int argc, char **argv)
{
    setbuf(stdout, 0);
    const char *what = argc > 1 ? argv[1] : "all";
    const int a = find("test pad", O_RDWR | (strcmp(what, "wait") ? O_NONBLOCK : 0));
    if (!strcmp(what, "none")) {
        CHECK(a < 0), CHECK(find("test screen", O_RDONLY) < 0);
        return bad != 0;
    }
    CHECK(a >= 0);
    if (a < 0) return 1;
    if (!strcmp(what, "wait")) {
        CHECK(take(a) == -ENODEV), CHECK(FAILS(open(at, O_RDONLY), ENOENT));
        return bad != 0;
    }
    char pad[64], p[80];
    strcpy(pad, at);
    const int t = find("test screen", O_RDWR | O_NONBLOCK);
    CHECK(t >= 0), strcpy(at, pad);
    const int b = open(at, O_RDONLY | O_NONBLOCK), n = atoi(strrchr(at, 't') + 1);
    CHECK(b >= 0);
    facts(a, t);
    close(b);
    const int w = open(at, O_RDWR | O_NONBLOCK);
    events(a, w), alone(a, w), too_many(a, w), fingers(t), waiting(a);
    snprintf(p, sizeof p, "event%d/dev", n), snprintf(pad, sizeof pad, "13:%d", 64 + n), line(p, pad);
    snprintf(p, sizeof p, "event%d/device/name", n), line(p, "test pad"), snprintf(p, sizeof p, "input%d/capabilities/abs", n), line(p, "3"), snprintf(p, sizeof p, "input%d/capabilities/key", n), line(p, "ff000000000000 0 0 0 0");
    snprintf(p, sizeof p, "input%d/id/vendor", n), line(p, "1234");
    printf(bad ? "input: %d not so\n" : "input: ok\n", bad);
    return bad != 0;
}
#endif
