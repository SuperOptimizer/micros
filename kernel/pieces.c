/* Datagrams that come in pieces (IP fragments, RFC 791 and 8200), put together again. Whoever sends one that was too long for the way sends all of
   its pieces at once, and they come in any order, some twice, some never. What is there of one waits for the rest for so long and no longer, and all that
   wait together have so much memory and no more: then the oldest goes. Two pieces that say different things about one place are somebody's trick: the datagram
   is lost (RFC 5722). */
#include "k.h"

enum { WHOLE = 65535, HEAD = 128, MOST = 4 << 20 };
typedef struct Part {
    struct Part *next;
    uint32_t off, n;
    uint8_t data[];
} Part;
typedef struct Whole {
    struct Whole *next; /* the newest first */
    const NetNs *net;
    Ip src, dst;
    uint32_t id, head /* so long is what is before it; 0: its first piece is still to come */, have, total /* 0: not known yet */, size;
    uint8_t proto;
    uint64_t until;
    Part *parts; /* by place */
    uint8_t first[HEAD];
} Whole;
static Spin lock;
static Whole *all;
static uint32_t held;
static WaitQ some;

static void drop(Whole **at) /* lock held */
{
    Whole *w = *at;
    *at = w->next, held -= w->size;
    for (Part *p = w->parts, *n; p; p = n) n = p->next, kfree(p);
    kfree(w);
}
static void reaper(void *)
{
    for (;;) {
        uint64_t f = spin_lock(&lock);
        while (!all) wq_sleep(&some, &lock);
        uint64_t now = now_ns(), next = ~0ull;
        for (Whole **w = &all; *w;)
            if ((*w)->until <= now) drop(w);
            else next = MIN(next, (*w)->until), w = &(*w)->next;
        if (all) wq_wait(&some, &lock, next, 0);
        spin_unlock(&lock, f);
    }
}
void pieces_init(void) { thread_spawn(reaper, nullptr, "pieces", -1); }

uint8_t *pieces_add(Ip src, Ip dst, uint32_t id, uint8_t proto, const uint8_t *head, size_t hn, const uint8_t *data, size_t off, size_t n, bool more, size_t *len)
{
    if (!n || (more && (n & 7)) || off + n > WHOLE || hn > HEAD) return nullptr;
    Part *new = kmalloc(sizeof *new + n);
    if (!new) return nullptr;
    *new = (Part){nullptr, (uint32_t)off, (uint32_t)n}, memcpy(new->data, data, n);
    uint8_t *r = nullptr;
    uint64_t f = spin_lock(&lock);
    Whole **at = &all, *w;
    while ((w = *at) && !(w->id == id && w->net == net_now() && w->proto == proto && w->src == src && w->dst == dst)) at = &w->next;
    if (!w && (w = kzalloc(sizeof *w))) {
        *w = (Whole){.next = all, .net = net_now(), .src = src, .dst = dst, .id = id, .size = sizeof *w, .proto = proto, .until = now_ns() + (is4(src) ? 30 : 60) * 1000000000ull};
        held += w->size;
        if (!all) wq_wake(&some, 1);
        all = w, at = &all;
    }
    if (!w) goto out;
    Part **p = &w->parts;
    while (*p && (*p)->off + (*p)->n <= off) p = &(*p)->next;
    if (*p && (*p)->off == off && (*p)->n == n && !memcmp((*p)->data, data, n)) goto out; /* once more */
    const uint32_t end = (uint32_t)(off + n);
    if ((*p && (*p)->off < end) || (w->total && (end > w->total || (!more && end != w->total)))) {
        drop(at);
        goto out;
    }
    if (!more) {
        for (Part *q = w->parts; q; q = q->next)
            if (q->off + q->n > end) {
                drop(at);
                goto out;
            }
        w->total = end;
    }
    if (!off) memcpy(w->first, head, hn), w->head = (uint32_t)hn;
    const uint32_t cost = (uint32_t)(sizeof *new + n);
    new->next = *p, *p = new, new = nullptr;
    w->have += (uint32_t)n, w->size += cost, held += cost;
    if (w->total && w->have == w->total && w->head) {
        if ((r = kmalloc(w->head + w->total))) {
            memcpy(r, w->first, w->head), *len = w->head + w->total;
            for (const Part *q = w->parts; q; q = q->next) memcpy(r + w->head + q->off, q->data, q->n);
        }
        drop(at);
    }
    while (held > MOST) {
        for (at = &all; (*at)->next;) at = &(*at)->next;
        drop(at);
    }
out:
    spin_unlock(&lock, f);
    kfree(new);
    return r;
}
