/* sessrep.h - the session summary (DESIGN.md section 16b, "Session summary").
 *
 * Each PC writes <game>\rf4mp\logs\session_<role>_<yyyymmdd_hhmmss>.txt for every session: a short
 * "key: value" text (sessrep_logic.h sr_format) with the build, the role, the players seen (join / leave
 * times, drops, the longest silence), the faults and startup disables (the fault book), the desync checks
 * and the regions that differed, resyncs, scenes that ran on one PC only, scene / lock / lift timeouts, the
 * Archipelago session line, the session stats (stat.* lines, stats.c). A session runs from the moment the network is up (hosting, or connected to the
 * host) or from the first failed join, until the network goes down (Shift+F10, F9 Reconnect, the host left,
 * the link timed out) or the game closes. The file is written when the session starts, every 10 minutes
 * (overwritten), when it ends, and right before a Ctrl+F12 bug report is zipped. The newest 20 are kept.
 * Most counts come from the log lines themselves (sessrep_line, mp_log's tap), so they cost nothing where
 * the modules already log; sessrep.c also writes the "clock:" anchor lines' text (sessrep_clock). */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

void sessrep_init(const char *gameDir, const char *role);   /* mp_init, right after the log is open */
void sessrep_line(const char *line);   /* mp_log: every line (any thread), without the "[ms] " prefix */
void sessrep_frame(int netUp);         /* tick hook, every frame and mode (game thread) */
void sessrep_end(const char *why);     /* the game is closing / the mod unloads: the last write */
void sessrep_write_now(void);          /* bugreport_frame, before the zip: a fresh summary (game thread) */
/* "clock: 2026-10-22 18:03:11.250 local, utc+2" (the log's wall-clock anchor; DESIGN.md section 16b) */
void sessrep_clock(char *buf, int n);

#ifdef __cplusplus
}
#endif
