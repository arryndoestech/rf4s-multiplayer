/* fontpick_logic.h test (cjkchat; DESIGN.md section 15 "Fonts and typing"): the paste cut, the want set
 * and its batching, the sfnt / collection / cmap reader on built fonts, the Manifest.plist lookup on a
 * built plist; and, when the game's files are there (..\..\Bundle or RF4S_BUNDLE), the shipped
 * "Noto Sans.ttc" and Manifest.plist. Build + run: cmd //c "C:\abs\path\tests\build_tests.bat" */
#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fontpick_logic.h"

static int g_fail;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- a byte builder ---- */
typedef struct { uint8_t b[8192]; uint32_t n; } Buf;
static void put8(Buf *o, uint32_t v) { o->b[o->n++] = (uint8_t)v; }
static void put16(Buf *o, uint32_t v) { put8(o, v >> 8); put8(o, v); }
static void put32(Buf *o, uint32_t v) { put16(o, v >> 16); put16(o, v); }
static void putn(Buf *o, const void *p, uint32_t n) { memcpy(o->b + o->n, p, n); o->n += n; }
static void set32(Buf *o, uint32_t at, uint32_t v) { o->b[at] = (uint8_t)(v >> 24); o->b[at + 1] = (uint8_t)(v >> 16); o->b[at + 2] = (uint8_t)(v >> 8); o->b[at + 3] = (uint8_t)v; }

/* a cmap with one format 4 subtable (3,1): 'A'..'C' by delta, 0x3042..0x3044 through the glyph array
 * (0x3043 maps to glyph 0 = missing), and the 0xFFFF end segment; and, when fmt12, a (3,10) format 12
 * subtable with 0x4E00..0x4E02 and 0x20000 */
static void cmap(Buf *o, int fmt12)
{
    uint32_t start = o->n, sub4, sub12 = 0;
    put16(o, 0); put16(o, fmt12 ? 2 : 1);
    put16(o, 3); put16(o, 1); put32(o, 0);
    if (fmt12) { put16(o, 3); put16(o, 10); put32(o, 0); }
    sub4 = o->n - start;
    set32(o, start + 8, sub4);
    put16(o, 4); put16(o, 0); put16(o, 0); put16(o, 6); put16(o, 0); put16(o, 0); put16(o, 0);   /* 3 segments */
    put16(o, 'C'); put16(o, 0x3044); put16(o, 0xFFFF);   /* ends */
    put16(o, 0);
    put16(o, 'A'); put16(o, 0x3042); put16(o, 0xFFFF);   /* starts */
    put16(o, (uint32_t)(1 - 'A') & 0xFFFF); put16(o, 0); put16(o, 1);   /* deltas */
    put16(o, 0); put16(o, 4); put16(o, 0);               /* range offsets: segment 1 -> the array just after */
    put16(o, 10); put16(o, 0); put16(o, 12);             /* glyphs of 0x3042..0x3044 */
    if (fmt12) {
        sub12 = o->n - start;
        set32(o, start + 16, sub12);
        put16(o, 12); put16(o, 0); put32(o, 16 + 24); put32(o, 0); put32(o, 2);
        put32(o, 0x4E00); put32(o, 0x4E02); put32(o, 20);
        put32(o, 0x20000); put32(o, 0x20000); put32(o, 30);
    }
}

/* one face: a table directory with 'cmap' and 'name' (the name bytes are the tag text) */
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

/* ---- a Muteki binary plist builder: objects appended in order, refs are object indices ---- */
typedef struct { Buf b; uint32_t off[64]; int count; } Pl;
static int pl_obj(Pl *p) { p->off[p->count] = p->b.n; return p->count++; }
static int pl_str(Pl *p, const char *s) { int i = pl_obj(p); uint32_t n = (uint32_t)strlen(s); if (n < 15) put8(&p->b, 0x50 | n); else { put8(&p->b, 0x5F); put8(&p->b, 0x10); put8(&p->b, n); } putn(&p->b, s, n); return i; }
static int pl_int(Pl *p, uint64_t v) { int i = pl_obj(p); put8(&p->b, 0x13); put32(&p->b, (uint32_t)(v >> 32)); put32(&p->b, (uint32_t)v); return i; }
static int pl_dict(Pl *p, int n, const int *k, const int *v) { int i = pl_obj(p), j; put8(&p->b, 0xD0 | n); for (j = 0; j < n; j++) put32(&p->b, k[j]); for (j = 0; j < n; j++) put32(&p->b, v[j]); return i; }
static int pl_arr(Pl *p, int n, const int *v) { int i = pl_obj(p), j; put8(&p->b, 0xA0 | n); for (j = 0; j < n; j++) put16(&p->b, v[j]); return i; }   /* ref size 2 */
static void pl_end(Pl *p, int root)
{
    uint32_t table = p->b.n;
    int i;
    for (i = 0; i < p->count; i++) put32(&p->b, p->off[i]);
    put8(&p->b, 4); put8(&p->b, 2);
    put32(&p->b, 0); put32(&p->b, p->count);
    put32(&p->b, 0); put32(&p->b, p->off[root] - 8);
    put32(&p->b, 0); put32(&p->b, table);
}

static uint8_t *slurp(const char *path, uint32_t *n)
{
    FILE *f = fopen(path, "rb");
    uint8_t *d;
    long len;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); len = ftell(f); fseek(f, 0, SEEK_SET);
    d = (uint8_t *)malloc((size_t)len + 1);
    if (d && fread(d, 1, (size_t)len, f) != (size_t)len) { free(d); d = NULL; }
    fclose(f);
    *n = (uint32_t)len;
    return d;
}

int main(void)
{
    static uint32_t want[FP_WORDS], none[FP_WORDS];
    static const uint16_t base[] = { 0x20, 0xFF, 0x370, 0x3FF, 0 };
    uint16_t ext[16];
    char bundle[64], path[512];
    uint64_t off, size;
    FpFont f;
    Buf *o = (Buf *)calloc(1, sizeof(Buf));
    int n, all, i;

    /* 1. the paste cut: whole characters only, by bytes and by characters */
    CHECK(fp_utf8_fit("abc", 10, -1) == 3, "short text whole");
    CHECK(fp_utf8_fit("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E", 8, -1) == 6, "3 x 3 bytes into 8: two characters");
    CHECK(fp_utf8_fit("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E", 9, 2) == 6, "two characters by count");
    CHECK(fp_utf8_fit("a\xF0\x9F\x98\x80" "b", 4, -1) == 1, "a 4-byte character is not split");
    CHECK(fp_utf8_fit("ab\xE3\x81", 10, -1) == 2, "a truncated sequence ends it");
    CHECK(fp_utf8_fit("a\x80" "b", 10, -1) == 1, "a stray continuation byte ends it");
    CHECK(fp_utf8_fit(NULL, 10, -1) == 0 && fp_utf8_fit("abc", 0, -1) == 0, "nothing room");
    CHECK(fp_utf8_chars("a\xE6\x97\xA5\xF0\x9F\x98\x80") == 3, "character count");

    /* 2. the want set: base ranges and no-font characters stay out, in order, capped */
    want[0x3042 >> 5] |= 1u << (0x3042 & 31);
    want[0x4E00 >> 5] |= 1u << (0x4E00 & 31);
    want[0x00E9 >> 5] |= 1u << (0x00E9 & 31);   /* in the base ranges */
    want[0xAC00 >> 5] |= 1u << (0xAC00 & 31);
    want[0x0E01 >> 5] |= 1u << (0x0E01 & 31);
    none[0x0E01 >> 5] |= 1u << (0x0E01 & 31);   /* no font has it */
    all = fp_extras(want, none, base, ext, 16, &n);
    CHECK(all == 3 && n == 3 && ext[0] == 0x3042 && ext[1] == 0x4E00 && ext[2] == 0xAC00, "extras %d/%d %04X %04X %04X", all, n, ext[0], ext[1], ext[2]);
    all = fp_extras(want, none, base, ext, 2, &n);
    CHECK(all == 3 && n == 2 && ext[1] == 0x4E00, "capped at the budget (%d of %d)", n, all);
    CHECK(fp_glyph_budget(20.0f, 16384) > 10000 && fp_glyph_budget(20.0f, 16384) == fp_glyph_budget(20.0f, 4096), "budget at 20 px, texture side capped at 4096");
    CHECK(fp_glyph_budget(60.0f, 4096) < 2400 && fp_glyph_budget(60.0f, 4096) > 1500, "budget at 60 px: %d", fp_glyph_budget(60.0f, 4096));
    CHECK(fp_glyph_budget(20.0f, 1024) < fp_glyph_budget(20.0f, 2048), "a small GL limit gives fewer");

    /* 3. batching */
    CHECK(!fp_rebuild_due(1000, 0, 0, 0), "nothing new: no rebuild");
    CHECK(!fp_rebuild_due(1050, 1000, 1000, 0), "still settling");
    CHECK(fp_rebuild_due(1120, 1000, 1000, 0), "settled after FP_SETTLE_MS");
    CHECK(!fp_rebuild_due(1590, 1000, 1550, 0) && fp_rebuild_due(1600, 1000, 1590, 0), "typing on: FP_MAX_WAIT_MS caps the wait");
    CHECK(!fp_rebuild_due(1200, 1000, 1000, 1000), "FP_MIN_GAP_MS after the last rebuild");
    CHECK(fp_rebuild_due(0x00000010u, 0xFFFFFF00u, 0xFFFFFF00u, 0), "the tick count wraps");

    /* 4. a single font: format 4 by delta and through the glyph array */
    o->n = 0;
    face(o, 0, "single", 0);
    CHECK(fp_face_count(o->b, o->n) == 1 && fp_face_offset(o->b, o->n, 0) == 0 && fp_face_offset(o->b, o->n, 1) == -1, "one face");
    CHECK(fp_open(&f, o->b, o->n, 0) && f.fmt == 4, "format 4 cmap");
    CHECK(fp_has(&f, 'A') && fp_has(&f, 'C') && !fp_has(&f, 'D') && !fp_has(&f, '@'), "delta segment");
    CHECK(fp_has(&f, 0x3042) && !fp_has(&f, 0x3043) && fp_has(&f, 0x3044) && !fp_has(&f, 0x3045), "glyph-array segment (glyph 0 = missing)");
    CHECK(!fp_has(&f, 0xFFFF) && !fp_has(&f, 0x20000), "end segment and beyond the BMP");

    /* 5. a collection of two faces, format 12 preferred; a face found by its name table */
    {
        uint32_t f0, f1;
        o->n = 0;
        putn(o, "ttcf", 4); put32(o, 0x00010000); put32(o, 2); put32(o, 0); put32(o, 0);
        f0 = face(o, 1, "Face Zero JP", 1);
        f1 = face(o, 1, "Face One SC", 1);
        set32(o, 12, f0); set32(o, 16, f1);
        CHECK(fp_face_count(o->b, o->n) == 2 && fp_face_offset(o->b, o->n, 1) == (int64_t)f1, "two faces");
        CHECK(fp_open(&f, o->b, o->n, 1) && f.fmt == 12, "format 12 chosen");
        CHECK(fp_has(&f, 0x4E00) && fp_has(&f, 0x4E02) && !fp_has(&f, 0x4E03) && fp_has(&f, 0x20000) && !fp_has(&f, 'A'), "format 12 groups");
        CHECK(fp_face_by_name(o->b, o->n, (const uint8_t *)"Face One SC", 11) == 1 && fp_face_by_name(o->b, o->n, (const uint8_t *)"Face", 4) == -1, "face by name table");
        set32(o, 16, o->n + 100);
        CHECK(fp_face_offset(o->b, o->n, 1) == -1 && !fp_open(&f, o->b, o->n, 1), "a face offset past the end");
        CHECK(fp_face_count((const uint8_t *)"not a font at all", 17) == 0, "not a font");
    }

    /* 6. the manifest: { bundles: [ {bundleName, files: {name: {offset, size}}} ] } */
    {
        Pl *p = (Pl *)calloc(1, sizeof(Pl));
        int kOff, kSize, kName, kFiles, kBundles, e1, e2, v1, v2, f1, f2, b1, b2, k1[2], v[2], arr, root, names[2];
        putn(&p->b, "bplist00", 8);
        kOff = pl_str(p, "offset"); kSize = pl_str(p, "size"); kName = pl_str(p, "bundleName"); kFiles = pl_str(p, "files"); kBundles = pl_str(p, "bundles");
        names[0] = pl_str(p, "a.png"); names[1] = pl_str(p, "Noto Sans.ttc");
        k1[0] = kOff; k1[1] = kSize;
        v[0] = pl_int(p, 5); v[1] = pl_int(p, 7); e1 = pl_dict(p, 2, k1, v);
        v[0] = pl_int(p, 0x1234567890ull); v[1] = pl_int(p, 18748872); e2 = pl_dict(p, 2, k1, v);
        f1 = pl_dict(p, 1, &names[0], &e1);
        f2 = pl_dict(p, 1, &names[1], &e2);
        v1 = pl_str(p, "bundlePatch1.mbundle"); v2 = pl_str(p, "bundleMain.mbundle");
        k1[0] = kName; k1[1] = kFiles;
        v[0] = v1; v[1] = f1; b1 = pl_dict(p, 2, k1, v);
        v[0] = v2; v[1] = f2; b2 = pl_dict(p, 2, k1, v);
        v[0] = b1; v[1] = b2; arr = pl_arr(p, 2, v);
        root = pl_dict(p, 1, &kBundles, &arr);
        pl_end(p, root);
        CHECK(fp_manifest_find(p->b.b, p->b.n, "Noto Sans.ttc", bundle, sizeof bundle, &off, &size)
              && !strcmp(bundle, "bundleMain.mbundle") && off == 0x1234567890ull && size == 18748872, "found in the second bundle (%s)", bundle);
        CHECK(fp_manifest_find(p->b.b, p->b.n, "a.png", bundle, sizeof bundle, &off, &size) && off == 5 && size == 7, "first bundle");
        CHECK(!fp_manifest_find(p->b.b, p->b.n, "missing.ttc", bundle, sizeof bundle, &off, &size), "not there");
        CHECK(!fp_manifest_find(p->b.b, p->b.n, "a.png", bundle, 5, &off, &size), "bundle name too long for the buffer");
        p->b.b[p->b.n - 26] = 0;
        CHECK(!fp_manifest_find(p->b.b, p->b.n, "a.png", bundle, sizeof bundle, &off, &size), "bad trailer");
        p->b.n = 20;
        CHECK(!fp_manifest_find(p->b.b, p->b.n, "a.png", bundle, sizeof bundle, &off, &size), "cut short");
        free(p);
    }

    /* 7. the game's own files, when they are here */
    {
        const char *dir = getenv("RF4S_BUNDLE") ? getenv("RF4S_BUNDLE") : "..\\..\\Bundle";
        uint32_t n2;
        uint8_t *d;
        snprintf(path, sizeof path, "%s\\Manifest.plist", dir);
        if ((d = slurp(path, &n2)) != NULL) {
            CHECK(fp_manifest_find(d, n2, "Noto Sans.ttc", bundle, sizeof bundle, &off, &size) && !strcmp(bundle, "bundleMain.mbundle") && size > 1000000,
                  "shipped manifest: Noto Sans.ttc in %s at %llu, %llu bytes", bundle, (unsigned long long)off, (unsigned long long)size);
            free(d);
        } else printf("note: %s not here; the shipped manifest is not checked\n", path);
        snprintf(path, sizeof path, "%s\\bundleMain\\Noto Sans.ttc", dir);
        if ((d = slurp(path, &n2)) != NULL) {
            CHECK(fp_face_count(d, n2) == 8, "Noto Sans.ttc: %d faces", fp_face_count(d, n2));
            for (i = 0; i < 4; i++) {
                CHECK(fp_open(&f, d, n2, i), "face %d opens", i);
                CHECK(fp_has(&f, 0x3042) && fp_has(&f, 0x65E5) && fp_has(&f, 0x4E2D) && fp_has(&f, 0xD55C) && fp_has(&f, 'A') && fp_has(&f, 0x0416),
                      "face %d: kana, kanji, hanzi, hangul, Latin, Cyrillic", i);
                CHECK(!fp_has(&f, 0x0E01), "face %d: no Thai", i);
            }
            free(d);
        } else printf("note: %s not here; the game font is not checked\n", path);
    }

    free(o);
    if (g_fail) { printf("font_test: %d FAILED\n", g_fail); return 1; }
    printf("font_test: all passed\n");
    return 0;
}
