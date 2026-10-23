/* emoteicon_logic.h - the pure part of the emote pictures (pad.cpp, DESIGN.md section 15 "Emotes"): find
 * one frame in an RF4S .texture file, decode it (BC7 or RGBA8) to RGBA, turn it upright and find the
 * square around what is drawn. No game memory and no GL here, so tests/emoteicon_test.c runs it offline.
 *
 * .texture (the RES container the game loads through SpriteResourceRegistry_AcquireSlotForBfres
 * +0x1BE270 and MGTexture_LoadFromPIXL +0x3D2230; offsets are file offsets, the file is not relocated):
 *   +0x00 "RES\0"   +0x24 u32 frame count   +0x28 u64 -> array of u64 PIXL offsets, one per frame
 *   PIXL +0x1C u32 format (0x2001 BC7, 0x0B01 RGBA8; PIXL_FormatToMCTexFormat +0x3D25B0)
 *        +0x24 u32 width   +0x28 u32 height   +0x70 u64 -> mip table, entry 0 = file offset of level 0
 * Level 0 is uploaded as it is (MCTexture_GLUpload +0x2A34F0: BC7 as GL_COMPRESSED_RGBA_BPTC_UNORM, w*h
 * bytes). The sheets are stored turned a quarter clockwise, so a frame is turned back a quarter
 * anticlockwise to stand upright (as the modkit's texture.py shows them).
 *
 * BC7 decoding follows the BPTC format (ARB_texture_compression_bptc / the D3D11 BC7 layout): the mode is
 * the lowest set bit of byte 0, fields are read from bit 0 up, endpoints R,G,B(,A) per endpoint, P bits,
 * then the index bits (an anchor index has one bit less). Decoded on the CPU so it needs no GL extension
 * (BPTC is GL 4.2; macOS's own GL stops at 4.1, so under CrossOver it depends on the translation layer). */
#pragma once
#include <stdint.h>
#include <string.h>

/* ------------------------------------------------------------------ BC7 tables */
/* two subsets: bit i set = pixel i is in subset 1 */
static const uint16_t ei_part2[64] = {
    0xCCCC, 0x8888, 0xEEEE, 0xECC8, 0xC880, 0xFEEC, 0xFEC8, 0xEC80, 0xC800, 0xFFEC, 0xFE80, 0xE800, 0xFFE8, 0xFF00, 0xFFF0, 0xF000,
    0xF710, 0x008E, 0x7100, 0x08CE, 0x008C, 0x7310, 0x3100, 0x8CCE, 0x088C, 0x3110, 0x6666, 0x366C, 0x17E8, 0x0FF0, 0x718E, 0x399C,
    0xAAAA, 0xF0F0, 0x5A5A, 0x33CC, 0x3C3C, 0x55AA, 0x9696, 0xA55A, 0x73CE, 0x13C8, 0x324C, 0x3BDC, 0x6996, 0xC33C, 0x9966, 0x0660,
    0x0272, 0x04E4, 0x4E40, 0x2720, 0xC936, 0x936C, 0x39C6, 0x639C, 0x9336, 0x9CC6, 0x817E, 0xE718, 0xCCF0, 0x0FCC, 0x7744, 0xEE22,
};
/* three subsets: the subset of each pixel */
static const uint8_t ei_part3[64][16] = {
    {0,0,1,1,0,0,1,1,0,2,2,1,2,2,2,2}, {0,0,0,1,0,0,1,1,2,2,1,1,2,2,2,1}, {0,0,0,0,2,0,0,1,2,2,1,1,2,2,1,1}, {0,2,2,2,0,0,2,2,0,0,1,1,0,1,1,1},
    {0,0,0,0,0,0,0,0,1,1,2,2,1,1,2,2}, {0,0,1,1,0,0,1,1,0,0,2,2,0,0,2,2}, {0,0,2,2,0,0,2,2,1,1,1,1,1,1,1,1}, {0,0,1,1,0,0,1,1,2,2,1,1,2,2,1,1},
    {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2}, {0,0,0,0,1,1,1,1,1,1,1,1,2,2,2,2}, {0,0,0,0,1,1,1,1,2,2,2,2,2,2,2,2}, {0,0,1,2,0,0,1,2,0,0,1,2,0,0,1,2},
    {0,1,1,2,0,1,1,2,0,1,1,2,0,1,1,2}, {0,1,2,2,0,1,2,2,0,1,2,2,0,1,2,2}, {0,0,1,1,0,1,1,2,1,1,2,2,1,2,2,2}, {0,0,1,1,2,0,0,1,2,2,0,0,2,2,2,0},
    {0,0,0,1,0,0,1,1,0,1,1,2,1,1,2,2}, {0,1,1,1,0,0,1,1,2,0,0,1,2,2,0,0}, {0,0,0,0,1,1,2,2,1,1,2,2,1,1,2,2}, {0,0,2,2,0,0,2,2,0,0,2,2,1,1,1,1},
    {0,1,1,1,0,1,1,1,0,2,2,2,0,2,2,2}, {0,0,0,1,0,0,0,1,2,2,2,1,2,2,2,1}, {0,0,0,0,0,0,1,1,0,1,2,2,0,1,2,2}, {0,0,0,0,1,1,0,0,2,2,1,0,2,2,1,0},
    {0,1,2,2,0,1,2,2,0,0,1,1,0,0,0,0}, {0,0,1,2,0,0,1,2,1,1,2,2,2,2,2,2}, {0,1,1,0,1,2,2,1,1,2,2,1,0,1,1,0}, {0,0,0,0,0,1,1,0,1,2,2,1,1,2,2,1},
    {0,0,2,2,1,1,0,2,1,1,0,2,0,0,2,2}, {0,1,1,0,0,1,1,0,2,0,0,2,2,2,2,2}, {0,0,1,1,0,1,2,2,0,1,2,2,0,0,1,1}, {0,0,0,0,2,0,0,0,2,2,1,1,2,2,2,1},
    {0,0,0,0,0,0,0,2,1,1,2,2,1,2,2,2}, {0,2,2,2,0,0,2,2,0,0,1,2,0,0,1,1}, {0,0,1,1,0,0,1,2,0,0,2,2,0,2,2,2}, {0,1,2,0,0,1,2,0,0,1,2,0,0,1,2,0},
    {0,0,0,0,1,1,1,1,2,2,2,2,0,0,0,0}, {0,1,2,0,1,2,0,1,2,0,1,2,0,1,2,0}, {0,1,2,0,2,0,1,2,1,2,0,1,0,1,2,0}, {0,0,1,1,2,2,0,0,1,1,2,2,0,0,1,1},
    {0,0,1,1,1,1,2,2,2,2,0,0,0,0,1,1}, {0,1,0,1,0,1,0,1,2,2,2,2,2,2,2,2}, {0,0,0,0,0,0,0,0,2,1,2,1,2,1,2,1}, {0,0,2,2,1,1,2,2,0,0,2,2,1,1,2,2},
    {0,0,2,2,0,0,1,1,0,0,2,2,0,0,1,1}, {0,2,2,0,1,2,2,1,0,2,2,0,1,2,2,1}, {0,1,0,1,2,2,2,2,2,2,2,2,0,1,0,1}, {0,0,0,0,2,1,2,1,2,1,2,1,2,1,2,1},
    {0,1,0,1,0,1,0,1,0,1,0,1,2,2,2,2}, {0,2,2,2,0,1,1,1,0,2,2,2,0,1,1,1}, {0,0,0,2,1,1,1,2,0,0,0,2,1,1,1,2}, {0,0,0,0,2,1,1,2,2,1,1,2,2,1,1,2},
    {0,2,2,2,0,1,1,1,0,1,1,1,0,2,2,2}, {0,0,0,2,1,1,1,2,1,1,1,2,0,0,0,2}, {0,1,1,0,0,1,1,0,0,1,1,0,2,2,2,2}, {0,0,0,0,0,0,0,0,2,1,1,2,2,1,1,2},
    {0,1,1,0,0,1,1,0,2,2,2,2,2,2,2,2}, {0,0,2,2,0,0,1,1,0,0,1,1,0,0,2,2}, {0,0,2,2,1,1,2,2,1,1,2,2,0,0,2,2}, {0,0,0,0,0,0,0,0,0,0,0,0,2,1,1,2},
    {0,0,0,2,0,0,0,1,0,0,0,2,0,0,0,1}, {0,2,2,2,1,2,2,2,0,2,2,2,1,2,2,2}, {0,1,0,1,2,2,2,2,2,2,2,2,2,2,2,2}, {0,1,1,1,2,0,1,1,2,2,0,1,2,2,2,0},
};
/* anchor pixel of subset 1 (two subsets), of subsets 1 and 2 (three subsets); subset 0's is pixel 0 */
static const uint8_t ei_anchor2[64] = {
    15,15,15,15,15,15,15,15, 15,15,15,15,15,15,15,15, 15, 2, 8, 2, 2, 8, 8,15,  2, 8, 2, 2, 8, 8, 2, 2,
    15,15, 6, 8, 2, 8,15,15,  2, 8, 2, 2, 2,15,15, 6,  6, 2, 6, 8,15,15, 2, 2, 15,15,15,15,15, 2, 2,15,
};
static const uint8_t ei_anchor3a[64] = {
     3, 3,15,15, 8, 3,15,15,  8, 8, 6, 6, 6, 5, 3, 3,  3, 3, 8,15, 3, 3, 6,10,  5, 8, 8, 6, 8, 5,15,15,
     8,15, 3, 5, 6,10, 8,15, 15, 3,15, 5,15,15,15,15,  3,15, 5, 5, 5, 8, 5,10,  5,10, 8,13,15,12, 3, 3,
};
static const uint8_t ei_anchor3b[64] = {
    15, 8, 8, 3,15,15, 3, 8, 15,15,15,15,15,15,15, 8, 15, 8,15, 3,15, 8,15, 8,  3,15, 6,10,15,15,10, 8,
    15, 3,15,10,10, 8, 9,10,  6,15, 8,15, 3, 6, 6, 8, 15, 3,15,15,15,15,15,15, 15,15,15,15, 3,15,15, 8,
};
static const uint8_t ei_w2[4] = { 0, 21, 43, 64 };
static const uint8_t ei_w3[8] = { 0, 9, 18, 27, 37, 46, 55, 64 };
static const uint8_t ei_w4[16] = { 0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64 };

static __inline uint32_t ei_bits(const uint8_t *b, int *pos, int n)
{
    uint32_t v = 0;
    int i;
    for (i = 0; i < n; i++, (*pos)++) v |= (uint32_t)((b[*pos >> 3] >> (*pos & 7)) & 1u) << i;
    return v;
}

static __inline const uint8_t *ei_weights(int bits) { return bits == 2 ? ei_w2 : bits == 3 ? ei_w3 : ei_w4; }

/* one 16-byte BC7 block -> 16 RGBA pixels, row by row (a reserved mode decodes to transparent black) */
static __inline void ei_bc7_block(const uint8_t *blk, uint8_t out[64])
{
    /* subsets, partition bits, rotation bits, index-selection bit, colour bits, alpha bits,
     * P bit per endpoint, P bit per subset, index bits, second index bits */
    static const uint8_t M[8][10] = {
        { 3, 4, 0, 0, 4, 0, 1, 0, 3, 0 }, { 2, 6, 0, 0, 6, 0, 0, 1, 3, 0 }, { 3, 6, 0, 0, 5, 0, 0, 0, 2, 0 },
        { 2, 6, 0, 0, 7, 0, 1, 0, 2, 0 }, { 1, 0, 2, 1, 5, 6, 0, 0, 2, 3 }, { 1, 0, 2, 0, 7, 8, 0, 0, 2, 2 },
        { 1, 0, 0, 0, 7, 7, 1, 0, 4, 0 }, { 2, 6, 0, 0, 5, 5, 1, 0, 2, 0 },
    };
    uint8_t ep[6][4], idx1[16], idx2[16];
    int mode = 0, pos, ns, part, rot, isb, cb, ab, ne, e, c, i, cprec, aprec;
    while (mode < 8 && !(blk[0] & (1 << mode))) mode++;
    if (mode == 8) { memset(out, 0, 64); return; }
    pos = mode + 1;
    ns = M[mode][0];
    part = (int)ei_bits(blk, &pos, M[mode][1]);
    rot = (int)ei_bits(blk, &pos, M[mode][2]);
    isb = (int)ei_bits(blk, &pos, M[mode][3]);
    cb = M[mode][4];
    ab = M[mode][5];
    ne = ns * 2;
    for (c = 0; c < 3; c++) for (e = 0; e < ne; e++) ep[e][c] = (uint8_t)ei_bits(blk, &pos, cb);
    for (e = 0; e < ne; e++) ep[e][3] = (uint8_t)(ab ? ei_bits(blk, &pos, ab) : 0);
    cprec = cb;
    aprec = ab;
    if (M[mode][6]) {
        for (e = 0; e < ne; e++) {
            uint32_t p = ei_bits(blk, &pos, 1);
            for (c = 0; c < 4; c++) ep[e][c] = (uint8_t)((ep[e][c] << 1) | p);
        }
    } else if (M[mode][7]) {
        for (e = 0; e < ns; e++) {
            uint32_t p = ei_bits(blk, &pos, 1);
            for (c = 0; c < 4; c++) {
                ep[2 * e][c] = (uint8_t)((ep[2 * e][c] << 1) | p);
                ep[2 * e + 1][c] = (uint8_t)((ep[2 * e + 1][c] << 1) | p);
            }
        }
    }
    if (M[mode][6] || M[mode][7]) { cprec++; if (ab) aprec++; }
    for (e = 0; e < ne; e++) {   /* to 8 bits: the top bits repeated below */
        for (c = 0; c < 3; c++) { int v = ep[e][c] << (8 - cprec); ep[e][c] = (uint8_t)(v | (v >> cprec)); }
        if (ab) { int v = ep[e][3] << (8 - aprec); ep[e][3] = (uint8_t)(v | (v >> aprec)); }
        else ep[e][3] = 255;
    }
    for (i = 0; i < 16; i++) {
        int anchor = i == 0 || (ns == 2 && i == ei_anchor2[part]) || (ns == 3 && (i == ei_anchor3a[part] || i == ei_anchor3b[part]));
        idx1[i] = (uint8_t)ei_bits(blk, &pos, M[mode][8] - anchor);
    }
    for (i = 0; i < 16; i++) idx2[i] = (uint8_t)(M[mode][9] ? ei_bits(blk, &pos, M[mode][9] - (i == 0)) : 0);
    for (i = 0; i < 16; i++) {
        int s = ns == 1 ? 0 : ns == 2 ? (ei_part2[part] >> i) & 1 : ei_part3[part][i];
        const uint8_t *e0 = ep[2 * s], *e1 = ep[2 * s + 1];
        int cw, aw;
        uint8_t *o = out + 4 * i, t;
        if (!M[mode][9]) cw = aw = ei_weights(M[mode][8])[idx1[i]];
        else if (!isb) { cw = ei_weights(M[mode][8])[idx1[i]]; aw = ei_weights(M[mode][9])[idx2[i]]; }
        else { cw = ei_weights(M[mode][9])[idx2[i]]; aw = ei_weights(M[mode][8])[idx1[i]]; }
        for (c = 0; c < 3; c++) o[c] = (uint8_t)(((64 - cw) * e0[c] + cw * e1[c] + 32) >> 6);
        o[3] = (uint8_t)(((64 - aw) * e0[3] + aw * e1[3] + 32) >> 6);
        if (rot) { t = o[3]; o[3] = o[rot - 1]; o[rot - 1] = t; }
    }
}

/* ------------------------------------------------------------------ .texture */
#define EI_FMT_BC7    0x2001
#define EI_FMT_RGBA8  0x0B01
#define EI_MAX_SIDE   1024

typedef struct { uint32_t fmt, w, h; uint64_t off, size; } EiFrame;

static __inline uint32_t ei_u32(const uint8_t *d) { return (uint32_t)d[0] | (uint32_t)d[1] << 8 | (uint32_t)d[2] << 16 | (uint32_t)d[3] << 24; }
static __inline uint64_t ei_u64(const uint8_t *d) { return (uint64_t)ei_u32(d) | (uint64_t)ei_u32(d + 4) << 32; }

static __inline int ei_frame_count(const uint8_t *d, size_t n)
{
    if (!d || n < 0x30 || memcmp(d, "RES\0", 4)) return 0;
    return (int)ei_u32(d + 0x24);
}

/* frame k of a .texture; 0 = not there, a format other than BC7 / RGBA8, a size BC7 cannot have, or the
 * pixels past the end of the file */
static __inline int ei_frame(const uint8_t *d, size_t n, int k, EiFrame *f)
{
    uint64_t arr, px, mip;
    int count = ei_frame_count(d, n);
    if (k < 0 || k >= count || count > 4096) return 0;
    arr = ei_u64(d + 0x28);
    if (arr > n || (n - arr) / 8 <= (uint64_t)k) return 0;
    px = ei_u64(d + arr + 8 * (uint64_t)k);
    if (px > n || n - px < 0x78 || memcmp(d + px, "PIXL", 4)) return 0;
    f->fmt = ei_u32(d + px + 0x1C);
    f->w = ei_u32(d + px + 0x24);
    f->h = ei_u32(d + px + 0x28);
    mip = ei_u64(d + px + 0x70);
    if (!f->w || !f->h || f->w > EI_MAX_SIDE || f->h > EI_MAX_SIDE || mip > n || n - mip < 8) return 0;
    if (f->fmt == EI_FMT_BC7) {
        if ((f->w | f->h) & 3) return 0;
        f->size = (uint64_t)f->w * f->h;
    } else if (f->fmt == EI_FMT_RGBA8) f->size = (uint64_t)f->w * f->h * 4;
    else return 0;
    f->off = ei_u64(d + mip);
    return f->off <= n && n - f->off >= f->size;
}

/* the frame as RGBA rows, turned upright: out is f->h wide and f->w tall (4 * w * h bytes) */
static __inline void ei_decode_upright(const uint8_t *d, const EiFrame *f, uint8_t *out)
{
    uint32_t w = f->w, h = f->h, x, y, bx, by, i;
    const uint8_t *src = d + f->off;
    uint8_t px[64];
    const uint8_t *p;
    for (by = 0; by < (f->fmt == EI_FMT_BC7 ? h / 4 : h); by++)
        for (bx = 0; bx < (f->fmt == EI_FMT_BC7 ? w / 4 : w); bx++) {
            if (f->fmt == EI_FMT_BC7) { ei_bc7_block(src + 16 * ((size_t)by * (w / 4) + bx), px); p = px; }
            else p = src + 4 * ((size_t)by * w + bx);
            for (i = 0; i < (f->fmt == EI_FMT_BC7 ? 16u : 1u); i++) {
                /* stored (x, y) -> upright (y, w - 1 - x): a quarter turn anticlockwise */
                x = f->fmt == EI_FMT_BC7 ? bx * 4 + (i & 3) : bx;
                y = f->fmt == EI_FMT_BC7 ? by * 4 + (i >> 2) : by;
                memcpy(out + 4 * ((size_t)(w - 1 - x) * h + y), p + 4 * i, 4);
            }
        }
}

/* gives each see-through pixel next to a drawn one that one's colour (still see-through), `passes` times,
 * so linear filtering at the edge blends towards the picture's colour instead of a dark fringe */
static __inline void ei_bleed(uint8_t *rgba, int w, int h, int passes)
{
    int x, y, k, dx, dy;
    for (k = 0; k < passes; k++)
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++) {
                uint8_t *p = rgba + 4 * ((size_t)y * w + x);
                int r = 0, g = 0, b = 0, n = 0;
                if (p[3] || (p[0] | p[1] | p[2])) continue;   /* drawn, or filled in an earlier pass */
                for (dy = -1; dy <= 1; dy++)
                    for (dx = -1; dx <= 1; dx++) {
                        const uint8_t *q;
                        if ((!dx && !dy) || x + dx < 0 || y + dy < 0 || x + dx >= w || y + dy >= h) continue;
                        q = rgba + 4 * ((size_t)(y + dy) * w + x + dx);
                        if (q[3] || (q[0] | q[1] | q[2])) { r += q[0]; g += q[1]; b += q[2]; n++; }
                    }
                if (n) { p[0] = (uint8_t)(r / n); p[1] = (uint8_t)(g / n); p[2] = (uint8_t)(b / n); p[3] = 0; }
            }
}

/* the square around the drawn pixels (alpha above 8) of a w x h RGBA image, with a little room: *x0, *y0
 * its top left (may lie outside the image), *side its size; 0 = nothing drawn */
static __inline int ei_content_square(const uint8_t *rgba, int w, int h, float *x0, float *y0, float *side)
{
    int x, y, l = w, t = h, r = -1, b = -1;
    float s;
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++)
            if (rgba[4 * ((size_t)y * w + x) + 3] > 8) {
                if (x < l) l = x;
                if (x > r) r = x;
                if (y < t) t = y;
                if (y > b) b = y;
            }
    if (r < 0) return 0;
    s = (float)((r - l) > (b - t) ? r - l : b - t) + 1.0f;
    s = s * 1.1f + 2.0f;
    if (s < 12.0f) s = 12.0f;
    *side = s;
    *x0 = (float)(l + r + 1) * 0.5f - s * 0.5f;
    *y0 = (float)(t + b + 1) * 0.5f - s * 0.5f;
    return 1;
}
