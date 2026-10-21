/* Game-independent UDP transport for the multiplayer mod (DESIGN.md section 4).
 *
 * One UDP socket per context, owned by a background thread that receives, acks, resends, pings and
 * times peers out, so a frozen game thread (window drag, loading) never drops the link. The game
 * thread only queues sends and pops received messages/events; one CRITICAL_SECTION guards it all.
 *
 * Datagram (little-endian, at most DGRAM bytes):
 *   +0 u32 magic 'RF4N'  +4 u8 proto  +5 u8 type  +6 u16 arg  +8 u32 token  +12 body
 * token: random per connection, picked by the guest; packets carrying another token are ignored.
 *   CONNECT  g->h  body = user blob (<= NET_MAX_BLOB), resent every 250 ms until answered
 *   ACCEPT   h->g  arg = the guest's peer id, body = reply blob (resent for a repeated CONNECT)
 *   REJECT   h->g  arg = 1 server full / 2 refused by the accept callback, body = reply blob
 *   UNREL    body = one message
 *   REL      body = u32 seq, u8 flags (1 first, 2 last fragment), u32 message length, fragment
 *   ACK      body = u32 next expected seq, u8 bits[WIN/8] (bit i: seq next+1+i has arrived)
 *   PING     body = u64 sender clock (us), every 250 ms; PONG echoes it (RTT sample)
 *   BYE      arg = reason; the host also sends it to an unknown address that talks to it
 * Reliable channel: one fragment seq space per direction and peer, WIN fragments in flight at most,
 * selective acks, resend after the RTO (RFC 6298 estimate, per-packet backoff) or once three later
 * fragments are acked, AIMD congestion window (slow start, halve once per RTT on loss).
 */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "net.h"

#pragma comment(lib, "ws2_32.lib")

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

#define MAGIC     0x4E344652u   /* 'RF4N' */
#define PROTO     1
#define DGRAM     1200          /* largest datagram we send */
#define HDR       12
#define RELHDR    9
#define FRAG      (DGRAM - HDR - RELHDR)
#define WIN       512           /* reliable window in fragments (~600 KB) */
#define CWND_INIT 32
#define CWND_MIN  16
#define BURST     64            /* new or resent fragments per peer per thread pass */
#define UNREL_Q   256
#define PING_US   250000
#define RTO_INIT  300000
#define RTO_MIN   40000
#define RTO_MAX   3000000
#define SIM_MAX   4096

typedef char check_unrel[NET_MAX_UNREL == DGRAM - HDR ? 1 : -1];

enum { T_CONNECT = 1, T_ACCEPT, T_REJECT, T_UNREL, T_REL, T_ACK, T_PING, T_PONG, T_BYE };
enum { P_FREE, P_CONNECTING, P_LIVE };
enum { F_FIRST = 1, F_LAST = 2 };

#pragma pack(push, 1)
typedef struct { uint32_t magic; uint8_t proto, type; uint16_t arg; uint32_t token; } Hdr;
#pragma pack(pop)

typedef struct Msg { struct Msg *next; uint32_t len, off; uint8_t data[1]; } Msg;
typedef struct QEv { struct QEv *next; NetEvent ev; } QEv;
typedef struct { uint64_t sentAt; uint16_t len; uint8_t acked, sends; uint8_t pkt[DGRAM]; } SndSlot;
typedef struct { uint8_t have, flags; uint16_t len; uint32_t total; uint8_t data[FRAG]; } RcvSlot;
typedef struct { uint64_t due; SOCKADDR_IN to; int len; uint8_t pkt[DGRAM]; } SimPkt;

typedef struct {
    int state;
    SOCKADDR_IN addr;
    uint32_t token;
    uint64_t lastHeard, lastPing;      /* lastPing doubles as the CONNECT resend timer */
    uint8_t blob[NET_MAX_BLOB];        /* guest: our CONNECT blob; host: the ACCEPT reply */
    int blobLen;
    int64_t srtt, rttvar, rto;         /* us */
    int haveRtt;
    Msg *rHead, *rTail, *uHead, *uTail;
    uint64_t rQueued;
    int uCount;
    uint32_t sndUna, sndNext, hiAck;   /* hiAck = one past the highest acked seq */
    double cwnd, ssthresh;
    uint64_t epStart;                  /* congestion epoch: fragments sent and resent in it */
    uint32_t epSent, epLost;
    uint32_t rcvNext;
    int ackDue;
    uint8_t *asmBuf;                   /* reliable message being reassembled */
    uint32_t asmLen, asmOff;
    NetStats st;
    SndSlot snd[WIN];
    RcvSlot rcv[WIN];
} Peer;

struct NetCtx {
    CRITICAL_SECTION cs;
    net_log_fn log;
    net_accept_fn accept;
    SOCKET sock;
    WSAEVENT sockEv;
    HANDLE wakeEv, connEv, thread, timer;
    volatile LONG stop;
    int running, host, me;
    uint32_t timeoutMs;
    Peer peer[NET_MAX_PEERS];
    QEv *qHead, *qTail;
    int connResult, connReplyLen;
    uint8_t connReply[NET_MAX_BLOB];
    uint32_t rng;
    int simDrop, simDelay, simJitter;  /* test hook; delayed datagrams wait in sim[] */
    SimPkt *sim;
    int simOrder[SIM_MAX], simFree[SIM_MAX], simCount, simFreeCount;
};

#define LOG(c, ...) do { if ((c)->log) (c)->log(__VA_ARGS__); } while (0)

static uint64_t now_us(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER t;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (uint64_t)(t.QuadPart / f.QuadPart) * 1000000u
         + (uint64_t)(t.QuadPart % f.QuadPart) * 1000000u / (uint64_t)f.QuadPart;
}

static uint32_t rnd(NetCtx *c)   /* xorshift32 */
{
    uint32_t x = c->rng;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    return c->rng = x;
}

static uint8_t *dup_bytes(const void *p, int n)
{
    uint8_t *d = (uint8_t *)malloc(n > 0 ? n : 1);
    if (d && n > 0) memcpy(d, p, n);
    return d;
}

static const char *addr_str(const SOCKADDR_IN *a, char *buf, int cap)
{
    char ip[INET_ADDRSTRLEN] = "?";
    inet_ntop(AF_INET, (void *)&a->sin_addr, ip, sizeof ip);
    snprintf(buf, cap, "%s:%u", ip, ntohs(a->sin_port));
    return buf;
}

/* ------------------------------------------------------------------ sending */

static void sim_reset(NetCtx *c)
{
    int i;
    c->simCount = 0;
    c->simFreeCount = SIM_MAX;
    for (i = 0; i < SIM_MAX; i++) c->simFree[i] = i;
}

/* Every outgoing datagram goes through here; the test hook may drop or delay it. */
static void raw_send(NetCtx *c, const SOCKADDR_IN *to, const void *p, int n)
{
    SimPkt *s;
    int i;
    if (c->simDrop && (int)(rnd(c) % 100) < c->simDrop) return;
    if (!c->simDelay && !c->simJitter) {
        sendto(c->sock, (const char *)p, n, 0, (const SOCKADDR *)to, (int)sizeof *to);
        return;
    }
    if (!c->sim) {
        if (!(c->sim = (SimPkt *)malloc(SIM_MAX * sizeof *c->sim))) return;
        sim_reset(c);
    }
    if (!c->simFreeCount) return;                 /* queue full: dropped, like a router would */
    i = c->simFree[--c->simFreeCount];
    s = &c->sim[i];
    s->due = now_us() + (uint64_t)c->simDelay * 1000
           + (c->simJitter ? rnd(c) % ((uint32_t)c->simJitter * 1000) : 0);
    s->to = *to;
    s->len = n;
    memcpy(s->pkt, p, n);
    c->simOrder[c->simCount++] = i;
}

static void sim_flush(NetCtx *c, uint64_t now)
{
    int i, j = 0;
    for (i = 0; i < c->simCount; i++) {
        int k = c->simOrder[i];
        SimPkt *s = &c->sim[k];
        if (s->due <= now) {
            sendto(c->sock, (const char *)s->pkt, s->len, 0, (const SOCKADDR *)&s->to, (int)sizeof s->to);
            c->simFree[c->simFreeCount++] = k;
        } else {
            c->simOrder[j++] = k;
        }
    }
    c->simCount = j;
}

static int put_hdr(uint8_t *b, int type, int arg, uint32_t token)
{
    Hdr *h = (Hdr *)b;
    h->magic = MAGIC;
    h->proto = PROTO;
    h->type = (uint8_t)type;
    h->arg = (uint16_t)arg;
    h->token = token;
    return HDR;
}

static void send_to(NetCtx *c, const SOCKADDR_IN *to, uint32_t token, int type, int arg, const void *body, int len)
{
    uint8_t b[DGRAM];
    put_hdr(b, type, arg, token);
    if (len > 0) memcpy(b + HDR, body, len);
    raw_send(c, to, b, HDR + len);
}

static void send_pkt(NetCtx *c, Peer *p, int type, int arg, const void *body, int len)
{
    send_to(c, &p->addr, p->token, type, arg, body, len);
    p->st.pktsSent++;
    p->st.bytesSent += HDR + len;
}

/* ------------------------------------------------------------------ peers and events */

static void push_ev(NetCtx *c, int type, int peer, int code, int reliable, uint8_t *data, int len)
{
    QEv *q = (QEv *)calloc(1, sizeof *q);
    if (!q) { free(data); return; }
    q->ev.type = type;
    q->ev.peer = peer;
    q->ev.code = code;
    q->ev.reliable = reliable;
    q->ev.data = data;
    q->ev.len = len;
    if (c->qTail) c->qTail->next = q; else c->qHead = q;
    c->qTail = q;
}

static void free_msgs(Msg **head, Msg **tail)
{
    while (*head) { Msg *m = *head; *head = m->next; free(m); }
    *tail = NULL;
}

static void peer_release(Peer *p)
{
    free_msgs(&p->rHead, &p->rTail);
    free_msgs(&p->uHead, &p->uTail);
    free(p->asmBuf);
    p->asmBuf = NULL;
    p->state = P_FREE;
}

static void peer_reset(Peer *p, const SOCKADDR_IN *a, uint32_t token, uint64_t now)
{
    int i;
    peer_release(p);
    memset(p, 0, offsetof(Peer, snd));            /* send slots are set up as they are used */
    for (i = 0; i < WIN; i++) p->rcv[i].have = 0;
    p->addr = *a;
    p->token = token;
    p->lastHeard = p->lastPing = now;
    p->srtt = 100000;
    p->rttvar = 50000;
    p->rto = RTO_INIT;
    p->cwnd = CWND_INIT;
    p->ssthresh = WIN;
}

static void drop_peer(NetCtx *c, Peer *p, int reason)
{
    if (p->state == P_LIVE && reason != NET_BYE_LOCAL)
        push_ev(c, NET_EV_DISCONNECT, (int)(p - c->peer), reason, 0, NULL, 0);
    peer_release(p);
}

static Peer *find_addr(NetCtx *c, const SOCKADDR_IN *a)
{
    int i;
    for (i = 0; i < NET_MAX_PEERS; i++) {
        Peer *p = &c->peer[i];
        if (p->state != P_FREE && p->addr.sin_addr.s_addr == a->sin_addr.s_addr && p->addr.sin_port == a->sin_port)
            return p;
    }
    return NULL;
}

static void rtt_sample(Peer *p, int64_t r)
{
    if (r <= 0) r = 1;
    if (!p->haveRtt) {
        p->srtt = r;
        p->rttvar = r / 2;
        p->haveRtt = 1;
    } else {
        int64_t e = r - p->srtt;
        p->srtt += e / 8;
        p->rttvar += ((e < 0 ? -e : e) - p->rttvar) / 4;
    }
    p->rto = p->srtt + (4 * p->rttvar > 10000 ? 4 * p->rttvar : 10000);
    if (p->rto < RTO_MIN) p->rto = RTO_MIN;
    if (p->rto > RTO_MAX) p->rto = RTO_MAX;
}

/* ------------------------------------------------------------------ reliable channel */

static void send_slot(NetCtx *c, Peer *p, SndSlot *s, uint64_t now)
{
    s->sentAt = now;
    if (s->sends < 255) s->sends++;
    p->epSent++;
    raw_send(c, &p->addr, s->pkt, s->len);
    p->st.pktsSent++;
    p->st.bytesSent += s->len;
}

/* Cuts queued messages into fragments while the congestion window has room. */
static void fill_window(NetCtx *c, Peer *p, uint64_t now)
{
    int burst = BURST, win = (int)p->cwnd < WIN ? (int)p->cwnd : WIN;
    while (p->rHead && (int)(p->sndNext - p->sndUna) < win && burst-- > 0) {
        Msg *m = p->rHead;
        SndSlot *s = &p->snd[p->sndNext % WIN];
        uint32_t n = m->len - m->off < (uint32_t)FRAG ? m->len - m->off : (uint32_t)FRAG;
        uint8_t *b = s->pkt + put_hdr(s->pkt, T_REL, 0, p->token);
        memcpy(b, &p->sndNext, 4);
        b[4] = (uint8_t)((m->off == 0 ? F_FIRST : 0) | (m->off + n == m->len ? F_LAST : 0));
        memcpy(b + 5, &m->len, 4);
        memcpy(b + RELHDR, m->data + m->off, n);
        s->len = (uint16_t)(HDR + RELHDR + n);
        s->acked = 0;
        s->sends = 0;
        m->off += n;
        p->rQueued -= n;
        if (m->off == m->len) {
            if (!(p->rHead = m->next)) p->rTail = NULL;
            free(m);
        }
        send_slot(c, p, s, now);
        p->sndNext++;
    }
}

/* Resends fragments past their RTO, or one RTT old with three later fragments acked. */
static void resend_lost(NetCtx *c, Peer *p, uint64_t now)
{
    uint32_t seq;
    int burst = BURST;
    for (seq = p->sndUna; seq != p->sndNext && burst > 0; seq++) {
        SndSlot *s = &p->snd[seq % WIN];
        uint64_t age, tmo;
        int k;
        if (s->acked) continue;
        age = now - s->sentAt;
        k = s->sends - 1 > 4 ? 4 : s->sends - 1;
        tmo = (uint64_t)p->rto << k;
        if (tmo > RTO_MAX) tmo = RTO_MAX;
        if (age < tmo && !((int32_t)(p->hiAck - seq) > 3 && age >= (uint64_t)(p->srtt + p->srtt / 4 + 2000)))
            continue;
        send_slot(c, p, s, now);
        p->st.resends++;
        p->epLost++;
        burst--;
    }
}

/* Once per RTT: more than 5% of the fragments sent needed a resend -> shrink the window to 70% and
 * grow 12.5% per RTT from there. Rarer, random loss (wifi) leaves the window alone. */
static void congestion(Peer *p, uint64_t now)
{
    if (now - p->epStart < (uint64_t)(p->srtt > 10000 ? p->srtt : 10000)) return;
    if (p->epLost * 20 > p->epSent) {
        p->cwnd = p->cwnd * 0.7 < CWND_MIN ? CWND_MIN : p->cwnd * 0.7;
        p->ssthresh = p->cwnd;
    }
    p->epStart = now;
    p->epSent = p->epLost = 0;
}

static void ack_one(Peer *p, uint32_t seq, uint64_t now, int *newly)
{
    SndSlot *s;
    if (seq - p->sndUna >= p->sndNext - p->sndUna) return;   /* outside what is in flight */
    s = &p->snd[seq % WIN];
    if (s->acked) return;
    s->acked = 1;
    (*newly)++;
    if (s->sends == 1) rtt_sample(p, (int64_t)(now - s->sentAt));
    if ((int32_t)(seq + 1 - p->hiAck) > 0) p->hiAck = seq + 1;
}

static void on_ack(Peer *p, const uint8_t *b, int n, uint64_t now)
{
    uint32_t cum, seq;
    int i, newly = 0;
    if (n < 4 + WIN / 8) return;
    memcpy(&cum, b, 4);
    if (cum - p->sndUna > p->sndNext - p->sndUna) return;     /* stale or bogus */
    for (seq = p->sndUna; seq != cum; seq++) ack_one(p, seq, now, &newly);
    for (i = 0; i < WIN - 1; i++)
        if (b[4 + i / 8] >> (i % 8) & 1) ack_one(p, cum + 1 + i, now, &newly);
    while (p->sndUna != p->sndNext && p->snd[p->sndUna % WIN].acked) p->sndUna++;
    while (newly-- > 0) p->cwnd += p->cwnd < p->ssthresh ? 1.0 : 0.125;   /* +100% / +12.5% per RTT */
    if (p->cwnd > WIN) p->cwnd = WIN;
}

/* Appends an in-order fragment to the message being reassembled. */
static void deliver(NetCtx *c, Peer *p, const RcvSlot *r)
{
    if (r->flags & F_FIRST) {
        free(p->asmBuf);
        p->asmBuf = NULL;
        if (!r->total || r->total > NET_MAX_MSG) {
            LOG(c, "net: peer %d sent a bad message length %u", (int)(p - c->peer), r->total);
            return;
        }
        if (!(p->asmBuf = (uint8_t *)malloc(r->total))) {
            LOG(c, "net: out of memory for a %u byte message", r->total);
            return;
        }
        p->asmLen = r->total;
        p->asmOff = 0;
    }
    if (!p->asmBuf || r->total != p->asmLen || p->asmOff + r->len > p->asmLen) return;
    memcpy(p->asmBuf + p->asmOff, r->data, r->len);
    p->asmOff += r->len;
    if (r->flags & F_LAST) {
        if (p->asmOff == p->asmLen) push_ev(c, NET_EV_MSG, (int)(p - c->peer), 0, 1, p->asmBuf, (int)p->asmLen);
        else free(p->asmBuf);
        p->asmBuf = NULL;
    }
}

static void recv_rel(NetCtx *c, Peer *p, const uint8_t *b, int n)
{
    uint32_t seq, total;
    RcvSlot *r;
    if (n < RELHDR || n - RELHDR > FRAG) return;
    memcpy(&seq, b, 4);
    memcpy(&total, b + 5, 4);
    p->ackDue = 1;
    if (seq - p->rcvNext >= WIN) return;          /* duplicate, or beyond the window */
    r = &p->rcv[seq % WIN];
    if (!r->have) {
        r->have = 1;
        r->flags = b[4];
        r->total = total;
        r->len = (uint16_t)(n - RELHDR);
        memcpy(r->data, b + RELHDR, n - RELHDR);
    }
    while ((r = &p->rcv[p->rcvNext % WIN])->have) {
        deliver(c, p, r);
        r->have = 0;
        p->rcvNext++;
    }
}

static void send_ack(NetCtx *c, Peer *p)
{
    uint8_t b[4 + WIN / 8];
    int i;
    memcpy(b, &p->rcvNext, 4);
    memset(b + 4, 0, WIN / 8);
    for (i = 0; i < WIN - 1; i++)
        if (p->rcv[(p->rcvNext + 1 + i) % WIN].have) b[4 + i / 8] |= (uint8_t)(1 << (i % 8));
    send_pkt(c, p, T_ACK, 0, b, sizeof b);
    p->ackDue = 0;
}

/* ------------------------------------------------------------------ background thread */

static void on_connect(NetCtx *c, const SOCKADDR_IN *from, uint32_t token, const uint8_t *blob, int len, uint64_t now)
{
    Peer *p = find_addr(c, from);
    uint8_t reply[NET_MAX_BLOB];
    char as[64];
    int id, rlen = 0, ok;
    if (len > NET_MAX_BLOB || !token) return;
    if (p && p->token == token) {                 /* our ACCEPT was lost */
        if (p->state == P_LIVE) send_pkt(c, p, T_ACCEPT, (int)(p - c->peer), p->blob, p->blobLen);
        return;
    }
    if (p) {
        LOG(c, "net: peer %d reconnected from %s; old link dropped", (int)(p - c->peer), addr_str(from, as, sizeof as));
        drop_peer(c, p, NET_BYE_REPLACED);
    }
    for (id = 1; id < NET_MAX_PEERS && c->peer[id].state != P_FREE; id++) ;
    if (id == NET_MAX_PEERS && c->accept) {       /* full: the callback (peer -1) may drop a stale link of this
                                                     same player (netc_drop) to make room; its answer is not used */
        c->accept(-1, blob, len, reply, &rlen);
        rlen = 0;
        for (id = 1; id < NET_MAX_PEERS && c->peer[id].state != P_FREE; id++) ;
    }
    if (id == NET_MAX_PEERS) {
        LOG(c, "net: %s turned away, all slots taken", addr_str(from, as, sizeof as));
        send_to(c, from, token, T_REJECT, 1, NULL, 0);
        return;
    }
    ok = c->accept ? c->accept(id, blob, len, reply, &rlen) : 1;
    if (rlen < 0 || rlen > NET_MAX_BLOB) rlen = 0;
    if (!ok) {
        LOG(c, "net: %s refused", addr_str(from, as, sizeof as));
        send_to(c, from, token, T_REJECT, 2, reply, rlen);
        return;
    }
    p = &c->peer[id];
    peer_reset(p, from, token, now);
    p->state = P_LIVE;
    memcpy(p->blob, reply, rlen);
    p->blobLen = rlen;
    send_pkt(c, p, T_ACCEPT, id, reply, rlen);
    push_ev(c, NET_EV_CONNECT, id, 0, 0, dup_bytes(blob, len), len);
    LOG(c, "net: peer %d connected from %s", id, addr_str(from, as, sizeof as));
}

static void recv_all(NetCtx *c, uint64_t now)
{
    uint8_t b[2048];
    const Hdr *h = (const Hdr *)b;
    for (;;) {
        SOCKADDR_IN from;
        int fl = sizeof from, n, id;
        Peer *p;
        n = recvfrom(c->sock, (char *)b, sizeof b, 0, (SOCKADDR *)&from, &fl);
        if (n == SOCKET_ERROR) {
            int e = WSAGetLastError();
            if (e == WSAEMSGSIZE || e == WSAECONNRESET) continue;
            break;
        }
        if (n < HDR || h->magic != MAGIC || h->proto != PROTO || from.sin_family != AF_INET) continue;
        if (c->host) {
            if (h->type == T_CONNECT) { on_connect(c, &from, h->token, b + HDR, n - HDR, now); continue; }
            p = find_addr(c, &from);
            if (!p || p->token != h->token) {
                if (!p && h->type != T_BYE) send_to(c, &from, h->token, T_BYE, NET_BYE_REMOTE, NULL, 0);
                continue;
            }
        } else {
            p = &c->peer[0];
            if (p->state == P_FREE || p->token != h->token || p->addr.sin_port != from.sin_port
                || p->addr.sin_addr.s_addr != from.sin_addr.s_addr) continue;
            if (p->state == P_CONNECTING) {
                int rl = n - HDR > NET_MAX_BLOB ? NET_MAX_BLOB : n - HDR;
                if (h->type != T_ACCEPT && h->type != T_REJECT) continue;
                memcpy(c->connReply, b + HDR, rl);
                c->connReplyLen = rl;
                if (h->type == T_ACCEPT) {
                    p->state = P_LIVE;
                    p->lastHeard = p->lastPing = now;
                    c->me = h->arg;
                    c->connResult = NET_OK;
                    push_ev(c, NET_EV_CONNECT, 0, 0, 0, dup_bytes(b + HDR, rl), rl);
                } else {
                    p->state = P_FREE;
                    c->connResult = h->arg == 1 ? NET_FULL : NET_REJECTED;
                }
                SetEvent(c->connEv);
                continue;
            }
        }
        id = (int)(p - c->peer);
        p->lastHeard = now;
        p->st.pktsRecv++;
        p->st.bytesRecv += n;
        switch (h->type) {
        case T_UNREL:
            if (n > HDR) push_ev(c, NET_EV_MSG, id, 0, 0, dup_bytes(b + HDR, n - HDR), n - HDR);
            break;
        case T_REL:  recv_rel(c, p, b + HDR, n - HDR); break;
        case T_ACK:  on_ack(p, b + HDR, n - HDR, now); break;
        case T_PING: if (n >= HDR + 8) send_pkt(c, p, T_PONG, 0, b + HDR, 8); break;
        case T_PONG:
            if (n >= HDR + 8) {
                uint64_t t;
                memcpy(&t, b + HDR, 8);
                if (t <= now) rtt_sample(p, (int64_t)(now - t));
            }
            break;
        case T_BYE:
            LOG(c, "net: peer %d said goodbye (reason %d)", id, h->arg);
            drop_peer(c, p, NET_BYE_REMOTE);
            break;
        }
    }
}

/* One pass over a peer. Returns 1 while reliable data is queued or in flight. */
static int service(NetCtx *c, Peer *p, int id, uint64_t now)
{
    if (p->state == P_CONNECTING) {
        if (now - p->lastPing >= PING_US) {
            send_pkt(c, p, T_CONNECT, 0, p->blob, p->blobLen);
            p->lastPing = now;
        }
        return 0;
    }
    if (p->state != P_LIVE) return 0;
    if (now - p->lastHeard > (uint64_t)c->timeoutMs * 1000) {
        LOG(c, "net: peer %d timed out (%u ms silent)", id, c->timeoutMs);
        send_pkt(c, p, T_BYE, NET_BYE_TIMEOUT, NULL, 0);
        drop_peer(c, p, NET_BYE_TIMEOUT);
        return 0;
    }
    if (now - p->lastPing >= PING_US) {
        send_pkt(c, p, T_PING, 0, &now, 8);
        p->lastPing = now;
    }
    while (p->uHead) {
        Msg *m = p->uHead;
        p->uHead = m->next;
        send_pkt(c, p, T_UNREL, 0, m->data, (int)m->len);
        free(m);
    }
    p->uTail = NULL;
    p->uCount = 0;
    if (p->ackDue) send_ack(c, p);
    resend_lost(c, p, now);
    congestion(p, now);
    fill_window(c, p, now);
    return p->sndNext != p->sndUna || p->rHead != NULL;
}

static DWORD WINAPI net_thread(LPVOID arg)
{
    NetCtx *c = (NetCtx *)arg;
    HANDLE h[3];
    int busy = 0;
    h[0] = c->sockEv;
    h[1] = c->wakeEv;
    h[2] = c->timer;
    while (!c->stop) {
        uint64_t now;
        int i;
        /* busy: wake again in 1 ms. A high-resolution waitable timer does that without changing the
         * process timer resolution; a plain 1 ms wait would take 15.6 ms. */
        if (busy && c->timer) {
            LARGE_INTEGER due;
            due.QuadPart = -10000;
            SetWaitableTimer(c->timer, &due, 0, NULL, NULL, FALSE);
            WaitForMultipleObjects(3, h, FALSE, 20);
        } else {
            WaitForMultipleObjects(2, h, FALSE, busy ? 1 : 20);
        }
        busy = 0;
        WSAResetEvent(c->sockEv);                 /* recvfrom re-arms FD_READ for anything newer */
        EnterCriticalSection(&c->cs);
        now = now_us();
        recv_all(c, now);
        for (i = 0; i < NET_MAX_PEERS; i++) busy |= service(c, &c->peer[i], i, now);
        if (c->simCount) { sim_flush(c, now); busy = 1; }
        LeaveCriticalSection(&c->cs);
    }
    return 0;
}

static int start(NetCtx *c, uint16_t port)
{
    WSADATA w;
    SOCKADDR_IN a;
    DWORD off = FALSE, ret;
    int buf = 4 << 20;
    if (WSAStartup(MAKEWORD(2, 2), &w)) { LOG(c, "net: WSAStartup failed"); return 0; }
    c->sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (c->sock == INVALID_SOCKET) {
        LOG(c, "net: socket failed (%d)", WSAGetLastError());
        WSACleanup();
        return 0;
    }
    /* without this, an ICMP port-unreachable makes the next recvfrom fail with WSAECONNRESET */
    WSAIoctl(c->sock, SIO_UDP_CONNRESET, &off, sizeof off, NULL, 0, &ret, NULL, NULL);
    setsockopt(c->sock, SOL_SOCKET, SO_RCVBUF, (const char *)&buf, sizeof buf);
    setsockopt(c->sock, SOL_SOCKET, SO_SNDBUF, (const char *)&buf, sizeof buf);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (bind(c->sock, (SOCKADDR *)&a, sizeof a)) {
        LOG(c, "net: bind to UDP %u failed (%d)", port, WSAGetLastError());
        closesocket(c->sock);
        c->sock = INVALID_SOCKET;
        WSACleanup();
        return 0;
    }
    c->sockEv = WSACreateEvent();
    WSAEventSelect(c->sock, c->sockEv, FD_READ);  /* also makes the socket non-blocking */
    c->stop = 0;
    if (!(c->thread = CreateThread(NULL, 0, net_thread, c, 0, NULL))) {
        LOG(c, "net: thread start failed");
        closesocket(c->sock);
        c->sock = INVALID_SOCKET;
        WSACloseEvent(c->sockEv);
        WSACleanup();
        return 0;
    }
    c->running = 1;
    return 1;
}

/* ------------------------------------------------------------------ context API */

NetCtx *netc_create(net_log_fn log)
{
    NetCtx *c = (NetCtx *)calloc(1, sizeof *c);
    if (!c) return NULL;
    c->log = log;
    c->sock = INVALID_SOCKET;
    c->timeoutMs = NET_DEFAULT_TIMEOUT_MS;
    c->me = -1;
    c->rng = (uint32_t)now_us() ^ (uint32_t)(uintptr_t)c ^ (GetCurrentProcessId() << 16);
    if (!c->rng) c->rng = 1;
    InitializeCriticalSection(&c->cs);
    c->wakeEv = CreateEventA(NULL, FALSE, FALSE, NULL);
    c->connEv = CreateEventA(NULL, TRUE, FALSE, NULL);
    c->timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    return c;
}

void netc_stop(NetCtx *c)
{
    int i;
    if (!c->running) return;
    EnterCriticalSection(&c->cs);
    for (i = 0; i < NET_MAX_PEERS; i++) {
        Peer *p = &c->peer[i];
        if (p->state == P_LIVE) {                 /* straight to the wire, past the test hook */
            uint8_t b[HDR];
            put_hdr(b, T_BYE, NET_BYE_REMOTE, p->token);
            sendto(c->sock, (const char *)b, HDR, 0, (const SOCKADDR *)&p->addr, (int)sizeof p->addr);
            sendto(c->sock, (const char *)b, HDR, 0, (const SOCKADDR *)&p->addr, (int)sizeof p->addr);
        }
        drop_peer(c, p, NET_BYE_LOCAL);
    }
    LeaveCriticalSection(&c->cs);
    c->stop = 1;
    SetEvent(c->wakeEv);
    WaitForSingleObject(c->thread, INFINITE);
    CloseHandle(c->thread);
    closesocket(c->sock);
    c->sock = INVALID_SOCKET;
    WSACloseEvent(c->sockEv);
    WSACleanup();
    while (c->qHead) {
        QEv *q = c->qHead;
        c->qHead = q->next;
        free(q->ev.data);
        free(q);
    }
    c->qTail = NULL;
    if (c->sim) sim_reset(c);
    c->running = 0;
    c->host = 0;
    c->me = -1;
    LOG(c, "net: stopped");
}

void netc_destroy(NetCtx *c)
{
    if (!c) return;
    netc_stop(c);
    free(c->sim);
    DeleteCriticalSection(&c->cs);
    CloseHandle(c->wakeEv);
    CloseHandle(c->connEv);
    if (c->timer) CloseHandle(c->timer);
    free(c);
}

int netc_host(NetCtx *c, uint16_t port, net_accept_fn accept)
{
    if (c->running) return 0;
    c->host = 1;
    c->me = 0;
    c->accept = accept;
    if (!start(c, port)) { c->host = 0; c->me = -1; return 0; }
    LOG(c, "net: hosting on UDP %u", port);
    return 1;
}

int netc_connect(NetCtx *c, const char *host, uint16_t port, const void *blob, int len,
                 int timeout_ms, void *reply, int *replyLen)
{
    ADDRINFOA hints, *res = NULL;
    SOCKADDR_IN a;
    WSADATA w;
    char ps[8];
    uint32_t token;
    int r;
    Peer *p = &c->peer[0];
    if (c->running || len < 0 || len > NET_MAX_BLOB || (len && !blob)) return NET_ERROR;
    if (WSAStartup(MAKEWORD(2, 2), &w)) return NET_ERROR;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    snprintf(ps, sizeof ps, "%u", port);
    r = getaddrinfo(host, ps, &hints, &res);
    if (!r && res) memcpy(&a, res->ai_addr, sizeof a);
    if (res) freeaddrinfo(res);
    WSACleanup();
    if (r || !res) { LOG(c, "net: cannot resolve %s", host); return NET_ERROR; }

    do token = rnd(c) ^ (uint32_t)now_us(); while (!token);
    c->host = 0;
    c->me = -1;
    c->connResult = NET_TIMEOUT;
    c->connReplyLen = 0;
    ResetEvent(c->connEv);
    peer_reset(p, &a, token, now_us());
    p->state = P_CONNECTING;
    p->lastPing = 0;                              /* first CONNECT goes out at once */
    if (len) memcpy(p->blob, blob, len);
    p->blobLen = len;
    if (!start(c, 0)) { p->state = P_FREE; return NET_ERROR; }
    LOG(c, "net: connecting to %s:%u", host, port);

    WaitForSingleObject(c->connEv, timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms);
    EnterCriticalSection(&c->cs);
    r = c->connResult;
    if (r == NET_TIMEOUT) p->state = P_FREE;
    if (reply && replyLen) {
        int n = c->connReplyLen < *replyLen ? c->connReplyLen : *replyLen;
        if (n > 0) memcpy(reply, c->connReply, n);
        *replyLen = n > 0 ? n : 0;
    }
    LeaveCriticalSection(&c->cs);
    if (r == NET_OK) LOG(c, "net: connected as peer %d", c->me);
    else LOG(c, "net: connect failed (%s)", r == NET_TIMEOUT ? "no answer" : r == NET_FULL ? "host full" : "refused");
    if (r != NET_OK) netc_stop(c);
    return r;
}

int netc_send(NetCtx *c, int peer, int reliable, const void *msg, int len)
{
    int i, sent = 0;
    if (!msg || len <= 0 || len > (reliable ? NET_MAX_MSG : NET_MAX_UNREL)) return 0;
    EnterCriticalSection(&c->cs);
    for (i = 0; i < NET_MAX_PEERS; i++) {
        Peer *p = &c->peer[i];
        Msg *m;
        if (p->state != P_LIVE || (peer >= 0 && peer != i)) continue;
        if (!(m = (Msg *)malloc(offsetof(Msg, data) + len))) break;
        m->next = NULL;
        m->len = (uint32_t)len;
        m->off = 0;
        memcpy(m->data, msg, len);
        if (reliable) {
            if (p->rTail) p->rTail->next = m; else p->rHead = m;
            p->rTail = m;
            p->rQueued += len;
        } else {
            if (p->uCount >= UNREL_Q) {
                Msg *old = p->uHead;
                p->uHead = old->next;
                free(old);
                p->uCount--;
                if (!p->uHead) p->uTail = NULL;
            }
            if (p->uTail) p->uTail->next = m; else p->uHead = m;
            p->uTail = m;
            p->uCount++;
        }
        sent++;
    }
    LeaveCriticalSection(&c->cs);
    if (sent) SetEvent(c->wakeEv);
    return sent;
}

int netc_poll(NetCtx *c, NetEvent *ev)
{
    QEv *q;
    EnterCriticalSection(&c->cs);
    if ((q = c->qHead) != NULL && !(c->qHead = q->next)) c->qTail = NULL;
    LeaveCriticalSection(&c->cs);
    if (!q) { memset(ev, 0, sizeof *ev); return 0; }
    *ev = q->ev;
    free(q);
    return 1;
}

int netc_recv(NetCtx *c, int *peer, void *buf, int cap)
{
    QEv *q;
    int n, r;
    EnterCriticalSection(&c->cs);
    q = c->qHead;
    if (q && q->ev.type == NET_EV_MSG && q->ev.len > cap) {
        if (peer) *peer = q->ev.peer;
        LeaveCriticalSection(&c->cs);
        return NET_RECV_TOOBIG;
    }
    if (q && !(c->qHead = q->next)) c->qTail = NULL;
    LeaveCriticalSection(&c->cs);
    if (!q) return 0;
    if (peer) *peer = q->ev.peer;
    n = q->ev.len < cap ? q->ev.len : cap;
    if (buf && n > 0) memcpy(buf, q->ev.data, n);
    r = q->ev.type == NET_EV_MSG ? q->ev.len : q->ev.type == NET_EV_CONNECT ? NET_RECV_CONNECT : NET_RECV_DISCONNECT;
    free(q->ev.data);
    free(q);
    return r;
}

int netc_peer_connected(NetCtx *c, int peer)
{
    return peer >= 0 && peer < NET_MAX_PEERS && c->peer[peer].state == P_LIVE;
}

int netc_drop(NetCtx *c, int peer, int reason)
{
    int ok = 0;
    if (!c->running || !c->host || peer < 1 || peer >= NET_MAX_PEERS) return 0;
    EnterCriticalSection(&c->cs);   /* recursive: the accept callback already holds it */
    if (c->peer[peer].state == P_LIVE) {
        LOG(c, "net: peer %d dropped (reason %d)", peer, reason);
        send_pkt(c, &c->peer[peer], T_BYE, reason, NULL, 0);
        drop_peer(c, &c->peer[peer], reason);
        ok = 1;
    }
    LeaveCriticalSection(&c->cs);
    return ok;
}

int netc_my_id(NetCtx *c)
{
    if (!c->running) return -1;
    return c->host ? 0 : c->peer[0].state == P_LIVE ? c->me : -1;
}

int netc_rtt_ms(NetCtx *c, int peer)
{
    int r = -1;
    if (peer < 0 || peer >= NET_MAX_PEERS) return -1;
    EnterCriticalSection(&c->cs);
    if (c->peer[peer].state == P_LIVE) r = (int)(c->peer[peer].srtt / 1000);
    LeaveCriticalSection(&c->cs);
    return r;
}

int netc_stats(NetCtx *c, int peer, NetStats *out)
{
    Peer *p;
    int live;
    memset(out, 0, sizeof *out);
    if (peer < 0 || peer >= NET_MAX_PEERS) return 0;
    p = &c->peer[peer];
    EnterCriticalSection(&c->cs);
    if ((live = p->state == P_LIVE) != 0) {
        *out = p->st;
        out->rttMs = (int)(p->srtt / 1000);
        out->cwnd = (int)p->cwnd;
        out->inFlight = (int)(p->sndNext - p->sndUna);
        out->queuedBytes = p->rQueued;
    }
    LeaveCriticalSection(&c->cs);
    return live;
}

void netc_set_timeout(NetCtx *c, int ms)
{
    c->timeoutMs = ms > 0 ? (uint32_t)ms : NET_DEFAULT_TIMEOUT_MS;
}

void netc_set_sim(NetCtx *c, int dropPct, int delayMs, int jitterMs)
{
    EnterCriticalSection(&c->cs);
    c->simDrop = dropPct;
    c->simDelay = delayMs;
    c->simJitter = jitterMs;
    LeaveCriticalSection(&c->cs);
}

/* ------------------------------------------------------------------ process-wide context */

static NetCtx *g_net;

static NetCtx *gctx(void)
{
    if (!g_net) g_net = netc_create(NULL);
    return g_net;
}

void net_init(net_log_fn log) { gctx()->log = log; }
int  net_host(uint16_t port, net_accept_fn accept) { return netc_host(gctx(), port, accept); }
int  net_connect(const char *host, uint16_t port, const void *blob, int len, int timeout_ms, void *reply, int *replyLen)
{
    return netc_connect(gctx(), host, port, blob, len, timeout_ms, reply, replyLen);
}
int  net_send(int peer, int reliable, const void *msg, int len) { return netc_send(gctx(), peer, reliable, msg, len); }
int  net_poll(NetEvent *ev) { return netc_poll(gctx(), ev); }
int  net_recv(int *peer, void *buf, int cap) { return netc_recv(gctx(), peer, buf, cap); }
void net_free(void *data) { free(data); }
int  net_peer_connected(int peer) { return netc_peer_connected(gctx(), peer); }
int  net_drop(int peer, int reason) { return netc_drop(gctx(), peer, reason); }
int  net_my_id(void) { return netc_my_id(gctx()); }
int  net_rtt_ms(int peer) { return netc_rtt_ms(gctx(), peer); }
int  net_stats(int peer, NetStats *out) { return netc_stats(gctx(), peer, out); }
void net_set_timeout(int ms) { netc_set_timeout(gctx(), ms); }
void net_shutdown(void) { if (g_net) netc_stop(g_net); }
