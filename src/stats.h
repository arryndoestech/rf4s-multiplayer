/* stats.h - session stats per player (DESIGN.md section 15, "Session stats"; stats_logic.h holds the book).
 *
 * Each PC counts its own player's numbers while the network is up (a session) from game hooks and polls
 * (stats.c), and sends them to everyone as M_STATS (the host relays a guest's); the F9 panel's "Session
 * stats" button shows the table, and with "Show session stats when a session ends" (rf4mp.ini [options]
 * show_session_stats, this PC, default off) it pops up by itself when the session ends here. The numbers
 * of the last session stay until the next one starts; the session summary (sessrep) gets them as stat.*
 * lines. All entry points run on the game thread unless noted. */
#pragma once
#include <stdint.h>

#define M_STATS 65   /* both, reliable: MsgStats (stats_logic.h); the host relays a guest's to every other synced guest */

#ifdef __cplusplus
extern "C" {
#endif

void stats_install(void);                 /* mp_init (any mode but off): the game hooks; logs what it could not hook */
void stats_frame(int netUp);              /* tick hook, every frame and mode, before sessrep_frame */
void stats_on_message(int from, const uint8_t *msg, int len);   /* M_STATS from player `from` */

/* events the other modules see first */
void stats_on_defeat(int boss);           /* monsters.c: a monster this player's party killed */
void stats_on_damage_dealt(int32_t hp);   /* monsters.c: HP this player's party took off a monster */
void stats_on_ship_item(const uint8_t *rec, int sign);   /* locks.c: a 28-byte item thrown into the bin (+1) / given back (-1) */

/* the window (overlay.cpp, render thread = the game thread) */
int  stats_have(void);                    /* a session ran (or runs): something to show */
int  stats_take_popup(void);              /* 1 once after a session ended here with the option on */
int  stats_columns(int *idx);             /* players to show (indices 0..3), returns the count */
int  stats_rows(void);                    /* counters (ST_N) */
const char *stats_label(int k);
void stats_header(int player, char *buf, int n);
void stats_cell(int player, int k, char *buf, int n);
int  stats_running(void);                 /* the session still runs (else: the numbers of the last one) */

/* sessrep.c (any thread): the stat.* lines of the session that started at or after since_tick - 2 s
 * (GetTickCount of the summary record's start); "" if none */
int  stats_format_lines(char *buf, int n, uint32_t since_tick);

#ifdef __cplusplus
}
#endif
