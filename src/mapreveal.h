/* mapreveal.c - mapreveal: shared map reveal (DESIGN.md section 5, "Map reveal"; option shared_map, section 14).
 *
 * The game keeps one exploration record per world: the minimap visited bitfield (region
 * "minimap_revealed", state_regions.h), saved in the host's slot. With the option on (the default) the
 * region is shared, as it always was; this module adds what the region alone did not do:
 *   - a room another player enters is drawn on this PC's minimap at once when it is on the sheet this
 *     PC is looking at (the game draws the fog only when a map is entered);
 *   - turning the option back on merges the players' exploration (the union) instead of the host's full
 *     snapshot replacing what a guest explored while it was off.
 * With it off the region is not synced: each PC's minimap gains only what its own player enters. */
#pragma once

void mapreveal_install(void);                 /* once (mp_init): checks the game function it calls */
void mapreveal_set_shared(int on, int was);   /* mp.c apply_options, when OPT_SHARED_MAP changes (was -1: the first time) */
void mapreveal_on_full_applied(void);         /* mp.c M_FULL, a guest, right after a host snapshot was applied */
void mapreveal_reset(void);                   /* mp.c, wherever world_reset is called (the world went or came) */
void mapreveal_tick(void);                    /* mp.c session_frame, every frame after the messages were applied */
