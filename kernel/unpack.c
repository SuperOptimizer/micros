/* What squashfs packs its blocks with, unpacked: zlib, LZMA2 (as xz has it), LZO, LZ4 and Zstandard. Each from memory to memory, a block at a time; what was
   unpacked is all that a match can refer to. The input is anybody's: nothing in it leads outside of either. No tables are kept from one block to the next:
   they are in `work`, of UNPACK_WORK bytes. (tests/unpack.sh tries it on Linux, with damaged input too.) */
#include "unpack.h"

typedef struct {
    uint8_t *at, *start, *end;
} To;
static inline bool copy(To *o, size_t back, size_t n) /* a match: it may overlap what it makes */
{
    if (!back || back > (size_t)(o->at - o->start) || n > (size_t)(o->end - o->at)) return false;
    uint8_t *d = o->at;
    const uint8_t *s = d - back;
    o->at += n;
    if (back >= n) return memcpy(d, s, n), true;
    while (n--) *d++ = *s++;
    return true;
}
static inline bool plain(To *o, const uint8_t **in, const uint8_t *end, size_t n)
{
    if (n > (size_t)(end - *in) || n > (size_t)(o->end - o->at)) return false;
    memcpy(o->at, *in, n), o->at += n, *in += n;
    return true;
}
static inline uint32_t le16(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8; }
static inline uint32_t le32(const uint8_t *p) { return le16(p) | le16(p + 2) << 16; }

/* ---- LZ4 ---- */

static bool lz4(To *o, const uint8_t *in, const uint8_t *end)
{
    while (in < end) {
        const uint8_t t = *in++;
        size_t n = t >> 4;
        for (uint8_t b = 255; n >= 15 && b == 255; n += b) {
            if (in == end) return false;
            b = *in++;
        }
        if (!plain(o, &in, end, n)) return false;
        if (in == end) return true;
        if (end - in < 2) return false;
        const size_t back = le16(in);
        in += 2, n = t & 15;
        for (uint8_t b = 255; n >= 15 && b == 255; n += b) {
            if (in == end) return false;
            b = *in++;
        }
        if (!copy(o, back, n + 4)) return false;
    }
    return true;
}

/* ---- LZO1X ---- */

static bool lzo_more(const uint8_t **in, const uint8_t *end, size_t *n) /* a length that goes on: so many times 255, and the rest */
{
    for (; *in < end && !**in; ++*in) *n += 255;
    if (*in == end) return false;
    *n += *(*in)++;
    return true;
}
static bool lzo(To *o, const uint8_t *in, const uint8_t *end)
{
    size_t n, back;
    unsigned state = 0; /* how many bytes came as they are before: 0, 1 to 3, or 4: more */
    if (in == end) return false;
    if (*in > 17) {
        n = *in++ - 17u;
        if (!plain(o, &in, end, n)) return false;
        state = n < 4 ? (unsigned)n : 4;
    }
    for (;;) {
        if (in == end) return false;
        const unsigned t = *in++;
        unsigned next;
        if (t < 16 && !state) {
            n = t + 3;
            if (!t && (n = 18, !lzo_more(&in, end, &n))) return false;
            if (!plain(o, &in, end, n)) return false;
            state = 4;
            continue;
        }
        if (t >= 64) {
            if (in == end) return false;
            n = (t >> 5) + 1, back = 1 + (t >> 2 & 7) + ((size_t)*in++ << 3), next = t & 3;
        } else if (t >= 32) {
            n = (t & 31) + 2;
            if (!(t & 31) && (n = 33, !lzo_more(&in, end, &n))) return false;
            if (end - in < 2) return false;
            back = 1 + (le16(in) >> 2), next = in[0] & 3, in += 2;
        } else if (t >= 16) {
            n = (t & 7) + 2;
            if (!(t & 7) && (n = 9, !lzo_more(&in, end, &n))) return false;
            if (end - in < 2) return false;
            back = ((size_t)(t & 8) << 11) + (le16(in) >> 2), next = in[0] & 3, in += 2;
            if (!back) return n == 3 && in == end; /* the end */
            back += 0x4000;
        } else {
            if (in == end) return false;
            n = state == 4 ? 3 : 2, back = (state == 4 ? 0x801 : 1) + (t >> 2) + ((size_t)*in++ << 2), next = t & 3;
        }
        if (!copy(o, back, n) || !plain(o, &in, end, next)) return false;
        state = next;
    }
}

/* ---- zlib ---- */

typedef struct {
    const uint8_t *in, *end;
    uint64_t v;
    unsigned n;
    bool bad;
} Bits; /* the lowest first */
static inline uint32_t bits(Bits *b, unsigned n)
{
    while (b->n < n) {
        if (b->in == b->end) return b->bad = true, 0;
        b->v |= (uint64_t)*b->in++ << b->n, b->n += 8;
    }
    const uint32_t r = (uint32_t)(b->v & ((1ull << n) - 1));
    return b->v >>= n, b->n -= n, r;
}
typedef struct {
    uint16_t count[16], sym[288];
} Codes;
static bool codes_make(Codes *c, const uint8_t *len, unsigned n)
{
    uint16_t at[16];
    memset(c->count, 0, sizeof c->count);
    for (unsigned i = 0; i < n; i++) c->count[len[i]]++;
    c->count[0] = 0;
    int left = 1;
    for (int i = 1; i < 16; i++)
        if ((left = 2 * left - c->count[i]) < 0) return false;
    at[1] = 0;
    for (int i = 1; i < 15; i++) at[i + 1] = at[i] + c->count[i];
    for (unsigned i = 0; i < n; i++)
        if (len[i]) c->sym[at[len[i]]++] = (uint16_t)i;
    return true;
}
static inline int code(Bits *b, const Codes *c)
{
    while (b->n < 15 && b->in < b->end) b->v |= (uint64_t)*b->in++ << b->n, b->n += 8;
    int at = 0, first = 0, is = 0;
    uint64_t v = b->v;
    for (unsigned l = 1; l < 16 && l <= b->n; l++, v >>= 1) {
        is |= (int)(v & 1);
        const int k = c->count[l];
        if (is - k < first) return b->v >>= l, b->n -= l, c->sym[at + is - first];
        at += k, first = (first + k) << 1, is <<= 1;
    }
    return b->bad = true, -1;
}
static bool zlib(To *o, const uint8_t *in, const uint8_t *end, void *work)
{
    static const uint16_t lens[] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const uint8_t lenx[] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const uint16_t dist[] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static const uint8_t order[] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    Codes *lit = work, *far = lit + 1;
    uint8_t *len = (uint8_t *)(far + 1);
    if (end - in < 6 || (in[0] & 15) != 8 || (in[0] << 8 | in[1]) % 31 || in[1] & 32) return false;
    Bits b = {.in = in + 2, .end = end};
    for (bool last = false; !last;) {
        last = bits(&b, 1);
        const uint32_t kind = bits(&b, 2);
        if (b.bad || kind == 3) return false;
        if (!kind) {
            bits(&b, b.n & 7);
            const uint32_t n = bits(&b, 16), not = bits(&b, 16);
            if (b.bad || n != (~not & 0xffff)) return false;
            while (b.n) b.in--, b.n -= 8; /* (what was taken too early) */
            b.v = 0;
            if (!plain(o, &b.in, end, n)) return false;
            continue;
        }
        if (kind == 1) {
            memset(len, 8, 144), memset(len + 144, 9, 112), memset(len + 256, 7, 24), memset(len + 280, 8, 8), codes_make(lit, len, 288);
            memset(len, 5, 30), codes_make(far, len, 30);
        } else {
            const uint32_t nl = bits(&b, 5) + 257, nd = bits(&b, 5) + 1, nc = bits(&b, 4) + 4;
            if (nl > 286 || nd > 30) return false;
            memset(len, 0, 19);
            for (uint32_t i = 0; i < nc; i++) len[order[i]] = (uint8_t)bits(&b, 3);
            if (b.bad || !codes_make(lit, len, 19)) return false;
            for (uint32_t i = 0; i < nl + nd;) {
                const int s = code(&b, lit);
                if (s < 0 || (s == 16 && !i)) return false;
                if (s < 16) {
                    len[i++] = (uint8_t)s;
                    continue;
                }
                const uint8_t what = s == 16 ? len[i - 1] : 0;
                uint32_t n = s == 16 ? 3 + bits(&b, 2) : s == 17 ? 3 + bits(&b, 3) : 11 + bits(&b, 7);
                if (b.bad || n > nl + nd - i) return false;
                while (n--) len[i++] = what;
            }
            if (!len[256] || !codes_make(far, len + nl, nd) || !codes_make(lit, len, nl)) return false;
        }
        for (;;) {
            int s = code(&b, lit);
            if (s < 0) return false;
            if (s == 256) break;
            if (s < 256) {
                if (o->at == o->end) return false;
                *o->at++ = (uint8_t)s;
                continue;
            }
            if ((s -= 257) >= 29) return false;
            const size_t n = lens[s] + bits(&b, lenx[s]);
            if ((s = code(&b, far)) < 0 || s >= 30) return false;
            const size_t back = dist[s] + bits(&b, s < 4 ? 0 : (unsigned)s / 2 - 1);
            if (b.bad || !copy(o, back, n)) return false;
        }
    }
    return true;
}

/* ---- xz: LZMA2, and what it may have done to x86's jumps before ---- */

enum { L_STATES = 12, L_LIT = 0x300 << 4 /* lc + lp is 4 at most */ };
typedef struct {
    uint16_t choice[2], low[16][8], mid[16][8], high[256];
} Len;
typedef struct {
    uint16_t match[L_STATES][16], rep[L_STATES], rep0[L_STATES], rep1[L_STATES], rep2[L_STATES], rep0_long[L_STATES][16], slot[4][64], special[128], align[16];
    Len len, relen;
    uint16_t lit[L_LIT];
} Probs;
typedef struct {
    const uint8_t *in, *end;
    uint32_t range, code;
    bool bad;
} Range;
static inline void norm(Range *r)
{
    if (r->range >> 24) return;
    r->range <<= 8, r->code <<= 8;
    if (r->in == r->end) r->bad = true;
    else r->code |= *r->in++;
}
static inline unsigned bit(Range *r, uint16_t *p)
{
    norm(r);
    const uint32_t b = (r->range >> 11) * *p;
    if (r->code < b) return r->range = b, *p += (uint16_t)((2048 - *p) >> 5), 0;
    return r->range -= b, r->code -= b, *p -= *p >> 5, 1;
}
static unsigned tree(Range *r, uint16_t *p, unsigned n)
{
    unsigned m = 1;
    for (unsigned i = 0; i < n; i++) m = m << 1 | bit(r, &p[m]);
    return m - (1u << n);
}
static unsigned back_tree(Range *r, uint16_t *p, unsigned n)
{
    unsigned m = 1, v = 0;
    for (unsigned i = 0; i < n; i++) {
        const unsigned b = bit(r, &p[m]);
        m = m << 1 | b, v |= b << i;
    }
    return v;
}
static unsigned length(Range *r, Len *l, unsigned pos)
{
    if (!bit(r, &l->choice[0])) return 2 + tree(r, l->low[pos], 3);
    if (!bit(r, &l->choice[1])) return 10 + tree(r, l->mid[pos], 3);
    return 18 + tree(r, l->high, 8);
}
typedef struct {
    Probs *p;
    unsigned lc, lp, pb, state;
    uint32_t rep[4];
} Lzma;
static bool lzma(Lzma *z, To *o, uint8_t *until, Range *r) /* one chunk */
{
    Probs *p = z->p;
    uint32_t *rep = z->rep;
    unsigned st = z->state;
    while (o->at < until) {
        const size_t at = (size_t)(o->at - o->start);
        const unsigned pos = (unsigned)at & ((1u << z->pb) - 1);
        if (r->bad) return false;
        if (!bit(r, &p->match[st][pos])) {
            uint16_t *lit = p->lit + 0x300 * ((((unsigned)at & ((1u << z->lp) - 1)) << z->lc) + (at ? (unsigned)o->at[-1] >> (8 - z->lc) : 0));
            unsigned s = 1;
            if (st >= 7) {
                if (rep[0] >= at) return false;
                unsigned m = o->at[-(ptrdiff_t)rep[0] - 1];
                while (s < 256) {
                    const unsigned mb = m >> 7 & 1, b = bit(r, &lit[((1 + mb) << 8) + s]);
                    m <<= 1, s = s << 1 | b;
                    if (mb != b) break;
                }
            }
            while (s < 256) s = s << 1 | bit(r, &lit[s]);
            *o->at++ = (uint8_t)s;
            st = st < 4 ? 0 : st < 10 ? st - 3 : st - 6;
            continue;
        }
        unsigned n;
        if (!bit(r, &p->rep[st])) {
            rep[3] = rep[2], rep[2] = rep[1], rep[1] = rep[0];
            n = length(r, &p->len, pos);
            const unsigned slot = tree(r, p->slot[n - 2 < 3 ? n - 2 : 3], 6);
            uint32_t d = slot;
            if (slot >= 4) {
                const unsigned more = (slot >> 1) - 1;
                d = (2 | (slot & 1)) << more;
                if (slot < 14) d += back_tree(r, p->special + d - slot, more);
                else {
                    uint32_t v = 0;
                    for (unsigned i = more - 4; i--;) {
                        norm(r), r->range >>= 1;
                        const uint32_t b = r->code >= r->range;
                        r->code -= r->range & (0 - b), v = v << 1 | b;
                    }
                    d += (v << 4) + back_tree(r, p->align, 4);
                }
            }
            rep[0] = d, st = st < 7 ? 7 : 10;
        } else {
            if (!at) return false;
            if (!bit(r, &p->rep0[st])) {
                if (!bit(r, &p->rep0_long[st][pos])) {
                    st = st < 7 ? 9 : 11;
                    if (!copy(o, (size_t)rep[0] + 1, 1)) return false;
                    continue;
                }
            } else {
                uint32_t d;
                if (!bit(r, &p->rep1[st])) d = rep[1];
                else {
                    if (!bit(r, &p->rep2[st])) d = rep[2];
                    else d = rep[3], rep[3] = rep[2];
                    rep[2] = rep[1];
                }
                rep[1] = rep[0], rep[0] = d;
            }
            n = length(r, &p->relen, pos), st = st < 7 ? 8 : 11;
        }
        if (n > (size_t)(until - o->at) || !copy(o, (size_t)rep[0] + 1, n)) return false;
    }
    z->state = st;
    norm(r);
    return !r->bad && r->in == r->end && !r->code;
}
static bool lzma2(To *o, const uint8_t **from, const uint8_t *end, void *work)
{
    Lzma z = {.p = work};
    bool probs = false, begun = false;
    for (const uint8_t *in = *from;;) {
        if (in == end) return false;
        const unsigned c = *in++;
        if (!c) return *from = in, true;
        if (c == 1 || c >= 0xe0) begun = true; /* (what came before is not to be referred to: it never is, then) */
        if (!begun || (c > 2 && c < 0x80)) return false;
        if (c < 0x80) {
            if (end - in < 2) return false;
            const size_t n = (size_t)(in[0] << 8 | in[1]) + 1;
            in += 2;
            if (!plain(o, &in, end, n)) return false;
            continue;
        }
        if (end - in < 5) return false;
        const size_t out = ((size_t)(c & 31) << 16 | (size_t)in[0] << 8 | in[1]) + 1, n = (size_t)(in[2] << 8 | in[3]) + 1;
        in += 4;
        if (c >= 0xc0) {
            unsigned v = *in++;
            if (v >= 225) return false;
            z.pb = v / 45, v %= 45, z.lp = v / 9, z.lc = v % 9;
            if (z.lc + z.lp > 4) return false;
            probs = true;
        }
        if (!probs) return false;
        if (c >= 0xa0) {
            uint16_t *p = (uint16_t *)z.p;
            for (size_t i = 0; i < sizeof(Probs) / 2; i++) p[i] = 1024;
            z.state = 0, memset(z.rep, 0, sizeof z.rep);
        }
        if (n < 5 || n > (size_t)(end - in) || out > (size_t)(o->end - o->at) || in[0]) return false;
        Range r = {.in = in + 5, .end = in + n, .range = ~0u, .code = (uint32_t)in[1] << 24 | (uint32_t)in[2] << 16 | (uint32_t)in[3] << 8 | in[4]};
        if (!lzma(&z, o, o->at + out, &r)) return false;
        in += n;
    }
}
static void x86_back(uint8_t *b, size_t n) /* the addresses that calls and jumps go to had been made absolute, which packs better */
{
    static const bool ok[8] = {true, true, true, false, true, false, false, false};
    static const uint8_t which[8] = {0, 1, 2, 2, 3, 3, 3, 3};
    uint32_t mask = 0;
    size_t last = ~0ul;
    if (n <= 4) return;
    n -= 4;
    for (size_t i = 0; i < n; i++) {
        if ((b[i] & 0xfe) != 0xe8) continue;
        last = i - last;
        if (last > 3) mask = 0;
        else {
            mask = (mask << (last - 1)) & 7;
            if (mask) {
                const uint8_t t = b[i + 4 - which[mask]];
                if (!ok[mask] || !t || t == 0xff) {
                    last = i, mask = mask << 1 | 1;
                    continue;
                }
            }
        }
        last = i;
        if (b[i + 4] && b[i + 4] != 0xff) {
            mask = mask << 1 | 1;
            continue;
        }
        uint32_t v = le32(b + i + 1), d;
        for (;;) {
            d = v - (uint32_t)(i + 5);
            if (!mask) break;
            const unsigned k = which[mask] * 8u;
            const uint8_t t = (uint8_t)(d >> (24 - k));
            if (t && t != 0xff) break;
            v = d ^ ((1u << (32 - k)) - 1);
        }
        d &= 0x1ffffff, d |= 0 - (d & 0x1000000);
        b[i + 1] = (uint8_t)d, b[i + 2] = (uint8_t)(d >> 8), b[i + 3] = (uint8_t)(d >> 16), b[i + 4] = (uint8_t)(d >> 24), i += 4;
    }
}
static bool xz(To *o, const uint8_t *in, const uint8_t *end, void *work)
{
    bool jumps = false;
    if (end - in < 32 || memcmp(in, "\xfd" "7zXZ\0", 6)) return false;
    in += 12;
    const size_t head = (in[0] + 1u) * 4; /* one block, of which we take the filters and no more */
    if (!in[0] || head + 12 > (size_t)(end - in)) return false;
    const uint8_t *h = in + 2, *hend = in + head - 4;
    const unsigned flags = in[1];
    if (flags & 0x3c) return false;
    for (unsigned k = 0; k < 2; k++) /* its sizes, packed and not */
        if (flags & (k ? 0x80 : 0x40)) {
            while (h < hend && *h & 0x80) h++;
            h++;
        }
    for (unsigned i = 0; i <= (flags & 3); i++) {
        if (hend - h < 2 || h[1] > hend - h - 2) return false;
        if (i == (flags & 3) ? h[0] != 0x21 : h[0] != 4 || h[1]) return false; /* LZMA2 is the last; before it x86's */
        jumps |= h[0] == 4, h += 2 + h[1];
    }
    in += head;
    if (!lzma2(o, &in, end, work)) return false;
    if (jumps) x86_back(o->start, (size_t)(o->at - o->start));
    return true;
}

/* ---- Zstandard ---- */

typedef struct {
    const uint8_t *start;
    int64_t at; /* so many bits are left; less than none: there were not so many */
} Back; /* bits that are read from their end on */
static bool back_open(Back *b, const uint8_t *in, size_t n)
{
    if (!n || !in[n - 1]) return false;
    *b = (Back){in, (int64_t)n * 8 - 1 - (__builtin_clz(in[n - 1]) - 24)};
    return true;
}
static inline uint64_t back_bits(Back *b, unsigned n) /* 56 at most; zeroes, where there are none */
{
    b->at -= n;
    uint64_t v = 0;
    int64_t from = b->at, lose = 0;
    if (from < 0) lose = -from, from = 0;
    if (lose >= n) return 0;
    const unsigned need = (unsigned)(n - lose), skip = (unsigned)from & 7, all = (skip + need + 7) / 8;
    for (unsigned i = 0; i < all; i++) v |= (uint64_t)b->start[from / 8 + i] << (8 * i);
    return ((v >> skip) & ((1ull << need) - 1)) << lose;
}
typedef struct {
    uint8_t sym, bits;
    uint16_t base;
} Cell;
typedef struct {
    uint8_t log;
    bool there;
    Cell c[512];
} Fse;
static bool fse_make(Fse *f, const int16_t *norm, unsigned syms, unsigned log)
{
    uint16_t next[256];
    const unsigned size = 1u << log, step = (size >> 1) + (size >> 3) + 3;
    unsigned high = size, at = 0;
    for (unsigned s = 0; s < syms; s++)
        if (norm[s] == -1) f->c[--high].sym = (uint8_t)s, next[s] = 1;
        else next[s] = (uint16_t)norm[s];
    for (unsigned s = 0; s < syms; s++)
        for (int i = 0; i < norm[s]; i++) {
            f->c[at].sym = (uint8_t)s;
            do at = (at + step) & (size - 1);
            while (at >= high);
        }
    if (at) return false;
    for (unsigned i = 0; i < size; i++) {
        const unsigned n = next[f->c[i].sym]++;
        if (!n) return false;
        f->c[i].bits = (uint8_t)(log - (31u - (unsigned)__builtin_clz(n)));
        f->c[i].base = (uint16_t)((n << f->c[i].bits) - size);
    }
    return f->log = (uint8_t)log, f->there = true;
}
static size_t fse_read(Fse *f, const uint8_t *in, size_t n, unsigned syms, unsigned most) /* the table as it is written: how many bytes; 0: bad */
{
    int16_t norm[256];
    Bits b = {.in = in, .end = in + n};
    const unsigned log = bits(&b, 4) + 5;
    if (b.bad || log > most) return 0;
    int left = (1 << log) + 1;
    unsigned s = 0;
    while (left > 1 && s < syms) {
        const unsigned w = 32 - (unsigned)__builtin_clz((unsigned)left), low = (1u << w) - 1 - (unsigned)left; /* values below `low` take one bit less */
        while (b.n < w && b.in < b.end) b.v |= (uint64_t)*b.in++ << b.n, b.n += 8;
        unsigned v = (unsigned)(b.v & ((1u << (w - 1)) - 1)), take = w - 1;
        if (v >= low) {
            v = (unsigned)(b.v & ((1u << w) - 1)), take = w;
            if (v >= 1u << (w - 1)) v -= low;
        }
        bits(&b, take);
        if (b.bad) return 0;
        const int p = (int)v - 1;
        norm[s++] = (int16_t)p, left -= p < 0 ? -p : p;
        if (left < 1) return 0;
        for (unsigned r = 3; !p && r == 3;) { /* and how many more there are none of */
            r = bits(&b, 2);
            if (b.bad || s + r > syms) return 0;
            for (unsigned i = 0; i < r; i++) norm[s++] = 0;
        }
    }
    if (left != 1 || !fse_make(f, norm, s, log)) return 0;
    return (size_t)(b.in - in) - b.n / 8;
}
typedef struct {
    uint8_t sym, bits;
} Huf;
typedef struct {
    Fse ll, of, ml, w;
    Huf huf[2048];
    unsigned hlog; /* 0: there is no table yet */
    uint8_t lits[1 << 17];
} Zstd;
static size_t huf_read(Zstd *z, const uint8_t *in, size_t n)
{
    uint8_t w[256];
    unsigned k = 0, total = 0, at[13] = {0};
    size_t used;
    if (!n) return 0;
    if (in[0] >= 128) {
        k = in[0] - 127u, used = 1 + (k + 1) / 2;
        if (used > n) return 0;
        for (unsigned i = 0; i < k; i++) w[i] = i & 1 ? in[1 + i / 2] & 15 : in[1 + i / 2] >> 4;
    } else {
        used = 1 + in[0];
        if (used > n) return 0;
        const size_t t = fse_read(&z->w, in + 1, in[0], 13, 6);
        Back b;
        if (!t || t > in[0] || !back_open(&b, in + 1 + t, in[0] - t)) return 0;
        unsigned s[2] = {(unsigned)back_bits(&b, z->w.log), (unsigned)back_bits(&b, z->w.log)};
        if (b.at < 0) return 0;
        for (unsigned i = 0;; i ^= 1) { /* two take turns, until there is nothing left */
            if (k >= 254) return 0;
            const Cell c = z->w.c[s[i]];
            w[k++] = c.sym;
            s[i] = c.base + (unsigned)back_bits(&b, c.bits);
            if (b.at < 0) {
                w[k++] = z->w.c[s[i ^ 1]].sym;
                break;
            }
        }
    }
    for (unsigned i = 0; i < k; i++) {
        if (w[i] > 12) return 0;
        total += w[i] ? 1u << (w[i] - 1) : 0;
    }
    if (!total) return 0;
    const unsigned log = 32 - (unsigned)__builtin_clz(total), rest = (1u << log) - total;
    if (log > 11 || rest & (rest - 1)) return 0;
    w[k++] = (uint8_t)(32 - __builtin_clz(rest)); /* the last is what is missing */
    for (unsigned i = 0; i < k; i++) at[w[i]] += w[i] ? 1u << (w[i] - 1) : 0;
    unsigned sum = 0;
    for (unsigned i = 1; i <= 12; i++) {
        const unsigned c = at[i];
        at[i] = sum, sum += c;
    }
    for (unsigned i = 0; i < k; i++)
        for (unsigned j = 0; w[i] && j < 1u << (w[i] - 1); j++) z->huf[at[w[i]]++] = (Huf){(uint8_t)i, (uint8_t)(log + 1 - w[i])};
    return z->hlog = log, used;
}
static bool huf_run(const Zstd *z, const uint8_t *in, size_t n, uint8_t *to, size_t want)
{
    Back b;
    if (!back_open(&b, in, n)) return false;
    const unsigned log = z->hlog, mask = (1u << log) - 1;
    unsigned s = (unsigned)back_bits(&b, log);
    while (want--) {
        const Huf h = z->huf[s & mask];
        *to++ = h.sym, s = s << h.bits | (unsigned)back_bits(&b, h.bits);
    }
    return b.at == -(int64_t)log;
}
static long literals(Zstd *z, const uint8_t *in, size_t n, const uint8_t **lits, size_t *many) /* how many bytes they took; -1: bad */
{
    const unsigned kind = in[0] & 3, how = in[0] >> 2 & 3;
    size_t head, size, packed = 0;
    if (kind < 2) {
        head = how == 1 ? 2 : how == 3 ? 3 : 1;
        if (n < head) return -1;
        size = head == 1 ? in[0] >> 3 : head == 2 ? le16(in) >> 4 : (le16(in) | (size_t)in[2] << 16) >> 4;
        if (size > sizeof z->lits || head + (kind ? 1 : size) > n) return -1;
        *many = size;
        if (!kind) return *lits = in + head, (long)(head + size);
        memset(z->lits, in[head], size), *lits = z->lits;
        return (long)head + 1;
    }
    head = how < 2 ? 3 : how + 2;
    if (n < head) return -1;
    uint64_t v = 0;
    for (size_t i = 0; i < head; i++) v |= (uint64_t)in[i] << (8 * i);
    const unsigned w = how < 2 ? 10 : how == 2 ? 14 : 18;
    size = v >> 4 & ((1u << w) - 1), packed = v >> (4 + w) & ((1u << w) - 1);
    if (size > sizeof z->lits || packed > n - head) return -1;
    const uint8_t *p = in + head;
    size_t left = packed;
    if (kind == 2) {
        const size_t t = huf_read(z, p, left);
        if (!t) return -1;
        p += t, left -= t;
    } else if (!z->hlog) return -1;
    *lits = z->lits, *many = size;
    if (!how) return huf_run(z, p, left, z->lits, size) ? (long)(head + packed) : -1;
    if (left < 6 || size < 6) return -1;
    const size_t a = le16(p), b = le16(p + 2), c = le16(p + 4), each = (size + 3) / 4;
    if (6 + a + b + c > left || 3 * each > size) return -1;
    p += 6, left -= 6;
    if (!huf_run(z, p, a, z->lits, each) || !huf_run(z, p + a, b, z->lits + each, each) || !huf_run(z, p + a + b, c, z->lits + 2 * each, each)) return -1;
    return huf_run(z, p + a + b + c, left - a - b - c, z->lits + 3 * each, size - 3 * each) ? (long)(head + packed) : -1;
}
static size_t table(Fse *f, unsigned kind, const uint8_t *in, size_t n, unsigned syms, unsigned most, const int16_t *usual, unsigned nusual, unsigned log) /* bytes + 1; 0: bad */
{
    if (kind == 0) return fse_make(f, usual, nusual, log) ? 1 : 0;
    if (kind == 1) return n && in[0] < syms ? f->log = 0, f->c[0] = (Cell){in[0], 0, 0}, f->there = true, 2 : 0;
    if (kind == 3) return f->there ? 1 : 0;
    const size_t t = fse_read(f, in, n, syms, most);
    return t ? t + 1 : 0;
}
static bool zstd_block(Zstd *z, To *o, const uint8_t *in, size_t n, uint32_t rep[3])
{
    static const int16_t ll[] = {4, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 3, 2, 1, 1, 1, 1, 1, -1, -1, -1, -1};
    static const int16_t ml[] = {1, 4, 3, 2, 2, 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1, -1, -1};
    static const int16_t of[] = {1, 1, 1, 1, 1, 1, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1};
    static const uint32_t llb[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 18, 20, 22, 24, 28, 32, 40, 48, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768, 65536};
    static const uint8_t llx[] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 3, 3, 4, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    static const uint32_t mlb[] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 37, 39, 41, 43, 47, 51, 59, 67, 83, 99, 131, 259, 515, 1027, 2051, 4099, 8195, 16387, 32771, 65539};
    static const uint8_t mlx[] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 3, 3, 4, 4, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    const uint8_t *lits, *end = in + n;
    size_t many, t;
    if (!n) return false;
    const long got = literals(z, in, n, &lits, &many);
    if (got < 0 || (in += got) == end) return false;
    const uint8_t *lend = lits + many;
    unsigned seqs = *in++;
    if (!seqs) return in == end && plain(o, &lits, lend, many);
    if (seqs >= 128) {
        if (end - in < 1 + (seqs == 255)) return false;
        seqs = seqs == 255 ? in[0] + ((unsigned)in[1] << 8) + 0x7f00 : ((seqs - 128) << 8) + in[0], in += seqs >= 0x7f00 ? 2 : 1;
    }
    if (in == end) return false;
    const unsigned how = *in++;
    if (how & 3) return false;
    if (!(t = table(&z->ll, how >> 6, in, (size_t)(end - in), 36, 9, ll, 36, 6))) return false;
    in += t - 1;
    if (!(t = table(&z->of, how >> 4 & 3, in, (size_t)(end - in), 32, 8, of, 29, 5))) return false;
    in += t - 1;
    if (!(t = table(&z->ml, how >> 2 & 3, in, (size_t)(end - in), 53, 9, ml, 53, 6))) return false;
    in += t - 1;
    Back b;
    if (!back_open(&b, in, (size_t)(end - in))) return false;
    unsigned sl = (unsigned)back_bits(&b, z->ll.log), so = (unsigned)back_bits(&b, z->of.log), sm = (unsigned)back_bits(&b, z->ml.log);
    while (seqs--) {
        const Cell cl = z->ll.c[sl], co = z->of.c[so], cm = z->ml.c[sm];
        if (co.sym > 31) return false;
        uint64_t back = (1ull << co.sym) + back_bits(&b, co.sym);
        const size_t nm = mlb[cm.sym] + (size_t)back_bits(&b, mlx[cm.sym]), nl = llb[cl.sym] + (size_t)back_bits(&b, llx[cl.sym]);
        if (back > 3) back -= 3, rep[2] = rep[1], rep[1] = rep[0], rep[0] = (uint32_t)back;
        else { /* one of the last three again */
            const unsigned k = (unsigned)back - 1 + !nl;
            back = k < 3 ? rep[k] : rep[0] - 1;
            if (k > 1) rep[2] = rep[1];
            if (k) rep[1] = rep[0], rep[0] = (uint32_t)back;
        }
        if (b.at < 0 || !plain(o, &lits, lend, nl) || !copy(o, back, nm)) return false;
        if (!seqs) break;
        sl = cl.base + (unsigned)back_bits(&b, cl.bits), sm = cm.base + (unsigned)back_bits(&b, cm.bits), so = co.base + (unsigned)back_bits(&b, co.bits);
    }
    return b.at == 0 && plain(o, &lits, lend, (size_t)(lend - lits));
}
static bool zstd(To *o, const uint8_t *in, const uint8_t *end, void *work)
{
    Zstd *z = work;
    uint32_t rep[3] = {1, 4, 8};
    if (end - in < 6 || le32(in) != 0xfd2fb528) return false;
    const unsigned d = in[4], size = d >> 6;
    if (d & 0x0b) return false; /* dictionaries */
    const size_t skip = 5 + !(d & 32) + (size ? 1u << size : (d & 32) >> 5);
    if (skip > (size_t)(end - in)) return false;
    in += skip, z->hlog = 0, z->ll.there = z->of.there = z->ml.there = false;
    for (bool last = false; !last;) {
        if (end - in < 3) return false;
        const uint32_t h = le16(in) | (uint32_t)in[2] << 16, kind = h >> 1 & 3;
        const size_t n = h >> 3;
        in += 3, last = h & 1;
        if (kind == 3 || n > 1 << 17 || (kind == 1 ? 1 : n) > (size_t)(end - in)) return false;
        if (kind == 0 && !plain(o, &in, end, n)) return false;
        if (kind == 1) {
            if (n > (size_t)(o->end - o->at)) return false;
            memset(o->at, *in++, n), o->at += n;
        }
        if (kind == 2) {
            if (!zstd_block(z, o, in, n, rep)) return false;
            in += n;
        }
    }
    return true;
}

static_assert(UNPACK_WORK >= sizeof(Zstd) && UNPACK_WORK >= sizeof(Probs) && UNPACK_WORK >= 2 * sizeof(Codes) + 320);
long unpack(int how, const uint8_t *in, size_t n, uint8_t *to, size_t cap, void *work)
{
    To o = {to, to, to + cap};
    const uint8_t *end = in + n;
    const bool ok = how == UNPACK_ZLIB ? zlib(&o, in, end, work) : how == UNPACK_LZO ? lzo(&o, in, end) : how == UNPACK_XZ ? xz(&o, in, end, work) :
                    how == UNPACK_LZ4 ? lz4(&o, in, end) : how == UNPACK_ZSTD && zstd(&o, in, end, work);
    return ok ? (long)(o.at - to) : -1;
}
