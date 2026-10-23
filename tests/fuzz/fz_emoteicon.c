/* fz_emoteicon - emoteicon_logic.h: the .texture frame walk (ei_frame_count, ei_frame), the BC7 / RGBA8
 * decode turned upright (ei_decode_upright, ei_bc7_block), the edge bleed and the content square, as
 * pad.cpp runs them on the game's emo_*.texture sheets. Seeds: the files emoteicon_test.c builds (an RGBA8
 * frame, a BC7 frame) and the eight BC7 mode blocks. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fuzz.h"
#include "../../src/emoteicon_logic.h"

static void put32(uint8_t *d, uint32_t v) { d[0] = (uint8_t)v; d[1] = (uint8_t)(v >> 8); d[2] = (uint8_t)(v >> 16); d[3] = (uint8_t)(v >> 24); }
static void put64(uint8_t *d, uint64_t v) { put32(d, (uint32_t)v); put32(d + 4, (uint32_t)(v >> 32)); }

static const uint8_t k_blocks[8][16] = {
    { 0xF7, 0xDF, 0xBF, 0xF9, 0xF7, 0x8E, 0xE6, 0x39, 0xD1, 0x6A, 0x64, 0x3F, 0x36, 0x42, 0x61, 0x4E },
    { 0x36, 0xFF, 0xFF, 0xFF, 0x82, 0x81, 0x39, 0x91, 0x84, 0x4D, 0x83, 0xCC, 0xFD, 0x5B, 0x1F, 0x40 },
    { 0x4C, 0x3E, 0xFF, 0xFF, 0x7F, 0x5D, 0x29, 0x96, 0x92, 0xC2, 0x26, 0x97, 0x42, 0xFF, 0xAF, 0xAC },
    { 0x08, 0xFC, 0xFF, 0xFF, 0x7F, 0xD6, 0x9A, 0xE5, 0xFA, 0x7A, 0xBD, 0x1F, 0xC7, 0x23, 0x8D, 0x0E },
    { 0xF0, 0x34, 0x97, 0x01, 0x00, 0xC4, 0x0C, 0x02, 0xC1, 0xF1, 0xD9, 0xBF, 0xDF, 0xBF, 0x7B, 0xB7 },
    { 0x60, 0x00, 0x80, 0xE4, 0xA1, 0xC1, 0xD8, 0xFE, 0x02, 0x00, 0x04, 0x16, 0x00, 0x00, 0x02, 0x0B },
    { 0x40, 0x32, 0xD9, 0xD1, 0xE8, 0x6C, 0x00, 0x00, 0x7E, 0xCC, 0x73, 0xC7, 0x33, 0x77, 0x30, 0x73 },
    { 0x80, 0xD3, 0x8C, 0x76, 0x8E, 0x42, 0x04, 0x29, 0x65, 0x00, 0x00, 0x00, 0x10, 0x22, 0x8A, 0x2B },
};

const char *fuzz_name(void) { return "emoteicon"; }

/* a .texture: frame 0 RGBA8 w x h, frame 1 BC7 8 x 4 (two of the mode blocks) */
static void build(uint8_t *file, size_t n, int w, int h)
{
    int k;
    memset(file, 0, n);
    memcpy(file, "RES\0", 4);
    put32(file + 0x24, 2);
    put64(file + 0x28, 0x100);
    put64(file + 0x100, 0x140);
    put64(file + 0x108, 0x1C0);
    memcpy(file + 0x140, "PIXL", 4);
    put32(file + 0x140 + 0x1C, EI_FMT_RGBA8);
    put32(file + 0x140 + 0x24, (uint32_t)w);
    put32(file + 0x140 + 0x28, (uint32_t)h);
    put64(file + 0x140 + 0x70, 0x240);
    memcpy(file + 0x1C0, "PIXL", 4);
    put32(file + 0x1C0 + 0x1C, EI_FMT_BC7);
    put32(file + 0x1C0 + 0x24, 8);
    put32(file + 0x1C0 + 0x28, 4);
    put64(file + 0x1C0 + 0x70, 0x248);
    put64(file + 0x240, 0x300);
    put64(file + 0x248, 0x280);
    memcpy(file + 0x280, k_blocks[0], 16);
    memcpy(file + 0x290, k_blocks[4], 16);
    for (k = 0; k < w * h; k++) { file[0x300 + 4 * k] = (uint8_t)(10 + k); file[0x300 + 4 * k + 3] = (uint8_t)(k & 1 ? 255 : 0); }
}

void fuzz_init(void)
{
    static uint8_t file[0x400];
    build(file, sizeof file, 2, 4);
    fuzz_seed(file, sizeof file);
    build(file, sizeof file, 8, 8);
    fuzz_seed(file, sizeof file);
    fuzz_token("RES\0", 4);
    fuzz_token("PIXL", 4);
    fuzz_token("\x01\x20\x00\x00", 4);
    fuzz_token("\x01\x0B\x00\x00", 4);
    fuzz_token("\x00\x04\x00\x00", 4);
    fuzz_set_max(8192);
}

void fuzz_one(const uint8_t *data, size_t n)
{
    int count = ei_frame_count(data, n), k;
    uint8_t px[64];
    for (k = -1; k < (count < 4 ? count : 4) + 1; k++) {
        EiFrame f;
        uint8_t *rgba;
        float x0, y0, side;
        memset(&f, 0, sizeof f);
        if (!ei_frame(data, n, k, &f)) continue;
        if (f.off > n || f.size > n - f.off || !f.w || !f.h || f.w > EI_MAX_SIDE || f.h > EI_MAX_SIDE) fuzz_fail("frame %d accepted out of bounds", k);
        rgba = (uint8_t *)malloc((size_t)4 * f.w * f.h);
        if (!rgba) continue;
        ei_decode_upright(data, &f, rgba);
        ei_bleed(rgba, (int)f.h, (int)f.w, 2);
        ei_content_square(rgba, (int)f.h, (int)f.w, &x0, &y0, &side);
        free(rgba);
    }
    /* the input's bytes as BC7 blocks */
    for (k = 0; k + 16 <= (int)n && k < 16 * 32; k += 16) ei_bc7_block(data + k, px);
}
