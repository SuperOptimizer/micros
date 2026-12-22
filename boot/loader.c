/* micros' UEFI loader. The kernel's ELF is linked into this image (blob.S), so one file, \EFI\BOOT\BOOTX64.EFI, boots a
   machine. It loads the kernel, builds the page tables and the BootInfo of include/bootinfo.h, leaves boot services and
   enters the kernel. It is the only code of ours that ever talks to firmware.
   The firmware enters through head.S. The image is not relocated wherever it is put, so nothing here may hold an address
   from the start: no initialized pointers (the Makefile looks). */
#include "efi.h"
#include "../include/bootinfo.h"

[[gnu::visibility("hidden")]] extern const uint8_t kernel_elf[], kernel_elf_end[], initrd[], initrd_end[];

typedef struct {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} Ehdr;
typedef struct {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
} Phdr;
#define PT_LOAD 1
#define PF_X    1
#define PF_W    2

#define PTE_P   0x1ull
#define PTE_W   0x2ull
#define PTE_PWT 0x8ull
#define PTE_PS  0x80ull
#define PTE_G   0x100ull
#define PTE_NX  (1ull << 63)
#define PTE_ADDR 0x000ffffffffff000ull
#define PAGE    4096ull
#define GiB     (1ull << 30)
#define UP(x, a)   (((x) + (a) - 1) & ~((a) - 1))
#define DOWN(x, a) ((x) & ~((a) - 1))

static EFI_SYSTEM_TABLE *ST;
static EFI_BOOT_SERVICES *BS;
static EFI_HANDLE IMG;
static int has_1g;

/* the compiler calls these on its own */
void *memset(void *d, int c, size_t n)
{
    void *r = d;
    __asm__ volatile("rep stosb" : "+D"(d), "+c"(n) : "a"(c) : "memory");
    return r;
}
void *memcpy(void *d, const void *s, size_t n)
{
    void *r = d;
    __asm__ volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n) : : "memory");
    return r;
}

static void print(const char *s)
{
    CHAR16 b[128];
    size_t n = 0;
    for (; *s; s++) {
        if (*s == '\n') b[n++] = '\r';
        b[n++] = (CHAR16)*s;
        if (n >= 125) {
            b[n] = 0;
            EFI(ST->con_out->output_string, ST->con_out, b);
            n = 0;
        }
    }
    b[n] = 0;
    EFI(ST->con_out->output_string, ST->con_out, b);
}
static void printx(uint64_t v)
{
    char b[19] = "0x";
    int n = 2, started = 0;
    for (int i = 60; i >= 0; i -= 4) {
        unsigned d = (unsigned)(v >> i) & 15;
        if (d || started || i == 0) {
            b[n++] = "0123456789abcdef"[d];
            started = 1;
        }
    }
    b[n] = 0;
    print(b);
}
[[noreturn]] static void die(const char *msg)
{
    print("micros loader: ");
    print(msg);
    print("\n");
    EFI(BS->stall, 5000000); /* long enough to read on a screen */
    EFI(BS->exit, IMG, EFI_LOAD_ERROR, 0, NULL);
    for (;;) __asm__ volatile("hlt");
}

static void cpuid(uint32_t leaf, uint32_t sub, uint32_t r[4])
{
    __asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(sub));
}
/* The kernel is compiled for x86-64-v3 and may use it from its first instruction, so the check is here. */
static void check_cpu(void)
{
    uint32_t a[4], b[4], c[4];
    uint64_t cr4;
    cpuid(1, 0, a);
    cpuid(7, 0, b);
    cpuid(0x80000001, 0, c);
    int v3 = (a[2] >> 12 & 1) /* FMA */ && (a[2] >> 22 & 1) /* MOVBE */ && (a[2] >> 26 & 1) /* XSAVE */ && (a[2] >> 28 & 1) /* AVX */ &&
             (b[1] >> 3 & 1) /* BMI1 */ && (b[1] >> 5 & 1) /* AVX2 */ && (b[1] >> 8 & 1) /* BMI2 */ && (c[2] >> 5 & 1) /* LZCNT */;
    if (!v3) die("this CPU is older than micros supports (x86-64-v3: AVX2, BMI2, FMA, MOVBE, LZCNT)");
    if (!(c[3] >> 20 & 1)) die("no NX");
    has_1g = c[3] >> 26 & 1;
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    if (cr4 >> 12 & 1) die("the firmware runs with 5-level paging (LA57); turn it off in setup");
}

static uint64_t alloc_pages(uint64_t n, uint64_t max_addr)
{
    uint64_t a = max_addr;
    if (EFI(BS->allocate_pages, max_addr ? AllocateMaxAddress : AllocateAnyPages, EfiLoaderData, n, &a)) die("out of memory");
    memset((void *)a, 0, n * PAGE);
    return a;
}

/* Page tables. UEFI runs identity-mapped, so a table's physical address is its pointer. They stay below 4 GiB: an
   application processor loads CR3 from 32-bit code. */
static uint64_t *pml4;
static void map(uint64_t va, uint64_t pa, uint64_t len, uint64_t flags, int level) /* level 0: 4 KiB, 1: 2 MiB, 2: 1 GiB pages */
{
    uint64_t step = 1ull << (12 + 9 * level);
    for (uint64_t off = 0; off < len; off += step) {
        uint64_t *t = pml4;
        for (int l = 3; l > level; l--) {
            uint64_t *e = &t[(va + off) >> (12 + 9 * l) & 511];
            if (!(*e & PTE_P)) *e = alloc_pages(1, 0xffffffff) | PTE_P | PTE_W;
            t = (uint64_t *)(*e & PTE_ADDR);
        }
        t[(va + off) >> (12 + 9 * level) & 511] = (pa + off) | flags | (level ? PTE_PS : 0);
    }
}

static EFI_MEMORY_DESCRIPTOR *mmap;
static uint64_t mmap_cap, mmap_size, mmap_key, desc_size;
/* The last GetMemoryMap of a call is after its last allocation, so its key is good for ExitBootServices. */
static void get_map(void)
{
    uint32_t ver;
    for (;;) {
        mmap_size = mmap_cap;
        EFI_STATUS s = EFI(BS->get_memory_map, &mmap_size, mmap, &mmap_key, &desc_size, &ver);
        if (!s) return;
        if (s != EFI_BUFFER_TOO_SMALL) die("GetMemoryMap failed");
        if (mmap) EFI(BS->free_pool, mmap);
        mmap_cap = mmap_size + 8192; /* the allocation below can split a region or two */
        if (EFI(BS->allocate_pool, EfiLoaderData, mmap_cap, (void **)&mmap)) die("out of memory");
    }
}

static uint32_t mem_type(uint32_t t)
{
    switch (t) {
    case EfiLoaderCode: case EfiBootServicesCode: case EfiBootServicesData: case EfiConventionalMemory: return MEM_FREE;
    case EfiLoaderData: return MEM_LOADER;
    case EfiACPIReclaimMemory: return MEM_ACPI;
    case EfiACPIMemoryNVS: return MEM_NVS;
    case EfiMemoryMappedIO: case EfiMemoryMappedIOPortSpace: return MEM_MMIO;
    case EfiUnusableMemory: return MEM_BAD;
    case EfiPersistentMemory: return MEM_PMEM;
    default: return MEM_RESERVED;
    }
}
static void mem_add(BootInfo *bi, uint64_t base, uint64_t end, uint32_t type)
{
    BootMem *m = (BootMem *)bi->mem;
    if (base < end) m[bi->nmem++] = (BootMem){base, end - base, type, 0};
}
/* The firmware's map as the kernel's: the kernel image cut out of the loader's data, sorted, neighbours merged. No
   allocation: boot services are gone when this runs. */
static void convert_map(BootInfo *bi)
{
    BootMem *m = (BootMem *)bi->mem;
    uint64_t k0 = bi->kernel_phys, k1 = k0 + bi->kernel_size;
    for (uint64_t off = 0; off + desc_size <= mmap_size; off += desc_size) {
        EFI_MEMORY_DESCRIPTOR *d = (EFI_MEMORY_DESCRIPTOR *)((uint8_t *)mmap + off);
        uint64_t s = d->phys, e = s + d->npages * PAGE;
        uint32_t t = mem_type(d->type);
        if (s <= k0 && k1 <= e) {
            mem_add(bi, s, k0, t);
            mem_add(bi, k0, k1, MEM_KERNEL);
            mem_add(bi, k1, e, t);
        } else
            mem_add(bi, s, e, t);
    }
    for (uint32_t i = 1; i < bi->nmem; i++) {
        BootMem x = m[i];
        uint32_t j = i;
        for (; j && m[j - 1].base > x.base; j--) m[j] = m[j - 1];
        m[j] = x;
    }
    uint32_t n = 0;
    for (uint32_t i = 0; i < bi->nmem; i++) {
        if (n && m[n - 1].type == m[i].type && m[n - 1].base + m[n - 1].len == m[i].base)
            m[n - 1].len += m[i].len;
        else
            m[n++] = m[i];
    }
    bi->nmem = n;
}

/* The kernel's command line: the file \cmdline.txt of the volume we were loaded from (lines from a # on are comments),
   then whatever the firmware passed us, if that is text: a boot entry may carry anything, and the shell's begins with
   our own name, which is a word nobody asks for. All of it fits a page. */
static uint64_t read_cmdline(EFI_LOADED_IMAGE *li)
{
    static const EFI_GUID g_fs = GUID_SIMPLE_FS;
    char *c = (char *)alloc_pages(1, 0);
    uint64_t n = 0, max = PAGE - 2;
    EFI_SIMPLE_FS *fs;
    EFI_FILE *root, *f;
    if (li->device && !EFI(BS->handle_protocol, li->device, &g_fs, (void **)&fs) && !EFI(fs->open_volume, fs, &root)) {
        if (!EFI(root->open, root, &f, u"\\cmdline.txt", EFI_FILE_MODE_READ, 0)) {
            uint64_t got = max;
            if (!EFI(f->read, f, &got, c) && got <= max) n = got;
            EFI(f->close, f);
            int comment = 0;
            for (uint64_t i = 0; i < n; i++) {
                if (c[i] == '\n' || c[i] == '\r') comment = 0;
                if (c[i] == '#') comment = 1;
                if (comment || c[i] < 32 || c[i] > 126) c[i] = ' ';
            }
        }
        EFI(root->close, root);
    }
    const CHAR16 *o = li->load_options;
    uint64_t on = o ? li->load_options_size / 2 : 0, text = on > 0;
    for (uint64_t i = 0; i < on && o[i]; i++)
        if (o[i] < 32 || o[i] > 126) text = 0;
    if (text) {
        c[n++] = ' ';
        for (uint64_t i = 0; i < on && o[i] && n < max; i++) c[n++] = (char)o[i];
    }
    uint64_t w = 0; /* one space between words: comments left long runs */
    for (uint64_t i = 0; i < n; i++)
        if (c[i] != ' ' || (w && c[w - 1] != ' ')) c[w++] = c[i];
    c[w] = 0;
    return (uint64_t)c;
}

static int guid_eq(const EFI_GUID *a, const EFI_GUID *b)
{
    const uint64_t *x = (const uint64_t *)a, *y = (const uint64_t *)b;
    return x[0] == y[0] && x[1] == y[1];
}

EFI_STATUS efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
    static const EFI_GUID g_gop = GUID_GOP, g_li = GUID_LOADED_IMAGE, g_acpi = GUID_ACPI20, g_smbios = GUID_SMBIOS3;
    ST = st, BS = st->boot, IMG = image;
    EFI(BS->set_watchdog_timer, 0, 0, 0, NULL);
    print("micros loader\n");
    check_cpu();
    EFI_LOADED_IMAGE *li;
    if (EFI(BS->handle_protocol, image, &g_li, (void **)&li)) die("no loaded-image protocol");

    /* the kernel: its PT_LOAD segments into one run of pages */
    const Ehdr *eh = (const Ehdr *)kernel_elf;
    if ((size_t)(kernel_elf_end - kernel_elf) < sizeof *eh || eh->ident[0] != 0x7f || eh->ident[1] != 'E' || eh->ident[2] != 'L' ||
        eh->ident[3] != 'F' || eh->ident[4] != 2 || eh->machine != 62 || eh->phentsize != sizeof(Phdr))
        die("the kernel is not an x86-64 ELF");
    const Phdr *ph = (const Phdr *)(kernel_elf + eh->phoff);
    uint64_t lo = ~0ull, hi = 0;
    for (int i = 0; i < eh->phnum; i++) {
        if (ph[i].type != PT_LOAD) continue;
        if (DOWN(ph[i].vaddr, PAGE) < lo) lo = DOWN(ph[i].vaddr, PAGE);
        if (UP(ph[i].vaddr + ph[i].memsz, PAGE) > hi) hi = UP(ph[i].vaddr + ph[i].memsz, PAGE);
    }
    if (lo != KERNEL_BASE || hi <= lo) die("the kernel is not linked at KERNEL_BASE");
    uint64_t ksize = hi - lo, kphys = alloc_pages(ksize / PAGE, 0);
    for (int i = 0; i < eh->phnum; i++)
        if (ph[i].type == PT_LOAD) memcpy((void *)(kphys + ph[i].vaddr - lo), kernel_elf + ph[i].offset, ph[i].filesz);

    /* the direct map: all of RAM, and the first 4 GiB whatever is there (the local APIC, firmware tables) */
    get_map();
    uint64_t top = 4 * GiB;
    for (uint64_t off = 0; off + desc_size <= mmap_size; off += desc_size) {
        EFI_MEMORY_DESCRIPTOR *d = (EFI_MEMORY_DESCRIPTOR *)((uint8_t *)mmap + off);
        uint32_t t = mem_type(d->type);
        if (t != MEM_RESERVED && t != MEM_MMIO && d->phys + d->npages * PAGE > top) top = d->phys + d->npages * PAGE;
    }
    top = UP(top, GiB);
    if (top > KVA_BASE - DMAP_BASE) die("more memory than the direct map holds");
    pml4 = (uint64_t *)alloc_pages(1, 0xffffffff);
    map(DMAP_BASE, 0, top, PTE_P | PTE_W | PTE_G | PTE_NX, has_1g ? 2 : 1);
    for (int i = 0; i < eh->phnum; i++) {
        if (ph[i].type != PT_LOAD) continue;
        uint64_t va = DOWN(ph[i].vaddr, PAGE);
        map(va, kphys + va - lo, UP(ph[i].vaddr + ph[i].memsz, PAGE) - va,
            PTE_P | PTE_G | (ph[i].flags & PF_W ? PTE_W : 0) | (ph[i].flags & PF_X ? 0 : PTE_NX), 0);
    }
    /* this image at its own address, executable: where we still are when CR3 changes. The kernel drops it. */
    uint64_t self = DOWN((uint64_t)li->image_base, PAGE);
    map(self, self, UP((uint64_t)li->image_base + li->image_size, PAGE) - self, PTE_P | PTE_W, 0);

    BootInfo *bi = (BootInfo *)alloc_pages(1, 0);
    uint64_t maxmem = mmap_cap / (desc_size ? desc_size : sizeof *mmap) + 64;
    *bi = (BootInfo){.magic = BOOT_MAGIC, .version = BOOT_VERSION, .dmap_size = top, .kernel_phys = kphys, .kernel_size = ksize,
                     .efi_systab = (uint64_t)st};
    bi->mem = alloc_pages(UP(maxmem * sizeof(BootMem), PAGE) / PAGE, 0);
    for (uint64_t i = 0; i < st->ntables; i++) {
        if (guid_eq(&st->tables[i].guid, &g_acpi)) bi->rsdp = (uint64_t)st->tables[i].table;
        if (guid_eq(&st->tables[i].guid, &g_smbios)) bi->smbios = (uint64_t)st->tables[i].table;
    }
    bi->cmdline = read_cmdline(li);
    if ((bi->initrd_size = (uint64_t)(initrd_end - initrd))) { /* out of this image, whose memory the kernel takes as free */
        bi->initrd = alloc_pages(UP(bi->initrd_size, PAGE) / PAGE, 0);
        memcpy((void *)bi->initrd, initrd, bi->initrd_size);
    }
    EFI_GOP *gop;
    if (!EFI(BS->locate_protocol, &g_gop, NULL, (void **)&gop) && gop->mode && gop->mode->info &&
        (gop->mode->info->format == PixelBGRX || gop->mode->info->format == PixelRGBX)) {
        EFI_GOP_MODE_INFO *in = gop->mode->info;
        bi->fb_phys = gop->mode->fb_base, bi->fb_size = gop->mode->fb_size;
        bi->fb_width = in->width, bi->fb_height = in->height, bi->fb_pitch = in->pixels_per_line * 4;
        bi->fb_format = in->format == PixelBGRX ? FB_BGRX : FB_RGBX;
        uint64_t pa = DOWN(bi->fb_phys, FB_ALIGN);
        map(FB_BASE, pa, UP(bi->fb_phys + bi->fb_size, FB_ALIGN) - pa, PTE_P | PTE_W | PTE_G | PTE_NX | PTE_PWT, 1);
    }
    print("kernel at "), printx(kphys), print(", "), printx(ksize), print(" bytes; direct map "), printx(top), print("\n");

    get_map();
    if (EFI(BS->exit_boot_services, image, mmap_key)) {
        get_map();
        if (EFI(BS->exit_boot_services, image, mmap_key)) die("ExitBootServices failed");
    }
    __asm__ volatile("cli");
    convert_map(bi);
    uint32_t elo, ehi;
    __asm__ volatile("rdmsr" : "=a"(elo), "=d"(ehi) : "c"(0xc0000080)); /* EFER.NXE: our tables use NX */
    __asm__ volatile("wrmsr" : : "c"(0xc0000080), "a"(elo | 1 << 11), "d"(ehi));
    /* no stack from here: it is not mapped in the new tables */
    __asm__ volatile("mov %0, %%cr3\n\tjmp *%1" : : "r"(pml4), "r"(eh->entry), "D"(bi) : "memory");
    __builtin_unreachable();
}
