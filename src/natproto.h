/* natproto.h - wire formats for NAT traversal (DESIGN.md section 4, NAT punch-through and relay):
 * join codes, STUN binding requests (RFC 5389) and the relay's datagrams.
 *
 * Shared by net.c and the standalone relay (relay/rf4mp_relay.c). Header-only and portable C (no
 * Windows headers), so every program that compiles net.c (the mod, the bots, the tests) needs no new
 * source file, and the relay also builds with gcc/clang on a Linux VPS.
 * Addresses: ip is an IPv4 address in network byte order (as in sin_addr.s_addr), port in host order.
 */
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(_MSC_VER)
#define NATP static __inline
#else
#define NATP static inline
#endif

#define NAT_STUN_PORT    3478                          /* when stun= names no port */
#define NAT_RELAY_PORT   47775                         /* when relay= names no port; the relay's default */

/* ------------------------------------------------------------------ join codes
 * Version 1 (reply codes; host codes of builds before netcrypt): 12 bytes: [0] 0x10 | kind, [1..4] IPv4
 * (network order), [5..6] port (big-endian), [7..10] session (little-endian), [11] check byte (FNV-1a of
 * bytes 0..10, low byte). Written as 20 Crockford base32 characters in groups of five:
 * "XXXXX-XXXXX-XXXXX-XXXXX".
 * Version 2 (netcrypt, host codes): 22 bytes: [0] 0x20 | kind, [1..10] as above, [11..20] the host key's
 * fingerprint (netcrypt.h nc_fingerprint, 80 bits: the guest refuses any other key at that address),
 * [21] check byte over bytes 0..20. 36 characters (176 bits + 4 zero bits) in groups of six:
 * "XXXXXX-XXXXXX-XXXXXX-XXXXXX-XXXXXX-XXXXXX".
 * Decoding ignores '-', spaces and case and reads O as 0 and I / L as 1; a mistyped character fails the
 * check byte (255 in 256). A version 1 host code decodes (ver 1) but carries no host identity: net.c
 * refuses to join with it ("an old join code"). */
enum { JC_HOST = 1,    /* the host's code: its public endpoint, given to guests (host= in rf4mp.ini) */
       JC_REPLY = 2 }; /* a guest's reply: its public endpoint + the host's session, given to the host */
#define JC_BYTES    12  /* version 1 */
#define JC_CHARS    20
#define JC2_BYTES   22  /* version 2 */
#define JC2_CHARS   36
#define JC_FP_BYTES 10  /* = NC_FP_BYTES */
#define JC_TEXTLEN  42  /* the longest text: 36 characters, 5 dashes, NUL */

typedef struct { int kind; uint32_t ip; uint16_t port; uint32_t session; int ver; uint8_t fp[JC_FP_BYTES]; } JoinCode;

NATP uint32_t natp_fnv(const uint8_t *p, int n)
{
    uint32_t h = 2166136261u;
    while (n-- > 0) h = (h ^ *p++) * 16777619u;
    return h;
}

/* A host code is written as version 2 (with jc->fp), a reply code as version 1. */
NATP void jc_encode(const JoinCode *jc, char out[JC_TEXTLEN])
{
    static const char A[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
    uint8_t b[JC2_BYTES];
    uint32_t acc = 0;
    int i, bits = 0, k = 0, o = 0, v2 = jc->kind == JC_HOST, nb = v2 ? JC2_BYTES : JC_BYTES, grp = v2 ? 6 : 5;
    b[0] = (uint8_t)((v2 ? 0x20 : 0x10) | (jc->kind & 15));
    memcpy(b + 1, &jc->ip, 4);
    b[5] = (uint8_t)(jc->port >> 8);
    b[6] = (uint8_t)jc->port;
    for (i = 0; i < 4; i++) b[7 + i] = (uint8_t)(jc->session >> (8 * i));
    if (v2) memcpy(b + 11, jc->fp, JC_FP_BYTES);
    b[nb - 1] = (uint8_t)natp_fnv(b, nb - 1);
    for (i = 0; i < nb || bits > 0; ) {
        if (bits < 5 && i < nb) { acc = (acc << 8) | b[i++]; bits += 8; }
        if (bits < 5) { acc <<= 5 - bits; bits = 5; }   /* the last character: zero padding */
        if (k && k % grp == 0) out[o++] = '-';
        out[o++] = A[(acc >> (bits - 5)) & 31];
        bits -= 5;
        k++;
    }
    out[o] = 0;
}

NATP int jc_char(int ch)
{
    if (ch >= 'a' && ch <= 'z') ch -= 32;
    if (ch == 'O') return 0;
    if (ch == 'I' || ch == 'L') return 1;
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'A' && ch <= 'Z' && ch != 'U') {   /* Crockford: no I, L, O, U */
        static const char A[] = "ABCDEFGHJKMNPQRSTVWXYZ";
        int i;
        for (i = 0; A[i]; i++) if (A[i] == ch) return 10 + i;
    }
    return -1;
}

/* 1 = s is a valid join code (of either kind and version); fills *jc (ver 1: no fingerprint, fp zero). */
NATP int jc_decode(const char *s, JoinCode *jc)
{
    uint8_t b[JC2_BYTES + 1];
    uint32_t acc = 0;
    int bits = 0, n = 0, k = 0, v, nb;
    if (!s) return 0;
    for (; *s; s++) {
        if (*s == '-' || *s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') continue;
        if ((v = jc_char((unsigned char)*s)) < 0 || ++k > JC2_CHARS) return 0;
        acc = (acc << 5) | (uint32_t)v;
        bits += 5;
        if (bits >= 8) {
            if (n >= JC2_BYTES) return 0;
            b[n++] = (uint8_t)(acc >> (bits - 8));
            bits -= 8;
        }
    }
    if (k == JC_CHARS && n == JC_BYTES) nb = JC_BYTES;
    else if (k == JC2_CHARS && n == JC2_BYTES) nb = JC2_BYTES;
    else return 0;
    if (acc & ((1u << bits) - 1)) return 0;   /* padding must be zero */
    if ((b[0] & 0xF0) != (nb == JC_BYTES ? 0x10 : 0x20) || b[nb - 1] != (uint8_t)natp_fnv(b, nb - 1)) return 0;
    jc->kind = b[0] & 15;
    if (jc->kind != JC_HOST && jc->kind != JC_REPLY) return 0;
    if (nb == JC2_BYTES && jc->kind != JC_HOST) return 0;   /* reply codes stay version 1 */
    jc->ver = nb == JC_BYTES ? 1 : 2;
    memcpy(&jc->ip, b + 1, 4);
    jc->port = (uint16_t)(b[5] << 8 | b[6]);
    jc->session = (uint32_t)b[7] | (uint32_t)b[8] << 8 | (uint32_t)b[9] << 16 | (uint32_t)b[10] << 24;
    if (nb == JC2_BYTES) memcpy(jc->fp, b + 11, JC_FP_BYTES); else memset(jc->fp, 0, JC_FP_BYTES);
    return jc->ip != 0 && jc->port != 0;
}

/* ------------------------------------------------------------------ STUN (RFC 5389 binding) */
#define STUN_COOKIE 0x2112A442u
#define STUN_HDR    20

NATP void natp_be16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
NATP void natp_be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
NATP uint16_t natp_rd16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
NATP uint32_t natp_rd32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* A binding request with no attributes. Returns its length (20). */
NATP int stun_request(uint8_t *b, const uint8_t tx[12])
{
    natp_be16(b, 0x0001);
    natp_be16(b + 2, 0);
    natp_be32(b + 4, STUN_COOKIE);
    memcpy(b + 8, tx, 12);
    return STUN_HDR;
}

/* 1 = looks like a STUN message (top two bits zero, the magic cookie). */
NATP int stun_is(const uint8_t *b, int n)
{
    return n >= STUN_HDR && (b[0] & 0xC0) == 0 && natp_rd32(b + 4) == STUN_COOKIE;
}

/* A binding success response with XOR-MAPPED-ADDRESS (fake servers in the tests). Returns its length. */
NATP int stun_response(uint8_t *b, const uint8_t tx[12], uint32_t ip, uint16_t port)
{
    uint32_t h;
    memcpy(&h, &ip, 4);
    natp_be16(b, 0x0101);
    natp_be16(b + 2, 12);
    natp_be32(b + 4, STUN_COOKIE);
    memcpy(b + 8, tx, 12);
    natp_be16(b + 20, 0x0020);
    natp_be16(b + 22, 8);
    b[24] = 0;
    b[25] = 1;                                   /* IPv4 */
    natp_be16(b + 26, (uint16_t)(port ^ (STUN_COOKIE >> 16)));
    {   /* the address bytes in network order, XORed with the cookie */
        const uint8_t *a = (const uint8_t *)&h;
        b[28] = a[0] ^ 0x21; b[29] = a[1] ^ 0x12; b[30] = a[2] ^ 0xA4; b[31] = a[3] ^ 0x42;
    }
    return 32;
}

/* Parses a binding success response for transaction tx. XOR-MAPPED-ADDRESS (0x0020, and the
 * pre-RFC 0x8020) wins over MAPPED-ADDRESS (0x0001). Returns 1 with *ip / *port filled. */
NATP int stun_parse(const uint8_t *b, int n, const uint8_t tx[12], uint32_t *ip, uint16_t *port)
{
    int len, off, found = 0;
    if (!stun_is(b, n) || natp_rd16(b) != 0x0101 || memcmp(b + 8, tx, 12)) return 0;
    len = natp_rd16(b + 2);
    if (len > n - STUN_HDR) return 0;
    for (off = STUN_HDR; off + 4 <= STUN_HDR + len; ) {
        int t = natp_rd16(b + off), l = natp_rd16(b + off + 2);
        const uint8_t *v = b + off + 4;
        if (off + 4 + l > STUN_HDR + len) break;
        if (l >= 8 && v[1] == 1 && (t == 0x0020 || t == 0x8020 || (t == 0x0001 && !found))) {
            uint8_t a[4];
            int x = t != 0x0001;
            *port = (uint16_t)(natp_rd16(v + 2) ^ (x ? STUN_COOKIE >> 16 : 0));
            a[0] = (uint8_t)(v[4] ^ (x ? 0x21 : 0)); a[1] = (uint8_t)(v[5] ^ (x ? 0x12 : 0));
            a[2] = (uint8_t)(v[6] ^ (x ? 0xA4 : 0)); a[3] = (uint8_t)(v[7] ^ (x ? 0x42 : 0));
            memcpy(ip, a, 4);
            found = x ? 2 : 1;
            if (x) break;
        }
        off += 4 + ((l + 3) & ~3);
    }
    return found != 0;
}

/* ------------------------------------------------------------------ relay datagrams
 * +0 u32 magic 'RF4R'  +4 u8 version (1)  +5 u8 type  +6 u16 channel  +8 u32 session  +12 body
 * (all little-endian; endpoints in bodies are 6 bytes: IPv4 in network order, port big-endian).
 *   R_HOST   host->relay   register / keep alive the session (every 15 s); answered R_HOSTOK
 *   R_HOSTOK relay->host   body = the host's endpoint as the relay sees it
 *   R_JOIN   guest->relay  join the session; answered R_JOINOK, and the host gets R_PEER
 *   R_JOINOK relay->guest  channel = the guest's; body = the host's endpoint, the guest's endpoint
 *   R_PEER   relay->host   channel = the guest's; body = the guest's endpoint (the host punches to it)
 *   R_DATA   both          body = one transport datagram; host->relay names the guest's channel,
 *                          relay->host names the sender's; the relay looks a guest up by its address
 *   R_ERR    relay->both   channel = RE_* */
#define RLY_MAGIC 0x52344652u   /* 'RF4R' */
#define RLY_VER   1
#define RLY_HDR   12
enum { R_HOST = 1, R_HOSTOK, R_JOIN, R_JOINOK, R_PEER, R_DATA, R_ERR };
enum { RE_TAKEN = 1,   /* another host holds this session */
       RE_NOHOST,      /* no host registered this session */
       RE_FULL };      /* the relay's tables are full */

NATP int rly_put(uint8_t *b, int type, uint16_t chan, uint32_t session)
{
    uint32_t m = RLY_MAGIC;
    memcpy(b, &m, 4);
    b[4] = RLY_VER;
    b[5] = (uint8_t)type;
    memcpy(b + 6, &chan, 2);
    memcpy(b + 8, &session, 4);
    return RLY_HDR;
}

NATP int rly_get(const uint8_t *b, int n, int *type, uint16_t *chan, uint32_t *session)
{
    uint32_t m;
    if (n < RLY_HDR) return 0;
    memcpy(&m, b, 4);
    if (m != RLY_MAGIC || b[4] != RLY_VER || b[5] < R_HOST || b[5] > R_ERR) return 0;
    *type = b[5];
    memcpy(chan, b + 6, 2);
    memcpy(session, b + 8, 4);
    return 1;
}

NATP void ep_put(uint8_t *b, uint32_t ip, uint16_t port) { memcpy(b, &ip, 4); natp_be16(b + 4, port); }
NATP void ep_get(const uint8_t *b, uint32_t *ip, uint16_t *port) { memcpy(ip, b, 4); *port = natp_rd16(b + 4); }

/* "name[:port]" -> name and port (defPort when none). Returns 0 for an empty or bad string. */
NATP int natp_split(const char *s, char *name, int cap, uint16_t *port, uint16_t defPort)
{
    const char *c;
    int n;
    long p = defPort;
    if (!s) return 0;
    while (*s == ' ') s++;
    c = strrchr(s, ':');
    n = c ? (int)(c - s) : (int)strlen(s);
    while (n > 0 && s[n - 1] == ' ') n--;
    if (n <= 0 || n >= cap) return 0;
    memcpy(name, s, n);
    name[n] = 0;
    if (c) {
        char *e;
        p = strtol(c + 1, &e, 10);
        if (p <= 0 || p > 65535) return 0;
    }
    *port = (uint16_t)p;
    return 1;
}
