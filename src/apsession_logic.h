/* apsession_logic.h - the Archipelago session file (ap_session.json, format 1) and the bookkeeping that
 * applies it to a game image and takes it out again. Pure logic: no Windows calls, no game memory; the
 * caller gives the memory access as callbacks (apsession.c: the guest's own RF4S.exe; the offline test:
 * a fake image). See DESIGN.md section 3 "Archipelago session".
 *
 * The file (written by the Archipelago client on the host, agreed with the apworld's maintainer):
 *   { "format": 1, "seed": "...", "revision": N, "bundlePatch1_moved": true,
 *     "patches": [ {"name", "rva": "0x..", "bytes": "hex", "original": "hex", "host_only": bool?}, ... ],
 *     "injects": [ {"name", "rva": "0x..", "reg": "rax|rcx|rdx|r14", "pad": N, "code": "hex",
 *                   "rva_fixups": [ {"at": N, "rva": "0x.."} ] } ] }
 * The reader is strict: JSON syntax, types, hex, sizes and overlaps are checked, and anything wrong
 * rejects the whole file with a reason (one bad entry would otherwise leave a half-patched game).
 * Unknown keys are skipped (a later client may add some). `rva` may also be a plain number. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define AP_FORMAT        1
#define AP_MAX_FILE      (1 << 20)        /* a seed's file is ~10 KB; the chest table is the largest entry */
#define AP_BLOB_MAX      (AP_MAX_FILE / 2)
#define AP_MAX_PATCHES   256
#define AP_MAX_INJECTS   32
#define AP_MAX_PATCH     4096             /* bytes of one patch (Chest_Shuffle: 1520) */
#define AP_MAX_CODE      1024             /* bytes of one cave (the apworld's largest: 77) */
#define AP_MAX_FIXUPS    16
#define AP_MAX_PAD       64
#define AP_MAX_RVA       0x10000000u      /* sanity bound; the real one is the image size (ApEnv) */
#define AP_NAME          48
#define AP_SEED          64
#define AP_DEPTH         8

enum { AP_RAX, AP_RCX, AP_RDX, AP_R14 };

typedef struct { uint32_t at, rva; } ApFixup;
typedef struct {
    char     name[AP_NAME];
    uint32_t rva, bytes, orig;           /* bytes / orig: offsets into ApSession.blob */
    uint16_t len;
    uint8_t  host_only, has_orig;        /* has_orig 0: "original" absent or null (the client had none) */
} ApPatch;
typedef struct {
    char     name[AP_NAME];
    uint32_t rva, code;                  /* code: offset into ApSession.blob */
    uint16_t code_len;
    uint8_t  reg, pad;
    int      nfix;
    ApFixup  fix[AP_MAX_FIXUPS];
} ApInject;
typedef struct {
    int      format, bp1_moved, npatch, ninject, dups, no_format;   /* no_format: "format" was missing, read as 1 */
    uint32_t revision, blob_len;
    char     seed[AP_SEED];
    ApPatch  patch[AP_MAX_PATCHES];
    ApInject inject[AP_MAX_INJECTS];
    uint8_t  blob[AP_BLOB_MAX];
} ApSession;

/* the site generate_inject writes: mov reg, imm64 (10 bytes); call reg (2, r14: 3); nop x pad */
static int ap_site_len(int reg, int pad) { return (reg == AP_R14 ? 13 : 12) + pad; }
static int ap_build_site(int reg, int pad, uint64_t cave, uint8_t *out)
{
    static const uint8_t mov[4][2] = { { 0x48, 0xB8 }, { 0x48, 0xB9 }, { 0x48, 0xBA }, { 0x49, 0xBE } };
    int n = 0, i;
    out[n++] = mov[reg][0]; out[n++] = mov[reg][1];
    for (i = 0; i < 8; i++) out[n++] = (uint8_t)(cave >> (8 * i));
    if (reg == AP_R14) out[n++] = 0x41;
    out[n++] = 0xFF;
    out[n++] = reg == AP_RAX ? 0xD0 : reg == AP_RCX ? 0xD1 : reg == AP_RDX ? 0xD2 : 0xD6;
    for (i = 0; i < pad; i++) out[n++] = 0x90;
    return n;
}

/* ------------------------------------------------------------------ reader */

typedef struct {
    const char *s, *p, *e;
    char *why;
    int whyN, failed;
    ApSession *out;
} ApRd;

static int ap_fail(ApRd *r, const char *what)
{
    if (!r->failed) snprintf(r->why, r->whyN, "at byte %d: %s", (int)(r->p - r->s), what);
    r->failed = 1;
    return 0;
}
static void ap_ws(ApRd *r) { while (r->p < r->e && (*r->p == ' ' || *r->p == '\t' || *r->p == '\n' || *r->p == '\r')) r->p++; }
static int ap_peek(ApRd *r) { ap_ws(r); return r->p < r->e ? (unsigned char)*r->p : -1; }
static int ap_expect(ApRd *r, char c)
{
    char m[32];
    if (ap_peek(r) == (unsigned char)c) { r->p++; return 1; }
    snprintf(m, sizeof m, "'%c' expected", c);
    return ap_fail(r, m);
}
static int ap_word(ApRd *r, const char *w)
{
    size_t n = strlen(w);
    if ((size_t)(r->e - r->p) < n || memcmp(r->p, w, n)) return ap_fail(r, "unknown word");
    r->p += n;
    return 1;
}

/* a string into out (UTF-8, truncated to n - 1 bytes; escapes decoded; \u0000 and control characters rejected) */
static int ap_string(ApRd *r, char *out, int n)
{
    int k = 0;
    if (!ap_expect(r, '"')) return 0;
    for (;;) {
        unsigned c;
        if (r->p >= r->e) return ap_fail(r, "unterminated string");
        c = (unsigned char)*r->p++;
        if (c == '"') break;
        if (c < 0x20) return ap_fail(r, "control character in a string");
        if (c == '\\') {
            if (r->p >= r->e) return ap_fail(r, "unterminated string");
            c = (unsigned char)*r->p++;
            switch (c) {
            case '"': case '\\': case '/': break;
            case 'b': c = 8; break;
            case 'f': c = 12; break;
            case 'n': c = 10; break;
            case 'r': c = 13; break;
            case 't': c = 9; break;
            case 'u': {
                unsigned v = 0;
                int i;
                if (r->e - r->p < 4) return ap_fail(r, "bad \\u escape");
                for (i = 0; i < 4; i++) {
                    char h = *r->p++;
                    v <<= 4;
                    if (h >= '0' && h <= '9') v |= (unsigned)(h - '0');
                    else if (h >= 'a' && h <= 'f') v |= (unsigned)(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') v |= (unsigned)(h - 'A' + 10);
                    else return ap_fail(r, "bad \\u escape");
                }
                if (!v) return ap_fail(r, "\\u0000 in a string");
                if (v >= 0xD800 && v < 0xE000) v = '?';   /* surrogates: names are for the log only */
                if (v >= 0x80) {                          /* UTF-8 */
                    uint8_t u[3];
                    int m = 0, i2;
                    if (v < 0x800) { u[m++] = (uint8_t)(0xC0 | v >> 6); u[m++] = (uint8_t)(0x80 | (v & 0x3F)); }
                    else { u[m++] = (uint8_t)(0xE0 | v >> 12); u[m++] = (uint8_t)(0x80 | (v >> 6 & 0x3F)); u[m++] = (uint8_t)(0x80 | (v & 0x3F)); }
                    for (i2 = 0; i2 < m; i2++) if (k < n - 1) out[k++] = (char)u[i2];
                    continue;
                }
                c = v;
                break;
            }
            default: return ap_fail(r, "bad escape in a string");
            }
        }
        if (k < n - 1) out[k++] = (char)c;
    }
    if (n > 0) out[k] = 0;
    return 1;
}

/* a hex string straight into the blob; minN..maxN bytes; returns the byte count, -1 on error */
static int ap_hex(ApRd *r, uint32_t *off, int minN, int maxN)
{
    const char *q;
    int n = 0;
    if (!ap_expect(r, '"')) return -1;
    q = r->p;
    while (q < r->e && *q != '"') q++;
    if (q >= r->e) { ap_fail(r, "unterminated string"); return -1; }
    if ((q - r->p) & 1) { ap_fail(r, "hex string of odd length"); return -1; }
    if ((q - r->p) / 2 < minN || (q - r->p) / 2 > maxN) { ap_fail(r, "hex string length out of bounds"); return -1; }
    if (r->out->blob_len + (uint32_t)((q - r->p) / 2) > AP_BLOB_MAX) { ap_fail(r, "too many bytes in all"); return -1; }
    *off = r->out->blob_len;
    while (r->p < q) {
        int i, v = 0;
        for (i = 0; i < 2; i++) {
            char h = *r->p++;
            v <<= 4;
            if (h >= '0' && h <= '9') v |= h - '0';
            else if (h >= 'a' && h <= 'f') v |= h - 'a' + 10;
            else if (h >= 'A' && h <= 'F') v |= h - 'A' + 10;
            else { r->p--; ap_fail(r, "not a hex digit"); return -1; }
        }
        r->out->blob[r->out->blob_len++] = (uint8_t)v;
        n++;
    }
    r->p++;   /* the closing quote */
    return n;
}

/* an integer (no fraction, no exponent) in 0..max */
static int ap_uint(ApRd *r, uint32_t max, uint32_t *v)
{
    uint64_t x = 0;
    int digits = 0;
    if (ap_peek(r) == '-') return ap_fail(r, "negative number");
    while (r->p < r->e && *r->p >= '0' && *r->p <= '9') {
        x = x * 10 + (uint64_t)(*r->p++ - '0');
        if (x > max) return ap_fail(r, "number out of range");
        digits++;
    }
    if (!digits) return ap_fail(r, "number expected");
    if (r->p < r->e && (*r->p == '.' || *r->p == 'e' || *r->p == 'E')) return ap_fail(r, "whole number expected");
    *v = (uint32_t)x;
    return 1;
}

/* "0x1A2B" (or a plain number), below AP_MAX_RVA */
static int ap_rva(ApRd *r, uint32_t *v)
{
    char t[16];
    uint32_t x = 0;
    int i;
    if (ap_peek(r) != '"') return ap_uint(r, AP_MAX_RVA - 1, v);
    if (!ap_string(r, t, sizeof t)) return 0;
    if ((t[0] != '0' || (t[1] != 'x' && t[1] != 'X')) || !t[2] || strlen(t) > 10) return ap_fail(r, "rva must be \"0x\" and 1..8 hex digits");
    for (i = 2; t[i]; i++) {
        char h = t[i];
        x <<= 4;
        if (h >= '0' && h <= '9') x |= (uint32_t)(h - '0');
        else if (h >= 'a' && h <= 'f') x |= (uint32_t)(h - 'a' + 10);
        else if (h >= 'A' && h <= 'F') x |= (uint32_t)(h - 'A' + 10);
        else return ap_fail(r, "rva must be \"0x\" and 1..8 hex digits");
    }
    if (x >= AP_MAX_RVA) return ap_fail(r, "rva out of range");
    *v = x;
    return 1;
}

static int ap_bool(ApRd *r, int *v)
{
    int c = ap_peek(r);
    if (c == 't') { *v = 1; return ap_word(r, "true"); }
    if (c == 'f') { *v = 0; return ap_word(r, "false"); }
    return ap_fail(r, "true or false expected");
}

/* any value (an unknown key's), depth-bounded */
static int ap_skip(ApRd *r, int depth)
{
    int c = ap_peek(r);
    char tmp[2];
    if (depth > AP_DEPTH) return ap_fail(r, "nested too deep");
    if (c == '"') return ap_string(r, tmp, 1);
    if (c == 't') return ap_word(r, "true");
    if (c == 'f') return ap_word(r, "false");
    if (c == 'n') return ap_word(r, "null");
    if (c == '{' || c == '[') {
        char close = c == '{' ? '}' : ']';
        r->p++;
        if (ap_peek(r) == close) { r->p++; return 1; }
        for (;;) {
            if (c == '{') { if (!ap_string(r, tmp, 1) || !ap_expect(r, ':')) return 0; }
            if (!ap_skip(r, depth + 1)) return 0;
            if (ap_peek(r) == ',') { r->p++; continue; }
            return ap_expect(r, close);
        }
    }
    if (c == '-' || (c >= '0' && c <= '9')) {   /* a number: JSON's grammar, value unused */
        int digits = 0;
        if (*r->p == '-') r->p++;
        while (r->p < r->e && *r->p >= '0' && *r->p <= '9') { r->p++; digits++; }
        if (!digits) return ap_fail(r, "bad number");
        if (r->p < r->e && *r->p == '.') { r->p++; digits = 0; while (r->p < r->e && *r->p >= '0' && *r->p <= '9') { r->p++; digits++; } if (!digits) return ap_fail(r, "bad number"); }
        if (r->p < r->e && (*r->p == 'e' || *r->p == 'E')) {
            r->p++;
            if (r->p < r->e && (*r->p == '+' || *r->p == '-')) r->p++;
            digits = 0;
            while (r->p < r->e && *r->p >= '0' && *r->p <= '9') { r->p++; digits++; }
            if (!digits) return ap_fail(r, "bad number");
        }
        return 1;
    }
    return ap_fail(r, "value expected");
}

/* object walk: calls field(r, key, ctx) for each key; field returns 0 on error, -1 for "unknown" (skipped).
 * A known key seen twice is an error (bit per key index the field reports via *seen). */
typedef int (*ApField)(ApRd *r, const char *key, void *ctx, uint32_t *seen);
static int ap_object(ApRd *r, ApField field, void *ctx, int depth)
{
    char key[40];
    uint32_t seen = 0;
    if (depth > AP_DEPTH) return ap_fail(r, "nested too deep");
    if (!ap_expect(r, '{')) return 0;
    if (ap_peek(r) == '}') { r->p++; return 1; }
    for (;;) {
        int res;
        if (ap_peek(r) != '"') return ap_fail(r, "key expected");
        if (!ap_string(r, key, sizeof key) || !ap_expect(r, ':')) return 0;
        ap_ws(r);
        res = field(r, key, ctx, &seen);
        if (res == 0) return 0;
        if (res < 0 && !ap_skip(r, depth + 1)) return 0;
        if (ap_peek(r) == ',') { r->p++; continue; }
        return ap_expect(r, '}');
    }
}
static int ap_once(ApRd *r, uint32_t *seen, int bit)
{
    if (*seen & (1u << bit)) return ap_fail(r, "duplicate key");
    *seen |= 1u << bit;
    return 1;
}

typedef struct { ApPatch *p; int origNull; } ApPatchCtx;
static int ap_patch_field(ApRd *r, const char *k, void *vctx, uint32_t *seen)
{
    ApPatchCtx *c = (ApPatchCtx *)vctx;
    ApPatch *p = c->p;
    int n, b;
    if (!strcmp(k, "name")) return ap_once(r, seen, 0) && ap_string(r, p->name, sizeof p->name);
    if (!strcmp(k, "rva")) return ap_once(r, seen, 1) && ap_rva(r, &p->rva);
    if (!strcmp(k, "bytes")) {
        if (!ap_once(r, seen, 2) || (n = ap_hex(r, &p->bytes, 1, AP_MAX_PATCH)) < 0) return 0;
        p->len = (uint16_t)n;
        return 1;
    }
    if (!strcmp(k, "original")) {
        if (!ap_once(r, seen, 3)) return 0;
        if (ap_peek(r) == 'n') { c->origNull = 1; return ap_word(r, "null"); }   /* the client had none */
        if ((n = ap_hex(r, &p->orig, 1, AP_MAX_PATCH)) < 0) return 0;
        p->has_orig = 1;
        c->origNull = n;   /* its length, checked against bytes after the object */
        return 1;
    }
    if (!strcmp(k, "host_only")) { if (!ap_once(r, seen, 4) || !ap_bool(r, &b)) return 0; p->host_only = (uint8_t)b; return 1; }
    return -1;
}

static int ap_fixup_field(ApRd *r, const char *k, void *vctx, uint32_t *seen)
{
    ApFixup *f = (ApFixup *)vctx;
    if (!strcmp(k, "at")) return ap_once(r, seen, 0) && ap_uint(r, AP_MAX_CODE, &f->at);
    if (!strcmp(k, "rva")) return ap_once(r, seen, 1) && ap_rva(r, &f->rva);
    return -1;
}

typedef struct { ApInject *j; } ApInjCtx;
static int ap_inject_field(ApRd *r, const char *k, void *vctx, uint32_t *seen)
{
    ApInjCtx *c = (ApInjCtx *)vctx;
    ApInject *j = c->j;
    uint32_t v;
    int n;
    if (!strcmp(k, "name")) return ap_once(r, seen, 0) && ap_string(r, j->name, sizeof j->name);
    if (!strcmp(k, "rva")) return ap_once(r, seen, 1) && ap_rva(r, &j->rva);
    if (!strcmp(k, "reg")) {
        char t[8];
        if (!ap_once(r, seen, 2) || !ap_string(r, t, sizeof t)) return 0;
        if (!strcmp(t, "rax")) j->reg = AP_RAX;
        else if (!strcmp(t, "rcx")) j->reg = AP_RCX;
        else if (!strcmp(t, "rdx")) j->reg = AP_RDX;
        else if (!strcmp(t, "r14")) j->reg = AP_R14;
        else return ap_fail(r, "reg must be rax, rcx, rdx or r14");
        return 1;
    }
    if (!strcmp(k, "pad")) { if (!ap_once(r, seen, 3) || !ap_uint(r, AP_MAX_PAD, &v)) return 0; j->pad = (uint8_t)v; return 1; }
    if (!strcmp(k, "code")) {
        if (!ap_once(r, seen, 4) || (n = ap_hex(r, &j->code, 1, AP_MAX_CODE)) < 0) return 0;
        j->code_len = (uint16_t)n;
        return 1;
    }
    if (!strcmp(k, "rva_fixups") || !strcmp(k, "rva_fixup")) {   /* "rva_fixup": the AP client's first build */
        if (!ap_once(r, seen, 5)) return 0;
        if (ap_peek(r) == 'n') return ap_word(r, "null");   /* no fixups */
        if (ap_peek(r) == '{') {   /* one fixup as a bare object */
            ApFixup f;
            f.at = f.rva = 0xFFFFFFFFu;
            if (!ap_object(r, ap_fixup_field, &f, 4)) return 0;
            j->fix[j->nfix++] = f;
            return 1;
        }
        if (!ap_expect(r, '[')) return 0;
        if (ap_peek(r) == ']') { r->p++; return 1; }
        for (;;) {
            ApFixup f;
            f.at = f.rva = 0xFFFFFFFFu;   /* "missing": both keys are required (checked after the inject) */
            if (j->nfix >= AP_MAX_FIXUPS) return ap_fail(r, "too many rva_fixups");
            if (!ap_object(r, ap_fixup_field, &f, 4)) return 0;
            j->fix[j->nfix++] = f;
            if (ap_peek(r) == ',') { r->p++; continue; }
            return ap_expect(r, ']');
        }
    }
    return -1;
}

static int ap_top_field(ApRd *r, const char *k, void *vctx, uint32_t *seen)
{
    ApSession *s = (ApSession *)vctx;
    uint32_t v;
    if (!strcmp(k, "format")) { if (!ap_once(r, seen, 0) || !ap_uint(r, 1000, &v)) return 0; s->format = (int)v; return 1; }
    if (!strcmp(k, "seed")) return ap_once(r, seen, 1) && ap_string(r, s->seed, sizeof s->seed);
    if (!strcmp(k, "revision")) return ap_once(r, seen, 2) && ap_uint(r, 0xFFFFFFFFu, &s->revision);
    if (!strcmp(k, "bundlePatch1_moved")) return ap_once(r, seen, 3) && ap_bool(r, &s->bp1_moved);
    if (!strcmp(k, "patches")) {
        if (!ap_once(r, seen, 4) || !ap_expect(r, '[')) return 0;
        if (ap_peek(r) == ']') { r->p++; return 1; }
        for (;;) {
            ApPatchCtx c;
            ApPatch *p;
            if (s->npatch >= AP_MAX_PATCHES) return ap_fail(r, "too many patches");
            p = &s->patch[s->npatch];
            memset(p, 0, sizeof *p);
            p->rva = 0xFFFFFFFFu;
            c.p = p; c.origNull = 0;
            if (!ap_object(r, ap_patch_field, &c, 3)) return 0;
            if (!p->name[0]) return ap_fail(r, "a patch without a name");
            if (p->rva == 0xFFFFFFFFu) return ap_fail(r, "a patch without an rva");
            if (!p->len) return ap_fail(r, "a patch without bytes");
            if (p->has_orig && c.origNull != p->len) return ap_fail(r, "a patch's original is not as long as its bytes");
            s->npatch++;
            if (ap_peek(r) == ',') { r->p++; continue; }
            return ap_expect(r, ']');
        }
    }
    if (!strcmp(k, "injects")) {
        if (!ap_once(r, seen, 5) || !ap_expect(r, '[')) return 0;
        if (ap_peek(r) == ']') { r->p++; return 1; }
        for (;;) {
            ApInjCtx c;
            ApInject *j;
            int i;
            if (s->ninject >= AP_MAX_INJECTS) return ap_fail(r, "too many injects");
            j = &s->inject[s->ninject];
            memset(j, 0, sizeof *j);
            j->rva = 0xFFFFFFFFu; j->reg = 0xFF; j->pad = 0xFF;
            c.j = j;
            if (!ap_object(r, ap_inject_field, &c, 3)) return 0;
            if (!j->name[0]) return ap_fail(r, "an inject without a name");
            if (j->rva == 0xFFFFFFFFu || j->reg == 0xFF || j->pad == 0xFF || !j->code_len)
                return ap_fail(r, "an inject needs rva, reg, pad and code");
            for (i = 0; i < j->nfix; i++) {
                int m;
                if (j->fix[i].at == 0xFFFFFFFFu || j->fix[i].rva == 0xFFFFFFFFu) return ap_fail(r, "a fixup needs at and rva");
                if (j->fix[i].at + 8 > j->code_len) return ap_fail(r, "a fixup past the end of its code");
                for (m = 0; m < i; m++)
                    if (j->fix[i].at < j->fix[m].at + 8 && j->fix[m].at < j->fix[i].at + 8) return ap_fail(r, "overlapping fixups");
            }
            s->ninject++;
            if (ap_peek(r) == ',') { r->p++; continue; }
            return ap_expect(r, ']');
        }
    }
    return -1;
}

/* Parse a whole file. 1 = ok (*s filled), 0 = rejected (why says where and why). */
static int ap_parse(const char *text, size_t len, ApSession *s, char *why, int whyN)
{
    ApRd r;
    int i, m;
    memset(s, 0, offsetof(ApSession, blob));
    s->blob_len = 0;
    s->format = -1;
    s->revision = 0xFFFFFFFFu;
    if (whyN > 0) why[0] = 0;
    if (len > AP_MAX_FILE) { snprintf(why, whyN, "the file is larger than %d bytes", AP_MAX_FILE); return 0; }
    memset(&r, 0, sizeof r);
    r.s = r.p = text; r.e = text + len; r.why = why; r.whyN = whyN; r.out = s;
    if (len >= 3 && (uint8_t)text[0] == 0xEF && (uint8_t)text[1] == 0xBB && (uint8_t)text[2] == 0xBF) r.p += 3;
    if (!ap_object(&r, ap_top_field, s, 1)) return 0;
    if (ap_peek(&r) != -1) return ap_fail(&r, "text after the object");
    if (s->format < 0) { s->format = AP_FORMAT; s->no_format = 1; }   /* the AP client's first build wrote no "format" */
    if (s->format != AP_FORMAT) { snprintf(why, whyN, "format %d (this build reads format %d)", s->format, AP_FORMAT); return 0; }
    if (s->revision == 0xFFFFFFFFu) return ap_fail(&r, "no revision");
    /* identical repeats of a patch are dropped; any other overlap rejects the file */
    for (i = 0; i < s->npatch; i++) {
        ApPatch *a = &s->patch[i];
        for (m = 0; m < i; m++) {
            ApPatch *b = &s->patch[m];
            if (a->rva < b->rva + b->len && b->rva < a->rva + a->len) {
                if (a->rva == b->rva && a->len == b->len && a->host_only == b->host_only
                    && !memcmp(s->blob + a->bytes, s->blob + b->bytes, a->len)) {
                    memmove(a, a + 1, (size_t)(s->npatch - i - 1) * sizeof *a);
                    s->npatch--; s->dups++; i--;
                    break;
                }
                snprintf(why, whyN, "patches \"%s\" and \"%s\" overlap", b->name, a->name);
                return 0;
            }
        }
    }
    for (i = 0; i < s->ninject; i++) {
        ApInject *a = &s->inject[i];
        uint32_t al = (uint32_t)ap_site_len(a->reg, a->pad);
        for (m = 0; m < i; m++) {
            ApInject *b = &s->inject[m];
            if (a->rva < b->rva + (uint32_t)ap_site_len(b->reg, b->pad) && b->rva < a->rva + al) {
                if (a->rva == b->rva && a->reg == b->reg && a->pad == b->pad && a->code_len == b->code_len
                    && a->nfix == b->nfix && !memcmp(a->fix, b->fix, sizeof a->fix[0] * (size_t)a->nfix)
                    && !memcmp(s->blob + a->code, s->blob + b->code, a->code_len)) {
                    memmove(a, a + 1, (size_t)(s->ninject - i - 1) * sizeof *a);
                    s->ninject--; s->dups++; i--;
                    goto next_inject;
                }
                snprintf(why, whyN, "injects \"%s\" and \"%s\" overlap", b->name, a->name);
                return 0;
            }
        }
        for (m = 0; m < s->npatch; m++) {
            ApPatch *b = &s->patch[m];
            if (a->rva < b->rva + b->len && b->rva < a->rva + al) {
                snprintf(why, whyN, "inject \"%s\" overlaps patch \"%s\"", a->name, b->name);
                return 0;
            }
        }
    next_inject:;
    }
    return 1;
}

/* ------------------------------------------------------------------ applying */

/* The game image as the caller sees it. rva-based reads and writes are of the running RF4S.exe;
 * pristine = the exe's own bytes (the guest reads its RF4S.exe file), 0 = not known. */
typedef struct {
    void     *ctx;
    uint64_t  base;                                     /* the image base (rva_fixups add it) */
    uint32_t  image_size;
    uint32_t  code_lo, code_hi;                         /* RF4S.exe's code section (rvas); 0, 0 = not known */
    int     (*read)(void *ctx, uint32_t rva, uint8_t *buf, int n);
    int     (*write)(void *ctx, uint32_t rva, const uint8_t *buf, int n);
    int     (*pristine)(void *ctx, uint32_t rva, uint8_t *buf, int n);
    int     (*owned)(void *ctx, uint32_t rva, int n);  /* 1 = a site the mod itself patched (refused) */
    uint8_t *(*cave_get)(void *ctx, int size);          /* executable memory; NULL = none left */
    void    (*cave_put)(void *ctx, uint8_t *cave);      /* back to the caller's free list */
    void    (*flush)(void *ctx, const void *p, int n);  /* after writing a cave */
    void    (*log)(void *ctx, const char *line);
} ApEnv;

/* one entry this PC applied: what it found there and what it wrote */
typedef struct {
    uint8_t   kind;                 /* 1 patch, 2 inject */
    char      name[AP_NAME];
    uint32_t  rva;
    int       len;
    uint8_t  *before, *written;     /* malloc'd, len bytes each */
    uint64_t  sig;                  /* inject: FNV-64 of reg, pad, code and fixups */
    uint8_t  *cave;
    int       cave_len;
    int       keep;                 /* scratch: still wanted by the new session */
} ApRec;

typedef struct { ApRec *rec; int n, cap; } ApState;
typedef struct { int applied, already, skipped, restored, kept, host_only, caves, cave_skips; } ApResult;

static uint64_t ap_fnv(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    while (n--) { h ^= *b++; h *= 0x100000001B3ull; }
    return h;
}
static uint64_t ap_inject_sig(const ApSession *s, const ApInject *j)
{
    uint64_t h = 0xCBF29CE484222325ull;
    uint8_t rp[2];
    int i;
    rp[0] = j->reg; rp[1] = j->pad;
    h = ap_fnv(h, rp, 2);
    h = ap_fnv(h, s->blob + j->code, j->code_len);
    for (i = 0; i < j->nfix; i++) h = ap_fnv(h, &j->fix[i], sizeof j->fix[i]);
    return h;
}

static void ap_logf(const ApEnv *env, const char *fmt, ...)
{
    char line[256];
    va_list ap;
    if (!env->log) return;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    env->log(env->ctx, line);
}

static void ap_rec_free(ApRec *r) { free(r->before); free(r->written); r->before = r->written = NULL; }

/* take one entry out: its original back if the site still holds what this PC wrote */
static int ap_restore(ApRec *r, const ApEnv *env)
{
    uint8_t cur[AP_MAX_PATCH];
    int ok = env->read(env->ctx, r->rva, cur, r->len);
    if (ok && !memcmp(cur, r->written, r->len)) {
        if (env->write(env->ctx, r->rva, r->before, r->len)) {
            if (r->cave && env->cave_put) env->cave_put(env->ctx, r->cave);   /* nothing jumps there any more */
            return 1;
        }
        ap_logf(env, "Archipelago: %s at +%X could not be written back", r->name, r->rva);
        return 0;
    }
    /* someone else changed the site since: leave it, and leave its cave allocated (the site may still call it) */
    ap_logf(env, "Archipelago: %s at +%X changed since it was applied; left as it is", r->name, r->rva);
    return 0;
}

static ApRec *ap_add(ApState *st)
{
    if (st->n == st->cap) {
        int cap = st->cap ? st->cap * 2 : 64;
        ApRec *n = (ApRec *)realloc(st->rec, (size_t)cap * sizeof *n);
        if (!n) return NULL;
        st->rec = n; st->cap = cap;
    }
    memset(&st->rec[st->n], 0, sizeof st->rec[0]);
    return &st->rec[st->n++];
}

static int ap_in_image(const ApEnv *env, uint32_t rva, uint32_t n) { return rva >= 0x1000 && n <= env->image_size && rva <= env->image_size - n; }

/* MageEngine_GetStoragePath (+0x254D90 .. +0x255041): the save folder. The AP client's save-folder patches
 * (Savemod_1 / Savemod_2) point it at a string in the host's own memory; on a guest they would make the
 * game read a foreign address. Never applied here, whatever "host_only" says. */
#define AP_RVA_STORAGEPATH     0x254D90u
#define AP_RVA_STORAGEPATH_END 0x255041u

/* An 8-byte absolute address in x64 code that the file does not mark: "mov r64, imm64" (48/49 B8..BF) or
 * "mov rax, [moffs64]" / "mov [moffs64], rax" (48 A1 / 48 A3) whose operand is not a fixup and could be a
 * user-mode address (0x10000 .. 0x7FFFFFFFFFFF; fiersome_sun's mov rax, 0xFFFEFEFEFEFEFF80 is a constant).
 * Such an address is the host's (its image base or its own memory), so the code must not run here.
 * 1 = found (*at = its offset). */
static int ap_abs_unmarked(const uint8_t *b, int n, const ApFixup *fix, int nfix, int *at)
{
    int i, k;
    for (i = 0; i + 10 <= n; i++) {
        int op = (b[i] == 0x48 || b[i] == 0x49) && b[i + 1] >= 0xB8 && b[i + 1] <= 0xBF;
        int mo = b[i] == 0x48 && (b[i + 1] == 0xA1 || b[i + 1] == 0xA3);
        uint64_t v = 0;
        if (!op && !mo) continue;
        for (k = 7; k >= 0; k--) v = v << 8 | b[i + 2 + k];
        if (v < 0x10000 || v > 0x00007FFFFFFFFFFFull) continue;
        for (k = 0; k < nfix; k++) if (fix[k].at == (uint32_t)(i + 2)) break;
        if (k < nfix) continue;
        *at = i + 2;
        return 1;
    }
    return 0;
}

/* apaudit 2026-10-23: the AP client's Inject.apply (rune4 game_patches.py) writes "rva_fixup" as one object
 * that a loop over the cave's fixups overwrites, so a cave with two absolute addresses lists only the last:
 * Fiersome Sun (+0x185C26) reads +0xE9AC3C at code bytes 12 and 43 and the file names byte 43 only, and
 * ap_abs_unmarked then skipped the whole cave. The client builds the code with its own image base, so a listed
 * fixup's 8 bytes in "code" hold the host's address: the host's base is that value less the fixup's rva (64 KB
 * aligned, as every image base; all listed fixups must agree). Another 8-byte address of the forms
 * ap_abs_unmarked looks for that falls inside the host's image [base, base + image_size) is a reference into
 * RF4S.exe of the same kind, and becomes a fixup with its rva. Nothing else is inferred (an address outside the
 * image, or a cave without any listed fixup, stays unmarked and the cave is skipped as before).
 * fix has room for max entries; returns how many were added. */
static uint64_t ap_rd64(const uint8_t *b) { uint64_t v = 0; int k; for (k = 7; k >= 0; k--) v = v << 8 | b[k]; return v; }
static int ap_infer_fixups(const uint8_t *b, int n, ApFixup *fix, int *nfix, int max, uint32_t image_size)
{
    uint64_t hb = 0, v;
    int i, k, added = 0;
    for (k = 0; k < *nfix; k++) {
        if (fix[k].at + 8 > (uint32_t)n) return 0;
        v = ap_rd64(b + fix[k].at);
        if (v < fix[k].rva) return 0;
        v -= fix[k].rva;
        if ((v & 0xFFFF) || v < 0x10000 || v > 0x00007FFFFFFFFFFFull) return 0;   /* not a host address */
        if (hb && hb != v) return 0;                                              /* they disagree */
        hb = v;
    }
    if (!hb) return 0;
    for (i = 0; i + 10 <= n; i++) {
        int op = (b[i] == 0x48 || b[i] == 0x49) && b[i + 1] >= 0xB8 && b[i + 1] <= 0xBF;
        int mo = b[i] == 0x48 && (b[i + 1] == 0xA1 || b[i + 1] == 0xA3);
        uint32_t at = (uint32_t)(i + 2);
        if (!op && !mo) continue;
        for (k = 0; k < *nfix; k++) if (at < fix[k].at + 8 && fix[k].at < at + 8) break;   /* a listed (or found) one */
        if (k < *nfix) continue;
        v = ap_rd64(b + at);
        if (v < hb || v - hb >= image_size) continue;
        if (*nfix >= max) break;
        fix[*nfix].at = at;
        fix[*nfix].rva = (uint32_t)(v - hb);
        (*nfix)++;
        added++;
    }
    return added;
}

/* apaudit 2026-10-23: a patch the caller adds to a parsed session (apsession.c: the AP client's item patches,
 * which its build applies with Patch.apply and never writes into the file). Left out when it overlaps any entry
 * of the file (the file's own wins) or does not fit. has_orig 0: checked against RF4S.exe's own bytes.
 * 1 = added. */
static int ap_add_patch(ApSession *s, const char *name, uint32_t rva, const uint8_t *bytes, int len)
{
    int i;
    ApPatch *p;
    if (len <= 0 || len > AP_MAX_PATCH || s->npatch >= AP_MAX_PATCHES || s->blob_len + (uint32_t)len > AP_BLOB_MAX) return 0;
    for (i = 0; i < s->npatch; i++)
        if (rva < s->patch[i].rva + s->patch[i].len && s->patch[i].rva < rva + (uint32_t)len) return 0;
    for (i = 0; i < s->ninject; i++)
        if (rva < s->inject[i].rva + (uint32_t)ap_site_len(s->inject[i].reg, s->inject[i].pad) && s->inject[i].rva < rva + (uint32_t)len) return 0;
    p = &s->patch[s->npatch++];
    memset(p, 0, sizeof *p);
    snprintf(p->name, sizeof p->name, "%s", name);
    p->rva = rva;
    p->len = (uint16_t)len;
    p->bytes = s->blob_len;
    memcpy(s->blob + s->blob_len, bytes, (size_t)len);
    s->blob_len += (uint32_t)len;
    return 1;
}

static void ap_apply_patch(ApState *st, const ApSession *s, const ApPatch *p, const ApEnv *env, ApResult *res)
{
    uint8_t cur[AP_MAX_PATCH], exp[AP_MAX_PATCH];
    const uint8_t *want = s->blob + p->bytes;
    ApRec *r;
    int at;
    if (p->host_only) { res->host_only++; return; }
    if (p->rva < AP_RVA_STORAGEPATH_END && AP_RVA_STORAGEPATH < p->rva + p->len) {
        ap_logf(env, "Archipelago: patch %s at +%X changes the save folder (the host's own); left out here", p->name, p->rva);
        res->host_only++;
        return;
    }
    if (env->code_hi && p->rva < env->code_hi && env->code_lo < p->rva + p->len
        && ap_abs_unmarked(s->blob + p->bytes, p->len, NULL, 0, &at)) {
        ap_logf(env, "Archipelago: patch %s at +%X holds an absolute address (byte %d) of the host's game; skipped", p->name, p->rva, at);
        res->skipped++;
        return;
    }
    if (!ap_in_image(env, p->rva, p->len)) { ap_logf(env, "Archipelago: patch %s at +%X is outside the game image; skipped", p->name, p->rva); res->skipped++; return; }
    if (!env->read(env->ctx, p->rva, cur, p->len)) { ap_logf(env, "Archipelago: patch %s at +%X is not readable; skipped", p->name, p->rva); res->skipped++; return; }
    if (!memcmp(cur, want, p->len)) { res->already++; return; }   /* the same bytes are there (e.g. the mod's own Return to Title fix) */
    if (env->owned && env->owned(env->ctx, p->rva, p->len)) {
        ap_logf(env, "Archipelago: patch %s at +%X overlaps a site this mod patched; skipped", p->name, p->rva);
        res->skipped++;
        return;
    }
    if (p->has_orig) memcpy(exp, s->blob + p->orig, p->len);
    else if (!env->pristine || !env->pristine(env->ctx, p->rva, exp, p->len)) {
        ap_logf(env, "Archipelago: patch %s at +%X has no original bytes to check against; skipped", p->name, p->rva);
        res->skipped++;
        return;
    }
    if (memcmp(cur, exp, p->len)) {
        ap_logf(env, "Archipelago: patch %s at +%X: this game's bytes are not the expected original; skipped", p->name, p->rva);
        res->skipped++;
        return;
    }
    if (!(r = ap_add(st))) { res->skipped++; return; }
    r->kind = 1; r->rva = p->rva; r->len = p->len;
    memcpy(r->name, p->name, sizeof r->name);
    r->before = (uint8_t *)malloc(p->len); r->written = (uint8_t *)malloc(p->len);
    if (!r->before || !r->written || !env->write(env->ctx, p->rva, want, p->len)) {
        ap_logf(env, "Archipelago: patch %s at +%X could not be written; skipped", p->name, p->rva);
        ap_rec_free(r); st->n--; res->skipped++;
        return;
    }
    memcpy(r->before, cur, p->len);
    memcpy(r->written, want, p->len);
    res->applied++;
}

static void ap_apply_inject(ApState *st, const ApSession *s, const ApInject *j, const ApEnv *env, ApResult *res)
{
    uint8_t cur[16 + AP_MAX_PAD], exp[16 + AP_MAX_PAD], site[16 + AP_MAX_PAD], *cave;
    int len = ap_site_len(j->reg, j->pad), i, at, nfx = j->nfix, inferred;
    ApFixup fx[AP_MAX_FIXUPS];
    ApRec *r;
    memcpy(fx, j->fix, sizeof fx[0] * (size_t)j->nfix);   /* the file's fixups and those found in the code (apaudit) */
    inferred = ap_infer_fixups(s->blob + j->code, j->code_len, fx, &nfx, AP_MAX_FIXUPS, env->image_size);
    if (ap_abs_unmarked(s->blob + j->code, j->code_len, fx, nfx, &at)) {
        ap_logf(env, "Archipelago: inject %s: its code holds an address (byte %d) not listed in rva_fixups; skipped", j->name, at);
        res->skipped++;
        return;
    }
    if (inferred) ap_logf(env, "Archipelago: inject %s: %d more address%s of RF4S.exe in its code than rva_fixups lists; made this game's too", j->name, inferred, inferred == 1 ? "" : "es");
    if (!ap_in_image(env, j->rva, (uint32_t)len)) { ap_logf(env, "Archipelago: inject %s at +%X is outside the game image; skipped", j->name, j->rva); res->skipped++; return; }
    for (i = 0; i < nfx; i++)
        if (fx[i].rva >= env->image_size) { ap_logf(env, "Archipelago: inject %s: a fixup points outside the game image; skipped", j->name); res->skipped++; return; }
    if (env->owned && env->owned(env->ctx, j->rva, len)) {
        ap_logf(env, "Archipelago: inject %s at +%X overlaps a site this mod patched; skipped", j->name, j->rva);
        res->skipped++;
        return;
    }
    /* no "original" for injects: the site must still hold RF4S.exe's own bytes (its file on disk) */
    if (!env->read(env->ctx, j->rva, cur, len) || !env->pristine || !env->pristine(env->ctx, j->rva, exp, len)) {
        ap_logf(env, "Archipelago: inject %s at +%X: the game's original bytes are not known; skipped", j->name, j->rva);
        res->skipped++;
        return;
    }
    if (memcmp(cur, exp, len)) {
        ap_logf(env, "Archipelago: inject %s at +%X: the site is not RF4S.exe's own code (patched by something else); skipped", j->name, j->rva);
        res->skipped++;
        return;
    }
    if (!(cave = env->cave_get(env->ctx, j->code_len))) {
        ap_logf(env, "Archipelago: inject %s: no code memory left; skipped", j->name);
        res->skipped++; res->cave_skips++;
        return;
    }
    memcpy(cave, s->blob + j->code, j->code_len);
    for (i = 0; i < nfx; i++) {   /* this PC's own addresses */
        uint64_t a = env->base + fx[i].rva;
        memcpy(cave + fx[i].at, &a, 8);
    }
    if (env->flush) env->flush(env->ctx, cave, j->code_len);
    ap_build_site(j->reg, j->pad, (uint64_t)(uintptr_t)cave, site);
    if (!(r = ap_add(st))) { env->cave_put(env->ctx, cave); res->skipped++; return; }
    r->kind = 2; r->rva = j->rva; r->len = len; r->cave = cave; r->cave_len = j->code_len; r->sig = ap_inject_sig(s, j);
    memcpy(r->name, j->name, sizeof r->name);
    r->before = (uint8_t *)malloc(len); r->written = (uint8_t *)malloc(len);
    if (!r->before || !r->written || !env->write(env->ctx, j->rva, site, len)) {
        ap_logf(env, "Archipelago: inject %s at +%X could not be written; skipped", j->name, j->rva);
        ap_rec_free(r); st->n--; env->cave_put(env->ctx, cave); res->skipped++;
        return;
    }
    memcpy(r->before, cur, len);
    memcpy(r->written, site, len);
    res->applied++; res->caves++;
}

/* Make this PC's game match session s (NULL = no session): entries of the old state that s no longer
 * has are taken out first, then what s has and this PC has not applied yet goes in. An entry that is
 * still wanted unchanged stays as it is (its cave too). */
/* ------------------------------------------------------------------ the allowlist (security, 2026-10-23)
 * A host's session is code that runs in the guest's game, so a malicious host could use it to run anything
 * (DESIGN.md section 21). A guest applies, without asking, only what an honest Archipelago client can write:
 * ap_allowlist.h, generated from the apworld's own byte builders over every value of its options
 * (tests/data/make_ap_allowlist.py): a patch at a known site with exactly one of its known byte strings; a
 * cave at a known site with the known reg / pad and code whose 8-byte address slots are all the AP item state
 * (+0xE9AC3C); the guest writes its own address there and no host address is used. The chest shuffle is data:
 * 1520 bytes at +0x9EFA60 whose every item word names a real item (id < 0x454), never code. Anything else
 * ("unknown") is applied only when allowUnknown is set (the player said Allow for this session). */
#include "ap_allowlist.h"

static int ap_chest_ok(const ApSession *s, const ApPatch *p)
{
    uint32_t i;
    const uint8_t *b = s->blob + p->bytes;
    if (p->rva != AP_ALLOW_CHEST_RVA || p->len != AP_ALLOW_CHEST_LEN) return 0;
    for (i = 0; i + 1 < AP_ALLOW_CHEST_LEN; i += 2)
        if ((uint32_t)((b[i] | b[i + 1] << 8) & 0x7FF) >= 0x454u) return 0;
    return 1;
}

static int ap_patch_known(const ApSession *s, const ApPatch *p)
{
    size_t i;
    if (p->host_only) return 1;   /* never applied on a guest (ap_apply_patch) */
    if (p->rva < AP_RVA_STORAGEPATH_END && AP_RVA_STORAGEPATH < p->rva + p->len) return 1;   /* the save folder: always refused on a guest */
    if (ap_chest_ok(s, p)) return 1;
    for (i = 0; i < sizeof k_apAllowPatches / sizeof k_apAllowPatches[0]; i++) {
        const ApAllowPatch *a = &k_apAllowPatches[i];
        if (a->rva == p->rva && a->len == p->len && !memcmp(a->bytes, s->blob + p->bytes, p->len)) return 1;
    }
    return 0;
}

/* a known cave: its fixups become the template's slots (the AP item state); the host's address bytes in them are cleared */
static int ap_inject_known(ApSession *s, ApInject *j)
{
    size_t i;
    int k, at, ok;
    uint8_t *c = s->blob + j->code;
    for (i = 0; i < sizeof k_apAllowCaves / sizeof k_apAllowCaves[0]; i++) {
        const ApAllowCave *a = &k_apAllowCaves[i];
        if (a->rva != j->rva || a->reg != j->reg || a->pad != j->pad || a->len != j->code_len) continue;
        for (ok = 1, at = 0; ok && at < (int)a->len; at++) {
            int inSlot = 0;
            for (k = 0; k < a->nslot; k++) if (at >= a->slot[k] && at < a->slot[k] + 8) inSlot = 1;
            if (!inSlot && c[at] != a->code[at]) ok = 0;
        }
        if (!ok) continue;
        j->nfix = a->nslot;
        for (k = 0; k < a->nslot; k++) {
            j->fix[k].at = a->slot[k];
            j->fix[k].rva = AP_ALLOW_DATA_RVA;
            memset(c + a->slot[k], 0, 8);
        }
        return 1;
    }
    return 0;
}

/* Keep in s what the allowlist knows (and, with allowUnknown, the rest too); returns how many entries were
 * unknown. s is the caller's copy (its known caves' fixups are rewritten). */
static int ap_filter(ApSession *s, int allowUnknown, char *firstUnknown, int firstN)
{
    int i, n = 0, unknown = 0;
    if (firstN > 0) firstUnknown[0] = 0;
    for (i = 0; i < s->npatch; i++) {
        int known = ap_patch_known(s, &s->patch[i]);
        if (!known) {
            if (!unknown && firstN > 0) snprintf(firstUnknown, firstN, "patch %s at +%X", s->patch[i].name, s->patch[i].rva);
            unknown++;
        }
        if (known || allowUnknown) s->patch[n++] = s->patch[i];
    }
    s->npatch = n;
    for (n = 0, i = 0; i < s->ninject; i++) {
        int known = ap_inject_known(s, &s->inject[i]);
        if (!known) {
            if (!unknown && firstN > 0) snprintf(firstUnknown, firstN, "cave %s at +%X", s->inject[i].name, s->inject[i].rva);
            unknown++;
        }
        if (known || allowUnknown) s->inject[n++] = s->inject[i];
    }
    s->ninject = n;
    return unknown;
}

static void ap_sync(ApState *st, const ApSession *s, const ApEnv *env, ApResult *res)
{
    int i, k;
    memset(res, 0, sizeof *res);
    for (k = 0; k < st->n; k++) st->rec[k].keep = 0;
    if (s) {
        for (i = 0; i < s->npatch; i++) {
            const ApPatch *p = &s->patch[i];
            if (p->host_only) continue;
            for (k = 0; k < st->n; k++)
                if (st->rec[k].kind == 1 && st->rec[k].rva == p->rva && st->rec[k].len == p->len
                    && !memcmp(st->rec[k].written, s->blob + p->bytes, p->len)) { st->rec[k].keep = 1; break; }
        }
        for (i = 0; i < s->ninject; i++) {
            const ApInject *j = &s->inject[i];
            uint64_t sig = ap_inject_sig(s, j);
            for (k = 0; k < st->n; k++)
                if (st->rec[k].kind == 2 && st->rec[k].rva == j->rva && st->rec[k].sig == sig) { st->rec[k].keep = 1; break; }
        }
    }
    for (k = st->n - 1; k >= 0; k--) {   /* newest first, as the client's PatchSet.revert */
        ApRec *r = &st->rec[k];
        if (r->keep) { res->kept++; continue; }
        if (ap_restore(r, env)) res->restored++;
        ap_rec_free(r);
        memmove(r, r + 1, (size_t)(st->n - k - 1) * sizeof *r);
        st->n--;
    }
    if (!s) return;
    for (i = 0; i < s->npatch; i++) {
        const ApPatch *p = &s->patch[i];
        int have = 0;
        for (k = 0; k < st->n && !have; k++)
            have = st->rec[k].kind == 1 && st->rec[k].rva == p->rva && st->rec[k].len == p->len && !memcmp(st->rec[k].written, s->blob + p->bytes, p->len);
        if (!have) ap_apply_patch(st, s, p, env, res);
    }
    for (i = 0; i < s->ninject; i++) {
        const ApInject *j = &s->inject[i];
        uint64_t sig = ap_inject_sig(s, j);
        int have = 0;
        for (k = 0; k < st->n && !have; k++) have = st->rec[k].kind == 2 && st->rec[k].rva == j->rva && st->rec[k].sig == sig;
        if (!have) ap_apply_inject(st, s, j, env, res);
    }
}

/* counts of what is applied now */
static void ap_counts(const ApState *st, int *patches, int *caves)
{
    int k;
    *patches = *caves = 0;
    for (k = 0; k < st->n; k++) { if (st->rec[k].kind == 1) (*patches)++; else (*caves)++; }
}
