/* The first files: a tar archive (ustar) that the loader, or an emulator, left in memory. Read-only and looked up by
   walking it, which is all a handful of files need until there is a file system. */
#include "k.h"

static uint64_t octal(const char *s, int n)
{
    uint64_t v = 0;
    for (int i = 0; i < n && s[i] >= '0' && s[i] <= '7'; i++) v = v * 8 + (uint64_t)(s[i] - '0');
    return v;
}
static const char *strip(const char *p) /* "./a/b" and "/a/b" are "a/b" */
{
    for (;;)
        if (p[0] == '/')
            p++;
        else if (p[0] == '.' && p[1] == '/')
            p += 2;
        else
            return p;
}
bool initrd_find(const char *path, const void **data, uint64_t *size)
{
    const char *base = P2V(boot->initrd);
    path = strip(path);
    for (uint64_t off = 0; off + 512 <= boot->initrd_size;) {
        const char *h = base + off;
        if (memcmp(h + 257, "ustar", 5)) break;
        uint64_t n = octal(h + 124, 12);
        if (n > boot->initrd_size - off - 512) break;
        char name[260]; /* the prefix field, a slash, the name field: neither needs to end in a NUL */
        size_t l = 0;
        for (int i = 0; i < 155 && h[345 + i]; i++) name[l++] = h[345 + i];
        if (l) name[l++] = '/';
        for (int i = 0; i < 100 && h[i]; i++) name[l++] = h[i];
        name[l] = 0;
        if ((h[156] == '0' || !h[156]) && !strcmp(strip(name), path)) {
            *data = h + 512, *size = n;
            return true;
        }
        off += 512 + UP(n, 512);
    }
    return false;
}
