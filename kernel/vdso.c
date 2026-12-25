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
bool vdso_map(Space *s)
{
    if (uvm_share(s->root, root)) return false;
    area_program(s, VDSO - PAGE, VDSO, 1, names[0], 0), area_program(s, VDSO, VDSO + PAGE, 5, names[1], 0);
    return true;
}
