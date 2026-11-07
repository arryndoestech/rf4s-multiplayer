/* Quality-of-life patches for RF4S.exe. None of them changes the simulation, so they are safe in a
 * lockstep session and are applied in every mode. Each has an ini switch in [fixes]. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include "rf4s.h"
#include "patch.h"
#include "fault.h"

/* ------------------------------------------------------------------ frame limiter
 * MageApplication_RenderScreen waits out each 16 ms frame by calling _Thrd_yield in a tight loop
 * (RF4S.exe+0x1A794..+0x1A7EA). Under x64 emulation that spin burns about half of every frame.
 * The call [__imp__Thrd_yield] at +0x1A7C0 is redirected to a cave:
 *     remaining = g_lastFrameTime + 0.016 - now      (xmm6 = 0.016, xmm2 = now, set by the loop)
 *     if remaining > threshold: SDL_Delay(1)  else: _Thrd_yield()
 * The loop re-reads the clock after every call, so the 16 ms cap is unchanged; only the wait is
 * cheaper (measured 77% -> 26-32% of a core at 61 fps with the same frame times). */

static const uint8_t k_limiterLoop[] = {     /* +0x1A794, checked before patching */
    0xe8,0x97,0xa1,0x23,0x00,0x48,0x8b,0xc8,0x33,0xd2,0xe8,0xad,0xa8,0x23,0x00,0x0f,0x28,0xd0,
    0xf2,0x0f,0x10,0x0d,0xa2,0x4d,0xdd,0x00,0xf2,0x0f,0x10,0x35,0x9a,0xd9,0x4c,0x00,0xf2,0x0f,
    0x58,0xce,0x66,0x0f,0x2f,0xc8,0x72,0x2a,0xff,0x15,0x8a,0x89,0x42,0x00,0xe8,0x65,0xa1,0x23,
    0x00,0x48,0x8b,0xc8,0x33,0xd2,0xe8,0x7b,0xa8,0x23,0x00,0x0f,0x28,0xd0,0xf2,0x0f,0x10,0x05,
    0x70,0x4d,0xdd,0x00,0xf2,0x0f,0x58,0xc6,0x66,0x0f,0x2f,0xc2,0x73,0xd6,0xf2,0x0f,0x11,0x15,
    0x5e,0x4d,0xdd,0x00 };

static void emit_rip(uint8_t *cave, int *len, const uint8_t *op, int oplen, uint8_t *target)
{
    memcpy(cave + *len, op, oplen);
    *len += oplen;
    *(int32_t *)(cave + *len) = (int32_t)(target - (cave + *len + 4));
    *len += 4;
}

static void frame_limiter(double thresholdMs)
{
    uint8_t *cave, *site = g_base + RVA_LimiterYieldCall;
    int n = 0, jbe, jmp;
    DWORD old;
    static const uint8_t inc_q[] = { 0x48, 0xFF, 0x05 }, movsd[] = { 0xF2, 0x0F, 0x10, 0x05 },
                         comisd[] = { 0x66, 0x0F, 0x2F, 0x05 }, call_rel[] = { 0xE8 },
                         call_ind[] = { 0xFF, 0x15 };

    if (memcmp(g_base + RVA_LimiterLoop, k_limiterLoop, sizeof k_limiterLoop)) {
        mp_log("frame limiter: loop bytes differ (already patched by the launcher, or another build); skipped");
        return;
    }
    if (!(cave = exec_alloc(0x90))) { mp_log("frame limiter: no cave memory"); return; }
    emit_rip(cave, &n, inc_q, 3, cave + 0x88);                            /* inc qword [calls] */
    memcpy(cave + n, "\x48\x83\xEC\x28", 4); n += 4;                      /* sub rsp,28h */
    emit_rip(cave, &n, movsd, 4, g_base + RVA_g_lastFrameTime);           /* movsd xmm0,[last] */
    memcpy(cave + n, "\xF2\x0F\x58\xC6\xF2\x0F\x5C\xC2", 8); n += 8;      /* +xmm6 (0.016) -xmm2 (now) */
    emit_rip(cave, &n, comisd, 4, cave + 0x80);                           /* comisd xmm0,[threshold] */
    jbe = n; cave[n++] = 0x76; cave[n++] = 0;                             /* jbe yield */
    memcpy(cave + n, "\xB9\x01\x00\x00\x00", 5); n += 5;                  /* mov ecx,1 */
    emit_rip(cave, &n, call_rel, 1, g_base + RVA_SDL_Delay_thunk);        /* call SDL_Delay */
    jmp = n; cave[n++] = 0xEB; cave[n++] = 0;                             /* jmp done */
    cave[jbe + 1] = (uint8_t)(n - (jbe + 2));
    emit_rip(cave, &n, call_ind, 2, g_base + RVA_imp_Thrd_yield);         /* yield: call [_Thrd_yield] */
    cave[jmp + 1] = (uint8_t)(n - (jmp + 2));
    memcpy(cave + n, "\x48\x83\xC4\x28\xC3", 5); n += 5;                  /* done: add rsp,28h; ret */
    *(double *)(cave + 0x80) = thresholdMs / 1000.0;
    *(uint64_t *)(cave + 0x88) = 0;

    VirtualProtect(site, 6, PAGE_EXECUTE_READWRITE, &old);
    site[0] = 0xE8;                                                        /* call cave; nop */
    *(int32_t *)(site + 1) = (int32_t)(cave - (site + 5));
    site[5] = 0x90;
    VirtualProtect(site, 6, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 6);
    mp_code_mark(RVA_LimiterYieldCall, 6);   /* the mod's own site (apsession.c never patches over it) */
    mp_log("frame limiter on (sleep until %.1f ms before each frame); call counter at %p",
           thresholdMs, (void *)(cave + 0x88));
}

/* ------------------------------------------------------------------ Return to Title crash
 * Retail bug (docs/43 section 10): the save menu's Return to Title callback installs its fade tick on
 * the dialog task, so rf3MenuSaveLoad_TickReturnToTitleFade passes the dialog's work buffer to
 * SaveLoadMenu_RefreshTitleLabelFont, which reads it as the menu's and sometimes dereferences a wild
 * pointer during the fade. That call is the tick's only use of its argument; NOP it (5 bytes). */
static void return_to_title_fix(void)
{
    static const uint8_t call[] = { 0xE8, 0xB7, 0xD4, 0xFF, 0xFF }, nop5[] = { 0x90, 0x90, 0x90, 0x90, 0x90 };
    if (!memcmp(g_base + RVA_ReturnToTitleLabelCall, nop5, 5)) {   /* the Archipelago client applies the same fix */
        mp_log("Return to Title crash fix: already applied (the same five NOPs, e.g. by the Archipelago client)");
        return;
    }
    patch_bytes(RVA_ReturnToTitleLabelCall, call, nop5, 5, "Return to Title crash fix");
}

/* ------------------------------------------------------------------ maze minimap
 * Retail PC bug: World of Fields and the Sharance Maze (maps 442..453) show an empty minimap.
 * Minimap_BuildForMap (+0x13B3F0) gives those maps the blank sheet mini_map_99_dummy (archive 12272, or
 * 12273 dummy2 on the next floor) and calls rf4TextureEdit_CopyTextureEtc1A4_4x4 (+0x13C040) to paint the
 * floor's rooms onto it. On PC that function is a stub: it loads the 16 room tiles mini_map_rnd_* (archives
 * 12287..12302, table +0x4E4CC0), walks the 14 x 10 cell grid (g_currentBossState +0, one byte per cell,
 * high nibble = open sides 0x10 up / 0x20 down / 0x40 left / 0x80 right) and works out each tile's place
 * (x 32 + 32 col, y 96 + 32 row, 32 x 32), then only logs "WARNING: %s not implemented". The minimap then
 * copies the still-blank sheet into its own buffer (work +16) and reveals the room you are in out of it.
 *
 * Fix: the maze branch's reveal call (+0x13BE73, call +0x13B2E0 with rdx = work +16) runs once per new floor,
 * right after that copy; the hook paints the tiles into work +16 first. The shared archive copy of the blank
 * sheet is never written (69 ordinary maps use mini_map_99_dummy too). Rooms entered later on the same floor
 * are revealed from work +16 by Minimap_BindRegionForMap (+0x13C480), so they show their tiles too.
 *
 * Pixel layout: every .texture here is RGBA8 with its pixels at +0x5C0, stored rotated: the blit
 * Image_BlitRectAndUploadTexture (+0x1C5DF0) puts picture pixel (x, y) at stored row x, column 511 - y of
 * the 512-wide sheet. A 32 x 32 tile stored the same way therefore lands as a plain block: tile row r ->
 * sheet row X + r, columns 480 - Y .. 511 - Y. Every cell of the grid is written (empty cells zeroed, as
 * the blank sheet is), so nothing of an earlier floor stays. */

#define MZ_SITE_RevealCall        0x13BE73   /* E8 call Minimap_RevealRect in Minimap_BuildForMap's maze branch */
#define MZ_RVA_Minimap_RevealRect 0x13B2E0   /* (texture image, src pixels, x, y, w, h) in half-scale px */
#define MZ_RVA_nsFileArchive_Load 0x241A50   /* (index, 0x40, 0, 0) -> data, refcounted */
#define MZ_RVA_nsFileArchive_Release 0x241B80   /* (index, 0) */
#define MZ_RVA_nsFileArchiveIndexGetFileSize 0x241E40   /* (index) -> bytes */
#define MZ_RVA_g_currentBossState 0xE95CF0   /* -> the maze's "dung" work, NULL elsewhere; +0 = the 14 x 10 grid */
#define MZ_RVA_g_minimapTask      0xE95C50   /* Task_t*; work at task +0xB0 (TASK_WORK_BUFFER) */
#define MZ_MMW_SHEET_FILE  8                 /* minimap work: u32 archive of the sheet on display */
#define MZ_MMW_SHEET_COPY  16                /* minimap work: -> the sheet's pixels, copied (the reveal source) */
#define MZ_ARC_TILE0       12287             /* mini_map_rnd_00; +1..+15 = rnd_10 .. rnd_40 */
#define MZ_TILE_FILE_SIZE  5696              /* 32 x 32 RGBA8 .texture */
#define MZ_SHEET_FILE_SIZE 1050176           /* 512 x 512 RGBA8 .texture */
#define MZ_PIXELS          0x5C0
#define MZ_COLS            14
#define MZ_ROWS            10

typedef void  (__fastcall *MzRevealFn)(void *image, uint8_t *src, float x, float y, float w, float h);
typedef void *(__fastcall *MzLoadFn)(int index, int flags, int64_t a3, int64_t a4);
typedef void  (__fastcall *MzReleaseFn)(int index, int a2);
typedef int   (__fastcall *MzSizeFn)(int index);

/* open sides (0x10 up = bit 0, 0x20 down = bit 1, 0x40 left = bit 2, 0x80 right = bit 3) -> tile, as the
 * stub's switch picks them (0 = no tile): rnd_1x one opening, rnd_2x two, rnd_3x three, rnd_40 all four */
static const uint8_t k_mzTileForSides[16] = { 0, 1, 3, 6, 4, 7, 10, 14, 2, 5, 8, 11, 9, 12, 13, 15 };

static int s_mzOn;          /* the hook is in and has not faulted */
static uint32_t s_mzFloors; /* floors painted (log) */

static void maze_paint(uint8_t *copy)
{
    const uint8_t *grid = RF4V(const uint8_t *, MZ_RVA_g_currentBossState), *tile[16] = { 0 };
    uint8_t *task = RF4V(uint8_t *, MZ_RVA_g_minimapTask), *work;
    int t, col, row, r, rooms = 0;
    if (!grid || !copy || !task || !(work = *(uint8_t **)(task + TASK_WORK_BUFFER))) return;
    /* the buffer must be the minimap's copy of a 512 x 512 sheet (Minimap_BuildForMap sizes it from the file) */
    if (*(uint8_t **)(work + MZ_MMW_SHEET_COPY) != copy
        || ((MzSizeFn)RF4(MZ_RVA_nsFileArchiveIndexGetFileSize))((int)*(uint32_t *)(work + MZ_MMW_SHEET_FILE)) != MZ_SHEET_FILE_SIZE)
        return;
    for (t = 1; t < 16; t++) {
        if (((MzSizeFn)RF4(MZ_RVA_nsFileArchiveIndexGetFileSize))(MZ_ARC_TILE0 + t) != MZ_TILE_FILE_SIZE) continue;
        tile[t] = (const uint8_t *)((MzLoadFn)RF4(MZ_RVA_nsFileArchive_Load))(MZ_ARC_TILE0 + t, 0x40, 0, 0);
    }
    for (row = 0; row < MZ_ROWS; row++)
        for (col = 0; col < MZ_COLS; col++) {
            uint8_t cell = grid[col + MZ_COLS * row];
            const uint8_t *src = tile[k_mzTileForSides[cell >> 4]];
            int X = 32 + 32 * col, Y = 96 + 32 * row;
            for (r = 0; r < 32; r++) {
                uint8_t *dst = copy + ((size_t)(X + r) * 512 + (size_t)(480 - Y)) * 4;
                if (src) memcpy(dst, src + MZ_PIXELS + r * 32 * 4, 32 * 4);
                else memset(dst, 0, 32 * 4);
            }
            rooms += src != NULL;
        }
    for (t = 1; t < 16; t++)
        if (tile[t]) ((MzReleaseFn)RF4(MZ_RVA_nsFileArchive_Release))(MZ_ARC_TILE0 + t, 0);
    if (s_mzFloors++ < 20) mp_log("maze minimap: floor painted (%d rooms)", rooms);
}

static void __fastcall maze_reveal_hook(void *image, uint8_t *src, float x, float y, float w, float h)
{
    if (s_mzOn) {
        __try { maze_paint(src); }
        __except (mp_fault_filter(GetExceptionInformation(), "fixes", "maze minimap fix",
                                  "the World of Fields / Sharance Maze minimap stays blank")) { s_mzOn = 0; }
    }
    ((MzRevealFn)RF4(MZ_RVA_Minimap_RevealRect))(image, src, x, y, w, h);
}

static void maze_minimap_fix(void)
{
    static const struct { uint32_t rva; uint8_t b[10]; const char *name; } k[] = {
        { MZ_RVA_Minimap_RevealRect, {0x48,0x89,0x5C,0x24,0x08,0x57,0x48,0x83,0xEC,0x60}, "Minimap_RevealRect" },
        { MZ_RVA_nsFileArchive_Load, {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x6C,0x24,0x10}, "nsFileArchive_Load" },
        { MZ_RVA_nsFileArchive_Release, {0x40,0x53,0x57,0x41,0x56,0x48,0x83,0xEC,0x40,0x48}, "nsFileArchive_Release" },
        { MZ_RVA_nsFileArchiveIndexGetFileSize, {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x6C,0x24,0x18}, "nsFileArchiveIndexGetFileSize" },
    };
    int i;
    for (i = 0; i < (int)(sizeof k / sizeof k[0]); i++)
        if (memcmp(g_base + k[i].rva, k[i].b, 10)) {
            mp_log("maze minimap fix: %s at +%X not as expected; skipped", k[i].name, k[i].rva);
            return;
        }
    if (!hook_call(MZ_SITE_RevealCall, MZ_RVA_Minimap_RevealRect, (void *)maze_reveal_hook)) {
        mp_log("maze minimap fix: the reveal call at +%X not as expected; skipped", MZ_SITE_RevealCall);
        return;
    }
    s_mzOn = 1;
    mp_log("maze minimap fix on (World of Fields / Sharance Maze rooms drawn on the minimap)");
}

/* ------------------------------------------------------------------ */

void fixes_apply(const char *ini)
{
    char buf[32];
    if (GetPrivateProfileIntA("fixes", "frame_limiter", 1, ini)) {
        GetPrivateProfileStringA("fixes", "frame_limiter_threshold_ms", "2", buf, sizeof buf, ini);
        frame_limiter(atof(buf));
    }
    if (GetPrivateProfileIntA("fixes", "return_to_title_fix", 1, ini))
        return_to_title_fix();
    if (GetPrivateProfileIntA("fixes", "maze_minimap_fix", 1, ini))
        maze_minimap_fix();
}
