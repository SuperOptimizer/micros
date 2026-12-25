#include "k.h"

#ifndef __aarch64__ /* (arm64/entry.S) */
/* rep movs/stos: microcoded fast paths on every processor we run on (ERMS, FSRM), and nothing for the compiler to turn
   back into a call to the function it is compiling. The long ones by the word, which costs a processor nothing and is
   eight times as fast in an emulator that does what the instruction says one step at a time (QEMU). */
enum { LONG = 256 };
void *memset(void *d, int c, size_t n)
{
    void *r = d;
    if (n >= LONG) {
        size_t w = n / 8;
        __asm__ volatile("rep stosq" : "+D"(d), "+c"(w) : "a"((uint8_t)c * 0x0101010101010101ull) : "memory");
        if (!(n %= 8)) return r;
    }
    __asm__ volatile("rep stosb" : "+D"(d), "+c"(n) : "a"(c) : "memory");
    return r;
}
void *memcpy(void *d, const void *s, size_t n)
{
    void *r = d;
    if (n >= LONG) {
        size_t w = n / 8;
        __asm__ volatile("rep movsq" : "+D"(d), "+S"(s), "+c"(w) : : "memory");
        if (!(n %= 8)) return r;
    }
    __asm__ volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n) : : "memory");
    return r;
}
void *memmove(void *d, const void *s, size_t n)
{
    if ((uintptr_t)d - (uintptr_t)s >= n) return memcpy(d, s, n);
    char *e = (char *)d + n - 1;
    const char *f = (const char *)s + n - 1;
    __asm__ volatile("std; rep movsb; cld" : "+D"(e), "+S"(f), "+c"(n) : : "memory");
    return d;
}
#endif
int memcmp(const void *a, const void *b, size_t n)
{
    const unsigned char *x = a, *y = b;
    for (size_t i = 0; i < n; i++)
        if (x[i] != y[i]) return x[i] - y[i];
    return 0;
}
size_t strlen(const char *s)
{
    size_t n = 0;
    while (s[n]) n++;
    return n;
}
int strcmp(const char *a, const char *b)
{
    for (; *a && *a == *b; a++, b++) {}
    return (unsigned char)*a - (unsigned char)*b;
}
int strncmp(const char *a, const char *b, size_t n)
{
    for (; n && *a && *a == *b; a++, b++, n--) {}
    return n ? (unsigned char)*a - (unsigned char)*b : 0;
}
size_t strlcpy(char *d, const char *s, size_t n)
{
    size_t l = strlen(s);
    if (n) {
        size_t c = l < n - 1 ? l : n - 1;
        memcpy(d, s, c);
        d[c] = 0;
    }
    return l;
}

typedef struct {
    uint32_t t[8][256];
    atomic_bool made;
} Crc;
static uint32_t crc_of(Crc *c, uint32_t poly, uint32_t crc, const void *p, size_t n) /* eight bytes at a time, by tables made at the first call */
{
    uint32_t(*t)[256] = c->t;
    const uint8_t *s = p;
    if (!atomic_load(&c->made)) { /* (two that make them at once write the same) */
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t v = i;
            for (int k = 0; k < 8; k++) v = v >> 1 ^ (v & 1 ? poly : 0);
            t[0][i] = v;
        }
        for (int k = 1; k < 8; k++)
            for (int i = 0; i < 256; i++) t[k][i] = t[k - 1][i] >> 8 ^ t[0][t[k - 1][i] & 255];
        atomic_store(&c->made, true);
    }
    for (; n >= 8; n -= 8, s += 8) {
        uint32_t a, b;
        memcpy(&a, s, 4), memcpy(&b, s + 4, 4), a ^= crc;
        crc = t[7][a & 255] ^ t[6][a >> 8 & 255] ^ t[5][a >> 16 & 255] ^ t[4][a >> 24] ^ t[3][b & 255] ^ t[2][b >> 8 & 255] ^ t[1][b >> 16 & 255] ^ t[0][b >> 24];
    }
    while (n--) crc = crc >> 8 ^ t[0][(crc ^ *s++) & 255];
    return crc;
}
uint32_t crc32(uint32_t crc, const void *p, size_t n)
{
    static Crc c;
    return ~crc_of(&c, 0xedb88320, ~crc, p, n);
}
uint32_t crc32c(uint32_t crc, const void *p, size_t n)
{
    static Crc c;
    return crc_of(&c, 0x82f63b78, crc, p, n);
}
