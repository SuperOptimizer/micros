/* kernel/unpack.c by itself: DIR's blocks (tests/unpack.py), as they are, and ROUNDS times with something wrong with them. Built with the sanitizers, which say
   if it goes where it should not. */
#include "../kernel/unpack.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static uint8_t *file(const char *name, size_t *n)
{
    FILE *f = fopen(name, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END), *n = (size_t)ftell(f), rewind(f);
    uint8_t *b = malloc(*n + !*n);
    if (fread(b, 1, *n, f) != *n) exit(2);
    fclose(f);
    return b;
}
int main(int argc, char **argv)
{
    int rounds = argc > 2 ? atoi(argv[2]) : 0, bad = 0, many = 0;
    void *work = malloc(UNPACK_WORK);
    DIR *d = opendir(argv[1]);
    double spent[8] = {0}, bytes[8] = {0};
    long luck = 0;
    for (struct dirent *e; (e = readdir(d));) {
        char name[600];
        int at, kind;
        if (sscanf(e->d_name, "%d.%d", &at, &kind) != 2) continue;
        size_t n, all;
        snprintf(name, sizeof name, "%s/%s", argv[1], e->d_name);
        uint8_t *in = file(name, &n);
        snprintf(name, sizeof name, "%s/%d.raw", argv[1], at);
        uint8_t *raw = file(name, &all), *to = malloc(all);
        clock_t t = clock();
        long r = unpack(kind, in, n, to, all, work);
        spent[kind] += (double)(clock() - t) / CLOCKS_PER_SEC, bytes[kind] += (double)all;
        if (r != (long)all || memcmp(to, raw, all)) printf("FAILED: %s of kind %d: %ld for %zu\n", e->d_name, kind, r, all), bad++;
        if (all > 1 && unpack(kind, in, n, to, all - 1, work) != -1) printf("FAILED: %s: more than there was room for\n", e->d_name), bad++;
        for (int i = 0; i < rounds && n < 100000; i++) {
            size_t k = rand() % 4 ? n : (size_t)rand() % n;
            uint8_t *x = malloc(k + !k);
            memcpy(x, in, k);
            for (int j = 1 + rand() % 3; k && j--;) x[rand() % (rand() % 2 ? k : k < 64 ? k : 64)] ^= (uint8_t)(1u << rand() % 8);
            luck += unpack(kind, x, k, to, all, work) >= 0;
            free(x);
        }
        free(in), free(raw), free(to), many++;
    }
    for (int i = 0; i < 8; i++) if (bytes[i] > 0 && !rounds) printf("kind %d: %.0f MB/s\n", i, bytes[i] / spent[i] / 1e6);
    printf("%s: %d blocks, %d rounds of damage (%ld passed for something)\n", bad ? "FAIL" : "PASS", many, rounds, luck);
    return bad != 0;
}
