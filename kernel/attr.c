/* Attributes with names (setfattr), access lists (setfacl) among them, and the powers of a program (setcap). A file in memory has them as long as it is there; on a
   volume they are in its log (mfs.h) or, on an ext4, where Linux has them (ext4.c).

   The names begin with whom they are for: user.* is for whoever may read or write the file, trusted.* for root alone, security.* is read by all and written
   by root. system.posix_acl_access and ..._default are the access lists, in the form that programs give them in: that of setxattr(2) is kept,
   and is looked at as it is when somebody asks. The mode says what a list says, too: its middle three bits are the list's mask, so who asks for
   less than the mode gives to all need not look, unless there is a list.

   An attribute never changes: who sets it anew puts another in its place. So whoever reads one takes a reference, and looks at it in peace. */
#include "fs.h"

#define ACCESS  "system.posix_acl_access"
#define DEFAULT "system.posix_acl_default"
#define POWERS  "security.capability"
enum { VALUE_MOST = 65536, ALL_MOST = 1 << 20, RECORD_MOST = 65000 };
enum { CREATE = 1, REPLACE = 2 };
enum { USER_OBJ = 1, USER = 2, GROUP_OBJ = 4, GROUP = 8, MASK = 16, OTHER = 32 };
typedef struct {
    uint16_t tag, perm;
    uint32_t id;
} Ace;

static Spin lock;      /* every file's list of them */
static Mutex changing; /* one change at a time; after `tree`, before a volume's lock */

static const uint8_t *value(const Attr *a) { return (const uint8_t *)a->name + a->len + 1; }
void attr_put(Attr *a)
{
    if (a && atomic_fetch_sub(&a->refs, 1) == 1) kfree(a);
}
static Attr **slot(Node *n, const char *name, size_t len)
{
    Attr **a = &n->attrs;
    while (*a && ((*a)->len != len || memcmp((*a)->name, name, len))) a = &(*a)->next;
    return a;
}
static Attr *get(const Node *n, const char *name) /* with a reference */
{
    if (!n->attrs) return nullptr;
    uint64_t f = spin_lock(&lock);
    Attr *a = *slot((Node *)(uintptr_t)n, name, strlen(name));
    if (a) atomic_fetch_add(&a->refs, 1);
    spin_unlock(&lock, f);
    return a;
}
static Attr *attr_new(const char *name, size_t len, const void *v, size_t size)
{
    Attr *a = kmalloc(sizeof *a + len + 1 + size);
    if (!a) return nullptr;
    a->next = nullptr, a->refs = 1, a->size = (uint32_t)size, a->len = (uint8_t)len;
    memcpy(a->name, name, len), a->name[len] = 0;
    if (size) memcpy(a->name + len + 1, v, size);
    return a;
}
static void swap(Node *n, const char *name, size_t len, Attr *a /* or null: it is gone */)
{
    uint64_t f = spin_lock(&lock);
    Attr **at = slot(n, name, len), *was = *at;
    if (a) a->next = was ? was->next : nullptr, *at = a;
    else if (was) *at = was->next;
    if (len == sizeof ACCESS - 1 && !memcmp(name, ACCESS, len)) n->listed = a;
    spin_unlock(&lock, f);
    attr_put(was);
}
bool attr_load(Node *n, const char *name, size_t len, const void *v, size_t size) /* as a disk has it; size ~0: it is gone */
{
    Attr *a = size == ~0ul ? nullptr : attr_new(name, len, v, size);
    if (!a && size != ~0ul) return false;
    return swap(n, name, len, a), true;
}
void attrs_free(Node *n)
{
    for (Attr *a = n->attrs, *next; a; a = next) next = a->next, attr_put(a);
}
static long put(Node *n, const char *name, const void *v, size_t size, bool gone) /* (changing) for good */
{
    size_t len = strlen(name), all = size + len;
    Attr *a = nullptr;
    if (!gone) {
        for (const Attr *o = n->attrs; o; o = o->next) all += o->len + o->size; /* (nobody else changes it) */
        if (all > ALL_MOST || (n->vol && !vol_attr_fits(n, name, v, size)) || (n->vol && size > RECORD_MOST)) return -ENOSPC;
        if (!(a = attr_new(name, len, v, size))) return -ENOMEM;
    } else if (!*slot(n, name, len))
        return 0;
    if (n->vol) mutex_lock(&n->vol->lock), log_attr(n, name, len, v, gone ? ~0ul : size), mutex_unlock(&n->vol->lock);
    swap(n, name, len, a);
    return 0;
}
static void told(Node *n)
{
    if (n->vol) mutex_lock(&n->vol->lock), log_inode(n), mutex_unlock(&n->vol->lock);
}

/* ---- access lists ---- */

static uint32_t aces(const void *v, size_t size, Ace **a)
{
    *a = (Ace *)((uint8_t *)(uintptr_t)v + 4);
    return (uint32_t)((size - 4) / sizeof(Ace));
}
static bool sound(void *v, size_t size) /* and what need not be said is said as Linux says it */
{
    Ace *a;
    if (size < 4 || (size - 4) % sizeof(Ace) || *(uint32_t *)v != 2) return false;
    uint32_t n = aces(v, size, &a), want = USER_OBJ;
    bool named = false;
    for (uint32_t i = 0; i < n; i++) {
        uint16_t t = a[i].tag;
        if (a[i].perm & ~7) return false;
        if (t == USER || t == GROUP) {
            if (want != (t == USER ? USER : GROUP) || a[i].id == ~0u) return false;
            named = true;
            continue;
        }
        a[i].id = ~0u;
        if (t == USER_OBJ && want == USER_OBJ) want = USER;
        else if (t == GROUP_OBJ && want == USER) want = GROUP;
        else if (t == MASK && want == GROUP) want = OTHER;
        else if (t == OTHER && (want == OTHER || (want == GROUP && !named))) want = 0;
        else return false;
    }
    return !want;
}
static bool named(uint8_t *v, size_t size, const UserNs *u, bool in) /* the users and groups in it: from what they are called in u to how the kernel knows them, or back */
{
    if (size < 4) return true;
    Ace *a;
    uint32_t n = aces(v, size, &a);
    for (uint32_t i = 0; i < n; i++) {
        if (a[i].tag != USER && a[i].tag != GROUP) continue;
        a[i].id = in ? id_in(u, a[i].tag == GROUP, a[i].id) : id_out(u, a[i].tag == GROUP, a[i].id);
        if (in && a[i].id == ~0u) return false;
    }
    return true;
}
/* The parts of a list that the mode's nine bits say: its owner's, its mask's or if there is none its group's, the others'. */
static void three(Ace *a, uint32_t n, Ace *at[3])
{
    at[0] = at[1] = at[2] = nullptr;
    for (uint32_t i = 0; i < n; i++) {
        if (a[i].tag == USER_OBJ) at[0] = &a[i];
        if (a[i].tag == GROUP_OBJ || a[i].tag == MASK) at[1] = &a[i];
        if (a[i].tag == OTHER) at[2] = &a[i];
    }
}
static uint32_t mode_of(Ace *a, uint32_t n)
{
    Ace *t[3];
    three(a, n, t);
    return (uint32_t)(t[0]->perm << 6 | t[1]->perm << 3 | t[2]->perm);
}
/* What a file's list says to the running thread, who is not its owner: 0 or -EACCES. */
long acl_may(const Node *n, uint32_t gid, uint32_t want)
{
    Attr *l = get(n, ACCESS);
    if (!l) return ((n->mode >> (in_group(gid) ? 3 : 0)) & want) == want ? 0 : -EACCES;
    Ace *a;
    uint32_t c = aces(value(l), l->size, &a), mask = 7, uid = my_uid(), perm = 0;
    bool found = false;
    for (uint32_t i = 0; i < c; i++)
        if (a[i].tag == MASK) mask = a[i].perm;
    for (uint32_t i = 0; i < c && !found; i++)
        if (a[i].tag == USER && a[i].id == uid) perm = a[i].perm & mask, found = true;
    if (!found)
        for (uint32_t i = 0; i < c && (perm & want) != want; i++) /* any one of the groups that gives all of it */
            if ((a[i].tag == GROUP_OBJ && in_group(gid)) || (a[i].tag == GROUP && in_group(a[i].id))) perm = a[i].perm & mask, found = true;
    if (!found)
        for (uint32_t i = 0; i < c; i++)
            if (a[i].tag == OTHER) perm = a[i].perm;
    attr_put(l);
    return (perm & want) == want ? 0 : -EACCES;
}
void acl_chmod(Node *n) /* its mode has changed: so does the list */
{
    if (!n->listed) return;
    mutex_lock(&changing);
    Attr *l = get(n, ACCESS), *c = l ? attr_new(l->name, l->len, value(l), l->size) : nullptr;
    if (c) {
        Ace *a, *t[3];
        uint32_t k = aces(value(c), c->size, &a);
        three(a, k, t);
        t[0]->perm = n->mode >> 6 & 7, t[1]->perm = n->mode >> 3 & 7, t[2]->perm = n->mode & 7;
        put(n, ACCESS, value(c), c->size, false);
    }
    attr_put(l), attr_put(c);
    mutex_unlock(&changing);
}
/* The mode of what is made in a directory: the umask counts, or if the directory says what new files get, that does instead. *access, *def: lists it is to have, or null. */
uint32_t acl_new(const Node *dir, uint32_t mode, uint32_t umask, Attr **access, Attr **def)
{
    *access = *def = nullptr;
    if ((mode & S_IFMT) == S_IFLNK) return mode;
    Attr *d = get(dir, DEFAULT), *l = d ? attr_new(ACCESS, sizeof ACCESS - 1, value(d), d->size) : nullptr;
    if (!l) return attr_put(d), mode & ~umask;
    Ace *a, *t[3];
    uint32_t n = aces(value(l), l->size, &a);
    three(a, n, t);
    t[0]->perm &= mode >> 6 & 7, t[1]->perm &= mode >> 3 & 7, t[2]->perm &= mode & 7;
    mode = (mode & ~0777u) | mode_of(a, n);
    if (n > 3) *access = l;
    else attr_put(l);
    if ((mode & S_IFMT) == S_IFDIR) *def = d;
    else attr_put(d);
    return mode;
}
bool acl_give(Node *n, Attr *access, Attr *def) /* those are its own; the references are taken */
{
    mutex_lock(&changing);
    bool ok = (!access || !put(n, ACCESS, value(access), access->size, false)) && (!def || !put(n, DEFAULT, value(def), def->size, false));
    mutex_unlock(&changing);
    attr_put(access), attr_put(def);
    return ok;
}
static long set_list(Node *n, bool def, uint8_t *v, size_t size) /* (changing) */
{
    if (TYPE(n) == S_IFLNK) return -EOPNOTSUPP;
    if (size && size < 4) return -EINVAL;
    if (size && *(uint32_t *)v != 2) return -EOPNOTSUPP;
    if (!node_mine(n)) return -EPERM;
    Ace *a;
    bool none = size <= 4;
    if (def && TYPE(n) != S_IFDIR) return none ? 0 : -EACCES;
    if (!none && !sound(v, size)) return -EINVAL;
    if (none || def) return put(n, def ? DEFAULT : ACCESS, v, size, none);
    uint32_t c = aces(v, size, &a), mode = mode_of(a, c);
    long r = put(n, ACCESS, v, size, c == 3); /* (the mode says all of it) */
    if (r) return r;
    n->mode = (n->mode & ~0777u) | mode;
    if (!in_group(n->gid) && !can_over(n, CAP_FSETID)) n->mode &= ~02000u;
    return 0;
}

/* ---- the powers of a program ---- */

static bool owns(const UserNs *u, uint32_t root) /* that user is the root of u, or of one above it */
{
    while (u && id_out(u, 0, root)) u = u->ns.user;
    return u;
}
bool attr_powers(const Node *n, const UserNs *u, Powers *w) /* false: it has none that count for who is in u */
{
    Attr *a = get(n, POWERS);
    if (!a) return false;
    const uint32_t *v = (const uint32_t *)value(a);
    uint32_t d[6] = {0};
    size_t size = MIN(a->size, sizeof d);
    memcpy(d, v, size), attr_put(a);
    uint32_t kind = d[0] >> 24;
    if (!((kind == 1 && size == 12) || (kind == 2 && size == 20) || (kind == 3 && size == 24 && owns(u, d[5])))) return false; /* (the third: for a namespace whose root is somebody else) */
    w->perm = (d[1] | (uint64_t)(kind > 1 ? d[3] : 0) << 32) & ALL_CAPS, w->inh = (d[2] | (uint64_t)(kind > 1 ? d[4] : 0) << 32) & ALL_CAPS, w->eff = d[0] & 1;
    return true;
}
void attr_powers_off(Node *n) /* it is about to be another program, or another's */
{
    mutex_lock(&changing);
    if (*slot(n, POWERS, sizeof POWERS - 1)) put(n, POWERS, nullptr, 0, true), told(n);
    mutex_unlock(&changing);
}

/* ---- the calls ---- */

static bool starts(const char *s, const char *with) { return !strncmp(s, with, strlen(with)); }
static bool none_here(const Node *n) { return n->made && !(n->made >= CG_DIR && n->made <= CG_KILL); }
static long may(const Node *n, const char *name, bool write)
{
    if (starts(name, "trusted.")) return can(CAP_SYS_ADMIN) ? 0 : write ? -EPERM : -ENODATA;
    if (starts(name, "security.")) return !write || (strcmp(name, POWERS) ? can(CAP_SYS_ADMIN) : can_over(n, CAP_SETFCAP)) ? 0 : -EPERM;
    if (TYPE(n) != S_IFREG && TYPE(n) != S_IFDIR) return write ? -EPERM : -ENODATA;
    if (write && TYPE(n) == S_IFDIR && (n->mode & 01000) && !node_mine(n)) return -EPERM;
    return node_may(n, write ? 2 : 4);
}
static long name_in(char name[NAME_MAX + 1], uint64_t uname) /* and whether anybody here knows such */
{
    long r = copy_str(name, uname, NAME_MAX + 1);
    if (r < 0) return r == -ENAMETOOLONG ? -ERANGE : r;
    return !name[0] ? -ERANGE : 0;
}
static long known(const Node *n, const char *name, bool *list)
{
    *list = !strcmp(name, ACCESS) || !strcmp(name, DEFAULT);
    if (none_here(n) || (*list && n->made)) return -EOPNOTSUPP;
    if (*list) return 0;
    for (int i = 0; i < 3; i++) {
        const char *w = ((const char *[]){"user.", "trusted.", "security."})[i];
        if (starts(name, w)) return name[strlen(w)] ? 0 : -EINVAL;
    }
    return -EOPNOTSUPP;
}
long attr_set(Node *n, uint64_t uname, uint64_t uvalue, uint64_t size, uint64_t flags)
{
    char name[NAME_MAX + 1];
    bool list;
    if (flags & ~(uint64_t)(CREATE | REPLACE)) return -EINVAL;
    long r = name_in(name, uname);
    if (r) return r;
    if (size > VALUE_MOST) return -E2BIG;
    uint8_t *v = kmalloc(MAX(size, 24));
    if (!v) return -ENOMEM;
    if (size && copy_in(v, uvalue, size)) r = -EFAULT;
    if (!r) r = known(n, name, &list);
    mutex_lock(&changing);
    if (!r && !list) r = may(n, name, true);
    if (!r && !strcmp(name, POWERS) && !((size == 20 && v[3] == 2) || (size == 24 && v[3] == 3))) r = -EINVAL;
    const UserNs *u = user_here();
    if (!r && !strcmp(name, POWERS) && u != &user0) { /* they are his namespace's: it says whose root that is */
        uint32_t *w = (uint32_t *)v;
        w[5] = id_in(u, 0, size == 24 ? w[5] : 0), w[0] = (w[0] & 0xffffff) | 3u << 24, size = 24;
        if (w[5] == ~0u) r = -EINVAL;
    }
    if (!r && list && u != &user0 && !named(v, size, u, true)) r = -EINVAL;
    if (!r && flags) {
        bool is = *slot(n, name, strlen(name));
        r = is && (flags & CREATE) ? -EEXIST : !is && (flags & REPLACE) ? -ENODATA : 0;
    }
    if (!r) r = list ? set_list(n, !strcmp(name, DEFAULT), v, size) : put(n, name, v, size, false);
    if (!r) told(n);
    mutex_unlock(&changing);
    kfree(v);
    return r;
}
long attr_remove(Node *n, uint64_t uname)
{
    char name[NAME_MAX + 1];
    bool list;
    long r = name_in(name, uname);
    if (r || (r = known(n, name, &list))) return r;
    mutex_lock(&changing);
    if (!list) r = may(n, name, true);
    if (!r && !list && !*slot(n, name, strlen(name))) r = -ENODATA;
    if (!r) r = list ? set_list(n, !strcmp(name, DEFAULT), nullptr, 0) : put(n, name, nullptr, 0, true);
    if (!r) told(n);
    mutex_unlock(&changing);
    return r;
}
long attr_read(Node *n, uint64_t uname, uint64_t uvalue, uint64_t size)
{
    char name[NAME_MAX + 1];
    bool list;
    long r = name_in(name, uname);
    if (r || (r = known(n, name, &list)) || (!list && (r = may(n, name, false)))) return r;
    if (list && TYPE(n) == S_IFLNK) return -EOPNOTSUPP;
    Attr *a = get(n, name);
    const UserNs *u = user_here();
    if (!a) return -ENODATA;
    if (u != &user0 && (list || !strcmp(name, POWERS))) { /* the ids in it as they are there */
        Attr *c = attr_new(a->name, a->len, value(a), a->size);
        attr_put(a);
        if (!(a = c)) return -ENOMEM;
        uint32_t *w = (uint32_t *)(uintptr_t)value(a);
        if (list) named((uint8_t *)w, a->size, u, false);
        else if (a->size == 24 && w[0] >> 24 == 3) {
            if ((w[5] = id_out(u, 0, w[5])) == ~0u) return attr_put(a), -EOVERFLOW;
            if (!w[5]) w[0] = (w[0] & 0xffffff) | 2u << 24, a->size = 20;
        }
    }
    r = !size ? (long)a->size : size < a->size ? -ERANGE : copy_out(uvalue, value(a), a->size) ? -EFAULT : (long)a->size;
    attr_put(a);
    return r;
}
long attr_list(Node *n, uint64_t ubuf, uint64_t size)
{
    if (none_here(n) || !n->attrs) return 0;
    bool root = can(CAP_SYS_ADMIN);
    size_t at = 0;
    long r = 0;
    mutex_lock(&changing);
    for (const Attr *a = n->attrs; a && !r; a = a->next) {
        if (!root && starts(a->name, "trusted.")) continue;
        if (size && at + a->len + 1 > size) r = -ERANGE;
        else if (size && copy_out(ubuf + at, a->name, a->len + 1u)) r = -EFAULT;
        at += a->len + 1u;
    }
    mutex_unlock(&changing);
    return r ? r : at > VALUE_MOST ? -E2BIG : (long)at;
}
