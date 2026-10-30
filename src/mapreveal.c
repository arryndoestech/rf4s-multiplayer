/* mapreveal.c - mapreveal: shared map reveal; see mapreveal.h and DESIGN.md section 5 ("Map reveal").
 * The rules are mapreveal_logic.h (offline-tested); this file reads the game's bitfield and minimap and
 * calls the game's own room redraw. */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <string.h>
#include "rf4s.h"
#include "patch.h"
#include "fault.h"
#include "options.h"
#include "state_sync.h"
#include "mapreveal.h"
#include "mapreveal_logic.h"

void mp_log(const char *fmt, ...);
int  mp_world_ready(void);

/* the minimap visited bitfield (region "minimap_revealed"; mapreveal_logic.h has its layout) */
#define MR_RVA_g_minimapRevealed          0xE956B0
/* g_minimapTask (Task_t*, created with the world, NULLed by its destroy MiniMap_Render +0x13C630); work at
 * task +0xB0 (TASK_WORK_BUFFER) */
#define MR_RVA_g_minimapTask              0xE95C50
/* Minimap_BindRegionForMap(u16 map) +0x13C480: the game's redraw of one room. Minimap_BuildForMap
 * (+0x13B3F0) calls it at +0x13B7ED when a map of the sheet already built is entered: with the sheet's
 * complete bit (872 + sheet) set it draws the whole sheet and clears work +80 0x80, else it copies the
 * map's rectangle (record +12..+24) out of the sheet picture (work +16) into the minimap texture
 * (sub +0x13B2E0 -> Image_BlitRectAndUploadTexture) and binds the texture again. It does nothing unless
 * work +80 has 0x1 (built) and 0x80 (fog drawn) and not 0x200, and reads the sprite at work +576. */
#define MR_RVA_Minimap_BindRegionForMap   0x13C480
#define MMW_SHEET_FILE   8     /* u32: the archive of the sheet on display (set by Minimap_BuildForMap) */
#define MMW_POS_TABLE    56    /* -> the position table, MR_REC_INTS x s32 per map (rf3MapMiniPos) */
#define MMW_FLAGS        80    /* u32: 0x1 built, 0x80 fog drawn, 0x200 no fog work */
#define MMF_BUILT        0x1u
#define MMF_FOG          0x80u
#define MMF_NOFOG        0x200u
#define MR_PER_TICK      8     /* redraws per tick at most */
#define MR_EVERY         10    /* frames between checks */

typedef void (__fastcall *BindRegionFn)(uint16_t map);

/* push rbx; sub rsp, 30h; mov rbx, cs:g_minimapTask (rel32 to +0xE95C50) */
static const uint8_t s_bindHead[13] = { 0x40,0x53,0x48,0x83,0xEC,0x30,0x48,0x8B,0x1D,0xC3,0x97,0xD5,0x00 };

static int s_ok;                  /* the redraw function is as expected */
static int s_region = -1;         /* "minimap_revealed" */
static int s_shared = 1;          /* the option as last applied */
/* live redraw */
static int s_have;                /* s_prev is a baseline of this minimap */
static uint8_t s_prev[MR_BYTES];
static uint8_t *s_work;
static uint32_t s_sheetFile;
static int s_room = -1;
static uint32_t s_frame, s_drawn;
/* the union when the option comes back on (a guest) */
static int s_keepOn;
static uint8_t s_keep[MR_BYTES];

static uint8_t *bits(void) { return (uint8_t *)RF4(MR_RVA_g_minimapRevealed); }

void mapreveal_install(void)
{
    s_ok = !memcmp(RF4(MR_RVA_Minimap_BindRegionForMap), s_bindHead, sizeof s_bindHead);
    s_region = ss_region_index("minimap_revealed");
    if (!s_ok) mp_log("mapreveal: Minimap_BindRegionForMap not as expected; rooms the others explore show at your next map entry");
    if (s_region < 0) mp_log("mapreveal: no minimap_revealed region; the option does nothing");
}

void mapreveal_set_shared(int on, int was)
{
    on = on != 0;
    s_shared = on;
    if (s_region >= 0) ss_set_region_enabled(s_region, on);
    if (on && was == 0 && !mp_is_host() && mp_world_ready()) {
        /* the host follows with a full snapshot (apply_options' resync), which sets this PC's bitfield to
         * the host's: what this player explored meanwhile is put back after it and sent (the union) */
        memcpy(s_keep, bits(), MR_BYTES);
        s_keepOn = 1;
        mp_log("mapreveal: shared map reveal on again: your explored maps join the host's after its snapshot");
    }
    if (!on) s_keepOn = 0;
    if (was >= 0) mp_log("mapreveal: map reveal %s", on ? "shared" : "per player");
}

void mapreveal_on_full_applied(void)
{
    int n;
    if (!s_keepOn || !s_shared || !mp_world_ready()) return;
    /* kept for the whole world: a full that comes later (a night held one back, a resync) gets the same
     * union; every bit kept was this world's (mapreveal_reset drops the copy when the world goes) */
    n = mr_union_into(bits(), s_keep, MR_BYTES);
    if (n) mp_log("mapreveal: %d explored map bit(s) of yours put back over the host's snapshot", n);
}

void mapreveal_reset(void)
{
    s_have = 0;
    s_keepOn = 0;
    s_work = NULL;
    s_room = -1;
}

static void baseline(uint8_t *work, uint32_t sheetFile, int room)
{
    memcpy(s_prev, bits(), MR_BYTES);
    s_have = 1;
    s_work = work;
    s_sheetFile = sheetFile;
    s_room = room;
}

void mapreveal_tick(void)
{
    uint8_t *task, *work;
    uint32_t gsf, flags, sheetFile;
    const int32_t *recs;
    uint16_t maps[MR_SHEET_MAPS_MAX];
    int room, n, whole, i, sheet, complete;
    if (++s_frame % MR_EVERY) return;
    if (!s_ok || !s_shared || !mp_world_ready()) { s_have = 0; return; }
    gsf = RF4V(uint32_t, RVA_g_globalGameStateFlags);
    task = RF4V(uint8_t *, MR_RVA_g_minimapTask);
    work = task ? *(uint8_t **)(task + TASK_WORK_BUFFER) : NULL;
    if ((gsf & GSF_TITLE_MODE) || !work) { s_have = 0; return; }
    if (gsf & (GSF_FADE | GSF_ARRIVING)) return;            /* a map is going or coming: it draws itself */
    room = (int)RF4V(uint16_t, RVA_g_currentRoomId);
    sheetFile = *(uint32_t *)(work + MMW_SHEET_FILE);
    flags = *(uint32_t *)(work + MMW_FLAGS);
    recs = *(const int32_t **)(work + MMW_POS_TABLE);
    /* a new map, sheet or minimap was built with every visited room already (Minimap_BuildForMap);
     * no fog on display (a town, a finished sheet, the maze, not built): nothing to add */
    if (!s_have || work != s_work || sheetFile != s_sheetFile || room != s_room || !recs
        || (flags & (MMF_BUILT | MMF_FOG | MMF_NOFOG)) != (MMF_BUILT | MMF_FOG) || mp_local_scene(0)) {
        baseline(work, sheetFile, room);
        return;
    }
    n = mr_scan(s_prev, bits(), MR_BYTES, recs, MR_MAPS, room, maps, MR_PER_TICK, &whole);
    if (!n && !whole) return;
    /* never the redraw's whole-sheet branch (taken while the sheet-complete bit 872 + sheet is set): it
     * copies a full 512 x 512 x 4 picture out of the sheet buffer (work +16), whose readable bytes end 0x50
     * short of that (the committed heap region ends at work +16 + 0xFFFB0), so it read past the end at
     * RF4S.exe+1C5F20 (Image_BlitRectAndUploadTexture) when another player finished a sheet (2026-10-30,
     * map 272). The game never reaches it: a finished sheet is built without fog (work +80 0x80 clear). So
     * the bit is clear for the call and each room's rectangle is copied; a finished sheet = all its rooms. */
    sheet = room >= 0 && room < MR_MAPS && !mr_is_maze(room) ? recs[room * MR_REC_INTS] : -1;
    if (whole) n = mr_sheet_maps(recs, MR_MAPS, sheet, maps, MR_SHEET_MAPS_MAX);
    {
        uint8_t *b = bits(), mask = 0, *cb = NULL;
        if (sheet >= 0 && MR_SHEET_BIT0 + sheet < MR_BYTES * 8) {
            cb = b + ((MR_SHEET_BIT0 + sheet) >> 3);
            mask = (uint8_t)(1u << ((MR_SHEET_BIT0 + sheet) & 7));
        }
        complete = cb && (*cb & mask);
        __try {
            if (complete) *cb &= (uint8_t)~mask;
            for (i = 0; i < n; i++) ((BindRegionFn)RF4(MR_RVA_Minimap_BindRegionForMap))(maps[i]);
            if (complete) *cb |= mask;
        } __except (mp_fault_filter(GetExceptionInformation(), "mapreveal", "the live minimap reveal",
                                    "rooms the others explore show at your next map entry")) {
            if (complete) *cb |= mask;
            s_ok = 0;
            return;
        }
    }
    if (s_drawn < 20 || (s_drawn + n) / 50 != s_drawn / 50)
        mp_log("mapreveal: %s drawn on this minimap (room %d)", whole ? "the whole sheet another player finished" : "room(s) another player explored", room);
    s_drawn += whole ? 1 : (uint32_t)n;
}
