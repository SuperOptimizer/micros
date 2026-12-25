/* What dm.c knows of crypt.c. */
#ifndef DM_H
#define DM_H
typedef struct Crypt Crypt;
bool crypt_can(void); /* the processor has the instructions for it */
Crypt *crypt_new(const char **text, long *err);
long crypt_more(Crypt *c, const char *options);
void crypt_free(Crypt *c); /* or null */
bool crypt_discards(const Crypt *c);
uint32_t crypt_sector(const Crypt *c);
size_t crypt_text(const Crypt *c, char *to, size_t cap, bool after);
void crypt_run(const Crypt *c, uint64_t at, const uint8_t *from, uint8_t *to, size_t n, bool in);
#endif
