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

typedef struct { const char *key, *label; int session, def; } OptDesc;

static const OptDesc s_desc[OPT_COUNT] = {
    { "shared_gold",      "Shared gold",                              1, 1 },
    { "shared_materials", "Shared lumber and stone",                  1, 1 },
    { "friendly_fire",    "Friendly fire (players can hurt each other)", 1, 0 },
    { "sleep_together",   "The night needs everyone in bed",          1, 1 },
    { "show_players",     "Show the other players on my map",         0, 1 },
    { "show_names",       "Show names above the other players",       0, 1 },
    { "show_player_list", "Show player list",                         0, 1 },
    { "killer_loot",      "Monster drops only for the player who lands the kill", 1, 0 },
    { "shared_supplies",  "Shared compost and fodder",                1, 1 },
    { "shared_bin",       "Shared shipping bin",                      1, 1 },
    { "show_status",      "Show connection status (lower left)",      0, 1 },
    { "solid_players",    "Players are solid (no walking through each other)", 1, 1 },
    { "throw_items",      "Thrown items reach other players (food, medicine)", 1, 1 },
    /* stats (session stats): off by default; the F9 "Session stats" button works either way */
    { "show_session_stats", "Show session stats when a session ends", 0, 0 },
};

static volatile LONG s_val[OPT_COUNT];
static volatile LONG s_version;
static volatile LONG s_isGuest;
static char s_ini[MAX_PATH];
static volatile LONG s_model;   /* [mp] model: this PC's character (charmodel.c) */
static volatile LONG s_ui[UI_COUNT];   /* [ui] sizes in percent */
static const char *const s_uiKey[UI_COUNT] = { "menu_size", "hud_size" };

static void load_positions(void);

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

/* Options that are no longer offered and stay at their default: "show the other players on my map" is
 * always on (the user, 2026-10-21: switched off, the other players vanished and it looked like a bug). */
int options_hidden(int id) { return id == OPT_SHOW_PLAYERS; }
