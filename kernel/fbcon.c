/* Text on the firmware's framebuffer, which the loader mapped, so this works from the kernel's first line. There are several screens, one of them to be
   seen: the console's, which has what the kernel says, and one for each of the terminals /dev/tty1 and on (tty.c), as on Linux. Each understands what
   programs say to a terminal of the kind `linux`: moving about, colours, a region that scrolls, UTF-8. What is on a screen is kept as characters, and only
   those that change are painted. The font has ASCII; lines and blocks are made from what they are, other letters lose their accents, and what is left is a `?`. */
#include "k.h"

/* 8x8 glyphs for ASCII 32..126, a row a byte, bit 0 the leftmost pixel: the public-domain IBM PC BIOS font, in the
   layout of Daniel Hepper's font8x8. */
static const uint8_t font[95][8] = {
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, {0x18, 0x3c, 0x3c, 0x18, 0x18, 0x00, 0x18, 0x00}, {0x36, 0x36, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
    {0x36, 0x36, 0x7f, 0x36, 0x7f, 0x36, 0x36, 0x00}, {0x0c, 0x3e, 0x03, 0x1e, 0x30, 0x1f, 0x0c, 0x00}, {0x00, 0x63, 0x33, 0x18, 0x0c, 0x66, 0x63, 0x00},
    {0x1c, 0x36, 0x1c, 0x6e, 0x3b, 0x33, 0x6e, 0x00}, {0x06, 0x06, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00}, {0x18, 0x0c, 0x06, 0x06, 0x06, 0x0c, 0x18, 0x00},
    {0x06, 0x0c, 0x18, 0x18, 0x18, 0x0c, 0x06, 0x00}, {0x00, 0x66, 0x3c, 0xff, 0x3c, 0x66, 0x00, 0x00}, {0x00, 0x0c, 0x0c, 0x3f, 0x0c, 0x0c, 0x00, 0x00},
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x0c, 0x0c, 0x06}, {0x00, 0x00, 0x00, 0x3f, 0x00, 0x00, 0x00, 0x00}, {0x00, 0x00, 0x00, 0x00, 0x00, 0x0c, 0x0c, 0x00},
    {0x60, 0x30, 0x18, 0x0c, 0x06, 0x03, 0x01, 0x00}, {0x3e, 0x63, 0x73, 0x7b, 0x6f, 0x67, 0x3e, 0x00}, {0x0c, 0x0e, 0x0c, 0x0c, 0x0c, 0x0c, 0x3f, 0x00},
    {0x1e, 0x33, 0x30, 0x1c, 0x06, 0x33, 0x3f, 0x00}, {0x1e, 0x33, 0x30, 0x1c, 0x30, 0x33, 0x1e, 0x00}, {0x38, 0x3c, 0x36, 0x33, 0x7f, 0x30, 0x78, 0x00},
    {0x3f, 0x03, 0x1f, 0x30, 0x30, 0x33, 0x1e, 0x00}, {0x1c, 0x06, 0x03, 0x1f, 0x33, 0x33, 0x1e, 0x00}, {0x3f, 0x33, 0x30, 0x18, 0x0c, 0x0c, 0x0c, 0x00},
    {0x1e, 0x33, 0x33, 0x1e, 0x33, 0x33, 0x1e, 0x00}, {0x1e, 0x33, 0x33, 0x3e, 0x30, 0x18, 0x0e, 0x00}, {0x00, 0x0c, 0x0c, 0x00, 0x00, 0x0c, 0x0c, 0x00},
    {0x00, 0x0c, 0x0c, 0x00, 0x00, 0x0c, 0x0c, 0x06}, {0x18, 0x0c, 0x06, 0x03, 0x06, 0x0c, 0x18, 0x00}, {0x00, 0x00, 0x3f, 0x00, 0x00, 0x3f, 0x00, 0x00},
    {0x06, 0x0c, 0x18, 0x30, 0x18, 0x0c, 0x06, 0x00}, {0x1e, 0x33, 0x30, 0x18, 0x0c, 0x00, 0x0c, 0x00}, {0x3e, 0x63, 0x7b, 0x7b, 0x7b, 0x03, 0x1e, 0x00},
    {0x0c, 0x1e, 0x33, 0x33, 0x3f, 0x33, 0x33, 0x00}, {0x3f, 0x66, 0x66, 0x3e, 0x66, 0x66, 0x3f, 0x00}, {0x3c, 0x66, 0x03, 0x03, 0x03, 0x66, 0x3c, 0x00},
    {0x1f, 0x36, 0x66, 0x66, 0x66, 0x36, 0x1f, 0x00}, {0x7f, 0x46, 0x16, 0x1e, 0x16, 0x46, 0x7f, 0x00}, {0x7f, 0x46, 0x16, 0x1e, 0x16, 0x06, 0x0f, 0x00},
    {0x3c, 0x66, 0x03, 0x03, 0x73, 0x66, 0x7c, 0x00}, {0x33, 0x33, 0x33, 0x3f, 0x33, 0x33, 0x33, 0x00}, {0x1e, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x1e, 0x00},
    {0x78, 0x30, 0x30, 0x30, 0x33, 0x33, 0x1e, 0x00}, {0x67, 0x66, 0x36, 0x1e, 0x36, 0x66, 0x67, 0x00}, {0x0f, 0x06, 0x06, 0x06, 0x46, 0x66, 0x7f, 0x00},
    {0x63, 0x77, 0x7f, 0x7f, 0x6b, 0x63, 0x63, 0x00}, {0x63, 0x67, 0x6f, 0x7b, 0x73, 0x63, 0x63, 0x00}, {0x1c, 0x36, 0x63, 0x63, 0x63, 0x36, 0x1c, 0x00},
    {0x3f, 0x66, 0x66, 0x3e, 0x06, 0x06, 0x0f, 0x00}, {0x1e, 0x33, 0x33, 0x33, 0x3b, 0x1e, 0x38, 0x00}, {0x3f, 0x66, 0x66, 0x3e, 0x36, 0x66, 0x67, 0x00},
    {0x1e, 0x33, 0x07, 0x0e, 0x38, 0x33, 0x1e, 0x00}, {0x3f, 0x2d, 0x0c, 0x0c, 0x0c, 0x0c, 0x1e, 0x00}, {0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x3f, 0x00},
    {0x33, 0x33, 0x33, 0x33, 0x33, 0x1e, 0x0c, 0x00}, {0x63, 0x63, 0x63, 0x6b, 0x7f, 0x77, 0x63, 0x00}, {0x63, 0x63, 0x36, 0x1c, 0x1c, 0x36, 0x63, 0x00},
    {0x33, 0x33, 0x33, 0x1e, 0x0c, 0x0c, 0x1e, 0x00}, {0x7f, 0x63, 0x31, 0x18, 0x4c, 0x66, 0x7f, 0x00}, {0x1e, 0x06, 0x06, 0x06, 0x06, 0x06, 0x1e, 0x00},
    {0x03, 0x06, 0x0c, 0x18, 0x30, 0x60, 0x40, 0x00}, {0x1e, 0x18, 0x18, 0x18, 0x18, 0x18, 0x1e, 0x00}, {0x08, 0x1c, 0x36, 0x63, 0x00, 0x00, 0x00, 0x00},
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff}, {0x0c, 0x0c, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00}, {0x00, 0x00, 0x1e, 0x30, 0x3e, 0x33, 0x6e, 0x00},
    {0x07, 0x06, 0x06, 0x3e, 0x66, 0x66, 0x3b, 0x00}, {0x00, 0x00, 0x1e, 0x33, 0x03, 0x33, 0x1e, 0x00}, {0x38, 0x30, 0x30, 0x3e, 0x33, 0x33, 0x6e, 0x00},
    {0x00, 0x00, 0x1e, 0x33, 0x3f, 0x03, 0x1e, 0x00}, {0x1c, 0x36, 0x06, 0x0f, 0x06, 0x06, 0x0f, 0x00}, {0x00, 0x00, 0x6e, 0x33, 0x33, 0x3e, 0x30, 0x1f},
    {0x07, 0x06, 0x36, 0x6e, 0x66, 0x66, 0x67, 0x00}, {0x0c, 0x00, 0x0e, 0x0c, 0x0c, 0x0c, 0x1e, 0x00}, {0x30, 0x00, 0x30, 0x30, 0x30, 0x33, 0x33, 0x1e},
    {0x07, 0x06, 0x66, 0x36, 0x1e, 0x36, 0x67, 0x00}, {0x0e, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x1e, 0x00}, {0x00, 0x00, 0x33, 0x7f, 0x7f, 0x6b, 0x63, 0x00},
    {0x00, 0x00, 0x1f, 0x33, 0x33, 0x33, 0x33, 0x00}, {0x00, 0x00, 0x1e, 0x33, 0x33, 0x33, 0x1e, 0x00}, {0x00, 0x00, 0x3b, 0x66, 0x66, 0x3e, 0x06, 0x0f},
    {0x00, 0x00, 0x6e, 0x33, 0x33, 0x3e, 0x30, 0x78}, {0x00, 0x00, 0x3b, 0x6e, 0x66, 0x06, 0x0f, 0x00}, {0x00, 0x00, 0x3e, 0x03, 0x1e, 0x30, 0x1f, 0x00},
    {0x08, 0x0c, 0x3e, 0x0c, 0x0c, 0x2c, 0x18, 0x00}, {0x00, 0x00, 0x33, 0x33, 0x33, 0x33, 0x6e, 0x00}, {0x00, 0x00, 0x33, 0x33, 0x33, 0x1e, 0x0c, 0x00},
    {0x00, 0x00, 0x63, 0x6b, 0x7f, 0x7f, 0x36, 0x00}, {0x00, 0x00, 0x63, 0x36, 0x1c, 0x36, 0x63, 0x00}, {0x00, 0x00, 0x33, 0x33, 0x33, 0x3e, 0x30, 0x1f},
    {0x00, 0x00, 0x3f, 0x19, 0x0c, 0x26, 0x3f, 0x00}, {0x38, 0x0c, 0x0c, 0x07, 0x0c, 0x0c, 0x38, 0x00}, {0x18, 0x18, 0x18, 0x00, 0x18, 0x18, 0x18, 0x00},
    {0x07, 0x0c, 0x0c, 0x38, 0x0c, 0x0c, 0x07, 0x00}, {0x6e, 0x3b, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
};

#define MAX_COLS 256
#define MAX_ROWS 144
enum { FG = 16, BG = 20, UNDER = 1 << 24, CURSOR = 1 << 25, PLAIN = 7 << FG }; /* a cell: the character, its colours; and only on the glass, the cursor */
struct Screen {
    uint32_t *cells;
    uint32_t cx, cy; /* cx may be behind the last column: the next character begins a line */
    uint32_t sx, sy, spen; /* kept (ESC 7) */
    bool sg1;
    uint32_t top, bottom; /* the region that scrolls, and where it ends */
    uint32_t lo, hi; /* the lines that are to be looked at again */
    uint32_t pen; /* the colours that text gets; */
    bool bold, faint, inverse, lines; /* lines: a \n goes to the start of the next, as the kernel means it */
    bool hidden, still, origin, insert, arrows /* ESC O A, not ESC [ A */; /* modes; still: the last column takes no more, and no line begins */
    bool g1, draws[2]; /* which of two sets is in use, and which of them are the VT100's lines */
    uint32_t esc, num[16], nnum, cp, more, last;
    bool drawn; /* a program draws while this one is seen: the letters are kept, but not painted */
    char kind; /* what came between ESC [ and the numbers */
    char said[32]; /* answers to a program that asked */
    uint32_t nsaid;
    uint64_t tabs[MAX_COLS / 64];
};
enum { TEXT, ESC, CSI, SET0, SET1, SKIP /* a character */, STRING /* until BEL or ESC \ */, STRING_ESC, PALETTE };
static uint32_t con_cells[MAX_ROWS * MAX_COLS], glass[MAX_ROWS * MAX_COLS]; /* the console's; and what is to be seen at the moment */
static Screen con = {.cells = con_cells, .lines = true};
static Screen *seen = &con;
static Spin glass_lock; /* after a terminal's lock, or the console's */
static uint8_t *fb;
static bool turned; /* the panel sits a quarter turn to the left: what we draw is turned to the right */
static uint32_t pitch, scale, cols, rows, colours[16];
static bool held; /* the pager has the console's screen: what the console says meanwhile is in the log, which the pager shows */
static bool lost, cursor; /* cursor: it is to be shown */
static bool strange; /* what is on the glass is not ours: a program has drawn */

/* ---- painting ---- */

/* What is in the middle of the box characters from U+2500 on: bit 0 a line to the left, 1 to the right, 2 up, 3 down. How heavy, or double, does not show. */
static uint8_t arms(uint32_t c)
{
    static const struct {
        uint8_t from, arms;
    } a[] = {{0x00, 3}, {0x02, 12}, {0x04, 3}, {0x06, 12}, {0x08, 3}, {0x0a, 12}, {0x0c, 10}, {0x10, 9}, {0x14, 6}, {0x18, 5}, {0x1c, 14}, {0x24, 13}, {0x2c, 11}, {0x34, 7}, {0x3c, 15}, {0x4c, 3}, {0x4e, 12}, {0x50, 3}, {0x51, 12},
             {0x52, 10}, {0x55, 9}, {0x58, 6}, {0x5b, 5}, {0x5e, 14}, {0x61, 13}, {0x64, 11}, {0x67, 7}, {0x6a, 15}, {0x6d, 10}, {0x6e, 9}, {0x6f, 5}, {0x70, 6}, {0x71, 15}, {0x74, 1}, {0x75, 4}, {0x76, 2}, {0x77, 8}, {0x78, 1}, {0x79, 4}, {0x7a, 2}, {0x7b, 8}, {0x7c, 3}, {0x7d, 12}, {0x7e, 3}, {0x7f, 12}};
    unsigned i = 0;
    while (i + 1 < countof(a) && a[i + 1].from <= c - 0x2500) i++;
    return a[i].arms;
}
static char like(uint32_t c) /* a character of the font's in place of one that it has not */
{
    static const struct {
        uint16_t c;
        char as;
    } a[] = {{0x131, 'i'}, {0x141, 'L'}, {0x142, 'l'}, {0x152, 'O'}, {0x153, 'o'}, {0x160, 'S'}, {0x161, 's'}, {0x178, 'Y'}, {0x17d, 'Z'}, {0x17e, 'z'}, {0x2010, '-'}, {0x2011, '-'}, {0x2012, '-'}, {0x2013, '-'}, {0x2014, '-'}, {0x2018, '\''},
             {0x2019, '\''}, {0x201a, ','}, {0x201c, '"'}, {0x201d, '"'}, {0x201e, '"'}, {0x2022, '*'}, {0x2026, '~'}, {0x202f, ' '}, {0x2039, '<'}, {0x203a, '>'}, {0x20ac, 'E'}, {0x2190, '<'}, {0x2191, '^'}, {0x2192, '>'}, {0x2193, 'v'}, {0x21b5, '<'},
             {0x2212, '-'}, {0x2219, '.'}, {0x2260, '#'}, {0x2264, '<'}, {0x2265, '>'}, {0x25a0, '#'}, {0x25aa, '*'}, {0x25b2, '^'}, {0x25b6, '>'}, {0x25ba, '>'}, {0x25bc, 'v'}, {0x25c0, '<'}, {0x25c4, '<'}, {0x25c6, '*'}, {0x25cb, 'o'}, {0x25cf, '*'},
             {0x2713, 'v'}, {0x2714, 'v'}, {0x2717, 'x'}, {0x2718, 'x'}, {0x276f, '>'}};
    if (c >= 0xa0 && c < 0x100) return " !c#$Y|S\"Ca<--R-o+23'uP.,1o>123?AAAAAAACEEEEIIIIDNOOOOOxOUUUUYPsaaaaaaaceeeeiiiidnooooo/ouuuuypy"[c - 0xa0];
    for (unsigned i = 0; i < countof(a); i++)
        if (a[i].c == c) return a[i].as;
    return '?';
}
static const uint8_t *glyph(uint32_t c, uint8_t out[8])
{
    if (c >= 32 && c < 127) return font[c - 32];
    memset(out, 0, 8);
    if (c >= 0x2500 && c < 0x2580) {
        uint8_t a = arms(c);
        for (int y = 0; y < 8; y++) out[y] = (uint8_t)(((a & 4) && y <= 3) || ((a & 8) && y >= 3) ? 0x08 : 0);
        out[3] |= (uint8_t)((a & 1 ? 0x0f : 0) | (a & 2 ? 0xf8 : 0));
    } else if (c >= 0x2580 && c < 0x2596) {
        for (uint32_t y = 0; y < 8; y++)
            out[y] = c == 0x2580 ? (y < 4 ? 0xff : 0) : c <= 0x2588 ? (y >= 8 - (c - 0x2580) ? 0xff : 0) : c <= 0x258f ? (uint8_t)(0xff >> (c - 0x2588)) : c == 0x2590 ? 0xf0 : c == 0x2591 ? (y & 1 ? 0x22 : 0x88) :
                c == 0x2592 ? (y & 1 ? 0xaa : 0x55) : c == 0x2593 ? (y & 1 ? 0xdd : 0x77) : c == 0x2594 ? (y ? 0 : 0xff) : 0x80;
    } else if (c)
        return font[like(c) - 32];
    return out;
}
static void draw(uint32_t col, uint32_t row, uint32_t cell)
{
    uint8_t own[8];
    const uint8_t *g = glyph(cell & 0xffff, own);
    uint32_t fg = colours[cell >> FG & 15], bg = colours[cell >> BG & 15];
    const uint32_t step = turned ? pitch / 4 : 1; /* from a dot to the one right of it */
    for (uint32_t y = 0; y < 8 * scale; y++) {
        uint32_t *line = turned ? (uint32_t *)(fb + (uint64_t)(col * 8 * scale) * pitch) + boot->fb_width - 1 - (row * 8 * scale + y) : (uint32_t *)(fb + (uint64_t)(row * 8 * scale + y) * pitch) + col * 8 * scale;
        uint8_t bits = g[y / scale];
        if (y >= 7 * scale && (cell & (UNDER | CURSOR))) bits = 0xff;
        for (uint32_t x = 0; x < 8 * scale; x++) line[x * step] = bits >> (x / scale) & 1 ? fg : bg;
    }
}
static void wipe(void) /* (glass_lock) after a program: black, and nothing of what glass says is there */
{
    if (!strange || !fb || lost) return;
    strange = false;
    for (uint32_t y = 0; y < boot->fb_height; y++) memset(fb + (uint64_t)y * pitch, 0, boot->fb_width * 4);
    for (uint32_t i = 0; i < rows * cols; i++) glass[i] = ' ' | PLAIN;
}
static void paint(Screen *s) /* what has changed of it, if it is the one to be seen */
{
    uint64_t f = spin_lock(&glass_lock);
    if (fb && !lost && s == seen && !s->drawn)
        for (uint32_t r = s->lo; r < s->hi; r++)
            for (uint32_t c = 0; c < cols; c++) {
                uint32_t want = s->cells[r * cols + c];
                if (cursor && !s->hidden && r == s->cy && c == MIN(s->cx, cols - 1)) want |= CURSOR;
                if (glass[r * cols + c] != want) glass[r * cols + c] = want, draw(c, r, want);
            }
    s->lo = rows, s->hi = 0;
    spin_unlock(&glass_lock, f);
}
static void touch(Screen *s, uint32_t from, uint32_t to) { s->lo = MIN(s->lo, from), s->hi = MAX(s->hi, to); }

/* ---- what is said to a screen ---- */

static uint32_t pen(const Screen *s)
{
    uint32_t fg = s->pen >> FG & 15, bg = s->pen >> BG & 15;
    if (s->bold && fg < 8) fg |= 8;
    if (s->faint && fg == 7) fg = 8;
    return s->inverse ? (s->pen & UNDER) | bg << FG | (fg & 7) << BG : (s->pen & UNDER) | fg << FG | bg << BG;
}
static uint32_t blank(const Screen *s) { return ' ' | 7 << FG | (s->pen & 15u << BG); } /* (with the background that is set, as Linux does) */
static void clear(Screen *s, uint32_t from, uint32_t to) /* counted along the lines */
{
    to = MIN(to, rows * cols);
    if (from >= to) return;
    for (uint32_t i = from; i < to; i++) s->cells[i] = blank(s);
    touch(s, from / cols, (to + cols - 1) / cols);
}
static void scroll(Screen *s, uint32_t top, int by) /* the lines from top to the end of the region, up (or down) by so many */
{
    uint32_t end = s->bottom, n = (uint32_t)(by < 0 ? -by : by);
    if (top >= end || !n) return;
    n = MIN(n, end - top);
    uint32_t *a = s->cells + top * cols, keep = (end - top - n) * cols;
    if (by > 0) memmove(a, a + n * cols, keep * 4), clear(s, (end - n) * cols, end * cols);
    else memmove(a + n * cols, a, keep * 4), clear(s, top * cols, (top + n) * cols);
    touch(s, top, end);
}
static void down(Screen *s) /* a line further, and at the region's end that scrolls */
{
    if (s->cy + 1 == s->bottom) scroll(s, s->top, 1);
    else if (s->cy + 1 < rows) s->cy++;
}
static void up(Screen *s)
{
    if (s->cy == s->top) scroll(s, s->top, -1);
    else if (s->cy) s->cy--;
}
static void go(Screen *s, uint32_t y, uint32_t x) /* from 1 */
{
    uint32_t from = s->origin ? s->top : 0, end = s->origin ? s->bottom : rows;
    s->cy = MIN(from + (y ? y - 1 : 0), end - 1), s->cx = MIN(x ? x - 1 : 0, cols - 1);
}
static void reset(Screen *s)
{
    uint32_t *cells = s->cells;
    bool lines = s->lines;
    *s = (Screen){.cells = cells, .lines = lines, .bottom = rows, .pen = PLAIN, .spen = PLAIN, .lo = 0, .hi = rows};
    s->draws[1] = true;
    for (unsigned i = 0; i < countof(s->tabs); i++) s->tabs[i] = 0x0101010101010101;
    clear(s, 0, rows * cols);
}
static void answer(Screen *s, const char *t)
{
    for (; *t && s->nsaid < sizeof s->said; t++) s->said[s->nsaid++] = *t;
}
static uint32_t nearest(uint32_t r, uint32_t g, uint32_t b) /* of sixteen colours */
{
    uint32_t most = MAX(r, MAX(g, b));
    if (most < 48) return 0;
    uint32_t c = (r > most / 2) | (g > most / 2) << 1 | (uint32_t)(b > most / 2) << 2;
    return c == 7 && most < 144 ? 8 : c | (most > 200 ? 8 : 0);
}
static void colour(Screen *s)
{
    for (uint32_t i = 0; i <= s->nnum; i++) {
        uint32_t n = s->num[i], at = FG, c;
        switch (n) {
        case 0: s->pen = PLAIN, s->bold = s->faint = s->inverse = false; break;
        case 1: s->bold = true; break;
        case 2: s->faint = true; break;
        case 4: case 21: s->pen |= UNDER; break;
        case 7: s->inverse = true; break;
        case 22: s->bold = s->faint = false; break;
        case 24: s->pen &= ~(uint32_t)UNDER; break;
        case 27: s->inverse = false; break;
        case 48: at = BG; [[fallthrough]];
        case 38: /* of 256, or any */
            if (i + 2 <= s->nnum && s->num[i + 1] == 5) {
                n = s->num[i + 2], i += 2;
                if (n < 16) c = n;
                else if (n < 232) n -= 16, c = nearest(n / 36 * 51, n / 6 % 6 * 51, n % 6 * 51);
                else c = nearest((n - 232) * 10 + 8, (n - 232) * 10 + 8, (n - 232) * 10 + 8);
            } else if (i + 4 <= s->nnum && s->num[i + 1] == 2) c = nearest(s->num[i + 2], s->num[i + 3], s->num[i + 4]), i += 4;
            else return;
            s->pen = (s->pen & ~(15u << at)) | (c & 15) << at;
            break;
        case 39: s->pen = (s->pen & ~(15u << FG)) | 7 << FG; break;
        case 49: s->pen &= ~(15u << BG); break;
        default:
            if (n >= 30 && n < 38) s->pen = (s->pen & ~(15u << FG)) | (n - 30) << FG;
            else if (n >= 40 && n < 48) s->pen = (s->pen & ~(15u << BG)) | (n - 40) << BG;
            else if (n >= 90 && n < 98) s->pen = (s->pen & ~(15u << FG)) | (n - 82) << FG;
            else if (n >= 100 && n < 108) s->pen = (s->pen & ~(15u << BG)) | (n - 92) << BG;
        }
    }
}
static void mode(Screen *s, uint32_t n, bool on)
{
    if (s->kind == '?') {
        if (n == 1) s->arrows = on;
        else if (n == 6) s->origin = on, go(s, 1, 1);
        else if (n == 7) s->still = !on;
        else if (n == 25) s->hidden = !on;
    } else if (!s->kind && n == 4) s->insert = on;
}
static void put(Screen *s, uint32_t c);
static void keep(Screen *s, bool back)
{
    if (back) s->cx = MIN(s->sx, cols - 1), s->cy = MIN(s->sy, rows - 1), s->pen = s->spen, s->g1 = s->sg1;
    else s->sx = s->cx, s->sy = s->cy, s->spen = s->pen, s->sg1 = s->g1;
}
static void control(Screen *s, char c)
{
    uint32_t n = MIN(MAX(s->num[0], 1u), 1000u), col = MIN(s->cx, cols - 1), here = s->cy * cols + col, all = rows * cols, row = s->cy * cols;
    uint32_t top = s->cy >= s->top ? s->top : 0, end = s->cy < s->bottom ? s->bottom : rows;
    char t[32];
    if (s->kind && c != 'h' && c != 'l') return; /* (questions that a terminal of this kind does not know) */
    switch (c) {
    case 'A': s->cy -= MIN(n, s->cy - top), s->cx = col; break;
    case 'B': case 'e': s->cy = MIN(s->cy + n, end - 1), s->cx = col; break;
    case 'C': case 'a': s->cx = MIN(col + n, cols - 1); break;
    case 'D': s->cx = col - MIN(n, col); break;
    case 'E': s->cy = MIN(s->cy + n, end - 1), s->cx = 0; break;
    case 'F': s->cy -= MIN(n, s->cy - top), s->cx = 0; break;
    case 'G': case '`': s->cx = MIN(n, cols) - 1; break;
    case 'd': go(s, n, col + 1); break;
    case 'H': case 'f': go(s, n, s->num[1]); break;
    case 'J': clear(s, s->num[0] ? 0 : here, s->num[0] == 1 ? here + 1 : all); break;
    case 'K': clear(s, s->num[0] ? row : here, s->num[0] == 1 ? here + 1 : row + cols); break;
    case 'X': clear(s, here, MIN(here + n, row + cols)); break;
    case 'L': if (s->cy >= s->top) scroll(s, s->cy, -(int)n), s->cx = 0; break;
    case 'M': if (s->cy >= s->top) scroll(s, s->cy, (int)n), s->cx = 0; break;
    case 'S': scroll(s, s->top, (int)n); break;
    case 'T': scroll(s, s->top, -(int)n); break;
    case 'P':
        n = MIN(n, cols - col);
        memmove(s->cells + here, s->cells + here + n, (cols - col - n) * 4), clear(s, row + cols - n, row + cols);
        break;
    case '@':
        n = MIN(n, cols - col);
        memmove(s->cells + here + n, s->cells + here, (cols - col - n) * 4), clear(s, here, here + n);
        break;
    case 'b': for (n = MIN(n, cols); n-- && s->last;) put(s, s->last); break;
    case 'c': if (!s->num[0]) answer(s, "\x1b[?6c"); break;
    case 'n':
        if (s->num[0] == 6) ksnprintf(t, sizeof t, "\x1b[%u;%uR", s->cy - (s->origin ? s->top : 0) + 1, col + 1), answer(s, t);
        else if (s->num[0] == 5) answer(s, "\x1b[0n");
        break;
    case 'g':
        if (s->num[0] == 3) memset(s->tabs, 0, sizeof s->tabs);
        else if (!s->num[0]) s->tabs[col / 64] &= ~(1ull << col % 64);
        break;
    case 'm': colour(s); break;
    case 'r':
        end = s->num[1] ? MIN(s->num[1], rows) : rows;
        if (n < end) s->top = n - 1, s->bottom = end, go(s, 1, 1);
        break;
    case 's': keep(s, false); break;
    case 'u': keep(s, true); break;
    case 'h': case 'l':
        for (uint32_t i = 0; i <= s->nnum; i++) mode(s, s->num[i], c == 'h');
        break;
    default: break;
    }
}
static void put(Screen *s, uint32_t c) /* a character, where the cursor is */
{
    static const uint16_t box[] = {0x25c6, 0x2592, '\t', '\f', '\r', '\n', 0xb0, 0xb1, '#', '#', 0x2518, 0x2510, 0x250c, 0x2514, 0x253c, 0x2594, 0x2500, 0x2500, 0x2500, '_', 0x251c, 0x2524, 0x2534, 0x252c, 0x2502, 0x2264, 0x2265, 'p', 0x2260, 0xa3, 0xb7}; /* the VT100's, from ` */
    uint32_t wide = 1;
    if (c < 127 && c >= '`' && s->draws[s->g1]) c = box[c - '`'];
    if ((c >= 0x300 && c < 0x370) || (c >= 0x200b && c < 0x2010) || (c >= 0xfe00 && c < 0xfe10) || (c >= 0x7f && c < 0xa0) || c == 0xfeff) return; /* (these have no width) */
    if ((c >= 0x1100 && c < 0x1160) || (c >= 0x2e80 && c < 0xa4d0) || (c >= 0xac00 && c < 0xd7a4) || (c >= 0xf900 && c < 0xfb00) || (c >= 0xfe30 && c < 0xfe70) || (c >= 0xff00 && c < 0xff61) || (c >= 0x1f300 && c < 0x1fb00) || (c >= 0x20000 && c < 0x40000)) wide = 2;
    if (c > 0xffff) c = 0xfffd;
    if (s->cx + wide > cols) { /* a full line ends when there is more */
        if (s->still || wide > cols) s->cx = cols - wide;
        else s->cx = 0, down(s);
    }
    uint32_t *at = s->cells + s->cy * cols + s->cx;
    if (s->insert) memmove(at + wide, at, (cols - s->cx - wide) * 4);
    at[0] = c | pen(s);
    if (wide == 2) at[1] = ' ' | pen(s);
    s->cx += wide, s->last = c;
}
static void number(Screen *s, uint8_t c)
{
    if (c >= '0' && c <= '9') s->num[s->nnum] = MIN(s->num[s->nnum], 10000u) * 10 + c - '0';
    else if (c == ';' || c == ':') s->nnum = MIN(s->nnum + 1, (uint32_t)countof(s->num) - 1);
    else if (c >= '<' && c <= '?') s->kind = (char)c;
    else if (c >= ' ' && c < '0') s->kind = '!'; /* (of some other kind) */
    else if (c >= '@') s->esc = TEXT, control(s, (char)c);
}
static void escape(Screen *s, uint8_t c) /* what comes after an ESC */
{
    s->esc = TEXT;
    switch (c) {
    case '[': s->esc = CSI, s->nnum = 0, s->kind = 0, memset(s->num, 0, sizeof s->num); break;
    case ']': s->esc = STRING, s->last = 0; break;
    case 'P': case '_': case '^': case 'X': s->esc = STRING, s->last = 1; break;
    case '(': s->esc = SET0; break;
    case ')': s->esc = SET1; break;
    case '%': case '#': case '*': case '+': case ' ': s->esc = SKIP; break;
    case '7': keep(s, false); break;
    case '8': keep(s, true); break;
    case 'D': down(s); break;
    case 'E': s->cx = 0, down(s); break;
    case 'M': up(s); break;
    case 'H': s->tabs[MIN(s->cx, cols - 1) / 64] |= 1ull << MIN(s->cx, cols - 1) % 64; break;
    case 'Z': answer(s, "\x1b[?6c"); break;
    case 'c': reset(s); break;
    default: break;
    }
}
static void emit(Screen *s, uint8_t c)
{
    if (s->esc == STRING || s->esc == STRING_ESC) { /* a window's title, say: there is none. Linux's own two have no end mark */
        if (c == 7 || c == 0x18 || c == 0x1a || (s->esc == STRING_ESC && c == '\\')) s->esc = TEXT;
        else if (c == 0x1b) s->esc = STRING_ESC;
        else if (s->esc == STRING_ESC) escape(s, c);
        else if (!s->last && c == 'R') s->esc = TEXT;
        else if (!s->last && c == 'P') s->esc = PALETTE, s->nnum = 0;
        else s->last = 1;
        return;
    }
    if (c < ' ') { /* these do what they do also in the middle of a sequence */
        s->more = 0;
        switch (c) {
        case '\b': s->cx = MIN(s->cx, cols - 1), s->cx -= s->cx > 0; break;
        case '\t':
            for (s->cx = MIN(s->cx, cols - 1); s->cx + 1 < cols;)
                if (s->cx++, s->tabs[s->cx / 64] >> s->cx % 64 & 1) break;
            break;
        case '\n': case '\v': case '\f':
            if (s->lines) s->cx = 0;
            down(s);
            break;
        case '\r': s->cx = 0; break;
        case 0x0e: s->g1 = true; break;
        case 0x0f: s->g1 = false; break;
        case 0x18: case 0x1a: s->esc = TEXT; break;
        case 0x1b: s->esc = ESC; break;
        default: break;
        }
        return;
    }
    switch (s->esc) {
    case ESC: escape(s, c); return;
    case CSI: number(s, c); return;
    case SET0: case SET1: s->draws[s->esc == SET1] = c == '0', s->esc = TEXT; return;
    case SKIP: s->esc = TEXT; return;
    case PALETTE:
        if (++s->nnum == 7) s->esc = TEXT;
        return;
    default: break;
    }
    if (c < 0x80) {
        if (s->more) s->more = 0, put(s, 0xfffd);
        put(s, c);
    } else if (c < 0xc0) {
        if (!s->more) put(s, 0xfffd);
        else if (s->cp = s->cp << 6 | (c & 63), !--s->more) put(s, s->cp);
    } else {
        if (s->more) put(s, 0xfffd);
        s->more = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3, s->cp = c & (0x3f >> s->more);
    }
}

/* ---- the screens ---- */

/* n bytes that a program wrote to it, or one it types for itself. (its terminal's lock) */
void screen_write(Screen *s, const char *t, size_t n)
{
    touch(s, s->cy, s->cy + 1);
    for (size_t i = 0; i < n; i++) {
        uint32_t row = s->cy;
        emit(s, (uint8_t)t[i]);
        if (s->cy != row) touch(s, row, row + 1);
        touch(s, s->cy, s->cy + 1);
    }
    paint(s);
}
size_t screen_said(Screen *s, char *t, size_t n) /* what it has to say to that, as if it were typed */
{
    n = MIN(n, s->nsaid);
    memcpy(t, s->said, n), s->nsaid = 0;
    return n;
}
bool screen_arrows(const Screen *s) { return s->arrows; }
Screen *screen_new(void) /* or null */
{
    unsigned order = 0;
    while ((PAGE << order) < UP(sizeof(Screen), 64) + (uint64_t)cols * rows * 4) order++;
    uint64_t pa = fb ? page_alloc(order) : 0;
    if (!pa) return nullptr;
    Screen *s = P2V(pa);
    *s = (Screen){.cells = (uint32_t *)((char *)s + UP(sizeof *s, 64))};
    reset(s);
    return s;
}
void screen_show(Screen *s) /* null: the console's */
{
    uint64_t f = spin_lock(&glass_lock);
    seen = s ? s : &con;
    spin_unlock(&glass_lock, f);
    f = irq_save();
    Screen all = *seen; /* (whoever writes to it meanwhile paints that; this paints all as it is) */
    all.lo = 0, all.hi = rows;
    spin_acquire(&glass_lock);
    if (seen->drawn) strange = true;
    else wipe();
    for (uint32_t i = 0; fb && !lost && !seen->drawn && i < rows * cols; i++) {
        uint32_t want = seen->cells[i];
        if (cursor && !all.hidden && i == all.cy * cols + MIN(all.cx, cols - 1)) want |= CURSOR;
        if (glass[i] != want) glass[i] = want, draw(i % cols, i / cols, want);
    }
    spin_release(&glass_lock);
    irq_restore(f);
}

void screen_draws(Screen *s, bool on) /* a program does, or no more */
{
    s->drawn = on;
    if (seen == s) screen_show(s);
}

/* The size of the letters: s screen dots to a dot of the font, or 0 for what suits the screen. Clears the screen. (At the start: there is only the console's.) */
void fbcon_scale(uint32_t s)
{
    static const uint32_t rgb[16] = {0, 0xc03030, 0x30b030, 0xb08030, 0x4060d8, 0xb040b0, 0x30a8b0, 0xd8d8d8, 0x707070, 0xff6060, 0x60ff60, 0xffff60, 0x80a0ff, 0xff70ff, 0x60ffff, 0xffffff};
    if (boot->fb_format == FB_NONE || !boot->fb_width) return;
    scale = s ? MIN(s, 16) : boot->fb_height >= 2000 ? 3 : boot->fb_height >= 900 ? 2 : 1;
    turned = cmdline_get("turn") && !strcmp(cmdline_get("turn"), "90");
    cols = MIN((turned ? boot->fb_height : boot->fb_width) / (8 * scale), MAX_COLS);
    rows = MIN((turned ? boot->fb_width : boot->fb_height) / (8 * scale), MAX_ROWS);
    pitch = boot->fb_pitch;
    for (int i = 0; i < 16; i++) colours[i] = boot->fb_format == FB_BGRX ? rgb[i] : (rgb[i] & 0xff00) | rgb[i] >> 16 | (rgb[i] & 0xff) << 16;
    uint8_t *p = (uint8_t *)(FB_BASE + boot->fb_phys % FB_ALIGN);
    fb = nullptr;
    if (!cols || rows < 2) return;
    for (uint32_t y = 0; y < boot->fb_height; y++) memset(p + (uint64_t)y * pitch, 0, boot->fb_width * 4);
    reset(&con);
    for (uint32_t i = 0; i < rows * cols; i++) glass[i] = ' ' | PLAIN;
    fb = p;
}
void fbcon_init(void) { fbcon_scale(0); }

uint32_t fbcon_cols(void) { return fb ? cols : 0; }
uint32_t fbcon_rows(void) { return fb ? rows : 0; }
void fbcon_cursor(void) { cursor = true, screen_show(seen == &con ? nullptr : seen); }
void fbcon_lose(void) { lost = true; }
void fbcon_hold(bool on) { held = on; }
void fbcon_panic(void) /* the console's screen, whatever is held by whom */
{
    atomic_store(&glass_lock.v, 0);
    held = false, seen = &con;
    wipe();
    if (fb) touch(&con, 0, rows);
}
void fbcon_putc(char c)
{
    if (fb && !held && !lost) screen_write(&con, &c, 1), con.nsaid = 0;
}
/* A page of the pager's: the screen cleared, then this text from its top and that line under it. The console's screen is the
   pager's from then on (fbcon_hold). */
void fbcon_page(const char *s, size_t n, const char *foot, size_t fn)
{
    if (!fb) return;
    held = true;
    reset(&con);
    screen_write(&con, s, n), screen_write(&con, foot, fn);
}
