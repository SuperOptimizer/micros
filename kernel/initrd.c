/* The first files: a tar archive (ustar) that the loader, or an emulator, left in memory. fs.c walks it once at boot
   and builds its tree from it; a file's contents stay here until something writes to the file. */
#include "k.h"

static uint64_t octal(const char *s, int n)
{
    uint64_t v = 0;
    for (int i = 0; i < n && s[i] >= '0' && s[i] <= '7'; i++) v = v * 8 + (uint64_t)(s[i] - '0');
    return v;
}
bool initrd_next(uint64_t *pos, InitrdFile *f)
{
    const char *h = (const char *)P2V(boot->initrd) + *pos;
    if (!boot->initrd_size || *pos + 512 > boot->initrd_size || memcmp(h + 257, "ustar", 5)) return false;
    uint64_t n = octal(h + 124, 12);
    if (n > boot->initrd_size - *pos - 512) return false;
    size_t l = 0; /* the prefix field, a slash, the name field: neither needs to end in a NUL */
    for (int i = 0; i < 155 && h[345 + i]; i++) f->name[l++] = h[345 + i];
    if (l) f->name[l++] = '/';
    for (int i = 0; i < 100 && h[i]; i++) f->name[l++] = h[i];
    f->name[l] = 0;
    f->type = h[156] ? h[156] : '0', f->mode = (uint32_t)octal(h + 100, 8), f->link = h + 157;
    f->data = h + 512, f->size = f->type == '0' ? n : 0;
    *pos += 512 + UP(n, 512);
    return true;
}
