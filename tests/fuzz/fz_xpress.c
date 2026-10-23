/* fz_xpress - xpress.c's xpress_unpack (ntdll RtlDecompressBufferEx, XPRESS Huffman), which decodes
 * packed bytes from the network in M_SHAREFILE (sharedfiles.c), the script sync's M_FILE (scriptsync.c)
 * and M_APSESSION (apsession.c). Input: [u16 claimed unpacked size][packed bytes]. Also the round trip
 * xpress_pack -> xpress_unpack of the input. Seeds: packed text and patterns. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fuzz.h"
#include "../../src/xpress.h"

const char *fuzz_name(void) { return "xpress"; }

static void seed_of(const uint8_t *raw, uint32_t n)
{
    uint32_t psize = 0;
    uint8_t *p = xpress_pack(raw, n, &psize), *s;
    if (!p) return;
    s = (uint8_t *)malloc(psize + 2);
    if (s) {
        s[0] = (uint8_t)n; s[1] = (uint8_t)(n >> 8);
        memcpy(s + 2, p, psize);
        fuzz_seed(s, psize + 2);
        free(s);
    }
    free(p);
}

void fuzz_init(void)
{
    static uint8_t a[8000];
    static const char text[] = "The quick brown fox jumps over the lazy dog. The quick brown fox jumps over the lazy dog again and again and again.";
    int i;
    for (i = 0; i < (int)sizeof a; i++) a[i] = (uint8_t)(i % 7);
    seed_of(a, sizeof a);
    seed_of((const uint8_t *)text, (uint32_t)sizeof text);
    for (i = 0; i < (int)sizeof a; i++) a[i] = (uint8_t)((i * 31) ^ (i >> 3));
    seed_of(a, 3000);
    fuzz_set_max(9000);
}

void fuzz_one(const uint8_t *data, size_t n)
{
    uint32_t want, psize = 0;
    uint8_t *out, *p;
    if (n < 2) return;
    want = (uint32_t)data[0] | (uint32_t)data[1] << 8;
    out = xpress_unpack(data + 2, (uint32_t)(n - 2), want);
    if (out) {   /* exactly want bytes: touch the last one (ASan) */
        volatile uint8_t last = want ? out[want - 1] : 0;
        (void)last;
        free(out);
    }
    /* round trip */
    p = xpress_pack(data, (uint32_t)n, &psize);
    if (p) {
        if (psize >= n) fuzz_fail("xpress_pack returned %u bytes for %u", psize, (unsigned)n);
        out = xpress_unpack(p, psize, (uint32_t)n);
        if (!out || memcmp(out, data, n)) fuzz_fail("xpress round trip differs");
        free(out);
        free(p);
    }
}
