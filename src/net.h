/* Game-independent UDP transport: reliable-ordered + unreliable channels, up to 3 guests (see net.c).
 *
 * Threads: a background thread per context owns the socket. Every function here is safe to call from
 * any thread; the accept callback runs on the background thread (keep it short, no blocking).
 * Peers: 0 = host, 1..3 = guests. A guest only talks to the host (peer 0); the host relays.
 */
#pragma once
#include <stdint.h>

#define NET_DEFAULT_PORT       47774
#define NET_MAX_PEERS          4            /* peer ids 0..3 */
#define NET_MAX_BLOB           256          /* connect / accept / reject blobs */
#define NET_MAX_UNREL          1188         /* largest unreliable message */
#define NET_MAX_MSG            (64 << 20)   /* largest reliable message */
#define NET_DEFAULT_TIMEOUT_MS 30000

/* net_connect results */
enum { NET_OK = 1, NET_REJECTED = 0, NET_FULL = -1, NET_TIMEOUT = -2, NET_ERROR = -3 };
/* event types; disconnect reasons (NetEvent.code) */
enum { NET_EV_NONE, NET_EV_MSG, NET_EV_CONNECT, NET_EV_DISCONNECT };
enum { NET_BYE_TIMEOUT, NET_BYE_REMOTE, NET_BYE_REPLACED, NET_BYE_LOCAL };
/* net_recv special returns */
enum { NET_RECV_CONNECT = -1, NET_RECV_DISCONNECT = -2, NET_RECV_TOOBIG = -3 };

/* One received message or connection change. data is malloc'd and owned by the caller: net_free it.
 *   MSG        data/len = the message, reliable = channel it came on
 *   CONNECT    host: data = the guest's connect blob; guest: data = the host's accept reply (peer 0)
 *   DISCONNECT code = NET_BYE_* reason, no data */
typedef struct {
    int type, peer, len, reliable, code;
    uint8_t *data;
} NetEvent;

typedef struct {
    uint64_t bytesSent, bytesRecv, pktsSent, pktsRecv, resends;
    int rttMs, cwnd, inFlight;     /* inFlight = reliable fragments sent and not yet acked */
    uint64_t queuedBytes;          /* reliable bytes queued and not yet sent */
} NetStats;

typedef void (*net_log_fn)(const char *fmt, ...);
/* Host side: decide on a guest's CONNECT. reply has room for NET_MAX_BLOB bytes; *replyLen is 0 on
 * entry, set it to the reply length. Return 1 to accept, 0 to reject (the reply goes back either way).
 * peer -1: every slot is taken; the callback may netc_drop a stale link of the same player (its game
 * restarted) and is then called again with the freed slot; the answer to the -1 call is not used. */
typedef int (*net_accept_fn)(int peer, const void *blob, int len, void *reply, int *replyLen);

/* ---- context API (tests run several contexts in one process) */
typedef struct NetCtx NetCtx;
NetCtx *netc_create(net_log_fn log);                     /* log may be NULL */
void    netc_destroy(NetCtx *c);                         /* stops it first */
int     netc_host(NetCtx *c, uint16_t port, net_accept_fn accept);   /* 1 = listening */
/* Blocks until accepted, rejected or timeout_ms. reply/replyLen: in = capacity, out = reply length
 * (filled on accept and reject; may be NULL). Returns NET_OK / NET_REJECTED / NET_FULL / NET_TIMEOUT
 * / NET_ERROR; on anything but NET_OK the context is stopped again and can retry. */
int     netc_connect(NetCtx *c, const char *host, uint16_t port, const void *blob, int len,
                     int timeout_ms, void *reply, int *replyLen);
/* Queues a copy of msg for peer (-1 = every connected peer). Returns the number of peers queued for
 * (0 = not connected or bad size). Unreliable: len <= NET_MAX_UNREL, no ack, a backlog over 256
 * drops the oldest. Reliable: delivered once, in order, len <= NET_MAX_MSG. */
int     netc_send(NetCtx *c, int peer, int reliable, const void *msg, int len);
int     netc_poll(NetCtx *c, NetEvent *ev);              /* 1 = *ev filled, 0 = queue empty */
/* Convenience: copies the next message into buf. Returns its length, 0 when empty, NET_RECV_CONNECT
 * or NET_RECV_DISCONNECT for events (connect blob copied into buf as far as it fits; use netc_poll for
 * its length / the reason), NET_RECV_TOOBIG if the message exceeds cap (it stays queued). */
int     netc_recv(NetCtx *c, int *peer, void *buf, int cap);
int     netc_peer_connected(NetCtx *c, int peer);
/* Host: says BYE (reason) to a connected guest and drops it; its DISCONNECT event (code = reason)
 * is queued like any other. Callable from the accept callback (queued ahead of the new CONNECT).
 * Returns 1 if the peer was connected. */
int     netc_drop(NetCtx *c, int peer, int reason);
int     netc_my_id(NetCtx *c);                          /* 0 host, 1..3 guest, -1 not connected */
int     netc_rtt_ms(NetCtx *c, int peer);                /* smoothed, -1 if not connected */
int     netc_stats(NetCtx *c, int peer, NetStats *out);  /* 1 if connected */
void    netc_set_timeout(NetCtx *c, int ms);             /* silence before a peer is dropped */
void    netc_stop(NetCtx *c);                            /* says BYE, closes; queued events dropped */
/* Test hook on outgoing datagrams: drop percent, fixed delay, random extra delay (reorders). */
void    netc_set_sim(NetCtx *c, int dropPct, int delayMs, int jitterMs);

/* ---- process-wide context, what the mod uses */
void net_init(net_log_fn log);
int  net_host(uint16_t port, net_accept_fn accept);
int  net_connect(const char *host, uint16_t port, const void *blob, int len, int timeout_ms,
                 void *reply, int *replyLen);
int  net_send(int peer, int reliable, const void *msg, int len);
int  net_poll(NetEvent *ev);
int  net_recv(int *peer, void *buf, int cap);
void net_free(void *data);
int  net_peer_connected(int peer);
int  net_drop(int peer, int reason);
int  net_my_id(void);
int  net_rtt_ms(int peer);
int  net_stats(int peer, NetStats *out);
void net_set_timeout(int ms);
void net_shutdown(void);
