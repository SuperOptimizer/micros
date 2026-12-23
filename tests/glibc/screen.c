// screen.c: the terminals on the screen (/dev/tty1 and on), as Linux's: what is said to one, where that leaves the cursor, which one is seen, and what happens
// when one is hung up. tests/screens.py starts this as the first program, types, and reads the screen from outside.
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

static int bad;
#define CHECK(c) ((c) ? 0 : (bad++, printf("screen: FAILED %s (line %d, errno %d)\n", #c, __LINE__, errno)))
static void say(int fd, const char *s) { CHECK(write(fd, s, strlen(s)) == (ssize_t)strlen(s)); }
static int at(int fd, const char *s, int row, int col) /* s, and then the cursor has to be there */
{
    char b[32];
    int n = 0, r = 0, c = 0;
    struct pollfd p = {fd, POLLIN, 0};
    say(fd, s), say(fd, "\033[6n");
    while (n < 31 && poll(&p, 1, 1000) == 1 && read(fd, b + n, 1) == 1 && b[n++] != 'R') {}
    b[n] = 0, sscanf(b, "\033[%d;%dR", &r, &c);
    if (r != row || c != col) printf("screen: the cursor is at %d,%d and not at %d,%d\n", r, c, row, col);
    return r == row && c == col;
}
static int active(int fd)
{
    char b[16] = {0};
    CHECK(pread(fd, b, sizeof b - 1, 0) > 4);
    return atoi(b + 3);
}
int main(void)
{
    struct termios raw;
    struct winsize w;
    struct stat st;
    unsigned short state[3];
    char type = 0, mode[8] = {1}, buf[64];
    int one, two, n, sys, code;
    setvbuf(stdout, 0, _IOLBF, 0);
    mkdir("/sys", 0755);
    CHECK((sys = open("/sys/class/tty/tty0/active", O_RDONLY)) >= 0 && active(sys) == 1);
    CHECK((one = open("/dev/tty1", O_RDWR | O_NOCTTY)) >= 0 && !fstat(one, &st) && st.st_rdev == 0x401 && isatty(one));
    CHECK(!ioctl(one, TIOCGWINSZ, &w) && w.ws_row >= 24 && w.ws_col >= 80);
    int R = w.ws_row, C = w.ws_col;
    CHECK(!ioctl(one, 0x4b33, &type) && type == 2);       /* KDGKBTYPE */
    CHECK(!ioctl(one, 0x5600, &n) && n == 2);             /* VT_OPENQRY */
    CHECK(ioctl(one, 0x5602, mode) == -1 && errno == EINVAL); /* VT_SETMODE: by signals */
    CHECK(ioctl(0, 0x5603, state) == -1 && errno == ENOTTY); /* the console is none */
    CHECK(!tcgetattr(one, &raw) && (raw.c_lflag & ICANON) && (raw.c_iflag & IUTF8));
    raw.c_lflag &= ~(ICANON | ECHO), CHECK(!tcsetattr(one, TCSANOW, &raw));

    /* where the cursor goes */
    CHECK(at(one, "\033[H\033[2J", 1, 1) && at(one, "abc", 1, 4) && at(one, "\r\n", 2, 1) && at(one, "\tx\t", 2, 17) && at(one, "\b\b", 2, 15));
    CHECK(at(one, "\033[5;10H", 5, 10) && at(one, "\033[2A\033[3C", 3, 13) && at(one, "\033[B\033[100D", 4, 1) && at(one, "\033[999;999H", R, C) && at(one, "\033[12G\033[7d", 7, 12));
    CHECK(at(one, "\0337\033[H\0338", 7, 12) && at(one, "\033[E", 8, 1) && at(one, "\033[2F", 6, 1) && at(one, "\033M", 5, 1));
    CHECK(at(one, "\033[4;8r", 1, 1) && at(one, "\033[8H\n\n", 8, 1) && at(one, "\033[4H\033M", 4, 1) && at(one, "\033[?6h", 1, 1) && at(one, "\033[99H", 5, 1) && at(one, "\033[?6l\033[r", 1, 1));
    CHECK(at(one, "\033[3;999Hx", 3, C) && at(one, "y", 4, 2) && at(one, "\033[?7l\033[3;999Hxyz", 3, C) && at(one, "\033[?7h", 3, C));
    CHECK(at(one, "\033[9H\303\274\342\202\254\360\237\230\200", 9, 5)); /* an umlaut, a euro, a face that is two wide */
    CHECK(at(one, "\033[10H\033]0;a title\007x\033]0;b\033\\y\033P1$r\033\\z", 10, 4) && at(one, "\033[>4;2m\033[?1049h\033[2 q\033[!p", 10, 4));
    raw.c_oflag &= ~OPOST, tcsetattr(one, TCSANOW, &raw);
    CHECK(at(one, "\033[11Habc\n", 12, 4)); /* a line feed is only that */
    raw.c_oflag |= OPOST, tcsetattr(one, TCSANOW, &raw);

    /* a picture, for who looks at it from outside */
    say(one, "\033c\033[2;3Hsecond line\033[3Hgone\033[2K\rthird\033[K\033[5;1H12345678\033[5;3H\033[2P\033[6H12345678\033[6;3H\033[2@\033[7H12345678\033[7;3H\033[2X\033[8Haaa\033[3b\033[9H12345678\r\033[4hin\033[4l");
    say(one, "\033[10H10\r\n11\r\n12\r\n13\r\n14\033[10;14r\033[11H\033[L\033[14H\033[r\033[15H15\r\n16\r\n17\r\n18\033[15H\033[2M\033[r");
    say(one, "\033[20H\033[31mred\033[0m \033[1;32mgreen\033[m \033[7minv\033[27m \033[44mblue\033[49m \033[38;5;9mnine\033[38;2;0;0;255mrgb\033[0m \033[4mline\033[m");
    say(one, "\033[21H\303\204\303\251\303\261 \342\200\234q\342\200\235 \342\234\223 \343\201\202\343\201\204| \377| \033(0lqk\033(B lqk\033[22Hlast");
    CHECK((two = open("/dev/tty2", O_RDWR | O_NOCTTY)) >= 0 && !ioctl(two, 0x5603, state) && state[0] == 1 && state[2] == 7);
    say(two, "two\r\n"), CHECK(active(sys) == 1);
    CHECK((n = open("/dev/tty0", O_RDWR | O_NOCTTY)) >= 0 && !ioctl(n, 0x80045432, state) && state[0] == 0x401 && !close(n)); /* TIOCGDEV: tty0 is the one that is seen */
    struct pollfd p[2] = {{sys, 0, 0}, {one, POLLIN, 0}};
    CHECK(!poll(p, 1, 0));
    printf("screen: drawn on %dx%d\n", C, R);
    CHECK(poll(p + 1, 1, 30000) == 1 && read(one, buf, sizeof buf) == 1 && buf[0] == 'k');
    say(one, "\033[?1h"), printf("screen: an arrow\n");
    for (n = 0; n < 3; n++) CHECK(read(one, buf + n, 1) == 1);
    CHECK(!memcmp(buf, "\033OA", 3)), say(one, "\033[?1l");

    printf("screen: turn\n"); /* Alt and F2 */
    CHECK(poll(p, 1, 30000) == 1 && (p[0].revents & POLLERR) && active(sys) == 2 && !poll(p, 1, 0));
    tcgetattr(two, &raw), printf("screen: a line\n");
    CHECK(read(two, buf, sizeof buf) == 3 && !memcmp(buf, "ok\n", 3));
    printf("screen: seen\n");
    CHECK(!ioctl(two, 0x5606, 3) && !ioctl(two, 0x5607, 3) && active(sys) == 3 && !ioctl(two, 0x5606, 1) && active(sys) == 1); /* VT_ACTIVATE, VT_WAITACTIVE */
    CHECK(ioctl(two, 0x5606, 99) == -1 && errno == ENXIO && ioctl(two, 0x5608, 2) == -1 && errno == EBUSY);

    /* a session there; and hung up: it is told, and whatever it has open is dead */
    int pipes[2];
    CHECK(!pipe(pipes));
    pid_t child = fork();
    if (!child) {
        int fd;
        setsid(), signal(SIGHUP, SIG_IGN);
        fd = open("/dev/tty4", O_RDWR);
        if (fd < 0 || tcgetsid(fd) != getpid() || tcgetpgrp(fd) != getpid() || open("/dev/tty", O_RDWR) < 0) _exit(1);
        if (write(pipes[1], "x", 1) != 1 || read(fd, buf, 1) != 0) _exit(2); /* until it is hung up */
        if (write(fd, "x", 1) != -1 || errno != EIO || open("/dev/tty", O_RDWR) >= 0 || errno != ENXIO) _exit(3);
        _exit(0);
    }
    CHECK(read(pipes[0], buf, 1) == 1 && (n = open("/dev/tty4", O_RDWR | O_NOCTTY)) >= 0);
    usleep(100000);
    CHECK(!ioctl(n, 0x5437, 0) && waitpid(child, &code, 0) == child && code == 0); /* TIOCVHANGUP */
    CHECK(write(n, "x", 1) == -1 && errno == EIO && !close(n) && (n = open("/dev/tty4", O_RDWR | O_NOCTTY)) >= 0 && write(n, "x", 1) == 1);
    if (!(child = fork())) { /* the end of a session is that as well */
        setsid(), close(n);
        int fd = open("/dev/tty4", O_RDWR);
        _exit(fd < 0);
    }
    CHECK(waitpid(child, &code, 0) == child && code == 0 && write(n, "x", 1) == -1 && errno == EIO);
    printf(bad ? "screen: %d FAILED\n" : "screen: ok\n", bad);
    return !!bad;
}
