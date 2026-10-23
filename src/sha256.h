/* SHA-256 (FIPS 180-4) and HMAC-SHA256 (RFC 2104), header only, no Windows API (joinauth: the session
 * password's challenge-response, DESIGN.md section 3 "Join approval and the session password").
 * Written for this mod from the standard's text; public domain. Compiled in on purpose: the hash
 * must be the same on every PC, and Windows' bcrypt is not guaranteed to be under Wine.
 * tests/joinauth_test.c checks it against the FIPS 180-2 and RFC 4231 vectors. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define SHA256_BYTES 32
#define SHA256_BLOCK 64

typedef struct { uint32_t h[8]; uint64_t len; uint8_t buf[SHA256_BLOCK]; uint32_t used; } Sha256;

static const uint32_t k_sha256K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static __inline uint32_t sha256_ror(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

static __inline void sha256_block(Sha256 *s, const uint8_t *p)
{
    uint32_t w[64], a, b, c, d, e, f, g, h, t1, t2;
    int i;
    for (i = 0; i < 16; i++)
        w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (i = 16; i < 64; i++) {
        uint32_t s0 = sha256_ror(w[i - 15], 7) ^ sha256_ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = sha256_ror(w[i - 2], 17) ^ sha256_ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = s->h[0]; b = s->h[1]; c = s->h[2]; d = s->h[3]; e = s->h[4]; f = s->h[5]; g = s->h[6]; h = s->h[7];
    for (i = 0; i < 64; i++) {
        t1 = h + (sha256_ror(e, 6) ^ sha256_ror(e, 11) ^ sha256_ror(e, 25)) + ((e & f) ^ (~e & g)) + k_sha256K[i] + w[i];
        t2 = (sha256_ror(a, 2) ^ sha256_ror(a, 13) ^ sha256_ror(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d; s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

static __inline void sha256_init(Sha256 *s)
{
    static const uint32_t iv[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    memcpy(s->h, iv, sizeof iv);
    s->len = 0;
    s->used = 0;
}

static __inline void sha256_update(Sha256 *s, const void *data, size_t n)
{
    const uint8_t *p = (const uint8_t *)data;
    s->len += n;
    while (n) {
        size_t take = SHA256_BLOCK - s->used;
        if (take > n) take = n;
        memcpy(s->buf + s->used, p, take);
        s->used += (uint32_t)take;
        p += take;
        n -= take;
        if (s->used == SHA256_BLOCK) { sha256_block(s, s->buf); s->used = 0; }
    }
}

static __inline void sha256_final(Sha256 *s, uint8_t out[SHA256_BYTES])
{
    uint64_t bits = s->len * 8;
    uint8_t pad = 0x80, zero = 0, lenBe[8];
    int i;
    sha256_update(s, &pad, 1);
    while (s->used != SHA256_BLOCK - 8) sha256_update(s, &zero, 1);
    for (i = 0; i < 8; i++) lenBe[i] = (uint8_t)(bits >> (56 - 8 * i));
    sha256_update(s, lenBe, 8);
    for (i = 0; i < 8; i++) {
        out[4 * i] = (uint8_t)(s->h[i] >> 24); out[4 * i + 1] = (uint8_t)(s->h[i] >> 16);
        out[4 * i + 2] = (uint8_t)(s->h[i] >> 8); out[4 * i + 3] = (uint8_t)s->h[i];
    }
    memset(s, 0, sizeof *s);
}

static __inline void sha256(const void *data, size_t n, uint8_t out[SHA256_BYTES])
{
    Sha256 s;
    sha256_init(&s);
    sha256_update(&s, data, n);
    sha256_final(&s, out);
}

/* HMAC-SHA256: the message given as up to two parts (b may be NULL). */
static __inline void hmac_sha256(const void *key, size_t keyLen, const void *a, size_t aLen, const void *b, size_t bLen,
                                 uint8_t out[SHA256_BYTES])
{
    uint8_t k[SHA256_BLOCK], pad[SHA256_BLOCK], inner[SHA256_BYTES];
    Sha256 s;
    int i;
    memset(k, 0, sizeof k);
    if (keyLen > SHA256_BLOCK) sha256(key, keyLen, k);
    else if (keyLen) memcpy(k, key, keyLen);
    for (i = 0; i < SHA256_BLOCK; i++) pad[i] = (uint8_t)(k[i] ^ 0x36);
    sha256_init(&s);
    sha256_update(&s, pad, sizeof pad);
    if (aLen) sha256_update(&s, a, aLen);
    if (b && bLen) sha256_update(&s, b, bLen);
    sha256_final(&s, inner);
    for (i = 0; i < SHA256_BLOCK; i++) pad[i] = (uint8_t)(k[i] ^ 0x5c);
    sha256_init(&s);
    sha256_update(&s, pad, sizeof pad);
    sha256_update(&s, inner, sizeof inner);
    sha256_final(&s, out);
    memset(k, 0, sizeof k);
    memset(pad, 0, sizeof pad);
    memset(inner, 0, sizeof inner);
}
