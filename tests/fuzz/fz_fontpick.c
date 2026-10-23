/* fz_fontpick - fontpick_logic.h's Bundle/Manifest.plist reader (fp_manifest_find: the binary plist the
 * overlay reads to find "Noto Sans.ttc" in its .mbundle) and the UTF-8 cut (fp_utf8_fit, a paste into the
 * chat box). Seeds: the plist font_test.c builds (both layouts). */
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

typedef struct { Buf b; uint32_t off[64]; int count; } Pl;
static int pl_obj(Pl *p) { p->off[p->count] = p->b.n; return p->count++; }
static int pl_str(Pl *p, const char *s) { int i = pl_obj(p); uint32_t n = (uint32_t)strlen(s); if (n < 15) put8(&p->b, 0x50 | n); else { put8(&p->b, 0x5F); put8(&p->b, 0x10); put8(&p->b, n); } putn(&p->b, s, n); return i; }
static int pl_ustr(Pl *p, const char *s) { int i = pl_obj(p), k; uint32_t n = (uint32_t)strlen(s); put8(&p->b, 0x60 | n); for (k = 0; k < (int)n; k++) put16(&p->b, (uint8_t)s[k]); return i; }
static int pl_int(Pl *p, uint64_t v) { int i = pl_obj(p); put8(&p->b, 0x13); put32(&p->b, (uint32_t)(v >> 32)); put32(&p->b, (uint32_t)v); return i; }
static int pl_dict(Pl *p, int n, const int *k, const int *v) { int i = pl_obj(p), j; put8(&p->b, 0xD0 | n); for (j = 0; j < n; j++) put32(&p->b, k[j]); for (j = 0; j < n; j++) put32(&p->b, v[j]); return i; }
static int pl_arr(Pl *p, int n, const int *v) { int i = pl_obj(p), j; put8(&p->b, 0xA0 | n); for (j = 0; j < n; j++) put16(&p->b, v[j]); return i; }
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

const char *fuzz_name(void) { return "fontpick"; }

void fuzz_init(void)
{
    static Pl p1, p2;
    Pl *p = &p1;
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
    fuzz_seed(p->b.b, p->b.n);
    /* the old layout { bundleName: files }, a UTF-16 key */
    p = &p2;
    putn(&p->b, "bplist00", 8);
    kOff = pl_ustr(p, "offset"); kSize = pl_str(p, "size");
    names[0] = pl_str(p, "Noto Sans.ttc");
    k1[0] = kOff; k1[1] = kSize;
    v[0] = pl_int(p, 77); v[1] = pl_int(p, 99); e1 = pl_dict(p, 2, k1, v);
    f1 = pl_dict(p, 1, &names[0], &e1);
    v1 = pl_str(p, "bundleMain.mbundle");
    root = pl_dict(p, 1, &v1, &f1);
    pl_end(p, root);
    fuzz_seed(p->b.b, p->b.n);
    fuzz_token("bplist00", 8);
    fuzz_token("Noto Sans.ttc", 13);
    fuzz_token("bundles", 7);
    fuzz_token("files", 5);
    fuzz_token("bundleName", 10);
    fuzz_token("offset", 6);
    fuzz_token("\x1F\x10", 2);
    fuzz_token("\xDF\x13\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF", 10);
    fuzz_token("\xAF\x13\x10\x00\x00\x00\x00\x00\x00\x00", 10);
    fuzz_token("\x5F\x13\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF", 10);
    fuzz_set_max(8192);
}

void fuzz_one(const uint8_t *data, size_t n)
{
    char bundle[64], *s;
    uint64_t off = 0, size = 0;
    int k;
    if (fp_manifest_find(data, n, "Noto Sans.ttc", bundle, sizeof bundle, &off, &size)
        && strlen(bundle) >= sizeof bundle) fuzz_fail("bundle name not terminated in its buffer");
    fp_manifest_find(data, n, "a.png", bundle, 8, &off, &size);
    /* the same bytes as text: the paste cut (needs a NUL-terminated string) */
    s = (char *)malloc(n + 1);
    if (!s) return;
    memcpy(s, data, n);
    s[n] = 0;
    k = fp_utf8_fit(s, (int)(n % 300), (int)(n % 7) - 1);
    if (k < 0 || k > (int)(n % 300) || k > (int)strlen(s)) fuzz_fail("fp_utf8_fit gave %d", k);
    fp_utf8_chars(s);
    free(s);
}
