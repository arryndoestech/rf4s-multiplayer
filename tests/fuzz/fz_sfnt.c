/* fz_sfnt - fontpick_logic.h's font reader: sfnt / OpenType / TrueType collections (fp_face_count,
 * fp_face_offset, fp_table), the cmap lookup (fp_open, fp_has: formats 4 and 12) and the face picked by
 * its 'name' table (fp_face_by_name), as overlay.cpp runs them on the game's "Noto Sans.ttc" and on the
 * font GDI picks. Seeds: the fonts font_test.c builds (one face, a two-face collection). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fuzz.h"
#include "../../src/fontpick_logic.h"

typedef struct { uint8_t b[8192]; uint32_t n; } Buf;
static void put8(Buf *o, uint32_t v) { o->b[o->n++] = (uint8_t)v; }
static void put16(Buf *o, uint32_t v) { put8(o, v >> 8); put8(o, v); }
static void put32(Buf *o, uint32_t v) { put16(o, v >> 16); put16(o, v); }
static void putn(Buf *o, const void *p, uint32_t n) { memcpy(o->b + o->n, p, n); o->n += n; }
static void set32(Buf *o, uint32_t at, uint32_t v) { o->b[at] = (uint8_t)(v >> 24); o->b[at + 1] = (uint8_t)(v >> 16); o->b[at + 2] = (uint8_t)(v >> 8); o->b[at + 3] = (uint8_t)v; }

static void cmap(Buf *o, int fmt12)
{
    uint32_t start = o->n, sub4, sub12 = 0;
    put16(o, 0); put16(o, fmt12 ? 2 : 1);
    put16(o, 3); put16(o, 1); put32(o, 0);
    if (fmt12) { put16(o, 3); put16(o, 10); put32(o, 0); }
    sub4 = o->n - start;
    set32(o, start + 8, sub4);
    put16(o, 4); put16(o, 0); put16(o, 0); put16(o, 6); put16(o, 0); put16(o, 0); put16(o, 0);
    put16(o, 'C'); put16(o, 0x3044); put16(o, 0xFFFF);
    put16(o, 0);
    put16(o, 'A'); put16(o, 0x3042); put16(o, 0xFFFF);
    put16(o, (uint32_t)(1 - 'A') & 0xFFFF); put16(o, 0); put16(o, 1);
    put16(o, 0); put16(o, 4); put16(o, 0);
    put16(o, 10); put16(o, 0); put16(o, 12);
    if (fmt12) {
        sub12 = o->n - start;
        set32(o, start + 16, sub12);
        put16(o, 12); put16(o, 0); put32(o, 16 + 24); put32(o, 0); put32(o, 2);
        put32(o, 0x4E00); put32(o, 0x4E02); put32(o, 20);
        put32(o, 0x20000); put32(o, 0x20000); put32(o, 30);
    }
}

static uint32_t face(Buf *o, int fmt12, const char *nameText, int otto)
{
    uint32_t at = o->n, dir, cm, nm, len = (uint32_t)strlen(nameText);
    put32(o, otto ? 0x4F54544Fu : 0x00010000u); put16(o, 2); put16(o, 0); put16(o, 0); put16(o, 0);
    dir = o->n;
    putn(o, "cmap", 4); put32(o, 0); put32(o, 0); put32(o, 0);
    putn(o, "name", 4); put32(o, 0); put32(o, 0); put32(o, 0);
    cm = o->n; cmap(o, fmt12);
    set32(o, dir + 8, cm); set32(o, dir + 12, o->n - cm);
    nm = o->n; putn(o, nameText, len);
    set32(o, dir + 24, nm); set32(o, dir + 28, len);
    return at;
}

const char *fuzz_name(void) { return "sfnt"; }

void fuzz_init(void)
{
    static Buf o;
    uint32_t f0, f1;
    o.n = 0;
    face(&o, 0, "single", 0);
    fuzz_seed(o.b, o.n);
    o.n = 0;
    face(&o, 1, "single12", 0);
    fuzz_seed(o.b, o.n);
    o.n = 0;
    putn(&o, "ttcf", 4); put32(&o, 0x00010000); put32(&o, 2); put32(&o, 0); put32(&o, 0);
    f0 = face(&o, 1, "Face Zero JP", 1);
    f1 = face(&o, 1, "Face One SC", 1);
    set32(&o, 12, f0); set32(&o, 16, f1);
    fuzz_seed(o.b, o.n);
    fuzz_token("ttcf", 4); fuzz_token("OTTO", 4); fuzz_token("true", 4); fuzz_token("cmap", 4); fuzz_token("name", 4);
    fuzz_token("\x00\x01\x00\x00", 4); fuzz_token("\x00\x0C\x00\x00", 4); fuzz_token("\x00\x04", 2);
    fuzz_token("\x00\x03\x00\x0A", 4); fuzz_token("\x00\x03\x00\x01", 4); fuzz_token("\xFF\xFF", 2);
    fuzz_set_max(8192);
}

void fuzz_one(const uint8_t *data, size_t n)
{
    static const uint32_t probe[] = { 0, 'A', 'B', 'C', 'D', 0x3042, 0x3043, 0x3044, 0x4E00, 0x4E01, 0x4E02, 0x20000, 0xFFFF, 0x10FFFF, 0xFFFFFFFFu };
    int faces = fp_face_count(data, (uint32_t)n), i, k;
    FpFont f;
    if (faces < 0 || faces > 255) fuzz_fail("face count %d", faces);
    for (i = -1; i <= (faces < 4 ? faces : 4); i++) {
        int64_t off = fp_face_offset(data, (uint32_t)n, i);
        if (off >= (int64_t)n) fuzz_fail("face offset %lld past %u", (long long)off, (unsigned)n);
        if (fp_open(&f, data, (uint32_t)n, i)) {
            if (f.sub >= n) fuzz_fail("cmap subtable past the end");
            for (k = 0; k < (int)(sizeof probe / sizeof *probe); k++) fp_has(&f, probe[k]);
            for (k = 0; k < 64; k++) fp_has(&f, (uint32_t)(k * 0x3FF + (n & 0xFF)));
        }
    }
    fp_face_by_name(data, (uint32_t)n, (const uint8_t *)"Face One SC", 11);
    fp_face_by_name(data, (uint32_t)n, (const uint8_t *)"single", 6);
}
