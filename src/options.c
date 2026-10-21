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
};

static volatile LONG s_val[OPT_COUNT];
static volatile LONG s_version;
static volatile LONG s_isGuest;
static char s_ini[MAX_PATH];
static volatile LONG s_model;   /* [mp] model: this PC's character (charmodel.c) */
static volatile LONG s_ui[UI_COUNT];   /* [ui] sizes in percent */
static const char *const s_uiKey[UI_COUNT] = { "menu_size", "hud_size" };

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
    s_model = GetPrivateProfileIntA("mp", "model", 0, s_ini);
    for (i = 0; i < UI_COUNT; i++) s_ui[i] = ui_clamp(GetPrivateProfileIntA("ui", s_uiKey[i], 100, s_ini));
    if (GetEnvironmentVariableA("RF4MP_MODEL", env, sizeof env)) s_model = atoi(env);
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

int  options_get(int id)      { return id >= 0 && id < OPT_COUNT ? (int)s_val[id] : 0; }
int  options_version(void)    { return (int)s_version; }
int  options_is_session(int id) { return id >= 0 && id < OPT_COUNT && s_desc[id].session; }
const char *options_key(int id) { return id >= 0 && id < OPT_COUNT ? s_desc[id].key : "?"; }

void options_set(int id, int on)
{
    char v[4];
    if (id < 0 || id >= OPT_COUNT || s_val[id] == (on != 0)) return;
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
