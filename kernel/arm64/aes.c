/* What aes.S has for x86-64. Not written yet for AArch64: crypt_can() says so, and nobody gets here. */
#include "k.h"

void aes_one(const uint8_t (*keys)[16], uint32_t rounds, const uint8_t in[16], uint8_t out[16]);
void aes_xts_in(const uint8_t (*keys)[16], uint32_t rounds, uint8_t tweak[16], const uint8_t *in, uint8_t *out, size_t blocks);
void aes_xts_out(const uint8_t (*keys)[16], uint32_t rounds, uint8_t tweak[16], const uint8_t *in, uint8_t *out, size_t blocks);
void aes_one(const uint8_t (*)[16], uint32_t, const uint8_t *, uint8_t *) { panic("no AES here"); }
void aes_xts_in(const uint8_t (*)[16], uint32_t, uint8_t *, const uint8_t *, uint8_t *, size_t) { panic("no AES here"); }
void aes_xts_out(const uint8_t (*)[16], uint32_t, uint8_t *, const uint8_t *, uint8_t *, size_t) { panic("no AES here"); }
