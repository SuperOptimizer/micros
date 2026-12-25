/* The Mali GPU of the T820 at work: power when somebody uses it, reset, its cores, address spaces, and jobs. What the registers are and in what order they want to be
   written is known from Linux's panfrost.

   Two of its parts take jobs: 0 draws pixels, 1 does all else. Each has one at a time, which a thread waits for in gpu_run, and an address space of the same number.
   "gpu=try" on the command line tries all that at the start, with jobs that go wrong too, and switches it off again. */
#include "../fs.h"
#include "mali.h"

static volatile uint32_t *regs;
#define R(at) regs[(at) / 4]
enum { ID = 0, INT_RAW = 0x20, INT_CLEAR = 0x24, INT_MASK = 0x28, INT_STAT = 0x2c, COMMAND = 0x30, FLUSH_ID = 0x38, FAULT = 0x3c, CYCLES = 0x90 };
enum { RESET_DONE = 1 << 8, SHADERS = 0x100, TILERS = 0x110, L2S = 0x120, READY = 0x40 /* from what there is */, ON = 0x80, OFF = 0xc0, MOVING = 0x100 };
enum { RESET = 1, RESET_HARD, COUNT = 5, COUNT_NOT }; /* commands */
enum { SHADER_CONFIG = 0xf04, JOBS_CONFIG = 0xf00 };
enum { JOB_CLEAR = 0x1004, JOB_MASK = 0x1008, JOB_STAT = 0x100c, MMU_CLEAR = 0x2004, MMU_MASK = 0x2008, MMU_STAT = 0x200c };
#define PART(n)  (0x1800 + (n) * 0x80)
enum { DO_JOB = 0x20, STATE = 0x24, HEAD_NEXT = 0x40, CORES_NEXT = 0x50, CONFIG_NEXT = 0x58, COMMAND_NEXT = 0x60, FLUSH_NEXT = 0x70, STOP = 3 };
#define SPACE(n) (0x2400 + (n) * 0x40)
enum { TABLES = 0, KINDS = 8, REGION = 0x10, DO = 0x18, WHY = 0x1c, WHERE = 0x20, BUSY = 0x28, HOW = 0x30 };
enum { UPDATE = 1, LOCK, UNLOCK, FLUSH_TABLES, FLUSH_ALL };
#define BOTH(n) (0x10001u << (n)) /* of a part or a space: that it is over or has found nothing there; that it went wrong */

uint32_t gpu_facts[GPU_FACTS];
static Spin lock; /* what follows */
static WaitQ news;
static struct { uint32_t ended, state; bool fault; } part[2];
static uint32_t heard; /* whose faults we hear of */
static int running, nirqs, counting;
static bool broken, mending; /* it wants a reset; it is getting one */
static uint64_t limit = 5000000000; /* for one job, in ns */
static Mutex spaces; /* the registers of the address spaces, and: */
static uint64_t shown[2]; /* whose tables each has; 0: none */
static bool on;

static void gpu_irq(Frame *, void *)
{
    const uint64_t f = spin_lock(&lock);
    const uint32_t g = R(INT_STAT), j = R(JOB_STAT), m = R(MMU_STAT);
    for (int n = 0; n < 2; n++) {
        if (j & BOTH(n)) part[n].ended |= j & BOTH(n), part[n].state = R(PART(n) + STATE);
        if (m & BOTH(n)) part[n].fault = true, heard &= ~BOTH(n); /* it goes on saying so till somebody has seen to it */
    }
    if (m) R(MMU_MASK) = heard;
    if (j) R(JOB_CLEAR) = j;
    if (g) R(INT_CLEAR) = g, kprintf("gpu: it says %x, about %x\n", g, R(FAULT));
    nirqs++;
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

/* ---- address spaces ---- */

static bool space_do(int n, uint32_t what)
{
    if (!until(SPACE(n) + BUSY, 1, 0, 100000)) return false;
    R(SPACE(n) + DO) = what;
    return until(SPACE(n) + BUSY, 1, 0, 100000);
}
static bool space_flush(int n, uint32_t what) /* all of it, 2^64 */
{
    R(SPACE(n) + REGION) = 63, R(SPACE(n) + REGION + 4) = 0;
    return space_do(n, LOCK) && space_do(n, what);
}
static bool space_set(int n, uint64_t root) /* (locked) 0: nothing is anywhere, and what still runs there ends */
{
    const uint64_t tables = root ? root | 4 /* read through the L2 */ | 3 /* they are tables */ : 0, kinds = root ? 0x888d88 : 0;
    shown[n] = 0;
    if (!space_flush(n, FLUSH_ALL)) return false;
    R(SPACE(n) + TABLES) = (uint32_t)tables, R(SPACE(n) + TABLES + 4) = (uint32_t)(tables >> 32);
    R(SPACE(n) + KINDS) = (uint32_t)kinds, R(SPACE(n) + KINDS + 4) = 0;
    R(SPACE(n) + HOW) = root ? 0 /* this kind of tables, all levels */ : 1, R(SPACE(n) + HOW + 4) = 0;
    if (!space_do(n, UPDATE)) return false;
    if (root) {
        const uint64_t f = spin_lock(&lock);
        shown[n] = root, part[n].fault = false;
        R(MMU_CLEAR) = BOTH(n), R(MMU_MASK) = heard |= BOTH(n);
        spin_unlock(&lock, f);
    }
    return true;
}
void gpu_forget(uint64_t root, bool all) /* something is no longer there, or the tables themselves are to go: the GPU may still know them */
{
    bool ok = true;
    mutex_lock(&spaces);
    for (int n = 0; n < 2 && on; n++)
        if (shown[n] == root) ok &= all ? space_set(n, 0) : space_flush(n, FLUSH_TABLES);
    mutex_unlock(&spaces);
    if (ok) return;
    kprintf("gpu: its memory does not answer\n");
    const uint64_t f = spin_lock(&lock);
    broken = true;
    spin_unlock(&lock, f);
}
static bool fault(GpuFile *g, int n) /* false: what runs there will end */
{
    static int said;
    const uint32_t why = R(SPACE(n) + WHY), stat = R(MMU_STAT - 0xc) & BOTH(n);
    const uint64_t where = R(SPACE(n) + WHERE) | (uint64_t)R(SPACE(n) + WHERE + 4) << 32;
    R(MMU_CLEAR) = BOTH(n);
    const bool grown = stat == 1u << n && (why & 0xf8) == 0xc0 && !bo_grow(g, where); /* nothing was there, and it is where memory comes when it is asked for */
    mutex_lock(&spaces);
    bool ok = grown || space_set(n, 0);
    for (int k = 0; k < 2 && grown; k++) /* (the other part may know, too, that nothing was there) */
        if (k == n || shown[k] == g->root) ok &= space_flush(k, FLUSH_TABLES);
    mutex_unlock(&spaces);
    const uint64_t f = spin_lock(&lock);
    if (!ok) broken = true;
    if (grown) R(MMU_MASK) = heard |= BOTH(n);
    spin_unlock(&lock, f);
    if (!grown && said++ < 20) kprintf("gpu: a job on part %d wants %lx, where nothing is for it (%x)\n", n, where, why);
    return grown;
}

/* ---- on and off ---- */

static bool cores(uint32_t which) /* all there are of a kind */
{
    const uint32_t all = R(which);
    R(which + ON) = all;
    return until(which + READY, all, all, 20000);
}
static bool bring_up(void) /* from whatever it was in */
{
    R(INT_MASK) = 0, R(JOB_MASK) = 0, R(MMU_MASK) = 0, R(INT_CLEAR) = RESET_DONE, R(COMMAND) = RESET;
    bool ok = until(INT_RAW, RESET_DONE, RESET_DONE, 10000);
    if (!ok) kprintf("gpu: it does not reset when asked; harder\n"), R(COMMAND) = RESET_HARD, ok = until(INT_RAW, RESET_DONE, RESET_DONE, 10000);
    R(INT_CLEAR) = ~0u;
    mutex_lock(&spaces), shown[0] = shown[1] = 0, mutex_unlock(&spaces);
    if (!ok) return kprintf("gpu: it does not reset\n"), false;
    R(SHADER_CONFIG) = 1 << 29, R(JOBS_CONFIG) = 15 << 16; /* what this model wants (2968 of Arm's list of faults; how many vertices go together) */
    if (!cores(L2S) || !cores(SHADERS) || !cores(TILERS)) return kprintf("gpu: not all of it comes on: L2 %x, cores %x, tiler %x\n", R(L2S + READY), R(SHADERS + READY), R(TILERS + READY)), false;
    const uint64_t f = spin_lock(&lock);
    heard = 0, counting = 0;
    R(JOB_CLEAR) = ~0u, R(JOB_MASK) = BOTH(0) | BOTH(1), R(MMU_CLEAR) = ~0u, R(INT_MASK) = 1 << 0 | 1 << 7; /* (of its memory when there is a space) */
    spin_unlock(&lock, f);
    return true;
}
static Mutex powers;
static int users, vec = -1;
static bool slow; /* the speed it comes up with will do */
static void ask(void) /* what it is, by the numbers of panfrost_drm.h */
{
    static const uint16_t at[GPU_FACTS] = {[2] = 0x100, 0x110, 0x120, 0xe00, 0x18, 0x1c, 4, 8, 0xc, 0x10, 0x14, 0xac, 0xa0, 0xa4, 0xa8, 0x300, 0xb0, 0xb4, 0xb8, 0xbc, [39] = 0x310, 0x4c};
    for (int i = 2; i < GPU_FACTS; i++) gpu_facts[i] = i >= 22 && i < 38 ? R(0xc0 + 4 * (i - 22)) : at[i] ? R(at[i]) : 0;
    gpu_facts[0] = R(ID) >> 16, gpu_facts[1] = R(ID) & 0xffff, gpu_facts[38] = (uint32_t)__builtin_popcount(gpu_facts[4]);
}
/* It is to stay below 60 degrees. What we read is not corrected by what the fuses say of the sensor: on the one Cube there is to compare, Linux says some 8 degrees
   more. So from 45 of ours on nothing begins any more, and what runs is stopped, until it is below 40. If nobody knows how warm it is, it does nothing either. */
enum { WARM = 45000, COOL = 40000 };
static _Atomic(int) warmest = GPU_NO_HEAT;
static atomic_bool resting;
static void stop(void)
{
    mutex_lock(&spaces);
    for (int n = 0; n < 2; n++)
        if (shown[n]) space_set(n, 0);
    on = false;
    mutex_unlock(&spaces);
    R(JOB_MASK) = 0, R(MMU_MASK) = 0, R(INT_MASK) = 0;
    dsb();
    if (vec >= 0) gic_unroute(board.gpu_irq), irq_free(vec), vec = -1;
    R(SHADERS + OFF) = R(SHADERS), until(SHADERS + MOVING, ~0u, 0, 2000), R(TILERS + OFF) = R(TILERS), until(TILERS + MOVING, ~0u, 0, 2000), R(L2S + OFF) = R(L2S), until(L2S + MOVING, ~0u, 0, 2000);
    gpu_power_off();
    const int most = atomic_exchange(&warmest, GPU_NO_HEAT), now = gpu_heat();
    if (most != GPU_NO_HEAT) kprintf("gpu: it was at about %d.%d degrees at most, and is at %d.%d\n", most / 1000, most / 100 % 10, now / 1000, now / 100 % 10);
}
bool gpu_use(void) /* false: there is none, or it does not work */
{
    static bool said;
    mutex_lock(&powers);
    bool ok = users || (board.gpu && board.gpu_irq && gpu_power_on(!slow));
    if (ok && !users) {
        if (!regs) regs = vm_map_mmio(board.gpu, 0x4000, PTE_UC);
        ok = regs;
        if (ok && (ok = R(ID) >> 16 == 0x9091)) ask();
        else if (ok) kprintf("gpu: it is a %x: not known here\n", R(ID));
        if (ok && !said) kprintf("gpu: a Mali-G57, version %x: %d cores (%x), L2 %x, tiler %x, mmu %x\n", gpu_facts[1], __builtin_popcount(gpu_facts[2]), gpu_facts[2], gpu_facts[8], gpu_facts[10], gpu_facts[12]), said = true;
        if (ok && (ok = (vec = irq_alloc(gpu_irq, nullptr)) >= 0)) gic_route(board.gpu_irq, vec, this_cpu()->apic_id, false);
        if (ok) ok = bring_up();
        broken = false, on = ok;
        if (!ok) regs ? stop() : gpu_power_off();
    }
    if (ok) users++;
    mutex_unlock(&powers);
    return ok;
}
void gpu_unuse(void)
{
    mutex_lock(&powers);
    if (!--users) stop();
    mutex_unlock(&powers);
}

/* ---- jobs ---- */

static bool rests(int t, bool did) { return t == GPU_NO_HEAT || t >= (did ? COOL : WARM); }
int gpu_rests_test(void) { return rests(44999, false) + !rests(45000, false) + !rests(40000, true) + rests(39999, true) + !rests(GPU_NO_HEAT, false); }
static bool cool(void)
{
    const int t = gpu_heat();
    int most = atomic_load(&warmest);
    while (t > most && !atomic_compare_exchange_weak(&warmest, &most, t)) {}
    const bool r = rests(t, atomic_load(&resting));
    if (atomic_exchange(&resting, r) != r && t != GPU_NO_HEAT) kprintf("gpu: about %d.%d degrees: %s\n", t / 1000, t / 100 % 10, r ? "too warm, it rests" : "it goes on");
    else if (r && t == GPU_NO_HEAT) {
        static atomic_bool told;
        if (!atomic_exchange(&told, true)) kprintf("gpu: how warm it is, is not known: it does nothing\n");
    }
    return !r;
}

static int wait_for(GpuFile *g, int n)
{
    static int said;
    uint64_t end = now_ns() + limit;
    int e = 0, stopped = 0;
    uint64_t f = spin_lock(&lock);
    for (;;) {
        bool late = false;
        while (!part[n].ended && !part[n].fault && !late) {
            const uint64_t look = MIN(end, now_ns() + 100000000);
            if (wq_wait(&news, &lock, look, 0) != TIMEDOUT) continue;
            late = look == end;
            if (!late && !stopped) spin_unlock(&lock, f), late = !cool(), f = spin_lock(&lock);
        }
        if (part[n].ended) break;
        if (part[n].fault) {
            part[n].fault = false;
            spin_unlock(&lock, f);
            if (!fault(g, n)) e = -EFAULT, end = now_ns() + 100000000;
            f = spin_lock(&lock);
        } else if (stopped++) {
            broken = true; /* it does not even stop: nothing but a reset helps */
            break;
        } else {
            if (!e) e = -ETIMEDOUT;
            R(PART(n) + DO_JOB) = STOP, end = now_ns() + 100000000;
        }
    }
    const uint32_t ended = part[n].ended, state = part[n].state;
    spin_unlock(&lock, f);
    if (!e && ended >> 16) e = -EIO;
    if (e && said++ < 20) kprintf("gpu: a job on part %d went wrong: %d, %s, state %x\n", n, e, !ended ? "does not stop" : ended >> 16 ? "ended by the GPU" : "over", state);
    return e;
}
int gpu_run(GpuFile *g, uint64_t at, int n, bool cycles) /* a chain of jobs, till it is over: 0, or what went wrong. One at a time on each part */
{
    if (!cool()) return -EIO;
    uint64_t f = spin_lock(&lock);
    while (mending || (broken && running)) wq_sleep(&news, &lock);
    if (broken) {
        mending = true;
        spin_unlock(&lock, f);
        const bool ok = bring_up();
        kprintf("gpu: reset%s\n", ok ? "" : ", in vain");
        f = spin_lock(&lock);
        mending = false, broken = !ok;
        wq_wake(&news, ALL);
        if (!ok) return spin_unlock(&lock, f), -EIO;
    }
    running++;
    if (cycles && !counting++) R(COMMAND) = COUNT;
    spin_unlock(&lock, f);

    mutex_lock(&spaces);
    const bool there = shown[n] == g->root || space_set(n, g->root);
    mutex_unlock(&spaces);
    int e = -EIO;
    f = spin_lock(&lock);
    part[n].ended = part[n].state = 0, part[n].fault = false;
    if (!there || R(PART(n) + COMMAND_NEXT)) broken = true;
    spin_unlock(&lock, f);
    if (!broken) {
        R(PART(n) + HEAD_NEXT) = (uint32_t)at, R(PART(n) + HEAD_NEXT + 4) = (uint32_t)(at >> 32);
        R(PART(n) + CORES_NEXT) = gpu_facts[2], R(PART(n) + CORES_NEXT + 4) = 0;
        R(PART(n) + CONFIG_NEXT) = (uint32_t)n /* its space */ | 8 << 16 /* neither first nor last */ | 3 << 8 | 3 << 12 /* caches written out and forgotten, before and after */ | 1 << 14 /* unless that was just done */;
        R(PART(n) + FLUSH_NEXT) = R(FLUSH_ID);
        dsb();
        R(PART(n) + COMMAND_NEXT) = 1;
        e = wait_for(g, n);
    }
    f = spin_lock(&lock);
    if (cycles && counting && !--counting) R(COMMAND) = COUNT_NOT;
    running--;
    wq_wake(&news, ALL);
    spin_unlock(&lock, f);
    return e;
}

/* ---- "gpu=try" ---- */

static bool heat(const char *when)
{
    const int t = gpu_heat();
    if (t == GPU_NO_HEAT) kprintf("gpu: %s: how warm it is, is not known\n", when);
    else kprintf("gpu: %s: about %d.%d degrees\n", when, t / 1000, t / 100 % 10);
    return t == GPU_NO_HEAT || t < 50000; /* (well below what would be too warm, as the sensor can be off by some degrees) */
}
static uint64_t khz(void) /* what its clock really is, by its own count of it */
{
    R(COMMAND) = COUNT;
    udelay(100);
    const uint32_t from = R(CYCLES);
    const uint64_t start = now_ns();
    udelay(5000);
    const uint32_t n = R(CYCLES) - from;
    const uint64_t took = now_ns() - start;
    R(COMMAND) = COUNT_NOT;
    return n * 1000000ull / took;
}
enum { TO = 512, FAR = 1024 }; /* in the page: what is written to; another job */
static uint32_t *words;
static void job_at(uint32_t at, uint64_t to, uint32_t value, uint64_t next)
{
    /* "write value", a number in its chain; what comes after it; where to; 6: 32 bits; what */
    const uint32_t w[16] = {[4] = 2 << 1 | (at ? 2 : 1) << 16, [6] = (uint32_t)next, [7] = (uint32_t)(next >> 32), [8] = (uint32_t)to, [9] = (uint32_t)(to >> 32), [10] = 6, [12] = value};
    memcpy(words + at, w, sizeof w);
}
static bool try(GpuFile *g, uint64_t va, const char *what, int want, uint32_t value /* 0: nothing is written */)
{
    words[TO] = 0x11111111, words[TO + 1] = 0x22222222, gpu_out(words, 2 * PAGE);
    const int before = nirqs;
    const uint64_t start = now_ns();
    const int e = gpu_run(g, va, 1, false);
    const uint64_t took = now_ns() - start;
    gpu_out(words, 2 * PAGE); /* (nothing of ours is in the caches: they forget it) */
    const bool ok = e == want && words[TO] == (value ? value : 0x11111111) && words[TO + 1] == 0x22222222;
    if (what || !ok) kprintf("gpu: %s: %d after %lu us, %d interrupts; states %x %x, wrote %x: %s\n", what ? what : "a job", e, took / 1000, nirqs - before, words[0], words[FAR], words[TO], ok ? "good" : "WRONG");
    return ok;
}
static bool round_of(GpuFile *g, uint64_t va, uint64_t heap)
{
    const uint64_t to = va + TO * 4;
    int n = 0;
    job_at(0, to, 0x600dcafe, 0);
    bool ok = try(g, va, "a job", 0, 0x600dcafe);
    const uint64_t start = now_ns();
    for (; ok && n < 1000; n++) job_at(0, to, 0x51000000 + (uint32_t)n, 0), ok = try(g, va, nullptr, 0, 0x51000000 + (uint32_t)n);
    kprintf("gpu: %d more, %lu us each\n", n, (now_ns() - start) / 1000 / (uint64_t)MAX(n, 1));
#define GOOD(value) (job_at(0, to, value, 0), try(g, va, "a good one after it", 0, value))
    if (ok) job_at(0, va + 4 * (TO - 8), 7, va + 4 * FAR), job_at(FAR, to, 0xc4a1, 0), ok = try(g, va, "two in a chain", 0, 0xc4a1);
    if (ok) job_at(0, 0x1000000, 1, 0), ok = try(g, va, "to where nothing is", -EFAULT, 0) && GOOD(0x600d0001);
    if (ok) ok = try(g, 0x1000000, "a job that is nowhere", -EFAULT, 0) && GOOD(0x600d0002);
    if (ok) job_at(0, to, 1, 0), words[4] = 0x7f << 1 | 1 << 16, ok = try(g, va, "of no kind", -EIO, 0) && GOOD(0x600d0003);
    if (ok) job_at(0, heap, 0x9409, va + 4 * FAR), job_at(FAR, to, 0x9410, 0), ok = try(g, va, "to where memory comes", 0, 0x9410);
    if (ok) {
        const uint64_t pa = gpu_walk(g->root, heap, nullptr);
        if (pa) gpu_out(P2V(pa), 64);
        if (!pa || *(uint32_t *)P2V(pa) != 0x9409) kprintf("gpu: it is not there (%lx): WRONG\n", pa), ok = false;
    }
    limit = 300000000;
    if (ok) { /* The GPU does no job whose first word says that it is done; so each of two makes that 0 for the other, and has it done again. Bits 8, 11: after the one before, and not looked at earlier. */
        job_at(0, va + 4 * FAR, 0, va + 4 * FAR), job_at(FAR, va, 0, va), words[4] |= 1 << 8 | 1 << 11, words[FAR + 4] |= 1 << 8 | 1 << 11;
        ok = try(g, va, "two that never end", -ETIMEDOUT, 0) && GOOD(0x600d0004);
    }
    limit = 5000000000;
    if (ok) { /* as if it had not even stopped */
        const uint64_t f = spin_lock(&lock);
        broken = true;
        spin_unlock(&lock, f);
        ok = GOOD(0x600d0005);
    }
    return ok;
}
void gpu_try(void)
{
    const char *s = cmdline_get("gpu");
    if (!s || strcmp(s, "try")) return;
    bool ok = heat("before");
    for (int i = 0; i < 4 && ok; i++) {
        const uint64_t start = now_ns();
        slow = !i;
        if (!(ok = gpu_use())) break;
        const uint64_t took = now_ns() - start, clock = khz();
        kprintf("gpu: on, round %d, in %lu us; its clock is %lu.%lu MHz\n", i + 1, took / 1000, clock / 1000, clock / 100 % 10);
        GpuFile *g = gpu_file_new();
        uint32_t handle, big;
        uint64_t va, heap;
        Bo *b = g && !bo_create(g, 2 * MiB, BO_NOEXEC, &handle, &va) && !bo_create(g, 64 * MiB, BO_NOEXEC | BO_HEAP, &big, &heap) ? bo_get(g, handle, nullptr) : nullptr;
        ok = b && b->pages[0] & BO_BIG; /* in one piece */
        if (!ok) kprintf("gpu: no memory for that\n");
        if (ok) words = P2V(b->pages[0] & ~BO_BIG), ok = round_of(g, va, heap + 5 * MiB + 64);
        if (!heat("after it")) ok = false;
        bo_put(b);
        if (g) gpu_file_close(g);
        gpu_unuse();
    }
    kprintf("gpu: %s\n", ok ? "it works" : "it does NOT work yet");
}
