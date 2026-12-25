/* unpack.c, which is also tried by itself (tests/unpack.sh). */
#ifndef UNPACK_H
#define UNPACK_H
#ifdef UNPACK_ALONE
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#else
#include "k.h"
#endif
enum { UNPACK_ZLIB = 1, UNPACK_LZO = 3, UNPACK_XZ = 4, UNPACK_LZ4 = 5, UNPACK_ZSTD = 6 /* squashfs's numbers */, UNPACK_WORK = 160 << 10 };
long unpack(int how, const uint8_t *in, size_t n, uint8_t *to, size_t cap, void *work); /* how many bytes it was; -1: it is damaged, or was more than `cap` */
#endif
