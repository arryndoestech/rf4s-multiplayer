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
 *   PUNCH    h->g  token = the host's session; no body. Opens the host's router for a guest's
 *                  public endpoint (hole punching); the guest only notes that it arrived
 * Reliable channel: one fragment seq space per direction and peer, WIN fragments in flight at most,
 * selective acks, resend after the RTO (RFC 6298 estimate, per-packet backoff) or once three later
 * fragments are acked, AIMD congestion window (slow start, halve once per RTT on loss).
 *
 * Short drops (DESIGN.md section 4, "Short drops"): a live link survives silence up to the timeout
 * (netc_set_timeout; the mod sets [mp] link_timeout, 90 s): both sides keep pinging and resending, the
 * reliable channel delivers what was queued once datagrams flow again. A link is its token, not its
 * address: a datagram with a live peer's token from a new address (the guest's router gave it another
 * public port after a Wi-Fi blip, a relayed guest now coming direct or the other way round) moves the
 * peer to that address. A guest that joined by a code with a relay set asks the relay for a path when
 * the host has been silent RELAY_FALLBACK_US, and goes through it once it answers (the host punches to
 * its new endpoint on the relay's R_PEER, and takes its relayed datagrams by the token).
 *
 * NAT traversal (natproto.h has the formats): a host asks a STUN server for its public endpoint on
 * this socket and makes a join code of it; a guest connects to the endpoint in the code, learns its
 * own the same way, and shows a reply code the host enters (netc_punch) so the host sends PUNCH
 * packets that open its router for the guest's CONNECTs. With a relay set, both register there by
 * the code's session: the relay tells the host each guest's endpoint (it punches at once) and, when
 * no direct link comes up within RELAY_AFTER, the guest's datagrams go through the relay wrapped in
 * R_DATA. Relayed peers have fake addresses 240.0.x.y:1 (x.y = the relay channel; 240/4 is reserved,
 * never a real host): wire() wraps what goes to them, nat_intercept() unwraps what comes from them.
 *
 * Encryption (netcrypt, DESIGN.md section 4 "Encryption"; netcrypt.h has the primitives). Transport
 * proto 2. Every datagram of a link after the handshake is XChaCha20-Poly1305: body = u64 counter |
 * ciphertext | tag (NC_OVERHEAD = 24 bytes more), the 12-byte header as associated data, a key and a
 * counter per direction, a replay window per receiver. Forged, damaged and replayed datagrams are dropped
 * before anything looks at them, so they neither keep a link alive nor move it (migrate needs a datagram
 * that authenticates). Handshake (the guest's token in every header):
 *   CONNECT  g->h  plain: u8 ver, u8 0, guest ephemeral X25519 key, zero padding (as long as the HELLO:
 *                  no amplification toward a forged address); resent every 250 ms
 *   HELLO    h->g  plain: u8 ver, u8 flags (NC_HF_PASSWORD), host ephemeral key, host identity key, EdDSA
 *                  signature of the transcript by the identity key. The guest checks the signature and the
 *                  key (the join code's fingerprint, else known_hosts: trust on first use) before it sends
 *                  anything of its own
 *   AUTH     g->h  sealed (counter 0): the user blob; opening it proves the guest has the keys, and with a
 *                  session password that it knows it (the password's hash is in the key derivation)
 *   ACCEPT / REJECT h->g  sealed: as before (arg, reply blob); the guest's proof that the host has the keys
 *   HSFAIL   h->g  plain, signed by the identity key: u8 code (wrong password, too many), signature
 *   SBYE     h->g  plain, signed: the host's goodbye to a token it does not know (it forgot the link)
 * Transport proto 1 (builds before netcrypt): a CONNECT with a blob gets a plain proto-1 REJECT with the
 * accept callback's reply (peer NET_PEER_LEGACY: "update the mod"); a guest sends a few empty proto-1
 * CONNECTs while it waits for a HELLO, and an old host's REJECT to them says the host must update.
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
#include "natproto.h"
#include "netcrypt.h"

#pragma comment(lib, "ws2_32.lib")

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

#define MAGIC     0x4E344652u   /* 'RF4N' */
#define PROTO     2             /* 2: netcrypt (encrypted, the host authenticated) */
#define PROTO_OLD 1             /* builds before netcrypt: only told to update */
#define DGRAM     1224          /* largest datagram we send (1200 before netcrypt + NC_OVERHEAD: same payloads) */
#define HDR       12
#define RELHDR    9
#define FRAG      (DGRAM - HDR - NC_OVERHEAD - RELHDR)   /* 1179, as before */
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
#define STUN_RETRY_US   500000      /* a binding request every 0.5 s, STUN_TRIES per round */
#define STUN_TRIES      6
#define STUN_REFRESH_US 30000000    /* host: again every 30 s, keeps the router's mapping (and the code) */
#define STUN_RETRY_FAIL 60000000    /* host: a new round 60 s after one went unanswered */
#define RELAY_RETRY_US  500000
#define RELAY_TRIES     10
#define RELAY_KEEP_US   15000000    /* host: R_HOST every 15 s (the relay forgets after 60 s) */
#define RELAY_AFTER_US  4000000     /* guest: no direct link this long after R_JOINOK -> use the relay */
#define RELAY_FALLBACK_US 6000000   /* guest, live link: the host silent this long -> ask the relay for a path */
#define PUNCH_EVERY_US  200000
#define PUNCH_US        120000000   /* a punch target lives 2 minutes (a guest's connect waits 120 s) */
#define PUNCH_MAX       8
#define SENT_MAX        32
#define STATS_EVERY_US  1000000     /* netsave: a window sample per live peer every second (netc_stats) */
#define STATS_SAMPLES   (NET_STATS_WINDOW_S + 1)
/* secnet (DESIGN.md section 21): limits on what a peer's datagrams can make this side hold */
#define RECV_PASS_MAX   2048        /* datagrams per thread pass: a flood cannot keep the lock held */
#define ASM_FIRST       (64 << 10)  /* a reassembly buffer starts this big and doubles as data arrives */
#define QUEUE_MAX_BYTES (3ull * NET_MAX_MSG)   /* received bytes waiting for netc_poll (the game thread stalled) */
/* netcrypt: handshake limits (DESIGN.md section 4, Encryption) */
#define HELLO_BODY      (2 + 32 + 32 + NC_SIG)   /* 130 */
#define CONNECT_BODY    148                      /* >= HELLO_BODY: a CONNECT is padded to this */
#define PEND_MAX        16          /* host: handshakes between HELLO and AUTH */
#define PEND_US         30000000    /* a pending handshake lives 30 s */
#define HS_PER_S        32          /* host: new handshakes per second (each ~0.3 ms of crypto) */
#define SIGNED_PER_S    8           /* host: signed answers (SBYE, HSFAIL, old-guest REJECTs) per second */
#define AUTH_TRIES      24          /* guest: AUTHs (6 s) without an answer -> start again with a new HELLO */
#define PROBE_FIRST_US  500000      /* guest: the first empty proto-1 CONNECT (an old host answers it) */
#define PROBE_MAX       5
#define PWF_MAX         32          /* host: addresses with wrong passwords */
#define PWF_TRIES       5           /* wrong passwords per address per minute, then refused unchecked */
#define PWF_US          60000000

typedef char check_unrel[NET_MAX_UNREL == DGRAM - HDR - NC_OVERHEAD ? 1 : -1];
typedef char check_hello[CONNECT_BODY >= HELLO_BODY ? 1 : -1];

enum { T_CONNECT = 1, T_ACCEPT, T_REJECT, T_UNREL, T_REL, T_ACK, T_PING, T_PONG, T_BYE, T_PUNCH,
       T_HELLO, T_AUTH, T_HSFAIL, T_SBYE };
enum { HS_HELLO = 1, HS_AUTH };                 /* guest: sending CONNECT / sending AUTH */
enum { HSF_PASSWORD = 1, HSF_LOCKED = 2 };      /* HSFAIL codes */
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
/* netsave: the cumulative counters at one moment; netc_stats subtracts the oldest kept one */
typedef struct { uint64_t at, sent, recv, pings, pongs, frags, resends; } StatSample;
/* netcrypt: host, a handshake between HELLO and AUTH */
typedef struct {
    int used;
    uint64_t at;
    SOCKADDR_IN addr;                  /* where the last CONNECT came from (the HELLO goes there) */
    uint32_t token;
    uint8_t ge[32], th[32];            /* the guest's ephemeral key (a resent CONNECT has the same), the transcript */
    NcLink k;
    uint8_t hello[HDR + HELLO_BODY];   /* resent for a repeated CONNECT */
} Pend;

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
    uint32_t asmLen, asmOff, asmCap;   /* asmCap: allocated so far (grows with the data, secnet) */
    int qOver;                         /* secnet: a message did not fit QUEUE_MAX_BYTES: the link is dropped */
    NcLink nk;                         /* netcrypt: this link's keys, counters, replay window */
    NetStats st;
    int link;                          /* NET_LINK_* */
    /* netsave: link statistics (netc_stats); zeroed by peer_reset with everything above snd */
    uint64_t upAt, lastData;           /* the link came up; the last REL / UNREL datagram (0 none) */
    int64_t lastPongRtt, pongRttSum;   /* us */
    uint32_t pongN;
    StatSample win[STATS_SAMPLES];     /* ring, one a second */
    int winHead, winCount;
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
    uint64_t qBytes;                   /* secnet: message bytes queued for netc_poll (QUEUE_MAX_BYTES) */
    int qFullLogged;
    int connResult, connReplyLen;
    uint8_t connReply[NET_MAX_BLOB];
    uint32_t rng;
    int simDrop, simDelay, simJitter;  /* test hook; delayed datagrams wait in sim[] */
    SimPkt *sim;
    int simOrder[SIM_MAX], simFree[SIM_MAX], simCount, simFreeCount;
    /* NAT traversal (see the top) */
    char stunName[128], relayName[128];   /* netc_set_nat; "" = off */
    int natOn, natGen;                    /* hosting, or joining by a code; natGen voids a late resolver */
    HANDLE resolver;
    SOCKADDR_IN stunAddr, relayAddr;
    int stunState, stunTries, relayState, relayTries, relayErr;   /* NS_* */
    uint64_t stunNext, relayNext, relayOkAt;
    uint8_t stunTx[12];
    uint32_t session;                     /* host: random per net_host; guest: from the code */
    SOCKADDR_IN pub, relayPub, relayPeer; /* our endpoint per STUN, per the relay; guest: the host per the relay */
    uint16_t relayChan;                   /* guest: its relay channel */
    int joinByCode, punchSeen, viaRelay;  /* guest */
    int relayRejoin, relayWas;            /* guest, live link gone quiet: asking the relay for a path (relayState before) */
    struct { SOCKADDR_IN a; uint64_t until, next; int fromRelay; } punch[PUNCH_MAX];   /* host */
    char punchNote[96];
    int natSim, sentN;                    /* NATSIM_* test hook; addresses sent to (NATSIM_FILTER) */
    SOCKADDR_IN sent[SENT_MAX];
    /* netcrypt (DESIGN.md section 4, Encryption) */
    NcIdentity *id;                       /* host: the identity key, in a page of its own (netc_host) */
    char keyDir[MAX_PATH];                /* rf4mp\: host_key.bin, known_hosts ("" = keys in memory only: tests) */
    uint8_t pwh[32];                      /* the session password's hash (netc_set_password) */
    int havePw;
    uint64_t rndCtr;
    Pend pend[PEND_MAX];                  /* host */
    uint64_t hsWin, sgWin;                /* host: rate windows (1 s) of new handshakes and signed answers */
    int hsCount, sgCount;
    struct { uint32_t ip; int n; uint64_t first; } pwf[PWF_MAX];   /* host: wrong passwords per address */
    int hsStage;                          /* guest: HS_* while connecting */
    uint8_t hsSk[32], hsPk[32], th[32];   /* guest: this connection's ephemeral pair and transcript */
    uint8_t helloPkt[HDR + CONNECT_BODY], authPkt[DGRAM];
    int authLen, authSends, probes, pwFailLogged;
    uint64_t nextProbe;
    uint8_t hostPk[32];                   /* guest: the host's identity key (checked) */
    int byFp, byKnown, tofuNew;           /* guest: the key must match the code's fingerprint / known_hosts; remember it */
    uint8_t fp[NC_FP_BYTES], knownPk[32];
    char khAddr[160];                     /* guest: the known_hosts key of this connect ("name:port") */
    uint8_t trustPk[32];                  /* netc_trust_key: the next connect to khAddr takes this key */
    char trustAddr[160];
    int secCode;                          /* the last NET_SECURITY: NET_SEC_*, why, the key the host showed */
    char secWhy[96];
    uint8_t secPk[32];
    int hostKeyVia;                       /* guest, connected: 1 join code, 2 known key, 3 first join (remembered) */
};

enum { NS_OFF, NS_RESOLVING, NS_ASK, NS_OK, NS_FAIL };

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

/* ------------------------------------------------------------------ netcrypt: randomness, key files */

/* Key material: advapi32 SystemFunction036 (RtlGenRandom; Wine has it: reads the host OS's random source)
 * hashed with counters, so a missing or weak source still differs per call; its absence is logged. */
typedef BOOLEAN (WINAPI *GenRandomFn)(PVOID, ULONG);
static void netc_random(NetCtx *c, uint8_t *out, int n)
{
    static GenRandomFn s_gen;
    static int s_tried, s_warned;
    struct { uint8_t sys[64]; LARGE_INTEGER q; DWORD tick, pid, tid; uint64_t ctr; void *self; } in;
    uint8_t h[64];
    memset(&in, 0, sizeof in);
    if (!s_tried) {
        HMODULE adv = LoadLibraryA("advapi32.dll");
        s_gen = adv ? (GenRandomFn)GetProcAddress(adv, "SystemFunction036") : NULL;
        s_tried = 1;
    }
    if ((!s_gen || !s_gen(in.sys, sizeof in.sys)) && !s_warned) {
        s_warned = 1;
        LOG(c, "net: WARNING: no system random source (RtlGenRandom); keys come from timers only");
    }
    QueryPerformanceCounter(&in.q);
    in.tick = GetTickCount();
    in.pid = GetCurrentProcessId();
    in.tid = GetCurrentThreadId();
    in.ctr = ++c->rndCtr;
    in.self = c;
    while (n > 0) {
        int k = n < 64 ? n : 64;
        nc_hash(h, 64, &in, (int)sizeof in, out, 0);
        memcpy(out, h, (size_t)k);
        out += k;
        n -= k;
        in.ctr = ++c->rndCtr;
    }
    nc_wipe(&in, sizeof in);
    nc_wipe(h, sizeof h);
}

/* Writes a file through name.tmp and a rename, so a crash never leaves half of it. 1 = written. */
static int write_atomic(const char *path, const void *data, size_t n)
{
    char tmp[MAX_PATH + 8];
    FILE *f;
    size_t w;
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if (!(f = fopen(tmp, "wb"))) return 0;
    w = fwrite(data, 1, n, f);
    if (fclose(f) || w != n) { DeleteFileA(tmp); return 0; }
    if (!MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) { DeleteFileA(tmp); return 0; }
    return 1;
}

/* host_key.bin: "RF4MPHK1", the 32-byte seed, the public key (a check: the seed must give it). */
#define HK_MAGIC "RF4MPHK1"
static void load_identity(NetCtx *c)
{
    char path[MAX_PATH], bad[MAX_PATH], fps[NC_FP_TEXT];
    uint8_t file[72], seed[32], fp[NC_FP_BYTES];
    FILE *f;
    int got = 0, n = 0;
    if (c->id) return;
    if (!(c->id = (NcIdentity *)VirtualAlloc(NULL, sizeof *c->id, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE))) {
        LOG(c, "net: out of memory for the host key");
        return;
    }
    snprintf(path, sizeof path, "%s\\host_key.bin", c->keyDir);
    if (c->keyDir[0] && (f = fopen(path, "rb")) != NULL) {
        n = (int)fread(file, 1, sizeof file, f);
        fclose(f);
        if (n == (int)sizeof file && !memcmp(file, HK_MAGIC, 8)) {
            memcpy(seed, file + 8, 32);
            nc_identity(c->id, seed);
            got = nc_equal32(c->id->pk, file + 40);
        }
        if (!got) {   /* damaged: kept aside, never silently overwritten in place */
            snprintf(bad, sizeof bad, "%s\\host_key.bad", c->keyDir);
            MoveFileExA(path, bad, MOVEFILE_REPLACE_EXISTING);
            LOG(c, "net: WARNING: %s is damaged (moved to host_key.bad); this host gets a NEW identity key: guests that "
                "joined by address see a warning", path);
        }
    }
    if (!got) {
        netc_random(c, seed, 32);
        memcpy(file, HK_MAGIC, 8);
        memcpy(file + 8, seed, 32);
        nc_identity(c->id, seed);
        memcpy(file + 40, c->id->pk, 32);
        if (!c->keyDir[0]) LOG(c, "net: host identity key made for this run only (no key folder set)");
        else if (write_atomic(path, file, sizeof file)) LOG(c, "net: made this host's identity key (%s)", path);
        else LOG(c, "net: WARNING: could not write %s; the identity key lasts this run only", path);
    }
    nc_wipe(file, sizeof file);
    nc_wipe(seed, sizeof seed);
    nc_fingerprint(c->id->pk, fp);
    nc_fp_text(fp, fps);
    LOG(c, "net: host identity %s", fps);
}

/* known_hosts: one "<name:port> <host key hex>" line per address this PC joined by address. */
static int kh_lookup(NetCtx *c, const char *addr, uint8_t pk[32])
{
    char path[MAX_PATH], line[NC_KH_LINE + 64], a[160];
    FILE *f;
    int found = 0;
    if (!c->keyDir[0]) return 0;
    snprintf(path, sizeof path, "%s\\known_hosts", c->keyDir);
    if (!(f = fopen(path, "rb"))) return 0;
    while (!found && fgets(line, sizeof line, f))
        if (nc_kh_parse(line, a, sizeof a, pk) && !strcmp(a, addr)) found = 1;
    fclose(f);
    return found;
}

static int kh_store(NetCtx *c, const char *addr, const uint8_t pk[32])
{
    char path[MAX_PATH], line[NC_KH_LINE + 64], a[160];
    uint8_t k[32];
    char *out;
    size_t o = 0, cap = 4096;
    FILE *f;
    int ok;
    if (!c->keyDir[0] || !(out = (char *)malloc(cap))) return 0;
    snprintf(path, sizeof path, "%s\\known_hosts", c->keyDir);
    o = (size_t)snprintf(out, cap, "# rf4mp: the identity key of each host this PC joined by address (DESIGN.md section 4, Encryption)\r\n");
    if ((f = fopen(path, "rb")) != NULL) {
        while (fgets(line, sizeof line, f)) {
            size_t l;
            if (!nc_kh_parse(line, a, sizeof a, k) || !strcmp(a, addr)) continue;   /* comments and this address: rewritten */
            l = strlen(line);
            while (l && (line[l - 1] == '\n' || line[l - 1] == '\r')) l--;
            if (o + l + 3 > cap) {
                char *nb = (char *)realloc(out, cap * 2 + l);
                if (!nb) { fclose(f); free(out); return 0; }
                out = nb;
                cap = cap * 2 + l;
            }
            memcpy(out + o, line, l);
            o += l;
            out[o++] = '\r';
            out[o++] = '\n';
        }
        fclose(f);
    }
    nc_kh_format(line, sizeof line, addr, pk);
    if (o + strlen(line) + 3 > cap) {
        char *nb = (char *)realloc(out, o + strlen(line) + 3);
        if (!nb) { free(out); return 0; }
        out = nb;
    }
    o += (size_t)sprintf(out + o, "%s\r\n", line);
    ok = write_atomic(path, out, o);
    free(out);
    return ok;
}

/* ------------------------------------------------------------------ sending */

static void sim_reset(NetCtx *c)
{
    int i;
    c->simCount = 0;
    c->simFreeCount = SIM_MAX;
    for (i = 0; i < SIM_MAX; i++) c->simFree[i] = i;
}

static int same_addr(const SOCKADDR_IN *a, const SOCKADDR_IN *b)
{
    return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}

/* A relayed peer's address: 240.0.x.y:1, x.y = its relay channel (0 on a guest: the host). */
static void fake_addr(SOCKADDR_IN *a, uint16_t chan)
{
    memset(a, 0, sizeof *a);
    a->sin_family = AF_INET;
    a->sin_addr.s_addr = htonl(0xF0000000u | chan);
    a->sin_port = htons(1);
}

static int is_fake(const SOCKADDR_IN *a) { return (ntohl(a->sin_addr.s_addr) >> 24) == 240; }

/* NATSIM_FILTER: remember where this socket sent to, as a router's filter does. */
static void note_sent(NetCtx *c, const SOCKADDR_IN *to)
{
    int i;
    for (i = 0; i < c->sentN; i++) if (same_addr(&c->sent[i], to)) return;
    if (c->sentN < SENT_MAX) c->sent[c->sentN++] = *to;
}

/* The wire: datagrams for a relayed peer go to the relay in R_DATA. */
static void wire(NetCtx *c, const SOCKADDR_IN *to, const void *p, int n)
{
    if (is_fake(to)) {
        uint8_t b[RLY_HDR + DGRAM];
        uint16_t chan = c->host ? (uint16_t)(ntohl(to->sin_addr.s_addr) & 0xFFFF) : c->relayChan;
        if (c->relayAddr.sin_family != AF_INET || n > DGRAM) return;
        rly_put(b, R_DATA, chan, c->session);
        memcpy(b + RLY_HDR, p, n);
        sendto(c->sock, (const char *)b, RLY_HDR + n, 0, (const SOCKADDR *)&c->relayAddr, (int)sizeof c->relayAddr);
        return;
    }
    if (c->natSim) note_sent(c, to);
    sendto(c->sock, (const char *)p, n, 0, (const SOCKADDR *)to, (int)sizeof *to);
}

/* Every outgoing datagram goes through here; the test hook may drop or delay it. */
static void raw_send(NetCtx *c, const SOCKADDR_IN *to, const void *p, int n)
{
    SimPkt *s;
    int i;
    if (c->simDrop && (int)(rnd(c) % 100) < c->simDrop) return;
    if (!c->simDelay && !c->simJitter) {
        wire(c, to, p, n);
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
            wire(c, &s->to, s->pkt, s->len);
            c->simFree[c->simFreeCount++] = k;
        } else {
            c->simOrder[j++] = k;
        }
    }
    c->simCount = j;
}

static int put_hdr_v(uint8_t *b, int proto, int type, int arg, uint32_t token)
{
    Hdr *h = (Hdr *)b;
    h->magic = MAGIC;
    h->proto = (uint8_t)proto;
    h->type = (uint8_t)type;
    h->arg = (uint16_t)arg;
    h->token = token;
    return HDR;
}

static int put_hdr(uint8_t *b, int type, int arg, uint32_t token) { return put_hdr_v(b, PROTO, type, arg, token); }

/* A plain datagram (the handshake's CONNECT / HELLO / HSFAIL / SBYE, PUNCH). */
static void send_to(NetCtx *c, const SOCKADDR_IN *to, uint32_t token, int type, int arg, const void *body, int len)
{
    uint8_t b[DGRAM];
    if (len < 0 || HDR + len > DGRAM) return;
    put_hdr(b, type, arg, token);
    if (len > 0) memcpy(b + HDR, body, len);
    raw_send(c, to, b, HDR + len);
}

/* netcrypt: pkt = header + plain body; sealed with k (a fresh counter each time, so a resent fragment is
 * a new datagram the replay window takes) and sent. Returns the bytes sent (0: too long). */
static int send_sealed(NetCtx *c, const SOCKADDR_IN *to, NcLink *k, const uint8_t *pkt, int len)
{
    uint8_t b[DGRAM];
    if (len < HDR || len + NC_OVERHEAD > DGRAM || !k->on) return 0;
    memcpy(b, pkt, HDR);
    nc_seal(k, b, HDR, pkt + HDR, len - HDR, b + HDR);
    raw_send(c, to, b, len + NC_OVERHEAD);
    return len + NC_OVERHEAD;
}

static void send_pkt(NetCtx *c, Peer *p, int type, int arg, const void *body, int len)
{
    uint8_t b[DGRAM];
    if (len < 0 || HDR + len + NC_OVERHEAD > DGRAM) return;
    put_hdr(b, type, arg, p->token);
    if (len > 0) memcpy(b + HDR, body, len);
    p->st.pktsSent++;
    p->st.bytesSent += send_sealed(c, &p->addr, &p->nk, b, HDR + len);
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
    if (data && len > 0) c->qBytes += (uint64_t)len;
    if (c->qTail) c->qTail->next = q; else c->qHead = q;
    c->qTail = q;
}

/* secnet: room for len more received bytes? The game thread takes every event each frame; the queue
 * only grows while it stands still (loading, a window drag), and a peer flooding meanwhile must not
 * make it hold more than QUEUE_MAX_BYTES. Logged once until the queue drains below half. */
static int queue_room(NetCtx *c, uint32_t len)
{
    if (c->qBytes + len <= QUEUE_MAX_BYTES) {
        if (c->qBytes < QUEUE_MAX_BYTES / 2) c->qFullLogged = 0;
        return 1;
    }
    if (!c->qFullLogged) LOG(c, "net: %llu bytes wait for the game; incoming data dropped", (unsigned long long)c->qBytes);
    c->qFullLogged = 1;
    return 0;
}

static void ev_taken(NetCtx *c, const QEv *q)   /* under the lock: a queued event left the queue */
{
    if (q->ev.data && q->ev.len > 0) c->qBytes -= c->qBytes >= (uint64_t)q->ev.len ? (uint64_t)q->ev.len : c->qBytes;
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
    nc_wipe(&p->nk, sizeof p->nk);   /* netcrypt: the link's keys go with it */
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
    p->lastHeard = p->lastPing = p->upAt = now;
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

/* A live peer with this token (its link), wherever it now sends from. */
static Peer *find_token(NetCtx *c, uint32_t token)
{
    int i;
    for (i = 0; i < NET_MAX_PEERS; i++) if (c->peer[i].state == P_LIVE && c->peer[i].token == token) return &c->peer[i];
    return NULL;
}

/* A live link's datagrams now come from another address: the link moves there (DESIGN.md section 4,
 * "Short drops"). Called for a datagram of the link's own token only, never for CONNECT or BYE. */
static void migrate(NetCtx *c, Peer *p, const SOCKADDR_IN *from)
{
    char as[64], bs[64];
    LOG(c, "net: peer %d now sends from %s (was %s); the link moves there", (int)(p - c->peer),
        is_fake(from) ? "the relay" : addr_str(from, as, sizeof as), is_fake(&p->addr) ? "the relay" : addr_str(&p->addr, bs, sizeof bs));
    p->addr = *from;
    p->st.moves++;     /* netsave: shown in the F9 panel's link statistics */
    p->link = is_fake(from) ? NET_LINK_RELAYED : p->link == NET_LINK_RELAYED ? NET_LINK_DIRECT : p->link;
    if (!c->host) c->viaRelay = is_fake(from);
    p->lastPing = 0;   /* a ping goes out to the new address at once */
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
    p->st.pktsSent++;
    p->st.bytesSent += send_sealed(c, &p->addr, &p->nk, s->pkt, s->len);   /* netcrypt: s->pkt is the plain fragment */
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
        p->st.relFrags++;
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
        /* secnet: not the whole claimed length at once (one datagram could make this side allocate
         * 64 MB); the buffer doubles as the fragments arrive */
        p->asmCap = r->total < ASM_FIRST ? r->total : ASM_FIRST;
        if (!(p->asmBuf = (uint8_t *)malloc(p->asmCap))) {
            LOG(c, "net: out of memory for a %u byte message", r->total);
            return;
        }
        p->asmLen = r->total;
        p->asmOff = 0;
    }
    if (!p->asmBuf || r->total != p->asmLen || p->asmOff + r->len > p->asmLen) return;
    if (p->asmOff + r->len > p->asmCap) {
        uint32_t cap = p->asmCap;
        uint8_t *nb;
        while (cap < p->asmOff + r->len) cap = cap > p->asmLen / 2 ? p->asmLen : cap * 2;
        if (!(nb = (uint8_t *)realloc(p->asmBuf, cap))) {
            LOG(c, "net: out of memory for a %u byte message", p->asmLen);
            free(p->asmBuf);
            p->asmBuf = NULL;
            return;
        }
        p->asmBuf = nb;
        p->asmCap = cap;
    }
    memcpy(p->asmBuf + p->asmOff, r->data, r->len);
    p->asmOff += r->len;
    if (r->flags & F_LAST) {
        if (p->asmOff == p->asmLen && queue_room(c, p->asmLen)) push_ev(c, NET_EV_MSG, (int)(p - c->peer), 0, 1, p->asmBuf, (int)p->asmLen);
        else {
            /* a reliable message cannot be skipped (the stream would go on without it): the link goes */
            if (p->asmOff == p->asmLen) p->qOver = 1;
            free(p->asmBuf);
        }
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

/* ------------------------------------------------------------------ NAT traversal */

static const char *ep_str(uint32_t ip, uint16_t port, char *buf, int cap)
{
    SOCKADDR_IN a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = ip;
    a.sin_port = htons(port);
    return addr_str(&a, buf, cap);
}

static void set_ep(SOCKADDR_IN *a, uint32_t ip, uint16_t port)
{
    memset(a, 0, sizeof *a);
    a->sin_family = AF_INET;
    a->sin_addr.s_addr = ip;
    a->sin_port = htons(port);
}

static int resolve_hp(const char *hp, uint16_t defPort, SOCKADDR_IN *out)
{
    ADDRINFOA hints, *res = NULL;
    char name[128], ps[8];
    uint16_t port;
    int ok;
    if (!natp_split(hp, name, sizeof name, &port, defPort)) return 0;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    snprintf(ps, sizeof ps, "%u", port);
    ok = !getaddrinfo(name, ps, &hints, &res) && res;
    if (ok) memcpy(out, res->ai_addr, sizeof *out);
    if (res) freeaddrinfo(res);
    return ok;
}

static void stun_round(NetCtx *c)
{
    int i;
    for (i = 0; i < 12; i++) c->stunTx[i] = (uint8_t)rnd(c);
    c->stunTries = 0;
    c->stunNext = 0;
    if (c->stunState != NS_OK) c->stunState = NS_ASK;   /* NS_OK stays shown while it refreshes */
}

/* Resolves the STUN server's and the relay's names off the game thread (a DNS lookup can take
 * seconds); natGen voids the result when the context stopped meanwhile. */
static DWORD WINAPI resolver_thread(LPVOID arg)
{
    NetCtx *c = (NetCtx *)arg;
    SOCKADDR_IN sa, ra;
    char sn[128], rn[128];
    int gen, okS = 0, okR = 0;
    WSADATA w;
    EnterCriticalSection(&c->cs);
    gen = c->natGen;
    memcpy(sn, c->stunName, sizeof sn);
    memcpy(rn, c->relayName, sizeof rn);
    LeaveCriticalSection(&c->cs);
    memset(&sa, 0, sizeof sa);
    memset(&ra, 0, sizeof ra);
    if (!WSAStartup(MAKEWORD(2, 2), &w)) {
        okS = sn[0] && resolve_hp(sn, NAT_STUN_PORT, &sa);
        okR = rn[0] && resolve_hp(rn, NAT_RELAY_PORT, &ra);
        WSACleanup();
    }
    EnterCriticalSection(&c->cs);
    if (gen == c->natGen && c->natOn) {
        if (sn[0]) {
            if (okS) { c->stunAddr = sa; stun_round(c); }
            else { c->stunState = NS_FAIL; LOG(c, "net: cannot resolve the STUN server %s", sn); }
        }
        if (rn[0]) {
            if (okR) { c->relayAddr = ra; c->relayState = NS_ASK; c->relayTries = 0; c->relayNext = 0; }
            else { c->relayState = NS_FAIL; LOG(c, "net: cannot resolve the relay %s", rn); }
        }
    }
    LeaveCriticalSection(&c->cs);
    SetEvent(c->wakeEv);
    return 0;
}

/* After start(): hosting, or joining by a code. The thread is running; takes the lock. */
static void nat_start(NetCtx *c)
{
    if (c->resolver) {   /* one left over from a stop that did not wait it out */
        WaitForSingleObject(c->resolver, INFINITE);
        CloseHandle(c->resolver);
        c->resolver = NULL;
    }
    EnterCriticalSection(&c->cs);
    c->natGen++;
    c->natOn = 1;
    c->stunState = c->stunName[0] ? NS_RESOLVING : NS_OFF;
    c->relayState = c->relayName[0] ? NS_RESOLVING : NS_OFF;
    LeaveCriticalSection(&c->cs);
    if (c->stunName[0] || c->relayName[0]) c->resolver = CreateThread(NULL, 0, resolver_thread, c, 0, NULL);
}

/* Under the lock, from netc_stop. */
static void nat_reset(NetCtx *c)
{
    c->natGen++;
    c->natOn = 0;
    c->stunState = c->relayState = NS_OFF;
    c->stunTries = c->relayTries = c->relayErr = 0;
    c->stunNext = c->relayNext = c->relayOkAt = 0;
    memset(&c->stunAddr, 0, sizeof c->stunAddr);
    memset(&c->relayAddr, 0, sizeof c->relayAddr);
    memset(&c->pub, 0, sizeof c->pub);
    memset(&c->relayPub, 0, sizeof c->relayPub);
    memset(&c->relayPeer, 0, sizeof c->relayPeer);
    memset(c->punch, 0, sizeof c->punch);
    c->relayChan = 0;
    c->joinByCode = c->punchSeen = c->viaRelay = 0;
    c->relayRejoin = c->relayWas = 0;
    c->punchNote[0] = 0;
    c->sentN = 0;
}

static void add_punch(NetCtx *c, const SOCKADDR_IN *a, int fromRelay, uint64_t now)
{
    int i, k = 0;
    for (i = 0; i < PUNCH_MAX; i++) {
        if (c->punch[i].until && same_addr(&c->punch[i].a, a)) { k = i; break; }
        if (c->punch[i].until < c->punch[k].until) k = i;   /* a free slot (0), else the oldest */
    }
    c->punch[k].a = *a;
    c->punch[k].until = now + PUNCH_US;
    c->punch[k].next = 0;
    c->punch[k].fromRelay = fromRelay;
}

/* Host: was a a punch target? Clears it (the guest arrived). */
static int take_punch(NetCtx *c, const SOCKADDR_IN *a)
{
    int i;
    for (i = 0; i < PUNCH_MAX; i++)
        if (c->punch[i].until && same_addr(&c->punch[i].a, a)) { c->punch[i].until = 0; return 1; }
    return 0;
}

static void relay_send(NetCtx *c, int type, uint16_t chan)
{
    uint8_t b[RLY_HDR];
    rly_put(b, type, chan, c->session);
    sendto(c->sock, (const char *)b, RLY_HDR, 0, (const SOCKADDR *)&c->relayAddr, (int)sizeof c->relayAddr);
}

/* Timers: STUN rounds, relay registration / join, punch packets, the guest's switch to the relay.
 * stunTries: requests sent this round; STUN_TRIES + 1 = the round is over. */
static void nat_service(NetCtx *c, uint64_t now)
{
    Peer *p0 = &c->peer[0];
    char as[64];
    int i;
    if (!c->natOn) return;
    if (c->stunAddr.sin_family == AF_INET && now >= c->stunNext) {
        if (c->stunTries < STUN_TRIES) {
            uint8_t b[STUN_HDR];
            stun_request(b, c->stunTx);
            sendto(c->sock, (const char *)b, STUN_HDR, 0, (const SOCKADDR *)&c->stunAddr, (int)sizeof c->stunAddr);
            c->stunTries++;
            c->stunNext = now + STUN_RETRY_US;
        } else if (c->stunTries == STUN_TRIES) {   /* the round went unanswered */
            c->stunTries++;
            if (c->stunState != NS_OK) {
                c->stunState = NS_FAIL;
                LOG(c, "net: the STUN server %s did not answer", c->stunName);
            }
            c->stunNext = c->host ? now + (c->stunState == NS_OK ? STUN_REFRESH_US : STUN_RETRY_FAIL) : (uint64_t)-1;
        } else if (c->host) {
            stun_round(c);                         /* host: refresh, or try again after a failure */
        }
    }
    if (c->relayAddr.sin_family == AF_INET && now >= c->relayNext) {
        if (c->host) {
            relay_send(c, R_HOST, 0);
            if (c->relayState == NS_ASK && ++c->relayTries >= RELAY_TRIES) {
                c->relayState = NS_FAIL;
                LOG(c, "net: the relay %s did not answer", c->relayName);
            }
            c->relayNext = now + (c->relayState == NS_ASK ? RELAY_RETRY_US : RELAY_KEEP_US);
        } else if ((p0->state == P_CONNECTING || c->relayRejoin) && c->relayState != NS_OK) {
            relay_send(c, R_JOIN, 0);
            if (c->relayState == NS_ASK && ++c->relayTries >= RELAY_TRIES) {
                c->relayState = NS_FAIL;
                LOG(c, "net: the relay %s did not answer", c->relayName);
            }
            c->relayNext = now + (c->relayState == NS_ASK ? RELAY_RETRY_US : 2000000);
        }
    }
    if (!c->host && p0->state == P_LIVE && !c->viaRelay && c->relayAddr.sin_family == AF_INET) {
        if (!c->relayRejoin && now - p0->lastHeard >= RELAY_FALLBACK_US) {   /* the direct path may be dead */
            LOG(c, "net: the host has been silent %d s; asking the relay %s for a path", RELAY_FALLBACK_US / 1000000, c->relayName);
            c->relayRejoin = 1;
            c->relayWas = c->relayState;
            c->relayState = NS_ASK;
            c->relayTries = 0;
            c->relayNext = now;
        } else if (c->relayRejoin && now - p0->lastHeard < RELAY_FALLBACK_US) {   /* the direct path came back first */
            LOG(c, "net: the host answers directly again");
            c->relayRejoin = 0;
            c->relayState = c->relayWas;
        }
    }
    if (!c->host && c->relayState == NS_OK && !c->viaRelay && p0->state == P_CONNECTING
        && now - c->relayOkAt >= RELAY_AFTER_US) {
        LOG(c, "net: no direct link to the host %d s after joining at the relay; going through the relay", RELAY_AFTER_US / 1000000);
        fake_addr(&p0->addr, 0);
        c->viaRelay = 1;
        p0->lastPing = 0;                          /* CONNECT through the relay at once */
    }
    if (c->host)
        for (i = 0; i < PUNCH_MAX; i++) {
            if (!c->punch[i].until) continue;
            if (now >= c->punch[i].until) {
                LOG(c, "net: no guest came from %s; stopped punching", addr_str(&c->punch[i].a, as, sizeof as));
                c->punch[i].until = 0;
            } else if (now >= c->punch[i].next) {
                send_to(c, &c->punch[i].a, c->session, T_PUNCH, 0, NULL, 0);
                c->punch[i].next = now + PUNCH_EVERY_US;
            }
        }
}

/* Looks at a received datagram before the transport does: STUN answers and relay control are
 * consumed (1), R_DATA is unwrapped in place and *from becomes the relayed peer's fake address (0),
 * and the NATSIM_* test filters drop what a router would (1). */
static int nat_intercept(NetCtx *c, SOCKADDR_IN *from, uint8_t *b, int *n, uint64_t now)
{
    char as[64], bs[64];
    int type;
    uint16_t chan, port, port2;
    uint32_t session, ip, ip2;
    if (c->stunAddr.sin_family == AF_INET && same_addr(from, &c->stunAddr) && stun_is(b, *n)) {
        if (c->stunTries <= STUN_TRIES && stun_parse(b, *n, c->stunTx, &ip, &port)) {
            int changed = c->stunState == NS_OK && (c->pub.sin_addr.s_addr != ip || c->pub.sin_port != htons(port));
            if (c->stunState != NS_OK || changed)
                LOG(c, "net: STUN: this PC's public address is %s%s", ep_str(ip, port, as, sizeof as),
                    changed ? " (changed: so did the join code)" : "");
            set_ep(&c->pub, ip, port);
            c->stunState = NS_OK;
            c->stunTries = STUN_TRIES + 1;         /* round over */
            c->stunNext = c->host ? now + STUN_REFRESH_US : (uint64_t)-1;
        }
        return 1;
    }
    if (c->relayAddr.sin_family == AF_INET && same_addr(from, &c->relayAddr)
        && rly_get(b, *n, &type, &chan, &session)) {
        if (session != c->session) return 1;
        switch (type) {
        case R_DATA:
            if (*n <= RLY_HDR) return 1;
            memmove(b, b + RLY_HDR, *n - RLY_HDR);
            *n -= RLY_HDR;
            fake_addr(from, c->host ? chan : 0);
            return 0;
        case R_HOSTOK:
            if (!c->host || *n < RLY_HDR + 6) break;
            ep_get(b + RLY_HDR, &ip, &port);
            if (c->relayState != NS_OK)
                LOG(c, "net: registered at the relay %s (it sees this PC as %s)", c->relayName, ep_str(ip, port, as, sizeof as));
            set_ep(&c->relayPub, ip, port);
            c->relayState = NS_OK;
            c->relayErr = 0;
            break;
        case R_PEER:
            if (!c->host || *n < RLY_HDR + 6) break;
            {
                SOCKADDR_IN a;
                ep_get(b + RLY_HDR, &ip, &port);
                set_ep(&a, ip, port);
                if (!find_addr(c, &a)) {
                    LOG(c, "net: relay: a guest at %s is joining (channel %u); punching to it", ep_str(ip, port, as, sizeof as), chan);
                    add_punch(c, &a, 1, now);
                }
            }
            break;
        case R_JOINOK:
            if (c->host || *n < RLY_HDR + 12 || c->relayState == NS_OK) break;
            ep_get(b + RLY_HDR, &ip, &port);
            ep_get(b + RLY_HDR + 6, &ip2, &port2);
            LOG(c, "net: joined at the relay %s (channel %u; host %s, this PC %s)", c->relayName, chan,
                ep_str(ip, port, as, sizeof as), ep_str(ip2, port2, bs, sizeof bs));
            c->relayChan = chan;
            c->relayState = NS_OK;
            c->relayErr = 0;
            c->relayOkAt = now;
            set_ep(&c->relayPeer, ip, port);
            set_ep(&c->relayPub, ip2, port2);
            if (c->relayRejoin && c->peer[0].state == P_LIVE && !c->viaRelay) {   /* the link goes on through the relay */
                LOG(c, "net: the link to the host goes through the relay now");
                fake_addr(&c->peer[0].addr, 0);
                c->viaRelay = 1;
                c->peer[0].link = NET_LINK_RELAYED;
                c->relayRejoin = 0;
                c->peer[0].lastPing = 0;
            }
            break;
        case R_ERR:
            if (c->relayErr != chan)
                LOG(c, "net: the relay %s refused: %s", c->relayName, chan == RE_TAKEN ? "another host holds this session"
                    : chan == RE_NOHOST ? "the host is not registered there" : "its tables are full");
            c->relayErr = chan;
            if (c->relayState != NS_OK || c->host) c->relayState = NS_FAIL;
            break;
        }
        return 1;
    }
    if (c->natSim & NATSIM_RELAY_ONLY) return 1;
    if (c->natSim & NATSIM_FILTER) {
        int i;
        for (i = 0; i < c->sentN; i++) if (same_addr(&c->sent[i], from)) return 0;
        return 1;
    }
    return 0;
}

/* The endpoint for a code: STUN's answer, else what the relay saw. */
static const SOCKADDR_IN *code_ep(NetCtx *c)
{
    if (c->stunState == NS_OK) return &c->pub;
    if (c->relayState == NS_OK && c->relayPub.sin_family == AF_INET) return &c->relayPub;
    return NULL;
}

/* ------------------------------------------------------------------ background thread */

/* netcrypt: at most per_s of something per second (new handshakes, signed answers). */
static int rate_ok(uint64_t *win, int *count, int per_s, uint64_t now)
{
    if (now - *win >= 1000000) { *win = now; *count = 0; }
    if (*count >= per_s) return 0;
    (*count)++;
    return 1;
}

/* netcrypt, host: wrong session passwords per address (the IP; a relayed guest: its relay channel). */
static int pwf_locked(NetCtx *c, uint32_t ip, uint64_t now)
{
    int i;
    for (i = 0; i < PWF_MAX; i++)
        if (c->pwf[i].n && c->pwf[i].ip == ip) return now - c->pwf[i].first < PWF_US && c->pwf[i].n >= PWF_TRIES;
    return 0;
}

static int pwf_count(NetCtx *c, uint32_t ip, uint64_t now)
{
    int i, k = 0;
    for (i = 0; i < PWF_MAX; i++) {
        if (c->pwf[i].n && c->pwf[i].ip == ip) { k = i; break; }
        if (!c->pwf[i].n || now - c->pwf[i].first >= PWF_US) k = i;   /* a free or expired entry */
        else if (c->pwf[k].n && now - c->pwf[k].first < PWF_US && c->pwf[i].first < c->pwf[k].first) k = i;
    }
    if (!c->pwf[k].n || c->pwf[k].ip != ip || now - c->pwf[k].first >= PWF_US) { c->pwf[k].ip = ip; c->pwf[k].n = 0; c->pwf[k].first = now; }
    return ++c->pwf[k].n;
}

static Pend *pend_find(NetCtx *c, uint32_t token)
{
    int i;
    for (i = 0; i < PEND_MAX; i++) if (c->pend[i].used && c->pend[i].token == token) return &c->pend[i];
    return NULL;
}

static void pend_free(Pend *e)
{
    nc_wipe(e, sizeof *e);
}

/* Signed by the identity key: a goodbye to a token this host does not know (it forgot the link; the
 * guest leaves at once instead of after its timeout), or why a handshake failed. Rate-limited. */
static void send_signed(NetCtx *c, const SOCKADDR_IN *to, uint32_t token, int type, const uint8_t *msg, int mlen,
                        const char *domain, const uint8_t *pre, int plen, uint64_t now)
{
    uint8_t body[1 + NC_SIG], m[64];
    int o = 0;
    if (!c->id || !rate_ok(&c->sgWin, &c->sgCount, SIGNED_PER_S, now) || plen + mlen > (int)sizeof m) return;
    if (plen > 0) memcpy(m, pre, (size_t)plen);
    memcpy(m + plen, msg, (size_t)mlen);
    if (type == T_HSFAIL) body[o++] = msg[0];
    nc_sign(body + o, c->id, domain, m, plen + mlen);
    send_to(c, to, token, type, 0, body, o + NC_SIG);
}

static void send_sbye(NetCtx *c, const SOCKADDR_IN *to, uint32_t token, uint64_t now)
{
    uint8_t t[4];
    memcpy(t, &token, 4);
    send_signed(c, to, token, T_SBYE, t, 4, "rf4mp-bye-1", NULL, 0, now);
}

/* Host: a guest's CONNECT (its ephemeral key): answer HELLO. A repeat gets the same HELLO again. */
static void on_hello(NetCtx *c, const SOCKADDR_IN *from, uint32_t token, const uint8_t *body, int len, uint64_t now)
{
    uint8_t rnd[32], sk[32], *o;
    Pend *e;
    int i, k = 0;
    if (!token || len < CONNECT_BODY || body[0] != NC_HS_VER || !c->id) return;   /* unpadded: the HELLO would be larger */
    if (find_token(c, token)) return;             /* a guest never reuses the token of a live link */
    if ((e = pend_find(c, token)) != NULL && !memcmp(e->ge, body + 2, 32)) {   /* our HELLO was lost */
        e->addr = *from;
        raw_send(c, from, e->hello, (int)sizeof e->hello);
        return;
    }
    if (!rate_ok(&c->hsWin, &c->hsCount, HS_PER_S, now)) return;
    if (!e) {   /* a free entry, an expired one, else the oldest */
        for (i = 0; i < PEND_MAX; i++) {
            if (!c->pend[i].used || now - c->pend[i].at >= PEND_US) { k = i; break; }
            if (c->pend[i].at < c->pend[k].at) k = i;
        }
        e = &c->pend[k];
    }
    pend_free(e);
    e->used = 1;
    e->at = now;
    e->addr = *from;
    e->token = token;
    memcpy(e->ge, body + 2, 32);
    netc_random(c, rnd, 32);
    o = e->hello + put_hdr(e->hello, T_HELLO, 0, token);
    o[0] = NC_HS_VER;
    o[1] = c->havePw ? NC_HF_PASSWORD : 0;
    nc_ephemeral(sk, o + 2, rnd);
    memcpy(o + 34, c->id->pk, 32);
    nc_transcript(e->th, token, e->ge, o + 2, c->id->pk, o[1]);
    nc_sign(o + 66, c->id, "rf4mp-hs-1", e->th, 32);
    i = nc_derive(&e->k, 1, sk, e->ge, e->th, c->havePw ? c->pwh : NULL);
    nc_wipe(sk, sizeof sk);
    nc_wipe(rnd, sizeof rnd);
    if (!i) { pend_free(e); return; }             /* a low-order "key": not a real guest */
    raw_send(c, from, e->hello, (int)sizeof e->hello);
}

/* Host: a guest's AUTH (sealed, counter 0: its blob). It opens: the guest has the keys (and the password);
 * from here on as a CONNECT was before netcrypt (the accept callback, ACCEPT / REJECT, now sealed). */
static void on_auth(NetCtx *c, const SOCKADDR_IN *from, const uint8_t *b, int n, uint64_t now)
{
    const Hdr *h = (const Hdr *)b;
    uint8_t blob[DGRAM], reply[NET_MAX_BLOB], pkt[HDR + NET_MAX_BLOB];
    uint64_t ctr;
    char as[64];
    Peer *p;
    Pend *e;
    int id, rlen = 0, ok, len;
    if ((p = find_token(c, h->token)) != NULL) {  /* our ACCEPT was lost: the guest resends its AUTH */
        if (nc_open(&p->nk, b, HDR, b + HDR, n - HDR, blob, &ctr) >= 0 && ctr == 0) {
            /* to where the AUTH came from (the guest may have gone to the relay meanwhile), without moving the
             * link: an AUTH is the same datagram every time, so anyone who saw it could send it again */
            put_hdr(pkt, T_ACCEPT, (int)(p - c->peer), h->token);
            memcpy(pkt + HDR, p->blob, (size_t)p->blobLen);
            send_sealed(c, from, &p->nk, pkt, HDR + p->blobLen);
        }
        return;
    }
    if (!(e = pend_find(c, h->token))) return;
    if (c->havePw && pwf_locked(c, from->sin_addr.s_addr, now)) {   /* refused unchecked (joinauth does the same) */
        uint8_t code = HSF_LOCKED;
        send_signed(c, from, h->token, T_HSFAIL, &code, 1, "rf4mp-fail-1", e->th, 32, now);
        return;
    }
    if ((len = nc_open(&e->k, b, HDR, b + HDR, n - HDR, blob, &ctr)) < 0 || ctr != 0) {
        if (c->havePw) {   /* the keys differ: its password is not this session's (or it is no real guest) */
            uint8_t code = HSF_PASSWORD;
            int k = pwf_count(c, from->sin_addr.s_addr, now);
            LOG(c, "net: %s sent a wrong session password (%d of %d tries within a minute)",
                is_fake(from) ? "a relayed guest" : addr_str(from, as, sizeof as), k, PWF_TRIES);
            send_signed(c, from, h->token, T_HSFAIL, &code, 1, "rf4mp-fail-1", e->th, 32, now);
        }
        return;
    }
    if (len > NET_MAX_BLOB) return;
    if ((p = find_addr(c, from)) != NULL) {       /* the same address with a new link: its game restarted */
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
        put_hdr(pkt, T_REJECT, 1, h->token);
        send_sealed(c, from, &e->k, pkt, HDR);
        return;
    }
    ok = c->accept ? c->accept(id, blob, len, reply, &rlen) : 1;
    if (rlen < 0 || rlen > NET_MAX_BLOB) rlen = 0;
    if (!ok) {
        /* secnet's reflection limit on this reply is not needed any more: an AUTH needs the keys of a
         * HELLO, which went to the guest's own address */
        LOG(c, "net: %s refused", addr_str(from, as, sizeof as));
        put_hdr(pkt, T_REJECT, 2, h->token);
        memcpy(pkt + HDR, reply, (size_t)rlen);
        send_sealed(c, from, &e->k, pkt, HDR + rlen);
        return;                                   /* the entry stays: a lost REJECT is asked for again */
    }
    p = &c->peer[id];
    peer_reset(p, from, h->token, now);
    p->state = P_LIVE;
    p->nk = e->k;
    nc_replay_mark(&p->nk.rp, 0);
    pend_free(e);
    p->link = is_fake(from) ? NET_LINK_RELAYED : take_punch(c, from) ? NET_LINK_PUNCHED : NET_LINK_DIRECT;
    memcpy(p->blob, reply, rlen);
    p->blobLen = rlen;
    send_pkt(c, p, T_ACCEPT, id, reply, rlen);
    push_ev(c, NET_EV_CONNECT, id, 0, 0, dup_bytes(blob, len), len);
    LOG(c, "net: peer %d connected from %s%s (encrypted)", id, is_fake(from) ? "the relay" : addr_str(from, as, sizeof as),
        p->link == NET_LINK_PUNCHED ? " (punched)" : "");
}

/* A datagram of a live link: opened, and new to the replay window. -1 = dropped. */
static int open_live(Peer *p, const uint8_t *b, int n, uint8_t *pt)
{
    uint64_t ctr;
    int len = nc_open(&p->nk, b, HDR, b + HDR, n - HDR, pt, &ctr);
    if (len < 0 || !nc_replay_ok(&p->nk.rp, ctr)) return -1;
    nc_replay_mark(&p->nk.rp, ctr);
    return len;
}

/* Guest: the end of netc_connect's wait with a NET_SECURITY reason. */
static void sec_fail(NetCtx *c, int code, const char *why)
{
    c->secCode = code;
    snprintf(c->secWhy, sizeof c->secWhy, "%s", why);
    c->connResult = NET_SECURITY;
    c->connReplyLen = 0;
    c->peer[0].state = P_FREE;
    LOG(c, "net: %s", why);
    SetEvent(c->connEv);
}

/* Guest, connecting: the host's HELLO (checked, then AUTH), HSFAIL, and the sealed ACCEPT / REJECT. */
static void guest_handshake(NetCtx *c, const SOCKADDR_IN *from, const uint8_t *b, int n, uint64_t now)
{
    const Hdr *h = (const Hdr *)b;
    Peer *p = &c->peer[0];
    uint8_t pt[DGRAM], fp[NC_FP_BYTES];
    char fps[NC_FP_TEXT];
    int len;
    if (!same_addr(&p->addr, from)) return;
    if (h->type == T_HELLO) {
        const uint8_t *o = b + HDR;
        uint8_t flags;
        if (c->hsStage != HS_HELLO || n < HDR + HELLO_BODY || o[0] != NC_HS_VER) return;
        flags = o[1];
        nc_transcript(c->th, h->token, c->hsPk, o + 2, o + 34, flags);
        if (!nc_check(o + 66, o + 34, "rf4mp-hs-1", c->th, 32)) return;   /* forged: someone else's, keep waiting */
        memcpy(c->secPk, o + 34, 32);
        nc_fingerprint(o + 34, fp);
        nc_fp_text(fp, fps);
        if (c->byFp && memcmp(fp, c->fp, NC_FP_BYTES)) {
            LOG(c, "net: the host answering at that address has the identity %s, not the join code's", fps);
            sec_fail(c, NET_SEC_CODE_MISMATCH, "the host's identity does not match the join code");
            return;
        }
        if (c->byKnown && !nc_equal32(o + 34, c->knownPk)) {
            LOG(c, "net: WARNING: the host at %s shows the identity %s, not the one known for it (known_hosts)", c->khAddr, fps);
            sec_fail(c, NET_SEC_KEY_CHANGED, "the host's identity key changed (see the warning)");
            return;
        }
        if (!c->byFp && !c->byKnown && c->havePw && !(flags & NC_HF_PASSWORD)) {
            sec_fail(c, NET_SEC_PW_UNPROVEN, "the host has no session password, but you set one");
            return;
        }
        if ((flags & NC_HF_PASSWORD) && !c->havePw) {
            sec_fail(c, NET_SEC_PW_NEEDED, "the host has a session password: enter it in the launcher");
            return;
        }
        if (!nc_derive(&p->nk, 0, c->hsSk, o + 2, c->th, (flags & NC_HF_PASSWORD) ? c->pwh : NULL)) {
            sec_fail(c, NET_SEC_BAD, "the host's key exchange was not valid");
            return;
        }
        nc_wipe(c->hsSk, sizeof c->hsSk);
        memcpy(c->hostPk, o + 34, 32);
        LOG(c, "net: the host's identity %s %s", fps, c->byFp ? "matches the join code" : c->byKnown ? "is the one known for it"
            : "is new to this PC (remembered once connected)");
        put_hdr(c->authPkt, T_AUTH, 0, h->token);   /* sealed once (counter 0) and resent as it is */
        c->authLen = HDR + nc_seal(&p->nk, c->authPkt, HDR, p->blob, p->blobLen, c->authPkt + HDR);
        raw_send(c, from, c->authPkt, c->authLen);
        c->hsStage = HS_AUTH;
        c->authSends = 1;
        p->lastPing = now;
        return;
    }
    if (c->hsStage != HS_AUTH) return;
    if (h->type == T_HSFAIL) {
        uint8_t m[33];
        if (n != HDR + 1 + NC_SIG) return;
        memcpy(m, c->th, 32);
        m[32] = b[HDR];
        if (!nc_check(b + HDR + 1, c->hostPk, "rf4mp-fail-1", m, 33)) return;
        if (b[HDR] == HSF_LOCKED) sec_fail(c, NET_SEC_PW_LOCKED, "too many wrong passwords - wait a minute");
        else sec_fail(c, NET_SEC_PW_WRONG, "wrong session password");
        return;
    }
    if (h->type != T_ACCEPT && h->type != T_REJECT) return;
    if ((len = open_live(p, b, n, pt)) < 0) return;
    /* secnet: the peer id is netc_my_id's answer and sizes every per-player table above */
    if (h->type == T_ACCEPT && (h->arg < 1 || h->arg >= NET_MAX_PEERS)) {
        LOG(c, "net: the host's ACCEPT named peer id %u; ignored", h->arg);
        return;
    }
    if (len > NET_MAX_BLOB) len = NET_MAX_BLOB;
    memcpy(c->connReply, pt, (size_t)len);
    c->connReplyLen = len;
    if (h->type == T_ACCEPT) {
        p->state = P_LIVE;
        p->link = c->viaRelay ? NET_LINK_RELAYED : c->punchSeen ? NET_LINK_PUNCHED : NET_LINK_DIRECT;
        p->lastHeard = p->lastPing = p->upAt = now;
        c->me = h->arg;
        c->connResult = NET_OK;
        c->hostKeyVia = c->byFp ? 1 : c->byKnown && !c->tofuNew ? 2 : 3;
        push_ev(c, NET_EV_CONNECT, 0, 0, 0, dup_bytes(pt, len), len);
    } else {
        p->state = P_FREE;
        c->connResult = h->arg == 1 ? NET_FULL : NET_REJECTED;
    }
    SetEvent(c->connEv);
}

/* Transport proto 1: builds before netcrypt. A host tells such a guest to update (the accept callback's
 * reply, plain, as those builds read it); a guest takes an old host's REJECT to its empty probe. */
static void legacy(NetCtx *c, const SOCKADDR_IN *from, const uint8_t *b, int n, uint64_t now)
{
    const Hdr *h = (const Hdr *)b;
    uint8_t reply[NET_MAX_BLOB], pkt[HDR + NET_MAX_BLOB];
    int rlen = 0, len = n - HDR;
    if (c->host) {
        /* an empty one is a newer guest's probe: no answer (it would say "old host") */
        if (h->type != T_CONNECT || len <= 0 || len > NET_MAX_BLOB || !h->token || !c->accept) return;
        if (!rate_ok(&c->sgWin, &c->sgCount, SIGNED_PER_S, now)) return;
        c->accept(NET_PEER_LEGACY, b + HDR, len, reply, &rlen);   /* refuses: only its reply is used */
        if (rlen < 0 || rlen > NET_MAX_BLOB) rlen = 0;
        if (rlen > len && rlen > 8) rlen = len > 8 ? len : 8;     /* secnet: no reflection (no handshake here) */
        put_hdr_v(pkt, PROTO_OLD, T_REJECT, 2, h->token);
        memcpy(pkt + HDR, reply, (size_t)rlen);
        raw_send(c, from, pkt, HDR + rlen);
        return;
    }
    if (c->peer[0].state == P_CONNECTING && c->hsStage == HS_HELLO && c->probes && h->type == T_REJECT
        && h->token == c->peer[0].token && same_addr(from, &c->peer[0].addr))
        sec_fail(c, NET_SEC_OLD_HOST, "different mod version: the host's is older - it must update");
}

/* Returns 1 when it stopped at RECV_PASS_MAX with datagrams possibly left (the thread comes back at once). */
static int recv_all(NetCtx *c, uint64_t now)
{
    uint8_t b[2048], pt[2048];
    const Hdr *h = (const Hdr *)b;
    int pass = 0;
    for (;;) {
        SOCKADDR_IN from;
        int fl = sizeof from, n, id, len;
        Peer *p;
        if (++pass > RECV_PASS_MAX) return 1;   /* secnet: a flood must not hold the lock the game thread needs */
        n = recvfrom(c->sock, (char *)b, sizeof b, 0, (SOCKADDR *)&from, &fl);
        if (n == SOCKET_ERROR) {
            int e = WSAGetLastError();
            if (e == WSAEMSGSIZE || e == WSAECONNRESET) continue;
            break;
        }
        if (from.sin_family != AF_INET || nat_intercept(c, &from, b, &n, now)) continue;
        /* secnet: nothing this transport sends is longer than DGRAM (a longer one would let an UNREL
         * message exceed NET_MAX_UNREL, which receivers size their buffers by) */
        if (n < HDR || n > DGRAM || h->magic != MAGIC) continue;
        if (h->proto == PROTO_OLD) { legacy(c, &from, b, n, now); continue; }
        if (h->proto != PROTO) continue;
        if (h->type == T_PUNCH) {                 /* only opens routers; a guest notes the host's */
            if (!c->host && c->peer[0].state == P_CONNECTING && h->token == c->session && same_addr(&from, &c->peer[0].addr)) {
                if (!c->punchSeen) LOG(c, "net: the host's punch packets arrive");
                c->punchSeen = 1;
            }
            continue;
        }
        if (c->host) {
            if (h->type == T_CONNECT) { on_hello(c, &from, h->token, b + HDR, n - HDR, now); continue; }
            if (h->type == T_AUTH) { on_auth(c, &from, b, n, now); continue; }
            if (h->type == T_HELLO || h->type == T_HSFAIL || h->type == T_SBYE) continue;
            /* netcrypt: a link is its token and its keys; only a datagram that opens counts (and moves it) */
            if (!(p = find_token(c, h->token))) {
                if (h->type != T_BYE && n >= HDR + NC_OVERHEAD && !pend_find(c, h->token)) send_sbye(c, &from, h->token, now);
                continue;
            }
            if ((len = open_live(p, b, n, pt)) < 0) continue;
            if (!same_addr(&p->addr, &from)) migrate(c, p, &from);   /* the guest's address changed */
        } else {
            p = &c->peer[0];
            if (p->state == P_FREE || p->token != h->token) continue;
            if (p->state == P_CONNECTING) { guest_handshake(c, &from, b, n, now); continue; }
            if (h->type == T_SBYE) {              /* the host forgot this link (signed: no stranger can end it) */
                if (n == HDR + NC_SIG && nc_check(b + HDR, c->hostPk, "rf4mp-bye-1", &h->token, 4)) {
                    LOG(c, "net: the host does not know this link any more (signed goodbye)");
                    drop_peer(c, p, NET_BYE_REMOTE);
                }
                continue;
            }
            if ((len = open_live(p, b, n, pt)) < 0) continue;
            if (!same_addr(&p->addr, &from)) migrate(c, p, &from);   /* the host's address changed */
        }
        id = (int)(p - c->peer);
        /* netsave: a silence of NET_QUIET_DROP_MS that ended is a survived drop (link statistics) */
        if (p->state == P_LIVE && now - p->lastHeard >= (uint64_t)NET_QUIET_DROP_MS * 1000) p->st.drops++;
        p->lastHeard = now;
        p->st.pktsRecv++;
        p->st.bytesRecv += n;
        switch (h->type) {
        case T_UNREL:
            if (len > 0 && queue_room(c, (uint32_t)len)) push_ev(c, NET_EV_MSG, id, 0, 0, dup_bytes(pt, len), len);
            p->lastData = now;
            break;
        case T_REL:
            recv_rel(c, p, pt, len);
            p->lastData = now;
            if (p->qOver) {   /* secnet: queue_room refused a reliable message */
                LOG(c, "net: peer %d sent more than this side holds (%llu bytes wait for the game); link dropped", id,
                    (unsigned long long)c->qBytes);
                send_pkt(c, p, T_BYE, NET_BYE_TIMEOUT, NULL, 0);
                drop_peer(c, p, NET_BYE_TIMEOUT);
            }
            break;
        case T_ACK:  on_ack(p, pt, len, now); break;
        case T_PING: if (len >= 8) send_pkt(c, p, T_PONG, 0, pt, 8); break;
        case T_PONG:
            if (len >= 8) {
                uint64_t t;
                memcpy(&t, pt, 8);
                if (t <= now) {
                    rtt_sample(p, (int64_t)(now - t));
                    p->lastPongRtt = (int64_t)(now - t);   /* netsave: the ping times shown in the F9 panel */
                    p->pongRttSum += p->lastPongRtt;
                    p->pongN++;
                    p->st.pongsRecv++;
                }
            }
            break;
        case T_BYE:
            LOG(c, "net: peer %d said goodbye (reason %d)", id, h->arg);
            drop_peer(c, p, NET_BYE_REMOTE);
            break;
        }
    }
    return 0;
}

/* netsave: a window sample of the cumulative counters once a second (netc_stats). */
static void stats_sample(Peer *p, uint64_t now)
{
    StatSample *s;
    if (p->winCount && now - p->win[(p->winHead + STATS_SAMPLES - 1) % STATS_SAMPLES].at < STATS_EVERY_US) return;
    s = &p->win[p->winHead];
    s->at = now;
    s->sent = p->st.bytesSent;
    s->recv = p->st.bytesRecv;
    s->pings = p->st.pingsSent;
    s->pongs = p->st.pongsRecv;
    s->frags = p->st.relFrags;
    s->resends = p->st.resends;
    p->winHead = (p->winHead + 1) % STATS_SAMPLES;
    if (p->winCount < STATS_SAMPLES) p->winCount++;
}

/* One pass over a peer. Returns 1 while reliable data is queued or in flight. */
/* netcrypt, guest: a new ephemeral key and the CONNECT that carries it (padded to CONNECT_BODY). */
static void make_hello(NetCtx *c, uint32_t token)
{
    uint8_t rnd[32], *o = c->helloPkt + put_hdr(c->helloPkt, T_CONNECT, 0, token);
    netc_random(c, rnd, 32);
    memset(o, 0, CONNECT_BODY);
    o[0] = NC_HS_VER;
    nc_ephemeral(c->hsSk, c->hsPk, rnd);
    memcpy(o + 2, c->hsPk, 32);
    nc_wipe(rnd, sizeof rnd);
    c->hsStage = HS_HELLO;
}

static int service(NetCtx *c, Peer *p, int id, uint64_t now)
{
    if (p->state == P_CONNECTING) {
        if (now - p->lastPing >= PING_US) {   /* netcrypt: CONNECT (the ephemeral key) until HELLO, then AUTH */
            if (c->hsStage == HS_AUTH && ++c->authSends > AUTH_TRIES) {
                LOG(c, "net: no answer to the handshake's second step; starting it again");   /* the host lost it */
                make_hello(c, p->token);
            }
            if (c->hsStage == HS_AUTH) raw_send(c, &p->addr, c->authPkt, c->authLen);
            else raw_send(c, &p->addr, c->helloPkt, (int)sizeof c->helloPkt);
            p->st.pktsSent++;
            p->lastPing = now;
        }
        if (c->hsStage == HS_HELLO && c->probes < PROBE_MAX && now >= c->nextProbe) {   /* an old host answers this */
            uint8_t b[HDR];
            put_hdr_v(b, PROTO_OLD, T_CONNECT, 0, p->token);
            raw_send(c, &p->addr, b, HDR);
            c->probes++;
            c->nextProbe = now + 1000000;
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
        p->st.pingsSent++;
    }
    stats_sample(p, now);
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
        busy = recv_all(c, now);
        nat_service(c, now);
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
        if (p->state == P_LIVE) {                 /* straight to the wire, past the test hook; sealed (netcrypt) */
            uint8_t b[HDR], s[HDR + NC_OVERHEAD];
            int k;
            put_hdr(b, T_BYE, NET_BYE_REMOTE, p->token);
            for (k = 0; k < 2; k++) {
                memcpy(s, b, HDR);
                nc_seal(&p->nk, s, HDR, NULL, 0, s + HDR);
                wire(c, &p->addr, s, (int)sizeof s);
            }
        }
        drop_peer(c, p, NET_BYE_LOCAL);
    }
    for (i = 0; i < PEND_MAX; i++) pend_free(&c->pend[i]);
    nc_wipe(c->hsSk, sizeof c->hsSk);
    c->hsStage = 0;
    nat_reset(c);
    LeaveCriticalSection(&c->cs);
    c->stop = 1;
    SetEvent(c->wakeEv);
    WaitForSingleObject(c->thread, INFINITE);
    CloseHandle(c->thread);
    if (c->resolver && WaitForSingleObject(c->resolver, 3000) == WAIT_OBJECT_0) {   /* a slow DNS: nat_start / destroy wait */
        CloseHandle(c->resolver);
        c->resolver = NULL;
    }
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
    c->qBytes = 0;
    c->qFullLogged = 0;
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
    if (c->resolver) { WaitForSingleObject(c->resolver, INFINITE); CloseHandle(c->resolver); }
    if (c->id) { nc_wipe(c->id, sizeof *c->id); VirtualFree(c->id, 0, MEM_RELEASE); }
    nc_wipe(c->pwh, sizeof c->pwh);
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
    load_identity(c);   /* netcrypt: rf4mp\host_key.bin, made on the first host */
    if (!c->id) return 0;
    c->host = 1;
    c->me = 0;
    c->accept = accept;
    do c->session = rnd(c) ^ (uint32_t)now_us(); while (!c->session);
    if (!start(c, port)) { c->host = 0; c->me = -1; return 0; }
    LOG(c, "net: hosting on UDP %u", port);
    if (c->stunName[0] || c->relayName[0]) {
        LOG(c, "net: join code: asking %s%s%s (session %08X)", c->stunName[0] ? "the STUN server " : "",
            c->stunName[0] ? c->stunName : "", c->relayName[0] ? " and the relay" : "", c->session);
        nat_start(c);
    }
    return 1;
}

int netc_connect(NetCtx *c, const char *host, uint16_t port, const void *blob, int len,
                 int timeout_ms, void *reply, int *replyLen)
{
    ADDRINFOA hints, *res = NULL;
    SOCKADDR_IN a;
    WSADATA w;
    JoinCode jc;
    char ps[8], as[64];
    uint32_t token;
    int r, byCode;
    Peer *p = &c->peer[0];
    if (c->running || len < 0 || len > NET_MAX_BLOB || (len && !blob)) return NET_ERROR;
    c->secCode = 0;
    c->secWhy[0] = 0;
    c->hostKeyVia = 0;
    if ((byCode = jc_decode(host, &jc) && jc.kind == JC_HOST) != 0 && jc.ver < 2) {   /* netcrypt: no identity in it */
        c->secCode = NET_SEC_OLD_CODE;
        snprintf(c->secWhy, sizeof c->secWhy, "this join code is from an older mod version: ask for a new one");
        LOG(c, "net: %s", c->secWhy);
        return NET_SECURITY;
    }
    if (byCode) {   /* a join code: no name to resolve */
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = jc.ip;
        a.sin_port = htons(jc.port);
    } else if (WSAStartup(MAKEWORD(2, 2), &w)) return NET_ERROR;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    snprintf(ps, sizeof ps, "%u", port);
    if (!byCode) {
        r = getaddrinfo(host, ps, &hints, &res);
        if (!r && res) memcpy(&a, res->ai_addr, sizeof a);
        if (res) freeaddrinfo(res);
        WSACleanup();
        if (r || !res) { LOG(c, "net: cannot resolve %s", host); return NET_ERROR; }
    }

    /* netcrypt: what the host's identity key must be: the code's fingerprint, else the one known for this
     * address (known_hosts; or the new one the player accepted, netc_trust_key), else trust on first use */
    c->byFp = byCode;
    c->byKnown = c->tofuNew = 0;
    if (byCode) memcpy(c->fp, jc.fp, NC_FP_BYTES);
    else {
        nc_kh_addr(c->khAddr, sizeof c->khAddr, host, port);
        if (c->trustAddr[0] && !strcmp(c->trustAddr, c->khAddr)) {
            memcpy(c->knownPk, c->trustPk, 32);
            c->byKnown = c->tofuNew = 1;          /* stored once connected */
        } else if (kh_lookup(c, c->khAddr, c->knownPk)) c->byKnown = 1;
        else c->tofuNew = 1;
        c->trustAddr[0] = 0;
    }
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
    make_hello(c, token);
    c->probes = 0;
    c->nextProbe = now_us() + PROBE_FIRST_US;
    c->session = byCode ? jc.session : 0;
    c->joinByCode = byCode;
    if (!start(c, 0)) { p->state = P_FREE; c->joinByCode = 0; return NET_ERROR; }
    if (byCode) {
        LOG(c, "net: joining by code: the host is at %s (session %08X)", addr_str(&a, as, sizeof as), jc.session);
        nat_start(c);
    } else {
        LOG(c, "net: connecting to %s:%u", host, port);
    }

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
    if (r == NET_OK) LOG(c, "net: connected as peer %d (%s, encrypted)", c->me, p->link == NET_LINK_RELAYED ? "through the relay"
                         : p->link == NET_LINK_PUNCHED ? "punched through" : "direct");
    else LOG(c, "net: connect failed (%s)", r == NET_TIMEOUT ? (byCode ? "no answer: the host did not punch through"
             " (its reply code) and no relay link came up" : "no answer") : r == NET_FULL ? "host full"
             : r == NET_SECURITY ? c->secWhy : "refused");
    /* netcrypt: a host this PC joined by address for the first time (or whose new key the player accepted)
     * proved it holds that key (its sealed answer opened): remember it for that address */
    if ((r == NET_OK || r == NET_REJECTED || r == NET_FULL) && !byCode && c->tofuNew) {
        if (kh_store(c, c->khAddr, c->hostPk)) LOG(c, "net: remembered the host's identity for %s (known_hosts)", c->khAddr);
        else if (c->keyDir[0]) LOG(c, "net: could not write known_hosts");
    }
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
    if (q) ev_taken(c, q);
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
    if (q) ev_taken(c, q);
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

int netc_quiet_ms(NetCtx *c, int peer)
{
    int r = -1;
    if (peer < 0 || peer >= NET_MAX_PEERS) return -1;
    EnterCriticalSection(&c->cs);
    if (c->peer[peer].state == P_LIVE) r = (int)((now_us() - c->peer[peer].lastHeard) / 1000);
    LeaveCriticalSection(&c->cs);
    return r;
}

int netc_peer_addr(NetCtx *c, int peer, char *buf, int n)
{
    int r = 0;
    if (!buf || n <= 0) return 0;
    buf[0] = 0;
    if (peer < 0 || peer >= NET_MAX_PEERS) return 0;
    EnterCriticalSection(&c->cs);
    if (c->peer[peer].state == P_LIVE) {
        addr_str(&c->peer[peer].addr, buf, n);
        r = is_fake(&c->peer[peer].addr) ? 2 : 1;
    }
    LeaveCriticalSection(&c->cs);
    return r;
}

int netc_timeout_ms(NetCtx *c) { return (int)c->timeoutMs; }

/* Tests: a new socket on a new port, as a router's new mapping looks to the other side. */
int netc_test_rebind(NetCtx *c)
{
    SOCKET s;
    SOCKADDR_IN a;
    DWORD off = FALSE, ret;
    if (!c->running) return 0;
    if ((s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)) == INVALID_SOCKET) return 0;
    WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof off, NULL, 0, &ret, NULL, NULL);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    if (bind(s, (SOCKADDR *)&a, sizeof a)) { closesocket(s); return 0; }
    EnterCriticalSection(&c->cs);
    WSAEventSelect(c->sock, NULL, 0);
    closesocket(c->sock);
    c->sock = s;
    WSAEventSelect(c->sock, c->sockEv, FD_READ);
    LeaveCriticalSection(&c->cs);
    return 1;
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
        uint64_t now = now_us();
        *out = p->st;
        out->rttMs = (int)(p->srtt / 1000);
        out->cwnd = (int)p->cwnd;
        out->inFlight = (int)(p->sndNext - p->sndUna);
        out->queuedBytes = p->rQueued;
        /* netsave: link statistics (DESIGN.md section 4, Link statistics) */
        out->lastRttMs = p->pongN ? (int)(p->lastPongRtt / 1000) : -1;
        out->avgRttMs = p->pongN ? (int)(p->pongRttSum / p->pongN / 1000) : -1;
        out->rttVarMs = (int)(p->rttvar / 1000);
        out->quietMs = (int)((now - p->lastHeard) / 1000);
        out->dataQuietMs = p->lastData ? (int)((now - p->lastData) / 1000) : -1;
        out->upMs = (int)((now - p->upAt) / 1000);
        if (p->winCount) {   /* the oldest kept sample up to now */
            const StatSample *s = &p->win[p->winCount < STATS_SAMPLES ? 0 : p->winHead];
            out->winMs = (int)((now - s->at) / 1000);
            out->winSent = p->st.bytesSent - s->sent;
            out->winRecv = p->st.bytesRecv - s->recv;
            out->winPings = p->st.pingsSent - s->pings;
            out->winPongs = p->st.pongsRecv - s->pongs;
            out->winFrags = p->st.relFrags - s->frags;
            out->winResends = p->st.resends - s->resends;
        }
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

/* ------------------------------------------------------------------ NAT traversal API */

void netc_set_nat(NetCtx *c, const char *stun, const char *relay)
{
    EnterCriticalSection(&c->cs);
    snprintf(c->stunName, sizeof c->stunName, "%s", stun ? stun : "");
    snprintf(c->relayName, sizeof c->relayName, "%s", relay ? relay : "");
    LeaveCriticalSection(&c->cs);
}

int netc_is_join_code(const char *s)
{
    JoinCode jc;
    return jc_decode(s, &jc) && jc.kind == JC_HOST;
}

static int make_code(NetCtx *c, int kind, char *buf, int n)
{
    const SOCKADDR_IN *ep;
    JoinCode jc;
    char t[JC_TEXTLEN];
    int ok = 0;
    if (n > 0) buf[0] = 0;
    EnterCriticalSection(&c->cs);
    memset(&jc, 0, sizeof jc);
    if (c->running && c->natOn && (kind == JC_HOST ? c->host && c->id : c->joinByCode) && (ep = code_ep(c)) != NULL) {
        if (kind == JC_HOST) nc_fingerprint(c->id->pk, jc.fp);   /* netcrypt: a guest takes no other host key */
        jc.kind = kind;
        jc.ip = ep->sin_addr.s_addr;
        jc.port = ntohs(ep->sin_port);
        jc.session = c->session;
        jc_encode(&jc, t);
        snprintf(buf, n, "%s", t);
        ok = 1;
    }
    LeaveCriticalSection(&c->cs);
    return ok;
}

int netc_join_code(NetCtx *c, char *buf, int n) { return make_code(c, JC_HOST, buf, n); }
int netc_reply_code(NetCtx *c, char *buf, int n) { return make_code(c, JC_REPLY, buf, n); }

int netc_punch(NetCtx *c, const char *replyCode, char *msg, int n)
{
    JoinCode jc;
    SOCKADDR_IN a;
    char as[64], tmp[160];
    int ok = 0;
    if (!msg) { msg = tmp; n = sizeof tmp; }
    EnterCriticalSection(&c->cs);
    if (!c->running || !c->host)
        snprintf(msg, n, "Not hosting.");
    else if (!jc_decode(replyCode, &jc))
        snprintf(msg, n, "That is not a valid code (a typo?).");
    else if (jc.kind != JC_REPLY)
        snprintf(msg, n, "That is a join code: ask the guest for the reply code its join window shows.");
    else if (jc.session != c->session)
        snprintf(msg, n, "That reply code answers an older join code of yours: give the guest the current one.");
    else {
        set_ep(&a, jc.ip, jc.port);
        add_punch(c, &a, 0, now_us());
        snprintf(msg, n, "Opening the way for the guest at %s (2 minutes) ...", addr_str(&a, as, sizeof as));
        LOG(c, "net: punching to the guest at %s (its reply code)", as);
        ok = 1;
    }
    snprintf(c->punchNote, sizeof c->punchNote, "%s", msg);
    LeaveCriticalSection(&c->cs);
    if (ok) SetEvent(c->wakeEv);
    return ok;
}

static const char *ns_word(int st, int asking)
{
    return st == NS_RESOLVING ? "looking up" : st == NS_ASK || asking ? "asking" : st == NS_OK ? "ok" : st == NS_FAIL ? "no answer" : "off";
}

int netc_nat_line(NetCtx *c, char *buf, int n)
{
    char as[64], rs[96] = "";
    int ok = 1, i, punching = 0;
    if (n > 0) buf[0] = 0;
    EnterCriticalSection(&c->cs);
    if (c->relayState != NS_OFF)
        snprintf(rs, sizeof rs, "; relay %s: %s", c->relayName,
                 c->relayState == NS_FAIL && c->relayErr == RE_TAKEN ? "session taken"
                 : c->relayState == NS_FAIL && c->relayErr == RE_NOHOST ? "the host is not there"
                 : c->relayState == NS_OK ? (c->host ? "registered" : c->viaRelay ? "in use" : "joined")
                 : ns_word(c->relayState, 0));
    for (i = 0; i < PUNCH_MAX; i++) punching += c->punch[i].until != 0;
    if (!c->running) ok = 0;
    else if (c->host) {
        if (!c->natOn) snprintf(buf, n, "Join codes are off (stun= and relay= are empty in rf4mp.ini)");
        else if (c->stunState == NS_OK)
            snprintf(buf, n, "STUN %s: public address %s%s%s", c->stunName, addr_str(&c->pub, as, sizeof as), rs,
                     punching ? "; punching to a guest" : "");
        else if (c->stunState != NS_OFF)
            snprintf(buf, n, "STUN %s: %s%s%s", c->stunName, c->stunState == NS_FAIL ? "no answer, no join code from it" : ns_word(c->stunState, 0),
                     rs, punching ? "; punching to a guest" : "");
        else snprintf(buf, n, "STUN off%s", rs);
    } else if (c->joinByCode) {
        const Peer *p0 = &c->peer[0];
        const char *what = p0->state == P_LIVE ? (p0->link == NET_LINK_RELAYED ? "connected through the relay"
                         : p0->link == NET_LINK_PUNCHED ? "connected (punched through)" : "connected directly")
                         : c->viaRelay ? "trying through the relay"
                         : c->punchSeen ? "the host is opening its router"
                         : "waiting for the host to open its router";
        snprintf(buf, n, "Joining by code: %s; STUN: %s%s", what,
                 c->stunState == NS_OK ? addr_str(&c->pub, as, sizeof as) : ns_word(c->stunState, 0), rs);
    } else ok = 0;
    LeaveCriticalSection(&c->cs);
    return ok;
}

int netc_link(NetCtx *c, int peer)
{
    int r = -1;
    if (peer < 0 || peer >= NET_MAX_PEERS) return -1;
    EnterCriticalSection(&c->cs);
    if (c->peer[peer].state == P_LIVE) r = c->peer[peer].link;
    LeaveCriticalSection(&c->cs);
    return r;
}

void netc_set_nat_sim(NetCtx *c, int flags)
{
    EnterCriticalSection(&c->cs);
    c->natSim = flags;
    LeaveCriticalSection(&c->cs);
}

/* ------------------------------------------------------------------ netcrypt API */

void netc_set_key_dir(NetCtx *c, const char *dir)
{
    EnterCriticalSection(&c->cs);
    if (strcmp(c->keyDir, dir ? dir : "") && c->id && !c->running) {   /* another folder: its own host key (tests) */
        nc_wipe(c->id, sizeof *c->id);
        VirtualFree(c->id, 0, MEM_RELEASE);
        c->id = NULL;
    }
    snprintf(c->keyDir, sizeof c->keyDir, "%s", dir ? dir : "");
    LeaveCriticalSection(&c->cs);
}

void netc_set_password(NetCtx *c, const void *pw, int len)
{
    uint8_t h[32] = {0};
    int ok = len > 0 && pw ? nc_password_hash(pw, len, h) : 0;   /* Argon2i: ~0.1 s, once */
    if (len > 0 && pw && !ok) LOG(c, "net: out of memory for the session password's hash; the handshake cannot use it");
    EnterCriticalSection(&c->cs);
    memcpy(c->pwh, h, sizeof h);
    c->havePw = ok;
    if (!ok) nc_wipe(c->pwh, sizeof c->pwh);
    LeaveCriticalSection(&c->cs);
    nc_wipe(h, sizeof h);
}

static void fp_of(const uint8_t pk[32], char out[NC_FP_TEXT])
{
    uint8_t fp[NC_FP_BYTES];
    nc_fingerprint(pk, fp);
    nc_fp_text(fp, out);
}

int netc_security(NetCtx *c, char *why, int n, char *detail, int dn)
{
    char now[NC_FP_TEXT], was[NC_FP_TEXT];
    int code;
    EnterCriticalSection(&c->cs);
    code = c->secCode;
    if (why && n > 0) snprintf(why, n, "%s", c->secWhy);
    if (detail && dn > 0) {
        fp_of(c->secPk, now);
        fp_of(c->knownPk, was);
        if (code == NET_SEC_KEY_CHANGED)
            snprintf(detail, dn, "WARNING: the host at %s does not show the identity key it had the last time this PC joined it.\n\n"
                     "Known identity:  %s\nThis time:          %s\n\n"
                     "This is expected only if the host reinstalled the mod, moved to another PC or deleted rf4mp\\host_key.bin. "
                     "It can also mean that someone else answers at that address and pretends to be the host: such a host "
                     "could send this game harmful files.\n\n"
                     "Ask the host, by another way than this game (a message, a call), which identity its F9 panel shows "
                     "(Connection tab). Join only if it is the new one above.\n\nJoin anyway and remember the new identity?",
                     c->khAddr, was, now);
        else if (code == NET_SEC_CODE_MISMATCH)
            snprintf(detail, dn, "The host that answered has the identity %s, which is not the one in the join code. "
                     "Check the code for a typo, or ask the host for its current code.", now);
        else if (code == NET_SEC_PW_UNPROVEN)
            snprintf(detail, dn, "You set a session password, but the host at %s has none, and this PC has not joined it before, "
                     "so nothing proves it is the host you mean. Clear the password field to join a host without a password, "
                     "or join with its join code.", c->khAddr);
        else snprintf(detail, dn, "%s", c->secWhy);
    }
    LeaveCriticalSection(&c->cs);
    return code;
}

int netc_trust_key(NetCtx *c)
{
    int ok = 0;
    EnterCriticalSection(&c->cs);
    if (c->secCode == NET_SEC_KEY_CHANGED) {
        memcpy(c->trustPk, c->secPk, 32);
        snprintf(c->trustAddr, sizeof c->trustAddr, "%s", c->khAddr);
        LOG(c, "net: the player accepts the new identity of %s for the next join", c->khAddr);
        ok = 1;
    }
    LeaveCriticalSection(&c->cs);
    return ok;
}

int netc_identity_line(NetCtx *c, char *buf, int n)
{
    char fps[NC_FP_TEXT];
    int ok = 0;
    if (n > 0) buf[0] = 0;
    EnterCriticalSection(&c->cs);
    if (c->running && c->host && c->id) {
        fp_of(c->id->pk, fps);
        snprintf(buf, n, "This host's identity: %s", fps);
        ok = 1;
    } else if (c->running && !c->host && c->peer[0].state == P_LIVE) {
        fp_of(c->hostPk, fps);
        snprintf(buf, n, "The host's identity: %s (%s)", fps, c->hostKeyVia == 1 ? "checked by the join code"
                 : c->hostKeyVia == 2 ? "the one known for this address" : "new to this PC: remembered for this address");
        ok = 1;
    }
    LeaveCriticalSection(&c->cs);
    return ok;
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
void net_set_nat(const char *stun, const char *relay) { netc_set_nat(gctx(), stun, relay); }
int  net_join_code(char *buf, int n) { return netc_join_code(gctx(), buf, n); }
int  net_reply_code(char *buf, int n) { return netc_reply_code(gctx(), buf, n); }
int  net_punch(const char *replyCode, char *msg, int n) { return netc_punch(gctx(), replyCode, msg, n); }
int  net_nat_line(char *buf, int n) { return netc_nat_line(gctx(), buf, n); }
int  net_link(int peer) { return netc_link(gctx(), peer); }
int  net_quiet_ms(int peer) { return netc_quiet_ms(gctx(), peer); }
int  net_peer_addr(int peer, char *buf, int n) { return netc_peer_addr(gctx(), peer, buf, n); }
int  net_timeout_ms(void) { return netc_timeout_ms(gctx()); }
void net_set_sim(int dropPct, int delayMs, int jitterMs) { netc_set_sim(gctx(), dropPct, delayMs, jitterMs); }
void net_set_nat_sim(int flags) { netc_set_nat_sim(gctx(), flags); }
void net_set_key_dir(const char *dir) { netc_set_key_dir(gctx(), dir); }
void net_set_password(const void *pw, int len) { netc_set_password(gctx(), pw, len); }
int  net_security(char *why, int n, char *detail, int dn) { return netc_security(gctx(), why, n, detail, dn); }
int  net_trust_key(void) { return netc_trust_key(gctx()); }
int  net_identity_line(char *buf, int n) { return netc_identity_line(gctx(), buf, n); }
