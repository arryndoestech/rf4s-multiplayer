/* Session and per-PC options, runtime toggleable (options.c). */
#pragma once
#include <stdint.h>

enum {
    OPT_SHARED_GOLD,       /* session: gold is one shared purse (off: per player, kept in the sidecar) */
    OPT_SHARED_MATERIALS,  /* session: lumber and stone shared (off: per player) */
    OPT_FRIENDLY_FIRE,     /* session: player attacks hurt other players */
    OPT_SLEEP_TOGETHER,    /* session: the night needs everyone in bed (off: the host's bed decides) */
    OPT_SHOW_PLAYERS,      /* this PC: show the other players' puppets */
    OPT_SHOW_NAMES,        /* this PC: name tags (and HP) above the other players (hud.cpp) */
    OPT_SHOW_PLAYER_LIST,  /* this PC: the small player list under the HP panel (hud.cpp) */
    OPT_KILLER_LOOT,       /* session: a shared monster's drops and XP go only to the player who lands the kill */
    OPT_SHARED_SUPPLIES,   /* session: compost (fertilizer) and the barn's fodder shared (off: per player) */
    OPT_SHARED_BIN,        /* session: one shipping bin for everyone (off: each player ships their own) */
    OPT_SHOW_STATUS,       /* this PC: the connection status line in the lower left (hud.cpp) */
    OPT_SOLID_PLAYERS,     /* session: the other players' puppets are solid: they push this PC's player (pvp.c) */
    OPT_THROW_ITEMS,       /* session: items thrown at another player reach it (food, medicine...), friendly fire or not (pvp.c) */
    /* stats (session stats): */
    OPT_SHOW_SESSION_STATS, /* this PC: the session stats window pops up when a session ends here (stats.c, overlay.cpp) */
    OPT_COUNT
};

void options_load(const char *ini, int isGuest);
int  options_get(int id);
void options_set(int id, int on);
int  options_version(void);          /* changes whenever any option changes */
int  options_is_session(int id);
const char *options_key(int id);
uint32_t options_session_bits(void);
void options_apply_session_bits(uint32_t bits);
const char *options_label(int id);
int  options_hidden(int id);          /* not offered in the panel; fixed at its default */

/* this PC's character model (charmodel.c): rf4mp.ini [mp] model=<char id>, 0 = the save's own;
 * RF4MP_MODEL overrides the ini like every [mp] key */
int  options_model(void);
void options_set_model(int char_id);

/* this PC's UI sizes in percent (rf4mp.ini [ui] menu_size / hud_size, 50..250, default 100): the F9
 * panel on top of its automatic size (window height / 720), and the HUD text (overlay.cpp, hud.cpp) */
enum { UI_MENU_SIZE, UI_HUD_SIZE, UI_COUNT };
int  options_ui(int which);
void options_set_ui(int which, int percent);

/* this PC's HUD positions (rf4mp.ini [ui] status_pos / list_pos / chat_pos / toast_pos = "x,y": the
 * piece's anchor as fractions of the game image, uilayout.h), dragged with the mouse while the F9 panel
 * is open (hud.cpp). Unset = the piece's default place. */
enum { UIP_STATUS, UIP_LIST, UIP_CHAT, UIP_TOASTS, UIP_COUNT };
int  options_ui_pos(int which, float *fx, float *fy);    /* 1 = set (fx, fy written), 0 = the default place */
void options_set_ui_pos(int which, float fx, float fy);  /* kept in the ini */
void options_reset_ui_pos(void);                         /* every piece back to its default place */
