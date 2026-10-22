/* report_test.c (DESIGN.md section 16b): the bug report's zip writer (zipwrite.c: CRC-32, deflate with
 * the fixed codes, the archive layout) checked by a small inflater of its own, and the pure parts of
 * the crash report and the bug report (report_core.h). Build + run: cmd //c "C:\abs\path\tests\build_tests.bat" */
#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "zipwrite.h"
#include "report_core.h"

static int g_fail;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- a minimal inflater (stored and fixed-Huffman blocks: all that zipwrite.c writes) ---- */

typedef struct { const uint8_t *p; size_t n, bit; int bad; } BitIn;

static uint32_t get_bits(BitIn *b, int k)
{
    uint32_t v = 0;
    int i;
    for (i = 0; i < k; i++, b->bit++) {
        if (b->bit / 8 >= b->n) { b->bad = 1; return 0; }
        v |= (uint32_t)((b->p[b->bit / 8] >> (b->bit % 8)) & 1) << i;
    }
    return v;
}

static int get_code_bit(BitIn *b) { return (int)get_bits(b, 1); }

/* decode one fixed lit/len symbol (RFC 1951 3.2.6) */
static int fixed_sym(BitIn *b)
{
    int c = 0, i;
    for (i = 0; i < 7; i++) c = c << 1 | get_code_bit(b);
    if (c <= 0x17) return 256 + c;                       /* 7 bits: 256..279 */
    c = c << 1 | get_code_bit(b);                         /* 8 bits */
    if (c >= 0x30 && c <= 0xBF) return c - 0x30;          /* 0..143 */
    if (c >= 0xC0 && c <= 0xC7) return 280 + c - 0xC0;    /* 280..287 */
    c = c << 1 | get_code_bit(b);                         /* 9 bits: 144..255 */
    if (c >= 0x190 && c <= 0x1FF) return 144 + c - 0x190;
    b->bad = 1;
    return -1;
}

static const uint16_t LB[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const uint8_t  LE[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const uint16_t DB[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
static const uint8_t  DE[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };

/* returns the inflated size, or (size_t)-1 */
static size_t inflate_fixed(const uint8_t *in, size_t n, uint8_t *out, size_t cap)
{
    BitIn b = { in, n, 0, 0 };
    size_t o = 0;
    int last;
    do {
        uint32_t type;
        last = (int)get_bits(&b, 1);
        type = get_bits(&b, 2);
        if (type == 0) {
            uint32_t len, nlen;
            b.bit = (b.bit + 7) & ~(size_t)7;
            len = get_bits(&b, 16); nlen = get_bits(&b, 16);
            if ((len ^ 0xFFFF) != nlen || o + len > cap) return (size_t)-1;
            while (len--) out[o++] = (uint8_t)get_bits(&b, 8);
        } else if (type == 1) {
            for (;;) {
                int s = fixed_sym(&b), d;
                size_t len, dist;
                if (b.bad) return (size_t)-1;
                if (s < 256) { if (o >= cap) return (size_t)-1; out[o++] = (uint8_t)s; continue; }
                if (s == 256) break;
                s -= 257;
                if (s >= 29) return (size_t)-1;
                len = LB[s] + get_bits(&b, LE[s]);
                d = 0;
                { int i; for (i = 0; i < 5; i++) d = d << 1 | get_code_bit(&b); }
                if (d >= 30) return (size_t)-1;
                dist = DB[d] + get_bits(&b, DE[d]);
                if (dist > o || o + len > cap) return (size_t)-1;
                while (len--) { out[o] = out[o - dist]; o++; }
            }
        } else return (size_t)-1;
        if (b.bad) return (size_t)-1;
    } while (!last);
    return o;
}

static void roundtrip(const char *what, const uint8_t *data, size_t n, int expectSmaller)
{
    size_t cap = zip_deflate_bound(n), c, back;
    uint8_t *packed = (uint8_t *)malloc(cap), *out = (uint8_t *)malloc(n + 16);
    c = zip_deflate(data, n, packed, cap);
    CHECK(c > 0, "%s: deflate failed", what);
    if (expectSmaller) CHECK(c < n, "%s: %zu -> %zu, expected smaller", what, n, c);
    back = inflate_fixed(packed, c, out, n + 16);
    CHECK(back == n, "%s: inflated %zu of %zu", what, back, n);
    CHECK(back != n || !memcmp(out, data, n), "%s: inflated bytes differ", what);
    free(packed); free(out);
}

static uint32_t rd16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t rd32(const uint8_t *p) { return rd16(p) | rd16(p + 2) << 16; }

static void test_deflate(void)
{
    static uint8_t text[300000], noise[70000], zeros[100000];
    uint32_t r = 12345;
    size_t i, at = 0;
    while (at < sizeof text - 200) {   /* log-like text */
        at += (size_t)snprintf((char *)text + at, sizeof text - at, "[%6u] monsters: room %u authority %d, mirror %u hp %d\r\n",
                               (unsigned)(at * 7 % 1000000), (unsigned)(at % 300), (int)(at & 1), (unsigned)(at % 17), (int)(at % 1000));
    }
    roundtrip("log text", text, at, 1);
    for (i = 0; i < sizeof noise; i++) { r = r * 1103515245u + 12345u; noise[i] = (uint8_t)(r >> 16); }
    roundtrip("noise", noise, sizeof noise, 0);
    roundtrip("zeros", zeros, sizeof zeros, 1);          /* long matches at distance 1 */
    roundtrip("one byte", text, 1, 0);
    roundtrip("empty", text, 0, 0);
    roundtrip("short", (const uint8_t *)"abcabcabcabcabc", 15, 0);
    {   /* matches right at the 32 KB window edge */
        static uint8_t far[80000];
        memcpy(far, noise, 40000);
        memcpy(far + 40000, noise, 40000);   /* distance 40000: too far, then partly within 32768 */
        memcpy(far + 32768 + 100, noise + 100, 3000);
        roundtrip("window edge", far, sizeof far, 0);
    }
    {
        uint8_t small[8];
        CHECK(zip_deflate(text, at, small, sizeof small) == 0, "a too small output must fail");
    }
}

static void test_zip(void)
{
    char path[512];
    ZipWriter *z = (ZipWriter *)malloc(sizeof *z);
    static uint8_t buf[1 << 20], big[200000];
    FILE *f;
    size_t len, i;
    uint16_t t, d;
    uint32_t eocd, cd, count, off;
    snprintf(path, sizeof path, "%s\\rf4mp_report_test.zip", getenv("TEMP") ? getenv("TEMP") : ".");
    for (i = 0; i < sizeof big; i++) big[i] = (uint8_t)("rune factory "[i % 13]);
    zip_dos_time(2026, 10, 22, 15, 30, 45, &t, &d);
    CHECK(t == (15 << 11 | 30 << 5 | 22) && d == ((2026 - 1980) << 9 | 10 << 5 | 22), "dos time %04X %04X", t, d);
    CHECK(zip_open(z, path), "open %s", path);
    CHECK(zip_add(z, "report.txt", "hello\r\n", 7, 1, t, d), "add small");
    CHECK(zip_add(z, "logs/rf4mp_host.log", big, sizeof big, 1, t, d), "add big");
    CHECK(zip_add(z, "empty.txt", "", 0, 1, t, d), "add empty");
    CHECK(zip_close(z), "close");
    f = fopen(path, "rb");
    CHECK(f != NULL, "reopen");
    if (!f) { free(z); return; }
    len = fread(buf, 1, sizeof buf, f);
    fclose(f);
    remove(path);
    CHECK(len > 22 && rd32(buf + len - 22) == 0x06054B50u, "end record");
    eocd = (uint32_t)len - 22;
    count = rd16(buf + eocd + 10);
    cd = rd32(buf + eocd + 16);
    CHECK(count == 3 && rd16(buf + eocd + 8) == 3, "entries %u", count);
    CHECK(cd + rd32(buf + eocd + 12) == eocd, "directory size");
    off = cd;
    for (i = 0; i < count && off + 46 <= len; i++) {
        uint32_t nlen = rd16(buf + off + 28), lho = rd32(buf + off + 42), method = rd16(buf + off + 10);
        uint32_t crc = rd32(buf + off + 16), csize = rd32(buf + off + 20), usize = rd32(buf + off + 24);
        char name[96];
        uint8_t *data, *out;
        CHECK(rd32(buf + off) == 0x02014B50u, "central header %zu", i);
        memcpy(name, buf + off + 46, nlen); name[nlen] = 0;
        CHECK(rd32(buf + lho) == 0x04034B50u && rd16(buf + lho + 26) == nlen && !memcmp(buf + lho + 30, name, nlen), "local header of %s", name);
        CHECK(rd32(buf + lho + 14) == crc && rd32(buf + lho + 18) == csize && rd32(buf + lho + 22) == usize, "local sizes of %s", name);
        data = buf + lho + 30 + nlen;
        out = (uint8_t *)malloc(usize + 1);
        if (method == 8) CHECK(inflate_fixed(data, csize, out, usize) == usize, "inflate %s", name);
        else { CHECK(method == 0 && csize == usize, "stored %s", name); memcpy(out, data, usize); }
        CHECK(zip_crc32(0, out, usize) == crc, "crc of %s", name);
        if (!strcmp(name, "logs/rf4mp_host.log")) CHECK(usize == sizeof big && method == 8 && csize < usize / 20 && !memcmp(out, big, usize), "big file");
        if (!strcmp(name, "report.txt")) CHECK(usize == 7 && method == 0 && !memcmp(out, "hello\r\n", 7), "small file is stored");
        free(out);
        off += 46 + nlen;
    }
    CHECK(zip_crc32(0, "123456789", 9) == 0xCBF43926u, "crc32 check value");
    CHECK(!zip_open(z, "Z:\\no\\such\\folder\\x.zip") || (zip_close(z), 0), "open in a missing folder fails");
    free(z);
}

static void test_core(void)
{
    const char *log = "a\nb\nc\nd\n";
    char out[512], st[32];
    uint8_t h[54];
    int row;
    CHECK(rc_tail_start(log, 8, 2) == 4, "tail 2 -> %d", rc_tail_start(log, 8, 2));
    CHECK(rc_tail_start(log, 8, 4) == 0, "tail all");
    CHECK(rc_tail_start(log, 8, 10) == 0, "tail more than there is");
    CHECK(rc_tail_start("a\nb\nc", 5, 1) == 4, "unterminated last line");
    CHECK(rc_tail_start("", 0, 3) == 0, "empty");
    CHECK(!strcmp(rc_exception_name(0xC0000005u), "access violation") && !rc_exception_name(0x12345678u)[0], "names");
    CHECK(!strcmp(rc_access_kind(1), "write") && !strcmp(rc_access_kind(8), "execute"), "access kinds");
    CHECK(rc_exit_is_crash(0xC0000005u) && rc_exit_is_crash(0xC0000409u) && !rc_exit_is_crash(0) && !rc_exit_is_crash(1) && !rc_exit_is_crash(0xC000013Au), "exit codes");
    rc_stamp(st, sizeof st, 2026, 1, 2, 3, 4, 5);
    CHECK(!strcmp(st, "20260102_030405"), "stamp %s", st);
    row = rc_bmp_header(h, 641, 2);
    CHECK(row == 1924 && h[0] == 'B' && rd32(h + 2) == 54 + 1924 * 2 && rd32(h + 18) == 641 && rd32(h + 22) == 2 && h[28] == 24, "bmp header");
    {
        const char *ini = "[mp]\r\nmode=guest\r\nrelay_password=hunter2\r\nguest_id=0123\r\nToken=abc\nname=Me";
        int n = rc_ini_sanitize(ini, (int)strlen(ini), out, sizeof out);
        CHECK(n == (int)strlen(out), "length");
        CHECK(!strcmp(out, "[mp]\r\nmode=guest\r\nrelay_password=<removed>\r\nguest_id=0123\r\nToken=<removed>\nname=Me"), "sanitized: %s", out);
        n = rc_ini_sanitize(ini, (int)strlen(ini), out, 8);
        CHECK(n == 7 && !strcmp(out, "[mp]\r\nm"), "truncated: %d", n);
    }
}

int main(void)
{
    test_deflate();
    test_zip();
    test_core();
    if (g_fail) { printf("report_test: %d FAILED\n", g_fail); return 1; }
    printf("report_test: all passed\n");
    return 0;
}
