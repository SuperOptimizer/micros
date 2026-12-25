/* stay [SECONDS]: says every five seconds that it is still here, 60 seconds in all if it is not told how many (nor is the kernel: stay=SECONDS), and ends. For a machine that nobody can type at yet. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <time.h>

int main(int argc, char **argv)
{
    int all = argc > 1 ? atoi(argv[1]) : 60;
    char words[4096] = " ";
    FILE *f = argc > 1 ? NULL : fopen("/proc/cmdline", "r");
    if (f && fgets(words + 1, sizeof words - 1, f) && strstr(words, " stay=")) all = atoi(strstr(words, " stay=") + 6);
    if (f) fclose(f);
    struct utsname u;
    if (!uname(&u)) printf("stay: a program on %s %s, %s\n", u.sysname, u.release, u.machine);
    for (int left = all; left > 0; left -= 5) {
        printf("stay: %d seconds more\n", left);
        fflush(stdout);
        nanosleep(&(struct timespec){left < 5 ? left : 5, 0}, NULL);
    }
    puts("stay: done");
    return 0;
}
