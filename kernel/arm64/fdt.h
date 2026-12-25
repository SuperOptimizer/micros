/* The device tree, as the boot loader hands it over (fdt.c): nodes are offsets into it, -1 none. */
bool fdt_open(const void *blob); /* false: that is none */
uint32_t fdt_size(void);
int fdt_find(const char *compatible, int after /* -1: from the start */);
int fdt_node(const char *path);
int fdt_child(int node, int after /* -1: the first */);
const char *fdt_name(int node);
int fdt_handle(uint32_t phandle); /* the node that others call that */
const void *fdt_prop(int node, const char *name, uint32_t *len); /* or null */
uint32_t fdt_u32(int node, const char *name, uint32_t otherwise);
bool fdt_reg(int node, uint32_t i, uint64_t *base, uint64_t *size); /* as the processor sees it, through the buses above */
bool fdt_reserved(uint32_t i, uint64_t *base, uint64_t *size);      /* the list in the header */
static inline uint32_t fdt_be32(const void *p) { uint32_t v; memcpy(&v, p, 4); return __builtin_bswap32(v); }
