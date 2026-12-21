/* TCP: connections, as much of them as moves data reliably between two machines that both behave. One lock for all of
   them; a send and a receive buffer of a megabyte each; segments acknowledged as they come; window scaling; a
   congestion window that grows and halves the usual way. Not here: timestamps, delayed acknowledgements, Nagle's
   algorithm, urgent data, keep-alive of our own.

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
#define WSCALE    5 /* our window is told in units of 32 bytes */
#define MSS       1460
#define LT(a, b)  ((int32_t)((a) - (b)) < 0)
#define MS        1000000ull
#define RANGES    32
typedef struct {
    uint32_t a, b; /* from a up to but not including b */
} Range;
enum { STEADY, REPAIR, RESTART }; /* mode: nothing known to be lost; sending again what is; the same after a silence, from a small window */
struct Tcp {
    int state, err;
    bool orphan;  /* no process has it: it is freed when it is over */
    bool wr_shut; /* nothing more will be written: a FIN follows the data */
    bool fin_sent, rcv_fin; /* fin_sent: it has gone at least once, as the number before snd_nxt */
    bool sack;              /* both sides do selective acknowledgement */
    bool fin_ahead;         /* a FIN came ahead of its turn, which is fin_seq */
    uint32_t lip, rip;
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
    uint8_t *sbuf, *rbuf;
    uint32_t s_head, s_len, r_head, r_len;
    uint64_t rto, resend_at, probe_at, end_at; /* times; 0: not set */
    uint64_t timed_at, srtt, rttvar;           /* one segment's round trip being measured */
    uint32_t timed_seq;
    WaitQ rwait, wwait, cwait;
    Tcp *parent, *accept[64]; /* a listener's connections that are ready, oldest first */
    int naccept, backlog, nchildren;
    uint32_t came, full; /* for poll's stamp: connections to accept, and how often there was no room for what was written */
    Tcp *next;
};
static Spin lock;
static Tcp *conns;
static WaitQ tick_wait;
static bool tick_idle; /* the clock's thread sleeps until there is a time to wait for */
static TcpCounts counts;

static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8), p[1] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v) { put16(p, v >> 16), put16(p + 2, v); }

static void timer(uint64_t *t, uint64_t when)
{
    *t = when;
    if (tick_idle) tick_idle = false, wq_wake(&tick_wait, 1);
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

/* One segment out, with no connection behind it needed: what a reset is. */
static void emit(uint32_t lip, uint32_t rip, uint16_t lport, uint16_t rport, uint32_t seq, uint32_t ack, uint8_t flags, uint32_t wnd, const uint8_t *opt,
                 size_t optlen, const uint8_t *data, size_t n)
{
    uint8_t h[60], pseudo[12];
    size_t hl = 20 + optlen;
    put16(h, lport), put16(h + 2, rport), put32(h + 4, seq), put32(h + 8, ack);
    h[12] = (uint8_t)(hl / 4 << 4), h[13] = flags, put16(h + 14, MIN(wnd, 65535)), put16(h + 16, 0), put16(h + 18, 0);
    memcpy(h + 20, opt, optlen);
    put32(pseudo, lip), put32(pseudo + 4, rip), put16(pseudo + 8, 6), put16(pseudo + 10, (uint32_t)(hl + n));
    put16(h + 16, net_fold(net_sum(data, n, net_sum(h, hl, net_sum(pseudo, 12, 0)))));
    ip_send(lip, rip, 6, h, hl, data, n);
}
/* A segment of a connection: its flags, and n bytes of the send buffer from `off` past snd_una. */
static void segment(Tcp *c, uint32_t seq, uint8_t flags, uint32_t off, uint32_t n)
{
    uint8_t data[MSS], opt[40];
    size_t ol = 0;
    uint32_t free = BUF - c->r_len, at = (c->s_head + off) % BUF, n1 = MIN(n, BUF - at);
    bool syn = flags & SYN;
    memcpy(data, c->sbuf + at, n1), memcpy(data + n1, c->sbuf, n - n1);
    if (syn) { /* what we can do; in answer to a SYN, only what that one offered */
        memcpy(opt, (uint8_t[]){2, 4, MSS >> 8, MSS & 255}, 4), ol = 4;
        if (c->sack) memcpy(opt + ol, (uint8_t[]){1, 1, 4, 2}, 4), ol += 4;
        if (c->rcv_ws) memcpy(opt + ol, (uint8_t[]){1, 3, 3, WSCALE}, 4), ol += 4;
    } else if (!n && c->sack && c->nahead) { /* what is here ahead of its turn, the latest first */
        int k = MIN(c->nahead, 4);
        opt[0] = opt[1] = 1, opt[2] = 5, opt[3] = (uint8_t)(2 + 8 * k), ol = 4;
        for (int i = 0; i < k; i++, ol += 8) put32(opt + ol, c->ahead[i].a), put32(opt + ol + 4, c->ahead[i].b);
    }
    emit(c->lip, c->rip, c->lport, c->rport, seq, c->rcv_nxt, flags, syn ? free : free >> c->rcv_ws, opt, ol, data, n); /* (a SYN's window is in bytes) */
    c->adv = free;
}
static void ack(Tcp *c) { segment(c, c->snd_nxt, ACK, 0, 0); }

static void unlink(Tcp *c)
{
    for (Tcp **p = &conns; *p; p = &(*p)->next)
        if (*p == c) {
            *p = c->next;
            break;
        }
    if (c->parent) c->parent->nchildren--;
    if (c->sbuf) page_free(V2P(c->sbuf), BUF_ORDER);
    if (c->rbuf) page_free(V2P(c->rbuf), BUF_ORDER);
    kfree(c);
}
/* Over, for whatever reason: whoever waits on it finds out, and it is gone if nobody has it. */
static void finish(Tcp *c, int err)
{
    if (c->state == SYN_RCVD) c->orphan = true; /* (a listener's, that never got as far as being accepted) */
    c->state = CLOSED;
    if (err && !c->err) c->err = err;
    c->resend_at = c->probe_at = c->end_at = 0;
    wq_wake(&c->rwait, ALL), wq_wake(&c->wwait, ALL), wq_wake(&c->cwait, ALL);
    if (c->orphan) unlink(c);
}
static void abort_conn(Tcp *c, int err) /* with a reset to the other side */
{
    if (c->state != CLOSED && c->state != LISTEN && c->state != SYN_SENT) emit(c->lip, c->rip, c->lport, c->rport, c->snd_nxt, c->rcv_nxt, RST | ACK, 0, nullptr, 0, nullptr, 0);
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
    for (;; force = false) {
        uint32_t flight = c->snd_nxt - c->snd_una, out = in_flight(c), seq, n;
        bool fin;
        if (lost_next(c, &seq, &n)) {
            uint32_t off = seq - c->snd_una, stretch = n;
            n = MIN(MIN(n, c->mss), c->s_len - off), fin = c->fin_sent && n < stretch && off + n == c->s_len;
            if (out && out + n > c->cwnd && !force) break;
            c->again = seq + n + fin, c->timed_at = 0; /* (an acknowledgement would not say which of the two it is for) */
            counts.again++;
        } else {
            if (c->fin_sent) break;
            uint32_t left = c->s_len - flight, room = c->snd_wnd > flight ? c->snd_wnd - flight : 0;
            if (force && !flight && !room) room = 1;
            seq = c->snd_nxt, n = MIN(MIN(left, room), c->mss), fin = c->wr_shut && n == left;
            if (!n && !fin) break;
            if (out && out + n > c->cwnd) break;
            if (flight && n < c->mss && n < left) break; /* the window's last crumbs: more of it comes with an acknowledgement */
            if (!c->timed_at && c->mode == STEADY) c->timed_at = now_ns(), c->timed_seq = seq + n + fin;
            c->snd_nxt += n + fin, c->fin_sent = fin;
        }
        uint32_t off = seq - c->snd_una;
        segment(c, seq, ACK | (off + n == c->s_len ? PSH : 0) | (fin ? FIN : 0), off, n);
        counts.sent++;
        if (!c->resend_at) timer(&c->resend_at, now_ns() + c->rto);
    }
    bool waiting = c->s_len && c->snd_nxt == c->snd_una; /* data, and a window that lets none of it go */
    if (!waiting) c->probe_at = 0;
    if (waiting && !c->probe_at) timer(&c->probe_at, now_ns() + c->rto);
}

/* What an acknowledgement says. The congestion window: a segment more for each acknowledged up to ssthresh, from there a
   segment per round trip. */
static void acked(Tcp *c, uint32_t ackn) /* everything before ackn */
{
    uint32_t n = ackn - c->snd_una, bytes = MIN(n, c->s_len);
    c->s_head = (c->s_head + bytes) % BUF, c->s_len -= bytes, c->snd_una = ackn;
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
    c->tries = 0, c->resend_at = 0;
    if (ackn != c->snd_nxt) timer(&c->resend_at, now_ns() + c->rto);
    if (c->mode == REPAIR && LT(ackn, c->recover)) { /* so far and no further: another hole starts here */
        uint32_t next = ackn + MIN(c->mss, c->snd_nxt - ackn);
        if (LT(c->lost, next)) c->lost = next;
        c->dups -= MIN(c->dups, (int)((n - 1) / c->mss)); /* (those that had arrived and are now counted) */
        return;
    }
    if (c->mode == REPAIR) c->cwnd = c->ssthresh;
    else if (c->cwnd < c->ssthresh) c->cwnd += MIN(n, c->mode == RESTART ? c->mss : 2u * c->mss);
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
    c->lost = c->snd_nxt, c->again = c->snd_una, c->nsacked = c->dups = 0, c->timed_at = 0, c->resend_at = 0;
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
        if (syn && s[i] == 2 && s[i + 1] == 4) c->mss = MIN(MAX(get16(s + i + 2), 64), MSS);
        if (syn && s[i] == 3 && s[i + 1] == 3) c->snd_ws = MIN(s[i + 2], 14), scaled = true;
        i += s[i + 1];
    }
    if (syn && !scaled) c->snd_ws = c->rcv_ws = 0; /* both sides scale or neither */
    if (syn) c->sack = sack;
}
static Tcp *alloc(void)
{
    Tcp *c = kzalloc(sizeof *c);
    uint64_t a = c ? page_alloc(BUF_ORDER) : 0, b = a ? page_alloc(BUF_ORDER) : 0;
    if (!b) {
        if (a) page_free(a, BUF_ORDER);
        kfree(c);
        return nullptr;
    }
    c->sbuf = P2V(a), c->rbuf = P2V(b);
    c->mss = 536, c->rcv_ws = WSCALE, c->sack = true, c->rto = 1000 * MS, c->cwnd = 10 * MSS, c->ssthresh = BUF;
    return c;
}
static void established(Tcp *c)
{
    c->state = ESTABLISHED, c->resend_at = 0, c->tries = 0;
    c->lost = c->again = c->recover = c->snd_una, c->wnd_seq = c->rcv_nxt;
    if (c->parent) { /* a listener's: ready to be accepted */
        Tcp *l = c->parent;
        l->accept[l->naccept++] = c, l->came++;
        wq_wake(&l->cwait, ALL);
    }
    wq_wake(&c->cwait, ALL), wq_wake(&c->wwait, ALL);
}

static void store(Tcp *c, uint32_t off, const uint8_t *data, uint32_t n) /* in the receive buffer, off past what is ready there */
{
    uint32_t at = (c->r_head + c->r_len + off) % BUF, n1 = MIN(n, BUF - at);
    memcpy(c->rbuf + at, data, n1), memcpy(c->rbuf, data + n1, n - n1);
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
    wq_wake(&c->rwait, ALL);
}

void tcp_in(uint32_t src, uint32_t dst, const uint8_t *s, size_t len)
{
    uint8_t pseudo[12];
    put32(pseudo, src), put32(pseudo + 4, dst), put16(pseudo + 8, 6), put16(pseudo + 10, (uint32_t)len);
    if (len < 20 || net_fold(net_sum(s, len, net_sum(pseudo, 12, 0)))) return;
    size_t hl = (s[12] >> 4) * 4u;
    if (hl < 20 || hl > len) return;
    uint16_t sport = get16(s), dport = get16(s + 2);
    uint32_t seq = get32(s + 4), ackn = get32(s + 8), n = (uint32_t)(len - hl), wnd = get16(s + 14);
    uint8_t fl = s[13];
    const uint8_t *data = s + hl;
    spin_acquire(&lock);
    Tcp *c = nullptr, *l = nullptr;
    for (Tcp *x = conns; x && !c; x = x->next) {
        if (x->lport != dport || x->state == CLOSED) continue;
        if (x->state == LISTEN) {
            if (!x->lip || x->lip == dst) l = x;
        } else if (x->rport == sport && x->rip == src && x->lip == dst)
            c = x;
    }
    if (!c && l && !(fl & (RST | ACK)) && (fl & SYN) && l->nchildren < l->backlog && (c = alloc())) { /* somebody wants in */
        c->parent = l, l->nchildren++;
        c->lip = dst, c->rip = src, c->lport = dport, c->rport = sport;
        c->state = SYN_RCVD, c->rcv_nxt = seq + 1, c->snd_una = (uint32_t)rand64(), c->snd_nxt = c->snd_una + 1, c->snd_wnd = wnd;
        options(c, s, hl, true);
        c->next = conns, conns = c;
        segment(c, c->snd_una, SYN | ACK, 0, 0);
        timer(&c->resend_at, now_ns() + c->rto);
        goto out;
    }
    if (!c) { /* nobody's: say so, unless it is itself saying so */
        if (!(fl & RST) && !(l && (fl & (SYN | ACK)) == SYN)) /* (nor if it only found the queue full: it will ask again) */
            emit(dst, src, dport, sport, fl & ACK ? ackn : 0, seq + n + !!(fl & SYN) + !!(fl & FIN), fl & ACK ? RST : RST | ACK, 0, nullptr, 0, nullptr, 0);
        goto out;
    }
    if (c->state == SYN_SENT) {
        if ((fl & ACK) && ackn != c->snd_nxt) {
            if (!(fl & RST)) emit(dst, src, dport, sport, ackn, 0, RST, 0, nullptr, 0, nullptr, 0);
        } else if (fl & RST) {
            if (fl & ACK) finish(c, ECONNREFUSED);
        } else if ((fl & (SYN | ACK)) == (SYN | ACK)) {
            c->rcv_nxt = seq + 1, c->snd_una = ackn;
            options(c, s, hl, true);
            c->snd_wnd = wnd; /* (a SYN's window is never scaled) */
            established(c);
            ack(c);
            output(c, false);
        }
        goto out;
    }
    /* What is before rcv_nxt we have: it is cut off, and the other side told, as it is when it asks with nothing new
       whether we are still there. What is after it is `off` ahead of its turn. */
    bool fin = fl & FIN, bare = !n && !(fl & (SYN | FIN)), want_ack = !bare;
    uint32_t off = 0, room = BUF - c->r_len, old = c->rcv_nxt - seq;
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
            emit(dst, src, dport, sport, ackn, 0, RST, 0, nullptr, 0, nullptr, 0);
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
        wq_wake(&c->wwait, ALL);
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
        if (take && !off)
            store(c, 0, data, take), ready(c, take);
        else if (take && range_add(c->ahead, &c->nahead, seq, seq + take))
            store(c, off, data, take), counts.ahead++;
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
        wq_wake(&c->rwait, ALL);
    }
    if (want_ack) ack(c);
    output(c, false);
out:
    spin_release(&lock);
    poll_notify();
}

/* The clock's part: after a silence everything not acknowledged goes again, from the oldest, after twice as long each time; a closed
   window is asked about; a connection that has only to wait out its end is ended. */
static void ticker(void *)
{
    for (;;) {
        uint64_t f = spin_lock(&lock), now = now_ns();
        bool any = false;
        for (Tcp *c = conns, *next; c; c = next) {
            next = c->next;
            any |= c->resend_at || c->probe_at || c->end_at;
            if (c->end_at && now >= c->end_at) {
                finish(c, 0);
                continue;
            }
            if (c->probe_at && now >= c->probe_at) c->probe_at = 0, output(c, true);
            if (!c->resend_at || now < c->resend_at) continue;
            if (++c->tries > (c->state == SYN_SENT || c->state == SYN_RCVD ? 5 : 9)) {
                abort_conn(c, ETIMEDOUT);
                continue;
            }
            c->rto = MIN(c->rto * 2, 60000 * MS), c->resend_at = now + c->rto;
            if (c->state == SYN_SENT)
                segment(c, c->snd_una, SYN, 0, 0);
            else if (c->state == SYN_RCVD)
                segment(c, c->snd_una, SYN | ACK, 0, 0);
            else {
                if (c->snd_wnd) { /* (what a closed window does not take says nothing of the way there) */
                    if (c->tries == 1) c->ssthresh = MAX((c->snd_nxt - c->snd_una) / 2, 2u * c->mss);
                    c->cwnd = c->mss, c->mode = RESTART, c->recover = c->snd_nxt;
                }
                counts.silences++;
                all_lost(c);
                output(c, true);
            }
        }
        if (any)
            wq_wait(&tick_wait, &lock, now_ns() + 20 * MS, 0);
        else
            tick_idle = true, wq_sleep(&tick_wait, &lock);
        spin_unlock(&lock, f);
        poll_notify();
    }
}
void tcp_init(void) { thread_spawn(ticker, nullptr, "tcp", -1); }

/* ---- for sockets ---- */

Tcp *tcp_new(void)
{
    Tcp *c = alloc();
    if (!c) return nullptr;
    uint64_t f = spin_lock(&lock);
    c->next = conns, conns = c;
    spin_unlock(&lock, f);
    return c;
}
static bool port_used(uint16_t port, uint32_t ip)
{
    for (Tcp *x = conns; x; x = x->next)
        if (x->lport == port && !x->parent && (!x->lip || !ip || x->lip == ip)) return true;
    return false;
}
static long bind_locked(Tcp *c, uint32_t ip, uint16_t port)
{
    static uint16_t next = 49152;
    if (c->lport) return -EINVAL;
    for (int i = 0; !port && i < 16384; i++) {
        uint16_t p = next;
        next = next == 65535 ? 49152 : (uint16_t)(next + 1);
        if (!port_used(p, 0)) port = p;
    }
    if (!port || port_used(port, ip)) return -EADDRINUSE;
    c->lip = ip, c->lport = port;
    return 0;
}
long tcp_bind(Tcp *c, uint32_t ip, uint16_t port)
{
    if (ip && ip >> 24 != 127 && ip != net_src(ip)) return -EADDRNOTAVAIL;
    uint64_t f = spin_lock(&lock);
    long r = bind_locked(c, ip, port);
    spin_unlock(&lock, f);
    return r;
}
long tcp_listen(Tcp *c, int backlog)
{
    uint64_t f = spin_lock(&lock);
    long r = c->state != CLOSED && c->state != LISTEN ? -EINVAL : c->lport ? 0 : bind_locked(c, 0, 0);
    if (!r) c->state = LISTEN, c->backlog = MIN(MAX(backlog, 1), (int)countof(c->accept));
    spin_unlock(&lock, f);
    return r;
}
long tcp_connect(Tcp *c, uint32_t ip, uint16_t port, bool nonblock)
{
    uint32_t from = net_src(ip);
    if (!from) return -ENETUNREACH;
    if (!ip || !port) return -ECONNREFUSED;
    net_reach(ip); /* so that the first segment is not lost to not knowing where to send it */
    uint64_t f = spin_lock(&lock);
    long r = c->state == SYN_SENT ? -EALREADY : c->state != CLOSED || c->err ? -EISCONN : c->lport ? 0 : bind_locked(c, 0, 0);
    if (!r) {
        c->lip = from, c->rip = ip, c->rport = port;
        c->state = SYN_SENT, c->snd_una = (uint32_t)rand64(), c->snd_nxt = c->snd_una + 1;
        segment(c, c->snd_una, SYN, 0, 0);
        timer(&c->resend_at, now_ns() + c->rto);
        if (nonblock) r = -EINPROGRESS;
        while (!r && c->state == SYN_SENT)
            if (wq_wait(&c->cwait, &lock, 0, ATT_SIG | ATT_KILL) == INTERRUPTED) r = -EINTR; /* it goes on; poll says when it is there */
        if (!r && c->state != ESTABLISHED && c->err) r = -c->err, c->err = 0;
    }
    spin_unlock(&lock, f);
    return r;
}
Tcp *tcp_accept(Tcp *l, bool nonblock, long *err)
{
    Tcp *c = nullptr;
    uint64_t f = spin_lock(&lock);
    *err = l->state == LISTEN ? 0 : -EINVAL;
    while (!*err && !l->naccept)
        if (nonblock)
            *err = -EAGAIN;
        else if (wq_wait(&l->cwait, &lock, 0, ATT_SIG | ATT_KILL) == INTERRUPTED)
            *err = -ERESTART;
    if (!*err) {
        c = l->accept[0];
        memmove(l->accept, l->accept + 1, (size_t)--l->naccept * sizeof l->accept[0]);
        c->parent = nullptr, l->nchildren--;
    }
    spin_unlock(&lock, f);
    return c;
}
long tcp_read(Tcp *c, uint64_t ubuf, uint64_t n, bool nonblock)
{
    long r = 0;
    uint64_t f = spin_lock(&lock);
    while (!c->r_len && !c->rcv_fin && !c->err && c->state != CLOSED && !r)
        if (c->state == LISTEN)
            r = -ENOTCONN;
        else if (nonblock)
            r = -EAGAIN;
        else if (wq_wait(&c->rwait, &lock, 0, ATT_SIG | ATT_KILL) == INTERRUPTED)
            r = -ERESTART;
    if (!r && c->r_len && n) {
        uint32_t take = (uint32_t)MIN(n, c->r_len), n1 = MIN(take, BUF - c->r_head);
        if (copy_out(ubuf, c->rbuf + c->r_head, n1) || copy_out(ubuf + n1, c->rbuf, take - n1))
            r = -EFAULT;
        else {
            c->r_head = (c->r_head + take) % BUF, c->r_len -= take, r = take;
            uint32_t free = BUF - c->r_len;
            if (c->state != CLOSED && !c->rcv_fin && (free - c->adv >= BUF / 4 || (c->adv < 2u * MSS && free >= 2u * MSS))) ack(c); /* the window has opened */
        }
    } else if (!r && !c->r_len && c->err && !c->rcv_fin) /* (after the other side's FIN all there was has been read: that is the end, whatever came later) */
        r = -c->err, c->err = 0;
    else if (!r && !c->r_len && c->state == CLOSED && !c->rcv_fin && !c->rip)
        r = -ENOTCONN;
    spin_unlock(&lock, f);
    return r;
}
long tcp_write(Tcp *c, uint64_t ubuf, uint64_t n, bool nonblock)
{
    uint64_t done = 0, f = spin_lock(&lock);
    long r = 0;
    while (done < n && !r) {
        if (c->err)
            r = -c->err, c->err = 0;
        else if (c->state == SYN_SENT || c->state == SYN_RCVD || (c->state == CLOSED && !c->rip) || c->state == LISTEN)
            r = -ENOTCONN;
        else if (c->wr_shut || (c->state != ESTABLISHED && c->state != CLOSE_WAIT))
            r = -EPIPE;
        else if (c->s_len == BUF) {
            c->full++;
            if (nonblock)
                r = -EAGAIN;
            else if (wq_wait(&c->wwait, &lock, 0, ATT_SIG | ATT_KILL) == INTERRUPTED)
                r = -ERESTART;
        } else {
            uint32_t put = (uint32_t)MIN(n - done, BUF - c->s_len), at = (c->s_head + c->s_len) % BUF, n1 = MIN(put, BUF - at);
            if (copy_in(c->sbuf + at, ubuf + done, n1) || copy_in(c->sbuf, ubuf + done + n1, put - n1))
                r = -EFAULT;
            else {
                c->s_len += put, done += put;
                output(c, false);
            }
        }
    }
    spin_unlock(&lock, f);
    return done ? (long)done : r;
}
static void shut(Tcp *c) /* lock held */
{
    if (c->wr_shut || (c->state != ESTABLISHED && c->state != CLOSE_WAIT)) return;
    c->wr_shut = true;
    c->state = c->state == ESTABLISHED ? FIN_WAIT_1 : LAST_ACK;
    output(c, false);
}
TcpCounts tcp_counts(void)
{
    uint64_t f = spin_lock(&lock);
    TcpCounts r = counts;
    spin_unlock(&lock, f);
    return r;
}
void tcp_shutdown(Tcp *c)
{
    uint64_t f = spin_lock(&lock);
    shut(c);
    spin_unlock(&lock, f);
}
void tcp_close(Tcp *c)
{
    uint64_t f = spin_lock(&lock);
    c->orphan = true;
    if (c->state == LISTEN) { /* and everybody who was waiting to be let in */
        for (Tcp *x = conns, *next; x; x = next) {
            next = x->next;
            if (x->parent == c) x->orphan = true, x->parent = nullptr, abort_conn(x, 0);
        }
        unlink(c);
    } else if (c->state == CLOSED || c->state == SYN_SENT)
        unlink(c);
    else if (c->r_len) /* data nobody read: the other side is told that it was not */
        abort_conn(c, 0);
    else {
        shut(c);
        if (c->state == FIN_WAIT_2 && !c->end_at) timer(&c->end_at, now_ns() + 60000 * MS);
    }
    spin_unlock(&lock, f);
}
uint32_t tcp_poll(Tcp *c, uint32_t stamp[2])
{
    uint64_t f = spin_lock(&lock);
    uint32_t m = 0;
    stamp[0] = c->state == LISTEN ? c->came : c->rcv_nxt, stamp[1] = c->full;
    if (c->state == LISTEN)
        m = c->naccept ? POLLIN : 0;
    else {
        bool open = c->state == ESTABLISHED || c->state == CLOSE_WAIT;
        if (c->r_len || c->rcv_fin || c->err || (c->state == CLOSED && c->rip)) m |= POLLIN;
        if ((open && !c->wr_shut && BUF - c->s_len >= MSS) || c->err) m |= POLLOUT;
        if (c->err) m |= POLLERR;
        if (c->rcv_fin || (c->state == CLOSED && c->rip)) m |= POLLRDHUP;
        if ((c->rcv_fin && c->wr_shut) || (c->state == CLOSED && c->rip)) m |= POLLHUP;
    }
    spin_unlock(&lock, f);
    return m;
}
int tcp_error(Tcp *c)
{
    uint64_t f = spin_lock(&lock);
    int e = c->err;
    c->err = 0;
    spin_unlock(&lock, f);
    return e;
}
void tcp_names(Tcp *c, uint32_t *lip, uint16_t *lport, uint32_t *rip, uint16_t *rport)
{
    uint64_t f = spin_lock(&lock);
    *lip = c->lip, *lport = c->lport, *rip = c->state == LISTEN || c->state == SYN_SENT ? 0 : c->rip, *rport = *rip ? c->rport : 0;
    spin_unlock(&lock, f);
}
