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
    /* hpscale: monster / boss HP scaling with the player count */
    OPT_HP_SCALE,          /* session: shared field monsters and bosses get more HP per extra player (monsters.c, OPTV_HP_*) */
    /* stats (session stats): */
    OPT_SHOW_SESSION_STATS, /* this PC: the session stats window pops up when a session ends here (stats.c, overlay.cpp) */
    /* mapreveal: shared map reveal */
    OPT_SHARED_MAP,        /* session: the minimap's explored maps are shared (region minimap_revealed; off: each PC's own; mapreveal.c) */
    /* bossaggro (threat split for bosses): */
    OPT_BOSS_THREAT,       /* session: a boss switches its target between the players in the fight (monsters.c, OPTV_BOSS_THREAT_SECS) */
    /* lvlscale: monster / boss level scaling with the player count */
    OPT_LVL_SCALE,         /* session: shared field monsters and bosses gain levels per extra player (monsters.c, OPTV_LVL_*) */
    OPT_DEADLY_BIRDS,      /* session: a thrown bird hits for the game's damage cap (pvp.c throw_hook) */
    OPT_PLAYER_SOUNDS,     /* this PC: the other players' footsteps, voices, swings, tools and fishing are heard here (bodysfx.c) */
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
const char *options_tip(int id);      /* the panel's tooltip for the option, or NULL */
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

/* hpscale: session VALUES (numbers, not on/off), owned by the host like the session options: kept in
 * rf4mp.ini [options], sent with M_OPTIONS (MsgOptionsEx, proto.h), never stored by a guest.
 * OPTV_HP_MONSTER / OPTV_HP_BOSS: percent of the max HP added per player beyond the first (0..300,
 * steps of 10, default 50; hpscale.h), used while OPT_HP_SCALE is on. */
/* bossaggro: OPTV_BOSS_THREAT_SECS = seconds between a boss's target rolls (3..30, default 10;
 * bossaggro.h), used while OPT_BOSS_THREAT is on. */
enum { OPTV_HP_MONSTER, OPTV_HP_BOSS,
       /* noescape: "Disable Escape", one of three values (noescape_logic.h NE_OFF / NE_BOSS / NE_ALWAYS,
        * rf4mp.ini [options] no_escape = 0 / 1 / 2, default 0 Off); every PC enforces it for its own player */
       OPTV_NO_ESCAPE,
       OPTV_BOSS_THREAT_SECS,   /* bossaggro */
       /* lvlscale: percent of the level added per player beyond the first (0..50, steps of 5, default 10;
        * lvlscale.h), used while OPT_LVL_SCALE is on */
       OPTV_LVL_MONSTER, OPTV_LVL_BOSS,
       OPTV_COUNT };
int  options_value(int id);
void options_set_value(int id, int v);
const char *options_value_label(int id);
/* the M_OPTIONS message as the host sends it (bits + values): returns its length (0 = buffer too small) */
int  options_session_msg(void *buf, int cap);
/* a guest: the host's M_OPTIONS (an older host's message without values leaves them at the defaults) */
void options_apply_session_msg(const void *msg, int len);
/* changes whenever a session option or value changes (mp.c: when to send M_OPTIONS again) */
uint32_t options_session_sig(void);
