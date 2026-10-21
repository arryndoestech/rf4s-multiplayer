/* adaptdelay.h - interpolation delay that follows the connection (puppet.c, monsters.c, npcs.c).
 *
 * A remote stream is rendered `d` sender ticks behind its newest state, so a late packet does not stall
 * it. A fixed delay is either too long on a steady link (everything a little behind) or too short on a
 * jittery one. Here the headroom (newest - play clock, after the clock's step) is watched every frame:
 * when it runs out (< 0.25 tick: the clock caught up with the newest state and would freeze) the delay
 * grows by one tick at once; when it stayed above 1.25 ticks for a whole window (2 s) the delay shrinks
 * by half a tick, down to `lo` (the send interval plus a little). So a steady link plays as close behind
 * as its send rate allows and a jittery one keeps the margin it needs. */
#pragma once

#define AD_WINDOW 120

typedef struct { double d, minHead; int n; } AdaptDelay;

static void ad_reset(AdaptDelay *a, double start) { a->d = start; a->minHead = 1e9; a->n = 0; }

/* after the play clock stepped: head = newest - play (before any clamp to newest) */
static void ad_note(AdaptDelay *a, double head, double lo, double hi)
{
    if (a->d < lo) a->d = lo;
    if (head < a->minHead) a->minHead = head;
    if (head < 0.25) {
        if (a->d + 1.0 <= hi) a->d += 1.0;
        a->minHead = 1e9; a->n = 0;
        return;
    }
    if (++a->n >= AD_WINDOW) {
        if (a->minHead > 1.25 && a->d - 0.5 >= lo) a->d -= 0.5;
        a->minHead = 1e9; a->n = 0;
    }
}
