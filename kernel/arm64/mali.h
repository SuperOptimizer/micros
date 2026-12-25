/* A Mali GPU's memory (mali.c): its address spaces, and the objects that are in them. */
enum { GPU_WRITE = 1, GPU_RUN = 2 };            /* what the GPU may do there, besides reading */
enum { BO_NOEXEC = 1, BO_HEAP = 2 };            /* as programs say it (panfrost_drm.h): nothing to run is in it; it gets its memory as the GPU asks for it */
#define GPU_LOW  (32 * MiB)                     /* nothing is below: some of the hardware takes 0 for none */
#define GPU_HIGH (4096 * MiB - 2 * MiB)         /* nor at the end of 4 GiB, where nothing that is run may end */
#define BO_BIG 1ull
typedef struct Set Set; /* what is to be over first (render.c) */
void set_put(Set *s);
typedef struct {
    atomic_int refs;
    uint32_t flags;
    uint64_t size;
    Set *busy;        /* the last job that uses it, or null */
    uint64_t pages[]; /* where each is; 0: nowhere yet; with BO_BIG: 2 MiB begin there, in one piece */
} Bo;
typedef struct Hold { /* an object in a program's hands: a number, and a place in its address space */
    struct Hold *next; /* by address */
    uint64_t va;
    Bo *bo;
    uint32_t handle; /* 0: the program has given it up */
    int refs;        /* the number, and jobs */
} Hold;
typedef struct { /* one open file's, and its jobs' */
    atomic_int refs, jobs /* that are not over */;
    Mutex lock;
    uint64_t root; /* its tables */
    Hold *holds;
    uint32_t numbers; /* the last one given */
    Set *last[2];     /* the last job on each part of the GPU */
    bool uses;        /* the GPU: it is on as long as this is there */
} GpuFile;
uint64_t gpu_space_new(void); /* 0: no memory */
void gpu_space_free(uint64_t root);
bool gpu_map(uint64_t root, uint64_t va, uint64_t pa, uint64_t len, uint32_t may); /* false: no memory, or something is there; what was mapped of it is for gpu_unmap */
void gpu_unmap(uint64_t root, uint64_t va, uint64_t len); /* (whoever calls tells the GPU) */
uint64_t gpu_walk(uint64_t root, uint64_t va, uint32_t *may); /* as the GPU would: where that is, or 0 */
GpuFile *gpu_file_new(void);
void gpu_file_close(GpuFile *g); /* the program's part of it ends */
void gpu_file_put(GpuFile *g);
long bo_create(GpuFile *g, uint64_t size, uint32_t flags, uint32_t *handle, uint64_t *va);
long bo_close(GpuFile *g, uint32_t handle);
long bo_open(GpuFile *g, Bo *b, uint32_t *handle); /* one that another file has made: the number it has here */
Hold *hold_get(GpuFile *g, uint32_t handle); /* for a job, or null: it stays where it is until hold_put */
void hold_put(GpuFile *g, Hold *h);
bool gpu_poke(GpuFile *g, uint64_t va, uint32_t v); /* writes that there, as the GPU would; false: it could not */
Bo *bo_get(GpuFile *g, uint32_t handle, uint64_t *va); /* with a reference, or null */
void bo_put(Bo *b);
long bo_grow(GpuFile *g, uint64_t va); /* the GPU has found nothing there: 0, now there is; or it is an error */
void gpu_out(const void *p, uint64_t n); /* out of the processors' caches */
int gpu_test(void); /* how much of that is wrong */
/* gpu.c */
enum { GPU_FACTS = 44 };
extern uint32_t gpu_facts[GPU_FACTS]; /* what it is, by the numbers that panfrost_drm.h has for each; known once it was on */
bool gpu_use(void); /* it is on till gpu_unuse; false: there is none, or it does not work */
void gpu_unuse(void);
int gpu_run(GpuFile *g, uint64_t at, int part /* 0: pixels, 1: all else */, bool cycles /* are counted */);
void gpu_forget(uint64_t root, bool all); /* its tables have changed (also if there is more than before), or are to go */

/* unisoc_gpu.c */
bool gpu_power_on(bool fast /* 384 MHz, not what it comes up with */); /* false: it is off */
void gpu_power_off(void);
int gpu_power_test(void);
#define GPU_NO_HEAT (-1000000)
int gpu_heat(void);
int gpu_rests_test(void);
