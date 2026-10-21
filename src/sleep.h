/* Shared nights (sleep.c). */
#pragma once
void sleep_install(void);
void sleep_tick(void);
int  sleep_waiting(void);   /* chat.c: in bed waiting for the others / a scene held for the host's morning */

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
