/* sleep.c - the night passes when everyone who shares the world is in bed.
 *
 * Every bed (home beds through bank 1120's "Call it a day?" scene, the inn's guest bed in bank 152,
 * the dev menu) ends in the script op 204 SleepInBed(cinematic). Its handler,
 * g_sceneActionHandlerTable[204] = Bed_TickSleepSequence (+0x205CC0), returns nonzero while it is still
 * running and is called again next frame. A cinematic sleep (argument != 0) that has not started yet
 * (scene ctx byte 161 == 0) waits here, inside the bed scene, until every other player is in bed too:
 * this PC reports "in bed" in its player state (mp.c) and asks mp_all_in_bed() each frame. Cancel
 * (after letting go of it once) leaves the bed without sleeping and ends the bed scene (as "Stay up.").
 * Otherwise bank 1120 would run on into its morning greeting with no night.
 * A sleep with argument 0 (the night at once: 17 town-event, 2 story and 2 map-bank scenes, e.g. the
 * prologue's wake-up bank 211 pc 0x18B2, and one branch of the beds in bank 1120) waits the same way (user
 * decision 2026-10-21: a scene's sleep counts as going to bed, nobody gets a forced night). Inside a scene it
 * cannot be cancelled (the scene goes on after it); in a bed the player chose (events_bed_scene) it can.
 * On a guest such a scene is then held on its next statement until the host's morning has been applied,
 * so what the scene writes after its night (AdvanceStoryProgress, items) lands on the morning world instead
 * of being overwritten by it.
 *
 * The overnight work is Player_SleepInBed (+0x1EF6E0), called from Bed_TickSleepSequence at two sites.
 * mp.c is told when it starts and ends: deltas stop, every PC runs its own night, and the host's
 * morning (a full snapshot) then replaces whatever differs. */
#include <windows.h>
#include <stdint.h>
#include <string.h>
#include "rf4s.h"
#include "patch.h"
#include "sleep.h"
#include "hud.h"
#include "events.h"

int mp_night_pending(void);   /* mp.c: this PC's night is not over (a guest: the host's morning not applied yet) */

#define RVA_Player_SleepInBed     0x1EF6E0   /* the overnight handler */
#define RVA_SleepSite_Immediate   0x205E58   /* E8 in Bed_TickSleepSequence, SleepInBed(0) path */
#define RVA_SleepSite_Sequence    0x206633   /* E8 in Bed_TickSleepSequence, state 4 */
#define RVA_Bed_TickSleepSequence 0x205CC0   /* op 204 SleepInBed handler (scene_ctx, vm) */
#define RVA_ActionTable_Op204     0x4DBDF0   /* &g_sceneActionHandlerTable[204] (table +0x4DB790) */
#define SCENE_STATE_BYTE          161        /* Bed_TickSleepSequence state (0 = not started) */
#define VM_REPLAY                 0x88       /* ScriptVMContext_t replay_cached: the next step runs END */
#define VM_PC                     0x3C       /* ScriptVMContext_t: the next statement while an action op runs */

typedef uint64_t (__fastcall *OpFn)(void *ctx, void *vm);
typedef uint64_t (__fastcall *SleepFn)(uint64_t a, uint64_t b, uint64_t c, uint64_t d);

#define MORNING_HOLD_MAX 1800     /* frames a guest's scene waits after its night for the host's morning */

static int s_waiting, s_armed, s_installed;
static int s_strict;              /* the wait is a scene's sleep (no cancel) */
static uint32_t s_lastCall, s_toastAt;
static struct { void *vm; uint32_t pc, since; } s_after;   /* a guest's scene held after its night (morning pending) */

/* The op's argument, read exactly as Bed_TickSleepSequence reads it (vm +52 top, vm +40 stack). */
static int op_arg(uint8_t *vm)
{
    uint32_t top, argc;
    uint32_t *stk;
    if (!vm) return 0;
    top = *(uint32_t *)(vm + 52);
    stk = *(uint32_t **)(vm + 40);
    if (!top || !stk) return 0;
    argc = stk[top - 1];
    if (!argc || top < 2 * argc + 1) return 0;
    return (int)stk[top - 3];
}

static void stop_waiting(const char *why)
{
    if (!s_waiting) return;
    s_waiting = 0;
    mp_set_in_bed(0);
    mp_log("frame %u: left the bed (%s)", mp_tick(), why);
}

static uint64_t __fastcall bed_op_hook(void *ctx, void *vm)
{
    int kind, arg;
    uint64_t r;
    s_lastCall = mp_tick();
    if (s_after.vm) {   /* this statement's night already ran: wait for the host's morning, then go on */
        if (vm != s_after.vm || *(uint32_t *)((uint8_t *)vm + VM_PC) != s_after.pc) s_after.vm = NULL;
        else {
            if (mp_night_pending() && mp_tick() - s_after.since < MORNING_HOLD_MAX) return 1;
            mp_log("frame %u: %s; the scene goes on", mp_tick(), mp_night_pending() ? "no morning from the host in 30 s" : "the host's morning is here");
            s_after.vm = NULL;
            return 0;   /* the op is done: its night ran the first time */
        }
    }
    arg = op_arg((uint8_t *)vm);
    kind = ctx ? sleep_hold_kind(arg, ((uint8_t *)ctx)[SCENE_STATE_BYTE] != 0, mp_others_present(), events_bed_scene(vm))
               : SLEEP_RUN;
    if (kind != SLEEP_RUN && mp_bed_night_passed()) {
        /* daybugs: the host's morning came while this player lay in bed: the night has passed for it too. The op is
         * done (a bed goes on to its morning greeting, a scene to its next statement); sleeping now would add a day */
        s_waiting = 0;
        mp_set_in_bed(0);
        mp_log("frame %u: the host's morning came while in bed; no second night here", mp_tick());
        hud_toast("The night passed while you were in bed");
        return 0;
    }
    if (kind != SLEEP_RUN) {
        int cancel = kind == SLEEP_WAIT_CANCEL && (*(uint32_t *)((uint8_t *)RF4(RVA_PadBlock) + PAD_HELD_LO) & BTN_CANCEL) != 0;
        if (!s_waiting) {
            s_waiting = 1;
            s_armed = 0;
            s_strict = kind == SLEEP_WAIT;
            s_toastAt = mp_tick();
            mp_set_in_bed(1);
            mp_log("frame %u: in bed, waiting for the others (%s)", mp_tick(), s_strict ? "a scene's sleep" : "cancel leaves the bed");
            hud_toast(s_strict ? "Waiting for everyone to go to bed (the night starts when everyone sleeps)"
                               : "Waiting for everyone to go to bed (cancel to get up)");
        } else if (s_strict && mp_tick() - s_toastAt > 600) {
            s_toastAt = mp_tick();
            hud_toast("Waiting for everyone to go to bed");
        }
        if (!mp_all_in_bed()) {
            if (kind == SLEEP_WAIT) return 1;
            if (!cancel) s_armed = 1;
            else if (s_armed) {
                /* End the scene like "Stay up." (a RET): returning 0 alone runs the next statement,
                 * and in bank 1120 that is the morning greeting after SleepInBed(1) (L91), with no
                 * night. replay_cached (vm +0x88) makes the next Script_VMStep run END. */
                ((uint8_t *)vm)[VM_REPLAY] = 1;
                stop_waiting("cancel");
                return 0;
            }
            return 1;
        }
        s_waiting = 0;   /* everyone is in bed: the normal sleep runs; mp keeps "in bed" set through the night */
        mp_bed_go();     /* host: release the guests' beds now, together with this one */
        mp_log("frame %u: everyone is in bed", mp_tick());
    }
    r = ((OpFn)RF4(RVA_Bed_TickSleepSequence))(ctx, vm);
    /* a guest's scene sleep (argument 0: the night ran inside this call, Player_SleepInBed): its next statements
     * wait for the host's morning (a full snapshot that replaces the world) */
    if (kind == SLEEP_WAIT && !arg && !r && !mp_is_host() && mp_night_pending()) {
        s_after.vm = vm; s_after.pc = *(uint32_t *)((uint8_t *)vm + VM_PC); s_after.since = mp_tick();
        mp_log("frame %u: the scene's night ran here; it goes on once the host's morning is applied", mp_tick());
        return 1;
    }
    return r;
}

static uint64_t __fastcall sleep_hook(uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    uint64_t r;
    if (mp_bed_night_passed()) {
        /* daybugs: a bed sequence that began before the host's morning reached its night after it (the morning did
         * not wait for this guest): the clock is already the morning, Player_SleepInBed would make it the next day.
         * The sequence goes on to its wake-up without a night */
        mp_set_in_bed(0);
        mp_log("frame %u: the host's morning is already here; this bed's night is skipped", mp_tick());
        return 0;
    }
    mp_night_begin();
    r = ((SleepFn)RF4(RVA_Player_SleepInBed))(a, b, c, d);
    mp_night_end();
    return r;
}

/* chat.c: this PC's player lies in bed waiting for the others, or a guest's scene is held after its night
 * for the host's morning, and the op is still being called (the bed scene holds the player; the chat box
 * may open there). */
int sleep_waiting(void)
{
    return s_installed && (s_waiting || s_after.vm) && mp_tick() - s_lastCall <= 5;
}

/* puppet.c (bedwait): this PC's player waits in a bed it chose (cancellable: bank 1120's beds, the inn) for the
 * others, op 204 held before its sequence started (nothing faded, no cinematic), and the op is still being called.
 * A scene's own sleep (s_strict) and a scene held for the morning do not count: those are cutscenes. */
int sleep_bed_waiting(void)
{
    return s_installed && s_waiting && !s_strict && mp_tick() - s_lastCall <= 5;
}

/* Per frame: the scene was aborted under us (the handler stopped being called). */
void sleep_tick(void)
{
    if (s_installed && s_waiting && mp_tick() - s_lastCall > 30) stop_waiting("bed scene ended");
    if (s_installed && s_after.vm && mp_tick() - s_lastCall > 30) s_after.vm = NULL;   /* that scene went away */
    if (s_installed && sleep_bed_idle(s_waiting, s_after.vm != NULL, mp_tick() - s_lastCall)) mp_bed_idle();
}

void sleep_install(void)
{
    static const uint32_t sleepSites[2] = { RVA_SleepSite_Immediate, RVA_SleepSite_Sequence };
    uint64_t oldOp = (uint64_t)(uintptr_t)RF4(RVA_Bed_TickSleepSequence), newOp = (uint64_t)(uintptr_t)bed_op_hook;
    int i, ok = 0;
    for (i = 0; i < 2; i++) {
        uint8_t *s = g_base + sleepSites[i];
        if (s[0] != 0xE8 || s + 5 + *(int32_t *)(s + 1) != g_base + RVA_Player_SleepInBed) break;
    }
    if (i < 2) { mp_log("sleep: site +%X does not match; shared nights off", sleepSites[i]); return; }
    if (memcmp(g_base + RVA_ActionTable_Op204, &oldOp, 8)) { mp_log("sleep: op 204 slot does not match; shared nights off"); return; }
    for (i = 0; i < 2; i++) ok += hook_call(sleepSites[i], RVA_Player_SleepInBed, (void *)sleep_hook);
    ok += patch_bytes(RVA_ActionTable_Op204, (const uint8_t *)&oldOp, (const uint8_t *)&newOp, 8, "op 204 SleepInBed handler");
    s_installed = 1;
    mp_log("sleep: %d/3 hooks installed", ok);
}
