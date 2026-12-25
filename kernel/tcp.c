/* TCP: connections, as much of them as moves data reliably between two machines that both behave. A lock for each; a
   send and a receive buffer of a megabyte each; window scaling; a congestion window that grows and halves the usual
   way. Not here: timestamps, Nagle's algorithm, urgent data, keep-alive of our own.

   Locks, in the order they are taken: a connection's own; `door`, for everything between a listener and those who
   want in; `table`, for which connections there are and how they are found. Whoever finds one in the table counts
   himself in its refs, lets go of the table and then takes the connection's lock, by when it may be over. A program's
   data is copied without any lock: what is in a buffer stays where it is, and `reading` and `writing` keep a second
   reader or writer away meanwhile.

   Segments come in batches, all those that a card had when it interrupted. What can wait until the end of the batch
   does (settle): one acknowledgement for all of it, what that lets go, and waking whoever waits. After less than two
   segments the acknowledgement waits longer (40 ms) if this side has been answering what it is sent, for it can go
   with the next answer; a connection on which that once was for nothing does not try again, since somebody there may
   be holding back data until we acknowledge.

   Sequence numbers wrap: they are compared by the sign of their difference. A connection's send buffer holds what
   has been written and not yet acknowledged, starting at snd_una; SYN and FIN take a number each and no room.

   What arrives ahead of its turn is put where it belongs in the receive buffer, past the data that is ready, and
   `ahead` says which parts are there; acknowledgements that carry no data tell the other side (selective
   acknowledgement, RFC 2018). What the other side says it has of ours is in `sacked`. From that comes what is lost
   (RFC 6675, more or less): whatever has more than two segments' worth acknowledged above it, or the oldest segment
   once three acknowledgements said the same thing; after a silence, everything. Lost data goes again before anything
   new, once: if that is lost too, the clock finds out. How much may be on its way is counted without what is
   acknowledged and what is lost. With a side that does not do selective acknowledgement each repeated
   acknowledgement stands for one segment that arrived, and one hole is filled per round trip (RFC 6582). */
#include "k.h"

enum { CLOSED, LISTEN, SYN_SENT, SYN_RCVD, ESTABLISHED, FIN_WAIT_1, FIN_WAIT_2, CLOSE_WAIT, CLOSING, LAST_ACK, TIME_WAIT };
enum { FIN = 1, SYN = 2, RST = 4, PSH = 8, ACK = 16 };
#define BUF_ORDER 8
#define BUF       ((uint32_t)(PAGE << BUF_ORDER))
#define PART_ORDER 2
#define PART      ((uint32_t)(PAGE << PART_ORDER)) /* they come and go in parts of so much, */
#define ROOM      (BUF - PART)                     /* and so there is never more in one than this: what is behind the first byte's part is nobody's */
#define WSCALE    5 /* our window is told in units of 32 bytes */
#define MSS       1460
#define LT(a, b)  ((int32_t)((a) - (b)) < 0)
#define MS        1000000ull
#define RANGES    32
#define ROOMY(c)  ((c)->s_len <= (c)->smost - (c)->smost / 4) /* writing goes on when there is this much room again, and not for every crumb */
#define CHUNK     65536u                        /* copied to or from a program at a time, before the other side hears of it */
typedef struct {
    uint32_t a, b; /* from a up to but not including b */
} Range;
enum { STEADY, REPAIR, RESTART }; /* mode: nothing known to be lost; sending again what is; the same after a silence, from a small window */
struct Tcp {
    NetNs *net; bool keeps; /* its network; with a reference, as long as a program has the connection */
    Spin lock;
    atomic_int refs; /* the table's, and whoever is at work on it without being the process that has it */
    int state, err;
    bool orphan;  /* no process has it: it is freed when it is over */
    bool wr_shut; /* nothing more will be written: a FIN follows the data */
    bool hard; /* SO_LINGER, for no time: it ends with a reset */
    uint32_t smost, rmost;   /* how much of the buffers may be used: SO_SNDBUF, SO_RCVBUF */
    uint64_t patience[2];    /* how long a reader and a writer wait: SO_RCVTIMEO, SO_SNDTIMEO */
    bool alive;              /* SO_KEEPALIVE: whether the other side is still there is asked when nothing was heard */
    uint64_t idle, gap;      /* ... for so long, and then every so often */
    int asks, most;          /* how often it was; how often it may be */
    atomic_ulong alive_at;
    bool rd_shut; /* nothing more is waited for by a reader */
    bool fin_sent, rcv_fin; /* fin_sent: it has gone at least once, as the number before snd_nxt */
    bool sack;              /* both sides do selective acknowledgement */
    bool fin_ahead;         /* a FIN came ahead of its turn, which is fin_seq */
    Ip lip, rip;
    bool six, only; /* a socket of IPv6's, which can do IPv4, too, but if it is only for that */
    uint16_t lport, rport, mss;
    uint8_t snd_ws, rcv_ws;
    uint32_t snd_una, snd_nxt, snd_wnd, rcv_nxt, adv; /* adv: the window last told */
    uint32_t wnd_seq, fin_seq;                        /* wnd_seq: of the segment that snd_wnd came from */
    uint32_t cwnd, ssthresh;
    int mode, dups, tries;
    uint32_t lost, again, recover;      /* lost: what is not acknowledged before it is lost; again: and has gone again before this;
                                           recover: the mode ends when this is acknowledged */
    Range sacked[RANGES], ahead[RANGES]; /* apart from each other, the latest to change first */
    int nsacked, nahead;
    uint8_t *sbuf[BUF / PART], *rbuf[BUF / PART]; /* null: nothing is there */
    uint32_t s_head, s_len, r_head, r_len;
    uint64_t rto;
    atomic_ulong resend_at, probe_at, end_at, ack_at, held_at; /* times; 0: not set. The clock's thread looks at them without the lock */
    uint64_t timed_at, srtt, rttvar;           /* one segment's round trip being measured */
    uint32_t timed_seq;
    uint32_t owed, seg;     /* received and not acknowledged; the largest segment that came */
    bool asked, answers, hasty; /* asked: data came since we last sent any; answers: and we did send some then; hasty: acknowledge at once */
    bool readable, writable, news; /* to be told at the end of the batch: to a reader, a writer, everybody that polls */
    bool corked, more;      /* less than a segment is not to go yet: TCP_CORK, or MSG_MORE with what was written last */
    bool reading, writing;  /* a program's data is being copied */
    WaitQ rwait, wwait, cwait, turn;
    Tcp *parent, *first, *last, *after; /* a listener's connections that are ready, oldest first; `after`: the next of those. From here to `came` it is `door` that guards */
    int naccept, backlog, nchildren;
    uint32_t came, full; /* for poll's stamp: connections to accept, and how often there was no room for what was written */
    Tcp *next, **prev, *hnext; /* `table`: all there are; those with the same place in `found` */
    bool hashed;
    uint64_t ino; /* its file's number, and whose it is, for lists */
    uint32_t uid;
};
static Spin door, table;
static Tcp *conns, *found[256]; /* found: by both ends, or a listener by its port */
static Tcp *batch[MAX_CPUS];    /* the connection that each processor's last segment was for, to be settled; interrupts are off meanwhile */
static Spin tick_lock;
static WaitQ tick_wait;
static atomic_bool tick_idle; /* the clock's thread sleeps until there is a time to wait for, or is just looking whether there is one */
static atomic_ulong n_sent, n_again, n_silences, n_ahead;

static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8), p[1] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v) { put16(p, v >> 16), put16(p + 2, v); }

static uint64_t set(atomic_ulong *t) { return atomic_load_explicit(t, memory_order_relaxed); }
static void unset(atomic_ulong *t) { atomic_store_explicit(t, 0, memory_order_relaxed); }
static uint64_t until(uint64_t patience) { return patience ? now_ns() + patience : 0; }
static void timer(atomic_ulong *t, uint64_t when)
{
    atomic_store(t, when);
    if (!atomic_load(&tick_idle)) return; /* (it is set before the times are looked at: one of us sees the other) */
    uint64_t f = spin_lock(&tick_lock);
    if (atomic_exchange(&tick_idle, false)) wq_wake(&tick_wait, 1);
    spin_unlock(&tick_lock, f);
}

/* a..b joined to the n ranges at r and to whatever it touches there; false: no room, and nothing changed */
static bool range_add(Range *r, int *n, uint32_t a, uint32_t b)
{
    int k = 0;
    for (int i = 0; i < *n; i++)
        if (LT(r[i].b, a) || LT(b, r[i].a))
            r[k++] = r[i];
        else
            a = LT(r[i].a, a) ? r[i].a : a, b = LT(b, r[i].b) ? r[i].b : b;
    if (k == RANGES) return false;
    memmove(r + 1, r, (size_t)k * sizeof *r);
    r[0] = (Range){a, b}, *n = k + 1;
    return true;
}
static uint32_t range_within(const Range *r, int n, uint32_t a, uint32_t b) /* how much of a..b they cover */
{
    uint32_t sum = 0;
    for (int i = 0; i < n; i++) {
        uint32_t x = LT(r[i].a, a) ? a : r[i].a, y = LT(b, r[i].b) ? b : r[i].b;
        if (LT(x, y)) sum += y - x;
    }
    return sum;
}

/* One segment out, with no connection behind it needed: what a reset is. 0, or -1. */
static int emit(Ip lip, Ip rip, uint16_t lport, uint16_t rport, uint32_t seq, uint32_t ack, uint8_t flags, uint32_t wnd, const uint8_t *opt,
                size_t optlen, const Piece *data, int np, uint32_t mss, bool more)
{
    uint8_t h[60];
    size_t hl = 20 + optlen;
    put16(h, lport), put16(h + 2, rport), put32(h + 4, seq), put32(h + 8, ack);
    h[12] = (uint8_t)(hl / 4 << 4), h[13] = flags, put16(h + 14, MIN(wnd, 65535)), put16(h + 16, 0), put16(h + 18, 0);
    memcpy(h + 20, opt, optlen);
    return ip_send(lip, rip, h, hl, data, np, mss, more);
}
static uint32_t heads(Ip ip) { return is4(ip) ? 40 : 60; } /* IP's and TCP's own, before a segment's data */
static void reset(Ip lip, Ip rip, uint16_t lport, uint16_t rport, uint32_t seq, uint32_t ack, uint8_t flags)
{
    emit(lip, rip, lport, rport, seq, ack, flags, 0, nullptr, 0, nullptr, 0, MSS, false);
}
/* The buffers, which are rings: a place in one, how far it goes on from there in one piece, and room for n bytes from there on. */
static uint8_t *in(uint8_t *const *b, uint32_t at) { return b[at / PART] + at % PART; }
static uint32_t whole(uint32_t at, uint32_t n) { return MIN(n, PART - at % PART); }
static bool have(uint8_t **b, uint32_t at, uint32_t n) /* false: there is no memory for it */
{
    for (uint32_t k; n; at = (at + k) % BUF, n -= k) {
        k = whole(at, n);
        uint64_t pa = b[at / PART] ? 0 : page_alloc(PART_ORDER);
        if (pa) b[at / PART] = P2V(pa);
        if (!b[at / PART]) return false;
    }
    return true;
}
static uint32_t past(uint8_t **b, uint32_t at, uint32_t n) /* the first n bytes are done with: where it begins now. Parts that it has left are given back */
{
    for (uint32_t k; n; n -= k) {
        k = whole(at, n);
        if (at % PART + k == PART) page_free(V2P(b[at / PART]), PART_ORDER), b[at / PART] = nullptr;
        at = (at + k) % BUF;
    }
    return at;
}
/* A segment of a connection, or, with more data than one takes, several that the card makes of it: its flags, and n bytes of the send buffer from `off` past snd_una. -1: it could not go. more: others follow, and ip_push(). */
static int segment(Tcp *c, uint32_t seq, uint8_t flags, uint32_t off, uint32_t n, bool more)
{
    uint8_t opt[40];
    size_t ol = 0;
    uint32_t free = c->rmost > c->r_len ? c->rmost - c->r_len : 0, at = (c->s_head + off) % BUF;
    Piece data[NET_PIECES];
    int np = 0;
    for (uint32_t done = 0, k; done < n; done += k, at = (at + k) % BUF) k = whole(at, n - done), data[np++] = (Piece){in(c->sbuf, at), k};
    bool syn = flags & SYN;
    if (syn) { /* what we can do; in answer to a SYN, only what that one offered */
        uint32_t most = MIN(MSS, net_mtu(c->rip) - heads(c->rip));
        memcpy(opt, (uint8_t[]){2, 4, (uint8_t)(most >> 8), (uint8_t)most}, 4), ol = 4;
        if (c->sack) memcpy(opt + ol, (uint8_t[]){1, 1, 4, 2}, 4), ol += 4;
        if (c->rcv_ws) memcpy(opt + ol, (uint8_t[]){1, 3, 3, WSCALE}, 4), ol += 4;
    } else if (!n && c->sack && c->nahead) { /* what is here ahead of its turn, the latest first */
        int k = MIN(c->nahead, 4);
        opt[0] = opt[1] = 1, opt[2] = 5, opt[3] = (uint8_t)(2 + 8 * k), ol = 4;
        for (int i = 0; i < k; i++, ol += 8) put32(opt + ol, c->ahead[i].a), put32(opt + ol + 4, c->ahead[i].b);
    }
    if (emit(c->lip, c->rip, c->lport, c->rport, seq, c->rcv_nxt, flags, syn ? free : free >> c->rcv_ws, opt, ol, data, np, c->mss, more)) /* (a SYN's window is in bytes) */
        return -1;
    c->adv = free, c->owed = 0, unset(&c->ack_at);
    if (n) c->answers = c->asked, c->asked = false;
    return 0;
}
static void ack(Tcp *c) { segment(c, c->snd_nxt, ACK, 0, 0, false); }

/* ---- which there are ---- */

static void put(Tcp *c)
{
    if (atomic_fetch_sub(&c->refs, 1) != 1) return;
    for (uint32_t i = 0; i < BUF / PART; i++) {
        if (c->sbuf[i]) page_free(V2P(c->sbuf[i]), PART_ORDER);
        if (c->rbuf[i]) page_free(V2P(c->rbuf[i]), PART_ORDER);
    }
    if (c->keeps) net_put(c->net);
    kfree(c);
}
static Tcp **place(uint16_t lport, Ip ip, uint16_t rport)
{
    uint32_t rip = (uint32_t)(ip ^ ip >> 32 ^ ip >> 64 ^ ip >> 96);
    return &found[(lport ^ (rport ^ rip ^ rip >> 16) * 40503u >> 8) & 255];
}
static Tcp *find(Ip lip, uint16_t lport, Ip rip, uint16_t rport) /* table held; rport 0: a listener */
{
    Tcp *c = *place(lport, rip, rport);
    while (c && !(c->lport == lport && c->net == net_now() && c->rport == rport && c->rip == rip && (c->lip == lip || (!rport && ip_takes(c->lip, c->only, lip))))) c = c->hnext;
    return c;
}
static void hash_out(Tcp *c) /* table held */
{
    if (!c->hashed) return;
    Tcp **p = place(c->lport, c->rip, c->rport);
    while (*p != c) p = &(*p)->hnext;
    *p = c->hnext, c->hashed = false;
}
static bool hash_in(Tcp *c, Ip lip, Ip rip, uint16_t rport) /* table held; false: there is one between the same ends */
{
    if (rport && find(lip, c->lport, rip, rport)) return false;
    hash_out(c);
    c->lip = lip, c->rip = rip, c->rport = rport;
    Tcp **p = place(c->lport, rip, rport);
    c->hnext = *p, *p = c, c->hashed = true;
    return true;
}
static void link_in(Tcp *c) /* table held */
{
    if ((c->next = conns)) conns->prev = &c->next;
    conns = c, c->prev = &conns;
}
static void unlink(Tcp *c) /* its lock held, and a reference of the caller's own: it goes when that is given back */
{
    spin_acquire(&door), spin_acquire(&table);
    bool in = c->prev;
    if (in) {
        if ((*c->prev = c->next)) c->next->prev = c->prev;
        c->prev = nullptr;
    }
    hash_out(c);
    if (in && c->parent) c->parent->nchildren--;
    c->parent = nullptr;
    spin_release(&table), spin_release(&door);
    if (in) put(c);
}
/* Over, for whatever reason: whoever waits on it finds out, and it is gone if nobody has it. */
static void finish(Tcp *c, int err)
{
    if (c->state == SYN_RCVD) c->orphan = true; /* (a listener's, that never got as far as being accepted) */
    c->state = CLOSED;
    if (err && !c->err) c->err = err;
    unset(&c->resend_at), unset(&c->probe_at), unset(&c->end_at), unset(&c->ack_at), unset(&c->alive_at), unset(&c->held_at);
    c->news = true;
    wq_wake(&c->rwait, ALL), wq_wake(&c->wwait, ALL), wq_wake(&c->cwait, ALL);
    spin_acquire(&table);
    hash_out(c);
    spin_release(&table);
    if (c->orphan) unlink(c);
}
static void abort_conn(Tcp *c, int err) /* with a reset to the other side */
{
    if (c->state != CLOSED && c->state != LISTEN && c->state != SYN_SENT) reset(c->lip, c->rip, c->lport, c->rport, c->snd_nxt, c->rcv_nxt, RST | ACK);
    finish(c, err);
}

/* ---- what is on its way, and what goes next ---- */

static uint32_t unrepaired(Tcp *c) { return LT(c->again, c->snd_una) ? c->snd_una : c->again; } /* lost data before this has gone again */
static uint32_t in_flight(Tcp *c) /* what we think is on its way: sent, and neither acknowledged nor lost */
{
    uint32_t from = unrepaired(c), out = c->snd_nxt - c->snd_una - range_within(c->sacked, c->nsacked, c->snd_una, c->snd_nxt);
    if (LT(from, c->lost)) out -= c->lost - from - range_within(c->sacked, c->nsacked, from, c->lost);
    return c->sack ? out : out - MIN(out, (uint32_t)c->dups * c->mss);
}
static bool lost_next(Tcp *c, uint32_t *seq, uint32_t *n) /* the first stretch that is lost and has not gone again */
{
    uint32_t at = unrepaired(c);
    for (int i = 0; i < c->nsacked; i++)
        if (!LT(at, c->sacked[i].a) && LT(at, c->sacked[i].b)) at = c->sacked[i].b, i = -1;
    if (!LT(at, c->lost)) return false;
    *seq = at, *n = c->lost - at;
    for (int i = 0; i < c->nsacked; i++)
        if (LT(at, c->sacked[i].a)) *n = MIN(*n, c->sacked[i].a - at);
    return true;
}
/* Everything that may go now: what is lost, then new data as the two windows allow, then the FIN if writing is over.
   force: one segment whatever the congestion window says, or one byte into a closed window, to be told when it opens. */
static void output(Tcp *c, bool force)
{
    if (c->state != ESTABLISHED && c->state != CLOSE_WAIT && c->state != FIN_WAIT_1 && c->state != CLOSING && c->state != LAST_ACK) return;
    bool sent = false;
    uint32_t most = MAX(MIN(net_most(c->rip), 64u * c->mss) / c->mss, 1) * c->mss; /* at a time: whole segments */
    for (;; force = false) {
        uint32_t flight = c->snd_nxt - c->snd_una, out = in_flight(c), seq, n;
        uint32_t some = MIN(most, MAX((c->cwnd > out ? c->cwnd - out : 0) / c->mss, 1) * c->mss); /* ... as the congestion window allows */
        bool fin, again = lost_next(c, &seq, &n);
        if (again) {
            uint32_t off = seq - c->snd_una, stretch = n;
            n = MIN(MIN(n, some), c->s_len - off), fin = c->fin_sent && n < stretch && off + n == c->s_len;
            if (out && out + n > c->cwnd && !force) break;
        } else {
            if (c->fin_sent) break;
            uint32_t left = c->s_len - flight, room = c->snd_wnd > flight ? c->snd_wnd - flight : 0;
            if (force && !flight && !room) room = 1;
            seq = c->snd_nxt, n = MIN(MIN(left, room), some);
            if (n > c->mss && n < left) n -= n % c->mss;
            fin = c->wr_shut && n == left;
            if (!n && !fin) break;
            if ((c->corked || c->more) && n < c->mss && n == left && !fin && !force) { /* for a fifth of a second, as Linux */
                if (!set(&c->held_at)) timer(&c->held_at, now_ns() + 200 * MS);
                break;
            }
            if (out && out + n > c->cwnd) break;
            if (flight && n < c->mss && n < left) break; /* the window's last crumbs: more of it comes with an acknowledgement */
        }
        uint32_t off = seq - c->snd_una;
        int bad = segment(c, seq, ACK | (off + n == c->s_len ? PSH : 0) | (fin ? FIN : 0), off, n, true);
        if (!set(&c->resend_at)) timer(&c->resend_at, now_ns() + c->rto);
        if (bad) break; /* the card has no room, or there is no way there: it is as if we had not tried, and an acknowledgement or the clock comes back to it */
        uint32_t k = n > c->mss ? (n + c->mss - 1) / c->mss : 1;
        sent = true, atomic_fetch_add(&n_sent, k);
        if (again) {
            c->again = seq + n + fin, c->timed_at = 0; /* (an acknowledgement would not say which of the two it is for) */
            atomic_fetch_add(&n_again, k);
        } else {
            if (!c->timed_at && c->mode == STEADY) c->timed_at = now_ns(), c->timed_seq = seq + n + fin;
            c->snd_nxt += n + fin, c->fin_sent = fin, unset(&c->held_at);
        }
    }
    if (sent) ip_push();
    bool waiting = c->s_len && c->snd_nxt == c->snd_una && !set(&c->resend_at) && !set(&c->held_at); /* data, and a window that lets none of it go */
    if (!waiting) unset(&c->probe_at);
    else if (!set(&c->probe_at)) timer(&c->probe_at, now_ns() + c->rto);
}

/* What an acknowledgement says. The congestion window: a segment more for each acknowledged up to ssthresh, from there a
   segment per round trip. */
static void acked(Tcp *c, uint32_t ackn) /* everything before ackn */
{
    uint32_t n = ackn - c->snd_una, bytes = MIN(n, c->s_len);
    if (bytes && !ROOMY(c)) c->writable = true;
    c->s_head = past(c->sbuf, c->s_head, bytes), c->s_len -= bytes, c->snd_una = ackn;
    int k = 0;
    for (int i = 0; i < c->nsacked; i++)
        if (LT(ackn, c->sacked[i].b)) c->sacked[k++] = (Range){LT(c->sacked[i].a, ackn) ? ackn : c->sacked[i].a, c->sacked[i].b};
    c->nsacked = k;
    if (LT(c->lost, ackn)) c->lost = ackn;
    if (LT(c->again, ackn)) c->again = ackn;
    if (c->timed_at && !LT(ackn, c->timed_seq)) { /* a round trip measured: the time to wait before sending again follows it */
        uint64_t r = now_ns() - c->timed_at, d = r > c->srtt ? r - c->srtt : c->srtt - r;
        if (!c->srtt)
            c->srtt = r, c->rttvar = r / 2;
        else
            c->rttvar = (3 * c->rttvar + d) / 4, c->srtt = (7 * c->srtt + r) / 8;
        c->timed_at = 0;
    }
    if (c->srtt) c->rto = MIN(MAX(c->srtt + 4 * c->rttvar, 200 * MS), 60000 * MS);
    c->tries = 0;
    if (ackn != c->snd_nxt) timer(&c->resend_at, now_ns() + c->rto);
    else unset(&c->resend_at);
    if (c->mode == REPAIR && LT(ackn, c->recover)) { /* so far and no further: another hole starts here */
        uint32_t next = ackn + MIN(c->mss, c->snd_nxt - ackn);
        if (LT(c->lost, next)) c->lost = next;
        c->dups -= MIN(c->dups, (int)((n - 1) / c->mss)); /* (those that had arrived and are now counted) */
        return;
    }
    if (c->mode == REPAIR) c->cwnd = c->ssthresh;
    else if (c->cwnd < c->ssthresh) c->cwnd += MIN(n, c->mode == RESTART ? c->mss : 16u * c->mss); /* (one may be for a whole batch) */
    else c->cwnd += MAX((uint32_t)((uint64_t)c->mss * MIN(n, c->cwnd) / c->cwnd), 1);
    c->cwnd = MIN(c->cwnd, BUF), c->dups = 0;
    if (!LT(ackn, c->recover)) c->mode = STEADY;
}
static void find_lost(Tcp *c)
{
    if (c->mode == RESTART || c->snd_nxt == c->snd_una) return; /* (all of it is, already) */
    uint32_t lost = c->snd_una;
    for (int i = 0; i < c->nsacked; i++) {
        uint32_t a = c->sacked[i].a;
        if (LT(lost, a) && range_within(c->sacked, c->nsacked, a, c->snd_nxt) > 2u * c->mss) lost = a;
    }
    if (c->mode == STEADY) {
        if (lost == c->snd_una && c->dups < 3) return;
        uint32_t flight = c->snd_nxt - c->snd_una;
        c->mode = REPAIR, c->recover = c->snd_nxt, c->again = c->snd_una;
        c->cwnd = c->ssthresh = MAX(flight / 2, 2u * c->mss);
        if (lost == c->snd_una) lost += MIN(c->mss, flight);
        c->lost = lost;
        timer(&c->resend_at, now_ns() + c->rto);
        output(c, true);
    } else if (LT(c->lost, lost))
        c->lost = lost;
}
static void all_lost(Tcp *c) /* (and what the other side said it had, it may have thrown away) */
{
    c->lost = c->snd_nxt, c->again = c->snd_una, c->nsacked = c->dups = 0, c->timed_at = 0, unset(&c->resend_at);
}

static void options(Tcp *c, const uint8_t *s, size_t hl, bool syn)
{
    bool scaled = false, sack = false;
    for (size_t i = 20; i < hl && s[i];) {
        if (s[i] == 1) {
            i++;
            continue;
        }
        if (i + 1 >= hl || s[i + 1] < 2 || i + s[i + 1] > hl) break;
        if (s[i] == 5 && !syn && c->sack)
            for (size_t k = i + 2; k + 8 <= i + s[i + 1]; k += 8) { /* (a stretch before snd_una says that something came twice) */
                uint32_t a = get32(s + k), b = get32(s + k + 4);
                if (LT(a, c->snd_una)) a = c->snd_una;
                if (LT(a, b) && !LT(c->snd_nxt, b)) range_add(c->sacked, &c->nsacked, a, b);
            }
        if (s[i] == 4 && s[i + 1] == 2) sack = true;
        if (syn && s[i] == 2 && s[i + 1] == 4) c->mss = (uint16_t)MIN(MIN(MAX(get16(s + i + 2), 64), MSS), net_mtu(c->rip) - heads(c->rip));
        if (syn && s[i] == 3 && s[i + 1] == 3) c->snd_ws = MIN(s[i + 2], 14), scaled = true;
        i += s[i + 1];
    }
    if (syn && !scaled) c->snd_ws = c->rcv_ws = 0; /* both sides scale or neither */
    if (syn) c->sack = sack;
}
static Tcp *alloc(void)
{
    Tcp *c = kzalloc(sizeof *c);
    if (!c) return nullptr;
    c->net = net_ref(net_now()), c->keeps = true;
    atomic_store(&c->refs, 1);
    c->mss = 536, c->rcv_ws = WSCALE, c->sack = true, c->rto = 1000 * MS, c->cwnd = 10 * MSS, c->ssthresh = BUF;
    c->smost = c->rmost = ROOM, c->idle = 7200000 * MS, c->gap = 75000 * MS, c->most = 9;
    return c;
}
static void heard(Tcp *c)
{
    c->asks = 0;
    if (c->alive) atomic_load(&c->alive_at) ? atomic_store(&c->alive_at, now_ns() + c->idle) : timer(&c->alive_at, now_ns() + c->idle); /* (it only gets later) */
    else unset(&c->alive_at);
}
static void established(Tcp *c)
{
    heard(c);
    c->state = ESTABLISHED, unset(&c->resend_at), c->tries = 0, c->news = true;
    c->lost = c->again = c->recover = c->snd_una, c->wnd_seq = c->rcv_nxt;
    spin_acquire(&door);
    Tcp *l = c->parent;
    if (l) *(l->naccept++ ? &l->last->after : &l->first) = c, l->last = c, l->came++, wq_wake(&l->cwait, ALL); /* a listener's: ready to be accepted */
    spin_release(&door);
    wq_wake(&c->cwait, ALL), wq_wake(&c->wwait, ALL);
}

static bool store(Tcp *c, uint32_t off, const uint8_t *data, uint32_t n) /* in the receive buffer, off past what is ready there. false: there is no memory, and it is as if it had not come */
{
    uint32_t at = (c->r_head + c->r_len + off) % BUF;
    if (!have(c->rbuf, at, n)) return false;
    for (uint32_t k; n; at = (at + k) % BUF, data += k, n -= k) k = whole(at, n), memcpy(in(c->rbuf, at), data, k);
    return true;
}
static void ready(Tcp *c, uint32_t n) /* n more bytes there are ready, and what had come ahead of its turn and follows them */
{
    c->r_len += n, c->rcv_nxt += n;
    for (int i = 0; i < c->nahead; i++) {
        Range r = c->ahead[i];
        if (LT(c->rcv_nxt, r.a)) continue;
        if (LT(c->rcv_nxt, r.b)) c->r_len += r.b - c->rcv_nxt, c->rcv_nxt = r.b;
        memmove(c->ahead + i, c->ahead + i + 1, (size_t)(--c->nahead - i) * sizeof r);
        i = -1;
    }
    c->readable = c->asked = true;
}
/* The end of a batch, for a connection that had some of it: its lock held. */
static void settle(Tcp *c)
{
    output(c, false);
    if (c->owed) {
        if (c->hasty || !c->answers || c->owed >= 2 * MAX(c->seg, 536u)) ack(c);
        else if (!set(&c->ack_at)) timer(&c->ack_at, now_ns() + 40 * MS);
    }
    if (c->readable) wq_wake(&c->rwait, ALL), c->news = true;
    if (c->writable && ROOMY(c)) wq_wake(&c->wwait, ALL), c->news = true;
    c->readable = c->writable = false;
}
static void unlock(Tcp *c, uint64_t f) /* and whoever polls is told, if there is anything to tell */
{
    bool news = c->news;
    c->news = false;
    spin_unlock(&c->lock, f);
    if (news) poll_notify();
}
void tcp_in_end(void)
{
    Tcp **b = &batch[this_cpu()->id], *c = *b;
    if (!c) return;
    *b = nullptr;
    uint64_t f = spin_lock(&c->lock);
    NetNs *was = net_enter(c->net);
    settle(c);
    unlock(c, f);
    net_enter(was), put(c);
}

/* A SYN for a listener: the connection it asks for, if there is room for one more. If not it hears nothing, and will ask again. */
static void come_in(Tcp *l, Ip dst, Ip src, uint16_t sport, const uint8_t *s, size_t hl)
{
    spin_acquire(&door);
    bool ok = l->nchildren < l->backlog;
    l->nchildren += ok; /* (a place kept, for while nothing is held) */
    spin_release(&door);
    Tcp *c = ok ? alloc() : nullptr;
    if (!ok) return;
    if (c) {
        c->smost = l->smost, c->rmost = l->rmost, c->alive = l->alive, c->idle = l->idle, c->gap = l->gap, c->most = l->most, c->hard = l->hard, memcpy(c->patience, l->patience, sizeof c->patience);
        c->state = SYN_RCVD, c->six = l->six, c->lport = get16(s + 2);
        c->rip = src, c->rcv_nxt = get32(s + 4) + 1, c->snd_una = (uint32_t)rand64(), c->snd_nxt = c->snd_una + 1, c->snd_wnd = get16(s + 14);
        options(c, s, hl, true);
        atomic_fetch_add(&c->refs, 1);
        spin_acquire(&c->lock);
    }
    spin_acquire(&door), spin_acquire(&table);
    ok = c && l->state == LISTEN && hash_in(c, dst, src, sport);
    if (ok) c->parent = l, link_in(c);
    else l->nchildren--;
    spin_release(&table), spin_release(&door);
    if (!c) return;
    if (ok) {
        segment(c, c->snd_una, SYN | ACK, 0, 0, false);
        timer(&c->resend_at, now_ns() + c->rto);
    } else
        put(c);
    spin_release(&c->lock);
    put(c);
}
void tcp_too_big(Ip lip, Ip rip, const uint8_t *s, uint32_t mtu)
{
    uint32_t most = mtu - heads(rip), seq = get32(s + 4);
    spin_acquire(&table);
    Tcp *c = find(lip, get16(s), rip, get16(s + 2));
    if (c) atomic_fetch_add(&c->refs, 1);
    spin_release(&table);
    if (!c) return;
    spin_acquire(&c->lock);
    if (c->state >= ESTABLISHED && c->state != TIME_WAIT && most < c->mss && !LT(seq, c->snd_una) && LT(seq, c->snd_nxt)) c->mss = (uint16_t)most, timer(&c->resend_at, now_ns() + 1); /* as if it had been waited for long enough */
    spin_release(&c->lock);
    put(c);
}
void tcp_in(Ip src, Ip dst, const uint8_t *s, size_t len, bool good)
{
    if (len < 20 || (!good && net_fold(net_sum(s, len, net_pseudo(src, dst, 6, len))))) return;
    size_t hl = (s[12] >> 4) * 4u;
    if (hl < 20 || hl > len) return;
    uint16_t sport = get16(s), dport = get16(s + 2);
    uint32_t seq = get32(s + 4), ackn = get32(s + 8), n = (uint32_t)(len - hl), wnd = get16(s + 14);
    uint8_t fl = s[13];
    const uint8_t *data = s + hl;
    spin_acquire(&table);
    Tcp *c = find(dst, dport, src, sport), *l = c ? nullptr : find(dst, dport, 0, 0);
    if (c || l) atomic_fetch_add(&(c ? c : l)->refs, 1);
    spin_release(&table);
    if (!c) {
        if (l && (fl & (SYN | RST | ACK)) == SYN) come_in(l, dst, src, sport, s, hl);
        else if (!(fl & RST) && !(l && (fl & (SYN | ACK)) == SYN)) /* nobody's: say so, unless it is itself saying so */
            reset(dst, src, dport, sport, fl & ACK ? ackn : 0, seq + n + !!(fl & SYN) + !!(fl & FIN), fl & ACK ? RST : RST | ACK);
        if (l) put(l);
        return;
    }
    Tcp **b = &batch[this_cpu()->id];
    if (*b != c) tcp_in_end();
    spin_acquire(&c->lock);
    if (c->state == CLOSED) goto out; /* over since we found it */
    if (c->alive && c->state >= ESTABLISHED) heard(c);
    if (c->state == SYN_SENT) {
        if ((fl & ACK) && ackn != c->snd_nxt) {
            if (!(fl & RST)) reset(dst, src, dport, sport, ackn, 0, RST);
        } else if (fl & RST) {
            if (fl & ACK) finish(c, ECONNREFUSED);
        } else if ((fl & (SYN | ACK)) == (SYN | ACK)) {
            c->rcv_nxt = seq + 1, c->snd_una = ackn;
            options(c, s, hl, true);
            c->snd_wnd = wnd; /* (a SYN's window is never scaled) */
            established(c);
            ack(c);
        }
        goto out;
    }
    /* What is before rcv_nxt we have: it is cut off, and the other side told, as it is when it asks with nothing new
       whether we are still there. What is after it is `off` ahead of its turn. */
    bool fin = fl & FIN, bare = !n && !(fl & (SYN | FIN)), want_ack = fl & (SYN | FIN); /* (want_ack: at once) */
    uint32_t off = 0, room = ROOM - c->r_len, old = c->rcv_nxt - seq;
    if (fl & RST) {
        if (c->state == TIME_WAIT) goto out; /* (all went well, and may still be unread: some late copy of ours found the other side gone) */
        if (seq == c->rcv_nxt) finish(c, c->state == SYN_RCVD ? ECONNREFUSED : ECONNRESET);
        else if (seq - c->rcv_nxt < room) ack(c); /* one that is meant will come again in its turn */
        goto out;
    }
    uint32_t wnd_seq = seq;
    if (LT(c->rcv_nxt, seq))
        off = seq - c->rcv_nxt;
    else if (old) {
        want_ack = true;
        if (old < n + fin) data += old, n -= old, seq = c->rcv_nxt;
        else n = 0, fin = false;
    }
    if (!(fl & ACK)) goto out;
    if (c->state == SYN_RCVD) {
        if (ackn != c->snd_nxt) {
            reset(dst, src, dport, sport, ackn, 0, RST);
            goto out;
        }
        c->snd_una = ackn;
        established(c);
    }
    if (LT(c->snd_nxt, ackn)) { /* of something never sent */
        ack(c);
        goto out;
    }
    uint32_t new_wnd = wnd << c->snd_ws, had = range_within(c->sacked, c->nsacked, c->snd_una, c->snd_nxt);
    if (LT(c->snd_una, ackn)) {
        bool fin_acked = c->fin_sent && ackn == c->snd_nxt;
        acked(c, ackn);
        c->snd_wnd = new_wnd, c->wnd_seq = wnd_seq;
        if (hl > 20) options(c, s, hl, false);
        if (fin_acked) {
            if (c->state == FIN_WAIT_1) {
                c->state = FIN_WAIT_2;
                if (c->orphan) timer(&c->end_at, now_ns() + 60000 * MS);
            } else if (c->state == CLOSING)
                c->state = TIME_WAIT, timer(&c->end_at, now_ns() + 2000 * MS);
            else if (c->state == LAST_ACK) {
                finish(c, 0);
                goto out;
            }
        }
    } else if (ackn == c->snd_una) {
        if (hl > 20) options(c, s, hl, false);
        bool more = c->sack ? range_within(c->sacked, c->nsacked, c->snd_una, c->snd_nxt) > had : new_wnd == c->snd_wnd;
        if (bare && more && c->snd_nxt != c->snd_una && c->mode != RESTART) c->dups++; /* the same thing said again: something after it arrived */
        if (!LT(wnd_seq, c->wnd_seq)) { /* (or it was sent before the one that told us the window we know) */
            if (!new_wnd) c->tries = 0; /* closed, but somebody is there */
            if (!c->snd_wnd && new_wnd && c->snd_nxt != c->snd_una) { /* it opens, and what we asked with was not taken */
                all_lost(c);
                if (c->srtt) c->rto = MIN(MAX(c->srtt + 4 * c->rttvar, 200 * MS), 60000 * MS);
            }
            c->snd_wnd = new_wnd, c->wnd_seq = wnd_seq;
        }
    }
    find_lost(c);
    if (n && (c->state == ESTABLISHED || c->state == FIN_WAIT_1 || c->state == FIN_WAIT_2)) {
        if (c->orphan) { /* nobody is left to read it */
            abort_conn(c, 0);
            goto out;
        }
        uint32_t take = MIN(n, room > off ? room - off : 0);
        if (take < n) fin = false;
        if (off || take < n || c->nahead) want_ack = true; /* the other side is to know of every hole and of every one that is filled */
        if (n > c->seg) c->seg = MIN(n, MSS); /* (what comes may be several segments that the card, or the other side of it, made one of) */
        if (take && !store(c, off, data, take)) take = 0, fin = false;
        if (take && !off)
            ready(c, take), c->owed += take;
        else if (take && range_add(c->ahead, &c->nahead, seq, seq + take))
            atomic_fetch_add(&n_ahead, 1);
        n = take;
    } else if (n)
        fin = false;
    if (fin && off) c->fin_ahead = true, c->fin_seq = seq + n, fin = false;
    if (c->fin_ahead && c->rcv_nxt == c->fin_seq) fin = true;
    if (fin && !c->rcv_fin) {
        c->rcv_fin = true, c->fin_ahead = false, c->rcv_nxt++;
        if (c->state == ESTABLISHED) c->state = CLOSE_WAIT;
        else if (c->state == FIN_WAIT_1) c->state = CLOSING;
        else if (c->state == FIN_WAIT_2) c->state = TIME_WAIT, timer(&c->end_at, now_ns() + 2000 * MS);
        c->readable = true;
    }
    if (want_ack || c->owed >= 16 * MSS) ack(c);
out:
    spin_release(&c->lock);
    if (*b == c) put(c);
    else *b = c; /* the reference with it */
}

/* The clock's part: after a silence everything not acknowledged goes again, from the oldest, after twice as long each time; a closed
   window is asked about; an acknowledgement that waited for company goes alone; a connection that has only to wait out its end is ended. */
static void due(Tcp *c, uint64_t now) /* its lock held */
{
    uint64_t t;
    if ((t = set(&c->end_at)) && now >= t) {
        finish(c, 0);
        return;
    }
    if ((t = set(&c->ack_at)) && now >= t) unset(&c->ack_at), c->hasty = true, ack(c);
    if ((t = set(&c->probe_at)) && now >= t) unset(&c->probe_at), output(c, true);
    if ((t = set(&c->held_at)) && now >= t) {
        const bool corked = c->corked;
        unset(&c->held_at), c->corked = c->more = false, output(c, false), c->corked = corked;
    }
    if ((t = set(&c->alive_at)) && now >= t) {
        if (c->state < ESTABLISHED || c->state == TIME_WAIT || !c->alive) unset(&c->alive_at);
        else if (c->s_len || set(&c->resend_at)) timer(&c->alive_at, now + c->idle); /* what waits for an answer finds out by itself */
        else if (c->asks >= c->most) return abort_conn(c, ETIMEDOUT);
        else c->asks++, segment(c, c->snd_una - 1, ACK, 0, 0, false), timer(&c->alive_at, now + c->gap); /* (a number that it has had, so it answers) */
    }
    if (!(t = set(&c->resend_at)) || now < t) return;
    if (++c->tries > (c->state == SYN_SENT || c->state == SYN_RCVD ? 5 : 9)) {
        abort_conn(c, ETIMEDOUT);
        return;
    }
    c->rto = MIN(c->rto * 2, 60000 * MS), timer(&c->resend_at, now + c->rto);
    if (c->state == SYN_SENT)
        segment(c, c->snd_una, SYN, 0, 0, false);
    else if (c->state == SYN_RCVD)
        segment(c, c->snd_una, SYN | ACK, 0, 0, false);
    else {
        if (c->snd_wnd) { /* (what a closed window does not take says nothing of the way there) */
            if (c->tries == 1) c->ssthresh = MAX((c->snd_nxt - c->snd_una) / 2, 2u * c->mss);
            c->cwnd = c->mss, c->mode = RESTART, c->recover = c->snd_nxt;
        }
        atomic_fetch_add(&n_silences, 1);
        all_lost(c);
        output(c, true);
    }
}
static void ticker(void *)
{
    for (;;) {
        Tcp *late[16];
        int n = 0;
        bool any = false;
        uint64_t alive = 0; /* the first of the times that are far away: nobody looks at the clock until then for their sake */
        atomic_store(&tick_idle, true);
        uint64_t now = now_ns(), f = spin_lock(&table);
        for (Tcp *c = conns; c && n < (int)countof(late); c = c->next) {
            uint64_t t[] = {atomic_load(&c->resend_at), atomic_load(&c->probe_at), atomic_load(&c->end_at), atomic_load(&c->ack_at), atomic_load(&c->held_at)};
            bool now_due = false;
            for (unsigned i = 0; i < countof(t); i++) any |= t[i] != 0, now_due |= t[i] && now >= t[i];
            const uint64_t ask = atomic_load(&c->alive_at);
            now_due |= ask && now >= ask;
            if (ask && now < ask && (!alive || ask < alive)) alive = ask;
            if (now_due) atomic_fetch_add(&c->refs, 1), late[n++] = c;
        }
        spin_unlock(&table, f);
        for (int i = 0; i < n; i++) {
            f = spin_lock(&late[i]->lock);
            NetNs *was = net_enter(late[i]->net);
            due(late[i], now);
            unlock(late[i], f);
            net_enter(was);
            put(late[i]);
        }
        if (n == countof(late)) continue; /* there may be more */
        f = spin_lock(&tick_lock);
        if (any)
            atomic_store(&tick_idle, false), wq_wait(&tick_wait, &tick_lock, now_ns() + 20 * MS, 0);
        else if (atomic_load(&tick_idle))
            wq_wait(&tick_wait, &tick_lock, alive, 0);
        spin_unlock(&tick_lock, f);
    }
}
void tcp_init(void) { thread_spawn(ticker, nullptr, "tcp", -1); }

/* ---- for sockets: the process's own reference is the table's, which stays until tcp_close ---- */

Tcp *tcp_new(bool six)
{
    Tcp *c = alloc();
    if (!c) return nullptr;
    c->six = six;
    uint64_t f = spin_lock(&table);
    link_in(c);
    spin_unlock(&table, f);
    return c;
}
void tcp_only(Tcp *c, bool six) { c->only = six; }
bool tcp_bound(const Tcp *c) { return c->lport; }
static Ip all_of(const Tcp *c) { return c->six ? 0 : ip4(0); } /* any address, as far as this socket goes */
static bool port_used(uint16_t port, Ip ip, bool only)
{
    for (Tcp *x = conns; x; x = x->next)
        if (x->lport == port && x->net == net_now() && !x->parent && ip_clash(x->lip, x->only, ip, only)) return true;
    return false;
}
static long bind_locked(Tcp *c, Ip ip, uint16_t port) /* its lock and the table's held */
{
    static uint16_t next = 49152;
    if (c->lport) return -EINVAL;
    for (int i = 0; !port && i < 16384; i++) {
        uint16_t p = next;
        next = next == 65535 ? 49152 : (uint16_t)(next + 1);
        if (!port_used(p, 0, false)) port = p;
    }
    if (!port || port_used(port, ip, c->only)) return -EADDRINUSE;
    c->lip = ip, c->lport = port;
    return 0;
}
long tcp_bind(Tcp *c, Ip ip, uint16_t port, bool early)
{
    if (!ip_any(ip) && !early && net_to(ip) != 2) return -EADDRNOTAVAIL;
    uint64_t f = spin_lock(&c->lock);
    spin_acquire(&table);
    long r = bind_locked(c, ip, port);
    spin_release(&table);
    spin_unlock(&c->lock, f);
    return r;
}
long tcp_listen(Tcp *c, int backlog)
{
    enum { MOST = 4096 }; /* (somaxconn) */
    uint64_t f = spin_lock(&c->lock);
    spin_acquire(&door), spin_acquire(&table);
    long r = (c->state != CLOSED && c->state != LISTEN) || c->rip ? -EINVAL : c->lport ? 0 : bind_locked(c, all_of(c), 0);
    if (!r) c->state = LISTEN, c->backlog = backlog < 0 || backlog > MOST ? MOST : MAX(backlog, 1), hash_in(c, c->lip, 0, 0);
    spin_release(&table), spin_release(&door);
    spin_unlock(&c->lock, f);
    return r;
}
long tcp_connect(Tcp *c, Ip ip, uint16_t port, bool nonblock)
{
    if (ip_any(ip)) ip = ip ? ip4(0x7f000001) : 1; /* (as on Linux: here) */
    Ip from = ip_any(c->lip) ? net_src(ip) : c->lip;
    if (!from || !net_src(ip) || is4(from) != is4(ip) || (c->only && is4(ip)) || ip_wide(ip)) return -ENETUNREACH;
    if (!port) return -ECONNREFUSED;
    net_reach(ip); /* so that the first segment is not lost to not knowing where to send it */
    uint64_t f = spin_lock(&c->lock);
    long r = c->state == SYN_SENT ? -EALREADY : c->state != CLOSED || c->err ? -EISCONN : 0;
    if (!r) {
        spin_acquire(&table);
        if (!c->lport) r = bind_locked(c, all_of(c), 0);
        if (!r && !hash_in(c, from, ip, port)) r = -EADDRNOTAVAIL;
        spin_release(&table);
    }
    if (!r) {
        c->state = SYN_SENT, c->snd_una = (uint32_t)rand64(), c->snd_nxt = c->snd_una + 1;
        segment(c, c->snd_una, SYN, 0, 0, false);
        timer(&c->resend_at, now_ns() + c->rto);
        if (nonblock) r = -EINPROGRESS;
        const uint64_t end = until(c->patience[1]);
        for (int why; !r && c->state == SYN_SENT;)
            if ((why = wq_wait(&c->cwait, &c->lock, end, ATT_SIG | ATT_KILL)) != WOKEN) r = why == TIMEDOUT ? -EINPROGRESS : -EINTR; /* it goes on; poll says when it is there */
        if (!r && c->state != ESTABLISHED && c->err) r = -c->err, c->err = 0;
    }
    spin_unlock(&c->lock, f);
    return r;
}
Tcp *tcp_accept(Tcp *l, bool nonblock, long *err)
{
    Tcp *c = nullptr;
    int why;
    const uint64_t end = until(l->patience[0]);
    uint64_t f = spin_lock(&door);
    *err = l->state == LISTEN ? 0 : -EINVAL;
    while (!*err && !l->naccept)
        if (nonblock)
            *err = -EAGAIN;
        else if ((why = wq_wait(&l->cwait, &door, end, ATT_SIG | ATT_KILL)) != WOKEN)
            *err = why == TIMEDOUT ? -EAGAIN : end ? -EINTR : -ERESTART;
        else if (l->state != LISTEN) /* (shut down by another thread) */
            *err = -EINVAL;
    if (!*err) {
        c = l->first, l->first = c->after, l->naccept--;
        spin_acquire(&table);
        c->parent = nullptr, l->nchildren--;
        spin_release(&table);
    }
    spin_unlock(&door, f);
    return c;
}
/* A program's data on its way in or out: nobody else's meanwhile. false: a signal came first. */
static bool turn(Tcp *c, bool *busy)
{
    while (*busy)
        if (wq_wait(&c->turn, &c->lock, 0, ATT_SIG | ATT_KILL) == INTERRUPTED) return false;
    return *busy = true;
}
static void turn_over(Tcp *c, bool *busy) { *busy = false, wq_wake(&c->turn, ALL); }
long tcp_read(Tcp *c, uint64_t ubuf, uint64_t n, unsigned how, uint64_t before)
{
    long r = 0;
    bool peek = how & READ_PEEK;
    uint32_t skip = peek ? (uint32_t)MIN(before, BUF) : 0;
    /* A peek at all of it waits first, but for no more than surely comes while nothing is taken out: a sender need not fill the buffer to the last byte. */
    uint32_t least = peek && (how & READ_ALL) ? (uint32_t)MIN(skip + MIN(MAX(n, 1), BUF), BUF / 2) : MIN(skip + 1, BUF);
    const uint64_t end = until(c->patience[0]);
    uint64_t done = 0, f = spin_lock(&c->lock);
    if (!turn(c, &c->reading)) {
        spin_unlock(&c->lock, f);
        return -ERESTART;
    }
again:
    while (c->r_len < least && !c->rcv_fin && !c->rd_shut && !c->err && c->state != CLOSED && !r)
        if (c->state == LISTEN)
            r = -ENOTCONN;
        else if (how & READ_NOWAIT) {
            if (c->r_len > skip) break;
            r = -EAGAIN;
        } else {
            turn_over(c, &c->reading);
            const int why = wq_wait(&c->rwait, &c->lock, end, ATT_SIG | ATT_KILL);
            bool cut = why != WOKEN;
            if (cut && c->r_len > skip && !c->reading) { /* a part of what was to be looked at is there */
                c->reading = true;
                break;
            }
            if (cut || !turn(c, &c->reading)) {
                spin_unlock(&c->lock, f);
                return done ? (long)done : cut && why == TIMEDOUT ? -EAGAIN : end ? -EINTR : -ERESTART;
            }
        }
    if (!r && !c->r_len && c->err && !c->rcv_fin) /* (after the other side's FIN all there was has been read: that is the end, whatever came later) */
        r = -c->err, c->err = done || before ? c->err : 0;
    else if (!r && !c->r_len && c->state == CLOSED && !c->rcv_fin && !c->rip)
        r = -ENOTCONN;
    while (!r && c->r_len > skip && done < n) {
        uint32_t take = (uint32_t)MIN(n - done, MIN(c->r_len - skip, CHUNK)), at = (c->r_head + skip) % BUF;
        spin_unlock(&c->lock, f);
        bool bad = false;
        for (uint32_t some = 0, k; some < take && !bad; some += k, at = (at + k) % BUF) k = whole(at, take - some), bad = copy_out(ubuf + done + some, in(c->rbuf, at), k);
        f = spin_lock(&c->lock);
        if (bad) {
            r = -EFAULT;
            break;
        }
        done += take;
        if (peek) {
            skip += take;
            continue;
        }
        c->r_head = past(c->rbuf, c->r_head, take), c->r_len -= take;
        const uint32_t free = c->rmost > c->r_len ? c->rmost - c->r_len : 0;
        if (c->state != CLOSED && !c->rcv_fin && free > c->adv && (free - c->adv >= c->rmost / 4 || (c->adv < 2u * MSS && free >= 2u * MSS))) ack(c); /* the window has opened */
    }
    if (!r && !peek && (how & READ_ALL) && done && done < n && (c->r_len || (!c->rcv_fin && !c->rd_shut && c->state != CLOSED))) goto again;
    turn_over(c, &c->reading);
    spin_unlock(&c->lock, f);
    return done ? (long)done : r;
}
static long unwritable(Tcp *c) /* why nothing more can be written, or 0 */
{
    if (c->err) return -c->err;
    if (c->state == SYN_SENT || c->state == SYN_RCVD) return -ENOTCONN;
    return c->wr_shut || (c->state != ESTABLISHED && c->state != CLOSE_WAIT) ? -EPIPE : 0;
}
long tcp_write(Tcp *c, uint64_t ubuf, uint64_t n, bool nonblock, bool more)
{
    const uint64_t end = until(c->patience[1]);
    uint64_t done = 0, f = spin_lock(&c->lock);
    long r = 0;
    if (!turn(c, &c->writing)) {
        spin_unlock(&c->lock, f);
        return -ERESTART;
    }
    while (done < n && !(r = unwritable(c))) {
        if (c->s_len >= c->smost) {
            c->full++;
            if (nonblock) r = -EAGAIN;
            else {
                turn_over(c, &c->writing);
                const int why = wq_wait(&c->wwait, &c->lock, end, ATT_SIG | ATT_KILL);
                if (why != WOKEN || !turn(c, &c->writing)) {
                    spin_unlock(&c->lock, f);
                    return done ? (long)done : why == TIMEDOUT ? -EAGAIN : end ? -EINTR : -ERESTART;
                }
            }
            if (r) break;
            continue;
        }
        uint32_t take = (uint32_t)MIN(n - done, MIN(c->smost - c->s_len, CHUNK)), at = (c->s_head + c->s_len) % BUF;
        const bool mem = have(c->sbuf, at, take);
        spin_unlock(&c->lock, f);
        bool bad = !mem;
        for (uint32_t some = 0, k; some < take && !bad; some += k, at = (at + k) % BUF) k = whole(at, take - some), bad = copy_in(in(c->sbuf, at), ubuf + done + some, k);
        f = spin_lock(&c->lock);
        if (bad) {
            r = mem ? -EFAULT : -ENOMEM;
            break;
        }
        if (unwritable(c)) continue; /* meanwhile: it is not to go after all */
        c->s_len += take, done += take, c->more = more;
        output(c, false);
    }
    if (!done && r && r == -c->err) c->err = 0; /* told once; if some went, the next call tells */
    turn_over(c, &c->writing);
    spin_unlock(&c->lock, f);
    return done ? (long)done : r;
}
static void shut(Tcp *c) /* its lock held */
{
    if (c->wr_shut || (c->state != ESTABLISHED && c->state != CLOSE_WAIT)) return;
    c->wr_shut = true;
    c->state = c->state == ESTABLISHED ? FIN_WAIT_1 : LAST_ACK;
    output(c, false);
}
TcpCounts tcp_counts(void) { return (TcpCounts){atomic_load(&n_sent), atomic_load(&n_again), atomic_load(&n_silences), atomic_load(&n_ahead)}; }
static Tcp *child(Tcp *l) /* one that wanted in and now never will; with a reference */
{
    spin_acquire(&door), spin_acquire(&table);
    Tcp *x = conns;
    while (x && x->parent != l) x = x->next;
    if (x) x->parent = nullptr, l->nchildren--, atomic_fetch_add(&x->refs, 1);
    spin_release(&table), spin_release(&door);
    return x;
}
static void deafen(Tcp *c) /* its lock held, which is let go meanwhile: nobody comes in from now on */
{
    spin_acquire(&door);
    c->state = CLOSED, c->naccept = 0, c->first = nullptr;
    wq_wake(&c->cwait, ALL);
    spin_release(&door);
    spin_release(&c->lock); /* (interrupts stay off) */
    for (Tcp *x; (x = child(c)); put(x)) {
        spin_acquire(&x->lock);
        x->orphan = true, abort_conn(x, 0);
        spin_release(&x->lock);
    }
    spin_acquire(&c->lock);
}
void tcp_want(Tcp *c, TcpWant what, uint64_t v)
{
    uint64_t f = spin_lock(&c->lock);
    switch (what) {
    case TCP_SMOST: c->smost = (uint32_t)MIN(MAX(v, 4608), ROOM), c->news = c->writable = true; break;
    case TCP_RMOST: c->rmost = (uint32_t)MIN(MAX(v, 8192), ROOM); break;
    case TCP_RPATIENCE: case TCP_WPATIENCE: c->patience[what == TCP_WPATIENCE] = v; break;
    case TCP_HARD: c->hard = v; break;
    case TCP_IDLE: c->idle = v; break;
    case TCP_GAP: c->gap = v; break;
    case TCP_MOST: c->most = (int)v; break;
    case TCP_ALIVE: c->alive = v; break;
    case TCP_CORK:
        if (!(c->corked = v)) c->more = false, output(c, false);
        break;
    }
    if (c->state >= ESTABLISHED && c->state != TIME_WAIT && (what == TCP_ALIVE || what == TCP_IDLE)) heard(c);
    if (c->writable && ROOMY(c)) wq_wake(&c->wwait, ALL), c->writable = false;
    spin_unlock(&c->lock, f);
}
bool tcp_over(const Tcp *c) { return c->state == CLOSED; }
bool tcp_listens(const Tcp *c) { return c->state == LISTEN; }
uint32_t tcp_left(Tcp *c, bool out) /* what is there to be read; or what the other side has not acknowledged */
{
    uint64_t f = spin_lock(&c->lock);
    uint32_t n = out ? c->s_len : c->r_len;
    spin_unlock(&c->lock, f);
    return n;
}
void tcp_disconnect(Tcp *c) /* connect(2) to nowhere: what there is ends, and the socket is as new, but for its port */
{
    uint64_t f = spin_lock(&c->lock);
    if (c->state == LISTEN) deafen(c);
    else if (c->state != CLOSED) abort_conn(c, 0);
    spin_acquire(&table), hash_out(c), spin_release(&table);
    c->rip = 0, c->rport = 0, c->err = 0;
    c->rd_shut = c->wr_shut = c->fin_sent = c->rcv_fin = c->fin_ahead = c->asked = c->answers = c->hasty = false;
    c->s_head = c->s_len = c->r_head = c->r_len = 0, c->snd_ws = 0, c->rcv_ws = WSCALE, c->sack = true, c->adv = 0, c->snd_wnd = 0;
    c->mode = c->dups = c->tries = c->nsacked = c->nahead = c->asks = 0, c->owed = c->seg = 0, c->timed_at = c->srtt = c->rttvar = 0;
    c->mss = 536, c->rto = 1000 * MS, c->cwnd = 10 * MSS, c->ssthresh = BUF;
    spin_unlock(&c->lock, f);
    poll_notify();
}
long tcp_shutdown(Tcp *c, bool rd, bool wr)
{
    uint64_t f = spin_lock(&c->lock);
    long r = c->state == CLOSED ? -ENOTCONN : 0;
    if (c->state == LISTEN) {
        if (rd) { /* it can be told to listen again */
            deafen(c);
            spin_acquire(&table), hash_out(c), spin_release(&table);
        }
    } else {
        if (rd) c->rd_shut = true, wq_wake(&c->rwait, ALL); /* (one that is not connected yet, too, although it is told off) */
        if (wr) shut(c);
    }
    spin_unlock(&c->lock, f);
    poll_notify();
    return r;
}
void tcp_close(Tcp *c)
{
    atomic_fetch_add(&c->refs, 1);
    uint64_t f = spin_lock(&c->lock);
    c->orphan = true;
    if (c->state == LISTEN) {
        deafen(c);
        unlink(c);
    } else if (c->state == CLOSED || c->state == SYN_SENT)
        c->state = CLOSED, unlink(c);
    else if (c->r_len || c->hard) /* data nobody read: the other side is told that it was not */
        abort_conn(c, 0);
    else {
        shut(c);
        if (c->state == FIN_WAIT_2 && !set(&c->end_at)) timer(&c->end_at, now_ns() + 60000 * MS);
    }
    NetNs *net = c->keeps ? c->net : nullptr;
    c->keeps = false; /* what is still to be said to the other side does not keep a network that nobody has any more */
    unlock(c, f);
    put(c), net_put(net);
}
void tcp_gone(NetNs *net) /* what is left in a network goes without a word */
{
    for (;;) {
        uint64_t f = spin_lock(&table);
        Tcp *c = conns;
        while (c && c->net != net) c = c->next;
        if (c) atomic_fetch_add(&c->refs, 1);
        spin_unlock(&table, f);
        if (!c) return;
        f = spin_lock(&c->lock);
        c->orphan = true;
        c->state != CLOSED ? finish(c, 0) : unlink(c);
        c->net = &net0;
        spin_unlock(&c->lock, f);
        put(c);
    }
}
uint32_t tcp_poll(Tcp *c, uint32_t stamp[2])
{
    uint64_t f = spin_lock(&c->lock);
    uint32_t m = 0;
    stamp[0] = c->rcv_nxt, stamp[1] = c->full;
    if (c->state == LISTEN) {
        spin_acquire(&door);
        stamp[0] = c->came, m = c->naccept ? POLLIN : 0;
        spin_release(&door);
    } else {
        bool open = c->state == ESTABLISHED || c->state == CLOSE_WAIT;
        if (c->r_len || c->rcv_fin || c->rd_shut || c->err || (c->state == CLOSED && c->rip)) m |= POLLIN;
        if ((open && !c->wr_shut && ROOMY(c)) || c->err) m |= POLLOUT;
        if (c->err) m |= POLLERR;
        if (c->rcv_fin || c->rd_shut || (c->state == CLOSED && c->rip)) m |= POLLRDHUP;
        if (((c->rcv_fin || c->rd_shut) && c->wr_shut) || (c->state == CLOSED && c->rip)) m |= POLLHUP;
    }
    spin_unlock(&c->lock, f);
    return m;
}
int tcp_error(Tcp *c)
{
    uint64_t f = spin_lock(&c->lock);
    int e = c->err;
    c->err = 0;
    spin_unlock(&c->lock, f);
    return e;
}
void tcp_owned(Tcp *c, uint64_t ino, uint32_t uid) { c->ino = ino, c->uid = uid; }
size_t tcp_list(SockInfo *to, size_t room)
{
    static const uint8_t says[] = {[CLOSED] = 7, [LISTEN] = 10, [SYN_SENT] = 2, [SYN_RCVD] = 3, [ESTABLISHED] = 1, [FIN_WAIT_1] = 4, [FIN_WAIT_2] = 5, [CLOSE_WAIT] = 8, [CLOSING] = 11, [LAST_ACK] = 9, [TIME_WAIT] = 6};
    size_t n = 0;
    uint64_t f = spin_lock(&table);
    for (Tcp *c = conns; c; c = c->next) { /* (as far as can be told without their locks) */
        int state = c->state;
        if (state == CLOSED || c->net != net_now()) continue;
        if (n++ >= room) continue;
        bool listens = state == LISTEN;
        to[n - 1] = (SockInfo){.type = 1, .state = says[state], .lip = c->lip, .rip = listens ? 0 : c->rip, .lport = c->lport, .rport = listens ? 0 : c->rport, .in = listens ? (uint32_t)c->naccept : c->r_len,
                               .out = listens ? (uint32_t)c->backlog : c->s_len, .six = c->six, .only = c->only, .uid = c->uid, .ino = c->orphan ? 0 : c->ino};
    }
    spin_unlock(&table, f);
    return n;
}
void tcp_names(Tcp *c, Ip *lip, uint16_t *lport, Ip *rip, uint16_t *rport)
{
    uint64_t f = spin_lock(&c->lock);
    *lip = c->lip, *lport = c->lport, *rip = c->state == LISTEN || c->state == SYN_SENT ? 0 : c->rip, *rport = *rip ? c->rport : 0;
    spin_unlock(&c->lock, f);
}
