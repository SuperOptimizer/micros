/* stay [SECONDS]: says every five seconds that it is still here, 60 seconds in all if it is not told how many, and ends. For a machine that nobody can type at yet. */
#include <stdio.h>
#include <stdlib.h>
#include <sys/utsname.h>
#include <time.h>

int main(int argc, char **argv)
{
    const int all = argc > 1 ? atoi(argv[1]) : 60;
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
