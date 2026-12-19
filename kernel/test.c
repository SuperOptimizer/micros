/* The kernel's self tests: `test` on the command line runs them once everything is up, and under an emulator the
   result is the emulator's exit status (tests/run.sh). They run as a thread, on real devices: tools/mkdisk.py's disk. */
#include "k.h"

static int failed;
#define CHECK(x)                                                                                                       \
    do {                                                                                                               \
        if (!(x)) {                                                                                                    \
            kprintf("test: FAILED %s (%s:%d)\n", #x, __FILE__, __LINE__);                                              \
            failed++;                                                                                                  \
        }                                                                                                              \
    } while (0)

static uint64_t mix(uint64_t x) /* splitmix64's finalizer; tools/mkdisk.py has the same */
{
    x += 0x9e3779b97f4a7c15;
    x = (x ^ x >> 30) * 0xbf58476d1ce4e5b9;
    x = (x ^ x >> 27) * 0x94d049bb133111eb;
    return x ^ x >> 31;
}

static void test_pmm(void)
{
    enum { N = 64 };
    static const uint8_t orders[] = {0, 0, 1, 3, 0, 9, 2, 0, 5, 9, 0, 1, 12, 0, 4, 0};
    uint64_t before = pmm_free_bytes(), pa[N], big = 0;
    unsigned top = MAX_ORDER; /* the largest block there is now: there must be one again once everything is freed */
    while (top && !(big = page_alloc(top))) top--;
    page_free(big, top);
    for (int i = 0; i < N; i++) {
        unsigned o = orders[i % countof(orders)];
        pa[i] = page_alloc(o);
        CHECK(pa[i] && !(pa[i] & ((PAGE << o) - 1)));
        if (!pa[i]) return;
        uint64_t *p = P2V(pa[i]);
        for (uint64_t off = 0; off < PAGE << o; off += PAGE) p[off / 8] = pa[i] + off; /* a mark in every page */
    }
    bool intact = true;
    for (int i = 0; i < N; i++) {
        unsigned o = orders[i % countof(orders)];
        uint64_t *p = P2V(pa[i]);
        for (uint64_t off = 0; off < PAGE << o; off += PAGE) intact &= p[off / 8] == pa[i] + off; /* so no two blocks overlap */
    }
    CHECK(intact);
    for (int i = 0; i < N; i += 2) page_free(pa[i], orders[i % countof(orders)]);
    for (int i = 1; i < N; i += 2) page_free(pa[i], orders[i % countof(orders)]);
    CHECK(pmm_free_bytes() == before);
    CHECK((big = page_alloc(top))); /* the buddies merged back */
    if (big) page_free(big, top);
    kprintf("test: pmm ok (largest block %lu MiB)\n", (PAGE << top) / MiB);
}

static void test_heap(void)
{
    static const uint32_t sizes[] = {1, 16, 17, 40, 64, 100, 200, 512, 1000, 1024, 1025, 5000, 70000};
    enum { N = 39 * countof(sizes) }; /* as many of each size every round, or a round could need a page the one before did not */
    void **p = kmalloc(N * sizeof *p);
    uint64_t before = pmm_free_bytes();
    for (int round = 0; round < 3; round++) {
        for (int i = 0; i < N; i++) {
            size_t n = sizes[(unsigned)(i + round) % countof(sizes)];
            p[i] = kmalloc(n);
            CHECK(p[i] && !((uint64_t)p[i] & 15));
            memset(p[i], i, n);
        }
        bool intact = true;
        for (int i = 0; i < N; i++) {
            size_t n = sizes[(unsigned)(i + round) % countof(sizes)];
            intact &= *(uint8_t *)p[i] == (uint8_t)i && ((uint8_t *)p[i])[n - 1] == (uint8_t)i;
        }
        CHECK(intact);
        for (int i = 0; i < N; i++) kfree(p[(i * 7) % N]);
        if (round == 0) before = pmm_free_bytes(); /* the classes keep their pages: steady from the second round */
    }
    CHECK(pmm_free_bytes() == before);
    kfree(p);
    kprintf("test: heap ok\n");
}

static void test_vm(void)
{
    uint64_t pa = page_zalloc(ORDER_2M);
    volatile uint64_t *m = vm_map_mmio(pa, 2 * MiB, 0); /* the same memory at a second address */
    CHECK(vm_resolve((uint64_t)m) == pa && vm_resolve((uint64_t)m + 0x123456) == pa + 0x123456);
    m[1000] = 0x1234567890abcdef;
    CHECK(*(uint64_t *)P2V(pa + 8000) == 0x1234567890abcdef);
    vm_unmap((uint64_t)m, 2 * MiB);
    CHECK(!vm_resolve((uint64_t)m));
    page_free(pa, ORDER_2M);
    char *s = vm_alloc_stack(4 * PAGE);
    memset(s, 0x5a, 4 * PAGE);
    CHECK(s[4 * PAGE - 1] == 0x5a && !vm_resolve((uint64_t)s - 1)); /* a hole below a stack */
    vm_free_stack(s, 4 * PAGE);
    kprintf("test: vm ok\n");
}

static void test_time(void)
{
    uint64_t a = now_ns();
    udelay(2000);
    uint64_t b = now_ns();
    CHECK(b - a >= 2000000 && b - a < 200000000);
    a = now_ns();
    thread_sleep(20000000);
    b = now_ns();
    CHECK(b - a >= 20000000 && b - a < 500000000);
    kprintf("test: time ok (a 20 ms sleep took %lu us)\n", (b - a) / 1000);
}

static Spin count_lock;
static uint64_t count;
static atomic_ulong acount;
static atomic_uint ran_on[MAX_CPUS];
static void worker(void *arg)
{
    uint64_t me = (uint64_t)arg;
    atomic_fetch_add(&ran_on[this_cpu()->id], 1);
    for (int i = 0; i < 2000; i++) {
        uint64_t f = spin_lock(&count_lock);
        count++;
        spin_unlock(&count_lock, f);
        atomic_fetch_add(&acount, 1);
        if (i % 500 == me % 500) thread_yield();
        if (i == 1000 && me % 3 == 0) thread_sleep(1000000);
    }
}
static void pinned(void *arg) { *(uint32_t *)arg = this_cpu()->id + 1; }

/* Two threads that never give up the processor they share: both make progress only if the time slice takes it away. */
static atomic_ulong hog_n[2];
static atomic_bool hog_stop;
static void hog(void *arg)
{
    while (!atomic_load(&hog_stop)) atomic_fetch_add(&hog_n[(uint64_t)arg], 1);
}

static Spin pp_lock;
static WaitQ pp_wait[2];
static int pp_turn, pp_rounds;
static void pingpong(void *arg)
{
    int me = (int)(uint64_t)arg;
    uint64_t f = spin_lock(&pp_lock);
    for (int i = 0; i < 2000; i++) {
        while (pp_turn != me) wq_sleep(&pp_wait[me], &pp_lock);
        pp_turn = !me, pp_rounds++;
        wq_wake(&pp_wait[!me], 1);
    }
    spin_unlock(&pp_lock, f);
}

static void test_sched(void)
{
    int n = 4 * ncpu;
    Thread **t = kmalloc((size_t)n * sizeof *t);
    uint32_t where[MAX_CPUS] = {0};
    int online = 0;
    for (int i = 0; i < n; i++) t[i] = thread_spawn(worker, (void *)(uint64_t)i, "worker", -1);
    for (int i = 0; i < n; i++) thread_join(t[i]);
    CHECK(count == (uint64_t)n * 2000 && atomic_load(&acount) == (uint64_t)n * 2000);
    for (int i = 0; i < ncpu; i++) {
        if (!atomic_load(&cpus[i]->online)) continue;
        online++;
        CHECK(atomic_load(&ran_on[i]) > 0);
        thread_join(thread_spawn(pinned, &where[i], "pinned", i));
        CHECK(where[i] == (uint32_t)i + 1);
    }
    CHECK(online == acpi_ncpu);
    kfree(t);

    int cpu = ncpu > 1 ? 1 : 0;
    Thread *h0 = thread_spawn(hog, (void *)0, "hog0", cpu), *h1 = thread_spawn(hog, (void *)1, "hog1", cpu);
    thread_sleep(200000000);
    atomic_store(&hog_stop, true);
    thread_join(h0), thread_join(h1);
    CHECK(atomic_load(&hog_n[0]) > 1000 && atomic_load(&hog_n[1]) > 1000);

    Thread *p0 = thread_spawn(pingpong, (void *)0, "ping", 0), *p1 = thread_spawn(pingpong, (void *)1, "pong", ncpu > 1 ? ncpu - 1 : 0);
    thread_join(p0), thread_join(p1);
    CHECK(pp_rounds == 4000);
    kprintf("test: sched ok (%d processors, %d threads, hogs %lu/%lu)\n", online, n, atomic_load(&hog_n[0]), atomic_load(&hog_n[1]));
}

static atomic_uint called;
static void call_me(void *arg) { atomic_fetch_add(&called, (unsigned)(uint64_t)arg); }
static void caller(void *)
{
    for (int i = 0; i < 50; i++) smp_call(call_me, (void *)1);
}
static void test_smp(void)
{
    int online = 0;
    for (int i = 0; i < ncpu; i++) online += atomic_load(&cpus[i]->online);
    smp_call(call_me, (void *)1);
    CHECK(atomic_load(&called) == (unsigned)online - 1);
    atomic_store(&called, 0);
    Thread *t[MAX_CPUS]; /* every processor sending them at once */
    for (int i = 0; i < ncpu; i++) t[i] = atomic_load(&cpus[i]->online) ? thread_spawn(caller, nullptr, "caller", i) : nullptr;
    for (int i = 0; i < ncpu; i++)
        if (t[i]) thread_join(t[i]);
    CHECK(atomic_load(&called) == (unsigned)(online * 50 * (online - 1)));
    kprintf("test: smp ok (%u cross calls)\n", atomic_load(&called));
}

static bool sectors_ok(const uint64_t *p, uint64_t lba, uint32_t n)
{
    for (uint64_t i = 0; i < (uint64_t)n * 64; i++)
        if (p[i] != mix(lba * 64 + i)) return false;
    return true;
}
typedef struct {
    Blk *b;
    uint64_t lba;
    bool ok;
} Reader;
static void reader(void *arg)
{
    Reader *r = arg;
    uint64_t *buf = P2V(page_alloc(4)); /* 64 KiB */
    r->ok = true;
    for (int i = 0; i < 20; i++) {
        uint64_t lba = r->lba + (uint64_t)i * 128;
        r->ok &= !r->b->rw(r->b, lba, 128, buf, false) && sectors_ok(buf, lba, 128);
    }
    page_free(V2P(buf), 4);
}
static void test_nvme(void)
{
    Blk *b = blks;
    CHECK(pci_find_class(1, 8, 2, nullptr) && b);
    if (!b) return;
    CHECK(b->block_size == 512 && b->nblocks == 16 * MiB / 512);
    uint64_t pa = page_alloc(ORDER_2M + 1), *buf = P2V(pa); /* 4 MiB */
    CHECK(pa);
    if (!pa) return;
    CHECK(!b->rw(b, 0, 1, buf, false) && sectors_ok(buf, 0, 1));           /* one PRP */
    CHECK(!b->rw(b, 100, 16, buf, false) && sectors_ok(buf, 100, 16));     /* two */
    CHECK(!b->rw(b, 2048, 2048, buf, false) && sectors_ok(buf, 2048, 2048)); /* a list */
    uint64_t *odd = (uint64_t *)((char *)buf + 512);                       /* a buffer that starts inside a page */
    CHECK(!b->rw(b, 7777, 300, odd, false) && sectors_ok(odd, 7777, 300));
    CHECK(!b->rw(b, 0, 8192, buf, false) && sectors_ok(buf, 0, 8192));     /* all 4 MiB: more than one command */
    CHECK(b->rw(b, b->nblocks, 1, buf, false) == -1);                      /* past the end */

    for (uint64_t i = 0; i < 1024 * 64; i++) buf[i] = ~mix(i); /* write, read back, and put the disk as it was */
    CHECK(!b->rw(b, 30000, 1024, buf, true));
    memset(buf, 0, 1024 * 512);
    CHECK(!b->rw(b, 30000, 1024, buf, false));
    bool same = true;
    for (uint64_t i = 0; i < 1024 * 64; i++) same &= buf[i] == ~mix(i);
    CHECK(same);
    for (uint64_t i = 0; i < 1024 * 64; i++) buf[i] = mix(30000 * 64 + i);
    CHECK(!b->rw(b, 30000, 1024, buf, true));
    CHECK(!b->rw(b, 30000, 1024, buf, false) && sectors_ok(buf, 30000, 1024));
    page_free(pa, ORDER_2M + 1);

    enum { N = 12 }; /* readers on every processor at once: completions by interrupt, slots shared */
    Reader r[N];
    Thread *t[N];
    uint64_t t0 = now_ns();
    for (int i = 0; i < N; i++) {
        r[i] = (Reader){b, (uint64_t)i * 2560, false};
        t[i] = thread_spawn(reader, &r[i], "reader", -1);
    }
    for (int i = 0; i < N; i++) {
        thread_join(t[i]);
        CHECK(r[i].ok);
    }
    uint64_t us = (now_ns() - t0) / 1000;
    kprintf("test: nvme ok (%d readers, %lu KiB in %lu ms)\n", N, (uint64_t)N * 20 * 64, us / 1000);
}

static int run(const char *path, const char *arg)
{
    Proc *p = proc_spawn(path, (const char *const[]){path, arg, nullptr}, -1);
    return p ? proc_wait(p) : -1;
}
static atomic_bool parked_go;
static void parked(void *)
{
    while (!atomic_load(&parked_go)) thread_sleep(1000000);
}
/* Processes: the programs of /bin (tests/user, tests/glibc), each ending the way it should, and none keeping a page.
   Everything runs several times, and free memory must stop falling: what the kernel keeps for reuse (heap classes, thread
   stacks) depends on how many things were alive at once, which settles after a round or two; a leak never settles. */
static void test_user(void)
{
    enum { N = 24 }; /* more processes than processors */
    static const struct {
        const char *what;
        int signal;
    } faults[] = {{"null", 11}, {"kernel", 11}, {"readonly", 11}, {"none", 11}, {"noexec", 11}, {"unmapped", 11}, {"wild", 11},
                  {"hlt", 11},  {"cli", 11},    {"port", 11},     {"cr3", 11},  {"int", 11},    {"ud", 4},        {"div", 8},
                  {"abort", 6}, {"stack", 11}};
    int cpu = ncpu > 1 ? 1 : 0, nprocs = 0, rounds = 0;
    uint64_t before = 0;
    bool settled = false;
    Thread *t[N + 2];
    for (int i = 0; i < N + 2; i++) t[i] = thread_spawn(parked, nullptr, "parked", -1);
    atomic_store(&parked_go, true);
    for (int i = 0; i < N + 2; i++) thread_join(t[i]);
    CHECK(!proc_spawn("no such file", (const char *const[]){"x", nullptr}, -1));
    if (cmdline_get("tty")) { /* these wait for someone to type */
        CHECK(run("tty", "typed by tests/run.sh") == 0);
        CHECK(run("signals", "tty") == 0);
    }
    while (rounds < 5 && !settled) {
        CHECK(run("sys", "one") == 42 << 8);
        CHECK(run("glibc", "one") == 7 << 8);
        const char *const a[] = {"fpu", "a", nullptr}, *const b[] = {"fpu", "b", nullptr};
        Proc *pa = proc_spawn("fpu", a, cpu), *pb = proc_spawn("fpu", b, cpu); /* two on one processor */
        CHECK(pa && pb);
        if (pa) CHECK(proc_wait(pa) == 0);
        if (pb) CHECK(proc_wait(pb) == 0);
        for (unsigned i = 0; i < countof(faults); i++) {
            int status = run("fault", faults[i].what);
            if (status != faults[i].signal) kprintf("test: fault %s ended with status %d\n", faults[i].what, status);
            CHECK(status == faults[i].signal);
        }
        CHECK(run("fault", "nothing") == 0);
        Proc *ps[N]; /* all mapping and unmapping at once */
        for (int i = 0; i < N; i++) CHECK((ps[i] = proc_spawn("sys", (const char *const[]){"sys", "one", nullptr}, -1)));
        for (int i = 0; i < N; i++)
            if (ps[i]) CHECK(proc_wait(ps[i]) == 42 << 8);
        CHECK(run("files", "all") == 0); /* the file system, and everything it made removed again */
        CHECK(run("procs", "all") == 0); /* fork, exec, wait, pipes: some 60 more processes */
        CHECK(run("threads", "all") == 0); /* pthreads: locks, condition variables, signals, and processes that end with threads running */
        CHECK(run("signals", "all") == 0); /* handlers, masks, interrupted calls, timers, poll */
        thread_sleep(50000000);          /* the kernel buries the last orphan */
        nprocs += 9 + (int)countof(faults) + N;
        uint64_t now = pmm_free_bytes();
        settled = rounds++ && now >= before;
        before = now;
    }
    CHECK(settled);
    kprintf("test: user ok (%d processes and their children; %u kinds of fault ended only their process; no memory kept after %d rounds)\n", nprocs,
            (unsigned)countof(faults), rounds);
}

void run_tests(void)
{
    if (!strcmp(cmdline_get("test"), "panic")) *(volatile int *)8 = 1; /* the fault path itself: tests/run.sh expects the report */
    uint64_t before = pmm_free_bytes();
    test_pmm();
    test_heap();
    test_vm();
    test_time();
    test_sched();
    test_smp();
    test_nvme();
    test_user();
    kprintf("test: %lu KiB kept by the heap's classes and the stack cache\n", (before - pmm_free_bytes()) / KiB);
    kprintf(failed ? "tests: %d FAILED\n" : "tests: all passed\n", failed);
    emu_exit(failed ? 1 : 0);
}
