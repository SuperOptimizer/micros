/* The network, as much of it as gets a machine with no keyboard and no serial port talked to: Ethernet, ARP, IPv4, ICMP
   echo and UDP over one card, an address by DHCP or from the command line, and on top of them the console over UDP.
   IPv6 goes the same ways, with addresses that are kept as one kind of number for both (k.h's Ip); what is its own is in ndp.c.
   TCP is in tcp.c and what a process opens in sock.c. What is too long for the way goes in pieces, and pieces.c puts together what comes so.

   Frames come in from the card's interrupt and are dealt with there: an ARP question or an echo request is answered on
   the spot, a UDP datagram goes to whoever listens on its port. Everything is big-endian on the wire and is read and
   written a byte at a time.

   On the command line:
     ip=A.B.C.D/N gw=A.B.C.D   the address, the length of the network's part of it, and the way out; without ip=, DHCP
     ip=off                    no address, and nobody asked for one: programs may give it one, as on Linux (ifaces.c). So it is with root=, too,
                               where a whole system starts from a disk, if there is no ip= (ip=dhcp: DHCP all the same)
     dns=A.B.C.D[,A.B.C.D...]  who knows names (up to three); without it, whom DHCP names. Programs do the asking: net_names()
     netcon=A.B.C.D[:PORT]     everything the console says goes there by UDP (port 6666 unless given, from our 6665), and
                               what that machine sends back to port 6665 is typed at the terminal
     offload=off, offload=on   checksums and the cutting up of data into segments are never the card's work; or they are, even with a card
                               (rtl8126.c) of which it is not known that it does them well
     ping=A.B.C.D              four echo requests once there is an address, and what came of them in the log */
#include "k.h"

int net_ncards;
static Nic *nic; /* the first: the one that gets an address from the command line or by DHCP */
static Spin net_lock; /* whom to ask for names, the ARP cache */
static uint32_t my_dns[3];             /* 0: none */
static Ip dns6[3];                     /* and those that a router named, until: */
static uint64_t dns6_until;
static bool dns_said, asking;          /* they are the command line's; DHCP is being asked */
static WaitQ arp_wait, cfg_wait;
static const uint8_t everyone[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
static atomic_uint ip_id;

static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8), p[1] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v) { put16(p, v >> 16), put16(p + 2, v); }
/* The Internet checksum: the sum of the 16-bit words, the carries added back in, inverted. It comes out the same for words read the wrong way
   round, but for its own two bytes, and for four words at a time, if what they carry is added back in as well. */
uint32_t net_sum(const uint8_t *p, size_t n, uint32_t s)
{
    typedef struct [[gnu::packed]] {
        uint64_t v;
    } Four;
    uint64_t a = 0, b = 0;
    for (; n >= 32; p += 32, n -= 32) { /* two sums, neither of which has to wait for the other */
        const Four *w = (const Four *)p;
        a += w[0].v, a += a < w[0].v, b += w[1].v, b += b < w[1].v;
        a += w[2].v, a += a < w[2].v, b += w[3].v, b += b < w[3].v;
    }
    a += b, a += a < b;
    a = (a >> 32) + (a & 0xffffffff);
    for (; n > 1; p += 2, n -= 2) a += (uint32_t)(p[1] << 8 | p[0]);
    if (n) a += p[0];
    while (a >> 16) a = (a & 0xffff) + (a >> 16);
    return s + (uint32_t)(a >> 8 | (a & 255) << 8);
}
uint16_t net_fold(uint32_t s)
{
    while (s >> 16) s = (s & 0xffff) + (s >> 16);
    return (uint16_t)~s;
}
static const char *parse_ip(const char *s, uint32_t *ip) /* "A.B.C.D": where it ends, or null */
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        uint32_t b = 0;
        const char *d = s;
        for (; *s >= '0' && *s <= '9' && b < 256; s++) b = b * 10 + (uint32_t)(*s - '0');
        if (s == d || b > 255 || (i < 3 && *s++ != '.')) return nullptr;
        v = v << 8 | b;
    }
    *ip = v;
    return s;
}
#define sum  net_sum
#define fold net_fold
#define IP(a) (a) >> 24, (a) >> 16 & 255, (a) >> 8 & 255, (a) & 255 /* for %u.%u.%u.%u */
const char *ip_text(char to[IP_TEXT], Ip a) /* as people write it (RFC 5952) */
{
    a = ip_bare(a);
    if (is4(a)) return ksnprintf(to, IP_TEXT, "%u.%u.%u.%u", IP((uint32_t)a)), to;
    uint16_t w[8];
    int from = -1, most = 1;
    size_t n = 0;
    for (int i = 0; i < 8; i++) w[i] = (uint16_t)(a >> (112 - 16 * i));
    for (int i = 0, k; i < 8; i += k + !k) { /* the longest row of noughts is left out */
        for (k = 0; i + k < 8 && !w[i + k]; k++) {}
        if (k > most) most = k, from = i;
    }
    for (int i = 0; i < 8; i++)
        if (i == from) n += (size_t)ksnprintf(to + n, IP_TEXT - n, i + most == 8 ? "::" : ":"), i += most - 1;
        else n += (size_t)ksnprintf(to + n, IP_TEXT - n, "%s%x", i ? ":" : "", w[i]);
    return to;
}

/* ---- ARP: who has this address (IPv6 asks in another way: ndp.c; what is known is kept here, too) ---- */

typedef struct {
    Ip ip;
    Nic *nic;
    uint8_t mac[6];
    uint64_t when, asked;
} Arp;
static Arp arps[64];
static void arp_learn(Nic *n, Ip ip, const uint8_t *mac, bool add) /* net_lock held; add: even if we never asked about it */
{
    Arp *e = nullptr, *old = &arps[0];
    for (unsigned i = 0; i < countof(arps) && !e; i++) {
        if (arps[i].ip == ip && arps[i].nic == n) e = &arps[i];
        if (arps[i].when < old->when) old = &arps[i];
    }
    if (!e && !add) return;
    if (!e) e = old, e->asked = 0;
    e->ip = ip, e->nic = n, e->when = now_ns() + 1; /* (0 is an empty place) */
    memcpy(e->mac, mac, 6);
    wq_wake(&arp_wait, ALL);
}
void net_learn(Nic *n, Ip ip, const uint8_t *mac, bool add)
{
    if (mac[0] & 1) return;
    uint64_t f = spin_lock(&net_lock);
    arp_learn(n, ip, mac, add);
    spin_unlock(&net_lock, f);
}
static void arp_send(Nic *n, int op, const uint8_t *to, uint32_t sip, uint32_t tip, const uint8_t *tmac)
{
    if (n->bare) return;
    uint8_t f[42];
    memcpy(f, to, 6), memcpy(f + 6, n->mac, 6);
    put16(f + 12, 0x0806);
    put16(f + 14, 1), put16(f + 16, 0x0800), f[18] = 6, f[19] = 4, put16(f + 20, (uint32_t)op);
    memcpy(f + 22, n->mac, 6), put32(f + 28, sip);
    memcpy(f + 32, tmac, 6), put32(f + 38, tip);
    net_frame(n, f, sizeof f);
}
static void who_has(Nic *n, Ip src, Ip ip)
{
    static const uint8_t nobody[6];
    is4(ip) ? arp_send(n, 1, everyone, (uint32_t)src, (uint32_t)ip, nobody) : ndp_ask(n, src, ip, nullptr);
}
static void arp_in(Nic *n, const uint8_t *f, size_t len)
{
    const uint8_t *a = f + 14;
    if (len < 42 || get16(a) != 1 || get16(a + 2) != 0x0800 || a[4] != 6 || a[5] != 4) return;
    uint32_t sip = get32(a + 14), tip = get32(a + 24);
    bool mine = tip >> 24 != 127 && net_to(ip4(tip)) == 2;
    if (sip) net_learn(n, ip4(sip), a + 8, mine);
    if (mine && get16(a + 6) == 1) arp_send(n, 2, a + 8, tip, sip, a + 8);
}
size_t arp_list(int i, Ip *ip, uint8_t mac[6], int *card)
{
    size_t n = 0;
    uint64_t f = spin_lock(&net_lock);
    for (unsigned k = 0; k < countof(arps) && !n; k++)
        if (arps[k].when && arps[k].nic->net == net_now() && !i--) *ip = arps[k].ip, *card = arps[k].nic->index, memcpy(mac, arps[k].mac, 6), n = 6;
    spin_unlock(&net_lock, f);
    return n;
}
void arp_forget(const Nic *n)
{
    uint64_t f = spin_lock(&net_lock);
    for (unsigned k = 0; k < countof(arps); k++)
        if (arps[k].nic == n) arps[k] = (Arp){0};
    spin_unlock(&net_lock, f);
}
/* The Ethernet address to send to for an IP address: the machine itself if it is on our network, else the gateway.
   With `wait`, a thread asks and sleeps until told, three times a second apart; without, it asks and gives up. */
static Arp *arp_find(const Nic *n, Ip ip) /* net_lock held */
{
    for (unsigned i = 0; i < countof(arps); i++)
        if (arps[i].when && arps[i].ip == ip && arps[i].nic == n) return &arps[i];
    return nullptr;
}
static bool arp_get(const NetWay *w, uint8_t *mac, bool wait)
{
    Ip hop = w->hop;
    if (w->all || w->nic->bare) return memcpy(mac, everyone, 6), true;
    if (ip_wide(hop)) {
        bool four = is4(hop);
        mac[0] = four ? 1 : 0x33, mac[1] = four ? 0 : 0x33, mac[2] = four ? 0x5e : (uint8_t)(hop >> 24), mac[3] = (uint8_t)(hop >> 16) & (four ? 127 : 255), mac[4] = (uint8_t)(hop >> 8), mac[5] = (uint8_t)hop;
        return true;
    }
    uint64_t f = spin_lock(&net_lock);
    for (int asked = 0;;) {
        Arp *e = arp_find(w->nic, hop);
        uint64_t now = now_ns();
        if (e) { /* an old answer is used, and asked about again */
            bool again = now - e->when > 30000000000 && now - e->asked > 1000000000;
            memcpy(mac, e->mac, 6);
            if (again) e->asked = now;
            spin_unlock(&net_lock, f);
            if (again) who_has(w->nic, w->src, hop);
            return true;
        }
        if (asked == (wait ? 3 : 1)) break;
        asked++;
        spin_unlock(&net_lock, f);
        who_has(w->nic, w->src, hop);
        f = spin_lock(&net_lock);
        if (wait && !arp_find(w->nic, hop)) wq_wait(&arp_wait, &net_lock, now_ns() + 1000000000, 0);
    }
    spin_unlock(&net_lock, f);
    return false;
}

/* ---- IP ---- */

/* Datagrams to ourselves never reach a card: they wait here for a thread to bring them in, as an interrupt would have
   (whoever sent one may hold a lock that its arrival wants). There is a queue and a thread for each processor, up to
   eight; which one it is comes from the ports, so what belongs together stays in order. */
typedef struct Looped {
    struct Looped *next;
    NetNs *net; /* whose; with a reference */
    Nic *to;    /* or a whole frame, for that card */
    int card; /* at which its addresses mean what they do */
    size_t len;
    uint8_t ip[];
} Looped;
typedef struct {
    Spin lock;
    WaitQ wait;
    Looped *head, **tail;
} Loop;
static Loop loops[8];
static unsigned nloops;
uint32_t net_loop_bad;
typedef struct {
    Nic *nic;
    const uint8_t *mac;
} Via; /* a machine beside us: where something came from, or is to go whatever the routes are */
static void ip_in(const uint8_t *ip, size_t len, const Via *from, int card, bool good);
static atomic_int nframes; /* that wait for such a card */
static void looper(void *arg)
{
    for (Loop *q = arg;;) {
        uint64_t f = spin_lock(&q->lock);
        while (!q->head) wq_sleep(&q->wait, &q->lock);
        Looped *first = q->head, **end = &first;
        for (int i = 0; i < 32 && *end; i++) end = &(*end)->next; /* as many at once as an interrupt might find */
        if (!(q->head = *end)) q->tail = &q->head;
        *end = nullptr;
        spin_release(&q->lock);
        for (Looped *l = first; l; l = l->next) {
            if (l->to) {
                net_rx(l->to, l->ip, l->len, false);
                continue;
            }
            NetNs *was = net_enter(l->net);
            if (atomic_load_explicit(&packet_taps, memory_order_relaxed)) packet_loop(l->ip, l->len);
            atomic_fetch_add_explicit(&l->net->looped[0], l->len, memory_order_relaxed), atomic_fetch_add_explicit(&l->net->looped[1], 1, memory_order_relaxed);
            ip_in(l->ip, l->len, nullptr, l->card, false), net_enter(was); /* interrupts stay off: this is the card's, as far as the protocols can tell */
        }
        net_rx_end();
        irq_restore(f);
        for (Looped *next; first; first = next) {
            next = first->next;
            if (first->net) net_put(first->net);
            else atomic_fetch_sub(&nframes, 1);
            kfree(first);
        }
    }
}
size_t net_gather(uint8_t *to, size_t cap, const Piece *p, int np)
{
    size_t n = 0;
    for (; np--; n += p->n, p++) {
        if (p->n > cap - n) return 0;
        memcpy(to + n, p->p, p->n);
    }
    return n;
}
/* The sum of a header and of the data that follows it in np pieces, of which any may start in the middle of a word. */
static uint32_t sum_all(const uint8_t *hdr, size_t hlen, const Piece *p, int np, uint32_t s)
{
    size_t at = 0;
    for (s = sum(hdr, hlen, s); np--; at += p->n, p++) {
        uint32_t one = sum(p->p, p->n, 0);
        s += at & 1 ? one >> 8 | (one & 255) << 8 : one;
    }
    return s;
}
int net_frame(Nic *n, const uint8_t *f, size_t len)
{
    if (!n->on || !n->up) return -1;
    if (atomic_load_explicit(&packet_taps, memory_order_relaxed)) packet_frame(n, f, len, false, true);
    return n->send(n, &(Piece){f, len}, 1, nullptr, false);
}
uint32_t net_pseudo(Ip src, Ip dst, uint8_t proto, size_t len) /* (IPv4's gives the same: what is before it here adds up to nothing) */
{
    uint64_t s = proto + len;
    for (src = ip_bare(src), dst = ip_bare(dst); src || dst; src >>= 32, dst >>= 32) s += (uint64_t)(uint32_t)src + (uint32_t)dst;
    s = (s & 0xffff) + (s >> 16 & 0xffff) + (s >> 32);
    return (uint32_t)s;
}
static int loop_in(const Piece *p, int np, size_t len, int card, unsigned queue, bool ahead) /* one to ourselves */
{
    Looped *l = kmalloc(sizeof *l + len);
    if (!l) return -1;
    l->next = nullptr, l->len = len, l->card = card, l->to = nullptr, l->net = net_ref(net_now());
    net_gather(l->ip, len, p, np);
    Loop *q = &loops[queue % nloops];
    uint64_t fl = spin_lock(&q->lock);
    if (ahead && q->head)
        l->next = q->head, q->head = l;
    else
        *q->tail = l, q->tail = &l->next;
    wq_wake(&q->wait, 1);
    spin_unlock(&q->lock, fl);
    return 0;
}
int net_queue(Nic *to, const Piece *p, int np)
{
    enum { MOST = 4096 };
    size_t len = 0;
    for (int i = 0; i < np; i++) len += p[i].n;
    Looped *l = atomic_load(&nframes) < MOST ? kmalloc(sizeof *l + len) : nullptr;
    if (!l) return -1;
    *l = (Looped){.to = to, .len = len};
    net_gather(l->ip, len, p, np);
    atomic_fetch_add(&nframes, 1);
    Loop *q = &loops[((uintptr_t)to >> 8) % nloops];
    uint64_t fl = spin_lock(&q->lock);
    *q->tail = l, q->tail = &l->next;
    wq_wake(&q->wait, 1);
    spin_unlock(&q->lock, fl);
    return 0;
}
/* One datagram: the protocol's own header (60 bytes at most), then its data in np pieces (NET_PIECES at most). To `via` if given, else to wherever the routes and ARP say.
   TCP's checksum is done here, or by the card, which can also make several segments of one with more data than mss. 0, or -1. */
enum { WAIT = NET_WAIT, MORE = NET_MORE };
static size_t part_of(uint8_t *to, size_t n, const Piece *p, int np, size_t off) /* n bytes of them all from `off` on */
{
    size_t done = 0;
    for (; np-- && done < n; p++) {
        if (off >= p->n) {
            off -= p->n;
            continue;
        }
        size_t c = MIN(p->n - off, n - done);
        memcpy(to + done, (const uint8_t *)p->p + off, c), done += c, off = 0;
    }
    return done;
}
/* A datagram that is too long for the way, in pieces. f: Ethernet's head and IP's; p: what follows them, `len` bytes. */
static int parts_out(Nic *n, const uint8_t *f, size_t il, const Piece *p, int np, size_t len, uint32_t mtu, int how)
{
    const bool four = il == 20;
    const size_t head = il + (four ? 0 : 8), most = (mtu - head) & ~7ull;
    const uint32_t id = (uint32_t)rand64();
    uint8_t *b = kmalloc(14 + head + most), *ip = b + 14;
    int r = b ? 0 : -1;
    for (size_t off = 0, k; !r && off < len; off += k) {
        const bool more = len - off > most;
        k = more ? most : len - off;
        memcpy(b, f, 14 + il);
        if (four) put16(ip + 2, (uint32_t)(20 + k)), put16(ip + 6, (uint32_t)(off / 8) | (more ? 0x2000 : 0)), put16(ip + 10, 0), put16(ip + 10, fold(sum(ip, 20, 0)));
        else ip[40] = ip[6], ip[41] = 0, ip[6] = 44, put16(ip + 4, (uint32_t)(8 + k)), put16(ip + 42, (uint32_t)off | more), put32(ip + 44, id);
        part_of(ip + head, k, p, np, off);
        if (atomic_load_explicit(&packet_taps, memory_order_relaxed)) packet_frame(n, b, 14 + head + k, false, true);
        r = n->send(n, &(Piece){b, 14 + head + k}, 1, nullptr, more || (how & MORE));
    }
    kfree(b);
    return r;
}
static int ip_out(Ip src, Ip dst, const Via *via, uint8_t proto, uint8_t ttl, const uint8_t *hdr, size_t hlen, const Piece *data, int np, uint32_t mss, int how)
{
    bool four = is4(dst);
    const size_t il = four ? 20 : 40;
    const uint8_t tos = (uint8_t)((unsigned)how / NET_TOS);
    uint8_t f[14 + 40 + 60], *ip = f + 14;
    Piece p[NET_PIECES + 1] = {{f, 14 + il + hlen}};
    size_t len = 0;
    NetWay w = {.nic = via ? via->nic : nullptr, .card = via ? via->nic->index : 0};
    if (hlen > 60 || np > NET_PIECES || is4(src) != four || (!via && !(four && NET_CARD_OF(how) && ip_wide(dst) ? net_way_by(NET_CARD_OF(how), dst, &w) : net_way(dst, &w)))) return -1;
    Nic *n = w.nic;
    bool self = !n;
    for (int i = 0; i < np; i++) p[i + 1] = data[i], len += data[i].n;
    bool cut = proto == 6 && len > mss, card = proto == 6 && !self && n->sums && (four || n->six) && 14 + il + hlen + len >= 60;
    uint32_t mtu = self ? 65535 : n->mtu;
    if (!self && proto != 6 && il + hlen + len > 576) mtu = MIN(mtu, net_mtu(dst)); /* (what a router said) */
    const bool parts = proto != 6 && !self && il + hlen + len > mtu;
    if (cut ? !card || len > n->most : hlen + len > (self || parts ? 65515 : mtu - il)) return -1;
    if (four) {
        ip[0] = 0x45, ip[1] = tos, put16(ip + 2, (uint32_t)(20 + hlen + len));
        put16(ip + 4, atomic_fetch_add(&ip_id, 1)), put16(ip + 6, 0x4000); /* not to be fragmented */
        ip[8] = ttl, ip[9] = proto, put16(ip + 10, 0);
        put32(ip + 12, (uint32_t)src), put32(ip + 16, (uint32_t)dst);
        put16(ip + 10, fold(sum(ip, 20, 0)));
    } else {
        put32(ip, 6u << 28 | (uint32_t)tos << 20), put16(ip + 4, (uint32_t)(hlen + len));
        ip[6] = proto, ip[7] = ttl;
        ip_store(ip + 8, ip_bare(src)), ip_store(ip + 24, ip_bare(dst));
    }
    memcpy(ip + il, hdr, hlen);
    if (proto == 6) {
        uint32_t s = net_pseudo(src, dst, 6, hlen + len);
        put16(ip + il + 16, card ? ~(uint32_t)fold(s) : fold(sum_all(hdr, hlen, data, np, s)));
    }
    unsigned queue = hlen < 8 ? 0 : hdr[1] ^ hdr[3]; /* (the ports are the first four bytes, or it does not matter) */
    if (self) {
        uint64_t luck = proto == 6 && net_loop_bad ? rand64() % net_loop_bad : 2;
        p[0] = (Piece){ip, il + hlen};
        return luck ? loop_in(p, np + 1, il + hlen + len, ip_card(dst) ? ip_card(dst) : ip_card(src), queue, luck == 1) : 0;
    }
    if (!n->on || !n->up) return -1;
    if (via)
        memcpy(f, via->mac, 6);
    else if (!arp_get(&w, f, how & WAIT))
        return -1;
    memcpy(f + 6, n->mac, 6);
    put16(f + 12, four ? 0x0800 : 0x86dd);
    if (ip_wide(dst) && !(how & NET_QUIET) && (proto == 17 || proto == 136 || (proto == 58 && hdr[0] < 130)) && net_to(dst) == 1) /* whoever here is in that group hears it, too */
        p[0] = (Piece){ip, il + hlen}, loop_in(p, np + 1, il + hlen + len, w.card, queue, false), p[0] = (Piece){f, 14 + il + hlen};
    if (parts) return p[0] = (Piece){hdr, hlen}, parts_out(n, f, il, p, np + 1, hlen + len, mtu, how);
    Rest rest = {(uint16_t)(14 + il), 16, (uint16_t)(14 + il + hlen), cut ? (uint16_t)mss : 0};
    if (atomic_load_explicit(&packet_taps, memory_order_relaxed)) { /* somebody watches: as it would look if the card did nothing */
        size_t all = 14 + il + hlen + len;
        uint8_t *whole = kmalloc(all);
        if (whole && net_gather(whole, all, p, np + 1)) packet_frame(n, whole, all, card, true);
        kfree(whole);
    }
    return n->send(n, p, np + 1, card ? &rest : nullptr, how & MORE);
}
int ip_send(Ip src, Ip dst, const uint8_t *hdr, size_t hlen, const Piece *p, int np, uint32_t mss, bool more)
{
    return ip_out(src, dst, nullptr, 6, 64, hdr, hlen, p, np, mss, more ? MORE : 0);
}
int net_via(Nic *n, const uint8_t *mac, Ip src, Ip dst, uint8_t proto, uint8_t ttl, const uint8_t *data, size_t len)
{
    size_t h = MIN(len, 8);
    return ip_out(src, dst, n ? &(Via){n, mac} : nullptr, proto, ttl, data, h, &(Piece){data + h, len - h}, 1, 0, 0);
}
int net_proto(Ip src, Ip dst, uint8_t proto, uint8_t ttl, const void *data, size_t len)
{
    if (ip_any(src)) src = net_src(dst);
    return src ? ip_out(src, dst, nullptr, proto, ttl, data, MIN(len, 8), &(Piece){(const uint8_t *)data + MIN(len, 8), len - MIN(len, 8)}, 1, 0, WAIT) : -1;
}
void ip_push(void)
{
    NetIf i;
    if (net_ncards == 1 && nic && net_now() == &net0 && atomic_load(&net0.nnics) == 1) nic->push(nic);
    else
        for (int k = 2; net_from(&k, &i); k++) i.nic->push(i.nic);
}
bool net_reach(Ip dst) /* a thread, before it sends there without waiting: asks whose the address is, and waits to be told */
{
    uint8_t mac[6];
    NetWay w;
    return net_way(dst, &w) && (!w.nic || (w.nic->on && w.nic->up && arp_get(&w, mac, true)));
}

typedef struct Port {
    struct Port *next;
    const NetNs *net;
    Ip ip;
    uint16_t port;
    bool share, six, lite;
    UdpFn fn;
    void *arg;
} Port;
static Port *ports[256]; /* by the port's low byte; the last to come first */
static Spin doors;       /* that; held while somebody is told, so that who leaves is not told any more */
int udp_listen(Ip ip, uint16_t port, UdpFn fn, void *arg, bool share, bool six, bool lite) /* ip 0: at all our addresses, six: of IPv6's; port 0: any that is free; the port, or -1 */
{
    static uint16_t next = 49152;
    Port *p = kmalloc(sizeof *p);
    if (!p) return -1;
    uint64_t f = spin_lock(&doors);
    int r = -1;
    for (int tries = port ? 1 : 16384; tries-- && r < 0;) {
        uint16_t want = port ? port : next;
        if (!port) next = next == 65535 ? 49152 : (uint16_t)(next + 1);
        bool taken = false;
        for (Port *o = ports[want & 255]; o; o = o->next)
            if (o->port == want && o->lite == lite && o->net == net_now() && ip_clash(ip, six, o->ip, o->six) && !(port && share && o->share)) taken = true;
        if (!taken) *p = (Port){ports[want & 255], net_now(), ip, want, share, six, lite, fn, arg}, ports[want & 255] = p, r = want;
    }
    spin_unlock(&doors, f);
    if (r < 0) kfree(p);
    return r;
}
void udp_unlisten(void *arg, uint16_t port)
{
    Port *gone = nullptr;
    uint64_t f = spin_lock(&doors);
    for (Port **p = &ports[port & 255]; *p; p = &(*p)->next)
        if ((*p)->port == port && (*p)->arg == arg) {
            gone = *p, *p = gone->next;
            break;
        }
    spin_unlock(&doors, f);
    kfree(gone);
}
/* Who has that port is told: the one that asked for this very address before the one that takes any, and of a datagram to everybody all of them. */
static bool udp_tell(bool lite, Ip at, uint16_t port, bool all, Ip src, uint16_t sport, const uint8_t *data, size_t len, unsigned how)
{
    bool told = false;
    uint64_t f = spin_lock(&doors);
    for (int exact = 1; exact >= 0; exact--)
        for (Port *p = ports[port & 255]; p && (all || !told); p = p->next)
            if (p->port == port && p->lite == lite && p->net == net_now() && (exact ? p->ip == at : ip_any(p->ip) && ip_takes(p->ip, p->six, at))) p->fn(p->arg, src, sport, data, len, at, how), told = true;
    spin_unlock(&doors, f);
    return told;
}
void net_refused(Ip src, uint16_t sport, Ip dst, uint16_t dport) { udp_tell(false, src, sport, false, dst, dport, nullptr, 0, 0); }
static int udp_out(Ip src, Ip dst, const Via *via, uint16_t sport, uint16_t dport, const void *data, size_t len, uint8_t ttl, int how, int cover /* UDP-Lite: how much the checksum is of, from the head on, 0: all; -1: it is plain UDP */)
{
    uint8_t u[8];
    const uint8_t proto = cover < 0 ? 17 : 136;
    if (len > 65507) return -1;
    if (cover > 0) cover = (int)MIN((size_t)MAX(cover, 8), 8 + len);
    put16(u, sport), put16(u + 2, dport), put16(u + 4, cover < 0 ? (uint32_t)(8 + len) : (uint32_t)cover), put16(u + 6, 0);
    uint16_t c = fold(sum(data, cover > 0 ? (size_t)cover - 8 : len, sum(u, 8, net_pseudo(src, dst, proto, 8 + len))));
    put16(u + 6, c ? c : 0xffff); /* (0 would say "no checksum") */
    return ip_out(src, dst, via, proto, ttl, u, 8, &(Piece){data, len}, 1, 0, how);
}
int udp_send(Ip src, Ip dst, uint16_t sport, uint16_t dport, const void *data, size_t len, uint8_t ttl, int how, int cover) /* src any: the address we would speak to it from */
{
    NetWay w;
    if (ip_any(src)) src = NET_CARD_OF(how) && is4(dst) && ip_wide(dst) ? net_way_by(NET_CARD_OF(how), dst, &w) ? w.src : 0 : net_src(dst);
    return src ? udp_out(src, dst, nullptr, sport, dport, data, len, ttl, how, cover) : -1;
}
static void udp_in(Ip src, Ip dst, const uint8_t *ip, const Via *from, const uint8_t *u, size_t len, bool ours, bool one /* it is to us, and not to everybody */, bool good, bool lite)
{
    if (len < 8 || (get16(u + 4) < 8 && !(lite && !get16(u + 4))) || get16(u + 4) > len) return;
    const size_t cover = get16(u + 4) ? get16(u + 4) : len; /* (of UDP-Lite's what the checksum is of; how long it is IP says) */
    if (!lite) len = cover;
    if ((lite || !is4(dst)) && !get16(u + 6)) return; /* (these have to have a checksum) */
    if (lite ? fold(sum(u, cover, net_pseudo(src, dst, 136, len))) : !good && get16(u + 6) && fold(sum(u, len, net_pseudo(src, dst, 17, len)))) return;
    uint16_t port = get16(u + 2);
    if (!ours && !(port == 68 && asking && !net_primary())) return; /* (the answer to a request for an address comes to the one we do not have yet) */
    const unsigned part = lite && cover < len ? (unsigned)cover << 16 : 0;
    if (udp_tell(lite, dst, port, !one, src, get16(u), u + 8, len - 8, part | (is4(dst) ? ip[8] | (unsigned)ip[1] << 8 : ip[7] | (get16(ip) >> 4 & 0xffu) << 8))) return;
    if (one && net_to(src) == 2) udp_tell(lite, src, get16(u), false, dst, port, nullptr, 0, 0); /* nobody is there: one of ours hears so at once, */
    else if (one && ip_self(dst) == ip_self(src) && src) { /* and others by ICMP: the datagram's head back to them */
        bool four = is4(dst);
        size_t il = four ? 20 : 40;
        uint8_t m[8 + 40 + 8] = {four ? 3 : 1, four ? 3 : 4};
        memcpy(m + 8, ip, il), memcpy(m + 8 + il, u, 8);
        put16(m + 2, fold(sum(m, 16 + il, four ? 0 : net_pseudo(dst, src, 58, 16 + il))));
        ip_out(dst, src, from, four ? 1 : 58, 64, m, 8, &(Piece){m + 8, il + 8}, 1, 0, 0);
    }
}

static struct {
    Spin lock;
    WaitQ wait;
    uint16_t id, seq;
    bool got;
} pinged;
static void icmp_in(Ip src, Ip dst, const Via *from, const uint8_t *m, size_t len)
{
    if (len < 8 || fold(sum(m, len, 0))) return;
    if (m[0] == 3 && len >= 8 + 28 && m[8] == 0x45) { /* it did not get there: it brings the head of what was sent */
        Ip us = ip4(get32(m + 8 + 12)), to = ip4(get32(m + 8 + 16));
        if (m[1] == 3 && m[8 + 9] == 17) net_refused(us, get16(m + 28), to, get16(m + 30)); /* nobody at that port */
        if (m[1] == 4 && get16(m + 6) && net_to(us) == 2 && !ip_self(to)) { /* too big */
            net_too_big(to, get16(m + 6));
            if (m[8 + 9] == 6) tcp_too_big(us, to, m + 28, net_mtu(to));
        }
    }
    if (m[1]) return;
    if (m[0] == 8) { /* an echo request: the same back, to the very card it came from */
        uint8_t h[8];
        memcpy(h, m, 8);
        h[0] = 0, put16(h + 2, 0);
        put16(h + 2, fold(sum(m + 8, len - 8, sum(h, 8, 0))));
        ip_out(dst, src, from, 1, 64, h, 8, &(Piece){m + 8, len - 8}, 1, 0, 0);
    } else if (m[0] == 0) { /* an answer to one of ours */
        spin_acquire(&pinged.lock);
        if (get16(m + 4) == pinged.id && get16(m + 6) == pinged.seq) pinged.got = true, wq_wake(&pinged.wait, ALL);
        spin_release(&pinged.lock);
    }
}

static void ip6_in(const uint8_t *ip, size_t len, const Via *from, int card, bool good)
{
    if (len < 40) return;
    size_t total = 40u + get16(ip + 4), at = 40;
    uint8_t what = ip[6];
    Ip src = ip_on(ip_load(ip + 8), card), dst = ip_on(ip_load(ip + 24), card);
    if (total > len || is4(src) || is4(dst) || ip_wide(src) || (from && (ip_self(src) || ip_self(dst)))) return;
    int to = net_to(dst);
    if (!to) return;
    size_t said = 6; /* where it says what is next */
    while (what == 0 || what == 60 || what == 43 || what == 44) { /* what may be said between the two heads: nothing of it matters here, but for a piece of a datagram, and a way on */
        if (at + 8 > total || (what == 43 && ip[at + 3])) return;
        if (what == 44 && (get16(ip + at + 2) & 0xfff9)) { /* the whole looks as if it had never been in pieces */
            uint8_t head[128], *whole;
            size_t n;
            if (at > sizeof head) return;
            memcpy(head, ip, at), head[said] = ip[at];
            if (!(whole = pieces_add(src, dst, get32(ip + at + 4), 0, head, at, ip + at + 8, get16(ip + at + 2) & 0xfff8, total - at - 8, ip[at + 3] & 1, &n))) return;
            if (n - 40 <= 65535) put16(whole + 4, (uint32_t)(n - 40)), ip6_in(whole, n, from, card, false);
            return kfree(whole);
        }
        said = at, what = ip[at], at += ip[at + 1] * (what == 44 ? 0u : 8u) + 8;
        good = false;
    }
    if (at > total) return;
    const uint8_t *m = ip + at;
    size_t n = total - at;
    if (what == 58 && (n < 8 || fold(sum(m, n, net_pseudo(src, dst, 58, n))))) return;
    if (atomic_load_explicit(&packet_raws, memory_order_relaxed)) packet_ip(src, dst, what, ip[7], ip, at, total);
    if (what == 17 || what == 136) udp_in(src, dst, ip, from, m, n, true, to == 2, good, what == 136);
    if (what == 58) icmp6_in(src, dst, ip[7], from ? from->nic : nullptr, from ? from->mac : nullptr, m, n, to == 2);
    if (what == 6 && to == 2) tcp_in(src, dst, m, n, good);
}
static void ip_in(const uint8_t *ip, size_t len, const Via *from /* null: ourselves */, int card, bool good)
{
    if (len && ip[0] >> 4 == 6) return ip6_in(ip, len, from, card, good);
    if (len < 20 || ip[0] >> 4 != 4) return;
    size_t hl = (ip[0] & 15) * 4u, total = get16(ip + 2);
    if (hl < 20 || total < hl || total > len || fold(sum(ip, hl, 0))) return;
    Ip src = ip4(get32(ip + 12)), dst = ip4(get32(ip + 16));
    int to = from && ip_self(dst) ? 0 : net_to(dst);
    bool mine = to == 2, all = to == 1;
    if (get16(ip + 6) & 0x3fff) { /* a piece of a datagram */
        size_t n;
        uint8_t *whole = to ? pieces_add(src, dst, get16(ip + 4), ip[9], ip, hl, ip + hl, (get16(ip + 6) & 0x1fffu) * 8, total - hl, ip[6] & 0x20, &n) : nullptr;
        if (whole && n <= 65535) {
            const size_t h = (whole[0] & 15) * 4u;
            put16(whole + 2, (uint32_t)n), put16(whole + 6, 0), put16(whole + 10, 0), put16(whole + 10, fold(sum(whole, h, 0)));
            ip_in(whole, n, from, card, false);
        }
        return kfree(whole);
    }
    if (mine && atomic_load_explicit(&packet_raws, memory_order_relaxed)) packet_ip(src, dst, ip[9], ip[8], ip, hl, total);
    if (ip[9] == 17 || ip[9] == 136) udp_in(src, dst, ip, from, ip + hl, total - hl, mine || all, mine, good, ip[9] == 136);
    if (ip[9] == 1 && mine) icmp_in(src, dst, from, ip + hl, total - hl);
    if (ip[9] == 2 && all && from && ip[8] == 1) igmp_in(from->nic, ip + hl, total - hl);
    if (ip[9] == 6 && mine) tcp_in(src, dst, ip + hl, total - hl, good);
}
static void rx(Nic *n, const uint8_t *f, size_t len, bool good)
{
    if (len < 14 || !n->on) return;
    n->count[NET_IN] += len, n->count[NET_INS]++;
    if (atomic_load_explicit(&packet_taps, memory_order_relaxed)) packet_frame(n, f, len, good, false);
    uint16_t type = get16(f + 12);
    if (type == 0x0806) arp_in(n, f, len);
    if ((type == 0x0800 || type == 0x86dd) && len > 14 && (f[14] >> 4 == 4) == (type == 0x0800)) ip_in(f + 14, len - 14, &(Via){n, f + 6}, n->index, good);
}
void net_rx(Nic *n, const uint8_t *f, size_t len, bool good) /* from the card, in its interrupt */
{
    NetNs *net = net_of(n), *was = net_enter(net);
    if (net) rx(n, f, len, good);
    net_enter(was), net_put(net);
}
void net_rx_end(void) { tcp_in_end(); }

/* ---- an address ---- */

static void configure(uint32_t ip, uint32_t mask, uint32_t gw, const char *how)
{
    static uint32_t was[3]; /* (only one thread does this) */
    if (ip == was[0] && mask == was[1] && gw == was[2]) return;
    NetAddr a = {.ip = ip4(ip), .mask = ip_mask4(mask), .bcast = mask >= ~1u ? 0 : ip4(ip | ~mask), .flags = 0x80, .valid = ~0u, .preferred = ~0u, .card = nic->index};
    memcpy(a.label, nic->ifname, sizeof a.label);
    net_if_set(nic->index, nullptr, 1, 0);
    if (was[0]) net_addr_drop(nic->index, ip4(was[0]), ip_mask4(was[1]));
    net_addr_set(&a, 0x400);
    if (gw) net_route_set((NetRoute){.dst = ip4(0), .mask = ip_mask4(0), .gw = ip4(gw), .card = nic->index, .proto = 3 /* boot */, .type = 1, .flags = 4 /* wherever it is */}, 0x500);
    was[0] = ip, was[1] = mask, was[2] = gw;
    uint64_t f = spin_lock(&net_lock);
    wq_wake(&cfg_wait, ALL);
    spin_unlock(&net_lock, f);
    int bits = 0;
    char out[40] = "";
    while (bits < 32 && (mask << bits)) bits++;
    if (gw) ksnprintf(out, sizeof out, ", gateway %u.%u.%u.%u", IP(gw));
    kprintf("%s: %u.%u.%u.%u/%d%s (%s)\n", nic->name, IP(ip), bits, out, how);
    arp_send(nic, 1, everyone, ip, ip, (const uint8_t[6]){0}); /* said aloud once, so that whoever remembers the address as another card's forgets */
}
static void dns_set(const uint32_t *to)
{
    uint64_t f = spin_lock(&net_lock);
    bool same = !memcmp(my_dns, to, sizeof my_dns);
    memcpy(my_dns, to, sizeof my_dns);
    spin_unlock(&net_lock, f);
    for (int i = 0; !same && i < 3 && to[i]; i++) kprintf("%s: names from %u.%u.%u.%u\n", nic->name, IP(to[i]));
}
void net_dns6(const Ip *who, int n, uint64_t until)
{
    char t[IP_TEXT];
    if (dns_said || net_now() != &net0) return;
    uint64_t f = spin_lock(&net_lock);
    bool same = n && dns6[0] == who[0];
    memset(dns6, 0, sizeof dns6), memcpy(dns6, who, (size_t)n * sizeof *who), dns6_until = until;
    spin_unlock(&net_lock, f);
    for (int i = 0; !same && i < n; i++) kprintf("%s: names from %s\n", nic->name, ip_text(t, who[i]));
}
/* Whom to ask for names, the way /etc/resolv.conf says it (/proc/net/pnp, as Linux has it). A program that is started with the
   machine can be here before DHCP has answered: then this waits, but not for long. */
size_t net_names(char *t, size_t cap)
{
    size_t n = 0;
    uint64_t end = now_ns() + 5000000000, f = spin_lock(&net_lock);
    while (asking && !net_primary() && now_ns() < end)
        if (wq_wait(&cfg_wait, &net_lock, end, ATT_SIG | ATT_KILL) == INTERRUPTED) break;
    for (int i = 0; i < 3 && my_dns[i]; i++) n += (size_t)ksnprintf(t + n, cap - n, "nameserver %u.%u.%u.%u\n", IP(my_dns[i]));
    if (!my_dns[2] && dns6[0] && now_ns() < dns6_until && cap - n > IP_TEXT + 32) { /* (three are looked at) */
        char a[IP_TEXT];
        n += (size_t)ksnprintf(t + n, cap - n, "nameserver %s", ip_text(a, dns6[0]));
        if (ip_local(dns6[0])) n += (size_t)ksnprintf(t + n, cap - n, "%%%s", nic->ifname);
        t[n++] = '\n';
    }
    spin_unlock(&net_lock, f);
    return n;
}
static void have_address(void) /* a thread sleeps until there is one */
{
    uint64_t f = spin_lock(&net_lock);
    while (!net_primary()) wq_wait(&cfg_wait, &net_lock, now_ns() + 1000000000, 0); /* (a program may have given us one, too) */
    spin_unlock(&net_lock, f);
}

/* DHCP: ask everybody (discover), take the first address offered, ask for it by name (request), and it is ours when
   that is acknowledged, for a time: at half of it the request is made again, to the server that gave it. */
enum { DISCOVER = 1, OFFER = 2, REQUEST = 3, ACK = 5, NAK = 6 };
static struct {
    Spin lock;
    WaitQ wait;
    uint32_t xid, ip, server, mask, gw, lease, dns[3];
    int want, got;
} dh;
static void dhcp_in(void *, Ip, uint16_t, const uint8_t *m, size_t len, Ip, unsigned)
{
    if (len < 240 || m[0] != 2 || memcmp(m + 28, nic->mac, 6) || get32(m + 236) != 0x63825363) return;
    uint32_t mask = 0, gw = 0, lease = 0, server = 0, dns[3] = {};
    int type = 0;
    for (size_t at = 240; at + 1 < len && m[at] != 255;) {
        if (!m[at]) {
            at++;
            continue;
        }
        size_t l = m[at + 1];
        const uint8_t *v = m + at + 2;
        if (at + 2 + l > len) break;
        if (m[at] == 53 && l >= 1) type = v[0];
        if (m[at] == 1 && l >= 4) mask = get32(v);
        if (m[at] == 3 && l >= 4) gw = get32(v);
        for (size_t i = 0; m[at] == 6 && i < 3 && 4 * i + 4 <= l; i++) dns[i] = get32(v + 4 * i);
        if (m[at] == 51 && l >= 4) lease = get32(v);
        if (m[at] == 54 && l >= 4) server = get32(v);
        at += 2 + l;
    }
    spin_acquire(&dh.lock);
    if (get32(m + 4) == dh.xid && !dh.got && (type == dh.want || (type == NAK && dh.want == ACK))) {
        dh.got = type, dh.ip = get32(m + 16), dh.server = server, dh.lease = lease;
        if (type == ACK || type == OFFER) dh.mask = mask, dh.gw = gw, memcpy(dh.dns, dns, sizeof dns);
        wq_wake(&dh.wait, ALL);
    }
    spin_release(&dh.lock);
}
/* One message and its answer, asked up to four times, each time waiting twice as long. From `from` (0: we have no
   address) to `to`; `ask` and `server`: the address wanted and who offered it. */
static bool dhcp_ask(int type, uint32_t from, uint32_t to, uint32_t ask, uint32_t server, int want)
{
    uint8_t m[300] = {1, 1, 6}, *o = m + 240;
    put32(m + 4, dh.xid), put32(m + 12, from), memcpy(m + 28, nic->mac, 6), put32(m + 236, 0x63825363);
    *o++ = 53, *o++ = 1, *o++ = (uint8_t)type;
    *o++ = 61, *o++ = 7, *o++ = 1, memcpy(o, nic->mac, 6), o += 6;
    if (ask) *o++ = 50, *o++ = 4, put32(o, ask), o += 4;
    if (server) *o++ = 54, *o++ = 4, put32(o, server), o += 4;
    *o++ = 12, *o++ = 6, memcpy(o, "micros", 6), o += 6;
    *o++ = 55, *o++ = 4, *o++ = 1, *o++ = 3, *o++ = 6, *o++ = 51;
    *o++ = 255;
    for (int i = 0; i < 4; i++) {
        uint64_t f = spin_lock(&dh.lock);
        dh.want = want, dh.got = 0;
        spin_unlock(&dh.lock, f);
        udp_out(ip4(from), ip4(to), from ? nullptr : &(Via){nic, everyone}, 68, 67, m, sizeof m, 64, true, -1);
        f = spin_lock(&dh.lock);
        for (uint64_t end = now_ns() + (1000000000ull << i); !dh.got && now_ns() < end;) wq_wait(&dh.wait, &dh.lock, end, 0);
        bool got = dh.got;
        dh.want = 0;
        spin_unlock(&dh.lock, f);
        if (got) return true;
    }
    return false;
}
static void dhcp(void *)
{
    bool said = false;
    net_if_set(nic->index, nullptr, 1, 0);
    udp_listen(ip4(0), 68, dhcp_in, nullptr, false, false, false);
    for (;;) {
        while (!nic->up) thread_sleep(100000000);
        dh.xid = (uint32_t)rand64();
        if (!dhcp_ask(DISCOVER, 0, ~0u, 0, 0, OFFER)) {
            if (!said) kprintf("%s: nobody answers a request for an address (DHCP); asking again every half minute. Or give one: ip=A.B.C.D/N gw=A.B.C.D\n", nic->name);
            said = true;
            thread_sleep(15000000000);
            continue;
        }
        uint32_t ip = dh.ip, server = dh.server;
        if (!dhcp_ask(REQUEST, 0, ~0u, ip, server, ACK) || dh.got != ACK) continue;
        char how[64];
        for (;;) {
            uint64_t lease = dh.lease ? dh.lease : 3600;
            ksnprintf(how, sizeof how, "from %u.%u.%u.%u by DHCP, for %lu s", IP(server), lease);
            if (!dns_said) dns_set(dh.dns); /* first: whoever waits for an address finds them there */
            configure(ip, dh.mask ? dh.mask : 0xffffff00, dh.gw, how);
            thread_sleep(lease / 2 * 1000000000);
            dh.xid = (uint32_t)rand64();
            if (!dhcp_ask(REQUEST, ip, server, 0, 0, ACK) || dh.got != ACK || dh.ip != ip) break; /* it is asked for from the start again; until then it is kept */
        }
    }
}

/* ---- the console over UDP ---- */

static struct {
    uint32_t ip;
    Ip src;
    uint16_t port;
    _Atomic uint64_t pos;  /* how much of the log has gone */
    uint8_t mac[6];        /* where the last datagram went, and by which card: for a panic, which cannot ask */
    Nic *nic;
    atomic_bool have_mac;
    atomic_bool busy;      /* one sender at a time */
} nc;
static void netcon_in(void *, Ip src, uint16_t, const uint8_t *d, size_t len, Ip, unsigned)
{
    if (src != ip4(nc.ip)) return;
    for (size_t i = 0; i < len; i++) tty_input((char)d[i]);
}
static bool netcon_some(bool wait) /* the next piece of the log, sent: false if there was none or it could not go */
{
    char buf[1024];
    uint64_t pos = atomic_load(&nc.pos);
    size_t n = klog_since(&pos, buf, sizeof buf);
    if (!n) return false;
    if (n == sizeof buf) /* whole lines where there are any */
        for (size_t i = n; i > n / 2; i--)
            if (buf[i - 1] == '\n') {
                pos -= n - i, n = i;
                break;
            }
    uint8_t mac[6];
    NetWay w = {0};
    bool known = wait ? net_way(ip4(nc.ip), &w) && w.nic && arp_get(&w, mac, true) : atomic_load(&nc.have_mac);
    if (!known) return false;
    if (wait) memcpy(nc.mac, mac, 6), nc.nic = w.nic, nc.src = w.src, atomic_store(&nc.have_mac, true);
    if (udp_out(nc.src, ip4(nc.ip), &(Via){nc.nic, nc.mac}, 6665, nc.port, buf, n, 64, false, -1)) return false;
    atomic_store(&nc.pos, pos);
    return true;
}
static void netcon(void *)
{
    have_address();
    kprintf("netcon: the console goes to %u.%u.%u.%u:%u, and what comes back from there to port 6665 is typed\n", IP(nc.ip), nc.port);
    for (bool said = false;;) {
        bool sent = false;
        if (!atomic_exchange(&nc.busy, true)) {
            sent = netcon_some(true);
            atomic_store(&nc.busy, false);
        }
        if (sent) continue;
        bool behind = atomic_load(&nc.pos) < klog_end();
        if (behind && nic->up && !said) {
            said = true;
            kprintf("netcon: %u.%u.%u.%u does not answer; the log waits here until it does\n", IP(nc.ip));
        }
        thread_sleep(behind ? 1000000000 : 10000000);
    }
}
/* What the log holds and the other end has not been sent, sent now without waiting for anything: from a panic, which
   has stopped everything else, and before the card is stopped for the power to go. Nothing is sent after it. */
void netcon_flush(void)
{
    if (!nc.ip || !nic || !atomic_load(&nc.have_mac)) return;
    if (atomic_exchange(&nc.busy, true) && !atomic_load(&panicking)) return; /* (in a panic its holder is not coming back) */
    for (int i = 0; i < 2048 && netcon_some(false); i++) {}
    if (nc.nic->drain) nc.nic->drain(nc.nic);
}

static void ping(void *arg)
{
    uint32_t to = (uint32_t)(uint64_t)arg;
    uint8_t h[8] = {8}, data[32];
    have_address();
    for (unsigned i = 0; i < sizeof data; i++) data[i] = (uint8_t)('a' + i % 26);
    for (uint16_t seq = 1; seq <= 4; seq++) {
        uint64_t f = spin_lock(&pinged.lock);
        pinged.id = 0x6d73, pinged.seq = seq, pinged.got = false;
        spin_unlock(&pinged.lock, f);
        put16(h + 2, 0), put16(h + 4, 0x6d73), put16(h + 6, seq);
        put16(h + 2, fold(sum(data, sizeof data, sum(h, 8, 0))));
        uint64_t t = now_ns(), end = t + 1000000000;
        int sent = ip_out(net_src(ip4(to)), ip4(to), nullptr, 1, 64, h, 8, &(Piece){data, sizeof data}, 1, 0, WAIT);
        f = spin_lock(&pinged.lock);
        while (!sent && !pinged.got && now_ns() < end) wq_wait(&pinged.wait, &pinged.lock, end, 0);
        bool got = pinged.got;
        spin_unlock(&pinged.lock, f);
        if (got)
            kprintf("ping: %u.%u.%u.%u answers in %lu us\n", IP(to), (now_ns() - t) / 1000);
        else
            kprintf("ping: %u.%u.%u.%u: %s\n", IP(to), sent ? "no way to send to it (nobody says whose address it, or the gateway's, is)" : "no answer in a second");
        thread_sleep_until(end, 0);
    }
}

void net_link(Nic *n) /* the card: its link has changed */
{
    NetAddr a;
    NetNs *net = net_of(n), *was = net_enter(net);
    for (int i = 0; net && n->up && n->on && net_addr(i, &a); i++)
        if (a.card == n->index && is4(a.ip)) arp_send(n, 1, everyone, (uint32_t)a.ip, (uint32_t)a.ip, (const uint8_t[6]){0});
    net_enter(was), net_put(net);
    net_stir();
}
void net_attach(Nic *n)
{
    net_ncards++;
    if (!net_if_new(n) || nic) return; /* more than one card: the others are for programs to set up */
    nic = n;
    uint32_t ip = 0, gw = 0, bits = 24, to;
    const char *s = cmdline_get("dns"), *e;
    if (s && *s) {
        uint32_t dns[3] = {};
        int i = 0;
        for (e = s; i < 3 && (e = parse_ip(e, &dns[i])); e++, i++)
            if (*e != ',') break;
        dns_said = dns[0];
        dns_said ? dns_set(dns) : kprintf("%s: dns=%s is not an address\n", n->name, s);
    }
    s = cmdline_get("ip");
    if (!s && cmdline_get("root") && !cmdline_get("netcon")) {
        kprintf("%s: the system on this machine is to give it an address (or ip=dhcp, or ip=A.B.C.D/N gw=A.B.C.D)\n", n->name);
    } else if (s && !strcmp(s, "off")) {
        kprintf("%s: no address wanted (ip=off)\n", n->name);
    } else if (s && *s && strcmp(s, "dhcp")) {
        if (!(e = parse_ip(s, &ip)) || !ip)
            kprintf("%s: ip=%s is not an address\n", n->name, s);
        else {
            if (*e == '/')
                for (bits = 0, e++; *e >= '0' && *e <= '9' && bits <= 32; e++) bits = bits * 10 + (uint32_t)(*e - '0');
            if ((s = cmdline_get("gw"))) parse_ip(s, &gw);
            configure(ip, bits && bits <= 32 ? ~0u << (32 - bits) : 0xffffff00, gw, "from the command line");
        }
    } else
        asking = true, thread_spawn(dhcp, nullptr, "dhcp", -1);
    if ((s = cmdline_get("netcon")) && (e = parse_ip(s, &nc.ip))) {
        nc.port = 6666;
        if (*e == ':')
            for (nc.port = 0, e++; *e >= '0' && *e <= '9'; e++) nc.port = (uint16_t)(nc.port * 10 + (*e - '0'));
        udp_listen(ip4(0), 6665, netcon_in, nullptr, false, false, false);
        thread_spawn(netcon, nullptr, "netcon", -1);
    }
    if ((s = cmdline_get("ping")) && parse_ip(s, &to)) thread_spawn(ping, (void *)(uint64_t)to, "ping", -1);
}
void net_init(void)
{
    for (unsigned n = (unsigned)MIN(ncpu, (int)countof(loops)); nloops < n; nloops++) {
        loops[nloops].tail = &loops[nloops].head;
        thread_spawn(looper, &loops[nloops], "loop", -1);
    }
    pieces_init();
    net_ifs_init();
    tcp_init();
    rtl8126_init();
    virtio_init();
}
void net_shutdown(void)
{
    if (!nic) return;
    if (nc.ip && net_primary()) { /* the last lines, while the card's thread can still ask whose the address is */
        for (uint64_t end = now_ns() + 300000000; atomic_load(&nc.pos) < klog_end() && now_ns() < end;) thread_sleep(5000000);
        netcon_flush();
    }
    NetIf i;
    for (int k = 2; net_from(&k, &i); k++) i.nic->stop(i.nic);
}
