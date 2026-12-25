/* keyrings: add_key, request_key, keyctl: what is kept, who may see it, and when it goes. The same on Linux. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static int failed;
#define CHECK(x) ((x) ? (void)0 : (void)(printf("keyrings: FAILED %s (line %d, errno %d)\n", #x, __LINE__, errno), fflush(stdout), failed++))
#define FAILS(x, e) CHECK((errno = 0, (x) == -1 && errno == (e)))
enum { ID, JOIN, UPDATE, REVOKE, CHOWN, SETPERM, DESCRIBE, CLEAR, LINK, UNLINK, SEARCH, READ, SET_REQKEY = 14, SET_TIMEOUT, ASSUME, GET_SECURITY, TO_PARENT, INVALIDATE = 21, PERSISTENT, MOVE = 30, CAPABILITIES };
enum { THREAD = -1, PROCESS = -2, SESSION = -3, USER = -4, USER_SESSION = -5 };
enum { E_NOKEY = 126, E_EXPIRED = 127, E_REVOKED = 128, E_DQUOT = 122 };
static long add(const char *type, const char *what, const void *data, size_t n, long ring) { return syscall(248, type, what, data, n, ring); }
static long request(const char *type, const char *what, long ring) { return syscall(249, type, what, NULL, ring); }
static long ctl(long what, long a, long b, long c, long d) { return syscall(250, what, a, b, c, d); }
#define P(x) ((long)(x))
static int holds(long key, const char *is)
{
    char b[100] = "";
    const long n = ctl(READ, key, P(b), 99, 0);
    return n == (long)strlen(is) && !memcmp(b, is, (size_t)n);
}
static int has(long ring, long key) /* 1: that link is in it */
{
    int v[64], n = (int)ctl(READ, ring, P(v), sizeof v, 0) / 4, r = 0;
    for (int i = 0; i < n; i++) r += v[i] == (int)key;
    return n < 0 ? -1 : r;
}
static int child(int (*f)(long), long a)
{
    int st;
    pid_t p = fork();
    if (!p) _exit(f(a));
    return waitpid(p, &st, 0) == p && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
static int in_child(long key) { return holds(key, "two") && ctl(ID, PROCESS, 0, 0, 0) == -1 && errno == E_NOKEY ? 0 : 1; }
static int stranger(long key) /* another user, with a session of his own */
{
    const unsigned id = 4000 + (unsigned)getpid() % 50000; /* (several tests at once each have their own) */
    if (setgroups(0, NULL) || setresgid(id, id, id) || setresuid(id, id, id)) return 9;
    int bad = ctl(JOIN, 0, 0, 0, 0) <= 0;
    char b[100];
    bad += ctl(READ, key, P(b), 99, 0) != -1 || errno != EACCES;
    bad += ctl(DESCRIBE, key, P(b), 99, 0) != -1 || errno != EACCES;
    bad += ctl(SETPERM, key, 0x3f3f3f3f, 0, 0) != -1 || errno != EACCES;
    long mine = add("user", "of a stranger", "x", 1, SESSION), n = 0;
    bad += mine <= 0 || !holds(mine, "x");
    char what[20];
    for (; n < 300 && (snprintf(what, sizeof what, "key %ld", n), add("user", what, "x", 1, SESSION)) > 0; n++) {}
    bad += n < 150 || n > 200 || errno != E_DQUOT; /* he may not have any number of them */
    return bad;
}
static int gives(long k) { return ctl(JOIN, 0, 0, 0, 0) > 0 && add("user", "from below", "deep", 4, SESSION) > 0 && !ctl(TO_PARENT, 0, 0, 0, 0) ? 0 : (int)(k * 0) + 1; }
static void *other(void *a)
{
    const long k = add("user", "the thread's", "t", 1, THREAD);
    *(long *)a = k > 0 && holds(k, "t") && request("user", "the thread's", 0) == k ? k : 0;
    return NULL;
}
int main(int argc, char **argv)
{
    char b[300], big[300];
    long s, k, r, q;
    if (argc > 1) /* begun with exec: the session is the same, the process's ring is gone */
        return holds(atol(argv[1]), "two") && ctl(ID, PROCESS, 0, 0, 0) == -1 && errno == E_NOKEY ? 0 : 1;
    alarm(60);
    if ((s = ctl(JOIN, 0, 0, 0, 0)) == -1) return printf("keyrings: not here (errno %d)\n", errno), 1;
    CHECK(s > 0 && ctl(ID, SESSION, 0, 0, 0) == s && ctl(READ, s, 0, 0, 0) == 0);
    CHECK((k = add("user", "a key", "one", 3, SESSION)) > 0 && holds(k, "one") && has(s, k) == 1 && ctl(READ, k, 0, 0, 0) == 3 && (b[0] = 9, ctl(READ, k, P(b), 2, 0)) == 3 && b[0] == 9);
    CHECK(add("user", "a key", "two", 3, SESSION) == k && holds(k, "two") && has(s, k) == 1);
    CHECK(ctl(DESCRIBE, k, P(b), 300, 0) == (long)strlen(b) + 1 && strstr(b, "user;0;0;3f010000;a key") == b);
    CHECK(request("user", "a key", 0) == k && ctl(SEARCH, SESSION, P("user"), P("a key"), 0) == k);
    FAILS(request("user", "another", 0), E_NOKEY);
    FAILS(ctl(SEARCH, SESSION, P("keyring"), P("a key"), 0), E_NOKEY);
    FAILS(add("user", "", "x", 1, SESSION), EINVAL);
    FAILS(add("user", "empty", "", 0, SESSION), EINVAL);
    FAILS(add("of no kind", "x", "x", 1, SESSION), ENODEV);
    FAILS(add(".hidden", "x", "x", 1, SESSION), EPERM);
    FAILS(add("logon", "no colon", "x", 1, SESSION), EINVAL);
    FAILS(add("user", "x", "x", 1, k), ENOTDIR);
    FAILS(add("user", "x", (void *)8, 1, SESSION), EFAULT);
    FAILS(ctl(99, 0, 0, 0, 0), EOPNOTSUPP);
    CHECK((q = add("logon", "a:secret", "hush", 4, SESSION)) > 0);
    FAILS(ctl(READ, q, P(b), 99, 0), EOPNOTSUPP); /* nobody reads that */
    /* rings in rings */
    CHECK((r = add("keyring", "a ring", NULL, 0, SESSION)) > 0 && add("user", "in it", "deep", 4, r) > 0 && holds(request("user", "in it", 0), "deep"));
    FAILS(ctl(LINK, s, r, 0, 0), EDEADLK);
    CHECK(!ctl(LINK, k, r, 0, 0) && has(r, k) == 1 && !ctl(UNLINK, k, s, 0, 0) && has(s, k) == 0 && request("user", "a key", 0) == k);
    FAILS(ctl(UNLINK, k, s, 0, 0), ENOENT);
    CHECK(request("user", "a key", SESSION) == k && has(s, k) == 1);
    CHECK(!ctl(CLEAR, r, 0, 0, 0) && ctl(READ, r, 0, 0, 0) == 0 && has(s, k) == 1);
    CHECK(!ctl(MOVE, k, s, r, 0) && has(s, k) == 0 && has(r, k) == 1 && !ctl(MOVE, k, r, s, 1) && has(s, k) == 1);
    CHECK((q = add("user", "a key", "three", 5, r)) > 0 && q != k);
    FAILS(ctl(MOVE, k, s, r, 1), EEXIST);
    CHECK(!ctl(UPDATE, q, P("four"), 4, 0) && holds(q, "four"));
    /* who may */
    CHECK(!ctl(SETPERM, k, 0x3f3f0000, 0, 0) && !child(in_child, k) && !child(stranger, k));
    CHECK(!ctl(SETPERM, k, 0, 0, 0));
    FAILS(ctl(READ, k, P(b), 99, 0), EACCES);
    FAILS(ctl(LINK, k, r, 0, 0), EACCES);
    CHECK(!ctl(SETPERM, k, 0x3f010000, 0, 0) || errno == EACCES);
    k = add("user", "a key 2", "two", 3, SESSION);
    CHECK(k > 0 && !ctl(CHOWN, k, 77, 88, 0) && ctl(DESCRIBE, k, P(b), 300, 0) > 0 && strstr(b, "user;77;88;3f010000;") == b && ctl(CHOWN, k, 0, 0, 0) == 0);
    /* a thread's and a process's */
    long theirs = 0;
    pthread_t t;
    pthread_create(&t, NULL, other, &theirs), pthread_join(t, NULL);
    CHECK(theirs > 0 && request("user", "the thread's", 0) == -1 && errno == E_NOKEY);
    FAILS(ctl(ID, PROCESS, 0, 0, 0), E_NOKEY);
    CHECK((q = ctl(ID, PROCESS, 1, 0, 0)) > 0 && add("user", "mine", "m", 1, PROCESS) > 0 && ctl(ID, PROCESS, 0, 0, 0) == q && holds(request("user", "mine", 0), "m"));
    int st;
    char n[20];
    snprintf(n, sizeof n, "%ld", k);
    pid_t p = fork();
    if (!p) ctl(ID, PROCESS, 1, 0, 0), execl("/proc/self/exe", "keyrings", n, NULL), _exit(9);
    CHECK(waitpid(p, &st, 0) == p && !st);
    CHECK(getpid() == 1 /* (nobody gives that one anything) */ || (!child(gives, 1) && (usleep(1000), 1) && holds(request("user", "from below", 0), "deep") && ctl(ID, SESSION, 0, 0, 0) != s));
    /* a user's */
    CHECK((q = ctl(ID, USER, 0, 0, 0)) > 0 && ctl(DESCRIBE, q, P(b), 300, 0) > 0 && strstr(b, ";_uid.0") && ctl(ID, USER_SESSION, 0, 0, 0) > 0 && has(ctl(ID, USER_SESSION, 0, 0, 0), q) == 1);
    CHECK((q = ctl(PERSISTENT, -1, SESSION, 0, 0)) > 0 && ctl(DESCRIBE, q, P(b), 300, 0) > 0 && strstr(b, ";_persistent.0") && has(SESSION, q) == 1);
    /* by a name */
    CHECK((q = ctl(JOIN, P("a session of ours"), 0, 0, 0)) > 0 && ctl(JOIN, 0, 0, 0, 0) != q && ctl(DESCRIBE, SESSION, P(b), 300, 0) > 0 && strstr(b, "_ses") && ctl(READ, SESSION, 0, 0, 0) == 0);
    /* and their end */
    k = add("user", "short", "s", 1, SESSION);
    CHECK(k > 0 && !ctl(SET_TIMEOUT, k, 1, 0, 0) && holds(k, "s") && !usleep(1300000));
    FAILS(ctl(READ, k, P(b), 99, 0), E_EXPIRED);
    FAILS(ctl(SEARCH, SESSION, P("user"), P("short"), 0), E_EXPIRED);
    k = add("user", "gone", "g", 1, SESSION);
    CHECK(k > 0 && !ctl(REVOKE, k, 0, 0, 0));
    FAILS(ctl(READ, k, P(b), 99, 0), E_REVOKED);
    FAILS(ctl(SEARCH, SESSION, P("user"), P("gone"), 0), E_REVOKED);
    FAILS(request("user", "gone", 0), E_NOKEY);
    CHECK((q = add("user", "gone", "again", 5, SESSION)) > 0 && q != k && holds(q, "again") && !ctl(INVALIDATE, q, 0, 0, 0));
    CHECK(ctl(READ, q, P(b), 99, 0) == -1 && (errno == E_NOKEY || errno == E_REVOKED || errno == EACCES)); /* (it is not found, or found out of reach, while it goes) */
    unsigned char can[4] = {9, 9, 9, 9};
    CHECK(ctl(CAPABILITIES, P(can), 4, 0, 0) == 2 && (can[0] & 0xa1) == 0xa1 && !can[2] && !can[3]);
    k = add("user", "to be seen", "xyz", 3, SESSION);
    int f = open("/proc/keys", O_RDONLY), seen = 0;
    snprintf(big, sizeof big, "%08lx", k);
    static char all[1 << 16];
    long len = 0;
    for (long c; (c = read(f, all + len, sizeof all - 1 - (size_t)len)) > 0;) len += c;
    char *at = strstr(all, big);
    CHECK(at && sscanf(at, "%*s I--Q---%d", &seen) == 1 && seen == 1 && strstr(at, "perm 3f010000     0     0 user      to be seen: 3\n") && !close(f));
    if (!failed) printf("keyrings: ok\n");
    return failed != 0;
}
