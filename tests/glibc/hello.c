/* An ordinary C program, linked statically against the build machine's C library: start-up code, thread-local storage,
   stdio, malloc from both the heap and mmap, floating point. It runs on micros as it would on Linux. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

int main(int argc, char **argv)
{
    size_t n = 64 << 20;
    unsigned char *big = malloc(n); /* mmap */
    if (!big) return 2;
    for (size_t i = 0; i < n; i += 4096) big[i] = (unsigned char)(i >> 12);
    unsigned long sum = 0;
    for (size_t i = 0; i < n; i += 4096) sum += big[i];
    free(big);
    char *small[1000]; /* the heap */
    for (int i = 0; i < 1000; i++) {
        small[i] = malloc(100 + (size_t)i);
        if (!small[i]) return 3;
        memset(small[i], i, 100 + (size_t)i);
    }
    for (int i = 0; i < 1000; i++) {
        if ((unsigned char)small[i][99 + i] != (unsigned char)i) return 4;
        free(small[i]);
    }
    double x = 0;
    for (int i = 1; i <= 1000; i++) x += sqrt(i);
    char buf[64];
    snprintf(buf, sizeof buf, "%.3f", x);
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) return 5;
    printf("glibc: hello from %s, %d arguments, PATH=%s, sum %lu, sqrt %s, %ld s since boot\n", argv[0], argc, getenv("PATH"), sum, buf,
           (long)ts.tv_sec);
    return strcmp(buf, "21097.456") || sum != 2088960 ? 1 : 7;
}
