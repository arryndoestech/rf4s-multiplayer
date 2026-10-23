/* netcrypt.c - encryption and host authentication for net.c (see netcrypt.h; DESIGN.md section 4,
 * "Encryption"). Monocypher is compiled in here (one translation unit), so the build lines of the mod,
 * the bots and the tests add only this file. */
#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "netcrypt.h"

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4244)   /* monocypher.c 4.0.2 line 881: an intended u64 -> u32 truncation */
#endif
#include "../third_party/monocypher/monocypher.c"
#ifdef _MSC_VER
#pragma warning(pop)
#endif

void nc_wipe(void *p, size_t n) { crypto_wipe(p, n); }

int nc_equal32(const uint8_t a[32], const uint8_t b[32]) { return crypto_verify32(a, b) == 0; }

void nc_hash(uint8_t *out, int outLen, const void *a, int an, const void *b, int bn)
{
    crypto_blake2b_ctx h;
    crypto_blake2b_init(&h, (size_t)outLen);
    if (an > 0) crypto_blake2b_update(&h, (const uint8_t *)a, (size_t)an);
    if (bn > 0) crypto_blake2b_update(&h, (const uint8_t *)b, (size_t)bn);
    crypto_blake2b_final(&h, out);
}

void nc_identity(NcIdentity *id, uint8_t seed[32])
{
    crypto_eddsa_key_pair(id->sk, id->pk, seed);   /* wipes seed */
}

void nc_fingerprint(const uint8_t pk[32], uint8_t fp[NC_FP_BYTES])
{
    static const char dom[] = "rf4mp-hostkey-1";
    uint8_t h[32];
    nc_hash(h, 32, dom, (int)sizeof dom - 1, pk, 32);
    memcpy(fp, h, NC_FP_BYTES);
}

void nc_fp_text(const uint8_t fp[NC_FP_BYTES], char out[NC_FP_TEXT])
{
    static const char b32[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";   /* Crockford, as the join codes */
    uint32_t acc = 0;
    int i = 0, bits = 0, k = 0, o = 0;
    while (k < NC_FP_BYTES * 8 / 5) {   /* 80 bits = 16 characters exactly */
        if (bits < 5) { acc = (acc << 8) | fp[i++]; bits += 8; }
        if (k && k % 4 == 0) out[o++] = '-';
        out[o++] = b32[(acc >> (bits - 5)) & 31];
        bits -= 5;
        k++;
    }
    out[o] = 0;
}

int nc_password_hash(const void *pw, int len, uint8_t out[32])
{
    static const uint8_t salt[] = "rf4mp-session-password-1";
    crypto_argon2_config cfg;
    crypto_argon2_inputs in;
    void *work;
    memset(out, 0, 32);
    if (len <= 0) return 1;
    cfg.algorithm = CRYPTO_ARGON2_I;
    cfg.nb_blocks = 8192;   /* 8 MB */
    cfg.nb_passes = 3;
    cfg.nb_lanes = 1;
    if (!(work = malloc((size_t)cfg.nb_blocks * 1024))) return 0;
    in.pass = (const uint8_t *)pw;
    in.pass_size = (uint32_t)len;
    in.salt = salt;
    in.salt_size = (uint32_t)sizeof salt - 1;
    crypto_argon2(out, 32, work, cfg, in, crypto_argon2_no_extras);
    crypto_wipe(work, (size_t)cfg.nb_blocks * 1024);
    free(work);
    return 1;
}

void nc_ephemeral(uint8_t sk[32], uint8_t pk[32], const uint8_t rnd[32])
{
    memcpy(sk, rnd, 32);
    crypto_x25519_public_key(pk, sk);
}

void nc_transcript(uint8_t th[32], uint32_t token, const uint8_t ge[32], const uint8_t he[32], const uint8_t hostPk[32], uint8_t flags)
{
    static const char dom[] = "rf4mp-hs-1";
    uint8_t m[4 + 32 + 32 + 32 + 1];
    m[0] = (uint8_t)token; m[1] = (uint8_t)(token >> 8); m[2] = (uint8_t)(token >> 16); m[3] = (uint8_t)(token >> 24);
    memcpy(m + 4, ge, 32);
    memcpy(m + 36, he, 32);
    memcpy(m + 68, hostPk, 32);
    m[100] = flags;
    nc_hash(th, 32, dom, (int)sizeof dom - 1, m, (int)sizeof m);
}

void nc_sign(uint8_t sig[NC_SIG], const NcIdentity *id, const char *domain, const void *msg, int len)
{
    uint8_t h[32];
    nc_hash(h, 32, domain, (int)strlen(domain), msg, len);
    crypto_eddsa_sign(sig, id->sk, h, 32);
}

int nc_check(const uint8_t sig[NC_SIG], const uint8_t pk[32], const char *domain, const void *msg, int len)
{
    uint8_t h[32];
    nc_hash(h, 32, domain, (int)strlen(domain), msg, len);
    return crypto_eddsa_check(sig, pk, h, 32) == 0;
}

int nc_derive(NcLink *l, int host, const uint8_t mySk[32], const uint8_t theirPk[32], const uint8_t th[32], const uint8_t *pwh)
{
    static const uint8_t z0[32] = {0};
    uint8_t dh[32], prk[64], m[64];
    crypto_blake2b_ctx h;
    memset(l, 0, sizeof *l);
    crypto_x25519(dh, mySk, theirPk);
    if (nc_equal32(dh, z0)) { crypto_wipe(dh, sizeof dh); return 0; }
    memcpy(m, th, 32);
    memcpy(m + 32, pwh ? pwh : z0, 32);
    crypto_blake2b_keyed(prk, 64, dh, 32, m, 64);
    crypto_blake2b_keyed_init(&h, 32, prk, 64);
    crypto_blake2b_update(&h, (const uint8_t *)"rf4mp g2h", 9);
    crypto_blake2b_final(&h, host ? l->rx : l->tx);
    crypto_blake2b_keyed_init(&h, 32, prk, 64);
    crypto_blake2b_update(&h, (const uint8_t *)"rf4mp h2g", 9);
    crypto_blake2b_final(&h, host ? l->tx : l->rx);
    crypto_wipe(dh, sizeof dh);
    crypto_wipe(prk, sizeof prk);
    crypto_wipe(m, sizeof m);
    l->on = 1;
    return 1;
}

static void nonce_of(uint8_t n[24], uint64_t ctr)
{
    int i;
    memset(n, 0, 24);
    for (i = 0; i < 8; i++) n[i] = (uint8_t)(ctr >> (8 * i));
}

int nc_seal(NcLink *l, const uint8_t *ad, int adLen, const uint8_t *pt, int ptLen, uint8_t *out)
{
    uint8_t n[24];
    uint64_t ctr = l->txCtr++;
    int i;
    for (i = 0; i < 8; i++) out[i] = (uint8_t)(ctr >> (8 * i));
    nonce_of(n, ctr);
    crypto_aead_lock(out + NC_CTR, out + NC_CTR + ptLen, l->tx, n, ad, (size_t)adLen, pt, (size_t)ptLen);
    return ptLen + NC_OVERHEAD;
}

int nc_open(const NcLink *l, const uint8_t *ad, int adLen, const uint8_t *in, int inLen, uint8_t *pt, uint64_t *ctr)
{
    uint8_t n[24];
    uint64_t c = 0;
    int i, len = inLen - NC_OVERHEAD;
    if (!l->on || len < 0) return -1;
    for (i = 0; i < 8; i++) c |= (uint64_t)in[i] << (8 * i);
    nonce_of(n, c);
    if (crypto_aead_unlock(pt, in + NC_CTR + len, l->rx, n, ad, (size_t)adLen, in + NC_CTR, (size_t)len)) return -1;
    if (ctr) *ctr = c;
    return len;
}

int nc_replay_ok(const NcReplay *r, uint64_t ctr)
{
    uint64_t dd;
    if (!r->any || ctr > r->top) return 1;
    dd = r->top - ctr;
    if (dd >= NC_REPLAY_BITS) return 0;
    return !((r->bits[dd / 64] >> (dd % 64)) & 1);
}

void nc_replay_mark(NcReplay *r, uint64_t ctr)
{
    uint64_t dd;
    if (!r->any || ctr > r->top) {   /* shift the window up to ctr */
        uint64_t s = r->any ? ctr - r->top : NC_REPLAY_BITS;
        if (s >= NC_REPLAY_BITS) memset(r->bits, 0, sizeof r->bits);
        else {
            int w = (int)(s / 64), b = (int)(s % 64), i;
            for (i = NC_REPLAY_BITS / 64 - 1; i >= 0; i--) {
                uint64_t v = i - w >= 0 ? r->bits[i - w] << b : 0;
                if (b && i - w - 1 >= 0) v |= r->bits[i - w - 1] >> (64 - b);
                r->bits[i] = v;
            }
        }
        r->top = ctr;
        r->any = 1;
    }
    dd = r->top - ctr;
    if (dd < NC_REPLAY_BITS) r->bits[dd / 64] |= (uint64_t)1 << (dd % 64);
}

static int hexv(int c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

int nc_kh_parse(const char *line, char *addr, int an, uint8_t pk[32])
{
    int n = 0, i;
    while (*line == ' ' || *line == '\t') line++;
    if (!*line || *line == '#' || *line == '\r' || *line == '\n') return 0;
    while (line[n] && line[n] != ' ' && line[n] != '\t') n++;
    if (n <= 0 || n >= an) return 0;
    memcpy(addr, line, (size_t)n);
    addr[n] = 0;
    line += n;
    while (*line == ' ' || *line == '\t') line++;
    for (i = 0; i < 32; i++) {
        int a = hexv((unsigned char)line[2 * i]), b = a < 0 ? -1 : hexv((unsigned char)line[2 * i + 1]);
        if (a < 0 || b < 0) return 0;
        pk[i] = (uint8_t)(a << 4 | b);
    }
    line += 64;
    return !*line || *line == ' ' || *line == '\t' || *line == '\r' || *line == '\n';
}

void nc_kh_format(char *out, int n, const char *addr, const uint8_t pk[32])
{
    char hex[65];
    int i;
    for (i = 0; i < 32; i++) sprintf(hex + 2 * i, "%02x", pk[i]);
    snprintf(out, (size_t)n, "%s %s", addr, hex);
}

void nc_kh_addr(char *out, int n, const char *host, unsigned port)
{
    int i;
    snprintf(out, (size_t)n, "%s:%u", host ? host : "", port);
    for (i = 0; out[i]; i++) {
        if (out[i] >= 'A' && out[i] <= 'Z') out[i] = (char)(out[i] + 32);
        if (out[i] == ' ' || out[i] == '\t') out[i] = '_';
    }
}
