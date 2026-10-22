/* zipwrite.c - see zipwrite.h. Test: tests/zipwrite_test.c (round trip through its own inflater). */
#define _CRT_SECURE_NO_WARNINGS
#include <stdlib.h>
#include <string.h>
#include "zipwrite.h"

/* ------------------------------------------------------------------ CRC-32 (IEEE, reflected) */

static uint32_t s_crcTab[256];
static volatile long s_crcReady;

uint32_t zip_crc32(uint32_t crc, const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    if (!s_crcReady) {   /* any thread may build it; every builder writes the same values */
        uint32_t i, k, c;
        for (i = 0; i < 256; i++) {
            for (c = i, k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            s_crcTab[i] = c;
        }
        s_crcReady = 1;
    }
    crc = ~crc;
    while (n--) crc = s_crcTab[(crc ^ *b++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

/* ------------------------------------------------------------------ deflate, fixed Huffman codes */

static const uint16_t k_lenBase[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59,
                                        67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const uint8_t  k_lenExtra[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const uint16_t k_distBase[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769,
                                         1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
static const uint8_t  k_distExtra[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };

typedef struct {
    uint8_t *out;
    size_t   cap, len;
    uint64_t bits;
    int      nbits, over;
} BitOut;

static void put_bits(BitOut *b, uint32_t v, int n)   /* LSB first */
{
    b->bits |= (uint64_t)v << b->nbits;
    b->nbits += n;
    while (b->nbits >= 8) {
        if (b->len < b->cap) b->out[b->len++] = (uint8_t)b->bits; else b->over = 1;
        b->bits >>= 8;
        b->nbits -= 8;
    }
}

static void put_code(BitOut *b, uint32_t code, int n)   /* Huffman codes go MSB first */
{
    uint32_t r = 0;
    int i;
    for (i = 0; i < n; i++) r |= ((code >> i) & 1u) << (n - 1 - i);
    put_bits(b, r, n);
}

static void put_litlen(BitOut *b, int s)
{
    if (s < 144)      put_code(b, 0x30u + (uint32_t)s, 8);
    else if (s < 256) put_code(b, 0x190u + (uint32_t)(s - 144), 9);
    else if (s < 280) put_code(b, (uint32_t)(s - 256), 7);
    else              put_code(b, 0xC0u + (uint32_t)(s - 280), 8);
}

static void put_match(BitOut *b, int len, int dist)
{
    int i = 28, d = 29;
    while (k_lenBase[i] > len) i--;
    put_litlen(b, 257 + i);
    if (k_lenExtra[i]) put_bits(b, (uint32_t)(len - k_lenBase[i]), k_lenExtra[i]);
    while (k_distBase[d] > dist) d--;
    put_code(b, (uint32_t)d, 5);
    if (k_distExtra[d]) put_bits(b, (uint32_t)(dist - k_distBase[d]), k_distExtra[d]);
}

#define WIN_SIZE  32768
#define HASH_BITS 15
#define MAX_CHAIN 24

size_t zip_deflate_bound(size_t n) { return n + n / 8 + 64; }

size_t zip_deflate(const uint8_t *in, size_t n, uint8_t *out, size_t cap)
{
    BitOut b;
    int32_t *head = (int32_t *)malloc(sizeof(int32_t) << HASH_BITS), *prev = (int32_t *)malloc(sizeof(int32_t) * WIN_SIZE);
    size_t i = 0;
    if (!head || !prev) { free(head); free(prev); return 0; }
    memset(head, 0xFF, sizeof(int32_t) << HASH_BITS);
    memset(&b, 0, sizeof b);
    b.out = out; b.cap = cap;
    put_bits(&b, 1, 1);   /* BFINAL */
    put_bits(&b, 1, 2);   /* BTYPE 01: fixed Huffman codes */
#define HASH_AT(p) ((((uint32_t)in[p] << 10) ^ ((uint32_t)in[(p) + 1] << 5) ^ in[(p) + 2]) & ((1u << HASH_BITS) - 1))
#define INSERT(p) do { uint32_t h_ = HASH_AT(p); prev[(p) & (WIN_SIZE - 1)] = head[h_]; head[h_] = (int32_t)(p); } while (0)
    while (i < n && !b.over) {
        int best = 0, bestDist = 0;
        if (i + 3 <= n) {
            int32_t cand = head[HASH_AT(i)];
            int chain = MAX_CHAIN;
            size_t maxLen = n - i < 258 ? n - i : 258;
            while (cand >= 0 && i - (size_t)cand <= WIN_SIZE && chain--) {
                const uint8_t *a = in + i, *c = in + cand;
                size_t l = 0;
                if (c[best] == a[best]) while (l < maxLen && a[l] == c[l]) l++;
                if ((int)l > best) { best = (int)l; bestDist = (int)(i - (size_t)cand); if (l == maxLen) break; }
                cand = prev[cand & (WIN_SIZE - 1)];
            }
            INSERT(i);
        }
        if (best >= 3) {
            size_t k;
            put_match(&b, best, bestDist);
            for (k = 1; k < (size_t)best; k++) if (i + k + 3 <= n) INSERT(i + k);
            i += (size_t)best;
        } else {
            put_litlen(&b, in[i]);
            i++;
        }
    }
#undef INSERT
#undef HASH_AT
    put_litlen(&b, 256);   /* end of block */
    if (b.nbits) put_bits(&b, 0, 8 - b.nbits);
    free(head); free(prev);
    return b.over ? 0 : b.len;
}

/* ------------------------------------------------------------------ the archive */

void zip_dos_time(int year, int month, int day, int hour, int minute, int second, uint16_t *dosTime, uint16_t *dosDate)
{
    if (year < 1980) { year = 1980; month = 1; day = 1; hour = minute = second = 0; }
    if (year > 2107) year = 2107;
    *dosTime = (uint16_t)(hour << 11 | minute << 5 | second / 2);
    *dosDate = (uint16_t)((year - 1980) << 9 | month << 5 | day);
}

static void le16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void le32(uint8_t *p, uint32_t v) { le16(p, v & 0xFFFF); le16(p + 2, v >> 16); }

static int put(ZipWriter *z, const void *p, size_t n)
{
    if (z->failed) return 0;
    if (n && fwrite(p, 1, n, z->f) != n) { z->failed = 1; return 0; }
    z->at += (uint32_t)n;
    return 1;
}

int zip_open(ZipWriter *z, const char *path)
{
    memset(z, 0, sizeof *z);
    z->f = fopen(path, "wb");
    return z->f != NULL;
}

int zip_add(ZipWriter *z, const char *name, const void *data, size_t len, int compress, uint16_t dosTime, uint16_t dosDate)
{
    ZipEntry *e;
    uint8_t h[30], *packed = NULL;
    const void *body = data;
    size_t nlen = strlen(name), blen = len;
    if (z->failed || !z->f || z->count >= ZIP_MAX_ENTRIES || nlen >= sizeof z->e[0].name || len > 0xF0000000u
        || (uint64_t)z->at + len + 1024 > 0xF0000000u) { z->failed = 1; return 0; }
    e = &z->e[z->count];
    memcpy(e->name, name, nlen + 1);
    e->crc = zip_crc32(0, data, len);
    e->usize = (uint32_t)len;
    e->method = 0;
    e->dosTime = dosTime; e->dosDate = dosDate;
    e->offset = z->at;
    if (compress && len > 64 && (packed = (uint8_t *)malloc(zip_deflate_bound(len)))) {
        size_t c = zip_deflate((const uint8_t *)data, len, packed, len - 1);   /* only when it is smaller */
        if (c) { body = packed; blen = c; e->method = 8; }
    }
    e->csize = (uint32_t)blen;
    le32(h, 0x04034B50u); le16(h + 4, 20); le16(h + 6, 0); le16(h + 8, e->method);
    le16(h + 10, dosTime); le16(h + 12, dosDate); le32(h + 14, e->crc); le32(h + 18, e->csize); le32(h + 22, e->usize);
    le16(h + 26, (uint32_t)nlen); le16(h + 28, 0);
    put(z, h, sizeof h); put(z, name, nlen); put(z, body, blen);
    free(packed);
    if (z->failed) return 0;
    z->count++;
    return 1;
}

int zip_close(ZipWriter *z)
{
    uint8_t h[46], end[22];
    uint32_t cdStart = z->at;
    int i, ok;
    if (!z->f) return 0;
    for (i = 0; i < z->count; i++) {
        const ZipEntry *e = &z->e[i];
        uint32_t nlen = (uint32_t)strlen(e->name);
        le32(h, 0x02014B50u); le16(h + 4, 20); le16(h + 6, 20); le16(h + 8, 0); le16(h + 10, e->method);
        le16(h + 12, e->dosTime); le16(h + 14, e->dosDate); le32(h + 16, e->crc); le32(h + 20, e->csize); le32(h + 24, e->usize);
        le16(h + 28, nlen); le16(h + 30, 0); le16(h + 32, 0); le16(h + 34, 0); le16(h + 36, 0); le32(h + 38, 0); le32(h + 42, e->offset);
        put(z, h, sizeof h); put(z, e->name, nlen);
    }
    le32(end, 0x06054B50u); le16(end + 4, 0); le16(end + 6, 0); le16(end + 8, (uint32_t)z->count); le16(end + 10, (uint32_t)z->count);
    le32(end + 12, z->at - cdStart); le32(end + 16, cdStart); le16(end + 20, 0);
    put(z, end, sizeof end);
    ok = !z->failed;
    if (fclose(z->f)) ok = 0;
    z->f = NULL;
    return ok;
}
