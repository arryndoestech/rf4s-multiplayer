/* mapreveal_logic.h - mapreveal: the rules of the shared map reveal (DESIGN.md section 5, "Map reveal"),
 * kept free of game access so tests/mapreveal_test.c can run them offline.
 *
 * The game's only exploration record is the minimap visited bitfield g_minimapRevealed (+0xE956B0,
 * 1440 bytes, saved at slot file +0x18904 by rf3BackupSaveDataBuild +0x7DFCA, read back by
 * rf3BackupLoadDataApply +0x7FB7A, zeroed by Game_NewGame_InitWorldData +0x88D3F):
 *   bit m (0..871)      map m was entered (Minimap_BuildForMap +0x13B3F0 sets it at +0x13B505)
 *   bit 872 + s         sheet s needs no fog: set by Minimap_BuildForMap at +0x13BF10 when it builds sheet s
 *                       and finds no unvisited map of it, and at +0x13BFFB when the map entered has no
 *                       rectangle (a town or an interior); tested at +0x13BEC8 and by
 *                       Minimap_BindRegionForMap (+0x13C480, base at +0x13C568): the sheet is drawn whole
 * Map bits are set at +0x13B505 on every map build unless minimap work +80 has 0x200.
 * bit n = dword n >> 5, bit n & 31 (= byte n >> 3, bit n & 7 on little-endian). The sheet of map m is
 * record m +0 of the minimap position table (rf3MapMiniPos, 52-byte records, minimap work +56); +12/+16
 * are the room's rectangle x/y and +20/+24 its width/height on the sheet (0 = a map without fog, a town
 * or an interior). Maps 442..453 (the maze floors) are drawn from g_currentBossState instead. */
#pragma once
#include <stdint.h>
#include <string.h>

#define MR_BYTES       1440   /* the bitfield */
#define MR_MAPS        872    /* map bits 0..871 (Minimap_BuildForMap's loop counts, mov edi, 368h at +0x13BEA8) */
#define MR_SHEET_BIT0  872    /* sheet-complete bits start here */
#define MR_REC_INTS    13     /* a minimap position record: 13 x s32 */
#define MR_MAZE_FIRST  442
#define MR_MAZE_LAST   453

static int mr_bit(const uint8_t *b, int n) { return (b[n >> 3] >> (n & 7)) & 1; }
static int mr_is_maze(int m) { return m >= MR_MAZE_FIRST && m <= MR_MAZE_LAST; }

/* The union of a kept copy and live memory: every bit set in keep and clear in live is set in live.
 * Returns the number of bits added. (The bitfield only ever gains bits while a world runs, so the
 * union never undoes anything the game did.) */
static int mr_union_into(uint8_t *live, const uint8_t *keep, int nbytes)
{
    int i, k, added = 0;
    for (i = 0; i < nbytes; i++) {
        uint8_t nb = (uint8_t)(keep[i] & ~live[i]);
        if (!nb) continue;
        for (k = 0; k < 8; k++) added += (nb >> k) & 1;
        live[i] |= nb;
    }
    return added;
}

/* Bits that are new in cur since prev (set by another player through the sync while this PC stayed on
 * one map), as the redraws this PC's minimap needs:
 *   - out[] = maps m on the sheet of `room` with a rectangle, m != room, not a maze floor (up to max);
 *   - *whole = 1 when the sheet-complete bit of room's sheet is new (draw the whole sheet once).
 * prev takes every bit handled (and every bit that went clear); a map that did not fit in out[] stays
 * new, for the next call. recs = the position table (nmaps records of MR_REC_INTS), room = the map this
 * PC's minimap shows. Returns the number of maps written to out[]. */
static int mr_scan(uint8_t *prev, const uint8_t *cur, int nbytes, const int32_t *recs, int nmaps, int room,
                   uint16_t *out, int max, int *whole)
{
    int i, k, n = 0, sheet = -1;
    *whole = 0;
    if (recs && room >= 0 && room < nmaps && !mr_is_maze(room)) sheet = recs[room * MR_REC_INTS];
    for (i = 0; i < nbytes; i++) {
        uint8_t nb = (uint8_t)(cur[i] & ~prev[i]);
        prev[i] &= cur[i];                       /* cleared bits (a new game) are simply taken */
        for (k = 0; nb && k < 8; k++) {
            int bit = i * 8 + k;
            if (!((nb >> k) & 1)) continue;
            if (sheet >= 0 && bit < nmaps && bit < MR_MAPS) {
                const int32_t *r = recs + bit * MR_REC_INTS;
                if (bit != room && !mr_is_maze(bit) && r[0] == sheet && r[5] && r[6]) {
                    if (n >= max) continue;      /* stays new in prev: next call */
                    out[n++] = (uint16_t)bit;
                }
            } else if (sheet >= 0 && bit == MR_SHEET_BIT0 + sheet) {
                *whole = 1;
            }
            prev[i] |= (uint8_t)(1u << k);
        }
    }
    if (*whole) n = 0;                           /* the whole sheet covers every room of it */
    return n;
}

/* The maps of `sheet` that have a rectangle (no maze floor), up to max: a finished sheet drawn room by
 * room (mapreveal.c says why not through the game's whole-sheet branch). Returns how many. */
#define MR_SHEET_MAPS_MAX 64
static int mr_sheet_maps(const int32_t *recs, int nmaps, int sheet, uint16_t *out, int max)
{
    int m, n = 0;
    if (!recs || sheet < 0) return 0;
    for (m = 0; m < nmaps && m < MR_MAPS && n < max; m++) {
        const int32_t *r = recs + m * MR_REC_INTS;
        if (!mr_is_maze(m) && r[0] == sheet && r[5] && r[6]) out[n++] = (uint16_t)m;
    }
    return n;
}
