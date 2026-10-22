/* hud.h - name tags over the other players, the small player list, and toast notifications
 * (hud.cpp, drawn by overlay.cpp with Dear ImGui's background draw list). See DESIGN.md.
 *
 * "player" below is the network player index 0..3 (0 = host; the panel shows it as "Player N+1").
 * "slot" is the puppet index 1..3 that puppet_actor() takes for that player on this PC
 * (mp.c: puppet_slot(player)). Everything here runs on the game thread (tick hook or swap hook),
 * except hud_toast / hud_toastf and overlay_note_text, which any thread may call (the host's accept
 * callback toasts from the network thread). */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HUD_NAME_BYTES 24   /* UTF-8, NUL-terminated (same size as the proposed MsgName.name) */

typedef struct {
    int32_t  hp, hp_max;    /* stats +0 / +8 */
    int32_t  rp, rp_max;    /* stats +4 >> 12 (Q12) / +12 */
    uint16_t room;          /* g_currentRoomId (base room id); 0xFFFF = not in a world */
    uint8_t  in_field;      /* 1 = in the field (no scene, no fade) */
    uint8_t  ailments;      /* actor +0xB4 & 0x7F: status conditions (vitals.h VX_*) */
    uint16_t food_item;     /* the active food buff's item id (actor +0x1F0 & 0x7FF), 0 = none */
    uint32_t food_left;     /* actor +0x210: the buff's frames left */
} HudVitals;

/* mp_init, after options_load: reads [mp] name= (default: the Windows user name), hud_debug=,
 * hud_fit= (stretch, the game's own placement, or fit), tag_height= (only for a model without a
 * skeleton), hud_list_x=, hud_list_y= from rf4mp.ini. */
void hud_init(const char *ini, int isGuest);

/* Once per game tick (mp.c tick hook, any mode): toast timers, the guest's own name in the
 * game's name buffer, map-name lookups. Cheap when nothing is pending. */
void hud_tick(void);

/* overlay.cpp */
int  hud_wants_frame(void);   /* anything to draw this frame? (cheap; no ImGui calls) */
void hud_draw(void);          /* inside an ImGui frame: background draw list only, no windows; while the
                                 F9 panel is open it also moves the status, list, chat and messages by mouse */
void hud_chat_box(float *x, float *y, float *w);   /* where the chat box goes (upper-left, width), set by hud_draw */

/* overlay.cpp provides: text that will be drawn (names, toasts, map names, panel rows). Characters the
 * font atlas lacks are added before the next frame from the Windows fonts that have them (any thread). */
void overlay_note_text(const char *utf8);

/* toasts: one line each, shown for about 4 seconds, newest at the bottom (at most 4 at once) */
void hud_toast(const char *utf8);
void hud_toastf(const char *fmt, ...);
/* a warning (something switched itself off, mp.c fault guards): amber, about 12 seconds; also any thread */
void hud_warn(const char *utf8);
void hud_warnf(const char *fmt, ...);

/* other players (mp.c) */
void hud_set_player(int player, int slot, const char *utf8Name);   /* M_NAME received / player known */
void hud_set_vitals(int player, const HudVitals *v);                /* M_VITALS received */
void hud_player_left(int player);                                   /* forget name, vitals, tag */
const char *hud_player_name(int player);                            /* "" if unknown (host: re-send to a new guest) */
uint32_t hud_player_color(int player);                              /* ImU32 of the player's tag / list colour */

/* this PC's player */
int  hud_capture_vitals(HudVitals *out);           /* 0 = no player actor (title / loading) */
const char *hud_local_name(void);                  /* guest: name= from the ini; host/local: the live save name */
int  hud_poll_local_name(char out[HUD_NAME_BYTES]);/* 1 = changed since the last poll (the first poll returns 1) */

/* Guest only: make this PC's own dialogue use this name. Writes the game's live player-name buffer
 * (19 bytes, the one Save_GetPlayerNameOrDefault returns) and keeps it there across loads (hud_tick
 * re-applies it after rf3BackupLoadDataApply restores the host's name). Only printable ASCII is put
 * into the game buffer (no '@' or '%'); the HUD and the network keep the full UTF-8 name.
 * NULL or "" stops enforcing (the buffer keeps whatever it has). */
void hud_apply_local_name(const char *utf8);

#ifdef __cplusplus
}
#endif
