/* Quality-of-life patches for RF4S.exe. None of them changes the simulation, so they are safe in a
 * lockstep session and are applied in every mode. Each has an ini switch in [fixes]. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include "rf4s.h"
#include "patch.h"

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
}
