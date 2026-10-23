/* Shared nights (sleep.c). */
#pragma once
#include <stdint.h>
void sleep_install(void);
void sleep_tick(void);
int  sleep_waiting(void);   /* chat.c: in bed waiting for the others / a scene held for the host's morning */
int  sleep_bed_waiting(void);   /* puppet.c: in a bed the player chose (cancellable), waiting for the others */

/* What op 204 SleepInBed waits for before the night (sleep.c bed_op_hook; pure, tests/events_test.c).
 * arg: the op's argument (0 = the night at once: story and town-event scenes, and one branch of the beds;
 * != 0 the bed cinematic); started: the bed sequence already began (scene ctx byte 161); others: someone shares
 * the world; bed: the scene is a bed the player chose (events_bed_scene: a type 2 scene of the global bank or a
 * map bank). A bed may be left again (cancel); a scene's sleep waits until everyone is in bed (DESIGN.md
 * section 3, Nights: nobody gets a forced night). */
enum { SLEEP_RUN = 0, SLEEP_WAIT_CANCEL = 1, SLEEP_WAIT = 2 };
static __inline int sleep_hold_kind(int arg, int started, int others, int bed)
{
    if (started || !others) return SLEEP_RUN;
    return (arg || bed) ? SLEEP_WAIT_CANCEL : SLEEP_WAIT;
}

/* bedwait: does a scene of this PC's own (localScene: mp_local_scene(0) / g_currentScene) hide the other players
 * here (puppet.c: their bodies and minimap markers) and mark this player busy for them (PST_BUSY)? Not while this
 * player only waits in a bed it chose for the others (bedWait: sleep_bed_waiting; op 204 held before its sequence,
 * no fade, no cinematic yet): the bed scene (bank 1120 type 2, VM state 4) counted as a cutscene, so every other
 * player vanished from the waiting player's screen (user report 2026-10-23). The night's own fade and cinematic
 * start once everyone is in bed (the wait is over then) and hide them as before; a scene's own sleep (SLEEP_WAIT,
 * no cancel: story / town-event scenes, screen already black) keeps hiding them. */
static __inline int sleep_scene_hides_others(int localScene, int bedWait)
{
    return localScene && !bedWait;
}

/* daybugs: this PC's bed flags (PF_IN_BED, a guest's PF_NIGHT, the host's PF_BED_GO) go down once no bed op has run
 * for SLEEP_IDLE_FRAMES frames and this PC neither waits in bed nor holds a scene for the morning (mp.c mp_bed_idle
 * then also checks that no night runs here). Left up after a lone night or a morning outside this PC's night, the
 * host counted that player as in bed from then on and its next bed did not wait for anyone. */
#define SLEEP_IDLE_FRAMES 30
static __inline int sleep_bed_idle(int waiting, int heldForMorning, uint32_t framesSinceOp)
{
    return !waiting && !heldForMorning && framesSinceOp > SLEEP_IDLE_FRAMES;
}

/* daybugs, guest: the host's morning (a full snapshot carrying the host's night count) came after this player went to
 * bed (armed: its PF_IN_BED was raised while the count was bedNight) and this PC is not in a night of its own: the
 * night has passed for this player, so its bed must not run one more (Player_SleepInBed +0x1EF6E0 moves a clock at
 * 6:00 or later to the next day: one night became two days). */
static __inline int sleep_night_passed(int isGuest, int armed, uint32_t bedNight, uint32_t night, int inNight)
{
    return isGuest && armed && night != bedNight && !inNight;
}
