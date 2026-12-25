/* The kernel's self tests: `test` on the command line runs them once everything is up, and under an emulator the
   result is the emulator's exit status (tests/run.sh). They run as a thread, on real devices: tools/mkdisk.py's disk. */
#include "fs.h"
#include "input.h"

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

#ifdef __aarch64__
#include "arm64/mali.h"
#include "arm64/pads.h"
#include "arm64/heat.h"
static void test_gpu(void)
{
    CHECK(!gpu_test());
    CHECK(!gpu_power_test() && !gpu_rests_test());
    CHECK(!pads_test() && !feed_test() && !heat_test());
    kprintf("test: gpu ok (its tables and objects; no GPU was asked)\n");
}
#endif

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

/* Two threads that never give up the processor they share: both make progress only if the time slice takes it away,
   and the one that is nicer by ten makes a ninth or so of the other's. */
static atomic_ulong hog_n[2];
static atomic_bool hog_stop;
static void hog(void *arg)
{
    while (!atomic_load(&hog_stop)) atomic_fetch_add(&hog_n[(uint64_t)arg], 1);
}

/* How long a processor really had for us in some time: what is missing between two looks at the clock, it did not. */
#define BUSY_NS 400000000ul
static void busy(void *arg)
{
    const uint64_t from = now_ns();
    for (uint64_t last = from, now; last - from < BUSY_NS; last = now)
        if ((now = now_ns()) - last < 1000000) *(uint64_t *)arg += now - last;
}
static uint64_t all_busy(bool *each) /* on all of them; each: none had more than half */
{
    static uint64_t had[MAX_CPUS];
    Thread *t[MAX_CPUS];
    uint64_t sum = 0;
    memset(had, 0, sizeof had);
    for (int i = 0; i < ncpu; i++) t[i] = atomic_load(&cpus[i]->online) ? thread_spawn(busy, &had[i], "busy", i) : nullptr;
    *each = true;
    for (int i = 0; i < ncpu; i++) {
        if (!t[i]) continue;
        thread_join(t[i]);
        *each &= had[i] < BUSY_NS / 2, sum += had[i];
    }
    return sum;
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
    Thread *h0 = thread_spawn(hog, (void *)0, "hog0", cpu), *h1 = thread_create(hog, (void *)1, "hog1", cpu, nullptr);
    h1->nice = 10;
    thread_start(h1);
    thread_sleep(200000000);
    atomic_store(&hog_stop, true);
    thread_join(h0), thread_join(h1);
    CHECK(atomic_load(&hog_n[1]) > 1000 && atomic_load(&hog_n[0]) > 4 * atomic_load(&hog_n[1]) && atomic_load(&hog_n[0]) < 20 * atomic_load(&hog_n[1]));

    Thread *p0 = thread_spawn(pingpong, (void *)0, "ping", 0), *p1 = thread_spawn(pingpong, (void *)1, "pong", ncpu > 1 ? ncpu - 1 : 0);
    thread_join(p0), thread_join(p1);
    CHECK(pp_rounds == 4000);

    bool each;
    cpus_rest(75);
    const uint64_t resting = all_busy(&each); /* a quarter of the time is left, and less if something else holds us up */
    CHECK(each && resting);
    cpus_rest(0);
    const uint64_t not = all_busy(&each);
    CHECK(not > resting);
    kprintf("test: sched ok (%d processors, %d threads, hogs %lu/%lu; %lu%% busy, and %lu%% when they rest for 75)\n", online, n, atomic_load(&hog_n[0]), atomic_load(&hog_n[1]),
            not * 100 / (BUSY_NS * (uint64_t)online), resting * 100 / (BUSY_NS * (uint64_t)online));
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
static uint64_t words_sum(const uint64_t *p, uint64_t n)
{
    uint64_t h = 0;
    for (uint64_t i = 0; i < n; i++) h = mix(h ^ p[i]);
    return h;
}
typedef struct {
    Blk *b;
    uint64_t lba, sum; /* the blocks to read, and what they hold */
    bool ok;
} Reader;
enum { READS = 20, RBLOCKS = 16 }; /* a reader's work: 16 blocks a read, 64 KiB of 4 KiB blocks */
static void reader(void *arg)
{
    Reader *r = arg;
    uint64_t *buf = P2V(page_alloc(4)); /* 64 KiB */
    uint64_t sum = 0;
    r->ok = true;
    for (int i = 0; i < READS; i++) {
        r->ok &= !r->b->rw(r->b, r->lba + (uint64_t)i * RBLOCKS, RBLOCKS, buf, false);
        sum = mix(sum ^ words_sum(buf, (uint64_t)RBLOCKS * r->b->block_size / 8));
    }
    r->ok &= sum == r->sum;
    page_free(V2P(buf), 4);
}
/* The disk tools/mkdisk.py makes, by its size and what is on it. The blocks the write test uses are looked at one by
   one: it writes nowhere that does not hold the pattern it puts back, so no other disk can lose anything to it. */
enum { WLBA = 30000, WBLOCKS = 1024 };
static bool test_disk(Blk *b, uint64_t *buf)
{
    if (b->block_size != 512 || b->nblocks != 16 * MiB / 512) return false;
    if (b->rw(b, 0, 1, buf, false) || !sectors_ok(buf, 0, 1)) return false;
    if (b->rw(b, b->nblocks - 1, 1, buf, false) || !sectors_ok(buf, b->nblocks - 1, 1)) return false;
    return !b->rw(b, WLBA, WBLOCKS, buf, false) && sectors_ok(buf, WLBA, WBLOCKS);
}
/* Every disk is read: one command and several, buffers that start inside a page, the same blocks twice, and from every
   processor at once. Only the test disk is written to. */
static void test_nvme(void)
{
    CHECK(!pci_find_class(1, 8, 2, nullptr) == !blks);
    uint64_t pa = page_alloc(ORDER_2M + 1), *buf = P2V(pa); /* 4 MiB */
    CHECK(pa);
    if (!pa) return;
    for (Blk *b = blks; b; b = b->next) {
        uint32_t bs = b->block_size, wpb = bs / 8;
        uint64_t all = MIN(b->nblocks, 4 * MiB / bs), half = all / 2, span = (uint64_t)READS * RBLOCKS;
        if (b->nblocks < 2 * span) {
            kprintf("test: %s is too small to test\n", b->name);
            continue;
        }
        bool ours = test_disk(b, buf);
        CHECK(!b->rw(b, 0, 1, buf, false));                       /* one PRP */
        CHECK(!b->rw(b, MIN(100, all - 16), 16, buf, false));     /* two */
        CHECK(!b->rw(b, all - half, (uint32_t)half, buf, false)); /* a list */
        uint64_t sum = words_sum(buf, half * wpb);
        uint64_t *odd = (uint64_t *)((char *)buf + 512);          /* a buffer that starts inside a page */
        CHECK(!b->rw(b, all - half, (uint32_t)half, odd, false) && words_sum(odd, half * wpb) == sum);
        CHECK(!b->rw(b, 0, (uint32_t)all, buf, false));           /* all 4 MiB: more than one command */
        CHECK(words_sum(buf + (all - half) * wpb, half * wpb) == sum);
        CHECK(b->rw(b, b->nblocks, 1, buf, false) == -1);         /* past the end */
        if (ours) {
            CHECK(sectors_ok(buf, 0, (uint32_t)all));
            for (uint64_t i = 0; i < WBLOCKS * 64; i++) buf[i] = ~mix(i); /* write, read back, and put the disk as it was */
            CHECK(!b->rw(b, WLBA, WBLOCKS, buf, true));
            memset(buf, 0, WBLOCKS * 512);
            CHECK(!b->rw(b, WLBA, WBLOCKS, buf, false));
            bool same = true;
            for (uint64_t i = 0; i < WBLOCKS * 64; i++) same &= buf[i] == ~mix(i);
            CHECK(same);
            for (uint64_t i = 0; i < WBLOCKS * 64; i++) buf[i] = mix(WLBA * 64 + i);
            CHECK(!b->rw(b, WLBA, WBLOCKS, buf, true));
            CHECK(!b->rw(b, WLBA, WBLOCKS, buf, false) && sectors_ok(buf, WLBA, WBLOCKS));
        }

        enum { N = 12 }; /* readers on every processor at once: completions by interrupt, slots shared */
        Reader r[N];
        Thread *t[N];
        uint64_t room = all - span;
        for (int i = 0; i < N; i++) { /* what each will read, read here first */
            r[i] = (Reader){b, room * (uint64_t)i / N, 0, false};
            CHECK(!b->rw(b, r[i].lba, (uint32_t)span, buf, false));
            for (int j = 0; j < READS; j++) r[i].sum = mix(r[i].sum ^ words_sum(buf + (uint64_t)j * RBLOCKS * wpb, (uint64_t)RBLOCKS * wpb));
        }
        uint64_t t0 = now_ns();
        for (int i = 0; i < N; i++) t[i] = thread_spawn(reader, &r[i], "reader", -1);
        for (int i = 0; i < N; i++) {
            thread_join(t[i]);
            CHECK(r[i].ok);
        }
        uint64_t us = (now_ns() - t0) / 1000;
        kprintf("test: %s ok (%s; %d readers, %lu KiB in %lu ms)\n", b->name,
                ours ? "the test disk: written and read back" : "not the test disk: read only", N, N * span * bs / KiB, us / 1000);
    }
    page_free(pa, ORDER_2M + 1);
}

/* How often, at most, for free memory to stop falling. The heap keeps the most that was ever in use at once, which on a busy host is more
   now and then for some rounds; what is lost each time is lost in all of these. */
#define ROUNDS 14
static int run(const char *path, const char *arg)
{
    Proc *p = proc_spawn(path, (const char *const[]){path, arg, nullptr}, -1);
    return p ? proc_wait(p) : -1;
}
static void test_input(void) /* a joypad and a touch screen that a program plays on by itself; then they go while it has one open */
{
    Input *pad = input_new("test pad", "test/input0", 0x19, 0x1234, 2, 3), *glass = input_new("test screen", "", 0x18, 0x1234, 4, 5);
    CHECK(pad && glass);
    if (!pad || !glass) return;
    for (uint16_t i = 0; i < 8; i++) input_can(pad, EV_KEY, (uint16_t)(0x130 + i));
    input_axis(pad, ABS_X, -16384, 16383, 64, 512), input_axis(pad, ABS_Y, -16384, 16383, 0, 0), input_fingers(glass, 5, 720, 480);
    CHECK(input_there(pad) && input_there(glass));
    CHECK(run("input", "all") == 0);
    Proc *p = proc_spawn("input", (const char *const[]){"input", "wait", nullptr}, -1);
    thread_sleep(300000000);
    input_gone(pad), input_gone(glass);
    CHECK(p && proc_wait(p) == 0);
    CHECK(run("input", "none") == 0);
}
static atomic_bool parked_go;
static void parked(void *)
{
    while (!atomic_load(&parked_go)) thread_sleep(1000000);
}
/* Sockets, by a program that is both ends of everything (tests/glibc/net.c; local.c for those that need no network) over the loopback address, which needs no
   card. Several times, as the programs below and for the same reason: free memory must stop falling, once the
   connections that linger a while after they close are gone. The second round and later ones are on a bad line: segments are lost and overtake
   each other, and TCP has to make that good, mostly without waiting for its clock. */
static void test_net(void)
{
    uint64_t before = 0;
    int rounds = 0;
    TcpCounts t0 = tcp_counts();
    for (bool settled = false; rounds < ROUNDS && !settled;) {
        net_loop_bad = rounds ? 40 : 0;
        CHECK(run("net", rounds ? "bad" : "all") == 0);
        CHECK(run("net", rounds % 2 ? "bad" : "six") == 0 && run("six", "all") == 0); /* and over IPv6 */
        CHECK(run("locks", "all") == 0); /* (files, but whatever keeps memory shows here) */
        CHECK(run("local", "all") == 0);  /* and those within the machine */
        CHECK(run("events", "all") == 0); /* epoll and eventfd, with a server of many connections */
        thread_sleep(2500000000);
        uint64_t now = pmm_free_bytes();
        settled = rounds++ > 1 && now >= before;
        before = now;
        if (rounds == ROUNDS) CHECK(settled);
    }
    net_loop_bad = 0;
    TcpCounts t = tcp_counts();
    CHECK(t.again > t0.again && t.ahead > t0.ahead);
    kprintf("test: sockets ok (UDP and TCP over loopback; of %lu segments %lu sent again, %lu times after a silence, and %lu kept until their turn; no memory kept after %d rounds)\n",
            t.sent - t0.sent, t.again - t0.again, t.silences - t0.silences, t.ahead - t0.ahead, rounds);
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
#ifdef __aarch64__ /* an instruction one may not have is an unknown one there */
                  {"hlt", 4},   {"cli", 4},     {"port", 4},      {"cr3", 4},   {"int", 4},     {"ud", 4},        {"div", 8},
#else
                  {"hlt", 11},  {"cli", 11},    {"port", 11},     {"cr3", 11},  {"int", 11},    {"ud", 4},        {"div", 8},
#endif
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
    while (rounds < ROUNDS && !settled) {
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
        CHECK(run("memory", "all") == 0); /* mremap */
        CHECK(run("mounts", "all") == 0);
        CHECK(run("service", "all") == 0);
        CHECK(run("links", "all") == 0); /* the network's setup, devices */
        CHECK(run("world", "all") == 0); /* /proc, timers, orphans, limits */
        CHECK(run("pty", "all") == 0);   /* pseudo-terminals, job control */
        CHECK(run("users", "all") == 0); /* who may do what */
        CHECK(run("attrs", "all") == 0); /* attributes with names, access lists, powers of programs */
        CHECK(run("rules", "all") == 0); /* calls given up for good (seccomp) */
        CHECK(run("apart", "all") == 0); /* namespaces */
        CHECK(run("traced", "all") == 0); /* ptrace */
        CHECK(run("odds", "all") == 0);   /* calls that few make */
        CHECK(run("flows", "all") == 0);
        CHECK(run("gaps", "all") == 0);
        CHECK(run("disks", "all") == 0); /* files as disks, and pieces of disks */
        CHECK(run("rings", "all") == 0); /* io_uring */
        CHECK(run("limits", "all") == 0); /* control groups with bounds */
        CHECK(run("ipc", "all") == 0);   /* what is shared by a number */
        CHECK(run("nets", "all") == 0);  /* networks of one's own */
        test_input();
        if (fb_there()) CHECK(run("fb", "all") == 0);
        if (render_there()) CHECK(run("render", "all") == 0); /* a GPU, or something that says it is one */
        CHECK(run("keyrings", nullptr) == 0); /* secrets that the kernel keeps */
        CHECK(run("served", "all") == 0); /* a file system whose server is a program */
        CHECK(run("tunnel", "all") == 0); /* a card whose other end is a program */
        thread_sleep(50000000);          /* the kernel buries the last orphan */
        nprocs += 20 + (int)countof(faults) + N;
        uint64_t now = pmm_free_bytes();
        settled = rounds++ && now >= before;
        before = now;
    }
    CHECK(settled);
    CHECK(run("memory", "hog") == 0); /* one that touches more memory than there is */
    kprintf("test: user ok (%d processes and their children; %u kinds of fault ended only their process; no memory kept after %d rounds)\n", nprocs,
            (unsigned)countof(faults), rounds);
}

/* A disk whose volume calls itself "again" is unmounted, made anew and mounted by the program mount (tests/glibc), over and over. */
static void test_mount(void)
{
    char dev[24];
    Blk *b = nullptr;
    for (Vol *v = vols; v; v = v->next)
        if (!strcmp(v->label, "again")) b = v->b;
    if (!b) return;
    ksnprintf(dev, sizeof dev, "/dev/%s", b->name);
    uint64_t before = 0;
    bool settled = false;
    int rounds = 0;
    for (; rounds < ROUNDS && !settled && !failed; rounds++) {
        CHECK(run("mount", dev) == 0);
        disks_sync(), thread_sleep(50000000);
        uint64_t now = pmm_free_bytes();
        settled = rounds && now >= before;
        before = now;
    }
    CHECK(settled);
    kprintf("test: %s ok (mounted, unmounted and made anew; no memory kept after %d rounds)\n", b->name, rounds);
}
/* The file system on a disk, on a volume that calls itself "test" and on no other. The program disk (tests/glibc) leaves things
   there on its first run, and on its next, which is after a restart, finds them again and clears them away. test=disk: only this. */
static void test_volumes(void)
{
    for (Vol *v = vols; v; v = v->next) {
        if (strcmp(v->label, "test")) continue;
        CHECK(vol_check(v));
        if (atomic_load(&v->nfree) >= (long)(6 * MiB / PAGE)) CHECK(run("files", "/test") == 0 && run("flows", "/test") == 0 && run("gaps", "/test") == 0 && run("disks", "/test") == 0 && vol_check(v));
        for (int i = v->nblocks < 128 * MiB / PAGE ? 2 : 1; i--;) CHECK(run("attrs", "/test") == 0 && vol_check(v)); /* (what it leaves is for the next start, as with "disk"; or it goes at once) */
        if (v->nblocks >= 128 * MiB / PAGE) CHECK(run("shared", "/test") == 0 && run("disk", "/test") == 0 && vol_check(v)); /* (it wants room) */
        kprintf("test: %s ok (a volume: %lu of %lu MiB free, every block of it accounted for)\n", v->name, (uint64_t)atomic_load(&v->nfree) * PAGE / MiB,
                v->nblocks * PAGE / MiB);
    }
}

void run_tests(void)
{
    if (!strcmp(cmdline_get("test"), "panic")) {
        if (cmdline_get("netcon")) thread_sleep(1000000000); /* time for the network console to find its other end, which is to read the report */
        *(volatile int *)8 = 1; /* the fault path itself: tests/run.sh expects the report */
    }
    if (!strcmp(cmdline_get("test"), "disk")) {
        CHECK(vols);
        test_volumes();
        test_mount();
        goto end;
    }
    uint64_t before = pmm_free_bytes();
    test_pmm();
    test_heap();
    test_vm();
#ifdef __aarch64__
    test_gpu();
#endif
    test_time();
    test_sched();
    test_smp();
    test_nvme();
    test_user();
    test_net();
    kprintf("test: %lu KiB kept by the heap's classes and the stack cache\n", (before - pmm_free_bytes()) / KiB);
    test_volumes();
    test_mount();
end:
    kprintf(failed ? "tests: %d FAILED\n" : "tests: all passed\n", failed);
    if (!cmdline_get("poweroff")) emu_exit(failed ? 1 : 0); /* with it the machine is to go on and turn itself off, as a real one would */
}
