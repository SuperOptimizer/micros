/* TCP: connections, as much of them as moves data reliably between two machines that both behave. One lock for all of
   them; a send and a receive buffer of a megabyte each; segments acknowledged as they come; what is lost is sent
   again after a time that follows the round trip, or at once when three acknowledgements say the same thing; a
   congestion window that grows and halves the usual way; window scaling. Not here: selective acknowledgement,
   timestamps, keeping segments that arrive ahead of their turn (they are dropped, and come again), delayed
   acknowledgements, Nagle's algorithm, urgent data, keep-alive.

   Sequence numbers wrap: they are compared by the sign of their difference. A connection's send buffer holds what
   has been written and not yet acknowledged, starting at snd_una; SYN and FIN take a number each and no room. */
#include "k.h"

enum { CLOSED, LISTEN, SYN_SENT, SYN_RCVD, ESTABLISHED, FIN_WAIT_1, FIN_WAIT_2, CLOSE_WAIT, CLOSING, LAST_ACK, TIME_WAIT };
enum { FIN = 1, SYN = 2, RST = 4, PSH = 8, ACK = 16 };
#define BUF_ORDER 8
#define BUF       ((uint32_t)(PAGE << BUF_ORDER))
#define WSCALE    5 /* our window is told in units of 32 bytes */
#define MSS       1460
#define LT(a, b)  ((int32_t)((a) - (b)) < 0)
#define MS        1000000ull
struct Tcp {
    int state, err;
    bool orphan;  /* no process has it: it is freed when it is over */
    bool wr_shut; /* nothing more will be written: a FIN follows the data */
    bool fin_sent, fin_out, rcv_fin; /* fin_out: a FIN has gone at least once, as the number before snd_max */
    uint32_t lip, rip;
    uint16_t lport, rport, mss;
    uint8_t snd_ws, rcv_ws;
    uint32_t snd_una, snd_nxt, snd_max, snd_wnd, rcv_nxt, adv; /* snd_max: the furthest ever sent; adv: the window last told */
    uint32_t cwnd, ssthresh;
    int dups, tries;
    uint8_t *sbuf, *rbuf;
    uint32_t s_head, s_len, r_head, r_len;
    uint64_t rto, resend_at, probe_at, end_at; /* times; 0: not set */
    uint64_t timed_at, srtt, rttvar;           /* one segment's round trip being measured */
    uint32_t timed_seq;
    WaitQ rwait, wwait, cwait;
    Tcp *parent, *accept[64]; /* a listener's connections that are ready, oldest first */
    int naccept, backlog, nchildren;
    Tcp *next;
};
static Spin lock;
static Tcp *conns;
static WaitQ tick_wait;

static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8), p[1] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v) { put16(p, v >> 16), put16(p + 2, v); }

/* One segment out, with no connection behind it needed: what a reset is. */
static void emit(uint32_t lip, uint32_t rip, uint16_t lport, uint16_t rport, uint32_t seq, uint32_t ack, uint8_t flags, uint32_t wnd, const uint8_t *opt,
                 size_t optlen, const uint8_t *data, size_t n)
{
    uint8_t h[32], pseudo[12];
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
    uint8_t data[MSS], opt[8] = {2, 4, MSS >> 8, MSS & 255, 1, 3, 3, WSCALE};
    uint32_t free = BUF - c->r_len, at = (c->s_head + off) % BUF, n1 = MIN(n, BUF - at);
    bool syn = flags & SYN;
    memcpy(data, c->sbuf + at, n1), memcpy(data + n1, c->sbuf, n - n1);
    /* in a SYN the window is in bytes, and the scale is offered; in answer to one, only if the other side offered */
    emit(c->lip, c->rip, c->lport, c->rport, seq, c->rcv_nxt, flags, syn ? free : free >> c->rcv_ws, opt, syn ? (c->state == SYN_RCVD && !c->rcv_ws ? 4 : 8) : 0, data, n);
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

/* Everything that may go now: data the two windows allow, then the FIN if writing is over. */
static void output(Tcp *c, bool probe)
{
    if (c->state != ESTABLISHED && c->state != CLOSE_WAIT && c->state != FIN_WAIT_1 && c->state != CLOSING && c->state != LAST_ACK) return;
    while (!c->fin_sent) {
        uint32_t sent = c->snd_nxt - c->snd_una, left = c->s_len - sent, wnd = MIN(c->snd_wnd, c->cwnd);
        if (probe && !wnd) wnd = 1; /* a byte into a closed window, to be told when it opens */
        uint32_t n = MIN(MIN(left, wnd > sent ? wnd - sent : 0), c->mss);
        bool fin = c->wr_shut && n == left;
        if (!n && !fin) break;
        if (!c->timed_at) c->timed_at = now_ns(), c->timed_seq = c->snd_nxt + n;
        segment(c, c->snd_nxt, ACK | (n == left ? PSH : 0) | (fin ? FIN : 0), sent, n);
        c->snd_nxt += n + fin, c->fin_sent = fin, c->fin_out |= fin;
        if (LT(c->snd_max, c->snd_nxt)) c->snd_max = c->snd_nxt;
        if (!c->resend_at) c->resend_at = now_ns() + c->rto;
        probe = false;
    }
    bool waiting = c->s_len && c->snd_nxt == c->snd_una; /* data, and a window that lets none of it go */
    if (!waiting) c->probe_at = 0;
    if (waiting && !c->probe_at) c->probe_at = now_ns() + c->rto;
}
static void options(Tcp *c, const uint8_t *s, size_t hl, bool syn_ack_or_syn)
{
    bool scaled = false;
    for (size_t i = 20; i < hl && s[i];) {
        if (s[i] == 1) {
            i++;
            continue;
        }
        if (i + 1 >= hl || s[i + 1] < 2 || i + s[i + 1] > hl) break;
        if (s[i] == 2 && s[i + 1] == 4) c->mss = MIN(MAX(get16(s + i + 2), 64), MSS);
        if (s[i] == 3 && s[i + 1] == 3) c->snd_ws = MIN(s[i + 2], 14), scaled = true;
        i += s[i + 1];
    }
    if (syn_ack_or_syn && !scaled) c->snd_ws = c->rcv_ws = 0; /* both sides scale or neither */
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
    c->mss = 536, c->rcv_ws = WSCALE, c->rto = 1000 * MS, c->cwnd = 10 * MSS, c->ssthresh = BUF;
    return c;
}
static void established(Tcp *c)
{
    c->state = ESTABLISHED, c->resend_at = 0, c->tries = 0;
    if (c->parent) { /* a listener's: ready to be accepted */
        Tcp *l = c->parent;
        l->accept[l->naccept++] = c;
        wq_wake(&l->cwait, ALL);
    }
    wq_wake(&c->cwait, ALL), wq_wake(&c->wwait, ALL);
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
        c->state = SYN_RCVD, c->rcv_nxt = seq + 1, c->snd_una = (uint32_t)rand64(), c->snd_nxt = c->snd_max = c->snd_una + 1, c->snd_wnd = wnd;
        options(c, s, hl, true);
        c->next = conns, conns = c;
        segment(c, c->snd_una, SYN | ACK, 0, 0);
        c->resend_at = now_ns() + c->rto;
        wq_wake(&tick_wait, 1);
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
    /* What is before rcv_nxt we have; what is after it is ahead of its turn and comes again. */
    bool want_ack = false, fin = fl & FIN;
    if (seq != c->rcv_nxt) {
        want_ack = n || (fl & (SYN | FIN));
        uint32_t old = c->rcv_nxt - seq;
        if (LT(seq, c->rcv_nxt) && old < n)
            data += old, n -= old, seq = c->rcv_nxt;
        else {
            if (fl & RST) goto out;
            n = 0, fin = false;
        }
    } else if (fl & RST) {
        finish(c, c->state == SYN_RCVD ? ECONNREFUSED : ECONNRESET);
        goto out;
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
    if (LT(c->snd_max, ackn)) { /* of something never sent */
        ack(c);
        goto out;
    }
    uint32_t new_wnd = wnd << c->snd_ws;
    if (LT(c->snd_una, ackn)) {
        if (LT(c->snd_nxt, ackn)) c->snd_nxt = ackn; /* (sending had gone back to the oldest; this much need not go again) */
        uint32_t acked = ackn - c->snd_una;
        bool fin_acked = c->fin_out && ackn == c->snd_max;
        if (fin_acked) c->fin_sent = true;
        uint32_t bytes = MIN(acked - fin_acked, c->s_len);
        c->s_head = (c->s_head + bytes) % BUF, c->s_len -= bytes, c->snd_una = ackn;
        if (c->timed_at && !LT(ackn, c->timed_seq)) { /* a round trip measured: the time to wait before sending again follows it */
            uint64_t r = now_ns() - c->timed_at, d = r > c->srtt ? r - c->srtt : c->srtt - r;
            if (!c->srtt)
                c->srtt = r, c->rttvar = r / 2;
            else
                c->rttvar = (3 * c->rttvar + d) / 4, c->srtt = (7 * c->srtt + r) / 8;
            c->timed_at = 0;
        }
        if (c->srtt) c->rto = MIN(MAX(c->srtt + 4 * c->rttvar, 200 * MS), 60000 * MS);
        if (c->dups >= 3) c->cwnd = c->ssthresh; /* the hole is filled */
        else if (c->cwnd < c->ssthresh) c->cwnd += MIN(acked, c->mss);
        else c->cwnd += MAX((uint32_t)c->mss * c->mss / c->cwnd, 1);
        c->cwnd = MIN(c->cwnd, BUF);
        c->dups = 0, c->tries = 0;
        c->resend_at = c->snd_una == c->snd_nxt ? 0 : now_ns() + c->rto;
        c->snd_wnd = new_wnd;
        wq_wake(&c->wwait, ALL);
        if (fin_acked) {
            if (c->state == FIN_WAIT_1) c->state = FIN_WAIT_2, c->end_at = c->orphan ? now_ns() + 60000 * MS : 0;
            else if (c->state == CLOSING) c->state = TIME_WAIT, c->end_at = now_ns() + 2000 * MS;
            else if (c->state == LAST_ACK) {
                finish(c, 0);
                goto out;
            }
        }
    } else if (ackn == c->snd_una && !n && !fin && new_wnd == c->snd_wnd && c->snd_nxt != c->snd_una) {
        if (++c->dups == 3) { /* the same thing said three times: what follows it arrived, it did not */
            uint32_t flight = c->snd_nxt - c->snd_una, first = MIN(MIN(c->s_len, c->mss), flight);
            c->ssthresh = MAX(flight / 2, 2u * c->mss), c->cwnd = c->ssthresh + 3u * c->mss;
            c->timed_at = 0;
            if (first) segment(c, c->snd_una, ACK, 0, first);
            else if (c->fin_sent) segment(c, c->snd_una, ACK | FIN, 0, 0);
        } else if (c->dups > 3)
            c->cwnd = MIN(c->cwnd + c->mss, BUF);
    } else
        c->snd_wnd = new_wnd;
    if (n && (c->state == ESTABLISHED || c->state == FIN_WAIT_1 || c->state == FIN_WAIT_2)) {
        if (c->orphan) { /* nobody is left to read it */
            abort_conn(c, 0);
            goto out;
        }
        uint32_t take = MIN(n, BUF - c->r_len), at = (c->r_head + c->r_len) % BUF, n1 = MIN(take, BUF - at);
        memcpy(c->rbuf + at, data, n1), memcpy(c->rbuf, data + n1, take - n1);
        c->r_len += take, c->rcv_nxt += take;
        if (take < n) fin = false;
        want_ack = true;
        wq_wake(&c->rwait, ALL);
    } else if (n)
        fin = false, want_ack = true;
    if (fin && !c->rcv_fin) {
        c->rcv_fin = true, c->rcv_nxt++, want_ack = true;
        if (c->state == ESTABLISHED) c->state = CLOSE_WAIT;
        else if (c->state == FIN_WAIT_1) c->state = CLOSING;
        else if (c->state == FIN_WAIT_2) c->state = TIME_WAIT, c->end_at = now_ns() + 2000 * MS;
        wq_wake(&c->rwait, ALL);
    } else if (fin)
        want_ack = true;
    if (want_ack) ack(c);
    output(c, false);
out:
    spin_release(&lock);
    poll_notify();
}

/* The clock's part: a segment nobody acknowledged goes again, from the oldest, after twice as long each time; a closed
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
            c->rto = MIN(c->rto * 2, 60000 * MS), c->resend_at = now + c->rto, c->timed_at = 0, c->dups = 0;
            if (c->state == SYN_SENT)
                segment(c, c->snd_una, SYN, 0, 0);
            else if (c->state == SYN_RCVD)
                segment(c, c->snd_una, SYN | ACK, 0, 0);
            else {
                c->ssthresh = MAX((c->snd_nxt - c->snd_una) / 2, 2u * c->mss), c->cwnd = c->mss;
                c->snd_nxt = c->snd_una, c->fin_sent = false, c->resend_at = 0; /* from the oldest again */
                output(c, true);
            }
        }
        if (any)
            wq_wait(&tick_wait, &lock, now_ns() + 20 * MS, 0);
        else
            wq_sleep(&tick_wait, &lock);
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
        c->state = SYN_SENT, c->snd_una = (uint32_t)rand64(), c->snd_nxt = c->snd_max = c->snd_una + 1;
        segment(c, c->snd_una, SYN, 0, 0);
        c->resend_at = now_ns() + c->rto;
        wq_wake(&tick_wait, 1);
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
    } else if (!r && !c->r_len && c->err)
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
                wq_wake(&tick_wait, 1);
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
    wq_wake(&tick_wait, 1);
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
        if (c->state == FIN_WAIT_2 && !c->end_at) c->end_at = now_ns() + 60000 * MS;
    }
    spin_unlock(&lock, f);
}
uint32_t tcp_poll(Tcp *c)
{
    uint64_t f = spin_lock(&lock);
    uint32_t m = 0;
    if (c->state == LISTEN)
        m = c->naccept ? POLLIN : 0;
    else {
        bool open = c->state == ESTABLISHED || c->state == CLOSE_WAIT;
        if (c->r_len || c->rcv_fin || c->err || (c->state == CLOSED && c->rip)) m |= POLLIN;
        if ((open && !c->wr_shut && BUF - c->s_len >= MSS) || c->err) m |= POLLOUT;
        if (c->err) m |= POLLERR;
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
