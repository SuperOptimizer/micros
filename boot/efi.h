/* The part of UEFI 2.x the loader uses, written from the specification. The firmware's functions have the Microsoft x64
   calling convention and we are compiled for the System V one, so none is called directly: EFI(function, arguments). */
#ifndef EFI_H
#define EFI_H
#include <stddef.h>
#include <stdint.h>

typedef uint64_t EFI_STATUS;
typedef void *EFI_HANDLE;
typedef uint16_t CHAR16;

/* EFI() lets the compiler check a call against the prototype, then makes it through efi_call (head.S), every argument
   as 64 bits. One to five of them. */
EFI_STATUS efi_call(const void *f, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e);
#define EFI(f, ...) ((void)sizeof((f)(__VA_ARGS__)), EFI_5(f, __VA_ARGS__, 0, 0, 0, 0, 0))
#define EFI_5(f, a, b, c, d, e, ...) \
    efi_call((const void *)(f), (uint64_t)(a), (uint64_t)(b), (uint64_t)(c), (uint64_t)(d), (uint64_t)(e))
#define EFI_ERR(n)           (0x8000000000000000ull | (n))
#define EFI_LOAD_ERROR       EFI_ERR(1)
#define EFI_BUFFER_TOO_SMALL EFI_ERR(5)

typedef struct {
    uint32_t a;
    uint16_t b, c;
    uint8_t d[8];
} EFI_GUID;
#define GUID_GOP          {0x9042a9de, 0x23dc, 0x4a38, {0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a}}
#define GUID_LOADED_IMAGE {0x5b1b31a1, 0x9562, 0x11d2, {0x8e, 0x3f, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}}
#define GUID_ACPI20       {0x8868e871, 0xe4f1, 0x11d3, {0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81}}
#define GUID_SMBIOS3      {0xf2fd1544, 0x9794, 0x4a2c, {0x99, 0x2e, 0xe5, 0xbb, 0xcf, 0x20, 0xe3, 0x94}}
#define GUID_SIMPLE_FS    {0x964e5b22, 0x6459, 0x11d2, {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}}

typedef struct {
    uint64_t sig;
    uint32_t rev, hdr_size, crc, rsv;
} EFI_TABLE_HEADER;

enum { /* EFI_MEMORY_TYPE */
    EfiReservedMemoryType, EfiLoaderCode, EfiLoaderData, EfiBootServicesCode, EfiBootServicesData, EfiRuntimeServicesCode,
    EfiRuntimeServicesData, EfiConventionalMemory, EfiUnusableMemory, EfiACPIReclaimMemory, EfiACPIMemoryNVS,
    EfiMemoryMappedIO, EfiMemoryMappedIOPortSpace, EfiPalCode, EfiPersistentMemory, EfiUnacceptedMemoryType,
};
enum { AllocateAnyPages, AllocateMaxAddress, AllocateAddress };

typedef struct {
    uint32_t type, pad;
    uint64_t phys, virt, npages, attr;
} EFI_MEMORY_DESCRIPTOR; /* walk the map by the descriptor size the firmware reports, never by sizeof */

typedef struct EFI_TEXT_OUT {
    void *reset;
    EFI_STATUS (*output_string)(struct EFI_TEXT_OUT *, const CHAR16 *);
    void *test_string, *query_mode, *set_mode, *set_attribute, *clear_screen, *set_cursor, *enable_cursor, *mode;
} EFI_TEXT_OUT;

typedef struct {
    EFI_TABLE_HEADER hdr;
    void *raise_tpl, *restore_tpl;
    EFI_STATUS (*allocate_pages)(int how, int type, uint64_t npages, uint64_t *addr);
    EFI_STATUS (*free_pages)(uint64_t addr, uint64_t npages);
    EFI_STATUS (*get_memory_map)(uint64_t *size, EFI_MEMORY_DESCRIPTOR *map, uint64_t *key, uint64_t *desc_size, uint32_t *desc_ver);
    EFI_STATUS (*allocate_pool)(int type, uint64_t size, void **buf);
    EFI_STATUS (*free_pool)(void *buf);
    void *create_event, *set_timer, *wait_for_event, *signal_event, *close_event, *check_event;
    void *install_protocol, *reinstall_protocol, *uninstall_protocol;
    EFI_STATUS (*handle_protocol)(EFI_HANDLE, const EFI_GUID *, void **iface);
    void *rsv, *register_notify, *locate_handle, *locate_device_path, *install_config_table;
    void *load_image, *start_image;
    EFI_STATUS (*exit)(EFI_HANDLE image, EFI_STATUS status, uint64_t data_size, CHAR16 *data);
    void *unload_image;
    EFI_STATUS (*exit_boot_services)(EFI_HANDLE image, uint64_t map_key);
    void *get_next_monotonic_count;
    EFI_STATUS (*stall)(uint64_t microseconds);
    EFI_STATUS (*set_watchdog_timer)(uint64_t timeout, uint64_t code, uint64_t data_size, CHAR16 *data);
    void *connect_controller, *disconnect_controller;
    void *open_protocol, *close_protocol, *open_protocol_information;
    void *protocols_per_handle, *locate_handle_buffer;
    EFI_STATUS (*locate_protocol)(const EFI_GUID *, void *registration, void **iface);
    void *install_multiple, *uninstall_multiple;
    void *calculate_crc32, *copy_mem, *set_mem, *create_event_ex;
} EFI_BOOT_SERVICES;

typedef struct {
    EFI_GUID guid;
    void *table;
} EFI_CONFIGURATION_TABLE;

typedef struct {
    EFI_TABLE_HEADER hdr;
    CHAR16 *vendor;
    uint32_t revision;
    EFI_HANDLE con_in_handle;
    void *con_in;
    EFI_HANDLE con_out_handle;
    EFI_TEXT_OUT *con_out;
    EFI_HANDLE stderr_handle;
    void *std_err;
    void *runtime;
    EFI_BOOT_SERVICES *boot;
    uint64_t ntables;
    EFI_CONFIGURATION_TABLE *tables;
} EFI_SYSTEM_TABLE;

typedef struct {
    uint32_t revision;
    EFI_HANDLE parent;
    EFI_SYSTEM_TABLE *systab;
    EFI_HANDLE device;
    void *file_path, *rsv;
    uint32_t load_options_size;
    void *load_options;
    void *image_base;
    uint64_t image_size;
    int code_type, data_type;
    void *unload;
} EFI_LOADED_IMAGE;

/* files on the volume the image was loaded from */
typedef struct EFI_FILE {
    uint64_t revision;
    EFI_STATUS (*open)(struct EFI_FILE *, struct EFI_FILE **out, const CHAR16 *name, uint64_t mode, uint64_t attrs);
    EFI_STATUS (*close)(struct EFI_FILE *);
    void *delete;
    EFI_STATUS (*read)(struct EFI_FILE *, uint64_t *size, void *buf);
} EFI_FILE; /* its first members: all that is used */
typedef struct EFI_SIMPLE_FS {
    uint64_t revision;
    EFI_STATUS (*open_volume)(struct EFI_SIMPLE_FS *, EFI_FILE **root);
} EFI_SIMPLE_FS;
#define EFI_FILE_MODE_READ 1

enum { PixelRGBX, PixelBGRX, PixelBitMask, PixelBltOnly };
typedef struct {
    uint32_t version, width, height, format;
    uint32_t mask[4];
    uint32_t pixels_per_line;
} EFI_GOP_MODE_INFO;
typedef struct {
    uint32_t max_mode, mode;
    EFI_GOP_MODE_INFO *info;
    uint64_t info_size;
    uint64_t fb_base, fb_size;
} EFI_GOP_MODE;
typedef struct {
    void *query_mode, *set_mode, *blt;
    EFI_GOP_MODE *mode;
} EFI_GOP;

#endif
