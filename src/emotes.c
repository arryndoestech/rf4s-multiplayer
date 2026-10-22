/* emotes.c - emote balloons the other players see (DESIGN.md section 15, "Emotes").
 *
 * The game's emote balloon (script op 211 ShowActorEmote) is RF4S.exe+0xA52E0 (misnamed
 * Npc_StopAnimAndClearOutfitOverride): (actor, icon) sets actor +320 = icon and, unless that icon
 * (>= 16) is up already, fires action 143 (ActionConstructor_EmotionIcon) at the actor with a sound for
 * some icons; icon 0 clears it. An emote picked in the F9 panel's Emotes tab, with Ctrl+1..9 or on the
 * controller's emote wheel (pad.cpp: the same nine as Ctrl+1..9), shows
 * over this PC's player and goes out as M_EMOTE; every other PC shows it over that player's puppet.
 * Each PC clears its balloons after 3 seconds. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "patch.h"
#include "rf4s.h"
#include "emotes.h"
#include "overlay.h"

void *puppet_actor(int peer);
int  mp_world_ready(void);
void mp_emote_send(int icon);   /* mp.c: M_EMOTE to the other players */

#define RVA_Actor_ShowEmote   0xA52E0
#define RVA_g_playerActor_em  0xE15078
#define EMOTE_TICKS           180
#define EMOTE_SLOTS           4      /* 0 = this PC's player, 1..3 = puppets */

typedef void (__fastcall *EmoteFn)(void *actor, int icon);

static const struct { int icon; const char *name; } s_list[] = {
    { 6, "!" }, { 7, "?" }, { 8, "!?" }, { 1, "Heart" }, { 27, "Heart (pop)" }, { 4, "Note" }, { 5, "Notes" },
    { 9, "Sweat" }, { 10, "Anger" }, { 11, "Blush" }, { 14, "Light bulb" }, { 15, "..." }, { 13, "Zzz" },
    { 24, "Sleepy" }, { 3, "Annoyed" }, { 23, "Bad mood" }, { 2, "Bones" }, { 12, "Turnip" }, { 25, "Treasure" },
};
#define N_LIST ((int)(sizeof s_list / sizeof s_list[0]))
/* Ctrl+1..9 */
static const int s_quick[9] = { 6, 7, 1, 4, 9, 10, 11, 14, 15 };

static struct { void *actor; uint32_t until; } s_up[EMOTE_SLOTS];
static uint32_t s_tick;
static int s_keys;

int emotes_count(void) { return N_LIST; }
const char *emotes_name(int i) { return i >= 0 && i < N_LIST ? s_list[i].name : ""; }
int emotes_icon(int i) { return i >= 0 && i < N_LIST ? s_list[i].icon : 0; }
/* the Ctrl+1..9 list, also the controller's emote wheel (pad.cpp) */
int emotes_quick_count(void) { return 9; }
int emotes_quick_icon(int i) { return i >= 0 && i < 9 ? s_quick[i] : 0; }
const char *emotes_icon_name(int icon)
{
    int i;
    for (i = 0; i < N_LIST; i++) if (s_list[i].icon == icon) return s_list[i].name;
    return "";
}

static void show_on(int slot, void *actor, int icon)
{
    if (!actor) return;
    __try {
        ((EmoteFn)RF4(RVA_Actor_ShowEmote))(actor, icon);
        s_up[slot].actor = actor;
        s_up[slot].until = s_tick + EMOTE_TICKS;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void emotes_play(int icon)
{
    if (icon <= 0 || !mp_world_ready()) return;
    show_on(0, RF4V(void *, RVA_g_playerActor_em), icon);
    mp_emote_send(icon);
}

void emotes_on_message(int slot, int icon)
{
    if (slot < 1 || slot >= EMOTE_SLOTS || icon <= 0 || icon > 28 || icon == 26 || !mp_world_ready()) return;
    show_on(slot, puppet_actor(slot), icon);
}

static int key(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

void emotes_tick(void)
{
    int i, now = 0;
    s_tick++;
    for (i = 0; i < EMOTE_SLOTS; i++) {   /* clear after 3 s, if the actor is still the one we put it on */
        void *cur;
        if (!s_up[i].actor || (int32_t)(s_tick - s_up[i].until) < 0) continue;
        cur = i == 0 ? RF4V(void *, RVA_g_playerActor_em) : puppet_actor(i);
        if (cur == s_up[i].actor && mp_world_ready()) __try { ((EmoteFn)RF4(RVA_Actor_ShowEmote))(cur, 0); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        s_up[i].actor = NULL;
    }
    /* Ctrl+1..9, only with the game window in front */
    {
        DWORD pid = 0;
        HWND fg = GetForegroundWindow();
        if (fg) GetWindowThreadProcessId(fg, &pid);
        if (pid == GetCurrentProcessId() && key(VK_CONTROL))
            for (i = 0; i < 9; i++) if (key('1' + i)) now |= 1 << i;
    }
    /* not while the chat box or the panel has the keyboard (Ctrl+1 typed there, or still held while the
     * closed box blocks its keys); the keys are still tracked, so one held across the close does not fire */
    if (!overlay_wants_input())
        for (i = 0; i < 9; i++) if ((now & (1 << i)) && !(s_keys & (1 << i))) emotes_play(s_quick[i]);
    s_keys = now;
}
