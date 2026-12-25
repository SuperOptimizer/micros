/* Page-table entries as AArch64 has them, and to and from what vm.c reckons with. An entry that is not present is the same in both. */
#define HW_TABLE 0x2ull       /* not a block */
#define HW_USER  (1ull << 6)
#define HW_RO    (1ull << 7)
#define HW_SH    (3ull << 8)
#define HW_AF    (1ull << 10)
#define HW_NG    (1ull << 11)
#define HW_PXN   (1ull << 53)
#define HW_UXN   (1ull << 54)
extern bool pte_marks; /* the processor sets HW_AF by itself */

static inline uint64_t pte_hw(uint64_t v)
{
    if (!(v & PTE_P)) return v;
    const bool u = v & PTE_U, nx = v & PTE_NX;
    return 1 | (v & PTE_ADDR) | (v & PTE_PS ? 0 : HW_TABLE) | (v >> 3 & 3) << 2 | (u ? HW_USER : 0) | (v & PTE_W ? 0 : HW_RO) | HW_SH |
           (!u || !pte_marks || (v & PTE_A) ? HW_AF : 0) | (v & PTE_G ? 0 : HW_NG) | (u || nx ? HW_PXN : 0) | (!u || nx ? HW_UXN : 0) |
           (v >> 9 & 7) << 55 | (v >> 53 & 0x1f) << 58;
}
static inline uint64_t pte_sw(uint64_t h)
{
    if (!(h & 1)) return h;
    const bool u = h & HW_USER;
    return PTE_P | (h & 0x0000fffffffff000ull) | (h & HW_TABLE ? 0 : PTE_PS) | (h >> 2 & 3) << 3 | (u ? PTE_U : 0) | (h & HW_RO ? 0 : PTE_W) |
           (h & HW_AF ? PTE_A : 0) | (h & HW_NG ? 0 : PTE_G) | (h & (u ? HW_UXN : HW_PXN) ? PTE_NX : 0) | (h >> 55 & 7) << 9 | (h >> 58 & 0x1f) << 53;
}
void pte_put(uint64_t *e, uint64_t v);
#define PTE_RD(e)    pte_sw(*(volatile const uint64_t *)(e))
#define PTE_WR(e, v) pte_put(e, v)
