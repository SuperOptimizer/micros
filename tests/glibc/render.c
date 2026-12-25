/* render: /dev/dri/renderD128 as Mesa uses it (panfrost_drm.h): objects, mapped and given to others; jobs, and all the ways to wait for them. With "gpu=dry" the
   jobs do nothing but be over; with a GPU they are "write value" jobs, and what they wrote is looked at.
     render [all]    everything
     render facts    what it says of itself */
#ifndef __aarch64__
int main(void) { return 0; } /* (there is no such device, and mcc's library and older ones have not what this needs) */
#else
#include <drm/drm.h>
#include <drm/panfrost_drm.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#if __STDC_VERSION__ < 202311 /* older compilers and headers */
#define nullptr NULL
#endif
#ifndef PANFROST_JD_REQ_CYCLE_COUNT
#define PANFROST_JD_REQ_CYCLE_COUNT 2
#endif

static int bad;
static int dry;
#define CHECK(x) ((x) ? (void)0 : (void)(__atomic_add_fetch(&bad, 1, 5), printf("render: not so: %s (line %d, errno %d)\n", #x, __LINE__, errno)))
#define FAILS(x, e) (errno = 0, (x) == -1 && errno == (e))
static int64_t now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000ll + t.tv_nsec;
}
static int card(void) { return open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC); }
typedef struct { uint32_t handle, size; uint64_t at; volatile uint32_t *p; } Obj;
static Obj make(int f, uint32_t size, uint32_t flags)
{
    struct drm_panfrost_create_bo b = {.size = size, .flags = flags};
    if (ioctl(f, DRM_IOCTL_PANFROST_CREATE_BO, &b)) return CHECK(!"create"), (Obj){0};
    Obj o = {.handle = b.handle, .size = b.size, .at = b.offset};
    struct drm_panfrost_mmap_bo m = {.handle = b.handle};
    if (flags & PANFROST_BO_HEAP) return o;
    CHECK(!ioctl(f, DRM_IOCTL_PANFROST_MMAP_BO, &m));
    o.p = mmap(0, size, PROT_READ | PROT_WRITE, MAP_SHARED, f, (off_t)m.offset);
    CHECK(o.p != MAP_FAILED);
    return o;
}
static void gone(int f, Obj o)
{
    if (o.p) munmap((void *)o.p, o.size);
    CHECK(!ioctl(f, DRM_IOCTL_GEM_CLOSE, &(struct drm_gem_close){.handle = o.handle}));
}
/* A job that writes a value there; it is put at that word of the object, a multiple of 32. */
static void job(Obj o, uint32_t at, uint64_t to, uint32_t value, uint64_t next)
{
    const uint32_t w[16] = {[4] = 2 << 1 | 1 << 16, [6] = (uint32_t)next, [7] = (uint32_t)(next >> 32), [8] = (uint32_t)to, [9] = (uint32_t)(to >> 32), [10] = 6, [12] = value};
    for (int i = 0; i < 16; i++) o.p[at + i] = w[i];
    __sync_synchronize();
}
static uint32_t sync_new(int f, uint32_t flags)
{
    struct drm_syncobj_create s = {.flags = flags};
    CHECK(!ioctl(f, DRM_IOCTL_SYNCOBJ_CREATE, &s));
    return s.handle;
}
static int sync_wait(int f, const uint32_t *h, uint32_t n, uint32_t flags, int64_t ns, uint32_t *first)
{
    struct drm_syncobj_wait w = {.handles = (uintptr_t)h, .count_handles = n, .flags = flags, .timeout_nsec = ns ? now() + ns : 0};
    const int r = ioctl(f, DRM_IOCTL_SYNCOBJ_WAIT, &w);
    if (first) *first = w.first_signaled;
    return r;
}
static int submit(int f, uint64_t jc, const uint32_t *bos, uint32_t nbos, const uint32_t *in, uint32_t nin, uint32_t out, uint32_t needs)
{
    struct drm_panfrost_submit q = {.jc = jc, .bo_handles = (uintptr_t)bos, .bo_handle_count = nbos, .in_syncs = (uintptr_t)in, .in_sync_count = nin, .out_sync = out, .requirements = needs};
    return ioctl(f, DRM_IOCTL_PANFROST_SUBMIT, &q);
}
static int bo_wait(int f, uint32_t handle, int64_t ns) { return ioctl(f, DRM_IOCTL_PANFROST_WAIT_BO, &(struct drm_panfrost_wait_bo){.handle = handle, .timeout_ns = ns ? now() + ns : 0}); }
static int prime_out(int f, uint32_t handle)
{
    struct drm_prime_handle p = {.handle = handle, .flags = O_CLOEXEC | O_RDWR, .fd = -1};
    CHECK(!ioctl(f, DRM_IOCTL_PRIME_HANDLE_TO_FD, &p));
    return p.fd;
}
static uint32_t prime_in(int f, int fd)
{
    struct drm_prime_handle p = {.fd = fd};
    CHECK(!ioctl(f, DRM_IOCTL_PRIME_FD_TO_HANDLE, &p));
    return p.handle;
}
#define SECOND 1000000000ll

static uint64_t fact(int f, uint32_t which)
{
    struct drm_panfrost_get_param q = {.param = which};
    return ioctl(f, DRM_IOCTL_PANFROST_GET_PARAM, &q) ? ~0ull : q.value;
}
static void facts(int f)
{
    for (uint32_t i = 0; i <= 42; i++)
        if (fact(f, i)) printf("render: %u: 0x%llx\n", i, (unsigned long long)fact(f, i));
}
static void what_it_is(int f)
{
    char name[16] = "";
    struct drm_version v = {.name = name, .name_len = sizeof name - 1};
    CHECK(!ioctl(f, DRM_IOCTL_VERSION, &v) && !strcmp(name, "panfrost") && v.name_len == 8 && v.version_major == 1 && v.version_minor >= 1);
    CHECK(fact(f, DRM_PANFROST_PARAM_GPU_PROD_ID) == 0x9091 && fact(f, DRM_PANFROST_PARAM_SHADER_PRESENT) == 0x50005 && fact(f, DRM_PANFROST_PARAM_MMU_FEATURES) == 0x2830);
    CHECK(fact(f, DRM_PANFROST_PARAM_THREAD_FEATURES) == 0x48000 && fact(f, DRM_PANFROST_PARAM_MAX_THREADS) == 0x400 && fact(f, DRM_PANFROST_PARAM_TEXTURE_FEATURES3) == 0x10f6 && fact(f, DRM_PANFROST_PARAM_NR_CORE_GROUPS) == 1);
    CHECK(FAILS(ioctl(f, DRM_IOCTL_PANFROST_GET_PARAM, &(struct drm_panfrost_get_param){.param = 1000}), EINVAL));
    struct drm_get_cap c = {.capability = DRM_CAP_SYNCOBJ};
    CHECK(!ioctl(f, DRM_IOCTL_GET_CAP, &c) && c.value == 1);
    struct stat st;
    char b[300] = "", l[200] = "";
    CHECK(!fstat(f, &st) && S_ISCHR(st.st_mode) && st.st_rdev == (226 << 8 | 128));
    CHECK(readlink("/sys/dev/char/226:128/device/subsystem", l, sizeof l - 1) > 0 && strstr(l, "/platform"));
    const int u = open("/sys/dev/char/226:128/uevent", O_RDONLY);
    CHECK(u >= 0 && read(u, b, sizeof b - 1) > 0 && strstr(b, "DEVNAME=dri/renderD128\n"));
    close(u);
}
static void objects(int f)
{
    CHECK(FAILS(ioctl(f, DRM_IOCTL_PANFROST_CREATE_BO, &(struct drm_panfrost_create_bo){.size = 0}), EINVAL));
    CHECK(FAILS(ioctl(f, DRM_IOCTL_PANFROST_CREATE_BO, &(struct drm_panfrost_create_bo){.size = 4096, .flags = PANFROST_BO_HEAP}), EINVAL)); /* one to run, too */
    CHECK(FAILS(ioctl(f, DRM_IOCTL_PANFROST_MMAP_BO, &(struct drm_panfrost_mmap_bo){.handle = 12345}), ENOENT));
    CHECK(FAILS(ioctl(f, DRM_IOCTL_GEM_CLOSE, &(struct drm_gem_close){.handle = 12345}), EINVAL));
    Obj o[20];
    for (uint32_t i = 0; i < 20; i++) {
        const uint32_t size = (i % 5 == 4 ? 700 : i + 1) * 4096;
        o[i] = make(f, size, i & 1 ? PANFROST_BO_NOEXEC : 0);
        for (uint32_t k = 0; k < size / 4; k += 97) {
            if (o[i].p[k]) { CHECK(!"empty at first"); break; }
            o[i].p[k] = i << 24 | k;
        }
        struct drm_panfrost_get_bo_offset q = {.handle = o[i].handle};
        CHECK(!ioctl(f, DRM_IOCTL_PANFROST_GET_BO_OFFSET, &q) && q.offset == o[i].at && o[i].at >= 32 << 20);
        CHECK(!bo_wait(f, o[i].handle, 0)); /* nobody was at it */
    }
    for (uint32_t i = 0; i < 20; i++)
        for (uint32_t k = 0; k < o[i].size / 4; k += 97)
            if (o[i].p[k] != (i << 24 | k)) { CHECK(!"as we left it"); break; }
    struct drm_panfrost_madvise m = {.handle = o[3].handle, .madv = PANFROST_MADV_DONTNEED};
    CHECK(!ioctl(f, DRM_IOCTL_PANFROST_MADVISE, &m) && m.retained);
    const uint32_t kept = o[7].p[97];
    CHECK(!ioctl(f, DRM_IOCTL_GEM_CLOSE, &(struct drm_gem_close){.handle = o[7].handle}) && o[7].p[97] == kept); /* what is mapped stays */
    munmap((void *)o[7].p, o[7].size);
    for (int i = 0; i < 20; i++)
        if (i != 7) gone(f, o[i]);
}
static void jobs(int f)
{
    enum { N = 200, OUT = 64 * 1024 / 4 };
    Obj o = make(f, 128 * 1024, PANFROST_BO_NOEXEC);
    const uint32_t s = sync_new(f, 0), done = sync_new(f, DRM_SYNCOBJ_CREATE_SIGNALED);
    CHECK(!sync_wait(f, &done, 1, 0, 0, nullptr) && FAILS(sync_wait(f, &s, 1, 0, 0, nullptr), EINVAL)); /* that has nothing to wait for yet */
    job(o, 0, o.at + 4 * OUT, 0x600dcafe, 0), o.p[OUT + 1] = 0x22222222;
    const int64_t start = now();
    CHECK(!submit(f, o.at, &o.handle, 1, nullptr, 0, s, 0));
    CHECK(!sync_wait(f, &s, 1, 0, 5 * SECOND, nullptr) && !bo_wait(f, o.handle, 0));
    const int64_t took = now() - start;
    CHECK(o.p[0] == 1 && o.p[OUT] == (dry ? 0 : 0x600dcafe) && o.p[OUT + 1] == 0x22222222);
    printf("render: a job: %lld us; it wrote %x\n", (long long)took / 1000, o.p[OUT]);
    CHECK(FAILS(submit(f, 0, nullptr, 0, nullptr, 0, 0, 0), EINVAL) && FAILS(submit(f, o.at, &(uint32_t){999}, 1, nullptr, 0, 0, 0), ENOENT) && FAILS(submit(f, o.at, nullptr, 0, &(uint32_t){999}, 1, 0, 0), ENOENT));
    CHECK(FAILS(submit(f, o.at, nullptr, 0, nullptr, 0, 0, 1u << 7), EINVAL) && FAILS(submit(f, o.at, (uint32_t *)8, 1, nullptr, 0, 0, 0), EFAULT));

    /* Each after the one before, as it says so or as they use the same object; all to the same word, the last one stays. */
    for (uint32_t i = 0; i < N; i++) job(o, 32 * i, o.at + 4 * (OUT + (i & 1)), i, 0);
    for (uint32_t i = 0; i < N; i++) CHECK(!submit(f, o.at + 128 * i, &o.handle, i & 1, &s, 1, s, i % 7 ? 0 : PANFROST_JD_REQ_CYCLE_COUNT));
    const int r = bo_wait(f, o.handle, 0);
    CHECK(!r || errno == EBUSY);
    CHECK(!sync_wait(f, &s, 1, 0, 10 * SECOND, nullptr) && !bo_wait(f, o.handle, SECOND));
    for (uint32_t i = 0; i < N; i++)
        if (o.p[32 * i] != 1) { CHECK(!"every job is done"); break; }
    if (!dry) CHECK(o.p[OUT] == N - 2 && o.p[OUT + 1] == N - 1);
    CHECK(!submit(f, o.at + 128 * 5, &o.handle, 1, nullptr, 0, 0, 0));
    CHECK(!bo_wait(f, o.handle, 5 * SECOND));

    /* a heap gets its memory as the GPU writes there; nobody else sees it */
    Obj h = make(f, 32 << 20, PANFROST_BO_NOEXEC | PANFROST_BO_HEAP);
    CHECK(FAILS(ioctl(f, DRM_IOCTL_PANFROST_MMAP_BO, &(struct drm_panfrost_mmap_bo){.handle = h.handle}), EINVAL));
    for (uint32_t i = 0; i < 16; i++) job(o, 32 * i, h.at + (2 << 20) * i + 4096 * i, i, i < 15 ? o.at + 128 * (i + 1) : 0);
    CHECK(!submit(f, o.at, (uint32_t[]){o.handle, h.handle}, 2, nullptr, 0, s, 0) && !sync_wait(f, &s, 1, 0, 5 * SECOND, nullptr) && (dry || o.p[32 * 15] == 1));
    gone(f, h);

    /* many at once, of threads with files of their own */
    gone(f, o);
    for (uint32_t i = 0; i < 2; i++) CHECK(!ioctl(f, DRM_IOCTL_SYNCOBJ_DESTROY, &(struct drm_syncobj_destroy){.handle = i ? done : s}));
    CHECK(FAILS(ioctl(f, DRM_IOCTL_SYNCOBJ_DESTROY, &(struct drm_syncobj_destroy){.handle = s}), EINVAL));
}
static void *apart(void *arg)
{
    const uint32_t me = (uint32_t)(uintptr_t)arg;
    const int f = card();
    CHECK(f >= 0);
    Obj o = make(f, 8192, 0);
    for (uint32_t i = 0; i < 40; i++) {
        Obj other = make(f, 4096 * (i % 3 + 1), 0);
        job(o, 0, other.at + 64, me << 16 | i, 0);
        CHECK(!submit(f, o.at, (uint32_t[]){o.handle, other.handle}, 2, nullptr, 0, 0, 0));
        if (i % 4 == 3) { /* given up while the job has it */
            CHECK(!ioctl(f, DRM_IOCTL_GEM_CLOSE, &(struct drm_gem_close){.handle = other.handle}));
            CHECK(!bo_wait(f, o.handle, 5 * SECOND) && o.p[0] == 1 && (dry || other.p[16] == (me << 16 | i)));
            munmap((void *)other.p, other.size);
        } else {
            CHECK(!bo_wait(f, other.handle, 5 * SECOND) && o.p[0] == 1 && (dry || other.p[16] == (me << 16 | i)));
            gone(f, other);
        }
    }
    job(o, 0, o.at + 4096, 5, 0);
    if (me & 1) CHECK(!submit(f, o.at, &o.handle, 1, nullptr, 0, 0, 0)); /* and the file goes while it runs */
    if (me & 2) gone(f, o);
    close(f);
    if (!(me & 2)) munmap((void *)o.p, o.size);
    return nullptr;
}
static uint32_t later;
static void *says_later(void *f)
{
    usleep(20000);
    CHECK(!ioctl(*(int *)f, DRM_IOCTL_SYNCOBJ_SIGNAL, &(struct drm_syncobj_array){.handles = (uintptr_t)&later, .count_handles = 1}));
    return nullptr;
}
static void waits(int f)
{
    uint32_t s[4], first = 9;
    for (int i = 0; i < 4; i++) s[i] = sync_new(f, i == 2 ? DRM_SYNCOBJ_CREATE_SIGNALED : 0);
    CHECK(!sync_wait(f, s, 4, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, SECOND, &first) && first == 2);
    int64_t start = now();
    CHECK(FAILS(sync_wait(f, s, 4, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, SECOND / 50, nullptr), ETIME) && now() - start >= SECOND / 50);
    later = s[1];
    pthread_t t;
    pthread_create(&t, nullptr, says_later, &f);
    CHECK(!sync_wait(f, &s[1], 1, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, 5 * SECOND, nullptr));
    pthread_join(t, nullptr);
    CHECK(!ioctl(f, DRM_IOCTL_SYNCOBJ_RESET, &(struct drm_syncobj_array){.handles = (uintptr_t)s, .count_handles = 4}) && FAILS(sync_wait(f, &s[2], 1, 0, 0, nullptr), EINVAL));

    /* as files: of a job, merged, polled, asked, and back into another */
    Obj o = make(f, 8192, PANFROST_BO_NOEXEC);
    int fd[3];
    for (uint32_t i = 0; i < 2; i++) {
        job(o, 32 * i, o.at + 4096 + 4 * i, 70 + i, 0);
        CHECK(!submit(f, o.at + 128 * i, &o.handle, 1, nullptr, 0, s[i], 0));
        struct drm_syncobj_handle h = {.handle = s[i], .flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE, .fd = -1};
        CHECK(!ioctl(f, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &h) && h.fd >= 0);
        fd[i] = h.fd;
    }
    struct sync_merge_data m = {.name = "both", .fd2 = fd[1]};
    CHECK(!ioctl(fd[0], SYNC_IOC_MERGE, &m) && m.fence >= 0);
    fd[2] = m.fence;
    struct pollfd p = {.fd = fd[2], .events = POLLIN};
    CHECK(poll(&p, 1, 5000) == 1 && p.revents == POLLIN);
    struct sync_file_info q = {0};
    CHECK(!ioctl(fd[0], SYNC_IOC_FILE_INFO, &q) && q.status == 1 && q.num_fences == 1);
    struct sync_fence_info x[1] = {0};
    q.sync_fence_info = (uintptr_t)x, q.num_fences = 1;
    CHECK(!ioctl(fd[0], SYNC_IOC_FILE_INFO, &q) && x[0].status == 1 && (int64_t)x[0].timestamp_ns > start && (int64_t)x[0].timestamp_ns <= now());
    struct drm_syncobj_handle in = {.handle = s[3], .flags = DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE, .fd = fd[2]};
    CHECK(!ioctl(f, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &in) && !sync_wait(f, &s[3], 1, 0, 0, nullptr));
    for (int i = 0; i < 3; i++) close(fd[i]);

    /* the object itself in another file */
    const int g = card();
    struct drm_syncobj_handle whole = {.handle = s[2], .fd = -1};
    CHECK(!ioctl(f, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &whole));
    struct drm_syncobj_handle there = {.fd = whole.fd};
    CHECK(!ioctl(g, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &there));
    CHECK(!ioctl(f, DRM_IOCTL_SYNCOBJ_SIGNAL, &(struct drm_syncobj_array){.handles = (uintptr_t)&s[2], .count_handles = 1}) && !sync_wait(g, &there.handle, 1, 0, 0, nullptr));
    close(whole.fd), close(g), gone(f, o);
    for (int i = 0; i < 4; i++) CHECK(!ioctl(f, DRM_IOCTL_SYNCOBJ_DESTROY, &(struct drm_syncobj_destroy){.handle = s[i]}));
}
static void shared(int f)
{
    const int g = card();
    Obj o = make(f, 5 << 20, PANFROST_BO_NOEXEC), jc = make(g, 4096, 0);
    const int fd = prime_out(f, o.handle);
    CHECK(prime_in(f, fd) == o.handle && lseek(fd, 0, SEEK_END) == 5 << 20);
    const uint32_t there = prime_in(g, fd);
    CHECK(prime_in(g, fd) == there);
    struct drm_panfrost_get_bo_offset q = {.handle = there};
    CHECK(!ioctl(g, DRM_IOCTL_PANFROST_GET_BO_OFFSET, &q));
    volatile uint32_t *p = mmap(0, 5 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(p != MAP_FAILED && FAILS(mmap(0, 6 << 20, PROT_READ, MAP_SHARED, fd, 0) == MAP_FAILED ? -1 : 0, EINVAL));
    p[1234567] = 99;
    CHECK(!ioctl(fd, DMA_BUF_IOCTL_SYNC, &(struct dma_buf_sync){.flags = DMA_BUF_SYNC_WRITE | DMA_BUF_SYNC_END}) && o.p[1234567] == 99);
    job(jc, 0, q.offset + (3 << 20), 0xabc, 0);
    CHECK(!submit(g, jc.at, (uint32_t[]){jc.handle, there}, 2, nullptr, 0, 0, 0));
    CHECK(!ioctl(fd, DMA_BUF_IOCTL_SYNC, &(struct dma_buf_sync){.flags = DMA_BUF_SYNC_READ}) && jc.p[0] == 1 && (dry || p[(3 << 20) / 4] == 0xabc)); /* waits for the job of the other */
    CHECK(!bo_wait(f, o.handle, 0));
    struct dma_buf_export_sync_file e = {.flags = DMA_BUF_SYNC_RW, .fd = -1};
    CHECK(!ioctl(fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &e) && e.fd >= 0);
    CHECK(!ioctl(fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &(struct dma_buf_import_sync_file){.flags = DMA_BUF_SYNC_WRITE, .fd = e.fd}));
    struct pollfd w = {.fd = fd, .events = POLLIN | POLLOUT};
    CHECK(poll(&w, 1, 1000) == 1);
    close(e.fd), gone(f, o), close(g);
    CHECK(p[1234567] == 99); /* the file still has it */
    munmap((void *)jc.p, jc.size);
    const pid_t c = fork();
    if (!c) { /* it has the file, and maps it itself: a device's memory is never a child's here */
        volatile uint32_t *q = mmap(0, 5 << 20, PROT_READ, MAP_SHARED, fd, 0);
        _exit(q == MAP_FAILED || q[1234567] != 99);
    }
    int st;
    CHECK(waitpid(c, &st, 0) == c && !st);
    munmap((void *)p, 5 << 20), close(fd);
}
static void wrong(int f) /* jobs that cannot be done: who waits hears of it, and the next one is done */
{
    if (dry) return;
    Obj o = make(f, 8192, 0);
    const uint32_t s = sync_new(f, 0);
    for (int i = 0; i < 2; i++) {
        job(o, 0, i ? o.at + 4096 : 0x1000, 0x77 + i, 0);
        CHECK(!submit(f, o.at, &o.handle, 1, nullptr, 0, s, 0) && !sync_wait(f, &s, 1, 0, 5 * SECOND, nullptr));
        struct drm_syncobj_handle h = {.handle = s, .flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE, .fd = -1};
        struct sync_file_info q = {0};
        CHECK(!ioctl(f, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &h) && !ioctl(h.fd, SYNC_IOC_FILE_INFO, &q) && (i ? q.status == 1 && o.p[1024] == 0x78 : q.status < 0));
        close(h.fd);
    }
    CHECK(!ioctl(f, DRM_IOCTL_SYNCOBJ_DESTROY, &(struct drm_syncobj_destroy){.handle = s}));
    gone(f, o);
}
static void between(int f) /* objects that come between jobs, each next to the one before: the GPU has read that part of its tables already */
{
    enum { N = 100 };
    Obj o = make(f, 4096, PANFROST_BO_NOEXEC), b[N];
    int not = 0;
    for (int i = 0; i < N; i++) {
        b[i] = make(f, i % 10 == 9 ? 3 << 20 : 4096 * (1 + i % 3), PANFROST_BO_NOEXEC);
        const uint32_t at = b[i].size / 4 - 16;
        job(o, 0, b[i].at + 4 * at, 0x1000 + i, 0);
        CHECK(!submit(f, o.at, (uint32_t[]){o.handle, b[i].handle}, 2, nullptr, 0, 0, 0) && !bo_wait(f, b[i].handle, 5 * SECOND));
        not += o.p[0] != 1 || (!dry && b[i].p[at] != 0x1000u + (uint32_t)i);
        if (i % 7 == 6) gone(f, b[i - 3]), b[i - 3].size = 0;
    }
    CHECK(!not);
    for (int i = 0; i < N; i++)
        if (b[i].size) gone(f, b[i]);
    gone(f, o);
}
static size_t n_of(ssize_t n) { return n > 0 ? (size_t)n : 0; }
int main(int n, char **a)
{
    char line[1000] = "";
    const int c = open("/proc/cmdline", O_RDONLY), f = card();
    if (c >= 0) line[n_of(read(c, line, sizeof line - 1))] = 0, close(c);
    dry = strstr(line, "gpu=dry") != nullptr;
    if (f < 0) return perror("render: /dev/dri/renderD128"), 1;
    if (n > 1 && !strcmp(a[1], "facts")) return facts(f), 0;
    what_it_is(f), objects(f), jobs(f), waits(f), shared(f), wrong(f), between(f);
    pthread_t t[8];
    for (uintptr_t i = 0; i < 8; i++) pthread_create(&t[i], nullptr, apart, (void *)i);
    for (int i = 0; i < 8; i++) pthread_join(t[i], nullptr);
    CHECK(!close(f));
    printf("render: %s%s\n", bad ? "FAILED" : "ok", dry ? " (no GPU behind it)" : "");
    return bad != 0;
}
#endif
