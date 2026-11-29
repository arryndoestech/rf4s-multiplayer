/* options.c - session options, toggleable at runtime (F9 opens the in-game panel).
 *
 * Session options belong to the host: it edits them, keeps them in rf4mp.ini [options], and sends
 * them to every guest (mp.c, M_OPTIONS) on join and on every change; a guest's panel shows them
 * greyed out. "This PC" options are each player's own. mp.c applies a change on the game thread
 * when options_version() moves. The panel itself is overlay.cpp. */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "options.h"
#include "uilayout.h"
#include "proto.h"
#include "hpscale.h"
#include "noescape_logic.h"
#include "bossaggro.h"   /* bossaggro: BA_SECS_* */
#include "lvlscale.h"   /* lvlscale: LVS_PCT_* */

typedef struct { const char *key, *label; int session, def; const char *tip; } OptDesc;   /* tip: the panel's tooltip, or NULL */

static const OptDesc s_desc[OPT_COUNT] = {
    { "shared_gold",      "Shared gold",                              1, 1 },
    { "shared_materials", "Shared lumber and stone",                  1, 1 },
    { "friendly_fire",    "Friendly fire",                            1, 0, "Players can hurt each other." },
    { "sleep_together",   "The night needs everyone in bed",          1, 1 },
    { "show_players",     "Show the other players on my map",         0, 1 },
    { "show_names",       "Show names above the other players",       0, 1 },
    { "show_player_list", "Show player list",                         0, 1 },
    { "killer_loot",      "Monster drops only for the player who lands the kill", 1, 0 },
    { "shared_supplies",  "Shared compost and fodder",                1, 1 },
    { "shared_bin",       "Shared shipping bin",                      1, 1 },
    { "show_status",      "Show connection status",                   0, 1, "The status line in the lower left." },
    { "solid_players",    "Player Collision",                         1, 1, "No walking through each other." },
    { "throw_items",      "Thrown items reach other players",         1, 1, "Food heals and medicine cures the player it hits, friendly fire or not." },
    /* hpscale: monster / boss HP scaling with the player count (the factors: s_vdesc below) */
    { "hp_scale",         "Monsters and bosses get more HP with more players", 1, 0 },
    /* stats (session stats): off by default; the F9 "Session stats" button works either way */
    { "show_session_stats", "Show session stats when a session ends", 0, 0 },
    /* mapreveal: on by default: the game keeps one map record per world (the host's save), shared as before */
    { "shared_map",       "Shared map reveal",                        1, 1, "Maps one player explored show for everyone." },
    /* bossaggro (threat split for bosses): off by default, it changes the game's balance (the interval: s_vdesc) */
    { "boss_threat",      "Bosses switch their target between the players", 1, 0 },
    /* lvlscale: monster / boss level scaling with the player count, off by default (the factors: s_vdesc) */
    { "lvl_scale",        "Monsters and bosses gain levels with more players", 1, 0 },
    /* deadly birds: a joke option, off by default */
    { "deadly_birds",     "Deadly bird mode",                         1, 0, "Who knew birds could be so dangerous" },
    /* bodysfx: the other players' body sounds, on by default */
    { "player_sounds",    "Hear the other players",                   0, 1, "Footsteps, voices, swings, tools and fishing of the players on your map." },
};

static volatile LONG s_val[OPT_COUNT];
static volatile LONG s_version;
static volatile LONG s_isGuest;
static char s_ini[MAX_PATH];
static volatile LONG s_model;   /* [mp] model: this PC's character (charmodel.c) */
static volatile LONG s_ui[UI_COUNT];   /* [ui] sizes in percent */
static const char *const s_uiKey[UI_COUNT] = { "menu_size", "hud_size" };

static void load_positions(void);
static void load_values(void);

static int ui_clamp(int v) { return v < 50 ? 50 : v > 250 ? 250 : v; }

void options_load(const char *ini, int isGuest)
{
    int i;
    char env[16];
    strncpy(s_ini, ini, sizeof s_ini - 1);
    s_isGuest = isGuest;
    for (i = 0; i < OPT_COUNT; i++)   /* a guest: the defaults until the host's M_OPTIONS, never its own ini */
        s_val[i] = (isGuest && s_desc[i].session) ? s_desc[i].def
                 : GetPrivateProfileIntA("options", s_desc[i].key, s_desc[i].def, s_ini) != 0;
    s_val[OPT_SHOW_PLAYERS] = 1;   /* always on (options_hidden): an old ini's show_players=0 is ignored */
    s_model = GetPrivateProfileIntA("mp", "model", 0, s_ini);
    for (i = 0; i < UI_COUNT; i++) s_ui[i] = ui_clamp(GetPrivateProfileIntA("ui", s_uiKey[i], 100, s_ini));
    if (GetEnvironmentVariableA("RF4MP_MODEL", env, sizeof env)) s_model = atoi(env);
    load_positions();
    load_values();
    InterlockedIncrement(&s_version);
}

int options_model(void) { return (int)s_model; }

void options_set_model(int id)
{
    char v[16];
    if (s_model == id) return;
    s_model = id;
    snprintf(v, sizeof v, "%d", id);
    WritePrivateProfileStringA("mp", "model", v, s_ini);
}

int options_ui(int which) { return which >= 0 && which < UI_COUNT ? (int)s_ui[which] : 100; }

void options_set_ui(int which, int percent)
{
    char v[16];
    if (which < 0 || which >= UI_COUNT) return;
    percent = ui_clamp(percent);
    if (s_ui[which] == percent) return;
    s_ui[which] = percent;
    snprintf(v, sizeof v, "%d", percent);
    WritePrivateProfileStringA("ui", s_uiKey[which], v, s_ini);
}

/* [ui] *_pos: a fraction pair, -1 = unset (the default place) */
static volatile LONG s_pos[UIP_COUNT][2];   /* fractions x 100000 */
static const char *const s_posKey[UIP_COUNT] = { "status_pos", "list_pos", "chat_pos", "toast_pos" };

static void load_positions(void)
{
    char buf[64];
    float x, y;
    int i;
    for (i = 0; i < UIP_COUNT; i++) {
        GetPrivateProfileStringA("ui", s_posKey[i], "", buf, sizeof buf, s_ini);
        if (ui_pos_parse(buf, &x, &y)) { s_pos[i][0] = (LONG)(x * 100000.0f + 0.5f); s_pos[i][1] = (LONG)(y * 100000.0f + 0.5f); }
        else s_pos[i][0] = s_pos[i][1] = -1;
    }
}

int options_ui_pos(int which, float *fx, float *fy)
{
    LONG x, y;
    if (which < 0 || which >= UIP_COUNT) return 0;
    x = s_pos[which][0]; y = s_pos[which][1];
    if (x < 0 || y < 0) return 0;
    *fx = x / 100000.0f; *fy = y / 100000.0f;
    return 1;
}

void options_set_ui_pos(int which, float fx, float fy)
{
    char v[48];
    if (which < 0 || which >= UIP_COUNT) return;
    fx = fx < 0 ? 0 : fx > 1 ? 1 : fx;
    fy = fy < 0 ? 0 : fy > 1 ? 1 : fy;
    s_pos[which][0] = (LONG)(fx * 100000.0f + 0.5f);
    s_pos[which][1] = (LONG)(fy * 100000.0f + 0.5f);
    snprintf(v, sizeof v, "%.5f,%.5f", fx, fy);
    WritePrivateProfileStringA("ui", s_posKey[which], v, s_ini);
}

void options_reset_ui_pos(void)
{
    int i;
    for (i = 0; i < UIP_COUNT; i++) {
        s_pos[i][0] = s_pos[i][1] = -1;
        WritePrivateProfileStringA("ui", s_posKey[i], NULL, s_ini);   /* NULL deletes the key */
    }
}

int  options_get(int id)      { return id >= 0 && id < OPT_COUNT ? (int)s_val[id] : 0; }
int  options_version(void)    { return (int)s_version; }
int  options_is_session(int id) { return id >= 0 && id < OPT_COUNT && s_desc[id].session; }
const char *options_key(int id) { return id >= 0 && id < OPT_COUNT ? s_desc[id].key : "?"; }

void options_set(int id, int on)
{
    char v[4];
    if (id < 0 || id >= OPT_COUNT || s_val[id] == (on != 0) || options_hidden(id)) return;
    s_val[id] = on != 0;
    if (!(s_isGuest && s_desc[id].session)) {   /* a guest never stores the host's choices */
        snprintf(v, sizeof v, "%d", on != 0);
        WritePrivateProfileStringA("options", s_desc[id].key, v, s_ini);
    }
    InterlockedIncrement(&s_version);
}

/* the host's session options as bits (M_OPTIONS) */
uint32_t options_session_bits(void)
{
    uint32_t b = 0;
    int i;
    for (i = 0; i < OPT_COUNT; i++) if (s_desc[i].session && s_val[i]) b |= 1u << i;
    return b;
}

void options_apply_session_bits(uint32_t b)
{
    int i;
    for (i = 0; i < OPT_COUNT; i++) if (s_desc[i].session) options_set(i, (b >> i) & 1);
}

const char *options_label(int id) { return id >= 0 && id < OPT_COUNT ? s_desc[id].label : "?"; }
const char *options_tip(int id)   { return id >= 0 && id < OPT_COUNT ? s_desc[id].tip : NULL; }

/* ---------------------------------------------------------------- session values (hpscale)
 * Numbers the host decides, like the session options: [options] key in its rf4mp.ini, sent after the
 * bits of M_OPTIONS (MsgOptionsEx), defaults on a guest until the host's arrive, never stored there. */
typedef struct { const char *key, *label; int def; } OptValDesc;
static const OptValDesc s_vdesc[OPTV_COUNT] = {
    { "hp_scale_monsters", "Monsters: extra HP per extra player", HPS_PCT_DEF },
    { "hp_scale_bosses",   "Bosses: extra HP per extra player",   HPS_PCT_DEF },
    /* noescape: Off / Boss battles / Always (noescape_logic.h); clamped by value_clamp */
    { "no_escape",         "Disable Escape",                      NE_OFF },
    { "boss_threat_secs",  "Seconds between target changes",      BA_SECS_DEF },   /* bossaggro */
    { "lvl_scale_monsters", "Monsters: extra levels per extra player", LVS_PCT_DEF },   /* lvlscale */
    { "lvl_scale_bosses",   "Bosses: extra levels per extra player",   LVS_PCT_DEF },   /* lvlscale */
};
static volatile LONG s_vval[OPTV_COUNT];

static int value_clamp(int id, int v)
{
    if (id == OPTV_LVL_MONSTER || id == OPTV_LVL_BOSS) return lvs_pct_clamp(v);   /* lvlscale */
    return id == OPTV_NO_ESCAPE ? ne_clamp(v) : id == OPTV_BOSS_THREAT_SECS ? ba_secs_clamp(v) : hps_pct_clamp(v);
}

static void load_values(void)
{
    int i;
    for (i = 0; i < OPTV_COUNT; i++)
        s_vval[i] = s_isGuest ? s_vdesc[i].def : value_clamp(i, GetPrivateProfileIntA("options", s_vdesc[i].key, s_vdesc[i].def, s_ini));
}

int options_value(int id) { return id >= 0 && id < OPTV_COUNT ? (int)s_vval[id] : 0; }
const char *options_value_label(int id) { return id >= 0 && id < OPTV_COUNT ? s_vdesc[id].label : "?"; }

void options_set_value(int id, int v)
{
    char b[16];
    if (id < 0 || id >= OPTV_COUNT) return;
    v = value_clamp(id, v);
    if (s_vval[id] == v) return;
    s_vval[id] = v;
    if (!s_isGuest) {   /* a guest never stores the host's choices */
        snprintf(b, sizeof b, "%d", v);
        WritePrivateProfileStringA("options", s_vdesc[id].key, b, s_ini);
    }
    InterlockedIncrement(&s_version);
}

int options_session_msg(void *buf, int cap)
{
    MsgOptionsEx m;
    int i, n = OPTV_COUNT < OPTV_WIRE_MAX ? OPTV_COUNT : OPTV_WIRE_MAX;
    int len = (int)(sizeof m - sizeof m.vals) + 2 * n;
    if (!buf || cap < len) return 0;
    memset(&m, 0, sizeof m);
    m.type = M_OPTIONS;
    m.bits = options_session_bits();
    m.nvals = (uint8_t)n;
    for (i = 0; i < n; i++) m.vals[i] = (uint16_t)s_vval[i];
    memcpy(buf, &m, len);
    return len;
}

void options_apply_session_msg(const void *msg, int len)
{
    MsgOptionsEx m;
    int i, n;
    if (!msg || len < (int)sizeof(MsgOptions)) return;
    memset(&m, 0, sizeof m);
    memcpy(&m, msg, len < (int)sizeof m ? len : (int)sizeof m);
    options_apply_session_bits(m.bits);
    n = len >= (int)(sizeof m - sizeof m.vals) ? m.nvals : 0;
    if (n > OPTV_WIRE_MAX) n = OPTV_WIRE_MAX;
    for (i = 0; i < n && i < OPTV_COUNT && (int)(sizeof m - sizeof m.vals) + 2 * (i + 1) <= len; i++)
        options_set_value(i, m.vals[i]);
}

uint32_t options_session_sig(void)
{
    uint32_t h = options_session_bits() * 2654435761u;
    int i;
    for (i = 0; i < OPTV_COUNT; i++) h = (h ^ (uint32_t)s_vval[i]) * 16777619u;
    return h;
}

/* Options that are no longer offered and stay at their default: "show the other players on my map" is
 * always on (the user, 2026-10-21: switched off, the other players vanished and it looked like a bug). */
int options_hidden(int id) { return id == OPT_SHOW_PLAYERS; }
