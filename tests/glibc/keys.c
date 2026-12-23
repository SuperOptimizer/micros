/* What is typed, byte by byte, until a q; then a line, and then until ^C ends it. For tests/keyboard.sh. */
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

static void on(int s) { (void)s, _exit(write(1, "keys: signal\n", 13) != 13); }
int main(void)
{
    struct termios t, was;
    char b[256];
    setvbuf(stdout, 0, _IONBF, 0);
    if (tcgetattr(0, &was)) return 1;
    t = was;
    t.c_lflag &= ~(unsigned)(ICANON | ECHO | ISIG), t.c_iflag &= ~(unsigned)ICRNL;
    tcsetattr(0, TCSANOW, &t);
    printf("keys: ready\n");
    for (char c = 0; c != 'q';) {
        if (read(0, &c, 1) != 1) return 1;
        printf("keys: %02x\n", (unsigned char)c);
    }
    tcsetattr(0, TCSANOW, &was);
    printf("keys: a line\n");
    long n = read(0, b, sizeof b);
    if (n < 1) return 1;
    b[n - 1] = 0;
    printf("keys: line %s.\n", b);
    signal(SIGINT, on);
    for (;;) pause();
}
