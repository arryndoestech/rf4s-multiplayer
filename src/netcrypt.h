/* netcrypt.h - encryption and host authentication for net.c (DESIGN.md section 4, "Encryption").
 *
 * Portable C over Monocypher 4.0.2 (third_party/monocypher, CC0 / 2-clause BSD; compiled into netcrypt.c,
 * so every program that builds net.c adds only src/netcrypt.c). No Windows CNG / bcrypt or any other OS
 * crypto: the same code runs under Wine / CrossOver. Nothing here touches files, sockets or the clock;
 * net.c brings the random bytes (netc_random) and does the I/O. tests/netcrypt_test.c checks it.
 *
 *   host identity  EdDSA (curve25519 + BLAKE2b, Monocypher's crypto_eddsa) key pair, long-term
 *   key exchange   X25519, an ephemeral pair per connection on both sides (forward secrecy)
 *   transcript     th = BLAKE2b-256("rf4mp-hs-1" | token | guest eph | host eph | host key | flags)
 *   keys           prk = BLAKE2b-512(key = X25519 secret, th | password hash), then one key per
 *                  direction: BLAKE2b-256(key = prk, "rf4mp g2h") / ("rf4mp h2g")
 *   datagrams      XChaCha20-Poly1305 (crypto_aead_lock), nonce = the direction's u64 counter, the
 *                  12-byte transport header as associated data; a 1024-counter replay window
 *   password       Argon2i (8 MB, 3 passes) of the session password, once per run, mixed into prk:
 *                  a host or guest without it cannot finish the handshake (no MITM on a first contact)
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define NC_KEY         32
#define NC_SIG         64
#define NC_TAG         16
#define NC_CTR         8
#define NC_OVERHEAD    (NC_CTR + NC_TAG)    /* what encryption adds to a datagram's body */
#define NC_FP_BYTES    10                   /* a host key fingerprint: 80 bits (in the join code) */
#define NC_FP_TEXT     20                   /* "XXXX-XXXX-XXXX-XXXX" + NUL */
#define NC_REPLAY_BITS 1024                 /* counters this far behind the newest are still taken once */
#define NC_HS_VER      1
#define NC_HF_PASSWORD 0x01                 /* host's hello flags: the session has a password (mixed into the keys) */
#define NC_KH_LINE     192                  /* a known_hosts line: "<address> <64 hex digits>" */

#ifdef __cplusplus
extern "C" {
#endif

typedef struct { uint8_t sk[64], pk[32]; } NcIdentity;                       /* a host's long-term key */
typedef struct { uint64_t top; int any; uint64_t bits[NC_REPLAY_BITS / 64]; } NcReplay;
typedef struct { uint8_t tx[NC_KEY], rx[NC_KEY]; uint64_t txCtr; NcReplay rp; int on; } NcLink;   /* one direction each */

void nc_wipe(void *p, size_t n);
int  nc_equal32(const uint8_t a[32], const uint8_t b[32]);                  /* constant time, 1 = equal */
void nc_hash(uint8_t *out, int outLen, const void *a, int an, const void *b, int bn);   /* BLAKE2b(a | b) */

/* identity: the 32-byte seed is the stored secret; it is wiped here */
void nc_identity(NcIdentity *id, uint8_t seed[32]);
void nc_fingerprint(const uint8_t pk[32], uint8_t fp[NC_FP_BYTES]);           /* BLAKE2b("rf4mp-hostkey-1" | pk), first 10 bytes */
void nc_fp_text(const uint8_t fp[NC_FP_BYTES], char out[NC_FP_TEXT]);         /* Crockford base32, groups of four */
/* the session password's hash (Argon2i, fixed salt; len 0 = no password: zeros). 0 = out of memory */
int  nc_password_hash(const void *pw, int len, uint8_t out[32]);

/* handshake */
void nc_ephemeral(uint8_t sk[32], uint8_t pk[32], const uint8_t rnd[32]);
void nc_transcript(uint8_t th[32], uint32_t token, const uint8_t ge[32], const uint8_t he[32], const uint8_t hostPk[32], uint8_t flags);
/* signatures over BLAKE2b-256(domain | msg) */
void nc_sign(uint8_t sig[NC_SIG], const NcIdentity *id, const char *domain, const void *msg, int len);
int  nc_check(const uint8_t sig[NC_SIG], const uint8_t pk[32], const char *domain, const void *msg, int len);   /* 1 = valid */
/* the link's keys from my ephemeral secret and the other side's ephemeral public key; pwh NULL = no
 * password. 0 = the other key was a low-order point (an all-zero secret): refuse the handshake. */
int  nc_derive(NcLink *l, int host, const uint8_t mySk[32], const uint8_t theirPk[32], const uint8_t th[32], const uint8_t *pwh);

/* datagrams: out = u64 counter | ciphertext | tag (ptLen + NC_OVERHEAD bytes, returned); ad = the header */
int  nc_seal(NcLink *l, const uint8_t *ad, int adLen, const uint8_t *pt, int ptLen, uint8_t *out);
/* -1 = forged, damaged or for another key; else the plaintext length. Does not touch the replay window. */
int  nc_open(const NcLink *l, const uint8_t *ad, int adLen, const uint8_t *in, int inLen, uint8_t *pt, uint64_t *ctr);
int  nc_replay_ok(const NcReplay *r, uint64_t ctr);                           /* 1 = new and inside the window */
void nc_replay_mark(NcReplay *r, uint64_t ctr);

/* known_hosts ("<address> <64 hex digits of the host key>", '#' comments). 1 = parsed. */
int  nc_kh_parse(const char *line, char *addr, int an, uint8_t pk[32]);
void nc_kh_format(char *out, int n, const char *addr, const uint8_t pk[32]);
void nc_kh_addr(char *out, int n, const char *host, unsigned port);          /* the lookup key: "name:port", lower case */

#ifdef __cplusplus
}
#endif
