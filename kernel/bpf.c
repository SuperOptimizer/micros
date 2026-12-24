/* Programs that a program gives the kernel to choose by (BPF, the first kind of it): which packets a socket takes (packet.c), which calls a thread may make (seccomp.c).
   Such a program only goes forward, and ends; it is looked through before it runs, and then nothing in it has to be checked again but where it reads. */
#include "k.h"

static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t get32(const uint8_t *p) { return (uint32_t)get16(p) << 16 | get16(p + 2); }
enum { LD, LDX, ST, STX, ALU, JMP, RET, MISC };
bool bpf_sound(const Filter *f)
{
    for (int i = 0; i < f->n; i++) {
        const BpfOp *o = &f->op[i];
        int left = f->n - i - 1, how = o->code & 0xe0, what = o->code & 0xf0, size = o->code & 0x18;
        if (o->code > 0xff) return false;
        switch (o->code & 7) {
        case LD: case LDX:
            if (how > 0xa0 || size == 0x18 || (how == 0x60 && o->k > 15)) return false;
            if ((o->code & 7) == LDX && (how == 0x20 || how == 0x40)) return false;
            if (how == 0xa0 && o->code != 0xb1) return false;
            break;
        case ST: case STX:
            if (o->k > 15) return false;
            break;
        case ALU:
            if (what > 0xa0 || ((what == 0x30 || what == 0x90) && !(o->code & 8) && !o->k)) return false;
            break;
        case JMP:
            if (what > 0x40 || (!what ? o->k >= (uint32_t)left : o->yes >= left || o->no >= left)) return false;
            break;
        case RET: case MISC: break;
        }
    }
    return f->n && (f->op[f->n - 1].code & 7) == RET;
}
uint32_t bpf_run(const Filter *f, const Seen *s) /* so much of it is wanted; 0: none */
{
    uint32_t a = 0, x = 0, mem[16] = {0};
    for (int i = 0; i < f->n; i++) {
        const BpfOp *o = &f->op[i];
        uint32_t v = o->k;
        int kind = o->code & 7;
        if (kind == LD || kind == LDX) {
            int how = o->code & 0xe0, size = o->code & 0x18;
            if (how == 0x20 || how == 0x40) { /* from the frame, there or x further on */
                uint64_t at = (uint64_t)v + (how == 0x40 ? x : 0);
                size_t n = size == 0 ? 4 : size == 8 ? 2 : 1;
                if (how == 0x20 && v >= 0xfffff000) { /* what is not in it */
                    v -= 0xfffff000;
                    v = v == 0 ? s->proto : v == 4 ? s->whose : v == 8 ? (uint32_t)s->card : v == 28 ? (s->card == 1 ? 772 : 1) : 0;
                } else if (at + n > s->len) return 0;
                else if (s->native) memcpy(&v, s->p + at, 4);
                else v = n == 4 ? get32(s->p + at) : n == 2 ? get16(s->p + at) : s->p[at];
            } else if (how == 0x60) v = mem[v];
            else if (how == 0x80) v = (uint32_t)s->len;
            else if (how == 0xa0) { /* four times the low half of a byte: the length of an IP head */
                if (v >= s->len) return 0;
                v = (s->p[v] & 15) * 4u;
            }
            kind == LD ? (a = v) : (x = v);
        } else if (kind == ST) mem[v] = a;
        else if (kind == STX) mem[v] = x;
        else if (kind == ALU) {
            if (o->code & 8) v = x;
            switch (o->code >> 4) {
            case 0: a += v; break;
            case 1: a -= v; break;
            case 2: a *= v; break;
            case 3: case 9:
                if (!v) return 0;
                a = o->code >> 4 == 3 ? a / v : a % v;
                break;
            case 4: a |= v; break;
            case 5: a &= v; break;
            case 6: a = v < 32 ? a << v : 0; break;
            case 7: a = v < 32 ? a >> v : 0; break;
            case 8: a = -a; break;
            case 10: a ^= v; break;
            }
        } else if (kind == JMP) {
            if (o->code & 8) v = x;
            int how = o->code >> 4;
            i += !how ? (int)o->k : (how == 1 ? a == v : how == 2 ? a > v : how == 3 ? a >= v : (a & v) != 0) ? o->yes : o->no;
        } else if (kind == RET) return (o->code & 0x18) == 0x10 ? a : v;
        else if (o->code & 0x80) a = x;
        else x = a;
    }
    return 0;
}
