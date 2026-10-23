/* fontpick_logic.h - cjkchat: the pure logic behind the overlay's font atlas (overlay.cpp, DESIGN.md
 * section 15 "Fonts and typing"). No Windows, game or ImGui access: tests/font_test.c.
 *
 *   UTF-8       fp_utf8_fit: the longest prefix of a text that fits a byte and a character budget and
 *               ends on a character boundary (a paste into the chat box, which ImGui 1.91 would refuse
 *               whole when it is too long).
 *   want set    one bit per BMP character (0x10000 / 32 words): fp_extras lists the characters some
 *               drawn text needs that are neither in the base ranges nor known to be in no font, capped
 *               to what the texture budget holds (fp_glyph_budget); fp_rebuild_due batches the rebuilds.
 *   fonts       sfnt / OpenType / TrueType collections (the game's own Bundle "Noto Sans.ttc" is a
 *               collection of 8 CFF faces: Noto Sans CJK JP, KR, SC, TC and the Mono ones): the face
 *               offsets, a table, the cmap (format 4 or 12) lookup that says whether a font has a
 *               character, and which face of a collection a GDI font is (its 'name' table).
 *   manifest    Bundle/Manifest.plist (the Muteki binary plist: 26-byte trailer, root at top_object + 8,
 *               dict refs always 4 bytes, arrays use the trailer's ref size; docs 09 section 1):
 *               { bundles: [ { bundleName, files: { name: { offset, size } } } ] } (or the old
 *               { bundleName: files } layout). fp_manifest_find gives where a file lies in its .mbundle;
 *               MFBundle_OpenEntry (RF4S.exe+0x258630) reads exactly those bytes. */
#pragma once
#include <stdint.h>
#include <string.h>

/* ------------------------------------------------------------------ UTF-8 */
static __inline int fp_utf8_seq(unsigned char c)
{
    return c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
}

/* bytes of the longest prefix of s with at most maxBytes bytes and maxChars characters (maxChars < 0:
 * any), cut before a malformed or truncated sequence */
static __inline int fp_utf8_fit(const char *s, int maxBytes, int maxChars)
{
    int o = 0, chars = 0;
    if (!s) return 0;
    while (s[o] && (maxChars < 0 || chars < maxChars)) {
        int n = fp_utf8_seq((unsigned char)s[o]), k;
        if (!n || o + n > maxBytes) break;
        for (k = 1; k < n; k++) if (((unsigned char)s[o + k] & 0xC0) != 0x80) return o;
        o += n;
        chars++;
    }
    return o;
}

static __inline int fp_utf8_chars(const char *s)
{
    int n = 0;
    if (s) for (; *s; s++) if (((unsigned char)*s & 0xC0) != 0x80) n++;
    return n;
}

/* ------------------------------------------------------------------ the want set */
#define FP_WORDS (0x10000 / 32)
static __inline int fp_bit(const uint32_t *set, int c) { return (int)((set[c >> 5] >> (c & 31)) & 1u); }

static __inline int fp_in_ranges(int c, const uint16_t *r)   /* pairs, 0-terminated (ImGui glyph ranges) */
{
    for (; r && r[0]; r += 2) if (c >= r[0] && c <= r[1]) return 1;
    return 0;
}

/* glyphs a texture of maxTex x maxTex texels can take at px pixels, keeping half of it free for the
 * base ranges and the packer's waste; at most 16M texels (a 4096 x 4096 RGBA texture is 64 MB) */
static __inline int fp_glyph_budget(float px, int maxTex)
{
    double side = maxTex > 4096 ? 4096 : maxTex < 512 ? 512 : maxTex, cell = px + 3.0;
    if (cell < 4.0) cell = 4.0;
    return (int)(side * side * 0.5 / (cell * cell));
}

/* the characters to merge in: wanted, not in the base ranges, not known to be in no font; in code point
 * order, at most max. Returns how many were wanted in all (more than max: the rest stays out). */
static __inline int fp_extras(const uint32_t *want, const uint32_t *none, const uint16_t *base, uint16_t *out, int max, int *nOut)
{
    int c, all = 0, n = 0;
    for (c = 0x80; c < 0x10000; c++) {
        if (!fp_bit(want, c) || (none && fp_bit(none, c)) || fp_in_ranges(c, base)) continue;
        all++;
        if (n < max) out[n++] = (uint16_t)c;
    }
    *nOut = n;
    return all;
}

/* Batching (times in ms, one clock): a rebuild once no new character came for FP_SETTLE_MS (a committed
 * IME word, a chat line and its name arrive together), or FP_MAX_WAIT_MS after the first new one, and
 * never sooner than FP_MIN_GAP_MS after the last rebuild. firstDirty 0 = nothing new. */
#define FP_SETTLE_MS   120
#define FP_MAX_WAIT_MS 600
#define FP_MIN_GAP_MS  300
static __inline int fp_rebuild_due(uint32_t now, uint32_t firstDirty, uint32_t lastNote, uint32_t lastBuild)
{
    if (!firstDirty) return 0;
    if (lastBuild && now - lastBuild < FP_MIN_GAP_MS) return 0;
    return now - lastNote >= FP_SETTLE_MS || now - firstDirty >= FP_MAX_WAIT_MS;
}

/* ------------------------------------------------------------------ sfnt */
static __inline uint32_t fp_be16(const uint8_t *p) { return (uint32_t)p[0] << 8 | p[1]; }
static __inline uint32_t fp_be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static __inline int fp_is_sfnt(const uint8_t *p)
{
    uint32_t v = fp_be32(p);
    return v == 0x00010000u || v == 0x4F54544Fu /* OTTO */ || v == 0x74727565u /* true */;
}

/* faces in the file: 1 for a single font, n for a collection ('ttcf'), 0 for anything else */
static __inline int fp_face_count(const uint8_t *d, uint32_t n)
{
    if (!d || n < 12) return 0;
    if (fp_be32(d) == 0x74746366u) {   /* 'ttcf' */
        uint32_t k = fp_be32(d + 8);
        return k && k < 256 && 12 + 4 * k <= n ? (int)k : 0;
    }
    return fp_is_sfnt(d) ? 1 : 0;
}

/* the offset of face index's table directory, or -1 */
static __inline int64_t fp_face_offset(const uint8_t *d, uint32_t n, int index)
{
    int k = fp_face_count(d, n);
    uint32_t off;
    if (index < 0 || index >= k) return -1;
    off = k == 1 && fp_be32(d) != 0x74746366u ? 0 : fp_be32(d + 12 + 4 * index);
    if (off > n || n - off < 12 || !fp_is_sfnt(d + off)) return -1;
    if ((uint64_t)off + 12 + 16ull * fp_be16(d + off + 4) > n) return -1;
    return off;
}

static __inline int fp_table(const uint8_t *d, uint32_t n, uint32_t face, const char tag[4], uint32_t *off, uint32_t *len)
{
    uint32_t i, k = fp_be16(d + face + 4);
    for (i = 0; i < k; i++) {
        const uint8_t *e = d + face + 12 + 16 * i;
        if (memcmp(e, tag, 4)) continue;
        *off = fp_be32(e + 8);
        *len = fp_be32(e + 12);
        return *off <= n && *len <= n - *off;
    }
    return 0;
}

typedef struct {
    const uint8_t *d;
    uint32_t n, sub;   /* the chosen cmap subtable's absolute offset */
    int fmt;           /* 4 or 12; 0 = none usable */
} FpFont;

/* face index of d's font; 0 = no usable font there */
static __inline int fp_open(FpFont *f, const uint8_t *d, uint32_t n, int index)
{
    int64_t face = fp_face_offset(d, n, index);
    uint32_t co, cl, i, k, best = 0;
    int bestRank = 0;
    memset(f, 0, sizeof *f);
    if (face < 0 || !fp_table(d, n, (uint32_t)face, "cmap", &co, &cl) || cl < 4) return 0;
    k = fp_be16(d + co + 2);
    if (4 + 8ull * k > cl) return 0;
    for (i = 0; i < k; i++) {   /* full Unicode (format 12) over BMP-only (format 4) */
        uint32_t pid = fp_be16(d + co + 4 + 8 * i), eid = fp_be16(d + co + 6 + 8 * i), so = fp_be32(d + co + 8 + 8 * i), fmt;
        int rank;
        if (so > cl - 2) continue;
        fmt = fp_be16(d + co + so);
        rank = fmt == 12 && ((pid == 3 && eid == 10) || pid == 0) ? 3 : fmt == 4 && ((pid == 3 && (eid == 1 || eid == 10)) || pid == 0) ? 2 : 0;
        if (rank > bestRank) { bestRank = rank; best = co + so; }
    }
    if (!bestRank) return 0;
    f->d = d; f->n = n; f->sub = best; f->fmt = bestRank == 3 ? 12 : 4;
    if (f->fmt == 12 && (best + 16 > n || best + 16 + 12ull * fp_be32(d + best + 12) > n)) { f->fmt = 0; return 0; }
    if (f->fmt == 4 && (best + 14 > n || best + 16 + 4ull * fp_be16(d + best + 6) > n)) { f->fmt = 0; return 0; }
    return 1;
}

/* the font has a glyph (not .notdef) for c */
static __inline int fp_has(const FpFont *f, uint32_t c)
{
    const uint8_t *s = f->d + f->sub;
    if (f->fmt == 12) {
        uint32_t lo = 0, hi = fp_be32(s + 12);
        while (lo < hi) {   /* groups are sorted by start code */
            uint32_t m = (lo + hi) / 2;
            const uint8_t *g = s + 16 + 12 * m;
            if (c < fp_be32(g)) hi = m;
            else if (c > fp_be32(g + 4)) lo = m + 1;
            else return fp_be32(g + 8) + (c - fp_be32(g)) != 0;
        }
        return 0;
    }
    if (f->fmt == 4 && c <= 0xFFFF) {
        uint32_t seg = fp_be16(s + 6) / 2, i;
        const uint8_t *ends = s + 14, *starts = ends + 2 * seg + 2, *deltas = starts + 2 * seg, *ros = deltas + 2 * seg;
        for (i = 0; i < seg; i++) {
            uint32_t end = fp_be16(ends + 2 * i), start, ro;
            if (c > end) continue;
            start = fp_be16(starts + 2 * i);
            if (c < start) return 0;
            ro = fp_be16(ros + 2 * i);
            if (!ro) return ((c + fp_be16(deltas + 2 * i)) & 0xFFFF) != 0;
            {
                uint64_t at = (uint64_t)(ros + 2 * i - f->d) + ro + 2ull * (c - start);
                uint32_t g;
                if (at + 2 > f->n) return 0;
                g = fp_be16(f->d + at);
                return g && ((g + fp_be16(deltas + 2 * i)) & 0xFFFF) != 0;
            }
        }
    }
    return 0;
}

/* the face of a collection whose 'name' table is these bytes (GetFontData(.., 'name', ..) of the font GDI
 * picked), or -1 */
static __inline int fp_face_by_name(const uint8_t *d, uint32_t n, const uint8_t *name, uint32_t nameLen)
{
    int i, k = fp_face_count(d, n);
    for (i = 0; i < k; i++) {
        int64_t face = fp_face_offset(d, n, i);
        uint32_t o, l;
        if (face >= 0 && fp_table(d, n, (uint32_t)face, "name", &o, &l) && l == nameLen && !memcmp(d + o, name, l)) return i;
    }
    return -1;
}

/* ------------------------------------------------------------------ Manifest.plist */
typedef struct { const uint8_t *d; size_t n; uint32_t osz, rsz; uint64_t count, table; } FpPlist;

static __inline uint64_t fp_beN(const uint8_t *p, uint32_t k) { uint64_t v = 0; while (k--) v = v << 8 | *p++; return v; }

/* absolute offset of object idx, 0 = bad */
static __inline size_t fp_pl_obj(const FpPlist *p, uint64_t idx)
{
    uint64_t at, off;
    if (idx >= p->count) return 0;
    at = p->table + idx * p->osz;
    if (at + p->osz > p->n) return 0;
    off = fp_beN(p->d + at, p->osz);
    return off >= 8 && off < p->n ? (size_t)off : 0;
}

/* marker type (high nibble) at pos, the element count and where the body starts; 0 = bad */
static __inline int fp_pl_head(const FpPlist *p, size_t pos, uint64_t *count, size_t *body)
{
    uint32_t m, lo;
    if (!pos || pos >= p->n) return 0;
    m = p->d[pos] >> 4; lo = p->d[pos] & 15;
    *body = pos + 1;
    if (m == 1) { *count = 1ull << lo; return m; }
    if (lo == 15) {
        uint32_t w;
        if (pos + 2 > p->n || (p->d[pos + 1] >> 4) != 1) return 0;
        w = 1u << (p->d[pos + 1] & 15);
        if (w > 8 || pos + 2 + w > p->n) return 0;
        *count = fp_beN(p->d + pos + 2, w);
        *body = pos + 2 + w;
    } else *count = lo;
    return m ? (int)m : 16;
}

static __inline int fp_pl_streq(const FpPlist *p, size_t pos, const char *s)
{
    uint64_t c, i, len = strlen(s);
    size_t b;
    int m = fp_pl_head(p, pos, &c, &b);
    if (m == 5) return c == len && b + c <= p->n && !memcmp(p->d + b, s, (size_t)len);
    if (m == 6) {   /* UTF-16BE: an ASCII name only */
        if (c != len || b + 2 * c > p->n) return 0;
        for (i = 0; i < c; i++) if (p->d[b + 2 * i] || p->d[b + 2 * i + 1] != (uint8_t)s[i]) return 0;
        return 1;
    }
    return 0;
}

static __inline int fp_pl_int(const FpPlist *p, size_t pos, uint64_t *v)
{
    uint64_t c;
    size_t b;
    if (fp_pl_head(p, pos, &c, &b) != 1 || c > 8 || b + c > p->n) return 0;
    *v = fp_beN(p->d + b, (uint32_t)c);
    return 1;
}

/* the value of key in the dict at pos (0 = none); dict refs are always 4 bytes (Bplist_ReadObject) */
static __inline size_t fp_pl_get(const FpPlist *p, size_t pos, const char *key)
{
    uint64_t c, i;
    size_t b;
    if (fp_pl_head(p, pos, &c, &b) != 13 || b > p->n || c > (p->n - b) / 8) return 0;   /* no wrap with a huge count (fuzz 2026-10-23) */
    for (i = 0; i < c; i++)
        if (fp_pl_streq(p, fp_pl_obj(p, fp_be32(p->d + b + 4 * i)), key)) return fp_pl_obj(p, fp_be32(p->d + b + 4 * (c + i)));
    return 0;
}

/* where file lies: the bundle file's name (as the manifest has it, ASCII), its offset and size */
static __inline int fp_manifest_find(const uint8_t *d, size_t n, const char *file, char *bundle, int bundleN, uint64_t *off, uint64_t *size)
{
    FpPlist p;
    const uint8_t *t;
    size_t root, arr, b;
    uint64_t c, i, top;
    if (!d || n < 34 || memcmp(d, "bplist00", 8)) return 0;
    t = d + n - 26;
    p.d = d; p.n = n; p.osz = t[0]; p.rsz = t[1];
    p.count = fp_beN(t + 2, 8); top = fp_beN(t + 10, 8); p.table = fp_beN(t + 18, 8);
    if (!p.osz || p.osz > 8 || !p.rsz || p.rsz > 8 || p.table > n || p.count > (n - p.table) / p.osz) return 0;
    root = top + 8 < n ? (size_t)(top + 8) : 0;
    arr = fp_pl_get(&p, root, "bundles");
    if (fp_pl_head(&p, arr, &c, &b) == 10) {   /* [ {bundleName, files} ] */
        if (b > n || c > (n - b) / p.rsz) return 0;   /* no wrap with a huge count */
        for (i = 0; i < c; i++) {
            size_t e = fp_pl_obj(&p, fp_beN(d + b + i * p.rsz, p.rsz)), name, ent, nb;
            uint64_t nc;
            if (!(ent = fp_pl_get(&p, fp_pl_get(&p, e, "files"), file))) continue;
            name = fp_pl_get(&p, e, "bundleName");
            if (fp_pl_head(&p, name, &nc, &nb) != 5 || nc >= (uint64_t)bundleN || nb + nc > n) continue;
            if (!fp_pl_int(&p, fp_pl_get(&p, ent, "offset"), off) || !fp_pl_int(&p, fp_pl_get(&p, ent, "size"), size)) continue;
            memcpy(bundle, d + nb, (size_t)nc); bundle[nc] = 0;
            return 1;
        }
        return 0;
    }
    if (fp_pl_head(&p, root, &c, &b) == 13 && b <= n && c <= (n - b) / 8) {   /* the old { bundleName: files } */
        for (i = 0; i < c; i++) {
            size_t k = fp_pl_obj(&p, fp_be32(d + b + 4 * i)), ent, nb;
            uint64_t nc;
            if (!(ent = fp_pl_get(&p, fp_pl_obj(&p, fp_be32(d + b + 4 * (c + i))), file))) continue;
            if (fp_pl_head(&p, k, &nc, &nb) != 5 || nc >= (uint64_t)bundleN || nb + nc > n) continue;
            if (!fp_pl_int(&p, fp_pl_get(&p, ent, "offset"), off) || !fp_pl_int(&p, fp_pl_get(&p, ent, "size"), size)) continue;
            memcpy(bundle, d + nb, (size_t)nc); bundle[nc] = 0;
            return 1;
        }
    }
    return 0;
}
