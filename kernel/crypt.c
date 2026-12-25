/* Disks that are enciphered (dm.c's "crypt"), as LUKS has them: cryptsetup asks for the pass phrase, and tells us the key. AES in XTS mode, with 128 or 256 bits,
   which is what it makes; each sector by itself, with its number. Only on processors that have instructions for it: they take no notice of what the data is, and are fast. */
#include "fs.h"
#include "dm.h"

enum { KEYS = 15, CHUNK = PAGE };
struct Crypt {
    uint8_t in[KEYS][16], out[KEYS][16], tweak[KEYS][16]; /* round keys: to encipher, to decipher, and for the sectors' numbers */
    uint32_t rounds, sector /* in units of 512 bytes */;
    uint64_t first; /* the first sector's number */
    bool large, plain, discards; /* large: sectors are counted by their own size; plain: only 32 bits of the number */
    uint32_t nkey;
    uint8_t key[64];
    char cipher[24], more[96];
    uint32_t nmore;
};
void aes_one(const uint8_t (*keys)[16], uint32_t rounds, const uint8_t in[16], uint8_t out[16]);
void aes_xts_in(const uint8_t (*keys)[16], uint32_t rounds, uint8_t tweak[16], const uint8_t *in, uint8_t *out, size_t blocks);
void aes_xts_out(const uint8_t (*keys)[16], uint32_t rounds, uint8_t tweak[16], const uint8_t *in, uint8_t *out, size_t blocks);

static uint8_t twice(uint8_t a) { return (uint8_t)(a << 1 ^ (a >> 7) * 0x1b); }
static uint8_t times(uint8_t a, uint8_t b)
{
    uint8_t r = 0;
    for (; b; b >>= 1, a = twice(a)) r ^= (uint8_t)((b & 1) * a);
    return r;
}
static uint8_t box(uint8_t a) /* the cipher's S-box: a's inverse, turned about */
{
    uint8_t i = 1, r;
    for (int k = 0; k < 254; k++) i = times(i, a); /* a^254 */
    r = i;
    for (int k = 0; k < 4; k++) i = (uint8_t)(i << 1 | i >> 7), r ^= i;
    return r ^ 0x63;
}
static void schedule(uint8_t (*w)[16], const uint8_t *key, uint32_t n) /* n bytes of it, 16 or 32 */
{
    uint8_t *b = w[0], c = 1;
    memcpy(b, key, n);
    for (uint32_t i = n; i < 16 * (n / 4 + 7); i += 4) {
        uint8_t t[4];
        memcpy(t, b + i - 4, 4);
        if (i % n == 0) {
            const uint8_t was = t[0];
            t[0] = box(t[1]) ^ c, t[1] = box(t[2]), t[2] = box(t[3]), t[3] = box(was), c = twice(c);
        } else if (n == 32 && i % n == 16)
            for (int k = 0; k < 4; k++) t[k] = box(t[k]);
        for (int k = 0; k < 4; k++) b[i + (uint32_t)k] = b[i + (uint32_t)k - n] ^ t[k];
    }
}
static void backwards(uint8_t (*d)[16], const uint8_t (*w)[16], uint32_t rounds) /* as aesdec wants them */
{
    for (uint32_t r = 0; r <= rounds; r++) {
        memcpy(d[r], w[rounds - r], 16);
        for (int c = 0; r && r < rounds && c < 16; c += 4) {
            uint8_t a[4];
            memcpy(a, d[r] + c, 4);
            for (int k = 0; k < 4; k++) d[r][c + k] = times(a[k], 14) ^ times(a[(k + 1) & 3], 11) ^ times(a[(k + 2) & 3], 13) ^ times(a[(k + 3) & 3], 9);
        }
    }
}
bool crypt_can(void)
{
#ifdef __aarch64__
    uint64_t v;
    __asm__("mrs %0, id_aa64isar0_el1" : "=r"(v));
    return v >> 4 & 15;
#else
    uint32_t r[4];
    cpuid(1, 0, r);
    return r[2] >> 25 & 1;
#endif
}
void crypt_free(Crypt *c)
{
    if (c) memset(c, 0, sizeof *c), kfree(c);
}
static const char *word(const char *s, char *to, size_t cap) /* the next one; null: none, or it is too long */
{
    size_t n = 0;
    while (*s == ' ') s++;
    for (; *s && *s != ' ' && n + 1 < cap; s++) to[n++] = *s;
    return to[n] = 0, n && (!*s || *s == ' ') ? s : nullptr;
}
Crypt *crypt_new(const char **text, long *err) /* "CIPHER KEY NUMBER", of "CIPHER KEY NUMBER DISK OFFSET [N OPTION...]": where the disk is said comes next */
{
    char *t = kmalloc(300);
    Crypt *c = kzalloc(sizeof *c);
    const char *s = *text;
    *err = t && c ? -EINVAL : -ENOMEM;
    bool ok = t && c && (s = word(s, c->cipher, sizeof c->cipher));
    if (ok && strcmp(c->cipher, "aes-xts-plain64") && strcmp(c->cipher, "aes-xts-plain")) *err = -ENOENT, ok = false;
    if (ok && !crypt_can()) *err = -ENOENT, ok = false;
    if (ok && (ok = (s = word(s, t, 300)))) {
        const size_t l = strlen(t);
        ok = l == 64 || l == 128; /* twice 128 bits, or twice 256 */
        for (size_t i = 0; ok && i < l; i++) {
            const char d = t[i] | 32;
            const int v = d >= '0' && d <= '9' ? d - '0' : d >= 'a' && d <= 'f' ? d - 'a' + 10 : -1;
            if (v < 0) ok = false;
            else c->key[i / 2] = (uint8_t)(c->key[i / 2] << 4 | v);
        }
        c->nkey = (uint32_t)l / 2;
    }
    if (ok && (ok = (s = word(s, t, 24))))
        for (const char *d = t; ok && *d; d++) ok = *d >= '0' && *d <= '9', c->first = c->first * 10 + (uint64_t)(*d - '0');
    if (ok) {
        c->plain = !strcmp(c->cipher, "aes-xts-plain"), c->sector = 1, c->rounds = c->nkey / 8 + 6;
        schedule(c->in, c->key, c->nkey / 2), schedule(c->tweak, c->key + c->nkey / 2, c->nkey / 2), backwards(c->out, c->in, c->rounds);
        *text = s, *err = 0;
    } else crypt_free(c), c = nullptr;
    if (t) memset(t, 0, 300), kfree(t);
    return c;
}
long crypt_more(Crypt *c, const char *s) /* the options after that, or none */
{
    static const char *const nothing[] = {"same_cpu_crypt", "submit_from_crypt_cpus", "no_read_workqueue", "no_write_workqueue"}; /* who does it is not to be chosen here */
    char w[32], count[8];
    if (!*s || !(s = word(s, count, sizeof count))) return *s ? -EINVAL : 0;
    while (*s == ' ') s++;
    strlcpy(c->more, s, sizeof c->more);
    for (; *s && (s = word(s, w, sizeof w)); c->nmore++) {
        bool known = false;
        for (unsigned i = 0; i < countof(nothing); i++) known |= !strcmp(w, nothing[i]);
        if (!strcmp(w, "allow_discards")) c->discards = known = true;
        if (!strcmp(w, "iv_large_sectors")) c->large = known = true;
        if (!strncmp(w, "sector_size:", 12)) {
            uint32_t v = 0;
            for (const char *d = w + 12; *d >= '0' && *d <= '9'; d++) v = v * 10 + (uint32_t)(*d - '0');
            known = v >= 512 && v <= PAGE && !(v & (v - 1)), c->sector = v / 512;
        }
        if (!known) return -EINVAL;
        while (*s == ' ') s++;
    }
    return s && count[0] == (char)('0' + c->nmore) && !count[1] && strlen(c->more) + 1 < sizeof c->more ? 0 : -EINVAL;
}
bool crypt_discards(const Crypt *c) { return c->discards; }
uint32_t crypt_sector(const Crypt *c) { return c->sector * 512; }
size_t crypt_text(const Crypt *c, char *to, size_t cap, bool after) /* as it was said: before the disk, or after it */
{
    if (after) return c->nmore ? (size_t)ksnprintf(to, cap, "%u %s ", c->nmore, c->more) : 0;
    size_t n = (size_t)ksnprintf(to, cap, "%s ", c->cipher);
    for (uint32_t i = 0; i < c->nkey; i++) n += (size_t)ksnprintf(to + n, cap - n, "%02x", c->key[i]);
    return n + (size_t)ksnprintf(to + n, cap - n, " %lu ", c->first);
}
void crypt_run(const Crypt *c, uint64_t at, const uint8_t *from, uint8_t *to, size_t n, bool in) /* n bytes, whole sectors, from sector `at` of 512 bytes on */
{
    const size_t each = c->sector * 512ul;
    for (size_t done = 0; done < n;) {
        const uint64_t f = irq_save(); /* (for a page at most) */
        for (const size_t end = MIN(n, done + CHUNK); done < end; done += each, at += c->sector) {
            uint64_t v[2] = {(c->large ? at / c->sector : at) + c->first, 0};
            if (c->plain) v[0] = (uint32_t)v[0];
            uint8_t t[16];
            aes_one((const uint8_t (*)[16])c->tweak, c->rounds, (const uint8_t *)v, t);
            (in ? aes_xts_in : aes_xts_out)((const uint8_t (*)[16])(in ? c->in : c->out), c->rounds, t, from + done, to + done, each / 16);
        }
        irq_restore(f);
    }
}
