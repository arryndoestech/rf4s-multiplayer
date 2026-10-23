/* emoteicon_logic.h test (DESIGN.md section 15, "Emotes"): BC7 blocks of every mode against a reference
 * decoder (texture2ddecoder; one 16-byte block of each mode taken from the shipped emo_*.texture sheets),
 * the .texture frame walk, the quarter turn upright, the square around the drawn pixels and the edge bleed.
 * Offline, the whole decode of all 43 frames of the emo_* sheets used was also compared byte for byte.
 * Build + run: cmd //c "C:\abs\path\tests\build_tests.bat" */
#include <stdio.h>
#include <stdlib.h>
#include "emoteicon_logic.h"

static int g_fail;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

static const struct { uint8_t blk[16]; uint8_t rgba[64]; } s_vec[] = {
    { { 0xF7, 0xDF, 0xBF, 0xF9, 0xF7, 0x8E, 0xE6, 0x39, 0xD1, 0x6A, 0x64, 0x3F, 0x36, 0x42, 0x61, 0x4E },
      { 255, 255, 255, 255, 255, 227, 234, 255, 247, 115, 132, 255, 206, 57, 90, 255, 255, 255, 255, 255, 255, 227, 234, 255, 238, 115, 141, 255, 214, 66, 99, 255, 255, 246, 248, 255, 255, 217, 227, 255, 236, 115, 144, 255, 214, 66, 99, 255, 255, 227, 234, 255, 255, 198, 213, 255, 233, 115, 146, 255, 213, 65, 98, 255 } },
    { { 0x36, 0xFF, 0xFF, 0xFF, 0x82, 0x81, 0x39, 0x91, 0x84, 0x4D, 0x83, 0xCC, 0xFD, 0x5B, 0x1F, 0x40 },
      { 255, 10, 70, 255, 255, 10, 70, 255, 255, 12, 71, 255, 255, 17, 72, 255, 255, 24, 73, 255, 255, 22, 73, 255, 255, 26, 74, 255, 255, 26, 74, 255, 255, 69, 84, 255, 255, 69, 84, 255, 255, 64, 81, 255, 255, 58, 78, 255, 255, 98, 98, 255, 255, 98, 98, 255, 255, 98, 98, 255, 255, 92, 95, 255 } },
    { { 0x4C, 0x3E, 0xFF, 0xFF, 0x7F, 0x5D, 0x29, 0x96, 0x92, 0xC2, 0x26, 0x97, 0x42, 0xFF, 0xAF, 0xAC },
      { 255, 214, 165, 255, 255, 214, 165, 255, 247, 201, 154, 255, 231, 173, 132, 255, 255, 198, 148, 255, 255, 198, 148, 255, 255, 198, 148, 255, 255, 198, 148, 255, 255, 176, 120, 255, 255, 176, 120, 255, 255, 176, 120, 255, 255, 176, 120, 255, 255, 148, 85, 255, 255, 148, 87, 255, 255, 148, 87, 255, 255, 148, 87, 255 } },
    { { 0x08, 0xFC, 0xFF, 0xFF, 0x7F, 0xD6, 0x9A, 0xE5, 0xFA, 0x7A, 0xBD, 0x1F, 0xC7, 0x23, 0x8D, 0x0E },
      { 254, 176, 123, 255, 254, 178, 124, 255, 255, 183, 126, 255, 255, 185, 127, 255, 254, 176, 123, 255, 254, 178, 124, 255, 255, 181, 124, 255, 255, 183, 126, 255, 254, 174, 123, 255, 254, 176, 123, 255, 255, 179, 123, 255, 255, 181, 124, 255, 254, 172, 122, 255, 254, 176, 123, 255, 255, 179, 123, 255, 255, 179, 123, 255 } },
    { { 0xF0, 0x34, 0x97, 0x01, 0x00, 0xC4, 0x0C, 0x02, 0xC1, 0xF1, 0xD9, 0xBF, 0xDF, 0xBF, 0x7B, 0xB7 },
      { 165, 41, 59, 0, 182, 34, 59, 0, 206, 24, 65, 0, 206, 24, 65, 0, 182, 34, 59, 0, 206, 24, 65, 0, 206, 24, 65, 0, 200, 26, 54, 0, 206, 24, 65, 0, 206, 24, 65, 0, 200, 26, 54, 0, 194, 29, 48, 0, 206, 24, 65, 0, 200, 26, 54, 0, 194, 29, 48, 0, 194, 29, 48, 0 } },
    { { 0x60, 0x00, 0x80, 0xE4, 0xA1, 0xC1, 0xD8, 0xFE, 0x02, 0x00, 0x04, 0x16, 0x00, 0x00, 0x02, 0x0B },
      { 182, 36, 52, 0, 182, 36, 52, 0, 182, 36, 52, 0, 182, 36, 52, 0, 182, 36, 52, 0, 182, 36, 52, 0, 182, 36, 52, 0, 182, 36, 52, 0, 188, 32, 49, 0, 182, 36, 52, 0, 182, 36, 52, 0, 182, 36, 52, 0, 191, 30, 48, 0, 188, 32, 49, 0, 182, 36, 52, 0, 182, 36, 52, 0 } },
    { { 0x40, 0x32, 0xD9, 0xD1, 0xE8, 0x6C, 0x00, 0x00, 0x7E, 0xCC, 0x73, 0xC7, 0x33, 0x77, 0x30, 0x73 },
      { 200, 27, 56, 0, 200, 27, 56, 0, 200, 26, 55, 0, 200, 26, 55, 0, 200, 28, 57, 0, 200, 27, 56, 0, 200, 27, 56, 0, 200, 26, 55, 0, 200, 28, 57, 0, 200, 28, 57, 0, 200, 27, 56, 0, 200, 27, 56, 0, 200, 28, 58, 0, 200, 28, 57, 0, 200, 28, 57, 0, 200, 27, 56, 0 } },
    { { 0x80, 0xD3, 0x8C, 0x76, 0x8E, 0x42, 0x04, 0x29, 0x65, 0x00, 0x00, 0x00, 0x10, 0x22, 0x8A, 0x2B },
      { 154, 24, 32, 0, 162, 21, 29, 0, 178, 32, 40, 0, 178, 32, 40, 0, 143, 35, 37, 0, 154, 24, 32, 0, 162, 21, 29, 0, 178, 32, 40, 0, 143, 35, 37, 0, 143, 35, 37, 0, 154, 24, 32, 0, 162, 21, 29, 0, 138, 40, 40, 0, 143, 35, 37, 0, 143, 35, 37, 0, 154, 24, 32, 0 } },
};

static void put32(uint8_t *d, uint32_t v) { d[0] = (uint8_t)v; d[1] = (uint8_t)(v >> 8); d[2] = (uint8_t)(v >> 16); d[3] = (uint8_t)(v >> 24); }
static void put64(uint8_t *d, uint64_t v) { put32(d, (uint32_t)v); put32(d + 4, (uint32_t)(v >> 32)); }

int main(void)
{
    uint8_t out[64], file[0x400], img[4 * 4 * 2 * 4];
    int i, k, seen = 0;
    EiFrame f;
    float x0, y0, side;

    /* 1. BC7: one block of each mode */
    for (i = 0; i < (int)(sizeof s_vec / sizeof s_vec[0]); i++) {
        int mode = 0;
        while (mode < 8 && !(s_vec[i].blk[0] & (1 << mode))) mode++;
        seen |= 1 << mode;
        ei_bc7_block(s_vec[i].blk, out);
        CHECK(!memcmp(out, s_vec[i].rgba, 64), "BC7 mode %d block differs", mode);
    }
    CHECK(seen == 0xFF, "every mode tested (0x%X)", seen);
    memset(file, 0, 16);
    ei_bc7_block(file, out);   /* byte 0 = 0: reserved, transparent black */
    for (k = 0; k < 64; k++) if (out[k]) break;
    CHECK(k == 64, "reserved mode");

    /* 2. a .texture with one 2x4 RGBA8 frame (stored sideways): frame walk and the turn */
    memset(file, 0, sizeof file);
    memcpy(file, "RES\0", 4);
    put32(file + 0x24, 1);
    put64(file + 0x28, 0x100);          /* -> PIXL offsets */
    put64(file + 0x100, 0x140);         /* frame 0's PIXL */
    memcpy(file + 0x140, "PIXL", 4);
    put32(file + 0x140 + 0x1C, EI_FMT_RGBA8);
    put32(file + 0x140 + 0x24, 2);      /* stored 2 wide, 4 tall */
    put32(file + 0x140 + 0x28, 4);
    put64(file + 0x140 + 0x70, 0x200);  /* -> mip table */
    put64(file + 0x200, 0x300);         /* level 0 */
    for (k = 0; k < 8; k++) { file[0x300 + 4 * k] = (uint8_t)(10 + k); file[0x300 + 4 * k + 3] = 255; }   /* pixel (x, y) red = 10 + y*2 + x */
    CHECK(ei_frame_count(file, sizeof file) == 1, "count");
    CHECK(ei_frame(file, sizeof file, 0, &f) && f.w == 2 && f.h == 4 && f.off == 0x300 && f.size == 32, "frame 0");
    CHECK(!ei_frame(file, sizeof file, 1, &f), "no frame 1");
    CHECK(!ei_frame(file, 0x310, 0, &f), "pixels past the end");
    ei_frame(file, sizeof file, 0, &f);
    ei_decode_upright(file, &f, img);   /* upright: 4 wide, 2 tall; stored (x, y) -> (y, 1 - x) */
    CHECK(img[0] == 11 && img[4 * 3] == 17 && img[4 * 4] == 10 && img[4 * 7] == 16, "turn: %d %d %d %d", img[0], img[12], img[16], img[28]);
    put32(file + 0x140 + 0x1C, 0x1234);
    CHECK(!ei_frame(file, sizeof file, 0, &f), "unknown format");
    put32(file + 0x140 + 0x1C, EI_FMT_BC7);
    CHECK(!ei_frame(file, sizeof file, 0, &f), "BC7 needs multiples of 4");
    file[0] = 'X';
    CHECK(!ei_frame_count(file, sizeof file), "not RES");

    /* 3. the square around what is drawn, and the bleed */
    {
        static uint8_t big[32 * 32 * 4];
        memset(big, 0, sizeof big);
        for (k = 10; k < 20; k++) { big[4 * (5 * 32 + k) + 3] = 255; big[4 * (5 * 32 + k)] = 200; }   /* a line x 10..19 at y 5 */
        CHECK(ei_content_square(big, 32, 32, &x0, &y0, &side), "square");
        CHECK(side > 10.9f && side < 13.1f && x0 + side * 0.5f == 15.0f && y0 + side * 0.5f == 5.5f, "square %.2f %.2f %.2f", x0, y0, side);
        ei_bleed(big, 32, 32, 1);
        CHECK(big[4 * (4 * 32 + 12)] == 200 && big[4 * (4 * 32 + 12) + 3] == 0, "bleed colours the neighbour, keeps it see-through");
        memset(big, 0, sizeof big);
        CHECK(!ei_content_square(big, 32, 32, &x0, &y0, &side), "nothing drawn");
    }

    if (g_fail) { printf("emoteicon_test: %d FAILED\n", g_fail); return 1; }
    printf("emoteicon_test: all passed\n");
    return 0;
}
