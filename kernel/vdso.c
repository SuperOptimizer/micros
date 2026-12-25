/* Two pages that all programs have, the same for all: vdso_image.S, and before it what it reckons the time with. */
#include "fs.h"

extern const uint8_t vdso_image[], vdso_image_end[];
static uint64_t root;
static AreaName *names[2];

void vdso_init(void)
{
    static_assert(VDSO + PAGE <= USER_END);
    if (!(root = space_new()) || uvm_alloc(root, VDSO - PAGE, PAGE, PTE_U | PTE_NX) || uvm_alloc(root, VDSO, PAGE, PTE_U)) panic("no memory for the clock's page");
    memcpy(P2V(uvm_resolve(root, VDSO)), vdso_image, (size_t)(vdso_image_end - vdso_image));
    code_sync(P2V(uvm_resolve(root, VDSO)), (size_t)(vdso_image_end - vdso_image));
    time_tell(P2V(uvm_resolve(root, VDSO - PAGE)));
    names[0] = area_name((Place){0}, "[vvar]"), names[1] = area_name((Place){0}, "[vdso]");
}
uint64_t vdso_new(int64_t mono, int64_t boot)
{
    uint64_t r = space_new();
    if (!r) return 0;
    if (uvm_alloc(r, VDSO - PAGE, PAGE, PTE_U | PTE_NX) || uvm_alloc(r, VDSO, PAGE, PTE_U)) return space_free(r), 0;
    memcpy(P2V(uvm_resolve(r, VDSO)), vdso_image, (size_t)(vdso_image_end - vdso_image));
    code_sync(P2V(uvm_resolve(r, VDSO)), (size_t)(vdso_image_end - vdso_image));
    time_more(P2V(uvm_resolve(r, VDSO - PAGE)), mono, boot);
    return r;
}
void vdso_gone(uint64_t r) { time_less(P2V(uvm_resolve(r, VDSO - PAGE))), space_free(r); }
bool vdso_map(Space *s, const TimeNs *t, bool again)
{
    const uint64_t from = t->root ? t->root : root;
    if (again) uvm_free(s->root, VDSO - PAGE, 2 * PAGE);
    if (uvm_share(s->root, from)) return false;
    if (!again) area_program(s, VDSO - PAGE, VDSO, 1, names[0], 0), area_program(s, VDSO, VDSO + PAGE, 5, names[1], 0);
    return true;
}
