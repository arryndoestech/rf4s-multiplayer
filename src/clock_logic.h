/* clock_logic.h - how a received time joins this PC's clock (DESIGN.md section 3, Clock; "Menus and
 * pauses"). Pure C, shared by mp.c (clock_write_hook) and tests/clock_test.c.
 *
 * Every PC runs its own game clock and the clock region takes the later time (SS_MAX_LEX). A PC whose
 * player is in a menu or a scene has its own clock stopped by the game (the time task does not tick,
 * or its run byte is clear); the others' later minutes still arrive and are written here. So the shared
 * time runs while any player's clock runs and stops only when every player's clock is stopped: no
 * player state is needed for that decision. tests/clock_test.c simulates it frame by frame. */
#pragma once
#include <stdint.h>
#include <string.h>

/* Calendar work +0 seconds in Q12; the time task adds work +0x30 (0x1000 = 1.0 s, set at +0x82F02)
 * per frame and Calendar_NormalizeTimeCarry (+0x19BF60) rolls the minute at 60.0 */
#define CLK_SEC_ONE   0x1000u
#define CLK_SEC_ROLL  245760u

/* w = calendar work +0 .. +23: {seconds Q12, minute, hour, day 1..30, season, year};
 * want = what the clock region now holds for minute .. year.
 * Another day: returns 0 and changes nothing (mp.c decides: a guest copies, the host runs the calendar).
 * Same day: returns 1. The same hour copies the minutes. A later hour puts this PC at minute 59 of its
 * own hour, so the game rolls the hour itself and fires the per-hour callbacks (NPC schedules, flag
 * clears, 6:00 day work, 8:00 shipping); the next delta catches up. The seconds start again with the
 * minute taken from the other PC (left running, this PC rolled its own minute too and the game time
 * went at about double speed with two clocks running, 2026-10-21); for a later hour they are put just
 * short of the roll, so the hour rolls at this PC's next tick. */
static int clk_merge_same_day(uint32_t w[6], const uint32_t want[5])
{
    uint32_t t[5];
    int later;
    if (want[2] != w[3] || want[3] != w[4] || want[4] != w[5]) return 0;
    memcpy(t, want, sizeof t);
    later = t[1] > w[2];
    if (later) { t[1] = w[2]; t[0] = 59; }
    memcpy(w + 1, t, sizeof t);
    w[0] = later ? CLK_SEC_ROLL - 1 : 0;
    return 1;
}

/* a later than b, minute .. year (the region's SS_MAX_LEX order: the year counts most) */
static int clk_later(const uint32_t a[5], const uint32_t b[5])
{
    int i;
    for (i = 4; i >= 0; i--) if (a[i] != b[i]) return a[i] > b[i];
    return 0;
}
