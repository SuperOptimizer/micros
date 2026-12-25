/* Reading a flattened device tree where it lies. Nothing is kept but where it is: every question goes through it from the start, which is
   some hundred microseconds at worst and only asked at boot. */
#include "../k.h"
#include "fdt.h"

static const char *blob, *strings;
static int structs, end;
enum { BEGIN = 1, END, PROP, NOP, LAST = 9 };

static uint32_t at32(int off) { return fdt_be32(blob + off); }
bool fdt_open(const void *b)
{
    if (!b || fdt_be32(b) != 0xd00dfeed) return false;
    blob = b;
    structs = (int)at32(8), strings = blob + at32(12), end = structs + (int)at32(36);
    return true;
}
uint32_t fdt_size(void) { return at32(4); }
bool fdt_reserved(uint32_t i, uint64_t *base, uint64_t *size)
{
    const int o = (int)(at32(16) + 16 * i);
    *base = (uint64_t)at32(o) << 32 | at32(o + 4), *size = (uint64_t)at32(o + 8) << 32 | at32(o + 12);
    return *base || *size;
}
/* The token after the one at o */
static int next(int o)
{
    switch (at32(o)) {
    case BEGIN: return o + 4 + (int)UP(strlen(blob + o + 4) + 1, 4);
    case PROP: return o + 12 + (int)UP(at32(o + 4), 4);
    }
    return o + 4;
}
const char *fdt_name(int node) { return blob + node + 4; }
const void *fdt_prop(int node, const char *name, uint32_t *len)
{
    if (node < 0) return nullptr;
    for (int o = next(node); o < end && (at32(o) == PROP || at32(o) == NOP); o = next(o))
        if (at32(o) == PROP && !strcmp(strings + at32(o + 8), name)) {
            if (len) *len = at32(o + 4);
            return blob + o + 12;
        }
    return nullptr;
}
uint32_t fdt_u32(int node, const char *name, uint32_t otherwise)
{
    if (node < 0) return otherwise;
    uint32_t n;
    const void *p = fdt_prop(node, name, &n);
    return p && n >= 4 ? fdt_be32(p) : otherwise;
}
int fdt_child(int node, int after)
{
    int depth = 0;
    for (int o = after < 0 ? next(node) : after; o < end; o = next(o)) {
        const uint32_t t = at32(o);
        if (t == BEGIN && !depth && o != after) return o;
        if (t == BEGIN) depth++;
        if (t == END && --depth < 0) return -1;
        if (t == LAST) return -1;
    }
    return -1;
}
static int parent(int node)
{
    int up[16], depth = 0;
    for (int o = structs; o < end; o = next(o)) {
        if (o == node) return depth ? up[depth - 1] : -1;
        if (at32(o) == BEGIN && depth < 16) up[depth++] = o;
        if (at32(o) == END && depth) depth--;
    }
    return -1;
}
int fdt_handle(uint32_t phandle)
{
    for (int o = structs; phandle && o < end; o = next(o))
        if (at32(o) == BEGIN && fdt_u32(o, "phandle", 0) == phandle) return o;
    return -1;
}
int fdt_find(const char *compatible, int after)
{
    for (int o = after < 0 ? structs : next(after); o < end; o = next(o)) {
        uint32_t n;
        const char *c = at32(o) == BEGIN ? fdt_prop(o, "compatible", &n) : nullptr;
        for (const char *e = c + (c ? n : 0); c && c < e; c += strlen(c) + 1)
            if (!strcmp(c, compatible)) {
                const char *s = fdt_prop(o, "status", nullptr);
                if (!s || !strcmp(s, "okay") || !strcmp(s, "ok")) return o;
                break;
            }
    }
    return -1;
}
int fdt_node(const char *path)
{
    int o = structs;
    while (at32(o) == NOP) o += 4;
    while (*path == '/') path++;
    while (*path && o >= 0) {
        size_t n = 0;
        while (path[n] && path[n] != '/') n++;
        int c = -1;
        while ((c = fdt_child(o, c)) >= 0) {
            const char *s = fdt_name(c);
            if (!strncmp(s, path, n) && (!s[n] || s[n] == '@')) break;
        }
        o = c, path += n;
        while (*path == '/') path++;
    }
    return o;
}
static uint64_t cells(const char *p, uint32_t n)
{
    uint64_t v = 0;
    for (uint32_t i = 0; i < n; i++) v = v << 32 | fdt_be32(p + 4 * i);
    return v;
}
bool fdt_reg(int node, uint32_t i, uint64_t *base, uint64_t *size)
{
    if (node < 0) return false;
    int bus = parent(node);
    uint32_t na = fdt_u32(bus, "#address-cells", 2), ns = fdt_u32(bus, "#size-cells", 1), n;
    const char *p = fdt_prop(node, "reg", &n);
    if (!p || (i + 1) * (na + ns) * 4 > n) return false;
    p += i * (na + ns) * 4;
    *base = cells(p, na), *size = cells(p + 4 * na, ns);
    for (int up; (up = parent(bus)) >= 0; bus = up) {
        const uint32_t pa = fdt_u32(up, "#address-cells", 2), sz = fdt_u32(bus, "#size-cells", 1), ca = fdt_u32(bus, "#address-cells", 2);
        const char *r = fdt_prop(bus, "ranges", &n);
        if (!r) return true; /* (not to be reached from here, as they say; or a node that is no bus) */
        for (uint32_t k = 0, one = (ca + pa + sz) * 4; one && (k + 1) * one <= n; k++) {
            const uint64_t from = cells(r + k * one, ca), to = cells(r + k * one + 4 * ca, pa), len = cells(r + k * one + 4 * (ca + pa), sz);
            if (*base < from || *base - from >= len) continue;
            *base = *base - from + to;
            break;
        }
    }
    return true;
}