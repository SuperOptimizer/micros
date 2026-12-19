/* The terminal's input, as a C program reads it: a line at a time first, then, with that turned off through termios,
   key by key. The test harness (tests/run.sh) types "hello micros" and Enter, then "abc", each when this asks. */
#include <stdio.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

int main(void)
{
    char line[64] = "", keys[4] = "";
    struct termios was, raw;
    if (!isatty(0) || tcgetattr(0, &was) || !(was.c_lflag & ICANON)) return 2;
    printf("tty: type a line\n");
    if (!fgets(line, sizeof line, stdin) || strcmp(line, "hello micros\n")) return 3;
    raw = was;
    raw.c_lflag &= ~(tcflag_t)(ICANON | ECHO);
    raw.c_cc[VMIN] = 1, raw.c_cc[VTIME] = 0;
    if (tcsetattr(0, TCSANOW, &raw)) return 4;
    printf("tty: type keys\n");
    fflush(stdout);
    for (int i = 0; i < 3; i++)
        if (read(0, &keys[i], 1) != 1) return 5;
    if (tcsetattr(0, TCSANOW, &was) || strcmp(keys, "abc")) return 6;
    printf("tty: ok, a line and then the keys %s\n", keys);
    return 0;
}
