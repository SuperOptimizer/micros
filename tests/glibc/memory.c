/* mremap: a mapping made shorter and longer, where it is and elsewhere, with small and large pages, and what is refused; and realloc,
   which uses it. Says "memory: ok" and exits with 0, or says what failed. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include "lacks.h"

static int failed;
#define CHECK(x) \
    do { \
        if (!(x)) printf("memory: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno), failed++; \
    } while (0)
#define P 4096ul
#define M (1ul << 20)
static char *map(void *at, size_t n, int prot, int flags)
{
    char *p = mmap(at, n, prot, MAP_PRIVATE | MAP_ANONYMOUS | flags, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
static void fill(char *p, size_t from, size_t to)
{
    for (size_t i = from; i < to; i += P) *(uint64_t *)(p + i) = i * 0x9e3779b97f4a7c15 + 1;
}
static int is(const char *p, size_t n, size_t phase) /* filled, from `phase` on */
{
    for (size_t i = 0; i < n; i += P)
        if (*(const uint64_t *)(p + i) != (i + phase) * 0x9e3779b97f4a7c15 + 1) return 0;
    return 1;
}
static int zero(const char *p, size_t n)
{
    for (size_t i = 0; i < n; i += 8)
        if (*(const uint64_t *)(p + i)) return 0;
    return 1;
}
static int gone(const char *p) /* touching it is fatal */
{
    int st;
    pid_t pid = fork();
    if (!pid) (void)*(const volatile char *)p, _exit(0);
    return waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV;
}

int main(void)
{
    enum { RW = PROT_READ | PROT_WRITE };
    /* room of our own, in which everything is where we say */
    char *room = map(NULL, 64 * M, PROT_NONE, MAP_NORESERVE), *big = (char *)(((uintptr_t)room + 2 * M - 1) & ~(2 * M - 1)), *a, *b;
    CHECK(room);

    /* in place: shorter, longer again (what comes back is new), and longer than there is room */
    CHECK((a = map(big, 8 * P, RW, MAP_FIXED)) == big && !munmap(big + 8 * P, 16 * P));
    fill(a, 0, 8 * P);
    CHECK(mremap(a, 8 * P, 3 * P, 0) == a && is(a, 3 * P, 0) && gone(a + 3 * P));
    CHECK(mremap(a, 3 * P, 10 * P, 0) == a && is(a, 3 * P, 0) && zero(a + 3 * P, 7 * P));
    CHECK(mremap(a, 10 * P, 10 * P, 0) == a);
    CHECK(mremap(a, 10 * P, 40 * P, 0) == MAP_FAILED && errno == ENOMEM && is(a, 3 * P, 0));
    fill(a, 0, 10 * P);
    CHECK((b = mremap(a, 10 * P, 40 * P, MREMAP_MAYMOVE)) != MAP_FAILED && b != a && is(b, 10 * P, 0) && zero(b + 10 * P, 30 * P) && gone(a) && gone(a + 9 * P));
    fill(b, 0, 40 * P);

    /* to a place of our choosing, over what is there; and a part of a mapping by itself */
    CHECK(map(big + 4 * M, 40 * P, RW, MAP_FIXED) && (big[4 * M] = 1));
    CHECK(mremap(b, 40 * P, 20 * P, MREMAP_MAYMOVE | MREMAP_FIXED, big + 4 * M) == big + 4 * M && is(big + 4 * M, 20 * P, 0) && gone(b) && gone(b + 30 * P));
    a = big + 4 * M;
    CHECK(mremap(a + 5 * P, 5 * P, 5 * P, MREMAP_MAYMOVE | MREMAP_FIXED, big) == big && is(big, 5 * P, 5 * P) && gone(a + 5 * P) && gone(a + 9 * P) &&
          is(a, 5 * P, 0) && is(a + 10 * P, 10 * P, 10 * P));

    /* large pages: to an address that they fit, to one that they do not, cut in the middle, and back */
    CHECK((a = map(big + 8 * M, 6 * M, RW, MAP_FIXED)));
    fill(a, 0, 6 * M);
    CHECK((b = mremap(a, 6 * M, 6 * M, MREMAP_MAYMOVE | MREMAP_FIXED, big + 16 * M)) == big + 16 * M && is(b, 6 * M, 0) && gone(a) && gone(a + 5 * M));
    CHECK((a = mremap(b, 6 * M, 6 * M, MREMAP_MAYMOVE | MREMAP_FIXED, big + 24 * M + 3 * P)) == big + 24 * M + 3 * P && is(a, 6 * M, 0) && gone(b + 3 * M));
    CHECK((b = mremap(a, 6 * M, 7 * M, MREMAP_MAYMOVE | MREMAP_FIXED, big + 32 * M)) == big + 32 * M && is(b, 6 * M, 0) && zero(b + 6 * M, M));
    CHECK((a = map(big + 40 * M, 4 * M, RW, MAP_FIXED)));
    fill(a, 0, 4 * M);
    CHECK((b = mremap(a + M, 2 * M, 2 * M, MREMAP_MAYMOVE | MREMAP_FIXED, big + 48 * M + P)) == big + 48 * M + P && is(b, 2 * M, M) && is(a, M, 0) &&
          is(a + 3 * M, M, 3 * M) && gone(a + M) && gone(a + 3 * M - P));

    /* what may not be written stays so, also where it grew; what fork copies is the moved one */
    CHECK((a = map(NULL, 2 * P, RW, 0)));
    fill(a, 0, 2 * P);
    CHECK(!mprotect(a, 2 * P, PROT_READ) && (a = mremap(a, 2 * P, 300 * P, MREMAP_MAYMOVE)) != MAP_FAILED && is(a, 2 * P, 0) && zero(a + 2 * P, 298 * P));
    int st;
    pid_t pid = fork();
    if (!pid) {
        if (is(a, 2 * P, 0)) a[200 * P] = 1;
        _exit(0);
    }
    CHECK(waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV && !munmap(a, 300 * P));

    /* refused */
    CHECK((a = map(NULL, 4 * P, RW, 0)));
    CHECK(mremap(a + 1, P, 2 * P, MREMAP_MAYMOVE) == MAP_FAILED && errno == EINVAL);
    CHECK(mremap(a, P, 0, MREMAP_MAYMOVE) == MAP_FAILED && errno == EINVAL);
    CHECK(mremap(a, P, P, MREMAP_FIXED, a + 2 * P) == MAP_FAILED && errno == EINVAL);
    CHECK(mremap(a, 2 * P, 2 * P, MREMAP_MAYMOVE | MREMAP_FIXED, a + P) == MAP_FAILED && errno == EINVAL);
    CHECK(mremap(big + 60 * M + 1, P, P, 0) == MAP_FAILED && errno == EINVAL);
    CHECK(!munmap(room, 64 * M) && mremap(big + 8 * M, P, 2 * P, MREMAP_MAYMOVE) == MAP_FAILED && errno == EFAULT);

    /* the C library's: a block that grows from a page to 48 MiB and shrinks again, with another beside it */
    size_t n = 64 * P;
    char *r = malloc(n), *other = malloc(n);
    CHECK(r && other);
    fill(r, 0, n), fill(other, 0, n);
    for (; n < 48 * M; n = n * 3 / 2 & ~(P - 1)) {
        size_t more = n * 3 / 2 & ~(P - 1);
        CHECK((r = realloc(r, more)) && is(r, n, 0));
        fill(r, n, more);
    }
    CHECK(is(r, n, 0) && (r = realloc(r, 40 * P)) && is(r, 40 * P, 0) && is(other, 64 * P, 0));
    free(r), free(other);

    if (!failed) printf("memory: ok\n");
    return failed ? 1 : 0;
}
