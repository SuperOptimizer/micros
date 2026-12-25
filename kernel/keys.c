/* Keys (add_key, request_key, keyctl): secrets that a program leaves with the kernel, for others of its session or its user's: Kerberos tickets, pass phrases. A keyring
   is a key whose contents are links to others. A thread, a process, a session and a user have one each, made when they are first asked for; what can be reached by
   those that a program has is its own ("possessed"), and it may do with that what the key's first byte of permissions says.
   Nobody is asked for a key that is not there: request_key only finds. */
#include "fs.h"

enum { ENOKEY = 126, EKEYEXPIRED = 127, EKEYREVOKED = 128, EDQUOT = 122 };
enum { VIEW = 1, READ = 2, WRITE = 4, SEARCH = 8, LINK = 16, SETATTR = 32, EVERY = 63 };
enum { THREAD = -1, PROCESS = -2, SESSION = -3, USER = -4, USER_SESSION = -5, DEEP = 6, MOST = 32767 };
#define PERM(own, user) ((uint32_t)(own) << 24 | (uint32_t)(user) << 16)
typedef struct User {
    struct User *next;
    uint32_t uid;
    uint32_t n, bytes; /* what counts */
    Secret *ring, *session, *lasting;
} User;
struct Secret {
    Secret *next; /* in `all` */
    int refs;
    int serial;
    enum { KEY_USER, KEY_LOGON, KEY_RING } type;
    uint32_t uid, gid, perm, len; /* bytes; of a ring: links */
    uint64_t until, dead; /* when it expires; since when it has been of no use */
    bool revoked;
    User *pays;
    char *what; /* it is called */
    union {
        uint8_t *data;
        Secret **in;
    };
};
static const char *const types[] = {"user", "logon", "keyring"};
static Mutex lock; /* all of it */
static Secret *all;
static User *users;

/* ---- what there is ---- */

static User *user_of(uint32_t uid)
{
    User *u = users;
    while (u && u->uid != uid) u = u->next;
    if (!u && (u = kzalloc(sizeof *u))) u->uid = uid, u->next = users, users = u;
    return u;
}
static uint32_t cost(const Secret *k) { return (uint32_t)strlen(k->what) + 1 + (k->type == KEY_RING ? 8 * k->len : k->len); }
static void drop(Secret *k)
{
    if (!k || --k->refs) return;
    Secret **at = &all;
    while (*at != k) at = &(*at)->next;
    *at = k->next;
    k->pays->n--, k->pays->bytes -= cost(k);
    for (uint32_t i = 0; k->type == KEY_RING && i < k->len; i++) drop(k->in[i]);
    if (k->type != KEY_RING && k->data) memset(k->data, 0, k->len);
    kfree(k->data), kfree(k->what), kfree(k);
}
static Secret *held(Secret *k) { return k->refs++, k; }
static Secret *key_new(int type, const char *what, uint32_t uid, uint32_t gid, uint32_t perm, long *err) /* with a reference */
{
    User *u = user_of(uid);
    Secret *k = u ? kzalloc(sizeof *k) : nullptr;
    const size_t n = strlen(what) + 1;
    *err = -ENOMEM;
    if (!k || !(k->what = kmalloc(n))) return kfree(k), nullptr;
    memcpy(k->what, what, n);
    if (uid && (u->n >= 200 || u->bytes + n > 20000)) return kfree(k->what), kfree(k), *err = -EDQUOT, nullptr;
    k->refs = 1, k->type = (typeof(k->type))type, k->uid = uid, k->gid = gid, k->perm = perm, k->pays = u, u->n++, u->bytes += (uint32_t)n;
    for (const Secret *o = k; o;) { /* a number that no other has */
        k->serial = (int)(rand64() & 0x7fffffff);
        for (o = k->serial < 3 ? k : all; o && o != k && o->serial != k->serial;) o = o->next;
    }
    k->next = all, all = k;
    return *err = 0, k;
}
static long fill(Secret *k, uint8_t *data /* taken */, uint32_t len)
{
    if (k->uid && k->pays->bytes - k->len + len > 20000) return kfree(data), -EDQUOT;
    if (k->data) memset(k->data, 0, k->len), kfree(k->data);
    return k->pays->bytes += len - k->len, k->data = data, k->len = len, 0;
}
static Secret *in_ring(const Secret *ring, int type, const char *what)
{
    for (uint32_t i = 0; i < ring->len; i++)
        if ((int)ring->in[i]->type == type && !strcmp(ring->in[i]->what, what)) return ring->in[i];
    return nullptr;
}
static bool unlink(Secret *ring, const Secret *k)
{
    uint32_t i = 0;
    while (i < ring->len && ring->in[i] != k) i++;
    if (i == ring->len) return false;
    Secret *was = ring->in[i];
    memmove(&ring->in[i], &ring->in[i + 1], (--ring->len - i) * sizeof *ring->in);
    ring->pays->bytes -= 8;
    return drop(was), true;
}
static bool within(const Secret *ring, const Secret *k, int deep) /* k is somewhere in it, or it itself */
{
    if (ring == k) return true;
    for (uint32_t i = 0; ring->type == KEY_RING && i < ring->len; i++)
        if (deep >= DEEP || within(ring->in[i], k, deep + 1)) return true;
    return false;
}
static long link(Secret *ring, Secret *k) /* in place of another of that name, if there is one */
{
    if (ring->type != KEY_RING) return -ENOTDIR;
    if (k->type == KEY_RING && within(k, ring, 0)) return -EDEADLK;
    for (uint32_t i = 0; i < ring->len; i++)
        if (ring->in[i] == k) return 0;
    Secret *was = in_ring(ring, k->type, k->what);
    if (ring->uid && ring->pays->bytes + 8 > 20000) return -EDQUOT;
    Secret **a = kmalloc((ring->len + 1) * sizeof *a);
    if (!a) return -ENOMEM;
    if (ring->len) memcpy(a, ring->in, ring->len * sizeof *a);
    kfree(ring->in), ring->in = a, a[ring->len++] = held(k), ring->pays->bytes += 8;
    if (was) unlink(ring, was);
    return 0;
}
static long state(Secret *k)
{
    if (k->until && now_ns() >= k->until && !k->dead) k->dead = k->until;
    return k->revoked ? -EKEYREVOKED : k->dead ? -EKEYEXPIRED : 0;
}
static void tidy(void) /* what has been of no use for five minutes goes */
{
    for (Secret *r = all; r; r = r->next)
        for (uint32_t i = 0; r->type == KEY_RING && i < r->len; i++)
            if (state(r->in[i]) && now_ns() - r->in[i]->dead > 300000000000) {
                unlink(r, r->in[i]);
                r = all, i = ~0u; /* (others may have gone with it) */
            }
}

/* ---- who may ---- */

static bool may(const Secret *k, bool mine, uint32_t want)
{
    const Cred *c = &this_thread()->proc->cred;
    uint32_t p = k->uid == c->fsuid ? k->perm >> 16 : k->perm >> 8 & 63 && in_group(k->gid) ? k->perm >> 8 : k->perm;
    if (mine) p |= k->perm >> 24;
    return (p & want) == want;
}
static Secret *search(Secret *ring, bool mine, int type, const char *what, const Secret *that /* or what is called so */, int deep, long *err)
{
    if (state(ring) || !may(ring, mine, SEARCH)) return nullptr;
    for (uint32_t i = 0; i < ring->len; i++) {
        Secret *k = ring->in[i];
        if (that ? k != that : (int)k->type != type || strcmp(k->what, what)) continue;
        if (that) return k;
        const long r = !may(k, mine, SEARCH) ? -EACCES : state(k);
        if (!r) return k;
        *err = r;
    }
    for (uint32_t i = 0; deep < DEEP && i < ring->len; i++) {
        Secret *k = ring->in[i]->type == KEY_RING ? search(ring->in[i], mine, type, what, that, deep + 1, err) : nullptr;
        if (k) return k;
    }
    return nullptr;
}
static Secret *user_ring(uint32_t uid, bool session, long *err) /* without a reference */
{
    User *u = user_of(uid);
    char name[32];
    *err = -ENOMEM;
    if (!u) return nullptr;
    if (!u->ring) {
        ksnprintf(name, sizeof name, "_uid.%u", uid_said(uid));
        if (!(u->ring = key_new(KEY_RING, name, uid, 65534, PERM(EVERY & ~SETATTR, EVERY), err))) return nullptr;
    }
    if (session && !u->session) {
        ksnprintf(name, sizeof name, "_uid_ses.%u", uid_said(uid));
        if (!(u->session = key_new(KEY_RING, name, uid, 65534, PERM(EVERY & ~SETATTR, EVERY), err)) || (*err = link(u->session, u->ring))) return nullptr;
    }
    return *err = 0, session ? u->session : u->ring;
}
static Secret *of_session(Proc *p) /* the ring that its session has, or its user has for all those without one */
{
    long err;
    return p->session ? p->session : user_ring(p->cred.uid, true, &err);
}
static Secret *reach(Thread *t, int type, const char *what, const Secret *that, long *err) /* by the rings that it has */
{
    Secret *const rings[] = {t->keyring, t->proc->keyring, of_session(t->proc)};
    *err = -ENOKEY;
    for (unsigned i = 0; i < countof(rings); i++) {
        if (rings[i] && rings[i] == that) return rings[i];
        Secret *k = rings[i] ? search(rings[i], true, type, what, that, 0, err) : nullptr;
        if (k) return k;
    }
    return nullptr;
}
static Secret *ring_new(const char *name, uint32_t perm, long *err)
{
    const Cred *c = &this_thread()->proc->cred;
    return key_new(KEY_RING, name, c->uid, c->gid, perm, err);
}
/* A key by its number, or by what it is to the caller: without a reference; or null, and why. make: a ring of ours that is not there yet is made */
static Secret *find(int id, uint32_t want, bool make, bool *mine, long *err)
{
    Thread *t = this_thread();
    Proc *p = t->proc;
    Secret *k = nullptr, **at = id == THREAD ? &t->keyring : id == PROCESS ? &p->keyring : nullptr;
    *mine = true;
    if (at) {
        if (!*at && !make) return *err = -ENOKEY, nullptr;
        if (!*at && !(*at = ring_new(id == THREAD ? "_tid" : "_pid", PERM(EVERY, VIEW), err))) return nullptr;
        k = *at;
    } else if (id == SESSION) {
        if (!p->session && make && !(p->session = ring_new("_ses", PERM(EVERY, VIEW | READ), err))) return nullptr;
        k = of_session(p);
    } else if (id == USER || id == USER_SESSION) {
        if (!(k = user_ring(p->cred.uid, id == USER_SESSION, err))) return nullptr;
        *mine = reach(t, 0, nullptr, k, err);
    } else if (id > 0) {
        for (k = all; k && k->serial != id;) k = k->next;
        if (!k) return *err = -ENOKEY, nullptr;
        *mine = reach(t, 0, nullptr, k, err);
    } else return *err = id == -7 ? -ENOKEY : -EINVAL, nullptr;
    if (!k) return *err = -ENOMEM, nullptr;
    if (!(want & 1 << 8) && (*err = state(k))) return nullptr;
    return *err = 0, may(k, *mine, want & 63) ? k : (*err = -EACCES, nullptr);
}

/* ---- calls ---- */

static long type_in(uint64_t u, char t[32])
{
    const long r = copy_str(t, u, 32);
    return r < 0 ? (r == -EFAULT ? r : -EINVAL) : !r ? -EINVAL : t[0] == '.' ? -EPERM : 0;
}
static int type_of(const char *t)
{
    for (int i = 0; i < (int)countof(types); i++)
        if (!strcmp(types[i], t)) return i;
    return -1;
}
static long what_in(uint64_t u, char **d) /* to be freed */
{
    if (!(*d = kmalloc(PAGE))) return -ENOMEM;
    const long r = copy_str(*d, u, PAGE);
    return r < 0 ? (r == -EFAULT ? r : -EINVAL) : 0;
}
static long add(uint64_t utype, uint64_t uwhat, uint64_t udata, uint64_t len, int to)
{
    char type[32], *what = nullptr;
    uint8_t *data = nullptr;
    long r = len > MiB - 1 ? -EINVAL : type_in(utype, type);
    if (!r && uwhat) r = what_in(uwhat, &what);
    if (!r && len && !(data = kmalloc(len))) r = -ENOMEM;
    if (!r && len && copy_in(data, udata, len)) r = -EFAULT;
    const int kind = r ? 0 : type_of(type);
    bool mine;
    mutex_lock(&lock);
    tidy();
    Secret *ring = r ? nullptr : find(to, WRITE, true, &mine, &r), *k = nullptr;
    if (r) {}
    else if (ring->type != KEY_RING) r = -ENOTDIR;
    else if (kind < 0) r = -ENODEV;
    else if (!what || !what[0]) r = -EINVAL;
    else if (kind == KEY_RING ? len != 0 || what[0] == '.' : !len || len > MOST) r = kind == KEY_RING && !len ? -EPERM : -EINVAL;
    else if (kind == KEY_LOGON) {
        const char *c = what;
        while (*c && *c != ':') c++;
        if (!*c || c == what || !c[1]) r = -EINVAL;
    }
    if (!r && kind != KEY_RING && (k = in_ring(ring, kind, what)) && !state(k)) { /* it gets other contents */
        if (!may(k, mine, WRITE)) r = -EACCES;
        else if (!(r = fill(k, data, (uint32_t)len))) r = k->serial;
        data = nullptr;
    } else if (!r) {
        const Cred *c = &this_thread()->proc->cred;
        if ((k = key_new(kind, what, c->fsuid, c->fsgid, PERM(kind == KEY_LOGON ? EVERY & ~READ : EVERY, VIEW), &r))) {
            if (kind != KEY_RING) r = fill(k, data, (uint32_t)len), data = nullptr;
            if (!r) r = link(ring, k);
            if (!r) r = k->serial;
            drop(k);
        }
    }
    mutex_unlock(&lock);
    if (data) memset(data, 0, len), kfree(data);
    return kfree(what), r;
}
static long seek(int from /* 0: all that it has */, uint64_t utype, uint64_t uwhat, int to)
{
    char type[32], *what;
    bool mine = true, dmine;
    long r = type_in(utype, type);
    if (r) return r;
    if ((r = what_in(uwhat, &what))) return kfree(what), r;
    const int kind = type_of(type);
    mutex_lock(&lock);
    Secret *ring = from ? find(from, SEARCH, false, &mine, &r) : nullptr, *dest = !r && to ? find(to, WRITE, true, &dmine, &r) : nullptr, *k = nullptr;
    if (!r && ((ring && ring->type != KEY_RING) || (dest && dest->type != KEY_RING))) r = -ENOTDIR;
    if (!r && kind < 0) r = -ENOKEY;
    if (!r) {
        long why = -ENOKEY;
        k = ring ? search(ring, mine, kind, what, nullptr, 0, &why) : reach(this_thread(), kind, what, nullptr, &why);
        if (!k) r = ring ? why : -ENOKEY;
        else if (dest) r = may(k, mine, LINK) ? link(dest, k) : -EACCES;
        if (!r) r = k->serial;
    }
    mutex_unlock(&lock);
    return kfree(what), r;
}
static long join(uint64_t uname)
{
    char *name = nullptr;
    long r = uname ? what_in(uname, &name) : 0;
    Proc *p = this_thread()->proc;
    if (r || (name && name[0] == '.')) return kfree(name), r ? r : -EPERM;
    mutex_lock(&lock);
    Secret *k = nullptr;
    for (Secret *o = name ? all : nullptr; o && !k; o = o->next)
        if (o->type == KEY_RING && !strcmp(o->what, name) && o->uid == p->cred.uid && !state(o) && may(o, false, SEARCH)) k = held(o);
    if (!k) k = ring_new(name ? name : "_ses", PERM(EVERY, VIEW | READ | (name ? LINK : 0)), &r);
    if (k) drop(p->session), p->session = k, r = k->serial;
    mutex_unlock(&lock);
    return kfree(name), r;
}
static long read_out(Secret *k, uint64_t buf, uint64_t cap) /* (lock) */
{
    if (k->type == KEY_LOGON) return -EOPNOTSUPP;
    const uint32_t each = k->type == KEY_RING ? 4 : 1;
    if (!buf || cap < (uint64_t)k->len * each) return k->len * each;
    for (uint32_t i = 0; k->type == KEY_RING && i < k->len; i++)
        if (copy_out(buf + 4 * i, &k->in[i]->serial, 4)) return -EFAULT;
    return k->type != KEY_RING && k->len && copy_out(buf, k->data, k->len) ? -EFAULT : k->len * each;
}
static long describe(Secret *k, uint64_t buf, uint64_t cap)
{
    const size_t n = strlen(k->what) + 64;
    char *t = kmalloc(n);
    if (!t) return -ENOMEM;
    long r = ksnprintf(t, n, "%s;%d;%d;%08x;%s", types[k->type], (int)uid_said(k->uid), (int)gid_said(k->gid), k->perm, k->what) + 1;
    if (buf && cap >= (uint64_t)r && copy_out(buf, t, (uint64_t)r)) r = -EFAULT;
    return kfree(t), r;
}
static void end(Secret *k, bool now) /* nobody is to have it any more; now: nor see that there was one */
{
    held(k);
    if (!k->dead) k->dead = now_ns();
    k->revoked = true;
    if (k->type == KEY_RING)
        while (k->len) unlink(k, k->in[0]);
    else if (k->data) memset(k->data, 0, k->len);
    for (Secret *r = now ? all : nullptr; r; r = r->next)
        if (r->type == KEY_RING) unlink(r, k);
    drop(k);
}
static long lasting(int uid, int to) /* a user's, that stays for days after he has gone */
{
    Proc *p = this_thread()->proc;
    long r = 0;
    bool mine;
    char name[32];
    const uint32_t id = uid == -1 ? p->cred.uid : id_in(user_here(), 0, (uint32_t)uid);
    if (id == ~0u) return -EINVAL;
    if (id != p->cred.uid && id != p->cred.euid && !can_here(CAP_SETUID)) return -EPERM;
    Secret *dest = find(to, WRITE, true, &mine, &r);
    User *u = r ? nullptr : user_of(id);
    if (!r && dest->type != KEY_RING) r = -ENOTDIR;
    if (!r && u->lasting && state(u->lasting)) drop(u->lasting), u->lasting = nullptr;
    if (!r && !u->lasting) ksnprintf(name, sizeof name, "_persistent.%u", uid_said(id)), u->lasting = key_new(KEY_RING, name, id, 65534, PERM(EVERY, VIEW | READ), &r);
    if (!r && !(r = link(dest, u->lasting))) u->lasting->until = now_ns() + 259200000000000, r = u->lasting->serial;
    return r;
}
static long to_parent(void) /* (lock) its session is the parent's as well */
{
    Thread *t = this_thread();
    Proc *p = t->proc;
    if (!p->session) return -ENOKEY;
    Secret *was = nullptr;
    const long r = proc_parent_session(p, p->session, &was);
    if (!r) held(p->session), drop(was);
    return r;
}
static long control(int what, const uint64_t a[4])
{
    enum { ID, JOIN, UPDATE, REVOKE, CHOWN, SETPERM, DESCRIBE, CLEAR, LINK_, UNLINK, SEARCH_, READ_, SET_REQKEY = 14, SET_TIMEOUT, ASSUME, GET_SECURITY, TO_PARENT, INVALIDATE = 21, PERSISTENT, MOVE = 30, CAPABILITIES };
    Thread *t = this_thread();
    long r = 0;
    bool mine, mine2;
    Secret *k = nullptr, *o;
    uint8_t *data = nullptr;
    const int id = (int)a[0];
    if (what == JOIN) return join(a[0]);
    if (what == SEARCH_) return id ? seek(id, a[1], a[2], (int)a[3]) : -EINVAL;
    if (what == UPDATE) {
        if (a[2] > PAGE) return -EINVAL;
        if (a[2] && !(data = kmalloc(a[2]))) return -ENOMEM;
        if (a[2] && copy_in(data, a[1], a[2])) return kfree(data), -EFAULT;
    }
    if (what == CAPABILITIES) {
        const uint8_t can[2] = {1 | 2 | 0x20 | 0x80, 0};
        for (uint64_t i = 0; a[0] && i < a[1]; i++)
            if (copy_out(a[0] + i, i < 2 ? &can[i] : &(uint8_t){0}, 1)) return -EFAULT;
        return 2;
    }
    mutex_lock(&lock);
    switch (what) {
    case ID: r = (k = find(id, SEARCH, a[1], &mine, &r)) ? k->serial : r; break;
    case UPDATE:
        if (!(k = find(id, WRITE, false, &mine, &r))) break;
        if (k->type == KEY_RING) r = -EOPNOTSUPP;
        else if (!a[2] || a[2] > MOST) r = -EINVAL;
        else r = fill(k, data, (uint32_t)a[2]), data = nullptr;
        break;
    case REVOKE:
        if (!(k = find(id, WRITE, false, &mine, &r)) && r == -EACCES) k = find(id, SETATTR, false, &mine, &r);
        if (k) end(k, false);
        break;
    case INVALIDATE:
        if ((k = find(id, SEARCH, false, &mine, &r))) end(k, true);
        break;
    case CHOWN: {
        if (!(k = find(id, SETATTR | 1 << 8, false, &mine, &r))) break;
        const uint32_t uid = (int)a[1] == -1 ? ~0u : id_in(user_here(), 0, (uint32_t)a[1]), gid = (int)a[2] == -1 ? ~0u : id_in(user_here(), 1, (uint32_t)a[2]);
        if (((int)a[1] != -1 && uid == ~0u) || ((int)a[2] != -1 && gid == ~0u)) r = -EINVAL;
        else if (!can(CAP_SYS_ADMIN) && ((uid != ~0u && uid != k->uid) || (gid != ~0u && gid != k->gid && !in_group(gid)))) r = -EACCES;
        else {
            User *u = uid != ~0u && uid != k->uid ? user_of(uid) : nullptr;
            const uint32_t c = cost(k);
            if (u && uid && (u->n >= 200 || u->bytes + c > 20000)) r = -EDQUOT;
            else if (u) k->pays->n--, k->pays->bytes -= c, k->pays = u, u->n++, u->bytes += c, k->uid = uid;
            if (!r && gid != ~0u) k->gid = gid;
        }
        break;
    }
    case SETPERM:
        if (a[1] & ~0x3f3f3f3ful) r = -EINVAL;
        else if (!(k = find(id, SETATTR | 1 << 8, false, &mine, &r))) {}
        else if (!can(CAP_SYS_ADMIN) && k->uid != t->proc->cred.fsuid) r = -EACCES;
        else k->perm = (uint32_t)a[1];
        break;
    case DESCRIBE: r = (k = find(id, VIEW | 1 << 8, false, &mine, &r)) ? describe(k, a[1], a[2]) : r; break;
    case GET_SECURITY: r = !(k = find(id, VIEW | 1 << 8, false, &mine, &r)) ? r : a[1] && a[2] && copy_out(a[1], "", 1) ? -EFAULT : 1; break;
    case CLEAR:
        if (!(k = find(id, WRITE, true, &mine, &r))) break;
        if (k->type != KEY_RING) r = -ENOTDIR;
        while (!r && k->len) unlink(k, k->in[0]);
        break;
    case LINK_:
        if ((o = find((int)a[1], WRITE, true, &mine, &r)) && (k = find(id, LINK, true, &mine2, &r))) r = link(o, k);
        break;
    case UNLINK:
        if ((o = find((int)a[1], WRITE, false, &mine, &r)) && (k = find(id, 1 << 8, false, &mine2, &r))) r = o->type != KEY_RING ? -ENOTDIR : unlink(o, k) ? 0 : -ENOENT;
        break;
    case MOVE: { /* key, from, to, flags: 1, not in place of another */
        Secret *to;
        if (a[3] & ~1ul) r = -EINVAL;
        else if ((k = find(id, LINK, true, &mine2, &r)) && (o = find((int)a[1], WRITE, false, &mine, &r)) && (to = find((int)a[2], WRITE, true, &mine, &r))) {
            uint32_t i = 0;
            if (o->type != KEY_RING || to->type != KEY_RING) r = -ENOTDIR;
            while (!r && i < o->len && o->in[i] != k) i++;
            if (!r && i == o->len) r = -ENOENT;
            if (!r && o != to && a[3] && in_ring(to, k->type, k->what)) r = -EEXIST;
            if (!r && o != to && !(r = link(to, k))) unlink(o, k);
        }
        break;
    }
    case READ_:
        if (!(k = find(id, 0, false, &mine, &r))) {}
        else if (!may(k, mine, READ) && !(mine && may(k, false, 0) && reach(t, 0, nullptr, k, &r) && may(k, true, SEARCH))) r = -EACCES;
        else r = read_out(k, a[1], a[2]);
        break;
    case SET_REQKEY: r = id < -1 || id > 7 ? -EINVAL : 0; break; /* (where request_key puts what is made for it: nothing is) */
    case SET_TIMEOUT:
        if ((k = find(id, SETATTR, true, &mine, &r))) k->until = (uint32_t)a[1] ? now_ns() + (uint64_t)(uint32_t)a[1] * 1000000000 : 0;
        break;
    case ASSUME: r = id < 0 ? -EINVAL : id ? -ENOKEY : 0; break;
    case TO_PARENT: r = to_parent(); break;
    case PERSISTENT: r = lasting(id, (int)a[1]); break;
    default: r = -EOPNOTSUPP;
    }
    mutex_unlock(&lock);
    if (data) memset(data, 0, a[2]), kfree(data);
    return r;
}
long keys_syscall(uint64_t nr, const uint64_t a[6])
{
    return nr == 248 ? add(a[0], a[1], a[2], a[3], (int)a[4]) : nr == 249 ? seek(0, a[0], a[1], (int)a[3]) : control((int)a[0], a + 1);
}

/* ---- who has some ---- */

void keys_fork(Proc *child, Proc *of) /* the session goes on */
{
    if (!of->session) return;
    mutex_lock(&lock);
    if (of->session) child->session = held(of->session);
    mutex_unlock(&lock);
}
void keys_gone(Secret **k) /* a thread, a process ends, or begins another program */
{
    if (!*k) return;
    mutex_lock(&lock);
    drop(*k), *k = nullptr;
    mutex_unlock(&lock);
}
void keys_text(Text *x) /* /proc/keys: those that the reader may see */
{
    long err;
    mutex_lock(&lock);
    for (Secret *k = all; k; k = k->next) {
        if (!may(k, reach(this_thread(), 0, nullptr, k, &err), VIEW)) continue;
        const uint64_t now = now_ns(), left = k->until > now ? (k->until - now) / 1000000000 : 0;
        char t[16] = "perm";
        state(k);
        if (k->until) k->dead ? (void)strlcpy(t, "expd", sizeof t) : (void)(left < 60 ? ksnprintf(t, 16, "%lus", left) : left < 3600 ? ksnprintf(t, 16, "%lum", left / 60) : left < 86400 ? ksnprintf(t, 16, "%luh", left / 3600) : ksnprintf(t, 16, "%lud", left / 86400));
        say(x, "%08x I%c%cQ--- %5d %4s %08x %5d %5d %-9s %s", (unsigned)k->serial, k->revoked ? 'R' : '-', k->dead ? 'D' : '-', k->refs, t, k->perm, (int)uid_said(k->uid), (int)gid_said(k->gid), types[k->type], k->what);
        if (k->type == KEY_RING && !k->len) say(x, ": empty\n");
        else if (k->type == KEY_LOGON) say(x, "\n");
        else say(x, ": %u\n", k->len);
    }
    mutex_unlock(&lock);
}
