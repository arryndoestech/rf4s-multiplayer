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
#define NET_MAX_UNREL          1188         /* largest unreliable message (a datagram of 1,224 bytes, sealed) */
#define NET_MAX_MSG            (64 << 20)   /* largest reliable message */
#define NET_DEFAULT_TIMEOUT_MS 30000

/* net_connect results. NET_SECURITY (netcrypt): the handshake stopped; netc_security says why. */
enum { NET_OK = 1, NET_REJECTED = 0, NET_FULL = -1, NET_TIMEOUT = -2, NET_ERROR = -3, NET_SECURITY = -4 };
/* netc_security codes */
enum { NET_SEC_NONE, NET_SEC_OLD_CODE,      /* a join code of a build before netcrypt (no host identity in it) */
       NET_SEC_CODE_MISMATCH,               /* the host's identity key does not match the join code's fingerprint */
       NET_SEC_KEY_CHANGED,                 /* not the identity key known_hosts has for that address (netc_trust_key) */
       NET_SEC_PW_NEEDED,                   /* the host has a session password and this PC none */
       NET_SEC_PW_WRONG, NET_SEC_PW_LOCKED, /* the host's signed answer: wrong password / too many tries */
       NET_SEC_PW_UNPROVEN,                 /* a password here, none on a host never joined before by address */
       NET_SEC_OLD_HOST,                    /* the host runs a build before netcrypt */
       NET_SEC_BAD };                       /* the host's key exchange was not valid */
#define NET_PEER_LEGACY (-2)   /* accept callback: a CONNECT of a build before netcrypt; refuse (the reply is sent) */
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
    /* netsave: link quality for the F9 panel (DESIGN.md section 4, Link statistics; netstats_logic.h) */
    uint64_t relFrags;             /* reliable fragments sent the first time (resends: above) */
    uint64_t pingsSent, pongsRecv; /* round trips asked (a PING every 250 ms) and answered */
    int lastRttMs, avgRttMs;       /* ping round trips: the last one, the mean of all on this link (-1 none yet) */
    int rttVarMs;                  /* RFC 6298 RTT variation (jitter) */
    int quietMs, dataQuietMs;      /* since the last datagram / the last message (REL or UNREL), -1 none yet */
    int upMs;                      /* since the link came up */
    uint32_t drops, moves;         /* silences of NET_QUIET_DROP_MS or more that ended; address moves (Short drops) */
    /* the last NET_STATS_WINDOW_S seconds (fewer just after the link came up): winMs long */
    int winMs;
    uint64_t winSent, winRecv, winPings, winPongs, winFrags, winResends;
} NetStats;
#define NET_QUIET_DROP_MS  3000    /* a silence this long counts as a drop (mp.c link_watch: LINK_QUIET_MS) */
#define NET_STATS_WINDOW_S 10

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
int     netc_timeout_ms(NetCtx *c);
/* ms since the last datagram from a live peer (pings come every 250 ms: over ~2 s the link is quiet), -1 if
 * not connected. A quiet link stays up until the timeout; it moves with its token (net.c "Short drops"). */
int     netc_quiet_ms(NetCtx *c, int peer);
/* joinapprove: a live peer's address "a.b.c.d:port" (a relayed one's: the relay channel's 240.0.x.y:1).
 * Returns 1 direct or punched, 2 relayed, 0 not connected (buf ""). */
int     netc_peer_addr(NetCtx *c, int peer, char *buf, int n);
int     netc_test_rebind(NetCtx *c);                     /* tests: a new socket and port, as a NAT rebinding */
void    netc_stop(NetCtx *c);                            /* says BYE, closes; queued events dropped */
/* Test hook on outgoing datagrams: drop percent, fixed delay, random extra delay (reorders). */
void    netc_set_sim(NetCtx *c, int dropPct, int delayMs, int jitterMs);

/* ---- NAT traversal (DESIGN.md section 4, NAT punch-through and relay)
 * stun / relay: "name[:port]" (stun port 3478, relay port 47775 when none); NULL or "" = off. Set
 * them before netc_host / netc_connect. The STUN server is asked only by a host (netc_host) and by a
 * guest joining with a join code (netc_connect with a code as host); the relay is used only when set.
 * A guest's netc_connect accepts a join code in place of host (the port argument is then ignored). */
enum { NET_LINK_DIRECT, NET_LINK_PUNCHED, NET_LINK_RELAYED };
enum { NATSIM_FILTER = 1,       /* tests: drop datagrams from addresses this socket has not sent to (a router) */
       NATSIM_RELAY_ONLY = 2 }; /* tests: drop every datagram that is not from the relay or the STUN server */
#define NET_JOINCODE_LEN 42     /* a host's code "XXXXXX-XXXXXX-XXXXXX-XXXXXX-XXXXXX-XXXXXX" + NUL (natproto.h JC_TEXTLEN) */
#define NET_DEFAULT_STUN "stun.l.google.com:19302"   /* [mp] stun= default; empty turns STUN off */
void netc_set_nat(NetCtx *c, const char *stun, const char *relay);
int  netc_is_join_code(const char *s);
/* Host: the code to give guests (this PC's public address + the session), 1 once known. */
int  netc_join_code(NetCtx *c, char *buf, int n);
/* Guest joining with a code: the reply code for the host, 1 once known. */
int  netc_reply_code(NetCtx *c, char *buf, int n);
/* Host: a guest's reply code -> send punch packets to it for 2 minutes. msg (may be NULL) says what
 * happens or why the code was refused. Returns 1 when punching started. */
int  netc_punch(NetCtx *c, const char *replyCode, char *msg, int n);
/* One status line about STUN / the relay / punching; 0 = nothing to say (NAT traversal not in use). */
int  netc_nat_line(NetCtx *c, char *buf, int n);
int  netc_link(NetCtx *c, int peer);                     /* NET_LINK_* of a connected peer, -1 */
void netc_set_nat_sim(NetCtx *c, int flags);             /* NATSIM_* (tests) */

/* ---- encryption and host identity (netcrypt; DESIGN.md section 4, Encryption). Every link is encrypted
 * and the host authenticated; these only say where the keys live and what the player decided.
 * key dir: rf4mp\ (host_key.bin: the host's identity key, made on the first netc_host; known_hosts: the host
 * key per address this PC joined by address). NULL / "" = an identity for this run only, no known_hosts. */
void netc_set_key_dir(NetCtx *c, const char *dir);
/* The session password (UTF-8 bytes, len 0 = none), mixed into the handshake's keys on both sides. */
void netc_set_password(NetCtx *c, const void *pw, int len);
/* After NET_SECURITY: NET_SEC_*, a short reason (< 64 characters) and a longer text for a message box. */
int  netc_security(NetCtx *c, char *why, int n, char *detail, int dn);
/* After NET_SEC_KEY_CHANGED: the next netc_connect to that address takes the new key (and remembers it). */
int  netc_trust_key(NetCtx *c);
/* "This host's identity: XXXX-XXXX-XXXX-XXXX" (host), the connected host's and how it was checked (guest). */
int  netc_identity_line(NetCtx *c, char *buf, int n);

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
void net_set_nat(const char *stun, const char *relay);
int  net_join_code(char *buf, int n);
int  net_reply_code(char *buf, int n);
int  net_punch(const char *replyCode, char *msg, int n);
int  net_nat_line(char *buf, int n);
int  net_link(int peer);
int  net_quiet_ms(int peer);
int  net_peer_addr(int peer, char *buf, int n);
int  net_timeout_ms(void);
void net_set_sim(int dropPct, int delayMs, int jitterMs);   /* tests (the bots) */
void net_set_nat_sim(int flags);                            /* tests (the bots): NATSIM_* */
void net_set_key_dir(const char *dir);
void net_set_password(const void *pw, int len);
int  net_security(char *why, int n, char *detail, int dn);
int  net_trust_key(void);
int  net_identity_line(char *buf, int n);
