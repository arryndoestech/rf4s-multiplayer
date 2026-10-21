/* monspawn.h: monsters that map scenes spawn follow the map authority (DESIGN.md section 10,
 * "Scene-spawned monsters"). */
#pragma once
#include <stdint.h>

/* mp.c: every frame on the game thread, right after monsters_tick(). Authority: puts this PC's live
 * hostile scene monsters into the kill list (while another player is on the place) so monsters.c
 * tracks and streams them; mirror: lets monsters.c swap plain mirrors for this PC's own copies. */
void monspawn_tick(void);

/* monsters.c: `actor` is a live hostile monster that a scene spawned on this PC (an entry of
 * g_eventActorMng: chars 48..199 / 359..391, not a chest, not a boss, not a talkable prop, not under
 * script control). */
int  monspawn_track(const uint8_t *actor);

/* monsters.c (mirror side): this PC's live hostile scene monsters (as monspawn_track), at most max. */
int  monspawn_own_event_monsters(uint8_t **out, int max);

/* monsters.c (mirror side): a map- or global-bank scene runs here and `actor` is still registered
 * under an event key, so that scene's ops may drive it and wait on it (ops 160..169). *turn = the
 * record's turn-pending bit (+10 bit 0x8, op 163; WaitEventActorMoveDone waits for +0x9C == +0x9E). */
int  monspawn_scene_drives(const uint8_t *actor, int *turn);

/* monsters.c / monspawn.c: a live monster or boss that a town-event, quest or story scene (primary
 * banks 48..224, run on one PC only, events.c) spawned on this PC. Its PC must simulate the place:
 * an authority keeps it (no pause handoff), a mirror asks for it (monsters_want_place). */
int  monspawn_scene_fight(int strict);   /* strict 1: a hostile monster or a boss (not a scripted extra) */
