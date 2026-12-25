/* The Mali GPU of the T820 at work: what it is, reset, its cores, an address space, and a job. What the registers are and in what order they want to be written is
   known from Linux's panfrost. So far it is tried once at the start, if "gpu=try" is on the command line, and switched off again. */
#include "../fs.h"
#include "mali.h"

static volatile uint32_t *regs;
#define R(at) regs[(at) / 4]
enum { ID = 0, INT_RAW = 0x20, INT_CLEAR = 0x24, INT_MASK = 0x28, INT_STAT = 0x2c, COMMAND = 0x30, FAULT = 0x3c, FLUSH_ID = 0x38 };
enum { RESET_DONE = 1 << 8, SHADERS = 0x100, TILERS = 0x110, L2S = 0x120, READY = 0x40 /* from what there is */, ON = 0x80, OFF = 0xc0, MOVING = 0x100 };
enum { SHADER_CONFIG = 0xf04, JOBS_CONFIG = 0xf00 };
enum { JOB_CLEAR = 0x1004, JOB_MASK = 0x1008, JOB_STAT = 0x100c, MMU_CLEAR = 0x2004, MMU_MASK = 0x2008, MMU_STAT = 0x200c };
#define SLOT(n)  (0x1800 + (n) * 0x80)
enum { STATUS = 0x24, HEAD_NEXT = 0x40, CORES_NEXT = 0x50, CONFIG_NEXT = 0x58, COMMAND_NEXT = 0x60, FLUSH_NEXT = 0x70 };
#define SPACE(n) (0x2400 + (n) * 0x40)
enum { TABLES = 0, KINDS = 8, REGION = 0x10, DO = 0x18, WHY = 0x1c, WHERE = 0x20, BUSY = 0x28, HOW = 0x30 };
enum { UPDATE = 1, LOCK, UNLOCK, FLUSH_ALL = 5 };

static Spin lock;
static WaitQ news;
static uint32_t came_gpu, came_jobs, came_mmu;
static int ncame;
static void gpu_irq(Frame *, void *)
{
    const uint64_t f = spin_lock(&lock);
    const uint32_t g = R(INT_STAT), j = R(JOB_STAT), m = R(MMU_STAT);
    if (g) R(INT_CLEAR) = g;
    if (j) R(JOB_CLEAR) = j;
    if (m) R(MMU_MASK) = 0, R(MMU_CLEAR) = m; /* it goes on saying so till somebody has seen to it */
    came_gpu |= g, came_jobs |= j, came_mmu |= m, ncame++;
    wq_wake(&news, ALL);
    spin_unlock(&lock, f);
}
static bool until(uint32_t reg, uint32_t bits, uint32_t value, int us)
{
    for (int i = 0; i < us; i += 5) {
        if ((R(reg) & bits) == value) return true;
        udelay(5);
    }
    return (R(reg) & bits) == value;
}
static bool reset(void)
{
    R(INT_MASK) = 0, R(INT_CLEAR) = RESET_DONE, R(COMMAND) = 1;
    bool ok = until(INT_RAW, RESET_DONE, RESET_DONE, 10000);
    if (!ok) kprintf("gpu: it does not reset when asked; harder\n"), R(COMMAND) = 2, ok = until(INT_RAW, RESET_DONE, RESET_DONE, 10000);
    R(INT_CLEAR) = ~0u;
    return ok;
}
static bool cores(uint32_t which, const char *name) /* all there are of a kind */
{
    const uint32_t all = R(which);
    R(which + ON) = all;
    const bool ok = until(which + READY, all, all, 20000);
    kprintf("gpu: %s %x, ready %x%s\n", name, all, R(which + READY), ok ? "" : ": NOT ALL");
    return ok;
}
static bool space_do(int n, uint32_t what)
{
    if (!until(SPACE(n) + BUSY, 1, 0, 100000)) return false;
    R(SPACE(n) + DO) = what;
    return until(SPACE(n) + BUSY, 1, 0, 100000);
}
static bool space_set(int n, uint64_t root)
{
    const uint64_t kinds = 0x888d88, tables = root | 4 /* read through the L2 */ | 3 /* they are tables */;
    R(SPACE(n) + REGION) = 63, R(SPACE(n) + REGION + 4) = 0; /* all there is, 2^64 */
    if (!space_do(n, LOCK) || !space_do(n, FLUSH_ALL)) return false;
    R(SPACE(n) + TABLES) = (uint32_t)tables, R(SPACE(n) + TABLES + 4) = (uint32_t)(tables >> 32);
    R(SPACE(n) + KINDS) = (uint32_t)kinds, R(SPACE(n) + KINDS + 4) = 0;
    R(SPACE(n) + HOW) = 0, R(SPACE(n) + HOW + 4) = 0; /* this kind of tables, all levels */
    return space_do(n, UPDATE);
}
static bool job(GpuFile *g, uint32_t *words, uint64_t va, uint32_t value, bool say)
{
    enum { TO = 512 };
    const uint64_t to = va + TO * 4;
    /* "write value", number 1 of its chain; where to; 6: 32 bits; what */
    const uint32_t w[16] = {[4] = 2 << 1 | 1 << 16, [8] = (uint32_t)to, [9] = (uint32_t)(to >> 32), [10] = 6, [12] = value};
    memcpy(words, w, sizeof w), words[TO] = 0x11111111, words[TO + 1] = 0x22222222, gpu_out(words, PAGE);
    if (R(SLOT(1) + COMMAND_NEXT)) return kprintf("gpu: the slot is taken\n"), false;
    uint64_t f = spin_lock(&lock);
    came_gpu = came_jobs = came_mmu = 0, ncame = 0;
    spin_unlock(&lock, f);
    R(SLOT(1) + HEAD_NEXT) = (uint32_t)va, R(SLOT(1) + HEAD_NEXT + 4) = (uint32_t)(va >> 32);
    R(SLOT(1) + CORES_NEXT) = R(SHADERS), R(SLOT(1) + CORES_NEXT + 4) = 0;
    R(SLOT(1) + CONFIG_NEXT) = 8 << 16 /* neither first nor last */ | 3 << 8 | 3 << 12 /* caches written out and forgotten, before and after */ | 1 << 14 /* unless that was just done */;
    R(SLOT(1) + FLUSH_NEXT) = R(FLUSH_ID);
    dsb();
    const uint64_t start = now_ns();
    R(SLOT(1) + COMMAND_NEXT) = 1;
    f = spin_lock(&lock);
    while (!came_jobs && !came_mmu && !came_gpu && wq_wait(&news, &lock, start + 1000000000, 0) != TIMEDOUT) {}
    const uint32_t cg = came_gpu, cj = came_jobs, cm = came_mmu, n = (uint32_t)ncame;
    spin_unlock(&lock, f);
    const uint64_t took = now_ns() - start;
    gpu_out(words, PAGE); /* (nothing of ours is in the caches: they forget it) */
    const bool ok = cj == 2 && !cm && !cg && words[0] == 1 && words[TO] == value && words[TO + 1] == 0x22222222;
    if (say || !ok)
        kprintf("gpu: a job: %lu us, %u interrupts (jobs %x, memory %x, gpu %x); its state %x, wrote %x, beside it %x: %s\n", took / 1000, n, cj, cm, cg, words[0], words[TO], words[TO + 1], ok ? "good" : "WRONG");
    if (cm || cg || (cj && cj != 2) || !cj)
        kprintf("gpu: slot %x, fault %x; memory: %x at %x%08x, tables %x%08x; walked: %lx\n", R(SLOT(1) + STATUS), R(FAULT), R(SPACE(0) + WHY), R(SPACE(0) + WHERE + 4), R(SPACE(0) + WHERE), R(SPACE(0) + TABLES + 4), R(SPACE(0) + TABLES), gpu_walk(g->root, va, nullptr));
    return ok;
}
static bool work(void)
{
    const uint32_t id = R(ID);
    kprintf("gpu: product %x, version %x; L2 %x, tiler %x, memory %x, mmu %x, spaces %x, slots %x; cores %x, L2s %x\n", id >> 16, id & 0xffff, R(4), R(0xc), R(0x10), R(0x14), R(0x18), R(0x1c), R(SHADERS), R(L2S));
    if (id >> 16 != 0x9091) return false;
    if (!reset()) return kprintf("gpu: it does not reset\n"), false;
    kprintf("gpu: reset\n");
    R(SHADER_CONFIG) = 1 << 29, R(JOBS_CONFIG) = 15 << 16; /* what this model wants (2968 of Arm's list of faults; how many vertices go together) */
    if (!cores(L2S, "L2") || !cores(SHADERS, "cores") || !cores(TILERS, "tiler")) return false;
    const int vec = irq_alloc(gpu_irq, nullptr);
    if (vec < 0) return false;
    gic_route(board.gpu_irq, vec, this_cpu()->apic_id, false);
    R(JOB_CLEAR) = 0x70007, R(JOB_MASK) = 0x70007, R(MMU_CLEAR) = ~0u, R(MMU_MASK) = ~0u, R(INT_MASK) = 1 << 0 | 1 << 7;

    GpuFile *g = gpu_file_new();
    uint32_t handle = 0;
    uint64_t va = 0;
    Bo *b = g && !bo_create(g, PAGE, BO_NOEXEC, &handle, &va) ? bo_get(g, handle, nullptr) : nullptr;
    bool ok = b && space_set(0, g->root);
    kprintf("gpu: an address space%s; an object at %lx, which is %lx\n", ok ? "" : ": NOT", va, b ? b->pages[0] : 0);
    if (ok) ok = job(g, P2V(b->pages[0]), va, 0x600dcafe, true);
    int n = 0;
    const uint64_t start = now_ns();
    while (ok && n < 1000 && (ok = job(g, P2V(b->pages[0]), va, 0x51000000 + (uint32_t)n, false))) n++;
    if (n) kprintf("gpu: %d more jobs, %lu us each\n", n, (now_ns() - start) / 1000 / (uint64_t)n);
    R(JOB_MASK) = 0, R(MMU_MASK) = 0, R(INT_MASK) = 0;
    dsb(), gic_unroute(board.gpu_irq), irq_free(vec);
    /* it forgets the tables, and its cores go off, before the memory does */
    const uint32_t all = R(SHADERS);
    R(SPACE(0) + HOW) = 1, space_do(0, UPDATE);
    R(SHADERS + OFF) = all, until(SHADERS + MOVING, ~0u, 0, 2000), R(TILERS + OFF) = R(TILERS), until(TILERS + MOVING, ~0u, 0, 2000), R(L2S + OFF) = R(L2S), until(L2S + MOVING, ~0u, 0, 2000);
    kprintf("gpu: ready now: cores %x, tiler %x, L2 %x\n", R(SHADERS + READY), R(TILERS + READY), R(L2S + READY));
    if (b) bo_put(b);
    if (g) gpu_file_free(g);
    return ok;
}
void gpu_try(void)
{
    const char *s = cmdline_get("gpu");
    if (!s || strcmp(s, "try") || !board.gpu || !board.gpu_irq) return;
    if (!gpu_power_on()) return;
    regs = vm_map_mmio(board.gpu, 0x4000, PTE_UC);
    const bool ok = regs && work();
    kprintf("gpu: %s\n", ok ? "it works" : "it does NOT work yet");
    gpu_power_off();
}
