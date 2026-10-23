/* noescape.c - noescape: the host's "Disable Escape" session value (DESIGN.md section 14, Disable
 * Escape; the rule is noescape_logic.h, offline-tested).
 *
 * Escape (item 1024, the spell that warps the player out of a dungeon) has one gate in RF4S.exe:
 * Player_BeginToolUseOrCancel (+0x176170). Both ways to cast it end there:
 *   - the field menu's warp button (f_menu_Update +0xDC161 / +0xDC23C set player sub +0x758 bit 0x1000),
 *     which Player_ProcessInput turns into the call at +0x16F2EB;
 *   - Escape on a quick slot: Player_AssignSpellToQuickSlot's case 1024 stores the function as the slot's
 *     cast handler (lea rax at +0x16B316); the function has no other reference.
 * The gate itself refuses Escape when the game forbids it (game-state flag 0x1000, some story steps, a
 * scene, game flag 3004 FLG_ESCAPE_KILL): the refusal buzzer 0x1002241 (only for this PC's player outside
 * a fade, g_globalGameStateFlags & 0x401000 clear), sub +28 = 0, sub +0x735 &= 0x8F, sub +0x758 &= ~0x20
 * (sub = actor +0x1A8), and nothing else: no RP, no item, no warp. The game shows no text. When the
 * host's value refuses it, this module does exactly that refusal itself instead of calling the game's
 * function, and adds a toast that says why (the buzzer alone would look like the game's own rule).
 * Player_ProcessInput then sees +0x735 & 0x70 clear and restores its input state, as after the game's
 * own refusal (+0x16F2F0..+0x16F328).
 *
 * Each PC refuses only its own player's Escape, with the host's value (a guest has it from M_OPTIONS);
 * nobody's Escape is refused while nobody else shares the world. */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <string.h>
#include "rf4s.h"
#include "patch.h"
#include "fault.h"
#include "hud.h"
#include "options.h"
#include "monsters.h"
#include "noescape.h"
#include "noescape_logic.h"

#define NE_RVA_Player_BeginToolUseOrCancel 0x176170  /* char (Actor_t *): Escape's gate and start */
#define NE_RVA_ProcessInputSite            0x16F2EB  /* E8 rel32 in Player_ProcessInput: the field menu's warp button */
#define NE_RVA_QuickSlotLea                0x16B316  /* lea rax, Player_BeginToolUseOrCancel in Player_AssignSpellToQuickSlot (case 1024) */
#define NE_RVA_Sfx_PlayById                0x19B6F0  /* (id, voice) */
#define NE_RVA_Sfx_FindOrPreemptVoice      0x3BEB20  /* () -> voice */
#define NE_SFX_REFUSED                     0x1002241u   /* the gate's own refusal buzzer */
#define NE_SUB                             0x1A8     /* actor -> player sub-state (the gate's v1) */

typedef char  (__fastcall *GateFn)(void *actor);
typedef void *(__fastcall *VoiceFn)(void);
typedef char  (__fastcall *SfxIdFn)(uint32_t id, void *voice);

static const struct { uint32_t rva; uint8_t b[10]; const char *name; } k_sig[] = {
    { NE_RVA_Player_BeginToolUseOrCancel, {0x48,0x89,0x5C,0x24,0x10,0x48,0x89,0x6C,0x24,0x18}, "Player_BeginToolUseOrCancel" },
    { NE_RVA_Sfx_PlayById,                {0x48,0x89,0x5C,0x24,0x18,0x57,0x48,0x83,0xEC,0x30}, "Sfx_PlayById" },
    { NE_RVA_Sfx_FindOrPreemptVoice,      {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x6C,0x24,0x10}, "Sfx_FindOrPreemptVoice" },
};

static volatile LONG s_ok;          /* the signatures matched and at least one route is hooked */
static DWORD s_lastToast;
static int s_toasted;

/* the gate's own refusal branch (+0x176239..+0x176273), for this PC's player */
static char refuse(uint8_t *actor)
{
    uint8_t *sub = *(uint8_t **)(actor + NE_SUB);
    char r = 0;
    if (sub) *(uint32_t *)(sub + 28) = 0;
    if (!(RF4V(uint32_t, RVA_g_globalGameStateFlags) & 0x401000u))
        r = ((SfxIdFn)RF4(NE_RVA_Sfx_PlayById))(NE_SFX_REFUSED, ((VoiceFn)RF4(NE_RVA_Sfx_FindOrPreemptVoice))());
    if (sub) {
        sub[0x735] &= 0x8F;
        *(uint32_t *)(sub + 0x758) &= ~0x20u;
    }
    return r;
}

static char __fastcall gate_hook(void *actor)
{
    if (s_ok && actor) {
        int refused = 0;
        __try {
            int mode = ne_clamp(options_value(OPTV_NO_ESCAPE));
            int own = actor == RF4V(void *, RVA_g_playerActor);   /* g_playerActor[0]: this PC's player */
            int session = mode != NE_OFF && own && mp_session_running();
            refused = ne_refuse(mode, session, own, mode == NE_BOSS && session && monsters_boss_active());
            if (refused) {
                DWORD now = GetTickCount();
                char r = refuse((uint8_t *)actor);
                if (ne_toast_due(now, s_lastToast, s_toasted)) {
                    s_lastToast = now;
                    s_toasted = 1;
                    hud_toast(ne_toast(refused));
                    mp_log("noescape: Escape refused (%s)", ne_value_name(refused));
                }
                return r;
            }
        } __except (mp_fault_filter(GetExceptionInformation(), "noescape", "Disable Escape", "Escape is allowed again")) {
            s_ok = 0;
        }
    }
    return ((GateFn)RF4(NE_RVA_Player_BeginToolUseOrCancel))(actor);
}

void noescape_install(void)
{
    static const uint8_t lea_old[7] = { 0x48, 0x8D, 0x05, 0x53, 0xAE, 0x00, 0x00 };   /* -> +0x176170 */
    uint8_t lea_new[7], *t;
    int i, hud = 0, slot = 0;
    for (i = 0; i < (int)(sizeof k_sig / sizeof k_sig[0]); i++)
        if (memcmp(RF4(k_sig[i].rva), k_sig[i].b, sizeof k_sig[i].b)) {
            mp_log("noescape: %s at +%X has unexpected bytes; Disable Escape is off", k_sig[i].name, k_sig[i].rva);
            return;
        }
    hud = hook_call(NE_RVA_ProcessInputSite, NE_RVA_Player_BeginToolUseOrCancel, (void *)gate_hook);
    if ((t = exec_alloc(16)) != NULL) {   /* the quick slot's pointer: lea rax, [rip+X] -> a thunk (rel32 reach) */
        int32_t rel;
        t[0] = 0xFF; t[1] = 0x25; *(uint32_t *)(t + 2) = 0;   /* jmp [rip+0] */
        *(uint64_t *)(t + 6) = (uint64_t)(uintptr_t)gate_hook;
        rel = (int32_t)(t - ((uint8_t *)RF4(NE_RVA_QuickSlotLea) + 7));
        memcpy(lea_new, lea_old, 3);
        memcpy(lea_new + 3, &rel, 4);
        slot = patch_bytes(NE_RVA_QuickSlotLea, lea_old, lea_new, 7, "Escape quick-slot handler (noescape)");
    }
    s_ok = hud || slot;
    mp_log("noescape: installed (field menu button %d, quick slot %d)%s", hud, slot,
           hud && slot ? "" : "; Disable Escape does not cover every way to cast it");
}
