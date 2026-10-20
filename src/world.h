/* world.c - live refresh of the shared world (DESIGN.md section 5).
 *
 * The state sync writes received bytes straight into memory. world.c makes the game's live objects
 * on the current map follow those bytes (crop and debris sprites, map objects, placed furniture,
 * the record copy a loaded villager or monster carries), keeps the guest's PC from running the
 * daily world processing on its own, and repairs the shared "town event started" bit. */
#pragma once
#include <stdint.h>

/* Once, after ss_init (it looks up its regions by name) and before the first frame. Installs the
 * Day_OnAdvance call-site hooks and the calendar-callback dispatch patch. */
void world_install(void);

/* Chain after clock_write_hook (only called for SSF_CUSTOM regions). Notes what changed in its
 * regions and returns 0: the engine still does the write. Returns 0 for every other region. */
int  world_write_hook(void *ctx, int region, uint32_t off, void *dst, const void *src, uint32_t len);

/* Every frame on the game thread, after the network messages were applied (after pump_network)
 * and before the deltas are collected. Refreshes at most a few objects per frame. */
void world_tick(void);

/* The world was unloaded or reloaded (call wherever mp.c calls ss_reset). Drops pending work. */
void world_reset(void);

/* Guest: call right after ss_apply_full applied a host snapshot (the morning, a day advance, a
 * resync). Runs the guest's local part of a day change that waited for the host's world. */
void world_on_full_applied(void);

/* Implemented in mp.c (new): the host's own day changed during play (the clock passed 6:00
 * outside a bed: staying up, a scripted time skip, the clock sync). world.c calls it about half a
 * second after Day_OnAdvance returned, so the 6:00 calendar callbacks have run too. Expected:
 * like host_morning without the night bookkeeping: ss_rebaseline(), then send_full() to every
 * synced guest; do nothing while a night or a pending morning is in progress. */
void mp_host_day_advanced(void);
