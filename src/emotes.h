/* Emote balloons the other players see (emotes.c). */
#pragma once
#define M_EMOTE 31   /* both: {u8 type, u8 from, u8 icon}; the host relays it to every other synced player */

int  emotes_count(void);             /* the F9 panel's list */
const char *emotes_name(int i);
int  emotes_icon(int i);
int  emotes_quick_count(void);      /* Ctrl+1..9, also the controller's emote wheel (pad.cpp) */
int  emotes_quick_icon(int i);
const char *emotes_icon_name(int icon);
void emotes_play(int icon);          /* this PC's player shows it, and the others are told */
void emotes_on_message(int slot, int icon);   /* another player's emote: over its puppet (slot 1..3) */
void emotes_tick(void);              /* every frame: Ctrl+1..9, clears after 3 s */
